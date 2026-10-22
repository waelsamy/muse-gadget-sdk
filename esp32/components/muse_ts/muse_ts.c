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
 * Tailscale on the 86 panel (muse_ts.h): one task, "muse_ts", owns the MicroLink session. It starts
 * one once the panel is on, has an auth key (or has joined) and an IP, and the clock is set (the home
 * pages' SNTP, components/muse_home/muse_home_clock.c), rebinds it when Wi-Fi comes back, and stops it
 * for ts.down, a new key or name, and ts.forget. The setup commands (ts_config.c) only save and nudge
 * the task, and status readers get a copy the task refreshes every second, so nothing else ever waits
 * on MicroLink.
 *
 * The auth key goes to Tailscale until the panel has joined (TS_KEY_JOINED), and after that only when
 * ts.authkey sets a new one or the node key alone doesn't connect: an auth key expires (90 days at
 * most), the node's own key doesn't have to, so a stale key sent on every boot could keep the panel off.
 * A joined panel needs no key, so clearing it leaves the panel on the tailnet. A joined panel whose
 * session hasn't connected two minutes after it started tries the other way (with the key if it went
 * without, the node may be gone; without it if it went with it, the key may have expired or been
 * revoked), waiting twice as long each time up to an hour, so an outage doesn't restart it every two
 * minutes. A session that has connected is left to reconnect by itself: MicroLink loses its control
 * connection now and then while WireGuard carries on, and a refusal on the way back stops it anyway.
 *
 * MicroLink notes what the control server made of each registration (microlink_t.muse_reg, a Muse
 * patch). A way the server turns down, an auth key it refuses (bad, used, expired, revoked) or a node key
 * it no longer takes, isn't tried again until a setting changes or an hour has gone by: a joined panel
 * tries the other way if it has one, and otherwise the state says which key was refused (ts_next_way).
 * An expired node key gets its own state: MicroLink never makes a new one, so a new auth key may not
 * bring it back, and ts.forget does. A machine that waits for an admin's approval keeps its session, and
 * isn't joined while it waits, connected with a tailnet address and all (the control server gives it both):
 * MicroLink notes the approval when a map says so. A session is only taken as joined once it's connected
 * with a tailnet address and a registration that was neither turned down nor left waiting.
 *
 * Home Assistant's tailnet endpoint (muse_ts_ha_tailnet_url(), ha.c's url_tailnet) is ts.ha's address, or
 * the one a ts.ha name last resolved to in the netmap; the tunnel to it (muse_ts_ha_url()) counts as up
 * only while MicroLink's WireGuard netif is up and Home Assistant's node is one of its WireGuard peers, so
 * lwIP sends that address into the tunnel (and the route guard drops the tailnet otherwise,
 * lwip/muse_ts_lwip_hooks.h). Home Assistant's port binds its tailnet sockets to that netif and aborts
 * them when the tunnel goes (muse_ts_tunnel_ifname(), muse_ts_abort()), so its token never goes out on
 * Wi-Fi.
 *
 * ts.ha is MicroLink's priority peer (muse_ml_set_priority(), a Muse patch), by address or by name: MicroLink
 * looks for it in every netmap, among all the peers rather than the 16 it keeps, keeps it a WireGuard slot,
 * and makes its home DERP region Home Assistant's, so its relayed packets and CallMeMaybe reach it there (a
 * DERP server hands a packet only to a client connected to it).
 *
 * WireGuard's handshake timestamps never go back (a peer ignores one that isn't newer than the last it
 * saw). No session starts before the clock is set, so none is stamped with a time from before it, and
 * they get a floor kept in NVS (ts/tfloor) ahead of every one sent, so they still never go back when the
 * clock does (kept across a reset by the RTC, or set by an NTP server that's wrong). MicroLink's node key
 * must be in NVS before a session registers: without it every start would be a new machine.
 *
 * microlink_stop() waits a fixed 3 s, but its control task can sit 60 s in a receive, and
 * microlink_destroy() frees the context those tasks use. So a stop here asks the tasks to end, waits
 * until none is left (up to 90 s), and only then destroys the session. If they never end, its memory
 * is kept and no new session starts until they do; ts.forget wipes MicroLink's keys only then, since
 * those tasks write its NVS.
 *
 * Whether there's an IP is read from Wi-Fi's netif on every pass: the IP events only wake the task,
 * since a lost and a got address that arrive together can't be told apart in order.
 */
#include "muse_ts.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

#include "microlink.h"
#include "microlink_internal.h"   /* the stop request, WG_READY, the DERP regions, muse_reg and the priority peer:
                                   * no getters */
#include "ml_lwip_lock.h"         /* lwIP's core lock, for the route guard's netif check */
#include "wireguard-platform.h"   /* the handshake timestamps' floor (a Muse patch) */

#include "lwip/muse_ts_lwip_hooks.h"
#include "ts_config.h"

static const char *TAG = "muse_ts";

#define TASK_NAME "muse_ts"
#define TASK_STACK 5120              /* internal: microlink_init and the joined flag write NVS */
#define TASK_PRIO 3                  /* below Home Assistant's task (4) and LVGL (5) */
#define TASK_CORE 0                  /* LVGL and MicroLink's tasks are on the other one */
#define TICK_MS 1000
#define SWITCH_MIN_MS 120000         /* a joined panel not connected this long tries the other way */
#define SWITCH_MAX_MS (60 * 60 * 1000)
#define STOP_WAIT_MS 90000           /* its control task can sit 60 s in a receive, its relay task
                                      * try three 25 s connects */
#define RETRY_MIN_MS 5000
#define RETRY_MAX_MS 60000
#define REFUSED_HOLD_MS (60 * 60 * 1000)   /* a refused way gets one more try an hour on: it may not have
                                            * been the key (the server's answers haven't been seen yet) */
#define MEM_LOG_MS (10 * 60 * 1000)
#define EXPIRY_CHECK_MS (60 * 60 * 1000)
#define EXPIRY_WARN_S (14 * 24 * 3600)
#define DISCO_HEARTBEAT_MS 5000      /* a direct path's ping: MicroLink trusts it 15 s from the last pong,
                                      * so one lost pong doesn't drop it to DERP (its default: 3 s) */
#define STUN_INTERVAL_MS 60000       /* MicroLink's default is 23 s */

_Static_assert(2 * DISCO_HEARTBEAT_MS < ML_DISCO_TRUST_DURATION_MS,
               "two direct-path pings must fit in MicroLink's trust window");

/* Task notification bits */
#define N_IP_UP (1u << 0)    /* a got address: a renewal or a roam may need a rebind */
#define N_IP_DOWN (1u << 1)  /* only wakes the task: update_ip() reads the netif */
#define N_APPLY (1u << 2)    /* a setting changed */
#define N_KEY (1u << 3)      /* ts.authkey: new_key() */
#define N_NAME (1u << 4)     /* ts.name: the same */
#define N_FORGET (1u << 5)

#if CONFIG_MUSE_HOME_TS_VERBOSE
#define ML_LOG_LEVEL ESP_LOG_INFO
#else
#define ML_LOG_LEVEL ESP_LOG_WARN
#endif
#if CONFIG_MUSE_HOME_TS_CTRL_TLS
#define CTRL_TLS true
#else
#define CTRL_TLS false
#endif

/* MicroLink's tasks, by the names it gives them. */
static const char *const ML_TASKS[] = { "ml_net_io", "ml_derp_tx", "ml_coord", "ml_wg_mgr" };

/* MicroLink's log tags: warnings only, unless CONFIG_MUSE_HOME_TS_VERBOSE. */
static const char *const ML_TAGS[] = { "microlink", "ml_coord", "ml_derp", "ml_net_io", "ml_wg_mgr", "ml_stun",
                                       "ml_noise", "ml_h2", "ml_peer_nvs", "ml_udp", "ml_tcp", "ml_zc" };

static TaskHandle_t s_task;
static void (*s_ha_fn)(void *);
static void *s_ha_arg;

/* What status readers see, refreshed by the task. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static ts_status_t s_shown;
static uint32_t s_ha_epoch;

/* The task's own. */
static ts_settings_t s_set;          /* authkey wiped once read: s_has_key says if there's one */
static bool s_has_key;
static uint32_t s_ha_learned;        /* the address a ts.ha name last resolved to (host order); 0: none */
static microlink_t *s_ml;            /* the running session */
static microlink_t *s_stuck;         /* a stopped session whose tasks haven't ended */
static char s_auth[TS_AUTHKEY_MAX];  /* the session's config points at these two: */
static char s_host[TS_NAME_MAX];     /* they outlive it */
static bool s_with_key;              /* this session sent the auth key */
static bool s_key_turn;              /* a joined panel's next session sends it (new_key, switch_way) */
static bool s_forget;                /* ts.forget: MicroLink's keys go once its tasks have ended */
static bool s_refused_key;           /* the control server turned the auth key down, */
static bool s_refused_node;          /* or the node key alone: until a setting changes or an hour */
static int64_t s_refused_at;         /* goes by (ts_next_way) */
static bool s_node_expired;          /* the last refusal was the node key's expiry */
static bool s_unsaved;               /* MicroLink couldn't keep its node key in NVS */
static uint32_t s_floor;             /* ts/tfloor as stored */
static int64_t s_switch_ms = SWITCH_MIN_MS;
static bool s_have_ip;
static volatile bool s_ip_changed;
static int64_t s_retry_at, s_retry_ms;
static int64_t s_down_since;         /* the session hasn't been connected since then (0: it is) */
static bool s_connected_once;        /* this session has been connected */
static uint16_t s_relay;             /* the DERP region the session's relay was last logged in; 0: none */
static int64_t s_mem_at, s_expiry_at;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* The wall clock is set: the home pages' SNTP has set it since the power came on (ts_clock_set). */
static bool clock_set(void)
{
    return ts_clock_set((int64_t)time(NULL));
}

static void notify(uint32_t bits)
{
    if (s_task) {
        xTaskNotify(s_task, bits, eSetBits);
    }
}

/* A wipe the compiler keeps, even of a buffer about to go out of scope. */
static void wipe(void *buf, size_t len)
{
    volatile unsigned char *p = buf;
    while (len--) {
        *p++ = 0;
    }
}

/* ---- settings: NVS namespace "ts" ---- */

static int store_get_str(void *ctx, const char *key, char *out, size_t len)
{
    (void)ctx;
    nvs_handle_t h;
    esp_err_t err = nvs_open(TS_NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        size_t n = len;
        err = nvs_get_str(h, key, out, &n);
        nvs_close(h);
    }
    return err == ESP_OK ? 0 : err == ESP_ERR_NVS_NOT_FOUND ? 1 : -1;
}

static int store_get_u8(void *ctx, const char *key, uint8_t *out)
{
    (void)ctx;
    nvs_handle_t h;
    esp_err_t err = nvs_open(TS_NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        err = nvs_get_u8(h, key, out);
        nvs_close(h);
    }
    return err == ESP_OK ? 0 : err == ESP_ERR_NVS_NOT_FOUND ? 1 : -1;
}

static int store_set(const char *key, const char *str, uint8_t u8, bool erase_all)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(TS_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return -1;
    }
    err = erase_all ? nvs_erase_all(h) : str ? nvs_set_str(h, key, str) : nvs_set_u8(h, key, u8);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK ? 0 : -1;
}

