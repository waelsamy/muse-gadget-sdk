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
 * Home entities: the store the UI reads and writes (HA_SPEC 6).
 *
 * The model holds the whole house (a catalogue of areas and entities) in fixed slots whose lv_subject_t values the
 * UI reads; the pages show one room (an area) at a time. The UI changes entities only through model_request() and its
 * wrappers, which go to a backend (model_backend_t): it owns the real state and reports it back with model_apply_*.
 * fake_backend.c (the desktop default) simulates a home; the Home Assistant backends (desktop, device) feed the
 * catalogue and states from ha.c; the panel's own entities (its relays) are "locals", always in the panel's room.
 *
 * An optimistic backend's request shows at once; the backend's state confirms it, and a failed call or no
 * confirmation within 5 s puts the confirmed state back with a "Didn't respond" note. Everything here runs on the
 * LVGL task.
 */
#pragma once

#include "lvgl.h"
#include "ha.h"

typedef enum {
    ENT_LIGHT,
    ENT_SWITCH,
    ENT_FAN,
    ENT_COVER,
    ENT_CLIMATE,
} entity_kind_t;

enum { MODEL_OK, MODEL_UNAVAILABLE, MODEL_UNKNOWN };   /* entity avail */
/* A card's transient note (2 s): refused while offline, a call that failed or was not confirmed, a tap on an
 * unavailable entity. */
enum { MODEL_NOTE_NONE, MODEL_NOTE_OFFLINE, MODEL_NOTE_FAILED, MODEL_NOTE_UNAVAILABLE };

typedef enum {
    MODEL_LINK_NONE,        /* no Home Assistant set up */
    MODEL_LINK_CONNECTING,
    MODEL_LINK_SYNCING,
    MODEL_LINK_ONLINE,
    MODEL_LINK_STARTING,
    MODEL_LINK_OFFLINE,
    MODEL_LINK_AUTH_FAILED,
    MODEL_LINK_TOO_LARGE,
} model_link_t;

/* Which Home Assistant endpoint the link uses (HA_SPEC 3.7). */
typedef enum {
    MODEL_VIA_NONE,         /* one endpoint configured (or the backend does not say): nothing to show */
    MODEL_VIA_LOCAL,        /* the LAN address, with a fallback (remote or tailnet) configured */
    MODEL_VIA_REMOTE,       /* the last resort: Home Assistant Cloud */
    MODEL_VIA_TAILNET,      /* Home Assistant's tailnet address, through Tailscale */
} model_via_t;

/* The panel's Wi-Fi, as its backend reports it (the Settings page's Wi-Fi row). */
typedef enum {
    MODEL_WIFI_DOWN,        /* not connected: off, nothing saved, no saved network in range, or a join failed */
    MODEL_WIFI_JOINING,
    MODEL_WIFI_UP,
} model_wifi_t;
#define MODEL_WIFI_NAME_MAX 32   /* an SSID's bytes */

/* Entity flags: HA_F_* (ha.h). */
typedef struct {
    const char * id;      /* Home Assistant entity id: "light.ceiling", "switch.coffee" */
    const char * name;
    entity_kind_t kind;
    lv_subject_t * on;    /* int: 0/1 (cover: open; climate: mode not off) */
    lv_subject_t * level; /* int: 0..100 (brightness, speed, position) */
    lv_subject_t * ct;    /* int: K; 0 unknown, -1 a colour mode (no temperature to show) */
    lv_subject_t * avail; /* int: MODEL_OK / MODEL_UNAVAILABLE / MODEL_UNKNOWN */
    lv_subject_t * note;  /* int: MODEL_NOTE_* */
    lv_subject_t * moving;   /* int: cover -1 closing, 0, +1 opening */
    lv_subject_t * sp_x10;   /* climate: target, 0.1 C */
    lv_subject_t * cur_x10;  /* climate: room temperature, 0.1 C (INT32_MIN unknown) */
    lv_subject_t * hum;      /* climate: humidity % (-1 unknown) */
    lv_subject_t * hvac;     /* climate: ha_hvac_t (-1 unknown) */
    lv_subject_t * action;   /* climate: ha_action_t */
    const char * on_text; /* a switch card's state while on; NULL: "On" */
    bool confirm_on;      /* turns on only with a hold (scr_home.c): a relay, a door */
    uint16_t flags;       /* HA_F_* */
    int16_t ct_min, ct_max;
    uint8_t step;         /* fan percentage step */
    int16_t sp_min, sp_max;
    uint8_t sp_step;
    uint8_t hvac_modes;   /* bit (1 << ha_hvac_t) per mode */
    int8_t area;          /* area index; locals: the panel's room */
    bool local;           /* the panel's own: set by its backend, never refused offline */
} entity_t;

