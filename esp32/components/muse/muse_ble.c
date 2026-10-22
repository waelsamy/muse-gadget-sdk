/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "muse_ble.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_random.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "mbedtls/platform_util.h"

#include "muse_chat.h"
#if CONFIG_MUSE_HOME_PANEL
#include "muse_home.h"
#endif
#include "muse_home_redact.h"
#include "muse_link.h"
#include "muse_settings.h"
#if CONFIG_MUSE_HOME_TAILSCALE
#include "muse_ts.h"
#endif
#include "muse_state.h"
#include "muse_voice.h"
#include "muse_wifi.h"

static const char *TAG = "muse_ble";

#define CMD_MAX 600

void ble_store_config_init(void);

/* 4d757365-000X-4000-8000-6a6f6c6c7900, little-endian. */
#define MUSE_UUID(x) BLE_UUID128_INIT(0x00, 0x79, 0x6c, 0x6c, 0x6f, 0x6a, 0x00, 0x80, 0x00, 0x40, x, 0x00, 0x65, 0x73, 0x75, 0x4d)
static const ble_uuid128_t SVC_UUID = MUSE_UUID(0x01);
static const ble_uuid128_t CMD_UUID = MUSE_UUID(0x02);
static const ble_uuid128_t STATUS_UUID = MUSE_UUID(0x03);

static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_status_handle;
static volatile uint32_t s_passkey;
static volatile bool s_secure;
static volatile bool s_subscribed;   /* the central asked for STATUS's notifications */
static char s_name[32];   /* the whole "MuseGadget-XXXXXX", not a prefix of it */
static char s_last[64] = "ready";

/* ---- commands ---- */

static const char *wifi_state_name(muse_wifi_state_t st)
{
    static const char *const names[] = { "off", "no_network", "connecting", "connected", "failed", "not_nearby" };
    return (unsigned)st < sizeof(names) / sizeof(names[0]) ? names[st] : "unknown";
}

/* Escapes only what can appear in SSIDs/hosts; fine for a status blob. */
static void json_str(char *out, size_t len, const char *s)
{
    size_t o = 0;
    for (; *s && o + 3 < len; s++) {
        if (*s == '"' || *s == '\\') {
            out[o++] = '\\';
        }
        out[o++] = (unsigned char)*s < 0x20 ? '?' : *s;
    }
    out[o] = '\0';
}

static int build_status(char *out, size_t len)
{
    muse_wifi_status_t w;
    muse_wifi_status(&w);
    muse_hatch_status_t h;
    muse_hatch_status(&h);
    muse_power_t p = muse_state_power();
    char host[MUSE_HOST_MAX + 1], vm[MUSE_VM_MAX + 1];
    muse_settings_hatch_host(host);
    muse_settings_hatch_vm(vm);

    char ssid_e[2 * MUSE_SSID_MAX + 1], host_e[2 * MUSE_HOST_MAX + 1], vm_e[2 * MUSE_VM_MAX + 1], last_e[128];
    json_str(ssid_e, sizeof(ssid_e), w.ssid);
    json_str(host_e, sizeof(host_e), host);
    json_str(vm_e, sizeof(vm_e), vm);
    json_str(last_e, sizeof(last_e), s_last);
    char ha[112] = "null";
#if CONFIG_MUSE_HOME_HA
    muse_home_ha_status_json(ha, sizeof(ha), false);
#endif

    return snprintf(out, len,
                    "{\"name\":\"%s\",\"fw\":\"%s\",\"battery\":%d,"
                    "\"wifi\":{\"on\":%s,\"state\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":%d},"
                    "\"hatch\":{\"host\":\"%s\",\"vm\":\"%s\",\"token\":%s,\"state\":\"%s\"},"
                    "\"link\":{\"paired\":%s,\"state\":\"%s\"},"
                    "\"volume\":%d,\"speaker\":%s,\"mic_gain\":%d,\"brightness\":%d,\"sleep\":%d,\"last\":\"%s\","
                    "\"ha\":%s}",
                    s_name, esp_app_get_description()->version, p.battery_pct,
                    muse_settings_wifi_on() ? "true" : "false", wifi_state_name(w.state), ssid_e, w.ip, w.rssi,
                    host_e, vm_e, muse_settings_hatch_token_len() ? "true" : "false", muse_hatch_state_name(h.state),
                    muse_link_hatch_linked() ? "true" : "false", muse_link_state_name(muse_link_state()),
                    muse_settings_volume(), muse_settings_speaker_on() ? "true" : "false",
                    muse_settings_mic_gain(), muse_settings_brightness(),
                    muse_settings_sleep_s(), last_e, ha);
}

