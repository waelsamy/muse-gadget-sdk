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

# The room-panel simulator's P4 rules (`make lint` in ~/muse-sdk/lvgl-sim-p4, SPEC section 2): names banned
# everywhere, then techniques its ONLY/LAB_ONLY lists allow in a few of its own files, none of them glue.
LINT_BANNED = (r"lv_style_set_blur|transform_|skew|lv_screen_load_anim|lv_tileview|lv_obj_add_flag|lv_obj_remove_flag|"
               r"LV_COLOR_DEPTH|lv_subject_init_|lv_tiny_ttf_set_size|opa_layered|LV_COLOR_FORMAT_NATIVE|"
               r"lv_grad_linear_init|clip_corner|LV_STYLE_TRANSFORM|LV_STYLE_CLIP_CORNER|LV_STYLE_OPA_LAYERED")
LINT_ALLOWED_ELSEWHERE = (r"lv_obj_set_style_blur|LV_STYLE_BLUR|_drop_shadow|DROP_SHADOW|lv_grad_radial_init|"
                          r"lv_grad_conical_init|lv_draw_blur|lv_image_set_rotation|lv_image_set_scale|theme_icon_svg\(")

FAKE_HEADERS = {
    "esp_err.h": r'''
#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NOT_ALLOWED 0x10D
''',
    "esp_log.h": r'''
#pragma once
extern int log_warnings;
#define ESP_LOGW(tag, ...) ((void)(tag), log_warnings++)
#define ESP_LOGD(tag, ...) ((void)(tag))
''',
    "sdkconfig.h": "#pragma once\n#define CONFIG_MUSE_RELAYS 1\n",
    # Subjects remember whether they were touched off the LVGL task.
    "lvgl.h": r'''
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef struct lv_obj_t lv_obj_t;
typedef struct lv_indev_t lv_indev_t;
typedef struct lv_timer_t lv_timer_t;
typedef void (*lv_timer_cb_t)(lv_timer_t *t);
lv_timer_t *lv_timer_create(lv_timer_cb_t cb, uint32_t period, void *user_data);
typedef struct { int32_t v; } lv_subject_t;
typedef enum { LV_SUBJECT_TYPE_INT } lv_subject_type_t;
extern bool on_lvgl_task;
extern int subject_calls_off_task, subject_sets;
lv_subject_t *lv_subject_create(lv_subject_type_t type);
int32_t lv_subject_get_int(lv_subject_t *s);
void lv_subject_set_int(lv_subject_t *s, int32_t v);
static inline bool lv_streq(const char *a, const char *b) { return strcmp(a, b) == 0; }
#define LV_CLAMP(min, val, max) ((val) < (min) ? (min) : (val) > (max) ? (max) : (val))
''',
    "freertos/FreeRTOS.h": r'''
#pragma once
#include <stdint.h>
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
extern int critical;
#define portENTER_CRITICAL(m) ((void)(m), critical++)
#define portEXIT_CRITICAL(m) ((void)(m), critical--)
#define pdTRUE 1
#define pdFALSE 0
typedef int BaseType_t;
typedef uint32_t TickType_t;
''',
    "freertos/queue.h": r'''
#pragma once
typedef struct fake_queue *QueueHandle_t;
QueueHandle_t xQueueCreate(unsigned len, unsigned size);
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait);
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait);
''',
    "muse_board.h": r'''
#pragma once
#include <stdbool.h>
#include "esp_err.h"
typedef struct {
    int relay_count;
    esp_err_t (*relay_set)(int ch, bool on);
    bool (*relay_get)(int ch);
} muse_board_t;
extern const muse_board_t *muse_board;
''',
}

COMMON_FAKES = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lvgl.h"
int log_warnings;
static lv_timer_cb_t timer_cb[4];
static uint32_t timer_period[4];
static int timers;
lv_timer_t *lv_timer_create(lv_timer_cb_t cb, uint32_t period, void *user_data) {
    (void)user_data;
    assert(timers < 4);
    timer_cb[timers] = cb;
    timer_period[timers] = period;
    timers++;
    return (lv_timer_t *)&timer_cb[timers - 1];
}
'''

STORE_TESTS = COMMON_FAKES + r'''
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "muse_home.h"
#include "muse_home_priv.h"
#include "model.h"

