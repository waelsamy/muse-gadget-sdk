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
import hashlib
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
struct lv_subject_t { int32_t v; lv_observer_t *obs[8]; char *str; size_t size; };
typedef enum { LV_SUBJECT_TYPE_INT, LV_SUBJECT_TYPE_STRING } lv_subject_type_t;
extern bool on_lvgl_task;
extern int subject_calls_off_task, subject_sets;
lv_subject_t *lv_subject_create(lv_subject_type_t type);
int32_t lv_subject_get_int(lv_subject_t *s);
void lv_subject_set_int(lv_subject_t *s, int32_t v);
void lv_subject_set_string_buffer_static(lv_subject_t *s, char *buf, char *prev_buf, size_t size);
void lv_subject_set_string(lv_subject_t *s, const char *v);
const char *lv_subject_get_string(lv_subject_t *s);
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
void lv_subject_set_string_buffer_static(lv_subject_t *s, char *buf, char *prev_buf, size_t size) {
    (void)prev_buf;
    s->str = buf;
    s->size = size;
    buf[0] = '\0';
}
void lv_subject_set_string(lv_subject_t *s, const char *v) {
    subject_calls_off_task += !on_lvgl_task;
    if (!strcmp(s->str, v)) return;
    subject_sets++;
    lv_strlcpy(s->str, v, s->size);
    for (int i = 0; i < 8; i++) {
        if (s->obs[i]) s->obs[i]->cb(s->obs[i], s);
    }
}
const char *lv_subject_get_string(lv_subject_t *s) { subject_calls_off_task += !on_lvgl_task; return s->str; }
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
    assert(lv_subject_get_int(model_clock_min) == -1);   /* no time until the host sets the clock */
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

# port/ha_port.c's world, for HA_PORT_TESTS: the ESP-IDF calls it makes,
# recorded or scripted by the harness.
PORT_FAKE_HEADERS = {
    "lvgl.h": FAKE_HEADERS["lvgl.h"],
    "esp_err.h": r"""
#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NVS_NOT_INITIALIZED 0x1101
#define ESP_ERR_NVS_NOT_FOUND 0x1102
#define ESP_ERR_NVS_INVALID_LENGTH 0x110c
static inline const char *esp_err_to_name(esp_err_t err) { (void)err; return "error"; }
""",
    # The Home Assistant Cloud seed is a placeholder: the harness checks it's taken while NVS has no key.
    "sdkconfig.h": r"""
#pragma once
#define CONFIG_MUSE_HOME_HA 1
#define CONFIG_MUSE_HOME_HA_URL ""
#define CONFIG_MUSE_HOME_HA_TOKEN ""
#define CONFIG_MUSE_HOME_HA_ROOM ""
#define CONFIG_MUSE_HOME_HA_URL_REMOTE "https://example.ui.nabu.casa"
#define CONFIG_MBEDTLS_CERTIFICATE_BUNDLE 1
#define CONFIG_LOG_DYNAMIC_LEVEL_CONTROL 1
#define CONFIG_LOG_TAG_LEVEL_IMPL_CACHE_AND_LINKED_LIST 1
""",
    # Every line, at every level, goes through fake_log.
    "esp_log.h": r"""
#pragma once
typedef enum {
    ESP_LOG_NONE, ESP_LOG_ERROR, ESP_LOG_WARN, ESP_LOG_INFO, ESP_LOG_DEBUG, ESP_LOG_VERBOSE,
} esp_log_level_t;
void fake_log(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define ESP_LOGE(tag, ...) fake_log(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) fake_log(tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) fake_log(tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) fake_log(tag, __VA_ARGS__)
void esp_log_level_set(const char *tag, esp_log_level_t level);
esp_log_level_t esp_log_level_get(const char *tag);
""",
    "esp_event.h": r"""
#pragma once
#include <stdint.h>
#include "esp_err.h"
typedef const char *esp_event_base_t;
typedef void (*esp_event_handler_t)(void *arg, esp_event_base_t base, int32_t id, void *data);
typedef void *esp_event_handler_instance_t;
extern esp_event_base_t const IP_EVENT;
enum { IP_EVENT_STA_GOT_IP, IP_EVENT_STA_LOST_IP };
esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id, esp_event_handler_t handler,
                                              void *arg, esp_event_handler_instance_t *instance);
""",
    "esp_heap_caps.h": r"""
#pragma once
#include <stdlib.h>
#define MALLOC_CAP_8BIT (1 << 2)
#define MALLOC_CAP_SPIRAM (1 << 10)
#define MALLOC_CAP_INTERNAL (1 << 11)
static inline void *heap_caps_malloc(size_t n, unsigned caps) { (void)caps; return malloc(n); }
static inline void *heap_caps_calloc(size_t k, size_t n, unsigned caps) { (void)caps; return calloc(k, n); }
static inline void heap_caps_free(void *p) { free(p); }
static inline size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return 0; }
static inline size_t heap_caps_get_minimum_free_size(unsigned caps) { (void)caps; return 0; }
""",
    "esp_netif.h": r"""
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef struct esp_netif_obj esp_netif_t;
typedef struct { struct { uint32_t addr; } ip, netmask, gw; } esp_netif_ip_info_t;
static inline esp_netif_t *esp_netif_get_handle_from_ifkey(const char *key) { (void)key; return NULL; }
static inline esp_err_t esp_netif_get_ip_info(esp_netif_t *n, esp_netif_ip_info_t *ip) { (void)n; (void)ip; return -1; }
""",
    "esp_random.h": "#pragma once\n#include <stdint.h>\nstatic inline uint32_t esp_random(void) { return 0x5eed; }\n",
    "esp_timer.h": "#pragma once\n#include <stdint.h>\nextern int64_t fake_us;\n"
                   "static inline int64_t esp_timer_get_time(void) { return fake_us; }\n",
    "esp_crt_bundle.h": "#pragma once\n#include \"esp_err.h\"\nesp_err_t esp_crt_bundle_attach(void *conf);\n",
    # Key names over 15 characters are what the real NVS refuses.
    "nvs.h": r"""
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef uint32_t nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;
typedef struct { size_t used_entries, free_entries, available_entries, total_entries, namespace_count; } nvs_stats_t;
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h);
void nvs_close(nvs_handle_t h);
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len);
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *value);
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key);
esp_err_t nvs_commit(nvs_handle_t h);
esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *out);
esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t value);
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len);
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *value, size_t len);
esp_err_t nvs_get_stats(const char *part, nvs_stats_t *stats);
""",
    "freertos/FreeRTOS.h": r"""
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m))
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
typedef int BaseType_t;
typedef unsigned UBaseType_t;
typedef uint32_t TickType_t;
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
""",
    "freertos/queue.h": r"""
#pragma once
typedef struct fake_queue *QueueHandle_t;
QueueHandle_t xQueueCreateWithCaps(unsigned len, unsigned size, unsigned caps);
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait);
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait);
""",
    "freertos/task.h": r"""
#pragma once
typedef struct fake_task *TaskHandle_t;
typedef void (*TaskFunction_t)(void *arg);
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio,
                                   TaskHandle_t *task, BaseType_t core);
BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                                           UBaseType_t prio, TaskHandle_t *task, BaseType_t core, UBaseType_t caps);
void vTaskDeleteWithCaps(TaskHandle_t task);
void vTaskSuspend(TaskHandle_t task);
TaskHandle_t xTaskGetHandle(const char *name);
void vTaskDelay(TickType_t ticks);
TickType_t xTaskGetTickCount(void);
UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t task);
""",
    "esp_websocket_client.h": r"""
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_event.h"
#include "freertos/FreeRTOS.h"
typedef struct fake_ws *esp_websocket_client_handle_t;
typedef enum {
    WEBSOCKET_EVENT_ANY = -1, WEBSOCKET_EVENT_ERROR = 0, WEBSOCKET_EVENT_CONNECTED, WEBSOCKET_EVENT_DISCONNECTED,
    WEBSOCKET_EVENT_DATA, WEBSOCKET_EVENT_CLOSED,
} esp_websocket_event_id_t;
typedef struct {
    esp_err_t esp_tls_last_esp_err;
    int error_type, esp_ws_handshake_status_code, esp_transport_sock_errno;
} esp_websocket_error_codes_t;
typedef struct {
    const char *data_ptr;
    int data_len;
    bool fin;
    uint8_t op_code;
    int payload_len, payload_offset;
    esp_websocket_error_codes_t error_handle;
} esp_websocket_event_data_t;
typedef struct {
    const char *uri, *task_name;
    int task_stack, task_prio, buffer_size, network_timeout_ms;
    bool disable_auto_reconnect;
    esp_err_t (*crt_bundle_attach)(void *conf);
} esp_websocket_client_config_t;
esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t *config);
esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t client);
esp_err_t esp_websocket_client_set_uri(esp_websocket_client_handle_t client, const char *uri);
esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t client);
esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t client);
int esp_websocket_client_send_text(esp_websocket_client_handle_t client, const char *data, int len, TickType_t timeout);
esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t client, esp_websocket_event_id_t event,
                                        esp_event_handler_t handler, void *arg);
""",
    "esp_transport.h": r"""
#pragma once
#include "esp_err.h"
typedef struct fake_transport *esp_transport_handle_t;
typedef enum {
    WS_TRANSPORT_OPCODES_CONT = 0x00, WS_TRANSPORT_OPCODES_TEXT = 0x01, WS_TRANSPORT_OPCODES_BINARY = 0x02,
    WS_TRANSPORT_OPCODES_CLOSE = 0x08, WS_TRANSPORT_OPCODES_PING = 0x09, WS_TRANSPORT_OPCODES_PONG = 0x0a,
    WS_TRANSPORT_OPCODES_FIN = 0x80, WS_TRANSPORT_OPCODES_NONE = 0x100,
} ws_transport_opcodes_t;
esp_transport_handle_t esp_transport_tcp_init(void);
esp_transport_handle_t esp_transport_ssl_init(void);
void esp_transport_ssl_crt_bundle_attach(esp_transport_handle_t t, esp_err_t (*crt_bundle_attach)(void *conf));
esp_transport_handle_t esp_transport_ws_init(esp_transport_handle_t parent);
void esp_transport_ws_set_path(esp_transport_handle_t t, const char *path);
int esp_transport_connect(esp_transport_handle_t t, const char *host, int port, int timeout_ms);
int esp_transport_read(esp_transport_handle_t t, char *buffer, int len, int timeout_ms);
ws_transport_opcodes_t esp_transport_ws_get_read_opcode(esp_transport_handle_t t);
int esp_transport_ws_send_raw(esp_transport_handle_t t, ws_transport_opcodes_t opcode, const char *b, int len,
                              int timeout_ms);
int esp_transport_close(esp_transport_handle_t t);
esp_err_t esp_transport_destroy(esp_transport_handle_t t);
""",
    "esp_transport_ssl.h": "#pragma once\n#include \"esp_transport.h\"\n",
    "esp_transport_tcp.h": "#pragma once\n#include \"esp_transport.h\"\n",
    "esp_transport_ws.h": "#pragma once\n#include \"esp_transport.h\"\n",
}

# port/ha_port.c (included, for its statics) and src/ha.c against the fakes
# above: a scripted LAN address and Home Assistant Cloud (placeholders), the
# WebSocket client, the probe's transport, NVS and the log, which
# BLE_COMMAND_TESTS reads too.
HA_PORT_FAKES = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ha_port.c"

#define LOCAL "http://192.0.2.10:8123"
#define LOCAL_HOST "192.0.2.10"
#define REMOTE "https://example.ui.nabu.casa"
#define REMOTE_HOST "example.ui.nabu.casa"
#define TOKEN "fake-token-0123"
#define HELLO "{\"type\":\"auth_required\",\"ha_version\":\"2026.10.2\"}"

int64_t fake_us = 1000000;

/* ---- the log: every line is checked for the token and the remote's host ---- */
char logs[1 << 20];
size_t logs_len;
int leaks;
void fake_log(const char *tag, const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    leaks += strstr(line, TOKEN) != NULL || strstr(line, REMOTE_HOST) != NULL;
    int n = snprintf(logs + logs_len, sizeof(logs) - logs_len, "%s: %s\n", tag, line);
    if (n > 0 && logs_len + (size_t)n < sizeof(logs)) logs_len += (size_t)n;
}
static bool seen(const char *text) { return strstr(logs, text) != NULL; }
static struct { const char *tag; esp_log_level_t level; } levels[8];
static int levels_n;
void esp_log_level_set(const char *tag, esp_log_level_t level) {
    for (int i = 0; i < levels_n; i++) {
        if (!strcmp(levels[i].tag, tag)) { levels[i].level = level; return; }
    }
    assert(levels_n < 8);
    levels[levels_n].tag = tag;
    levels[levels_n++].level = level;
}
esp_log_level_t esp_log_level_get(const char *tag) {
    for (int i = 0; i < levels_n; i++) {
        if (!strcmp(levels[i].tag, tag)) return levels[i].level;
    }
    return ESP_LOG_INFO;
}
static bool hosts_quiet(void) {
    return esp_log_level_get("esp-tls") == ESP_LOG_NONE && esp_log_level_get("transport_ws") == ESP_LOG_NONE
           && esp_log_level_get("websocket_client") == ESP_LOG_NONE;
}

esp_event_base_t const IP_EVENT = "IP_EVENT";
esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id, esp_event_handler_t handler,
                                              void *arg, esp_event_handler_instance_t *instance) {
    (void)base; (void)id; (void)handler; (void)arg; (void)instance;
    return ESP_OK;
}
esp_err_t esp_crt_bundle_attach(void *conf) { (void)conf; return ESP_OK; }

/* ---- NVS ---- */
static struct { bool used; char key[16]; char value[1024]; } nvs[16];
static int nvs_slot(const char *key, bool make) {
    assert(strlen(key) <= 15);   /* NVS_KEY_NAME_MAX_SIZE - 1 */
    for (int i = 0; i < 16; i++) {
        if (nvs[i].used && !strcmp(nvs[i].key, key)) return i;
    }
    for (int i = 0; make && i < 16; i++) {
        if (!nvs[i].used) {
            nvs[i].used = true;
            strcpy(nvs[i].key, key);
            return i;
        }
    }
    assert(!make);
    return -1;
}
static void nvs_put(const char *key, const char *value) { strcpy(nvs[nvs_slot(key, true)].value, value); }
static const char *nvs_value(const char *key) { int i = nvs_slot(key, false); return i < 0 ? NULL : nvs[i].value; }
const char *nvs_peek(const char *key) { return nvs_value(key); }
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h) {
    (void)mode;
    assert(!strcmp(ns, "muse_home"));
    *h = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len) {
    (void)h;
    int i = nvs_slot(key, false);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    if (strlen(nvs[i].value) >= *len) return ESP_ERR_INVALID_SIZE;
    strcpy(out, nvs[i].value);
    return ESP_OK;
}
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *value) {
    (void)h;
    assert(strlen(value) < sizeof(nvs[0].value));
    nvs_put(key, value);
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key) {
    (void)h;
    int i = nvs_slot(key, false);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    nvs[i].used = false;
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *out) {
    (void)h; (void)out;
    nvs_slot(key, false);
    return ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t value) {
    (void)h; (void)value;
    nvs_slot(key, true);
    return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len) {
    (void)h; (void)out; (void)len;
    nvs_slot(key, false);
    return ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *value, size_t len) {
    (void)h; (void)value; (void)len;
    nvs_slot(key, true);
    return ESP_OK;
}
esp_err_t nvs_get_stats(const char *part, nvs_stats_t *stats) {
    (void)part;
    memset(stats, 0, sizeof(*stats));
    stats->free_entries = 1000;
    return ESP_OK;
}

/* ---- FreeRTOS: the HA task is this test; the probe's task runs when the test says ---- */
struct fake_queue { unsigned len, size, head, count; unsigned char *buf; };
QueueHandle_t xQueueCreateWithCaps(unsigned len, unsigned size, unsigned caps) {
    (void)caps;
    QueueHandle_t q = calloc(1, sizeof(*q));
    q->len = len;
    q->size = size;
    q->buf = calloc(len, size);
    return q;
}
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait) {
    (void)wait;
    if (q->count == q->len) return pdFALSE;
    memcpy(q->buf + (q->head + q->count) % q->len * q->size, item, q->size);
    q->count++;
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait) {
    (void)wait;
    if (!q->count) return pdFALSE;
    memcpy(item, q->buf + q->head * q->size, q->size);
    q->head = (q->head + 1) % q->len;
    q->count--;
    return pdTRUE;
}
static struct fake_task { int unused; } probe_handle;
static TaskFunction_t probe_fn;   /* created, not run yet */
static uint32_t probe_stack;
static UBaseType_t probe_caps;
static int probes_started, probes_deleted;
static bool hold_probe;
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio,
                                   TaskHandle_t *task, BaseType_t core) {
    (void)fn; (void)stack; (void)arg; (void)prio; (void)task; (void)core;
    assert(!strcmp(name, "muse_ha"));
    return pdPASS;
}
BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                                           UBaseType_t prio, TaskHandle_t *task, BaseType_t core, UBaseType_t caps) {
    (void)arg; (void)prio; (void)core;
    assert(!strcmp(name, "muse_ha_probe") && !probe_fn);
    probe_fn = fn;
    probe_stack = stack;
    probe_caps = caps;
    probes_started++;
    *task = &probe_handle;
    return pdPASS;
}
void vTaskDeleteWithCaps(TaskHandle_t task) {
    assert(task == &probe_handle && !probe_fn);   /* only once it has reported */
    probes_deleted++;
}
void vTaskSuspend(TaskHandle_t task) { assert(task == NULL); }
TaskHandle_t xTaskGetHandle(const char *name) { (void)name; return NULL; }
void vTaskDelay(TickType_t ticks) { (void)ticks; }
TickType_t xTaskGetTickCount(void) { return (TickType_t)(fake_us / 1000); }
UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t task) { (void)task; return 0; }
static void run_probe(void) {
    TaskFunction_t fn = probe_fn;
    probe_fn = NULL;
    fn(NULL);
}

/* ---- the store ---- */
static int store_link = -1, store_via = -1, cards = -1;
void muse_home_store_link(int link, int count, int via) { (void)count; store_link = link; store_via = via; }
void muse_home_store_catalog(ha_catalog_t *cat) { free(cat); }
bool muse_home_store_state(const ha_state_t *st, TickType_t wait) { (void)st; (void)wait; return true; }
void muse_home_store_result(uint32_t tag, bool ok) { (void)tag; (void)ok; }
char store_room[64] = "-";   /* what ha.room handed over last */
void muse_home_store_room(const char *id_or_name) { snprintf(store_room, sizeof(store_room), "%s", id_or_name); }
int muse_home_store_room_cards(void) { return cards; }
esp_err_t muse_home_add_backend(const char *prefix, muse_home_backend_t fn) { (void)prefix; (void)fn; return ESP_OK; }

/* ---- the WebSocket client, and Home Assistant behind it ---- */
static const char *local_url = LOCAL, *local_ws = "ws://" LOCAL_HOST ":8123/api/websocket";
static int local_stack = WS_STACK;
struct fake_ws { char uri[256]; int stack; bool bundle, started; esp_event_handler_t handler; };
static struct fake_ws *ws_cur;
static int ws_made, ws_destroyed, connects_local, connects_remote;
static bool local_up, remote_up, connect_due;
static struct { char text[1024]; uint32_t gen; } outbox[64];
static int out_n;
esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t *config) {
    assert(!ws_cur);   /* never two clients */
    struct fake_ws *c = calloc(1, sizeof(*c));
    strcpy(c->uri, config->uri);
    c->stack = config->task_stack;
    c->bundle = config->crt_bundle_attach != NULL;
    ws_made++;
    return ws_cur = c;
}
esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t client) {
    assert(client == ws_cur && !client->started);   /* its task is gone */
    free(client);
    ws_cur = NULL;
    ws_destroyed++;
    return ESP_OK;
}
esp_err_t esp_websocket_client_set_uri(esp_websocket_client_handle_t client, const char *uri) {
    (void)client; (void)uri;
    abort();   /* it would keep the last URL's port */
}
esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t client, esp_websocket_event_id_t event,
                                        esp_event_handler_t handler, void *arg) {
    (void)event; (void)arg;
    client->handler = handler;
    return ESP_OK;
}
esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t client) {
    assert(client == ws_cur && !client->started);
    client->started = true;
    connect_due = true;
    return ESP_OK;
}
esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t client) {
    assert(client == ws_cur && client->started);
    client->started = false;
    return ESP_OK;
}
int esp_websocket_client_send_text(esp_websocket_client_handle_t client, const char *data, int len,
                                   TickType_t timeout) {
    (void)timeout;
    assert(client == ws_cur && client->started && len < 1024 && out_n < 64);
    memcpy(outbox[out_n].text, data, (size_t)len);
    outbox[out_n].text[len] = '\0';
    outbox[out_n++].gen = s_gen;
    return len;
}
static bool on_remote(void) { return ws_cur && strstr(ws_cur->uri, REMOTE_HOST); }
static void deliver(int id, const char *text) {
    esp_websocket_event_data_t d = { 0 };
    if (text) {
        d.data_ptr = text;
        d.data_len = d.payload_len = (int)strlen(text);
        d.op_code = 1;
        d.fin = true;
    }
    ws_cur->handler(NULL, "WEBSOCKET_EVENTS", id, &d);
}
/* Home Assistant's answer to what the panel sent: a house with one area and nothing to show. */
static void answer(const char *msg) {
    char reply[256];
    const char *p = strstr(msg, "\"id\":");
    unsigned id = p ? (unsigned)strtoul(p + 5, NULL, 10) : 0;
    if (strstr(msg, "\"type\":\"auth\"")) {
        snprintf(reply, sizeof(reply), "%s", strstr(msg, "\"access_token\":\"" TOKEN "\"")
                 ? "{\"type\":\"auth_ok\",\"ha_version\":\"2026.10.2\"}" : "{\"type\":\"auth_invalid\"}");
    } else if (strstr(msg, "\"type\":\"get_config\"")) {
        snprintf(reply, sizeof(reply), "{\"id\":%u,\"type\":\"result\",\"success\":true,"
                 "\"result\":{\"state\":\"RUNNING\",\"unit_system\":{\"temperature\":\"C\"}}}", id);
    } else if (strstr(msg, "\"type\":\"config/area_registry/list\"")) {
        snprintf(reply, sizeof(reply), "{\"id\":%u,\"type\":\"result\",\"success\":true,"
                 "\"result\":[{\"area_id\":\"reception\",\"name\":\"Reception\",\"floor_id\":null}]}", id);
    } else if (strstr(msg, "\"type\":\"config/entity_registry/list_for_display\"")) {
        snprintf(reply, sizeof(reply), "{\"id\":%u,\"type\":\"result\",\"success\":true,"
                 "\"result\":{\"entities\":[]}}", id);
    } else if (strstr(msg, "\"type\":\"ping\"")) {
        snprintf(reply, sizeof(reply), "{\"id\":%u,\"type\":\"pong\"}", id);
    } else {
        snprintf(reply, sizeof(reply), "{\"id\":%u,\"type\":\"result\",\"success\":true,\"result\":[]}", id);
    }
    deliver(WEBSOCKET_EVENT_DATA, reply);
}
/* What the client's task and Home Assistant do next, then the HA task's queue, until nothing's left. */
static void pump(void) {
    for (int round = 0; round < 1000; round++) {
        bool busy = false;
        if (connect_due && ws_cur && ws_cur->started) {
            connect_due = false;
            busy = true;
            if (on_remote()) {
                assert(!strncmp(ws_cur->uri, "wss://", 6) && ws_cur->stack == WS_STACK_TLS && ws_cur->bundle);
                connects_remote++;
            } else {
                assert(!strcmp(ws_cur->uri, local_ws) && ws_cur->stack == local_stack);
                connects_local++;
            }
            if (on_remote() ? remote_up : local_up) {
                deliver(WEBSOCKET_EVENT_CONNECTED, NULL);
                deliver(WEBSOCKET_EVENT_DATA, HELLO);
            } else {
                ws_cur->started = false;   /* refused: the client's task ends */
                deliver(WEBSOCKET_EVENT_DISCONNECTED, NULL);
            }
        }
        ev_t ev;
        while (xQueueReceive(s_q, &ev, 0) == pdTRUE) {
            handle(&ev);
            busy = true;
        }
        for (int i = 0; i < out_n; i++) {
            if (outbox[i].gen == s_gen && ws_cur && ws_cur->started) answer(outbox[i].text);
            busy = true;
        }
        out_n = 0;
        if (!busy) return;
    }
    abort();
}
/* The HA task's loop, on a virtual clock. */
static void run_for(uint32_t ms) {
    for (uint32_t t = 0; t < ms; t += HA_TICK_MS) {
        fake_us += HA_TICK_MS * 1000;
        pump();
        if (probe_fn && !hold_probe) run_probe();
        probe_collect();
        ha_tick();
        pump();
    }
}

/* ---- the probe's transport: the LAN address answers while local_up, with probe_reply ---- */
struct fake_transport {
    bool tls, bundle;
    struct fake_transport *parent;
    char path[64];
    ws_transport_opcodes_t opcode;
};
static int transports, transports_freed, probe_closes, probe_sends;
static char probe_host[64], probe_path[64];
static int probe_port;
static bool probe_tls, probe_bundle;
static const char *probe_reply = HELLO;
esp_transport_handle_t esp_transport_tcp_init(void) { transports++; return calloc(1, sizeof(struct fake_transport)); }
esp_transport_handle_t esp_transport_ssl_init(void) {
    esp_transport_handle_t t = esp_transport_tcp_init();
    t->tls = true;
    return t;
}
void esp_transport_ssl_crt_bundle_attach(esp_transport_handle_t t, esp_err_t (*crt_bundle_attach)(void *conf)) {
    t->bundle = crt_bundle_attach != NULL;
}
esp_transport_handle_t esp_transport_ws_init(esp_transport_handle_t parent) {
    esp_transport_handle_t t = esp_transport_tcp_init();
    t->parent = parent;
    return t;
}
void esp_transport_ws_set_path(esp_transport_handle_t t, const char *path) {
    snprintf(t->path, sizeof(t->path), "%s", path);
}
int esp_transport_connect(esp_transport_handle_t t, const char *host, int port, int timeout_ms) {
    assert(t->parent && timeout_ms <= 5000);
    snprintf(probe_host, sizeof(probe_host), "%s", host);
    snprintf(probe_path, sizeof(probe_path), "%s", t->path);
    probe_port = port;
    probe_tls = t->parent->tls;
    probe_bundle = t->parent->bundle;
    return local_up && !strcmp(host, LOCAL_HOST) && port == 8123 ? 0 : -1;
}
int esp_transport_read(esp_transport_handle_t t, char *buffer, int len, int timeout_ms) {
    (void)timeout_ms;
    int n = (int)strlen(probe_reply) < len ? (int)strlen(probe_reply) : len;
    memcpy(buffer, probe_reply, (size_t)n);
    t->opcode = WS_TRANSPORT_OPCODES_TEXT;
    return n;
}
ws_transport_opcodes_t esp_transport_ws_get_read_opcode(esp_transport_handle_t t) { return t->opcode; }
int esp_transport_ws_send_raw(esp_transport_handle_t t, ws_transport_opcodes_t opcode, const char *b, int len,
                              int timeout_ms) {
    (void)t; (void)b; (void)timeout_ms;
    if (opcode == (WS_TRANSPORT_OPCODES_CLOSE | WS_TRANSPORT_OPCODES_FIN) && len == 0) probe_closes++;
    else probe_sends++;
    return 0;
}
int esp_transport_close(esp_transport_handle_t t) { (void)t; return 0; }
esp_err_t esp_transport_destroy(esp_transport_handle_t t) { free(t); transports_freed++; return ESP_OK; }
"""

# HomeAssistantFailover's cases, on HA_PORT_FAKES.
HA_PORT_CASES = r"""
/* ---- the cases ---- */
static const char *command(const char *cmd, const char *value) {
    static char res[48];   /* muse_ble.c's room for it */
    assert(muse_home_command(cmd, value, res, sizeof(res)));
    assert(!strstr(res, "nabu") && !strstr(res, "example"));
    return res;
}
static const char *status(void) {
    static char json[384];
    muse_home_ha_status_json(json, sizeof(json), true);
    assert(!strstr(json, "nabu") && !strstr(json, "example"));
    return json;
}
static void start(const char *remote) {
    nvs_put("ha_url", local_url);
    nvs_put("ha_token", TOKEN);
    if (remote) nvs_put("ha_url_remote", remote);
    ha_port_start();
    apply_settings();
}

