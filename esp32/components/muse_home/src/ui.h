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
/* The assistant presence. It sets UI_ORB: the orb compiled in (0 with a warning in a device copy without orb.h). */
#include "presence.h"
#include "assist.h"

typedef enum {
    LAB_GLASS,     /* variant 0: cached glass crop, 1: live blur_backdrop (not for product) */
    LAB_SHADOW,    /* 0: box_shadow card moves, 1: drop_shadow card moves (not for product); only that card casts */
    LAB_BANDING,   /* 0: pre-dithered image strip redrawn, 1: live undithered gradient strip redrawn */
    LAB_ROTATE,    /* 0: knob image rotates, 1: Lottie plays */
    LAB_KERNING,   /* 0: kerning-on label redrawn, 1: kerning-off label redrawn */
#if UI_ORB
    LAB_ORB,       /* 0: sprite orb (orb.c) ticking, 1: its dabs drawn sharp under a live blur (not for product) */
#endif
    LAB_PROBE_COUNT,
} lab_probe_t;

/* After theme_init(), cache_init() and model_init(): nav_init(root, indev) and nav_overlay() as assist's overlay; the
 * pages are built by ui_bake_step(). */
void ui_create(lv_obj_t * root, lv_indev_t * indev);
/* Boot bakes in steps until about budget_us have passed (at least one step per call; UINT32_MAX: all at once):
 * the kerning pairs in chunks, then the selected presence's sizes up to 176 px (presence_bake_step(176); the orb: one
 * sprite or a band of rows per step), then one page per step (scr_*_create(nav_container(...)) in page order; the
 * page rasterises its icons and bakes its caches, Home ~0.5 s P4 est), then assist_create() (the Home header slot and
 * its presence, the voice sheet, the chip icons, one per step; before the glass crops, so the sheet's glass is baked
 * with the rest), then one glass crop per step, then cache_icons_freeze(). Returns true when the boot is baked;
 * nav_start() only after that. The presence's larger sizes (the orb's 256 and 320 px sets and its comp buffer) then
 * bake in idle time (an LVGL timer, up to ~16 ms P4 est per 20 ms tick while no page transition runs; an orb asking
 * for them meanwhile shows the nearest baked set); ui_bake_idle_done() reports when they are. */
bool ui_bake_step(uint32_t budget_us);
bool ui_bake_idle_done(void);
void ui_open_dimmer(entity_t * e);    /* ignored while nav_busy(); scr_dimmer_set_entity(e); nav_goto(NAV_DIMMER, true) */
void ui_open_settings(void);          /* nav_goto(NAV_SETTINGS, true) */
/* The room picker (room_picker.c): from the Home header (set_default false: the view only) or the Settings Room row
 * (true: the panel's room). Ignored with fewer than two areas or while nav_busy(). */
void ui_open_room_picker(bool set_default);

void scr_home_create(lv_obj_t * screen);
void scr_home_scroll_to(int32_t y, bool anim);   /* --shots / --bench */
lv_obj_t * scr_home_header(void);                /* the glass header (assist.c puts its slot in it); NULL before create */
lv_area_t scr_home_assist_box(void);             /* the header presence's box in header coordinates (centred on the screen) */
/* Home cannot take a redraw of its own now: not live (parked, under a slide, nav inactive), the list scrolling, a card
 * lifted, or the header about to dim or undim (DIM_REST_MS after a scroll). */
bool scr_home_busy(void);
int scr_home_cards(entity_t ** out, int max);    /* the cards shown (the room's, entity order); returns how many */
bool scr_home_card_area(const entity_t * e, lv_area_t * out);   /* a shown card's slot in display coordinates */
bool scr_home_card_text(const entity_t * e, const char ** name, const char ** state);   /* a shown card's labels */
lv_area_t scr_home_room_area(void);              /* the header's room name (it opens the picker) */
bool scr_home_composing(void);                   /* a rebuild is queued or its strips are still composing */
bool scr_home_ready(void);                       /* the shown room's cards are on screen (false while a rebuild composes) */
void scr_dimmer_create(lv_obj_t * screen);
void scr_dimmer_set_entity(entity_t * e);        /* updates the parked view synchronously; reports changes (nav_mark_dirty) */
entity_t * scr_dimmer_entity(void);              /* current selection (the room's first dimmable; NULL: none) */
void scr_dimmer_ct_preview(int32_t kelvin);      /* --shots / --bench: the colour knob held at kelvin; -1 lets go */
void scr_thermo_create(lv_obj_t * screen);
void scr_settings_create(lv_obj_t * screen);
void scr_lab_create(lv_obj_t * screen);
void scr_lab_focus(lab_probe_t probe);           /* the only probe that animates (default LAB_GLASS) */
void scr_lab_set_variant(lab_probe_t probe, int32_t variant);   /* 0 or 1; also updates the chips */
int32_t scr_lab_variant(lab_probe_t probe);
void scr_lab_set_motion(bool on);                /* default on; off = no Lab animation at all (deterministic pixels) */

/* Room picker. Bake step (ui_bake_step, after assist, before the glass crops: its card's crop is baked with them). */
bool room_picker_create(void);
void room_picker_set_glass(bool glass);          /* before create: false = an opaque card (a board without the PSRAM) */
void room_picker_open(bool set_default);
void room_picker_close(bool anim);
bool room_picker_shown(void);                    /* rising or resting */
bool room_picker_moving(void);                   /* its spring runs or its shade spreads */
bool room_picker_row_area(int area, lv_area_t * out);   /* while shown: area's row in display coordinates */
lv_area_t room_picker_card_area(void);           /* zero while hidden */
void room_picker_scroll_to(int32_t y, bool anim);   /* --bench: the row grid (more than 16 areas) */
