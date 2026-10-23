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
 * Home Assistant on the device (HA_SPEC 4.2, 9): src/ha.c runs on the
 * "muse_ha" task, the one context it needs. esp_websocket_client's task
 * copies each received chunk into PSRAM and queues it; the HA task puts the
 * messages together (ha_rx_fragment), runs the protocol, sends, and hands the
 * results to the store's queue (muse_home_store_*), which the LVGL task
 * drains. Requests come the other way: the store's backend for the prefix ""
 * queues them for the HA task.
 *
 * Settings live in NVS (namespace muse_home: ha_url, ha_token, ha_room,
 * ha_url_remote); a key that is there wins, even empty, else the Kconfig seed
 * is used. The token is never logged or echoed, nor is the remote URL: Home
 * Assistant Cloud, which ha.c tries when the LAN address doesn't answer
 * (HA_SPEC 3.7). Online there, ha.c has the transport probe the LAN address
 * (on a short-lived task: the Upgrade and HA's auth_required, never the
 * token) and switches back once it answers. The catalogue (areas and
 * entities, no states) is cached in ha_cat so a reboot shows the rooms before
 * Home Assistant answers.
 */
#include "muse_home.h"
#include "muse_home_priv.h"
#include "muse_home_redact.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_transport.h"
#include "esp_transport_ssl.h"
#include "esp_transport_tcp.h"
#include "esp_transport_ws.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "http_parser.h"
#include "nvs.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif

#include "ha.h"
#include "model.h"
#if CONFIG_MUSE_HOME_TAILSCALE
#include "muse_ts.h"
#endif

/* quiet_host_logs() keeps Home Assistant Cloud's host out of the log by setting three tags' levels at run time:
 * without per-tag levels esp_log_level_set() does nothing, or sets every tag's level. */
#if !CONFIG_LOG_DYNAMIC_LEVEL_CONTROL || CONFIG_LOG_TAG_LEVEL_IMPL_NONE
#error "CONFIG_MUSE_HOME_HA needs CONFIG_LOG_DYNAMIC_LEVEL_CONTROL and per-tag levels (not CONFIG_LOG_TAG_LEVEL_IMPL_NONE)"
#endif

static const char *TAG = "muse_ha";

#define NVS_NS "muse_home"
#define URL_MAX 128             /* ha_url: 127 characters */
#define TOKEN_MAX 512           /* ha_token: 511 */
#define QUEUE_LEN 160          /* a whole HA_MSG_MAX message in WS_BUFFER chunks, and then some */
#define TASK_STACK 6144        /* internal (NVS writes): 3.7 KB used at most, auth included */
#define TASK_PRIO 4             /* below the LVGL task (5) */
#define TASK_CORE 0             /* LVGL is on the other one (MUSE_UI_CORE) */
#define WS_TASK "muse_ha_ws"
#define WS_BUFFER 8192          /* over SPIRAM_MALLOC_ALWAYSINTERNAL: both buffers in PSRAM */
#define WS_STACK 4096          /* internal (the client creates it): 1.4 KB used, connect included */
#define WS_STACK_TLS 8192      /* wss://: the mbedTLS handshake */
#define WS_SEND_MS 5000         /* the client holds its lock while a big frame streams in */
#define WS_NET_TIMEOUT_MS 9500  /* below ha.c's 10 s connect timeout: a stop never waits on a connect */
#define PROBE_TASK "muse_ha_probe"
#if CONFIG_MUSE_HOME_TAILSCALE
/* A tailnet probe runs WireGuard's output path on its stack (ChaCha20-Poly1305, a mem_malloc and the send, under
 * lwIP's core lock): 6 KB until the bench says how much it uses (CONFIG_MUSE_HOME_HA_DEBUG logs it). PSRAM. */
#define PROBE_STACK (s_probe.ifname[0] ? 6144 : 4096)
#else
#define PROBE_STACK 4096        /* PSRAM: the probe never writes flash */
#endif
#define PROBE_STACK_TLS 8192    /* a wss:// LAN address: the mbedTLS handshake */
#define PROBE_IO_MS 5000        /* connect, Upgrade, first frame: done in 15 s, within ha.c's 20 s */
#define PROBE_MSG 128           /* HA's auth_required is about 50 bytes */
#define CHUNK_WAIT_MS 100       /* the client task holds its lock meanwhile: never longer */
#define EVENT_WAIT_MS 1000      /* open and close must arrive */
#define NET_POLL_MS 1000
#define STATE_WAIT_MS 50
#define CALL_LOG 8
#define CACHE_MAGIC 0x31434148u /* "HAC1" */
#define CACHE_SPARE_ENTRIES 64  /* NVS entries (32 B) left free after writing the cache */
#define MEM_LOG_MS 60000        /* CONFIG_MUSE_HOME_HA_DEBUG: memory once a minute */

typedef enum { EV_OPEN, EV_CLOSE, EV_DATA, EV_CALL, EV_CONNECT, EV_DROP, EV_KICK, EV_ROOM, EV_NET, EV_NET_LOST } ev_kind_t;
#if CONFIG_MUSE_HOME_TAILSCALE
#define EV_TAILNET (EV_NET_LOST + 1)   /* Home Assistant's tailnet endpoint or its tunnel changed (muse_ts.h) */
#endif

typedef struct {
    uint8_t kind;           /* ev_kind_t */
    bool fin;
    uint32_t gen;           /* the connection a socket event belongs to */
    char *data;             /* EV_DATA: PSRAM copy, freed by the HA task */
    size_t len, offset, total;
    uint32_t tag;
    ha_call_t call;         /* EV_CALL; EV_ROOM: call.id is the area id */
} ev_t;

static QueueHandle_t s_q;
static esp_websocket_client_handle_t s_client;
static volatile uint32_t s_gen;
static volatile bool s_exiting;     /* the client's task ends on its own (it reported a disconnect) */
static volatile bool s_broken;      /* a chunk was dropped: the message is lost, so is the connection */
static bool s_running;
static bool s_started, s_net;
/* The fail-back probe: the HA task starts its task and deletes it once it has reported (probe_collect), so there's
 * one at a time, as ha.h asks. */
static struct {
    TaskHandle_t task;              /* running, or done with its answer not yet handed to ha.c */
    volatile bool done, answered;
    char url[HA_URL_MAX + 32];
#if CONFIG_MUSE_HOME_TAILSCALE
    char ifname[IFNAMSIZ];          /* a tailnet probe's: the tunnel's netif, which it's bound to */
#endif
} s_probe;
static ha_state_t *s_over;          /* states the store's queue had no room for, newest per entity */
static int s_over_n;
static struct {
    uint32_t tag;
    char id[HA_ID_MAX];
} s_calls[CALL_LOG];
static int s_calls_next;
#if CONFIG_MUSE_HOME_HA_DEBUG
/* Link diagnostics (CONFIG_MUSE_HOME_HA_DEBUG): ha.c's pings and their pongs, the client's own control
 * frames, chunks the queue had no room for. Counters are per boot. */
static struct {
    uint32_t ping_id, ping_at;      /* the ping awaiting its pong (0: none) */
    uint32_t pings, pongs, lost, pong_max_ms;
    uint32_t frames, last_rx_ms;
    volatile uint32_t ctl_ping, ctl_pong, ctl_close, dropped;
} s_dbg;
#endif

/* What ha.status and the store read from other tasks. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static struct {
    ha_status_t st;
    int detail;
    bool configured, token;
    bool remote;                    /* ha.c took the remote URL */
    ha_endpoint_t ep;               /* the connection's, or the next attempt's */
    int areas, ents;
    char version[16];
    char url[URL_MAX];
    char room[HA_ID_MAX];
} s_info;
#if CONFIG_MUSE_HOME_TAILSCALE
/* Home Assistant's tailnet endpoint (HA_SPEC 3.7, 4.2): the URL ha.c has as cfg.url_tailnet ("": none), the
 * ws:// form its opens and probes go to, and the tunnel's state as ha.c was last told it; and whether muse_ts has
 * another one, waiting for the local connection to end (tailnet_check()). */
