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
 * The entity store behind the pages, in place of the simulator's
 * fake_backend.c: requests and reports queue from any task and a 20 ms LVGL
 * timer applies them, so every lv_subject_t is only touched on the LVGL task.
 */
#include "muse_home.h"
#include "muse_home_priv.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "model.h"

static const char *TAG = "muse_home";

#define QUEUE_LEN 16
#define DRAIN_MS 20
#define MAX_BACKENDS 4
#define MAX_LISTENERS 4
#define CLIMATE MODEL_ENTITY_COUNT  /* the thermostat, after the entities */
#define ENTITIES (MODEL_ENTITY_COUNT + 1)
#define SETPOINT_MIN 160
#define SETPOINT_MAX 300

typedef struct {
    char id[MUSE_HOME_ID_MAX];
    int16_t on, level, setpoint;
    uint8_t src;
} msg_t;

static QueueHandle_t s_requests, s_reports;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static struct {
    const char *prefix;
    muse_home_backend_t fn;
} s_backends[MAX_BACKENDS];
static struct {
    muse_home_listener_t fn;
    void *arg;
} s_listeners[MAX_LISTENERS];
static muse_home_entity_t s_state[ENTITIES];   /* confirmed, for muse_home_get() */
static bool s_live;                            /* subjects exist */

static const char *const CLIMATE_ID = "climate.thermostat";

static const muse_home_kind_t KINDS[] = {
    [ENT_LIGHT] = MUSE_HOME_LIGHT,
    [ENT_SWITCH] = MUSE_HOME_SWITCH,
    [ENT_FAN] = MUSE_HOME_FAN,
    [ENT_COVER] = MUSE_HOME_COVER,
};

static int find(const char *id)
{
    if (!id) {
        return -1;
    }
    for (int i = 0; i < MODEL_ENTITY_COUNT; i++) {
        if (strcmp(model_entities[i].id, id) == 0) {
            return i;
        }
    }
    return strcmp(id, CLIMATE_ID) == 0 ? CLIMATE : -1;
}

