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
 * The assistant orb: a clear glass sphere with a luminous ribbon through it in a figure 8. Every layer is an A8 sprite
 * baked once (orb_bake_step, folded into ui_bake_step) and blitted with a recolour each frame: the translucent body
 * (the backdrop shows through) with a faint inner glow, the glass lip and the highlight (a crescent on the rim), the
 * halo, the ribbon, then the poke glint. The ribbon is baked per size from an analytic distance field (a continuous
 * band, shaded across its width as a tube lit from the top left; the 256 px set's resampled from the 320 px one's) into
 * a glow, deep, mid and tip layer and a white core cut into knot tiles along the figure; a frame sets each knot tile's
 * opacity, so the light (the front-facing half of the twist and one specular sweep) travels along the band while the
 * sprites stay put. One orb (the largest of those ticking) keeps a snapshot of what is behind it plus the body, inner
 * glow, lip and highlight (the base), so a frame blends only the halo and the ribbon over an opaque copy; a size crossfade at 256 px
 * and up, and a body lerp (to or from OFF) there, are composited into the same buffer in slices. Nothing is rotated,
 * scaled or blurred at runtime (R3, R5, R8). Several orbs may exist at once; they share the sprites. The host keeps the
 * square around the sphere clear of other objects drawn above the orb (they would end up in the base snapshot).
 */
#pragma once

/* The orb is the presence implementation "orb" (orb_presence_ops; hosts use presence.h). This header is for orb.c,
 * presence.c, the Lab's orb probe and main.c's orb checks only (make lint). -DUI_ORB=0 (or -DUI_PRESENCE_ORB=0, set
 * in presence.h) leaves the orb (and its Lab probe and sprite bakes) out. */
#include "presence.h"

#define ORB_SIZES 5    /* baked diameters 96, 128, 176, 256, 320 px (token px, S() scaled) */
#define ORB_DABS  64   /* centre-line samples orb_dabs() returns */
/* The sizes baked until orb_bake_mask() says otherwise (its bits): all, unless a build shows fewer, e.g.
 * -DORB_BAKE_MASK=0x5 for 96 and 176 px only (Muse's home pages: the Home header, the voice sheet and the Lab). */
#ifndef ORB_BAKE_MASK
#define ORB_BAKE_MASK ((1u << ORB_SIZES) - 1)
#endif

typedef enum {
    ORB_IDLE,       /* reference palette (cobalt core, magenta tips), the light travels round in 8 s */
    ORB_LISTENING,  /* cyan-blue; the ribbon's glow and light swell with the smoothed level */
    ORB_THINKING,   /* violet-magenta; faster light; a wider figure with a thin ribbon, so both loop holes stay open
                       (>= 0.12 D), the same at every size */
    ORB_SPEAKING,   /* green-teal with mint tips; pulses with the level */
    ORB_ERROR,      /* crimson with a short shake; returns to the previous state 1.6 s after the last error */
    ORB_OFF,        /* dark glass (a denser, darker body): no glow, a faint lip and highlight, the ribbon fades out;
                       orb_tick() then reports no motion */
    ORB_STATE_COUNT,
} orb_state_t;

typedef struct orb_t orb_t;

/* Test and report view of an orb: the frame it shows. */
typedef struct {
    orb_state_t state;    /* of the frame shown (the target state until the orb has drawn a frame) */
    uint32_t rgb[3];      /* palette of the frame shown ([0] loop ends, [1] crossing, [2] between) */
    uint32_t body, glow;  /* body and glow (inner glow, halo) colours of the frame shown */
    int32_t set_px[2];    /* baked diameters drawn: [0] alone, or [0] (smaller) and [1] fading in or out */
    uint8_t weight;       /* opacity of set_px[1] (0 when alone) */
    int32_t px;           /* target diameter (a baked one) */
    uint8_t ribbon_opa;   /* 0: no ribbon is drawn */
    uint32_t chain;       /* centre-line samples orb_dabs() returns for the frame shown (0: no ribbon) */
    uint32_t ribbon_blits;   /* ribbon sprites (layer tiles, knot tiles) drawn by the last direct or base draw */
    float reach;          /* farthest ribbon ink (its glow included) from the sphere centre in the frame shown, x D
                             (the rim is at 0.5) */
    float hole;           /* smallest loop hole of the figures shown, analytic (the figure's table): from the best of
                             nine centres on a loop's axis to the band edge, x D (orb_test_hole() measures the pixels) */
    int32_t box_max;      /* farthest ribbon sprite box edge from the centre, px (stays inside the ext draw area) */
    int32_t ext;          /* ext draw size of the object, px (the halo, and the hop up to 176 px) */
    bool base;            /* the last draw copied the base (backdrop and body) instead of blending them */
    bool sliced;          /* the frame shown was composited in slices (a size crossfade at 256 px and up) */
    int32_t slice;        /* row bands of the base or sliced frame being rendered (0: none in progress) */
} orb_info_t;

