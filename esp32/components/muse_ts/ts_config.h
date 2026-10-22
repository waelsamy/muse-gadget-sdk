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

#pragma once

/*
 * The Tailscale settings, their checks, the ts.* setup commands and the status text: plain C with no
 * ESP-IDF in it, so tests/test_muse_ts.py runs it on the host. muse_ts.c gives it NVS and the task.
 *
 * NVS namespace "ts" (MicroLink keeps its own keys in "microlink" and its peer cache in "ml_peers", as
 * upstream does; ts.forget wipes all three):
 *   authkey  string  the auth key (tskey-auth-...); never logged or echoed; empty after ts.forget
 *   ha       string  Home Assistant's tailnet address, normalised to "host:port"
 *   name     string  the panel's name on the tailnet
 *   en       u8      0 after ts.down; absent means on
 *   joined   u8      1 once the panel has been on the tailnet: its node key carries later sessions,
 *                    without the auth key, which may then be cleared; only ts.forget clears it
 *   tfloor   u32     Unix seconds kept ahead of every WireGuard handshake timestamp sent, so one after a
 *                    restart is newer even if SNTP can't set the clock (ts_floor_due)
 * A string that is there wins, even empty, else its Kconfig seed is used (as Home Assistant's are).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TS_NVS_NS       "ts"
#define TS_KEY_AUTHKEY  "authkey"
#define TS_KEY_HA       "ha"
#define TS_KEY_NAME     "name"
#define TS_KEY_EN       "en"
#define TS_KEY_JOINED   "joined"
#define TS_KEY_TFLOOR   "tfloor"

/* MicroLink's own node keys (third_party/microlink: microlink.c), which muse_ts.c checks were saved. */
#define TS_ML_NVS_NS    "microlink"
#define TS_ML_NODE_KEY  "wg_private"

#define TS_AUTHKEY_MIN  20
#define TS_AUTHKEY_MAX  128         /* bytes incl. NUL */
#define TS_HOST_MAX     72          /* a host name or dotted quad, incl. NUL */
#define TS_HA_MAX       80          /* "host:port" incl. NUL: room for any host and port */
#define TS_NAME_MAX     64          /* a DNS label: 63 characters */
#define TS_HA_PORT      8123
#define TS_URL_MAX      40          /* "http://255.255.255.255:65535" */

/* Home Assistant's tailnet address: a 100.64.0.0/10 address or a MagicDNS name, and a port. */
typedef struct {
    bool is_ip;
    uint32_t ip;                    /* host order, when is_ip */
    char host[TS_HOST_MAX];         /* the dotted quad, or the name in lower case; "": not set */
    uint16_t port;
} ts_ha_t;

/*
 * An auth key: "tskey-" and letters, digits, '-' or '_', TS_AUTHKEY_MIN to TS_AUTHKEY_MAX - 1 characters,
 * and none of Tailscale's other secrets (tskey-client-, tskey-api-, tskey-scim-, tskey-webhook-), which
 * can't register a machine. NULL when it's one, else the reason, ready to be a command's result (never
 * any of the key).
 */
const char *ts_authkey_problem(const char *key);

/* ts_authkey_problem(key) == NULL. */
bool ts_authkey_ok(const char *key);

/* A DNS label: letters, digits and '-' (not first or last), 1 to 63 characters. */
bool ts_name_ok(const char *name);

/* 100.64.0.0/10, Tailscale's addresses (host order). */
bool ts_ip_in_tailnet(uint32_t ip);

/* "a.b.c.d" from a host-order address; out has room for 16 bytes. */
void ts_ip_str(uint32_t ip, char *out);

/* A URL ("scheme://", user info and port optional) whose host is a 100.64.0.0/10 address, as a dotted quad:
 * one that belongs in ts.ha, not in ha.url. */
bool ts_url_in_tailnet(const char *url);

/*
 * Parses what ts.ha takes: an optional http:// or ws://, then a tailnet address or a host name, an
 * optional :port (8123 if none) and an optional trailing '/'. NULL when it's good (out filled), else
 * the reason, ready to be a command's result.
 */
