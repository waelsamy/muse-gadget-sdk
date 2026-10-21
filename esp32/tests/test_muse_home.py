# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Compile the home pages' entity store and the relay cards' backend against fakes."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
MUSE = ROOT / "components/muse"
HOME = ROOT / "components/muse_home"
# Home Assistant's protocol parses with cJSON, which configuring a build fetches.
JSON = Path(os.environ.get("CJSON_SOURCE_DIR", ROOT / "managed_components/espressif__cjson/cJSON"))

# The room-panel simulator's P4 rules (`make lint` in ~/muse-sdk/lvgl-sim-p4, SPEC section 2): names banned
# everywhere, then techniques its ONLY/LAB_ONLY lists allow in a few of its own files, none of them glue.
LINT_BANNED = (r"lv_style_set_blur|transform_|skew|lv_screen_load_anim|lv_tileview|lv_obj_add_flag|lv_obj_remove_flag|"
               r"LV_COLOR_DEPTH|lv_subject_init_|lv_tiny_ttf_set_size|opa_layered|LV_COLOR_FORMAT_NATIVE|"
               r"lv_grad_linear_init|clip_corner|LV_STYLE_TRANSFORM|LV_STYLE_CLIP_CORNER|LV_STYLE_OPA_LAYERED")
LINT_ALLOWED_ELSEWHERE = (r"lv_obj_set_style_blur|LV_STYLE_BLUR|_drop_shadow|DROP_SHADOW|lv_grad_radial_init|"
                          r"lv_grad_conical_init|lv_draw_blur|lv_image_set_rotation|lv_image_set_scale|theme_icon_svg\(")

FAKE_HEADERS = {
    "esp_err.h": r"""
#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NOT_ALLOWED 0x10D
""",
    # Arguments are evaluated and checked against the format, as on the device.
    "esp_log.h": r"""
#pragma once
#include <stdio.h>
extern int log_warnings;
extern char log_buf[256];
#define ESP_LOGE(tag, ...) ((void)(tag), (void)snprintf(log_buf, sizeof(log_buf), __VA_ARGS__))
#define ESP_LOGW(tag, ...) ((void)(tag), (void)snprintf(log_buf, sizeof(log_buf), __VA_ARGS__), log_warnings++)
#define ESP_LOGI(tag, ...) ((void)(tag), (void)snprintf(log_buf, sizeof(log_buf), __VA_ARGS__))
#define ESP_LOGD(tag, ...) ((void)(tag), (void)snprintf(log_buf, sizeof(log_buf), __VA_ARGS__))
""",
    "sdkconfig.h": "#pragma once\n#define CONFIG_MUSE_RELAYS 1\n",
    "esp_heap_caps.h": r"""
#pragma once
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM (1 << 10)
#define MALLOC_CAP_8BIT (1 << 2)
#define MALLOC_CAP_INTERNAL (1 << 11)
#define MALLOC_CAP_DEFAULT (1 << 12)
static inline void *heap_caps_malloc(size_t n, unsigned caps) { (void)caps; return malloc(n); }
static inline void *heap_caps_calloc(size_t k, size_t n, unsigned caps) { (void)caps; return calloc(k, n); }
static inline void heap_caps_free(void *p) { free(p); }
""",
    # Subjects remember whether they were touched off the LVGL task.
    "lvgl.h": r"""
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef struct lv_obj_t lv_obj_t;
typedef struct lv_indev_t lv_indev_t;
typedef struct lv_display_t lv_display_t;
typedef struct lv_timer_t lv_timer_t;
typedef void (*lv_timer_cb_t)(lv_timer_t *t);
lv_timer_t *lv_timer_create(lv_timer_cb_t cb, uint32_t period, void *user_data);
void lv_timer_delete(lv_timer_t *t);
typedef struct lv_observer_t lv_observer_t;
typedef struct lv_subject_t lv_subject_t;
typedef void (*lv_observer_cb_t)(lv_observer_t *o, lv_subject_t *s);
struct lv_subject_t { int32_t v; lv_observer_t *obs[8]; };
typedef enum { LV_SUBJECT_TYPE_INT } lv_subject_type_t;
extern bool on_lvgl_task;
extern int subject_calls_off_task, subject_sets;
lv_subject_t *lv_subject_create(lv_subject_type_t type);
int32_t lv_subject_get_int(lv_subject_t *s);
void lv_subject_set_int(lv_subject_t *s, int32_t v);
lv_observer_t *lv_subject_add_observer(lv_subject_t *s, lv_observer_cb_t cb, void *user_data);
void lv_observer_delete(lv_observer_t *o);
uint32_t lv_tick_get(void);
uint32_t lv_display_get_inactive_time(lv_display_t *d);
static inline bool lv_streq(const char *a, const char *b) { return strcmp(a, b) == 0; }
static inline void *lv_malloc(size_t n) { return malloc(n); }
static inline void *lv_malloc_zeroed(size_t n) { return calloc(1, n); }
static inline void lv_memzero(void *p, size_t n) { memset(p, 0, n); }
static inline size_t lv_strlcpy(char *d, const char *s, size_t n) {
    size_t len = strlen(s);
    if (n) { size_t k = len < n - 1 ? len : n - 1; memcpy(d, s, k); d[k] = '\0'; }
    return len;
}
#define LV_ASSERT_MALLOC(p) ((void)(p))
#define LV_CLAMP(min, val, max) ((val) < (min) ? (min) : (val) > (max) ? (max) : (val))
#define LV_MIN(a, b) ((a) < (b) ? (a) : (b))
#define LV_ABS(x) ((x) < 0 ? -(x) : (x))
""",
    "freertos/FreeRTOS.h": r"""
#pragma once
#include <stdint.h>
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
extern int critical;
#define portENTER_CRITICAL(m) ((void)(m), critical++)
#define portEXIT_CRITICAL(m) ((void)(m), critical--)
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
typedef int BaseType_t;
typedef uint32_t TickType_t;
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
""",
    "freertos/queue.h": r"""
#pragma once
typedef struct fake_queue *QueueHandle_t;
QueueHandle_t xQueueCreate(unsigned len, unsigned size);
QueueHandle_t xQueueCreateWithCaps(unsigned len, unsigned size, unsigned caps);
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait);
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait);
""",
    "freertos/semphr.h": r"""
#pragma once
typedef struct fake_mutex *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t wait);
BaseType_t xSemaphoreGive(SemaphoreHandle_t m);
""",
    "muse_board.h": r"""
#pragma once
#include <stdbool.h>
#include "esp_err.h"
typedef struct {
    int relay_count;
    esp_err_t (*relay_set)(int ch, bool on);
    bool (*relay_get)(int ch);
} muse_board_t;
extern const muse_board_t *muse_board;
""",
}