static bool parse_int(const char *v, int lo, int hi, int *out)
{
    char *end;
    long n = strtol(v, &end, 10);
    if (!*v || *end || n < lo || n > hi) {
        return false;
    }
    *out = (int)n;
    return true;
}

/* Wi-Fi credentials arrive as two writes; they're applied on wifi.connect. */
static char s_pending_ssid[MUSE_SSID_MAX + 1];
static char s_pending_pass[MUSE_PASS_MAX + 1];

/* The only commands whose value is logged, once the command has taken it ("ok"), unless it holds an '=' or a command's
 * name (a second command on the line) or looks like a secret (loggable()), and through muse_home_redact(): none of
 * them takes a secret, each takes only values of its own form (hatch.host a host name or address, hatch.vm a VM's
 * UUID, ha.url a URL without user:password@, ha.room an area id), and none takes more than it keeps. Every other line,
 * a secret's, a misspelled, an unknown or a refused one, is logged by its name alone (shown_name()), and s_last (the
 * STATUS result) never holds a value. The Tailscale build adds ts.name, the panel's tailnet name: one DNS label. */
static const char *const VALUE_LOGGED[] = {
    "wifi.ssid", "wifi.forget", "hatch.host", "hatch.vm", "volume", "speaker", "mic_gain", "brightness", "sleep",
    "home.tz", "ha.url", "ha.room", "ha.req", "ha.test",
#if CONFIG_MUSE_HOME_TAILSCALE
    "ts.name",
#endif
};

/* Every command's name in a namespace, with the console's sdk_token (sdk_token_console.c) and the Tailscale build's
 * ts.authkey: a line starting with one shows that name, whatever follows it ("wifi.passhunter2" shows "wifi.pass").
 * A value holding one isn't logged. The Tailscale build's other ts.* commands are listed in that build alone; ts.ha,
 * Home Assistant's tailnet address, is never in VALUE_LOGGED: it's private. */
static const char *const COMMANDS[] = {
    "wifi.ssid", "wifi.pass", "wifi.connect", "wifi.forget", "hatch.host", "hatch.vm", "hatch.token", "hatch.token+",
    "hatch.test", "test.loopback", "home.tz", "ha.url", "ha.token", "ha.token+", "ha.room", "ha.remote", "ha.connect",
    "ha.forget", "ha.status", "ha.req", "ha.test", "ha.drop", "ts.authkey", "sdk_token",
#if CONFIG_MUSE_HOME_TAILSCALE
    "ts.ha", "ts.name", "ts.up", "ts.down", "ts.status", "ts.forget",
#endif
};

/* Any other name shows only what's known in it: the namespace it starts with, alone ("wifi.pasiloveyou", a misspelled
 * secret's name run into its value, shows "wifi."), or one of these names exactly. Else "?": a password or a token
 * typed on its own looks like nothing here. */
static const char *const NAMESPACES[] = { "wifi.", "hatch.", "ha.", "home.", "ts.", "test." };
static const char *const NAMES[] = { "volume", "speaker", "mic_gain", "brightness", "sleep", "status", "power" };

static const char UNKNOWN_COMMAND[] = "error: unknown command or bad value";
#define COMMAND_NAME_CHARS "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-"

static bool listed(const char *const *list, size_t count, const char *name)
{
    for (size_t i = 0; i < count; i++) {
        if (!strcmp(name, list[i])) {
            return true;
        }
    }
    return false;
}

/* Past the spaces, line breaks, other control or non-ASCII bytes and '>' a line may start with. */
static const char *line_start(const char *line)
{
    while (*line && ((unsigned char)*line <= ' ' || (unsigned char)*line >= 0x7f || *line == '>')) {
        line++;
    }
    return line;
}

/* What a line shows of itself, past line_start(): the longest command its name starts with, else the namespace it
 * starts with or the one of NAMES it is, else "?". Only those lists' own strings: nothing else the line holds. */