static int store_set_str(void *ctx, const char *key, const char *value)
{
    (void)ctx;
    return store_set(key, value ? value : "", 0, false);
}

static int store_set_u8(void *ctx, const char *key, uint8_t value)
{
    (void)ctx;
    return store_set(key, NULL, value, false);
}

static int store_erase_all(void *ctx)
{
    (void)ctx;
    return store_set(NULL, NULL, 0, true);
}

/* ts/tfloor: 0 when there's none. */
static uint32_t floor_get(void)
{
    nvs_handle_t h;
    uint32_t v = 0;
    if (nvs_open(TS_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u32(h, TS_KEY_TFLOOR, &v) != ESP_OK) {
            v = 0;
        }
        nvs_close(h);
    }
    return v;
}

static bool floor_set(uint32_t v)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(TS_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u32(h, TS_KEY_TFLOOR, v);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    return err == ESP_OK;
}

/* MicroLink keeps its node key in NVS (microlink.c), or falls back to new keys each start, silently. */
static bool node_key_saved(void)
{
    nvs_handle_t h;
    size_t n = 0;
    bool ok = nvs_open(TS_ML_NVS_NS, NVS_READONLY, &h) == ESP_OK;
    if (ok) {
        ok = nvs_get_blob(h, TS_ML_NODE_KEY, NULL, &n) == ESP_OK && n == 32;
        nvs_close(h);
    }
    return ok;
}