COMMON_FAKES = r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lvgl.h"
int log_warnings;
char log_buf[256];
#define TIMERS 16
static struct { lv_timer_cb_t cb; uint32_t period; bool live; } timer[TIMERS];
lv_timer_t *lv_timer_create(lv_timer_cb_t cb, uint32_t period, void *user_data) {
    (void)user_data;
    for (int i = 0; i < TIMERS; i++) {
        if (!timer[i].live) {
            timer[i].cb = cb;
            timer[i].period = period;
            timer[i].live = true;
            return (lv_timer_t *)&timer[i];
        }
    }
    abort();
}
void lv_timer_delete(lv_timer_t *t) {
    for (int i = 0; i < TIMERS; i++) {
        if ((lv_timer_t *)&timer[i] == t) timer[i].live = false;
    }
}
static int timers_with(uint32_t period) {
    int n = 0;
    for (int i = 0; i < TIMERS; i++) n += timer[i].live && timer[i].period == period;
    return n;
}
static void run_timers(uint32_t period) {
    for (int i = 0; i < TIMERS; i++) {
        if (timer[i].live && timer[i].period == period) timer[i].cb((lv_timer_t *)&timer[i]);
    }
}
"""

STORE_TESTS = COMMON_FAKES + r"""
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "muse_home.h"
#include "muse_home_priv.h"
#include "model.h"

bool on_lvgl_task = true;
int subject_calls_off_task, subject_sets, critical;
static uint32_t now_ms;
struct lv_observer_t { lv_subject_t *s; lv_observer_cb_t cb; };
lv_subject_t *lv_subject_create(lv_subject_type_t type) { (void)type; return calloc(1, sizeof(lv_subject_t)); }
int32_t lv_subject_get_int(lv_subject_t *s) { subject_calls_off_task += !on_lvgl_task; return s->v; }
void lv_subject_set_int(lv_subject_t *s, int32_t v) {
    subject_calls_off_task += !on_lvgl_task;
    subject_sets++;
    s->v = v;
    for (int i = 0; i < 8; i++) {
        if (s->obs[i]) s->obs[i]->cb(s->obs[i], s);
    }
}
lv_observer_t *lv_subject_add_observer(lv_subject_t *s, lv_observer_cb_t cb, void *user_data) {
    (void)user_data;
    lv_observer_t *o = calloc(1, sizeof(*o));
    o->s = s;
    o->cb = cb;
    for (int i = 0; i < 8; i++) {
        if (!s->obs[i]) { s->obs[i] = o; break; }
    }
    cb(o, s);
    return o;
}
void lv_observer_delete(lv_observer_t *o) {
    for (int i = 0; i < 8; i++) {
        if (o->s->obs[i] == o) o->s->obs[i] = NULL;
    }
    free(o);
}
uint32_t lv_tick_get(void) { return now_ms; }
uint32_t lv_display_get_inactive_time(lv_display_t *d) { (void)d; return 0; }

struct fake_queue { unsigned len, size, head, count; unsigned char *buf; };
QueueHandle_t xQueueCreate(unsigned len, unsigned size) {
    QueueHandle_t q = calloc(1, sizeof(*q));
    q->len = len; q->size = size; q->buf = malloc(len * size);
    return q;
}
QueueHandle_t xQueueCreateWithCaps(unsigned len, unsigned size, unsigned caps) {
    assert(caps == MALLOC_CAP_SPIRAM);
    return xQueueCreate(len, size);
}
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait) {
    (void)wait;   /* a full fake queue fails at once */
    if (q->count == q->len) return pdFALSE;
    memcpy(q->buf + (q->head + q->count) % q->len * q->size, item, q->size);
    q->count++;
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait) {
    assert(wait == 0);
    if (!q->count) return pdFALSE;
    memcpy(item, q->buf + q->head * q->size, q->size);
    q->head = (q->head + 1) % q->len;
    q->count--;
    return pdTRUE;
}
struct fake_mutex { int held; };
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return calloc(1, sizeof(struct fake_mutex)); }
BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t wait) {
    assert(wait == portMAX_DELAY && !m->held && critical == 0);   /* never nested, never in a critical section */
    m->held = 1;
    return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t m) { assert(m->held); m->held = 0; return pdTRUE; }

static void drain(void) {
    on_lvgl_task = true;
    run_timers(20);
    assert(critical == 0);
}

static int calls;
static muse_home_req_t last;
static esp_err_t relay_backend(const muse_home_req_t *req) {
    calls++;
    last = *req;
    return ESP_OK;
}
static int heard;
static muse_home_entity_t heard_last;
static void listener(const muse_home_entity_t *e, void *arg) {
    assert(arg == &heard && on_lvgl_task);
    heard++;
    heard_last = *e;
}

