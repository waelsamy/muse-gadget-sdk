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

/**
 * Home Assistant WebSocket protocol (ha.h, HA_SPEC 3). One connection, one context. Each sync step's JSON tree is
 * freed before the next request; the device map and the candidate list live only between their steps. The context
 * keeps its own copy of the catalogue (the mirror) to apply compressed diffs and to answer ha_call().
 *
 * Endpoints (HA_SPEC 3.7), in order: local, the tailnet (only while the host says its tunnel is up), the remote. An
 * attempt stays on local (then on the tailnet) until the last FAILOVER_STRIKES attempts there all ended before HA asked
 * for the token; then it moves on to the next usable endpoint. A remote attempt that fails or drops sends the next one
 * to local (the strikes stay, so one more failure on each is enough to come back); HA asking for the token on local or
 * the tailnet clears that endpoint's strikes, and ha_start / ha_kick / ha_reconnect clear all of them. The backoff
 * runs across the endpoints as before. The tailnet is never opened or probed while its tunnel is down: 100.64/10 is
 * carrier-grade NAT space, so the packets (and a plain ws:// token) would leave by the default route. The tunnel going
 * down acts at once (a switch to local that was waiting for quiet becomes the next attempt). Its coming up always puts
 * the tailnet back in the order; it also acts (a try now, or the next probe round soon) at most once per
 * TUNNEL_DAMP_MS, and not that long after it cut a connection, and never resets the strikes, the backoff or the probe
 * interval: a flapping tunnel costs about what the backoff allows.
 *
 * Fail-back: online on the remote or the tailnet, the transport probes the better endpoints (no token; from the remote
 * local, then the tailnet; from the tailnet local) PROBE_FIRST_MS after going online, then at twice the interval up to
 * PROBE_MAX_MS. When one answers, the connection is closed once quiet (no call in flight or queued, none sent, answered
 * or timed out for QUIET_MS), and that endpoint is tried with the backoff started over; the switch, successful or not,
 * counts toward the probe interval (the next round waits twice as long). A failure there before HA answers gets no
 * second try (the order goes on). The interval starts over after 60 s online on local, or a start, kick or reconnect;
 * the tunnel coming up brings the next round forward, never the interval.
 */
#include "ha.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"

#define PEND_MAX      16
#define CALLS_MAX     8        /* in flight */
#define FLOORS_MAX    16
#define DEV_ID_MAX    40
#define CONNECT_MS    10000    /* TCP + Upgrade: the panel's Wi-Fi has multi-second latency spells */
#define AUTH_MS       10000
#define CONFIG_MS     10000
#define LIST_MS       20000
#define SUBSCRIBE_MS  15000
#define CALL_MS       5000
#define PING_IDLE_MS  30000
#define PONG_MS       15000    /* per ping; any message received counts as an answer */
#define PING_TRIES    2        /* pings without any answer before the connection counts as lost */
#define STARTING_MS   5000     /* get_config again while HA starts */
#define STARTING_MAX  300000
#define RESYNC_MS     3000     /* after the last registry event */
#define BACKOFF_RESET 60000    /* online this long: the next failure starts the backoff over */
#define TOO_LARGE_MS  300000
#define LOG_BODY_MAX  160
#define FAILOVER_STRIKES 2     /* attempts in a row on local (or the tailnet) that end before HA answers: the next one
                                  goes to the next endpoint */
#define PROBE_FIRST_MS 60000   /* online on the remote or the tailnet this long: the first probe round; then 2, 4, 5 min
                                  (+-20 %) */
#define PROBE_MAX_MS  300000
#define PROBE_MS      20000    /* a probe without an answer by then: that endpoint does not answer */
#define QUIET_MS      3000     /* a fail-back switch waits until no call was sent, answered or timed out this long */
#define TUNNEL_DAMP_MS 300000  /* the tunnel coming up acts at most once this long, and not this long after it cut a
                                  connection: a flapping tunnel must not undo the backoff and the probe interval */

typedef enum {
    PH_IDLE, PH_CONNECTING, PH_AUTH_REQ, PH_AUTH_OK, PH_CONFIG, PH_STARTING, PH_FLOORS, PH_AREAS, PH_DEVICES,
    PH_ENTITIES, PH_SUBSCRIBE, PH_ONLINE,
} phase_t;

typedef enum { P_FREE, P_CALL, P_UNSUB } pend_kind_t;

typedef struct {
    uint32_t id;
    uint8_t kind;
    uint32_t tag;
    uint32_t deadline;
    char ent[HA_ID_MAX];
} pend_t;

typedef struct {
    bool busy;          /* a call in flight */
    bool queued;
    uint8_t last_mode;  /* climate: the last mode that was not off */
    uint32_t qtag;
    ha_call_t q;
} slot_t;

typedef struct {
    char id[DEV_ID_MAX];
    int8_t area;
    uint16_t mask;      /* domains of its entities (DOM_*) */
} devrec_t;

typedef struct {
    char id[HA_ID_MAX];
    uint8_t area;
    uint8_t kind;
    uint16_t ord;       /* registry order */
} cand_t;

/* Domains of interest: the five shown ones, then the ones that make a switch on the same device auxiliary. */
static const char * const DOMAINS[] = { "light", "switch", "fan", "cover", "climate", "camera", "vacuum",
                                        "media_player", "lock", "alarm_control_panel" };
#define DOM_COUNT  10
#define DOM_PRIMARY_MASK 0x3fd   /* every domain above but switch */

static const char * const HVAC_NAMES[HA_HVAC_COUNT] = { "off", "cool", "heat", "heat_cool", "auto", "dry", "fan_only" };
static const char * const ACTION_NAMES[] = { "", "off", "idle", "cooling", "heating", "drying", "fan" };

/* The context: one block from cfg.alloc (the device's PSRAM: 22 KB would not fit its internal RAM). */
typedef struct {
    ha_config_t cfg;
    ha_transport_t t;
    ha_sink_t s;
    char url[HA_URL_MAX];
    char url_remote[HA_URL_MAX];
    char url_tailnet[HA_URL_MAX];
    char token[HA_TOKEN_MAX];
    char home[HA_ID_MAX];
    bool started;
    bool conn;              /* a socket is open (or opening) */
    bool remote;            /* url_remote is usable (wss://, or plain with cfg.remote_insecure) */
    bool tailnet;           /* url_tailnet is usable */
    bool tailnet_up;        /* ha_set_tailnet_up(): its tunnel is up, with its route */
    uint8_t ep;             /* ha_endpoint_t of the connection; not connected: of the next attempt */
    int strikes[2];         /* local / tailnet attempts in a row that ended before HA asked for the token */
    bool trial;             /* this attempt is a fail-back's: a failure before HA answers goes on with the order */
    bool kick_due;          /* the tailnet came up (for this attempt): if it fails, the next one goes at once */
    uint32_t tunnel_at;     /* an up-edge last acted or the tunnel last cut a connection (0: never): TUNNEL_DAMP_MS */
    int probes;             /* probe rounds and fail-backs since local last stayed online: the probe interval */
    uint32_t probe_at;      /* online on the remote or the tailnet: the next probe round (0: none) */
    uint32_t probe_end;     /* a probe in flight: when it counts as unanswered (0: none in flight) */
    uint8_t probe_ep;       /* the endpoint that probe checks */
    uint32_t back_by;       /* a probe was answered: switch before this, once quiet (0: no switch) */
    uint8_t back_ep;        /* the endpoint that answered */
    uint32_t call_at;       /* a call last sent, answered or timed out (0: none): a switch waits for quiet */
    phase_t ph;
    ha_status_t st;
    int st_detail;
    uint8_t st_ep;          /* the endpoint the last status was reported with */
    uint32_t next_id;
    uint32_t step_id;       /* the pending sync request */
    uint32_t deadline;      /* the current phase's */
    uint32_t retry_at;      /* PH_IDLE: next attempt (0 none); PH_STARTING: next get_config */
    int attempt;
    uint32_t starting_since;
    uint32_t online_since;
    uint32_t last_rx;
    uint32_t ping_id;
    uint32_t ping_at;
    uint32_t ping_deadline;
    int ping_tries;
    uint32_t ents_sub;      /* the live subscribe_entities id */
    bool reg_subscribed;    /* the three registry subscriptions on this connection */
    uint32_t reg_ids[3];
    uint32_t resync_at;     /* 0: none due */
    bool resync;            /* the sync running is a re-sync: status stays ONLINE, calls keep working */
    bool ready;             /* catalogue synced on this connection */
    bool fahrenheit;
    bool handed;            /* a catalogue went to the sink since ha_init */
    uint32_t handed_hash;
    char version[16];
    uint32_t rng;
    /* sync scratch */
    struct { char id[HA_ID_MAX]; int8_t level; } floors[FLOORS_MAX];
    int floors_n;
    ha_area_t areas[HA_AREAS_MAX];
    int areas_n;
    devrec_t * devs;
    int devs_n;
    cand_t * cands;
    int cands_n;
    int home_i;             /* the panel's area index while capping */
    /* mirror */
    ha_catalog_t * cat;
    slot_t slots[HA_ENTITIES_MAX];
    pend_t pend[PEND_MAX];
    /* receive assembly */
    char * rx;
    size_t rx_cap, rx_len, rx_frame;
} ha_ctx_t;

static ha_ctx_t * H;                    /* NULL before ha_init() and when its allocation failed */
static void * (*ctx_alloc)(size_t);     /* cfg.alloc / cfg.free, kept outside the block that they allocate */
static void (*ctx_free)(void *);

/* ---- small helpers ---- */

static void logf_(int level, const char * fmt, ...)
{
    if(!H || !H->cfg.log) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    H->cfg.log(level, "%s", buf);
}
#define LOGE(...) logf_(0, __VA_ARGS__)
#define LOGW(...) logf_(1, __VA_ARGS__)
#define LOGI(...) logf_(2, __VA_ARGS__)
#define LOGD(...) logf_(3, __VA_ARGS__)

static void * xalloc(size_t n)
{
    return ctx_alloc ? ctx_alloc(n) : malloc(n);
}

static void xfree(void * p)
{
    if(!p) return;
    if(ctx_free) ctx_free(p);
    else free(p);
}

static uint32_t now(void)
{
    return H->cfg.now_ms ? H->cfg.now_ms() : 0;
}

static bool due(uint32_t t)
{
    return (int32_t)(now() - t) >= 0;
}

