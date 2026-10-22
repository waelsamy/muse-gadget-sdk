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

#include "model.h"

#define CONFIRM_MS   5000      /* an optimistic request without confirmation goes back */
#define NOTE_MS      2000
#define TIMER_MS     100       /* runs only while a request is pending or a note shows */
#define RETURN_MS    600000    /* the view goes back to the panel's room after this long without a touch */
#define RETURN_CHECK 10000

typedef struct {
    bool active;
    bool ok;            /* the backend's call succeeded: the next state confirms */
    uint32_t tag;
    uint32_t deadline;
    model_req_t req;
    int32_t on, level, ct, sp, hvac, moving;   /* confirmed */
} pend_t;

typedef struct {
    char id[HA_ID_MAX];
    char name[HA_NAME_MAX];
} area_t;

entity_t model_entities[MODEL_ENTITY_MAX];

lv_subject_t * model_temp_x10;
lv_subject_t * model_setpoint_x10;
lv_subject_t * model_humidity;
lv_subject_t * model_hvac;
lv_subject_t * model_hvac_action;
lv_subject_t * model_climate;
lv_subject_t * model_climate_avail;
lv_subject_t * model_wifi_rssi;
lv_subject_t * model_wifi;
lv_subject_t * model_wifi_name;
lv_subject_t * model_power_w;
lv_subject_t * model_clock_min;
lv_subject_t * model_local_ctrl;
lv_subject_t * model_brightness;
lv_subject_t * model_room;
lv_subject_t * model_rev;
lv_subject_t * model_link;
lv_subject_t * model_link_count;
lv_subject_t * model_link_via;

#ifdef MODEL_EXTRA_ENTITIES
static const entity_t extra[MODEL_EXTRA_ENTITY_COUNT] = { MODEL_EXTRA_ENTITIES };
#endif
static const entity_t * local_tmpl[MODEL_LOCAL_MAX];
static int locals_added;
static int locals_n;
static int ents_n;                 /* catalogue entities, after the locals */
static char (*ids)[HA_ID_MAX];     /* catalogue strings, per slot (lv_malloc: the device's PSRAM heap) */
static char (*names)[HA_NAME_MAX];
static pend_t * pend;
static area_t areas[MODEL_AREAS_MAX];
static int areas_n;
static char wifi_name[MODEL_WIFI_NAME_MAX + 1], wifi_name_prev[MODEL_WIFI_NAME_MAX + 1];
static char default_id[HA_ID_MAX];
static int default_room = MODEL_ROOM_PANEL;
static uint32_t revision;
static uint32_t tags;
static uint32_t note_until[MODEL_ENTITY_MAX];
static lv_timer_t * timer;
static lv_timer_t * return_timer;
static const model_backend_t * backend;
/* the shown room's climate */
static entity_t * clim;
static int clim_n;
static int clim_i;
static bool clim_edit;
static lv_observer_t * clim_obs[6];

static lv_subject_t * int_subject(void)
{
    return lv_subject_create(LV_SUBJECT_TYPE_INT);
}

static void set_int(lv_subject_t * s, int32_t v)
{
    if(lv_subject_get_int(s) != v) lv_subject_set_int(s, v);
}

void model_set_backend(const model_backend_t * b)
{
    backend = b;
}

const model_backend_t * model_backend(void)
{
    return backend ? backend : &model_backend_default;
}

void model_add_local(const entity_t * tmpl)
{
    if(locals_added + MODEL_EXTRA_ENTITY_COUNT < MODEL_LOCAL_MAX) local_tmpl[locals_added++] = tmpl;
}

int model_entity_count(void)
{
    return locals_n + ents_n;
}

int model_index(const entity_t * e)
{
    return e ? (int)(e - model_entities) : -1;
}

uint32_t model_revision(void)
{
    return revision;
}

entity_t * model_find(const char * id)
{
    if(!id) return NULL;
    for(int i = 0; i < model_entity_count(); i++) {
        if(lv_streq(model_entities[i].id, id)) return &model_entities[i];
    }
    return NULL;
}