static void start(void) {
    assert(muse_home_request("light.ceiling", 1, -1, -1, MUSE_HOME_SRC_AI) == ESP_ERR_INVALID_STATE);
    muse_home_store_init();
    model_init();
    assert(timers_with(20) == 1);
    assert(critical == 0);
}

#if CONFIG_MUSE_HOME_DEMO
static esp_err_t switch_backend(const muse_home_req_t *req) {
    (void)req;
    calls += 100;
    return ESP_OK;
}

/* Requests and reports from other tasks queue; only the LVGL timer applies them, and the confirmed copy follows
 * the backend, not the request. */
static void queued_until_drained(void) {
    start();
    entity_t *e = model_find("light.floor_lamp");
    assert(e && lv_subject_get_int(e->on) == 0 && lv_subject_get_int(e->level) == 40);
    on_lvgl_task = false;
    int sets = subject_sets;
    assert(muse_home_request("light.floor_lamp", 1, 30, -1, MUSE_HOME_SRC_AI) == ESP_OK);
    muse_home_entity_t got;
    assert(muse_home_get("light.floor_lamp", &got) && !got.on && got.level == 40);
    assert(subject_sets == sets && subject_calls_off_task == 0);
    drain();   /* shown at once (optimistic), confirmed by the next drain */
    assert(lv_subject_get_int(e->on) == 1 && lv_subject_get_int(e->level) == 30);
    assert(muse_home_get("light.floor_lamp", &got) && !got.on);
    drain();
    assert(muse_home_get("light.floor_lamp", &got) && got.on && got.level == 30 && got.kind == MUSE_HOME_LIGHT);
    assert(!strcmp(got.name, "Floor lamp") && got.avail == MUSE_HOME_AVAILABLE);
    muse_home_req_t req;
    muse_home_req_init(&req, "climate.thermostat");
    req.setpoint_x10 = 230;
    assert(muse_home_request_ex(&req) == ESP_OK);
    drain();
    drain();
    assert(muse_home_get("climate.thermostat", &got) && got.setpoint_x10 == 230 && got.kind == MUSE_HOME_CLIMATE);
    assert(lv_subject_get_int(model_setpoint_x10) == 230);   /* the shown room's climate view */
}

/* The relays are locals: the longest matching prefix takes a tap at once, and the card shows its report. */
static void backends_confirm(void) {
    start();
    assert(muse_home_add_backend("switch.", switch_backend) == ESP_OK);
    assert(muse_home_add_backend("switch.relay_", relay_backend) == ESP_OK);
    entity_t *e = model_find("switch.relay_2");
    assert(e && e->local && e->confirm_on && model_index(e) == 1);
    model_toggle(e);   /* a tap on the card */
    assert(calls == 1 && !strcmp(last.id, "switch.relay_2") && last.on == 1 && last.level == -1);
    assert(last.src == MUSE_HOME_SRC_UI);
    assert(lv_subject_get_int(e->on) == 0);   /* nothing confirmed yet */
    assert(muse_home_report("switch.relay_2", 1, -1, -1) == ESP_OK);
    drain();
    assert(lv_subject_get_int(e->on) == 1);
    muse_home_entity_t got;
    assert(muse_home_get("switch.relay_2", &got) && got.on);
    assert(muse_home_request("switch.relay_1", 1, -1, -1, MUSE_HOME_SRC_AI) == ESP_OK);
    drain();
    assert(calls == 2 && last.src == MUSE_HOME_SRC_AI);   /* the backend decides (the real one refuses) */
    /* The demo house takes its requests itself. */
    entity_t *fan = model_find("fan.purifier");
    model_set_level(fan, 70);
    drain();
    assert(calls == 2 && lv_subject_get_int(fan->level) == 70 && lv_subject_get_int(fan->on) == 1);
    assert(muse_home_get("fan.purifier", &got) && got.level == 70 && got.on);
}

static void bad_requests(void) {
    start();
    assert(muse_home_request("light.nowhere", 1, -1, -1, MUSE_HOME_SRC_AI) == ESP_ERR_NOT_FOUND);
    assert(muse_home_request(NULL, 1, -1, -1, MUSE_HOME_SRC_AI) == ESP_ERR_NOT_FOUND);
    assert(muse_home_request("light.ceiling", 2, -1, -1, MUSE_HOME_SRC_AI) == ESP_ERR_INVALID_ARG);
    assert(muse_home_request("light.ceiling", -1, 101, -1, MUSE_HOME_SRC_AI) == ESP_ERR_INVALID_ARG);
    assert(muse_home_request("climate.thermostat", -1, -1, 401, MUSE_HOME_SRC_AI) == ESP_ERR_INVALID_ARG);
    muse_home_req_t req;
    muse_home_req_init(&req, "light.ceiling");
    req.ct = 500;
    assert(muse_home_request_ex(&req) == ESP_ERR_INVALID_ARG);
    int sent = 0;
    while (muse_home_request("light.ceiling", 0, -1, -1, MUSE_HOME_SRC_AI) == ESP_OK) sent++;
    assert(sent == 16);
    assert(muse_home_request("light.ceiling", 0, -1, -1, MUSE_HOME_SRC_AI) == ESP_ERR_NO_MEM);
    drain();
    assert(muse_home_request("light.ceiling", 0, -1, -1, MUSE_HOME_SRC_AI) == ESP_OK);
    muse_home_entity_t got;
    assert(!muse_home_get("light.nowhere", &got) && !muse_home_get_index(muse_home_count(), &got));
    assert(muse_home_get_index(0, &got) && !strcmp(got.id, "switch.relay_1"));
}