const char *ts_ha_parse(const char *text, ts_ha_t *out);

/* "host:port", the form NVS keeps. Returns snprintf's length. */
int ts_ha_format(const ts_ha_t *ha, char *out, size_t len);

/* "http://a.b.c.d:port", what Home Assistant's layer is handed. Returns snprintf's length. */
int ts_url(uint32_t ip, uint16_t port, char *out, size_t len);

/* text holds a tailnet key: "tskey-", any case. */
bool ts_holds_key(const char *text);

/* A command whose value is never logged or echoed: ts.auth... in any case, or a tailnet key in the command
 * or its value (a key sent under the wrong command). */
bool ts_secret(const char *cmd, const char *value);

/* What every command but ts.authkey answers when it or its value holds a tailnet key: it's refused, so a key
 * sent under the wrong command is neither saved, shown nor sent on (ts_misplaced_key()). */
#define TS_ANSWER_KEY_ELSEWHERE "error: auth keys only as ts.authkey=KEY"

/* cmd or value holds a tailnet key and cmd isn't exactly ts.authkey: the line is refused (TS_ANSWER_KEY_ELSEWHERE). */
bool ts_misplaced_key(const char *cmd, const char *value);

/* The wall clock counts as set from this Unix time on (2023-11-14), the Home header's rule
 * (components/muse_home/muse_home_clock.c): before it, nobody has set it since the power came on. */
#define TS_CLOCK_SET_AFTER 1700000000

/* A session waits for a set clock, so WireGuard never stamps a handshake with a time from before it. */
bool ts_clock_set(int64_t unix_s);

/* Where the settings are kept: NVS on the device, a table in the tests. */
typedef struct {
    int (*get_str)(void *ctx, const char *key, char *out, size_t len);   /* 0 found, 1 not there, -1 error */
    int (*set_str)(void *ctx, const char *key, const char *value);       /* 0 ok */
    int (*get_u8)(void *ctx, const char *key, uint8_t *out);             /* 0 found, 1 not there, -1 error */
    int (*set_u8)(void *ctx, const char *key, uint8_t value);            /* 0 ok */
    int (*erase_all)(void *ctx);                                         /* the whole namespace; 0 ok */
    void *ctx;
} ts_store_t;

typedef struct {
    char authkey[TS_AUTHKEY_MAX];   /* "": none (a malformed seed counts as none) */
    ts_ha_t ha;
    char name[TS_NAME_MAX];         /* "": the default name */
    bool enabled, joined;
} ts_settings_t;

/* The settings as stored, a seed for each string that isn't. */
void ts_settings_load(const ts_store_t *st, const char *seed_key, const char *seed_ha, const char *seed_name,
                      ts_settings_t *out);

/* A session can start with an auth key, or without one once the panel has joined (its node key). */
bool ts_can_start(bool has_key, bool joined);

/* lwIP's tailnet hooks hold 100.64.0.0/10 while a session can run (Tailscale on, and a key or a joined node
 * key: refused or not) or one hasn't gone yet (session); otherwise lwIP routes it as every other build does. */
bool ts_guard_armed(bool enabled, bool has_key, bool joined, bool session);

/*
 * The session sends the auth key when there is one and the panel hasn't joined, or key_turn says so:
 * a key ts.authkey just set, or the node key alone that didn't connect (muse_ts.c).
 */
bool ts_sends_key(bool has_key, bool joined, bool key_turn);

/* How the next session registers: with the auth key, with the node key alone, or not at all. */
typedef enum { TS_WAY_NONE, TS_WAY_KEY, TS_WAY_NODE } ts_way_t;

/*
 * The way ts_sends_key() picks, unless the control server has turned it down since the settings last
 * changed (refused_key, refused_node): then the other way if the panel has one (a joined panel with a key
 * has both), else none, so a key the server refuses isn't sent again and again until a setting changes.
 */
ts_way_t ts_next_way(bool has_key, bool joined, bool key_turn, bool refused_key, bool refused_node);

/* The time floor (TS_KEY_TFLOOR) is kept TS_FLOOR_AHEAD_S ahead of the timestamps' clock, and rewritten
 * once that clock is within half of it. */