static void slot_reset(entity_t * e)
{
    lv_subject_t * keep[11] = { e->on, e->level, e->ct, e->avail, e->note, e->moving, e->sp_x10, e->cur_x10, e->hum,
                                e->hvac, e->action };
    lv_memzero(e, sizeof(*e));
    e->on = keep[0];
    e->level = keep[1];
    e->ct = keep[2];
    e->avail = keep[3];
    e->note = keep[4];
    e->moving = keep[5];
    e->sp_x10 = keep[6];
    e->cur_x10 = keep[7];
    e->hum = keep[8];
    e->hvac = keep[9];
    e->action = keep[10];
}

/* Copies a template into a slot (subjects kept). */
static void slot_from(entity_t * e, const entity_t * t)
{
    slot_reset(e);
    e->id = t->id;
    e->name = t->name;
    e->kind = t->kind;
    e->on_text = t->on_text;
    e->confirm_on = t->confirm_on;
    e->flags = t->flags;
    e->ct_min = t->ct_min;
    e->ct_max = t->ct_max;
    e->step = t->step;
    e->sp_min = t->sp_min;
    e->sp_max = t->sp_max;
    e->sp_step = t->sp_step;
    e->hvac_modes = t->hvac_modes;
}

/* ---- rooms ---- */

int model_area_count(void)
{
    return areas_n;
}

const char * model_area_name(int a)
{
    return a >= 0 && a < areas_n ? areas[a].name : "This panel";
}

const char * model_area_id(int a)
{
    return a >= 0 && a < areas_n ? areas[a].id : "";
}

int model_area_find(const char * s)
{
    if(!s || !*s) return -2;
    for(int i = 0; i < areas_n; i++) {
        if(lv_streq(areas[i].id, s)) return i;
    }
    for(int i = 0; i < areas_n; i++) {
        if(lv_streq(areas[i].name, s)) return i;
    }
    return -2;
}

static bool in_room(const entity_t * e, int a)
{
    return e->local ? a == default_room : e->area == a;
}

int model_room_cards(int a, entity_t ** out, int max)
{
    int n = 0;
    for(int pass = 0; pass < 2; pass++) {   /* the catalogue, then the locals */
        for(int i = 0; i < model_entity_count(); i++) {
            entity_t * e = &model_entities[i];
            if(e->local != (pass == 1) || e->kind == ENT_CLIMATE || !in_room(e, a)) continue;
            if(n < max && out) out[n] = e;
            n++;
        }
    }
    return n;
}

int model_room_climates(int a, entity_t ** out, int max)
{
    int n = 0;
    for(int i = 0; i < model_entity_count(); i++) {
        entity_t * e = &model_entities[i];
        if(e->kind != ENT_CLIMATE || !in_room(e, a)) continue;
        if(n < max && out) out[n] = e;
        n++;
    }
    return n;
}

int model_room_lights_on(int a)
{
    int n = 0;
    for(int i = 0; i < model_entity_count(); i++) {
        entity_t * e = &model_entities[i];
        n += e->kind == ENT_LIGHT && in_room(e, a) && lv_subject_get_int(e->on) &&
             lv_subject_get_int(e->avail) == MODEL_OK;
    }
    return n;
}

/* ---- the shown room's climate: its subjects mirrored into the view subjects ---- */

static void climate_mirror_cb(lv_observer_t * o, lv_subject_t * s)
{
    entity_t * e = clim;
    if(!e) return;
    if(!clim_edit) set_int(model_setpoint_x10, lv_subject_get_int(e->sp_x10));
    set_int(model_temp_x10, lv_subject_get_int(e->cur_x10));
    set_int(model_humidity, lv_subject_get_int(e->hum));
    set_int(model_hvac, lv_subject_get_int(e->hvac));
    set_int(model_hvac_action, lv_subject_get_int(e->action));
    set_int(model_climate_avail, lv_subject_get_int(e->avail));
}

