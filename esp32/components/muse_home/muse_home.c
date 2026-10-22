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

#include "muse_home.h"
#include "muse_home_priv.h"

#include "esp_log.h"

#include "pace_device.h"
#include "ui.h"

static const char *TAG = "muse_home";

/* One bake chunk per timer run, then a frame for the face. */
#define BAKE_PERIOD_MS 5
#define BAKE_BUDGET_US 25000

typedef enum { SETUP_THEME, SETUP_CACHE, SETUP_PAGES, BAKING } stage_t;

static lv_obj_t *s_screen;
static lv_indev_t *s_indev;
static const char *s_board;
static void (*s_ready_cb)(void);
static stage_t s_stage;
static bool s_ready;
static uint64_t s_start_ns;
static muse_home_edge_cb_t s_edge_cb;
static void (*s_brightness_cb)(int pct);
static int s_shown_brightness = -1;     /* the last brightness Muse and the page agreed on */
#if CONFIG_MUSE_HOME_ASSIST
static bool s_pages_active;             /* muse_home_set_active() */
static bool s_assist_active;            /* muse_home_assist_set_active() */
static int s_assist_mode = -1;

static void assist_sync(void)
{
    if (s_ready) {
        assist_set_active(s_pages_active && s_assist_active);
    }
}
#endif

static bool on_edge(int dir)
{
    if (!s_edge_cb) {
        return false;
    }
    s_edge_cb(dir);
    return true;
}

static void on_brightness(lv_observer_t *observer, lv_subject_t *subject)
{
    (void)observer;
    int pct = lv_subject_get_int(subject);
    if (pct != s_shown_brightness) {
        s_shown_brightness = pct;
        if (s_brightness_cb) {
            s_brightness_cb(pct);
        }
    }
}

static void bake(lv_timer_t *timer)
{
    lv_display_t *disp = lv_obj_get_display(s_screen);
    switch (s_stage) {
    case SETUP_THEME:
        s_start_ns = pace_now_ns();
        pace_device_init(disp, s_board);
        theme_init(lv_display_get_horizontal_resolution(disp), lv_display_get_vertical_resolution(disp));
        s_stage = SETUP_CACHE;
        return;
    case SETUP_CACHE:
        cache_init();
        s_stage = SETUP_PAGES;
        return;
    case SETUP_PAGES:
        model_init();
        ui_create(s_screen, s_indev);
        nav_set_active(false);   /* the face has the screen and the touch for now */
        s_stage = BAKING;
        return;
    case BAKING:
        if (!ui_bake_step(BAKE_BUDGET_US)) {
            return;
        }
        break;
    }
    lv_timer_delete(timer);
    nav_start(NAV_HOME);
    nav_set_edge_cb(on_edge);
    s_shown_brightness = lv_subject_get_int(model_brightness);
    lv_subject_add_observer(model_brightness, on_brightness, NULL);
    s_ready = true;
#if CONFIG_MUSE_HOME_ASSIST
    assist_sync();
#endif
    cache_print_report();
    ESP_LOGI(TAG, "pages ready in %u ms, %u KB of caches", (unsigned)((pace_now_ns() - s_start_ns) / 1000000),
             (unsigned)(cache_mem_bytes() / 1024));
    if (s_ready_cb) {
        s_ready_cb();
    }
}

void muse_home_start(lv_obj_t *screen, lv_indev_t *indev, const char *board, void (*ready)(void))
{
    s_screen = screen;
    s_indev = indev;
    s_board = board;
    s_ready_cb = ready;
    muse_home_store_init();
#if CONFIG_MUSE_HOME_HA
    ha_port_start();   /* before the pages: the store's init reads its settings */
#endif
    lv_timer_create(bake, BAKE_PERIOD_MS, NULL);
}

bool muse_home_ready(void)
{
    return s_ready;
}

void muse_home_set_active(bool active)
{
#if CONFIG_MUSE_HOME_ASSIST
    s_pages_active = active;
    assist_sync();   /* first: the sheet goes while its page is still live */
#endif
    if (s_ready) {
        nav_set_active(active);
    }
}

void muse_home_set_edge_cb(muse_home_edge_cb_t cb)
{
    s_edge_cb = cb;
}

void muse_home_show(muse_home_page_t page, bool anim)
{
    if (s_ready && (int)page < NAV_COUNT) {
#if CONFIG_MUSE_HOME_ASSIST
        assist_hide(false);
#endif
        nav_goto((nav_id_t)page, anim);
    }
}

muse_home_page_t muse_home_page(void)
{
    return (muse_home_page_t)nav_current();
}

void muse_home_set_status(int brightness, muse_home_wifi_t wifi, const char *ssid, int rssi)
{
    if (!s_ready) {
        return;
    }
    if (brightness >= 0 && brightness != lv_subject_get_int(model_brightness)) {
        s_shown_brightness = brightness;
        lv_subject_set_int(model_brightness, brightness);
    }
    model_set_wifi(wifi == MUSE_HOME_WIFI_UP ? MODEL_WIFI_UP : wifi == MUSE_HOME_WIFI_JOINING ? MODEL_WIFI_JOINING :
                   MODEL_WIFI_DOWN, ssid, rssi);
}

void muse_home_set_clock(int minutes)
{
    if (s_ready && minutes != lv_subject_get_int(model_clock_min)) {
        lv_subject_set_int(model_clock_min, minutes);
    }
}

void muse_home_set_brightness_cb(void (*cb)(int pct))
{
    s_brightness_cb = cb;
}

#if CONFIG_MUSE_HOME_ASSIST
void muse_home_assist_init(void (*talk)(bool down), const char *name, int return_s)
{
    assist_set_talk_cb(talk);
    assist_set_name(name);
    assist_set_hold_ms(return_s > 0 ? (uint32_t)return_s * 1000 : 0);
    ESP_LOGI(TAG, "assistant on the home pages: %s", name);
}

void muse_home_assist_set_name(const char *name)
{
    assist_set_name(name);
}

void muse_home_assist_set_active(bool active)
{
    s_assist_active = active;
    assist_sync();
}

void muse_home_assist_set_mode(muse_home_assist_mode_t mode)
{
    static const presence_state_t STATES[] = {
        [MUSE_HOME_ASSIST_IDLE] = PRESENCE_IDLE,
        [MUSE_HOME_ASSIST_LISTENING] = PRESENCE_LISTENING,
        [MUSE_HOME_ASSIST_THINKING] = PRESENCE_THINKING,
        [MUSE_HOME_ASSIST_SPEAKING] = PRESENCE_SPEAKING,
        [MUSE_HOME_ASSIST_ERROR] = PRESENCE_ERROR,
        [MUSE_HOME_ASSIST_OFF] = PRESENCE_OFF,
    };
    /* Only a change: a repeated idle would restart the sheet's wait. */
    if ((int)mode == s_assist_mode || (unsigned)mode >= sizeof(STATES) / sizeof(STATES[0])) {
        return;
    }
    s_assist_mode = (int)mode;
    assist_set_mode(STATES[mode]);
}

void muse_home_assist_set_level(float level)
{
    assist_set_level(level);
}

void muse_home_assist_set_caption(const char *text)
{
    assist_set_caption(text);
}

void muse_home_assist_page(int *cols, int *lines)
{
    int32_t c = 0, l = 0;
    if (s_ready) {
        assist_page(&c, &l);
    }
    *cols = (int)c;
    *lines = (int)l;
}

void muse_home_assist_hide(bool anim)
{
    assist_hide(anim);
}

bool muse_home_assist_shown(void)
{
    return assist_sheet_shown();
}
#endif