/* A device build can add its own entities (e.g. the panel's relays) with a model_extra.h on its include path that
 * defines MODEL_EXTRA_ENTITY_COUNT and MODEL_EXTRA_ENTITIES (a list of entity_t initialisers): locals. */
#if defined(__has_include)
#if __has_include("model_extra.h")
#include "model_extra.h"
#endif
#endif
#ifndef MODEL_EXTRA_ENTITY_COUNT
#define MODEL_EXTRA_ENTITY_COUNT 0
#endif
#define MODEL_LOCAL_MAX  8
#define MODEL_ENTITY_MAX (HA_ENTITIES_MAX + MODEL_LOCAL_MAX)
#define MODEL_AREAS_MAX  HA_AREAS_MAX
#define MODEL_ROOM_PANEL (-1)   /* the room without areas: the panel's locals ("This panel") */

/* Slots: the locals first (fixed), then the catalogue. model_entity_count() of them are in use. */
extern entity_t model_entities[MODEL_ENTITY_MAX];
extern lv_subject_t * model_temp_x10;     /* shown room's climate: room temperature, 0.1 C */
extern lv_subject_t * model_setpoint_x10; /* shown room's climate: setpoint, 0.1 C (the Climate dial edits it) */
extern lv_subject_t * model_humidity;     /* shown room's climate: % */
extern lv_subject_t * model_hvac;         /* shown room's climate: ha_hvac_t, -1 unknown */
extern lv_subject_t * model_hvac_action;  /* shown room's climate: ha_action_t */
extern lv_subject_t * model_climate;      /* slot of the shown room's climate, -1 none (changes with room or AC) */
extern lv_subject_t * model_climate_avail;/* MODEL_OK / UNAVAILABLE / UNKNOWN of that climate */
extern lv_subject_t * model_wifi_rssi;    /* dBm, -71..-46, 1 Hz random walk; 0: not connected */
extern lv_subject_t * model_wifi;         /* model_wifi_t */
extern lv_subject_t * model_wifi_name;    /* string: the network's name as it is, any bytes; "" not known */
extern lv_subject_t * model_power_w;      /* W; -1: the backend has no power figure */
extern lv_subject_t * model_clock_min;    /* minutes since midnight; < 0: not known yet, no time shown */
extern lv_subject_t * model_local_ctrl;   /* int 0/1 */
extern lv_subject_t * model_brightness;   /* int 0..100 */
extern lv_subject_t * model_room;         /* the area shown (MODEL_ROOM_PANEL without areas) */
extern lv_subject_t * model_rev;          /* bumps on every catalogue change */
extern lv_subject_t * model_link;         /* model_link_t */
extern lv_subject_t * model_link_count;   /* ONLINE: entities; OFFLINE: seconds to the next attempt */
extern lv_subject_t * model_link_via;     /* model_via_t (set before model_link when both change) */

typedef struct {
    int32_t on, level, ct, sp_x10, hvac;  /* -1: unchanged */
    int32_t stop;                         /* 1: cover stop */
} model_req_t;