static char s_tailnet[HA_URL_MAX];
static char s_tailnet_ws[HA_URL_MAX + 32];
static bool s_tailnet_up;
static bool s_tailnet_waits;
#endif

/* ---- settings ---- */

static void setting(nvs_handle_t h, const char *key, const char *seed, char *out, size_t len)
{
    size_t n = len;
    esp_err_t err = h ? nvs_get_str(h, key, out, &n) : ESP_ERR_NVS_NOT_FOUND;
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        strlcpy(out, seed, len);
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s unreadable (%s)", key, esp_err_to_name(err));
        out[0] = '\0';
    }
}

/* The settings into url, token (TOKEN_MAX), room and remote (URL_MAX); updates s_info. */
static void load_settings(char *url, char *token, char *room, char *remote)
{
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        h = 0;
    }
    setting(h, "ha_url", CONFIG_MUSE_HOME_HA_URL, url, URL_MAX);
#if CONFIG_MUSE_HOME_TAILSCALE
    if (muse_ts_url_in_tailnet(url)) {   /* the token in clear by the default route whenever no session can run */
        ESP_LOGW(TAG, "ha_url is a tailnet address: ignored (ts.ha takes it)");
        url[0] = '\0';
    }
#endif
    setting(h, "ha_token", CONFIG_MUSE_HOME_HA_TOKEN, token, TOKEN_MAX);
    setting(h, "ha_room", CONFIG_MUSE_HOME_HA_ROOM, room, HA_ID_MAX);
    setting(h, "ha_url_remote", CONFIG_MUSE_HOME_HA_URL_REMOTE, remote, URL_MAX);
    if (h) {
        nvs_close(h);
    }
    portENTER_CRITICAL(&s_lock);
    strlcpy(s_info.url, url, sizeof(s_info.url));
    strlcpy(s_info.room, room, sizeof(s_info.room));
    s_info.token = token[0] != '\0';
    s_info.configured = url[0] && token[0];
    portEXIT_CRITICAL(&s_lock);
}

static esp_err_t save_str(const char *key, const char *value)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = value ? nvs_set_str(h, key, value) : nvs_erase_key(h, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

bool ha_port_configured(void)
{
    portENTER_CRITICAL(&s_lock);
    bool c = s_info.configured;
    portEXIT_CRITICAL(&s_lock);
    return c;
}

const char *ha_port_room(void)
{
    static char room[HA_ID_MAX];   /* the LVGL task's copy */
    portENTER_CRITICAL(&s_lock);
    memcpy(room, s_info.room, sizeof(room));
    portEXIT_CRITICAL(&s_lock);
    return room;
}

/* ---- catalogue cache (HA_SPEC 9.3) ---- */

typedef struct {
    uint8_t *p, *end;
    bool ok;
} cur_t;

static void put(cur_t *c, const void *v, size_t n)
{
    if (c->ok && (size_t)(c->end - c->p) >= n) {
        memcpy(c->p, v, n);
        c->p += n;
    } else {
        c->ok = false;
    }
}

static void put_str(cur_t *c, const char *s)
{
    put(c, s, strlen(s) + 1);
}

static void get(cur_t *c, void *v, size_t n)
{
    if (c->ok && (size_t)(c->end - c->p) >= n) {
        memcpy(v, c->p, n);
        c->p += n;
    } else {
        c->ok = false;
    }
}

static void get_str(cur_t *c, char *out, size_t len)
{
    uint8_t *nul = c->ok ? memchr(c->p, '\0', (size_t)(c->end - c->p)) : NULL;
    if (!nul || (size_t)(nul - c->p) >= len) {
        c->ok = false;
        out[0] = '\0';
        return;
    }
    memcpy(out, c->p, (size_t)(nul - c->p) + 1);
    c->p = nul + 1;
}

static void cache_save(const ha_catalog_t *cat)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    uint32_t hash = 0;
    if (nvs_get_u32(h, "ha_cat_h", &hash) == ESP_OK && hash == cat->hash) {
        nvs_close(h);
        return;
    }
    size_t cap = 16 + (size_t)cat->areas_n * (1 + HA_ID_MAX + HA_NAME_MAX)
                 + (size_t)cat->ents_n * (16 + HA_ID_MAX + HA_NAME_MAX);
    uint8_t *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        nvs_close(h);
        return;
    }
    cur_t c = { buf, buf + cap, true };
    uint32_t magic = CACHE_MAGIC;
    uint8_t areas = (uint8_t)cat->areas_n, ents = (uint8_t)cat->ents_n;
    put(&c, &magic, 4);
    put(&c, &areas, 1);
    put(&c, &ents, 1);
    for (int i = 0; i < cat->areas_n; i++) {
        put(&c, &cat->areas[i].floor, 1);
        put_str(&c, cat->areas[i].id);
        put_str(&c, cat->areas[i].name);
    }
    for (int i = 0; i < cat->ents_n; i++) {
        const ha_entity_t *e = &cat->ents[i];
        put(&c, &e->kind, 1);
        put(&c, &e->area, 1);
        put(&c, &e->flags, 2);
        put(&c, &e->ct_min, 2);
        put(&c, &e->ct_max, 2);
        put(&c, &e->step, 1);
        put(&c, &e->sp_min, 2);
        put(&c, &e->sp_max, 2);
        put(&c, &e->sp_step, 1);
        put(&c, &e->hvac_modes, 1);
        put_str(&c, e->id);
        put_str(&c, e->name);
    }
    size_t n = (size_t)(c.p - buf);
    nvs_stats_t stats;
    bool room = nvs_get_stats(NULL, &stats) == ESP_OK && stats.free_entries * 32 > n + CACHE_SPARE_ENTRIES * 32;
    if (!c.ok || !room) {
        ESP_LOGW(TAG, "catalogue not cached (%u bytes, %s)", (unsigned)n, c.ok ? "NVS too full" : "too big");
    } else if (nvs_set_blob(h, "ha_cat", buf, n) == ESP_OK && nvs_set_u32(h, "ha_cat_h", cat->hash) == ESP_OK
               && nvs_commit(h) == ESP_OK) {
        ESP_LOGI(TAG, "catalogue cached (%u bytes)", (unsigned)n);
    }
    heap_caps_free(buf);
    nvs_close(h);
}

