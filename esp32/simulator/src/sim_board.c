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

#include "sim_board.h"
#include "sim_platform.h"

#include <SDL.h>
#include <stdio.h>
#include <string.h>

#define WATCHER_RESOLUTION 412
#define P4_PANEL_RESOLUTION 720

static lv_display_t *s_display;
static const char *s_key;
static lv_indev_t *s_sdl_mouse;
static lv_indev_read_cb_t s_sdl_mouse_read;

/* muse_ui.c reads the selected board through this production global. */
const muse_board_t *muse_board;

static esp_err_t sim_init(void)
{
    return ESP_OK;
}

/* The home pages wrap their touch device's read callback, but LVGL's SDL
 * driver finds its mouse by that callback. So the UI gets a pointer that reads
 * the SDL mouse, which stays as created, disabled, where the driver finds it. */
static void proxy_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    s_sdl_mouse_read(s_sdl_mouse, data);
}

static lv_indev_t *create_pointer(lv_display_t *display)
{
    s_sdl_mouse = lv_sdl_mouse_create();
    if (!s_sdl_mouse) {
        return NULL;
    }
    s_sdl_mouse_read = lv_indev_get_read_cb(s_sdl_mouse);
    lv_indev_enable(s_sdl_mouse, false);
    lv_indev_t *proxy = lv_indev_create();
    lv_indev_set_type(proxy, LV_INDEV_TYPE_POINTER);
    lv_indev_set_display(proxy, display);
    lv_indev_set_read_cb(proxy, proxy_read);
    return proxy;
}

/* lv_sdl_window.c is compiled with SDL_CreateWindow routed here (CMakeLists.txt)
 * so the window gets a full-resolution backbuffer on Retina displays. */
SDL_Window *sim_sdl_create_window(const char *title, int x, int y, int w, int h, Uint32 flags);
SDL_Window *sim_sdl_create_window(const char *title, int x, int y, int w, int h, Uint32 flags)
{
    return SDL_CreateWindow(title, x, y, w, h, flags | SDL_WINDOW_ALLOW_HIGHDPI);
}

/* One LVGL pixel to one screen pixel (zoom 0.5 on a 2x Retina display), so the
 * window shows the panel's own pixels instead of a copy the OS stretched. */
static void apply_pixel_zoom(lv_display_t *display)
{
    SDL_Window *window = lv_sdl_window_get_window(display);
    int ww, wh, pw, ph;
    SDL_GetWindowSize(window, &ww, &wh);
    SDL_GetWindowSizeInPixels(window, &pw, &ph);
    if (ww > 0 && pw > ww) {
        lv_sdl_window_set_zoom(display, (float)ww / (float)pw);
    }
}

static lv_display_t *sim_display_start(lv_indev_t **touch)
{
    const muse_board_t *board = sim_board_get();
    s_display = lv_sdl_window_create(board->width, board->height);
    if (!s_display) {
        return NULL;
    }
    /* The SDL driver installs SDL_GetTicks. Use the simulator clock instead so
     * scripted runs can advance time without sleeping and render repeatably. */
    lv_tick_set_cb(sim_time_tick_ms);
    char title[64];
    snprintf(title, sizeof(title), "Muse Gadget Simulator (%s)", s_key);
    lv_sdl_window_set_title(s_display, title);
    lv_sdl_window_set_resizeable(s_display, false);
    apply_pixel_zoom(s_display);
    if (touch) {
        *touch = create_pointer(s_display);
    }
    return s_display;
}

static bool sim_display_lock(int timeout_ms)
{
    (void)timeout_ms;
    return true;
}

static void sim_display_unlock(void)
{
}

static void sim_set_brightness(int pct)
{
    (void)pct;
}

static void sim_panel_sleep(bool sleep)
{
    (void)sleep;
}

static esp_err_t sim_power_off(void)
{
    return ESP_FAIL;
}

/* Never called: the 4B's microphones, so that its face shows the microphone
 * hint and the orb on its Home page talks, both only on a board with one. */
static esp_err_t sim_mic_init(void)
{
    return ESP_OK;
}

/* The profiles --board picks from; the first is the default. */
static const struct {
    const char *key;
    muse_board_t board;
} s_sim_boards[] = {
    {
        "watcher",
        {
            .name = "SenseCAP Watcher Simulator",
            .width = WATCHER_RESOLUTION,
            .height = WATCHER_RESOLUTION,
            .round = true,
            .touch = true,
            .diagonal_in = 1.45f,
            .talk_button = "wheel",
            .aux_button = "scroll",
            .talk_hint = { LV_ALIGN_CENTER, 100, -143 },
            .frame_ms = 40,
            .init = sim_init,
            .display_start = sim_display_start,
            .display_lock = sim_display_lock,
            .display_unlock = sim_display_unlock,
            .set_brightness = sim_set_brightness,
            .panel_sleep = sim_panel_sleep,
            .power_off = sim_power_off,
        },
    },
    {
        /* Waveshare ESP32-P4-WIFI6-Touch-LCD-4B: a square 720x720 touch
         * panel with BOOT as the talk button below it, microphones, a 512 px
         * Muse and no power off, as in boards/board_waveshare_p4_4b.c (its
         * speaker isn't here: replies are read). */
        "p4-4b",
        {
            .name = "Waveshare ESP32-P4-WIFI6-Touch-LCD-4B Simulator",
            .width = P4_PANEL_RESOLUTION,
            .height = P4_PANEL_RESOLUTION,
            .avatar_px = 512,
            .round = false,
            .touch = true,
            .diagonal_in = 4.0f,
            .talk_button = "boot",
            .talk_hint = { LV_ALIGN_BOTTOM_MID, 0, -24 },
            .frame_ms = 40,
            .init = sim_init,
            .display_start = sim_display_start,
            .display_lock = sim_display_lock,
            .display_unlock = sim_display_unlock,
            .set_brightness = sim_set_brightness,
            .panel_sleep = sim_panel_sleep,
            .mic_init = sim_mic_init,
        },
    },
};

bool sim_board_select(const char *key)
{
    for (size_t i = 0; i < sizeof(s_sim_boards) / sizeof(s_sim_boards[0]); i++) {
        if (!strcmp(key, s_sim_boards[i].key)) {
            s_key = s_sim_boards[i].key;
            return true;
        }
    }
    return false;
}

const muse_board_t *sim_board_get(void)
{
    for (size_t i = 0; i < sizeof(s_sim_boards) / sizeof(s_sim_boards[0]); i++) {
        if (s_key && !strcmp(s_key, s_sim_boards[i].key)) {
            return &s_sim_boards[i].board;
        }
    }
    s_key = s_sim_boards[0].key;
    return &s_sim_boards[0].board;
}

lv_display_t *sim_board_display(void)
{
    return s_display;
}