/* One sample of the ribbon's centre line: centre relative to the sphere centre, band half width, palette colour. */
typedef struct {
    int16_t x, y, r;
    uint32_t rgb;
} orb_dab_t;

/* Sizes to bake, bit i = the i-th of 96, 128, 176, 256, 320 px (default ORB_BAKE_MASK). Call before the first
 * orb_bake_step(); orbs snap to the nearest baked size (a board without the assistant screen saves the big sets). */
void orb_bake_mask(uint32_t mask);
/* One bake step (a band of rows of a sprite, a row of ring tiles kept, part of the ribbon's distance field, a band of
 * its shaded or resampled rows, a row of its layer tiles or a few knot tiles) of the next set up to max_px (token px;
 * 176, 128, 96, then 320 and 256 px, so 320 px is baked before the 256 px set resampled from it); true when every set
 * up to max_px is baked or given up. ui_bake_step() calls it with 176 before the pages, its idle timer with INT32_MAX
 * after the boot (an orb asking for a set not baked yet shows the nearest baked one); the call that finds no set left
 * frees the bake buffers, and the largest set in the mask then allocates the comp buffer. Out of memory in
 * a set drops that set (logged, its mask bit cleared: orbs snap to the others; the 256 px set then shades its own
 * ribbon), never the boot. */
bool orb_bake_step(int32_t max_px);
/* All orb memory: sprite arenas, the comp buffer, set and frame structures, orbs (part of cache_mem_bytes). */
size_t orb_mem_bytes(void);
size_t orb_comp_bytes(void);      /* the comp buffer (base and sliced frames; part of orb_mem_bytes) */
/* Draws that found their sprite set unbaked (nothing is ever rastered at runtime; fails --selftest / --bench). */
uint32_t orb_misses(void);
/* Frames that ran out of blits (BLIT_MAX): a layer missing (fails --selftest / --bench). */
uint32_t orb_overflows(void);
uint32_t orb_baked_mask(void);    /* bit i: the i-th size is baked (orb_bake_mask less any set dropped) */

/* A px x px object (the sphere; the halo is ext draw) in `parent`, state ORB_IDLE, not clickable. px snaps to the
 * nearest baked size: centre the object by orb_info().px, not by the px asked for. The orb is freed with its object
 * (lv_obj_delete(orb_obj(orb))). NULL if out of memory. */
orb_t * orb_create(lv_obj_t * parent, int32_t px);
lv_obj_t * orb_obj(orb_t * orb);
/* Resizes the object (its top-left stays; the host re-aligns it). anim: the drawn size springs to the target and the
 * two baked sets around it crossfade (the bodies by weight; the ribbon, inner glow, lip, halo and highlight are the
 * smaller set's until half way and the larger one's from there, so two contours or two sizes of ribbon never show at
 * once and the ribbon never blinks out; no runtime scaling); it ends on exactly one
 * baked set; asking again for the size it is springing to keeps the spring. With a set of 256 px or more in the
 * crossfade the comp owner composites each frame in four slices over as many ticks (~7.5 fps for the 650 ms spring), so
 * no tick holds LVGL for a whole two-shell frame; if the comp buffer is not available to this orb, the nearest set is
 * shown alone (it snaps half way). The setters are drawn by the next orb_tick (the host may move the object first);
 * a change that needs a new base (a resize or move without animation, a body change to or from OFF without
 * animation) is drawn over it once it is rendered, BASE_STEPS (2) ticks later, and orb_busy() stays true until then. */