ha_catalog_t *ha_port_cached_catalog(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return NULL;
    }
    size_t n = 0;
    uint8_t *buf = NULL;
    ha_catalog_t *cat = NULL;
    if (nvs_get_blob(h, "ha_cat", NULL, &n) == ESP_OK && n > 6) {
        buf = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        cat = heap_caps_calloc(1, sizeof(*cat), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (buf && cat && nvs_get_blob(h, "ha_cat", buf, &n) == ESP_OK) {
        cur_t c = { buf, buf + n, true };
        uint32_t magic = 0;
        uint8_t areas = 0, ents = 0;
        get(&c, &magic, 4);
        get(&c, &areas, 1);
        get(&c, &ents, 1);
        c.ok = c.ok && magic == CACHE_MAGIC && areas <= HA_AREAS_MAX && ents <= HA_ENTITIES_MAX;
        cat->areas_n = areas;
        cat->ents_n = ents;
        for (int i = 0; c.ok && i < areas; i++) {
            get(&c, &cat->areas[i].floor, 1);
            get_str(&c, cat->areas[i].id, HA_ID_MAX);
            get_str(&c, cat->areas[i].name, HA_NAME_MAX);
        }
        for (int i = 0; c.ok && i < ents; i++) {
            ha_entity_t *e = &cat->ents[i];
            get(&c, &e->kind, 1);
            get(&c, &e->area, 1);
            get(&c, &e->flags, 2);
            get(&c, &e->ct_min, 2);
            get(&c, &e->ct_max, 2);
            get(&c, &e->step, 1);
            get(&c, &e->sp_min, 2);
            get(&c, &e->sp_max, 2);
            get(&c, &e->sp_step, 1);
            get(&c, &e->hvac_modes, 1);
            get_str(&c, e->id, HA_ID_MAX);
            get_str(&c, e->name, HA_NAME_MAX);
            c.ok = c.ok && e->kind < HA_KIND_COUNT && e->area < areas;
            e->st = (ha_state_t){ .avail = HA_AVAIL_UNKNOWN, .level = HA_UNSET, .ct = HA_UNSET, .sp = HA_UNSET,
                                  .lo = HA_UNSET, .hi = HA_UNSET, .cur = HA_UNSET, .hum = HA_UNSET,
                                  .hvac = HA_HVAC_COUNT };
            memcpy(e->st.id, e->id, sizeof(e->st.id));
        }
        nvs_get_u32(h, "ha_cat_h", &cat->hash);
        if (!c.ok) {
            ESP_LOGW(TAG, "cached catalogue unreadable: ignored");
            heap_caps_free(cat);
            cat = NULL;
        }
    } else {
        heap_caps_free(cat);
        cat = NULL;
    }
    heap_caps_free(buf);
    nvs_close(h);
    return cat;
}

/* ---- transport: esp_websocket_client ---- */

/* From the client's task, which holds the client's lock (sends wait on it): a chunk waits at most
 * CHUNK_WAIT_MS, then the message counts as lost; open and close wait up to EVENT_WAIT_MS while the
 * connection is current. */
static void post_socket_event(ev_t *ev)
{
    int limit = ev->kind == EV_DATA ? CHUNK_WAIT_MS : EVENT_WAIT_MS;
    for (int waited = 0; waited < limit; waited += CHUNK_WAIT_MS) {
        if (xQueueSend(s_q, ev, pdMS_TO_TICKS(CHUNK_WAIT_MS)) == pdTRUE) {
            return;
        }
        if (ev->gen != s_gen) {
            break;
        }
    }
    if (ev->kind == EV_DATA && ev->gen == s_gen) {
        s_broken = true;
#if CONFIG_MUSE_HOME_HA_DEBUG
        s_dbg.dropped++;
#endif
    }
    heap_caps_free(ev->data);
}

static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    (void)arg;
    (void)base;
    const esp_websocket_event_data_t *d = event_data;
    ev_t ev = { .gen = s_gen };
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ev.kind = EV_OPEN;
        break;
#if CONFIG_MUSE_HOME_HA_DEBUG
    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGW(TAG, "ws error: type %d, tls 0x%x, sock errno %d, handshake %d", (int)d->error_handle.error_type,
                 (unsigned)d->error_handle.esp_tls_last_esp_err, d->error_handle.esp_transport_sock_errno,
                 d->error_handle.esp_ws_handshake_status_code);
        return;
#endif
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
#if CONFIG_MUSE_HOME_HA_DEBUG
        ESP_LOGI(TAG, "ws %s (error type %d, sock errno %d)", id == WEBSOCKET_EVENT_CLOSED ? "closed" : "disconnected",
                 (int)d->error_handle.error_type, d->error_handle.esp_transport_sock_errno);
#endif
        s_exiting = true;   /* auto-reconnect is off: the client's task ends after this */
        ev.kind = EV_CLOSE;
        break;
    case WEBSOCKET_EVENT_DATA:
        if ((d->op_code != 0x1 && d->op_code != 0x0) || d->payload_len <= 0 || d->data_len < 0) {
#if CONFIG_MUSE_HOME_HA_DEBUG
            if (d->op_code == 0x9) {
                s_dbg.ctl_ping++;
            } else if (d->op_code == 0xA) {
                s_dbg.ctl_pong++;
            } else if (d->op_code == 0x8) {
                s_dbg.ctl_close++;
                ESP_LOGI(TAG, "ws close frame from the server (%d bytes)", d->data_len);
            }
#endif
            return;   /* pings, pongs, close and binary frames: the client's own business */
        }
        ev.kind = EV_DATA;
        ev.fin = d->fin;
        ev.len = (size_t)d->data_len;
        ev.offset = (size_t)d->payload_offset;
        ev.total = (size_t)d->payload_len;
        ev.data = heap_caps_malloc(ev.len ? ev.len : 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!ev.data) {
            s_broken = true;
            return;
        }
        memcpy(ev.data, d->data_ptr, ev.len);
        break;
    default:
        return;
    }
    post_socket_event(&ev);
}

