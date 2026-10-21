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

/*
 * The Home header's clock. SNTP through esp_netif, set up as soon as the
 * station's netif exists, so that lwIP takes the NTP server the network's DHCP
 * offers (CONFIG_LWIP_DHCP_GET_NTP_SRV, in the P4 overlays), and started once
 * the station has an IP. Without DHCP's server one name of ours at a time
 * holds the first slot, CONFIG_MUSE_HOME_SNTP_SERVER, then
 * CONFIG_MUSE_HOME_SNTP_SERVER_2 once the first has gone unanswered past
 * SNTP's 15 s timeout, and each in turn every few minutes while neither
 * answers (rotate()); beside DHCP's, our current name, never in two slots
 * (keep_servers). lwIP asks again every CONFIG_LWIP_SNTP_UPDATE_DELAY (an
 * hour). The first sync
 * steps the clock; later ones slew small corrections. The time zone is a
 * POSIX TZ string from NVS (namespace muse_home, key tz: a key that exists
 * wins, even empty) or CONFIG_MUSE_HOME_TZ, empty for UTC; home.tz saves one
 * and applies it at once.
 */
#include "muse_home.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include <time.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "lwip/ip_addr.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "muse_home";

#define NVS_NS "muse_home"
#define TZ_KEY "tz"
#define TZ_MAX 64               /* the zone, NUL included */
#define SERVER_MAX 48
#define POLL_US (250 * 1000)    /* the netif, then an IP, then the first sync: the setup waits on each in turn */
#define KEEP_US (60 * 1000 * 1000)     /* after the first sync: SNTP's servers are checked once a minute */
#define CLOCK_VALID_AFTER 1700000000   /* 2023-11-14: a time before it is one nobody has set */
#define SWITCH_US (20 * 1000 * 1000LL) /* our first name's first request: up to 5 s of startup delay, a 15 s timeout */
#define ROTATE_US (150 * 1000 * 1000LL)   /* then a name a turn: SNTP's longest wait between tries */
#ifndef CONFIG_LWIP_SNTP_UPDATE_DELAY
#define CONFIG_LWIP_SNTP_UPDATE_DELAY 3600000
#endif
#define SYNC_DUE_US ((int64_t)CONFIG_LWIP_SNTP_UPDATE_DELAY * 1000 + ROTATE_US)   /* the next sync, once synced */

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_tz[TZ_MAX];               /* the zone applied, "" for UTC */
static char s_server[SERVER_MAX];       /* the server that answered the last sync, else the first one */
static bool s_answered;                 /* s_server answered it, by lwIP's reachability register */
static volatile uint32_t s_syncs;       /* SNTP syncs since boot */
static uint32_t s_syncs_seen;           /* as of clock_poll()'s last look */
static esp_timer_handle_t s_poll;
static bool s_sntp_ready, s_sntp_started, s_clock_logged, s_warned;
static const char *s_names[2];          /* our servers' names (our_servers()) */
static size_t s_names_n, s_name;        /* how many, and the one asked now */
static int64_t s_name_since;            /* esp_timer time it was put in, SNTP started or it last answered */
static unsigned s_turns;                /* names rotated since boot */

/* ---- the time zone ---- */

/* Up to `digits` digits making at most `max`: the number, or -1. */
static int tz_num(const char **p, int digits, int max)
{
    int n = 0, k = 0;
    while (k < digits && isdigit((unsigned char)**p)) {
        n = n * 10 + *(*p)++ - '0';
        k++;
    }
    return k && n <= max ? n : -1;
}

/* A name: 3 to 10 letters, or <...> holding 3 to 10 letters, digits, '+' and '-'. */
static const char *tz_name(const char *p)
{
    bool quoted = *p == '<';
    const char *start = p + quoted, *e = start;
    while (isalpha((unsigned char)*e) || (quoted && (isdigit((unsigned char)*e) || *e == '+' || *e == '-'))) {
        e++;
    }
    if (e - start < 3 || e - start > 10 || (quoted && *e != '>')) {
        return NULL;
    }
    return e + quoted;
}