static const char *shown_name(const char *line)
{
    const char *name = line_start(line);
    size_t n = strspn(name, COMMAND_NAME_CHARS);
    const char *command = NULL;
    for (size_t i = 0; i < sizeof(COMMANDS) / sizeof(COMMANDS[0]); i++) {
        size_t k = strlen(COMMANDS[i]);
        if (k <= n && !strncmp(name, COMMANDS[i], k) && (!command || k > strlen(command))) {
            command = COMMANDS[i];
        }
    }
    if (command) {
        return command;
    }
    for (size_t i = 0; i < sizeof(NAMESPACES) / sizeof(NAMESPACES[0]); i++) {
        if (!strncmp(name, NAMESPACES[i], strlen(NAMESPACES[i]))) {
            return NAMESPACES[i];
        }
    }
    for (size_t i = 0; i < sizeof(NAMES) / sizeof(NAMES[0]); i++) {
        if (strlen(NAMES[i]) == n && !strncmp(name, NAMES[i], n)) {
            return NAMES[i];
        }
    }
    return "?";
}

/* Whether v holds a command's name anywhere, in any case. */
static bool holds_command(const char *v)
{
    for (size_t i = 0; i < sizeof(COMMANDS) / sizeof(COMMANDS[0]); i++) {
        size_t k = strlen(COMMANDS[i]);
        for (const char *s = v; *s; s++) {
            if (!strncasecmp(s, COMMANDS[i], k)) {
                return true;
            }
        }
    }
    return false;
}

/* A value that may be logged: no '=' and no command's name, in any case, so no second command typed on the same line
 * (after a space, a ';' or a line break the serial console took for part of it) shows its value, nothing like a
 * secret (muse_home_looks_secret()): one pasted into the wrong field, and no control character or byte that isn't
 * UTF-8 (muse_home_has_control()), which could start a line of its own in a log viewer or drive a terminal. */
static bool loggable(const char *v)
{
    return !strchr(v, '=') && !muse_home_looks_secret(v) && !holds_command(v) && !muse_home_has_control(v, true);
}

/* Words a password or a key goes by: followed by '=' they start a setting in a network's name too ("Home wifi
 * pass=...", "Home psk=..."), though no command has that name. */
static const char *const SECRET_WORDS[] = { "pass", "password", "passwd", "pwd", "psk", "key", "token" };

/* Whether s, at a word's start in a value, is a name in a namespace, a plain command's name or one of SECRET_WORDS
 * followed by '=' (spaces before it too), in any case: a setup command and its value, a misspelled one's too
 * ("wifi.pas=..."). */
static bool assigns(const char *s)
{
    const char *end = NULL;
    for (size_t i = 0; i < sizeof(NAMESPACES) / sizeof(NAMESPACES[0]) && !end; i++) {
        size_t k = strlen(NAMESPACES[i]);
        if (!strncasecmp(s, NAMESPACES[i], k)) {
            end = s + k + strspn(s + k, COMMAND_NAME_CHARS);
        }
    }
    for (size_t i = 0; i < sizeof(NAMES) / sizeof(NAMES[0]) && !end; i++) {
        size_t k = strlen(NAMES[i]);
        if (!strncasecmp(s, NAMES[i], k)) {
            end = s + k;
        }
    }
    if (end && end[strspn(end, " ")] == '=') {
        return true;
    }
    for (size_t i = 0; i < sizeof(SECRET_WORDS) / sizeof(SECRET_WORDS[0]); i++) {
        size_t k = strlen(SECRET_WORDS[i]);
        if (!strncasecmp(s, SECRET_WORDS[i], k) && s[k + strspn(s + k, " ")] == '=') {
            return true;
        }
    }
    return false;
}

/* The length of the longest command's name s starts with, in any case; 0 for none. */
static size_t command_at(const char *s)
{
    size_t longest = 0;
    for (size_t i = 0; i < sizeof(COMMANDS) / sizeof(COMMANDS[0]); i++) {
        size_t k = strlen(COMMANDS[i]);
        if (k > longest && !strncasecmp(s, COMMANDS[i], k)) {
            longest = k;
        }
    }
    return longest;
}

/* A network's name wifi.ssid and wifi.forget take: NULL, else their error. A name may hold any byte but a control
 * character (muse_home_has_control(): a line break, a C1 control or a line separator among them), and no second setup
 * command: a command's name starting a word ("Home wifi.connect", "Home;ha.token+...") or followed by '=' anywhere
 * ("Homewifi.pass=..."), or a setting's name, a misspelled command's or a password's word and '=' starting a word
 * ("Home volume=40", "Home wifi pass=..."), which "Home wifi.pass=..." typed on one line or sent in one write would
 * have put in the name, and so in Link's log on each join and in the probes for it. Spaces, punctuation, UTF-8 (and
 * an SSID in another encoding) are a name's own, and so is a command's name inside a word: "Joe's Cafe 5G", "a=b" and
 * "Alpha.Test" (ha.test) are taken. */