/* Stops the client and waits for its task to be gone; later events of this connection are ignored. */
static void ws_stop(void)
{
    s_gen++;
    if (!s_client || !s_running) {
        return;
    }
    if (!s_exiting) {
        esp_websocket_client_stop(s_client);
    }
    for (int i = 0; i < 200 && xTaskGetHandle(WS_TASK); i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (xTaskGetHandle(WS_TASK)) {
        ESP_LOGW(TAG, "the client's task hasn't ended yet");   /* the next open fails and backs off */
        return;
    }
    s_running = false;
}

#if CONFIG_MUSE_HOME_TAILSCALE
/* url, an open's or a probe's, is the tailnet endpoint's. */
static bool tailnet_url(const char *url)
{
    return s_tailnet_ws[0] && strcmp(url, s_tailnet_ws) == 0;
}
#endif

static int ws_open(void *ctx, const char *url)
{
    (void)ctx;
    static char client_url[HA_URL_MAX + 32];
    bool tls = strncmp(url, "wss://", 6) == 0;
    ws_stop();
    if (s_running) {
        return -1;
    }
#if CONFIG_MUSE_HOME_TAILSCALE
    /* The tailnet only through its tunnel, the client's socket bound to the tunnel's netif, so nothing for that
     * address leaves by the default route, a retransmission included, whatever the timing of the tunnel's
     * events (HA_SPEC 4.2). The name is the client's from its init. */
    static char client_if[IFNAMSIZ];
    struct ifreq ifr = { 0 };
    if (tailnet_url(url) && !muse_ts_tunnel_ifname(ifr.ifr_name, sizeof(ifr.ifr_name))) {
        ESP_LOGW(TAG, "not connecting to the tailnet: its tunnel is down");
        return -1;
    }
    if (s_client && strcmp(ifr.ifr_name, client_if) != 0) {
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
    }
#endif
    /* Another endpoint gets a client of its own, made once its task is gone. esp_websocket_client_set_uri() keeps
     * the last URL's port (and user info) when the new one has none, so wss://<id>.ui.nabu.casa after ws://...:8123
     * would go to port 8123, and the task's stack is set at init. Every start makes the task and the transport
     * (TLS included) again anyway: a client kept across endpoints would save only its own allocations, its two
     * buffers (PSRAM) and about 1 KB of internal RAM. */
    if (s_client && strcmp(url, client_url) != 0) {
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
    }
    if (!s_client) {
        esp_websocket_client_config_t cfg = {
            .uri = url,
            .task_name = WS_TASK,
            .task_stack = tls ? WS_STACK_TLS : WS_STACK,
            .task_prio = TASK_PRIO,
            .buffer_size = WS_BUFFER,
            .disable_auto_reconnect = true,   /* ha.c owns the backoff */
            .network_timeout_ms = WS_NET_TIMEOUT_MS,
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
            .crt_bundle_attach = esp_crt_bundle_attach,
#endif
        };
#if CONFIG_MUSE_HOME_TAILSCALE
        if (ifr.ifr_name[0]) {
            cfg.if_name = &ifr;   /* copied */
        }
#endif
        s_client = esp_websocket_client_init(&cfg);
        if (!s_client) {
            return -1;
        }
        strlcpy(client_url, url, sizeof(client_url));
#if CONFIG_MUSE_HOME_TAILSCALE
        strlcpy(client_if, ifr.ifr_name, sizeof(client_if));
#endif
        esp_websocket_register_events(s_client, WEBSOCKET_EVENT_ANY, ws_event, NULL);
    }
    s_gen++;
    s_exiting = false;
    s_broken = false;
    if (esp_websocket_client_start(s_client) != ESP_OK) {
        return -1;
    }
    s_running = true;
    return 0;
}

#if CONFIG_MUSE_HOME_HA_DEBUG
static uint32_t now_ms(void);

/* The id of a short message ({"id":N,"type":"..."}), 0 if it has none. */
static uint32_t msg_id(const char *text, size_t len)
{
    const char *p = len < 128 ? strstr(text, "\"id\":") : NULL;
    return p ? (uint32_t)strtoul(p + 5, NULL, 10) : 0;
}

/* An unanswered ping is a lost pong once another goes out or the connection ends. */
static void ping_lost(const char *why)
{
    if (s_dbg.ping_id) {
        s_dbg.lost++;
        ESP_LOGW(TAG, "ping %u: no pong (%s; %u ms since, last rx %u ms ago)", (unsigned)s_dbg.ping_id, why,
                 (unsigned)(now_ms() - s_dbg.ping_at), (unsigned)(now_ms() - s_dbg.last_rx_ms));
        s_dbg.ping_id = 0;
    }
}

static void ping_sent(const char *text, size_t len)
{
    if (len < 64 && strstr(text, "\"type\":\"ping\"")) {
        ping_lost("pinged again");
        s_dbg.ping_id = msg_id(text, len);
        s_dbg.ping_at = now_ms();
        s_dbg.pings++;
        ESP_LOGI(TAG, "ping %u sent (last rx %u ms ago)", (unsigned)s_dbg.ping_id,
                 (unsigned)(s_dbg.ping_at - s_dbg.last_rx_ms));
    }
}

static void frame_received(const ev_t *ev)
{
    s_dbg.frames++;
    s_dbg.last_rx_ms = now_ms();
    if (ev->offset == 0 && ev->fin && ev->len == ev->total && ev->len < 64 && s_dbg.ping_id) {
        char text[64];
        memcpy(text, ev->data, ev->len);
        text[ev->len] = '\0';
        if (strstr(text, "\"type\":\"pong\"") && msg_id(text, ev->len) == s_dbg.ping_id) {
            uint32_t ms = s_dbg.last_rx_ms - s_dbg.ping_at;
            s_dbg.pongs++;
            s_dbg.pong_max_ms = ms > s_dbg.pong_max_ms ? ms : s_dbg.pong_max_ms;
            ESP_LOGI(TAG, "pong %u after %u ms", (unsigned)s_dbg.ping_id, (unsigned)ms);
            s_dbg.ping_id = 0;
        }
    }
}
#endif

static int ws_send(void *ctx, const char *text, size_t len)
{
    (void)ctx;
    if (!s_client || !s_running || s_exiting) {
        return -1;
    }
#if CONFIG_MUSE_HOME_HA_DEBUG
    ping_sent(text, len);
#endif
    return esp_websocket_client_send_text(s_client, text, (int)len, pdMS_TO_TICKS(WS_SEND_MS)) < 0 ? -1 : 0;
}

static void ws_close(void *ctx)
{
    (void)ctx;
#if CONFIG_MUSE_HOME_TAILSCALE
    if (s_tailnet[0] && !s_tailnet_up) {
        muse_ts_abort(s_tailnet);   /* the tunnel is down: a connection there goes with an RST, not a FIN */
    }
#endif
    ws_stop();
}

/* HA answers at url if, after the Upgrade, its first message is auth_required. The Upgrade and a close frame are all
 * this sends: never the token. */
static bool probe_hello(const char *url)
{
    struct http_parser_url u;
    http_parser_url_init(&u);
    if (http_parser_parse_url(url, strlen(url), 0, &u) != 0 || !(u.field_set & (1 << UF_HOST))) {
        return false;
    }
    bool tls = strncmp(url, "wss://", 6) == 0;
    char host[HA_URL_MAX], path[HA_URL_MAX];
    snprintf(host, sizeof(host), "%.*s", (int)u.field_data[UF_HOST].len, url + u.field_data[UF_HOST].off);
    snprintf(path, sizeof(path), "%.*s", (int)u.field_data[UF_PATH].len, url + u.field_data[UF_PATH].off);
    int port = (u.field_set & (1 << UF_PORT)) ? u.port : tls ? 443 : 80;
    esp_transport_handle_t base = tls ? esp_transport_ssl_init() : esp_transport_tcp_init();
    esp_transport_handle_t ws = base ? esp_transport_ws_init(base) : NULL;
    bool answered = false;
#if CONFIG_MUSE_HOME_TAILSCALE
    struct ifreq ifr = { 0 };   /* the transport points at it until it's destroyed */
#endif
    if (ws) {
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        if (tls) {
            esp_transport_ssl_crt_bundle_attach(base, esp_crt_bundle_attach);
        }
#endif
#if CONFIG_MUSE_HOME_TAILSCALE
        if (s_probe.ifname[0]) {
            strlcpy(ifr.ifr_name, s_probe.ifname, sizeof(ifr.ifr_name));
            esp_transport_tcp_set_interface_name(base, &ifr);   /* bound to the tunnel's netif (HA_SPEC 4.2) */
        }
#endif
        esp_transport_ws_set_path(ws, path[0] ? path : "/");
        if (esp_transport_connect(ws, host, port, PROBE_IO_MS) >= 0) {
            char msg[PROBE_MSG];
            int n = esp_transport_read(ws, msg, sizeof(msg) - 1, PROBE_IO_MS);
            if (n > 0 && esp_transport_ws_get_read_opcode(ws) == WS_TRANSPORT_OPCODES_TEXT) {
                msg[n] = '\0';
                answered = strstr(msg, "\"auth_required\"") != NULL;
            }
            esp_transport_ws_send_raw(ws, WS_TRANSPORT_OPCODES_CLOSE | WS_TRANSPORT_OPCODES_FIN, NULL, 0, PROBE_IO_MS);
        }
        esp_transport_close(ws);
        esp_transport_destroy(ws);
    }
    if (base) {
        esp_transport_destroy(base);
    }
    return answered;
}

static void probe_task(void *arg)
{
    (void)arg;
    s_probe.answered = probe_hello(s_probe.url);
#if CONFIG_MUSE_HOME_HA_DEBUG
    ESP_LOGI(TAG, "probe: %u bytes of stack never used", (unsigned)uxTaskGetStackHighWaterMark(NULL));
#endif
    s_probe.done = true;
    vTaskSuspend(NULL);   /* the HA task deletes it */
}

/* ha.h's probe op (the fail-back, HA_SPEC 3.7): on a task of its own, its stack in PSRAM, beside the connection. */
static int ws_probe(void *ctx, const char *url)
{
    (void)ctx;
    if (s_probe.task || strlen(url) >= sizeof(s_probe.url)) {
        return -1;   /* one at a time: the last one hasn't reported */
    }
#if CONFIG_MUSE_HOME_TAILSCALE
    s_probe.ifname[0] = '\0';
    if (tailnet_url(url) && !muse_ts_tunnel_ifname(s_probe.ifname, sizeof(s_probe.ifname))) {
        return -1;   /* the tailnet only through its tunnel */
    }
#endif
    strlcpy(s_probe.url, url, sizeof(s_probe.url));
    s_probe.done = false;
    bool tls = strncmp(url, "wss://", 6) == 0;
    if (xTaskCreatePinnedToCoreWithCaps(probe_task, PROBE_TASK, tls ? PROBE_STACK_TLS : PROBE_STACK, NULL, TASK_PRIO,
                                        &s_probe.task, TASK_CORE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_probe.task = NULL;
        return -1;
    }
    return 0;
}

/* From the HA task: a probe that has reported is deleted and its answer goes to ha.c, which ignores one that came
 * after its 20 s. Only then can the next one start. */
static void probe_collect(void)
{
    if (!s_probe.task || !s_probe.done) {
        return;
    }
    vTaskDeleteWithCaps(s_probe.task);
    s_probe.task = NULL;
    ha_on_probe(s_probe.answered);
}

/* ---- sink: to the store ---- */

static int link_of(ha_status_t st)
{
    switch (st) {
    case HA_CONNECTING:
    case HA_AUTH:
        return MODEL_LINK_CONNECTING;
    case HA_SYNCING:
        return MODEL_LINK_SYNCING;
    case HA_ONLINE:
        return MODEL_LINK_ONLINE;
    case HA_STARTING:
        return MODEL_LINK_STARTING;
    case HA_OFFLINE:
        return MODEL_LINK_OFFLINE;
    case HA_AUTH_FAILED:
        return MODEL_LINK_AUTH_FAILED;
    case HA_TOO_LARGE:
        return MODEL_LINK_TOO_LARGE;
    default:
        return MODEL_LINK_NONE;
    }
}

/* The endpoint the Settings row names (HA_SPEC 7.4): none without a fallback. */
static int via_of(ha_endpoint_t ep)
{
    if (!ha_has_remote() && !ha_has_tailnet()) {
        return MODEL_VIA_NONE;
    }
    return ep == HA_EP_REMOTE ? MODEL_VIA_REMOTE : ep == HA_EP_TAILNET ? MODEL_VIA_TAILNET : MODEL_VIA_LOCAL;
}

static void sink_status(void *ctx, ha_status_t st, int detail)
{
    (void)ctx;
    ha_endpoint_t ep = ha_endpoint();
    portENTER_CRITICAL(&s_lock);
    bool changed = st != s_info.st;
    s_info.st = st;
    s_info.detail = detail;
    s_info.ep = ep;
    portEXIT_CRITICAL(&s_lock);
    if (changed && st == HA_ONLINE) {
        ESP_LOGI(TAG, "online: %d entities; free internal %u, PSRAM %u, HA stack %u", detail,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned)uxTaskGetStackHighWaterMark(NULL));
    } else if (changed) {
        ESP_LOGI(TAG, "%s", ha_status_name(st));
    }
    muse_home_store_link(link_of(st), detail, via_of(ep));
}

static void sink_catalog(void *ctx, ha_catalog_t *cat)
{
    (void)ctx;
    portENTER_CRITICAL(&s_lock);
    s_info.areas = cat->areas_n;
    s_info.ents = cat->ents_n;
    strlcpy(s_info.version, cat->version, sizeof(s_info.version));
    portEXIT_CRITICAL(&s_lock);
    cache_save(cat);
    s_over_n = 0;   /* the catalogue's states are newer */
    muse_home_store_catalog(cat);
}

/* To the store's queue; when it's full, the newest state per entity waits here. */
static void sink_state(void *ctx, const ha_state_t *st)
{
    (void)ctx;
    if (st->avail != HA_AVAIL_OK) {
        ESP_LOGI(TAG, "%s %s", st->id, st->avail == HA_AVAIL_UNAVAILABLE ? "unavailable" : "unknown");
    } else if (st->level != HA_UNSET) {
        ESP_LOGI(TAG, "%s %s level %d", st->id, st->on ? "on" : "off", st->level);
    } else {
        ESP_LOGI(TAG, "%s %s", st->id, st->on ? "on" : "off");
    }
    if (!s_over_n && muse_home_store_state(st, pdMS_TO_TICKS(STATE_WAIT_MS))) {
        return;
    }
    for (int i = 0; i < s_over_n; i++) {
        if (strcmp(s_over[i].id, st->id) == 0) {
            s_over[i] = *st;
            return;
        }
    }
    if (s_over && s_over_n < HA_ENTITIES_MAX) {
        s_over[s_over_n++] = *st;
    } else {
        ESP_LOGW(TAG, "%s: state dropped", st->id);
    }
}

static void flush_states(void)
{
    int k = 0;
    while (k < s_over_n && muse_home_store_state(&s_over[k], 0)) {
        k++;
    }
    if (k) {
        memmove(s_over, s_over + k, (size_t)(s_over_n - k) * sizeof(*s_over));
        s_over_n -= k;
    }
}

static void sink_result(void *ctx, uint32_t tag, bool ok)
{
    (void)ctx;
    for (int i = 0; i < CALL_LOG; i++) {
        if (s_calls[i].tag == tag && tag) {
            ESP_LOGI(TAG, "call %s %s", s_calls[i].id, ok ? "ok" : "failed");
            s_calls[i].tag = 0;
            break;
        }
    }
    muse_home_store_result(tag, ok);
}

/* ---- the HA task ---- */

static void ha_log(int level, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    const char *m = strncmp(buf, "ha: ", 4) == 0 ? buf + 4 : buf;
    if (level <= 0) {
        ESP_LOGE(TAG, "%s", m);
    } else if (level == 1) {
        ESP_LOGW(TAG, "%s", m);
    } else if (level == 2) {
        ESP_LOGI(TAG, "%s", m);
    } else {
        ESP_LOGD(TAG, "%s", m);
    }
}

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void *psram_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n);
}