static const ts_store_t s_store = {
    .get_str = store_get_str,
    .set_str = store_set_str,
    .get_u8 = store_get_u8,
    .set_u8 = store_set_u8,
    .erase_all = store_erase_all,
};

/* ts.ha as MicroLink's priority peer: its address, or its name, which MicroLink resolves in the netmap. */
static void set_priority(microlink_t *ml)
{
    muse_ml_set_priority(ml, s_set.ha.is_ip ? s_set.ha.ip : 0, s_set.ha.is_ip ? "" : s_set.ha.host);
}

static void load_settings(void)
{
    char host[TS_HOST_MAX];
    strlcpy(host, s_set.ha.host, sizeof(host));
    ts_settings_load(&s_store, CONFIG_MUSE_HOME_TS_AUTHKEY, CONFIG_MUSE_HOME_TS_HA, CONFIG_MUSE_HOME_TS_HOSTNAME,
                     &s_set);
    s_has_key = s_set.authkey[0] != '\0';
    wipe(s_set.authkey, sizeof(s_set.authkey));
    if (strcmp(host, s_set.ha.host) != 0) {
        s_ha_learned = 0;   /* another ts.ha: what the last one resolved to says nothing about it */
        if (s_ml) {
            set_priority(s_ml);   /* no restart: a name brings a fresh netmap, WireGuard carrying on */
        }
    }
}

/* ---- status ---- */

/* The way the next session would go (ts_next_way), as the settings and the server's answers stand. */
static ts_way_t next_way(void)
{
    return ts_next_way(s_has_key, s_set.joined, s_key_turn, s_refused_key, s_refused_node);
}

static const char *state_name(void)
{
    if (s_stuck) {
        return "stuck";
    }
    if (s_ml) {
        microlink_state_t st = microlink_get_state(s_ml);
        if (s_ml->muse_reg == ML_REG_UNAPPROVED) {
            return "waiting for approval";   /* MicroLink says connected meanwhile */
        }
        if (st != ML_STATE_CONNECTED) {
            switch (s_ml->muse_reg) {
            case ML_REG_REFUSED:
            case ML_REG_NEEDS_LOGIN:
                return s_with_key ? "auth key refused" : "node key refused";
            case ML_REG_NODE_EXPIRED:
                return "node key expired";
            default:
                break;
            }
        }
        switch (st) {
        case ML_STATE_CONNECTING:
            return "connecting";
        case ML_STATE_REGISTERING:
            return "registering";
        case ML_STATE_CONNECTED:
            return "connected";
        case ML_STATE_RECONNECTING:
            return "reconnecting";
        case ML_STATE_ERROR:
            return "error";
        default:
            return "starting";
        }
    }
    if (!s_set.enabled) {
        return "off";
    }
    if (!ts_can_start(s_has_key, s_set.joined)) {
        return "no auth key";
    }
    if (next_way() == TS_WAY_NONE) {
        return s_node_expired ? "node key expired" : s_has_key ? "auth key refused" : "node key refused";
    }
    if (s_unsaved) {
        return "node key not saved";
    }
    if (!s_have_ip) {
        return "waiting for Wi-Fi";
    }
    if (!clock_set()) {
        return "waiting for the clock";
    }
    return "retrying";
}

