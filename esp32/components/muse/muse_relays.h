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

#pragma once

#include <stdbool.h>

#include "esp_err.h"

/*
 * The board's relays (muse_board->relay_*), with "restore after power loss".
 * Off by default: every relay starts open. On, each relay's state is saved as
 * it changes and set again after a power-on reset, never after a panic, a
 * watchdog or a brownout. Kept in NVS namespace "relays". From the LVGL task.
 */

#define MUSE_RELAYS_MAX 8

/* After muse_settings_init() and the display. */
void muse_relays_init(void);
/* muse_board->relay_set, saved for a restore; ESP_ERR_INVALID_STATE within
 * 500 ms of the relay's last change, ESP_ERR_NOT_ALLOWED when closing it
 * would break CONFIG_MUSE_RELAYS_INTERLOCK. */
esp_err_t muse_relays_set(int ch, bool on);
bool muse_relays_restore(void);
void muse_relays_set_restore(bool on);