typedef struct {
    const char * name;
    bool optimistic;                     /* the model shows a request before the backend confirms it */
    void (*init)(void);                  /* model_init(): the catalogue, the initial state, timers */
    /* false: refused now (offline): the card notes it. The outcome may follow with model_apply_result(tag). */
    bool (*request)(entity_t * e, const model_req_t * r, uint32_t tag);
    void (*set_default_room)(const char * area_id);   /* persist it; may be NULL */
    void (*retry)(void);                 /* Settings: connect again now; may be NULL */
} model_backend_t;

/* The backend used unless model_set_backend() names another: fake_backend.c on the desktop, the store on the device. */
extern const model_backend_t model_backend_default;
void model_set_backend(const model_backend_t * b);   /* before model_init() */
const model_backend_t * model_backend(void);
/* Before model_init(): a local entity (copied; kept by pointer: tmpl->id, ->name must stay valid), after the
 * MODEL_EXTRA_ENTITIES. */
void model_add_local(const entity_t * tmpl);

void model_init(void);                    /* creates the subjects, the locals, then the backend's init() */
int model_entity_count(void);
entity_t * model_find(const char * id);   /* NULL if no entity has this id */
int model_index(const entity_t * e);      /* its slot */
uint32_t model_revision(void);            /* model_rev's value, set before the slots change (pages compare it) */

/* Requests (from a touch handler). */
void model_req_init(model_req_t * r);
bool model_request(entity_t * e, const model_req_t * r);   /* false: refused (offline, unavailable): noted */
void model_toggle(entity_t * e);          /* cover: open / close, stop while moving with HA_F_STOP */
void model_set_level(entity_t * e, int32_t level);   /* clamped to 0..100; above 0 turns on, 0 off */
void model_set_ct(entity_t * e, int32_t kelvin);
void model_set_setpoint(entity_t * e, int32_t sp_x10);
void model_set_hvac(entity_t * e, int32_t mode);
void model_retry(void);                   /* the backend's retry (Settings row) */

/* Rooms. */
int model_area_count(void);
const char * model_area_name(int a);      /* MODEL_ROOM_PANEL: "This panel" */
const char * model_area_id(int a);        /* MODEL_ROOM_PANEL: "" */
int model_area_find(const char * id_or_name);   /* -2 if none */
/* The room's cards in catalogue order (no climate), the locals last in the panel's room; returns how many there are
 * (may exceed max; out gets the first max). */
int model_room_cards(int a, entity_t ** out, int max);
int model_room_climates(int a, entity_t ** out, int max);
int model_room_lights_on(int a);
void model_show_room(int a);              /* the view only: back to the default room after 10 min without a touch */
int model_default_room(void);
void model_set_default_room(int a);       /* persists through the backend and shows it */

/* The shown room's climate (model_climate): its entity, how many the room has, which one, the next one. */
entity_t * model_climate_entity(void);
int model_climate_count(void);
int model_climate_index(void);
void model_climate_cycle(void);
/* While the Climate dial is held, the setpoint view is the dial's: confirmed setpoints do not move it. */
void model_climate_edit(bool editing);

/* Backend inputs (LVGL task). */
void model_load_demo(void);               /* the demo house: one area, ten entities and a thermostat */
void model_apply_catalog(const ha_catalog_t * cat);   /* the house changed: slots, areas, rooms */
void model_apply_state(const ha_state_t * st);
void model_apply_result(uint32_t tag, bool ok);
void model_set_link(model_link_t link, int32_t count);
void model_set_link_via(model_via_t via);   /* MODEL_VIA_NONE until a backend sets it */
/* The panel's Wi-Fi: its state, the network's name (an SSID, cut at MODEL_WIFI_NAME_MAX bytes; "" or NULL not
 * known) and its signal in dBm (0 while not connected). */
void model_set_wifi(model_wifi_t state, const char * name, int32_t rssi);
void model_set_default_room_id(const char * area_id); /* the setting, before or after the catalogue */
void model_set_local_state(entity_t * e, int32_t on, int32_t level);   /* a local's backend: its confirmed state */