/* hh[:mm[:ss]], the hours up to `max_h`, and a sign first if `sign`. */
static const char *tz_time(const char *p, int max_h, bool sign)
{
    p += sign && (*p == '+' || *p == '-');
    if (tz_num(&p, max_h > 99 ? 3 : 2, max_h) < 0) {
        return NULL;
    }
    for (int i = 0; i < 2 && *p == ':'; i++) {
        const char *start = ++p;
        if (tz_num(&p, 2, 59) < 0 || p - start != 2) {
            return NULL;
        }
    }
    return p;
}

/* Jn (1-365), n (0-365) or Mm.w.d, and an optional /time (unsigned, as libc reads it). */
static const char *tz_date(const char *p)
{
    if (*p == 'M') {
        p++;
        if (tz_num(&p, 2, 12) < 1 || *p++ != '.' || tz_num(&p, 1, 5) < 1 || *p++ != '.' || tz_num(&p, 1, 6) < 0) {
            return NULL;
        }
    } else {
        bool julian = *p == 'J';
        p += julian;
        if (tz_num(&p, 3, 365) < (julian ? 1 : 0)) {
            return NULL;
        }
    }
    return *p == '/' ? tz_time(p + 1, 167, false) : p;
}

/* POSIX TZ: std offset [dst [offset] [,start[/time],end[/time]]]. Empty is UTC. */
static bool tz_valid(const char *tz)
{
    if (strlen(tz) >= TZ_MAX) {
        return false;
    }
    if (!*tz) {
        return true;
    }
    const char *p = tz_name(tz);
    p = p ? tz_time(p, 24, true) : NULL;
    if (p && *p) {
        p = tz_name(p);
        if (p && *p && *p != ',') {
            p = tz_time(p, 24, true);
        }
        if (p && *p == ',') {
            p = tz_date(p + 1);
            p = p && *p == ',' ? tz_date(p + 1) : NULL;
        }
    }
    return p && !*p;
}

static void apply_zone(const char *tz)
{
    portENTER_CRITICAL(&s_lock);
    strlcpy(s_tz, tz, sizeof(s_tz));
    portEXIT_CRITICAL(&s_lock);
    setenv("TZ", *tz ? tz : "UTC0", 1);
    tzset();
}

/* NVS's zone if the key exists (one it can't read is logged and taken as empty, as Home Assistant's settings are), else
 * the Kconfig default; UTC for one that isn't valid. */
static void load_zone(void)
{
    char tz[TZ_MAX] = "";
    size_t n = sizeof(tz);
    nvs_handle_t h;
    esp_err_t err = ESP_ERR_NVS_NOT_FOUND;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        err = nvs_get_str(h, TZ_KEY, tz, &n);
        nvs_close(h);
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        strlcpy(tz, CONFIG_MUSE_HOME_TZ, sizeof(tz));
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "time zone unreadable (%s): UTC", esp_err_to_name(err));
        tz[0] = '\0';
    }
    if (!tz_valid(tz)) {
        ESP_LOGW(TAG, "time zone \"%s\" isn't a POSIX TZ string: UTC", tz);
        tz[0] = '\0';
    }
    apply_zone(tz);
}

static esp_err_t save_zone(const char *tz)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, TZ_KEY, tz);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/* ---- SNTP ---- */

/* One host name as DNS sees it: case aside, and a trailing dot. */
static bool same_name(const char *a, const char *b)
{
    size_t n = strlen(a), m = strlen(b);
    n -= n && a[n - 1] == '.';
    m -= m && b[m - 1] == '.';
    return n == m && !strncasecmp(a, b, n);
}

/* Our own servers: CONFIG_MUSE_HOME_SNTP_SERVER, then CONFIG_MUSE_HOME_SNTP_SERVER_2 unless it's empty or the same
 * name. */
static size_t our_servers(const char *names[2])
{
    size_t n = 0;
    if (CONFIG_MUSE_HOME_SNTP_SERVER[0]) {
        names[n++] = CONFIG_MUSE_HOME_SNTP_SERVER;
    }
    const char *second = CONFIG_MUSE_HOME_SNTP_SERVER_2;
    if (*second && !same_name(second, CONFIG_MUSE_HOME_SNTP_SERVER)) {
        names[n++] = second;
    }
    return n;
}

/* On lwIP's task, holding its lock: count. The first sync stepped the clock (immediate mode); later ones slew a small
 * correction rather than jump. */