/* ha.remote takes only what ha.c would use, answers without it, and ha.forget erases it. */
static void remote_command(void) {
    static const char *const refused[] = {
        "http://example.ui.nabu.casa", "ws://example.ui.nabu.casa", "example.ui.nabu.casa", "https://", "wss://",
        "HTTPS://example.ui.nabu.casa", "ftp://example.ui.nabu.casa",
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        assert(!strcmp(command("ha.remote", refused[i]), "error: not an https or wss URL"));
        assert(!nvs_value("ha_url_remote"));
    }
    char longest[URL_MAX + 1];
    snprintf(longest, sizeof(longest), "%s/%0*d", REMOTE, (int)(URL_MAX - strlen(REMOTE) - 1), 0);
    assert(strlen(longest) == URL_MAX && !strcmp(command("ha.remote", longest), "error: URL too long"));
    longest[URL_MAX - 1] = '\0';
    assert(!strcmp(command("ha.remote", longest), "ok: ha.connect applies it"));
    assert(!strcmp(command("ha.remote", REMOTE), "ok: ha.connect applies it"));
    assert(!strcmp(nvs_value("ha_url_remote"), REMOTE));
    assert(!strcmp(command("ha.remote", "wss://example.ui.nabu.casa/api/websocket"), "ok: ha.connect applies it"));
    assert(!strcmp(command("ha.remote", ""), "ok: ha.connect applies it") && !strcmp(nvs_value("ha_url_remote"), ""));
    assert(!strcmp(command("ha.remote", NULL), "ok: ha.connect applies it"));
    nvs_put("ha_url", LOCAL);
    nvs_put("ha_token", TOKEN);
    nvs_put("ha_room", "reception");
    nvs_put("ha_url_remote", REMOTE);
    s_q = xQueueCreateWithCaps(4, sizeof(ev_t), 0);
    assert(!strcmp(command("ha.forget", ""), "ok"));
    assert(!nvs_value("ha_url") && !nvs_value("ha_token") && !nvs_value("ha_room") && !nvs_value("ha_url_remote"));
}

/* No key: the Kconfig seed; a key wins, even empty; a plain http:// one is ignored. Host logs are quiet only while
 * there's a remote. */
static void remote_setting(void) {
    esp_log_level_set("esp-tls", ESP_LOG_WARN);   /* someone else's level, put back after */
    start(NULL);
    assert(ha_has_remote() && hosts_quiet() && store_via == MODEL_VIA_LOCAL);
    assert(strstr(status(), "\"remote\":true,\"via\":\"local\""));
    nvs_put("ha_url_remote", "");
    ha_stop();
    apply_settings();
    assert(!ha_has_remote() && store_via == MODEL_VIA_NONE && strstr(status(), "\"remote\":false,\"via\":\"local\""));
    assert(esp_log_level_get("esp-tls") == ESP_LOG_WARN && esp_log_level_get("transport_ws") == ESP_LOG_INFO);
    nvs_put("ha_url_remote", "http://example.ui.nabu.casa");
    ha_stop();
    apply_settings();
    assert(!ha_has_remote() && !hosts_quiet() && seen("the remote URL is not https:// or wss://: no remote"));
}

/* Local refused twice: Home Assistant Cloud. Something else answering at the LAN address is no; Home Assistant is,
 * and the panel goes back there. One client at a time. */
static void failover(void) {
    start(REMOTE);
    remote_up = true;
    net_up();
    run_for(20000);
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_REMOTE && connects_local == 2 && connects_remote == 1);
    assert(store_link == MODEL_LINK_ONLINE && store_via == MODEL_VIA_REMOTE && hosts_quiet());
    assert(strstr(status(), "\"state\":\"online\"") && strstr(status(), "\"remote\":true,\"via\":\"remote\""));
    assert(seen("auth ok (HA 2026.10.2) via remote") && ws_made == 2 && ws_destroyed == 1 && !probes_started);
    local_up = true;
    probe_reply = "{\"message\":\"not Home Assistant\"}";
    run_for(80000);   /* the first round: 1 min (+-20 %) after going online */
    assert(probes_started == 1 && probes_deleted == 1 && ha_endpoint() == HA_EP_REMOTE);
    probe_reply = HELLO;
    run_for(150000);   /* the next, 2 min (+-20 %) after it */
    assert(probes_started == 2 && probes_deleted == 2);
    assert(probe_stack == PROBE_STACK && (probe_caps & MALLOC_CAP_SPIRAM) && !probe_tls);
    assert(!strcmp(probe_host, LOCAL_HOST) && probe_port == 8123 && !strcmp(probe_path, "/api/websocket"));
    assert(probe_closes == 2 && !probe_sends && transports == transports_freed);   /* nothing sent: no token */
    assert(seen("local answers again: back to local") && ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_LOCAL);
    assert(store_via == MODEL_VIA_LOCAL && strstr(status(), "\"via\":\"local\"") && ws_made == 3 && ws_destroyed == 2);
}

/* An https:// LAN address: the same scheme as the remote, a client of its own all the same; the probe over TLS. */
static void failover_tls_local(void) {
    local_url = "https://" LOCAL_HOST ":8123";
    local_ws = "wss://" LOCAL_HOST ":8123/api/websocket";
    local_stack = WS_STACK_TLS;
    start(REMOTE);
    remote_up = true;
    net_up();
    run_for(20000);
    assert(ha_endpoint() == HA_EP_REMOTE && connects_local == 2 && connects_remote == 1 && ws_made == 2);
    local_up = true;
    run_for(80000);
    assert(probes_started == 1 && probe_tls && probe_bundle && probe_stack == PROBE_STACK_TLS && probe_port == 8123);
    assert(ha_endpoint() == HA_EP_LOCAL && connects_local == 3 && ws_made == 3 && ws_destroyed == 2);
}

/* A probe that outlives ha.c's 20 s holds the next one back, and its late answer changes nothing. */
static void one_probe_at_a_time(void) {
    start(REMOTE);
    remote_up = true;
    net_up();
    run_for(20000);
    assert(ha_endpoint() == HA_EP_REMOTE);
    local_up = hold_probe = true;
    run_for(100000);
    assert(probes_started == 1 && probe_fn && seen("no answer from the probe"));
    assert(ws_probe(NULL, "ws://" LOCAL_HOST ":8123/api/websocket") < 0);
    run_probe();   /* "HA answered", too late */
    run_for(10000);
    assert(probes_deleted == 1 && ha_endpoint() == HA_EP_REMOTE && !seen("back to local"));
    hold_probe = false;
    run_for(150000);   /* the next round, 2 min (+-20 %) after that one */
    assert(probes_started == 2 && probes_deleted == 2 && ha_endpoint() == HA_EP_LOCAL);
}

/* A probe that has reported leaves nothing behind for the next one: until that one has run, the HA task neither
 * deletes its task, which is still connecting, nor hands ha.c the last probe's answer. */
static void each_probe_answers_for_itself(void) {
    start(REMOTE);
    remote_up = true;
    net_up();
    run_for(20000);
    assert(ha_endpoint() == HA_EP_REMOTE);
    local_up = true;
    probe_reply = "{\"message\":\"not Home Assistant\"}";
    run_for(80000);   /* the first round's "no", handed over */
    assert(probes_started == 1 && probes_deleted == 1 && s_probe.done && !s_probe.answered);
    hold_probe = true;
    probe_reply = HELLO;
    for (int t = 0; probes_started < 2 && t < 200000; t += HA_TICK_MS) run_for(HA_TICK_MS);
    assert(probes_started == 2 && probe_fn);
    run_for(10000);   /* within ha.c's 20 s */
    assert(probes_deleted == 1 && probe_fn && ha_endpoint() == HA_EP_REMOTE && !seen("back to local"));
    run_probe();
    run_for(10000);
    assert(probes_deleted == 2 && seen("local answers again: back to local") && ha_endpoint() == HA_EP_LOCAL);
}

/* ha.url takes an http(s) or ws(s) URL only, never Home Assistant Cloud's (that's ha.remote's); the @ha line shows the
 * URL as the setup commands' log does; and a Cloud host seeded as the local URL quiets the host logs as a remote
 * does. */
static void local_url_command(void) {
    static const char *const refused[] = {
        "192.0.2.10:8123", "DUMMYwifiPW99", "u:Passw0rd@192.0.2.10:8123", "ftp://192.0.2.10", "http://", "wss://",
        "HTTP://192.0.2.10:8123", "http://u:Passw0rd@192.0.2.10:8123", "http://192.0.2.10:8123/?token=x",
        "http://192.0.2.10:99999", "http://192.0.2.10:8123 x",
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        assert(!strcmp(command("ha.url", refused[i]), "error: not an http(s) or ws(s) URL"));
        assert(!nvs_value("ha_url"));
    }
    assert(!strcmp(command("ha.url", "http://192.0.2.10:8123/mgst_DUMMYSECRET0123456789"),
                   "error: looks like a secret"));
    assert(!nvs_value("ha_url"));
    static const char *const cloud[] = {
        REMOTE, "http://example.ui.nabu.casa:8123", "wss://u:p@example.ui.NABU.CASA./api/websocket",
        "https://example.ui.nabu.casa?x=1",
    };
    for (size_t i = 0; i < sizeof(cloud) / sizeof(cloud[0]); i++) {
        assert(!strcmp(command("ha.url", cloud[i]), "error: Home Assistant Cloud: use ha.remote"));
        assert(!nvs_value("ha_url"));
    }
    assert(!strcmp(command("ha.url", "https://nabu.casa.example.org"), "ok: ha.connect applies it"));
    assert(!strcmp(command("ha.url", LOCAL), "ok: ha.connect applies it") && !strcmp(nvs_value("ha_url"), LOCAL));
    assert(!strcmp(command("ha.url", ""), "ok: ha.connect applies it") && !strcmp(nvs_value("ha_url"), ""));
    local_url = "http://u:Passw0rd@100.64.0.1:8123";
    start(NULL);
    assert(strstr(status(), "\"url\":\"http://100.x.y.z:8123\"") && !strstr(status(), "Passw0rd"));
    nvs_put("ha_url_remote", "");
    nvs_put("ha_url", REMOTE);
    ha_stop();
    apply_settings();
    assert(!ha_has_remote() && hosts_quiet());
    nvs_put("ha_url", LOCAL);
    ha_stop();
    apply_settings();
    assert(!hosts_quiet());
    /* As quiet for any local URL the log masks: a tailnet address or MagicDNS name, or a numeric host lwIP may read as
     * one. */
    static const char *const masked[] = {
        "http://100.64.0.1:8123", "http://panel.tailnet-abc.ts.net:8123", "http://1681915905:8123",
        "ws://[fd7a:115c:a1e0::1]:8123",
    };
    for (size_t i = 0; i < sizeof(masked) / sizeof(masked[0]); i++) {
        nvs_put("ha_url", masked[i]);
        ha_stop();
        apply_settings();
        assert(hosts_quiet());
    }
    nvs_put("ha_url", LOCAL);
    ha_stop();
    apply_settings();
    assert(!hosts_quiet());
}

/* The console's @ha line at its longest. */
static void longest_status(void) {
    s_info.st = HA_AUTH_FAILED;
    s_info.areas = HA_AREAS_MAX;
    s_info.ents = HA_ENTITIES_MAX;
    s_info.ep = HA_EP_TAILNET;
    memset(s_info.version, '9', sizeof(s_info.version) - 1);
    memset(s_info.room, 'r', sizeof(s_info.room) - 1);
    memset(s_info.url, 'u', sizeof(s_info.url) - 1);
    cards = MODEL_ENTITY_MAX;
    char json[1024];
    printf("%d\n", muse_home_ha_status_json(json, sizeof(json), true));
}

int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: remote_command(); break;
    case 1: remote_setting(); break;
    case 2: failover(); break;
    case 3: one_probe_at_a_time(); break;
    case 4: longest_status(); break;
    case 5: failover_tls_local(); break;
    case 6: each_probe_answers_for_itself(); break;
    case 7: local_url_command(); break;
    default: return 2;
    }
    assert(!leaks);   /* neither the token nor the remote's host in any log line */
    return 0;
}
"""
HA_PORT_TESTS = HA_PORT_FAKES + HA_PORT_CASES


# muse_ble.c's world for BLE_COMMAND_TESTS: NimBLE's types and the calls it
# makes, the app's description and Mbed TLS's wipe; the rest is
# PORT_FAKE_HEADERS', so it logs through HA_PORT_FAKES' fake_log.
BLE_FAKE_HEADERS = {
    "lvgl.h": FAKE_HEADERS["lvgl.h"],
    "esp_err.h": PORT_FAKE_HEADERS["esp_err.h"],
    # sdkconfig.h through esp_log.h, as on the device.
    "esp_log.h": PORT_FAKE_HEADERS["esp_log.h"].replace("#pragma once\n", '#pragma once\n#include "sdkconfig.h"\n', 1),
    "esp_random.h": PORT_FAKE_HEADERS["esp_random.h"],
    "freertos/FreeRTOS.h": PORT_FAKE_HEADERS["freertos/FreeRTOS.h"],
    "freertos/queue.h": PORT_FAKE_HEADERS["freertos/queue.h"],
    "sdkconfig.h": "#pragma once\n#define CONFIG_MUSE_HOME_PANEL 1\n#define CONFIG_MUSE_HOME_HA 1\n",
    "esp_app_desc.h": "#pragma once\ntypedef struct { char version[32]; } esp_app_desc_t;\n"
                      "const esp_app_desc_t *esp_app_get_description(void);\n",
    "mbedtls/platform_util.h": "#pragma once\n#include <stddef.h>\n"
                               "void mbedtls_platform_zeroize(void *buf, size_t len);\n",
    "host/ble_store.h": "#pragma once\n",
    "host/ble_hs.h": r"""
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct { uint8_t type; } ble_uuid_t;
typedef struct { ble_uuid_t u; uint8_t value[16]; } ble_uuid128_t;
#define BLE_UUID_TYPE_128 128
#define BLE_UUID128_INIT(...) { .u = { .type = BLE_UUID_TYPE_128 }, .value = { __VA_ARGS__ } }
typedef struct { uint8_t type; uint8_t val[6]; } ble_addr_t;
struct os_mbuf { uint16_t om_len; uint8_t om_data[1024]; };
struct os_mbuf *ble_hs_mbuf_from_flat(const void *buf, uint16_t len);
int ble_hs_mbuf_to_flat(const struct os_mbuf *om, void *flat, uint16_t max_len, uint16_t *out_copy_len);
int os_mbuf_append(struct os_mbuf *om, const void *data, uint16_t len);
int ble_gatts_notify_custom(uint16_t conn_handle, uint16_t att_handle, struct os_mbuf *om);
#define BLE_HS_CONN_HANDLE_NONE 0xffff
#define BLE_HS_EMSGSIZE 4
#define BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN 0x0d
#define BLE_ATT_ERR_UNLIKELY 0x0e
#define BLE_ATT_ERR_INSUFFICIENT_RES 0x11
#define BLE_ATT_ERR_VALUE_NOT_ALLOWED 0x13
#define BLE_GATT_ACCESS_OP_READ_CHR 0
#define BLE_GATT_ACCESS_OP_WRITE_CHR 1
struct ble_gatt_access_ctxt { uint8_t op; struct os_mbuf *om; };
typedef int ble_gatt_access_fn(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt,
                               void *arg);
#define BLE_GATT_CHR_F_READ 0x0002
#define BLE_GATT_CHR_F_WRITE 0x0008
#define BLE_GATT_CHR_F_NOTIFY 0x0010
#define BLE_GATT_CHR_F_READ_ENC 0x0200
#define BLE_GATT_CHR_F_READ_AUTHEN 0x0400
#define BLE_GATT_CHR_F_WRITE_ENC 0x1000
#define BLE_GATT_CHR_F_WRITE_AUTHEN 0x2000
struct ble_gatt_chr_def {
    const ble_uuid_t *uuid;
    ble_gatt_access_fn *access_cb;
    uint16_t flags;
    uint16_t *val_handle;
};
#define BLE_GATT_SVC_TYPE_PRIMARY 1
struct ble_gatt_svc_def { uint8_t type; const ble_uuid_t *uuid; const struct ble_gatt_chr_def *characteristics; };
struct ble_store_status_event;
int ble_store_util_status_rr(struct ble_store_status_event *event, void *arg);
#define BLE_SM_IO_CAP_DISP_ONLY 0
#define BLE_SM_PAIR_KEY_DIST_ENC 0x01
#define BLE_SM_PAIR_KEY_DIST_ID 0x02
struct ble_hs_cfg {
    int (*store_status_cb)(struct ble_store_status_event *event, void *arg);
    uint8_t sm_io_cap;
    unsigned sm_bonding : 1, sm_mitm : 1, sm_sc : 1;
    uint8_t sm_our_key_dist, sm_their_key_dist;
};
extern struct ble_hs_cfg ble_hs_cfg;
#define BLE_SM_IOACT_DISP 2
struct ble_sm_io { uint8_t action; uint32_t passkey; };
int ble_sm_inject_io(uint16_t conn_handle, struct ble_sm_io *pkey);
struct ble_gap_conn_desc { struct { unsigned encrypted : 1, authenticated : 1; } sec_state; ble_addr_t peer_id_addr; };
int ble_gap_conn_find(uint16_t handle, struct ble_gap_conn_desc *out_desc);
int ble_store_util_delete_peer(const ble_addr_t *peer_id_addr);
int ble_gap_terminate(uint16_t conn_handle, uint8_t hci_reason);
int ble_store_clear(void);
#define BLE_ERR_REM_USER_CONN_TERM 0x13
#define BLE_GAP_REPEAT_PAIRING_RETRY 1
enum { BLE_GAP_EVENT_CONNECT, BLE_GAP_EVENT_DISCONNECT, BLE_GAP_EVENT_PASSKEY_ACTION, BLE_GAP_EVENT_ENC_CHANGE,
       BLE_GAP_EVENT_REPEAT_PAIRING, BLE_GAP_EVENT_SUBSCRIBE };
struct ble_gap_event {
    uint8_t type;
    union {
        struct { int status; uint16_t conn_handle; } connect;
        struct { struct { uint8_t action; } params; uint16_t conn_handle; } passkey;
        struct { int status; uint16_t conn_handle; } enc_change;
        struct { uint16_t conn_handle; } repeat_pairing;
        struct {
            uint16_t conn_handle;
            uint16_t attr_handle;
            uint8_t reason;
            uint8_t prev_notify : 1, cur_notify : 1, prev_indicate : 1, cur_indicate : 1;
        } subscribe;
    };
};
""",
}

# muse_home_clock.c for BLE_COMMAND_TESTS: muse_home_clock_command() as it is,
# and stubs for the SNTP side it never calls.
CLOCK_COMMAND_ONLY = r"""
#include <stdlib.h>
#include "muse_home_clock.c"

