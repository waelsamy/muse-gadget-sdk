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

#include "esp_log.h"
#include "esp_system.h"
#include "lvgl.h"
#include "nvs.h"

#include "muse_board.h"

static const char *TAG = "muse_relays";

#define NS "relays"
#define RESTORE_DELAY_MS 5000   /* power that flickers doesn't cycle the loads */

static nvs_handle_t s_nvs;
static bool s_open;
static bool s_restore;
static uint8_t s_pending;       /* relays a restore will close */
static lv_timer_t *s_restore_timer;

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

static void cancel_restore(const char *why)
{
    if (s_restore_timer) {
        lv_timer_delete(s_restore_timer);
        s_restore_timer = NULL;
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

static void on_restore(lv_timer_t *t)
{
    (void)t;
    s_restore_timer = NULL;   /* a one-shot: LVGL deletes it */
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
    s_restore_timer = lv_timer_create(on_restore, RESTORE_DELAY_MS, NULL);
    lv_timer_set_repeat_count(s_restore_timer, 1);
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
