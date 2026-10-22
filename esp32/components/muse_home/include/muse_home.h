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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The room panel: five swiped pages (Home, Dimmer, Climate, Settings and the
 * Effects lab) on a screen of their own beside Muse's face, the assistant's
 * orb and voice sheet on them, and the entity store behind them. The pages
 * are the desktop simulator's, copied unchanged into src/ by
 * tools/muse/sync_home.sh.
 */

typedef enum {
    MUSE_HOME_PAGE_HOME,
    MUSE_HOME_PAGE_DIMMER,
    MUSE_HOME_PAGE_CLIMATE,
    MUSE_HOME_PAGE_SETTINGS,
    MUSE_HOME_PAGE_LAB,     /* only with CONFIG_MUSE_HOME_LAB */
} muse_home_page_t;

/* ---- Panel: from the LVGL task, or with the display lock held ---- */

/* Called when a swipe runs off either end of the pages: dir -1 past Home,
 * +1 past the last page. Runs from the touch read: defer screen changes. */
typedef void (*muse_home_edge_cb_t)(int dir);

/*
 * Takes over `screen` (not the active one) and bakes the pages in chunks from
 * an LVGL timer, a few tens of ms at a time, so the face keeps moving while
 * they bake (about two seconds on the P4). `ready` runs on the LVGL task once
 * they're done; only then can the screen be shown. `board` names the panel on
 * the Settings page. The panel shares `indev` with the face: it passes touches
 * through untouched while it isn't active.
 */
void muse_home_start(lv_obj_t *screen, lv_indev_t *indev, const char *board, void (*ready)(void));
bool muse_home_ready(void);
/* Active while its screen is shown: inactive, its timers and animations stop
 * and touches pass through. Starts inactive. */
void muse_home_set_active(bool active);
void muse_home_set_edge_cb(muse_home_edge_cb_t cb);
/* Shows `page`, with the pages' own slide when `anim` and active. */
void muse_home_show(muse_home_page_t page, bool anim);
muse_home_page_t muse_home_page(void);

typedef enum {
    MUSE_HOME_WIFI_DOWN,      /* off, nothing saved, none in range, or a join failed */
    MUSE_HOME_WIFI_JOINING,
    MUSE_HOME_WIFI_UP,
} muse_home_wifi_t;

/* Muse's settings shown on the Settings page: screen brightness (percent, -1
 * to leave it) and its Wi-Fi: joined or joining, the network's name (an
 * SSID, any bytes: the page escapes and cuts it to fit) and the signal (dBm,
 * 0 when not connected). Cheap when nothing changed. */
void muse_home_set_status(int brightness, muse_home_wifi_t wifi, const char *ssid, int rssi);
/* Minutes since midnight for the Home header's clock; negative: no time shown
 * (the pages start so, until the clock is set: muse_home_clock_minutes()). */
void muse_home_set_clock(int minutes);
/* The Settings page's brightness slider moved: `pct` is 0..100. */
void muse_home_set_brightness_cb(void (*cb)(int pct));

/* ---- The assistant (CONFIG_MUSE_HOME_ASSIST): from the LVGL task ---- */

/*
 * The orb in the middle of the Home header and the voice sheet, a glass card
 * that rises over the page shown with the orb, the mode as its title and a
 * caption; Muse drives both. A hold on the orb (in the header, or in the
 * sheet) calls `talk` with true, then false when it ends: lifted, lost, or the
 * assistant made inactive. A press on the orb never swipes the page.
 *
 * The sheet rises when the mode goes from idle or error to listening,
 * thinking or speaking while the assistant and the pages are active. It goes
 * `return_s` after the mode returns to idle or turns to error (0: it stays),
 * on a tap outside it or a drag down (then it stays down until the mode is
 * idle again), and at once when the pages go inactive, on a page change
 * (muse_home_show() too), in the off mode or by muse_home_assist_hide(). It
 * is drawn on the pages' own overlay, under everything on lv_layer_top().
 */
typedef enum {
    MUSE_HOME_ASSIST_IDLE,
    MUSE_HOME_ASSIST_LISTENING,     /* the level is the microphone's */
    MUSE_HOME_ASSIST_THINKING,
    MUSE_HOME_ASSIST_SPEAKING,      /* the level is the speech's */
    MUSE_HOME_ASSIST_ERROR,
    MUSE_HOME_ASSIST_OFF,
} muse_home_assist_mode_t;

/* After muse_home_start(). `name` is the sheet's title outside a turn. */
void muse_home_assist_init(void (*talk)(bool down), const char *name, int return_s);
void muse_home_assist_set_name(const char *name);   /* copied, 31 bytes at most */
/* The assistant can take a turn (paired, with a microphone): only while this
 * and muse_home_set_active() are both true does the orb take presses and move,
 * and the sheet rise. Starts false. */