size_t esp_netif_get_nr_of_ifs(void) { abort(); }
esp_netif_t *esp_netif_get_handle_from_ifkey(const char *key) { (void)key; abort(); }
esp_err_t esp_netif_get_ip_info(esp_netif_t *n, esp_netif_ip_info_t *ip) { (void)n; (void)ip; abort(); }
esp_err_t esp_netif_sntp_init(const esp_sntp_config_t *config) { (void)config; abort(); }
esp_err_t esp_netif_sntp_start(void) { abort(); }
const char *esp_sntp_getservername(uint8_t idx) { (void)idx; abort(); }
const ip_addr_t *esp_sntp_getserver(uint8_t idx) { (void)idx; abort(); }
void esp_sntp_setservername(uint8_t idx, const char *server) { (void)idx; (void)server; abort(); }
uint8_t esp_sntp_getreachability(uint8_t idx) { (void)idx; abort(); }
void sntp_set_sync_mode(sntp_sync_mode_t sync_mode) { (void)sync_mode; abort(); }
esp_err_t esp_netif_tcpip_exec(esp_netif_callback_fn fn, void *ctx) { (void)fn; (void)ctx; abort(); }
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out) {
    (void)args; (void)out;
    abort();
}
esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t period_us) { (void)t; (void)period_us; abort(); }
esp_err_t esp_timer_restart(esp_timer_handle_t t, uint64_t timeout_us) { (void)t; (void)timeout_us; abort(); }
int64_t esp_timer_get_time(void) { abort(); }
"""

# muse_ble.c (included, for s_last, one_line() and on_access()) with the
# dispatchers run_command() calls linked in as they are: port/ha_port.c's
# muse_home_command() on HA_PORT_FAKES, and muse_home_clock.c's
# muse_home_clock_command(). Only what neither touches is a stub here:
# settings, Wi-Fi, Link, Muse's chat, the voice and NimBLE.
BLE_COMMAND_TESTS = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* on_access()'s buffer: junk when it's made, and checked for zeros when it's freed. */
static void *fake_malloc(size_t n);
static void fake_free(void *p);
#define malloc(n) fake_malloc(n)
#define free(p) fake_free(p)
#include "muse_ble.c"
#undef malloc
#undef free
#if !CONFIG_MUSE_HOME_HA || !CONFIG_MUSE_HOME_PANEL
#error "run_command() has to call both dispatchers"
#endif

#define TOKEN "fake-token-0123"                 /* HA_PORT_FAKES' fake_log counts the lines holding it */
#define REMOTE "https://example.ui.nabu.casa"   /* or this host */
#define SDK "mgst_DUMMYSECRET0123456789"
#define SDK48 "mgst_DUMMYdummyDUMMYdummy0123456789-_DUMMYdummy0"   /* an SDK token's length */
#define TSKEY "tskey-auth-kDUMMY1CNTRL-DUMMYdummy0123456789DUMMY"
#define HA_JWT "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJEVU1NWSJ9.DUMMYsignatureDUMMYsignature012345678"
#define BARE "DUMMYa1b2C3d4E5f6G7h8I9j0"                  /* a token with no prefix: 25, capitals, small, digits */
#define HEX40 "0123456789abcdef0123456789abcdef01234567"
#define PASS "Sunset2024!beach"
#define UNKNOWN "error: unknown command or bad value"
#define UNKNOWN_HA "error: unknown ha command"
#define SSID_COMMAND "error: SSID holds a setup command"
#define SSID_CONTROL "error: SSID holds a control character"
#define SDK_TOKEN_COMMAND @SDK_TOKEN_COMMAND@   /* what the console's hook takes before run_command() */

extern char logs[];
extern size_t logs_len;
extern int leaks;
extern char store_room[];
const char *nvs_peek(const char *key);

static void *alloc_at;
static size_t alloc_len;
static int wiped_frees;
static void *fake_malloc(size_t n) {
    assert(!alloc_at);
    alloc_at = malloc(n);
    alloc_len = n;
    memset(alloc_at, 0xa5, n);
    return alloc_at;
}
static void fake_free(void *p) {
    assert(p && p == alloc_at);
    for (size_t i = 0; i < alloc_len; i++) {
        if (((unsigned char *)p)[i]) {
            printf("byte %zu of %zu not wiped\n", i, alloc_len);
            abort();
        }
    }
    wiped_frees++;
    alloc_at = NULL;
    free(p);
}

/* ---- what the dispatchers never touch ---- */
static char ssid_set[MUSE_SSID_MAX + 1] = "-", forgot[MUSE_SSID_MAX + 1], host_set[MUSE_HOST_MAX + 1];
static char vm_set[MUSE_VM_MAX + 1];
static int volume_set = -1;
void muse_settings_set_wifi_on(bool on) { (void)on; }
void muse_settings_set_wifi(const char *ssid, const char *pass) {
    (void)pass;
    snprintf(ssid_set, sizeof(ssid_set), "%s", ssid);
}
void muse_wifi_forget(const char *ssid) { snprintf(forgot, sizeof(forgot), "%s", ssid); }
/* As muse_settings.c's, which take only what the checks take. */
bool muse_settings_set_hatch_host(const char *host) {
    assert(!muse_home_hatch_host_error(host));
    snprintf(host_set, sizeof(host_set), "%s", host);
    return true;
}
bool muse_settings_set_hatch_vm(const char *vm) {
    assert(!muse_home_hatch_vm_error(vm));
    snprintf(vm_set, sizeof(vm_set), "%s", vm);
    return true;
}
esp_err_t muse_settings_set_hatch_token(const char *token, bool append) { (void)token; (void)append; return ESP_OK; }
void muse_hatch_test(void) {}
void muse_voice_request_loopback(void) {}
void muse_settings_set_volume(int pct) { volume_set = pct; }
void muse_settings_set_speaker_on(bool on) { (void)on; }
void muse_settings_set_mic_gain(int db) { (void)db; }
void muse_settings_set_brightness(int pct) { (void)pct; }
void muse_settings_set_sleep_s(int secs) { (void)secs; }
void muse_state_poke(void) {}
void muse_wifi_status(muse_wifi_status_t *out) { memset(out, 0, sizeof(*out)); }
void muse_hatch_status(muse_hatch_status_t *out) { memset(out, 0, sizeof(*out)); }
muse_power_t muse_state_power(void) { return (muse_power_t){ .battery_pct = -1 }; }
void muse_settings_hatch_host(char out[MUSE_HOST_MAX + 1]) { snprintf(out, MUSE_HOST_MAX + 1, "%s", host_set); }
void muse_settings_hatch_vm(char out[MUSE_VM_MAX + 1]) { snprintf(out, MUSE_VM_MAX + 1, "%s", vm_set); }
bool muse_settings_wifi_on(void) { return true; }
size_t muse_settings_hatch_token_len(void) { return 0; }
const char *muse_hatch_state_name(muse_hatch_state_t state) { (void)state; return "not_set"; }
bool muse_link_hatch_linked(void) { return true; }
muse_link_state_t muse_link_state(void) { return MUSE_LINK_ONLINE; }
const char *muse_link_state_name(muse_link_state_t state) { (void)state; return "online"; }
int muse_settings_volume(void) { return 50; }
bool muse_settings_speaker_on(void) { return true; }
int muse_settings_mic_gain(void) { return 24; }
int muse_settings_brightness(void) { return 80; }
int muse_settings_sleep_s(void) { return 0; }
bool muse_settings_ble_on(void) { return true; }
bool muse_link_ble_started(void) { return true; }
void muse_link_ble_apply(void) {}
const esp_app_desc_t *esp_app_get_description(void) {
    static const esp_app_desc_t desc = { .version = "test" };
    return &desc;
}
void mbedtls_platform_zeroize(void *buf, size_t len) { memset(buf, 0, len); }

/* ---- NimBLE: a write's mbuf, the STATUS read and the notifications ---- */
struct ble_hs_cfg ble_hs_cfg;
void ble_store_config_init(void) {}
int ble_store_util_status_rr(struct ble_store_status_event *event, void *arg) { (void)event; (void)arg; return 0; }
int ble_sm_inject_io(uint16_t conn_handle, struct ble_sm_io *pkey) { (void)conn_handle; (void)pkey; return 0; }
static bool link_authenticated;   /* encrypted either way */
int ble_gap_conn_find(uint16_t handle, struct ble_gap_conn_desc *out_desc) {
    (void)handle;
    memset(out_desc, 0, sizeof(*out_desc));
    out_desc->sec_state.encrypted = 1;
    out_desc->sec_state.authenticated = link_authenticated;
    return 0;
}
int ble_store_util_delete_peer(const ble_addr_t *peer_id_addr) { (void)peer_id_addr; return 0; }
int ble_gap_terminate(uint16_t conn_handle, uint8_t hci_reason) { (void)conn_handle; (void)hci_reason; return 0; }
int ble_store_clear(void) { return 0; }
struct os_mbuf *ble_hs_mbuf_from_flat(const void *buf, uint16_t len) {
    struct os_mbuf *om = calloc(1, sizeof(*om));
    assert(om && len <= sizeof(om->om_data));
    memcpy(om->om_data, buf, len);
    om->om_len = len;
    return om;
}
/* As NimBLE's: what fits is copied, and anything longer is an error. */
int ble_hs_mbuf_to_flat(const struct os_mbuf *om, void *flat, uint16_t max_len, uint16_t *out_copy_len) {
    uint16_t n = om->om_len <= max_len ? om->om_len : max_len;
    memcpy(flat, om->om_data, n);
    if (out_copy_len) *out_copy_len = n;
    return om->om_len > max_len ? BLE_HS_EMSGSIZE : 0;
}
int os_mbuf_append(struct os_mbuf *om, const void *data, uint16_t len) {
    if (om->om_len + len > (int)sizeof(om->om_data)) return -1;
    memcpy(om->om_data + om->om_len, data, len);
    om->om_len = (uint16_t)(om->om_len + len);
    return 0;
}
static char notified[128];
static int notifies;
int ble_gatts_notify_custom(uint16_t conn_handle, uint16_t att_handle, struct os_mbuf *om) {
    (void)conn_handle; (void)att_handle;
    snprintf(notified, sizeof(notified), "%.*s", (int)om->om_len, (const char *)om->om_data);
    notifies++;
    free(om);
    return 0;
}

/* ---- the checks ---- */
/* Any piece of a secret a line held. */
static const char *const LEFT[] = {
    "fake-token", "token-0123", "example", "DUMMYSECRET", "Sunset", "beach", "abcd1234", "hunter2", "Passw0rd",
    "DUMMYwifiPW", "pa/ss", "tskey", "DUMMYdummy", "CNTRL", "eyJ", "a1b2C3", "89abcdef01", "DUMMYpass", "iloveyou",
    "password1",
};
static void nothing_left(const char *what) {
    char status[512], shown[512];
    muse_ble_status_json(status, sizeof(status));
    for (size_t i = 0; i < sizeof(LEFT) / sizeof(LEFT[0]); i++) {
        if (strstr(logs, LEFT[i]) || strstr(s_last, LEFT[i]) || strstr(notified, LEFT[i]) || strstr(status, LEFT[i])) {
            printf("%s left \"%s\": log \"%s\", kept \"%s\", notified \"%s\"\n", what, LEFT[i], logs, s_last, notified);
            abort();
        }
    }
    /* Nor a tailnet address, a MagicDNS name or a Home Assistant Cloud host in STATUS. */
    snprintf(shown, sizeof(shown), "%s", status);
    muse_home_redact(shown, false);
    if (strcmp(shown, status)) {
        printf("%s left a private host in STATUS: %s\n", what, status);
        abort();
    }
    assert(!leaks);
}
static void clear(void) {
    logs_len = 0;
    logs[0] = '\0';
    notified[0] = '\0';
}
/* muse_ble's last log line, without its tag. */
static const char *logged(void) {
    static char line[512];
    const char *at = "";
    for (const char *p = logs; (p = strstr(p, "muse_ble: ")) != NULL; p++) {
        if (p == logs || p[-1] == '\n') at = p + strlen("muse_ble: ");
    }
    snprintf(line, sizeof(line), "%.*s", (int)strcspn(at, "\n"), at);
    return line;
}

/* A line through muse_ble_command(), as the serial console runs one: wiped once run, notified as kept (s_last), and
 * nothing of a secret in the log, s_last, the notification or the STATUS JSON. Returns muse_ble's log line. */
static const char *run(const char *text) {
    static char line[CMD_MAX + 1];
    snprintf(line, sizeof(line), "%s", text);
    size_t len = strlen(line);
    clear();
    int before = notifies;
    muse_ble_command(line);
    for (size_t i = 0; i < len; i++) assert(line[i] == '\0');
    assert(notifies == before + 1 && !strcmp(notified, s_last));
    nothing_left("a line");
    return logged();
}
static void expect(const char *text, const char *log_line, const char *kept) {
    const char *got = run(text);
    if (strcmp(got, log_line) || strcmp(s_last, kept)) {
        printf("\"%s\": logged \"%s\" and kept \"%s\", not \"%s\" and \"%s\"\n", text, got, s_last, log_line, kept);
        abort();
    }
}
/* The line shows `name` and one of the dispatchers' own answers, nothing else. */
static void by_name(const char *text, const char *name) {
    static const char *const answers[] = {
        "ok", "ok: ha.connect applies it", UNKNOWN, UNKNOWN_HA, "error: token too long", "error: URL too long",
        "error: not an https or wss URL", "error: not an http(s) or ws(s) URL", "error: not a POSIX TZ (e.g. <+04>-4)",
        "error: too long", "error: SSID too long", "error: host too long", "error: VM too long",
        "error: Home Assistant Cloud: use ha.remote", "error: not a host name", "error: not an area id",
        "error: not a VM id", "error: looks like a secret", "error: private address, not a Muse server",
    };
    const char *got = run(text);
    size_t n = strlen(name);
    bool known = false;
    for (size_t i = 0; i < sizeof(answers) / sizeof(answers[0]); i++) {
        known |= !strncmp(s_last, name, n) && !strncmp(s_last + n, ": ", 2) && !strcmp(s_last + n + 2, answers[i]);
    }
    char want[128];
    snprintf(want, sizeof(want), "cmd %s -> %s", name, known ? s_last + n + 2 : "?");
    if (!known || strcmp(got, want)) {
        printf("\"%s\": logged \"%s\" and kept \"%s\", not by %s\n", text, got, s_last, name);
        abort();
    }
}
static void connect(void) {
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_CONNECT };
    ev.connect.status = 0;
    ev.connect.conn_handle = 1;
    muse_ble_gap_event(&ev);
}
static void disconnect(void) {
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_DISCONNECT };
    muse_ble_gap_event(&ev);
}
static void encrypt(int status, bool authenticated) {
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_ENC_CHANGE };
    ev.enc_change.status = status;
    ev.enc_change.conn_handle = 1;
    link_authenticated = authenticated;
    muse_ble_gap_event(&ev);
}
static void subscribe(uint16_t conn, uint16_t attr, int on) {
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_SUBSCRIBE };
    ev.subscribe.conn_handle = conn;
    ev.subscribe.attr_handle = attr;
    ev.subscribe.cur_notify = on;
    muse_ble_gap_event(&ev);
}

/* Misspelled and unknown lines, by a command they start with, else only their namespace or a plain command's name;
 * "?" for a password or a token on its own. */
static void unknown_lines(void) {
    expect("ha.tokn=" TOKEN, "cmd ha. -> " UNKNOWN_HA, "ha.: " UNKNOWN_HA);
    expect("ha.tokn " TOKEN, "cmd ha. -> " UNKNOWN_HA, "ha.: " UNKNOWN_HA);
    expect("ha.tokn:" TOKEN, "cmd ha. -> " UNKNOWN_HA, "ha.: " UNKNOWN_HA);
    expect("ha.remte " REMOTE, "cmd ha. -> " UNKNOWN_HA, "ha.: " UNKNOWN_HA);
    expect("ha.remte=" REMOTE, "cmd ha. -> " UNKNOWN_HA, "ha.: " UNKNOWN_HA);
    expect("ha..token=" TOKEN, "cmd ha. -> " UNKNOWN_HA, "ha.: " UNKNOWN_HA);
    expect("ha.tokn_DUMMY12", "cmd ha. -> " UNKNOWN_HA, "ha.: " UNKNOWN_HA);
    expect("wifi.pw-DUMMY123", "cmd wifi. -> " UNKNOWN, "wifi.: " UNKNOWN);
    expect("home.DUMMYpw123", "cmd home. -> " UNKNOWN, "home.: " UNKNOWN);
    expect("test.DUMMY12345", "cmd test. -> " UNKNOWN, "test.: " UNKNOWN);
    expect("hatch.tok+DUMMY1", "cmd hatch. -> " UNKNOWN, "hatch.: " UNKNOWN);
    expect("ts.authk3y.DUMMY", "cmd ts. -> " UNKNOWN, "ts.: " UNKNOWN);
    expect(" > ha.tokn\t" TOKEN, "cmd ha. -> " UNKNOWN, "ha.: " UNKNOWN);
    expect("wifi.pas " PASS, "cmd wifi. -> " UNKNOWN, "wifi.: " UNKNOWN);
    expect("hatch.tokn=" SDK, "cmd hatch. -> " UNKNOWN, "hatch.: " UNKNOWN);
    expect("home.tx=" PASS, "cmd home. -> " UNKNOWN, "home.: " UNKNOWN);
    expect("home.tzz=" PASS, "cmd home.tz -> " UNKNOWN, "home.tz: " UNKNOWN);   /* it may be home.tz with its value */
    expect("test.loopbak " PASS, "cmd test. -> " UNKNOWN, "test.: " UNKNOWN);
    expect("ts.authkye=" SDK, "cmd ts. -> " UNKNOWN, "ts.: " UNKNOWN);
    expect("volume=" PASS, "cmd volume -> " UNKNOWN, "volume: " UNKNOWN);
    expect("status " PASS, "cmd status -> " UNKNOWN, "status: " UNKNOWN);
    expect("ha.abcdefghijklm=" TOKEN, "cmd ha. -> " UNKNOWN_HA, "ha.: " UNKNOWN_HA);
    expect("ha.abcdefghijklmn=" TOKEN, "cmd ha. -> " UNKNOWN_HA, "ha.: " UNKNOWN_HA);
    expect("wifi.pasiloveyou", "cmd wifi. -> " UNKNOWN, "wifi.: " UNKNOWN);
    expect("ha.tokepassword1", "cmd ha. -> " UNKNOWN_HA, "ha.: " UNKNOWN_HA);
    /* Any secret command's name cut short and run into its value shows the namespace alone, or the command itself
     * where the value completes it ("wifi.pas" "sword1"). */
    static const char *const secret_names[] = { "wifi.pass", "hatch.token", "ha.token", "ha.remote", "ts.authkey" };
    static const char *const values[] = { "iloveyou", "password1", "DUMMYwifiPW99", "hunter2", "Sunset" };
    for (size_t i = 0; i < sizeof(secret_names) / sizeof(secret_names[0]); i++) {
        size_t full = strlen(secret_names[i]);
        int ns = (int)(strchr(secret_names[i], '.') - secret_names[i]) + 1;
        for (int k = ns; k < (int)full; k++) {
            for (size_t j = 0; j < sizeof(values) / sizeof(values[0]); j++) {
                char line[64], log_line[96], kept[64];
                const char *answer = strncmp(secret_names[i], "ha.", 3) ? UNKNOWN : UNKNOWN_HA;
                snprintf(line, sizeof(line), "%.*s%s", k, secret_names[i], values[j]);
                int shown = strncmp(line, secret_names[i], full) ? ns : (int)full;
                snprintf(log_line, sizeof(log_line), "cmd %.*s -> %s", shown, secret_names[i], answer);
                snprintf(kept, sizeof(kept), "%.*s: %s", shown, secret_names[i], answer);
                expect(line, log_line, kept);
            }
        }
    }
    static const char *const bare[] = {
        "abcd1234", "hunter2hunter", "hunter2hunter2xy", PASS, "Sunset2024 beach", "Passw0rd!", "Passw0rd=hunter2",
        TOKEN, SDK, REMOTE, "=" PASS, "SDK_TOKEN=" SDK, "Sdk_Token " SDK, "WIFI.PASS=" PASS, "Ha.token=" TOKEN,
        "sleepy" PASS, "volume5" PASS,
    };
    for (size_t i = 0; i < sizeof(bare) / sizeof(bare[0]); i++) {
        expect(bare[i], "cmd ? -> " UNKNOWN, "?: " UNKNOWN);
    }
}

/* Each spelling of the SDK token's command that the console's hook refuses comes here; over BLE so does its own. */
static void sdk_token_lines(void) {
    static const char *const spellings[] = {
        "sdk_token " SDK, "sdk_token:" SDK, "sdk_token\t" SDK, " sdk_token=" SDK, ">sdk_token=" SDK, "sdk_token = " SDK,
        "> sdk_token " SDK, "sdk_token" SDK, "\r\nsdk_token=" SDK,
    };
    for (size_t i = 0; i < sizeof(spellings) / sizeof(spellings[0]); i++) {
        assert(strncmp(spellings[i], SDK_TOKEN_COMMAND, strlen(SDK_TOKEN_COMMAND)));
        expect(spellings[i], "cmd sdk_token -> " UNKNOWN, "sdk_token: " UNKNOWN);
    }
    expect(SDK_TOKEN_COMMAND SDK, "cmd sdk_token -> " UNKNOWN, "sdk_token: " UNKNOWN);
}

/* A secret command, whatever comes before its name or after it, by the name alone; the right one is taken. */
static void secret_lines(void) {
    static const char *const names[] = {
        "wifi.pass", "hatch.token", "hatch.token+", "ha.token", "ha.token+", "ha.remote", "ts.authkey", "sdk_token",
    };
    static const char *const seps[] = { "=", " ", ":", "\t", "", " = " };
    static const char *const prefixes[] = { "", " ", ">", "> ", "\r\n", "\n", "\xc2\xa0", "\x01", "\x7f" };
    static const char *const values[] = { TOKEN, REMOTE, SDK, PASS };
    char line[160];
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        for (size_t j = 0; j < sizeof(seps) / sizeof(seps[0]); j++) {
            for (size_t k = 0; k < sizeof(prefixes) / sizeof(prefixes[0]); k++) {
                for (size_t m = 0; m < sizeof(values) / sizeof(values[0]); m++) {
                    snprintf(line, sizeof(line), "%s%s%s%s", prefixes[k], names[i], seps[j], values[m]);
                    by_name(line, names[i]);
                }
            }
        }
    }
    expect("wifi.pass=" PASS, "cmd wifi.pass -> ok", "wifi.pass: ok");
    assert(!strcmp(s_pending_pass, PASS));
    expect("ha.token=" TOKEN, "cmd ha.token -> ok: ha.connect applies it", "ha.token: ok: ha.connect applies it");
    expect("ha.token+=" TOKEN, "cmd ha.token+ -> ok: ha.connect applies it", "ha.token+: ok: ha.connect applies it");
    expect("ha.remote=" REMOTE, "cmd ha.remote -> ok: ha.connect applies it", "ha.remote: ok: ha.connect applies it");
    expect("hatch.token=" SDK, "cmd hatch.token -> ok", "hatch.token: ok");
    expect("hatch.token+=" SDK, "cmd hatch.token+ -> ok", "hatch.token+: ok");
    expect("wifi.passhunter2hunter", "cmd wifi.pass -> " UNKNOWN, "wifi.pass: " UNKNOWN);
}

/* The allowlisted commands still log their value once they've taken it; a refused value, or one to a command that
 * takes none, doesn't show. */
static void value_lines(void) {
    expect("wifi.ssid=Home Net", "cmd wifi.ssid=Home Net -> ok", "wifi.ssid: ok");
    expect("wifi.connect", "cmd wifi.connect -> ok", "wifi.connect: ok");
    assert(!strcmp(ssid_set, "Home Net"));
    expect("wifi.ssid=Cafe@Home", "cmd wifi.ssid=Cafe@Home -> ok", "wifi.ssid: ok");
    expect("wifi.forget=Home Net", "cmd wifi.forget=Home Net -> ok", "wifi.forget: ok");
    assert(!strcmp(forgot, "Home Net"));
    expect("wifi.forget", "cmd wifi.forget -> ok", "wifi.forget: ok");
    expect("hatch.host=hatch.local", "cmd hatch.host=hatch.local -> ok", "hatch.host: ok");
    expect("hatch.vm=0F5A1C2E-3B4D-4E6F-8A9B-0C1D2E3F4A5B", "cmd hatch.vm=0F5A1C2E-3B4D-4E6F-8A9B-0C1D2E3F4A5B -> ok",
           "hatch.vm: ok");
    expect("volume=40", "cmd volume=40 -> ok", "volume: ok");
    assert(volume_set == 40);
    expect("speaker=0", "cmd speaker=0 -> ok", "speaker: ok");
    expect("mic_gain=24", "cmd mic_gain=24 -> ok", "mic_gain: ok");
    expect("brightness=80", "cmd brightness=80 -> ok", "brightness: ok");
    expect("sleep=60", "cmd sleep=60 -> ok", "sleep: ok");
    expect("home.tz=<+04>-4", "cmd home.tz=<+04>-4 -> ok", "home.tz: ok");
    assert(!strcmp(getenv("TZ"), "<+04>-4"));
    expect("home.tz=", "cmd home.tz= -> ok", "home.tz: ok");
    expect("ha.url=http://192.0.2.10:8123", "cmd ha.url=http://192.0.2.10:8123 -> ok: ha.connect applies it",
           "ha.url: ok: ha.connect applies it");
    expect("ha.room=reception", "cmd ha.room=reception -> ok", "ha.room: ok");
    expect("ha.connect", "cmd ha.connect -> ok", "ha.connect: ok");
    expect("ha.status", "cmd ha.status -> ok", "ha.status: ok");
    expect("hatch.test", "cmd hatch.test -> ok", "hatch.test: ok");
    expect("test.loopback", "cmd test.loopback -> ok", "test.loopback: ok");
    expect("volume=101", "cmd volume -> " UNKNOWN, "volume: " UNKNOWN);
    expect("ha.url=http://", "cmd ha.url -> error: not an http(s) or ws(s) URL",
           "ha.url: error: not an http(s) or ws(s) URL");
    char line[160] = "ha.url=https://";
    while (strlen(line) < 7 + 128) strcat(line, PASS);
    expect(line, "cmd ha.url -> error: URL too long", "ha.url: error: URL too long");
    expect("home.tz=" PASS, "cmd home.tz -> error: not a POSIX TZ (e.g. <+04>-4)",
           "home.tz: error: not a POSIX TZ (e.g. <+04>-4)");
    expect("ha.connect=" TOKEN, "cmd ha.connect -> ok", "ha.connect: ok");
    expect("wifi.connect=" PASS, "cmd wifi.connect -> ok", "wifi.connect: ok");
    expect("hatch.test=" SDK, "cmd hatch.test -> ok", "hatch.test: ok");
    expect("ha.forget=" TOKEN, "cmd ha.forget -> ok", "ha.forget: ok");
    /* Refused, so neither kept nor logged: a second command on the line, whatever joins it (ssid_lines() has more). */
    static const char *const joined[] = {
        "wifi.ssid=Home wifi.pass=" PASS, "wifi.ssid=Home;wifi.pass=" PASS, "wifi.ssid=Home WIFI.PASS " PASS,
        "wifi.ssid=Home>sdk_token " PASS,
    };
    for (size_t i = 0; i < sizeof(joined) / sizeof(joined[0]); i++) {
        expect(joined[i], "cmd wifi.ssid -> " SSID_COMMAND, "wifi.ssid: " SSID_COMMAND);
    }
    expect("wifi.ssid=Home\twifi.pass " PASS, "cmd wifi.ssid -> " SSID_CONTROL, "wifi.ssid: " SSID_CONTROL);
    expect("hatch.host=hatch.local hatch.token=" SDK, "cmd hatch.host -> error: not a host name",
           "hatch.host: error: not a host name");
    expect("hatch.host=hatch.local;" PASS, "cmd hatch.host -> error: not a host name",
           "hatch.host: error: not a host name");
    expect("ha.room=reception ha.token=" TOKEN, "cmd ha.room -> error: not an area id",
           "ha.room: error: not an area id");
    expect("ha.room=reception ha.token " TOKEN, "cmd ha.room -> error: not an area id",
           "ha.room: error: not an area id");
    expect("ha.url=http://192.0.2.10:8123 ha.remote=" REMOTE, "cmd ha.url -> error: not an http(s) or ws(s) URL",
           "ha.url: error: not an http(s) or ws(s) URL");
    expect("wifi.forget=Home;ha.token+" TOKEN, "cmd wifi.forget -> " SSID_COMMAND, "wifi.forget: " SSID_COMMAND);
    /* Refused, so neither kept nor logged: more than the setting holds, or a URL ha.url doesn't take. A refused
     * wifi.ssid leaves no network pending for wifi.connect. */
    char longer[160];
    snprintf(longer, sizeof(longer), "wifi.ssid=%s%s%s", TOKEN, SDK, PASS);   /* past MUSE_SSID_MAX */
    expect(longer, "cmd wifi.ssid -> error: SSID too long", "wifi.ssid: error: SSID too long");
    assert(!s_pending_ssid[0]);
    snprintf(longer, sizeof(longer), "wifi.forget=%s%s%s", TOKEN, SDK, PASS);
    expect(longer, "cmd wifi.forget -> error: SSID too long", "wifi.forget: error: SSID too long");
    snprintf(longer, sizeof(longer), "hatch.host=%s%s%s%s", SDK, PASS, SDK, PASS);   /* past MUSE_HOST_MAX */
    expect(longer, "cmd hatch.host -> error: host too long", "hatch.host: error: host too long");
    snprintf(longer, sizeof(longer), "hatch.vm=%s%s%s%s", SDK, PASS, SDK, PASS);
    expect(longer, "cmd hatch.vm -> error: VM too long", "hatch.vm: error: VM too long");
    char exact[64];
    snprintf(exact, sizeof(exact), "wifi.ssid=%.*s", MUSE_SSID_MAX, "Network-name-that-is-32-bytes-ok!");
    char want[96];
    snprintf(want, sizeof(want), "cmd %s -> ok", exact);
    expect(exact, want, "wifi.ssid: ok");
    static const char *const not_urls[] = {
        "ha.url=DUMMYwifiPW99", "ha.url=u:DUMMYpass@192.0.2.10:8123", "ha.url=192.0.2.10:8123",
    };
    for (size_t i = 0; i < sizeof(not_urls) / sizeof(not_urls[0]); i++) {
        expect(not_urls[i], "cmd ha.url -> error: not an http(s) or ws(s) URL",
               "ha.url: error: not an http(s) or ws(s) URL");
    }
    expect("ha.url=" REMOTE, "cmd ha.url -> error: Home Assistant Cloud: use ha.remote",
           "ha.url: error: Home Assistant Cloud: use ha.remote");
}

#define PRIVATE_HOST "error: private address, not a Muse server"
#define NOT_A_HOST "error: not a host name"
/* hatch.host refusing a value with this error, and keeping the host it had. */
static void host_refused(const char *host, const char *error) {
    char line[128], log_line[128], kept[96], had[sizeof(host_set)];
    snprintf(had, sizeof(had), "%s", host_set);
    snprintf(line, sizeof(line), "hatch.host=%s", host);
    snprintf(log_line, sizeof(log_line), "cmd hatch.host -> %s", error);
    snprintf(kept, sizeof(kept), "hatch.host: %s", error);
    expect(line, log_line, kept);
    assert(!strcmp(host_set, had));
}

/* In a logged value a URL's user:password@ goes, and a tailnet address (100.64.0.0/10) shows as 100.x.y.z. hatch.host
 * takes no such private host, which STATUS would show as it is, nor a numeric host lwIP reads its own way. */
static void redacted_values(void) {
    expect("ha.url=http://100.64.0.1:8123", "cmd ha.url=http://100.x.y.z:8123 -> ok: ha.connect applies it",
           "ha.url: ok: ha.connect applies it");
    expect("ha.url=https://100.64.1.2:8123/x/100.101.102.103",
           "cmd ha.url=https://100.x.y.z:8123/x/100.x.y.z -> ok: ha.connect applies it",
           "ha.url: ok: ha.connect applies it");
    expect("hatch.host=hatch.local", "cmd hatch.host=hatch.local -> ok", "hatch.host: ok");
    host_refused("100.101.102.103", PRIVATE_HOST);
    char line[96];
    for (int b = 64; b <= 127; b++) {   /* the range's every second octet, written only here */
        snprintf(line, sizeof(line), "100.%d.%d.%d", b, 255 - b, b - 64);
        host_refused(line, PRIVATE_HOST);
        snprintf(line, sizeof(line), "ha.url=http://100.%d.%d.%d:8123", b, 255 - b, b - 64);
        expect(line, "cmd ha.url=http://100.x.y.z:8123 -> ok: ha.connect applies it",
               "ha.url: ok: ha.connect applies it");
    }
    static const char *const outside[] = { "100.63.255.255", "100.128.0.1", "192.0.2.10", "0.0.0.0" };
    char want[96];
    for (size_t i = 0; i < sizeof(outside) / sizeof(outside[0]); i++) {
        snprintf(line, sizeof(line), "hatch.host=%s", outside[i]);
        snprintf(want, sizeof(want), "cmd hatch.host=%s -> ok", outside[i]);
        expect(line, want, "hatch.host: ok");
    }
    /* Numeric hosts that aren't plain dotted quads, which lwIP may read as a tailnet address: masked in ha.url's
     * value, refused by hatch.host. */
    static const char *const numeric[] = {
        "100.64.1", "1681915905", "0x64.0x40.0.1", "100.0100.0.1", "0144.0100.0.1", "2100.65.0.1", "100.64.0.1000",
    };
    for (size_t i = 0; i < sizeof(numeric) / sizeof(numeric[0]); i++) {
        host_refused(numeric[i], NOT_A_HOST);
        snprintf(line, sizeof(line), "ha.url=http://%s:8123", numeric[i]);
        expect(line, "cmd ha.url=http://x.x.x.x:8123 -> ok: ha.connect applies it",
               "ha.url: ok: ha.connect applies it");
    }
    host_refused("1.2.3", NOT_A_HOST);
    /* An IPv6 address's first group is no numeric host. */
    expect("hatch.host=2001:db8::10", "cmd hatch.host=2001:db8::10 -> ok", "hatch.host: ok");
    /* Elsewhere a number is a number. */
    expect("wifi.ssid=1681915905", "cmd wifi.ssid=1681915905 -> ok", "wifi.ssid: ok");
    /* Tailscale's IPv6 range, MagicDNS names and Home Assistant Cloud hosts, in any value. */
    expect("ha.url=http://[fd7a:115c:a1e0:beef:cafe::1]:8123", "cmd ha.url=http://[fd7a:115c:a1e0:x]:8123 -> ok: "
           "ha.connect applies it", "ha.url: ok: ha.connect applies it");
    expect("ha.url=https://panel.tailnet-abc.TS.NET.:8123", "cmd ha.url=https://x.TS.NET.:8123 -> ok: ha.connect "
           "applies it", "ha.url: ok: ha.connect applies it");
    static const char *const private_hosts[] = {
        "FD7A:115C:A1E0::beef", "::ffff:100.101.102.103", "panel.tailnet-abc.ts.net", "PANEL.TAILNET-ABC.TS.NET.",
        "example.ui.nabu.casa", "example.ui.NABU.CASA.",
    };
    for (size_t i = 0; i < sizeof(private_hosts) / sizeof(private_hosts[0]); i++) {
        host_refused(private_hosts[i], PRIVATE_HOST);
    }
    expect("wifi.ssid=example.ui.nabu.casa", "cmd wifi.ssid=x.nabu.casa -> ok", "wifi.ssid: ok");
    expect("wifi.ssid=a.b.ts.net", "cmd wifi.ssid=x.ts.net -> ok", "wifi.ssid: ok");
}

/* A line its command refuses: logged and kept by the name and the error alone, and no setting changed. */
static void refused(const char *text, const char *name) {
    char host[sizeof(host_set)], vm[sizeof(vm_set)], room[64], url[256];
    snprintf(host, sizeof(host), "%s", host_set);
    snprintf(vm, sizeof(vm), "%s", vm_set);
    snprintf(room, sizeof(room), "%s", store_room);
    snprintf(url, sizeof(url), "%s", nvs_peek("ha_url") ? nvs_peek("ha_url") : "(none)");
    const char *got = run(text);
    size_t n = strlen(name);
    if (strncmp(got, "cmd ", 4) || strncmp(got + 4, name, n) || strncmp(got + 4 + n, " -> error: ", 11) ||
        strncmp(s_last, name, n) || strncmp(s_last + n, ": error: ", 9) || strcmp(got + 4 + n + 4, s_last + n + 2)) {
        printf("\"%s\": logged \"%s\" and kept \"%s\", not refused by %s\n", text, got, s_last, name);
        abort();
    }
    assert(!strcmp(host, host_set) && !strcmp(vm, vm_set) && !strcmp(room, store_room));
    assert(!strcmp(url, nvs_peek("ha_url") ? nvs_peek("ha_url") : "(none)"));
}

/* Each allowlisted command takes a value of its own form only: a secret pasted into hatch.host, hatch.vm (the phone
 * page's VM ID field, above Device token), ha.room or ha.url, alone or in a URL or a host name, is refused and logged
 * by the name; a value like a secret that a command does take (an SSID, a long area id) is taken but not logged. */
static void value_forms(void) {
    static const char *const secrets[] = { SDK, SDK48, TSKEY, HA_JWT, BARE };
    static const char *const fields[] = { "hatch.host", "hatch.vm", "ha.room", "ha.url" };
    static const char *const forms[] = { "%s", "x-%s", "%s.local", "http://%s", "http://%s.local:8123",
                                         "http://192.0.2.10:8123/%s" };
    char line[256], value[200];
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        for (size_t j = 0; j < sizeof(secrets) / sizeof(secrets[0]); j++) {
            for (size_t k = 0; k < sizeof(forms) / sizeof(forms[0]); k++) {
                snprintf(value, sizeof(value), forms[k], secrets[j]);
                snprintf(line, sizeof(line), "%s=%s", fields[i], value);
                refused(line, fields[i]);
            }
        }
    }
    /* hatch.host: a host name or an address, as Muse's TLS connection to port 443 takes it. */
    expect("hatch.host=hatch.metaaivm.com", "cmd hatch.host=hatch.metaaivm.com -> ok", "hatch.host: ok");
    expect("hatch.host=192.0.2.10", "cmd hatch.host=192.0.2.10 -> ok", "hatch.host: ok");
    expect("hatch.host=fd00::10", "cmd hatch.host=fd00::10 -> ok", "hatch.host: ok");
    expect("hatch.host=HATCH.LOCAL.", "cmd hatch.host=HATCH.LOCAL. -> ok", "hatch.host: ok");
    assert(!strcmp(host_set, "HATCH.LOCAL."));
    /* Hyphens join words in a host name: a long label of them is taken (not logged: the log's rule counts them). A
     * long CamelCase one with a digit looks like a secret; DNS takes it in small letters. */
    expect("hatch.host=homeassistant-raspberrypi-living-room-01.local", "cmd hatch.host -> ok", "hatch.host: ok");
    assert(!strcmp(host_set, "homeassistant-raspberrypi-living-room-01.local"));
    host_refused("HomeAssistantRaspberryPi4.local", "error: looks like a secret");
    host_refused("HatchServerInTheGarage2.local", "error: looks like a secret");
    expect("hatch.host=hatchserverinthegarage2.local", "cmd hatch.host=hatchserverinthegarage2.local -> ok",
           "hatch.host: ok");
    host_refused(HEX40, "error: looks like a secret");
    static const char *const not_hosts[] = {
        "hatch.local:443", "https://hatch.local", "u:DUMMYpass@hatch.local", "hatch@home.local", "hatch_local",
        "-hatch.local", "hatch-.local", "hatch..local", ".hatch.local", "hatch.local..", "hatch.local/x", "hatch local",
        "[fd00::10]", "fd00:10", HEX40,
    };
    for (size_t i = 0; i < sizeof(not_hosts) / sizeof(not_hosts[0]); i++) {
        snprintf(line, sizeof(line), "hatch.host=%s", not_hosts[i]);
        refused(line, "hatch.host");
    }
    expect("hatch.host=", "cmd hatch.host= -> ok", "hatch.host: ok");   /* back to the default */
    /* hatch.vm: a VM's id as fetch_vms names it, a UUID; empty for the default VM. */
    expect("hatch.vm=4e024627-69ec-4c83-a7fa-9ff8b8d73c61", "cmd hatch.vm=4e024627-69ec-4c83-a7fa-9ff8b8d73c61 -> ok",
           "hatch.vm: ok");
    assert(!strcmp(vm_set, "4e024627-69ec-4c83-a7fa-9ff8b8d73c61"));
    static const char *const not_vms[] = {
        "vm-1", "vm 1", "vm_1", HEX40, "4e02462769ec4c83a7fa9ff8b8d73c61", "4e024627-69ec-4c83-a7fa-9ff8b8d73c6",
        "4e024627-69ec-4c83-a7fa-9ff8b8d73c612", "4e024627-69ec-4c83-a7fa-9ff8b8d73c6g",
        "4e024627-69ec4-c83-a7fa-9ff8b8d73c61", "-4e024627-69ec-4c83-a7fa-9ff8b8d73c6", "4e024627-69ec-4c83-a7fa-",
        "4e024627-69ec-4c83-a7fa-9ff8b8d73c61x", "4e024627-69ec-4c83-a7fa-9ff8b8d73c61-",
    };
    for (size_t i = 0; i < sizeof(not_vms) / sizeof(not_vms[0]); i++) {
        snprintf(line, sizeof(line), "hatch.vm=%s", not_vms[i]);
        refused(line, "hatch.vm");
    }
    expect("hatch.vm=", "cmd hatch.vm= -> ok", "hatch.vm: ok");
    assert(!vm_set[0]);
    /* ha.room: an area id, slugify()'s or an old area's 32 hex digits. */
    expect("ha.room=living_room", "cmd ha.room=living_room -> ok", "ha.room: ok");
    assert(!strcmp(store_room, "living_room"));
    expect("ha.room=8d6ad6d5e4f84c0d9c7a5b0b6e4d3c2a", "cmd ha.room=8d6ad6d5e4f84c0d9c7a5b0b6e4d3c2a -> ok",
           "ha.room: ok");
    static const char *const not_rooms[] = { "Reception", "living room", "living-room", "a.b.ts.net", "room;x" };
    for (size_t i = 0; i < sizeof(not_rooms) / sizeof(not_rooms[0]); i++) {
        snprintf(line, sizeof(line), "ha.room=%s", not_rooms[i]);
        refused(line, "ha.room");
    }
    expect("ha.room=guest_bedroom_with_an_ensuite_upstairs_2", "cmd ha.room -> ok", "ha.room: ok");
    assert(!strcmp(store_room, "guest_bedroom_with_an_ensuite_upstairs_2"));
    expect("ha.room=" HEX40, "cmd ha.room -> ok", "ha.room: ok");
    /* ha.url: an http(s) or ws(s) URL, a host, a port and a path, without user:password@, query or fragment. */
    expect("ha.url=http://homeassistant.local:8123", "cmd ha.url=http://homeassistant.local:8123 -> ok: ha.connect "
           "applies it", "ha.url: ok: ha.connect applies it");
    expect("ha.url=https://ha.home.arpa/", "cmd ha.url=https://ha.home.arpa/ -> ok: ha.connect applies it",
           "ha.url: ok: ha.connect applies it");
    expect("ha.url=ws://[fd00::10]:8123/api/websocket", "cmd ha.url=ws://[fd00::10]:8123/api/websocket -> ok: "
           "ha.connect applies it", "ha.url: ok: ha.connect applies it");
    expect("ha.url=http://homeassistant-raspberrypi-living-room-01.local:8123",
           "cmd ha.url -> ok: ha.connect applies it", "ha.url: ok: ha.connect applies it");
    expect("ha.url=http://192.0.2.10:8123/lovelace-dashboard-for-the-living-room-upstairs",
           "cmd ha.url -> ok: ha.connect applies it", "ha.url: ok: ha.connect applies it");
    expect("ha.url=http://HomeAssistantRaspberryPi4.local:8123", "cmd ha.url -> error: looks like a secret",
           "ha.url: error: looks like a secret");
    expect("ha.url=http://192.0.2.10:8123/" SDK, "cmd ha.url -> error: looks like a secret",
           "ha.url: error: looks like a secret");
    static const char *const not_plain[] = {
        "http://user:DUMMYpass1@192.0.2.10:8123", "http://u:pa/ss@192.0.2.10:8123",
        "http://u:Pass@w0rd@192.0.2.10:8123",
        "http://@192.0.2.10:8123", ("http://192.0.2.10:8123/?access_token=" HA_JWT), "http://192.0.2.10:8123/#x",
        "http://192.0.2.10:8123?x", "http://192.0.2.10:0", "http://192.0.2.10:65536", "http://192.0.2.10:8123x",
        "http://192.0.2.10:", "http://[192.0.2.10]:8123", "http://[fd00::10]x", "http://ha.local:8123/a b",
        "http://-ha.local:8123", "http://ha..local:8123", "http://ha_local:8123", "http://ha.local:8123/x\"y",
    };
    for (size_t i = 0; i < sizeof(not_plain) / sizeof(not_plain[0]); i++) {
        snprintf(line, sizeof(line), "ha.url=%s", not_plain[i]);
        refused(line, "ha.url");
    }
    /* wifi.ssid takes any SSID, but one like a secret isn't logged. */
    expect("wifi.ssid=" BARE, "cmd wifi.ssid -> ok", "wifi.ssid: ok");
    expect("wifi.ssid=tskey-DUMMY", "cmd wifi.ssid -> ok", "wifi.ssid: ok");
    /* What looks like a secret: the prefixes in any case, 40 base64url characters in a row, or 20 letters and digits
     * mixing capitals, small letters and digits; not a UUID, an old area id, 39 in a row, 19 mixed or a hyphenated
     * name. */
    static const char *const secret_like[] = {
        "x MGST_x", "Tskey-x", HEX40, "a1b2c3d4e5f6a7b8c9d0a1b2c3d4e5f6a7b8c9d-", "x.aB3aB3aB3aB3aB3aB3aB.x",
    };
    static const char *const plain[] = {
        "4e024627-69ec-4c83-a7fa-9ff8b8d73c61", "8d6ad6d5e4f84c0d9c7a5b0b6e4d3c2a", "living_room_upstairs_with_a_view",
        "a1b2c3d4e5f6a7b8c9d0a1b2c3d4e5f6a7b8c9d", "aB3aB3aB3aB3aB3aB3a", "aB3aB3aB3a-aB3aB3aB3a",
        "Network-name-that-is-32-bytes-ok", "tskey", "mgst",
    };
    for (size_t i = 0; i < sizeof(secret_like) / sizeof(secret_like[0]); i++) {
        assert(muse_home_looks_secret(secret_like[i]));
    }
    for (size_t i = 0; i < sizeof(plain) / sizeof(plain[0]); i++) {
        assert(!muse_home_looks_secret(plain[i]));
    }
    /* In host names and URLs hyphens join words. */
    assert(!muse_home_name_looks_secret("a1b2c3d4e5f6a7b8c9d0a1b2c3d4e5f6a7b8c9d-"));
    assert(!muse_home_name_looks_secret("homeassistant-raspberrypi-living-room-01"));
    assert(muse_home_name_looks_secret(HEX40) && muse_home_name_looks_secret("x-" TSKEY));
    assert(muse_home_name_looks_secret(BARE) && muse_home_name_looks_secret(HA_JWT));
    /* A network's name like a secret goes in Muse's and Link's log lines by its length. */
    char shown[MUSE_HOME_SSID_SHOWN_MAX];
    assert(!strcmp(muse_home_ssid_shown("Home Net", shown, sizeof(shown)), "Home Net"));
    assert(!strcmp(muse_home_ssid_shown("Network-name-that-is-32-bytes-ok", shown, sizeof(shown)),
                   "Network-name-that-is-32-bytes-ok"));
    assert(!strcmp(muse_home_ssid_shown(BARE, shown, sizeof(shown)), "(25 characters)"));
    assert(!strcmp(muse_home_ssid_shown("tskey-DUMMY", shown, sizeof(shown)), "(11 characters)"));
    /* So does one holding an '=' or a control character: a second command's value kept in a name from before
     * wifi.ssid refused one, or a name from a scan. */
    assert(!strcmp(muse_home_ssid_shown("Home wifi.pass=" PASS, shown, sizeof(shown)), "(31 characters)"));
    assert(!strcmp(muse_home_ssid_shown("a=b", shown, sizeof(shown)), "(3 characters)"));
    assert(!strcmp(muse_home_ssid_shown("Home\nNet", shown, sizeof(shown)), "(8 characters)"));
    assert(!strcmp(muse_home_ssid_shown("\x1b[2J", shown, sizeof(shown)), "(4 characters)"));
    assert(!strcmp(muse_home_ssid_shown("Home\x7f", shown, sizeof(shown)), "(5 characters)"));
    assert(!strcmp(muse_home_ssid_shown("Joe's Caf\xc3\xa9 5G", shown, sizeof(shown)), "Joe's Caf\xc3\xa9 5G"));
    /* A C1 control (NEL, the 8-bit CSI), a line or paragraph separator, which a log viewer may break a line at, and
     * bytes that aren't UTF-8 (a raw CSI, a cut or overlong character, a surrogate). */
    assert(!strcmp(muse_home_ssid_shown("Home\xc2\x85" "E (1) link.app: x", shown, sizeof(shown)), "(23 characters)"));
    assert(!strcmp(muse_home_ssid_shown("Home\xc2\x9b" "2J", shown, sizeof(shown)), "(8 characters)"));
    assert(!strcmp(muse_home_ssid_shown("Home\xe2\x80\xa8Net", shown, sizeof(shown)), "(10 characters)"));
    assert(!strcmp(muse_home_ssid_shown("Home\xe2\x80\xa9", shown, sizeof(shown)), "(7 characters)"));
    assert(!strcmp(muse_home_ssid_shown("Home\x9b" "2J", shown, sizeof(shown)), "(7 characters)"));
    assert(!strcmp(muse_home_ssid_shown("Caf\xc3", shown, sizeof(shown)), "(4 characters)"));
    assert(!strcmp(muse_home_ssid_shown("\xc0\xaf", shown, sizeof(shown)), "(2 characters)"));
    assert(!strcmp(muse_home_ssid_shown("\xed\xa0\x80", shown, sizeof(shown)), "(3 characters)"));
    /* What muse_home_redact() masks: a tailnet address, a MagicDNS or a Home Assistant Cloud name typed into the
     * name's field. */
    assert(!strcmp(muse_home_ssid_shown("100.101.102.103", shown, sizeof(shown)), "(15 characters)"));
    assert(!strcmp(muse_home_ssid_shown("ha 100.64.1.2", shown, sizeof(shown)), "(13 characters)"));
    assert(!strcmp(muse_home_ssid_shown("ha.tail1234.ts.net", shown, sizeof(shown)), "(18 characters)"));
    assert(!strcmp(muse_home_ssid_shown("example.ui.nabu.casa", shown, sizeof(shown)), "(20 characters)"));
    /* Names in UTF-8, a no-break space among them, and an address outside the tailnet are names. */
    static const char *const names[] = {
        "\xe5\xae\xb6 Wi-Fi \xf0\x9f\x8f\xa0", ("Caf\xc3\xa9\xc2\xa0" "5G"), "\xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7",
        "192.168.86.1", "100.63.0.1", "ts.net", "My.Home.Wifi",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        assert(!strcmp(muse_home_ssid_shown(names[i], shown, sizeof(shown)), names[i]));
    }
    /* The control rule alone: without `utf8`, bytes that aren't UTF-8 are a name's (an SSID in another encoding). */
    assert(muse_home_has_control("Home\xc2\x85", false) && muse_home_has_control("Home\xe2\x80\xa8", false));
    assert(muse_home_has_control("\x1f", false) && muse_home_has_control("x\x7f", false));
    assert(!muse_home_has_control("Home\x9b" "2J", false) && muse_home_has_control("Home\x9b" "2J", true));
    assert(!muse_home_has_control("\xbc\xd2 Wi-Fi", false) && muse_home_has_control("\xbc\xd2 Wi-Fi", true));
    assert(!muse_home_has_control("\xc3\xa9\xc2\xa0\xe2\x80\xaf", true) && !muse_home_has_control("", true));
}

/* A CMD write through on_access(): its buffer wiped before it's freed, whatever became of the write. */
static int write_cmd(const char *data, size_t len) {
    static struct os_mbuf om;
    assert(len <= sizeof(om.om_data));
    memcpy(om.om_data, data, len);
    om.om_len = (uint16_t)len;
    struct ble_gatt_access_ctxt ctxt = { .op = BLE_GATT_ACCESS_OP_WRITE_CHR, .om = &om };
    int frees = wiped_frees;
    clear();
    int rc = on_access(1, 2, &ctxt, NULL);
    assert(wiped_frees == frees + 1 && !alloc_at);
    nothing_left("a write");
    return rc;
}
static void ble_writes(void) {
    const char *one = "wifi.pass=" PASS "\r\n";
    assert(write_cmd(one, strlen(one)) == 0 && !strcmp(logged(), "cmd wifi.pass -> ok"));
    assert(!strcmp(notified, "wifi.pass: ok"));
    const char *two = "wifi.ssid=Home\nwifi.pass=" PASS;
    assert(write_cmd(two, strlen(two)) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(!strcmp(logged(), "cmd refused: more than one line") && !notified[0]);
    char big[CMD_MAX + 1];
    size_t n = (size_t)snprintf(big, sizeof(big), "wifi.pass=");
    for (; n + strlen(PASS) <= CMD_MAX; n += strlen(PASS)) memcpy(big + n, PASS, strlen(PASS));
    memset(big + n, 'x', CMD_MAX + 1 - n);
    assert(write_cmd(big, CMD_MAX + 1) == BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN && !logs[0] && !notified[0]);
    memset(big, 'a', CMD_MAX);
    memcpy(big, "wifi.ssid=", 10);
    assert(write_cmd(big, CMD_MAX) == 0 && !strcmp(logged(), "cmd wifi.ssid -> error: SSID too long"));
    static const char *const ones[][2] = {
        { "ha.token=x\r\n", "ha.token=x" }, { "wifi.ssid=Home\n\r\n", "wifi.ssid=Home" }, { "home.tz=", "home.tz=" },
        { "\r\n", "" }, { "", "" },
    };
    for (size_t i = 0; i < sizeof(ones) / sizeof(ones[0]); i++) {
        char buf[64];
        strcpy(buf, ones[i][0]);
        assert(one_line(buf) && !strcmp(buf, ones[i][1]));
    }
    static const char *const many[] = { "wifi.ssid=Home\nwifi.pass=x", "\r\nwifi.pass=x", "\nha.token x",
                                        "ha.url=a\rha.token=b", "x\n\ny" };
    for (size_t i = 0; i < sizeof(many) / sizeof(many[0]); i++) {
        char buf[64];
        strcpy(buf, many[i]);
        assert(!one_line(buf));
    }
    run("wifi.pass " PASS);
    struct os_mbuf om = { 0 };
    struct ble_gatt_access_ctxt ctxt = { .op = BLE_GATT_ACCESS_OP_READ_CHR, .om = &om };
    assert(on_access(1, 2, &ctxt, NULL) == 0);
    char status[sizeof(om.om_data) + 1];
    snprintf(status, sizeof(status), "%.*s", (int)om.om_len, (const char *)om.om_data);
    assert(strstr(status, "\"last\":\"wifi.pass: " UNKNOWN "\""));
}

/* ---- the serial console: muse_input.c's read_line() on a fake UART ---- */
static const char *uart;
bool muse_console_getc(uint8_t *c) {
    if (!*uart) return false;
    *c = (uint8_t)*uart++;
    return true;
}
@READ_LINE@
/* serial_task()'s path for '>' lines, any other byte ignored as there: each line read, then run (and wiped). */
static void serial(const char *input) {
    static char line[1024];   /* SERIAL_LINE */
    uart = input;
    clear();
    uint8_t c;
    while (muse_console_getc(&c)) {
        if (c == '>') {
            read_line(line, sizeof(line));
            muse_ble_command(line);
        }
    }
}
/* A line per CR, LF or CR LF: a terminal sending CR alone runs each command as typed, and none rides on another's
 * logged value. */
static void serial_lines(void) {
    static const char *const ends[] = { "\r", "\n", "\r\n" };
    for (size_t i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
        char input[160];
        snprintf(input, sizeof(input), ">wifi.ssid=Home%s>wifi.pass=DUMMYwifiPW99%s>wifi.connect%s", ends[i], ends[i],
                 ends[i]);
        serial(input);
        assert(strstr(logs, "muse_ble: cmd wifi.ssid=Home -> ok\n") && strstr(logs, "muse_ble: cmd wifi.pass -> ok\n"));
        assert(strstr(logs, "muse_ble: cmd wifi.connect -> ok\n") && !strcmp(ssid_set, "Home"));
        assert(!strcmp(s_pending_pass, "DUMMYwifiPW99"));
        nothing_left("serial lines");
    }
    serial(">ha.url=http://192.0.2.10:8123\r>ts.authkey=tskey-auth-DUMMY0123\r>hatch.host=hatch.local\r"
           ">hatch.token=" SDK "\r");
    assert(strstr(logs, "muse_ble: cmd ha.url=http://192.0.2.10:8123 -> ok: ha.connect applies it\n"));
    assert(strstr(logs, "muse_ble: cmd ts.authkey -> " UNKNOWN "\n"));
    assert(strstr(logs, "muse_ble: cmd hatch.host=hatch.local -> ok\n") && !strcmp(host_set, "hatch.local"));
    assert(strstr(logs, "muse_ble: cmd hatch.token -> ok\n"));
    nothing_left("serial lines");
    serial(">wifi.pasiloveyou\r>ha.tokepassword1\r");
    assert(strstr(logs, "muse_ble: cmd wifi. -> " UNKNOWN "\n"));
    assert(strstr(logs, "muse_ble: cmd ha. -> " UNKNOWN_HA "\n"));
    nothing_left("serial lines");
}

/* A name through wifi.ssid and wifi.forget: taken, or refused with error, no network forgotten and none pending. */
static void ssid_case(const char *name, const char *error) {
    static const char *const verbs[] = { "wifi.ssid", "wifi.forget" };
    for (size_t i = 0; i < sizeof(verbs) / sizeof(verbs[0]); i++) {
        char line[128], kept[96], refused_line[96];
        char *setting = i ? forgot : s_pending_ssid;
        const char *before = i ? "Before" : "";
        snprintf(setting, MUSE_SSID_MAX + 1, "%s", "Before");
        snprintf(line, sizeof(line), "%s=%s", verbs[i], name);
        snprintf(kept, sizeof(kept), "%s: %s", verbs[i], error ? error : "ok");
        snprintf(refused_line, sizeof(refused_line), "cmd %s -> %s", verbs[i], error ? error : "");
        const char *got = run(line);
        size_t n = strlen(got);
        bool logged_ok = error ? !strcmp(got, refused_line)
                               : !strncmp(got, refused_line, 4 + strlen(verbs[i])) && n > 6 &&
                                 !strcmp(got + n - 6, " -> ok");
        if (strcmp(s_last, kept) || !logged_ok || strcmp(setting, error ? before : name)) {
            printf("\"%s\": logged \"%s\", kept \"%s\", setting \"%s\"\n", line, got, s_last, setting);
            abort();
        }
    }
}

/* wifi.ssid and wifi.forget refuse a name holding a control character, a command's name or a setting's name and '='
 * starting a word (a password typed on the same line or in the same write would go into the name, and into Link's log
 * on each join), and take any other: spaces, punctuation, UTF-8, an '=' after anything else. */
static void ssid_lines(void) {
    static const char *const commands[] = {
        "Home wifi.pass=" PASS, "Home;wifi.pass=" PASS, "Home WIFI.PASS " PASS, "Home>sdk_token " PASS,
        "Home wifi.pass:" PASS, "Home,Wifi.Pass=" PASS, "Home wifi.pass = x", "Home wifi.pas=" PASS,
        "Home ha.tokn=" TOKEN, "Home ha.token+" TOKEN, "Home wifi.connect", "wifi.connect", "Home hatch.token",
        "Home ha.connect", "Home volume=40", "Home sleep =60", "Home wifi.=x", "Home.ha.token=x",
        "Caf\xc3\xa9ts.authkey", "(sdk_token=x)", "Home-wifi.pass x", "Home test.loopback", "Homewifi.pass=x",
        "Home ha.ROOM", "Home wifi.passhunter22", "Homeha.token+=x", "Alpha.Test=1", "HOME.Tzone",
        /* A password's word and '=' starting a word, though no command has that name. */
        "Home wifi pass=" PASS, "Home wifi_pass=x", "Home wifi-pass=x", "Home wifi:pass=x", "Home password=x",
        "Home psk = x", "Home pass=x", "Home KEY=x", "Home token=x", "Home pwd=x", "Home passwd=x",
    };
    static const char *const controls[] = {
        ("Home\twifi.pass " PASS), "Home\nNet", "Home\rNet", "\x1b[2JHome", "Home\x7f", "Home\x01", "Home Net\n",
        "\x1f",
        /* C1 controls (NEL, the 8-bit CSI) and the line and paragraph separators, in UTF-8. */
        ("Home\xc2\x85" "E (1) link.app: x"), ("Home\xc2\x9b" "2J"), "\xc2\x80", "Home\xe2\x80\xa8Net",
        "Home\xe2\x80\xa9",
    };
    static const char *const names[] = {
        "Home Net", "Joe's Caf\xc3\xa9 5G", "\xe5\xae\xb6 Wi-Fi \xf0\x9f\x8f\xa0", "a=b", "E=mc2", "ha.ha",
        "home.lan", "test.lab", "Status Quo", "Power House", "No sleep", "volume 11", "Aloha.lan=1", "Superpower=1",
        "wifi", "ts.net", "sdk-token", "#1 (guest) & co.", "WIFI-PASS", "Network-name-that-is-32-bytes-ok",
        /* A command's name inside a word, a password's word not followed by '=', a no-break space. */
        "Alpha.Test", "Sasha.Test", "Martha.Room", "Aloha.Remote", "Passage=1", "Monkey=1", "Keystone Net",
        ("Caf\xc3\xa9\xc2\xa0" "5G"),
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        ssid_case(commands[i], SSID_COMMAND);
    }
    for (size_t i = 0; i < sizeof(controls) / sizeof(controls[0]); i++) {
        ssid_case(controls[i], SSID_CONTROL);
    }
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        ssid_case(names[i], NULL);
    }
    /* A name in another encoding (bytes that aren't UTF-8, a raw 8-bit CSI among them) is taken, but its value isn't
     * logged: in a log viewer or a terminal those bytes could do what a control character does. */
    static const char *const encoded[] = { ("Home\x9b" "2J"), "\xbc\xd2 Wi-Fi", "Caf\xe9" };
    for (size_t i = 0; i < sizeof(encoded) / sizeof(encoded[0]); i++) {
        char line[64];
        snprintf(line, sizeof(line), "wifi.ssid=%s", encoded[i]);
        assert(!strcmp(run(line), "cmd wifi.ssid -> ok") && !strcmp(s_pending_ssid, encoded[i]));
        snprintf(line, sizeof(line), "wifi.forget=%s", encoded[i]);
        assert(!strcmp(run(line), "cmd wifi.forget -> ok") && !strcmp(forgot, encoded[i]));
    }
    /* A saved network's name holding a setup command and its value, which muse_glue.c forgets at boot; not one
     * holding a command's name alone, a setting's or a password's word and '=', or an '=' after anything else. */
    static const char *const settings[] = {
        ("Home wifi.pass=" PASS), "Homewifi.pass=x", "Home WIFI.PASS = x", "Home wifi.pas=x", "Home;ha.token=x",
        "Home ha.token+=x", "(sdk_token=x)", "Home ts.x=1", "Home.ha.tokn=x",
    };
    static const char *const not_settings[] = {
        "Home wifi.connect", "Home volume=40", "Status=OK", "Home psk=x", "Alpha.Test", "a=b", "E=mc2",
        "Aloha.lan=1", "Home Net", "Superpower=1", "",
    };
    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
        assert(muse_ble_ssid_holds_setting(settings[i]));
    }
    for (size_t i = 0; i < sizeof(not_settings) / sizeof(not_settings[0]); i++) {
        assert(!muse_ble_ssid_holds_setting(not_settings[i]));
    }
    /* One BLE write, and the serial console's line: the same. The phone page sends wifi.pass and wifi.connect after
     * wifi.ssid whatever it answered: nothing is joined. */
    snprintf(s_pending_ssid, sizeof(s_pending_ssid), "%s", "Before");
    snprintf(ssid_set, sizeof(ssid_set), "%s", "Joined");
    const char *write = "wifi.ssid=Home wifi.pass=" PASS "\r\n";
    assert(write_cmd(write, strlen(write)) == 0 && !strcmp(logged(), "cmd wifi.ssid -> " SSID_COMMAND));
    assert(!strcmp(notified, "wifi.ssid: " SSID_COMMAND) && !s_pending_ssid[0]);
    expect("wifi.pass=" PASS, "cmd wifi.pass -> ok", "wifi.pass: ok");
    expect("wifi.connect", "cmd wifi.connect -> error: send wifi.ssid first",
           "wifi.connect: error: send wifi.ssid first");
    assert(!strcmp(ssid_set, "Joined"));
    serial(">wifi.ssid=Home wifi.pass=" PASS "\r>wifi.connect\r>wifi.ssid=Home Net\r>wifi.connect\r");
    assert(strstr(logs, "muse_ble: cmd wifi.ssid -> " SSID_COMMAND "\n"));
    assert(strstr(logs, "muse_ble: cmd wifi.connect -> error: send wifi.ssid first\n"));
    assert(strstr(logs, "muse_ble: cmd wifi.ssid=Home Net -> ok\n") && !strcmp(ssid_set, "Home Net"));
    nothing_left("ssid lines");
}

/* Whether a line run now reaches the central: notified as kept (s_last), or not at all. */
static bool notifies_now(void) {
    char line[16] = "volume=40";
    int before = notifies;
    notified[0] = '\0';
    muse_ble_command(line);
    assert(notifies == before || (notifies == before + 1 && !strcmp(notified, s_last)));
    return notifies > before;
}
/* STATUS's notification goes only to the central that subscribed to it, on an encrypted and authenticated link (what
 * reading STATUS takes), until it unsubscribes or leaves. */
static void notifications(void) {
    connect();
    assert(!notifies_now());
    encrypt(0, true);
    assert(!notifies_now());   /* not subscribed */
    subscribe(1, s_status_handle + 1, 1);
    assert(!notifies_now());   /* to another characteristic */
    subscribe(2, s_status_handle, 1);
    assert(!notifies_now());   /* on another connection */
    subscribe(1, s_status_handle, 1);
    assert(notifies_now());
    subscribe(1, s_status_handle, 0);
    assert(!notifies_now());
    subscribe(1, s_status_handle, 1);
    assert(notifies_now());
    disconnect();
    assert(!notifies_now());
    connect();
    assert(!notifies_now());   /* a new link starts unsubscribed */
    subscribe(1, s_status_handle, 1);
    assert(!notifies_now());   /* and not yet secure */
    encrypt(1, true);
    assert(!notifies_now());   /* encryption failed */
    encrypt(0, false);
    assert(!notifies_now());   /* encrypted, not authenticated */
    encrypt(0, true);
    assert(notifies_now());
    serial(">volume=40\r");   /* the serial console's lines too */
    assert(!strcmp(notified, "volume: ok"));
}

int main(int argc, char **argv) {
    assert(argc == 2);
    unsetenv("TZ");
    s_status_handle = 7;
    connect();
    encrypt(0, true);
    subscribe(1, s_status_handle, 1);
    switch (atoi(argv[1])) {
    case 0: unknown_lines(); break;
    case 1: sdk_token_lines(); break;
    case 2: secret_lines(); break;
    case 3: value_lines(); break;
    case 4: redacted_values(); break;
    case 5: ble_writes(); break;
    case 6: serial_lines(); break;
    case 7: value_forms(); break;
    case 8: notifications(); break;
    case 9: ssid_lines(); break;
    default: return 2;
    }
    return 0;
}
"""


