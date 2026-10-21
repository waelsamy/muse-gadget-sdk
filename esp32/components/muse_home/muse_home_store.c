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
 * The entity store behind the pages, the model's default backend on the
 * device (the simulator's is fake_backend.c): requests and reports queue from
 * any task and a 20 ms LVGL timer applies them, so every lv_subject_t is only
 * touched on the LVGL task. Home Assistant's task hands its catalogues, states
 * and call results over through one ordered queue in PSRAM (HA_SPEC 6.3); the
 * panel's relays are the model's locals.
 */
#include "muse_home.h"
#include "muse_home_priv.h"

#include <assert.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#include "model.h"

static const char *TAG = "muse_home";

#define QUEUE_LEN 16
#define HA_QUEUE_LEN 64
#define DRAIN_MS 20
#define MAX_BACKENDS 4
#define MAX_LISTENERS 4
#define SETPOINT_MIN 50     /* 5..40 C: Home Assistant clamps to the entity's own range */
#define SETPOINT_MAX 400
#define CT_MIN 1000
#define CT_MAX 10000

typedef struct {
    muse_home_req_t req;
} msg_t;

typedef enum { HA_ITEM_STATE, HA_ITEM_CATALOG, HA_ITEM_RESULT } ha_item_kind_t;

typedef struct {
    uint8_t kind;           /* ha_item_kind_t */
    bool ok;
    uint32_t tag;
    ha_catalog_t *cat;
    ha_state_t st;
} ha_item_t;

static QueueHandle_t s_requests, s_reports, s_ha;
static SemaphoreHandle_t s_state_lock;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static struct {
    const char *prefix;
    muse_home_backend_t fn;
} s_backends[MAX_BACKENDS];
static struct {
    muse_home_listener_t fn;
    void *arg;
} s_listeners[MAX_LISTENERS];
static muse_home_entity_t *s_state;   /* confirmed, per model slot, for muse_home_get() */
static int s_count;
static bool s_live;                   /* subjects exist */
static bool s_demo;                   /* the demo house: requests are taken at once */
static muse_home_src_t s_src = MUSE_HOME_SRC_UI;   /* of the request model_request() passes on */
static struct {
    bool dirty;
    int link, count, via;
} s_link;
static struct {
    bool dirty;
    char id[MUSE_HOME_ID_MAX];
} s_room;
static int s_room_cards = -1;

static void state_lock(void)
{
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
}

static void state_unlock(void)
{
    xSemaphoreGive(s_state_lock);
}

/* Slot of a confirmed entity by id; with the state lock held. */
static int find_locked(const char *id)
{
    for (int i = 0; id && i < s_count; i++) {
        if (strcmp(s_state[i].id, id) == 0) {
            return i;
        }
    }
    return -1;
}

static bool known(const char *id)
{
    state_lock();
    bool found = find_locked(id) >= 0;
    state_unlock();
    return found;
}

void muse_home_req_init(muse_home_req_t *req, const char *id)
{
    *req = (muse_home_req_t){
        .on = MUSE_HOME_UNCHANGED,
        .level = MUSE_HOME_UNCHANGED,
        .ct = MUSE_HOME_UNCHANGED,
        .setpoint_x10 = MUSE_HOME_UNCHANGED,
        .hvac = MUSE_HOME_UNCHANGED,
        .stop = MUSE_HOME_UNCHANGED,
        .src = MUSE_HOME_SRC_DEVICE,
    };
    strlcpy(req->id, id ? id : "", sizeof(req->id));
}

static bool in_range(int v, int lo, int hi)
{
    return v == MUSE_HOME_UNCHANGED || (v >= lo && v <= hi);
}

static esp_err_t enqueue(QueueHandle_t q, const muse_home_req_t *req)
{
    if (!q) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!req || !known(req->id)) {
        return ESP_ERR_NOT_FOUND;
    }
    if (!in_range(req->on, 0, 1) || !in_range(req->level, 0, 100) || !in_range(req->ct, CT_MIN, CT_MAX)
        || !in_range(req->setpoint_x10, SETPOINT_MIN, SETPOINT_MAX) || !in_range(req->hvac, 0, HA_HVAC_COUNT - 1)
        || !in_range(req->stop, 0, 1)) {
        return ESP_ERR_INVALID_ARG;
    }
    msg_t m = { .req = *req };
    m.req.tag = 0;
    return xQueueSend(q, &m, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t muse_home_request_ex(const muse_home_req_t *req)
{
    return enqueue(s_requests, req);
}

esp_err_t muse_home_request(const char *id, int on, int level, int setpoint_x10, muse_home_src_t src)
{
    if (!id) {
        return s_requests ? ESP_ERR_NOT_FOUND : ESP_ERR_INVALID_STATE;
    }
    muse_home_req_t req;
    muse_home_req_init(&req, id);
    req.on = on;
    req.level = level;
    req.setpoint_x10 = setpoint_x10;
    req.src = src;
    return muse_home_request_ex(&req);
}

esp_err_t muse_home_report(const char *id, int on, int level, int setpoint_x10)
{
    if (!id) {
        return s_reports ? ESP_ERR_NOT_FOUND : ESP_ERR_INVALID_STATE;
    }
    muse_home_req_t req;
    muse_home_req_init(&req, id);
    req.on = on;
    req.level = level;
    req.setpoint_x10 = setpoint_x10;
    return enqueue(s_reports, &req);
}

/* ---- confirmed states ---- */

static void from_subjects(const entity_t *e, muse_home_entity_t *out)
{
    *out = (muse_home_entity_t){
        .kind = (muse_home_kind_t)e->kind,
        .avail = (muse_home_avail_t)lv_subject_get_int(e->avail),
        .on = lv_subject_get_int(e->on) != 0,
        .level = lv_subject_get_int(e->level),
        .ct = lv_subject_get_int(e->ct),
        .setpoint_x10 = lv_subject_get_int(e->sp_x10),
        .cur_x10 = lv_subject_get_int(e->cur_x10),
        .hvac = lv_subject_get_int(e->hvac),
    };
    strlcpy(out->id, e->id, sizeof(out->id));
    strlcpy(out->name, e->name ? e->name : "", sizeof(out->name));
}

/* A state from Home Assistant onto the confirmed copy: what it leaves out stays. */
static void from_ha(muse_home_entity_t *x, const ha_state_t *st)
{
    x->avail = (muse_home_avail_t)st->avail;
    x->on = st->on != 0;
    if (st->level != HA_UNSET) {
        x->level = st->level;
    }
    if (st->ct != HA_UNSET) {
        x->ct = st->ct;
    }
    if (st->sp != HA_UNSET) {
        x->setpoint_x10 = st->sp;
    }
    x->cur_x10 = st->cur == HA_UNSET ? INT32_MIN : st->cur;
    x->hvac = st->hvac >= HA_HVAC_COUNT ? -1 : st->hvac;
}

static bool same(const muse_home_entity_t *a, const muse_home_entity_t *b)
{
    return a->avail == b->avail && a->on == b->on && a->level == b->level && a->ct == b->ct
           && a->setpoint_x10 == b->setpoint_x10 && a->cur_x10 == b->cur_x10 && a->hvac == b->hvac;
}

/* Slot i's confirmed state is now `now`: the copy other tasks read, and the listeners. */
static void publish(int i, const muse_home_entity_t *now)
{
    state_lock();
    bool changed = i >= 0 && i < s_count && !same(now, &s_state[i]);
    if (changed) {
        s_state[i] = *now;
    }
    state_unlock();
    if (!changed) {
        return;
    }
    for (int k = 0; k < MAX_LISTENERS; k++) {
        portENTER_CRITICAL(&s_lock);
        muse_home_listener_t fn = s_listeners[k].fn;
        void *arg = s_listeners[k].arg;
        portEXIT_CRITICAL(&s_lock);
        if (fn) {
            fn(now, arg);
        }
    }
}

static void publish_subjects(const entity_t *e)
{
    muse_home_entity_t now;
    from_subjects(e, &now);
    publish(model_index(e), &now);
}

/* Every slot again after the catalogue changed (no listener calls: no state changed). */
static void republish_all(const ha_catalog_t *cat)
{
    int n = model_entity_count();
    int k = 0;
    state_lock();
    for (int i = 0; i < n; i++) {
        const entity_t *e = &model_entities[i];
        from_subjects(e, &s_state[i]);
        if (!e->local && cat && k < cat->ents_n) {
            from_ha(&s_state[i], &cat->ents[k++].st);   /* confirmed, never an optimistic request */
        }
    }
    s_count = n;
    state_unlock();
}

static void room_changed(void)
{
    int cards = model_room_cards(model_default_room(), NULL, 0);
    portENTER_CRITICAL(&s_lock);
    s_room_cards = cards;
    portEXIT_CRITICAL(&s_lock);
}

int muse_home_store_room_cards(void)
{
    portENTER_CRITICAL(&s_lock);
    int cards = s_room_cards;
    portEXIT_CRITICAL(&s_lock);
    return cards;
}

/* ---- applying, on the LVGL task ---- */

static void apply_catalog(ha_catalog_t *cat)
{
    s_demo = false;
    model_apply_catalog(cat);
    republish_all(cat);
    room_changed();
    int room = model_default_room();
    ESP_LOGI(TAG, "room %s, %d cards", model_area_name(room), model_room_cards(room, NULL, 0));
    heap_caps_free(cat);
}

static void apply_ha_state(const ha_state_t *st)
{
    entity_t *e = model_find(st->id);
    if (!e || e->local) {
        return;
    }
    model_apply_state(st);
    int i = model_index(e);
    muse_home_entity_t now;
    state_lock();
    bool ok = i < s_count;
    if (ok) {
        now = s_state[i];
    }
    state_unlock();
    if (ok) {
        from_ha(&now, st);
        publish(i, &now);
    }
}

/* A backend's report (the relays), or the demo house taking a request. */
static void apply_report(const muse_home_req_t *r)
{
    entity_t *e = model_find(r->id);
    if (!e) {
        return;
    }
    if (e->local) {
        model_set_local_state(e, r->on, r->level);
        publish_subjects(e);
        return;
    }
    muse_home_entity_t now;
    from_subjects(e, &now);
    int i = model_index(e);
    state_lock();
    if (i < s_count) {
        now = s_state[i];   /* the confirmed one: the subjects may show the request */
    }
    state_unlock();
    int hvac = r->hvac != MUSE_HOME_UNCHANGED ? r->hvac : now.hvac;
    if (e->kind == ENT_CLIMATE && r->on != MUSE_HOME_UNCHANGED && r->hvac == MUSE_HOME_UNCHANGED) {
        hvac = !r->on ? HA_HVAC_OFF : hvac > HA_HVAC_OFF ? hvac : HA_HVAC_HEAT_COOL;
    }
    ha_state_t st = {
        .avail = HA_AVAIL_OK,
        .on = (uint8_t)(r->on != MUSE_HOME_UNCHANGED ? r->on : now.on),
        .level = (int16_t)(r->level != MUSE_HOME_UNCHANGED ? r->level : now.level),
        .ct = (int16_t)(r->ct != MUSE_HOME_UNCHANGED ? r->ct : now.ct),
        .sp = (int16_t)(r->setpoint_x10 != MUSE_HOME_UNCHANGED ? r->setpoint_x10 : now.setpoint_x10),
        .lo = HA_UNSET,
        .hi = HA_UNSET,
        .cur = (int16_t)(now.cur_x10 == INT32_MIN ? HA_UNSET : now.cur_x10),
        .hum = HA_UNSET,
        .hvac = (uint8_t)(hvac < 0 ? HA_HVAC_COUNT : hvac),
    };
    strlcpy(st.id, e->id, sizeof(st.id));
    apply_ha_state(&st);
}

static muse_home_backend_t backend_for(const char *id)
{
    muse_home_backend_t fn = NULL;
    size_t best = 0;
    portENTER_CRITICAL(&s_lock);
    for (int k = 0; k < MAX_BACKENDS; k++) {
        size_t n = s_backends[k].prefix ? strlen(s_backends[k].prefix) : 0;
        if (s_backends[k].fn && (!fn || n >= best) && strncmp(id, s_backends[k].prefix, n) == 0) {
            fn = s_backends[k].fn;
            best = n;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    return fn;
}

/* A request for a local (a relay): its backend, or taken at once without one. */
static bool local_request(entity_t *e, const muse_home_req_t *req)
{
    muse_home_backend_t fn = backend_for(e->id);
    if (fn) {
        return fn(req) == ESP_OK;
    }
    model_set_local_state(e, req->on, req->level);
    publish_subjects(e);
    return true;
}

/* model_request()'s backend op: the model has checked availability, and
 * shows the request at once when this returns true. */
static bool store_request(entity_t *e, const model_req_t *r, uint32_t tag)
{
    muse_home_req_t req;
    muse_home_req_init(&req, e->id);
    req.on = r->on;
    req.level = r->level;
    req.ct = r->ct;
    req.setpoint_x10 = r->sp_x10;
    req.hvac = r->hvac;
    req.stop = r->stop;
    req.src = s_src;
    req.tag = tag;
    if (e->local) {
        return local_request(e, &req);
    }
    if (s_demo) {   /* confirmed by the next drain, once the model waits for it */
        msg_t m = { .req = req };
        return xQueueSend(s_reports, &m, 0) == pdTRUE;
    }
    muse_home_backend_t fn = backend_for(e->id);
    esp_err_t err = fn ? fn(&req) : ESP_ERR_NOT_FOUND;
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "%s: request not carried out (%d)", e->id, err);
    }
    return err == ESP_OK;
}

/* A request from another task (muse_home_request_ex). */
static void external_request(const muse_home_req_t *req)
{
    entity_t *e = model_find(req->id);
    if (!e) {
        return;
    }
    if (e->local) {
        if (!local_request(e, req)) {
            ESP_LOGD(TAG, "%s: request not carried out", req->id);
        }
        return;
    }
    model_req_t r = {
        .on = req->on,
        .level = req->level,
        .ct = req->ct,
        .sp_x10 = req->setpoint_x10,
        .hvac = req->hvac,
        .stop = req->stop,
    };
    s_src = req->src;
    bool ok = model_request(e, &r);
    s_src = MUSE_HOME_SRC_UI;
    if (!ok) {
        ESP_LOGW(TAG, "%s: request refused (offline or unavailable)", req->id);
    }
}

static void apply_room(const char *id_or_name)
{
    int a = model_area_find(id_or_name);
    if (a >= 0) {
        model_set_default_room(a);   /* persists its id through the backend */
    } else {
        model_set_default_room_id(id_or_name);   /* no catalogue yet: the id as given */
#if CONFIG_MUSE_HOME_HA
        ha_port_set_room(id_or_name);
#endif
    }
    room_changed();
}

static void drain(lv_timer_t *t)
{
    (void)t;
    char room_id[MUSE_HOME_ID_MAX];
    portENTER_CRITICAL(&s_lock);
    bool link = s_link.dirty, room = s_room.dirty;
    int link_state = s_link.link, link_count = s_link.count, link_via = s_link.via;
    memcpy(room_id, s_room.id, sizeof(room_id));
    s_link.dirty = s_room.dirty = false;
    portEXIT_CRITICAL(&s_lock);
    if (link) {
        model_set_link_via((model_via_t)link_via);   /* first: the Settings row reads it when the link changes */
        model_set_link((model_link_t)link_state, link_count);
    }
    if (room) {
        apply_room(room_id);
    }
    ha_item_t item;
    while (xQueueReceive(s_ha, &item, 0) == pdTRUE) {
        switch (item.kind) {
        case HA_ITEM_CATALOG:
            apply_catalog(item.cat);
            break;
        case HA_ITEM_STATE:
            apply_ha_state(&item.st);
            break;
        case HA_ITEM_RESULT:
            model_apply_result(item.tag, item.ok);
            break;
        }
    }
    msg_t m;
    while (xQueueReceive(s_reports, &m, 0) == pdTRUE) {
        apply_report(&m.req);
    }
    while (xQueueReceive(s_requests, &m, 0) == pdTRUE) {
        external_request(&m.req);
    }
}

/* ---- Home Assistant's hand-off ---- */

void muse_home_store_link(int link, int count, int via)
{
    portENTER_CRITICAL(&s_lock);
    s_link.link = link;
    s_link.count = count;
    s_link.via = via;
    s_link.dirty = true;
    portEXIT_CRITICAL(&s_lock);
}

void muse_home_store_catalog(ha_catalog_t *cat)
{
    ha_item_t item = { .kind = HA_ITEM_CATALOG, .cat = cat };
    if (!s_ha || xQueueSend(s_ha, &item, portMAX_DELAY) != pdTRUE) {
        heap_caps_free(cat);
    }
}

bool muse_home_store_state(const ha_state_t *st, TickType_t wait)
{
    ha_item_t item = { .kind = HA_ITEM_STATE, .st = *st };
    return s_ha && xQueueSend(s_ha, &item, wait) == pdTRUE;
}

void muse_home_store_result(uint32_t tag, bool ok)
{
    ha_item_t item = { .kind = HA_ITEM_RESULT, .tag = tag, .ok = ok };
    if (!s_ha || xQueueSend(s_ha, &item, pdMS_TO_TICKS(50)) != pdTRUE) {
        ESP_LOGW(TAG, "call result dropped: the card goes back on its own");
    }
}

void muse_home_store_room(const char *id_or_name)
{
    portENTER_CRITICAL(&s_lock);
    strlcpy(s_room.id, id_or_name ? id_or_name : "", sizeof(s_room.id));
    s_room.dirty = true;
    portEXIT_CRITICAL(&s_lock);
}

void muse_home_store_init(void)
{
    s_requests = xQueueCreateWithCaps(QUEUE_LEN, sizeof(msg_t), MALLOC_CAP_SPIRAM);
    s_reports = xQueueCreateWithCaps(QUEUE_LEN, sizeof(msg_t), MALLOC_CAP_SPIRAM);
    s_ha = xQueueCreateWithCaps(HA_QUEUE_LEN, sizeof(ha_item_t), MALLOC_CAP_SPIRAM);
    s_state_lock = xSemaphoreCreateMutex();
    s_state = heap_caps_calloc(MODEL_ENTITY_MAX, sizeof(*s_state), MALLOC_CAP_SPIRAM);
    assert(s_requests && s_reports && s_ha && s_state_lock && s_state);
}

/* ---- the model's backend ---- */

#if CONFIG_MUSE_HOME_DEMO
/* The simulator's demo house, as its fake_backend.c starts it. */
static void load_demo(void)
{
    static const int32_t on[] = { 1, 0, 1, 0, 1, 0, 0, 1, 0, 1 };
    static const int32_t level[] = { 80, 40, 55, 70, 30, 60, 100, 60, 40, 35 };
    model_load_demo();
    int j = 0;
    for (int i = 0; i < model_entity_count(); i++) {
        entity_t *e = &model_entities[i];
        if (e->local) {
            continue;
        }
        if (e->kind == ENT_CLIMATE) {
            lv_subject_set_int(e->on, 1);
            lv_subject_set_int(e->hvac, HA_HVAC_HEAT);
            lv_subject_set_int(e->cur_x10, 203);
            lv_subject_set_int(e->sp_x10, 215);
            lv_subject_set_int(e->hum, 44);
        } else if (j < (int)(sizeof(on) / sizeof(on[0]))) {
            lv_subject_set_int(e->on, on[j]);
            lv_subject_set_int(e->level, level[j]);
            j++;
        }
    }
    s_demo = true;
}
#endif

/* model_init(): the panel's starting state. With Home Assistant set up, the
 * cached catalogue (names and rooms, states unknown) until it syncs; the demo
 * house only without it, and only with CONFIG_MUSE_HOME_DEMO. */
static void store_init(void)
{
    lv_subject_set_int(model_wifi_rssi, 0);   /* not connected until Muse says so */
    lv_subject_set_int(model_power_w, -1);    /* no power figure */
    lv_subject_set_int(model_clock_min, -1);   /* no time until the clock is set (muse_home_set_clock) */
    lv_subject_set_int(model_local_ctrl, 1);
    lv_subject_set_int(model_brightness, 70);
    republish_all(NULL);   /* the locals */
#if CONFIG_MUSE_HOME_HA
    model_set_default_room_id(ha_port_room());
    if (ha_port_configured()) {
        ha_catalog_t *cat = ha_port_cached_catalog();
        if (cat) {
            ESP_LOGI(TAG, "cached catalogue: %d areas, %d entities", cat->areas_n, cat->ents_n);
            apply_catalog(cat);
        }
    } else
#endif
    {
#if CONFIG_MUSE_HOME_DEMO
        load_demo();
        republish_all(NULL);
#endif
    }
    room_changed();
    portENTER_CRITICAL(&s_lock);
    s_live = true;
    portEXIT_CRITICAL(&s_lock);
    lv_timer_create(drain, DRAIN_MS, NULL);
}

#if CONFIG_MUSE_HOME_HA
static void store_set_default_room(const char *area_id)
{
    ha_port_set_room(area_id);
    room_changed();   /* the model has moved it (and the relays) already */
}

static void store_retry(void)
{
    ha_port_retry();
}
#endif

const model_backend_t model_backend_default = {
    .name = "home",
    .optimistic = true,
    .init = store_init,
    .request = store_request,
#if CONFIG_MUSE_HOME_HA
    .set_default_room = store_set_default_room,
    .retry = store_retry,
#endif
};

/* ---- reading, from any task ---- */

static bool live(void)
{
    portENTER_CRITICAL(&s_lock);
    bool l = s_live;
    portEXIT_CRITICAL(&s_lock);
    return l;
}

bool muse_home_get(const char *id, muse_home_entity_t *out)
{
    if (!out || !s_state_lock) {
        return false;
    }
    state_lock();
    int i = find_locked(id);
    if (i >= 0) {
        *out = s_state[i];
    }
    state_unlock();
    return i >= 0 && live();
}

int muse_home_count(void)
{
    if (!s_state_lock) {
        return 0;
    }
    state_lock();
    int n = s_count;
    state_unlock();
    return n;
}

bool muse_home_get_index(int index, muse_home_entity_t *out)
{
    if (!out || !s_state_lock) {
        return false;
    }
    state_lock();
    bool ok = index >= 0 && index < s_count;
    if (ok) {
        *out = s_state[index];
    }
    state_unlock();
    return ok && live();
}

esp_err_t muse_home_add_backend(const char *prefix, muse_home_backend_t fn)
{
    esp_err_t err = ESP_ERR_NO_MEM;
    portENTER_CRITICAL(&s_lock);
    for (int k = 0; k < MAX_BACKENDS; k++) {
        if (!s_backends[k].fn) {
            s_backends[k].prefix = prefix;
            s_backends[k].fn = fn;
            err = ESP_OK;
            break;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    return err;
}

esp_err_t muse_home_add_listener(muse_home_listener_t fn, void *arg)
{
    esp_err_t err = ESP_ERR_NO_MEM;
    portENTER_CRITICAL(&s_lock);
    for (int k = 0; k < MAX_LISTENERS; k++) {
        if (!s_listeners[k].fn) {
            s_listeners[k].fn = fn;
            s_listeners[k].arg = arg;
            err = ESP_OK;
            break;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    return err;
}
