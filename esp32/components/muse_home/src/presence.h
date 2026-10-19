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
 * The assistant's on-screen presence behind one small interface, so its look can be replaced without touching the
 * hosts. An implementation is an ops table (presence_ops_t); presence.c registers the ones compiled in (a static
 * table: the orb, orb.c, and a cheap dot, presence_dot.c) and presence_register() may add one more at run time.
 * presence_select() picks the one presence_default() returns and whose sprites ui_bake_step() bakes (the others are
 * not baked unless a caller runs their bake_step). Hosts hold a presence_t (ops and instance) and call the presence_*
 * wrappers; nothing outside an implementation includes its own header (make lint: orb.h only from orb.c, presence.c,
 * scr_lab.c and main.c).
 *
 * Contract every implementation keeps (main.c --selftest checks it on each one registered): create gives an object of
 * the size asked for snapped to sizes(); every state settles (info.settling false) within ~1 s of set_state; tick()
 * draws only what changed, returns whether the shown frame changed, and returns false when called again with no time
 * passed once settled (and on every call once OFF has settled); accent() is a distinct RGB per state; a bake ends,
 * each step well under 20 ms P4 est; destroy frees everything create allocated (sprites are shared and stay baked).
 */
#pragma once

#include "lvgl.h"

/* Implementations compiled in (each default 1): -DUI_PRESENCE_ORB=0 leaves out the orb, its bakes and its Lab tile
 * (-DUI_ORB=0 is the same), -DUI_PRESENCE_DOT=0 the dot. A device copy without orb.h (not yet in its sync list) builds
 * without the orb with a warning unless the build chose that, so a firmware build cannot drop the orb silently. */
#ifndef UI_PRESENCE_ORB
#if defined(UI_ORB)
#define UI_PRESENCE_ORB UI_ORB
#elif defined(__has_include)
#if __has_include("orb.h")
#define UI_PRESENCE_ORB 1
#endif
#endif
#endif
#ifndef UI_PRESENCE_ORB
#warning "orb.h not found: building without the orb (add orb.[ch] to the sync list, or pass -DUI_PRESENCE_ORB=0)"
#define UI_PRESENCE_ORB 0
#endif
#ifndef UI_ORB
#define UI_ORB UI_PRESENCE_ORB
#endif
#ifndef UI_PRESENCE_DOT
#define UI_PRESENCE_DOT 1
#endif

#define PRESENCE_SIZES_MAX 8   /* diameters an implementation may list (sizes()) */
#define PRESENCE_MAX       4   /* implementations registered at most (the static ones included) */

typedef enum {
    PRESENCE_IDLE,
    PRESENCE_LISTENING,   /* follows the level (microphone) */
    PRESENCE_THINKING,
    PRESENCE_SPEAKING,    /* follows the level (speech) */
    PRESENCE_ERROR,       /* returns to the previous state on its own (the orb and the dot after 1.6 s) */
    PRESENCE_OFF,         /* still: once settled, tick() reports no motion */
    PRESENCE_STATE_COUNT,
} presence_state_t;

typedef struct {
    presence_state_t state;   /* of the frame shown (the target until the first frame is drawn) */
    int32_t px;               /* target diameter, one of sizes(): the object's size */
    bool settling;            /* a change is on its way: a setter not drawn yet, a spring or crossfade running, a frame
                                 half rendered */
    bool animated;            /* the state moves on its own (all but OFF): tick() keeps drawing at its own rate */
} presence_info_t;