/* Whether the URL's host is Home Assistant Cloud's (*.nabu.casa): private, as the remote URL is (HA_SPEC 4.2). */
static bool cloud_host(const char *url)
{
    static const char suffix[] = ".nabu.casa";
    const char *host = strstr(url, "://");
    host = host ? host + 3 : url;
    size_t n = strcspn(host, "/?#");
    for (size_t i = n; i > 0; i--) {
        if (host[i - 1] == '@') {
            host += i;
            n -= i;
            break;
        }
    }
    size_t port = strcspn(host, ":");
    n = port < n ? port : n;
    if (n && host[n - 1] == '.') {
        n--;
    }
    size_t k = sizeof(suffix) - 1;
    return n > k && !strncasecmp(host + n - k, suffix, k);
}

/* Whether the log would show less of the URL than it holds (muse_home_redact()): a Home Assistant Cloud host, a
 * tailnet address or MagicDNS name, or a numeric host lwIP may read as one. */
static bool private_url(const char *url)
{
    char shown[URL_MAX];
    strlcpy(shown, url, sizeof(shown));
    muse_home_redact(shown, true);
    return strcmp(shown, url) != 0;
}

/* esp-tls, the WebSocket transport and its client name the host they connect to in some error lines (esp-tls on a
 * DNS failure). The remote's host is private (HA_SPEC 4.2), and so is a local URL's the log masks (private_url(); a
 * Cloud one only as a seed: ha.url refuses one): while either is set, those three log nothing. */
static void quiet_host_logs(bool quiet)
{
    static const char *const tags[] = { "esp-tls", "transport_ws", "websocket_client" };
    static esp_log_level_t saved[sizeof(tags) / sizeof(tags[0])];
    static bool quieted;
    if (quiet == quieted) {
        return;
    }
    for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); i++) {
        if (quiet) {
            saved[i] = esp_log_level_get(tags[i]);
        }
        esp_log_level_set(tags[i], quiet ? ESP_LOG_NONE : saved[i]);
    }
    quieted = quiet;
}

#if CONFIG_MUSE_HOME_TAILSCALE
/* muse_ts's tailnet endpoint, for ha.c's cfg.url_tailnet: "" while there's none (HA_SPEC 4.2). */
static void tailnet_load(void)
{
    if (!muse_ts_ha_tailnet_url(s_tailnet, sizeof(s_tailnet))) {
        s_tailnet[0] = '\0';
    }
    if (!s_tailnet[0] || !ha_ws_url(s_tailnet, s_tailnet_ws, sizeof(s_tailnet_ws))) {
        s_tailnet_ws[0] = '\0';
    }
}

/*
 * The tunnel's state for ha.c (HA_SPEC 4.2): up only while muse_ts says Home Assistant's node is reachable
 * through it at url_tailnet itself. Down, ha.c closes its connection there in this call, and ws_close() aborts
 * it (an RST: lwIP would otherwise go on retransmitting what wasn't acknowledged, the token included, by
 * whatever route is left); a tailnet probe in flight is aborted here, since ha.c only ignores its answer.
 * Cheap and idempotent: the HA task calls it on every pass, so a down event lost on a full queue costs one
 * pass at most.
 */