static void climate_detach(void)
{
    for(int i = 0; i < 6; i++) {
        if(clim_obs[i]) lv_observer_delete(clim_obs[i]);
        clim_obs[i] = NULL;
    }
}

static void climate_attach(void)
{
    entity_t * list[8];
    clim_n = model_room_climates(lv_subject_get_int(model_room), list, 8);
    if(clim_n > 8) clim_n = 8;
    if(clim_i >= clim_n) clim_i = 0;
    entity_t * e = clim_n ? list[clim_i] : NULL;
    if(e == clim && clim_obs[0]) {
        set_int(model_climate, model_index(e));
        return;
    }
    climate_detach();
    clim = e;
    if(e) {
        lv_subject_t * subs[6] = { e->sp_x10, e->cur_x10, e->hum, e->hvac, e->action, e->avail };
        for(int i = 0; i < 6; i++) clim_obs[i] = lv_subject_add_observer(subs[i], climate_mirror_cb, NULL);
    }
    set_int(model_climate, e ? model_index(e) : -1);
}

entity_t * model_climate_entity(void)
{
    return clim;
}

int model_climate_count(void)
{
    return clim_n;
}

int model_climate_index(void)
{
    return clim_i;
}

void model_climate_cycle(void)
{
    if(clim_n < 2) return;
    clim_i = (clim_i + 1) % clim_n;
    climate_attach();
}

void model_climate_edit(bool editing)
{
    clim_edit = editing;
    if(!editing && clim) climate_mirror_cb(NULL, NULL);
}

/* ---- room view ---- */

static void return_cb(lv_timer_t * t)
{
    if(lv_subject_get_int(model_room) == default_room) {
        lv_timer_delete(t);
        return_timer = NULL;
        return;
    }
    if(lv_display_get_inactive_time(NULL) >= RETURN_MS) model_show_room(default_room);
}

void model_show_room(int a)
{
    if(a != MODEL_ROOM_PANEL && (a < 0 || a >= areas_n)) return;
    if(a != lv_subject_get_int(model_room)) {
        clim_i = 0;
        lv_subject_set_int(model_room, a);
        climate_attach();
    }
    if(a != default_room && !return_timer) return_timer = lv_timer_create(return_cb, RETURN_CHECK, NULL);
}

int model_default_room(void)
{
    return default_room;
}

static void locals_place(void)
{
    for(int i = 0; i < locals_n; i++) model_entities[i].area = (int8_t)default_room;
}

void model_set_default_room(int a)
{
    if(a != MODEL_ROOM_PANEL && (a < 0 || a >= areas_n)) return;
    bool moved = a != default_room;
    default_room = a;
    lv_strlcpy(default_id, model_area_id(a), sizeof(default_id));
    locals_place();
    if(model_backend()->set_default_room) model_backend()->set_default_room(default_id);
    if(moved && locals_n) {   /* the locals moved room: the cards of both change */
        revision++;
        lv_subject_set_int(model_rev, (int32_t)revision);
    }
    model_show_room(a);
}

void model_set_default_room_id(const char * area_id)
{
    lv_strlcpy(default_id, area_id ? area_id : "", sizeof(default_id));
    int a = model_area_find(default_id);
    if(a < 0) return;   /* applied when the catalogue arrives */
    default_room = a;
    locals_place();
}

/* ---- requests ---- */

static void timer_cb(lv_timer_t * t);

static void timer_need(void)
{
    if(!timer) timer = lv_timer_create(timer_cb, TIMER_MS, NULL);
}

static void note(entity_t * e, int32_t n)
{
    int i = model_index(e);
    lv_subject_set_int(e->note, n);
    note_until[i] = lv_tick_get() + NOTE_MS;
    timer_need();
}

static void pend_restore(entity_t * e, pend_t * p)
{
    set_int(e->level, p->level);
    set_int(e->ct, p->ct);
    set_int(e->sp_x10, p->sp);
    set_int(e->hvac, p->hvac);
    set_int(e->moving, p->moving);
    set_int(e->on, p->on);
    p->active = false;
}