# muse_home_clock.c's world, for CLOCK_TESTS: NVS, the station's netif, esp_netif's SNTP, esp_timer and the log.
CLOCK_FAKE_HEADERS = {
    "lvgl.h": FAKE_HEADERS["lvgl.h"],
    "esp_err.h": PORT_FAKE_HEADERS["esp_err.h"],
    "esp_log.h": PORT_FAKE_HEADERS["esp_log.h"],
    "nvs.h": PORT_FAKE_HEADERS["nvs.h"],
    "freertos/FreeRTOS.h": PORT_FAKE_HEADERS["freertos/FreeRTOS.h"],
    # The zone and server defaults a test build can override with -D.
    "sdkconfig.h": r"""
#pragma once
#define CONFIG_MUSE_HOME_PANEL 1
#ifndef CONFIG_MUSE_HOME_TZ
#define CONFIG_MUSE_HOME_TZ "<+04>-4"
#endif
#ifndef CONFIG_MUSE_HOME_SNTP_SERVER
#define CONFIG_MUSE_HOME_SNTP_SERVER "pool.ntp.org"
#endif
#ifndef CONFIG_MUSE_HOME_SNTP_SERVER_2
#define CONFIG_MUSE_HOME_SNTP_SERVER_2 "time.cloudflare.com"
#endif
#define CONFIG_LWIP_DHCP_GET_NTP_SRV 1
#define CONFIG_LWIP_SNTP_MAX_SERVERS 2
""",
    "esp_netif.h": r"""
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef struct esp_netif_obj esp_netif_t;
typedef struct { struct { uint32_t addr; } ip, netmask, gw; } esp_netif_ip_info_t;
typedef enum { IP_EVENT_STA_GOT_IP, IP_EVENT_STA_LOST_IP } ip_event_t;
size_t esp_netif_get_nr_of_ifs(void);
esp_netif_t *esp_netif_get_handle_from_ifkey(const char *key);
esp_err_t esp_netif_get_ip_info(esp_netif_t *n, esp_netif_ip_info_t *ip);
typedef esp_err_t (*esp_netif_callback_fn)(void *ctx);
esp_err_t esp_netif_tcpip_exec(esp_netif_callback_fn fn, void *ctx);
""",
    "esp_netif_sntp.h": r"""
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <sys/time.h>
#include "esp_err.h"
#include "esp_netif.h"
#include "sdkconfig.h"
typedef void (*esp_sntp_time_cb_t)(struct timeval *tv);
typedef struct esp_sntp_config {
    bool smooth_sync, server_from_dhcp, wait_for_sync, start;
    esp_sntp_time_cb_t sync_cb;
    bool renew_servers_after_new_IP;
    ip_event_t ip_event_to_renew;
    size_t index_of_first_server, num_of_servers;
    const char *servers[CONFIG_LWIP_SNTP_MAX_SERVERS];
} esp_sntp_config_t;
#define ESP_NETIF_SNTP_DEFAULT_CONFIG(server) { .smooth_sync = false, .server_from_dhcp = false, \
    .wait_for_sync = true, .start = true, .sync_cb = NULL, .renew_servers_after_new_IP = false, \
    .ip_event_to_renew = IP_EVENT_STA_GOT_IP, .index_of_first_server = 0, .num_of_servers = 1, .servers = { server } }
esp_err_t esp_netif_sntp_init(const esp_sntp_config_t *config);
esp_err_t esp_netif_sntp_start(void);
""",
    "esp_sntp.h": r"""
#pragma once
#include <stdint.h>
#include "lwip/ip_addr.h"
const char *esp_sntp_getservername(uint8_t idx);
const ip_addr_t *esp_sntp_getserver(uint8_t idx);
void esp_sntp_setservername(uint8_t idx, const char *server);
uint8_t esp_sntp_getreachability(uint8_t idx);
typedef enum { SNTP_SYNC_MODE_IMMED, SNTP_SYNC_MODE_SMOOTH } sntp_sync_mode_t;
void sntp_set_sync_mode(sntp_sync_mode_t sync_mode);
#define esp_sntp_set_sync_mode sntp_set_sync_mode
""",
    "lwip/ip_addr.h": r"""
#pragma once
#include <stdint.h>
#include <stdio.h>
typedef struct { uint32_t addr; } ip_addr_t;   /* host order, unlike lwIP's */
#define ip_addr_isany(a) ((a) == NULL || (a)->addr == 0)
static inline char *ipaddr_ntoa_r(const ip_addr_t *a, char *buf, int len) {
    snprintf(buf, (size_t)len, "%u.%u.%u.%u", (unsigned)(a->addr >> 24), (unsigned)(a->addr >> 16 & 255),
             (unsigned)(a->addr >> 8 & 255), (unsigned)(a->addr & 255));
    return buf;
}
""",
    "esp_timer.h": r"""
#pragma once
#include <stdint.h>
#include "esp_err.h"
typedef struct fake_timer *esp_timer_handle_t;
typedef void (*esp_timer_cb_t)(void *arg);
typedef struct { esp_timer_cb_t callback; void *arg; const char *name; } esp_timer_create_args_t;
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out);
esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t period_us);
esp_err_t esp_timer_restart(esp_timer_handle_t t, uint64_t timeout_us);
esp_err_t esp_timer_stop(esp_timer_handle_t t);
int64_t esp_timer_get_time(void);
""",
}

