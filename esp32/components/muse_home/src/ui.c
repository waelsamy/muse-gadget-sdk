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

typedef enum { BAKE_KERNING, BAKE_PAGES, BAKE_GLASS, BAKE_DONE } bake_t;

static void (*const page_create[NAV_COUNT])(lv_obj_t * screen) = {
    scr_home_create, scr_dimmer_create, scr_thermo_create, scr_settings_create,
#if UI_LAB
    scr_lab_create,
#endif
};

static bake_t bake;
static int bake_page;

void ui_create(lv_obj_t * root, lv_indev_t * indev)
{
    nav_init(root, indev);
}

static bool bake_one(void)
{
    switch(bake) {
        case BAKE_KERNING:
            if(theme_bake_step()) bake = BAKE_PAGES;
            break;
        case BAKE_PAGES:
            page_create[bake_page](nav_container((nav_id_t)bake_page));
            if(++bake_page == NAV_COUNT) bake = BAKE_GLASS;
            break;
        case BAKE_GLASS:
            if(!cache_glass_bake_step()) break;
            cache_icons_freeze();
            bake = BAKE_DONE;
            break;
        case BAKE_DONE:
            break;
    }
    return bake == BAKE_DONE;
}

bool ui_bake_step(uint32_t budget_us)
{
    uint64_t t0 = pace_now_ns();
    while(!bake_one()) {
        if((pace_now_ns() - t0) / 1000 >= budget_us) return false;
    }
    return true;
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