static void timer_cb(lv_timer_t * t)
{
    uint32_t now = lv_tick_get();
    bool more = false;
    for(int i = 0; i < model_entity_count(); i++) {
        entity_t * e = &model_entities[i];
        pend_t * p = &pend[i];
        if(p->active) {
            if((int32_t)(now - p->deadline) >= 0) {
                bool failed = !p->ok;
                pend_restore(e, p);
                if(failed) note(e, MODEL_NOTE_FAILED);
            }
            more = true;
        }
        if(lv_subject_get_int(e->note) != MODEL_NOTE_NONE) {
            if((int32_t)(now - note_until[i]) >= 0) lv_subject_set_int(e->note, MODEL_NOTE_NONE);
            else more = true;
        }
    }
    if(!more) {
        lv_timer_delete(t);
        timer = NULL;
    }
}

void model_req_init(model_req_t * r)
{
    r->on = r->level = r->ct = r->sp_x10 = r->hvac = r->stop = -1;
}

bool model_request(entity_t * e, const model_req_t * r)
{
    if(!e) return false;
    const model_backend_t * b = model_backend();
    if(!e->local && lv_subject_get_int(e->avail) == MODEL_UNAVAILABLE) {
        note(e, MODEL_NOTE_UNAVAILABLE);
        return false;
    }
    uint32_t tag = ++tags;
    if(!b->request(e, r, tag)) {
        note(e, MODEL_NOTE_OFFLINE);
        return false;
    }
    if(!b->optimistic || e->local) return true;
    pend_t * p = &pend[model_index(e)];
    if(!p->active) {
        p->on = lv_subject_get_int(e->on);
        p->level = lv_subject_get_int(e->level);
        p->ct = lv_subject_get_int(e->ct);
        p->sp = lv_subject_get_int(e->sp_x10);
        p->hvac = lv_subject_get_int(e->hvac);
        p->moving = lv_subject_get_int(e->moving);
    }
    p->active = true;
    p->ok = false;
    p->tag = tag;
    p->deadline = lv_tick_get() + CONFIRM_MS;
    p->req = *r;
    if(r->level >= 0) set_int(e->level, r->level);
    if(r->ct >= 0) set_int(e->ct, r->ct);
    if(r->sp_x10 >= 0) set_int(e->sp_x10, r->sp_x10);
    if(r->hvac >= 0) set_int(e->hvac, r->hvac);
    if(r->stop > 0) set_int(e->moving, 0);
    else if(e->kind == ENT_COVER && r->on >= 0 && !(e->flags & HA_F_POSITION)) set_int(e->moving, r->on ? 1 : -1);
    if(r->on >= 0) set_int(e->on, r->on);
    timer_need();
    return true;
}

void model_toggle(entity_t * e)
{
    model_req_t r;
    model_req_init(&r);
    if(e->kind == ENT_COVER && (e->flags & HA_F_STOP) && lv_subject_get_int(e->moving)) r.stop = 1;
    else r.on = !lv_subject_get_int(e->on);
    model_request(e, &r);
}

void model_set_level(entity_t * e, int32_t level)
{
    model_req_t r;
    model_req_init(&r);
    r.level = LV_CLAMP(0, level, 100);
    r.on = r.level > 0;
    model_request(e, &r);
}

void model_set_ct(entity_t * e, int32_t kelvin)
{
    model_req_t r;
    model_req_init(&r);
    r.ct = kelvin;
    r.on = 1;
    model_request(e, &r);
}

void model_set_setpoint(entity_t * e, int32_t sp_x10)
{
    model_req_t r;
    model_req_init(&r);
    r.sp_x10 = sp_x10;
    model_request(e, &r);
}

void model_set_hvac(entity_t * e, int32_t mode)
{
    model_req_t r;
    model_req_init(&r);
    r.hvac = mode;
    r.on = mode != HA_HVAC_OFF;
    model_request(e, &r);
}

