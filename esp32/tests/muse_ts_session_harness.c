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
 * components/muse_ts/muse_ts.c on the host: the Tailscale task's session decisions, one pass at a time
 * (ts_step), against a fake clock, a fake wall clock, an in-memory NVS, a fake Wi-Fi netif and a fake
 * MicroLink whose state each case sets. tests/test_muse_ts.py runs one case per test:
 * muse_ts_session_harness CASE.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The wall clock as muse_ts.c reads it: 1970, nobody has set it, until a case does (the home pages' SNTP). */
static time_t wall;

static time_t fake_time(time_t *t)
{
    if (t) {
        *t = wall;
    }
    return wall;
}
#define time(t) fake_time(t)

#include "muse_ts.c"   /* the task itself, statics and all */

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                                \
        }                                                                           \
    } while (0)

#define CHECK_STR(a, b)                                                                 \
    do {                                                                                \
        if (strcmp((a), (b)) != 0) {                                                    \
            fprintf(stderr, "%s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, (a), (b)); \
            exit(1);                                                                    \
        }                                                                               \
    } while (0)

static const char KEY[] = "tskey-auth-kAbCdEf1CNTRL-0123456789abcdefghijKLMNOPqrst";
static const char KEY2[] = "tskey-auth-kZyXwVu2CNTRL-9876543210zyxwvutsrqPONMLKjihg";

/* ---- the clock ---- */

static int64_t clock_us = 1000000;

int64_t esp_timer_get_time(void)
{
    return clock_us;
}

void vTaskDelay(TickType_t ticks)
{
    clock_us += (int64_t)ticks * 1000;
}

/* ---- the log: every line kept, so a case can look for one ---- */

static char logs[1 << 16];
static size_t logs_len;

void fake_log(const char *tag, const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fprintf(stderr, "%s: %s\n", tag, line);
    int n = snprintf(logs + logs_len, sizeof(logs) - logs_len, "%s: %s\n", tag, line);
    if (n > 0 && logs_len + (size_t)n < sizeof(logs)) {
        logs_len += (size_t)n;
    }
}

static bool logged(const char *text)
{
    return strstr(logs, text) != NULL;
}

static int times_logged(const char *text)
{
    int n = 0;
    for (const char *p = strstr(logs, text); p; p = strstr(p + 1, text)) {
        n++;
    }
    return n;
}

void esp_log_level_set(const char *tag, esp_log_level_t level)
{
    (void)tag;
    (void)level;
}

/* ---- NVS ---- */

enum { T_STR, T_U8, T_U32, T_BLOB };
static struct {
    bool used;
    char ns[16], key[16];
    int type;
    char str[256];
    uint32_t num;
    size_t len;
} nvs[32];
static char handles[8][16];
static int handle_count;
static int nvs_writes;

static int nvs_find(const char *ns, const char *key)
{
    CHECK(strlen(key) <= 15);
    for (int i = 0; i < 32; i++) {
        if (nvs[i].used && !strcmp(nvs[i].ns, ns) && !strcmp(nvs[i].key, key)) {
            return i;
        }
    }
    return -1;
}

static int nvs_take(const char *ns, const char *key, int type)
{
    int i = nvs_find(ns, key);
    for (int j = 0; i < 0 && j < 32; j++) {
        if (!nvs[j].used) {
            i = j;
        }
    }
    CHECK(i >= 0);
    nvs[i].used = true;
    snprintf(nvs[i].ns, sizeof(nvs[i].ns), "%s", ns);
    snprintf(nvs[i].key, sizeof(nvs[i].key), "%s", key);
    nvs[i].type = type;
    nvs_writes++;
    return i;
}

static bool ns_exists(const char *ns)
{
    for (int i = 0; i < 32; i++) {
        if (nvs[i].used && !strcmp(nvs[i].ns, ns)) {
            return true;
        }
    }
    return false;
}

static void ns_erase(const char *ns)
{
    for (int i = 0; i < 32; i++) {
        if (nvs[i].used && !strcmp(nvs[i].ns, ns)) {
            nvs[i].used = false;
        }
    }
}

static const char *ns_of(nvs_handle_t h)
{
    CHECK(h >= 1 && (int)h <= handle_count);
    return handles[h - 1];
}

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle)
{
    if (mode == NVS_READONLY && !ns_exists(name)) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    CHECK(handle_count < 8 || !strcmp(handles[7], name));
    for (int i = 0; i < handle_count; i++) {
        if (!strcmp(handles[i], name)) {
            *handle = (nvs_handle_t)(i + 1);
            return ESP_OK;
        }
    }
    snprintf(handles[handle_count], sizeof(handles[0]), "%s", name);
    *handle = (nvs_handle_t)++handle_count;
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle)
{
    (void)ns_of(handle);
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    (void)ns_of(handle);
    return ESP_OK;
}

esp_err_t nvs_erase_all(nvs_handle_t handle)
{
    ns_erase(ns_of(handle));
    nvs_writes++;
    return ESP_OK;
}

esp_err_t nvs_get_str(nvs_handle_t handle, const char *key, char *out, size_t *length)
{
    int i = nvs_find(ns_of(handle), key);
    if (i < 0) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (nvs[i].type != T_STR || strlen(nvs[i].str) >= *length) {
        return ESP_FAIL;
    }
    strcpy(out, nvs[i].str);
    return ESP_OK;
}

esp_err_t nvs_set_str(nvs_handle_t handle, const char *key, const char *value)
{
    int i = nvs_take(ns_of(handle), key, T_STR);
    snprintf(nvs[i].str, sizeof(nvs[i].str), "%s", value);
    return ESP_OK;
}

static esp_err_t get_num(nvs_handle_t handle, const char *key, int type, uint32_t *out)
{
    int i = nvs_find(ns_of(handle), key);
    if (i < 0) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (nvs[i].type != type) {
        return ESP_FAIL;
    }
    *out = nvs[i].num;
    return ESP_OK;
}

esp_err_t nvs_get_u8(nvs_handle_t handle, const char *key, uint8_t *out)
{
    uint32_t v = 0;
    esp_err_t err = get_num(handle, key, T_U8, &v);
    if (err == ESP_OK) {
        *out = (uint8_t)v;
    }
    return err;
}

esp_err_t nvs_set_u8(nvs_handle_t handle, const char *key, uint8_t value)
{
    nvs[nvs_take(ns_of(handle), key, T_U8)].num = value;
    return ESP_OK;
}

esp_err_t nvs_get_u32(nvs_handle_t handle, const char *key, uint32_t *out)
{
    return get_num(handle, key, T_U32, out);
}

esp_err_t nvs_set_u32(nvs_handle_t handle, const char *key, uint32_t value)
{
    nvs[nvs_take(ns_of(handle), key, T_U32)].num = value;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out, size_t *length)
{
    int i = nvs_find(ns_of(handle), key);
    if (i < 0) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    CHECK(out == NULL);   /* muse_ts only asks for the length */
    *length = nvs[i].len;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length)
{
    (void)value;
    nvs[nvs_take(ns_of(handle), key, T_BLOB)].len = length;
    return ESP_OK;
}

esp_err_t nvs_get_stats(const char *part_name, nvs_stats_t *stats)
{
    (void)part_name;
    stats->total_entries = 1512;
    stats->available_entries = 1400;
    return ESP_OK;
}

static void put_str(const char *key, const char *value)
{
    nvs_handle_t h;
    nvs_open(TS_NVS_NS, NVS_READWRITE, &h);
    nvs_set_str(h, key, value);
}

static void put_u8(const char *key, uint8_t value)
{
    nvs_handle_t h;
    nvs_open(TS_NVS_NS, NVS_READWRITE, &h);
    nvs_set_u8(h, key, value);
}

static int stored_u8(const char *key)
{
    int i = nvs_find(TS_NVS_NS, key);
    return i >= 0 && nvs[i].type == T_U8 ? (int)nvs[i].num : -1;
}

static int64_t stored_u32(const char *key)
{
    int i = nvs_find(TS_NVS_NS, key);
    return i >= 0 && nvs[i].type == T_U32 ? (int64_t)nvs[i].num : -1;
}

static const char *stored_str(const char *key)
{
    int i = nvs_find(TS_NVS_NS, key);
    return i >= 0 && nvs[i].type == T_STR ? nvs[i].str : NULL;
}

/* ---- MicroLink ---- */

static struct {
    int inits, starts, destroys, rebinds, factory_resets;
    char auth_key[TS_AUTHKEY_MAX];   /* what the last session was given */
    microlink_config_t cfg;
    bool tasks_alive;                /* its four tasks */
    bool tasks_stuck;                /* they don't end when asked */
    bool save_fails;                 /* it can't keep its node key in NVS */
    microlink_t *last;
    uint32_t ha_ip;                  /* a peer in the netmap: Home Assistant, named "homeassistant" */
    uint16_t ha_region;              /* its home DERP region there */
    bool ha_slotless;                /* not among the peers MicroLink holds (a tailnet bigger than its table) */
    bool ha_online, ha_direct;
    uint32_t prio_ip;                /* the priority peer muse_ml_set_priority() was last given, */
    char prio_name[64];
    int prio_sets;                   /* how many times, */
    int prio_sets_at_start;          /* and how many before the last microlink_start() */
    bool wg_ready;                   /* the session's ML_EVT_WG_READY: it started its WireGuard netif */
    bool wg_up;                      /* that netif is up in lwIP (muse_ts_lwip_tunnel_up()) */
    int locks;                       /* lwIP's core lock, held now */
    uint32_t dropped;                /* the route guard's count */
    int aborts;                      /* muse_ts_lwip_abort() calls, and the address of the last */
    uint32_t aborted_ip;
} ml;

microlink_t *microlink_init(const microlink_config_t *config)
{
    ml.inits++;
    microlink_t *m = calloc(1, sizeof(*m));
    CHECK(m);
    m->config = *config;
    m->state = ML_STATE_IDLE;
    ml.cfg = *config;
    ml.wg_ready = ml.wg_up = false;   /* a new session's: its netif comes once it has registered */
    snprintf(ml.auth_key, sizeof(ml.auth_key), "%s", config->auth_key ? config->auth_key : "(null)");
    if (!ml.save_fails && nvs_find(TS_ML_NVS_NS, TS_ML_NODE_KEY) < 0) {
        nvs_handle_t h;
        nvs_open(TS_ML_NVS_NS, NVS_READWRITE, &h);
        nvs_set_blob(h, TS_ML_NODE_KEY, "k", 32);
    }
    ml.last = m;
    return m;
}

esp_err_t microlink_start(microlink_t *m)
{
    ml.starts++;
    ml.prio_sets_at_start = ml.prio_sets;
    ml.tasks_alive = true;
    m->state = ML_STATE_CONNECTING;
    return ESP_OK;
}

/* As MicroLink has it: a name's address comes from the netmap (netmap()), not from the app. */
void muse_ml_set_priority(microlink_t *m, uint32_t ip, const char *name)
{
    CHECK(m && name);
    ml.prio_sets++;
    snprintf(ml.prio_name, sizeof(ml.prio_name), "%s", name);
    ml.prio_ip = name[0] ? 0 : ip;
    m->config.priority_peer_ip = ml.prio_ip;
}

/* MicroLink's coord task reading the netmap, as each pass of the task begins: Home Assistant's node is found
 * by the priority peer's address or name among all the netmap's peers, whether it holds a WireGuard slot or
 * not, and a name's address becomes the priority peer's. */
static void netmap(void)
{
    if (!s_ml) {
        return;
    }
    bool found = ml.ha_ip && (ml.prio_name[0] ? !strcmp(ml.prio_name, "homeassistant")
                                              : ml.prio_ip == ml.ha_ip);
    s_ml->muse_prio_known = found;
    s_ml->muse_prio_region = found ? ml.ha_region : 0;
    if (found && ml.prio_name[0]) {
        s_ml->config.priority_peer_ip = ml.ha_ip;
    }
}

EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t bits)
{
    (void)group;
    if ((bits & ML_EVT_SHUTDOWN_REQUEST) && !ml.tasks_stuck) {
        ml.tasks_alive = false;
        ml.wg_up = false;   /* its WireGuard task takes the netif down and out as it ends */
    }
    return bits;
}

EventBits_t xEventGroupGetBits(EventGroupHandle_t group)
{
    (void)group;
    return ml.wg_ready ? ML_EVT_WG_READY : 0;
}

/* ---- lwIP: its core lock and the route guard (lwip/muse_ts_lwip_hooks.c) ---- */

bool ml_lwip_lock(void)
{
    CHECK(ml.locks == 0);
    ml.locks++;
    return true;
}

void ml_lwip_unlock(bool acquired)
{
    CHECK(acquired && ml.locks == 1);
    ml.locks--;
}

bool muse_ts_lwip_tunnel_up(void)
{
    CHECK(ml.locks == 1);   /* it walks lwIP's netif list */
    return ml.wg_up;
}

uint32_t muse_ts_lwip_dropped(void)
{
    return ml.dropped;
}

static bool guard_armed;   /* what the task told lwIP's tailnet hooks */

void muse_ts_lwip_set_armed(bool armed)
{
    guard_armed = armed;
}

bool muse_ts_lwip_tunnel_name(char *out, size_t len)
{
    CHECK(ml.locks == 1);
    if (!ml.wg_up) {
        return false;
    }
    snprintf(out, len, "wg3");
    return true;
}

int muse_ts_lwip_abort(uint32_t ip)
{
    CHECK(ml.locks == 1);   /* it walks lwIP's connections */
    ml.aborts++;
    ml.aborted_ip = ip;
    return 2;               /* the session and a probe, say */
}

TaskHandle_t xTaskGetHandle(const char *name)
{
    for (size_t i = 0; i < sizeof(ML_TASKS) / sizeof(ML_TASKS[0]); i++) {
        if (!strcmp(name, ML_TASKS[i])) {
            return ml.tasks_alive ? (TaskHandle_t)&ml : NULL;
        }
    }
    return NULL;
}

void microlink_destroy(microlink_t *m)
{
    CHECK(!ml.tasks_alive || m->state == ML_STATE_IDLE);   /* never under running tasks */
    ml.destroys++;
    if (m == ml.last) {
        ml.last = NULL;
    }
    free(m);
}

microlink_state_t microlink_get_state(const microlink_t *m)
{
    return m->state;
}

uint32_t microlink_get_vpn_ip(const microlink_t *m)
{
    return m->vpn_ip;
}

int microlink_get_peer_count(const microlink_t *m)
{
    (void)m;
    return ml.ha_ip && !ml.ha_slotless ? 1 : 0;
}

const char *microlink_get_self_name(const microlink_t *m)
{
    (void)m;
    return "muse-p4-86-a1b2c3.tail1234.ts.net";
}

int64_t microlink_get_key_expiry(const microlink_t *m)
{
    (void)m;
    return 0;
}

esp_err_t microlink_get_peer_info(const microlink_t *m, int index, microlink_peer_info_t *info)
{
    (void)m;
    if (index != 0 || !ml.ha_ip || ml.ha_slotless) {
        return ESP_ERR_NOT_FOUND;
    }
    memset(info, 0, sizeof(*info));
    info->vpn_ip = ml.ha_ip;
    info->online = ml.ha_online;
    info->direct_path = ml.ha_direct;
    return ESP_OK;
}

esp_err_t microlink_rebind(microlink_t *m)
{
    (void)m;
    ml.rebinds++;
    return ESP_OK;
}

esp_err_t microlink_factory_reset(void)
{
    CHECK(!ml.tasks_alive);   /* its tasks write that NVS */
    ml.factory_resets++;
    ns_erase(TS_ML_NVS_NS);
    ns_erase("ml_peers");
    return ESP_OK;
}

/* ---- FreeRTOS, events, Wi-Fi and the rest ---- */

static uint32_t pending;

BaseType_t xTaskNotify(TaskHandle_t task, uint32_t value, eNotifyAction action)
{
    CHECK(task == s_task && action == eSetBits);
    pending |= value;
    return pdPASS;
}

BaseType_t xTaskNotifyWait(uint32_t clear_on_entry, uint32_t clear_on_exit, uint32_t *value, TickType_t wait)
{
    (void)clear_on_entry;
    (void)clear_on_exit;
    (void)wait;
    *value = pending;
    pending = 0;
    return pdTRUE;
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                                   UBaseType_t prio, TaskHandle_t *handle, BaseType_t core)
{
    (void)fn;
    (void)name;
    (void)stack;
    (void)arg;
    (void)prio;
    (void)handle;
    (void)core;
    return pdFAIL;   /* the cases drive ts_step() themselves */
}

UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t task)
{
    (void)task;
    return 1000;
}

