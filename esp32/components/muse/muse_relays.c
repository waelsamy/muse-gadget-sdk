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

#include "muse_relays.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "lvgl.h"
#include "nvs.h"

#include "muse_board.h"

static const char *TAG = "muse_relays";

#define NS "relays"
#define RESTORE_DELAY_MS 10000  /* time to cancel it on screen; power that flickers doesn't cycle the loads */
#define RESTORE_TICK_MS 250     /* the banner's countdown */

#define COLOR_CARD 0x1a1530
#define COLOR_WARN 0xffb45c
#define COLOR_ACCENT 0xa77dff
#define COLOR_ON_ACCENT 0x120d24

static nvs_handle_t s_nvs;
static bool s_open;
static bool s_restore;
static uint8_t s_pending;       /* relays a restore will close */
static lv_timer_t *s_restore_timer;
static uint32_t s_restore_start;
static lv_obj_t *s_banner, *s_banner_text;

static int count(void)
{
    int n = muse_board->relay_set && muse_board->relay_get ? muse_board->relay_count : 0;
    return n < MUSE_RELAYS_MAX ? n : MUSE_RELAYS_MAX;
}

static void save_states(void)
{
    uint8_t on = 0;
    for (int i = 0; i < count(); i++) {
        on |= (uint8_t)(muse_board->relay_get(i) << i);
    }
    nvs_set_u8(s_nvs, "on", on);
    nvs_commit(s_nvs);
}

static const char *reset_name(esp_reset_reason_t why)
{
    switch (why) {
    case ESP_RST_PANIC:
        return "panic";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
        return "watchdog";
    case ESP_RST_BROWNOUT:
        return "brownout";
    case ESP_RST_PWR_GLITCH:
        return "power glitch";
    case ESP_RST_CPU_LOCKUP:
        return "CPU lockup";
    case ESP_RST_DEEPSLEEP:
        return "deep sleep";
    default:
        return "restart";
    }
}

static void end_restore(void)
{
    lv_timer_delete(s_restore_timer);
    s_restore_timer = NULL;
    lv_obj_delete_async(s_banner);   /* Cancel's own click may be what ends it */
    s_banner = NULL;
}

static void cancel_restore(const char *why)
{
    if (s_restore_timer) {
        end_restore();
        ESP_LOGI(TAG, "restore cancelled: %s", why);
    }
}

static esp_err_t set(int ch, bool on, const char *who)
{
    if (on != muse_board->relay_get(ch)) {
        ESP_LOGI(TAG, "relay %d: %s from %s", ch + 1, on ? "close" : "open", who);
    }
    return muse_board->relay_set(ch, on);
}

static void on_banner_cancel(lv_event_t *e)
{
    (void)e;
    cancel_restore("cancelled on screen");
}

/* "Relay 2 turns on in 9 s" or "Relays 1 and 2 turn on in 9 s". */
static void banner_text(char *buf, size_t len, int secs)
{
    char list[32] = "";
    int n = 0, total = __builtin_popcount(s_pending);
    for (int i = 0; i < count(); i++) {
        if (s_pending & (1u << i)) {
            size_t at = strlen(list);
            n++;
            snprintf(list + at, sizeof(list) - at, "%s%d", n == 1 ? "" : n == total ? " and " : ", ", i + 1);
        }
    }
    snprintf(buf, len, total > 1 ? "Relays %s turn on in %d s" : "Relay %s turns on in %d s", list, secs);
}

/* Over every screen until the restore runs or is cancelled: the switches
 * show the relays open until then. Opaque, so a page slide's copy of the
 * screen hides under it. */