# muse_home_clock.c (included, for its statics) with time() on a clock of the harness's own.
CLOCK_TESTS = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#define SET_AT 1792576987   /* 2026-10-21 10:03:07 UTC */
static time_t now_s = 1000;   /* a clock nobody has set */
time_t fake_time(time_t *t);
#define time(t) fake_time(t)
#include "muse_home_clock.c"
#undef time
time_t fake_time(time_t *t) {
    if (t) *t = now_s;
    return now_s;
}

/* ---- the log ---- */
static char logs[1 << 16];
static size_t logs_len;
static int lines;
void fake_log(const char *tag, const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    int n = snprintf(logs + logs_len, sizeof(logs) - logs_len, "%s: %s\n", tag, line);
    if (n > 0 && logs_len + (size_t)n < sizeof(logs)) logs_len += (size_t)n;
    lines++;
}
static bool seen(const char *text) { return strstr(logs, text) != NULL; }

/* ---- NVS ---- */
static struct { bool used; char key[16]; char value[128]; } nvs[4];
static int nvs_slot(const char *key, bool make) {
    assert(strlen(key) <= 15);
    for (int i = 0; i < 4; i++) {
        if (nvs[i].used && !strcmp(nvs[i].key, key)) return i;
    }
    for (int i = 0; make && i < 4; i++) {
        if (!nvs[i].used) {
            nvs[i].used = true;
            strcpy(nvs[i].key, key);
            return i;
        }
    }
    assert(!make);
    return -1;
}
static void nvs_put(const char *key, const char *value) { strcpy(nvs[nvs_slot(key, true)].value, value); }
static const char *nvs_value(const char *key) { int i = nvs_slot(key, false); return i < 0 ? NULL : nvs[i].value; }
static esp_err_t nvs_open_err;
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h) {
    (void)mode;
    assert(!strcmp(ns, "muse_home"));
    *h = 1;
    return nvs_open_err;
}
void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len) {
    (void)h;
    int i = nvs_slot(key, false);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    if (strlen(nvs[i].value) >= *len) return ESP_ERR_NVS_INVALID_LENGTH;
    strcpy(out, nvs[i].value);
    return ESP_OK;
}
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *value) {
    (void)h;
    assert(strlen(value) < sizeof(nvs[0].value));
    nvs_put(key, value);
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }

/* ---- the station's netif: none until Link starts Wi-Fi, and no esp_netif call may come before ---- */
struct esp_netif_obj { int unused; };
static struct esp_netif_obj sta;
static size_t ifs;
static uint32_t ip;
size_t esp_netif_get_nr_of_ifs(void) { return ifs; }
esp_netif_t *esp_netif_get_handle_from_ifkey(const char *key) {
    assert(ifs);
    return !strcmp(key, "WIFI_STA_DEF") ? &sta : NULL;
}
esp_err_t esp_netif_get_ip_info(esp_netif_t *n, esp_netif_ip_info_t *info) {
    assert(n == &sta);
    memset(info, 0, sizeof(*info));
    info->ip.addr = ip;
    return ESP_OK;
}

/* ---- esp_netif's SNTP and lwIP's two server slots ---- */
static esp_sntp_config_t sntp_cfg;
static int sntp_inits, sntp_starts, name_sets;
static esp_err_t sntp_init_err;
static struct { const char *name; ip_addr_t addr; uint8_t reach; } slot[CONFIG_LWIP_SNTP_MAX_SERVERS];
esp_err_t esp_netif_sntp_init(const esp_sntp_config_t *config) {
    assert(ifs);
    sntp_inits++;
    if (sntp_init_err) return sntp_init_err;
    sntp_cfg = *config;
    for (size_t i = 0; i < config->num_of_servers; i++) slot[i].name = config->servers[i];
    return ESP_OK;
}
esp_err_t esp_netif_sntp_start(void) {
    assert(sntp_inits && !sntp_init_err && ip);
    sntp_starts++;
    return ESP_OK;
}
const char *esp_sntp_getservername(uint8_t idx) { assert(idx < CONFIG_LWIP_SNTP_MAX_SERVERS); return slot[idx].name; }
const ip_addr_t *esp_sntp_getserver(uint8_t idx) { assert(idx < CONFIG_LWIP_SNTP_MAX_SERVERS); return &slot[idx].addr; }
void esp_sntp_setservername(uint8_t idx, const char *server) {
    assert(idx < CONFIG_LWIP_SNTP_MAX_SERVERS);
    slot[idx].name = server;
    name_sets++;
}
/* lwIP's reachability shift registers (RFC 5905): bit 0, the last request to that server was answered. */
uint8_t esp_sntp_getreachability(uint8_t idx) { assert(idx < CONFIG_LWIP_SNTP_MAX_SERVERS); return slot[idx].reach; }
static sntp_sync_mode_t sync_mode;   /* IDF's default, immediate */
void sntp_set_sync_mode(sntp_sync_mode_t mode) { sync_mode = mode; }
static int execs;
esp_err_t esp_netif_tcpip_exec(esp_netif_callback_fn fn, void *ctx) { execs++; return fn(ctx); }
/* Slot i's server answered: IDF's sync callback, then the reachability bit sntp_recv() sets after it. */
static void answer(int i) {
    sntp_cfg.sync_cb(NULL);
    slot[i].reach |= 1;
}
/* lwIP's dhcp_set_ntp_servers() at each DHCP ACK, a renewal's too: an offered server takes slot 0 by address and clears
 * the others; none leaves them as they are. */
static void dhcp_ack(uint32_t ntp) {
    if (!ntp) return;
    for (int i = 0; i < CONFIG_LWIP_SNTP_MAX_SERVERS; i++) {
        slot[i].name = NULL;
        slot[i].addr.addr = 0;
    }
    slot[0].addr.addr = ntp;
}
/* lwIP's DNS lookup for a name SNTP resolved. */
static void resolved(int i, uint32_t addr) { assert(slot[i].name); slot[i].addr.addr = addr; }
/* Never one name in two slots, which stops lwIP's SNTP after a failed lookup. */
static void one_name_each(void) {
    assert(!slot[0].name || !slot[1].name || strcmp(slot[0].name, slot[1].name));
}
static bool holds(int i, const char *name) { return slot[i].name && !strcmp(slot[i].name, name); }
static bool empty(int i) { return !slot[i].name && !slot[i].addr.addr; }

/* ---- esp_timer ---- */
struct fake_timer { esp_timer_cb_t cb; void *arg; bool running; uint64_t period; };
static struct fake_timer poll_timer;
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out) {
    poll_timer.cb = args->callback;
    poll_timer.arg = args->arg;
    *out = &poll_timer;
    return ESP_OK;
}
esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t period_us) {
    t->running = true;
    t->period = period_us;
    return ESP_OK;
}
esp_err_t esp_timer_restart(esp_timer_handle_t t, uint64_t timeout_us) {
    assert(t->running);
    t->period = timeout_us;
    return ESP_OK;
}
esp_err_t esp_timer_stop(esp_timer_handle_t t) { t->running = false; return ESP_OK; }
static int64_t now_us;   /* esp_timer's clock: each tick of the poll timer advances it by the timer's period */
int64_t esp_timer_get_time(void) { return now_us; }
static void ticks(int n) {
    while (n-- > 0 && poll_timer.running) {
        now_us += (int64_t)poll_timer.period;
        poll_timer.cb(poll_timer.arg);
        one_name_each();
    }
}

/* ---- the cases ---- */
static const char *zone(void) { return getenv("TZ"); }

/* POSIX TZ strings, and what isn't one (an Olson name above all). */
static void zone_strings(void) {
    static const char *const good[] = {
        "", "UTC0", "<+04>-4", "GST-4", "EST5EDT", "EST5EDT,M3.2.0,M11.1.0", "CET-1CEST,M3.5.0,M10.5.0/3", "IST-5:30",
        "<+0545>-5:45", "NZST-12NZDT,M9.5.0,M4.1.0/3", "GMT0BST,M3.5.0/1,M10.5.0", "<-03>3", "UTC0:00:00",
        "EST5EDT4,J60/2:00:00,300/1", "abc+1", "ABCDEFGHIJ0",
        "<+0123456>-12:34:56<+0123456>-11:34:56,M10.5.0/167:59:59,M3.5.0",   /* 63 characters */
    };
    static const char *const bad[] = {
        "Asia/Dubai", "UTC", "<+04>", "<+04-4", "U0", "<ab>1", "UTC25", "UTC0:0", "UTC0:", "UTC0:60", "EST5EDT,M3.2.0",
        "EST5EDT,M13.1.0,M11.1.0", "EST5EDT,M3.6.0,M11.1.0", "EST5EDT,M3.2.7,M11.1.0", "EST5EDT,J0,J365",
        "EST5EDT,366,1", "EST5EDT,M3.2.0/168,M11.1.0", "EST5EDT,M3.2.0/-1,M11.1.0", "CET-1CEST,M3.5.0,M10.5.0/3x",
        "<+04>-4,M3.2.0,M11.1.0",
        "UTC 0", " UTC0", "UTC0 ", ":UTC0", "ABCDEFGHIJK0", "UTC0\"", "UTC0\\", "UTC0\n",
        "<+0123456>-12:34:56<+0123456>-11:34:56,M10.5.0/167:59:59,M12.5.0",   /* 64 */
    };
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        if (!tz_valid(good[i])) { printf("refused: %s\n", good[i]); abort(); }
    }
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        if (tz_valid(bad[i])) { printf("taken: %s\n", bad[i]); abort(); }
    }
}

/* Without a key the Kconfig zone; home.tz saves a zone and applies it at once; a key wins, even empty. */
static void zone_settings(void) {
    muse_home_clock_start();
    assert(zone() && !strcmp(zone(), "<+04>-4") && !strcmp(s_tz, "<+04>-4") && !nvs_value("tz"));
    assert(muse_home_clock_minutes() == -1);   /* nobody has set the clock */
    now_s = SET_AT;
    assert(muse_home_clock_minutes() == 14 * 60 + 3);
    char res[48];   /* muse_ble.c's room for it */
    assert(muse_home_clock_command("home.tz", "CET-1CEST,M3.5.0,M10.5.0/3", res, sizeof(res)) && !strcmp(res, "ok"));
    assert(!strcmp(nvs_value("tz"), "CET-1CEST,M3.5.0,M10.5.0/3") && !strcmp(zone(), "CET-1CEST,M3.5.0,M10.5.0/3"));
    assert(muse_home_clock_minutes() == 12 * 60 + 3);   /* summer time until 25 October */
    assert(muse_home_clock_command("home.tz", "Asia/Dubai", res, sizeof(res)));
    assert(!strcmp(res, "error: not a POSIX TZ (e.g. <+04>-4)"));
    assert(!strcmp(nvs_value("tz"), "CET-1CEST,M3.5.0,M10.5.0/3") && muse_home_clock_minutes() == 12 * 60 + 3);
    assert(muse_home_clock_command("home.tz", "", res, sizeof(res)) && !strcmp(res, "ok"));
    assert(!strcmp(nvs_value("tz"), "") && !strcmp(zone(), "UTC0") && muse_home_clock_minutes() == 10 * 60 + 3);
    assert(muse_home_clock_command("home.tz", NULL, res, sizeof(res)) && !strcmp(res, "ok") && !strcmp(zone(), "UTC0"));
    assert(!muse_home_clock_command("home.tzx", "UTC0", res, sizeof(res)));
    assert(!muse_home_clock_command("ha.url", "http://192.0.2.10:8123", res, sizeof(res)));
    load_zone();   /* the next boot: the empty key over the Kconfig zone */
    assert(!strcmp(zone(), "UTC0") && !strcmp(s_tz, ""));
    nvs_put("tz", "<+04>-4");
    load_zone();
    assert(!strcmp(zone(), "<+04>-4") && muse_home_clock_minutes() == 14 * 60 + 3);
    nvs_put("tz", "Asia/Dubai");
    load_zone();
    assert(!strcmp(zone(), "UTC0") && seen("time zone \"Asia/Dubai\" isn't a POSIX TZ string: UTC"));
    nvs_put("tz", "<+04>-4,M3.2.0,M11.1.0 from a firmware that took longer zones than this one does");
    load_zone();   /* a key NVS can't read is there all the same: empty, as Home Assistant's settings are */
    assert(!strcmp(zone(), "UTC0") && !strcmp(s_tz, "") && seen("time zone unreadable (error): UTC"));
    nvs_open_err = ESP_ERR_NVS_NOT_INITIALIZED;
    load_zone();   /* no NVS to read: the Kconfig zone */
    assert(!strcmp(zone(), "<+04>-4") && !strcmp(s_tz, "<+04>-4"));
}

/* SNTP is set up once the netif exists, with our first server and DHCP's, started once there's an address, and the first
 * sync, which steps the clock, logs one line naming the server that answered; until then no time. Ours goes beside
 * DHCP's server, after every lease, and doesn't turn while DHCP's holds the first slot. */