void model_retry(void)
{
    if(model_backend()->retry) model_backend()->retry();
}

/* ---- backend inputs ---- */

static void state_to_subjects(entity_t * e, const ha_state_t * st)
{
    set_int(e->avail, st->avail == HA_AVAIL_UNAVAILABLE ? MODEL_UNAVAILABLE :
                      st->avail == HA_AVAIL_UNKNOWN ? MODEL_UNKNOWN : MODEL_OK);
    if(st->level != HA_UNSET) set_int(e->level, LV_CLAMP(0, st->level, 100));
    if(st->color) set_int(e->ct, -1);
    else if(st->ct != HA_UNSET) set_int(e->ct, st->ct);
    set_int(e->moving, st->moving);
    if(st->sp != HA_UNSET) set_int(e->sp_x10, st->sp);
    set_int(e->cur_x10, st->cur == HA_UNSET ? INT32_MIN : st->cur);
    set_int(e->hum, st->hum == HA_UNSET ? -1 : st->hum);
    set_int(e->hvac, st->hvac >= HA_HVAC_COUNT ? -1 : st->hvac);
    set_int(e->action, st->action);
    set_int(e->on, st->on);
}

void model_apply_state(const ha_state_t * st)
{
    entity_t * e = model_find(st->id);
    if(!e || e->local) return;
    pend_t * p = &pend[model_index(e)];
    if(!p->active) {
        state_to_subjects(e, st);
        return;
    }
    /* pending: the state becomes the confirmed copy; it shows once it confirms the request (or the call succeeded) */
    p->on = st->on;
    if(st->level != HA_UNSET) p->level = st->level;
    if(st->color) p->ct = -1;
    else if(st->ct != HA_UNSET) p->ct = st->ct;
    if(st->sp != HA_UNSET) p->sp = st->sp;
    p->hvac = st->hvac >= HA_HVAC_COUNT ? -1 : st->hvac;
    p->moving = st->moving;
    bool match = (p->req.on < 0 || p->req.on == st->on) &&
                 (p->req.level < 0 || e->kind == ENT_SWITCH || st->level == HA_UNSET || LV_ABS(st->level - p->req.level) <= 1) &&
                 (p->req.ct < 0 || st->ct == HA_UNSET || LV_ABS(st->ct - p->req.ct) <= 60) &&
                 (p->req.sp_x10 < 0 || st->sp == p->req.sp_x10) &&
                 (p->req.hvac < 0 || st->hvac == p->req.hvac) &&
                 (p->req.stop <= 0 || st->moving == 0);
    if(p->ok || match) {
        p->active = false;
        state_to_subjects(e, st);
    }
    else set_int(e->avail, st->avail == HA_AVAIL_UNAVAILABLE ? MODEL_UNAVAILABLE :
                           st->avail == HA_AVAIL_UNKNOWN ? MODEL_UNKNOWN : MODEL_OK);
}

void model_apply_result(uint32_t tag, bool ok)
{
    for(int i = 0; i < model_entity_count(); i++) {
        pend_t * p = &pend[i];
        if(!p->active || p->tag != tag) continue;
        entity_t * e = &model_entities[i];
        if(!ok) {
            pend_restore(e, p);
            note(e, MODEL_NOTE_FAILED);
        }
        else p->ok = true;   /* the next state confirms it */
        return;
    }
}

void model_set_link(model_link_t link, int32_t count)
{
    set_int(model_link_count, count);
    set_int(model_link, link);
}

void model_set_link_via(model_via_t via)
{
    set_int(model_link_via, via);
}

void model_set_wifi(model_wifi_t state, const char * name, int32_t rssi)
{
    lv_subject_set_string(model_wifi_name, name ? name : "");
    set_int(model_wifi_rssi, rssi);
    set_int(model_wifi, state);
}

void model_set_local_state(entity_t * e, int32_t on, int32_t level)
{
    if(level >= 0) set_int(e->level, level);
    if(on >= 0) set_int(e->on, on);
}