esp_event_base_t IP_EVENT = "IP_EVENT";

esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id, esp_event_handler_t handler,
                                              void *arg, esp_event_handler_instance_t *instance)
{
    (void)base;
    (void)id;
    (void)handler;
    (void)arg;
    (void)instance;
    return ESP_OK;
}

static uint32_t wifi_ip;   /* 0: Wi-Fi has no address */

esp_netif_t *esp_netif_get_handle_from_ifkey(const char *if_key)
{
    return !strcmp(if_key, "WIFI_STA_DEF") ? (esp_netif_t *)&wifi_ip : NULL;
}

esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *ip_info)
{
    CHECK(netif == (esp_netif_t *)&wifi_ip);
    memset(ip_info, 0, sizeof(*ip_info));
    ip_info->ip.addr = wifi_ip;
    return ESP_OK;
}

esp_err_t esp_efuse_mac_get_default(uint8_t *mac)
{
    static const uint8_t m[6] = { 0x10, 0x20, 0x30, 0xa1, 0xb2, 0xc3 };
    memcpy(mac, m, sizeof(m));
    return ESP_OK;
}

const esp_app_desc_t *esp_app_get_description(void)
{
    static const esp_app_desc_t d = { .version = "test" };
    return &d;
}

size_t heap_caps_get_free_size(int caps)
{
    return caps == MALLOC_CAP_INTERNAL ? 120000 : 20000000;
}