static void sntp_sequence(void) {
    muse_home_clock_start();
    assert(poll_timer.running && poll_timer.period == 250000);
    ticks(10);
    assert(!sntp_inits);
    ifs = 1;
    ticks(1);
    assert(sntp_inits == 1 && !sntp_starts && sntp_cfg.num_of_servers == 1);
    assert(!strcmp(sntp_cfg.servers[0], "pool.ntp.org"));
    assert(!sntp_cfg.start && !sntp_cfg.wait_for_sync);
    assert(sntp_cfg.server_from_dhcp && !sntp_cfg.renew_servers_after_new_IP);   /* esp_netif's renew named it twice */
    assert(!sntp_cfg.smooth_sync && sntp_cfg.sync_cb && holds(0, "pool.ntp.org") && empty(1));
    ticks(200);
    assert(sntp_inits == 1 && !sntp_starts && holds(0, "pool.ntp.org") && !name_sets);   /* no turn before SNTP runs */
    dhcp_ack(0xc0a85601);   /* DHCP's lease, with its NTP server */
    ip = 0xc0a856d4;
    ticks(1);
    assert(sntp_starts == 1 && slot[0].addr.addr == 0xc0a85601 && !slot[0].name && holds(1, "pool.ntp.org"));
    ticks(800);   /* 200 s without an answer: DHCP's server stays first, ours beside it */
    assert(sntp_starts == 1 && poll_timer.running && !seen("clock set") && muse_home_clock_minutes() == -1);
    assert(holds(1, "pool.ntp.org") && name_sets == 1);
    char json[192];
    muse_home_clock_json(json, sizeof(json));
    assert(!strcmp(json, "{\"set\":false,\"time\":null,\"tz\":\"<+04>-4\",\"syncs\":0,\"ntp\":null}"));
    resolved(1, 0xcb007107);
    now_s = SET_AT;
    assert(sync_mode == SNTP_SYNC_MODE_IMMED);   /* the first sync steps the clock */
    answer(0);
    assert(sync_mode == SNTP_SYNC_MODE_SMOOTH);   /* later ones slew it */
    ticks(1);
    assert(seen("muse_home: clock set: 2026-10-21 14:03:07, time zone <+04>-4 (SNTP from 192.168.86.1)\n"));
    int n = lines, sets = name_sets;
    assert(poll_timer.running && poll_timer.period == 60000000);   /* now only the servers, once a minute */
    ticks(10);
    assert(lines == n && name_sets == sets && muse_home_clock_minutes() == 14 * 60 + 3);
    muse_home_clock_json(json, sizeof(json));
    assert(!strcmp(json, "{\"set\":true,\"time\":\"2026-10-21 14:03:07\",\"tz\":\"<+04>-4\",\"syncs\":1,"
                         "\"ntp\":\"192.168.86.1\"}"));
    dhcp_ack(0xc0a85601);   /* a renewal: the same address, so no IP event, and slot 1 cleared */
    assert(empty(1));
    ticks(1);
    assert(holds(1, "pool.ntp.org") && name_sets == sets + 1 && lines == n);
    dhcp_ack(0);   /* a lease without one leaves the slots */
    ticks(5);
    assert(holds(1, "pool.ntp.org") && name_sets == sets + 1);
    slot[0].reach = 0;   /* an hour on, DHCP's server silent and ours answering: the console says so, the log doesn't */
    answer(1);
    ticks(1);
    muse_home_clock_json(json, sizeof(json));
    assert(strstr(json, "\"syncs\":2,\"ntp\":\"pool.ntp.org\"}") && lines == n);
    slot[1].name = "a\"b\\c";
    answer(1);
    ticks(1);
    muse_home_clock_json(json, sizeof(json));
    assert(strstr(json, "\"ntp\":\"a?b?c\"}"));
}

/* A network whose DHCP offers no NTP server: one name of ours at a time in the first slot, the second never filled:
 * pool.ntp.org, then Cloudflare's 20 s after SNTP starts without an answer, then each in turn every 150 s until one
 * answers; the line names it, and it stays while it answers within the hour lwIP waits and 150 s. */
static void sntp_without_dhcps_server(void) {
    muse_home_clock_start();
    ifs = 1;
    ticks(1);
    dhcp_ack(0);
    ip = 0xc0a856d4;
    ticks(1);   /* started */
    assert(sntp_starts == 1 && holds(0, "pool.ntp.org") && empty(1));
    resolved(0, 0xcb007107);
    ticks(79);
    assert(holds(0, "pool.ntp.org") && empty(1) && !name_sets);
    ticks(1);   /* 20 s: pool.ntp.org's server silent */
    assert(holds(0, "time.cloudflare.com") && empty(1) && name_sets == 1);
    ticks(599);
    assert(holds(0, "time.cloudflare.com") && name_sets == 1);
    ticks(1);   /* 150 s on, neither has answered */
    assert(holds(0, "pool.ntp.org") && empty(1) && name_sets == 2);
    ticks(600);
    assert(holds(0, "time.cloudflare.com") && name_sets == 3);
    now_s = SET_AT;
    answer(0);   /* Cloudflare's answers */
    ticks(1);
    assert(seen("(SNTP from time.cloudflare.com)\n") && poll_timer.period == 60000000);
    ticks(60);   /* an hour of minute polls, then its hourly answer */
    answer(0);
    ticks(1);
    assert(holds(0, "time.cloudflare.com") && name_sets == 3);
    ticks(62);   /* no answer for an hour and 150 s: pool.ntp.org's turn */
    assert(holds(0, "time.cloudflare.com") && name_sets == 3);
    ticks(1);
    assert(holds(0, "pool.ntp.org") && empty(1) && name_sets == 4);
}

/* When lwIP's reachability doesn't tell which server answered (no bit set, or more than one), the line and the console
 * name the first server, and the line says it's that. */
static void sntp_first_server(void) {
    muse_home_clock_start();
    ifs = 1;
    ip = 0xc0a856d4;
    ticks(2);
    now_s = SET_AT;
    sntp_cfg.sync_cb(NULL);
    ticks(1);
    assert(seen("muse_home: clock set: 2026-10-21 14:03:07, time zone <+04>-4 (SNTP, first server pool.ntp.org)\n"));
    char json[192];
    muse_home_clock_json(json, sizeof(json));
    assert(strstr(json, "\"syncs\":1,\"ntp\":\"pool.ntp.org\"}"));
    dhcp_ack(0xc0a85601);   /* a renewal with DHCP's server: ours beside it */
    ticks(1);
    assert(holds(1, "pool.ntp.org"));
    slot[0].reach = slot[1].reach = 1;
    sntp_cfg.sync_cb(NULL);
    ticks(1);
    muse_home_clock_json(json, sizeof(json));
    assert(strstr(json, "\"syncs\":2,\"ntp\":\"192.168.86.1\"}"));
    slot[0].reach = 0;
    sntp_cfg.sync_cb(NULL);
    ticks(1);
    muse_home_clock_json(json, sizeof(json));
    assert(strstr(json, "\"syncs\":3,\"ntp\":\"pool.ntp.org\"}") && execs == 3);
}

/* One name of our own (the second empty or the first one's in any case, a trailing dot aside, or the first empty): in
 * slot 0 alone, with nothing to turn to however long it goes unanswered, and in slot 1 beside DHCP's server. */
static void one_name(void) {
    muse_home_clock_start();
    ifs = 1;
    ticks(1);
    assert(sntp_cfg.num_of_servers == 1 && holds(0, sntp_cfg.servers[0]) && empty(1));
    const char *ours = sntp_cfg.servers[0];
    ip = 0xc0a856d4;
    ticks(2000);   /* 500 s */
    assert(holds(0, ours) && empty(1) && !name_sets);
    dhcp_ack(0xc0a85601);
    ticks(5);
    assert(slot[0].addr.addr == 0xc0a85601 && !slot[0].name && holds(1, ours) && name_sets == 1);
}

/* A setup that fails is tried again on the next tick, with one warning. */
static void sntp_retry(void) {
    muse_home_clock_start();
    ifs = 1;
    sntp_init_err = ESP_FAIL;
    ticks(5);
    assert(sntp_inits == 5 && lines == 1 && seen("SNTP not set up (error): no clock yet"));
    sntp_init_err = ESP_OK;
    ip = 0xc0a856d4;
    ticks(2);
    assert(sntp_inits == 6 && sntp_starts == 1 && lines == 1);
}

/* The console's clock at its longest. */
static void longest_json(void) {
    memset(s_tz, 'A', sizeof(s_tz) - 1);
    memset(s_server, '9', sizeof(s_server) - 1);
    s_syncs = UINT32_MAX;
    now_s = SET_AT;
    char json[512];
    printf("%d\n", muse_home_clock_json(json, sizeof(json)));
}

/* A Kconfig zone that isn't one, and no server of our own: UTC, and DHCP's server only. */
static void bad_seeds(void) {
    muse_home_clock_start();
    assert(!strcmp(zone(), "UTC0") && !strcmp(s_tz, ""));
    assert(seen("time zone \"Asia/Dubai\" isn't a POSIX TZ string: UTC"));
    ifs = 1;
    ticks(1);
    assert(sntp_inits == 1 && sntp_cfg.num_of_servers == 0 && !sntp_cfg.renew_servers_after_new_IP);
    assert(sntp_cfg.server_from_dhcp && empty(0) && empty(1));
    dhcp_ack(0xc0a85601);
    ip = 0xc0a856d4;
    ticks(10);
    assert(sntp_starts == 1 && slot[0].addr.addr == 0xc0a85601 && empty(1) && !name_sets);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    unsetenv("TZ");
    switch (atoi(argv[1])) {
    case 0: zone_strings(); break;
    case 1: zone_settings(); break;
    case 2: sntp_sequence(); break;
    case 3: sntp_retry(); break;
    case 4: longest_json(); break;
    case 5: bad_seeds(); break;
    case 6: sntp_without_dhcps_server(); break;
    case 7: sntp_first_server(); break;
    case 8: one_name(); break;
    default: return 2;
    }
    return 0;
}
"""


# For HomeClockOnLwip: the lwIP options IDF's dns.c, sntp.c and timeouts.c read, as the P4 builds have them, on a host
# with no stack below UDP, which the harness plays; and esp_sntp.h over lwIP's own SNTP.
CLOCK_LWIPOPTS = r"""
#pragma once
#include <stdlib.h>
#define NO_SYS 1
#define LWIP_DONT_PROVIDE_BYTEORDER_FUNCTIONS 1   /* the host libc has htons() and the rest */
#define LWIP_TIMERS 1
#define SYS_LIGHTWEIGHT_PROT 0
#define LWIP_IPV4 1
#define LWIP_IPV6 1
#define LWIP_ND6 0
#define LWIP_IPV6_REASS 0
#define LWIP_IPV6_FRAG 0
#define LWIP_IPV6_MLD 0
#define LWIP_IPV6_DHCP6 0
#define LWIP_IPV6_AUTOCONFIG 0
#define LWIP_IPV6_SCOPES 0
#define LWIP_ICMP6 0
#define LWIP_UDP 1
#define LWIP_TCP 0
#define LWIP_DNS 1
#define LWIP_ARP 0
#define LWIP_ETHERNET 0
#define LWIP_ICMP 0
#define LWIP_RAW 0
#ifndef LWIP_DHCP
#define LWIP_DHCP 0   /* sntp.c alone has it, for dhcp_set_ntp_servers(): DHCP's timers would always be pending */
#endif
#define LWIP_DHCP_DOES_ACD_CHECK 0
#define LWIP_AUTOIP 0
#define LWIP_ACD 0
#define LWIP_IGMP 0
#define IP_REASSEMBLY 0
#define IP_FRAG 0
#define LWIP_NETCONN 0
#define LWIP_SOCKET 0
#define LWIP_STATS 0
#define MEM_LIBC_MALLOC 1
#define MEMP_MEM_MALLOC 1
#define MEM_ALIGNMENT 4
#define LWIP_NETIF_API 0
#define LWIP_HAVE_LOOPIF 0
#define LWIP_ASSERT_CORE_LOCKED()
#define ESP_LWIP 1
#define ESP_DNS 1
#define ESP_LWIP_DNS_TIMERS_ONDEMAND 1
#define LWIP_DNS_SUPPORT_MDNS_QUERIES 1
#define DNS_MAX_SERVERS 3
#define DNS_FALLBACK_SERVER_INDEX (DNS_MAX_SERVERS - 1)
#define DNS_MAX_HOST_IP 1
#define LWIP_DNS_SETSERVER_WITH_NETIF 0
#define ESP_LWIP_FALLBACK_DNS_PREFER_IPV4 0
#define SNTP_GET_SERVERS_FROM_DHCP 1
#define SNTP_SERVER_DNS 1
#define SNTP_MAX_SERVERS 2
#define SNTP_STARTUP_DELAY 1
#define SNTP_STARTUP_DELAY_FUNC (LWIP_RAND() % 5000)
#define SNTP_SUPPRESS_DELAY_CHECK
#define SNTP_UPDATE_DELAY 3600000
void harness_set_time(unsigned sec, unsigned us);
#define SNTP_SET_SYSTEM_TIME_US(sec, us) harness_set_time((sec), (us))
#define LWIP_RAND() ((u32_t)rand())
"""
CLOCK_LWIP_CC = r"""
#pragma once
#include <stdio.h>
#include <stdlib.h>
#define LWIP_PLATFORM_DIAG(x) do { printf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) do { printf("lwIP assert: %s at %s:%d\n", x, __FILE__, __LINE__); abort(); } while (0)
#define LWIP_NO_UNISTD_H 1
"""
CLOCK_LWIP_SNTP_H = r"""
#pragma once
#include "lwip/apps/sntp.h"
#define esp_sntp_getservername sntp_getservername
#define esp_sntp_getserver sntp_getserver
#define esp_sntp_setservername sntp_setservername
#define esp_sntp_getreachability sntp_getreachability
typedef enum { SNTP_SYNC_MODE_IMMED, SNTP_SYNC_MODE_SMOOTH } sntp_sync_mode_t;   /* IDF's, around lwIP's SNTP */
void sntp_set_sync_mode(sntp_sync_mode_t sync_mode);
#define esp_sntp_set_sync_mode sntp_set_sync_mode
"""

# muse_home_clock.c (included, for its statics) over IDF's lwIP, on a millisecond clock, with the harness's UDP, DNS
# server and NTP servers, and DHCP's NTP server through lwIP's dhcp_set_ntp_servers().
CLOCK_LWIP_TESTS = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#define SET_AT 1792576987u   /* 2026-10-21 10:03:07 UTC */
static time_t now_s = 1000;   /* a clock nobody has set */
time_t fake_time(time_t *t);
#define time(t) fake_time(t)
#include "muse_home_clock.c"
#undef time
#include "lwip/dns.h"
#include "lwip/ip.h"
#include "lwip/pbuf.h"
#include "lwip/timeouts.h"
#include "lwip/udp.h"
time_t fake_time(time_t *t) {
    if (t) *t = now_s;
    return now_s;
}

static char logs[1 << 14];
void fake_log(const char *tag, const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    size_t n = strlen(logs);
    snprintf(logs + n, sizeof(logs) - n, "%s: %s\n", tag, line);
}
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h) {
    (void)ns; (void)mode; (void)h;
    return ESP_ERR_NVS_NOT_FOUND;
}
void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len) {
    (void)h; (void)key; (void)out; (void)len;
    return ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *value) {
    (void)h; (void)key; (void)value;
    return ESP_FAIL;
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }

/* ip.c's ip_input() hands packets on to these: none come in. */
err_t ip4_input(struct pbuf *p, struct netif *inp) { (void)p; (void)inp; abort(); }
err_t ip6_input(struct pbuf *p, struct netif *inp) { (void)p; (void)inp; abort(); }

/* ---- the millisecond clock, with esp_timer on it ---- */
static u32_t now_ms;
u32_t sys_now(void) { return now_ms; }
struct fake_timer { esp_timer_cb_t cb; void *arg; bool running; u32_t period, due; };
static struct fake_timer poll_timer;
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out) {
    poll_timer.cb = args->callback;
    poll_timer.arg = args->arg;
    *out = &poll_timer;
    return ESP_OK;
}
esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t period_us) {
    t->running = true;
    t->period = (u32_t)(period_us / 1000);
    t->due = now_ms + t->period;
    return ESP_OK;
}
esp_err_t esp_timer_restart(esp_timer_handle_t t, uint64_t timeout_us) {
    assert(t->running);
    return esp_timer_start_periodic(t, timeout_us);
}
esp_err_t esp_timer_stop(esp_timer_handle_t t) { t->running = false; return ESP_OK; }
int64_t esp_timer_get_time(void) { return (int64_t)now_ms * 1000; }

/* ---- the station, and esp_netif's SNTP as esp_netif_sntp.c sets lwIP up (its renew at a new address too) ---- */
struct esp_netif_obj { int unused; };
static struct esp_netif_obj sta;
static uint32_t sta_ip;
size_t esp_netif_get_nr_of_ifs(void) { return 1; }
esp_netif_t *esp_netif_get_handle_from_ifkey(const char *key) { return !strcmp(key, "WIFI_STA_DEF") ? &sta : NULL; }
esp_err_t esp_netif_get_ip_info(esp_netif_t *n, esp_netif_ip_info_t *info) {
    assert(n == &sta);
    memset(info, 0, sizeof(*info));
    info->ip.addr = sta_ip;
    return ESP_OK;
}
static esp_sntp_time_cb_t sync_cb;
static esp_sntp_config_t renew;
esp_err_t esp_netif_sntp_init(const esp_sntp_config_t *config) {
    sync_cb = config->sync_cb;
    sntp_setoperatingmode(SNTP_OPMODE_POLL);
    for (size_t i = 0; i < config->num_of_servers; i++) sntp_setservername((u8_t)i, config->servers[i]);
    sntp_servermode_dhcp(config->server_from_dhcp);
    if (config->renew_servers_after_new_IP) renew = *config;
    return ESP_OK;
}
esp_err_t esp_netif_sntp_start(void) {
    sntp_stop();
    sntp_init();
    return ESP_OK;
}
void dhcp_set_ntp_servers(u8_t num, const ip4_addr_t *server);   /* sntp.c's, built with LWIP_DHCP */
/* DHCP's lease: its NTP server (none: 0) to lwIP's dhcp_set_ntp_servers(), then the address and IP_EVENT_STA_GOT_IP. */
static void lease(u32_t ntp, u32_t addr) {
    ip4_addr_t server;
    ip4_addr_set_u32(&server, lwip_htonl(ntp));
    dhcp_set_ntp_servers(ntp ? 1 : 0, &server);
    if (addr != sta_ip) {
        sta_ip = addr;
        for (size_t i = 0; renew.renew_servers_after_new_IP && i < renew.num_of_servers; i++) {
            sntp_setservername((u8_t)(i + renew.index_of_first_server), renew.servers[i]);
        }
    }
}
/* SNTP sets the clock through SNTP_SET_SYSTEM_TIME_US, as IDF's sntp_set_system_time() does: its sntp_sync_time()
 * steps the clock in immediate mode, and in smooth mode slews a difference adjtime() takes (under 35 minutes) and steps
 * a bigger one; then it calls back. */
static sntp_sync_mode_t sync_mode;   /* IDF's default, immediate */
void sntp_set_sync_mode(sntp_sync_mode_t mode) { sync_mode = mode; }
static int clock_sets, slews;
void harness_set_time(unsigned sec, unsigned us) {
    long long delta = (long long)sec - (long long)now_s;
    if (sync_mode == SNTP_SYNC_MODE_SMOOTH && delta > -2146 && delta < 2146) {
        slews++;
    } else {
        now_s = sec;
    }
    clock_sets++;
    struct timeval tv = { .tv_sec = sec, .tv_usec = (suseconds_t)us };
    if (sync_cb) sync_cb(&tv);
}
/* On lwIP's task, which here is the harness's own. */
esp_err_t esp_netif_tcpip_exec(esp_netif_callback_fn fn, void *ctx) { return fn(ctx); }

/* ---- UDP: the DNS server and the NTP servers answer 3 ms later, or not at all ---- */
static enum { DNS_SILENT, DNS_SERVFAIL, DNS_ANSWERS } dns_mode;
static bool pool_up, second_up;   /* pool.ntp.org's server and time.cloudflare.com's (DHCP's never answers) */
static ip_addr_t dns_server, pool_addr, second_addr;
static int dns_queries, ntp_requests;
typedef struct { struct udp_pcb *pcb; ip_addr_t from; u16_t port; u8_t data[512]; u16_t len; u32_t due; bool live; } packet_t;
static packet_t queue[64];

struct udp_pcb *udp_new_ip_type(u8_t type) { (void)type; return calloc(1, sizeof(struct udp_pcb)); }
err_t udp_bind(struct udp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port) {
    (void)ipaddr;
    pcb->local_port = port;
    return ERR_OK;
}
void udp_recv(struct udp_pcb *pcb, udp_recv_fn recv, void *recv_arg) {
    pcb->recv = recv;
    pcb->recv_arg = recv_arg;
}
void udp_remove(struct udp_pcb *pcb) { pcb->recv = NULL; }   /* kept: an answer on its way may name it */

static packet_t *answer(struct udp_pcb *pcb, const ip_addr_t *from, u16_t port, struct pbuf *p) {
    for (size_t i = 0; i < sizeof(queue) / sizeof(queue[0]); i++) {
        if (!queue[i].live) {
            packet_t *k = &queue[i];
            memset(k, 0, sizeof(*k));
            k->live = true;
            k->pcb = pcb;
            k->from = *from;
            k->port = port;
            k->len = pbuf_copy_partial(p, k->data, sizeof(k->data) - 16, 0);
            k->due = now_ms + 3;
            return k;
        }
    }
    abort();
}
/* Whether a DNS query asks for time.cloudflare.com, whose labels hold "cloudflare". */
static bool asks_second(const u8_t *query, u16_t len) {
    static const char label[] = "\x0a" "cloudflare";
    for (u16_t i = 12; i + sizeof(label) - 1 <= len; i++) {
        if (!memcmp(query + i, label, sizeof(label) - 1)) return true;
    }
    return false;
}
err_t udp_sendto(struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *dst, u16_t port) {
    if (port == 53) {
        dns_queries++;
        if (dns_mode == DNS_SILENT) return ERR_OK;
        packet_t *k = answer(pcb, dst, port, p);
        k->data[2] |= 0x80;   /* a response */
        bool a = k->data[k->len - 3] == 1;   /* QTYPE A */
        if (dns_mode == DNS_SERVFAIL || !a) {
            k->data[3] = (u8_t)((k->data[3] & 0xf0) | 2);   /* SERVFAIL, and no AAAA record */
        } else {
            static const u8_t rr[] = { 0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4 };
            u32_t v4 = ip4_addr_get_u32(ip_2_ip4(asks_second(k->data, k->len) ? &second_addr : &pool_addr));
            k->data[7] = 1;   /* one answer */
            memcpy(k->data + k->len, rr, sizeof(rr));
            memcpy(k->data + k->len + sizeof(rr), &v4, 4);
            k->len = (u16_t)(k->len + sizeof(rr) + 4);
        }
    } else {
        assert(port == 123 && p->tot_len == 48);
        ntp_requests++;
        if ((pool_up && ip_addr_eq(dst, &pool_addr)) || (second_up && ip_addr_eq(dst, &second_addr))) {
            packet_t *k = answer(pcb, dst, port, p);
            u32_t xmit = lwip_htonl(SET_AT + 2208988800u);
            k->data[0] = 0x24;   /* version 4, a server */
            k->data[1] = 2;      /* stratum */
            memcpy(k->data + 40, &xmit, 4);
        }
    }
    return ERR_OK;
}

static bool holds(int i, const char *name) { return sntp_getservername((u8_t)i) && !strcmp(sntp_getservername((u8_t)i), name); }

/* ---- the run: lwIP's timers, the answers and the clock's poll, a millisecond at a time ---- */
static bool one_name_twice;   /* the control's slots */
static bool stalled;   /* nothing pending in lwIP at some point while SNTP ran: it had stopped */
static void run(u32_t ms) {
    for (u32_t end = now_ms + ms; now_ms < end;) {
        now_ms++;
        for (size_t i = 0; i < sizeof(queue) / sizeof(queue[0]); i++) {
            packet_t *k = &queue[i];
            if (k->live && k->due <= now_ms) {
                k->live = false;
                struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, k->len, PBUF_RAM);
                pbuf_take(p, k->data, k->len);
                if (k->pcb->recv) {
                    k->pcb->recv(k->pcb->recv_arg, k->pcb, p, &k->from, k->port);
                } else {
                    pbuf_free(p);
                }
            }
        }
        sys_check_timeouts();
        if (poll_timer.running && poll_timer.due <= now_ms) {
            poll_timer.due += poll_timer.period;
            poll_timer.cb(poll_timer.arg);
        }
        if (sntp_enabled() && sys_timeouts_sleeptime() == SYS_TIMEOUTS_SLEEPTIME_INFINITE) stalled = true;
        assert(one_name_twice || !sntp_getservername(0) || !holds(1, sntp_getservername(0)));
    }
}

static void boot(void) {
    srand(1);
    IP_ADDR4(&dns_server, 192, 168, 86, 1);
    IP_ADDR4(&pool_addr, 203, 0, 113, 7);
    IP_ADDR4(&second_addr, 203, 0, 113, 8);
    sys_timeouts_init();
    dns_init();
    dns_setserver(0, &dns_server);
    muse_home_clock_start();
    run(1000);
}

/* DNS failing for ten minutes, silent or with SERVFAIL, after a lease with DHCP's NTP server (which never answers) or
 * none: SNTP keeps a timer the whole time, at its own pace (a query a round trip, as two names in the slots gave a
 * resolver answering SERVFAIL at once, would be some 200,000), and sets the clock within five minutes of DNS working
 * again. */
static void outage(bool servfail, u32_t dhcp_ntp) {
    boot();
    dns_mode = servfail ? DNS_SERVFAIL : DNS_SILENT;
    lease(dhcp_ntp, 0xc0a856d4);
    run(10 * 60 * 1000);
    printf("%d DNS queries in 10 minutes\n", dns_queries);
    /* DHCP's server, silent, paces its turn with a 15 s timeout; a silent DNS has four tries a lookup. */
    assert(!stalled && !clock_sets && dns_queries > 2 && dns_queries < (dhcp_ntp ? 200 : 100));
    if (dhcp_ntp) {
        assert(holds(1, "pool.ntp.org"));
    } else {
        assert((holds(0, "pool.ntp.org") || holds(0, "time.cloudflare.com")) && !sntp_getservername(1));
    }
    dns_mode = DNS_ANSWERS;
    pool_up = second_up = true;
    for (int s = 0; s < 300 && !clock_sets; s++) run(1000);
    assert(!stalled && clock_sets == 1 && s_syncs == 1);
    run(1000);
    assert(strstr(logs, "muse_home: clock set: 2026-10-21 14:03:07, time zone <+04>-4 (SNTP from pool.ntp.org)\n") ||
           (!dhcp_ntp && strstr(logs, "muse_home: clock set: 2026-10-21 14:03:07, time zone <+04>-4 (SNTP from "
                                      "time.cloudflare.com)\n")));
    if (dhcp_ntp) {
        lease(dhcp_ntp, 0xc0a856d4);   /* a renewal: slot 1 cleared, and no IP event */
        assert(!sntp_getservername(1));
        run(61 * 1000);
        assert(holds(1, "pool.ntp.org"));
    }
}

/* The control: both slots naming pool.ntp.org, as esp_netif's renew left them. One failed lookup and lwIP has nothing
 * pending: SNTP stopped, and DNS working again doesn't start it. */
static void control(bool servfail) {
    one_name_twice = true;
    srand(1);
    IP_ADDR4(&dns_server, 192, 168, 86, 1);
    IP_ADDR4(&pool_addr, 203, 0, 113, 7);
    sys_timeouts_init();
    dns_init();
    dns_setserver(0, &dns_server);
    dns_mode = servfail ? DNS_SERVFAIL : DNS_SILENT;
    sntp_setoperatingmode(SNTP_OPMODE_POLL);
    sntp_setservername(0, "pool.ntp.org");
    sntp_setservername(1, "pool.ntp.org");
    sntp_init();
    run(10 * 60 * 1000);
    assert(stalled);
    dns_mode = DNS_ANSWERS;
    pool_up = true;
    run(5 * 60 * 1000);
    assert(!clock_sets);
}

/* No NTP server from DHCP and pool.ntp.org's server silent: Cloudflare's is asked at SNTP's next try once the first
 * request's 15 s timeout has run out, and sets the clock, and the line names it. Without a second server (the control
 * build) that silent server is all SNTP has, retry after retry. */
static void silent_pool(void) {
    boot();
    dns_mode = DNS_ANSWERS;
    second_up = true;
    lease(0, 0xc0a856d4);
    u32_t leased = now_ms;
    for (int s = 0; s < 120 && !clock_sets; s++) run(1000);
    u32_t set_after = now_ms - leased;
    run(1000);
    if (CONFIG_MUSE_HOME_SNTP_SERVER_2[0]) {
        printf("clock set %u ms after the lease\n", (unsigned)set_after);
        assert(clock_sets == 1 && set_after < 40000 && ntp_requests == 2 && !stalled);
        assert(strstr(logs, "clock set: 2026-10-21 14:03:07, time zone <+04>-4 (SNTP from time.cloudflare.com)\n"));
    } else {
        assert(!clock_sets && ntp_requests > 2 && !stalled);
    }
}

/* A clock a software restart kept, 2 s behind: the first sync steps it to the server's time (immediate mode); smooth
 * mode, for the hourly syncs, only after that. */
static void first_sync_steps(void) {
    now_s = SET_AT - 2;
    boot();
    dns_mode = DNS_ANSWERS;
    pool_up = true;
    lease(0, 0xc0a856d4);
    for (int s = 0; s < 60 && !clock_sets; s++) run(1000);
    run(1000);
    assert(clock_sets == 1 && now_s == SET_AT && !slews && sync_mode == SNTP_SYNC_MODE_SMOOTH);
    assert(strstr(logs, "muse_home: clock set: 2026-10-21 14:03:07, time zone <+04>-4 (SNTP from pool.ntp.org)\n"));
}

int main(int argc, char **argv) {
    assert(argc == 2);
    unsetenv("TZ");
    switch (atoi(argv[1])) {
    case 0: outage(false, 0); break;
    case 1: outage(true, 0); break;
    case 2: outage(false, 0xc0a85601); break;
    case 3: outage(true, 0xc0a85601); break;
    case 4: control(false); break;
    case 5: control(true); break;
    case 6: silent_pool(); break;
    case 7: first_sync_steps(); break;
    default: return 2;
    }
    return 0;
}
"""

