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

"""The relays: the 86 panel's driver, Muse's restore after power loss and its
Relays page, compiled against fakes, and the rules that keep a relay from
closing on its own."""
import os
from pathlib import Path
import re
import shlex
import shutil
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
#define ESP_FAIL (-1)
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
struct lv_obj_t { lv_obj_t *parent; bool live; char text[96]; lv_event_cb_t clicked; bool scrollable; };
static lv_obj_t objs[8], top_layer = { NULL, true, "", NULL, false };
static int obj_count;
static lv_obj_t *lv_layer_top(void) { return &top_layer; }
static lv_obj_t *obj_create(lv_obj_t *parent) {
    assert(obj_count < 8 && parent->live);
    objs[obj_count] = (lv_obj_t){ parent, true, "", NULL, true };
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
/* LVGL 9.5's flags: the banner mustn't scroll. */
#define LV_OBJ_FLAG_SCROLLABLE 0x10
static void lv_obj_remove_flag(lv_obj_t *o, int flag) {
    assert(flag == LV_OBJ_FLAG_SCROLLABLE);
    o->scrollable = false;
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
    assert(!strcmp(ns, "relays") && mode == NVS_READWRITE);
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
    assert(banner->parent == &top_layer && !banner->scrollable);
    assert(!strcmp(s_banner_text->text, "Relay 2 turns on in 10 s"));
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
static void bad_channels(void) {
    assert(muse_relays_set(-1, true, "test") == ESP_ERR_INVALID_ARG);
    assert(muse_relays_set(2, true, "test") == ESP_ERR_INVALID_ARG);
    assert(relay_sets == 0);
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
    case 8: bad_channels(); break;
    default:
        if (t >= 100) { crash_stays_open(t - 100); break; }
        return 2;
    }
    return 0;
}
'''

# The Relays page's switches (muse_settings_ui.c), with the page's building
# blocks and Muse's relays faked.
PAGE_FAKES = COMMON + r'''
#include <stdio.h>
#include <string.h>
#define CONFIG_MUSE_RELAYS 1
#define MUSE_RELAYS_MAX 8
typedef struct lv_event_t lv_event_t;
typedef void (*lv_event_cb_t)(lv_event_t *e);
typedef struct lv_obj_t { bool checked; char text[640]; lv_event_cb_t cb; } lv_obj_t;
struct lv_event_t { lv_obj_t *target; };
#define LV_STATE_CHECKED 1
static lv_obj_t *lv_event_get_target(lv_event_t *e) { return e->target; }
static bool lv_obj_has_state(const lv_obj_t *o, int state) { assert(state == LV_STATE_CHECKED); return o->checked; }
static void lv_obj_set_state(lv_obj_t *o, int state, bool v) { assert(state == LV_STATE_CHECKED); o->checked = v; }
static int64_t now_us = 1000000;
static int64_t esp_timer_get_time(void) { return now_us; }
typedef struct { int relay_count; bool (*relay_get)(int ch); } muse_board_t;
static bool relay[2];
static bool fake_get(int ch) { return relay[ch]; }
static const muse_board_t board = { 2, fake_get };
static const muse_board_t *muse_board = &board;
static esp_err_t next_err;
static int sets;
static esp_err_t muse_relays_set(int ch, bool on, const char *who) {
    assert(!strcmp(who, "settings"));
    sets++;
    if (next_err) return next_err;
    relay[ch] = on;
    return ESP_OK;
}
static bool restore;
static int pending;
static bool muse_relays_restore(void) { return restore; }
static void muse_relays_set_restore(bool on) { restore = on; }
static int muse_relays_restore_pending_s(void) { return pending; }
static lv_obj_t objs[16];
static int obj_count;
static lv_obj_t *new_obj(void) { assert(obj_count < 16); return &objs[obj_count++]; }
static lv_obj_t *page(lv_obj_t *tile, const char *title, bool back, lv_obj_t **list) {
    (void)tile; (void)back;
    assert(!strcmp(title, "RELAYS"));
    *list = new_obj();
    return new_obj();
}
static lv_obj_t *switch_row(lv_obj_t *list, const char *text, bool on, lv_event_cb_t cb) {
    (void)list;
    lv_obj_t *sw = new_obj();
    snprintf(sw->text, sizeof(sw->text), "%s", text);
    sw->checked = on;
    sw->cb = cb;
    return sw;
}
static lv_obj_t *note(lv_obj_t *list, const char *text) {
    (void)list;
    lv_obj_t *l = new_obj();
    snprintf(l->text, sizeof(l->text), "%s", text);
    return l;
}
static void set_text(lv_obj_t *l, const char *text) { snprintf(l->text, sizeof(l->text), "%s", text); }
static lv_obj_t *s_relays;
'''

PAGE_TESTS = r'''
/* A tap on a switch: LVGL flips it, then tells the page. */
static void tap(lv_obj_t *sw) {
    sw->checked = !sw->checked;
    lv_event_t e = { sw };
    sw->cb(&e);
}
static void build(void) {
    build_relays_page(NULL);
    assert(!strcmp(s_relay_sw[0]->text, "Relay 1") && !strcmp(s_relay_sw[1]->text, "Relay 2"));
    assert(!strcmp(s_relay_restore_sw->text, "Restore after power loss"));
}
/* Closing takes a second tap within 4 s; the first only asks for it. */
static void second_tap_closes(void) {
    build();
    tap(s_relay_sw[0]);
    assert(sets == 0 && !relay[0] && !s_relay_sw[0]->checked);
    assert(!strcmp(s_relay_status->text, "Tap again to close relay 1."));
    now_us += 3999999;
    tap(s_relay_sw[0]);
    assert(sets == 1 && relay[0] && s_relay_sw[0]->checked && !strcmp(s_relay_status->text, ""));
    /* Opening is one tap. */
    tap(s_relay_sw[0]);
    assert(sets == 2 && !relay[0] && !s_relay_sw[0]->checked);
}
/* After 4 s the first tap is forgotten, and a tap on another relay doesn't use it. */
static void first_tap_runs_out(void) {
    build();
    tap(s_relay_sw[0]);
    now_us += 4000000;
    tick_relays();
    assert(!strcmp(s_relay_status->text, ""));
    tap(s_relay_sw[0]);
    assert(sets == 0 && !relay[0] && !strcmp(s_relay_status->text, "Tap again to close relay 1."));
    tap(s_relay_sw[1]);
    assert(sets == 0 && !relay[1] && !strcmp(s_relay_status->text, "Tap again to close relay 2."));
}
/* A refused close leaves the switch showing the relay, and says why. */
static void refusals(void) {
    static const struct { esp_err_t err; const char *text; } cases[] = {
        { ESP_ERR_INVALID_STATE, "Too quick: wait half a second before closing it again." },
        { ESP_ERR_NOT_ALLOWED, "Open the other relay first, then wait a moment." },
        { ESP_FAIL, "Couldn't switch the relay." },
    };
    build();
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        next_err = cases[i].err;
        tap(s_relay_sw[1]);
        now_us += 1000000;
        tap(s_relay_sw[1]);
        assert(!relay[1] && !s_relay_sw[1]->checked && !strcmp(s_relay_status->text, cases[i].text));
    }
}
/* The page follows the relays and a pending restore, and switches restore. */
static void follows_and_restores(void) {
    build();
    relay[1] = true;
    pending = 7;
    tick_relays();
    assert(s_relay_sw[1]->checked && !strcmp(s_relay_status->text, "Restore pending: relays close in 7 s."));
    pending = 0;
    tick_relays();
    assert(!strcmp(s_relay_status->text, ""));
    tap(s_relay_restore_sw);
    assert(restore && sets == 0);
    tap(s_relay_restore_sw);
    assert(!restore);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: second_tap_closes(); break;
    case 1: first_tap_runs_out(); break;
    case 2: refusals(); break;
    case 3: follows_and_restores(); break;
    default: return 2;
    }
    return 0;
}
'''


def relay_block(board):
    """The 86 panel's relay functions from the board driver."""
    start = board.index("#define RELAY_ON")
    end = board.index("#endif", board.index("static bool relay_get(int ch)"))
    return board[start:end]


def without_includes(source):
    return re.sub(r"^#(?:include|pragma once).*$", "", source, flags=re.M)


def relays_page(settings):
    """The Relays page's state and functions from muse_settings_ui.c."""
    state = re.search(r"/\* Relays page\. \*/\n.*?(?=#endif)", settings, flags=re.S).group(0)
    start = settings.index("/* ---------- Relays ---------- */")
    end = settings.index("/* ---------- Battery ---------- */")
    return state + settings[start:end]


def compiler():
    cc = shlex.split(os.environ.get("CC", "cc"))
    if not cc or shutil.which(cc[0]) is None:
        raise unittest.SkipTest("C compiler not available")
    return cc


def build(tmp, name, source, *defines):
    c = Path(tmp) / f"{name}.c"
    c.write_text(source)
    binary = c.with_suffix("")
    subprocess.run([*compiler(), "-std=c11", "-Wall", "-Wextra", "-Werror", *defines, str(c), "-o", str(binary)],
                   check=True, capture_output=True)
    return binary


def preprocess(path, *defines):
    """PATH as the compiler sees it with DEFINES (NAME or NAME=VALUE), its
    #includes left out; raises CalledProcessError on an #error."""
    source = re.sub(r"^\s*#\s*include\s+\S+", "", path.read_text(), flags=re.M)
    return subprocess.run([*compiler(), "-E", "-P", "-x", "c", *(f"-D{d}" for d in defines), "-"],
                          input=source, check=True, capture_output=True, text=True).stdout


def code(path):
    """A C file without its comments and string literals. Vendored sources
    needn't be UTF-8 (tinyh264's has a Latin-1 byte in a comment), so bytes
    that aren't decode as U+FFFD."""
    text = re.sub(r"/\*.*?\*/", "", path.read_text(errors="replace"), flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return re.sub(r'"(?:\\.|[^"\\])*"', '""', text)


class P4_86Driver(unittest.TestCase):
    DRIVER = MUSE / "boards/board_waveshare_p4_4b.c"
    P4_86 = ("CONFIG_MUSE_BOARD_WAVESHARE_P4_86=1", "CONFIG_MUSE_P4_86_RELAY_ACTIVE_LEVEL=1",
             "CONFIG_ESP_TASK_WDT_INIT=1", "CONFIG_ESP_TASK_WDT_PANIC=1", "CONFIG_BSP_LCD_DPI_BUFFER_NUMS=2")

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        driver = DRIVER_FAKES + relay_block(cls.DRIVER.read_text()) + DRIVER_TESTS
        cls.drivers = {level: build(cls.tmp.name, f"relays_{level}", driver, f"-DACTIVE={level}")
                       for level in (0, 1)}
        cls.interlocked = build(cls.tmp.name, "relays_interlocked", driver, "-DACTIVE=1",
                                "-DCONFIG_MUSE_RELAYS_INTERLOCK=1")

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

    def test_relays_open_before_app_main_and_init_checks_they_did(self):
        p4_86 = preprocess(self.DRIVER, *self.P4_86)
        self.assertRegex(p4_86, r"__attribute__\(\(constructor\)\) static void relays_early\(void\)\s*\{"
                                r"\s*s_relays_err = relays_init\(\);\s*\}")
        init = re.search(r"static esp_err_t init\(void\)\s*\{(.*?)\n\}", p4_86, flags=re.S).group(1)
        self.assertRegex(init, r"^\s*ESP_RETURN_ON_ERROR\(s_relays_err, ")

    def test_the_86_has_no_power_off_and_talks_on_the_screen(self):
        p4_86 = preprocess(self.DRIVER, *self.P4_86)
        board = re.search(r"static const muse_board_t s_board = \{(.*?)\n\};", p4_86, flags=re.S).group(1)
        self.assertIn('.name = "Waveshare ESP32-P4-86-Panel-ETH-2RO"', board)
        self.assertIn(".touch_talk = true", board)
        self.assertIn('.talk_button = "screen microphone"', board)
        self.assertIn(".talk_hint = { LV_ALIGN_BOTTOM_RIGHT, -24, -24 }", board)
        self.assertIn(".relay_count = 2,", board)
        self.assertNotIn(".power_off", board)
        self.assertNotIn("esp_deep_sleep_start", p4_86)   # it would let go of the relays
        p4_4b = preprocess(self.DRIVER, "CONFIG_BSP_LCD_DPI_BUFFER_NUMS=2")
        self.assertNotIn("relay", p4_4b.lower())

    def test_the_lvgl_task_is_watched(self):
        p4_86 = preprocess(self.DRIVER, *self.P4_86)
        start = re.search(r"static lv_display_t \*display_start\(lv_indev_t \*\*touch\)\s*\{(.*?)\n\}",
                          p4_86, flags=re.S).group(1)
        self.assertIn("lv_timer_create(feed_watchdog, 1000, NULL);", start)
        # A build directory without the watchdog, or with one that only logs, stops with an #error.
        for left_out in ("TASK_WDT", "TASK_WDT_PANIC"):
            with self.subTest(left_out=left_out):
                with self.assertRaises(subprocess.CalledProcessError) as stopped:
                    preprocess(self.DRIVER, *(d for d in self.P4_86 if left_out not in d))
                self.assertIn("needs its task watchdog", stopped.exception.stderr)

    def test_a_drifting_finger_keeps_the_screens_microphone(self):
        # On a screen 600 px wide or more, such as the 86 panel's 720, the
        # microphone's target grows to about 86 px, and a finger drifting off
        # it mustn't scroll the screen, which would lose the press and end the
        # turn. Smaller touch-talk screens keep the 12 px margin.
        ui = code(MUSE / "muse_ui.c")
        talk = re.search(r"if \(muse_board->touch_talk\) \{(.*?)\n    \}\n", ui, flags=re.S).group(1)
        big, small = re.search(r"if \(s_w >= 600\) \{(.*?)\} else \{(.*?)\}", talk, flags=re.S).groups()
        self.assertIn("lv_obj_set_ext_click_area(s_mic_icon, s_w / 24);", big)
        flags = re.search(r"lv_obj_remove_flag\(s_mic_icon,\s*(.*?)\);", big, flags=re.S).group(1)
        self.assertEqual(set(re.split(r"\s*\|\s*", flags.strip())),
                         {"LV_OBJ_FLAG_SCROLLABLE", "LV_OBJ_FLAG_SCROLL_CHAIN", "LV_OBJ_FLAG_GESTURE_BUBBLE"})
        self.assertIn("lv_obj_set_ext_click_area(s_mic_icon, 12);", small)


class RelayRestore(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        restore = (RESTORE_FAKES + without_includes((MUSE / "muse_relays.h").read_text())
                   + without_includes((MUSE / "muse_relays.c").read_text()) + RESTORE_TESTS)
        cls.restore = build(cls.tmp.name, "restore", restore)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case):
        subprocess.run([str(self.restore), str(case)], check=True)

    def test_restore_is_off_by_default(self):
        self.run_case(0)

    def test_power_on_restores_saved_relays_after_a_countdown_banner(self):
        for case in (1, 6):
            with self.subTest(case=case):
                self.run_case(case)

    def test_cancel_on_the_banner_stops_a_pending_restore(self):
        self.run_case(7)

    def test_states_are_saved_only_while_restore_is_on(self):
        self.run_case(2)

    def test_switching_a_relay_or_turning_restore_off_cancels_a_pending_restore(self):
        for case in (3, 4):
            with self.subTest(case=case):
                self.run_case(case)

    def test_no_restore_timer_with_nothing_to_restore(self):
        self.run_case(5)

    def test_bad_channels_are_refused(self):
        self.run_case(8)

    def test_no_restore_after_crash_watchdog_brownout_glitch_or_restart(self):
        # esp_reset_reason_t values in the fake: EXT, SW, PANIC, INT_WDT, TASK_WDT, WDT, DEEPSLEEP, BROWNOUT,
        # PWR_GLITCH, CPU_LOCKUP.
        for why in (2, 3, 4, 5, 6, 7, 8, 9, 14, 15):
            with self.subTest(reason=why):
                self.run_case(100 + why)


class RelaysPage(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        page = PAGE_FAKES + relays_page((MUSE / "muse_settings_ui.c").read_text()) + PAGE_TESTS
        # s_home_relays belongs to the settings list's row, not the page.
        cls.page = build(cls.tmp.name, "page", page, "-Wno-unused-function", "-Wno-unused-variable")

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case):
        subprocess.run([str(self.page), str(case)], check=True)

    def test_closing_takes_a_second_tap_and_opening_one(self):
        self.run_case(0)

    def test_a_first_tap_runs_out_and_belongs_to_its_relay(self):
        self.run_case(1)

    def test_a_refused_close_says_why(self):
        self.run_case(2)

    def test_the_page_follows_the_relays_and_a_pending_restore(self):
        self.run_case(3)

    def test_the_safety_note(self):
        page = (MUSE / "muse_settings_ui.c").read_text()
        note = re.search(r'note\(list, ("Closing a relay.*?");\n', page, flags=re.S).group(1)
        note = "".join(re.findall(r'"((?:\\.|[^"\\])*)"', note))
        self.assertIn("switch off its circuit breaker: an open relay doesn't isolate the wiring", note)
        self.assertIn("Turn restore off before flashing or pressing RESET.", note)
        self.assertIn("qualified electrician", note)
        self.assertNotIn("Home", note)


class RelayRules(unittest.TestCase):
    def test_only_muse_relays_switches_a_relay(self):
        # Every switch goes through muse_relays_set(), which cancels a pending
        # restore, saves the state and logs who asked.
        for path in [*(ROOT / "components").rglob("*.c"), *(ROOT / "components").rglob("*.cpp"),
                     *(ROOT / "main").rglob("*.c"), *(ROOT / "main").rglob("*.cpp")]:
            if path.name == "muse_relays.c":
                continue
            with self.subTest(path=str(path.relative_to(ROOT))):
                self.assertNotRegex(code(path), r"->\s*relay_set\s*\(")

    def test_no_link_command_switches_a_relay(self):
        # Only a person closes a relay: never Muse over Link.
        for path in (ROOT / "main/noise_control.cpp", ROOT / "main/app.c"):
            with self.subTest(path=path.name):
                self.assertNotRegex(path.read_text().lower(), r"relay")


if __name__ == "__main__":
    unittest.main()