bool on_lvgl_task = true;
int subject_calls_off_task, subject_sets, critical;
lv_subject_t *lv_subject_create(lv_subject_type_t type) { (void)type; return calloc(1, sizeof(lv_subject_t)); }
int32_t lv_subject_get_int(lv_subject_t *s) { subject_calls_off_task += !on_lvgl_task; return s->v; }
void lv_subject_set_int(lv_subject_t *s, int32_t v) { subject_calls_off_task += !on_lvgl_task; subject_sets++; s->v = v; }

struct fake_queue { unsigned len, size, head, count; unsigned char *buf; };
QueueHandle_t xQueueCreate(unsigned len, unsigned size) {
    QueueHandle_t q = calloc(1, sizeof(*q));
    q->len = len; q->size = size; q->buf = malloc(len * size);
    return q;
}
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait) {
    assert(wait == 0);   /* never blocks */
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

static void drain(void) {
    on_lvgl_task = true;
    timer_cb[0](NULL);
}

static int calls;
static char last_id[MUSE_HOME_ID_MAX];
static int last_on, last_level, last_src;
static esp_err_t relay_backend(const char *id, int on, int level, int sp, muse_home_src_t src) {
    (void)sp;
    calls++;
    strcpy(last_id, id);
    last_on = on; last_level = level; last_src = (int)src;
    return ESP_OK;
}
static esp_err_t switch_backend(const char *id, int on, int level, int sp, muse_home_src_t src) {
    (void)id; (void)on; (void)level; (void)sp; (void)src;
    calls += 100;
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
    assert(timers == 1 && timer_period[0] == 20);
    assert(critical == 0);
}

/* Requests and reports from other tasks queue; only the LVGL timer applies them. */
static void queued_until_drained(void) {
    start();
    entity_t *e = model_find("light.floor_lamp");
    assert(e && lv_subject_get_int(e->on) == 0);
    on_lvgl_task = false;
    int sets = subject_sets;
    assert(muse_home_request("light.floor_lamp", 1, 30, -1, MUSE_HOME_SRC_AI) == ESP_OK);
    assert(muse_home_report("climate.thermostat", -1, -1, 230) == ESP_OK);
    muse_home_entity_t got;
    assert(muse_home_get("light.floor_lamp", &got) && !got.on);   /* still the confirmed state */
    assert(subject_sets == sets && subject_calls_off_task == 0);
    drain();
    assert(lv_subject_get_int(e->on) == 1 && lv_subject_get_int(e->level) == 30);
    assert(lv_subject_get_int(model_setpoint_x10) == 230);
    assert(muse_home_get("light.floor_lamp", &got) && got.on && got.level == 30 && got.kind == MUSE_HOME_LIGHT);
    assert(muse_home_get("climate.thermostat", &got) && got.setpoint_x10 == 230 && got.kind == MUSE_HOME_CLIMATE);
    assert(critical == 0);
}

/* The longest matching prefix takes a request and the pages show its report, not the request. */
static void backends_confirm(void) {
    start();
    assert(muse_home_add_backend("switch.", switch_backend) == ESP_OK);
    assert(muse_home_add_backend("switch.relay_", relay_backend) == ESP_OK);
    entity_t *e = model_find("switch.relay_2");
    assert(e && e == &model_entities[MODEL_ENTITY_COUNT - 1]);
    model_toggle(e);   /* a tap on the card */
    drain();
    assert(calls == 1 && !strcmp(last_id, "switch.relay_2") && last_on == 1 && last_level == -1);
    assert(last_src == MUSE_HOME_SRC_UI);
    assert(lv_subject_get_int(e->on) == 0);   /* nothing confirmed yet */
    assert(muse_home_report("switch.relay_2", 1, -1, -1) == ESP_OK);
    drain();
    assert(lv_subject_get_int(e->on) == 1);
    assert(muse_home_request("switch.coffee", 1, -1, -1, MUSE_HOME_SRC_UI) == ESP_OK);
    drain();
    assert(calls == 101);
    /* No backend: taken at once. */
    entity_t *fan = model_find("fan.purifier");
    model_set_level(fan, 70);
    drain();
    assert(lv_subject_get_int(fan->level) == 70 && lv_subject_get_int(fan->on) == 1);
}

static void bad_requests(void) {
    start();
    assert(muse_home_request("light.nowhere", 1, -1, -1, MUSE_HOME_SRC_AI) == ESP_ERR_NOT_FOUND);
    assert(muse_home_request(NULL, 1, -1, -1, MUSE_HOME_SRC_AI) == ESP_ERR_NOT_FOUND);
    assert(muse_home_request("light.ceiling", 2, -1, -1, MUSE_HOME_SRC_AI) == ESP_ERR_INVALID_ARG);
    assert(muse_home_request("light.ceiling", -1, 101, -1, MUSE_HOME_SRC_AI) == ESP_ERR_INVALID_ARG);
    assert(muse_home_request("climate.thermostat", -1, -1, 400, MUSE_HOME_SRC_AI) == ESP_ERR_INVALID_ARG);
    int sent = 0;
    while (muse_home_request("light.ceiling", 0, -1, -1, MUSE_HOME_SRC_AI) == ESP_OK) sent++;
    assert(sent == 16);
    assert(muse_home_request("light.ceiling", 0, -1, -1, MUSE_HOME_SRC_AI) == ESP_ERR_NO_MEM);
    drain();
    assert(muse_home_request("light.ceiling", 0, -1, -1, MUSE_HOME_SRC_AI) == ESP_OK);
    muse_home_entity_t got;
    assert(!muse_home_get("light.nowhere", &got) && !muse_home_get_index(muse_home_count(), &got));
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
    lv_subject_set_int(model_setpoint_x10, 250);   /* the Climate page's drag */
    drain();
    assert(heard == 2 && !strcmp(heard_last.id, "climate.thermostat") && heard_last.setpoint_x10 == 250);
    drain();
    assert(heard == 2);
    assert(muse_home_count() == MODEL_ENTITY_COUNT + 1 && MODEL_ENTITY_COUNT == 12);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: queued_until_drained(); break;
    case 1: backends_confirm(); break;
    case 2: bad_requests(); break;
    case 3: listeners(); break;
    default: return 2;
    }
    return 0;
}
'''

RELAY_TESTS = COMMON_FAKES + r'''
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
    *out = (muse_home_entity_t){ .id = id, .on = shown[ch] };
    return true;
}