static void tailnet_update(void)
{
    char url[48];   /* "http://100.x.y.z:port" */
    bool up = s_tailnet[0] && muse_ts_ha_url(url, sizeof(url)) && strcmp(url, s_tailnet) == 0;
    if (!up && s_tailnet_up && s_probe.task && s_probe.ifname[0]) {
        muse_ts_abort(s_tailnet);
    }
    s_tailnet_up = up;
    ha_set_tailnet_up(up);
}
#endif

/* ha_init with the settings as they are now (the token is copied there and wiped here). */
static void apply_settings(void)
{
    static const ha_transport_t transport = { .open = ws_open, .send = ws_send, .close = ws_close, .probe = ws_probe };
    static const ha_sink_t sink = {
        .status = sink_status, .catalog = sink_catalog, .state = sink_state, .result = sink_result,
    };
    char url[URL_MAX], room[HA_ID_MAX], remote[URL_MAX];
    char *token = heap_caps_malloc(TOKEN_MAX, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!token) {
        return;
    }
    load_settings(url, token, room, remote);
    ha_config_t cfg = {
        .url = url,
        .url_remote = remote,
        .token = token,
        .home_area = room,
        .now_ms = now_ms,
        .alloc = psram_alloc,
        .free = heap_caps_free,
        .log = ha_log,
        .seed = esp_random(),
    };
#if CONFIG_MUSE_HOME_TAILSCALE
    tailnet_load();
    cfg.url_tailnet = s_tailnet;
#endif
    ha_init(&cfg, &transport, &sink);
    memset(token, 0, TOKEN_MAX);
    free(token);
    bool has_remote = ha_has_remote();
#if CONFIG_MUSE_HOME_TAILSCALE
    s_tailnet_up = false;   /* ha_init starts with the tunnel down: its state now */
    tailnet_update();
    /* Home Assistant's tailnet address is private too */
    quiet_host_logs(has_remote || private_url(url) || ha_has_tailnet());
#else
    quiet_host_logs(has_remote || private_url(url));
#endif
    portENTER_CRITICAL(&s_lock);
    s_info.remote = has_remote;
    portEXIT_CRITICAL(&s_lock);
    s_started = false;
    if (!ha_port_configured()) {
        ESP_LOGI(TAG, "not set up: send ha.url and ha.token, then ha.connect");
        sink_status(NULL, HA_OFF, 0);
    } else {
        sink_status(NULL, HA_OFFLINE, 0);   /* until there's an IP */
    }
}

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
    (void)data;
    ev_t ev = { .kind = id == IP_EVENT_STA_GOT_IP ? EV_NET : EV_NET_LOST };
    xQueueSend(s_q, &ev, pdMS_TO_TICKS(100));
}

/* An address: connect, or, if ha.c still thinks it's connected (an AP roam), start over at once. */
static void net_up(void)
{
    s_net = true;
    if (!ha_port_configured()) {
        return;
    }
    ha_status_t st = ha_status();
    if (!s_started) {
        s_started = true;
        ha_start();
    } else if (st == HA_CONNECTING || st == HA_AUTH || st == HA_SYNCING || st == HA_ONLINE || st == HA_STARTING) {
        ha_reconnect();
    } else {
        ha_kick();
    }
}

#if CONFIG_MUSE_HOME_TAILSCALE
/* A connection, or an attempt under way, on local. */
static bool local_in_use(void)
{
    ha_status_t st = ha_status();
    return (st == HA_CONNECTING || st == HA_AUTH || st == HA_SYNCING || st == HA_ONLINE || st == HA_STARTING)
           && ha_endpoint() == HA_EP_LOCAL;
}

/*
 * EV_TAILNET, and every pass of the HA task: the tunnel's state, and a new tailnet endpoint (another ts.ha,
 * or another address its name resolves to, the first one included). ha.h has no setter for that, so ha.c
 * takes it by starting over, as after any settings change: local first, one catalogue hand-off (HA_SPEC 4.2).
 * That drops the connection in use, so a connection or an attempt on local keeps it waiting until that ends
 * (a name resolves on every boot, a few seconds after the local connection is up, and no endpoint beats
 * local): until then ha.c keeps the old endpoint, up only while muse_ts_ha_url() still answers it. Anywhere
 * else it starts over at once: a connection on the tailnet is the old address's, and the tailnet comes before
 * the remote (HA_SPEC 3.7), so from the remote, or offline, the panel gets there after local's tries, or, while
 * its tunnel isn't up yet, through the fail-back's probes once it is. What a tunnel coming up calls for, a try
 * now or a probe round soon, ha.c does itself (ha_set_tailnet_up()).
 */
static void tailnet_check(void)
{
    char url[48];
    if (!muse_ts_ha_tailnet_url(url, sizeof(url))) {
        url[0] = '\0';
    }
    tailnet_update();
    if (strcmp(url, s_tailnet) == 0) {
        s_tailnet_waits = false;
        return;
    }
    if (s_started && local_in_use()) {
        if (!s_tailnet_waits) {
            s_tailnet_waits = true;
            ESP_LOGI(TAG, "Home Assistant's tailnet address changed: taken when the local connection ends");
        }
        return;
    }
    s_tailnet_waits = false;
    if (s_started) {
        ESP_LOGI(TAG, "Home Assistant's tailnet address changed: starting over");
    }
    ha_stop();
    apply_settings();
    if (s_net) {
        net_up();
    }
}
#endif

static void handle(ev_t *ev)
{
    bool socket = ev->kind == EV_OPEN || ev->kind == EV_CLOSE || ev->kind == EV_DATA;
    if (socket && ev->gen != s_gen) {
        heap_caps_free(ev->data);   /* a connection already closed */
        return;
    }
    switch (ev->kind) {
    case EV_OPEN:
        ha_on_open();
        break;
    case EV_CLOSE:
#if CONFIG_MUSE_HOME_HA_DEBUG
        ping_lost("connection closed");
#endif
        ws_stop();
        ha_on_close();
        break;
    case EV_DATA:
#if CONFIG_MUSE_HOME_HA_DEBUG
        frame_received(ev);
#endif
        ha_rx_fragment(ev->data, ev->len, ev->offset, ev->total, ev->fin);
        heap_caps_free(ev->data);
        break;
    case EV_CALL:
        s_calls[s_calls_next].tag = ev->tag;
        strlcpy(s_calls[s_calls_next].id, ev->call.id, sizeof(s_calls[0].id));
        s_calls_next = (s_calls_next + 1) % CALL_LOG;
        if (!ha_call(&ev->call, ev->tag)) {
            sink_result(NULL, ev->tag, false);
        }
        break;
    case EV_CONNECT:
        ha_stop();
        apply_settings();
        if (s_net) {
            net_up();
        }
        break;
    case EV_DROP:
        ESP_LOGI(TAG, "dropping the connection (ha.drop)");
        ws_stop();
        ha_on_close();
        break;
    case EV_KICK:
        ha_kick();
        break;
    case EV_ROOM: {
        char saved[HA_ID_MAX];
        portENTER_CRITICAL(&s_lock);
        memcpy(saved, s_info.room, sizeof(saved));
        strlcpy(s_info.room, ev->call.id, sizeof(s_info.room));
        portEXIT_CRITICAL(&s_lock);
        if (strcmp(saved, ev->call.id) != 0 && save_str("ha_room", ev->call.id) != ESP_OK) {
            ESP_LOGW(TAG, "default room not saved");
        }
        break;
    }
    case EV_NET:
        net_up();
        break;
    case EV_NET_LOST:   /* the socket is half-open now: don't wait for the ping to notice */
        ESP_LOGI(TAG, "lost the IP address");
        s_net = false;
        if (s_running) {
            ws_stop();
            ha_on_close();
        }
        break;
#if CONFIG_MUSE_HOME_TAILSCALE
    case EV_TAILNET:
        tailnet_check();
        break;
#endif
    }
}