static void on_sync(struct timeval *tv)
{
    (void)tv;
    esp_sntp_set_sync_mode(SNTP_SYNC_MODE_SMOOTH);
    portENTER_CRITICAL(&s_lock);
    s_syncs++;
    portEXIT_CRITICAL(&s_lock);
}

typedef struct {
    char name[SERVER_MAX];
    bool answered;
} server_t;

/* Through esp_netif_tcpip_exec(), so after the answer's sntp_recv() has set its server's reachability bit: the one
 * server whose last request was answered (its name, or DHCP's address), else the first server, which may not be it. */
static esp_err_t find_server(void *arg)
{
    server_t *out = arg;
    int found = -1, answered = 0;
    for (int i = 0; i < CONFIG_LWIP_SNTP_MAX_SERVERS; i++) {
        if (esp_sntp_getreachability(i) & 1) {
            found = i;
            answered++;
        }
    }
    out->answered = answered == 1;
    int i = out->answered ? found : 0;
    const char *name = esp_sntp_getservername(i);
    const ip_addr_t *addr = esp_sntp_getserver(i);
    out->name[0] = '\0';
    if (name) {
        strlcpy(out->name, name, sizeof(out->name));
    } else if (addr && !ip_addr_isany(addr)) {
        ipaddr_ntoa_r(addr, out->name, sizeof(out->name));
    }
    for (char *c = out->name; *c; c++) {
        if (*c == '"' || *c == '\\' || (unsigned char)*c < 0x20) {
            *c = '?';
        }
    }
    return ESP_OK;
}

static bool have_ip(void)
{
    esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    return n && esp_netif_get_ip_info(n, &ip) == ESP_OK && ip.ip.addr != 0;
}

/* Before the station has an IP: our first name in slot 0, where lwIP puts the NTP server DHCP offers instead (by
 * address, clearing the other slots) at every lease. One name only: with a second in slot 1, a lookup that fails has
 * lwIP ask the other at once, and a DNS failing fast gets a query per round trip for as long as it fails (rotate()
 * asks the second instead). Immediate mode (the default), so the first sync steps the clock. */
static bool sntp_setup(void)
{
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_MUSE_HOME_SNTP_SERVER);
    s_names_n = our_servers(s_names);
    s_name = 0;
    cfg.num_of_servers = s_names_n ? 1 : 0;
    cfg.servers[0] = s_names[0];
    cfg.start = false;
    cfg.wait_for_sync = false;
    cfg.sync_cb = on_sync;
#if CONFIG_LWIP_DHCP_GET_NTP_SRV
    cfg.server_from_dhcp = true;
#endif
    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err != ESP_OK && !s_warned) {
        s_warned = true;
        ESP_LOGW(TAG, "SNTP not set up (%s): no clock yet", esp_err_to_name(err));
    }
    return err == ESP_OK;
}

/* The server that answered the sync clock_poll() has just seen (find_server()), for the log line and the console. */
static void note_server(void)
{
    server_t found = { .name = "" };
    if (esp_netif_tcpip_exec(find_server, &found) != ESP_OK) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    memcpy(s_server, found.name, sizeof(s_server));
    s_answered = found.answered;
    portEXIT_CRITICAL(&s_lock);
}

static void log_clock_set(void)
{
    char when[24], tz[TZ_MAX], server[SERVER_MAX];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);
    portENTER_CRITICAL(&s_lock);
    memcpy(tz, s_tz, sizeof(tz));
    memcpy(server, s_server, sizeof(server));
    bool answered = s_answered;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "clock set: %s, time zone %s (SNTP%s%s)", when, tz[0] ? tz : "UTC",
             answered ? " from " : ", first server ", server[0] ? server : "?");
}

/* Ours goes in slot 1 while DHCP's address holds slot 0; DHCP's next lease (a renewal too, which posts no IP event)
 * clears it again. Never one name in both slots: after a failed lookup, lwIP's SNTP asks DNS for the same name while
 * the failed request is being torn down, gets no answer, and is left with no timer. */
static void keep_servers(void)
{
#if CONFIG_LWIP_DHCP_GET_NTP_SRV && CONFIG_LWIP_SNTP_MAX_SERVERS > 1
    if (s_names_n && !esp_sntp_getservername(0) && !ip_addr_isany(esp_sntp_getserver(0)) &&
        !esp_sntp_getservername(1) && ip_addr_isany(esp_sntp_getserver(1))) {
        esp_sntp_setservername(1, s_names[s_name]);
    }
#endif
}