/* Listeners hear confirmed changes only, on the LVGL task. */
static void listeners(void) {
    start();
    assert(muse_home_add_listener(listener, &heard) == ESP_OK);
    assert(muse_home_report("light.ceiling", 1, 80, -1) == ESP_OK);   /* already so */
    drain();
    assert(heard == 0);
    assert(muse_home_report("light.ceiling", 0, -1, -1) == ESP_OK);
    drain();
    assert(heard == 1 && !strcmp(heard_last.id, "light.ceiling") && !heard_last.on && heard_last.level == 80);
    model_toggle(model_find("light.ceiling"));   /* shown at once, heard once confirmed */
    assert(heard == 1);
    drain();
    assert(heard == 2 && heard_last.on);
    drain();
    assert(heard == 2);
    assert(muse_home_count() == 2 + 11 && model_entity_count() == 13);
}
#endif

#if CONFIG_MUSE_HOME_HA
static bool configured = true, online;
static char saved_room[HA_ID_MAX] = "unset";
static int retries, ha_calls;
static muse_home_req_t ha_last;
bool ha_port_configured(void) { return configured; }
const char *ha_port_room(void) { return "reception"; }
void ha_port_set_room(const char *area_id) { strcpy(saved_room, area_id); }
void ha_port_retry(void) { retries++; }
ha_catalog_t *ha_port_cached_catalog(void) { return NULL; }
static esp_err_t ha_backend(const muse_home_req_t *req) {
    ha_calls++;
    ha_last = *req;
    return online ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static ha_state_t state(const char *id, int on, int level) {
    ha_state_t st = { .avail = HA_AVAIL_OK, .on = (uint8_t)on, .level = (int16_t)level, .ct = HA_UNSET,
                      .sp = HA_UNSET, .lo = HA_UNSET, .hi = HA_UNSET, .cur = HA_UNSET, .hum = HA_UNSET,
                      .hvac = HA_HVAC_COUNT };
    strcpy(st.id, id);
    return st;
}

/* From the HA task: two areas, a light and an AC in Reception, a switch in the Living room. */
static void sync(void) {
    ha_catalog_t *cat = calloc(1, sizeof(*cat));
    cat->areas_n = 2;
    strcpy(cat->areas[0].id, "living");
    strcpy(cat->areas[0].name, "Living");
    strcpy(cat->areas[1].id, "reception");
    strcpy(cat->areas[1].name, "Reception");
    const struct { const char *id, *name; int kind, area, flags; } ents[] = {
        { "switch.coffee", "Coffee", HA_SWITCH, 0, 0 },
        { "light.storage_spot", "Storage Spot", HA_LIGHT, 1, HA_F_LEVEL | HA_F_CT },
        { "climate.reception_ac", "AC", HA_CLIMATE, 1, HA_F_OFF },
    };
    cat->ents_n = 3;
    for (int i = 0; i < 3; i++) {
        ha_entity_t *e = &cat->ents[i];
        strcpy(e->id, ents[i].id);
        strcpy(e->name, ents[i].name);
        e->kind = (uint8_t)ents[i].kind;
        e->area = (uint8_t)ents[i].area;
        e->flags = (uint16_t)ents[i].flags;
        e->st = state(ents[i].id, 0, i == 1 ? 40 : HA_UNSET);
    }
    cat->ents[2].st.sp = 230;
    cat->ents[2].st.hvac = HA_HVAC_COOL;
    cat->ents[2].st.on = 1;
    on_lvgl_task = false;
    muse_home_store_catalog(cat);
    muse_home_store_link(MODEL_LINK_ONLINE, 3, MODEL_VIA_REMOTE);
    online = true;
}

static int32_t via_at_link = -1;
static void link_seen(lv_observer_t *o, lv_subject_t *s) {
    (void)o; (void)s;
    via_at_link = lv_subject_get_int(model_link_via);
}

/* The catalogue arrives in order with the states, the rooms follow it, the relays stay in the panel's room. */
static void catalogue_and_rooms(void) {
    start();
    assert(muse_home_add_backend("", ha_backend) == ESP_OK);
    assert(muse_home_count() == 2 && model_area_count() == 0);
    lv_subject_add_observer(model_link, link_seen, NULL);
    sync();
    ha_state_t st = state("light.storage_spot", 1, 100);
    assert(muse_home_store_state(&st, 50));   /* after the catalogue: wins */
    assert(muse_home_store_room_cards() == 2);   /* nothing applied yet: the relays alone */
    drain();
    assert(model_area_count() == 2 && model_entity_count() == 5 && muse_home_count() == 5);
    assert(model_default_room() == 1 && lv_subject_get_int(model_room) == 1);
    assert(lv_subject_get_int(model_link) == MODEL_LINK_ONLINE && lv_subject_get_int(model_link_count) == 3);
    assert(via_at_link == MODEL_VIA_REMOTE);   /* the Settings row reads the endpoint when the link changes */
    assert(muse_home_store_room_cards() == 3);   /* the light and the two relays */
    muse_home_entity_t got;
    assert(muse_home_get("light.storage_spot", &got) && got.on && got.level == 100 && got.kind == MUSE_HOME_LIGHT);
    assert(muse_home_get("climate.reception_ac", &got) && got.setpoint_x10 == 230 && got.hvac == HA_HVAC_COOL);
    assert(muse_home_get_index(2, &got) && !strcmp(got.id, "switch.coffee") && !strcmp(got.name, "Coffee"));
    assert(lv_subject_get_int(model_setpoint_x10) == 230);
}

/* A tap shows at once, the backend gets the store's tag, HA's state confirms it; a failed call puts it back. */
static void optimistic_requests(void) {
    start();
    assert(muse_home_add_backend("", ha_backend) == ESP_OK);
    assert(muse_home_add_listener(listener, &heard) == ESP_OK);
    sync();
    drain();
    entity_t *e = model_find("light.storage_spot");
    model_toggle(e);
    assert(ha_calls == 1 && ha_last.on == 1 && ha_last.src == MUSE_HOME_SRC_UI && ha_last.tag != 0);
    assert(lv_subject_get_int(e->on) == 1 && heard == 0);
    muse_home_entity_t got;
    assert(muse_home_get("light.storage_spot", &got) && !got.on);
    ha_state_t st = state("light.storage_spot", 1, 40);
    on_lvgl_task = false;
    muse_home_store_result(ha_last.tag, true);
    assert(muse_home_store_state(&st, 50));
    drain();
    assert(muse_home_get("light.storage_spot", &got) && got.on && heard == 1);
    model_toggle(e);   /* off, and Home Assistant says no */
    assert(ha_calls == 2 && ha_last.on == 0 && lv_subject_get_int(e->on) == 0);
    on_lvgl_task = false;
    muse_home_store_result(ha_last.tag, false);
    drain();
    assert(lv_subject_get_int(e->on) == 1 && lv_subject_get_int(e->note) == MODEL_NOTE_FAILED && heard == 1);
}

/* Offline: the backend refuses, the card says so, nothing is queued for later. */
static void offline_refused(void) {
    start();
    assert(muse_home_add_backend("", ha_backend) == ESP_OK);
    sync();
    drain();
    online = false;
    muse_home_store_link(MODEL_LINK_OFFLINE, 4, MODEL_VIA_LOCAL);
    drain();
    assert(lv_subject_get_int(model_link_via) == MODEL_VIA_LOCAL);
    entity_t *e = model_find("light.storage_spot");
    model_toggle(e);
    assert(ha_calls == 1 && lv_subject_get_int(e->on) == 0 && lv_subject_get_int(e->note) == MODEL_NOTE_OFFLINE);
    model_retry();
    assert(retries == 1);
}

/* Firmware requests (ha.req) go through the model like a tap, with their own source; relay ids stay the relays'. */
static void external_and_relays(void) {
    start();
    assert(muse_home_add_backend("", ha_backend) == ESP_OK);
    assert(muse_home_add_backend("switch.relay_", relay_backend) == ESP_OK);
    sync();
    drain();
    muse_home_req_t req;
    muse_home_req_init(&req, "light.storage_spot");
    req.level = 30;
    req.ct = 2700;
    on_lvgl_task = false;
    assert(muse_home_request_ex(&req) == ESP_OK);
    assert(ha_calls == 0);
    drain();
    assert(ha_calls == 1 && ha_last.src == MUSE_HOME_SRC_DEVICE && ha_last.level == 30 && ha_last.ct == 2700);
    assert(lv_subject_get_int(model_find("light.storage_spot")->level) == 30);
    model_toggle(model_find("switch.relay_1"));
    assert(calls == 1 && ha_calls == 1 && last.src == MUSE_HOME_SRC_UI);
}

/* ha.room: by name or id, resolved on the LVGL task, persisted by id; the relays move with it. */
static void room_command(void) {
    start();
    sync();
    drain();
    muse_home_store_room("Living");
    drain();
    assert(model_default_room() == 0 && !strcmp(saved_room, "living") && lv_subject_get_int(model_room) == 0);
    assert(muse_home_store_room_cards() == 3);   /* the switch and the relays */
    entity_t *list[8];
    assert(model_room_cards(0, list, 8) == 3 && list[1]->local);
    muse_home_store_room("garage");   /* not an area (yet): kept as given */
    drain();
    assert(!strcmp(saved_room, "garage"));
}
#endif

int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
#if CONFIG_MUSE_HOME_DEMO
    case 0: queued_until_drained(); break;
    case 1: backends_confirm(); break;
    case 2: bad_requests(); break;
    case 3: listeners(); break;
#endif
#if CONFIG_MUSE_HOME_HA
    case 10: catalogue_and_rooms(); break;
    case 11: optimistic_requests(); break;
    case 12: offline_refused(); break;
    case 13: external_and_relays(); break;
    case 14: room_command(); break;
#endif
    default: return 2;
    }
    return 0;
}
"""

RELAY_TESTS = COMMON_FAKES + r"""
#include "muse_board.h"
#include "muse_home.h"
#include "muse_relays.h"
#include "muse_home_relays.h"