/* MicroLink's WireGuard netif is up: this session started it (ML_EVT_WG_READY; MicroLink carries on
 * without one when it can't) and it's up in lwIP (a stop sets it down before it goes), which is when
 * lwIP routes the tailnet into it rather than dropping it (lwip/muse_ts_lwip_hooks.h). */
static bool tunnel_up(void)
{
    if (!s_ml || !(xEventGroupGetBits(s_ml->events) & ML_EVT_WG_READY)) {
        return false;
    }
    bool locked = ml_lwip_lock();
    bool up = muse_ts_lwip_tunnel_up();
    ml_lwip_unlock(locked);
    return up;
}

/* Home Assistant's tailnet endpoint (ts.ha's address, or the one its name last resolved to), and its node
 * among the peers: its address, how it's reached, and the URL while the tunnel carries it there, that is
 * while it's one of the WireGuard netif's peers. The control connection doesn't count: WireGuard carries on
 * while MicroLink reconnects that. A name resolves in the netmap, among all its peers (MicroLink's priority
 * peer, set_priority()), not only among the peers MicroLink holds. */
static void ha_route(ts_status_t *st)
{
    if (!s_set.ha.host[0]) {
        return;
    }
    st->ha_path = "absent";
    uint32_t ip = s_set.ha.is_ip ? s_set.ha.ip : s_ml ? s_ml->config.priority_peer_ip : 0;
    if (ip && !s_set.ha.is_ip) {
        s_ha_learned = ip;
    }
    uint32_t endpoint = s_set.ha.is_ip ? s_set.ha.ip : s_ha_learned;
    if (endpoint) {
        ts_url(endpoint, s_set.ha.port, st->ha_tailnet, sizeof(st->ha_tailnet));
    }
    if (!s_ml || !ip) {
        return;
    }
    st->ha_ip = ip;
    int n = microlink_get_peer_count(s_ml);
    for (int i = 0; i < n; i++) {
        microlink_peer_info_t peer = { 0 };
        if (microlink_get_peer_info(s_ml, i, &peer) == ESP_OK && peer.vpn_ip == ip && peer.online) {
            st->ha_path = peer.direct_path ? "direct" : "derp";
            if (s_ml->peers[i].wg_peer_index >= 0 && tunnel_up()) {
                ts_url(ip, s_set.ha.port, st->ha_url, sizeof(st->ha_url));
            }
            return;
        }
    }
}

static void refresh(void)
{
    ts_status_t st = {
        .state = state_name(),
        .enabled = s_set.enabled,
        .key = s_has_key,
        .joined = s_set.joined,
        .clock = clock_set(),
    };
    if (s_set.ha.host[0]) {
        ts_ha_format(&s_set.ha, st.ha, sizeof(st.ha));
        st.ha_is_ip = s_set.ha.is_ip;
    }
    if (s_ml) {
        st.ip = microlink_get_vpn_ip(s_ml);
        strlcpy(st.name, microlink_get_self_name(s_ml), sizeof(st.name));
        st.peers = microlink_get_peer_count(s_ml);
        st.key_expiry = microlink_get_key_expiry(s_ml);
        /* The coord task writes these: a copy that may be a second stale, cut to fit. */
        st.derp = s_ml->derp_home_region;
        for (int i = 0; st.derp && i < s_ml->derp_region_count && i < ML_MAX_DERP_REGIONS; i++) {
            if (s_ml->derp_regions[i].region_id == st.derp) {
                memcpy(st.derp_code, s_ml->derp_regions[i].code, sizeof(st.derp_code) - 1);
                break;
            }
        }
        if (s_set.ha.host[0] && s_ml->muse_prio_known) {
            st.ha_region = s_ml->muse_prio_region;   /* Home Assistant's home DERP region, as the netmap has it */
        }
        /* Each region the relay connects to, once it's there: the home is Home Assistant's whenever the
         * netmap gives it (MicroLink's priority peer), else the nearest MicroLink found. */
        uint16_t relay = s_ml->muse_derp_region;
        if (relay && relay == st.derp && relay != s_relay) {
            s_relay = relay;
            ESP_LOGI(TAG, "relay: DERP region %u (%s), %s", relay, st.derp_code[0] ? st.derp_code : "-",
                     relay == st.ha_region ? "Home Assistant's" : "the nearest");
        }
    }
    ha_route(&st);

    portENTER_CRITICAL(&s_lock);
    bool reachable = strcmp(st.ha_url, s_shown.ha_url) != 0;
    bool changed = reachable || strcmp(st.ha_tailnet, s_shown.ha_tailnet) != 0;
    s_shown = st;
    if (changed) {
        s_ha_epoch++;
    }
    portEXIT_CRITICAL(&s_lock);
    if (reachable) {
        /* Never the address: the status has it. */
        if (st.ha_url[0]) {
            ESP_LOGI(TAG, "Home Assistant reachable over the tailnet (%s)", st.ha_path);
        } else {
            ESP_LOGI(TAG, "Home Assistant not reachable over the tailnet");
        }
    }
    if (changed && s_ha_fn) {
        s_ha_fn(s_ha_arg);
    }
}

static unsigned stack_left(const char *task)
{
    TaskHandle_t t = xTaskGetHandle(task);
    return t ? (unsigned)uxTaskGetStackHighWaterMark(t) : 0;
}

