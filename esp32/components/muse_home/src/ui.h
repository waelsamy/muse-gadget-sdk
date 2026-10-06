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
 * Composition: page containers, screen constructors and the cross-screen entry points.
 * Screens include only this header, plus pace_api.h where NAV5_SPEC 12.3 allows it: scr_home.c (bake timing, sheet
 * copy cost), scr_settings.c (pace_depth_name / pace_board_name for the Device row) and scr_lab.c (pace_now_ns
 * for its boot-report row).
 */
#pragma once

#include "lvgl.h"
#include "model.h"
#include "theme.h"
#include "motion.h"
#include "cache.h"
#include "nav.h"

typedef enum {
    LAB_GLASS,     /* variant 0: cached glass crop, 1: live blur_backdrop (not for product) */
    LAB_SHADOW,    /* 0: box_shadow card moves, 1: drop_shadow card moves (not for product); only that card casts */
    LAB_BANDING,   /* 0: pre-dithered image strip redrawn, 1: live undithered gradient strip redrawn */
    LAB_ROTATE,    /* 0: knob image rotates, 1: Lottie plays */
    LAB_KERNING,   /* 0: kerning-on label redrawn, 1: kerning-off label redrawn */
    LAB_PROBE_COUNT,
} lab_probe_t;

/* After theme_init(), cache_init() and model_init(): nav_init(root, indev); the pages are built by ui_bake_step(). */
void ui_create(lv_obj_t * root, lv_indev_t * indev);
/* Boot bakes in steps until about budget_us have passed (at least one step per call; UINT32_MAX: all at once):
 * the kerning pairs in chunks, then one page per step (scr_*_create(nav_container(...)) in page order; the page
 * rasterises its icons and bakes its caches, Home ~0.5 s P4 est), then one glass crop per step, then
 * cache_icons_freeze(). Returns true when everything is baked; nav_start() only after that. */
bool ui_bake_step(uint32_t budget_us);
void ui_open_dimmer(entity_t * e);    /* ignored while nav_busy(); scr_dimmer_set_entity(e); nav_goto(NAV_DIMMER, true) */
void ui_open_settings(void);          /* nav_goto(NAV_SETTINGS, true) */

void scr_home_create(lv_obj_t * screen);
void scr_home_scroll_to(int32_t y, bool anim);   /* --shots / --bench */
void scr_dimmer_create(lv_obj_t * screen);
void scr_dimmer_set_entity(entity_t * e);        /* updates the parked view synchronously; reports changes (nav_mark_dirty) */
entity_t * scr_dimmer_entity(void);              /* current selection (default &model_entities[0]) */
void scr_thermo_create(lv_obj_t * screen);
void scr_settings_create(lv_obj_t * screen);
void scr_lab_create(lv_obj_t * screen);
void scr_lab_focus(lab_probe_t probe);           /* the only probe that animates (default LAB_GLASS) */
void scr_lab_set_variant(lab_probe_t probe, int32_t variant);   /* 0 or 1; also updates the chips */
int32_t scr_lab_variant(lab_probe_t probe);
void scr_lab_set_motion(bool on);                /* default on; off = no Lab animation at all (deterministic pixels) */