static bool relay[2];
static int relay_sets, refuse;
static esp_err_t board_set(int ch, bool on) { (void)ch; (void)on; abort(); }   /* only through muse_relays */
static bool board_get(int ch) { return relay[ch]; }
static muse_board_t board = { 2, board_set, board_get };
const muse_board_t *muse_board = &board;
esp_err_t muse_relays_set(int ch, bool on, const char *who) {
    assert(!strcmp(who, "home"));
    relay_sets++;
    if (refuse) return refuse;
    relay[ch] = on;
    return ESP_OK;
}

static const char *backend_prefix;
static muse_home_backend_t backend;
esp_err_t muse_home_add_backend(const char *prefix, muse_home_backend_t fn) {
    backend_prefix = prefix;
    backend = fn;
    return ESP_OK;
}
static int reports;
static char report_id[MUSE_HOME_ID_MAX];
static int report_on;
static bool shown[2];
esp_err_t muse_home_report(const char *id, int on, int level, int sp) {
    assert(level == MUSE_HOME_UNCHANGED && sp == MUSE_HOME_UNCHANGED);
    reports++;
    strcpy(report_id, id);
    report_on = on;
    return ESP_OK;
}
bool muse_home_get(const char *id, muse_home_entity_t *out) {
    int ch = id[13] - '1';
    *out = (muse_home_entity_t){ .on = shown[ch] };
    strcpy(out->id, id);
    return true;
}

static esp_err_t ask(const char *id, int on, muse_home_src_t src) {
    muse_home_req_t req = { .on = on, .level = -1, .ct = -1, .setpoint_x10 = -1, .hvac = -1, .stop = -1, .src = src };
    strcpy(req.id, id);
    return backend(&req);
}