/* Without DHCP's server, our other name in slot 0 once this one has gone unanswered: SWITCH_US after SNTP starts, then
 * ROTATE_US a turn until one answers, and SYNC_DUE_US after its last answer. lwIP asks the new name at its next try,
 * which keeps its own pace: a lookup that fails fast never brings the next one sooner. */
static void rotate(int64_t now)
{
    int64_t wait = s_syncs_seen ? SYNC_DUE_US : s_turns ? ROTATE_US : SWITCH_US;
    const char *slot = esp_sntp_getservername(0);
    if (s_names_n < 2 || now - s_name_since < wait || !slot || strcmp(slot, s_names[s_name])) {
        return;   /* DHCP's server in slot 0, or our only name */
    }
    s_name ^= 1;
    s_name_since = now;
    s_turns++;
    esp_sntp_setservername(0, s_names[s_name]);
}

/* From esp_timer's task: the netif exists (Link has started Wi-Fi, so lwIP is up), then the station has an IP, then
 * SNTP has set the clock (rotate() meanwhile); after that keep_servers(), the server of each later sync and rotate(),
 * once a minute. */
static void clock_poll(void *arg)
{
    (void)arg;
    if (!s_sntp_ready) {
        s_sntp_ready = esp_netif_get_nr_of_ifs() > 0 && sntp_setup();
        if (!s_sntp_ready) {
            return;
        }
    }
    keep_servers();
    int64_t now = esp_timer_get_time();
    if (!s_sntp_started) {
        s_sntp_started = have_ip() && esp_netif_sntp_start() == ESP_OK;
        s_name_since = now;
    } else if (s_syncs != s_syncs_seen) {
        s_syncs_seen = s_syncs;
        s_name_since = now;
        note_server();
        if (!s_clock_logged) {
            s_clock_logged = true;
            log_clock_set();
            esp_timer_restart(s_poll, KEEP_US);
        }
    } else {
        rotate(now);
    }
}

/* ---- the API ---- */

void muse_home_clock_start(void)
{
    load_zone();
    const esp_timer_create_args_t args = { .callback = clock_poll, .name = "muse_clock" };
    if (esp_timer_create(&args, &s_poll) != ESP_OK || esp_timer_start_periodic(s_poll, POLL_US) != ESP_OK) {
        ESP_LOGE(TAG, "clock not started");
    }
}

int muse_home_clock_minutes(void)
{
    time_t t = time(NULL);
    struct tm tm;
    if (t < CLOCK_VALID_AFTER || !localtime_r(&t, &tm)) {
        return -1;
    }
    return tm.tm_hour * 60 + tm.tm_min;
}

bool muse_home_clock_command(const char *cmd, const char *value, char *res, size_t len)
{
    if (strcmp(cmd, "home.tz") != 0) {
        return false;
    }
    const char *tz = value ? value : "";
    const char *out = "ok";
    if (!tz_valid(tz)) {
        out = "error: not a POSIX TZ (e.g. <+04>-4)";
    } else if (save_zone(tz) != ESP_OK) {
        out = "error: not saved";
    } else {
        apply_zone(tz);
    }
    snprintf(res, len, "%s", out);
    return true;
}

int muse_home_clock_json(char *out, size_t len)
{
    char tz[TZ_MAX], server[SERVER_MAX], when[24] = "";
    portENTER_CRITICAL(&s_lock);
    memcpy(tz, s_tz, sizeof(tz));
    memcpy(server, s_server, sizeof(server));
    uint32_t syncs = s_syncs;
    portEXIT_CRITICAL(&s_lock);
    time_t t = time(NULL);
    struct tm tm;
    bool set = t >= CLOCK_VALID_AFTER && localtime_r(&t, &tm);
    if (set) {
        strftime(when, sizeof(when), "\"%Y-%m-%d %H:%M:%S\"", &tm);
    }
    return snprintf(out, len, "{\"set\":%s,\"time\":%s,\"tz\":\"%s\",\"syncs\":%u,\"ntp\":%s%s%s}",
                    set ? "true" : "false", set ? when : "null", tz, (unsigned)syncs, server[0] ? "\"" : "",
                    server[0] ? server : "null", server[0] ? "\"" : "");
}