/* Rooms after a catalogue change: the default and shown rooms by id, the climate view. */
static void rooms_update(const char * shown_id)
{
    int d = model_area_find(default_id);
    default_room = d >= 0 ? d : areas_n ? 0 : MODEL_ROOM_PANEL;
    locals_place();
    int s = model_area_find(shown_id);
    int room = s >= 0 ? s : default_room;
    if(room != lv_subject_get_int(model_room)) clim_i = 0;
    set_int(model_room, room);
    if(room != default_room && !return_timer) return_timer = lv_timer_create(return_cb, RETURN_CHECK, NULL);
    climate_detach();
    clim = NULL;
    climate_attach();
    lv_subject_set_int(model_rev, (int32_t)revision);
}

static void catalog_begin(char * shown_id, size_t len)
{
    lv_strlcpy(shown_id, model_area_id(lv_subject_get_int(model_room)), len);
    revision++;   /* first: observers of the old slots ignore what follows */
    climate_detach();
    clim = NULL;
    for(int i = locals_n; i < MODEL_ENTITY_MAX; i++) {
        pend[i].active = false;
        note_until[i] = 0;
    }
}

void model_apply_catalog(const ha_catalog_t * cat)
{
    char shown[HA_ID_MAX];
    catalog_begin(shown, sizeof(shown));
    areas_n = LV_MIN(cat->areas_n, MODEL_AREAS_MAX);
    for(int i = 0; i < areas_n; i++) {
        lv_strlcpy(areas[i].id, cat->areas[i].id, sizeof(areas[i].id));
        lv_strlcpy(areas[i].name, cat->areas[i].name, sizeof(areas[i].name));
    }
    ents_n = LV_MIN(cat->ents_n, MODEL_ENTITY_MAX - locals_n);
    for(int i = 0; i < ents_n; i++) {
        const ha_entity_t * h = &cat->ents[i];
        int slot = locals_n + i;
        entity_t * e = &model_entities[slot];
        slot_reset(e);
        lv_strlcpy(ids[slot], h->id, HA_ID_MAX);
        lv_strlcpy(names[slot], h->name, HA_NAME_MAX);
        e->id = ids[slot];
        e->name = names[slot];
        e->kind = (entity_kind_t)h->kind;
        e->flags = h->flags;
        e->confirm_on = (h->flags & HA_F_CONFIRM) != 0;
        e->ct_min = h->ct_min;
        e->ct_max = h->ct_max;
        e->step = h->step;
        e->sp_min = h->sp_min;
        e->sp_max = h->sp_max;
        e->sp_step = h->sp_step;
        e->hvac_modes = h->hvac_modes;
        e->area = (int8_t)h->area;
        set_int(e->note, MODEL_NOTE_NONE);
        state_to_subjects(e, &h->st);
    }
    rooms_update(shown);
}

/* The demo house (fake_backend.c, and a device build without Home Assistant). */
static const entity_t demo[] = {
    { .id = "light.ceiling", .name = "Ceiling", .kind = ENT_LIGHT, .flags = HA_F_LEVEL },
    { .id = "light.floor_lamp", .name = "Floor lamp", .kind = ENT_LIGHT, .flags = HA_F_LEVEL },
    { .id = "light.reading", .name = "Reading", .kind = ENT_LIGHT, .flags = HA_F_LEVEL },
    { .id = "light.kitchen", .name = "Kitchen", .kind = ENT_LIGHT, .flags = HA_F_LEVEL },
    { .id = "light.hallway", .name = "Hallway", .kind = ENT_LIGHT, .flags = HA_F_LEVEL },
    { .id = "light.desk_lamp", .name = "Desk lamp", .kind = ENT_LIGHT, .flags = HA_F_LEVEL },
    { .id = "switch.coffee", .name = "Coffee", .kind = ENT_SWITCH, .on_text = "Brewing" },
    { .id = "fan.fan", .name = "Fan", .kind = ENT_FAN, .flags = HA_F_SPEED },
    { .id = "fan.purifier", .name = "Purifier", .kind = ENT_FAN, .flags = HA_F_SPEED },
    { .id = "cover.blinds", .name = "Blinds", .kind = ENT_COVER, .flags = HA_F_POSITION },
    { .id = "climate.thermostat", .name = "Thermostat", .kind = ENT_CLIMATE, .sp_min = 160, .sp_max = 300, .sp_step = 1,
      .hvac_modes = 1u << HA_HVAC_HEAT | 1u << HA_HVAC_COOL | 1u << HA_HVAC_HEAT_COOL },
};