static void ha_task(void *arg)
{
    (void)arg;
    apply_settings();
    if (esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL, NULL) != ESP_OK
        || esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_ip_event, NULL, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "no IP events: polling for an address");
    }
    TickType_t tick = xTaskGetTickCount(), net_check = 0;
#if CONFIG_MUSE_HOME_HA_DEBUG
    TickType_t mem_log = tick;
#endif
    for (;;) {
        ev_t ev;
        if (xQueueReceive(s_q, &ev, pdMS_TO_TICKS(HA_TICK_MS)) == pdTRUE) {
#if CONFIG_MUSE_HOME_TAILSCALE
            tailnet_check();   /* before the event: a tunnel that went down meanwhile is down for it */
#endif
            handle(&ev);
        }
        probe_collect();
#if CONFIG_MUSE_HOME_TAILSCALE
        tailnet_check();   /* and on every pass, HA_TICK_MS apart at most, before ha_tick() acts on an answer */
#endif
        TickType_t now = xTaskGetTickCount();
        if (!s_net && now - net_check >= pdMS_TO_TICKS(NET_POLL_MS)) {
            net_check = now;
            if (have_ip()) {
                net_up();
            }
        }
        if (s_broken) {
            s_broken = false;
            ESP_LOGW(TAG, "a message was lost: reconnecting");
            ws_stop();
            ha_on_close();
        }
        if (now - tick >= pdMS_TO_TICKS(HA_TICK_MS)) {
            tick = now;
            ha_tick();
        }
        if (s_over_n) {
            flush_states();
        }
#if CONFIG_MUSE_HOME_HA_DEBUG
        if (now - mem_log >= pdMS_TO_TICKS(MEM_LOG_MS)) {
            mem_log = now;
            ESP_LOGI(TAG, "mem: internal %u (min %u), PSRAM %u (min %u), HA stack %u, %s",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                     (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
                     (unsigned)uxTaskGetStackHighWaterMark(NULL), ha_status_name(ha_status()));
            ESP_LOGI(TAG, "link: pings %u, pongs %u (max %u ms), lost %u; frames %u, last rx %u ms ago; "
                     "client pings %u, pongs %u, closes %u; chunks dropped %u",
                     (unsigned)s_dbg.pings, (unsigned)s_dbg.pongs, (unsigned)s_dbg.pong_max_ms, (unsigned)s_dbg.lost,
                     (unsigned)s_dbg.frames, (unsigned)(now_ms() - s_dbg.last_rx_ms), (unsigned)s_dbg.ctl_ping,
                     (unsigned)s_dbg.ctl_pong, (unsigned)s_dbg.ctl_close, (unsigned)s_dbg.dropped);
            TaskHandle_t ws = xTaskGetHandle(WS_TASK);
            if (ws) {
                ESP_LOGI(TAG, "mem: client stack %u", (unsigned)uxTaskGetStackHighWaterMark(ws));
            }
        }
#endif
    }
}