/* lwIP's task (TCPIP_THREAD_NAME, "tcpip") and Home Assistant's two encrypt tunnelled packets as they send
 * them (core locking: tcp_output runs WireGuard's ChaCha20-Poly1305 on the sender's stack), so their stacks
 * are logged with MicroLink's; muse_ha_ws exists only while Home Assistant is connected (0: none). */
static void log_memory(const char *why)
{
    nvs_stats_t nvs = { 0 };
    nvs_get_stats(NULL, &nvs);   /* MicroLink rewrites its peer cache as peers come: keep an eye on room */
    ESP_LOGI(TAG, "mem (%s): internal %u free, %u min, %u largest; PSRAM %u free, %u min; stack left: muse_ts %u, "
             "ml_net_io %u, ml_derp_tx %u, ml_coord %u, ml_wg_mgr %u, %s %u, muse_ha %u, muse_ha_ws %u; "
             "NVS %u of %u entries free; %u tailnet packets dropped without the tunnel",
             why, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM), (unsigned)uxTaskGetStackHighWaterMark(NULL),
             stack_left("ml_net_io"), stack_left("ml_derp_tx"), stack_left("ml_coord"), stack_left("ml_wg_mgr"),
             TCPIP_THREAD_NAME, stack_left(TCPIP_THREAD_NAME), stack_left("muse_ha"), stack_left("muse_ha_ws"),
             (unsigned)nvs.available_entries, (unsigned)nvs.total_entries, (unsigned)muse_ts_lwip_dropped());
}

/* A node key that expires takes the panel off the tailnet that day: say so in good time. */
static void check_expiry(void)
{
    time_t now = time(NULL);
    int64_t expiry = s_ml ? microlink_get_key_expiry(s_ml) : 0;
    if (!expiry || !ts_clock_set((int64_t)now) || now_ms() < s_expiry_at) {
        return;
    }
    s_expiry_at = now_ms() + EXPIRY_CHECK_MS;
    if (expiry - now < EXPIRY_WARN_S) {
        ESP_LOGW(TAG, "the panel's node key expires in %d days: disable key expiry for it in Tailscale's admin "
                 "console", (int)((expiry - now) / 86400));
    }
}

/* ---- the session ---- */

static bool tasks_gone(void)
{
    for (size_t i = 0; i < sizeof(ML_TASKS) / sizeof(ML_TASKS[0]); i++) {
        if (xTaskGetHandle(ML_TASKS[i])) {
            return false;
        }
    }
    return true;
}

static void retry_later(void)
{
    s_retry_ms = s_retry_ms ? s_retry_ms * 2 : RETRY_MIN_MS;
    if (s_retry_ms > RETRY_MAX_MS) {
        s_retry_ms = RETRY_MAX_MS;
    }
    s_retry_at = now_ms() + s_retry_ms;
}

static void stop_session(const char *why)
{
    if (!s_ml) {
        return;
    }
    microlink_t *ml = s_ml;
    s_ml = NULL;
    ESP_LOGI(TAG, "leaving the tailnet (%s)", why);
    refresh();   /* Home Assistant's URL goes now, not after the wait */
    portENTER_CRITICAL(&s_lock);
    s_shown.state = "stopping";
    portEXIT_CRITICAL(&s_lock);
    xEventGroupSetBits(ml->events, ML_EVT_SHUTDOWN_REQUEST);   /* what microlink_stop() starts with */
    for (int64_t until = now_ms() + STOP_WAIT_MS; !tasks_gone() && now_ms() < until;) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (tasks_gone()) {
        microlink_destroy(ml);   /* its microlink_stop() closes the sockets once no task uses them */
    } else {
        ESP_LOGE(TAG, "MicroLink's tasks haven't ended: its memory is kept, and Tailscale stays off until they do");
        s_stuck = ml;
    }
    wipe(s_auth, sizeof(s_auth));
    s_connected_once = false;
    s_down_since = 0;
    s_relay = 0;
}

/* The key the session sends, as stored now (ts_next_way). Its own frame, gone before MicroLink's
 * start uses the stack. False when there's no way to join. */
static bool session_key(void)
{
    ts_settings_t now;
    ts_settings_load(&s_store, CONFIG_MUSE_HOME_TS_AUTHKEY, CONFIG_MUSE_HOME_TS_HA, CONFIG_MUSE_HOME_TS_HOSTNAME,
                     &now);
    bool has_key = now.authkey[0] != '\0';
    s_set.joined = now.joined;
    ts_way_t way = ts_next_way(has_key, now.joined, s_key_turn, s_refused_key, s_refused_node);
    s_with_key = way == TS_WAY_KEY;
    if (s_with_key) {
        strlcpy(s_auth, now.authkey, sizeof(s_auth));
    } else {
        s_auth[0] = '\0';   /* the node's own key carries the registration */
    }
    wipe(now.authkey, sizeof(now.authkey));
    return way != TS_WAY_NONE;
}