static void banner_create(void)
{
    s_banner = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_banner);
    lv_obj_set_size(s_banner, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_align(s_banner, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_banner, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_banner, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_border_side(s_banner, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(s_banner, 3, 0);
    lv_obj_set_style_border_color(s_banner, lv_color_hex(COLOR_WARN), 0);
    lv_obj_set_style_pad_hor(s_banner, 24, 0);
    lv_obj_set_style_pad_ver(s_banner, 14, 0);
    lv_obj_set_style_pad_column(s_banner, 16, 0);
    lv_obj_set_flex_flow(s_banner, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_banner, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(s_banner, LV_OBJ_FLAG_SCROLLABLE);

    s_banner_text = lv_label_create(s_banner);
    lv_obj_set_style_text_font(s_banner_text, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_banner_text, lv_color_hex(COLOR_WARN), 0);
    lv_label_set_long_mode(s_banner_text, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_flex_grow(s_banner_text, 1);

    lv_obj_t *b = lv_button_create(s_banner);
    lv_obj_remove_style_all(b);
    lv_obj_set_style_radius(b, 18, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_pad_hor(b, 24, 0);
    lv_obj_set_style_pad_ver(b, 14, 0);
    lv_obj_set_ext_click_area(b, 12);
    lv_obj_add_event_cb(b, on_banner_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COLOR_ON_ACCENT), 0);
    lv_label_set_text(l, "Cancel");
}

static void on_restore_tick(lv_timer_t *t)
{
    (void)t;
    int secs = muse_relays_restore_pending_s();
    if (secs > 0) {
        char buf[80];
        banner_text(buf, sizeof(buf), secs);
        if (strcmp(lv_label_get_text(s_banner_text), buf) != 0) {
            lv_label_set_text(s_banner_text, buf);
        }
        return;
    }
    end_restore();
    for (int i = 0; i < count(); i++) {
        if (s_pending & (1u << i)) {
            set(i, true, "restore");
        }
    }
}

void muse_relays_init(void)
{
    if (!count() || nvs_open(NS, NVS_READWRITE, &s_nvs) != ESP_OK) {
        return;
    }
    s_open = true;
    uint8_t restore = 0, on = 0;
    nvs_get_u8(s_nvs, "restore", &restore);
    s_restore = restore;
    if (!s_restore) {
        return;
    }
    esp_reset_reason_t why = esp_reset_reason();
    if (why != ESP_RST_POWERON) {
        ESP_LOGW(TAG, "left open after a %s (reset reason %d), not restored", reset_name(why), (int)why);
        save_states();
        return;
    }
    nvs_get_u8(s_nvs, "on", &on);
    s_pending = on & (uint8_t)((1u << count()) - 1);
    if (!s_pending) {
        return;
    }
    /* A power-on reset, or the reset pin (a RESET press, or the serial port's auto-reset when flashing or opening
     * the monitor): the P4 reports both as ESP_RST_POWERON. */
    ESP_LOGW(TAG, "restoring 0x%02x in %d s (power-on or reset-pin reset)", s_pending, RESTORE_DELAY_MS / 1000);
    s_restore_start = lv_tick_get();
    s_restore_timer = lv_timer_create(on_restore_tick, RESTORE_TICK_MS, NULL);
    banner_create();
    on_restore_tick(s_restore_timer);
}

esp_err_t muse_relays_set(int ch, bool on, const char *who)
{
    if (!count()) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (ch < 0 || ch >= count()) {
        return ESP_ERR_INVALID_ARG;
    }
    cancel_restore("a relay was switched");
    esp_err_t err = set(ch, on, who);
    if (err == ESP_OK && s_open && s_restore) {
        save_states();
    }
    return err;
}

bool muse_relays_restore(void)
{
    return s_restore;
}

int muse_relays_restore_pending_s(void)
{
    if (!s_restore_timer) {
        return 0;
    }
    uint32_t gone = lv_tick_elaps(s_restore_start);
    return gone >= RESTORE_DELAY_MS ? 0 : (int)((RESTORE_DELAY_MS - gone + 999) / 1000);
}

void muse_relays_set_restore(bool on)
{
    if (!s_open) {
        return;
    }
    if (!on) {
        cancel_restore("restore turned off");
    }
    s_restore = on;
    nvs_set_u8(s_nvs, "restore", on);
    if (on) {
        save_states();
    }
    nvs_commit(s_nvs);
    ESP_LOGI(TAG, "restore after power loss %s", on ? "on" : "off");
}