static void start(void) {
    muse_home_relays_init();
    assert(backend && !strcmp(backend_prefix, "switch.relay_") && timers_with(250) == 1);
}

/* A tap closes the relay through muse_relays_set and the card shows the result. */
static void touch_switches(void) {
    start();
    assert(ask("switch.relay_2", 1, MUSE_HOME_SRC_UI) == ESP_OK);
    assert(relay[1] && !relay[0] && relay_sets == 1);
    assert(reports == 1 && !strcmp(report_id, "switch.relay_2") && report_on == 1);
    refuse = ESP_ERR_INVALID_STATE;   /* the 500 ms limit */
    assert(ask("switch.relay_2", 0, MUSE_HOME_SRC_UI) == ESP_ERR_INVALID_STATE);
    assert(relay[1] && reports == 2 && report_on == 1);   /* the card snaps back */
}

/* Only a touch closes a relay: Muse and firmware requests are refused untouched. */
static void others_refused(void) {
    start();
    assert(ask("switch.relay_1", 1, MUSE_HOME_SRC_AI) == ESP_ERR_NOT_ALLOWED);
    assert(ask("switch.relay_1", 1, MUSE_HOME_SRC_DEVICE) == ESP_ERR_NOT_ALLOWED);
    assert(relay_sets == 0 && !relay[0] && log_warnings == 2);
}

static void bad_ids(void) {
    start();
    const char *bad[] = { "switch.relay_3", "switch.relay_0", "switch.relay_10", "switch.relay_" };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        assert(ask(bad[i], 1, MUSE_HOME_SRC_UI) == ESP_ERR_NOT_FOUND);
    }
    assert(relay_sets == 0 && reports == 0);
}

/* The Relays page or a restore changed one: the card follows. */
static void poll_follows(void) {
    start();
    run_timers(250);
    assert(reports == 0);
    relay[0] = true;
    run_timers(250);
    assert(reports == 1 && !strcmp(report_id, "switch.relay_1") && report_on == 1);
}

static void no_relays(void) {
    board.relay_count = 0;
    muse_home_relays_init();
    assert(!backend && timers_with(250) == 0);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: touch_switches(); break;
    case 1: others_refused(); break;
    case 2: bad_ids(); break;
    case 3: poll_follows(); break;
    case 4: no_relays(); break;
    default: return 2;
    }
    return 0;
}
"""


# run_command()'s guard and log line from muse_ble.c, which take USB serial's
# `>` lines and the BLE command characteristic alike.
BLE_LOG_TESTS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "muse_ble";
static char logged[256];
#define ESP_LOGI(tag, ...) ((void)(tag), (void)snprintf(logged, sizeof(logged), __VA_ARGS__))

static void log_command(const char *cmd, const char *v, const char *res) {
@GUARD@
@LOG@
}

int main(void) {
    static const char *const secrets[] = { "ha.token", "ha.token+", "ha.remote", "wifi.pass", "hatch.token",
                                           "hatch.token+" };
    for (size_t i = 0; i < sizeof(secrets) / sizeof(secrets[0]); i++) {
        log_command(secrets[i], "s3cr3t", "ok");
        assert(strstr(logged, secrets[i]) && !strstr(logged, "s3cr3t"));
    }
    /* Any other command logs its value: only the guard keeps a secret out. */
    static const char *const others[] = { "ha.url", "ha.room", "ha.connect", "wifi.ssid", "hatch.host" };
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        log_command(others[i], "s3cr3t", "ok");
        assert(strstr(logged, "=s3cr3t"));
    }
    return 0;
}
"""

# src/ha.c through an authentication, with a transport and a log of its own.
HA_LOG_TESTS = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ha.h"

/* Shorter than a real token, so the 160-character limit on logged messages
 * can't be what keeps the auth message out. */
#define TOKEN "fake-token-0123"

static char logged[8192], sent[8192];

static void append(char *buf, size_t cap, const char *text, size_t len) {
    size_t n = strlen(buf);
    assert(n + len + 2 <= cap);
    memcpy(buf + n, text, len);
    memcpy(buf + n + len, "\n", 2);
}
static void log_line(int level, const char *fmt, ...) {
    (void)level;
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    append(logged, sizeof(logged), line, strlen(line));
}
static int t_open(void *ctx, const char *url) { (void)ctx; (void)url; return 0; }
static int t_send(void *ctx, const char *text, size_t len) {
    (void)ctx;
    append(sent, sizeof(sent), text, len);
    return (int)len;
}
static void t_close(void *ctx) { (void)ctx; }
static uint32_t now_ms(void) { return 1000; }
static void on_status(void *ctx, ha_status_t st, int detail) { (void)ctx; (void)st; (void)detail; }
static void on_catalog(void *ctx, ha_catalog_t *cat) { (void)ctx; free(cat); }
static void on_state(void *ctx, const ha_state_t *st) { (void)ctx; (void)st; }
static void on_result(void *ctx, uint32_t tag, bool ok) { (void)ctx; (void)tag; (void)ok; }
static void receive(const char *text) { ha_on_text(text, strlen(text)); }