size_t heap_caps_get_minimum_free_size(int caps)
{
    return caps == MALLOC_CAP_INTERNAL ? 100000 : 19000000;
}

size_t heap_caps_get_largest_free_block(int caps)
{
    (void)caps;
    return 60000;
}

/* ---- the WireGuard timestamps' floor ---- */

static uint64_t floor_given;   /* what the task handed the timestamps */
static uint64_t wg_now;        /* the timestamps' clock, Unix seconds (0: not set) */

void wireguard_platform_set_time_floor(uint64_t unix_seconds)
{
    floor_given = unix_seconds;
}

uint64_t wireguard_platform_time_now(void)
{
    return wg_now;
}

/* ---- driving it ---- */

static int ha_calls;

static void on_ha(void *arg)
{
    CHECK(arg == &ha_calls);
    ha_calls++;
}

static void boot(void)
{
    s_task = (TaskHandle_t)&pending;
    muse_ts_set_ha_listener(on_ha, &ha_calls);
    ts_init();
}

/* One pass of the task, the netmap as MicroLink last read it, then a second goes by. */
static void step(void)
{
    uint32_t bits = pending;
    pending = 0;
    netmap();
    ts_step(bits);
    clock_us += 1000000;
}

static void run(int seconds)
{
    for (int i = 0; i < seconds; i++) {
        step();
    }
}

static void wifi(bool up)
{
    wifi_ip = up ? 0x0A000002u : 0;
    ip_event_got_ip_t ev = { .ip_changed = true };
    on_ip_event(NULL, IP_EVENT, up ? IP_EVENT_STA_GOT_IP : IP_EVENT_STA_LOST_IP, up ? &ev : NULL);
}

static const char *command(const char *cmd, const char *value)
{
    static char res[56];
    CHECK(muse_ts_command(cmd, value, res, sizeof(res)));
    return res;
}

static const char *state(void)
{
    static char line[56];
    muse_ts_command("ts.status", "", line, sizeof(line));
    return line;
}