static void start_session(void)
{
    if (!session_key()) {
        retry_later();
        return;
    }
    if (s_set.name[0]) {
        strlcpy(s_host, s_set.name, sizeof(s_host));
    } else {
        uint8_t mac[6] = { 0 };
        esp_efuse_mac_get_default(mac);
        snprintf(s_host, sizeof(s_host), "muse-p4-86-%02x%02x%02x", mac[3], mac[4], mac[5]);
    }
    for (size_t i = 0; i < sizeof(ML_TAGS) / sizeof(ML_TAGS[0]); i++) {
        esp_log_level_set(ML_TAGS[i], ML_LOG_LEVEL);
    }
    microlink_config_t cfg = {
        .auth_key = s_auth,
        .device_name = s_host,
        .app_name = "Muse",
        .app_version = esp_app_get_description()->version,
        .enable_derp = true,
        .enable_stun = true,
        .enable_disco = true,
        .disco_heartbeat_ms = DISCO_HEARTBEAT_MS,
        .stun_interval_ms = STUN_INTERVAL_MS,
        .ctrl_tls = CTRL_TLS,
    };
    microlink_t *ml = microlink_init(&cfg);
    if (!ml) {
        ESP_LOGE(TAG, "MicroLink didn't start (no memory?)");
        wipe(s_auth, sizeof(s_auth));
        retry_later();
        return;
    }
    if (!node_key_saved()) {
        /* It made a node key it couldn't save: registering would make a machine that the next start
         * can't be, every time (a reusable key would fill the admin console). */
        if (!s_unsaved) {
            ESP_LOGE(TAG, "MicroLink couldn't save its node key (NVS full?): not joining until it can");
        }
        s_unsaved = true;
        microlink_destroy(ml);   /* no task started yet */
        wipe(s_auth, sizeof(s_auth));
        retry_later();
        return;
    }
    s_unsaved = false;
    set_priority(ml);   /* Home Assistant: a WireGuard slot always, and the home DERP region its own */
    s_ml = ml;
    if (microlink_start(ml) != ESP_OK) {
        ESP_LOGE(TAG, "MicroLink's tasks didn't start");
        stop_session("start failed");
        retry_later();
        return;
    }
    s_down_since = now_ms();
    s_connected_once = false;
    ESP_LOGI(TAG, "joining the tailnet as %s (%s the auth key)", s_host, s_with_key ? "with" : "without");
}

static void joined(void)
{
    if (!s_set.joined) {
        s_set.joined = true;
        if (store_set_u8(NULL, TS_KEY_JOINED, 1) != 0) {
            ESP_LOGW(TAG, "joined flag not saved: the next start sends the auth key again");
        }
    }
}

/* The control server turned this session's way down: it isn't tried again until a setting changes. A
 * joined panel goes on the other way after a short pause, if it has one (ts_next_way). An expired node key
 * may come back with the auth key, so that's tried too; if not, only a new node key (ts.forget) helps. */
static void refused(bool expired)
{
    bool key = s_with_key;
    if (key) {
        s_refused_key = true;
    } else {
        s_refused_node = true;
    }
    s_node_expired = expired;
    s_refused_at = now_ms();
    if (expired) {
        ESP_LOGW(TAG, "the panel's node key has expired: ts.forget, then ts.authkey (it joins as a new machine)");
    } else {
        ESP_LOGW(TAG, "the control server refused the %s",
                 key ? "auth key: set a new one (ts.authkey)" : "node key (machine removed?)");
    }
    s_key_turn = !key;
    stop_session(expired ? "node key expired" : key ? "auth key refused" : "node key refused");
    retry_later();
}

/* A joined panel whose session hasn't connected tries the other way, more slowly each time: with the key
 * if it went without and has one, else without it. */
static void switch_way(void)
{
    s_key_turn = !s_with_key && s_has_key;
    ESP_LOGW(TAG, "not connected for %d s: joining again %s the auth key", (int)(s_switch_ms / 1000),
             s_key_turn ? "with" : "without");
    s_switch_ms = s_switch_ms * 2 > SWITCH_MAX_MS ? SWITCH_MAX_MS : s_switch_ms * 2;
    stop_session(s_key_turn ? "try the auth key" : "try the node key alone");
    s_retry_at = 0;
}

/* ts.authkey: a new key goes on the next session, joined or not; a cleared one stops only a session
 * that was sending it (a joined panel carries on with its node key). */
static void new_key(void)
{
    s_key_turn = s_has_key;
    if (s_has_key) {
        stop_session("new auth key");
    } else if (s_ml && s_with_key) {
        stop_session("auth key cleared");
    }
}

/* ts.forget, once no MicroLink task is left to write its NVS: its keys and peer cache go, so the next
 * join is a new machine. */
static void finish_forget(void)
{
    if (!s_forget || s_ml || s_stuck) {
        return;
    }
    s_forget = false;
    microlink_factory_reset();
    s_floor = 0;   /* ts.forget erased it: the next session writes it again */
    if (s_set.joined) {   /* a session that connected just as ts.forget came in wrote it again */
        s_set.joined = false;
        if (store_set_u8(NULL, TS_KEY_JOINED, 0) != 0) {
            ESP_LOGW(TAG, "joined flag not cleared");
        }
    }
    ESP_LOGI(TAG, "left the tailnet: remove the old machine in Tailscale's admin console");
}

/* Starts, watches or stops the session for what the settings, the network and the clock say now: never
 * before the clock is set, however long that takes (a network that blocks NTP keeps Tailscale off). */