int main(void) {
    ha_config_t cfg = { .url = "http://192.0.2.1:8123", .token = TOKEN, .home_area = "reception",
                        .now_ms = now_ms, .log = log_line };
    ha_transport_t t = { t_open, t_send, t_close, NULL };
    ha_sink_t sink = { on_status, on_catalog, on_state, on_result, NULL };
    ha_init(&cfg, &t, &sink);
    ha_start();
    ha_on_open();
    receive("{\"type\":\"auth_required\",\"ha_version\":\"2026.10.2\"}");
    receive("{\"type\":\"auth_ok\",\"ha_version\":\"2026.10.2\"}");
    assert(strstr(sent, "{\"type\":\"auth\",\"access_token\":\"" TOKEN "\"}\n"));   /* sent */
    assert(strstr(logged, "ha: > {\"id\":1,\"type\":\"get_config\"}\n"));          /* what's sent is logged */
    assert(!strstr(logged, TOKEN));                                               /* but not the auth */
    receive("{\"type\":\"auth_invalid\",\"message\":\"Invalid access token\"}");
    assert(ha_status() == HA_AUTH_FAILED && strstr(logged, "token rejected") && !strstr(logged, TOKEN));
    ha_stop();
    return 0;
}
"""


def build(tmp, name, sources, includes, defines=(), extra=()):
    main = Path(tmp) / f"{name}.c"
    main.write_text(sources[0])
    binary = main.with_suffix("")
    flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
             "-include", str(HERE / "host_compat.h"), *(f"-D{d}=1" for d in defines), *extra]
    subprocess.run([*shlex.split(os.environ.get("CC", "cc")), *flags, *(f"-I{d}" for d in includes),
                    str(main), *map(str, sources[1:]), "-o", str(binary)], check=True, capture_output=True)
    return binary


class MuseHome(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        fakes = Path(cls.tmp.name) / "fakes"
        for name, text in FAKE_HEADERS.items():
            (fakes / name).parent.mkdir(parents=True, exist_ok=True)
            (fakes / name).write_text(text)
        store_srcs = [STORE_TESTS, HOME / "muse_home_store.c", HOME / "src/model.c"]
        store_incs = [fakes, HOME / "include", HOME, HOME / "src", HOME / "port"]
        # src/model.c is the simulator's, which builds without -Wextra's unused-parameter warning.
        sim_flags = ["-Wno-unused-parameter"]
        cls.store = build(cls.tmp.name, "store", store_srcs, store_incs, ["CONFIG_MUSE_HOME_DEMO"], sim_flags)
        cls.store_ha = build(cls.tmp.name, "store_ha", store_srcs, store_incs, ["CONFIG_MUSE_HOME_HA"], sim_flags)
        # A copy, so its "muse_board.h" is the fake rather than the one beside it.
        relays_c = Path(cls.tmp.name) / "muse_home_relays.c"
        relays_c.write_text((MUSE / "muse_home_relays.c").read_text())
        cls.relays = build(cls.tmp.name, "relays", [RELAY_TESTS, relays_c], [fakes, HOME / "include", MUSE])

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, binary, case):
        subprocess.run([str(binary), str(case)], check=True)

    def test_store_queues_until_the_lvgl_timer_drains(self):
        self.run_case(self.store, 0)

    def test_store_shows_what_the_backend_confirms(self):
        self.run_case(self.store, 1)

    def test_store_refuses_bad_requests_and_never_blocks(self):
        self.run_case(self.store, 2)

    def test_store_listeners_hear_confirmed_changes(self):
        self.run_case(self.store, 3)

    def test_store_applies_home_assistant_catalogues_in_order(self):
        self.run_case(self.store_ha, 10)

    def test_store_requests_are_optimistic_and_fail_back(self):
        self.run_case(self.store_ha, 11)

    def test_store_refuses_requests_while_offline(self):
        self.run_case(self.store_ha, 12)

    def test_store_firmware_requests_and_relays_keep_their_backends(self):
        self.run_case(self.store_ha, 13)

    def test_store_room_command_resolves_names_and_persists_ids(self):
        self.run_case(self.store_ha, 14)

    def test_relay_card_tap_goes_through_muse_relays(self):
        self.run_case(self.relays, 0)

    def test_relay_requests_not_from_a_touch_are_refused(self):
        self.run_case(self.relays, 1)

    def test_relay_backend_refuses_unknown_ids(self):
        self.run_case(self.relays, 2)

    def test_relay_card_follows_the_relays_page(self):
        self.run_case(self.relays, 3)

    def test_no_relay_backend_without_relays(self):
        self.run_case(self.relays, 4)

    def test_glue_keeps_the_simulators_p4_rules(self):
        glue = [*HOME.glob("*.[ch]"), *HOME.glob("include/*.h"), *HOME.glob("port/*")]
        self.assertTrue(any(f.name == "pace_device.c" for f in glue))
        rule = re.compile(f"{LINT_BANNED}|{LINT_ALLOWED_ELSEWHERE}")
        hits = [f"{f.relative_to(HOME)}:{n}: {line.strip()}" for f in glue
                for n, line in enumerate(f.read_text().splitlines(), 1) if rule.search(line)]
        self.assertEqual(hits, [])



class HomeBuildRules(unittest.TestCase):
    """How the pages are built: the LVGL they share with Muse and the simulator,
    the copy of the simulator's sources, the board driver's ThorVG stacks and
    muse_ui.c's home_build()."""

    def test_one_lvgl_9_6_everywhere(self):
        for manifest in (MUSE / "idf_component.yml", HOME / "idf_component.yml"):
            with self.subTest(manifest=str(manifest.relative_to(ROOT))):
                lvgl = re.search(r'^  lvgl/lvgl:\n    version: "([^"]+)"', manifest.read_text(), re.M)
                self.assertEqual(lvgl.group(1), "9.6.0")
        adapter = re.search(r'^  espressif/esp_lvgl_adapter:\n((?:    .*\n)+)', (MUSE / "idf_component.yml").read_text(), re.M)
        self.assertIn('override_path: "../../third_party/esp_lvgl_adapter"', adapter.group(1))
        sim = (ROOT / "simulator" / "CMakeLists.txt").read_text()
        self.assertIn('set(MUSE_SIM_LVGL_VERSION "9.6.0")', sim)
        self.assertIn('SHA256=b20ee3acc1bba13c62d854f9ebd62e4c51e0b443b1e0225892e86442defa84df', sim)

    def test_no_deprecated_flag_calls(self):
        # LVGL 9.6's per-flag setters (lv_obj_set_hidden() and the rest) in
        # Muse's own code; the deprecated calls warn at build time and log at
        # run time.
        old = re.compile(r"\blv_obj_(add|remove|set|has|clear)_flag(_any)?\s*\(")
        sources = [*MUSE.glob("*.[ch]"), *MUSE.glob("boards/*.[ch]"), *(ROOT / "avatar").glob("*.[ch]"),
                   *(ROOT / "simulator" / "src").glob("*.[ch]"), *HOME.glob("*.[ch]"), *HOME.glob("port/*.[ch]")]
        hits = [f"{f.relative_to(ROOT)}:{n}" for f in sources
                for n, line in enumerate(f.read_text().splitlines(), 1) if old.search(line)]
        self.assertEqual(hits, [])

    def test_src_is_the_list_sync_home_copies(self):
        # src/ holds what tools/muse/sync_home.sh copies from the simulator,
        # nothing more (sync_home.sh --check compares the bytes).
        script = (ROOT / "tools" / "muse" / "sync_home.sh").read_text()
        listed = re.search(r'^files="([^"]*)"', script, re.M).group(1).split()
        self.assertEqual(sorted(f.name for f in (HOME / "src").iterdir()), sorted(listed))

    def test_thorvg_stacks_only_with_thorvg(self):
        driver = (MUSE / "boards" / "board_waveshare_p4_4b.c").read_text()
        block = re.search(r"#if CONFIG_LV_USE_THORVG\n((?:(?!#endif).)*)#endif\n    esp_err_t err = esp_lv_adapter_init",
                          driver, re.S)
        self.assertIsNotNone(block)
        self.assertIn("tvg_cfg.stack_size = 32 * 1024;", block.group(1))
        self.assertIn("MALLOC_CAP_SPIRAM", block.group(1))
        self.assertRegex(driver, r"#if CONFIG_LV_USE_THORVG\n    esp_pthread_cfg_t default_cfg")
        self.assertNotRegex(re.sub(r"#if CONFIG_LV_USE_THORVG\n.*?#endif\n", "", driver, flags=re.S), r"esp_pthread_")

    def test_statics_move_to_psram_with_external_bss(self):
        cmake = (HOME / "CMakeLists.txt").read_text()
        step = re.search(r"if\(CONFIG_MUSE_HOME_PANEL AND CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY[^)]*\)(.*?)endif\(\)",
                         cmake, re.S)
        self.assertIsNotNone(step)
        self.assertIn("port/ext_ram_bss.py", step.group(1))
        self.assertIn("POST_BUILD", step.group(1))

    def test_home_assistant_seeds_stay_out_of_tracked_files(self):
        # The URL, token and room seeds default to empty and belong only in a
        # build directory's sdkconfig.
        kconfig = (HOME / "Kconfig").read_text()
        for seed in ("MUSE_HOME_HA_URL", "MUSE_HOME_HA_TOKEN", "MUSE_HOME_HA_ROOM"):
            block = kconfig[kconfig.index(f"config {seed}\n"):]
            self.assertIn('default ""', block[:block.index("help")])
        for overlay in (ROOT / "devices").glob("sdkconfig*"):
            self.assertNotIn("MUSE_HOME_HA", overlay.read_text(), overlay.name)

    def test_home_build_starts_on_the_face_tile(self):
        # A tileview has no active tile until a scroll ends, and the pages open
        # by themselves only from the face tile: without it, the 86 panel stayed
        # on the face after boot instead of starting on the Home page.
        ui = (MUSE / "muse_ui.c").read_text()
        build = re.search(r"^static void home_build\(void\)\n\{\n(.*?)^\}$", ui, re.M | re.S)
        self.assertIsNotNone(build)
        self.assertIn("lv_tileview_set_tile(s_tv, s_face, LV_ANIM_OFF);", build.group(1))