static const char *ssid_error(const char *v)
{
    if (muse_home_has_control(v, false)) {
        return "error: SSID holds a control character";
    }
    bool command = false;
    for (const char *s = v; *s && !command; s++) {
        size_t k = command_at(s);
        bool word = s == v || !isalnum((unsigned char)s[-1]);
        command = (word && (k || assigns(s))) || (k && s[k + strspn(s + k, " ")] == '=');
    }
    return command ? "error: SSID holds a setup command" : NULL;
}

bool muse_ble_ssid_holds_setting(const char *ssid)
{
    for (const char *s = ssid; *s; s++) {
        size_t k = command_at(s);
        if (k && s[k + strspn(s + k, " ")] == '=') {
            return true;
        }
        bool word = s == ssid || !isalnum((unsigned char)s[-1]);
        for (size_t i = 0; i < sizeof(NAMESPACES) / sizeof(NAMESPACES[0]) && word; i++) {
            size_t n = strlen(NAMESPACES[i]);
            if (!strncasecmp(s, NAMESPACES[i], n)) {
                const char *end = s + n + strspn(s + n, COMMAND_NAME_CHARS);
                if (end[strspn(end, " ")] == '=') {
                    return true;
                }
            }
        }
    }
    return false;
}

static void run_command(char *cmd)
{
    size_t len = strlen(cmd);
    char *v = strchr(cmd, '=');
    bool has_value = v != NULL;
    if (v) {
        *v++ = '\0';
    } else {
        v = "";
    }
    int n;
    const char *res = "ok";
#if CONFIG_MUSE_HOME_HA
    char ha_res[48];
#endif
#if CONFIG_MUSE_HOME_PANEL
    char clock_res[48];
#endif
#if CONFIG_MUSE_HOME_TAILSCALE
    char ts_res[56];
#endif

#if CONFIG_MUSE_HOME_TAILSCALE
    const char *misplaced = muse_ts_misplaced_key(cmd, v);   /* a key under any command but ts.authkey */
    if (misplaced) {
        res = misplaced;
    } else if (!strcmp(cmd, "ts.name") && muse_home_name_looks_secret(v)) {
        res = "error: looks like a secret";   /* the name is logged, shown in @ts and sent to the control server */
    } else
#endif
    if (!strcmp(cmd, "wifi.ssid")) {
        const char *err = strlen(v) > MUSE_SSID_MAX ? "error: SSID too long" : ssid_error(v);
        if (err) {
            res = err;
            s_pending_ssid[0] = '\0';   /* none pending: the phone page's wifi.connect after it joins nothing */
        } else {
            strlcpy(s_pending_ssid, v, sizeof(s_pending_ssid));
        }
        s_pending_pass[0] = '\0';
    } else if (!strcmp(cmd, "wifi.pass")) {
        strlcpy(s_pending_pass, v, sizeof(s_pending_pass));
    } else if (!strcmp(cmd, "wifi.connect")) {
        if (!s_pending_ssid[0]) {
            res = "error: send wifi.ssid first";
        } else {
            muse_settings_set_wifi_on(true);
            muse_settings_set_wifi(s_pending_ssid, s_pending_pass);
        }
    } else if (!strcmp(cmd, "wifi.forget")) {
        const char *err = strlen(v) > MUSE_SSID_MAX ? "error: SSID too long" : ssid_error(v);
        if (err) {
            res = err;
        } else if (v[0]) {
            muse_wifi_forget(v);   /* just that one */
        } else {
            muse_settings_set_wifi("", "");   /* every saved network */
        }
    } else if (!strcmp(cmd, "hatch.host")) {
        const char *err = strlen(v) > MUSE_HOST_MAX ? "error: host too long" : muse_home_hatch_host_error(v);
        if (err) {
            res = err;   /* never kept for STATUS to show */
        } else {
            muse_settings_set_hatch_host(v);
        }
    } else if (!strcmp(cmd, "hatch.vm")) {
        const char *err = strlen(v) > MUSE_VM_MAX ? "error: VM too long" : muse_home_hatch_vm_error(v);
        if (err) {
            res = err;
        } else {
            muse_settings_set_hatch_vm(v);
        }
    } else if (!strcmp(cmd, "hatch.token") || !strcmp(cmd, "hatch.token+")) {
        if (muse_settings_set_hatch_token(v, cmd[11] == '+') != ESP_OK) {
            res = "error: token too long";
        }
    } else if (!strcmp(cmd, "hatch.test")) {
        muse_hatch_test();
    } else if (!strcmp(cmd, "test.loopback")) {
        muse_voice_request_loopback();
    } else if (!strcmp(cmd, "volume") && parse_int(v, 0, 100, &n)) {
        muse_settings_set_volume(n);
    } else if (!strcmp(cmd, "speaker") && parse_int(v, 0, 1, &n)) {
        muse_settings_set_speaker_on(n);
    } else if (!strcmp(cmd, "mic_gain") && parse_int(v, 0, MUSE_MIC_GAIN_MAX, &n)) {
        muse_settings_set_mic_gain(n);
    } else if (!strcmp(cmd, "brightness") && parse_int(v, 10, 100, &n)) {
        muse_settings_set_brightness(n);
    } else if (!strcmp(cmd, "sleep") && parse_int(v, 0, 3600, &n)) {
        muse_settings_set_sleep_s(n);
#if CONFIG_MUSE_HOME_HA
    } else if (muse_home_command(cmd, v, ha_res, sizeof(ha_res))) {
        res = ha_res;
#endif
#if CONFIG_MUSE_HOME_PANEL
    } else if (muse_home_clock_command(cmd, v, clock_res, sizeof(clock_res))) {
        res = clock_res;
#endif
#if CONFIG_MUSE_HOME_TAILSCALE
    } else if (muse_ts_command(cmd, v, ts_res, sizeof(ts_res))) {
        res = ts_res;
#endif
    } else {
        res = UNKNOWN_COMMAND;
    }

    /* A value only from VALUE_LOGGED, redacted; any other line by its name (shown_name()). Then the line goes. */
    bool value = has_value && !strncmp(res, "ok", 2) &&
                 listed(VALUE_LOGGED, sizeof(VALUE_LOGGED) / sizeof(VALUE_LOGGED[0]), cmd) && loggable(v);
    bool url = !strcmp(cmd, "ha.url") || !strcmp(cmd, "hatch.host");
    const char *name = shown_name(cmd);
    char answer[sizeof(s_last)];
    strlcpy(answer, res, sizeof(answer));
    muse_home_redact(answer, false);   /* a dispatcher's answer too, as a value: no private host in it */
    strlcpy(s_last, name, sizeof(s_last));
    strlcat(s_last, ": ", sizeof(s_last));
    strlcat(s_last, answer, sizeof(s_last));
    if (value) {
        muse_home_redact(v, url);
        ESP_LOGI(TAG, "cmd %s=%s -> %s", name, v, answer);
    } else {
        ESP_LOGI(TAG, "cmd %s -> %s", name, answer);
    }
    mbedtls_platform_zeroize(cmd, len);
    muse_state_poke();

    /* Only to a central that subscribed, on a link as secure as reading STATUS takes. */
    if (s_conn != BLE_HS_CONN_HANDLE_NONE && s_subscribed && s_secure) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(s_last, strlen(s_last));
        if (om) {
            ble_gatts_notify_custom(s_conn, s_status_handle, om);
        }
    }
}