/* The store's backend for every id the relays don't take. */
static esp_err_t ha_backend(const muse_home_req_t *req)
{
    portENTER_CRITICAL(&s_lock);
    bool online = s_info.st == HA_ONLINE;
    portEXIT_CRITICAL(&s_lock);
    if (!online) {
        return ESP_ERR_INVALID_STATE;
    }
    ev_t ev = { .kind = EV_CALL, .tag = req->tag };
    ha_call_init(&ev.call, req->id);
    ev.call.on = req->on;
    ev.call.level = req->level;
    ev.call.ct = req->ct;
    ev.call.sp = req->setpoint_x10;
    ev.call.hvac = req->hvac;
    ev.call.stop = req->stop;
    return xQueueSend(s_q, &ev, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}

static void post(ev_kind_t kind)
{
    ev_t ev = { .kind = kind };
    if (s_q) {
        xQueueSend(s_q, &ev, pdMS_TO_TICKS(100));
    }
}

void ha_port_set_room(const char *area_id)
{
    ev_t ev = { .kind = EV_ROOM };
    strlcpy(ev.call.id, area_id ? area_id : "", sizeof(ev.call.id));
    if (!s_q || xQueueSend(s_q, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "default room not saved");
    }
}

void ha_port_retry(void)
{
    post(EV_KICK);
}

#if CONFIG_MUSE_HOME_TAILSCALE
/* On the Tailscale task (muse_ts_set_ha_listener): post only, never block, and to the front of the queue, so a
 * tunnel that went down is acted on before socket data already queued (HA_SPEC 4.2). */
static void on_tailnet(void *arg)
{
    (void)arg;
    ev_t ev = { .kind = EV_TAILNET };
    char url[48];
    if (s_q && xQueueSendToFront(s_q, &ev, 0) != pdTRUE && !muse_ts_ha_url(url, sizeof(url))) {
        ESP_LOGE(TAG, "tailnet down event not queued");   /* the HA task's next pass finds it down anyway */
    }
}
#endif

void ha_port_start(void)
{
#if CONFIG_MUSE_HOME_TAILSCALE
    /* First, so nothing below keeps it from starting; its listener posts nothing before s_q exists. */
    muse_ts_set_ha_listener(on_tailnet, NULL);
    muse_ts_start();
#endif
    char url[URL_MAX], room[HA_ID_MAX], remote[URL_MAX];
    char *token = heap_caps_malloc(TOKEN_MAX, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!token) {
        return;
    }
    load_settings(url, token, room, remote);   /* what the store's init reads */
    memset(token, 0, TOKEN_MAX);
    free(token);
    s_q = xQueueCreateWithCaps(QUEUE_LEN, sizeof(ev_t), MALLOC_CAP_SPIRAM);
    s_over = heap_caps_calloc(HA_ENTITIES_MAX, sizeof(*s_over), MALLOC_CAP_SPIRAM);
    if (!s_q || !s_over || muse_home_add_backend("", ha_backend) != ESP_OK
        || xTaskCreatePinnedToCore(ha_task, "muse_ha", TASK_STACK, NULL, TASK_PRIO, NULL, TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "can't start");
    }
}

/* ---- setup commands ---- */

#if CONFIG_MUSE_HOME_HA_DEBUG
static bool parse_int(const char *v, int *out)
{
    char *end;
    long n = strtol(v, &end, 10);
    if (!*v || *end) {
        return false;
    }
    *out = (int)n;
    return true;
}

/* "light.storage_spot,on=1,level=30,ct=2700,sp=215,hvac=1,stop=1" */
static const char *request(char *v)
{
    char *save = NULL;
    char *id = strtok_r(v, ",", &save);
    if (!id) {
        return "error: ha.req=ENTITY_ID,on=1|level=N|ct=K|sp=X10|hvac=N|stop=1";
    }
    muse_home_req_t req;
    muse_home_req_init(&req, id);
    for (char *kv = strtok_r(NULL, ",", &save); kv; kv = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(kv, '=');
        int n;
        if (!eq || !parse_int(eq + 1, &n)) {
            return "error: bad field";
        }
        *eq = '\0';
        int *field = !strcmp(kv, "on") ? &req.on : !strcmp(kv, "level") ? &req.level : !strcmp(kv, "ct") ? &req.ct
                     : !strcmp(kv, "sp") ? &req.setpoint_x10 : !strcmp(kv, "hvac") ? &req.hvac
                     : !strcmp(kv, "stop") ? &req.stop : NULL;
        if (!field) {
            return "error: bad field";
        }
        *field = n;
    }
    switch (muse_home_request_ex(&req)) {
    case ESP_OK:
        return "ok";
    case ESP_ERR_NOT_FOUND:
        return "error: no such entity";
    case ESP_ERR_INVALID_ARG:
        return "error: value out of range";
    default:
        return "error: not ready";
    }
}
#endif

/* ha.url past its scheme, which the caller has checked: a host (a name, an IPv4 address, or an IPv6 one in brackets),
 * maybe a port and a path, and nothing else: no user:password@, query or fragment. (Nor anything like a secret,
 * which the caller refuses first: muse_home_name_looks_secret().) */
static bool plain_url(const char *url)
{
    static const char path_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~/%";
    const char *host = strstr(url, "://") + 3;
    const char *path = host + strcspn(host, "/");
    const char *port;
    if (*host == '[') {
        const char *close = memchr(host, ']', (size_t)(path - host));
        if (!close || !memchr(host, ':', (size_t)(close - host)) ||
            !muse_home_host_ok(host + 1, (size_t)(close - host - 1))) {
            return false;
        }
        port = close + 1;
        if (port < path && *port != ':') {
            return false;
        }
    } else {
        port = memchr(host, ':', (size_t)(path - host));
        port = port ? port : path;
        if (!muse_home_host_ok(host, (size_t)(port - host))) {
            return false;
        }
    }
    if (port < path) {
        size_t digits = (size_t)(path - port - 1);
        long n = strtol(port + 1, NULL, 10);
        if (!digits || digits > 5 || strspn(port + 1, "0123456789") < digits || n < 1 || n > 65535) {
            return false;
        }
    }
    return strspn(path, path_chars) == strlen(path);
}

/* Home Assistant's area ids: slugify()'s small letters, digits and '_' (an area of old has 32 hex digits). */
#define AREA_ID_CHARS "abcdefghijklmnopqrstuvwxyz0123456789_"

bool muse_home_command(const char *cmd, const char *value, char *res, size_t len)
{
    if (strncmp(cmd, "ha.", 3) != 0) {
        return false;
    }
    const char *c = cmd + 3;
    const char *v = value ? value : "";
    const char *out = "ok";
    if (!strcmp(c, "url")) {   /* "" clears it */
        char ws[URL_MAX + 32];
        bool scheme = !strncmp(v, "http://", 7) || !strncmp(v, "https://", 8) || !strncmp(v, "ws://", 5) ||
                      !strncmp(v, "wss://", 6);
        if (strlen(v) >= URL_MAX) {
            out = "error: URL too long";
        } else if (*v && (!scheme || !ha_ws_url(v, ws, sizeof(ws)))) {
            out = "error: not an http(s) or ws(s) URL";
        } else if (cloud_host(v)) {
            out = "error: Home Assistant Cloud: use ha.remote";
#if CONFIG_MUSE_HOME_TAILSCALE
        } else if (muse_ts_url_in_tailnet(v)) {
            out = "error: a tailnet address goes in ts.ha";
#endif
        } else if (muse_home_name_looks_secret(v)) {
            out = "error: looks like a secret";
        } else if (*v && !plain_url(v)) {
            out = "error: not an http(s) or ws(s) URL";
        } else if (save_str("ha_url", v) != ESP_OK) {
            out = "error: not saved";
        } else {
            out = "ok: ha.connect applies it";
        }
    } else if (!strcmp(c, "token") || !strcmp(c, "token+")) {
        char *token = heap_caps_calloc(1, TOKEN_MAX, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        size_t n = TOKEN_MAX;
        nvs_handle_t h;
        if (token && c[5] == '+' && nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
            if (nvs_get_str(h, "ha_token", token, &n) != ESP_OK) {
                token[0] = '\0';
            }
            nvs_close(h);
        }
        if (!token) {
            out = "error: no memory";
        } else if (strlen(token) + strlen(v) >= TOKEN_MAX) {
            out = "error: token too long";
        } else {
            strlcat(token, v, TOKEN_MAX);
            out = save_str("ha_token", token) == ESP_OK ? "ok: ha.connect applies it" : "error: not saved";
        }
        if (token) {
            memset(token, 0, TOKEN_MAX);
            free(token);
        }
    } else if (!strcmp(c, "room")) {
        if (strlen(v) >= HA_ID_MAX) {
            out = "error: too long";
        } else if (strspn(v, AREA_ID_CHARS) < strlen(v)) {
            out = "error: not an area id";   /* never kept for the status to show */
        } else {
            muse_home_store_room(v);   /* the room's area on the LVGL task, then saved */
        }
    } else if (!strcmp(c, "remote")) {   /* Home Assistant Cloud: TLS only, like ha.c; "" clears it */
        char ws[URL_MAX + 32];
        bool tls = !strncmp(v, "https://", 8) || !strncmp(v, "wss://", 6);
        if (strlen(v) >= URL_MAX) {
            out = "error: URL too long";
        } else if (*v && (!tls || !ha_ws_url(v, ws, sizeof(ws)))) {
            out = "error: not an https or wss URL";
        } else if (save_str("ha_url_remote", v) != ESP_OK) {
            out = "error: not saved";
        } else {
            out = "ok: ha.connect applies it";
        }
    } else if (!strcmp(c, "connect")) {
        post(EV_CONNECT);
    } else if (!strcmp(c, "forget")) {
        if (save_str("ha_url", NULL) != ESP_OK || save_str("ha_token", NULL) != ESP_OK
            || save_str("ha_room", NULL) != ESP_OK || save_str("ha_url_remote", NULL) != ESP_OK) {
            out = "error: not erased";
        }
        post(EV_CONNECT);   /* back to the seeds, if any */
    } else if (!strcmp(c, "status")) {
        out = "ok";   /* the status characteristic, or the console's @ha line */
#if CONFIG_MUSE_HOME_HA_DEBUG
    } else if (!strcmp(c, "req")) {
        char *copy = strdup(v);
        out = copy ? request(copy) : "error: no memory";
        free(copy);
    } else if (!strcmp(c, "test")) {
        int on;
        if (!parse_int(v, &on) || on < 0 || on > 1) {
            out = "error: ha.test=1 or ha.test=0";
        } else {
            muse_home_req_t req;
            muse_home_req_init(&req, "light.storage_spot");
            req.on = on;
            out = muse_home_request_ex(&req) == ESP_OK ? "ok" : "error: light.storage_spot not there (yet)";
        }
    } else if (!strcmp(c, "drop")) {
        post(EV_DROP);
#endif
    } else {
        out = "error: unknown ha command";
    }
    snprintf(res, len, "%s", out);
    return true;
}

/* Only what's safe to show anywhere: quotes and backslashes in a URL become '?'. */
static void json_safe(char *s)
{
    for (; *s; s++) {
        if (*s == '"' || *s == '\\' || (unsigned char)*s < 0x20) {
            *s = '?';
        }
    }
}

int muse_home_ha_status_json(char *out, size_t len, bool full)
{
    portENTER_CRITICAL(&s_lock);
    ha_status_t st = s_info.st;
    int areas = s_info.areas, ents = s_info.ents;
    bool token = s_info.token, remote = s_info.remote;
    ha_endpoint_t ep = s_info.ep;
    char version[sizeof(s_info.version)], url[sizeof(s_info.url)], room[sizeof(s_info.room)];
    memcpy(version, s_info.version, sizeof(version));
    memcpy(url, s_info.url, sizeof(url));
    memcpy(room, s_info.room, sizeof(room));
    portEXIT_CRITICAL(&s_lock);
    json_safe(version);
    muse_home_redact(url, true);   /* as the setup commands' log shows it */
    json_safe(url);
    json_safe(room);
    if (!full) {
        return snprintf(out, len, "{\"state\":\"%s\",\"entities\":%d,\"room\":\"%s\"}", ha_status_name(st), ents,
                        room);
    }
    /* The remote URL never: only whether there is one and which endpoint the link uses. */
    return snprintf(out, len,
                    "{\"state\":\"%s\",\"version\":\"%s\",\"areas\":%d,\"entities\":%d,\"room\":\"%s\","
                    "\"cards\":%d,\"token\":%s,\"url\":\"%s\",\"remote\":%s,\"via\":\"%s\"}",
                    ha_status_name(st), version, areas, ents, room, muse_home_store_room_cards(),
                    token ? "true" : "false", url, remote ? "true" : "false", ha_endpoint_name(ep));
}