# What muse_home.c takes from the pages (src/ui.h and the headers it pulls in),
# declarations only: ASSIST_TESTS records the calls.
ASSIST_FAKE_HEADERS = {
    "ui.h": r"""
#pragma once
#include "lvgl.h"
typedef enum { NAV_HOME, NAV_DIMMER, NAV_CLIMATE, NAV_SETTINGS, NAV_LAB, NAV_COUNT } nav_id_t;
typedef bool (*nav_edge_cb_t)(int dir);
typedef enum {
    PRESENCE_IDLE, PRESENCE_LISTENING, PRESENCE_THINKING, PRESENCE_SPEAKING, PRESENCE_ERROR, PRESENCE_OFF,
} presence_state_t;
typedef void (*assist_talk_cb_t)(bool down);
extern lv_subject_t *model_brightness, *model_wifi_rssi, *model_clock_min;
typedef enum { MODEL_WIFI_DOWN, MODEL_WIFI_JOINING, MODEL_WIFI_UP } model_wifi_t;
void model_set_wifi(model_wifi_t state, const char *name, int32_t rssi);
lv_display_t *lv_obj_get_display(const lv_obj_t *obj);
int32_t lv_display_get_horizontal_resolution(const lv_display_t *disp);
int32_t lv_display_get_vertical_resolution(const lv_display_t *disp);
void theme_init(int32_t w, int32_t h);
void cache_init(void);
void model_init(void);
void ui_create(lv_obj_t *root, lv_indev_t *indev);
bool ui_bake_step(uint32_t budget_us);
void cache_print_report(void);
size_t cache_mem_bytes(void);
void nav_set_active(bool on);
void nav_start(nav_id_t id);
void nav_set_edge_cb(nav_edge_cb_t cb);
void nav_goto(nav_id_t id, bool anim);
nav_id_t nav_current(void);
void assist_set_talk_cb(assist_talk_cb_t cb);
void assist_set_name(const char *name);
void assist_set_hold_ms(uint32_t ms);
void assist_set_active(bool on);
void assist_set_mode(presence_state_t mode);
void assist_set_level(float level);
void assist_set_caption(const char *text);
void assist_page(int32_t *cols, int32_t *lines);
void assist_hide(bool anim);
bool assist_sheet_shown(void);
""",
    "pace_device.h": r"""
#pragma once
#include <stdint.h>
#include "lvgl.h"
uint64_t pace_now_ns(void);
void pace_device_init(lv_display_t *disp, const char *board);
""",
}

ASSIST_TESTS = COMMON_FAKES + r"""
#include "muse_home.h"
#include "ui.h"

bool on_lvgl_task = true;
int subject_calls_off_task, subject_sets, critical;
struct lv_observer_t { lv_subject_t *s; lv_observer_cb_t cb; };
static lv_subject_t brightness, rssi, clock_min;
lv_subject_t *model_brightness = &brightness, *model_wifi_rssi = &rssi, *model_clock_min = &clock_min;
int32_t lv_subject_get_int(lv_subject_t *s) { return s->v; }
void lv_subject_set_int(lv_subject_t *s, int32_t v) { s->v = v; }
lv_observer_t *lv_subject_add_observer(lv_subject_t *s, lv_observer_cb_t cb, void *user_data) {
    (void)user_data;
    static lv_observer_t o;
    o.s = s;
    o.cb = cb;
    return &o;
}
lv_display_t *lv_obj_get_display(const lv_obj_t *obj) { (void)obj; return NULL; }
int32_t lv_display_get_horizontal_resolution(const lv_display_t *d) { (void)d; return 720; }
int32_t lv_display_get_vertical_resolution(const lv_display_t *d) { (void)d; return 720; }
uint64_t pace_now_ns(void) { return 0; }
void pace_device_init(lv_display_t *d, const char *b) { (void)d; (void)b; }
void muse_home_store_init(void) {}
void theme_init(int32_t w, int32_t h) { (void)w; (void)h; }
void cache_init(void) {}
void model_init(void) {}
void ui_create(lv_obj_t *root, lv_indev_t *indev) { (void)root; (void)indev; }
bool ui_bake_step(uint32_t budget_us) { (void)budget_us; return true; }
void cache_print_report(void) {}
size_t cache_mem_bytes(void) { return 0; }
void nav_start(nav_id_t id) { (void)id; }
void nav_set_edge_cb(nav_edge_cb_t cb) { (void)cb; }
nav_id_t nav_current(void) { return NAV_HOME; }
static struct { int calls; model_wifi_t state; char name[40]; int32_t rssi; } wifi_set;
void model_set_wifi(model_wifi_t state, const char *name, int32_t rssi) {
    wifi_set.calls++;
    wifi_set.state = state;
    snprintf(wifi_set.name, sizeof(wifi_set.name), "%s", name);
    wifi_set.rssi = rssi;
}

/* What the pages were told, in order: N nav_set_active, A assist_set_active, H assist_hide, G nav_goto. */
static char order[64];
static void note(char c) {
    size_t n = strlen(order);
    if (n + 1 < sizeof(order)) {
        order[n] = c;
        order[n + 1] = '\0';
    }
}
static bool nav_on, assist_on;
static int nav_calls, assist_active_calls, mode_calls, hides;
static presence_state_t mode;
static assist_talk_cb_t talk_cb;
static char name[32];
static uint32_t hold_ms = 1;
void nav_set_active(bool on) { nav_on = on; nav_calls++; note('N'); }
void nav_goto(nav_id_t id, bool anim) { (void)id; (void)anim; note('G'); }
void assist_set_talk_cb(assist_talk_cb_t cb) { talk_cb = cb; }
void assist_set_name(const char *text) { snprintf(name, sizeof(name), "%s", text); }
void assist_set_hold_ms(uint32_t ms) { hold_ms = ms; }
void assist_set_active(bool on) { assist_on = on; assist_active_calls++; note('A'); }
void assist_set_mode(presence_state_t m) { mode = m; mode_calls++; }
void assist_set_level(float level) { (void)level; }
void assist_set_caption(const char *text) { (void)text; }
void assist_page(int32_t *cols, int32_t *lines) { *cols = 34; *lines = 5; }
void assist_hide(bool anim) { (void)anim; hides++; note('H'); }
bool assist_sheet_shown(void) { return false; }

static void ready(void) {}

/* The pages baked: their bake timer run until it's gone. */
static void bake(void) {
    muse_home_start((lv_obj_t *)1, NULL, "test", ready);
    while (timers_with(5)) {
        run_timers(5);
    }
    assert(muse_home_ready());
}

#if CONFIG_MUSE_HOME_ASSIST
static void talk(bool down) { (void)down; }

/* The talk callback, the name and the wait after a turn go to assist; the log names the assistant. */
static void init_hands_over(void) {
    muse_home_assist_init(talk, "Nova", 8);
    assert(talk_cb == talk && !strcmp(name, "Nova") && hold_ms == 8000 && strstr(log_buf, "Nova"));
    muse_home_assist_init(talk, "Assistant", 0);   /* 0: the sheet stays */
    assert(hold_ms == 0 && !strcmp(name, "Assistant"));
    hold_ms = 1;
    muse_home_assist_init(talk, "Assistant", -3);
    assert(hold_ms == 0);
    muse_home_assist_set_name("Juniper");
    assert(!strcmp(name, "Juniper") && talk_cb == talk);
}

/* The orb takes presses and the sheet rises only while the pages and the assistant are both active, never before
 * the pages are ready; going inactive drops the sheet before the pages park. */
static void active_needs_both(void) {
    muse_home_assist_set_active(true);
    muse_home_set_active(true);
    assert(assist_active_calls == 0);
    bake();
    assert(assist_on && assist_active_calls == 1);
    muse_home_assist_set_active(false);
    assert(!assist_on);
    muse_home_assist_set_active(true);
    assert(assist_on);
    order[0] = '\0';
    muse_home_set_active(false);
    assert(!assist_on && !nav_on && !strcmp(order, "AN"));
    muse_home_assist_set_active(true);
    assert(!assist_on);
    muse_home_set_active(true);
    assert(assist_on && nav_on);
}

/* Each mode is its presence state, sent once per change: a repeated idle would restart the sheet's wait. */
static void modes_map_once(void) {
    static const struct { muse_home_assist_mode_t m; presence_state_t p; } map[] = {
        { MUSE_HOME_ASSIST_LISTENING, PRESENCE_LISTENING }, { MUSE_HOME_ASSIST_THINKING, PRESENCE_THINKING },
        { MUSE_HOME_ASSIST_SPEAKING, PRESENCE_SPEAKING },   { MUSE_HOME_ASSIST_ERROR, PRESENCE_ERROR },
        { MUSE_HOME_ASSIST_IDLE, PRESENCE_IDLE },           { MUSE_HOME_ASSIST_OFF, PRESENCE_OFF },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        int calls = mode_calls;
        muse_home_assist_set_mode(map[i].m);
        assert(mode == map[i].p && mode_calls == calls + 1);
        muse_home_assist_set_mode(map[i].m);
        assert(mode_calls == calls + 1);
    }
    int calls = mode_calls;
    muse_home_assist_set_mode((muse_home_assist_mode_t)6);
    muse_home_assist_set_mode((muse_home_assist_mode_t)-1);
    assert(mode_calls == calls && mode == PRESENCE_OFF);
}

/* muse_home_show() hides the sheet first, the page shown too; the caption page once the pages are ready. */
static void show_hides_first(void) {
    int cols = -1, lines = -1;
    muse_home_assist_page(&cols, &lines);
    assert(cols == 0 && lines == 0);
    bake();
    muse_home_assist_page(&cols, &lines);
    assert(cols == 34 && lines == 5);
    order[0] = '\0';
    muse_home_show(MUSE_HOME_PAGE_DIMMER, true);
    muse_home_show(MUSE_HOME_PAGE_HOME, false);
    assert(!strcmp(order, "HGHG"));
    order[0] = '\0';
    muse_home_show((muse_home_page_t)NAV_COUNT, true);
    assert(!order[0]);
}
#else
/* Off: the pages never make assist active (it starts inactive, so the sheet can't rise and the orb takes no
 * presses), and nothing else of it is called. */
static void off_leaves_assist_alone(void) {
    bake();
    muse_home_set_active(true);
    muse_home_set_active(false);
    muse_home_set_active(true);
    muse_home_show(MUSE_HOME_PAGE_DIMMER, true);
    assert(nav_calls == 4 && nav_on);
    assert(assist_active_calls == 0 && !assist_on && hides == 0 && mode_calls == 0 && !talk_cb && hold_ms == 1);
}
#endif

/* Muse's Wi-Fi reaches the Settings page's row once the pages are ready: joined, joining or down, the network's name
 * as it is and the signal. */
static void status_hands_wifi_over(void) {
    muse_home_set_status(70, MUSE_HOME_WIFI_UP, "Home Net", -54);
    assert(wifi_set.calls == 0 && brightness.v == 0);
    bake();
    static const struct { muse_home_wifi_t wifi; model_wifi_t state; const char *ssid; int rssi; } map[] = {
        { MUSE_HOME_WIFI_UP, MODEL_WIFI_UP, "Home Net", -54 },
        { MUSE_HOME_WIFI_JOINING, MODEL_WIFI_JOINING, "Joe's Caf\xc3\xa9", 0 },
        { MUSE_HOME_WIFI_DOWN, MODEL_WIFI_DOWN, "", 0 },
        { MUSE_HOME_WIFI_UP, MODEL_WIFI_UP, "Home\nNet", -71 },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        muse_home_set_status(-1, map[i].wifi, map[i].ssid, map[i].rssi);
        assert(wifi_set.calls == (int)i + 1 && wifi_set.state == map[i].state && !strcmp(wifi_set.name, map[i].ssid));
        assert(wifi_set.rssi == map[i].rssi);
    }
    muse_home_set_status(70, MUSE_HOME_WIFI_UP, "Home Net", -54);
    assert(brightness.v == 70);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 20: status_hands_wifi_over(); break;
#if CONFIG_MUSE_HOME_ASSIST
    case 0: init_hands_over(); break;
    case 1: active_needs_both(); break;
    case 2: modes_map_once(); break;
    case 3: show_hides_first(); break;
#else
    case 10: off_leaves_assist_alone(); break;
#endif
    default: return 2;
    }
    return 0;
}
"""


# Documentation placeholders for tailnet addresses (100.64.0.0/10, Tailscale's
# range): the range itself and three addresses, with or without a prefix
# length; 100.x.y.z is no address to the pattern. Any other literal in the
# range could be someone's own.
TAILNET_PLACEHOLDERS = ("100.64.0.0/10", "100.64.0.1", "100.64.1.2", "100.101.102.103")
TAILNET_LITERAL = re.compile(r"(?<!\d)(?<!\d\.)100\.(?:6[4-9]|[7-9]\d|1[01]\d|12[0-7])\.\d{1,3}\.\d{1,3}(?:/\d{1,2})?"
                             r"(?!\d|\.\d)")


# Tailscale's own DNS address, the same on every tailnet: nobody's private configuration.
TAILSCALE_DNS = "100.100.100.100"


def private_tailnet_literals(text):
    """The 100.64.0.0/10 literals in text that aren't placeholders (or Tailscale's DNS)."""
    addresses = (*TAILNET_PLACEHOLDERS[1:], TAILSCALE_DNS)   # the range's own address only as the range
    return [m.group(0) for m in TAILNET_LITERAL.finditer(text)
            if m.group(0) not in TAILNET_PLACEHOLDERS and m.group(0).split("/")[0] not in addresses]


def unifdef(text, macro, value):
    """text as the preprocessor leaves it for `#if macro` (and `#if !macro`,
    `#ifdef`, `#ifndef`) when macro is value; every other directive is kept."""
    out, stack, keep = [], [], True
    for line in text.splitlines():
        m = re.match(r"\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)", line)
        if m:
            kw, cond = m.group(1), m.group(2).split("/*")[0].strip()
            if kw in ("if", "ifdef", "ifndef") and cond in (macro, "!" + macro):
                on = bool(value) != (cond.startswith("!") or kw == "ifndef")
                stack.append((on, keep))
                keep = keep and on
                continue
            if kw in ("if", "ifdef", "ifndef"):
                stack.append(None)
            elif kw == "elif" and stack[-1] is not None:
                raise ValueError(f"#elif in #if {macro}")
            elif kw == "else" and stack[-1] is not None:
                on, outer = stack[-1]
                stack[-1] = (not on, outer)
                keep = outer and not on
                continue
            elif kw == "endif":
                top = stack.pop()
                if top is not None:
                    keep = top[1]
                    continue
        if keep:
            out.append(line)
    assert not stack, f"unbalanced #if in the text for {macro}"
    return "\n".join(out)


def unmodified_upstream_files():
    """Vendored files exactly as their upstream has them (third_party/*/UPSTREAM.sha256): their text isn't ours."""
    same = set()
    for listing in ROOT.glob("third_party/*/UPSTREAM.sha256"):
        for line in listing.read_text().splitlines():
            digest, name = line.split("  ", 1)
            path = listing.parent / name
            if path.is_file() and hashlib.sha256(path.read_bytes()).hexdigest() == digest:
                same.add(path)
    return same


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
        for seed in ("MUSE_HOME_HA_URL", "MUSE_HOME_HA_TOKEN", "MUSE_HOME_HA_ROOM", "MUSE_HOME_HA_URL_REMOTE"):
            block = kconfig[kconfig.index(f"config {seed}\n"):]
            self.assertIn('default ""', block[:block.index("help")])
        for overlay in (ROOT / "devices").glob("sdkconfig*"):
            self.assertNotIn("MUSE_HOME_HA", overlay.read_text(), overlay.name)

    def test_home_assistant_nvs_keys_fit(self):
        # NVS refuses key names over 15 characters (NVS_KEY_NAME_MAX_SIZE).
        keys = set(re.findall(r'"(ha_[a-z0-9_]+)"', (HOME / "port" / "ha_port.c").read_text()))
        self.assertIn("ha_url_remote", keys)
        self.assertEqual([key for key in keys if len(key) > 15], [])

    def test_no_private_home_assistant_endpoints_in_the_tree(self):
        # The Home Assistant Cloud URL and the tailnet address are private:
        # the tree has placeholders only (example or xxxx, and
        # TAILNET_PLACEHOLDERS).
        try:
            listed = subprocess.run(["git", "-C", str(ROOT), "ls-files", "-z"], check=True, capture_output=True).stdout
            files = [ROOT / name for name in listed.decode().split("\0") if name]
        except (OSError, subprocess.CalledProcessError):
            files = [f for f in ROOT.rglob("*") if f.is_file() and not any(
                part.startswith("build") or part == "managed_components" for part in f.relative_to(ROOT).parts)]
        cloud = re.compile(r"([A-Za-z0-9-]+)\.ui\.nabu\.casa")
        upstream = unmodified_upstream_files()
        hits = []
        for f in files:
            if not f.is_file() or f in upstream:
                continue
            text = f.read_bytes().decode("latin-1")
            hits += [f"{f.relative_to(ROOT)}: {m.group(0)}" for m in cloud.finditer(text)
                     if m.group(1) not in ("example", "xxxx")]
            hits += [f"{f.relative_to(ROOT)}: {literal}" for literal in private_tailnet_literals(text)]
        self.assertEqual(hits, [])

    def test_the_tailnet_check_takes_placeholders_and_flags_addresses(self):
        # Built here, so that this file holds none of the addresses it checks.
        def ip(*octets):
            return ".".join(map(str, octets))
        placeholders = ("100.64.0.0/10, 100.64.0.1, http://100.64.1.2:8123, 100.101.102.103, 100.64.1.2/32 and "
                        "http://100.x.y.z:8123.")
        self.assertEqual(private_tailnet_literals(placeholders), [])
        for literal in (ip(100, 66, 1, 2), ip(100, 127, 255, 255), ip(100, 64, 0, 0), ip(100, 64, 0, 0) + "/12",
                        ip(100, 80, 1, 1) + "/24", ip(100, 101, 102, 104)):
            for text in (literal, f"at {literal}.", f"http://{literal}:8123/", f"({literal})", f"x.{literal}"):
                with self.subTest(text=text):
                    self.assertEqual(private_tailnet_literals(text), [literal])
        # Outside 100.64.0.0/10, or part of a longer number.
        for text in (ip(100, 63, 255, 255), ip(100, 128, 0, 1), "1." + ip(100, 66, 1, 2), ip(100, 66, 1, 2) + ".5",
                     "2" + ip(100, 66, 1, 2)):
            with self.subTest(text=text):
                self.assertEqual(private_tailnet_literals(text), [])

    def test_home_build_starts_on_the_face_tile(self):
        # A tileview has no active tile until a scroll ends, and the pages open
        # by themselves only from the face tile: without it, the 86 panel stayed
        # on the face after boot instead of starting on the Home page.
        ui = (MUSE / "muse_ui.c").read_text()
        build = re.search(r"^static void home_build\(void\)\n\{\n(.*?)^\}$", ui, re.M | re.S)
        self.assertIsNotNone(build)
        self.assertIn("lv_tileview_set_tile(s_tv, s_face, LV_ANIM_OFF);", build.group(1))