class TokenStaysOutOfLogs(unittest.TestCase):
    """Home Assistant's token never reaches the log: muse_ble.c leaves a
    secret command's value out of its log line (ha.remote's URL too), and
    src/ha.c logs what it sends but not the auth message."""

    def test_command_log_leaves_the_token_out(self):
        ble = (MUSE / "muse_ble.c").read_text()
        run = re.search(r"^static void run_command\(char \*cmd\)\n\{\n(.*?)^\}$", ble, re.M | re.S)
        self.assertIsNotNone(run)
        guard = re.search(r"^ *bool secret = [^;]*;$", run.group(1), re.M)
        log = re.search(r'^ *ESP_LOGI\(TAG, "cmd [^;]*;$', run.group(1), re.M)
        self.assertIsNotNone(guard)
        self.assertIsNotNone(log)
        source = BLE_LOG_TESTS.replace("@GUARD@", guard.group(0)).replace("@LOG@", log.group(0))
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([str(build(tmp, "ble_log", [source], []))], check=True)

    def test_home_assistant_never_logs_its_auth_message(self):
        if not (JSON / "cJSON.c").exists():
            raise unittest.SkipTest("cJSON sources not available (configuring a build fetches them)")
        with tempfile.TemporaryDirectory() as tmp:
            cjson = Path(tmp) / "cjson.o"
            subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-w", "-DCJSON_NESTING_LIMIT=16",
                            "-c", str(JSON / "cJSON.c"), "-o", str(cjson)], check=True, capture_output=True)
            # src/ha.c is the simulator's, which builds without -Wextra's unused-parameter warning.
            binary = build(tmp, "ha_log", [HA_LOG_TESTS, HOME / "src/ha.c", cjson], [HOME / "src", JSON],
                           extra=["-Wno-unused-parameter"])
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