#define TS_FLOOR_AHEAD_S 1200

/*
 * True when the floor must be rewritten, now_s being the timestamps' clock in Unix seconds (0: not set):
 * *next is then what to store. One write every ten minutes or so while a session runs.
 */
bool ts_floor_due(uint64_t now_s, uint32_t stored, uint32_t *next);

/* What a command changed, for the task (ts_hooks_t.apply). */
enum {
    TS_APPLY_KEY = 1 << 0,
    TS_APPLY_HA = 1 << 1,
    TS_APPLY_NAME = 1 << 2,
    TS_APPLY_EN = 1 << 3,
    TS_APPLY_FORGET = 1 << 4,
};

typedef struct {
    void (*apply)(void *ctx, unsigned what);               /* settings changed: don't block */
    int (*status)(void *ctx, char *out, size_t len);       /* ts.status's one line */
    void *ctx;
} ts_hooks_t;

/*
 * Runs a ts.* setup command: cmd is the part before '=', value the rest. False when cmd isn't one.
 * Answers fit muse_ble.c's 56-byte result and its 64-byte "cmd: answer" line, and never hold the key: any
 * command but ts.authkey whose name or value holds one answers TS_ANSWER_KEY_ELSEWHERE and does nothing.
 *   ts.authkey=K  saves the key, one write; the task's next session sends it. Empty clears it: a
 *                 panel that has joined stays on the tailnet without it. Never echoed
 *   ts.ha=A       saves Home Assistant's address (empty: none); never answers with it (private)
 *   ts.name=N     the panel's tailnet name (empty: the default)
 *   ts.up/down    on or off (kept)
 *   ts.status     the one-line state
 *   ts.forget     erases the ts namespace, then keeps an empty auth key there (a key seed would join
 *                 again at once, as a new machine) and ts.down if it was down; the task leaves the
 *                 tailnet and wipes MicroLink's keys. ts.ha and ts.name go back to their seeds
 */
bool ts_command(const ts_store_t *st, const ts_hooks_t *hooks, const char *cmd, const char *value, char *res,
                size_t len);

/* What the status is made from. No secrets: there's no field the key could go in; Home Assistant's address is
 * here, but the status never shows it. */
typedef struct {
    const char *state;              /* "off", "no auth key", "waiting for Wi-Fi", ..., "connected" */
    bool enabled, key, joined;
    bool clock;                     /* the wall clock is set (ts_clock_set) */
    uint32_t ip;                    /* the panel's tailnet address (host order); 0: none yet */
    char name[64];                  /* its MagicDNS name */
    uint16_t derp;                  /* the home DERP region; 0: none yet */
    char derp_code[8];
    int peers;
    char ha[TS_HA_MAX];             /* ts.ha, "host:port"; "": not set */
    bool ha_is_ip;                  /* ts.ha is set, and an address rather than a name */
    uint32_t ha_ip;                 /* what it resolves to; 0: not (yet) */
    const char *ha_path;            /* "direct", "derp" or "absent" (not in the netmap); NULL: not set */
    uint16_t ha_region;             /* its home DERP region in the netmap, which the panel's follows; 0: unknown */
    char ha_url[TS_URL_MAX];        /* what muse_ts_ha_url() hands out; "": nothing */
    char ha_tailnet[TS_URL_MAX];    /* what muse_ts_ha_tailnet_url() hands out; "": nothing */
    int64_t key_expiry;             /* the node key's expiry, Unix seconds; 0: none known */
    uint32_t internal_free, internal_min, psram_free;
} ts_status_t;

/* The console's @ts JSON: Home Assistant's whether it's set, an address, resolved, how it's reached, whether
 * there's an endpoint and the tunnel carries it, its home DERP region, never the address. Returns snprintf's
 * length. */
int ts_status_json(const ts_status_t *s, char *out, size_t len);

/* One line, for the BLE command's result: "connected 100.64.1.2 dbi 3 peers". */
int ts_status_line(const ts_status_t *s, char *out, size_t len);