static void reconcile(void)
{
    int64_t t = now_ms();
    bool can = ts_can_start(s_has_key, s_set.joined);
    if (s_ml && (!s_set.enabled || !can)) {
        stop_session(s_set.enabled ? "no auth key" : "ts.down");
        return;
    }
    if (!s_ml) {
        if ((s_refused_key || s_refused_node) && t - s_refused_at >= REFUSED_HOLD_MS) {
            s_refused_key = s_refused_node = s_node_expired = false;
            ESP_LOGI(TAG, "trying the refused way again, an hour on");
        }
        if (s_set.enabled && can && next_way() != TS_WAY_NONE && s_have_ip && clock_set() && !s_stuck && !s_forget
            && t >= s_retry_at) {
            start_session();
        }
        return;
    }
    uint8_t reg = s_ml->muse_reg;
    if (reg == ML_REG_REFUSED || reg == ML_REG_NEEDS_LOGIN || reg == ML_REG_NODE_EXPIRED) {
        refused(reg == ML_REG_NODE_EXPIRED);
        return;
    }
    if (reg == ML_REG_UNAPPROVED) {
        s_down_since = 0;   /* an admin's to end, not the key's: it waits, session and all, and isn't joined */
        return;
    }
    if (microlink_get_state(s_ml) == ML_STATE_CONNECTED && microlink_get_vpn_ip(s_ml) != 0) {
        s_down_since = 0;
        s_retry_ms = 0;
        s_key_turn = false;
        s_switch_ms = SWITCH_MIN_MS;
        if (!s_connected_once) {
            s_connected_once = true;
            joined();
            /* Masked, as ts.status and @ts show it: the panel's own tailnet address is private too. */
            ESP_LOGI(TAG, "on the tailnet: %s, %d peers",
                     ts_ip_in_tailnet(microlink_get_vpn_ip(s_ml)) ? "100.x.y.z" : "x.x.x.x",
                     microlink_get_peer_count(s_ml));
            log_memory("connected");
            s_mem_at = t;
        }
        return;
    }
    if (!s_have_ip) {
        s_down_since = 0;   /* Wi-Fi's down: not the key's fault */
    } else if (!s_down_since) {
        s_down_since = t;
    } else if (s_set.joined && !s_connected_once && t - s_down_since >= s_switch_ms) {
        /* Only a session that never connected: one that did reconnects by itself (MicroLink retries its
         * control connection for ever while WireGuard carries on), and a refusal on the way back stops it. */
        switch_way();
    }
}

/* ---- events ---- */

static bool have_ip(void)
{
    esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    return n && esp_netif_get_ip_info(n, &ip) == ESP_OK && ip.ip.addr != 0;
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        s_ip_changed = s_ip_changed || (ev && ev->ip_changed);
        notify(N_IP_UP);
    } else {
        notify(N_IP_DOWN);
    }
}

static void ip_up(void)
{
    bool changed = s_ip_changed;
    s_ip_changed = false;
    if (!s_have_ip) {
        s_have_ip = true;
        changed = true;
    }
    /* Same address and still connected (an AP roam): MicroLink's sockets are fine. */
    if (s_ml && (changed || microlink_get_state(s_ml) != ML_STATE_CONNECTED)) {
        ESP_LOGI(TAG, "network back: rebinding");
        microlink_rebind(s_ml);
    }
}

/* The events only wake the task: a got address while there is one is a renewal or a roam, and
 * ip_up() decides whether MicroLink rebinds. */
static void update_ip(uint32_t bits)
{
    if (!have_ip()) {
        s_have_ip = false;
    } else if (!s_have_ip || (bits & N_IP_UP)) {
        ip_up();
    }
}

/* While a session runs: ts/tfloor stays ahead of every handshake timestamp it can send (ts_floor_due). */
static void keep_floor(void)
{
    uint32_t next;
    if (!s_ml || !ts_floor_due(wireguard_platform_time_now(), s_floor, &next)) {
        return;
    }
    if (!floor_set(next)) {
        ESP_LOGW(TAG, "time floor not saved (NVS full?): a clock set back after a restart may hold off "
                 "Home Assistant's peer");
    }
    s_floor = next;   /* failed or not: the next try is in ten minutes */
}

/* lwIP's tailnet hooks hold 100.64.0.0/10 while a session can run, and until one that's stopping has gone: set
 * at the start and after each pass, so after a stop in it and the down event it posted to Home Assistant. */
static void arm_guard(void)
{
    muse_ts_lwip_set_armed(ts_guard_armed(s_set.enabled, s_has_key, s_set.joined, s_ml || s_stuck));
}

/* The task's start: settings, the time floor, the IP events. */
static void ts_init(void)
{
    load_settings();
    arm_guard();
    s_floor = floor_get();
    if (s_floor) {
        wireguard_platform_set_time_floor(s_floor);
    }
    if (esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL, NULL) != ESP_OK
        || esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_ip_event, NULL, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "no IP events: polling for an address");
    }
    const char *key = s_has_key      ? "auth key set"
                      : s_set.joined ? "joined, no auth key needed"
                                     : "no auth key (ts.authkey)";
    ESP_LOGI(TAG, "Tailscale %s, %s, Home Assistant %s", s_set.enabled ? "on" : "off (ts.up)", key,
             s_set.ha.host[0] ? "set" : "not set (ts.ha)");
    refresh();
}

/* One pass, once a second or when woken: what woke it (bits), then the network and the session.
 * tests/muse_ts_session_harness.c drives it with a fake clock and a fake MicroLink. */