static esp_err_t enqueue(QueueHandle_t q, const char *id, int on, int level, int setpoint, muse_home_src_t src)
{
    if (!q) {
        return ESP_ERR_INVALID_STATE;
    }
    if (find(id) < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    if (on < MUSE_HOME_UNCHANGED || on > 1 || level < MUSE_HOME_UNCHANGED || level > 100
        || (setpoint != MUSE_HOME_UNCHANGED && (setpoint < SETPOINT_MIN || setpoint > SETPOINT_MAX))) {
        return ESP_ERR_INVALID_ARG;
    }
    msg_t m = { .on = (int16_t)on, .level = (int16_t)level, .setpoint = (int16_t)setpoint, .src = (uint8_t)src };
    strlcpy(m.id, id, sizeof(m.id));
    return xQueueSend(q, &m, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t muse_home_request(const char *id, int on, int level, int setpoint_x10, muse_home_src_t src)
{
    return enqueue(s_requests, id, on, level, setpoint_x10, src);
}

esp_err_t muse_home_report(const char *id, int on, int level, int setpoint_x10)
{
    return enqueue(s_reports, id, on, level, setpoint_x10, MUSE_HOME_SRC_DEVICE);
}

static void read_state(int i, muse_home_entity_t *out)
{
    if (i == CLIMATE) {
        *out = (muse_home_entity_t){
            .id = CLIMATE_ID,
            .name = "Thermostat",
            .kind = MUSE_HOME_CLIMATE,
            .setpoint_x10 = lv_subject_get_int(model_setpoint_x10),
        };
        return;
    }
    const entity_t *e = &model_entities[i];
    *out = (muse_home_entity_t){
        .id = e->id,
        .name = e->name,
        .kind = KINDS[e->kind],
        .on = lv_subject_get_int(e->on) != 0,
        .level = lv_subject_get_int(e->level),
    };
}

static bool same(const muse_home_entity_t *a, const muse_home_entity_t *b)
{
    return a->on == b->on && a->level == b->level && a->setpoint_x10 == b->setpoint_x10;
}

/* After a change on the LVGL task: the copy other tasks read, and the listeners. */
static void publish(int i)
{
    muse_home_entity_t now;
    read_state(i, &now);
    portENTER_CRITICAL(&s_lock);
    bool changed = !same(&now, &s_state[i]);
    s_state[i] = now;
    portEXIT_CRITICAL(&s_lock);
    if (!changed) {
        return;
    }
    for (int k = 0; k < MAX_LISTENERS; k++) {
        portENTER_CRITICAL(&s_lock);
        muse_home_listener_t fn = s_listeners[k].fn;
        void *arg = s_listeners[k].arg;
        portEXIT_CRITICAL(&s_lock);
        if (fn) {
            fn(&now, arg);
        }
    }
}

static void apply(int i, int on, int level, int setpoint)
{
    if (i == CLIMATE) {
        if (setpoint != MUSE_HOME_UNCHANGED && setpoint != lv_subject_get_int(model_setpoint_x10)) {
            lv_subject_set_int(model_setpoint_x10, setpoint);
        }
    } else {
        entity_t *e = &model_entities[i];
        if (level != MUSE_HOME_UNCHANGED && level != lv_subject_get_int(e->level)) {
            lv_subject_set_int(e->level, level);
        }
        if (on != MUSE_HOME_UNCHANGED && on != lv_subject_get_int(e->on)) {
            lv_subject_set_int(e->on, on);
        }
    }
    publish(i);
}

static muse_home_backend_t backend_for(const char *id)
{
    muse_home_backend_t fn = NULL;
    size_t best = 0;
    portENTER_CRITICAL(&s_lock);
    for (int k = 0; k < MAX_BACKENDS; k++) {
        size_t n = s_backends[k].prefix ? strlen(s_backends[k].prefix) : 0;
        if (s_backends[k].fn && n >= best && strncmp(id, s_backends[k].prefix, n) == 0) {
            fn = s_backends[k].fn;
            best = n;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    return fn;
}

static void drain(lv_timer_t *t)
{
    (void)t;
    msg_t m;
    while (xQueueReceive(s_reports, &m, 0) == pdTRUE) {
        apply(find(m.id), m.on, m.level, m.setpoint);
    }
    while (xQueueReceive(s_requests, &m, 0) == pdTRUE) {
        muse_home_backend_t fn = backend_for(m.id);
        if (!fn) {
            apply(find(m.id), m.on, m.level, m.setpoint);
        } else if (fn(m.id, m.on, m.level, m.setpoint, (muse_home_src_t)m.src) != ESP_OK) {
            ESP_LOGD(TAG, "%s: request not carried out", m.id);
        }
    }
    publish(CLIMATE);   /* the Climate page sets its setpoint itself */
}

void muse_home_store_init(void)
{
    s_requests = xQueueCreate(QUEUE_LEN, sizeof(msg_t));
    s_reports = xQueueCreate(QUEUE_LEN, sizeof(msg_t));
}

/* model_init(): the panel's starting state, the simulator's demo home. */
void model_backend_init(void)
{
    static const int32_t on[] = { 1, 0, 1, 0, 1, 0, 0, 1, 0, 1 };
    static const int32_t level[] = { 80, 40, 55, 70, 30, 60, 100, 60, 40, 35 };
    for (int i = 0; i < MODEL_ENTITY_COUNT; i++) {
        bool demo = i < (int)(sizeof(on) / sizeof(on[0]));
        lv_subject_set_int(model_entities[i].on, demo ? on[i] : 0);
        lv_subject_set_int(model_entities[i].level, demo ? level[i] : 100);
    }
    lv_subject_set_int(model_temp_x10, 203);
    lv_subject_set_int(model_setpoint_x10, 215);
    lv_subject_set_int(model_humidity, 44);
    lv_subject_set_int(model_wifi_rssi, 0);   /* not connected until Muse says so */
    lv_subject_set_int(model_power_w, 0);
    lv_subject_set_int(model_clock_min, 12 * 60);
    lv_subject_set_int(model_local_ctrl, 1);
    lv_subject_set_int(model_brightness, 70);
    for (int i = 0; i < ENTITIES; i++) {
        read_state(i, &s_state[i]);
    }
    portENTER_CRITICAL(&s_lock);
    s_live = true;
    portEXIT_CRITICAL(&s_lock);
    lv_timer_create(drain, DRAIN_MS, NULL);
}

/* The pages' own changes go through the store like anyone else's. */
void model_backend_request(entity_t *e, int32_t on, int32_t level)
{
    if (muse_home_request(e->id, on, level, MUSE_HOME_UNCHANGED, MUSE_HOME_SRC_UI) != ESP_OK) {
        ESP_LOGW(TAG, "%s: request dropped", e->id);
    }
}

bool muse_home_get(const char *id, muse_home_entity_t *out)
{
    return muse_home_get_index(find(id), out);
}

int muse_home_count(void)
{
    return ENTITIES;
}

bool muse_home_get_index(int index, muse_home_entity_t *out)
{
    if (index < 0 || index >= ENTITIES || !out) {
        return false;
    }
    portENTER_CRITICAL(&s_lock);
    bool live = s_live;
    *out = s_state[index];
    portEXIT_CRITICAL(&s_lock);
    return live;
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
