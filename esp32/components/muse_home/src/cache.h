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
 * Bake-once and cache-at-runtime helpers (P4 rules R2, R3, R6, R7).
 * Everything expensive is rendered once into a draw buffer and blitted afterwards.
 */
#pragma once

#include "theme.h"

#define CACHE_CF_OPAQUE LV_COLOR_FORMAT_DEFAULT   /* display format: RGB888 or RGB565 */
#define CACHE_CF_ALPHA  LV_COLOR_FORMAT_ARGB8888  /* lv_snapshot cannot produce RGB565A8 */

/* After theme_init(). Creates the stage and bakes wallpaper and blurred wallpaper. The wallpaper
 * scene is rendered once at 1/4 scale (cache_wall_rows() rows: the display plus rows below it for the Home
 * sheet), wraps horizontally, and every full-size copy is a dithered bilinear upsample of it. */
void cache_init(void);
lv_obj_t * cache_stage(void);
void cache_park(lv_obj_t * obj);                       /* lv_obj_set_parent(obj, stage), keeps x/y */
void cache_unpark(lv_obj_t * obj, lv_obj_t * parent);  /* lv_obj_set_parent(obj, parent), keeps x/y */

/* R2: opaque, display size, CACHE_CF_OPAQUE, baked once. RGB565 builds are ordered-dithered. */
const lv_draw_buf_t * cache_wallpaper(void);

/* Bottom scrim under the page dots, the same on every page: C_BG at cache_scrim_alpha(row) over the last
 * cache_scrim_h() rows, baked into the display-size wallpaper and its blurred copy. The Home sheet (scene rows)
 * has none: Home draws the same ramp as a strip over its scrolling list. */
#define CACHE_SCRIM_OPA 225
int32_t cache_scrim_h(void);
uint8_t cache_scrim_alpha(int32_t row);
int32_t cache_wall_rows(void);
/* Fills `a` of dst (32-bit: 8-bit XRGB for later composition; else CACHE_CF_OPAQUE) with the wallpaper scene,
 * dst row y = scene row vy0 + y, dst column = display column. blurred: the T_BLUR_WALL copy. */
void cache_wall_fill(lv_draw_buf_t * dst, const lv_area_t * a, int32_t vy0, bool blurred);
/* R3: the blurred wallpaper under `area` (display coordinates), corners rounded by `radius`. Boot only:
 * cache_glass_bake_step() frees the full-size blurred copy. */
void cache_draw_wall_blur(lv_layer_t * layer, const lv_area_t * area, int32_t radius);
/* Same from the 1/4-size blurred scene (upsampled into a scratch buffer), for layers whose y = scene row - vy0
 * (Home sheet). Composition only: one object per cache_render() call. */
void cache_draw_wall_blur_scene(lv_layer_t * layer, const lv_area_t * area, int32_t radius, int32_t vy0);
void cache_scratch_release(void);   /* frees its scratch buffer after a composition */
/* Adds the wallpaper as an opaque lv_image child at index 0 (display 0,0, ignore_layout, not clickable)
 * and makes `obj` bg transparent. The image is marked opaque (cache_set_opaque), so it is LVGL's top
 * cover object and nothing below it is drawn. */
lv_obj_t * cache_wallpaper_add(lv_obj_t * obj);
/* Declares that `obj` paints every pixel of its coords opaque (e.g. an lv_image of a CACHE_CF_OPAQUE
 * buffer at scale 1): its cover check answers COVER for areas inside its coords, so LVGL starts a
 * redraw there. In 9.6 an lv_image inherits lv_obj's "transparent bg = not cover" verdict without this. */
void cache_set_opaque(lv_obj_t * obj);
/* Inside an LV_EVENT_COVER_CHECK handler: report COVER for this area. lv_event_set_cover_res() can only
 * weaken the verdict, so it cannot override lv_obj's NOT_COVER for a transparent-bg object. */
void cache_cover_force(lv_event_t * e);

/* R3 glass: creates theme_plain(parent), sets pos/size from `area` (parent coordinates; NULL = caller
 * sizes/positions it, e.g. flex), then cache_glass_apply(). */
lv_obj_t * cache_glass_panel(lv_obj_t * parent, const lv_area_t * area, int32_t radius);
/* Turns an existing object into glass: radius, bg white opa T_GLASS_TINT_OPA, border white opa
 * T_GLASS_BORDER_OPA w1, plus a draw handler that draws the matching (display-anchored) region of the
 * blurred wallpaper under the tint, rounded by the image clip radius. Skipped while the bg is opaque. */
void cache_glass_apply(lv_obj_t * obj, int32_t radius);
/* In `state` the object paints its own opaque face, so the glass draw is skipped there too. */
void cache_glass_set_own_face(lv_obj_t * obj, lv_state_t state);
/* C_BG at `opa` over the blurred wallpaper, under the tint (0 = plain glass). Invalidates obj if it changed. */
void cache_glass_set_dim(lv_obj_t * obj, lv_opa_t opa);
/* Before the bake: obj's dim and tint (bg colour and opacity, read at the bake) are blended into its crop at 8 bits, and
 * the tint is taken off the object, so a draw is one opaque blit and the hairline. For glass that moves at its size (the
 * assistant's sheet): two blended fills over a large panel cost ~20 ms a frame at RGB565. Neither may change later. */