void orb_set_px(orb_t * orb, int32_t px, bool anim);
/* anim: palette and motion lerp in ~400 ms (to or from THINKING the shell settles first, then the figures fade through,
 * one at a time); to or from OFF the body lerps too: from 256 px those frames are composited in two slices (a frame
 * every second tick), below that drawn directly. */
void orb_set_state(orb_t * orb, orb_state_t state, bool anim);
void orb_set_level(orb_t * orb, float level);                    /* 0..1 (microphone / speech), smoothed */
void orb_poke(orb_t * orb);                                      /* "happy": a quick bounce and a sparkle (ignored
                                                                    while one runs) */
/* Advances the motion by ms (time since the previous call) and invalidates only what moved. The host picks the call
 * rate; the orb redraws at most at its size's ribbon rate (10 Hz at 96 px, 15 at 128, 30 at 176, 25 at 256 and 320;
 * while a spring runs 30 Hz, 25 at 256 px and up) and keeps the elapsed time, so faster calls cost nothing extra. A
 * call that builds a frame costs well under 0.1 ms P4 est (selftest 32), the others return at once; the comp owner's
 * calls also render one slice of the base or of a sliced frame (a few ms, part of that tick). An orb that is hidden or
 * not on the active screen only advances its motion (a setter's change is drawn once it is visible again; while
 * orb_dabs() is read, for 6 updates after each read, its frames are built but not drawn, so orb_info() follows) and
 * gives the comp buffer up; one that stops being ticked lets another orb take it after 300 ms.
 * Returns whether the shown frame changed.
 * The springs of orb_set_state / orb_set_px / orb_poke run on LVGL's anim timer but are only drawn by orb_tick, so a
 * host that stops ticking on false must keep ticking while orb_busy(). */
bool orb_tick(orb_t * orb, uint32_t ms);
bool orb_busy(const orb_t * orb);         /* a setter's change is not drawn yet, a spring runs, a base or sliced
                                             frame is half done, or the state is not ORB_OFF */
/* What is behind the orb changed (the base snapshot is stale): the comp owner renders it again over its next ticks (a
 * base half rendered starts over); meanwhile the shown frame holds and any redraw of it is drawn directly. The base is
 * also renewed after a move, a resize, a body lerp and when the orb comes back on screen. Call it (and invalidate the
 * orb) when anything under the orb's sphere square changes while it is not ticked, e.g. its tile's focus style. */
void orb_backdrop_changed(orb_t * orb);
uint32_t orb_accent(orb_state_t state);   /* state accent RGB for labels and rings */
/* Test hook: true makes the comp owner draw directly (no base copy), so a full repaint shows what the base should
 * hold. */
void orb_comp_bypass(bool on);
/* Test hooks for out of memory: the nth orb allocation from now fails (0: none), the orb allocations made so far, and a
 * re-bake of every set for mask (all sprites and the comp buffer freed first, which the re-bake allocates last; no orb
 * may draw meanwhile). */
void orb_test_fail_alloc(uint32_t nth);
uint32_t orb_test_allocs(void);
void orb_test_rebake(uint32_t mask);
/* Test hook: the smallest loop hole of the figure `state` draws, measured on the baked set px snaps to (its deep
 * layer's pixels), x D; 0 if that set is not baked. */
float orb_test_hole(int32_t px, orb_state_t state);
/* The bakes so far (orb_test_rebake not counted): desktop ms in total, and the longest step; idle false: the steps called
 * with a bounded max_px (the boot, ui_bake_step), true: those with INT32_MAX (the 256 and 320 px sets in idle time). */
float orb_bake_ms(bool idle, float * longest_ms);
void orb_info(const orb_t * orb, orb_info_t * info);
/* The shown frame's ribbon centre line: ORB_DABS samples (up to max) along the figure drawn strongest, at the set
 * drawn; returns the count (0: no ribbon). Computed on the call; a hidden orb keeps building (not drawing) its frames
 * for 6 updates after a read. The Lab draws its live-blur variant from it. */
uint32_t orb_dabs(orb_t * orb, orb_dab_t * out, uint32_t max);