static void ts_step(uint32_t bits)
{
    if (bits & (N_APPLY | N_KEY | N_NAME | N_FORGET)) {
        load_settings();
        s_retry_at = 0;
        s_retry_ms = 0;
        s_switch_ms = SWITCH_MIN_MS;
        s_refused_key = s_refused_node = s_node_expired = false;   /* a setting changed: each way gets a new try */
        s_unsaved = false;
    }
    if (bits & N_FORGET) {
        stop_session("ts.forget");
        s_forget = true;
        s_key_turn = false;
    }
    if (bits & N_KEY) {
        new_key();
    }
    if (bits & N_NAME) {
        stop_session("new name");
    }
    update_ip(bits);
    if (s_stuck && tasks_gone()) {
        microlink_destroy(s_stuck);
        s_stuck = NULL;
        ESP_LOGI(TAG, "MicroLink's tasks ended at last");
    }
    finish_forget();
    reconcile();
    keep_floor();
    refresh();
    arm_guard();
    int64_t t = now_ms();
    if (s_ml && t - s_mem_at >= MEM_LOG_MS) {
        s_mem_at = t;
        log_memory("running");
    }
    check_expiry();
}

static void ts_task(void *arg)
{
    (void)arg;
    ts_init();
    for (;;) {
        uint32_t bits = 0;
        xTaskNotifyWait(0, UINT32_MAX, &bits, pdMS_TO_TICKS(TICK_MS));
        ts_step(bits);
    }
}

/* ---- public ---- */

void muse_ts_start(void)
{
    if (s_task) {
        return;
    }
    if (xTaskCreatePinnedToCore(ts_task, TASK_NAME, TASK_STACK, NULL, TASK_PRIO, &s_task, TASK_CORE) != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "can't start");
    }
}

static void on_apply(void *ctx, unsigned what)
{
    (void)ctx;
    notify((what & TS_APPLY_FORGET ? N_FORGET : 0) | (what & TS_APPLY_KEY ? N_KEY : 0)
           | (what & TS_APPLY_NAME ? N_NAME : 0) | N_APPLY);
}

static int status_line(void *ctx, char *out, size_t len)
{
    (void)ctx;
    ts_status_t st;
    portENTER_CRITICAL(&s_lock);
    st = s_shown;
    portEXIT_CRITICAL(&s_lock);
    if (!s_task) {
        st.state = "not started";
    }
    return ts_status_line(&st, out, len);
}

bool muse_ts_command(const char *cmd, const char *value, char *res, size_t len)
{
    static const ts_hooks_t hooks = { .apply = on_apply, .status = status_line };
    return ts_command(&s_store, &hooks, cmd, value, res, len);
}

int muse_ts_status_json(char *out, size_t len)
{
    ts_status_t st;
    portENTER_CRITICAL(&s_lock);
    st = s_shown;
    portEXIT_CRITICAL(&s_lock);
    if (!s_task) {
        st.state = "not started";
    }
    st.internal_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    st.internal_min = (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    st.psram_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    return ts_status_json(&st, out, len);
}

bool muse_ts_url_in_tailnet(const char *url)
{
    return ts_url_in_tailnet(url);
}

bool muse_ts_ha_tailnet_url(char *out, size_t len)
{
    portENTER_CRITICAL(&s_lock);
    bool ok = s_shown.ha_tailnet[0] != '\0';
    if (ok) {
        strlcpy(out, s_shown.ha_tailnet, len);
    }
    portEXIT_CRITICAL(&s_lock);
    return ok;
}

bool muse_ts_ha_url(char *out, size_t len)
{
    portENTER_CRITICAL(&s_lock);
    bool ok = s_shown.ha_url[0] != '\0';
    if (ok) {
        strlcpy(out, s_shown.ha_url, len);
    }
    portEXIT_CRITICAL(&s_lock);
    if (ok) {
        bool locked = ml_lwip_lock();
        ok = muse_ts_lwip_tunnel_up();   /* the netif as it is now: the task's copy can be a second old */
        ml_lwip_unlock(locked);
    }
    return ok;
}

bool muse_ts_tunnel_ifname(char *out, size_t len)
{
    bool locked = ml_lwip_lock();
    bool ok = muse_ts_lwip_tunnel_name(out, len);
    ml_lwip_unlock(locked);
    return ok;
}

int muse_ts_abort(const char *url)
{
    ts_ha_t ha;
    if (!url || ts_ha_parse(url, &ha) != NULL || !ha.is_ip) {
        return 0;
    }
    bool locked = ml_lwip_lock();
    int n = muse_ts_lwip_abort(ha.ip);
    ml_lwip_unlock(locked);
    return n;
}

bool muse_ts_secret(const char *cmd, const char *value)
{
    return ts_secret(cmd, value);
}

bool muse_ts_holds_key(const char *text)
{
    return ts_holds_key(text);
}

const char *muse_ts_misplaced_key(const char *cmd, const char *value)
{
    return ts_misplaced_key(cmd, value) ? TS_ANSWER_KEY_ELSEWHERE : NULL;
}

void muse_ts_wipe(void *buf, size_t len)
{
    if (buf) {
        wipe(buf, len);
    }
}

uint32_t muse_ts_ha_epoch(void)
{
    portENTER_CRITICAL(&s_lock);
    uint32_t e = s_ha_epoch;
    portEXIT_CRITICAL(&s_lock);
    return e;
}

void muse_ts_set_ha_listener(void (*fn)(void *arg), void *arg)
{
    s_ha_arg = arg;
    s_ha_fn = fn;
}
