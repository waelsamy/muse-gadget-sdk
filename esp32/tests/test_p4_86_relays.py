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

"""Compile the 86 panel's relay driver and Muse's relay restore against fakes."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"

COMMON = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_ALLOWED 0x10D
static void fake_log(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }
#define ESP_LOGI fake_log
#define ESP_LOGW fake_log
'''

DRIVER_FAKES = COMMON + r'''
#define CONFIG_MUSE_P4_86_RELAY_ACTIVE_LEVEL ACTIVE
#define ESP_RETURN_ON_ERROR(x, tag, msg) do { esp_err_t e_ = (x); (void)(tag); if (e_ != ESP_OK) return e_; } while (0)
typedef int gpio_num_t;
#define GPIO_NUM_32 32
#define GPIO_NUM_46 46
typedef enum { GPIO_MODE_DISABLE, GPIO_MODE_INPUT, GPIO_MODE_OUTPUT } gpio_mode_t;
typedef struct {
    uint64_t pin_bit_mask;
    gpio_mode_t mode;
    int pull_up_en, pull_down_en, intr_type;
} gpio_config_t;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
static int s_critical;
#define portENTER_CRITICAL(m) ((void)(m), assert(!s_critical), s_critical = 1)
#define portEXIT_CRITICAL(m) ((void)(m), assert(s_critical), s_critical = 0)
static const char *TAG = "board";
typedef struct { int chan_id, voltage_mv; } esp_ldo_channel_config_t;
typedef struct ldo *esp_ldo_channel_handle_t;
static bool ldo_on;
static esp_err_t esp_ldo_acquire_channel(const esp_ldo_channel_config_t *c, esp_ldo_channel_handle_t *h) {
    assert(c->chan_id == 4 && c->voltage_mv == 3300);
    ldo_on = true;
    *h = (esp_ldo_channel_handle_t)&ldo_on;
    return ESP_OK;
}
static int level[64], set_count[64], closes[64];
static bool output[64];
static int64_t now_us;
static int64_t esp_timer_get_time(void) { return now_us; }
static esp_err_t gpio_set_level(gpio_num_t pin, uint32_t l) {
    level[pin] = (int)l;
    set_count[pin]++;
    if (output[pin] && (int)l == ACTIVE) closes[pin]++;
    return ESP_OK;
}
static esp_err_t gpio_config(const gpio_config_t *c) {
    for (int pin = 0; pin < 64; pin++) {
        if (!(c->pin_bit_mask & (1ULL << pin))) continue;
        assert(c->mode == GPIO_MODE_OUTPUT);
        assert(!c->pull_up_en && !c->pull_down_en);
        assert(set_count[pin] == 1 && level[pin] == !ACTIVE);   /* open before it drives */
        assert(ldo_on);   /* GPIO46's pad is powered before it's set */
        output[pin] = true;
    }
    return ESP_OK;
}
static bool sleep_held[64];
static esp_err_t gpio_sleep_sel_dis(gpio_num_t pin) { assert(output[pin]); sleep_held[pin] = true; return ESP_OK; }
'''

DRIVER_TESTS = r'''
static void boot_open(void) {
    assert(relays_init() == ESP_OK);
    for (int i = 0; i < RELAYS; i++) {
        int pin = RELAY_GPIO[i];
        assert(output[pin] && level[pin] == !ACTIVE && closes[pin] == 0 && sleep_held[pin]);
        assert(!relay_get(i));
    }
    assert(RELAY_GPIO[0] == 32 && RELAY_GPIO[1] == 46);
}
/* A relay closes at most once every 500 ms after its last change; it opens at once. */
static void rate_limit(void) {
    assert(relays_init() == ESP_OK);
    now_us = 1000000;
    assert(relay_set(0, true) == ESP_OK && level[32] == ACTIVE && relay_get(0));
    now_us += 100000;
    assert(relay_set(0, false) == ESP_OK && level[32] == !ACTIVE && !relay_get(0));   /* a mis-tap undone */
    now_us += 100000;
    assert(relay_set(0, true) == ESP_ERR_INVALID_STATE && level[32] == !ACTIVE && !relay_get(0));
    now_us += 399999;
    assert(relay_set(0, true) == ESP_ERR_INVALID_STATE);
    now_us += 1;
    assert(relay_set(0, true) == ESP_OK && level[32] == ACTIVE);
    assert(relay_set(0, false) == ESP_OK && !relay_get(0));
    int sets = set_count[32];
    assert(relay_set(0, false) == ESP_OK && set_count[32] == sets);   /* unchanged: no write */
    assert(closes[32] == 2);
    assert(!s_critical);
}
static void bad_channels(void) {
    assert(relays_init() == ESP_OK);
    assert(relay_set(-1, true) == ESP_ERR_INVALID_ARG && relay_set(2, true) == ESP_ERR_INVALID_ARG);
    assert(!relay_get(-1) && !relay_get(2));
    assert(closes[32] == 0 && closes[46] == 0);
}
/* CONFIG_MUSE_RELAYS_INTERLOCK: one relay closes only while the other is open, and 200 ms after it opened. */
static void interlock(void) {
    assert(relays_init() == ESP_OK);
    now_us = 1000000;
    assert(relay_set(0, true) == ESP_OK);
#if CONFIG_MUSE_RELAYS_INTERLOCK
    assert(relay_set(1, true) == ESP_ERR_NOT_ALLOWED && !relay_get(1) && closes[46] == 0);
    assert(relay_set(1, false) == ESP_OK);   /* opening is never refused */
    now_us += 600000;
    assert(relay_set(0, false) == ESP_OK);
    now_us += 199999;
    assert(relay_set(1, true) == ESP_ERR_NOT_ALLOWED && closes[46] == 0);
    now_us += 1;
    assert(relay_set(1, true) == ESP_OK && relay_get(1));
#else
    assert(relay_set(1, true) == ESP_OK && relay_get(0) && relay_get(1));
#endif
    assert(!s_critical);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: boot_open(); break;
    case 1: rate_limit(); break;
    case 2: bad_channels(); break;
    case 3: interlock(); break;
    default: return 2;
    }
    return 0;
}
'''

RESTORE_FAKES = COMMON + r'''
#include <stdio.h>
#include <string.h>
typedef struct {
    int relay_count;
    esp_err_t (*relay_set)(int ch, bool on);
    bool (*relay_get)(int ch);
} muse_board_t;
static bool relay[2];
static int relay_sets;
static esp_err_t fake_set(int ch, bool on) { relay[ch] = on; relay_sets++; return ESP_OK; }
static bool fake_get(int ch) { return relay[ch]; }
static const muse_board_t board = { 2, fake_set, fake_get };
static const muse_board_t *muse_board = &board;
typedef enum {
    ESP_RST_UNKNOWN, ESP_RST_POWERON, ESP_RST_EXT, ESP_RST_SW, ESP_RST_PANIC, ESP_RST_INT_WDT,
    ESP_RST_TASK_WDT, ESP_RST_WDT, ESP_RST_DEEPSLEEP, ESP_RST_BROWNOUT, ESP_RST_SDIO, ESP_RST_USB,
    ESP_RST_JTAG, ESP_RST_EFUSE, ESP_RST_PWR_GLITCH, ESP_RST_CPU_LOCKUP,
} esp_reset_reason_t;
typedef struct lv_timer_t lv_timer_t;
typedef void (*lv_timer_cb_t)(lv_timer_t *t);
struct lv_timer_t { lv_timer_cb_t cb; uint32_t period; bool live; };
static lv_timer_t timer;
static uint32_t tick_ms;
static uint32_t lv_tick_get(void) { return tick_ms; }
static uint32_t lv_tick_elaps(uint32_t prev) { return tick_ms - prev; }
static lv_timer_t *lv_timer_create(lv_timer_cb_t cb, uint32_t period, void *user_data) {
    (void)user_data;
    assert(!timer.live);
    timer = (lv_timer_t){ cb, period, true };
    return &timer;
}
static void lv_timer_delete(lv_timer_t *t) { assert(t->live); t->live = false; }
/* The repeating timer at `ms` since it was made. */
static void timer_runs_at(uint32_t ms) {
    assert(timer.live);
    tick_ms = ms;
    timer.cb(&timer);
}
/* The banner: objects on the top layer, a label's text and Cancel's click. */
typedef struct lv_event_t lv_event_t;
typedef void (*lv_event_cb_t)(lv_event_t *e);
typedef struct lv_obj_t lv_obj_t;
struct lv_obj_t { lv_obj_t *parent; bool live; char text[96]; lv_event_cb_t clicked; };
static lv_obj_t objs[8], top_layer = { NULL, true, "", NULL };
static int obj_count;
static lv_obj_t *lv_layer_top(void) { return &top_layer; }
static lv_obj_t *obj_create(lv_obj_t *parent) {
    assert(obj_count < 8 && parent->live);
    objs[obj_count] = (lv_obj_t){ parent, true, "", NULL };
    return &objs[obj_count++];
}
#define lv_obj_create obj_create
#define lv_label_create obj_create
#define lv_button_create obj_create
static bool on_screen(const lv_obj_t *o) {
    for (; o; o = o->parent) {
        if (!o->live) return false;
    }
    return true;
}
static void lv_obj_delete_async(lv_obj_t *o) { assert(on_screen(o)); o->live = false; }
static void lv_label_set_text(lv_obj_t *o, const char *t) { snprintf(o->text, sizeof(o->text), "%s", t); }
static const char *lv_label_get_text(const lv_obj_t *o) { return o->text; }
#define LV_EVENT_CLICKED 7
static void lv_obj_add_event_cb(lv_obj_t *o, lv_event_cb_t cb, int code, void *user_data) {
    (void)user_data;
    assert(code == LV_EVENT_CLICKED);
    o->clicked = cb;
}
static lv_obj_t *cancel_button(void) {
    for (int i = 0; i < obj_count; i++) {
        if (objs[i].clicked && on_screen(&objs[i])) return &objs[i];
    }
    return NULL;
}
#define LV_STYLE_ONLY(...) ((void)0)
#define lv_obj_remove_style_all LV_STYLE_ONLY
#define lv_obj_set_size LV_STYLE_ONLY
#define lv_obj_align LV_STYLE_ONLY
#define lv_obj_set_style_bg_opa LV_STYLE_ONLY
#define lv_obj_set_style_bg_color LV_STYLE_ONLY
#define lv_obj_set_style_border_side LV_STYLE_ONLY
#define lv_obj_set_style_border_width LV_STYLE_ONLY
#define lv_obj_set_style_border_color LV_STYLE_ONLY
#define lv_obj_set_style_pad_hor LV_STYLE_ONLY
#define lv_obj_set_style_pad_ver LV_STYLE_ONLY
#define lv_obj_set_style_pad_column LV_STYLE_ONLY
#define lv_obj_set_flex_flow LV_STYLE_ONLY
#define lv_obj_set_flex_align LV_STYLE_ONLY
#define lv_obj_set_scrollable LV_STYLE_ONLY
#define lv_obj_set_style_text_font LV_STYLE_ONLY
#define lv_obj_set_style_text_color LV_STYLE_ONLY
#define lv_label_set_long_mode LV_STYLE_ONLY
#define lv_obj_set_flex_grow LV_STYLE_ONLY
#define lv_obj_set_style_radius LV_STYLE_ONLY
#define lv_obj_set_ext_click_area LV_STYLE_ONLY
static esp_reset_reason_t reason = ESP_RST_POWERON;
static esp_reset_reason_t esp_reset_reason(void) { return reason; }
typedef int nvs_handle_t;
#define NVS_READWRITE 1
static int nvs_restore = -1, nvs_on = -1, writes;
static esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h) {
    assert(ns[0] == 'r' && mode == NVS_READWRITE);
    *h = 7;
    return ESP_OK;
}
static int *key(const char *k) { return k[0] == 'r' ? &nvs_restore : &nvs_on; }
static esp_err_t nvs_get_u8(nvs_handle_t h, const char *k, uint8_t *out) {
    assert(h == 7);
    if (*key(k) < 0) return 0x1102;
    *out = (uint8_t)*key(k);
    return ESP_OK;
}
static esp_err_t nvs_set_u8(nvs_handle_t h, const char *k, uint8_t v) { assert(h == 7); *key(k) = v; writes++; return ESP_OK; }
static esp_err_t nvs_commit(nvs_handle_t h) { assert(h == 7); return ESP_OK; }
'''

RESTORE_TESTS = r'''
static void off_by_default(void) {
    nvs_on = 3;
    muse_relays_init();
    assert(!muse_relays_restore() && relay_sets == 0 && writes == 0 && !timer.live && !obj_count);
    assert(muse_relays_set(0, true, "test") == ESP_OK && relay[0] && writes == 0);   /* not saved while off */
}
/* Power-on (or the reset pin): the saved relays close 10 s later, counted down on a banner. */
static void power_on_restores(void) {
    nvs_restore = 1; nvs_on = 2;
    muse_relays_init();
    lv_obj_t *banner = s_banner;
    assert(muse_relays_restore() && relay_sets == 0 && timer.live && on_screen(banner) && cancel_button());
    assert(banner->parent == &top_layer && !strcmp(s_banner_text->text, "Relay 2 turns on in 10 s"));
    assert(muse_relays_restore_pending_s() == 10);
    timer_runs_at(9001);
    assert(relay_sets == 0 && !strcmp(s_banner_text->text, "Relay 2 turns on in 1 s"));
    timer_runs_at(10000);
    assert(!relay[0] && relay[1] && relay_sets == 1);
    assert(!timer.live && !on_screen(banner) && !s_banner && muse_relays_restore_pending_s() == 0);
}
static void banner_names_every_relay(void) {
    nvs_restore = 1; nvs_on = 3;
    muse_relays_init();
    assert(!strcmp(s_banner_text->text, "Relays 1 and 2 turn on in 10 s"));
}
/* Cancel on the banner: nothing closes. */
static void banner_cancel(void) {
    nvs_restore = 1; nvs_on = 3;
    muse_relays_init();
    lv_obj_t *banner = s_banner;
    timer_runs_at(4000);
    cancel_button()->clicked(NULL);
    assert(!timer.live && !on_screen(banner) && !cancel_button() && muse_relays_restore_pending_s() == 0);
    assert(relay_sets == 0 && !relay[0] && !relay[1] && muse_relays_restore() && nvs_on == 3);
}
static void crash_stays_open(int why) {
    reason = (esp_reset_reason_t)why;
    nvs_restore = 1; nvs_on = 3;
    muse_relays_init();
    assert(relay_sets == 0 && !relay[0] && !relay[1] && !timer.live && !obj_count);
    assert(nvs_on == 0);   /* a later power loss doesn't bring back the old state */
}
static void saves_while_on(void) {
    muse_relays_init();
    relay[0] = true;
    muse_relays_set_restore(true);
    assert(nvs_restore == 1 && nvs_on == 1);
    assert(muse_relays_set(1, true, "test") == ESP_OK && nvs_on == 3);
    muse_relays_set_restore(false);
    assert(nvs_restore == 0);
    int w = writes;
    assert(muse_relays_set(1, false, "test") == ESP_OK && writes == w && nvs_on == 3);
}
/* A person switching a relay, or turning restore off, before the restore runs cancels it. */
static void restore_cancelled(int how) {
    nvs_restore = 1; nvs_on = 3;
    muse_relays_init();
    lv_obj_t *banner = s_banner;
    assert(timer.live && on_screen(banner));
    if (how) {
        muse_relays_set_restore(false);
        assert(relay_sets == 0);
    } else {
        assert(muse_relays_set(1, true, "test") == ESP_OK && relay_sets == 1);
        assert(nvs_on == 2);
    }
    assert(!timer.live && !relay[0] && !on_screen(banner));
}
static void nothing_to_restore(void) {
    nvs_restore = 1; nvs_on = 0;
    muse_relays_init();
    assert(!timer.live && relay_sets == 0 && !obj_count);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    int t = atoi(argv[1]);
    switch (t) {
    case 0: off_by_default(); break;
    case 1: power_on_restores(); break;
    case 2: saves_while_on(); break;
    case 3: restore_cancelled(0); break;
    case 4: restore_cancelled(1); break;
    case 5: nothing_to_restore(); break;
    case 6: banner_names_every_relay(); break;
    case 7: banner_cancel(); break;
    default:
        if (t >= 100) { crash_stays_open(t - 100); break; }
        return 2;
    }
    return 0;
}
'''


def relay_block(board):
    start = board.index("#define RELAY_ON")
    end = board.index("#endif", board.index("static bool relay_get(int ch)"))
    return board[start:end]


def without_includes(source):
    return re.sub(r"^#(?:include|pragma once).*$", "", source, flags=re.M)


def build(tmp, name, source, *defines):
    c = Path(tmp) / f"{name}.c"
    c.write_text(source)
    binary = c.with_suffix("")
    subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall", "-Wextra", "-Werror",
                    *defines, str(c), "-o", str(binary)], check=True, capture_output=True)
    return binary


class P4_86Relays(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        board = (MUSE / "boards/board_waveshare_p4_4b.c").read_text()
        driver = DRIVER_FAKES + relay_block(board) + DRIVER_TESTS
        cls.drivers = {level: build(cls.tmp.name, f"relays_{level}", driver, f"-DACTIVE={level}")
                       for level in (0, 1)}
        cls.interlocked = build(cls.tmp.name, "relays_interlocked", driver, "-DACTIVE=1",
                                "-DCONFIG_MUSE_RELAYS_INTERLOCK=1")
        restore = (RESTORE_FAKES + without_includes((MUSE / "muse_relays.h").read_text())
                   + without_includes((MUSE / "muse_relays.c").read_text()) + RESTORE_TESTS)
        cls.restore = build(cls.tmp.name, "restore", restore)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_driver(self, case):
        for level, binary in self.drivers.items():
            with self.subTest(active_level=level):
                subprocess.run([str(binary), str(case)], check=True)

    def test_relays_are_open_before_their_pins_drive(self):
        self.run_driver(0)

    def test_each_relay_closes_at_most_every_500_ms_and_opens_at_once(self):
        self.run_driver(1)

    def test_bad_channels_are_refused(self):
        self.run_driver(2)

    def test_interlock_keeps_one_relay_open_with_a_dead_time(self):
        for binary in (self.drivers[1], self.interlocked):
            with self.subTest(binary=binary.name):
                subprocess.run([str(binary), "3"], check=True)

    def test_restore_is_off_by_default(self):
        subprocess.run([str(self.restore), "0"], check=True)

    def test_power_on_restores_saved_relays_after_a_countdown_banner(self):
        for case in (1, 6):
            with self.subTest(case=case):
                subprocess.run([str(self.restore), str(case)], check=True)

    def test_cancel_on_the_banner_stops_a_pending_restore(self):
        subprocess.run([str(self.restore), "7"], check=True)

    def test_states_are_saved_only_while_restore_is_on(self):
        subprocess.run([str(self.restore), "2"], check=True)

    def test_switching_a_relay_or_turning_restore_off_cancels_a_pending_restore(self):
        for case in (3, 4):
            with self.subTest(case=case):
                subprocess.run([str(self.restore), str(case)], check=True)

    def test_no_restore_timer_with_nothing_to_restore(self):
        subprocess.run([str(self.restore), "5"], check=True)

    def test_no_restore_after_crash_watchdog_brownout_glitch_or_restart(self):
        # esp_reset_reason_t values in the fake: EXT, SW, PANIC, INT_WDT, TASK_WDT, WDT, DEEPSLEEP, BROWNOUT,
        # PWR_GLITCH, CPU_LOCKUP.
        for why in (2, 3, 4, 5, 6, 7, 8, 9, 14, 15):
            with self.subTest(reason=why):
                subprocess.run([str(self.restore), str(100 + why)], check=True)


if __name__ == "__main__":
    unittest.main()