/* The running session connects: its address, its registration authorized, its WireGuard netif up. */
static void connect_session(void)
{
    CHECK(ml.last && s_ml == ml.last);
    ml.last->muse_reg = ML_REG_OK;
    ml.last->state = ML_STATE_CONNECTED;
    ml.last->vpn_ip = 0x64400102u;
    ml.wg_ready = ml.wg_up = true;
}

/* ---- cases ---- */

/* 0: the first join sends the key once and keeps the joined flag; later sessions go on the node key. */
static void first_join(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    wall = 1800000000;
    boot();
    step();
    CHECK(ml.starts == 0);                     /* no Wi-Fi yet */
    CHECK_STR(state(), "waiting for Wi-Fi");
    wifi(true);
    step();
    CHECK(ml.starts == 1);
    CHECK_STR(ml.auth_key, KEY);
    CHECK(ml.cfg.disco_heartbeat_ms == 5000);
    CHECK_STR(state(), "connecting");
    CHECK(stored_u8(TS_KEY_JOINED) == -1);
    connect_session();
    step();
    CHECK(stored_u8(TS_KEY_JOINED) == 1);
    CHECK(logged("on the tailnet: 100.x.y.z, 0 peers"));   /* the panel's own address masked */
    CHECK_STR(state(), "connected 100.64.1.2 - 0 peers");
    CHECK_STR(command("ts.name", "kitchen"), "ok");   /* a restart, on the node key */
    step();
    CHECK(ml.starts == 2 && ml.destroys == 1);
    CHECK_STR(ml.auth_key, "");
    CHECK_STR(ml.cfg.device_name, "kitchen");
    /* The key can go now: the panel stays on the tailnet. */
    CHECK_STR(command("ts.authkey", ""), "ok: cleared");
    step();
    CHECK(ml.starts == 2 && s_ml);
}

/* 1: connected with no tailnet address isn't joined; nor is a machine waiting for an admin's approval, which
 * MicroLink reports connected with an address all the same: it waits, session and all, and joins once a map
 * says it's approved. */
static void not_joined_yet(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    wall = 1800000000;
    boot();
    wifi(true);
    step();
    CHECK(ml.starts == 1);
    ml.last->state = ML_STATE_CONNECTED;   /* no address, no registration answer */
    run(3);
    CHECK(stored_u8(TS_KEY_JOINED) == -1);
    ml.last->state = ML_STATE_REGISTERING;
    ml.last->muse_reg = ML_REG_UNAPPROVED;
    step();
    CHECK_STR(state(), "waiting for approval");
    ml.last->state = ML_STATE_CONNECTED;   /* its map came: connected, with its address */
    ml.last->vpn_ip = 0x64400102u;
    run(30 * 60);                          /* it waits, session and all */
    CHECK(ml.starts == 1 && ml.destroys == 0);
    CHECK(stored_u8(TS_KEY_JOINED) == -1);
    CHECK_STR(state(), "waiting for approval 100.64.1.2 - 0 peers");
    CHECK(!logged("on the tailnet"));
    ml.last->muse_reg = ML_REG_OK;         /* approved: MicroLink read it in a map */
    step();
    CHECK(stored_u8(TS_KEY_JOINED) == 1);
    CHECK(logged("on the tailnet: 100.x.y.z, 0 peers"));
    CHECK_STR(state(), "connected 100.64.1.2 - 0 peers");
}

/* 2: a first join's key the server refuses isn't sent again until ts.authkey sets one. */
static void refused_first_key(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    wall = 1800000000;
    boot();
    wifi(true);
    step();
    CHECK(ml.starts == 1);
    ml.last->muse_reg = ML_REG_REFUSED;
    step();
    CHECK(!s_ml && ml.destroys == 1);
    CHECK(logged("refused the auth key"));
    CHECK_STR(state(), "auth key refused");
    run(59 * 60);
    CHECK(ml.starts == 1);
    CHECK_STR(state(), "auth key refused");
    run(61);                                   /* an hour on: one more try, in case it wasn't the key */
    CHECK(ml.starts == 2);
    CHECK_STR(ml.auth_key, KEY);
    CHECK(logged("trying the refused way again"));
    ml.last->muse_reg = ML_REG_REFUSED;
    step();
    CHECK(!s_ml);
    CHECK_STR(command("ts.authkey", KEY2), "ok: saved");
    step();
    CHECK(ml.starts == 3);
    CHECK_STR(ml.auth_key, KEY2);
    /* A login the server wants instead (AuthURL) counts the same. */
    ml.last->muse_reg = ML_REG_NEEDS_LOGIN;
    step();
    CHECK(!s_ml);
    run(10 * 60);
    CHECK(ml.starts == 3);
}

/* 3: a joined panel's node key turned down: its auth key next; that turned down too: nothing more. */
static void joined_node_key_refused(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    put_u8(TS_KEY_JOINED, 1);
    wall = 1800000000;
    boot();
    wifi(true);
    step();
    CHECK(ml.starts == 1);
    CHECK_STR(ml.auth_key, "");                /* joined: the node key alone */
    ml.last->muse_reg = ML_REG_NEEDS_LOGIN;    /* the machine was removed, or its key expired */
    step();
    CHECK(!s_ml);
    CHECK(logged("refused the node key"));
    run(4);
    CHECK(ml.starts == 1);                     /* a short pause first */
    run(2);
    CHECK(ml.starts == 2);
    CHECK_STR(ml.auth_key, KEY);
    ml.last->muse_reg = ML_REG_REFUSED;
    step();
    CHECK(!s_ml);
    CHECK_STR(state(), "auth key refused");
    run(59 * 60);
    CHECK(ml.starts == 2);
    CHECK(stored_u8(TS_KEY_JOINED) == 1);      /* still joined: only ts.forget clears it */
    run(61);                                   /* an hour on: the node key again first */
    CHECK(ml.starts == 3);
    CHECK_STR(ml.auth_key, "");
}

/* 4: joined, no key, the node key turned down: it waits for one. */
static void joined_without_key_refused(void)
{
    put_u8(TS_KEY_JOINED, 1);
    wall = 1800000000;
    boot();
    wifi(true);
    step();
    CHECK(ml.starts == 1);
    CHECK_STR(ml.auth_key, "");
    ml.last->muse_reg = ML_REG_REFUSED;
    step();
    CHECK(!s_ml && ml.destroys == 1);   /* not left to re-register every 30 s */
    CHECK_STR(state(), "node key refused");
    run(59 * 60);
    CHECK(ml.starts == 1);
    CHECK_STR(command("ts.authkey", KEY), "ok: saved");
    step();
    CHECK(ml.starts == 2);
    CHECK_STR(ml.auth_key, KEY);
}

