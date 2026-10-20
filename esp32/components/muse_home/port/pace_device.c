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

#include "pace_device.h"

#include "esp_timer.h"

static lv_display_t *s_disp;
static const char *s_board = "Custom board";
static uint32_t s_refreshes;

/* The pages start a programmatic slide on the next "iteration", after the
 * snapshots that began it; on a device that's the next refresh. */
static void on_refr_start(lv_event_t *e)
{
    (void)e;
    s_refreshes++;
}

void pace_device_init(lv_display_t *disp, const char *board)
{
    s_disp = disp;
    if (board) {
        s_board = board;
    }
    lv_display_add_event_cb(disp, on_refr_start, LV_EVENT_REFR_START, NULL);
}

uint64_t pace_now_ns(void)
{
    return (uint64_t)esp_timer_get_time() * 1000u;
}

/* Measured on the device already. */
float pace_cpu_est(float desktop_ms)
{
    return desktop_ms;
}

uint32_t pace_iteration(void)
{
    return s_refreshes;
}

void pace_refr_sync(void)
{
    lv_refr_now(s_disp);
}

bool pace_hud_coords(lv_area_t *a)
{
    (void)a;
    return false;
}

void pace_copy_account(size_t bytes, uint64_t desktop_ns)
{
    (void)bytes;
    (void)desktop_ns;
}

const char *pace_depth_name(void)
{
    return LV_COLOR_FORMAT_DEFAULT == LV_COLOR_FORMAT_RGB565 ? "RGB565" : "RGB888";
}

const char *pace_board_name(void)
{
    return s_board;
}
