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
#include "nvs.h"

#include "muse_board.h"

static const char *TAG = "muse_relays";

#define NS "relays"

static nvs_handle_t s_nvs;
static bool s_open;
static bool s_restore;

static int count(void)
{
    int n = muse_board->relay_set && muse_board->relay_get ? muse_board->relay_count : 0;
    return n < MUSE_RELAYS_MAX ? n : MUSE_RELAYS_MAX;
}

/* With CONFIG_MUSE_RELAYS_INTERLOCK, `ch` stays open while another is closed. */
static bool interlocked(int ch, bool on)
{
#if CONFIG_MUSE_RELAYS_INTERLOCK
    for (int i = 0; on && i < count(); i++) {
        if (i != ch && muse_board->relay_get(i)) {
            return true;
        }
    }
#endif
    (void)ch;
    (void)on;
    return false;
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
    default:
        return "restart";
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
        ESP_LOGW(TAG, "left open after a %s, not restored", reset_name(why));
        save_states();
        return;
    }
    nvs_get_u8(s_nvs, "on", &on);
    ESP_LOGI(TAG, "restoring after power loss: 0x%02x", on);
    for (int i = 0; i < count(); i++) {
        if ((on & (1u << i)) && !interlocked(i, true)) {
            muse_board->relay_set(i, true);
        }
    }
}

esp_err_t muse_relays_set(int ch, bool on)
{
    if (!count()) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (interlocked(ch, on)) {
        ESP_LOGW(TAG, "relay %d: close refused, another relay is closed (interlock)", ch + 1);
        return ESP_ERR_NOT_ALLOWED;
    }
    esp_err_t err = muse_board->relay_set(ch, on);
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
    s_restore = on;
    nvs_set_u8(s_nvs, "restore", on);
    if (on) {
        save_states();
    }
    nvs_commit(s_nvs);
    ESP_LOGI(TAG, "restore after power loss %s", on ? "on" : "off");
}