void muse_home_assist_set_active(bool active);
void muse_home_assist_set_mode(muse_home_assist_mode_t mode);   /* cheap when unchanged */
void muse_home_assist_set_level(float level);                   /* 0..1, smoothed */
/* Wrapped to muse_home_assist_page(): a line too wide wraps, and what passes
 * the last line is cut off. "": none (while listening the sheet asks the user
 * to go ahead). */
void muse_home_assist_set_caption(const char *text);
/* The sheet's caption page: up to `lines` lines of `cols` characters (by
 * count). Zero before the pages are ready. */
void muse_home_assist_page(int *cols, int *lines);
void muse_home_assist_hide(bool anim);   /* anim: it falls, else it goes at once */
bool muse_home_assist_shown(void);       /* rising or up (false once it falls) */

/* ---- The clock: from any task ---- */

/*
 * SNTP for the Home header's clock: from the NTP server the network's DHCP
 * offers and CONFIG_MUSE_HOME_SNTP_SERVER, or without DHCP's from that one
 * and CONFIG_MUSE_HOME_SNTP_SERVER_2, once the station has an IP, and again
 * every hour; the first sync steps the clock and later ones slew it. The time
 * zone is a POSIX TZ string from NVS (namespace muse_home, key tz, set with
 * home.tz) or CONFIG_MUSE_HOME_TZ; empty is UTC. Call once at boot, before
 * Wi-Fi has an address, so DHCP's server is taken.
 */
void muse_home_clock_start(void);
/* Minutes since local midnight, -1 while the clock hasn't been set. */
int muse_home_clock_minutes(void);
/* "home.tz" from the serial console or the BLE CMD characteristic: false when
 * `cmd` isn't it. A POSIX TZ string ("<+04>-4"; empty: UTC) is saved and
 * applied at once; `res` gets "ok" or "error: ...". */
bool muse_home_clock_command(const char *cmd, const char *value, char *res, size_t len);
/* {"set":true,"time":"2026-10-21 14:03:07","tz":"<+04>-4","syncs":1,
 * "ntp":"pool.ntp.org"}: whether the clock is set and the local time (null
 * until then), the zone ("" for UTC), SNTP syncs since boot and the server
 * that answered the last of them (DHCP's by its address), else the server
 * SNTP asks first, as of the clock's last poll (null before a sync). Returns
 * snprintf's count. */
int muse_home_clock_json(char *out, size_t len);

/* ---- Entity store: home entities by Home Assistant style id ---- */

/*
 * Entities have Home Assistant ids like "light.ceiling", "switch.relay_1" or
 * "climate.living_room_ac". The catalogue changes at run time: Home
 * Assistant's entities (port/ha_port.c) come and go with its registries, the
 * panel's own (its relays) are always there. The pages read each one's
 * confirmed state and ask for changes through the store; a backend registered
 * for the id's prefix carries out a request and reports the result, which is
 * what the pages then show. Home Assistant's backend has the prefix "" (every
 * id the longer prefixes don't take).
 *
 * muse_home_request() and muse_home_report() never block and can be called
 * from any task: they queue, and a 20 ms LVGL timer drains the queues, calls
 * the backends, updates the pages and calls the listeners, all on the LVGL
 * task. muse_home_get() can be called from any task too, and returns copies.
 *
 * Future AI link (not implemented): advertise "home.list" and "home.set" with
 * add_command() in build_register_json() (main/noise_control.cpp), and handle
 * them in on_ws_command() (main/app.c): "home.list" reads each entity with
 * muse_home_get_index(), "home.set" validates its parameters and calls
 * muse_home_request_ex() with MUSE_HOME_SRC_AI. The relay backend refuses
 * anything but MUSE_HOME_SRC_UI (only a person closes a relay): a command that
 * switches mains needs its own decision and confirmation path first. The
 * pages' model_toggle() and model_set_level() (src/model.h) send
 * MUSE_HOME_SRC_UI, so call them only from a touch handler. See README.md.
 */

#define MUSE_HOME_ID_MAX 64         /* including the terminating NUL */
#define MUSE_HOME_NAME_MAX 48       /* bytes including the NUL */
#define MUSE_HOME_UNCHANGED (-1)    /* request/report: leave this field as it is */

typedef enum {
    MUSE_HOME_SRC_UI,       /* a touch on the panel */
    MUSE_HOME_SRC_AI,       /* Muse, over the Link session (not wired up yet) */
    MUSE_HOME_SRC_DEVICE,   /* firmware: a backend, a restore, a schedule, a console command */
} muse_home_src_t;

typedef enum {
    MUSE_HOME_LIGHT,
    MUSE_HOME_SWITCH,
    MUSE_HOME_FAN,
    MUSE_HOME_COVER,
    MUSE_HOME_CLIMATE,
} muse_home_kind_t;