void muse_ble_command(char *cmd)
{
    run_command(cmd);
}

int muse_ble_status_json(char *out, size_t len)
{
    return build_status(out, len);
}

/* A CMD write's line, without the line break it may end with; false for one holding another line break: one command
 * per write, so no second line rides on the first one's logged value, nor starts before a secret's name. */
static bool one_line(char *cmd)
{
    size_t len = strlen(cmd);
    while (len && (cmd[len - 1] == '\n' || cmd[len - 1] == '\r')) {
        cmd[--len] = '\0';
    }
    return !strpbrk(cmd, "\r\n");
}

static int on_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn;
    (void)attr;
    (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        char buf[512];
        int n = build_status(buf, sizeof(buf));
        n = n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1;
        return os_mbuf_append(ctxt->om, buf, n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        char *cmd = malloc(CMD_MAX + 1);
        if (!cmd) {
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        uint16_t len = 0;
        int rc = ble_hs_mbuf_to_flat(ctxt->om, cmd, CMD_MAX, &len);
        bool one = false;
        if (rc == 0) {
            cmd[len] = '\0';
            one = one_line(cmd);
            if (one) {
                run_command(cmd);
            } else {
                ESP_LOGW(TAG, "cmd refused: more than one line");
            }
        }
        mbedtls_platform_zeroize(cmd, CMD_MAX + 1);   /* a refused write's too, one longer than CMD_MAX among them */
        free(cmd);
        return rc != 0 ? BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN : one ? 0 : BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def SERVICES[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &SVC_UUID.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &CMD_UUID.u,
                .access_cb = on_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
            },
            {
                .uuid = &STATUS_UUID.u,
                .access_cb = on_access,
                .val_handle = &s_status_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_READ_AUTHEN |
                         BLE_GATT_CHR_F_NOTIFY,
            },
            { 0 },
        },
    },
    { 0 },
};