void cache_glass_bake_face(lv_obj_t * obj);
/* After the pages are built (ui_bake_step): each glass object keeps a crop of the blurred wallpaper under it, valid for
 * its size (it may move at that size: the crop moves with it). One crop per call (a baked face: a band of rows); the
 * call that makes the last one also frees the full-size blurred copy and returns true. */
bool cache_glass_bake_step(void);
/* Glass draws whose object size no longer matches its baked crop (drawn clamped to the crop; fails --selftest). */
uint32_t cache_glass_misses(void);

/* R6: ARGB8888 raster of theme_icon_svg(icon) at size x size in `color`, rasterised once, then looked up. */
const lv_image_dsc_t * cache_icon(icon_t icon, int32_t size, lv_color_t color);
/* After the pages are built (ui_bake_step): every later miss is a runtime SVG raster, logged and counted (R6 gate). */
void cache_icons_freeze(void);
uint32_t cache_icon_misses(void);

/* New counted buffer (cache_mem_bytes), contents undefined. Free with cache_buf_destroy. */
lv_draw_buf_t * cache_buf_new(int32_t w, int32_t h, lv_color_format_t cf);
/* Same, but NULL when out of memory (logged) instead of an abort: for decorative bakes that can do without. */
lv_draw_buf_t * cache_buf_try(int32_t w, int32_t h, lv_color_format_t cf);
/* Counted memory for a cache built of many parts (the orb's structures, sprite arenas and comp buffer), zeroed; NULL
 * when out of memory (logged). PSRAM seam: the device port allocates it from PSRAM explicitly (heap_caps_malloc with
 * MALLOC_CAP_SPIRAM), so no part lands in internal RAM by malloc's small-block rule (CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);
 * the sim uses lv_malloc. Free with cache_psram_free and the same size. */
void * cache_psram_alloc(size_t bytes);
void cache_psram_free(void * p, size_t bytes);
/* lv_canvas_create() plus cache_canvas_guard(). */
lv_obj_t * cache_canvas_create(lv_obj_t * parent);
/* Delete hook around the 9.6 canvas destructor bug ("invalid magic" when a canvas or a canvas-based
 * widget such as lv_lottie is deleted, e.g. by lv_deinit on window close). */
void cache_canvas_guard(lv_obj_t * canvas);
/* Renders frame `frame` of an lv_lottie into its canvas now. LVGL's own anim renders only visible objects and
 * parked pages are not visible, so a paused or stopped Lottie uses this to show a frame. */
void cache_lottie_frame(lv_obj_t * lottie, int32_t frame);
/* LVGL's "approve" sample with its two Material greens swapped for C_GREEN and a darker shade (copied once). */
const char * cache_lottie_check(size_t * len);

/* Draws obj (and children) into buf without clearing it; buf pixel (0,0) is at absolute (x0, y0), limited to
 * `clip` (absolute, NULL = all of buf). Used to compose into caches and to patch them where content changed. */
lv_result_t cache_render(lv_obj_t * obj, lv_draw_buf_t * buf, int32_t x0, int32_t y0, const lv_area_t * clip);

/* Snapshot helpers: lv_obj_update_layout(obj), then lv_snapshot_*. Include ext draw (shadows). */
lv_draw_buf_t * cache_snapshot(lv_obj_t * obj, lv_color_format_t cf);   /* caller owns; aborts on failure (boot bakes) */
lv_result_t cache_snapshot_into(lv_obj_t * obj, lv_color_format_t cf, lv_draw_buf_t * buf);  /* reuses buf */
/* Returns a counted copy of the first h rows and destroys buf (buf itself if it is not taller). */
lv_draw_buf_t * cache_buf_keep_rows(lv_draw_buf_t * buf, int32_t h);
/* Destroys a buffer returned by cache_snapshot / cache_glow / cache_buf_new and updates the memory count. */
void cache_buf_destroy(lv_draw_buf_t * buf);

/* Soft glow from an ARGB8888 shape: returns ARGB8888 (w + 2*p) x (h + 2*p), blurred by radius, where
 * p = pad rounded up to a multiple of 4 (the source stays centred). */
lv_draw_buf_t * cache_glow(const lv_draw_buf_t * src, int32_t pad, int32_t radius);
/* R1/R5: CACHE_CF_OPAQUE 64 x h vertical gradient of `grad` (opaque stops), ordered-dithered in RGB565.
 * Use as a tiled bg image where a tall live gradient would band. Baked once per call. */
const lv_draw_buf_t * cache_grad_strip(const lv_grad_dsc_t * grad, int32_t h);
size_t cache_mem_bytes(void);   /* sum of all live cache buffers */
size_t cache_mem_peak(void);    /* the most cache_mem_bytes so far (transient bake buffers included) */
const char * cache_mem_peak_name(void);   /* the bake step that reached it */
void cache_print_report(void);  /* boot: per-bake desktop ms and buffer sizes */
/* Adds one bake to the boot report: rows with the same name accumulate time, bytes and count. */
void cache_bake_record(const char * name, uint64_t ns, size_t bytes);