typedef enum {
    MUSE_HOME_AVAILABLE,
    MUSE_HOME_UNAVAILABLE,
    MUSE_HOME_UNKNOWN,      /* not reported yet (a cached catalogue before the first sync) */
} muse_home_avail_t;

typedef struct {
    char id[MUSE_HOME_ID_MAX];
    char name[MUSE_HOME_NAME_MAX];
    muse_home_kind_t kind;
    muse_home_avail_t avail;
    bool on;                /* cover: open; climate: a mode other than off */
    int level;              /* 0..100: brightness, speed or position */
    int ct;                 /* light: colour temperature in K, 0 unknown */
    int setpoint_x10;       /* climate: target in 0.1 C */
    int cur_x10;            /* climate: room temperature in 0.1 C, INT32_MIN unknown */
    int hvac;               /* climate: mode (off, cool, heat, heat_cool, auto, dry, fan_only), -1 unknown */
} muse_home_entity_t;

/* A change: every field but id and src MUSE_HOME_UNCHANGED when not asked for. */
typedef struct {
    char id[MUSE_HOME_ID_MAX];
    int on;                 /* 0/1 (cover: open / close; climate: off / its last mode) */
    int level;              /* 0..100 */
    int ct;                 /* K */
    int setpoint_x10;       /* 0.1 C */
    int hvac;               /* climate mode, as muse_home_entity_t.hvac */
    int stop;               /* 1: stop a moving cover */
    muse_home_src_t src;
    uint32_t tag;           /* the store's: backends pass it on, nobody else sets it */
} muse_home_req_t;

/* Carries out a request on the LVGL task. Reports the result with
 * muse_home_report() (or, for Home Assistant, its own state updates), now or
 * later; an error return means nothing changed and the card says so. Mustn't
 * block. */
typedef esp_err_t (*muse_home_backend_t)(const muse_home_req_t *req);
/* Called on the LVGL task after an entity's confirmed state changed. */
typedef void (*muse_home_listener_t)(const muse_home_entity_t *entity, void *arg);

/* Every field MUSE_HOME_UNCHANGED, src MUSE_HOME_SRC_DEVICE. */
void muse_home_req_init(muse_home_req_t *req, const char *id);
/* Queues a change; ESP_ERR_NOT_FOUND for an unknown id, ESP_ERR_INVALID_ARG
 * for a value out of range, ESP_ERR_NO_MEM when the queue is full,
 * ESP_ERR_INVALID_STATE before muse_home_start(). */
esp_err_t muse_home_request_ex(const muse_home_req_t *req);
/* The same, for on/off, level and setpoint only. */
esp_err_t muse_home_request(const char *id, int on, int level, int setpoint_x10, muse_home_src_t src);
/* A backend's confirmed state; same fields and errors as a request. */
esp_err_t muse_home_report(const char *id, int on, int level, int setpoint_x10);
/* The confirmed state; false for an unknown id or before the pages exist. */
bool muse_home_get(const char *id, muse_home_entity_t *out);
/* Entities by index, 0 up to muse_home_count() - 1 (the catalogue can change
 * between two calls: then an index names another entity or none). */
int muse_home_count(void);
bool muse_home_get_index(int index, muse_home_entity_t *out);
/* `prefix` matches the start of an id ("switch.relay_"); the longest match
 * wins. The string must stay valid. From any task; up to 4 backends and 4
 * listeners. */
esp_err_t muse_home_add_backend(const char *prefix, muse_home_backend_t fn);
esp_err_t muse_home_add_listener(muse_home_listener_t fn, void *arg);

/* ---- Home Assistant (CONFIG_MUSE_HOME_HA) ---- */

/*
 * A setup command, "ha.url", "ha.token", "ha.token+", "ha.room", "ha.remote",
 * "ha.connect", "ha.forget", "ha.status" and, with CONFIG_MUSE_HOME_HA_DEBUG,
 * "ha.req", "ha.test" and "ha.drop" (HA_SPEC 9.2), from the serial console or
 * the BLE CMD characteristic: false when `cmd` doesn't start with "ha.", and
 * "error: unknown ha command" for any other name that does. `res` gets "ok"
 * or "error: ...". "ha.url" takes an http(s) or ws(s) URL without
 * user:password@, query, fragment or anything muse_home_looks_secret() flags,
 * "ha.room" an area id. Neither the token nor the remote URL is echoed or
 * logged.
 */
bool muse_home_command(const char *cmd, const char *value, char *res, size_t len);
/* full: {"state":"online","version":...,"areas":15,"entities":93,
 * "room":"reception","cards":14,"token":true,"url":...,"remote":true,
 * "via":"local"}, else only state, entities and room (the BLE status). Never
 * the token or the remote URL itself. Returns snprintf's count. */
int muse_home_ha_status_json(char *out, size_t len, bool full);

#ifdef __cplusplus
}
#endif
