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
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"

#include "ha.h"

/* The store's queues, from muse_home_start(): requests and reports work from then on. */
void muse_home_store_init(void);

/* ---- Home Assistant's hand-off to the store (from the HA task) ---- */

/* The link's state (model_link_t), its count and its endpoint (model_via_t),
 * applied by the next drain. */
void muse_home_store_link(int link, int count, int via);
/* A new catalogue, in order with the states around it: the store frees it
 * (cfg.free: heap_caps_free) once applied. Waits for room in the queue. */
void muse_home_store_catalog(ha_catalog_t *cat);
/* One entity's state; false when the queue stayed full for `wait`. */
bool muse_home_store_state(const ha_state_t *st, TickType_t wait);
/* A service call's outcome, for the request's tag. */
void muse_home_store_result(uint32_t tag, bool ok);
/* The default room, by area id or name (ha.room): resolved on the LVGL task. */
void muse_home_store_room(const char *id_or_name);
/* The default room's cards, for ha.status (-1 before the pages). */
int muse_home_store_room_cards(void);

/* ---- port/ha_port.c ---- */

#if CONFIG_MUSE_HOME_HA
/* From muse_home_start(): settings, the HA task, connects once there's an IP. */
void ha_port_start(void);
/* Whether a URL and a token are set (NVS or the Kconfig seeds). */
bool ha_port_configured(void);
/* The default room's area id from the settings ("" for none). */
const char *ha_port_room(void);
/* Saves the default room (from the LVGL task: written by the HA task). */
void ha_port_set_room(const char *area_id);
/* Settings' retry: connect now. */
void ha_port_retry(void);
/* The cached catalogue (HA_SPEC 9.3), states unknown; NULL without one. The
 * caller frees it with heap_caps_free. */
ha_catalog_t *ha_port_cached_catalog(void);
#endif
