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

/**
 * The part of the pacing module that portable code uses (cache, nav, theme, ui and the screens). pace.c implements
 * it on the desktop; a device build provides these eight functions (e.g. an esp_timer clock, lv_refr_now(), no HUD).
 */
#pragma once

#include "lvgl.h"

uint64_t pace_now_ns(void);                 /* monotonic clock used for all measurements */
float pace_cpu_est(float desktop_ms);       /* desktop CPU ms -> P4 ms (K median for the depth, rev3), no flush */
uint32_t pace_iteration(void);              /* number of main loop iterations started so far */
void pace_refr_sync(void);                  /* lv_refr_now() for this display, which has no refresh timer */
bool pace_hud_coords(lv_area_t * a);        /* HUD box on screen; false without a HUD (nav screen copies) */
/* A large PSRAM memcpy done in this iteration: its desktop time is replaced by bytes / P4 PSRAM copy rate. */
void pace_copy_account(size_t bytes, uint64_t desktop_ns);
const char * pace_depth_name(void);         /* "RGB888" / "RGB565" */
const char * pace_board_name(void);         /* board profile name (pace_cfg_t.board), "Custom board" if unset */