/* Instances are void * to the hosts. Every field is required. */
typedef struct {
    const char * name;
    /* Diameters it can show on this board (display px, ascending; at most PRESENCE_SIZES_MAX); create and set_px snap
     * to the nearest. */
    uint32_t (*sizes)(int32_t * out);
    int32_t move_max_px;   /* largest diameter that may be moved (e.g. by a sliding sheet) within the tick budget,
                              token px (S() scales it): hosts shrink to it first (the orb: 256; a moving 320 px orb
                              costs ~26 ms ticks) */
    /* A px x px object in parent (centre it by info.px), state IDLE, not clickable; NULL if out of memory. The
     * instance is freed with its object, so deleting the parent frees it too (drop the handle then). */
    void * (*create)(lv_obj_t * parent, int32_t px);
    void (*destroy)(void * p);                                   /* deletes the object */
    lv_obj_t * (*obj)(void * p);
    void (*set_px)(void * p, int32_t px, bool anim);             /* resizes the object (top-left stays: re-align it) */
    void (*set_state)(void * p, presence_state_t state, bool anim);
    void (*set_level)(void * p, float level);                    /* 0..1, smoothed by the implementation */
    void (*poke)(void * p);                                      /* a short acknowledgement (ignored while one runs) */
    /* Advances the motion by ms (time since the previous call) and invalidates what moved; the setters are drawn
     * here. The host picks the call rate; the implementation redraws at most at its own. Returns whether the shown
     * frame changed. Keep ticking while info.settling or info.animated (presence_busy). */
    bool (*tick)(void * p, uint32_t ms);
    void (*info)(void * p, presence_info_t * info);
    /* What lies behind it changed while it was not ticked (e.g. its tile's focus style): any snapshot of the backdrop
     * it keeps is stale (the orb's base). */
    void (*backdrop_changed)(void * p);
    uint32_t (*accent)(presence_state_t state);                  /* state accent RGB for labels and rings */
    /* One bounded bake step of the sizes up to max_px (token px; INT32_MAX: all); true when they are all baked or
     * given up (out of memory never fails the boot). ui_bake_step() calls it with 176 before the pages and with
     * INT32_MAX in idle time after the boot. */
    bool (*bake_step)(int32_t max_px);
    size_t (*mem_bytes)(void);                                   /* sprites and instances (part of cache_mem_bytes) */
    uint32_t (*misses)(void);    /* draws that found their size unbaked (nothing is rastered at runtime: a gate) */
} presence_ops_t;

/* A host's handle: the implementation and its instance (NULL: not created, out of memory, or destroyed; the
 * wrappers then do nothing). */
typedef struct {
    const presence_ops_t * ops;
    void * inst;
} presence_t;

/* The implementations registered, in registration order (count in *n). */
const presence_ops_t * const * presence_ops_list(uint32_t * n);
const presence_ops_t * presence_find(const char * name);   /* NULL if none has that name */
/* Adds an implementation (every field set, a new name); false when the table is full or ops is invalid. */
bool presence_register(const presence_ops_t * ops);
/* Picks the implementation presence_default() returns (default: the first registered, the orb when compiled in).
 * Before ui_bake_step() only: false after the bakes started, or for an unknown name. */
bool presence_select(const char * name);
const presence_ops_t * presence_default(void);   /* NULL when none is compiled in */
/* ui_bake_step(): one bake step of the selected implementation (true when done, or when there is none). */
bool presence_bake_step(int32_t max_px);

/* ops NULL: presence_default(). */
presence_t presence_create(const presence_ops_t * ops, lv_obj_t * parent, int32_t px);
void presence_destroy(presence_t * p);
lv_obj_t * presence_obj(const presence_t * p);
void presence_set_px(presence_t * p, int32_t px, bool anim);
void presence_set_state(presence_t * p, presence_state_t state, bool anim);
void presence_set_level(presence_t * p, float level);
void presence_poke(presence_t * p);
bool presence_tick(presence_t * p, uint32_t ms);
void presence_info(const presence_t * p, presence_info_t * info);   /* zeroed when not created */
bool presence_busy(const presence_t * p);                           /* info.settling || info.animated */
void presence_backdrop_changed(presence_t * p);
uint32_t presence_accent(const presence_t * p, presence_state_t state);
int32_t presence_move_max_px(const presence_t * p);                 /* token px; INT32_MAX without ops */