static void start(void) {
    muse_home_relays_init();
    assert(backend && !strcmp(backend_prefix, "switch.relay_") && timers == 1 && timer_period[0] == 250);
}

/* A tap closes the relay through muse_relays_set and the card shows the result. */
static void touch_switches(void) {
    start();
    assert(backend("switch.relay_2", 1, -1, -1, MUSE_HOME_SRC_UI) == ESP_OK);
    assert(relay[1] && !relay[0] && relay_sets == 1);
    assert(reports == 1 && !strcmp(report_id, "switch.relay_2") && report_on == 1);
    refuse = ESP_ERR_INVALID_STATE;   /* the 500 ms limit */
    assert(backend("switch.relay_2", 0, -1, -1, MUSE_HOME_SRC_UI) == ESP_ERR_INVALID_STATE);
    assert(relay[1] && reports == 2 && report_on == 1);   /* the card snaps back */
}

/* Only a touch closes a relay: Muse and firmware requests are refused untouched. */
static void others_refused(void) {
    start();
    assert(backend("switch.relay_1", 1, -1, -1, MUSE_HOME_SRC_AI) == ESP_ERR_NOT_ALLOWED);
    assert(backend("switch.relay_1", 1, -1, -1, MUSE_HOME_SRC_DEVICE) == ESP_ERR_NOT_ALLOWED);
    assert(relay_sets == 0 && !relay[0] && log_warnings == 2);
}

static void bad_ids(void) {
    start();
    const char *bad[] = { "switch.relay_3", "switch.relay_0", "switch.relay_10", "switch.relay_" };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        assert(backend(bad[i], 1, -1, -1, MUSE_HOME_SRC_UI) == ESP_ERR_NOT_FOUND);
    }
    assert(relay_sets == 0 && reports == 0);
}

/* The Relays page or a restore changed one: the card follows. */
static void poll_follows(void) {
    start();
    timer_cb[0](NULL);
    assert(reports == 0);
    relay[0] = true;
    timer_cb[0](NULL);
    assert(reports == 1 && !strcmp(report_id, "switch.relay_1") && report_on == 1);
}

static void no_relays(void) {
    board.relay_count = 0;
    muse_home_relays_init();
    assert(!backend && timers == 0);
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
'''


def build(tmp, name, sources, includes):
    main = Path(tmp) / f"{name}.c"
    main.write_text(sources[0])
    binary = main.with_suffix("")
    flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
             "-include", str(HERE / "host_compat.h")]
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
        cls.store = build(cls.tmp.name, "store", [STORE_TESTS, HOME / "muse_home_store.c", HOME / "src/model.c"],
                          [fakes, HOME / "include", HOME, HOME / "src", HOME / "port"])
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


if __name__ == "__main__":
    unittest.main()
