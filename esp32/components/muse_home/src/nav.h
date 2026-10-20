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
 * Navigation: five pages swiped horizontally, with snapshot transitions and springs (R7).
 * Live pages never move. A transition shows two full-screen snapshots on one `xfer` object (one opaque
 * blit per frame). Snapshots are kept and patched where their page changed (nav_mark_dirty); idle time
 * pre-renders the neighbours of the current page in small chunks.
 */
#pragma once

#include "lvgl.h"

/* -DUI_LAB=0 leaves out the Effects lab (a device build without the research page): four pages. */
#ifndef UI_LAB
#define UI_LAB 1
#endif

typedef enum {
    NAV_HOME,      /* page 0 */
    NAV_DIMMER,    /* page 1 */
    NAV_CLIMATE,   /* page 2 */
    NAV_SETTINGS,  /* page 3 */
#if UI_LAB
    NAV_LAB,       /* page 4 */
#endif
    NAV_COUNT,
} nav_id_t;

typedef void (*nav_live_cb_t)(nav_id_t id, bool live);
/* dir -1: a swipe right past the first page, +1: a swipe left past the last one. Return true to take it (no rubber
 * band; the touch is released from LVGL), false for the rubber band. Called from the indev read: defer heavy work
 * (e.g. a screen change) with lv_async_call(). */
typedef bool (*nav_edge_cb_t)(int dir);
/* A page change is starting: anything drawn over the pages (an overlay) must go now, before the screen is copied. */
typedef void (*nav_leave_cb_t)(void);

/* Takes over `root` (a screen: styles removed, not scrollable) and creates xfer, the page dots under it, the overlay
 * over them and the five page containers (parked). indev may be NULL (headless without touch); otherwise its read_cb is
 * wrapped for gesture tracking. */
void nav_init(lv_obj_t * root, lv_indev_t * indev);

/* A transparent, unclickable display-sized layer over the pages and the dots, in root: content over the pages (the
 * assistant's sheet). Unlike lv_layer_top(), where LVGL draws the page under every redraw, an opaque object here passes
 * the cover check, so a redraw inside it skips the page. It is not part of a page: a slide copies it with the screen
 * (nav_add_leave_cb), and presses on it go through nav (claim what must not swipe). */
lv_obj_t * nav_overlay(void);

/* The container a page builds into: display-sized at (0,0), wallpaper image at child 0 (cache_wallpaper_add),
 * bg transparent, not scrollable, pad 0, no layout. Screens may set layout, pad and children. They must not
 * change size, position, bg or scrollability, must not park/unpark it and must not delete child 0. */
lv_obj_t * nav_container(nav_id_t id);

void nav_start(nav_id_t id);                /* first page, no animation */
/* Any page. anim: snapshot slide with SPRING_PAGE (adjacent or not, direction = sign(id - current));
 * !anim: switch with one full repaint. Ignored if id is the current page or while nav_busy(). */
void nav_goto(nav_id_t id, bool anim);
nav_id_t nav_current(void);                 /* the page shown; during a transition still the from-page */
bool nav_busy(void);                        /* transition running, swap pending, or swipe gesture tracking */

/* A finger rests on something that will likely open page `id`: make its snapshot ready now (patch a warm
 * one, else pre-render it in chunks every WARM_PERIOD ms) until nav_prewarm_release(); idle time finishes
 * it, nav_goto(id) finishes what is left. Ignored for the current page and while nav_busy(). */
void nav_prewarm(nav_id_t id);
void nav_prewarm_release(void);

/* obj and its descendants own all their drags: no page swipe starts on them (sliders, switches, knob box). */
void nav_claim_drag(lv_obj_t * obj);
/* obj and its descendants own vertical drags only. A drag nav classifies as horizontal still swipes the page;
 * obj then gets LV_EVENT_INDEV_RESET (no RELEASED / CLICKED). Use nav_drag_pending() to defer acting. */
void nav_claim_drag_ver(lv_obj_t * obj);
/* True while the current touch may still become a page swipe (pressed, not yet classified). */
bool nav_drag_pending(void);

/* on: idle and press pre-renders of page id run in one piece instead of row chunks (a live blur_backdrop
 * only samples the strip being drawn, so chunks would leave seams). Lab only. */
void nav_set_whole(nav_id_t id, bool on);

/* Called with live=true right after the container becomes interactive, live=false right before it is
 * parked or replaced by a snapshot. Use it to pause/resume work (Lottie, Lab animations). */
void nav_set_live_cb(nav_id_t id, nav_live_cb_t cb);

/* Call when obj (inside page id) changed while that page may be shown by a cached image: before and after
 * a change that can move or resize obj. Cached snapshots of the page are patched there, and when the page
 * is swapped back in after a transition only that area is repainted. No-op while page id is live. */
void nav_mark_dirty(nav_id_t id, lv_obj_t * obj);

/* Inactive (root not shown, e.g. another screen is loaded): input passes through untouched, nav's timers pause,
 * the live page gets live=false, a running transition finishes at once, nav_goto() switches without animation and
 * nav_prewarm() is ignored. Active again: live=true and a touch already down is ignored until it lifts.
 * Default active. */
void nav_set_active(bool on);
void nav_set_edge_cb(nav_edge_cb_t cb);     /* NULL (default): rubber band at both ends */
/* Called first by every page change (nav_goto, a swipe or rubber band starting, nav_preview): a slide starts from a
 * copy of the screen as shown, so content over the pages would be carried with the outgoing page. Up to four (the
 * assistant's sheet, the room picker), in the order added; adding one twice keeps one. */
void nav_add_leave_cb(nav_leave_cb_t cb);

/* Headless only: build the transition current -> to (any page) and freeze it at permille (0..1000). */
void nav_preview(nav_id_t to, int32_t permille);
void nav_preview_end(bool commit);          /* commit = finish at `to`; else restore the from-page */
