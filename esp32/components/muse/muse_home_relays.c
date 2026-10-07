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
 * The 86 panel's relays as the home pages' "switch.relay_1" and
 * "switch.relay_2" cards. A card opens its relay on a tap and closes it only
 * after a hold (confirm_on in muse_home/port/model_extra.h). Its request goes
 * through muse_relays_set(), with its 500 ms limit, interlock and restore
 * state, and the card shows what the relay did. Only a touch closes a relay:
 * requests from anywhere else are refused until such a path has its own
 * confirmation.
 */
#include "muse_home_relays.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "lvgl.h"

#include "muse_board.h"
#include "muse_home.h"
#include "muse_relays.h"

static const char *TAG = "muse_home";

#define PREFIX "switch.relay_"
#define POLL_MS 250     /* picks up the Relays page's and a restore's changes */
#define RELAYS 2        /* entities in muse_home/port/model_extra.h */

static int channel(const char *id)
{
    int ch = id[sizeof(PREFIX) - 1] - '1';
    return strlen(id) == sizeof(PREFIX) && ch >= 0 && ch < RELAYS && ch < muse_board->relay_count ? ch : -1;
}

static void report(int ch)
{
    char id[MUSE_HOME_ID_MAX];
    snprintf(id, sizeof(id), PREFIX "%d", ch + 1);
    muse_home_report(id, muse_board->relay_get(ch), MUSE_HOME_UNCHANGED, MUSE_HOME_UNCHANGED);
}

static esp_err_t relay_request(const char *id, int on, int level, int setpoint_x10, muse_home_src_t src)
{
    (void)level;
    (void)setpoint_x10;
    int ch = channel(id);
    if (ch < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    if (src != MUSE_HOME_SRC_UI) {
        ESP_LOGW(TAG, "relay %d: request from source %d refused, only a touch switches a relay", ch + 1, (int)src);
        return ESP_ERR_NOT_ALLOWED;
    }
    esp_err_t err = on == MUSE_HOME_UNCHANGED ? ESP_OK : muse_relays_set(ch, on, "home");
    report(ch);   /* the card shows the relay, refused or not */
    return err;
}

static void poll(lv_timer_t *t)
{
    (void)t;
    for (int ch = 0; ch < RELAYS && ch < muse_board->relay_count; ch++) {
        char id[MUSE_HOME_ID_MAX];
        snprintf(id, sizeof(id), PREFIX "%d", ch + 1);
        muse_home_entity_t e;
        if (muse_home_get(id, &e) && e.on != muse_board->relay_get(ch)) {
            report(ch);
        }
    }
}

void muse_home_relays_init(void)
{
    if (!muse_board->relay_count || !muse_board->relay_get) {
        return;
    }
    muse_home_add_backend(PREFIX, relay_request);
    lv_timer_create(poll, POLL_MS, NULL);
}