/* 5: a joined panel that doesn't connect tries the other way after 2 minutes, then 4; time without
 * Wi-Fi doesn't count. */
static void switch_ways(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    put_u8(TS_KEY_JOINED, 1);
    wall = 1800000000;
    boot();
    wifi(true);
    step();
    CHECK(ml.starts == 1);
    CHECK_STR(ml.auth_key, "");
    run(118);
    CHECK(ml.starts == 1);
    run(4);
    CHECK(ml.starts == 2);
    CHECK_STR(ml.auth_key, KEY);
    CHECK(logged("joining again with the auth key"));
    wifi(false);
    run(10 * 60);                              /* Wi-Fi down: not the key's fault */
    CHECK(ml.starts == 2);
    wifi(true);
    step();
    CHECK(ml.rebinds >= 1);
    run(230);
    CHECK(ml.starts == 2);
    run(15);
    CHECK(ml.starts == 3);                     /* 4 minutes this time */
    CHECK_STR(ml.auth_key, "");
    connect_session();
    step();
    CHECK(s_switch_ms == SWITCH_MIN_MS);       /* a connection starts the count over */
}

/* 6: tasks that don't end keep their session's memory and hold off the next one until they do. */
static void stuck_tasks(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    wall = 1800000000;
    boot();
    wifi(true);
    step();
    CHECK(ml.starts == 1);
    ml.tasks_stuck = true;
    int64_t before = clock_us;
    CHECK_STR(command("ts.down", ""), "ok");
    step();
    CHECK(clock_us - before >= STOP_WAIT_MS * 1000LL);   /* it waited for them */
    CHECK(ml.destroys == 0 && s_stuck);
    CHECK_STR(state(), "stuck");
    CHECK_STR(command("ts.up", ""), "ok");
    run(60);
    CHECK(ml.starts == 1);
    ml.tasks_stuck = false;
    ml.tasks_alive = false;                    /* they end at last */
    step();
    CHECK(ml.destroys == 1 && !s_stuck);
    CHECK(logged("ended at last"));
    run(2);
    CHECK(ml.starts == 2);
}

/* 7: ts.forget wipes MicroLink's keys only once its tasks have ended, and nothing starts before. */
static void forget_waits(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    wall = 1800000000;
    boot();
    wifi(true);
    step();
    connect_session();
    step();
    CHECK(stored_u8(TS_KEY_JOINED) == 1);
    CHECK(nvs_find(TS_ML_NVS_NS, TS_ML_NODE_KEY) >= 0);
    ml.tasks_stuck = true;
    CHECK_STR(command("ts.forget", ""), "ok: leaving the tailnet");
    step();
    CHECK(s_stuck && ml.factory_resets == 0);
    run(60);
    CHECK(ml.factory_resets == 0 && ml.starts == 1);
    ml.tasks_stuck = false;
    ml.tasks_alive = false;
    step();
    CHECK(ml.factory_resets == 1);
    CHECK(nvs_find(TS_ML_NVS_NS, TS_ML_NODE_KEY) < 0);
    CHECK(stored_u8(TS_KEY_JOINED) == -1 || stored_u8(TS_KEY_JOINED) == 0);
    CHECK(logged("remove the old machine"));
    run(60);
    CHECK(ml.starts == 1);                     /* no key left */
    CHECK_STR(state(), "no auth key");
    CHECK(stored_str(TS_KEY_AUTHKEY) && !strcmp(stored_str(TS_KEY_AUTHKEY), ""));   /* a key seed stays out */
    /* Down, then forgotten: it stays down. */
    CHECK_STR(command("ts.authkey", KEY2), "ok: saved");
    step();
    CHECK(ml.starts == 2);
    CHECK_STR(command("ts.down", ""), "ok");
    step();
    CHECK(!s_ml);
    CHECK_STR(command("ts.forget", ""), "ok: leaving the tailnet");
    run(5);
    CHECK(ml.factory_resets == 2 && ml.starts == 2);
    CHECK_STR(state(), "off");
    CHECK(stored_u8(TS_KEY_EN) == 0);
}

/* 8: a node key MicroLink couldn't save: no registration (each start would be a new machine). */
static void unsaved_node_key(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    wall = 1800000000;
    ml.save_fails = true;
    boot();
    wifi(true);
    step();
    CHECK(ml.inits == 1 && ml.starts == 0 && ml.destroys == 1);
    CHECK(logged("couldn't save its node key"));
    CHECK_STR(state(), "node key not saved");
    run(4);
    CHECK(ml.inits == 1);
    run(2);
    CHECK(ml.inits == 2 && ml.starts == 0);    /* tried again after 5 s, then 10, 20 ... */
    ml.save_fails = false;
    run(11);
    CHECK(ml.inits == 3 && ml.starts == 1);
}

/* 9: the time floor: handed to the timestamps at the start, and kept ahead of them while a session
 * runs, one write about every ten minutes. */
static void time_floor_kept(void)
{
    nvs_handle_t h;
    nvs_open(TS_NVS_NS, NVS_READWRITE, &h);
    nvs_set_u32(h, TS_KEY_TFLOOR, 1800000000u);
    boot();
    CHECK(floor_given == 1800000000u);
    wg_now = 1800000000u;
    run(30 * 60);                              /* no session: nothing written */
    CHECK(stored_u32(TS_KEY_TFLOOR) == 1800000000u);
    put_str(TS_KEY_AUTHKEY, KEY);
    wall = 1800000000;
    wifi(true);
    CHECK_STR(command("ts.up", ""), "ok");
    step();
    CHECK(s_ml);
    CHECK(stored_u32(TS_KEY_TFLOOR) == 1800000000u + TS_FLOOR_AHEAD_S);
    int writes = nvs_writes;
    wg_now += TS_FLOOR_AHEAD_S / 2 - 1;
    step();
    CHECK(nvs_writes == writes);
    wg_now += 1;
    step();
    CHECK(stored_u32(TS_KEY_TFLOOR) == 1800000000u + TS_FLOOR_AHEAD_S / 2 + TS_FLOOR_AHEAD_S);
}

/* 10: no session before the clock is set, however long that takes (WireGuard would stamp its handshakes
 * with a time from before it): joined, a floor kept and all; the clock set, it joins on the next pass. */