class HomeAssist(unittest.TestCase):
    """The assistant on the home pages (CONFIG_MUSE_HOME_ASSIST): muse_home.c's
    wrappers against fakes of the pages, with it on and off, and muse_ui.c's
    wiring read as the preprocessor leaves it."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        fakes = Path(cls.tmp.name) / "fakes"
        for name, text in {**FAKE_HEADERS, **ASSIST_FAKE_HEADERS}.items():
            (fakes / name).parent.mkdir(parents=True, exist_ok=True)
            (fakes / name).write_text(text)
        srcs = [ASSIST_TESTS, HOME / "muse_home.c"]
        incs = [fakes, HOME / "include", HOME, HOME / "src"]
        cls.on = build(cls.tmp.name, "assist_on", srcs, incs, ["CONFIG_MUSE_HOME_PANEL", "CONFIG_MUSE_HOME_ASSIST"])
        cls.off = build(cls.tmp.name, "assist_off", srcs, incs, ["CONFIG_MUSE_HOME_PANEL"])
        cls.ui = (MUSE / "muse_ui.c").read_text()
        cls.ui_off = unifdef(cls.ui, "CONFIG_MUSE_HOME_ASSIST", False)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, binary, case):
        subprocess.run([str(binary), str(case)], check=True)

    def function(self, text, name):
        body = re.search(rf"^static \w+ \*?{name}\([^)]*\)\n\{{\n(.*?)^\}}$", text, re.M | re.S)
        self.assertIsNotNone(body, name)
        return body.group(1)

    def test_init_gives_assist_the_talk_callback_the_name_and_the_wait(self):
        self.run_case(self.on, 0)

    def test_the_orb_and_the_sheet_need_the_pages_and_the_assistant_active(self):
        self.run_case(self.on, 1)

    def test_each_mode_reaches_the_presence_once(self):
        self.run_case(self.on, 2)

    def test_showing_a_page_hides_the_sheet_first(self):
        self.run_case(self.on, 3)

    def test_muses_wifi_reaches_the_settings_row_once_the_pages_are_ready(self):
        for binary in (self.on, self.off):
            self.run_case(binary, 20)
        # muse_ui.c hands over Muse's state, its network's name and, joined, the signal.
        self.assertRegex(self.ui, r"muse_home_wifi_t wifi = w\.state == MUSE_WIFI_CONNECTED \? MUSE_HOME_WIFI_UP :\n"
                                  r"\s+w\.state == MUSE_WIFI_CONNECTING \? MUSE_HOME_WIFI_JOINING : MUSE_HOME_WIFI_DOWN;\n"
                                  r"\s+muse_home_set_status\(brightness, wifi, w\.ssid, "
                                  r"w\.state == MUSE_WIFI_CONNECTED \? w\.rssi : 0\);")

    def test_with_assist_off_the_sheet_never_shows(self):
        self.run_case(self.off, 10)
        for name in ("muse_home_assist", "s_sheet", "SHEET_PAGE", "on_home_talk"):
            self.assertNotIn(name, self.ui_off)

    def test_assist_off_builds_as_before(self):
        # A talk shows the face, from the pages too, and the pages come back after it.
        listening = re.search(r"if \(mode == MUSE_MODE_LISTENING\) \{\n(.*?)\n        \}", self.ui_off, re.S)
        self.assertEqual([line.strip() for line in listening.group(1).splitlines()],
                         ["image_hide_locked();", "face_takes_turn();"])
        turn = self.function(self.ui_off, "face_takes_turn")
        self.assertIn("s_home_return = s_home || s_from_home || (HOME_AT_BOOT && is_paired());", turn)
        self.assertTrue(turn.rstrip().endswith("muse_ui_show_face();"))
        self.assertNotRegex(unifdef((HOME / "muse_home.c").read_text(), "CONFIG_MUSE_HOME_ASSIST", False), r"\bassist_")
        # The dot without it, as before; the orb with it, at the two sizes the pages show; the simulator as on.
        cmake = (HOME / "CMakeLists.txt").read_text()
        self.assertRegex(cmake, r"if\(CONFIG_MUSE_HOME_ASSIST\)\n\s+set\(orb 1\)\n\s+else\(\)\n\s+set\(orb 0\)\n")
        self.assertRegex(cmake, r"UI_ORB=\$\{orb\}\s+ORB_BAKE_MASK=0x5\)")
        self.assertIn("UI_ORB=1;ORB_BAKE_MASK=0x5", (ROOT / "simulator" / "CMakeLists.txt").read_text())
        self.assertIn("#define CONFIG_MUSE_HOME_ASSIST 1", (ROOT / "simulator" / "compat" / "sdkconfig.h").read_text())

    def test_the_name_defaults_to_assistant(self):
        kconfig = (HOME / "Kconfig").read_text()
        for option, settings in (("MUSE_HOME_ASSIST", ("bool", "depends on MUSE_HOME_PANEL", "default y")),
                                 ("MUSE_ASSISTANT_NAME", ("string", "depends on MUSE_HOME_ASSIST",
                                                          'default "Assistant"'))):
            block = kconfig[kconfig.index(f"config {option}\n"):]
            block = block[:block.index("help")]
            for setting in settings:
                self.assertIn(setting, block, option)
        self.assertIn('#define CONFIG_MUSE_ASSISTANT_NAME "Assistant"',
                      (ROOT / "simulator" / "compat" / "sdkconfig.h").read_text())
        self.assertIn("muse_home_assist_init(on_home_talk, CONFIG_MUSE_ASSISTANT_NAME, CONFIG_MUSE_HOME_RETURN_S);",
                      self.function(self.ui, "home_build"))

    def test_a_hold_on_the_orb_talks_as_the_face_microphone_does(self):
        self.assertEqual(self.function(self.ui, "on_home_talk").strip(), "muse_input_touch_talk(down);")
        mic = self.function(self.ui, "on_touch_mic")
        self.assertIn("muse_input_touch_talk(true);", mic)
        self.assertIn("muse_input_touch_talk(false);", mic)
        # Only once paired, with a microphone, as the face's microphone shows.
        chrome = self.function(self.ui, "update_chrome")
        self.assertIn("bool mic = paired && (muse_board->audio_init || muse_board->mic_init);", chrome)
        self.assertIn("muse_home_assist_set_active(mic);", chrome)
        # The input task takes the edges on every board, a BOOT one like the 4B too.
        task = self.function((MUSE / "muse_input.c").read_text(), "input_task")
        self.assertIn("unsigned ev = muse_board->poll_buttons() | atomic_exchange(&s_touch_talk_events, 0);", task)

    def test_the_face_takes_a_turn_from_the_pages_only_while_they_slide_in(self):
        # Once they're live, leaving them would end a hold on the orb (the
        # simulator's barge-in scenarios run it); a turn the sheet stays down
        # for shows on the orb in the header.
        feed = self.function(self.ui, "home_assist_feed")
        self.assertIn("if (!shown && s_home && !home_settled()) {\n            face_takes_turn();", feed)
        self.assertEqual(feed.count("face_takes_turn();"), 1)
        # The sheet's font has no CJK, so it sets no page of its own for CJK.
        self.assertNotIn("muse_state_set_cjk_page", unifdef(self.ui, "CONFIG_MUSE_CJK_FONT", False))

    def test_an_image_from_muse_over_the_pages_returns_to_them_after_it(self):
        sync = self.function(self.ui, "image_sync")
        hide, back, face = (sync.index(line) for line in ("muse_home_assist_hide(false);",
                                                          "s_home_return = s_home_return || s_home;",
                                                          "muse_ui_show_face();"))
        self.assertLess(hide, back)
        self.assertLess(back, face)


class SetupCommandLog(unittest.TestCase):
    """muse_ble.c's run_command() with the dispatchers it calls as they are
    (port/ha_port.c's muse_home_command(), muse_home_clock.c's
    muse_home_clock_command()): the log shows a value only for the
    allowlisted commands, once taken and redacted; any other line, secret,
    misspelled or unknown, shows a name that looks like a command, or "?";
    s_last and its notification hold only that name and the result; and the
    line is wiped, a refused BLE write's too."""

    @classmethod
    def setUpClass(cls):
        parser = Path(os.environ.get("IDF_PATH", "/nonexistent")) / "components/http_parser"
        if not (JSON / "cJSON.c").exists() or not (parser / "http_parser.c").exists():
            raise unittest.SkipTest("needs cJSON's sources (configuring a build fetches them) and IDF_PATH's "
                                    "http_parser")
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        cc = shlex.split(os.environ.get("CC", "cc"))
        flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                 "-include", str(HERE / "host_compat.h")]

        def headers(name, files):
            for header, text in files.items():
                (tmp / name / header).parent.mkdir(parents=True, exist_ok=True)
                (tmp / name / header).write_text(text)
            return tmp / name

        def compile_c(name, source, includes, extra=()):
            if isinstance(source, str):
                (tmp / f"{name}.c").write_text(source)
                source = tmp / f"{name}.c"
            subprocess.run([*cc, *extra, *(f"-I{d}" for d in includes), "-c", str(source), "-o",
                            str(tmp / f"{name}.o")], check=True, capture_output=True)
            return tmp / f"{name}.o"

        port = [headers("port", PORT_FAKE_HEADERS), HOME / "include", HOME, HOME / "src", HOME / "port", parser, JSON]
        # HA_PORT_FAKES without HA_PORT_CASES leaves helpers and settings only those use; src/ha.c is the
        # simulator's, which builds without -Wextra's unused-parameter warning.
        unused = ["-Wno-unused-function", "-Wno-unused-variable", "-Wno-unused-parameter"]
        objects = [
            compile_c("ha_port_fakes", HA_PORT_FAKES, port, [*flags, *unused]),
            compile_c("ha", HOME / "src/ha.c", port, [*flags, "-Wno-unused-parameter"]),
            compile_c("cjson", JSON / "cJSON.c", [], ["-std=gnu11", "-w", "-DCJSON_NESTING_LIMIT=16"]),
            compile_c("http_parser", parser / "http_parser.c", [parser], ["-std=gnu11", "-w"]),
            compile_c("clock", CLOCK_COMMAND_ONLY, [headers("clock", CLOCK_FAKE_HEADERS), HOME / "include", HOME],
                      flags),
            compile_c("redact", HOME / "muse_home_redact.c", [HOME / "include"], flags),
        ]
        sdk = re.search(r'^#define COMMAND ("[^"]*")$', (ROOT / "main/sdk_token_console.c").read_text(), re.M)
        read_line = re.search(r"^static bool read_line\(char \*buf, size_t cap\)\n\{\n.*?^\}\n",
                              (MUSE / "muse_input.c").read_text(), re.M | re.S)
        source = BLE_COMMAND_TESTS.replace("@SDK_TOKEN_COMMAND@", sdk.group(1))
        source = source.replace("@READ_LINE@", read_line.group(0))
        cls.binary = build(tmp, "ble_commands", [source, *objects],
                           [headers("ble", BLE_FAKE_HEADERS), MUSE, HOME / "include"])

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case):
        subprocess.run([str(self.binary), str(case)], check=True, stdout=subprocess.PIPE)

    def test_a_misspelled_or_unknown_line_shows_a_command_like_name_or_a_question_mark(self):
        self.run_case(0)

    def test_every_spelling_of_the_sdk_token_command_shows_its_name_alone(self):
        self.run_case(1)

    def test_a_secret_command_shows_its_name_alone_whatever_surrounds_it(self):
        self.run_case(2)

    def test_the_allowlisted_commands_log_a_value_they_took_and_nothing_else_does(self):
        self.run_case(3)

    def test_a_logged_value_loses_a_urls_password_and_any_tailnet_address(self):
        self.run_case(4)

    def test_an_answer_goes_through_the_redaction_as_a_value_does(self):
        # A dispatcher's answer reaches the log, the STATUS result and its notification only redacted (the Tailscale
        # build's ts.status gives the panel's own tailnet address; test_muse_ts.py runs that case).
        ble = (MUSE / "muse_ble.c").read_text()
        run = ble[ble.index("static void run_command(char *cmd)"):ble.index("void muse_ble_command(char *cmd)")]
        self.assertIn("    strlcpy(answer, res, sizeof(answer));\n    muse_home_redact(answer, false);", run)
        tail = run[run.index("    muse_home_redact(answer, false);"):]
        self.assertIn("strlcat(s_last, answer, sizeof(s_last));", tail)
        self.assertEqual(len(re.findall(r'ESP_LOGI\(TAG, "cmd [^"]*", [^;]*\banswer\);', tail)), 2)
        self.assertNotRegex(tail, r"\bres\b")

    def test_a_ble_write_runs_as_one_line_and_its_buffer_is_wiped_whatever_happens(self):
        self.run_case(5)

    def test_each_allowlisted_command_takes_its_own_form_and_never_logs_a_secret(self):
        # hatch.host a host name or address, hatch.vm a VM's id, ha.room an area id, ha.url a URL without
        # user:password@: an SDK token, a Tailscale key or a Home Assistant token pasted into one is refused and
        # logged by the name alone.
        self.run_case(7)

    def test_status_notifies_only_a_subscribed_central_on_a_secure_link(self):
        self.run_case(8)

    def test_a_network_name_with_a_control_character_or_another_command_is_refused(self):
        # '>wifi.ssid=Home wifi.pass=...' on one line or in one write put the password into the network's name, which
        # Link logs on each join (into bug reports); spaces, punctuation and UTF-8 stay a name's own.
        self.run_case(9)

    def test_a_saved_network_named_like_a_setup_command_is_forgotten_at_boot(self):
        # One saved before wifi.ssid refused it ("Home wifi.pass=..."), before Link's first join probes for it by
        # name, and logged by its length alone.
        glue = (ROOT / "main/muse_glue.c").read_text()
        ready = glue[glue.index("void muse_glue_storage_ready(void) {"):]
        ready = ready[:ready.index("\n}\n")]
        self.assertLess(ready.index("forget_networks_named_settings();"),
                        ready.index("xEventGroupSetBits(s_ready, BIT_STORAGE);"))
        body = glue[glue.index("static void forget_networks_named_settings(void) {"):]
        body = body[:body.index("\n}\n")]
        self.assertIn("if (!muse_ble_ssid_holds_setting(list->nets[i].ssid)) continue;", body)
        self.assertIn("wifi_known_forget(list->nets[i].ssid)", body)
        self.assertIn("wifi_known_wipe(list);", body)
        self.assertNotIn("%s", body)
        run = (ROOT / "main/app.c").read_text()
        run = run[run.index("void app_run(void) {"):]
        self.assertLess(run.index("wifi_known_init();"), run.index("muse_glue_storage_ready();"))
        self.assertLess(run.index("muse_glue_storage_ready();"), run.index("join_saved_networks("))

    def test_a_serial_line_ends_at_a_cr_or_an_lf_whatever_the_terminal_sends(self):
        # muse_input.c's read_line() as it is: a terminal whose Enter sends CR alone (screen, minicom, PuTTY) mustn't
        # join the next command, a secret's among them, to the logged value of this one.
        self.run_case(6)

    def test_every_command_the_dispatchers_take_is_in_the_lists(self):
        # A command added without its name in COMMANDS or NAMES would log as "?", and VALUE_LOGGED takes only commands
        # that exist and hold no secret. The stock build's lists: test_muse_ts.py checks the Tailscale build's.
        ble = unifdef((MUSE / "muse_ble.c").read_text(), "CONFIG_MUSE_HOME_TAILSCALE", 0)

        def array(name):
            found = re.search(rf"^static const char \*const {name}\[\] = \{{(.*?)\}};", ble, re.M | re.S)
            self.assertIsNotNone(found, name)
            return set(re.findall(r'"([^"]+)"', found.group(1)))

        def function(text, head):
            found = re.search(rf"^{head}.*?^\}}$", text, re.M | re.S)
            self.assertIsNotNone(found, head)
            return found.group(0)

        run = function(ble, r"static void run_command\(char \*cmd\)")
        port = function((HOME / "port/ha_port.c").read_text(), r"bool muse_home_command\(")
        clock = function((HOME / "muse_home_clock.c").read_text(), r"bool muse_home_clock_command\(")
        sdk = re.search(r'^#define COMMAND "([a-z_]+)="$', (ROOT / "main/sdk_token_console.c").read_text(), re.M)
        taken = (set(re.findall(r'!strcmp\(cmd, "([^"]+)"\)', run))
                 | {f"ha.{name}" for name in re.findall(r'!strcmp\(c, "([^"]+)"\)', port)}
                 | set(re.findall(r'strcmp\(cmd, "([^"]+)"\)', clock)) | {sdk.group(1)})
        self.assertLessEqual({"wifi.pass", "hatch.token+", "ha.token+", "ha.remote", "ha.drop", "home.tz", "sdk_token"},
                             taken)
        commands, names, logged = array("COMMANDS"), array("NAMES"), array("VALUE_LOGGED")
        self.assertLessEqual(taken, commands | names)
        self.assertLessEqual(logged, taken)
        self.assertFalse(logged & {"wifi.pass", "hatch.token", "hatch.token+", "ha.token", "ha.token+", "ha.remote",
                                   "ts.authkey", "sdk_token"})
        self.assertLessEqual({name[:name.index(".") + 1] for name in commands if "." in name}, array("NAMESPACES"))


class TokenStaysOutOfLogs(unittest.TestCase):
    """The serial console's setup lines take muse_ble_command() and are wiped
    whatever took them, and src/ha.c logs what it sends but not the auth
    message."""

    def test_serial_setup_lines_take_the_same_path(self):
        # The console's setup lines run through muse_ble_command(), so the same rule keeps their secrets, and a line
        # the console took itself (sdk_token=, chat=) is wiped as well.
        console = (MUSE / "muse_input.c").read_text()
        self.assertRegex(console, r"if \(line && !console_command\(line, whole\)\) \{\n\s*muse_ble_command\(line\);\n"
                                  r"\s*\}\n\s*if \(line\) \{\n\s*mbedtls_platform_zeroize\(line, SERIAL_LINE\);[^\n]*\n"
                                  r"\s*\}\n\s*free\(line\);")

    def test_a_network_name_like_a_secret_is_logged_by_its_length(self):
        # A password typed into the phone page's Network name field: wifi.ssid takes it (a network may be called
        # that) and logs it by name alone, and Muse's settings and Link, whose link.* lines go into bug reports, log
        # it by its length (muse_home_ssid_shown(), which value_forms() runs), as they do a name holding an '=' or a
        # control character. Every log line naming a network does, the saved list's when it drops one for room too.
        lines = 0
        for path in (MUSE / "muse_settings.c", ROOT / "main/muse_glue.c", ROOT / "main/app.c",
                     ROOT / "main/wifi_known.c"):
            source = path.read_text()
            for args in re.findall(r'ESP_LOG[EWI]\(TAG, "[^"]*%s[^"]*",([^;]*)\);', source):
                if "ssid" in args.lower():
                    lines += 1
                    self.assertRegex(args, r"\bssid_shown\(|muse_home_ssid_shown\(", f"{path.name}: {args.strip()}")
        self.assertEqual(lines, 9)
        for path in (ROOT / "main/app.c", ROOT / "main/wifi_known.c"):
            source = path.read_text()
            shown = source[source.index("static const char *ssid_shown("):]
            shown = shown[:shown.index("\n}\n")]
            self.assertIn("#if CONFIG_MUSE_ENABLED\n    return muse_home_ssid_shown(ssid, buf, len);\n#else", shown,
                          path.name)
        self.assertIn('#if CONFIG_MUSE_ENABLED\n#include "muse_home_redact.h"\n#endif',
                      (ROOT / "main/wifi_known.c").read_text())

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



class HomeAssistantFailover(unittest.TestCase):
    """port/ha_port.c with src/ha.c (HA_SPEC 3.7, 4.2): Home Assistant Cloud
    as the fallback, its setting and ha.remote, the fail-back probe, one
    WebSocket client at a time, and neither the token nor the remote's host in
    a log line, an answer or the status."""

    @classmethod
    def setUpClass(cls):
        parser = Path(os.environ.get("IDF_PATH", "/nonexistent")) / "components/http_parser"
        if not (JSON / "cJSON.c").exists() or not (parser / "http_parser.c").exists():
            raise unittest.SkipTest("needs cJSON's sources (configuring a build fetches them) and IDF_PATH's "
                                    "http_parser")
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        fakes = tmp / "fakes"
        for name, text in PORT_FAKE_HEADERS.items():
            (fakes / name).parent.mkdir(parents=True, exist_ok=True)
            (fakes / name).write_text(text)
        objects = []
        for source, flags in ((JSON / "cJSON.c", ["-DCJSON_NESTING_LIMIT=16"]),
                              (parser / "http_parser.c", [f"-I{parser}"])):
            objects.append(tmp / f"{source.stem}.o")
            subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-w", *flags, "-c", str(source),
                            "-o", str(objects[-1])], check=True, capture_output=True)
        # src/ha.c is the simulator's, which builds without -Wextra's unused-parameter warning.
        cls.includes = [fakes, HOME / "include", HOME, HOME / "src", HOME / "port", parser, JSON]
        cls.binary = build(tmp, "ha_port_test", [HA_PORT_TESTS, HOME / "src/ha.c", HOME / "muse_home_redact.c",
                                                 *objects], cls.includes, extra=["-Wno-unused-parameter"])

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case):
        return subprocess.run([str(self.binary), str(case)], check=True, stdout=subprocess.PIPE, text=True).stdout

    def test_remote_command_takes_tls_urls_only_and_never_answers_with_one(self):
        self.run_case(0)

    def test_remote_setting_key_wins_even_empty_else_the_seed(self):
        self.run_case(1)

    def test_fails_over_to_the_remote_and_back_once_local_answers_a_probe(self):
        self.run_case(2)

    def test_one_probe_at_a_time_and_a_late_answer_changes_nothing(self):
        self.run_case(3)

    def test_an_https_lan_address_gets_its_own_client_and_a_tls_probe(self):
        self.run_case(5)

    def test_url_command_takes_lan_urls_only_and_the_status_redacts_it(self):
        self.run_case(7)

    def test_a_later_probe_never_reports_the_last_ones_answer(self):
        # ws_probe() resets s_probe.done: without that, the HA task would delete the next probe's task while it
        # connects and hand ha.c the last answer (the fake's vTaskDeleteWithCaps() asserts it ran first).
        self.run_case(6)

    def test_the_port_needs_log_levels_per_tag(self):
        # quiet_host_logs() would leave the Cloud host in the log, or quiet every tag, without them.
        tmp = Path(self.tmp.name)
        base = PORT_FAKE_HEADERS["sdkconfig.h"]
        for name, config, builds in (
            ("ok", base, True),
            ("static", base.replace("#define CONFIG_LOG_DYNAMIC_LEVEL_CONTROL 1\n", ""), False),
            ("none", base.replace("CONFIG_LOG_TAG_LEVEL_IMPL_CACHE_AND_LINKED_LIST", "CONFIG_LOG_TAG_LEVEL_IMPL_NONE"),
             False),
        ):
            with self.subTest(config=name):
                (tmp / name).mkdir(exist_ok=True)
                (tmp / name / "sdkconfig.h").write_text(config)
                ran = subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-fsyntax-only",
                                      "-include", str(HERE / "host_compat.h"), f"-I{tmp / name}",
                                      *(f"-I{d}" for d in self.includes), str(HOME / "port" / "ha_port.c")],
                                     capture_output=True, text=True)
                self.assertEqual(ran.returncode == 0, builds, ran.stderr)
                if not builds:
                    self.assertIn("CONFIG_MUSE_HOME_HA needs CONFIG_LOG_DYNAMIC_LEVEL_CONTROL", ran.stderr)

    def test_the_ha_task_hands_each_probe_answer_over(self):
        # The cases above run the HA task's loop themselves; the real one has to call probe_collect() too.
        port = (HOME / "port" / "ha_port.c").read_text()
        loop = re.search(r"^static void ha_task\(void \*arg\)\n\{\n(.*?)^\}$", port, re.M | re.S)
        self.assertIsNotNone(loop)
        self.assertRegex(loop.group(1), r"handle\(&ev\);\n        \}\n        probe_collect\(\);")

    def test_console_status_fits_its_buffer(self):
        console = (MUSE / "muse_input.c").read_text()
        cap = re.search(r'if \(!strcmp\(line, "ha\.status"\)\) \{\n\s*size_t cap = (\d+);', console)
        self.assertIsNotNone(cap)
        self.assertLess(int(self.run_case(4)), int(cap.group(1)))


class HomeClock(unittest.TestCase):
    """muse_home_clock.c: the time zone (a POSIX TZ string, NVS's over the
    Kconfig default, home.tz), SNTP set up before the station's address so
    lwIP takes DHCP's NTP server, without one our two names a turn each in
    the first slot until one answers, and started once there is an address,
    the first sync stepping the clock and logging a line that names the
    server that answered, no time until then, and the console's view of
    it."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        fakes = tmp / "fakes"
        for name, text in CLOCK_FAKE_HEADERS.items():
            (fakes / name).parent.mkdir(parents=True, exist_ok=True)
            (fakes / name).write_text(text)
        includes = [fakes, HOME / "include", HOME]
        cls.binary = build(tmp, "clock_test", [CLOCK_TESTS], includes)
        cls.bad_seeds = build(tmp, "clock_seeds_test", [CLOCK_TESTS], includes,
                              extra=['-DCONFIG_MUSE_HOME_TZ="Asia/Dubai"', '-DCONFIG_MUSE_HOME_SNTP_SERVER=""',
                                     '-DCONFIG_MUSE_HOME_SNTP_SERVER_2=""'])
        cls.one_name = [build(tmp, f"clock_one_name_{i}", [CLOCK_TESTS], includes, extra=[define])
                        for i, define in enumerate(('-DCONFIG_MUSE_HOME_SNTP_SERVER_2="pool.ntp.org"',
                                                    '-DCONFIG_MUSE_HOME_SNTP_SERVER_2="POOL.NTP.ORG."',
                                                    '-DCONFIG_MUSE_HOME_SNTP_SERVER_2=""',
                                                    '-DCONFIG_MUSE_HOME_SNTP_SERVER=""'))]

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case, binary=None):
        return subprocess.run([str(binary or self.binary), str(case)], check=True, stdout=subprocess.PIPE,
                              text=True).stdout

    def test_posix_tz_strings_only(self):
        self.run_case(0)

    def test_home_tz_saves_and_applies_and_a_key_wins_even_empty(self):
        self.run_case(1)

    def test_sntp_takes_dhcps_server_starts_with_an_address_and_logs_the_first_sync(self):
        self.run_case(2)

    def test_sntp_turns_between_our_names_without_dhcps_server_and_names_the_one_that_answered(self):
        self.run_case(6)

    def test_the_line_says_first_server_when_lwip_cant_tell_which_answered(self):
        self.run_case(7)

    def test_one_name_of_our_own_takes_one_slot(self):
        for binary in self.one_name:
            with self.subTest(build=binary.name):
                self.run_case(8, binary)

    def test_a_failed_sntp_setup_is_retried_with_one_warning(self):
        self.run_case(3)

    def test_a_bad_kconfig_zone_is_utc_and_no_server_leaves_dhcps(self):
        self.run_case(5, self.bad_seeds)

    def test_console_status_fits_its_clock_buffer(self):
        console = (MUSE / "muse_input.c").read_text()
        cap = re.search(r"char clock\[(\d+)\];", console)
        self.assertIsNotNone(cap)
        self.assertLess(int(self.run_case(4)), int(cap.group(1)))

    def test_built_and_started_on_the_panels(self):
        kconfig = (HOME / "Kconfig").read_text()
        for symbol, default in (("MUSE_HOME_SNTP_SERVER", '"pool.ntp.org"'),
                                ("MUSE_HOME_SNTP_SERVER_2", '"time.cloudflare.com"'), ("MUSE_HOME_TZ", '""')):
            block = kconfig[kconfig.index(f"config {symbol}\n"):]
            block = block[:block.index("\n\n")]
            self.assertIn("depends on MUSE_HOME_PANEL", block)
            self.assertIn(f"default {default}", block)
        self.assertIn("<+04>-4", kconfig)
        self.assertIn('"muse_home_clock.c"', (HOME / "CMakeLists.txt").read_text())
        app = (MUSE / "muse_app.c").read_text()
        run = re.search(r"^void muse_app_run\(const muse_board_t \*board\)\n\{\n(.*?)^\}$", app, re.M | re.S)
        self.assertIsNotNone(run)
        # Before Link's Wi-Fi can have an address, so lwIP takes DHCP's NTP server.
        self.assertLess(run.group(1).index("muse_home_clock_start();"), run.group(1).index("board->init()"))
        ui = (MUSE / "muse_ui.c").read_text()
        self.assertIn("muse_home_set_clock(muse_home_clock_minutes());", ui)
        self.assertNotIn("1700000000", ui)


class HomeClockOnLwip(unittest.TestCase):
    """muse_home_clock.c's SNTP servers on IDF's own lwIP (dns.c, sntp.c and
    timeouts.c): with DNS silent or failing for ten minutes, beside DHCP's NTP
    server or without one, SNTP keeps a timer, asks DNS at its own pace (no
    query per round trip), and sets the clock once DNS works again. The
    control names one server in both slots, as esp_netif's renew did, and
    SNTP stops for good. Without DHCP's server a silent pool.ntp.org server
    costs a timeout and a retry, the second name answering; the first sync
    steps a kept clock; and the line names the server that answered, by
    lwIP's own reachability registers."""

    @classmethod
    def setUpClass(cls):
        lwip = Path(os.environ.get("IDF_PATH", "/nonexistent")) / "components/lwip/lwip/src"
        if not (lwip / "apps/sntp/sntp.c").exists():
            raise unittest.SkipTest("needs IDF_PATH's lwIP")
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        fakes = tmp / "fakes"
        headers = {name: text for name, text in CLOCK_FAKE_HEADERS.items() if name != "lwip/ip_addr.h"}
        headers.update({"esp_sntp.h": CLOCK_LWIP_SNTP_H, "lwipopts.h": CLOCK_LWIPOPTS, "arch/cc.h": CLOCK_LWIP_CC})
        for name, text in headers.items():
            (fakes / name).parent.mkdir(parents=True, exist_ok=True)
            (fakes / name).write_text(text)
        objects = []
        for source in ("core/dns.c", "core/timeouts.c", "core/pbuf.c", "core/mem.c", "core/memp.c", "core/def.c",
                       "core/ip.c", "core/ipv4/ip4_addr.c", "core/ipv6/ip6_addr.c", "apps/sntp/sntp.c"):
            objects.append(tmp / f"{Path(source).stem}.o")
            # sntp.c alone with DHCP, for dhcp_set_ntp_servers(): DHCP's timers would always be pending.
            dhcp = ["-DLWIP_DHCP=1"] if source == "apps/sntp/sntp.c" else []
            subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-w", *dhcp, f"-I{fakes}",
                            f"-I{lwip / 'include'}", "-c", str(lwip / source), "-o", str(objects[-1])],
                           check=True, capture_output=True)
        includes = [fakes, HOME / "include", HOME, lwip / "include"]
        cls.binary = build(tmp, "clock_lwip_test", [CLOCK_LWIP_TESTS, *objects], includes)
        cls.control = build(tmp, "clock_lwip_one_name", [CLOCK_LWIP_TESTS, *objects], includes,
                            extra=['-DCONFIG_MUSE_HOME_SNTP_SERVER_2=""'])

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cases(self, cases):
        for case, dns in cases:
            with self.subTest(dns=dns):
                subprocess.run([str(self.binary), str(case)], check=True, stdout=subprocess.PIPE)

    def test_sntp_outlasts_a_dns_outage_without_dhcps_server(self):
        self.run_cases(((0, "silent"), (1, "SERVFAIL")))

    def test_sntp_outlasts_a_dns_outage_beside_dhcps_silent_server_and_a_renewal(self):
        self.run_cases(((2, "silent"), (3, "SERVFAIL")))

    def test_the_control_one_name_in_both_slots_stops_sntp(self):
        # What the harness would see if muse_home_clock.c named its server twice again.
        self.run_cases(((4, "silent"), (5, "SERVFAIL")))

    def test_a_silent_pool_server_costs_a_timeout_and_a_retry_with_a_second_name(self):
        subprocess.run([str(self.binary), "6"], check=True, stdout=subprocess.PIPE)
        subprocess.run([str(self.control), "6"], check=True, stdout=subprocess.PIPE)   # one name: no clock

    def test_the_first_sync_steps_a_kept_clock_and_names_the_server_that_answered(self):
        subprocess.run([str(self.binary), "7"], check=True, stdout=subprocess.PIPE)


if __name__ == "__main__":
    unittest.main()
