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

#include "ui.h"
#include "pace_api.h"

typedef enum { BAKE_KERNING, BAKE_PRESENCE, BAKE_PAGES, BAKE_ASSIST, BAKE_PICKER, BAKE_GLASS, BAKE_PRESENCE_BIG, BAKE_DONE } bake_t;

static void (*const page_create[NAV_COUNT])(lv_obj_t * screen) = {
    scr_home_create, scr_dimmer_create, scr_thermo_create, scr_settings_create,
#if UI_LAB
    scr_lab_create,
#endif
};

#define IDLE_BAKE_MS     20      /* the idle bake timer's period */
#define IDLE_BAKE_BUDGET 16.0f   /* P4 est ms of bake steps per idle tick: no step starts that would end past it */

static bake_t bake;
static int bake_page;
static lv_timer_t * idle_bake;

void ui_create(lv_obj_t * root, lv_indev_t * indev)
{
    nav_init(root, indev);
    assist_set_overlay(nav_overlay());   /* cover checks hold there (on lv_layer_top() the page is drawn under) */
}

static bool bake_one(void)
{
    switch(bake) {
        case BAKE_KERNING:
            if(theme_bake_step()) bake = BAKE_PRESENCE;
            break;
        case BAKE_PRESENCE:   /* the sizes pages may show (Lab, Home header, voice sheet) */
            if(presence_bake_step(176)) bake = BAKE_PAGES;
            break;
        case BAKE_PAGES:
            page_create[bake_page](nav_container((nav_id_t)bake_page));
            if(++bake_page == NAV_COUNT) bake = BAKE_ASSIST;
            break;
        case BAKE_ASSIST:   /* the Home header slot and its presence, the voice sheet, the chip icons */
            if(assist_create()) bake = BAKE_PICKER;
            break;
        case BAKE_PICKER:   /* the room picker, hidden on the overlay: its card's glass crop bakes with the others */
            if(room_picker_create()) bake = BAKE_GLASS;
            break;
        case BAKE_GLASS:
            if(!cache_glass_bake_step()) break;
            cache_icons_freeze();
            bake = BAKE_PRESENCE_BIG;
            break;
        case BAKE_PRESENCE_BIG:   /* after the boot (idle_bake_cb): 256 and 320 px, answer layout, assistant screen */
            if(presence_bake_step(INT32_MAX)) bake = BAKE_DONE;
            break;
        case BAKE_DONE:
            break;
    }
    return bake == BAKE_DONE;
}

/* The presence's 256 and 320 px sizes bake after the boot, up to IDLE_BAKE_BUDGET per tick (a step that would end past
 * it waits for the next tick, the first always runs) while no page transition runs; an orb asking for them meanwhile
 * shows the nearest baked set. The timer goes when they are done. */
static void idle_bake_cb(lv_timer_t * t)
{
    if(nav_busy()) return;
    uint64_t t0 = pace_now_ns(), at = t0;
    float done = 0.0f, last = 0.0f;   /* P4 est ms so far, and of the last step */
    do {
        if(bake_one()) {
            lv_timer_delete(t);
            idle_bake = NULL;
            return;
        }
        uint64_t now = pace_now_ns();
        last = pace_cpu_est((float)(now - at) / 1e6f);
        done = pace_cpu_est((float)(now - t0) / 1e6f);
        at = now;
    } while(done + last < IDLE_BAKE_BUDGET);
}

bool ui_bake_step(uint32_t budget_us)
{
    uint64_t t0 = pace_now_ns();
    while(bake < BAKE_PRESENCE_BIG && !bake_one()) {
        if((pace_now_ns() - t0) / 1000 >= budget_us) return false;
    }
    if(bake != BAKE_DONE && !idle_bake) idle_bake = lv_timer_create(idle_bake_cb, IDLE_BAKE_MS, NULL);
    return true;
}

bool ui_bake_idle_done(void)
{
    return bake == BAKE_DONE;
}

void ui_open_dimmer(entity_t * e)
{
    if(nav_busy()) return;
    scr_dimmer_set_entity(e);
    nav_goto(NAV_DIMMER, true);
}

void ui_open_settings(void)
{
    nav_goto(NAV_SETTINGS, true);
}

void ui_open_room_picker(bool set_default)
{
    room_picker_open(set_default);
}