void model_load_demo(void)
{
    char shown[HA_ID_MAX];
    catalog_begin(shown, sizeof(shown));
    areas_n = 1;
    lv_strlcpy(areas[0].id, "living_room", sizeof(areas[0].id));
    lv_strlcpy(areas[0].name, "Living room", sizeof(areas[0].name));
    ents_n = (int)(sizeof(demo) / sizeof(demo[0]));
    for(int i = 0; i < ents_n; i++) {
        entity_t * e = &model_entities[locals_n + i];
        slot_from(e, &demo[i]);
        e->area = 0;
    }
    rooms_update(shown);
}

void model_init(void)
{
    ids = lv_malloc_zeroed(sizeof(*ids) * MODEL_ENTITY_MAX);
    names = lv_malloc_zeroed(sizeof(*names) * MODEL_ENTITY_MAX);
    pend = lv_malloc_zeroed(sizeof(*pend) * MODEL_ENTITY_MAX);
    LV_ASSERT_MALLOC(ids);
    LV_ASSERT_MALLOC(names);
    LV_ASSERT_MALLOC(pend);
    for(int i = 0; i < MODEL_ENTITY_MAX; i++) {
        entity_t * e = &model_entities[i];
        e->on = int_subject();
        e->level = int_subject();
        e->ct = int_subject();
        e->avail = int_subject();
        e->note = int_subject();
        e->moving = int_subject();
        e->sp_x10 = int_subject();
        e->cur_x10 = int_subject();
        e->hum = int_subject();
        e->hvac = int_subject();
        e->action = int_subject();
    }
    locals_n = 0;
#ifdef MODEL_EXTRA_ENTITIES
    for(int i = 0; i < MODEL_EXTRA_ENTITY_COUNT && locals_n < MODEL_LOCAL_MAX; i++) slot_from(&model_entities[locals_n++], &extra[i]);
#endif
    for(int i = 0; i < locals_added && locals_n < MODEL_LOCAL_MAX; i++) slot_from(&model_entities[locals_n++], local_tmpl[i]);
    for(int i = 0; i < locals_n; i++) {
        model_entities[i].local = true;
        model_entities[i].area = MODEL_ROOM_PANEL;
    }
    model_temp_x10 = int_subject();
    model_setpoint_x10 = int_subject();
    model_humidity = int_subject();
    model_hvac = int_subject();
    model_hvac_action = int_subject();
    model_climate = int_subject();
    model_climate_avail = int_subject();
    model_wifi_rssi = int_subject();
    model_wifi = int_subject();
    model_wifi_name = lv_subject_create(LV_SUBJECT_TYPE_STRING);
    lv_subject_set_string_buffer_static(model_wifi_name, wifi_name, wifi_name_prev, sizeof(wifi_name));
    model_power_w = int_subject();
    model_clock_min = int_subject();
    model_local_ctrl = int_subject();
    model_brightness = int_subject();
    model_room = int_subject();
    model_rev = int_subject();
    model_link = int_subject();
    model_link_count = int_subject();
    model_link_via = int_subject();
    lv_subject_set_int(model_room, MODEL_ROOM_PANEL);
    lv_subject_set_int(model_climate, -1);
    lv_subject_set_int(model_hvac, -1);
    lv_subject_set_int(model_power_w, -1);   /* no figure unless the backend has one */
    model_backend()->init();
}