static void clock_wait(void)
{
    nvs_handle_t h;
    nvs_open(TS_NVS_NS, NVS_READWRITE, &h);
    nvs_set_u32(h, TS_KEY_TFLOOR, 1800000000u);
    put_str(TS_KEY_AUTHKEY, KEY);
    put_u8(TS_KEY_JOINED, 1);
    wall = TS_CLOCK_SET_AFTER - 1;
    boot();
    wifi(true);
    step();
    CHECK(ml.starts == 0 && ml.inits == 0);
    CHECK_STR(state(), "waiting for the clock");
    run(3 * 60 * 60);
    CHECK(ml.starts == 0 && ml.inits == 0);
    CHECK_STR(state(), "waiting for the clock");
    char json[768];
    muse_ts_status_json(json, sizeof(json));
    CHECK(strstr(json, "\"clock\":false"));
    wall = TS_CLOCK_SET_AFTER;
    step();
    CHECK(ml.starts == 1);
    muse_ts_status_json(json, sizeof(json));
    CHECK(strstr(json, "\"clock\":true"));
    CHECK(!logged("clock set"));   /* the home pages' clock says so, not this task */
}

/* 11: Home Assistant's endpoint (ha.c's url_tailnet) from ts.ha at once; the tunnel to it while it's one
 * of the WireGuard netif's peers, the control connection or not; the listener on every change of either. */
static void home_assistant_url(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    put_str(TS_KEY_HA, "100.101.102.103:8123");
    wall = 1800000000;
    boot();
    char url[48] = "";
    CHECK(muse_ts_ha_tailnet_url(url, sizeof(url)));
    CHECK_STR(url, "http://100.101.102.103:8123");
    CHECK(ha_calls == 1 && muse_ts_ha_epoch() == 1);
    CHECK(!muse_ts_ha_url(url, sizeof(url)));
    wifi(true);
    step();
    /* MicroLink's priority peer by its address, before its tasks start. */
    CHECK(ml.prio_sets == 1 && ml.prio_sets_at_start == 1 && ml.prio_ip == 0x64656667u && !ml.prio_name[0]);
    CHECK(ml.last->config.priority_peer_ip == 0x64656667u);
    ml.ha_ip = 0x64656667u;
    ml.ha_online = true;
    ml.ha_direct = true;
    step();
    CHECK(!muse_ts_ha_url(url, sizeof(url)));   /* no tunnel yet */
    CHECK(ha_calls == 1);
    connect_session();
    step();
    CHECK(muse_ts_ha_url(url, sizeof(url)));
    CHECK_STR(url, "http://100.101.102.103:8123");
    CHECK(ha_calls == 2 && muse_ts_ha_epoch() == 2);
    CHECK(!logged("100.101.102.103"));          /* never the address in the log */
    char json[768];
    muse_ts_status_json(json, sizeof(json));    /* nor in @ts: what's known of it */
    CHECK(strstr(json, "\"ha\":{\"set\":true,\"address\":true,\"resolved\":true,\"peer\":\"direct\","
                       "\"endpoint\":true,\"reachable\":true,\"region\":0}"));
    CHECK(!strstr(json, "100.101.102.103"));
    run(5);
    CHECK(ha_calls == 2);
    ml.last->state = ML_STATE_RECONNECTING;     /* the control connection lost, WireGuard carrying on */
    run(5);
    CHECK(muse_ts_ha_url(url, sizeof(url)) && ha_calls == 2);
    ml.last->peers[0].wg_peer_index = -1;       /* no longer one of the WireGuard netif's peers */
    step();
    CHECK(!muse_ts_ha_url(url, sizeof(url)) && ha_calls == 3);
    CHECK(muse_ts_ha_tailnet_url(url, sizeof(url)));
    ml.last->peers[0].wg_peer_index = 0;
    step();
    CHECK(muse_ts_ha_url(url, sizeof(url)) && ha_calls == 4);
    CHECK_STR(command("ts.down", ""), "ok");
    step();
    CHECK(!muse_ts_ha_url(url, sizeof(url)));
    CHECK(ha_calls == 5 && muse_ts_ha_epoch() == 5);
    CHECK(muse_ts_ha_tailnet_url(url, sizeof(url)));   /* the endpoint stays with ts.ha */
    CHECK_STR(command("ts.ha", ""), "ok: none");
    step();
    CHECK(!muse_ts_ha_tailnet_url(url, sizeof(url)) && ha_calls == 6);
}

/* 12: the tunnel counts only while the session's WireGuard netif is up, as lwIP has it now: not while it
 * joins, not when MicroLink carries on without one, not once it's set down (before the task's next pass);
 * its lwIP name for binding; aborts by the endpoint's address alone, under lwIP's lock. */
static void url_needs_the_tunnel(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    put_str(TS_KEY_HA, "100.101.102.103:8123");
    wall = 1800000000;
    boot();
    wifi(true);
    step();
    ml.ha_ip = 0x64656667u;
    ml.ha_online = true;
    char url[48] = "", name[8] = "";
    CHECK(!muse_ts_ha_url(url, sizeof(url)) && !muse_ts_tunnel_ifname(name, sizeof(name)));   /* joining */
    connect_session();
    ml.wg_ready = ml.wg_up = false;                                  /* wg_init_interface() failed */
    step();
    CHECK(microlink_get_state(s_ml) == ML_STATE_CONNECTED);
    CHECK(!muse_ts_ha_url(url, sizeof(url)) && !muse_ts_tunnel_ifname(name, sizeof(name)));
    int calls = ha_calls;
    ml.wg_ready = true;                                              /* started, but not up in lwIP */
    step();
    CHECK(!muse_ts_ha_url(url, sizeof(url)) && ha_calls == calls);
    ml.wg_up = true;
    step();
    CHECK(muse_ts_ha_url(url, sizeof(url)) && ha_calls == calls + 1);
    CHECK(muse_ts_tunnel_ifname(name, sizeof(name)));
    CHECK_STR(name, "wg3");
    ml.wg_up = false;                                                /* set down: a stop on its way */
    CHECK(!muse_ts_ha_url(url, sizeof(url)) && !muse_ts_tunnel_ifname(name, sizeof(name)));
    step();
    CHECK(ha_calls == calls + 2);
    CHECK(muse_ts_abort("http://100.101.102.103:8123") == 2 && ml.aborted_ip == 0x64656667u);
    CHECK(muse_ts_abort("http://192.168.1.10:8123") == 0 && muse_ts_abort("") == 0 && muse_ts_abort(NULL) == 0);
    CHECK(ml.aborts == 1);
    CHECK(ml.locks == 0);
}

/* 15: a ts.ha name: no endpoint until it resolves in the netmap, then that address, kept while the tunnel
 * goes; a new address when it resolves to another; none after another ts.ha. */
