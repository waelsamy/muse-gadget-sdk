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
 * it changes and set again 10 s after a power-on reset, unless a relay is
 * switched, restore is turned off or the countdown banner's Cancel is tapped
 * first. Never after any other reset (a panic, a watchdog, a brownout, a
 * restart), which forgets what was saved. The P4 reports a reset-pin reset (a
 * RESET press, or the serial port's auto-reset when flashing or opening the
 * monitor) as a power-on, so a restore follows those too. Kept in NVS
 * namespace "relays". From the LVGL task, or with the display lock held.
 */

#define MUSE_RELAYS_MAX 8

/* After muse_settings_init() and the display, with the display lock held. */
void muse_relays_init(void);
/* muse_board->relay_set, saved for a restore and logged with `who`, the
 * screen it came from. ESP_ERR_INVALID_STATE when closing within 500 ms of
 * the relay's last change (opening is never refused), ESP_ERR_NOT_ALLOWED
 * when closing it would break CONFIG_MUSE_RELAYS_INTERLOCK. */
esp_err_t muse_relays_set(int ch, bool on, const char *who);
bool muse_relays_restore(void);
/* Seconds until a pending restore closes relays, or 0. */
int muse_relays_restore_pending_s(void);
void muse_relays_set_restore(bool on);