static void copy_str(char * dst, size_t len, const char * src)
{
    if(!len) return;
    size_t n = src ? strlen(src) : 0;
    if(n >= len) {
        n = len - 1;
        while(n > 0 && ((unsigned char)src[n] & 0xc0) == 0x80) n--;   /* cut on a UTF-8 boundary */
    }
    if(n) memcpy(dst, src, n);
    dst[n] = '\0';
}

static const char * jstr(const cJSON * o, const char * key)
{
    const cJSON * v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static bool jnum(const cJSON * o, const char * key, double * out)
{
    const cJSON * v = cJSON_GetObjectItemCaseSensitive(o, key);
    if(!cJSON_IsNumber(v)) return false;
    *out = v->valuedouble;
    return true;
}

static int16_t round16(double v)
{
    v = v < 0 ? v - 0.5 : v + 0.5;
    if(v > 32767) v = 32767;
    if(v < -32767) v = -32767;
    return (int16_t)v;
}

/* A temperature in HA's unit -> 0.1 °C. */
static int16_t temp_x10(double v)
{
    return round16(H->fahrenheit ? (v - 32.0) * 50.0 / 9.0 : v * 10.0);
}

static int domain_of(const char * eid)
{
    const char * dot = strchr(eid, '.');
    if(!dot) return -1;
    size_t n = (size_t)(dot - eid);
    for(int i = 0; i < DOM_COUNT; i++) {
        if(strlen(DOMAINS[i]) == n && strncmp(DOMAINS[i], eid, n) == 0) return i;
    }
    return -1;
}

static int hvac_parse(const char * s)
{
    for(int i = 0; i < HA_HVAC_COUNT; i++) {
        if(strcmp(s, HVAC_NAMES[i]) == 0) return i;
    }
    return HA_HVAC_COUNT;
}

static uint32_t rnd(void)
{
    H->rng = H->rng * 1103515245u + 12345u;
    return H->rng >> 8;
}

/* JSON string body (no quotes) of s into out. */
static void json_escape(const char * s, char * out, size_t len)
{
    size_t o = 0;
    for(; *s && o + 7 < len; s++) {
        unsigned char ch = (unsigned char)*s;
        if(ch == '"' || ch == '\\') {
            out[o++] = '\\';
            out[o++] = (char)ch;
        }
        else if(ch < 0x20) o += (size_t)snprintf(out + o, len - o, "\\u%04x", ch);
        else out[o++] = (char)ch;
    }
    out[o] = '\0';
}

const char * ha_status_name(ha_status_t st)
{
    static const char * const names[] = { "off", "connecting", "auth", "syncing", "online", "starting", "offline",
                                          "auth_failed", "too_large" };
    return (unsigned)st < sizeof(names) / sizeof(names[0]) ? names[st] : "?";
}

const char * ha_endpoint_name(ha_endpoint_t ep)
{
    return ep == HA_EP_REMOTE ? "remote" : ep == HA_EP_TAILNET ? "tailnet" : "local";
}

/* Reported when the status, its detail or the endpoint changes (the sink reads ha_endpoint()). */
static void set_status(ha_status_t st, int detail)
{
    if(st == H->st && detail == H->st_detail && H->ep == H->st_ep) return;
    H->st = st;
    H->st_detail = detail;
    H->st_ep = H->ep;
    if(H->s.status) H->s.status(H->s.ctx, st, detail);
}

void ha_call_init(ha_call_t * c, const char * id)
{
    memset(c, 0, sizeof(*c));
    copy_str(c->id, sizeof(c->id), id);
    c->on = c->level = c->ct = c->sp = c->hvac = c->stop = -1;
}

/* ---- URL and names ---- */

bool ha_ws_url(const char * url, char * out, size_t len)
{
    if(!url || !*url) return false;
    const char * scheme = "ws://";
    const char * p = url;
    if(strncmp(p, "http://", 7) == 0) p += 7;
    else if(strncmp(p, "https://", 8) == 0) {
        p += 8;
        scheme = "wss://";
    }
    else if(strncmp(p, "ws://", 5) == 0) p += 5;
    else if(strncmp(p, "wss://", 6) == 0) {
        p += 6;
        scheme = "wss://";
    }
    size_t n = strlen(p);
    while(n > 0 && p[n - 1] == '/') n--;
    if(n == 0) return false;
    static const char suffix[] = "/api/websocket";
    bool has = n >= sizeof(suffix) - 1 && strncmp(p + n - (sizeof(suffix) - 1), suffix, sizeof(suffix) - 1) == 0;
    if(!strchr(p, '/') || (size_t)(strchr(p, '/') - p) >= n) has = false;
    int w = snprintf(out, len, "%s%.*s%s", scheme, (int)n, p, has ? "" : suffix);
    return w > 0 && (size_t)w < len;
}

/* A word's comparison key: ASCII letters and digits lowercased, other bytes kept, apostrophes (' and U+2019) and a
 * possessive "s" after one dropped. */
static size_t word_key(const char * s, const char * end, char * key, size_t len)
{
    size_t k = 0;
    while(s < end && k + 1 < len) {
        unsigned char ch = (unsigned char)*s;
        bool apos = ch == '\'';
        size_t skip = 1;
        if(ch == 0xe2 && end - s >= 3 && (unsigned char)s[1] == 0x80 && (unsigned char)s[2] == 0x99) {
            apos = true;
            skip = 3;
        }
        if(apos) {
            s += skip;
            if(s < end && (*s == 's' || *s == 'S') && s + 1 == end) s++;
            continue;
        }
        if(ch >= 'A' && ch <= 'Z') key[k++] = (char)(ch + 32);
        else if((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch >= 0x80) key[k++] = (char)ch;
        s++;
    }
    key[k] = '\0';
    return k;
}

/* The next word of *p with a non-empty key: its key in key, *p moved past it. False at the end. */
static bool next_word(const char ** p, char * key, size_t len)
{
    while(**p) {
        while(**p == ' ') (*p)++;
        if(!**p) return false;
        const char * s = *p;
        while(**p && **p != ' ') (*p)++;
        if(word_key(s, *p, key, len)) return true;
    }
    return false;
}

void ha_strip_name(const char * area, const char * friendly, char * out, size_t len)
{
    if(!friendly) friendly = "";
    while(*friendly == ' ' || *friendly == '\t') friendly++;
    const char * start = friendly;
    if(area && *area) {
        const char * a = area;
        const char * f = friendly;
        char ka[HA_NAME_MAX], kf[HA_NAME_MAX];
        bool match = true, any = false;
        while(next_word(&a, ka, sizeof(ka))) {
            any = true;
            if(!next_word(&f, kf, sizeof(kf)) || strcmp(ka, kf) != 0) {
                match = false;
                break;
            }
        }
        if(match && any) {
            while(*f == ' ') f++;
            if(*f) start = f;   /* never stripped to nothing */
        }
    }
    copy_str(out, len, start);
    size_t n = strlen(out);
    while(n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t')) out[--n] = '\0';
}

/* ---- sending ---- */

static uint32_t send_raw(const char * text)
{
    if(!H->conn || !H->t.send) return 0;
    size_t n = strlen(text);
    if(H->t.send(H->t.ctx, text, n) < 0) {
        LOGW("ha: send failed");
        return 0;
    }
    if(n <= LOG_BODY_MAX && !strstr(text, "access_token")) LOGD("ha: > %s", text);
    return 1;
}

/* A message with the next id: fmt continues after {"id":N, */
static uint32_t send_msg(const char * fmt, ...)
{
    char body[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    uint32_t id = H->next_id++;
    char msg[600];
    snprintf(msg, sizeof(msg), "{\"id\":%u,%s}", (unsigned)id, body);
    return send_raw(msg) ? id : 0;
}

static pend_t * pend_add(uint32_t id, pend_kind_t kind, uint32_t tag, const char * ent, uint32_t ms)
{
    for(int i = 0; i < PEND_MAX; i++) {
        pend_t * p = &H->pend[i];
        if(p->kind != P_FREE) continue;
        p->id = id;
        p->kind = (uint8_t)kind;
        p->tag = tag;
        p->deadline = now() + ms;
        copy_str(p->ent, sizeof(p->ent), ent ? ent : "");
        return p;
    }
    return NULL;
}

static pend_t * pend_find(uint32_t id)
{
    for(int i = 0; i < PEND_MAX; i++) {
        if(H->pend[i].kind != P_FREE && H->pend[i].id == id) return &H->pend[i];
    }
    return NULL;
}

static int calls_in_flight(void)
{
    int n = 0;
    for(int i = 0; i < PEND_MAX; i++) n += H->pend[i].kind == P_CALL;
    return n;
}

static int ent_index(const char * id)
{
    if(!H->cat) return -1;
    for(int i = 0; i < H->cat->ents_n; i++) {
        if(strcmp(H->cat->ents[i].id, id) == 0) return i;
    }
    return -1;
}

static void result(uint32_t tag, bool ok)
{
    if(H->s.result) H->s.result(H->s.ctx, tag, ok);
}

/* A call went out, was answered or timed out: the panel is in use (a fail-back switch waits for QUIET_MS). */
static void call_mark(void)
{
    H->call_at = now();
    if(!H->call_at) H->call_at = 1;
}

/* ---- service calls ---- */

static void temp_text(int32_t x10, bool fahrenheit, char * out, size_t len)
{
    if(fahrenheit) x10 = x10 * 9 / 5 + 320;
    snprintf(out, len, "%s%d.%d", x10 < 0 ? "-" : "", (int)(abs((int)x10) / 10), (int)(abs((int)x10) % 10));
}

static int32_t clamp32(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

size_t ha_call_format(const ha_entity_t * e, const ha_call_t * c, uint32_t id, int last_mode, bool fahrenheit,
                      char * buf, size_t len)
{
    static const char * const dom[HA_KIND_COUNT] = { "light", "switch", "fan", "cover", "climate" };
    const char * svc = NULL;
    char data[192] = "";
    switch(e->kind) {
        case HA_LIGHT:
            if(c->ct >= 0 && (e->flags & HA_F_CT)) {
                int32_t k = clamp32(c->ct, e->ct_min, e->ct_max);
                k = clamp32((k + 25) / 50 * 50, e->ct_min, e->ct_max);
                svc = "turn_on";
                int n = snprintf(data, sizeof(data), "\"color_temp_kelvin\":%d", (int)k);
                if(c->level > 0 && (e->flags & HA_F_LEVEL))
                    snprintf(data + n, sizeof(data) - (size_t)n, ",\"brightness_pct\":%d", (int)clamp32(c->level, 1, 100));
            }
            else if(c->level >= 0) {
                svc = c->level > 0 ? "turn_on" : "turn_off";
                if(c->level > 0 && (e->flags & HA_F_LEVEL))
                    snprintf(data, sizeof(data), "\"brightness_pct\":%d", (int)clamp32(c->level, 1, 100));
            }
            else if(c->on >= 0) svc = c->on ? "turn_on" : "turn_off";
            break;
        case HA_SWITCH:
            if(c->on >= 0) svc = c->on ? "turn_on" : "turn_off";
            else if(c->level >= 0) svc = c->level > 0 ? "turn_on" : "turn_off";
            break;
        case HA_FAN:
            if(c->level >= 0 && (e->flags & HA_F_SPEED)) {
                if(c->level == 0) svc = "turn_off";
                else {
                    int32_t pct = clamp32(c->level, 1, 100);
                    if(e->step > 0) {
                        int32_t steps = (100 + e->step / 2) / e->step;
                        int32_t n = clamp32((pct * steps + 50) / 100, 1, steps);
                        pct = (n * 100 + steps / 2) / steps;
                    }
                    svc = "set_percentage";
                    snprintf(data, sizeof(data), "\"percentage\":%d", (int)pct);
                }
            }
            else if(c->on >= 0) svc = c->on ? "turn_on" : "turn_off";
            else if(c->level >= 0) svc = c->level > 0 ? "turn_on" : "turn_off";
            break;
        case HA_COVER:
            if(c->stop > 0) svc = "stop_cover";
            else if(c->level >= 0 && (e->flags & HA_F_POSITION)) {
                svc = "set_cover_position";
                snprintf(data, sizeof(data), "\"position\":%d", (int)clamp32(c->level, 0, 100));
            }
            else if(c->on >= 0) svc = c->on ? "open_cover" : "close_cover";
            else if(c->level >= 0) svc = c->level > 0 ? "open_cover" : "close_cover";
            break;
        case HA_CLIMATE: {
            int mode = -1;
            if(c->hvac >= 0 && c->hvac < HA_HVAC_COUNT) mode = c->hvac;
            else if(c->sp < 0 && c->on >= 0) {
                if(!c->on) mode = HA_HVAC_OFF;
                else if(last_mode > HA_HVAC_OFF && last_mode < HA_HVAC_COUNT && (e->hvac_modes & (1u << last_mode))) mode = last_mode;
                else {
                    static const uint8_t pref[] = { HA_HVAC_COOL, HA_HVAC_HEAT_COOL, HA_HVAC_HEAT, HA_HVAC_AUTO };
                    for(size_t i = 0; i < sizeof(pref) && mode < 0; i++) {
                        if(e->hvac_modes & (1u << pref[i])) mode = pref[i];
                    }
                }
            }
            if(mode >= 0) {
                svc = "set_hvac_mode";
                snprintf(data, sizeof(data), "\"hvac_mode\":\"%s\"", HVAC_NAMES[mode]);
            }
            else if(c->sp >= 0) {
                int32_t sp = c->sp;
                if(e->sp_max > e->sp_min) sp = clamp32(sp, e->sp_min, e->sp_max);
                char a[16], b[16];
                svc = "set_temperature";
                if(e->st.hvac == HA_HVAC_HEAT_COOL && (e->flags & HA_F_RANGE)) {
                    int32_t half = e->st.lo != HA_UNSET && e->st.hi != HA_UNSET && e->st.hi > e->st.lo ?
                                   (e->st.hi - e->st.lo) / 2 : 10;
                    temp_text(sp - half, fahrenheit, a, sizeof(a));
                    temp_text(sp + half, fahrenheit, b, sizeof(b));
                    snprintf(data, sizeof(data), "\"target_temp_low\":%s,\"target_temp_high\":%s", a, b);
                }
                else {
                    temp_text(sp, fahrenheit, a, sizeof(a));
                    snprintf(data, sizeof(data), "\"temperature\":%s", a);
                }
            }
            break;
        }
        default:
            break;
    }
    if(!svc) return 0;
    int n;
    if(data[0]) n = snprintf(buf, len, "{\"id\":%u,\"type\":\"call_service\",\"domain\":\"%s\",\"service\":\"%s\","
                             "\"target\":{\"entity_id\":\"%s\"},\"service_data\":{%s}}", (unsigned)id, dom[e->kind],
                             svc, e->id, data);
    else n = snprintf(buf, len, "{\"id\":%u,\"type\":\"call_service\",\"domain\":\"%s\",\"service\":\"%s\","
                      "\"target\":{\"entity_id\":\"%s\"}}", (unsigned)id, dom[e->kind], svc, e->id);
    return n > 0 && (size_t)n < len ? (size_t)n : 0;
}

static bool call_send(int idx, const ha_call_t * c, uint32_t tag)
{
    ha_entity_t * e = &H->cat->ents[idx];
    char msg[512];
    uint32_t id = H->next_id;
    if(!ha_call_format(e, c, id, H->slots[idx].last_mode, H->fahrenheit, msg, sizeof(msg))) {
        LOGW("ha: %s: nothing to call for this request", e->id);
        return false;
    }
    H->next_id++;
    if(!send_raw(msg)) return false;
    call_mark();
    if(!pend_add(id, P_CALL, tag, e->id, CALL_MS)) {
        LOGW("ha: pending table full");
        return false;
    }
    H->slots[idx].busy = true;
    LOGD("ha: call %s (id %u)", e->id, (unsigned)id);
    return true;
}

/* A call finished (or failed) for entity id: the next one queued for it, else one queued anywhere, goes out. */
static void call_next(const char * ent)
{
    int idx = ent_index(ent);
    if(idx >= 0) H->slots[idx].busy = false;
    for(int pass = 0; pass < 2 && H->cat; pass++) {
        for(int i = 0; i < H->cat->ents_n && calls_in_flight() < CALLS_MAX; i++) {
            slot_t * s = &H->slots[i];
            if(!s->queued || s->busy || (pass == 0 && i != idx)) continue;
            s->queued = false;
            if(!call_send(i, &s->q, s->qtag)) result(s->qtag, false);
        }
    }
}

bool ha_call(const ha_call_t * c, uint32_t tag)
{
    if(!H || !H->ready || !H->conn) return false;
    int idx = ent_index(c->id);
    if(idx < 0 || H->cat->ents[idx].st.avail == HA_AVAIL_UNAVAILABLE) return false;
    slot_t * s = &H->slots[idx];
    if(s->busy || calls_in_flight() >= CALLS_MAX) {
        if(s->queued) result(s->qtag, true);   /* replaced: the newest request wins */
        s->q = *c;
        s->qtag = tag;
        s->queued = true;
        return true;
    }
    return call_send(idx, c, tag);
}

/* ---- connection ---- */

static void scratch_free(void)
{
    xfree(H->devs);
    H->devs = NULL;
    H->devs_n = 0;
    xfree(H->cands);
    H->cands = NULL;
    H->cands_n = 0;
}

static void fail_calls(void)
{
    for(int i = 0; i < PEND_MAX; i++) {
        pend_t * p = &H->pend[i];
        if(p->kind == P_CALL) result(p->tag, false);
        p->kind = P_FREE;
    }
    if(!H->cat) return;
    for(int i = 0; i < H->cat->ents_n; i++) {
        slot_t * s = &H->slots[i];
        if(s->queued) result(s->qtag, false);
        s->queued = false;
        s->busy = false;
    }
}

static void conn_drop(void)
{
    if(H->conn && H->t.close) H->t.close(H->t.ctx);
    H->conn = false;
    H->ready = false;
    H->resync = false;
    H->ents_sub = 0;
    H->reg_subscribed = false;
    memset(H->reg_ids, 0, sizeof(H->reg_ids));
    H->resync_at = 0;
    H->ping_id = 0;
    H->ping_tries = 0;
    H->step_id = 0;
    H->ph = PH_IDLE;
    H->rx_len = 0;
    H->probe_at = H->probe_end = H->back_by = 0;   /* a late probe answer is ignored */
    scratch_free();
    fail_calls();
}

static uint32_t backoff_ms(void)
{
    static const uint16_t secs[] = { 1, 2, 4, 8, 15, 30, 60 };
    int i = H->attempt < (int)(sizeof(secs) / sizeof(secs[0])) ? H->attempt : (int)(sizeof(secs) / sizeof(secs[0])) - 1;
    H->attempt++;
    uint32_t ms = (uint32_t)secs[i] * 1000u;
    return ms * (80u + rnd() % 41u) / 100u;   /* +-20 % */
}

/* ---- endpoints (HA_SPEC 3.7): local -> tailnet (only while its tunnel is up) -> remote ---- */

static int ep_rank(int ep)
{
    return ep == HA_EP_TAILNET ? 1 : ep == HA_EP_REMOTE ? 2 : 0;
}

/* Whether a connection or a probe may go to ep now. The tailnet only while the host says its tunnel is up: 100.64/10
 * is carrier-grade NAT space, so without the tunnel the packets would leave by the default route. */
static bool ep_usable(int ep)
{
    if(ep == HA_EP_TAILNET) return H->tailnet && H->tailnet_up;
    if(ep == HA_EP_REMOTE) return H->remote;
    return true;
}

/* The first usable endpoint after ep in the order; past the end, local. */
static uint8_t ep_after(int ep)
{
    static const uint8_t order[] = { HA_EP_LOCAL, HA_EP_TAILNET, HA_EP_REMOTE };
    for(int i = ep_rank(ep) + 1; i < 3; i++) {
        if(ep_usable(order[i])) return order[i];
    }
    return HA_EP_LOCAL;
}

static const char * ep_url(int ep)
{
    return ep == HA_EP_REMOTE ? H->url_remote : ep == HA_EP_TAILNET ? H->url_tailnet : H->url;
}

/* Logs name the endpoint once there is more than one. */
static bool fallbacks(void)
{
    return H->remote || H->tailnet;
}

/* A start, a kick, a reconnect (network change, user retry, settings): local first, no strikes, probes start over. */
static void endpoint_reset(void)
{
    H->ep = HA_EP_LOCAL;
    H->strikes[0] = H->strikes[1] = 0;
    H->probes = 0;
    H->trial = false;
    H->kick_due = false;
}

/* After a connection failed or dropped: the next attempt's endpoint. spoke: HA asked for the token on it. */
static void endpoint_next(bool spoke)
{
    bool trial = H->trial;
    H->trial = false;
    if(H->ep == HA_EP_REMOTE) {   /* local first again; each endpoint struck out before costs one try */
        H->ep = HA_EP_LOCAL;
        return;
    }
    if(!ep_usable(H->ep)) {       /* the tailnet went down meanwhile: the order goes on without it */
        H->ep = ep_after(H->ep);
        return;
    }
    int * s = &H->strikes[H->ep == HA_EP_TAILNET];
    if(!spoke && *s < 1000) (*s)++;
    if(trial && !spoke && *s < FAILOVER_STRIKES) *s = FAILOVER_STRIKES;   /* a fail-back that failed: back at once */
    uint8_t next = *s >= FAILOVER_STRIKES ? ep_after(H->ep) : H->ep;
    if(next == H->ep) return;
    if(trial) LOGI("ha: %s failed again before HA answered: next try %s", ha_endpoint_name((ha_endpoint_t)H->ep),
                   ha_endpoint_name((ha_endpoint_t)next));
    else LOGI("ha: %s failed %d times in a row before HA answered: next try %s", ha_endpoint_name((ha_endpoint_t)H->ep),
              *s, ha_endpoint_name((ha_endpoint_t)next));
    H->ep = next;
}

/* After a drop: the next attempt after the backoff, or on the next tick when the tailnet came up for this attempt (the
 * order has it now; the strikes stay, so a local that has just failed twice moves on to it). That skips one wait but
 * keeps the backoff where it was: the next failure waits as long as it would have. */
static void retry_later(const char * why, ha_endpoint_t from, bool was_online)
{
    uint32_t ms = 0;
    if(H->kick_due) {
        LOGI("ha: the tailnet is up: next try now");
        H->kick_due = false;
    }
    else ms = backoff_ms();
    H->retry_at = now() + ms;
    if(H->retry_at == 0) H->retry_at = 1;
    if(fallbacks())
        LOGI("ha: %s (%s)%s, retry in %u ms (%s)", why, ha_endpoint_name(from), was_online ? " (was online)" : "",
             (unsigned)ms, ha_endpoint_name((ha_endpoint_t)H->ep));
    else LOGI("ha: %s%s, retry in %u ms", why, was_online ? " (was online)" : "", (unsigned)ms);
    set_status(HA_OFFLINE, (int)((ms + 999) / 1000));
}

/* Lost or failed: drop it and retry after the backoff (HA_SPEC 3.7: maybe on another endpoint). */
static void conn_fail(const char * why)
{
    bool was_online = H->st == HA_ONLINE;
    bool spoke = H->ph > PH_AUTH_REQ;
    ha_endpoint_t from = (ha_endpoint_t)H->ep;
    conn_drop();
    endpoint_next(spoke);
    retry_later(why, from, was_online);
}

static void too_large(void)
{
    LOGE("ha: a message over %u bytes: Home too large for the panel", (unsigned)HA_MSG_MAX);
    conn_drop();
    H->trial = H->kick_due = false;
    H->ep = HA_EP_LOCAL;   /* the 5 min retry starts with local (the strikes stay) */
    H->retry_at = now() + TOO_LARGE_MS;
    set_status(HA_TOO_LARGE, 0);
}

static void connect_now(void)
{
    char ws[HA_URL_MAX + 32];
    H->retry_at = 0;
    if(!ep_usable(H->ep)) H->ep = ep_after(H->ep);   /* never the tailnet while its tunnel is down */
    if(!H->url[0] || !H->token[0] || !ha_ws_url(ep_url(H->ep), ws, sizeof(ws))) {
        set_status(HA_OFF, 0);
        return;
    }
    H->next_id = 1;
    H->ph = PH_CONNECTING;
    H->conn = true;
    H->deadline = now() + CONNECT_MS;
    set_status(HA_CONNECTING, 0);
    if(H->ep == HA_EP_LOCAL) LOGD("ha: connecting to %s", ws);
    else LOGD("ha: connecting to the %s", ha_endpoint_name((ha_endpoint_t)H->ep));   /* its URL stays out of the log */
    if(!H->t.open || H->t.open(H->t.ctx, ws) < 0) {
        H->conn = false;
        conn_fail("cannot open the socket");
    }
}

/* ---- fail-back: online on the remote or the tailnet, probe the better endpoints, switch to one that answers ---- */

static void probe_schedule(void)
{
    uint32_t ms = PROBE_FIRST_MS;
    for(int i = 0; i < H->probes && ms < PROBE_MAX_MS; i++) ms *= 2;
    if(ms > PROBE_MAX_MS) ms = PROBE_MAX_MS;
    ms = ms * (80u + rnd() % 41u) / 100u;   /* +-20 % */
    H->probe_at = now() + ms;
    if(!H->probe_at) H->probe_at = 1;
}

/* The tunnel came up while on the remote: the next round in PROBE_FIRST_MS (+-20 %), unless one is due sooner. The
 * interval stays (probes is not lowered), so the rounds after it keep their pace. True when the round moved. */
static bool probe_soon(void)
{
    uint32_t at = now() + PROBE_FIRST_MS * (80u + rnd() % 41u) / 100u;
    if(!at) at = 1;
    if(H->probe_at && (int32_t)(H->probe_at - at) <= 0) return false;   /* one due sooner stays */
    H->probe_at = at;
    return true;
}

/* Probes ep (the Upgrade and HA's auth_required, no token). False when it cannot: no probe op, ep not usable. */
static bool probe_send(uint8_t ep)
{
    char ws[HA_URL_MAX + 32];
    if(!H->t.probe || !ep_usable(ep) || !ha_ws_url(ep_url(ep), ws, sizeof(ws))) return false;
    H->probe_ep = ep;
    H->probe_end = now() + PROBE_MS;
    if(!H->probe_end) H->probe_end = 1;
    LOGD("ha: probing %s", ha_endpoint_name((ha_endpoint_t)ep));
    if(H->t.probe(H->t.ctx, ws) >= 0) return true;
    H->probe_end = 0;
    return false;
}

/* The round's next probe after the endpoint that said no (-1: the round starts): from the remote local, then the
 * tailnet; from the tailnet local. None left: the round ends and the next one waits twice as long. */
static void probe_next(int after)
{
    static const uint8_t order[] = { HA_EP_LOCAL, HA_EP_TAILNET };
    H->probe_at = 0;
    for(int i = after < 0 ? 0 : ep_rank(after) + 1; i < ep_rank(H->ep); i++) {
        if(probe_send(order[i])) return;
    }
    if(H->probes < 100) H->probes++;
    probe_schedule();
    LOGD("ha: no better endpoint answers: next probe in %u s", (unsigned)((H->probe_at - now()) / 1000));
}

static void probe_answer(bool answered)
{
    uint8_t ep = H->probe_ep;
    H->probe_end = 0;
    if(answered && ep_usable(ep)) {
        if(ep == HA_EP_LOCAL) LOGI("ha: local answers again: back to local");
        else LOGI("ha: the tailnet answers: switching to it");
        H->back_ep = ep;
        H->back_by = now() + PROBE_MS;
        if(!H->back_by) H->back_by = 1;
        return;
    }
    LOGD("ha: %s does not answer", ha_endpoint_name((ha_endpoint_t)ep));
    probe_next(ep);
}

static bool calls_busy(void)
{
    if(calls_in_flight()) return true;
    for(int i = 0; H->cat && i < H->cat->ents_n; i++) {
        if(H->slots[i].queued) return true;
    }
    return false;
}

/* No call sent, answered or timed out for QUIET_MS: nobody is using the panel right now. */
static bool quiet(void)
{
    return !H->call_at || now() - H->call_at >= QUIET_MS;
}

/* Like ha_reconnect(), to the endpoint that answered, but the strikes stay and the attempt is a trial: a failure before
 * HA answers gets no second try there (the order goes on) and the next probe waits twice as long (the probes start
 * over after 60 s online on local). The backoff starts over: the switch is no failure. */
static void failback(void)
{
    conn_drop();
    if(H->probes < 100) H->probes++;
    H->attempt = 0;
    H->ep = H->back_ep;
    H->trial = true;
    connect_now();
}

/* Online on the remote or the tailnet (ha_tick): the probes' timers, then the switch once quiet: no call in flight or
 * queued (one cut off would report a failure for a request HA may have carried out) and none sent, answered or timed
 * out for QUIET_MS (the panel is not in use). True when it switched. */
static bool failback_tick(void)
{
    if(H->probe_end && due(H->probe_end)) {
        LOGD("ha: no answer from the probe");
        probe_answer(false);
    }
    else if(H->probe_at && !H->probe_end && !H->back_by && due(H->probe_at)) probe_next(-1);
    if(!H->back_by) return false;
    if(due(H->back_by) || !ep_usable(H->back_ep)) {   /* busy that long: the answer is stale, probe again later */
        H->back_by = 0;
        probe_schedule();
        return false;
    }
    if(H->ph != PH_ONLINE || calls_busy() || !quiet()) return false;
    failback();
    return true;
}

/* ---- sync steps ---- */

static void step(phase_t ph, const char * type, uint32_t ms)
{
    H->ph = ph;
    H->deadline = now() + ms;
    H->step_id = send_msg("\"type\":\"%s\"", type);
    if(!H->step_id) conn_fail("send failed");
}

static void on_auth_ok(const cJSON * m)
{
    copy_str(H->version, sizeof(H->version), jstr(m, "ha_version"));
    if(fallbacks()) LOGI("ha: auth ok (HA %s) via %s", H->version, ha_endpoint_name((ha_endpoint_t)H->ep));
    else LOGI("ha: auth ok (HA %s)", H->version);
    set_status(HA_SYNCING, 0);
    step(PH_CONFIG, "get_config", CONFIG_MS);
}

static void on_config(const cJSON * r)
{
    const char * state = jstr(r, "state");
    const cJSON * us = cJSON_GetObjectItemCaseSensitive(r, "unit_system");
    const char * unit = jstr(us, "temperature");
    H->fahrenheit = unit && strstr(unit, "F") != NULL;
    if(state && strcmp(state, "RUNNING") != 0) {
        if(H->ph != PH_STARTING) H->starting_since = now();
        if(now() - H->starting_since > STARTING_MAX) {
            conn_fail("HA did not finish starting");
            return;
        }
        LOGI("ha: HA is %s, asking again in 5 s", state);
        H->ph = PH_STARTING;
        H->retry_at = now() + STARTING_MS;
        set_status(HA_STARTING, 0);
        return;
    }
    set_status(HA_SYNCING, 0);
    step(PH_FLOORS, "config/floor_registry/list", LIST_MS);
}

static void on_floors(const cJSON * r)
{
    H->floors_n = 0;
    const cJSON * f;
    cJSON_ArrayForEach(f, r) {
        if(H->floors_n >= FLOORS_MAX) break;
        const char * id = jstr(f, "floor_id");
        double lv = 0;
        if(!id) continue;
        jnum(f, "level", &lv);
        copy_str(H->floors[H->floors_n].id, HA_ID_MAX, id);
        H->floors[H->floors_n].level = (int8_t)lv;
        H->floors_n++;
    }
}

static int8_t floor_level(const char * id)
{
    if(!id) return 0;
    for(int i = 0; i < H->floors_n; i++) {
        if(strcmp(H->floors[i].id, id) == 0) return H->floors[i].level;
    }
    return 0;
}

static void on_areas(const cJSON * r)
{
    H->areas_n = 0;
    const cJSON * a;
    cJSON_ArrayForEach(a, r) {
        const char * id = jstr(a, "area_id");
        const char * name = jstr(a, "name");
        if(!id || !name) continue;
        if(strlen(id) >= HA_ID_MAX) {
            LOGW("ha: area id too long, skipped");
            continue;
        }
        if(H->areas_n >= HA_AREAS_MAX) {
            LOGW("ha: over %d areas, the rest are skipped", HA_AREAS_MAX);
            break;
        }
        ha_area_t * ar = &H->areas[H->areas_n++];
        copy_str(ar->id, sizeof(ar->id), id);
        ha_strip_name(NULL, name, ar->name, sizeof(ar->name));
        ar->floor = floor_level(jstr(a, "floor_id"));
    }
    /* by floor level, registry order kept (insertion sort: stable) */
    for(int i = 1; i < H->areas_n; i++) {
        ha_area_t t = H->areas[i];
        int j = i - 1;
        while(j >= 0 && H->areas[j].floor > t.floor) {
            H->areas[j + 1] = H->areas[j];
            j--;
        }
        H->areas[j + 1] = t;
    }
}

static int area_index(const char * id)
{
    if(!id) return -1;
    for(int i = 0; i < H->areas_n; i++) {
        if(strcmp(H->areas[i].id, id) == 0) return i;
    }
    return -1;
}

static int dev_cmp(const void * a, const void * b)
{
    return strcmp(((const devrec_t *)a)->id, ((const devrec_t *)b)->id);
}

static devrec_t * dev_find(const char * id)
{
    if(!id || !H->devs_n) return NULL;
    devrec_t key;
    copy_str(key.id, sizeof(key.id), id);
    return bsearch(&key, H->devs, (size_t)H->devs_n, sizeof(devrec_t), dev_cmp);
}

static void on_devices(const cJSON * r)
{
    scratch_free();
    int n = cJSON_GetArraySize(r);
    H->devs = xalloc(sizeof(devrec_t) * (size_t)(n > 0 ? n : 1));
    if(!H->devs) {
        conn_fail("out of memory (devices)");
        return;
    }
    const cJSON * d;
    cJSON_ArrayForEach(d, r) {
        const char * id = jstr(d, "id");
        if(!id || strlen(id) >= DEV_ID_MAX) continue;
        devrec_t * dv = &H->devs[H->devs_n++];
        copy_str(dv->id, sizeof(dv->id), id);
        dv->area = (int8_t)area_index(jstr(d, "area_id"));
        dv->mask = 0;
    }
    qsort(H->devs, (size_t)H->devs_n, sizeof(devrec_t), dev_cmp);
}

static bool has_label(const cJSON * e, const char * label)
{
    const cJSON * lb = cJSON_GetObjectItemCaseSensitive(e, "lb");
    const cJSON * l;
    cJSON_ArrayForEach(l, lb) {
        if(cJSON_IsString(l) && strcmp(l->valuestring, label) == 0) return true;
    }
    return false;
}

/* The filter (HA_SPEC 1.0 table): the candidate's area index, or -1. */
static int candidate_area(const cJSON * e, int dom)
{
    if(dom < 0 || dom > HA_CLIMATE) return -1;
    if(has_label(e, "panel_hide")) return -1;
    bool show = has_label(e, "panel_show");
    const cJSON * hb = cJSON_GetObjectItemCaseSensitive(e, "hb");
    const cJSON * ec = cJSON_GetObjectItemCaseSensitive(e, "ec");
    if(!show && (cJSON_IsTrue(hb) || (ec && !cJSON_IsNull(ec)))) return -1;
    devrec_t * dv = dev_find(jstr(e, "di"));
    int area = area_index(jstr(e, "ai"));
    if(area < 0 && dv) area = dv->area;
    if(area < 0) return -1;
    if(!show && dom == HA_SWITCH && dv && (dv->mask & DOM_PRIMARY_MASK)) return -1;
    return area;
}

static int cand_cmp(const void * pa, const void * pb)
{
    const cand_t * a = pa;
    const cand_t * b = pb;
    int ka = a->area == H->home_i ? -1 : a->area;
    int kb = b->area == H->home_i ? -1 : b->area;
    return ka != kb ? ka - kb : a->ord - b->ord;
}

static void on_entities(const cJSON * r)
{
    const cJSON * ents = cJSON_GetObjectItemCaseSensitive(r, "entities");
    const cJSON * e;
    cJSON_ArrayForEach(e, ents) {   /* pass 1: what each device has */
        const char * ei = jstr(e, "ei");
        devrec_t * dv = ei ? dev_find(jstr(e, "di")) : NULL;
        int dom = dv ? domain_of(ei) : -1;
        if(dom >= 0) dv->mask |= (uint16_t)(1u << dom);
    }
    int total = 0, skipped = 0;
    cJSON_ArrayForEach(e, ents) total += jstr(e, "ei") != NULL;
    H->cands = xalloc(sizeof(cand_t) * (size_t)(total > 0 ? total : 1));
    if(!H->cands) {
        conn_fail("out of memory (entities)");
        return;
    }
    H->cands_n = 0;
    cJSON_ArrayForEach(e, ents) {   /* pass 2: the filter */
        const char * ei = jstr(e, "ei");
        if(!ei) continue;
        int dom = domain_of(ei);
        int area = candidate_area(e, dom);
        if(area < 0) continue;
        if(strlen(ei) >= HA_ID_MAX) {
            skipped++;
            continue;
        }
        cand_t * c = &H->cands[H->cands_n++];
        copy_str(c->id, sizeof(c->id), ei);
        c->area = (uint8_t)area;
        c->kind = (uint8_t)dom;
        c->ord = (uint16_t)H->cands_n;
    }
    if(skipped) LOGW("ha: %d entities with ids over %d bytes skipped", skipped, HA_ID_MAX - 1);
    if(H->cands_n > HA_ENTITIES_MAX) {   /* the panel's area first, then area order */
        H->home_i = area_index(H->home);
        qsort(H->cands, (size_t)H->cands_n, sizeof(cand_t), cand_cmp);
        LOGW("ha: %d entities over the cap of %d dropped", H->cands_n - HA_ENTITIES_MAX, HA_ENTITIES_MAX);
        H->cands_n = HA_ENTITIES_MAX;
    }
    xfree(H->devs);
    H->devs = NULL;
    H->devs_n = 0;
}

static void build_catalog(const cJSON * added);

static void subscribe_entities(void)
{
    if(H->resync && H->ents_sub) {
        uint32_t id = send_msg("\"type\":\"unsubscribe_events\",\"subscription\":%u", (unsigned)H->ents_sub);
        if(id) pend_add(id, P_UNSUB, 0, NULL, LIST_MS);
    }
    if(!H->cands_n) {   /* an empty entity_ids list would subscribe to every entity in the house */
        H->step_id = 0;
        build_catalog(NULL);
        return;
    }
    size_t cap = 96 + (size_t)H->cands_n * (HA_ID_MAX + 3);
    char * msg = xalloc(cap);
    if(!msg) {
        conn_fail("out of memory (subscribe)");
        return;
    }
    uint32_t id = H->next_id++;
    size_t o = (size_t)snprintf(msg, cap, "{\"id\":%u,\"type\":\"subscribe_entities\",\"entity_ids\":[", (unsigned)id);
    for(int i = 0; i < H->cands_n; i++) o += (size_t)snprintf(msg + o, cap - o, "%s\"%s\"", i ? "," : "", H->cands[i].id);
    snprintf(msg + o, cap - o, "]}");
    H->ph = PH_SUBSCRIBE;
    H->deadline = now() + SUBSCRIBE_MS;
    H->step_id = id;
    bool ok = send_raw(msg);
    xfree(msg);
    if(!ok) conn_fail("send failed");
}

/* ---- states ---- */

static void state_init(ha_state_t * st, const char * id)
{
    memset(st, 0, sizeof(*st));
    copy_str(st->id, sizeof(st->id), id);
    st->level = st->ct = st->sp = st->lo = st->hi = st->cur = st->hum = HA_UNSET;
    st->hvac = HA_HVAC_COUNT;
    st->avail = HA_AVAIL_UNKNOWN;
}

/* s and the attributes that are present (and not null) update the state; the rest is kept (HA_SPEC 3.4). */
static void state_apply(ha_entity_t * e, const char * s, const cJSON * a)
{
    ha_state_t * st = &e->st;
    if(s) {
        st->avail = strcmp(s, "unavailable") == 0 ? HA_AVAIL_UNAVAILABLE :
                    strcmp(s, "unknown") == 0 ? HA_AVAIL_UNKNOWN : HA_AVAIL_OK;
        if(st->avail == HA_AVAIL_OK) {
            switch(e->kind) {
                case HA_COVER:
                    st->on = strcmp(s, "open") == 0 || strcmp(s, "opening") == 0;
                    st->moving = strcmp(s, "opening") == 0 ? 1 : strcmp(s, "closing") == 0 ? -1 : 0;
                    break;
                case HA_CLIMATE: {
                    int m = hvac_parse(s);
                    st->hvac = (uint8_t)m;
                    if(m < HA_HVAC_COUNT) st->on = m != HA_HVAC_OFF;
                    break;
                }
                default:
                    st->on = strcmp(s, "on") == 0;
                    break;
            }
        }
        else st->moving = 0;
    }
    double v;
    const char * str;
    if(a) {
        switch(e->kind) {
            case HA_LIGHT:
                if(jnum(a, "brightness", &v)) st->level = round16(v * 100.0 / 255.0);
                if(jnum(a, "color_temp_kelvin", &v)) st->ct = round16(v);
                if((str = jstr(a, "color_mode")) != NULL)
                    st->color = strcmp(str, "hs") == 0 || strcmp(str, "xy") == 0 || strncmp(str, "rgb", 3) == 0;
                break;
            case HA_FAN:
                if(jnum(a, "percentage", &v)) st->level = round16(v);
                break;
            case HA_COVER:
                if(jnum(a, "current_position", &v)) st->level = round16(v);
                break;
            case HA_CLIMATE:
                if(jnum(a, "temperature", &v)) st->sp = temp_x10(v);
                if(jnum(a, "target_temp_low", &v)) st->lo = temp_x10(v);
                if(jnum(a, "target_temp_high", &v)) st->hi = temp_x10(v);
                if(jnum(a, "current_temperature", &v)) st->cur = temp_x10(v);
                if(jnum(a, "current_humidity", &v)) st->hum = round16(v);
                if((str = jstr(a, "hvac_action")) != NULL) {
                    st->action = HA_ACT_NONE;
                    for(int i = 1; i < (int)(sizeof(ACTION_NAMES) / sizeof(ACTION_NAMES[0])); i++) {
                        if(strcmp(str, ACTION_NAMES[i]) == 0) st->action = (uint8_t)i;
                    }
                }
                break;
            default:
                break;
        }
    }
    /* derived values */
    switch(e->kind) {
        case HA_LIGHT:
            if(!(e->flags & HA_F_LEVEL)) st->level = st->on ? 100 : (st->level == HA_UNSET ? 0 : st->level);
            else if(st->level == HA_UNSET) st->level = st->on ? 100 : HA_UNSET;   /* off, never seen on: unknown */
            else if(st->on && st->level < 1) st->level = 1;
            break;
        case HA_FAN:
            if(!(e->flags & HA_F_SPEED) || st->level == HA_UNSET) st->level = st->on ? 100 : 0;
            break;
        case HA_COVER:
            if(!(e->flags & HA_F_POSITION) || st->level == HA_UNSET) st->level = st->on ? 100 : 0;
            break;
        case HA_SWITCH:
            st->level = st->on ? 100 : 0;
            break;
        case HA_CLIMATE:
            if(st->hvac == HA_HVAC_HEAT_COOL && st->lo != HA_UNSET && st->hi != HA_UNSET) st->sp = (int16_t)((st->lo + st->hi) / 2);
            break;
        default:
            break;
    }
}

/* Static attributes, read once from the initial state: flags and limits. */
static void entity_static(ha_entity_t * e, const cJSON * a)
{
    double v;
    const char * s;
    const cJSON * arr;
    const cJSON * it;
    switch(e->kind) {
        case HA_LIGHT:
            arr = cJSON_GetObjectItemCaseSensitive(a, "supported_color_modes");
            cJSON_ArrayForEach(it, arr) {
                if(!cJSON_IsString(it)) continue;
                if(strcmp(it->valuestring, "onoff") != 0 && strcmp(it->valuestring, "unknown") != 0) e->flags |= HA_F_LEVEL;
                if(strcmp(it->valuestring, "color_temp") == 0) e->flags |= HA_F_CT;
            }
            e->ct_min = jnum(a, "min_color_temp_kelvin", &v) ? round16(v) : 2000;
            e->ct_max = jnum(a, "max_color_temp_kelvin", &v) ? round16(v) : 6500;
            break;
        case HA_FAN:
            if(jnum(a, "supported_features", &v) && ((int)v & 1)) e->flags |= HA_F_SPEED;
            if(jnum(a, "percentage_step", &v) && v >= 1 && v <= 100) e->step = (uint8_t)(v + 0.5);
            break;
        case HA_COVER:
            if(jnum(a, "supported_features", &v)) {
                if((int)v & 4) e->flags |= HA_F_POSITION;
                if((int)v & 8) e->flags |= HA_F_STOP;
            }
            if((s = jstr(a, "device_class")) != NULL && (strcmp(s, "door") == 0 || strcmp(s, "garage") == 0 ||
                                                         strcmp(s, "gate") == 0 || strcmp(s, "window") == 0))
                e->flags |= HA_F_CONFIRM;
            break;
        case HA_CLIMATE:
            if(jnum(a, "supported_features", &v) && ((int)v & 2)) e->flags |= HA_F_RANGE;
            arr = cJSON_GetObjectItemCaseSensitive(a, "hvac_modes");
            cJSON_ArrayForEach(it, arr) {
                int m = cJSON_IsString(it) ? hvac_parse(it->valuestring) : HA_HVAC_COUNT;
                if(m < HA_HVAC_COUNT) e->hvac_modes |= (uint8_t)(1u << m);
            }
            if(e->hvac_modes & (1u << HA_HVAC_OFF)) e->flags |= HA_F_OFF;
            e->sp_min = jnum(a, "min_temp", &v) ? temp_x10(v) : 70;
            e->sp_max = jnum(a, "max_temp", &v) ? temp_x10(v) : 350;
            if(jnum(a, "target_temp_step", &v) && v > 0) {
                int step = (int)(H->fahrenheit ? v * 50.0 / 9.0 + 0.5 : v * 10.0 + 0.5);
                e->sp_step = (uint8_t)(step < 1 ? 1 : step > 50 ? 50 : step);
            }
            else e->sp_step = H->fahrenheit ? 5 : 5;
            break;
        default:
            break;
    }
}

static int ent_cmp(const void * pa, const void * pb)
{
    const ha_entity_t * a = pa;
    const ha_entity_t * b = pb;
    if(a->area != b->area) return a->area - b->area;
    if(a->kind != b->kind) return a->kind - b->kind;
    int c = strcasecmp(a->name, b->name);
    return c ? c : strcmp(a->id, b->id);
}

static uint32_t fnv(uint32_t h, const void * data, size_t n)
{
    const uint8_t * p = data;
    for(size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static uint32_t catalog_hash(const ha_catalog_t * c)
{
    uint32_t h = 2166136261u;
    for(int i = 0; i < c->areas_n; i++) {
        h = fnv(h, c->areas[i].id, strlen(c->areas[i].id) + 1);
        h = fnv(h, c->areas[i].name, strlen(c->areas[i].name) + 1);
    }
    for(int i = 0; i < c->ents_n; i++) {
        const ha_entity_t * e = &c->ents[i];
        h = fnv(h, e->id, strlen(e->id) + 1);
        h = fnv(h, e->name, strlen(e->name) + 1);
        uint8_t k[4] = { e->kind, e->area, (uint8_t)e->flags, (uint8_t)(e->flags >> 8) };
        h = fnv(h, k, sizeof(k));
        int16_t lim[5] = { e->ct_min, e->ct_max, e->sp_min, e->sp_max, (int16_t)(e->step | e->sp_step << 8) };
        h = fnv(h, lim, sizeof(lim));
        h = fnv(h, &e->hvac_modes, 1);
    }
    return h;
}

static void sink_catalog(const ha_catalog_t * c)
{
    if(!H->s.catalog) return;
    ha_catalog_t * copy = xalloc(sizeof(*copy));
    if(!copy) {
        LOGE("ha: out of memory (catalogue hand-off)");
        return;
    }
    memcpy(copy, c, sizeof(*copy));
    H->s.catalog(H->s.ctx, copy);
}

static void state_changed(const ha_entity_t * e, const ha_state_t * before)
{
    if(memcmp(before, &e->st, sizeof(ha_state_t)) == 0) return;
    LOGD("ha: %s %s%s level %d", e->id, e->st.avail == HA_AVAIL_UNAVAILABLE ? "unavailable " : "",
         e->st.on ? "on" : "off", (int)e->st.level);
    if(H->s.state) H->s.state(H->s.ctx, &e->st);
}

/* The initial event of a subscription: the catalogue from the candidates and their states. */
static void build_catalog(const cJSON * added)
{
    ha_catalog_t * c = xalloc(sizeof(*c));
    if(!c) {
        conn_fail("out of memory (catalogue)");
        return;
    }
    memset(c, 0, sizeof(*c));
    c->areas_n = H->areas_n;
    memcpy(c->areas, H->areas, sizeof(ha_area_t) * (size_t)H->areas_n);
    copy_str(c->version, sizeof(c->version), H->version);
    int missing = 0;
    for(int i = 0; i < H->cands_n; i++) {
        const cJSON * st = cJSON_GetObjectItemCaseSensitive(added, H->cands[i].id);
        if(!st) {
            missing++;
            continue;
        }
        ha_entity_t * e = &c->ents[c->ents_n++];
        copy_str(e->id, sizeof(e->id), H->cands[i].id);
        e->kind = H->cands[i].kind;
        e->area = H->cands[i].area;
        const cJSON * a = cJSON_GetObjectItemCaseSensitive(st, "a");
        ha_strip_name(H->areas[e->area].name, jstr(a, "friendly_name") ? jstr(a, "friendly_name") : e->id, e->name,
                      sizeof(e->name));
        entity_static(e, a);
        int was = ent_index(e->id);   /* a re-sync: what HA leaves out (an off light's level, ct) stays as known */
        if(was >= 0) e->st = H->cat->ents[was].st;
        else state_init(&e->st, e->id);
        state_apply(e, jstr(st, "s"), a);
    }
    if(missing) LOGW("ha: %d entities have no state, dropped", missing);
    qsort(c->ents, (size_t)c->ents_n, sizeof(ha_entity_t), ent_cmp);
    c->hash = catalog_hash(c);
    scratch_free();

    /* call slots follow their entities into the new order */
    slot_t * old = xalloc(sizeof(H->slots));   /* not on the stack: 16 KB */
    if(!old) {
        xfree(c);
        conn_fail("out of memory (catalogue)");
        return;
    }
    memcpy(old, H->slots, sizeof(H->slots));
    memset(H->slots, 0, sizeof(H->slots));
    for(int i = 0; i < c->ents_n; i++) {
        int j = ent_index(c->ents[i].id);
        if(j >= 0) H->slots[i] = old[j];
        if(c->ents[i].kind == HA_CLIMATE && c->ents[i].st.hvac > HA_HVAC_OFF && c->ents[i].st.hvac < HA_HVAC_COUNT)
            H->slots[i].last_mode = c->ents[i].st.hvac;
    }
    if(H->cat) {   /* queued calls of entities that went */
        for(int j = 0; j < H->cat->ents_n; j++) {
            bool kept = false;
            for(int i = 0; i < c->ents_n && !kept; i++) kept = strcmp(c->ents[i].id, H->cat->ents[j].id) == 0;
            if(!kept && old[j].queued) result(old[j].qtag, false);
        }
    }
    xfree(old);
    ha_catalog_t * prev = H->cat;
    H->cat = c;
    if(!H->handed || c->hash != H->handed_hash) {
        H->handed = true;
        H->handed_hash = c->hash;
        LOGI("ha: %d areas, %d entities", c->areas_n, c->ents_n);
        sink_catalog(c);
    }
    else if(prev) {   /* same catalogue: only the states that changed while away */
        for(int i = 0; i < c->ents_n; i++) {
            int j = -1;
            for(int k = 0; k < prev->ents_n && j < 0; k++) {
                if(strcmp(prev->ents[k].id, c->ents[i].id) == 0) j = k;
            }
            if(j < 0) state_changed(&c->ents[i], &(ha_state_t){ 0 });
            else state_changed(&c->ents[i], &prev->ents[j].st);
        }
    }
    xfree(prev);
    H->ents_sub = H->step_id;
    H->step_id = 0;
    H->ph = PH_ONLINE;
    H->ready = true;
    H->resync = false;
    if(H->st != HA_ONLINE) {
        H->online_since = now();
        if(H->ep != HA_EP_LOCAL && H->t.probe) {
            probe_schedule();
            if(H->kick_due) probe_soon();   /* the tailnet came up while this attempt ran: no kick, a round soon */
        }
        H->kick_due = false;
    }
    set_status(HA_ONLINE, c->ents_n);
    if(!H->reg_subscribed) {
        static const char * const events[3] = { "area_registry_updated", "device_registry_updated",
                                                "entity_registry_updated" };
        for(int i = 0; i < 3; i++) H->reg_ids[i] = send_msg("\"type\":\"subscribe_events\",\"event_type\":\"%s\"", events[i]);
        H->reg_subscribed = true;
    }
}

static void on_entities_event(const cJSON * ev)
{
    const cJSON * a = cJSON_GetObjectItemCaseSensitive(ev, "a");
    const cJSON * c = cJSON_GetObjectItemCaseSensitive(ev, "c");
    const cJSON * r = cJSON_GetObjectItemCaseSensitive(ev, "r");
    const cJSON * it;
    cJSON_ArrayForEach(it, a) {   /* re-added (e.g. an integration reloaded): a full state */
        int i = ent_index(it->string);
        if(i < 0) continue;
        ha_entity_t * e = &H->cat->ents[i];
        ha_state_t before = e->st;
        state_apply(e, jstr(it, "s"), cJSON_GetObjectItemCaseSensitive(it, "a"));
        state_changed(e, &before);
    }
    cJSON_ArrayForEach(it, c) {
        int i = ent_index(it->string);
        if(i < 0) continue;
        ha_entity_t * e = &H->cat->ents[i];
        const cJSON * plus = cJSON_GetObjectItemCaseSensitive(it, "+");
        if(!plus) continue;   /* "-" only removes attributes: kept values stay */
        ha_state_t before = e->st;
        state_apply(e, jstr(plus, "s"), cJSON_GetObjectItemCaseSensitive(plus, "a"));
        if(e->kind == HA_CLIMATE && e->st.hvac > HA_HVAC_OFF && e->st.hvac < HA_HVAC_COUNT) H->slots[i].last_mode = e->st.hvac;
        state_changed(e, &before);
    }
    if(cJSON_GetArraySize(r) > 0) {
        LOGI("ha: entities removed: re-sync");
        if(!H->resync_at) H->resync_at = now() + RESYNC_MS;
    }
}

static void resync_start(void)
{
    H->resync_at = 0;
    H->resync = true;
    LOGI("ha: registry changed: re-sync");
    step(PH_FLOORS, "config/floor_registry/list", LIST_MS);
}

/* ---- receive ---- */

static void on_result(const cJSON * m, uint32_t id)
{
    bool ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "success"));
    const cJSON * r = cJSON_GetObjectItemCaseSensitive(m, "result");
    if(id && id == H->step_id) {
        if(!ok && H->ph != PH_FLOORS) {
            const cJSON * err = cJSON_GetObjectItemCaseSensitive(m, "error");
            LOGW("ha: step %d failed: %s", (int)H->ph, jstr(err, "code") ? jstr(err, "code") : "?");
            conn_fail("sync step failed");
            return;
        }
        switch(H->ph) {
            case PH_CONFIG:
            case PH_STARTING:
                on_config(r);
                break;
            case PH_FLOORS:
                if(ok) on_floors(r);
                else H->floors_n = 0;   /* an HA without floors */
                step(PH_AREAS, "config/area_registry/list", LIST_MS);
                break;
            case PH_AREAS:
                on_areas(r);
                step(PH_DEVICES, "config/device_registry/list", LIST_MS);
                break;
            case PH_DEVICES:
                on_devices(r);
                if(H->ph == PH_DEVICES) step(PH_ENTITIES, "config/entity_registry/list_for_display", LIST_MS);
                break;
            case PH_ENTITIES:
                on_entities(r);
                if(H->ph == PH_ENTITIES) subscribe_entities();
                break;
            case PH_SUBSCRIBE:
                break;   /* the event follows */
            default:
                break;
        }
        return;
    }
    pend_t * p = pend_find(id);
    if(!p) return;
    pend_kind_t kind = (pend_kind_t)p->kind;
    p->kind = P_FREE;
    if(kind == P_CALL) {
        if(!ok) {
            const cJSON * err = cJSON_GetObjectItemCaseSensitive(m, "error");
            LOGW("ha: call %s failed: %s", p->ent, jstr(err, "message") ? jstr(err, "message") : "?");
        }
        else LOGD("ha: call %s ok", p->ent);
        call_mark();
        result(p->tag, ok);
        call_next(p->ent);
    }
}

static void handle(const cJSON * m)
{
    const char * type = jstr(m, "type");
    if(!type) return;
    double idv = 0;
    jnum(m, "id", &idv);
    uint32_t id = (uint32_t)idv;
    if(strcmp(type, "auth_required") == 0) {
        if(H->ph != PH_AUTH_REQ) return;   /* only once the transport reported the socket (and its TLS) open */
        if(!ep_usable(H->ep)) {   /* the tailnet without its tunnel (ha_set_tailnet_up closes it first): no token */
            conn_fail("the tailnet is down");
            return;
        }
        if(H->ep != HA_EP_REMOTE) H->strikes[H->ep == HA_EP_TAILNET] = 0;   /* HA answers there */
        H->trial = false;
        char tok[HA_TOKEN_MAX + 16];
        json_escape(H->token, tok, sizeof(tok));
        char msg[HA_TOKEN_MAX + 64];
        snprintf(msg, sizeof(msg), "{\"type\":\"auth\",\"access_token\":\"%s\"}", tok);
        H->ph = PH_AUTH_OK;
        H->deadline = now() + AUTH_MS;
        if(!send_raw(msg)) conn_fail("send failed");
        memset(msg, 0, sizeof(msg));
        memset(tok, 0, sizeof(tok));
    }
    else if(strcmp(type, "auth_ok") == 0) {
        if(H->ph == PH_AUTH_OK) on_auth_ok(m);
    }
    else if(strcmp(type, "auth_invalid") == 0) {   /* the same token on every endpoint: no switch, no retry */
        if(fallbacks())
            LOGE("ha: token rejected (%s; no retry until the settings change)", ha_endpoint_name((ha_endpoint_t)H->ep));
        else LOGE("ha: token rejected (no retry until the settings change)");
        conn_drop();
        H->trial = H->kick_due = false;
        set_status(HA_AUTH_FAILED, 0);
    }
    else if(strcmp(type, "result") == 0) on_result(m, id);
    else if(strcmp(type, "event") == 0) {
        const cJSON * ev = cJSON_GetObjectItemCaseSensitive(m, "event");
        if(H->ph == PH_SUBSCRIBE && id == H->step_id && cJSON_GetObjectItemCaseSensitive(ev, "a")) {
            build_catalog(cJSON_GetObjectItemCaseSensitive(ev, "a"));
            return;
        }
        if(id && id == H->ents_sub && H->ready) {
            on_entities_event(ev);
            return;
        }
        if(id && (id == H->reg_ids[0] || id == H->reg_ids[1] || id == H->reg_ids[2])) {
            LOGD("ha: %s", jstr(ev, "event_type") ? jstr(ev, "event_type") : "registry event");
            H->resync_at = now() + RESYNC_MS;
        }
    }
    else if(strcmp(type, "pong") == 0) {
        if(id == H->ping_id) LOGD("ha: pong after %u ms", (unsigned)(now() - H->ping_at));
    }
}

void ha_on_text(const char * text, size_t len)
{
    if(!H || !H->conn) return;
    if(len > HA_MSG_MAX) {
        too_large();
        return;
    }
    H->last_rx = now();
    cJSON * root = cJSON_ParseWithLength(text, len);
    if(!root) {
        LOGW("ha: unparsable message (%u bytes)", (unsigned)len);
        return;
    }
    if(len <= LOG_BODY_MAX) LOGD("ha: < %.*s", (int)len, text);
    else LOGD("ha: < %u bytes", (unsigned)len);
    if(cJSON_IsArray(root)) {   /* coalesced messages */
        const cJSON * m;
        cJSON_ArrayForEach(m, root) {
            handle(m);
            if(!H->conn) break;
        }
    }
    else handle(root);
    cJSON_Delete(root);
}

bool ha_rx_fragment(const char * data, size_t len, size_t offset, size_t total, bool fin)
{
    if(!H || !H->conn) return true;
    if(offset == 0) H->rx_frame = H->rx_len;
    size_t need = H->rx_frame + total;
    if(need > HA_MSG_MAX || offset + len > total) {
        too_large();
        return false;
    }
    if(need + 1 > H->rx_cap) {
        char * nb = xalloc(need + 1);
        if(!nb) {
            conn_fail("out of memory (message)");
            return false;
        }
        if(H->rx_frame) memcpy(nb, H->rx, H->rx_frame);
        xfree(H->rx);
        H->rx = nb;
        H->rx_cap = need + 1;
    }
    memcpy(H->rx + H->rx_frame + offset, data, len);
    if(offset + len < total) return true;
    H->rx_len = H->rx_frame + total;
    if(!fin) return true;
    H->rx[H->rx_len] = '\0';
    size_t n = H->rx_len;
    H->rx_len = 0;
    ha_on_text(H->rx, n);
    if(H->rx_cap > 16384) {   /* big messages are rare: their buffer goes */
        xfree(H->rx);
        H->rx = NULL;
        H->rx_cap = 0;
    }
    return true;
}

void ha_on_open(void)
{
    if(!H || !H->conn || H->ph != PH_CONNECTING) return;
    H->ph = PH_AUTH_REQ;
    H->deadline = now() + AUTH_MS;
    H->last_rx = now();
    set_status(HA_AUTH, 0);
}

void ha_on_close(void)
{
    if(!H || !H->conn) return;
    H->conn = false;   /* the transport already closed it */
    conn_fail(H->ph == PH_CONNECTING ? "cannot connect" : "connection closed");
}

void ha_on_probe(bool answered)
{
    if(!H || !H->probe_end) return;   /* none in flight: the connection changed since, or it timed out */
    probe_answer(answered);
}

/* ---- lifecycle ---- */

void ha_init(const ha_config_t * cfg, const ha_transport_t * t, const ha_sink_t * s)
{
    if(H) {   /* re-init: the old context goes with the allocator that made it */
        if(H->conn) conn_drop();
        xfree(H->cat);
        xfree(H->rx);
        scratch_free();
        memset(H, 0, sizeof(*H));   /* the token too */
        xfree(H);
        H = NULL;
    }
    ctx_alloc = cfg->alloc;
    ctx_free = cfg->alloc ? cfg->free : NULL;
    H = xalloc(sizeof(*H));
    if(!H) {
        if(cfg->log) cfg->log(0, "ha: out of memory (context, %u bytes): Home Assistant stays off", (unsigned)sizeof(ha_ctx_t));
        return;
    }
    memset(H, 0, sizeof(*H));
    H->cfg = *cfg;
    H->t = *t;
    H->s = *s;
    copy_str(H->url, sizeof(H->url), cfg->url);
    copy_str(H->token, sizeof(H->token), cfg->token);
    copy_str(H->home, sizeof(H->home), cfg->home_area);
    H->cfg.url = H->url;
    H->cfg.url_remote = H->url_remote;
    H->cfg.url_tailnet = H->url_tailnet;
    H->cfg.token = NULL;
    H->cfg.home_area = H->home;
    H->rng = cfg->seed ? cfg->seed : 0x5eed;
    H->st = HA_OFF;
    if(cfg->alloc) {
        cJSON_Hooks hooks = { cfg->alloc, cfg->free };
        cJSON_InitHooks(&hooks);
    }
    if(cfg->url_remote && *cfg->url_remote) {   /* the fallback: TLS only, unless a test rig says otherwise */
        char ws[HA_URL_MAX + 32];
        if(strlen(cfg->url_remote) >= sizeof(H->url_remote) || !ha_ws_url(cfg->url_remote, ws, sizeof(ws)))
            LOGW("ha: the remote URL is not usable: no remote");
        else if(strncmp(ws, "wss://", 6) != 0 && !cfg->remote_insecure)
            LOGW("ha: the remote URL is not https:// or wss://: no remote");
        else {
            copy_str(H->url_remote, sizeof(H->url_remote), cfg->url_remote);
            H->remote = true;
        }
    }
    if(cfg->url_tailnet && *cfg->url_tailnet) {   /* plain ws:// is fine there: WireGuard encrypts the tailnet */
        char ws[HA_URL_MAX + 32];
        if(strlen(cfg->url_tailnet) >= sizeof(H->url_tailnet) || !ha_ws_url(cfg->url_tailnet, ws, sizeof(ws)))
            LOGW("ha: the tailnet URL is not usable: no tailnet");
        else {
            copy_str(H->url_tailnet, sizeof(H->url_tailnet), cfg->url_tailnet);
            H->tailnet = true;
        }
    }
    if(fallbacks() && !t->probe)
        LOGW("ha: the transport has no probe op: no fail-back (on the %s until that connection drops)",
             H->remote && H->tailnet ? "remote or the tailnet" : H->remote ? "remote" : "tailnet");
}

void ha_start(void)
{
    if(!H) return;   /* no context: stays HA_OFF */
    H->started = true;
    H->attempt = 0;
    endpoint_reset();
    connect_now();
}

void ha_stop(void)
{
    if(!H) return;
    H->started = false;
    conn_drop();
    H->trial = H->kick_due = false;
    H->retry_at = 0;
    set_status(HA_OFF, 0);
}

void ha_kick(void)
{
    if(!H || !H->started || H->conn) return;
    H->attempt = 0;
    endpoint_reset();
    connect_now();
}

void ha_reconnect(void)
{
    if(!H || !H->started) return;
    conn_drop();
    H->attempt = 0;
    endpoint_reset();
    connect_now();
}

ha_status_t ha_status(void)
{
    return H ? H->st : HA_OFF;
}

ha_endpoint_t ha_endpoint(void)
{
    return H ? (ha_endpoint_t)H->ep : HA_EP_LOCAL;
}

bool ha_has_remote(void)
{
    return H && H->remote;
}

bool ha_has_tailnet(void)
{
    return H && H->tailnet;
}

static void tunnel_mark(void)
{
    H->tunnel_at = now();
    if(!H->tunnel_at) H->tunnel_at = 1;
}

/* The tunnel came up: a way more to try (HA_SPEC 3.7). Offline: a try now, local first, and if it fails the next one
 * at once (a local that has failed twice in a row costs one try, then the tailnet); the strikes and the backoff stay.
 * An attempt under way: if it fails, the next one at once. Online on the remote: the next probe round soon. True when
 * it acted. */
static bool tailnet_came(void)
{
    if(!H->conn) {
        if(H->st != HA_OFFLINE) return false;   /* never from AUTH_FAILED (HA counts rejected logins) or TOO_LARGE */
        H->ep = HA_EP_LOCAL;
        H->kick_due = true;
        connect_now();
        return true;
    }
    if(!H->ready) {
        H->kick_due = true;
        return true;
    }
    return H->ep == HA_EP_REMOTE && H->t.probe && !H->probe_end && !H->back_by && probe_soon();
}

/* The tunnel went down: from now on the tailnet's packets would leave by the default route. A switch to local that was
 * waiting for quiet (local answered within the probe window) is not lost with the connection: it becomes the next
 * attempt, a fail-back's (one try, the strikes kept, counted toward the probe interval), then the order goes on. */
static void tailnet_went(void)
{
    H->kick_due = false;
    if(H->back_by && H->back_ep == HA_EP_TAILNET) {   /* a switch to it was waiting for quiet */
        H->back_by = 0;
        probe_schedule();
    }
    if(H->probe_end && H->probe_ep == HA_EP_TAILNET) probe_answer(false);   /* its answer would be stale */
    if(H->conn && H->ep == HA_EP_TAILNET) {   /* close at once, before anything more is sent */
        bool was_online = H->st == HA_ONLINE;
        bool back = H->back_by && H->back_ep == HA_EP_LOCAL && !due(H->back_by);
        conn_drop();
        H->trial = back;
        H->ep = back ? HA_EP_LOCAL : ep_after(HA_EP_TAILNET);
        if(back) {   /* as in failback(), the backoff starts over: local in 1 s (+-20 %) */
            if(H->probes < 100) H->probes++;
            H->attempt = 0;
        }
        tunnel_mark();   /* it cut a connection: its next up-edges within TUNNEL_DAMP_MS are damped */
        retry_later("the tailnet went down", HA_EP_TAILNET, was_online);
    }
    else if(!H->conn && H->ep == HA_EP_TAILNET && H->st == HA_OFFLINE) {   /* it was next: the order goes on */
        H->ep = ep_after(HA_EP_TAILNET);
        set_status(H->st, H->st_detail);   /* reports the endpoint */
    }
}

void ha_set_tailnet_up(bool up)
{
    if(!H || H->tailnet_up == up) return;
    H->tailnet_up = up;
    if(!H->tailnet) return;
    LOGI("ha: the tailnet is %s", up ? "up" : "down");
    if(!H->started) return;
    if(!up) tailnet_went();   /* always at once: the safety rule */
    else if(H->tunnel_at && now() - H->tunnel_at < TUNNEL_DAMP_MS)
        LOGD("ha: the tailnet flaps (up again within %u s): in the order again, nothing more",
             (unsigned)(TUNNEL_DAMP_MS / 1000));
    else if(tailnet_came()) tunnel_mark();
}

const ha_catalog_t * ha_catalog(void)
{
    return H ? H->cat : NULL;
}

/* A ping when nothing came for PING_IDLE_MS, or again after PONG_MS without any answer. */
static void ping_send(void)
{
    H->ping_id = send_msg("\"type\":\"ping\"");
    H->ping_at = now();
    H->ping_deadline = H->ping_at + PONG_MS;
    H->ping_tries++;
    if(!H->ping_id) conn_fail("send failed");
}

void ha_tick(void)
{
    if(!H || !H->started) return;
    if(!H->conn) {
        if(H->retry_at && due(H->retry_at) && H->st != HA_AUTH_FAILED) connect_now();
        return;
    }
    if(H->ph == PH_STARTING) {
        if(now() - H->starting_since > STARTING_MAX) conn_fail("HA did not finish starting");
        else if(H->retry_at && due(H->retry_at)) {
            H->retry_at = 0;
            H->deadline = now() + CONFIG_MS;
            H->step_id = send_msg("\"type\":\"get_config\"");
            if(!H->step_id) conn_fail("send failed");
        }
        else if(!H->retry_at && due(H->deadline)) conn_fail("no answer in time");
        return;
    }
    if(H->ph != PH_ONLINE && due(H->deadline)) {
        conn_fail(H->ph == PH_CONNECTING ? "connect timed out" : "no answer in time");
        return;
    }
    for(int i = 0; i < PEND_MAX; i++) {   /* calls and subscriptions without an answer */
        pend_t * p = &H->pend[i];
        if(p->kind == P_FREE || !due(p->deadline)) continue;
        pend_kind_t kind = (pend_kind_t)p->kind;
        p->kind = P_FREE;
        if(kind == P_CALL) {
            LOGW("ha: call %s timed out", p->ent);
            call_mark();
            result(p->tag, false);
            call_next(p->ent);
        }
    }
    if(!H->ready) return;
    if(H->st == HA_ONLINE && now() - H->online_since >= BACKOFF_RESET) {   /* stable: the next failure starts over */
        H->attempt = 0;
        if(H->ep == HA_EP_LOCAL) H->probes = 0;
    }
    if(H->ep != HA_EP_LOCAL && failback_tick()) return;
    if(H->ping_id) {
        if((int32_t)(H->last_rx - H->ping_at) >= 0) {   /* anything received since the ping: alive */
            H->ping_id = 0;
            H->ping_tries = 0;
        }
        else if(!due(H->ping_deadline)) return;
        else if(H->ping_tries < PING_TRIES) {
            LOGI("ha: no answer to a ping in %u s, pinging again", (unsigned)(PONG_MS / 1000));
            ping_send();
            return;
        }
        else {
            conn_fail("no pong: nothing received after 2 pings");
            return;
        }
    }
    if(now() - H->last_rx >= PING_IDLE_MS) {
        ping_send();
        return;
    }
    if(H->ph == PH_ONLINE && H->resync_at && due(H->resync_at)) resync_start();
}