/* ---- Hooks for Link's BLE server ---- */

const struct ble_gatt_svc_def *muse_ble_services(void)
{
    return SERVICES;
}

void muse_ble_configure_host(void)
{
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();
}

void muse_ble_set_name(const char *name)
{
    strlcpy(s_name, name, sizeof(s_name));
}

/*
 * Link's connection is shared with the Muse app, which doesn't pair, so this
 * never asks for security itself: a phone that touches the Muse service gets
 * "insufficient authentication" and pairs, and then the passkey shows up.
 */
int muse_ble_gap_event(struct ble_gap_event *ev)
{
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (ev->connect.status == 0) {
            s_conn = ev->connect.conn_handle;
            s_secure = false;
            s_subscribed = false;
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        s_passkey = 0;
        s_secure = false;
        s_subscribed = false;
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (ev->subscribe.conn_handle == s_conn && ev->subscribe.attr_handle == s_status_handle) {
            s_subscribed = ev->subscribe.cur_notify;
        }
        break;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (ev->passkey.params.action == BLE_SM_IOACT_DISP) {
            struct ble_sm_io io = { .action = BLE_SM_IOACT_DISP, .passkey = 100000 + esp_random() % 900000 };
            s_passkey = io.passkey;
            muse_state_poke();
            ESP_LOGI(TAG, "pairing: showing passkey");
            ble_sm_inject_io(ev->passkey.conn_handle, &io);
        }
        break;
    case BLE_GAP_EVENT_ENC_CHANGE: {
        s_passkey = 0;
        struct ble_gap_conn_desc d;
        if (ev->enc_change.status == 0 && ble_gap_conn_find(ev->enc_change.conn_handle, &d) == 0) {
            s_secure = d.sec_state.encrypted && d.sec_state.authenticated;
        }
        ESP_LOGI(TAG, "encryption %s (%s)", ev->enc_change.status == 0 ? "on" : "failed",
                 s_secure ? "authenticated" : "not authenticated");
        break;
    }
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* The phone forgot us; drop the old bond and pair again. */
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d) == 0) {
            ble_store_util_delete_peer(&d.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    default:
        break;
    }
    return 0;
}

void muse_ble_apply(void)
{
    if (!muse_settings_ble_on() && s_conn != BLE_HS_CONN_HANDLE_NONE && s_secure) {
        /* Drop a phone-setup session; the Muse app's unencrypted setup link stays. */
        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    }
    muse_link_ble_apply();
}

/* Link advertises while it is unpaired regardless of the setting. */
static bool link_advertising(void)
{
    muse_link_state_t st = muse_link_state();
    return !muse_link_hatch_linked() &&
           (st == MUSE_LINK_UNPAIRED || st == MUSE_LINK_PAIRING || st == MUSE_LINK_CONFIRM);
}

void muse_ble_status(muse_ble_status_t *out)
{
    out->passkey = s_passkey;
    out->secure = s_secure;
    strlcpy(out->name, s_name[0] ? s_name : "Muse", sizeof(out->name));
    if (!muse_link_ble_started() || !(muse_settings_ble_on() || link_advertising())) {
        out->state = s_conn != BLE_HS_CONN_HANDLE_NONE ? MUSE_BLE_CONNECTED : MUSE_BLE_OFF;
    } else if (s_conn != BLE_HS_CONN_HANDLE_NONE) {
        out->state = MUSE_BLE_CONNECTED;
    } else {
        out->state = MUSE_BLE_ADVERTISING;
    }
}

void muse_ble_forget_all(void)
{
    if (muse_link_ble_started()) {
        ble_store_clear();
        ESP_LOGI(TAG, "forgot all paired phones");
    }
}