static void home_assistant_name(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    put_str(TS_KEY_HA, "homeassistant:8123");
    wall = 1800000000;
    boot();
    char url[48] = "";
    CHECK(!muse_ts_ha_tailnet_url(url, sizeof(url)) && ha_calls == 0);
    wifi(true);
    step();
    connect_session();
    step();
    CHECK(!muse_ts_ha_tailnet_url(url, sizeof(url)));   /* not in the netmap yet */
    char json[768];
    muse_ts_status_json(json, sizeof(json));
    CHECK(strstr(json, "\"ha\":{\"set\":true,\"address\":false,\"resolved\":false,\"peer\":\"absent\","
                       "\"endpoint\":false,\"reachable\":false,\"region\":0}"));
    CHECK(!strstr(json, "homeassistant"));
    ml.ha_ip = 0x64656667u;
    ml.ha_online = true;
    step();
    CHECK(muse_ts_ha_tailnet_url(url, sizeof(url)));
    CHECK_STR(url, "http://100.101.102.103:8123");
    CHECK(muse_ts_ha_url(url, sizeof(url)) && ha_calls == 1);   /* both at once: one call */
    CHECK(ml.last->config.priority_peer_ip == 0x64656667u);
    ml.wg_up = false;
    step();
    CHECK(!muse_ts_ha_url(url, sizeof(url)) && ha_calls == 2);
    CHECK(muse_ts_ha_tailnet_url(url, sizeof(url)));
    CHECK_STR(url, "http://100.101.102.103:8123");
    ml.wg_up = true;
    ml.ha_ip = 0x64400001u;                              /* it resolves to another address now */
    step();
    CHECK(muse_ts_ha_tailnet_url(url, sizeof(url)));
    CHECK_STR(url, "http://100.64.0.1:8123");
    CHECK(ha_calls == 3);
    CHECK_STR(command("ts.ha", "ha-kitchen"), "ok: saved");
    step();
    CHECK(!muse_ts_ha_tailnet_url(url, sizeof(url)) && ha_calls == 4);
}

/* 18: ts.ha is MicroLink's priority peer, by name or by address: given before its tasks start, and again,
 * without a restart, whenever ts.ha changes (never for another setting). A name's address is the one MicroLink
 * found in the netmap, among all its peers: an endpoint at once, even while Home Assistant holds no WireGuard
 * slot (no tunnel to it until it does), and the task never writes MicroLink's priority address itself. */
static void priority_peer_from_the_netmap(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    put_str(TS_KEY_HA, "homeassistant");
    wall = 1800000000;
    boot();
    wifi(true);
    step();
    CHECK(ml.starts == 1 && ml.prio_sets == 1 && ml.prio_sets_at_start == 1);
    CHECK_STR(ml.prio_name, "homeassistant");
    CHECK(ml.prio_ip == 0 && ml.last->config.priority_peer_ip == 0);
    connect_session();
    ml.ha_ip = 0x64656667u;    /* in the netmap, past the peers MicroLink holds */
    ml.ha_slotless = true;
    ml.ha_online = true;
    step();
    char url[48] = "", json[768];
    CHECK(muse_ts_ha_tailnet_url(url, sizeof(url)));
    CHECK_STR(url, "http://100.101.102.103:8123");
    CHECK(!muse_ts_ha_url(url, sizeof(url)));
    muse_ts_status_json(json, sizeof(json));
    CHECK(strstr(json, "\"resolved\":true,\"peer\":\"absent\",\"endpoint\":true,\"reachable\":false"));
    ml.ha_slotless = false;    /* MicroLink made room for its priority peer */
    step();
    CHECK(muse_ts_ha_url(url, sizeof(url)));
    CHECK(ml.last->config.priority_peer_ip == 0x64656667u);
    int sets = ml.prio_sets;
    CHECK_STR(command("ts.up", ""), "ok");                 /* another setting: ts.ha as it was */
    CHECK_STR(command("ts.ha", "homeassistant"), "ok: saved");
    run(3);
    CHECK(ml.prio_sets == sets);
    CHECK_STR(command("ts.ha", "100.101.102.103"), "ok: saved");   /* by address now */
    step();
    CHECK(ml.prio_sets == sets + 1 && ml.prio_ip == 0x64656667u && !ml.prio_name[0]);
    CHECK_STR(command("ts.ha", "ha-kitchen"), "ok: saved");        /* a name the netmap doesn't have */
    step();
    CHECK(ml.prio_sets == sets + 2);
    CHECK_STR(ml.prio_name, "ha-kitchen");
    CHECK(ml.last->config.priority_peer_ip == 0 && !muse_ts_ha_tailnet_url(url, sizeof(url)));
    CHECK_STR(command("ts.ha", ""), "ok: none");
    step();
    CHECK(ml.prio_sets == sets + 3 && ml.prio_ip == 0 && !ml.prio_name[0]);
    CHECK(ml.starts == 1 && ml.destroys == 0);            /* never a restart for it */
}

/* 19: the relay: each DERP region it connects to is logged once it's there, saying whether it's Home
 * Assistant's (MicroLink's home follows the priority peer's region), and only once per region a session; @ts
 * has Home Assistant's region. */
static void relay_follows_home_assistant(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    put_str(TS_KEY_HA, "homeassistant:8123");
    wall = 1800000000;
    boot();
    wifi(true);
    step();
    connect_session();
    microlink_t *m = s_ml;
    m->derp_region_count = 2;
    m->derp_regions[0] = (ml_derp_region_t){ .region_id = 23, .code = "dbi" };
    m->derp_regions[1] = (ml_derp_region_t){ .region_id = 3, .code = "sin" };
    m->derp_home_region = 23;  /* the nearest, Home Assistant not in the netmap yet */
    step();
    CHECK(!logged("relay:"));  /* not before the relay is there */
    m->muse_derp_region = 23;
    step();
    CHECK(logged("relay: DERP region 23 (dbi), the nearest"));
    ml.ha_ip = 0x64656667u;
    ml.ha_online = true;
    ml.ha_region = 3;
    step();
    char json[768];
    muse_ts_status_json(json, sizeof(json));
    CHECK(strstr(json, "\"derp\":{\"region\":23,\"code\":\"dbi\"}"));
    CHECK(strstr(json, "\"reachable\":true,\"region\":3}"));
    m->derp_home_region = 3;   /* MicroLink follows it: the home first, */
    step();
    CHECK(!logged("relay: DERP region 3"));
    m->muse_derp_region = 0;   /* then the relay, */
    step();
    m->muse_derp_region = 3;
    step();
    CHECK(logged("relay: DERP region 3 (sin), Home Assistant's"));
    muse_ts_status_json(json, sizeof(json));
    CHECK(strstr(json, "\"derp\":{\"region\":3,\"code\":\"sin\"}"));
    m->muse_derp_region = 0;   /* a reconnect to the same region: nothing new to say */
    run(2);
    m->muse_derp_region = 3;
    run(2);
    CHECK(times_logged("relay: DERP region") == 2);
    CHECK_STR(command("ts.name", "kitchen"), "ok");       /* a new session says where its relay is */
    step();
    CHECK(ml.starts == 2 && ml.destroys == 1);
    connect_session();
    s_ml->derp_region_count = 1;
    s_ml->derp_regions[0] = (ml_derp_region_t){ .region_id = 3, .code = "sin" };
    s_ml->derp_home_region = s_ml->muse_derp_region = 3;
    step();
    CHECK(times_logged("relay: DERP region 3 (sin), Home Assistant's") == 2);
    CHECK(!logged("100.101.102.103"));
}

