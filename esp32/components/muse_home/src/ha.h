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
 * Home Assistant over its WebSocket API (HA_SPEC 3): the protocol, the house catalogue and the service calls, in
 * plain C with cJSON. No LVGL and no model here: a transport carries text messages in, a sink takes the results out.
 *
 * Everything below runs in one context (the desktop's HA thread, the device's HA task): ha_init, ha_start, ha_tick,
 * the transport's ha_on_* reports and ha_call. Requests from the UI reach that context through the platform's queue.
 *
 * Sync (one connection, ids strictly increasing): auth -> get_config (waits while HA is starting) -> floors -> areas
 * -> devices (area via device) -> entity_registry/list_for_display (filter) -> subscribe_entities {entity_ids} (the
 * initial states, then compressed diffs) -> catalogue to the sink, ONLINE -> subscriptions to the three registry
 * "updated" events (a re-sync 3 s after the last one). Never get_states or the full entity registry.
 *
 * Shown: light, switch, fan, cover, climate; not hidden, no entity category, with an area (its own, else its
 * device's); minus "auxiliary" switches (their device also has a light, cover, climate, fan, camera, vacuum, media
 * player, lock or alarm entity). Labels panel_hide / panel_show override every rule but the area.
 *
 * Endpoints (HA_SPEC 3.7), in order: cfg.url (the LAN address), cfg.url_tailnet (Home Assistant's tailnet address,
 * only while the host says the tunnel is up: ha_set_tailnet_up), cfg.url_remote (Home Assistant Cloud, wss:// only).
 * 2 attempts in a row on local (then on the tailnet) that fail before HA answers move on to the next; a remote failure
 * or drop goes back to local first; ha_start / ha_kick / ha_reconnect (a network change, a user retry) start over with
 * local; a rejected token never switches endpoints. Fail-back: online on the remote or the tailnet, the transport's
 * probe op checks the better endpoints (from the remote: local, then the tailnet) 1 min after going online, then every
 * 2, 4, 5 min; once one answers, the panel switches to it when no call is in flight or queued and none was sent,
 * answered or timed out for 3 s. A switch, successful or not, counts toward the probe interval (the next round waits
 * twice as long) and starts the backoff over. Safety: nothing is opened or probed on the tailnet while its tunnel is
 * down (100.64/10 would leave by the default route), and a tunnel that goes down closes a tailnet connection at once
 * (a switch to local that was waiting becomes the next attempt). Its coming up acts at most once per 5 min, so a
 * flapping tunnel does not undo the backoff or the probe interval.
 *
 * Secrets: the token is copied and never logged; no message body over 160 characters is logged; the remote and the
 * tailnet URLs are never logged (logs say "local", "tailnet" or "remote").
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HA_AREAS_MAX    32
#define HA_ENTITIES_MAX 160
#define HA_ID_MAX       64          /* bytes incl. NUL; longer ids are skipped with a warning */
#define HA_NAME_MAX     48          /* bytes incl. NUL, cut on a UTF-8 boundary */
#define HA_MSG_MAX      (1024 * 1024)
#define HA_TICK_MS      100         /* call ha_tick() about this often */
#define HA_UNSET        INT16_MIN   /* a state value HA has not reported (yet) */
#define HA_URL_MAX      160
#define HA_TOKEN_MAX    600

typedef enum {
    HA_OFF,          /* not configured (no URL or token) or stopped */
    HA_CONNECTING,
    HA_AUTH,
    HA_SYNCING,
    HA_ONLINE,       /* detail: entities in the catalogue */
    HA_STARTING,     /* HA answers but is not RUNNING yet */
    HA_OFFLINE,      /* detail: seconds to the next attempt */
    HA_AUTH_FAILED,  /* token rejected: no retry until ha_kick() */
    HA_TOO_LARGE,    /* a message over HA_MSG_MAX: retried every 5 min */
} ha_status_t;

/* Which configured URL a connection uses (HA_SPEC 3.7). The order of preference is local, tailnet, remote. */
typedef enum {
    HA_EP_LOCAL,     /* cfg.url */
    HA_EP_REMOTE,    /* cfg.url_remote: the last resort */
    HA_EP_TAILNET,   /* cfg.url_tailnet: only while ha_set_tailnet_up(true) */
} ha_endpoint_t;

/* Same order as the model's entity kinds. */
typedef enum { HA_LIGHT, HA_SWITCH, HA_FAN, HA_COVER, HA_CLIMATE, HA_KIND_COUNT } ha_kind_t;

enum {
    HA_F_LEVEL = 1 << 0,     /* light: brightness */
    HA_F_CT = 1 << 1,        /* light: colour temperature */
    HA_F_POSITION = 1 << 2,  /* cover: set_cover_position */
    HA_F_STOP = 1 << 3,      /* cover: stop_cover */
    HA_F_SPEED = 1 << 4,     /* fan: set_percentage */
    HA_F_CONFIRM = 1 << 5,   /* turns on only with a hold (door, garage, gate and window covers) */
    HA_F_RANGE = 1 << 6,     /* climate: a low / high band (heat_cool) */
    HA_F_OFF = 1 << 7,       /* climate: "off" is one of its modes */
};

enum { HA_AVAIL_OK, HA_AVAIL_UNAVAILABLE, HA_AVAIL_UNKNOWN };

typedef enum {
    HA_HVAC_OFF, HA_HVAC_COOL, HA_HVAC_HEAT, HA_HVAC_HEAT_COOL, HA_HVAC_AUTO, HA_HVAC_DRY, HA_HVAC_FAN_ONLY,
    HA_HVAC_COUNT,   /* unknown */
} ha_hvac_t;

typedef enum {
    HA_ACT_NONE,     /* not reported */
    HA_ACT_OFF, HA_ACT_IDLE, HA_ACT_COOLING, HA_ACT_HEATING, HA_ACT_DRYING, HA_ACT_FAN,
} ha_action_t;

/* One entity's state, normalised (HA_SPEC 3.4). Values HA leaves out keep what was known (a light that turns off keeps
 * its brightness and colour temperature). */
typedef struct {
    char id[HA_ID_MAX];
    uint8_t avail;     /* HA_AVAIL_* */
    uint8_t on;        /* light / switch / fan: on; cover: open or opening; climate: mode not off */
    int8_t moving;     /* cover: +1 opening, -1 closing */
    uint8_t color;     /* light: in an hs / xy / rgb colour mode */
    int16_t level;     /* 0..100: brightness, fan speed, cover position */
    int16_t ct;        /* K */
    int16_t sp;        /* 0.1 °C: the target (heat_cool: the band's midpoint) */
    int16_t lo, hi;    /* 0.1 °C: heat_cool band */
    int16_t cur;       /* 0.1 °C */
    int16_t hum;       /* % */
    uint8_t hvac;      /* ha_hvac_t */
    uint8_t action;    /* ha_action_t */
} ha_state_t;

typedef struct {
    char id[HA_ID_MAX];
    char name[HA_NAME_MAX];
    int8_t floor;      /* floor level, 0 without a floor */
} ha_area_t;

typedef struct {
    char id[HA_ID_MAX];
    char name[HA_NAME_MAX];   /* friendly_name, trimmed, the area's name taken off its start */
    uint8_t kind;             /* ha_kind_t */
    uint8_t area;             /* index into areas */
    uint16_t flags;           /* HA_F_* */
    int16_t ct_min, ct_max;   /* K */
    uint8_t step;             /* fan: percentage step (0: any) */
    int16_t sp_min, sp_max;   /* 0.1 °C */
    uint8_t sp_step;          /* 0.1 °C */
    uint8_t hvac_modes;       /* bit (1 << ha_hvac_t) per mode */
    ha_state_t st;
} ha_entity_t;

/* Areas by floor level, then registry order; entities by area, kind, then name. One allocation (~45 KB). */
typedef struct {
    int areas_n, ents_n;
    ha_area_t areas[HA_AREAS_MAX];
    ha_entity_t ents[HA_ENTITIES_MAX];
    char version[16];         /* HA's version */
    uint32_t hash;            /* over areas and entities (not states): equal after a re-sync = no hand-off */
} ha_catalog_t;

/* A request: every field -1 = leave as is. */
typedef struct {
    char id[HA_ID_MAX];
    int32_t on;       /* 0/1 (cover: open / close; climate: off / the last mode) */
    int32_t level;    /* 0..100 */
    int32_t ct;       /* K */
    int32_t sp;       /* 0.1 °C */
    int32_t hvac;     /* ha_hvac_t */
    int32_t stop;     /* 1: cover stop */
} ha_call_t;

typedef struct {
    int (*open)(void * ctx, const char * ws_url);           /* asynchronous: ha_on_open() / ha_on_close() follow */
    int (*send)(void * ctx, const char * text, size_t len); /* one text message; < 0 on error */
    void (*close)(void * ctx);                              /* after it, nothing more is reported for that socket */
    void * ctx;
    /* Fail-back (HA_SPEC 3.7; NULL: none, the panel stays on the remote or the tailnet until it drops). Beside the
     * connection, checks that HA answers at ws_url: the Upgrade and HA's auth_required, then closes; sends nothing
     * else, never the token. Asynchronous: ha_on_probe() follows once (none within 20 s counts as no); < 0: it could
     * not start. One at a time: while an earlier probe has not reported, it returns < 0. */
    int (*probe)(void * ctx, const char * ws_url);
} ha_transport_t;

typedef struct {
    void (*status)(void * ctx, ha_status_t st, int detail);   /* also when only ha_endpoint() changed */
    void (*catalog)(void * ctx, ha_catalog_t * cat);   /* ownership passes to the sink: free with cfg.free */
    void (*state)(void * ctx, const ha_state_t * st);  /* a catalogue entity's state changed */
    void (*result)(void * ctx, uint32_t tag, bool ok); /* a call's outcome (ok false: failed, timed out, connection lost) */
    void * ctx;
} ha_sink_t;

typedef struct {
    const char * url;          /* "http://host:8123", "https://...", "ws://..." (copied): the local endpoint, tried first */
    const char * url_remote;   /* the fallback, e.g. "https://xxxx.ui.nabu.casa" (copied; NULL or "": none; never
                                * logged); https:// or wss:// only, unless remote_insecure */
    bool remote_insecure;      /* accept a plain http:// or ws:// url_remote (a test rig, never a product setting) */
    const char * token;        /* copied; never logged; the same token goes to every endpoint */
    const char * home_area;    /* the panel's area id: its entities are kept first when over the cap (copied) */
    uint32_t (*now_ms)(void);
    void * (*alloc)(size_t size);   /* buffers, catalogues and cJSON (device: PSRAM); NULL: malloc */
    void (*free)(void * p);
    void (*log)(int level, const char * fmt, ...);   /* 0 error, 1 warn, 2 info, 3 debug; may be NULL */
    uint32_t seed;             /* backoff jitter */
    const char * url_tailnet;  /* Home Assistant's tailnet (Tailscale) address, e.g. "http://100.x.y.z:8123" (copied;
                                * NULL or "": none; never logged): tried after local, before the remote, and only
                                * while ha_set_tailnet_up(true). Plain http:// / ws:// is fine: WireGuard encrypts it */
} ha_config_t;

/* The context (~22 KB: mirror, call slots, buffers) is one cfg.alloc block, so on the device it is in PSRAM; a re-init
 * (after ha_stop) frees the old one. Without memory everything below is a no-op and the status stays HA_OFF. */
void ha_init(const ha_config_t * cfg, const ha_transport_t * t, const ha_sink_t * s);
void ha_start(void);           /* connects, local first (HA_OFF without a URL and a token) */
void ha_stop(void);
void ha_kick(void);            /* not connected: try now, local first (network up, user retry; clears AUTH_FAILED and
                                * TOO_LARGE) */
void ha_reconnect(void);       /* settings or network changed: drop the connection (if any) and connect now, local first */
void ha_tick(void);            /* timeouts, ping, backoff, re-sync debounce */
void ha_on_open(void);
void ha_on_text(const char * text, size_t len);   /* one complete message */
void ha_on_close(void);
void ha_on_probe(bool answered);   /* the transport's answer to probe(): true when HA asked for the token */
/* The host's tunnel to the tailnet is up with its route in place (true) or gone (false); ha_init starts with it down,
 * so call it with the tunnel's state after every ha_init. Down: a connection or probe on the tailnet is closed or
 * ignored at once and the order goes on without it (local first, one try, when a switch to it was waiting for quiet).
 * Up puts the tailnet back in the order and, at most once per 5 min (and not within 5 min of the tunnel cutting a
 * connection), also acts: offline, a try now, local first, and if it fails the next one at once (not from AUTH_FAILED
 * or TOO_LARGE); during an attempt, if it fails, the next one at once; online on the remote, the next probe round
 * within 1 min. The strikes, the backoff and the probe interval stay. */
void ha_set_tailnet_up(bool up);
/* Assembly of a message from frames received in chunks: offset / total within the frame, fin on its last frame.
 * Complete messages go to ha_on_text(). False when the message is over HA_MSG_MAX (the connection is closed). */
bool ha_rx_fragment(const char * data, size_t len, size_t offset, size_t total, bool fin);
/* Queues a service call for a catalogue entity; tag comes back in the sink's result(). False (nothing sent, no
 * result): not online, unknown or unavailable entity. One call in flight per entity (a newer one replaces the queued
 * one, which reports ok), up to 8 in flight. */
bool ha_call(const ha_call_t * c, uint32_t tag);
ha_status_t ha_status(void);
const char * ha_status_name(ha_status_t st);
/* The connection's endpoint; not connected: the next attempt's (AUTH_FAILED: the one that rejected the token). */
ha_endpoint_t ha_endpoint(void);
bool ha_has_remote(void);      /* a usable url_remote is configured */
bool ha_has_tailnet(void);     /* a usable url_tailnet is configured (whether its tunnel is up or not) */
const char * ha_endpoint_name(ha_endpoint_t ep);   /* "local" / "tailnet" / "remote" */
const ha_catalog_t * ha_catalog(void);   /* the HA context's own copy (NULL before the first sync) */

/* Helpers, also used by the transports and the selftests. */
bool ha_ws_url(const char * url, char * out, size_t len);   /* http(s)/ws(s)://host[:port][/] -> ws(s)://.../api/websocket */
/* The call_service message for request c to entity e with message id (HA_SPEC 3.5); last_mode: the mode "on" restores
 * for a climate. Returns its length, 0 when the request maps to nothing. */
size_t ha_call_format(const ha_entity_t * e, const ha_call_t * c, uint32_t id, int last_mode, bool fahrenheit,
                      char * buf, size_t len);
/* friendly_name -> card name: trimmed, the area's name taken off its start (letters and digits compared without case,
 * "'s" ignored) when a word follows. */
void ha_strip_name(const char * area, const char * friendly, char * out, size_t len);
void ha_call_init(ha_call_t * c, const char * id);   /* every field -1 */