/* 13: a joined panel's session that has connected and lost its control connection (RECONNECTING, the
 * tunnel still carrying Home Assistant) is left to reconnect, however long; a refusal on the way back
 * still stops it. */
static void connected_session_kept(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    put_u8(TS_KEY_JOINED, 1);
    wall = 1800000000;
    boot();
    wifi(true);
    step();
    CHECK(ml.starts == 1);
    connect_session();
    step();
    ml.last->state = ML_STATE_RECONNECTING;   /* the control server is out of reach */
    run(3 * 60 * 60);
    CHECK(ml.starts == 1 && ml.destroys == 0);
    CHECK(!logged("joining again"));
    CHECK_STR(state(), "reconnecting 100.64.1.2 - 0 peers");
    ml.last->muse_reg = ML_REG_NEEDS_LOGIN;   /* back, and the machine was removed */
    step();
    CHECK(!s_ml && ml.destroys == 1);
    CHECK(logged("refused the node key"));
}

/* 14: an expired node key says so: the auth key gets a try, then only a new machine (ts.forget, then a
 * key) helps; a joined panel without a key says so at once. */
static void node_key_expired(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    put_u8(TS_KEY_JOINED, 1);
    wall = 1800000000;
    boot();
    wifi(true);
    step();
    CHECK(ml.starts == 1);
    CHECK_STR(ml.auth_key, "");                /* joined: the node key alone */
    ml.last->muse_reg = ML_REG_NODE_EXPIRED;
    step();
    CHECK(!s_ml);
    CHECK(logged("node key has expired: ts.forget, then ts.authkey"));
    run(6);
    CHECK(ml.starts == 2);
    CHECK_STR(ml.auth_key, KEY);               /* the auth key may bring it back */
    ml.last->muse_reg = ML_REG_NODE_EXPIRED;
    step();
    CHECK(!s_ml);
    CHECK_STR(state(), "node key expired");
    run(30 * 60);
    CHECK(ml.starts == 2);
    CHECK_STR(state(), "node key expired");
    CHECK_STR(command("ts.forget", ""), "ok: leaving the tailnet");
    step();
    CHECK(ml.factory_resets == 1);
    CHECK_STR(state(), "no auth key");
    CHECK_STR(command("ts.authkey", KEY2), "ok: saved");
    step();
    CHECK(ml.starts == 3);
    CHECK_STR(ml.auth_key, KEY2);              /* new node keys: a new machine */
    connect_session();
    step();
    CHECK(stored_u8(TS_KEY_JOINED) == 1);
    CHECK_STR(command("ts.authkey", ""), "ok: cleared");
    step();
    CHECK(ml.starts == 4);
    CHECK_STR(ml.auth_key, "");
    ml.last->state = ML_STATE_REGISTERING;
    ml.last->muse_reg = ML_REG_NODE_EXPIRED;
    step();
    CHECK(!s_ml);
    CHECK_STR(state(), "node key expired");
}

/* 16: a joined panel whose session comes back waiting for approval (an admin took it back) waits, however
 * long: it isn't switched to the other way after two minutes. */
static void joined_waits_for_approval(void)
{
    put_str(TS_KEY_AUTHKEY, KEY);
    put_u8(TS_KEY_JOINED, 1);
    wall = 1800000000;
    boot();
    wifi(true);
    step();
    CHECK(ml.starts == 1);
    ml.last->muse_reg = ML_REG_UNAPPROVED;
    run(60 * 60);
    CHECK(ml.starts == 1 && ml.destroys == 0 && !logged("joining again"));
    CHECK_STR(state(), "waiting for approval");
}

/* 17: lwIP's tailnet hooks hold 100.64.0.0/10 only while a session can run, and until a stopping one has gone:
 * not on a panel that was never set up, nor after ts.down or ts.forget. */
static void guard_follows_the_settings(void)
{
    wall = 1800000000;
    boot();
    CHECK(!guard_armed);                       /* no key, never joined */
    wifi(true);
    step();
    CHECK(!guard_armed);
    CHECK_STR(command("ts.authkey", KEY), "ok: saved");
    step();
    CHECK(guard_armed && s_ml);
    connect_session();
    step();
    ml.tasks_stuck = true;
    CHECK_STR(command("ts.down", ""), "ok");
    step();
    CHECK(!s_ml && s_stuck && guard_armed);    /* down, but its tasks haven't ended: still held */
    ml.tasks_stuck = false;
    ml.tasks_alive = false;
    step();
    CHECK(!s_stuck && !guard_armed);
    CHECK_STR(command("ts.authkey", ""), "ok: cleared");
    CHECK_STR(command("ts.up", ""), "ok");
    step();
    CHECK(guard_armed && s_ml);                /* joined: its node key carries a session */
    CHECK_STR(command("ts.forget", ""), "ok: leaving the tailnet");
    step();
    CHECK(!s_ml && !guard_armed);              /* left the tailnet, no key */
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        return 2;
    }
    switch (atoi(argv[1])) {
    case 0: first_join(); break;
    case 1: not_joined_yet(); break;
    case 2: refused_first_key(); break;
    case 3: joined_node_key_refused(); break;
    case 4: joined_without_key_refused(); break;
    case 5: switch_ways(); break;
    case 6: stuck_tasks(); break;
    case 7: forget_waits(); break;
    case 8: unsaved_node_key(); break;
    case 9: time_floor_kept(); break;
    case 10: clock_wait(); break;
    case 11: home_assistant_url(); break;
    case 12: url_needs_the_tunnel(); break;
    case 13: connected_session_kept(); break;
    case 14: node_key_expired(); break;
    case 15: home_assistant_name(); break;
    case 16: joined_waits_for_approval(); break;
    case 17: guard_follows_the_settings(); break;
    case 18: priority_peer_from_the_netmap(); break;
    case 19: relay_follows_home_assistant(); break;
    default: return 2;
    }
    CHECK(!logged("100.64.1.2"));   /* never the panel's own tailnet address in the log */
    for (size_t i = 0; i + 8 <= sizeof(KEY) - 1; i++) {   /* no piece of a key in any log line */
        char piece[9];
        memcpy(piece, KEY + i, 8);
        piece[8] = '\0';
        CHECK(!strstr(logs, piece));
        memcpy(piece, KEY2 + i, 8);
        CHECK(!strstr(logs, piece));
    }
    return 0;
}
