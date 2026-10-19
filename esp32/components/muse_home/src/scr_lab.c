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
 * Effects lab (NAV5_SPEC section 8.5): research probes, not a product page.
 * Six tiles (five with -DUI_ORB=0), each comparing a P4 technique (variant 0) with an alternative (variant 1). Only
 * the focused probe animates, and only while the page is live and Motion is on, so the HUD shows that probe's cost.
 *
 * The only file allowed to use live blur_backdrop and drop_shadow (Makefile LAB_ONLY), each shown only in
 * variant 1 and labelled "Not for product". Only the selected variant of a probe carries its effect (the cards
 * of the shadow probe overlap each other's shadow area). Everything else is baked once at create: blob glows,
 * the metal knob (conic gradient, R5), the ordered-dithered banding strip (R1); the orb's sprites by orb.c.
 */
#include "ui.h"
#include "pace_api.h"
#include <math.h>
#if UI_ORB
#include "orb.h"   /* the Orb probe compares the orb's sprites with live blur: orb-specific */
#endif

#if UI_LAB

#define TILE_R      28
#define CHIP_W      88
#define CHIP_H      36
#define SEG_PAD     3     /* segmented control: track inset around the selected segment */
#define CHIP_INSET  14
#define CHIP_TOP    12
#define BODY_TOP    56
#define BODY_BOTTOM 12
#define BODY_W      276
#define BODY_H      112
#define CARD_W      120
#define CARD_H      52
#define BOX_X       8     /* shadow body: two cards centred, 20 px apart */
#define DROP_X      148
#define BOB         6
#define STRIP_H     44
#define KNOB_D      104
#define LOTTIE_PX   96
#define GLOW_PAD    24
#define NOTE_H      (th.square ? 0 : 64)
#define FOCUS_OPA   110
#define REST_OPA    40
#define FOCUS_BG    34
#define REST_BG     18
#define OFF_OPA     LV_OPA_50   /* the sample of the variant not selected */

typedef struct {
    int16_t x, y, w, h;
} rect_t;

typedef struct {
    lv_obj_t * tile;
    lv_obj_t * caption;
    lv_obj_t * segs[2];
    lv_obj_t * sample[2];    /* what variant v shows: the unselected one is dimmed */
    lv_obj_t * tag[2];       /* its caption: C_DIM unless selected */
    lv_anim_t * anim[2];     /* exercise of variant v (glass: both blobs, whatever the variant) */
} probe_t;

/* One 16 px gutter both ways; the square grid ends at 636, above the bottom scrim (640). The Orb shares the top row
 * with Glass (Glass keeps its right edge and top: the selftest taps its Live chip there). */
#if UI_ORB
static const rect_t tiles_sq[LAB_PROBE_COUNT] = {
    { 368, 124, 320, 140 }, { 32, 280, 320, 170 }, { 368, 280, 320, 170 }, { 32, 466, 320, 170 }, { 368, 466, 320, 170 },
    { 32, 124, 320, 140 },
};
static const rect_t tiles_pt[LAB_PROBE_COUNT] = {
    { 368, 140, 320, 320 }, { 32, 476, 320, 240 }, { 368, 476, 320, 240 }, { 32, 732, 320, 240 }, { 368, 732, 320, 240 },
    { 32, 140, 320, 320 },
};
#else
static const rect_t tiles_sq[LAB_PROBE_COUNT] = {
    { 32, 124, 656, 140 }, { 32, 280, 320, 170 }, { 368, 280, 320, 170 }, { 32, 466, 320, 170 }, { 368, 466, 320, 170 },
};
static const rect_t tiles_pt[LAB_PROBE_COUNT] = {
    { 32, 140, 656, 320 }, { 32, 476, 320, 240 }, { 368, 476, 320, 240 }, { 32, 732, 320, 240 }, { 368, 732, 320, 240 },
};
#endif
static const char * const captions[] = { "Glass", "Shadow", "Banding", "Rotate", "Kerning", "Orb" };
static const char * const chip_text[][2] = {
    { "Cached", "Live" }, { "Box", "Drop" }, { "Dither", "Plain" }, { "Knob", "Lottie" }, { "On", "Off" }, { "Sprite", "Live" },
};
static const bool not_for_product[] = { true, true, false, false, false, true };
static const char * const notes[] = {   /* portrait only: the square tiles have no room */
#if UI_ORB
    "Baked crop (R3) vs live blur_backdrop",
#else
    "Cached: the blurred wallpaper under the card, baked once (R3). Live: blur_backdrop recomputed every frame.",
#endif
    "box_shadow (R4) vs a blurred drop_shadow",
    "Dither baked once (R1) vs live gradient",
    "Image rotation (R8) vs a ThorVG Lottie (R10)",
    "GPOS kerning (baked table) on vs off (R11)",
    "Pre-shaded (R3) vs blur",
};

static probe_t probes[LAB_PROBE_COUNT];
static int32_t variant[LAB_PROBE_COUNT];
static lab_probe_t focus = LAB_GLASS;
static bool motion = true;
static bool live;
static lv_obj_t * motion_chip;
static lv_obj_t * motion_label;
static lv_obj_t * glass_cards[2];   /* cached glass, live blur: only the selected one is shown */
static lv_obj_t * shadow_cards[2];  /* box, drop: only the selected one carries its shadow */
static lv_style_t st_seg;
static lv_style_t st_seg_on;

static void mark(lv_obj_t * obj)
{
    nav_mark_dirty(NAV_LAB, obj);
}

/* Boot report row for the Lab's create-time bakes (glows, dither strip, knob). */
static lv_draw_buf_t * recorded(lv_draw_buf_t * buf, uint64_t t0)
{
    cache_bake_record("lab bakes", pace_now_ns() - t0, buf->data_size);
    return buf;
}

static lv_obj_t * plain(lv_obj_t * parent, int32_t x, int32_t y, int32_t w, int32_t h)
{
    lv_obj_t * obj = theme_plain(parent);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_clickable(obj, false);
    return obj;
}

static const rect_t * tile_rect(lab_probe_t p)
{
    return th.square ? &tiles_sq[p] : &tiles_pt[p];
}

/* ---- exercise animations: created paused, resumed only for the focused probe ---- */

static void exec_x(void * var, int32_t v)
{
    lv_obj_set_x(var, v);
}

static void exec_y(void * var, int32_t v)
{
    lv_obj_set_y(var, v);
}

static void exec_rot(void * var, int32_t v)
{
    lv_image_set_rotation(var, v);
}

static void exec_redraw(void * var, int32_t v)
{
    lv_obj_invalidate(var);
}

static lv_anim_t * loop_anim(void * var, lv_anim_exec_xcb_t cb, int32_t from, int32_t to, uint32_t ms, bool reverse,
                             lv_anim_path_cb_t path)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, var);
    lv_anim_set_exec_cb(&a, cb);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, ms);
    if(reverse) lv_anim_set_reverse_duration(&a, ms);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_path_cb(&a, path);
    lv_anim_t * r = lv_anim_start(&a);
    lv_anim_pause(r);
    return r;
}

/* A bobbing card returns to rest when it stops (only while live: the page is repainted directly). */
static void anim_rest(lv_anim_t * a)
{
    a->act_time = 0;
    a->reverse_play_in_progress = 0;
    a->current_value = a->start_value;
    a->exec_cb(a->var, a->start_value);
}

static void anim_run(lv_anim_t * a, bool run, bool rest)
{
    if(!a || run != lv_anim_is_paused(a)) return;
    if(run) {
        lv_anim_resume(a);
        return;
    }
    lv_anim_pause(a);
    if(rest && live) anim_rest(a);
}

static void sync(void)
{
    for(int p = 0; p < LAB_PROBE_COUNT; p++) {
        for(int v = 0; v < 2; v++) {
            bool run = live && motion && focus == (lab_probe_t)p && (p == LAB_GLASS || variant[p] == v);
            anim_run(probes[p].anim[v], run, p == LAB_SHADOW);
        }
    }
}

static void live_cb(nav_id_t id, bool on)
{
    live = on;
    sync();
}

/* ---- tile chrome ---- */

/* Focus is a slightly lifted surface, not an outline (the Glass tile stays a clear window). */
static void tile_focus_style(lab_probe_t p, bool focused)
{
    lv_obj_set_style_border_opa(probes[p].tile, focused ? FOCUS_OPA : REST_OPA, 0);
    if(p != LAB_GLASS) lv_obj_set_style_bg_opa(probes[p].tile, focused ? FOCUS_BG : REST_BG, 0);
    lv_obj_set_style_text_color(probes[p].caption, focused ? C_TEXT : C_DIM, 0);
}

/* The selection shows on the samples: the other variant's sample at OFF_OPA, its tag in C_DIM. */
static void variant_show(lab_probe_t p)
{
    probe_t * pr = &probes[p];
    for(int v = 0; v < 2; v++) {
        bool sel = variant[p] == v;
        if(pr->sample[v]) lv_obj_set_style_opa(pr->sample[v], sel ? LV_OPA_COVER : OFF_OPA, 0);
        if(!pr->tag[v]) continue;
        lv_color_t on = p == LAB_SHADOW && v == 1 ? C_WARM_B : C_TEXT;
        lv_obj_set_style_text_color(pr->tag[v], sel ? on : C_DIM, 0);
    }
}

static void tile_cb(lv_event_t * e)
{
    scr_lab_focus((lab_probe_t)(intptr_t)lv_event_get_user_data(e));
}

/* The segmented control is one touch target: the half under the finger picks the variant. */
static void seg_cb(lv_event_t * e)
{
    lv_obj_t * track = lv_event_get_current_target(e);
    lab_probe_t p = (lab_probe_t)(intptr_t)lv_event_get_user_data(e);
    lv_point_t pt;
    lv_area_t c;
    lv_indev_get_point(lv_indev_active(), &pt);
    lv_obj_get_coords(track, &c);
    scr_lab_set_variant(p, pt.x > (c.x1 + c.x2) / 2);
    scr_lab_focus(p);
}

static void seg_styles_init(void)
{
    lv_style_init(&st_seg);
    lv_style_set_radius(&st_seg, LV_RADIUS_CIRCLE);
    lv_style_set_bg_color(&st_seg, lv_color_white());
    lv_style_set_text_font(&st_seg, th.small);
    lv_style_set_text_color(&st_seg, C_TEXT);
    lv_style_set_layout(&st_seg, LV_LAYOUT_FLEX);
    lv_style_set_flex_flow(&st_seg, LV_FLEX_FLOW_ROW);
    lv_style_set_flex_main_place(&st_seg, LV_FLEX_ALIGN_CENTER);
    lv_style_set_flex_cross_place(&st_seg, LV_FLEX_ALIGN_CENTER);
    lv_style_set_flex_track_place(&st_seg, LV_FLEX_ALIGN_CENTER);
    lv_style_set_pad_column(&st_seg, S(6));

    lv_style_init(&st_seg_on);
    lv_style_set_bg_opa(&st_seg_on, LV_OPA_COVER);
    lv_style_set_text_color(&st_seg_on, C_DARK_TEXT);
}

/* iOS-style segmented control: a faint track, only the selected segment filled. Variant 1 of a "not for
 * product" probe carries a warm dot. */
static void seg_create(lab_probe_t p, int32_t tile_w)
{
    int32_t pad = S(SEG_PAD);
    int32_t tw = 2 * S(CHIP_W) + 2 * pad;
    lv_obj_t * track = theme_plain(probes[p].tile);
    lv_obj_set_pos(track, tile_w - S(CHIP_INSET) - tw, S(CHIP_TOP));
    lv_obj_set_size(track, tw, S(CHIP_H));
    lv_obj_set_style_radius(track, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(track, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(track, 22, 0);
    lv_obj_set_ext_click_area(track, S(6));
    lv_obj_set_clickable(track, true);
    lv_obj_add_event_cb(track, seg_cb, LV_EVENT_CLICKED, (void *)(intptr_t)p);
    for(int32_t v = 0; v < 2; v++) {
        lv_obj_t * seg = plain(track, pad + v * S(CHIP_W), pad, S(CHIP_W), S(CHIP_H) - 2 * pad);
        lv_obj_add_style(seg, &st_seg, 0);
        lv_obj_add_style(seg, &st_seg_on, LV_STATE_CHECKED);
        if(v == 1 && not_for_product[p]) {
            lv_obj_t * dot = plain(seg, 0, 0, S(8), S(8));
            lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(dot, C_WARM_B, 0);
            lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        }
        lv_label_set_text(lv_label_create(seg), chip_text[p][v]);
        lv_obj_set_state(seg, LV_STATE_CHECKED, v == 0);
        probes[p].segs[v] = seg;
    }
}

static lv_obj_t * tile_create(lv_obj_t * screen, lab_probe_t p)
{
    const rect_t * r = tile_rect(p);
    lv_obj_t * tile = theme_plain(screen);
    lv_obj_set_pos(tile, S(r->x), S(r->y));
    lv_obj_set_size(tile, S(r->w), S(r->h));
    lv_obj_set_style_radius(tile, S(TILE_R), 0);
    if(p != LAB_GLASS) lv_obj_set_style_bg_color(tile, lv_color_white(), 0);   /* glass: a window on the wallpaper */
    lv_obj_set_style_border_color(tile, lv_color_white(), 0);
    lv_obj_set_style_border_width(tile, 1, 0);
    lv_obj_set_clickable(tile, true);
    lv_obj_add_event_cb(tile, tile_cb, LV_EVENT_CLICKED, (void *)(intptr_t)p);

    probe_t * pr = &probes[p];
    pr->tile = tile;
    pr->caption = theme_label(tile, th.small, C_DIM, captions[p]);
    lv_obj_set_pos(pr->caption, S(20), S(14));
    seg_create(p, S(r->w));
    tile_focus_style(p, p == focus);
    if(!th.square) {
        lv_obj_t * note = theme_label(tile, th.small, C_DIM, notes[p]);
        lv_obj_set_width(note, S(r->w) - 2 * S(20));
        lv_obj_align(note, LV_ALIGN_BOTTOM_LEFT, S(20), -S(BODY_BOTTOM));
    }
    return tile;
}

/* Probe body: centred horizontally, top at BODY_TOP + the spare height / 2 (never above BODY_TOP). */
static int32_t body_top(lab_probe_t p, int32_t h)
{
    return S(BODY_TOP) + LV_MAX(0, (S(tile_rect(p)->h) - S(BODY_TOP) - S(BODY_BOTTOM) - S(NOTE_H) - h) / 2);
}

/* Overflow alone still clips children to the body plus its ext draw size: this reaches the tile edges. */
static void body_ext_cb(lv_event_t * e)
{
    lv_event_set_ext_draw_size(e, S(20));
}

static lv_obj_t * body_create(lab_probe_t p, int32_t w, int32_t h)
{
    lv_obj_t * body = plain(probes[p].tile, (S(tile_rect(p)->w) - w) / 2, body_top(p, h), w, h);
    lv_obj_set_overflow_visible(body, true);   /* shadows and notes may reach into the tile padding */
    lv_obj_add_event_cb(body, body_ext_cb, LV_EVENT_REFR_EXT_DRAW_SIZE, NULL);
    lv_obj_refresh_ext_draw_size(body);
    return body;
}

static lv_obj_t * tag(lv_obj_t * parent, const char * text, lv_color_t color)
{
    return theme_label(parent, th.small, color, text);
}

/* ---- A: glass ---- */

static lv_draw_buf_t * bake_blob(int32_t d, uint32_t hex)
{
    uint64_t t0 = pace_now_ns();
    lv_obj_t * disc = plain(cache_stage(), 0, 0, d, d);
    lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(disc, lv_color_hex(hex), 0);
    lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);
    lv_draw_buf_t * snap = cache_snapshot(disc, CACHE_CF_ALPHA);
    lv_obj_delete(disc);
    lv_draw_buf_t * glow = cache_glow(snap, S(GLOW_PAD), S(16));
    cache_buf_destroy(snap);
    return recorded(glow, t0);
}

static void card_text(lv_obj_t * card, const char * title, const char * note, lv_color_t note_color)
{
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(card, S(2), 0);
    theme_label(card, th.body, C_TEXT, title);
    tag(card, note, note_color);
}

/* LVGL 9.6 builds the backdrop blur task with corner radius 0 (lv_obj.c reads the rect dsc before it is set):
 * restore the card's radius so the live blur stays inside its rounded border. */
static void blur_radius_cb(lv_event_t * e)
{
    lv_draw_task_t * t = lv_event_get_draw_task(e);
    if(lv_draw_task_get_type(t) != LV_DRAW_TASK_TYPE_BLUR) return;
    lv_draw_task_get_blur_dsc(t)->corner_radius = lv_obj_get_style_radius(lv_event_get_current_target(e), 0);
}

static void glass_create(void)
{
    probe_t * pr = &probes[LAB_GLASS];
    lv_obj_t * tile = pr->tile;
    int32_t tw = S(tile_rect(LAB_GLASS)->w);
    int32_t disc = S(th.square ? 72 : 104);
    int32_t cw = tw > S(400) ? S(th.square ? 380 : 440) : tw - S(112);   /* full width, or beside the Orb */
    int32_t ch = S(th.square ? 72 : 112);
    static const uint32_t hex[2] = { 0xff4fa3, 0x3b82f6 };

    int32_t cy = body_top(LAB_GLASS, ch) + ch / 2;
    lv_area_t a = { (tw - cw) / 2, cy - ch / 2, (tw - cw) / 2 + cw - 1, cy - ch / 2 + ch - 1 };

    for(int i = 0; i < 2; i++) {
        lv_draw_buf_t * glow = bake_blob(disc, hex[i]);
        int32_t bw = (int32_t)glow->header.w;
        lv_obj_t * img = lv_image_create(tile);
        lv_image_set_src(img, glow);
        lv_obj_set_clickable(img, false);
        lv_obj_move_to_index(img, 0);   /* under the tile chrome and the card */
        int32_t edge = i == 0 ? a.x1 : a.x2;
        int32_t lo = S(TILE_R);
        int32_t hi = tw - S(TILE_R) - bw;
        int32_t x0 = LV_CLAMP(lo, edge - bw / 2, hi);
        lv_obj_set_pos(img, x0, cy - bw / 2);
        pr->anim[i] = loop_anim(img, exec_x, x0, i == 0 ? hi : lo, i == 0 ? 2600 : 3400, true,
                                lv_anim_path_ease_in_out);
    }

    lv_obj_t * cached = cache_glass_panel(tile, &a, S(24));
    lv_obj_set_clickable(cached, false);
    card_text(cached, "Cached glass", "P4 technique", C_TEAL_A);

    lv_obj_t * blur = plain(tile, a.x1, a.y1, cw, ch);
    lv_obj_set_style_radius(blur, S(24), 0);
    lv_obj_set_style_bg_color(blur, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(blur, T_GLASS_TINT_OPA, 0);
    lv_obj_set_style_border_color(blur, lv_color_white(), 0);
    lv_obj_set_style_border_opa(blur, T_GLASS_BORDER_OPA, 0);
    lv_obj_set_style_border_width(blur, 1, 0);
    lv_obj_set_style_blur_backdrop(blur, true, 0);
    lv_obj_set_style_blur_radius(blur, S(24), 0);
    lv_obj_set_send_draw_task_events(blur, true);
    lv_obj_add_event_cb(blur, blur_radius_cb, LV_EVENT_DRAW_TASK_ADDED, NULL);
    card_text(blur, "Live blur", "Not for product", C_WARM_A);
    lv_obj_set_hidden(blur, true);

    glass_cards[0] = cached;
    glass_cards[1] = blur;
}

/* ---- B: shadow ---- */

static lv_obj_t * shadow_card(lv_obj_t * body, int32_t x, const char * name)
{
    lv_obj_t * card = plain(body, x, S(4), S(CARD_W), S(CARD_H));
    lv_obj_set_style_radius(card, S(16), 0);
    lv_obj_center(theme_label(card, th.body, C_DARK_TEXT, name));
    return card;
}

/* Variant v: only that card casts its shadow, so neither card's redraw pays for the other's effect. */
static void shadow_show(int32_t v)
{
    if(v) lv_obj_set_style_shadow_opa(shadow_cards[0], LV_OPA_TRANSP, 0);
    else lv_obj_remove_local_style_prop(shadow_cards[0], LV_STYLE_SHADOW_OPA, 0);
    lv_obj_set_style_drop_shadow_opa(shadow_cards[1], v ? 170 : LV_OPA_TRANSP, 0);
}

static lv_obj_t * shadow_note(lv_obj_t * body, int32_t x, int32_t w, const char * text)
{
    lv_obj_t * l = tag(body, text, C_DIM);
    lv_obj_set_width(l, w);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(l, x, S(84));
    return l;
}

static void shadow_create(void)
{
    probe_t * pr = &probes[LAB_SHADOW];
    lv_obj_t * body = body_create(LAB_SHADOW, S(BODY_W), S(BODY_H));

    lv_obj_t * box = shadow_card(body, S(BOX_X), "Box");
    lv_obj_add_style(box, &th.st_card_on_warm, 0);

    lv_obj_t * drop = shadow_card(body, S(DROP_X), "Drop");
    lv_obj_set_style_bg_opa(drop, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad(drop, &th.grad_warm_v, 0);
    lv_obj_set_style_drop_shadow_radius(drop, S(16), 0);
    lv_obj_set_style_drop_shadow_offset_y(drop, S(10), 0);
    lv_obj_set_style_drop_shadow_color(drop, C_WARM_B, 0);

    pr->tag[0] = shadow_note(body, S(BOX_X), S(CARD_W), "P4 ok");
    pr->tag[1] = shadow_note(body, S(DROP_X + CARD_W / 2 - 88), S(176), "Not for product");

    shadow_cards[0] = box;
    shadow_cards[1] = drop;
    pr->sample[0] = box;
    pr->sample[1] = drop;
    shadow_show(variant[LAB_SHADOW]);
    variant_show(LAB_SHADOW);
    for(int v = 0; v < 2; v++) {
        pr->anim[v] = loop_anim(shadow_cards[v], exec_y, S(4), S(4) - S(BOB), 700, true, lv_anim_path_ease_in_out);
    }
}

/* ---- C: banding ---- */

/* Horizontal gradient a -> b, 8x8 Bayer ordered dither quantised to the display format (R1). */
static lv_draw_buf_t * bake_dither_strip(int32_t w, int32_t h, uint32_t a, uint32_t b)
{
    uint64_t t0 = pace_now_ns();
    static const uint8_t bayer8[8][8] = {
        { 0, 32, 8, 40, 2, 34, 10, 42 },  { 48, 16, 56, 24, 50, 18, 58, 26 },
        { 12, 44, 4, 36, 14, 46, 6, 38 }, { 60, 28, 52, 20, 62, 30, 54, 22 },
        { 3, 35, 11, 43, 1, 33, 9, 41 },  { 51, 19, 59, 27, 49, 17, 57, 25 },
        { 15, 47, 7, 39, 13, 45, 5, 37 }, { 63, 31, 55, 23, 61, 29, 53, 21 },
    };
#if SIM_DEPTH == 16
    static const int32_t levels[3] = { 31, 63, 31 };
#else
    static const int32_t levels[3] = { 255, 255, 255 };
#endif
    lv_draw_buf_t * buf = cache_buf_new(w, h, CACHE_CF_OPAQUE);
    int32_t ca[3] = { (int32_t)(a >> 16) & 0xff, (int32_t)(a >> 8) & 0xff, (int32_t)a & 0xff };
    int32_t cb[3] = { (int32_t)(b >> 16) & 0xff, (int32_t)(b >> 8) & 0xff, (int32_t)b & 0xff };
    for(int32_t y = 0; y < h; y++) {
        uint8_t * row = buf->data + (uint32_t)y * buf->header.stride;
        for(int32_t x = 0; x < w; x++) {
            int32_t q[3];
            int32_t t = bayer8[y & 7][x & 7] * 2 + 1;   /* threshold in 1/128 */
            for(int c = 0; c < 3; c++) {
                int64_t v = (int64_t)(ca[c] * (w - 1) + (cb[c] - ca[c]) * x) * levels[c] * 128 / (255 * (w - 1));
                q[c] = LV_MIN(levels[c], (int32_t)((v + t) / 128));
            }
#if SIM_DEPTH == 16
            uint16_t px = (uint16_t)((q[0] << 11) | (q[1] << 5) | q[2]);
            row[x * 2] = (uint8_t)px;
            row[x * 2 + 1] = (uint8_t)(px >> 8);
#else
            row[x * 3] = (uint8_t)q[2];
            row[x * 3 + 1] = (uint8_t)q[1];
            row[x * 3 + 2] = (uint8_t)q[0];
#endif
        }
    }
    return recorded(buf, t0);
}

static lv_obj_t * strip_label(lv_obj_t * strip, const char * text)
{
    lv_obj_t * l = tag(strip, text, C_TEXT);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, S(14), 0);
    return l;
}

static void banding_create(void)
{
    static const uint32_t from = 0x2a3550, to = 0x55688f;   /* mid luminance, small delta: RGB565 steps show */
    static lv_grad_dsc_t grad;
    probe_t * pr = &probes[LAB_BANDING];
    lv_obj_t * body = body_create(LAB_BANDING, S(BODY_W), S(BODY_H));

    lv_obj_t * dith = lv_image_create(body);
    lv_image_set_src(dith, bake_dither_strip(S(BODY_W), S(STRIP_H), from, to));
    lv_obj_set_pos(dith, 0, S(4));
    lv_obj_set_style_radius(dith, S(12), 0);
    lv_obj_set_clickable(dith, false);
    pr->tag[0] = strip_label(dith, "Dither \xc2\xb7 baked once");

    lv_color_t colors[2] = { lv_color_hex(from), lv_color_hex(to) };
    lv_opa_t opas[2] = { LV_OPA_COVER, LV_OPA_COVER };
    lv_grad_init_stops(&grad, colors, opas, NULL, 2);
    lv_grad_horizontal_init(&grad);
    lv_obj_t * plain_strip = plain(body, 0, S(60), S(BODY_W), S(STRIP_H));
    lv_obj_set_style_radius(plain_strip, S(12), 0);
    lv_obj_set_style_bg_opa(plain_strip, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad(plain_strip, &grad, 0);
    pr->tag[1] = strip_label(plain_strip, "Plain \xc2\xb7 live gradient");

    lv_obj_t * strips[2] = { dith, plain_strip };
    for(int v = 0; v < 2; v++) {
        pr->sample[v] = strips[v];
        pr->anim[v] = loop_anim(strips[v], exec_redraw, 0, 1000, 1000, false, lv_anim_path_linear);
    }
    variant_show(LAB_BANDING);
}

/* ---- D: rotate ---- */

static lv_draw_buf_t * bake_knob(int32_t d)
{
    uint64_t t0 = pace_now_ns();
    static lv_grad_dsc_t metal;
    static const uint32_t hex[8] = { 0xe8e8e8, 0xffffff, 0xfafafa, 0x797979, 0x484848, 0x4b4b4b, 0x707070, 0xe8e8e8 };
    lv_color_t colors[8];
    for(int i = 0; i < 8; i++) colors[i] = lv_color_hex(hex[i]);
    lv_grad_init_stops(&metal, colors, NULL, NULL, 8);
    lv_grad_conical_init(&metal, LV_GRAD_CENTER, LV_GRAD_CENTER, 0, 120, LV_GRAD_EXTEND_REFLECT);

    lv_obj_t * disc = plain(cache_stage(), 0, 0, d, d);
    lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad(disc, &metal, 0);
    lv_obj_set_style_border_color(disc, lv_color_white(), 0);
    lv_obj_set_style_border_opa(disc, 90, 0);
    lv_obj_set_style_border_width(disc, 1, 0);
    lv_obj_t * notch = plain(disc, 0, 0, S(6), S(22));
    lv_obj_set_style_radius(notch, S(3), 0);
    lv_obj_set_style_bg_color(notch, C_WARM_B, 0);
    lv_obj_set_style_bg_opa(notch, LV_OPA_COVER, 0);
    lv_obj_align(notch, LV_ALIGN_TOP_MID, 0, S(10));
    lv_draw_buf_t * snap = cache_snapshot(disc, CACHE_CF_ALPHA);
    lv_obj_delete(disc);
    return recorded(snap, t0);
}

static void rotate_create(void)
{
    static uint8_t buf[LOTTIE_PX * LOTTIE_PX * 4];
    probe_t * pr = &probes[LAB_ROTATE];
    lv_obj_t * body = body_create(LAB_ROTATE, S(BODY_W), S(BODY_H));

    int32_t d = S(KNOB_D);
    lv_obj_t * knob = lv_image_create(body);
    lv_image_set_src(knob, bake_knob(d));
    lv_obj_set_pos(knob, S(24), S(4));
    lv_obj_set_clickable(knob, false);
    lv_image_set_pivot(knob, d / 2, d / 2);
    lv_image_set_antialias(knob, true);

    lv_obj_t * lottie = lv_lottie_create(body);
    cache_canvas_guard(lottie);
    lv_lottie_set_buffer(lottie, LOTTIE_PX, LOTTIE_PX, buf);
    size_t len;
    const char * json = cache_lottie_check(&len);
    lv_lottie_set_src_data(lottie, json, len);
    lv_obj_set_size(lottie, LOTTIE_PX, LOTTIE_PX);
    lv_obj_set_pos(lottie, S(156), S(8));
    lv_obj_set_clickable(lottie, false);
    lv_anim_t * la = lv_lottie_get_anim(lottie);
    lv_anim_pause(la);
    cache_lottie_frame(lottie, la->end_value);   /* the finished check while paused */

    pr->anim[0] = loop_anim(knob, exec_rot, 0, 3600, 6000, false, lv_anim_path_linear);
    pr->anim[1] = la;
    pr->sample[0] = knob;
    pr->sample[1] = lottie;
    variant_show(LAB_ROTATE);
}

/* ---- E: kerning ---- */

static void kerning_create(void)
{
    probe_t * pr = &probes[LAB_KERNING];
    lv_obj_t * body = body_create(LAB_KERNING, S(BODY_W), S(BODY_H));
    const lv_font_t * fonts[2] = { th.title, th.title_nokern };
    static const char * const tags[2] = { "Kerning on", "Kerning off" };
    int32_t tag_dy = (lv_font_get_line_height(th.title) - lv_font_get_line_height(th.small)) / 2;
    for(int v = 0; v < 2; v++) {
        int32_t y = S(v == 0 ? 6 : 60);
        lv_obj_t * l = theme_label(body, fonts[v], C_TEXT, "AVATAR");
        lv_obj_set_pos(l, 0, y);
        pr->tag[v] = tag(body, tags[v], C_DIM);
        lv_obj_align(pr->tag[v], LV_ALIGN_TOP_RIGHT, 0, y + tag_dy);
        pr->sample[v] = l;
        pr->anim[v] = loop_anim(l, exec_redraw, 0, 1000, 1000, false, lv_anim_path_linear);
    }
    variant_show(LAB_KERNING);
}

/* ---- F: orb ---- */

#if UI_ORB

#define ORB_TICK_MS 33    /* the host rate of the exercise: 30 Hz */
#define ORB_CYCLE_MS 4000 /* the exercise steps through idle, listening, thinking, speaking */

static orb_t * lab_orb;              /* variant 0; it also moves (hidden) for variant 1 */
static lv_obj_t * orb_live;          /* variant 1: body, rim, the orb's ribbon and highlight as sharp shapes, blurred */
static lv_obj_t * orb_tags[2];
static uint32_t orb_last_ms;
static uint32_t orb_t_ms;            /* exercise time (both variants follow it) */

static const orb_state_t orb_cycle[] = { ORB_IDLE, ORB_LISTENING, ORB_THINKING, ORB_SPEAKING };

static int32_t orb_px(void)
{
    return S(th.square ? 96 : 176);
}

/* Time since the last exercise step if a host tick is due, else 0. */
static uint32_t orb_due(void)
{
    uint32_t dt = lv_tick_elaps(orb_last_ms);
    if(dt < ORB_TICK_MS) return 0;
    orb_last_ms = lv_tick_get();
    dt = LV_MIN(dt, 100);
    orb_t_ms += dt;
    return dt;
}

/* One step of the exercise if a host tick is due; true when the orb moved. */
static bool orb_step(void)
{
    uint32_t dt = orb_due();
    if(!dt) return false;
    orb_set_state(lab_orb, orb_cycle[orb_t_ms / ORB_CYCLE_MS % 4], true);
    orb_set_level(lab_orb, 0.5f + 0.5f * sinf((float)orb_t_ms / 170.0f));
    return orb_tick(lab_orb, dt);
}

static void exec_orb(void * var, int32_t v)
{
    orb_step();
}

static void exec_orb_live(void * var, int32_t v)
{
    if(orb_step()) lv_obj_invalidate(orb_live);
}

static void orb_circle(lv_layer_t * layer, int32_t x, int32_t y, int32_t r, uint32_t hex, lv_opa_t opa)
{
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.radius = LV_RADIUS_CIRCLE;
    d.bg_color = lv_color_hex(hex);
    d.bg_opa = opa;
    lv_area_t a = { x - r, y - r, x + r - 1, y + r - 1 };
    lv_draw_rect(layer, &d, &a);
}

/* Variant 1: the same picture as sharp shapes (body with a rim and halo in the orb's current body and glow colours, the
 * orb's ribbon centre line as discs of the band's half width, the highlight), so the Lab compares two techniques for one
 * design; the overlay child blurs it. */
static void orb_live_draw(lv_event_t * e)
{
    lv_layer_t * layer = lv_event_get_layer(e);
    lv_area_t c;
    lv_obj_get_coords(orb_live, &c);
    int32_t d = orb_px();
    int32_t cx = c.x1 + lv_area_get_width(&c) / 2, cy = c.y1 + lv_area_get_height(&c) / 2;
    orb_info_t info;
    orb_info(lab_orb, &info);
    lv_draw_rect_dsc_t body;
    lv_draw_rect_dsc_init(&body);
    body.radius = LV_RADIUS_CIRCLE;
    body.bg_color = lv_color_hex(info.body);
    body.border_color = lv_color_hex(info.glow);
    body.border_opa = 170;
    body.border_width = d / 12;
    body.outline_color = lv_color_hex(info.glow);
    body.outline_opa = 80;
    body.outline_width = d / 20;
    lv_area_t a = { cx - d / 2, cy - d / 2, cx + d / 2 - 1, cy + d / 2 - 1 };
    lv_draw_rect(layer, &body, &a);
    static orb_dab_t dabs[ORB_DABS];   /* off the task stack */
    uint32_t n = orb_dabs(lab_orb, dabs, ORB_DABS);
    for(uint32_t i = 0; i < n; i++) {
        orb_circle(layer, cx + dabs[i].x, cy + dabs[i].y, dabs[i].r, dabs[i].rgb, LV_OPA_COVER);
    }
    orb_circle(layer, cx - d * 21 / 100, cy - d * 26 / 100, d / 8, 0xffffff, 150);
}

/* Square: the caption top-left like every tile, the 96 px orb under it on the left (its halo inside the tile) and the
 * text on its right; portrait: the 176 px orb centred, its tag under it. Only the selected variant is shown. The live
 * variant is the same design drawn sharp (orb_live_draw) under a blur_backdrop overlay (square, radius 0: the halo is
 * blurred too), so every orb move re-blurs the whole box; the box reaches past the halo by the blur radius, so the
 * blur fades out inside it (it is the tile's first child: the caption, chips and text over it stay sharp). */
static void orb_probe_create(void)
{
    probe_t * pr = &probes[LAB_ORB];
    int32_t tw = S(tile_rect(LAB_ORB)->w);
    int32_t d = orb_px();
    int32_t ox = th.square ? S(24) : (tw - d) / 2;
    int32_t oy = th.square ? S(40) : S(70);

    if(presence_default() != presence_find("orb")) {   /* another presence selected: the orb is not baked */
        lv_obj_set_pos(tag(pr->tile, "Orb not selected", C_DIM), S(24), S(th.square ? 56 : 70));
        return;
    }
    lab_orb = orb_create(pr->tile, d);
    if(!lab_orb) {   /* out of memory: the tile keeps its caption, no exercise */
        LV_LOG_WARN("lab: no orb probe (out of memory)");
        return;
    }
    lv_obj_set_pos(orb_obj(lab_orb), ox, oy);

    int32_t br = th.square ? d / 14 : d / 10, m = d / 12 + br;   /* the halo (~d / 13) and the blur radius */
    orb_live = plain(pr->tile, ox - m, oy - m, d + 2 * m, d + 2 * m);
    lv_obj_add_event_cb(orb_live, orb_live_draw, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_t * blur = plain(orb_live, 0, 0, d + 2 * m, d + 2 * m);
    lv_obj_set_style_blur_backdrop(blur, true, 0);
    lv_obj_set_style_blur_radius(blur, br, 0);
    lv_obj_set_hidden(orb_live, true);
    lv_obj_move_to_index(orb_live, 0);   /* under the caption, chips, note and tags: they stay sharp */

    static const char * const titles[2] = { "Baked sprites", "Live blur" };
    static const char * const subs[2] = { "P4 technique", "Not for product" };
    for(int v = 0; v < 2; v++) {
        lv_obj_t * col = theme_plain(pr->tile);
        lv_obj_set_size(col, th.square ? tw - S(140) : tw, LV_SIZE_CONTENT);
        lv_obj_set_clickable(col, false);
        lv_obj_set_flex_flow(col, th.square ? LV_FLEX_FLOW_COLUMN : LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_column(col, S(8), 0);
        tag(col, titles[v], C_TEXT);
        tag(col, subs[v], v ? C_WARM_A : C_TEAL_A);
        if(th.square) lv_obj_set_pos(col, S(136), S(64));
        else lv_obj_set_pos(col, 0, oy + d + S(8));
        lv_obj_set_hidden(col, v != variant[LAB_ORB]);
        orb_tags[v] = col;
    }

    orb_last_ms = lv_tick_get();
    pr->anim[0] = loop_anim(lab_orb, exec_orb, 0, 1000, 1000, false, lv_anim_path_linear);
    pr->anim[1] = loop_anim(orb_live, exec_orb_live, 0, 1000, 1000, false, lv_anim_path_linear);
}

static void orb_show(int32_t v)
{
    if(!lab_orb) return;
    lv_obj_set_hidden(orb_obj(lab_orb), v != 0);
    lv_obj_set_hidden(orb_live, v != 1);
    for(int i = 0; i < 2; i++) lv_obj_set_hidden(orb_tags[i], v != i);
}

#endif /* UI_ORB */

/* ---- header ---- */

static void motion_cb(lv_event_t * e)
{
    scr_lab_set_motion(!motion);
}

/* The chip says what it does in both states: filled "Motion on", glass "Motion off". */
static void motion_show(void)
{
    lv_obj_set_state(motion_chip, LV_STATE_CHECKED, motion);
    lv_label_set_text(motion_label, motion ? "Motion on" : "Motion off");
}

/* Glass keeps the crop baked for its boot size (R3): one fixed width that fits both labels. */
static void motion_chip_fix_width(void)
{
    int32_t w = 0;
    for(int i = 0; i < 2; i++) {
        lv_label_set_text(motion_label, i ? "Motion off" : "Motion on");
        lv_obj_update_layout(motion_chip);
        w = LV_MAX(w, lv_obj_get_width(motion_chip));
    }
    lv_obj_set_width(motion_chip, w);
}

static void header_create(lv_obj_t * screen)
{
    lv_obj_t * title = theme_label(screen, th.title, C_TEXT, "Effects lab");
    lv_obj_set_pos(title, S(T_HDR_TITLE_X), S(th.square ? T_HDR_TITLE_Y : 72));
    if(th.square) {   /* portrait: the legend under the tiles */
        lv_obj_t * sub = theme_label(screen, th.small, C_DIM, "Tap a tile \xc2\xb7 compare P4 ms in the HUD");
        lv_obj_set_pos(sub, S(T_HDR_TITLE_X + 2), S(T_HDR_SUB_Y));
    }

    motion_chip = theme_plain(screen);
    cache_glass_apply(motion_chip, LV_RADIUS_CIRCLE);
    lv_obj_add_style(motion_chip, &th.st_chip, 0);
    lv_obj_add_style(motion_chip, &th.st_chip_on, LV_STATE_CHECKED);
    lv_obj_set_size(motion_chip, LV_SIZE_CONTENT, S(th.square ? T_HDR_BTN : 52));
    lv_obj_set_style_pad_ver(motion_chip, 0, 0);
    lv_obj_set_clickable(motion_chip, true);
    motion_label = lv_label_create(motion_chip);
    lv_obj_center(motion_label);
    motion_chip_fix_width();
    lv_obj_align(motion_chip, LV_ALIGN_TOP_RIGHT, -(th.w - S(688)), S(th.square ? T_HDR_BTN_Y : 64));
    motion_show();
    lv_obj_add_event_cb(motion_chip, motion_cb, LV_EVENT_CLICKED, NULL);
}

static void legend_row(lv_obj_t * parent, bool dot, const char * text)
{
    lv_obj_t * row = theme_plain(parent);
    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_clickable(row, false);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(row, S(14), 0);
    lv_obj_t * mark_dot = plain(row, 0, 0, S(10), S(10));
    lv_obj_set_style_margin_top(mark_dot, S(9), 0);
    lv_obj_set_style_radius(mark_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(mark_dot, dot ? C_WARM_B : C_TEXT, 0);
    lv_obj_set_style_bg_opa(mark_dot, dot ? LV_OPA_COVER : 120, 0);
    lv_obj_t * l = theme_label(row, th.small, C_DIM, text);
    lv_obj_set_flex_grow(l, 1);
}

/* Portrait only, in the space under the tiles (above the page dots keep-out). */
static void legend_create(lv_obj_t * screen)
{
    lv_obj_t * box = plain(screen, S(48), S(1004), th.w - 2 * S(48), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, S(16), 0);
    legend_row(box, false,
               "Tap a tile to focus it. Only the focused probe animates, so the HUD shows its P4 frame time.");
    legend_row(box, true,
               "Not for product: live blur and drop shadow exist only on this page, for comparison.");
}

void scr_lab_create(lv_obj_t * screen)
{
    seg_styles_init();
    header_create(screen);
    for(int p = 0; p < LAB_PROBE_COUNT; p++) tile_create(screen, (lab_probe_t)p);
    glass_create();
    shadow_create();
    banding_create();
    rotate_create();
    kerning_create();
#if UI_ORB
    orb_probe_create();
#endif
    if(!th.square) legend_create(screen);
    nav_set_live_cb(NAV_LAB, live_cb);
}

void scr_lab_focus(lab_probe_t probe)
{
    if(probe >= LAB_PROBE_COUNT || probe == focus) return;
    lab_probe_t old = focus;
    mark(probes[old].tile);
    mark(probes[probe].tile);
    focus = probe;
    tile_focus_style(old, false);
    tile_focus_style(probe, true);
#if UI_ORB
    if(lab_orb && (old == LAB_ORB || probe == LAB_ORB)) {   /* the orb's base snapshot holds the tile's background */
        orb_backdrop_changed(lab_orb);
        lv_obj_invalidate(orb_obj(lab_orb));
    }
#endif
    sync();
    mark(probes[old].tile);
    mark(probes[probe].tile);
}

void scr_lab_set_variant(lab_probe_t probe, int32_t v)
{
    if(probe >= LAB_PROBE_COUNT) return;
    v = v ? 1 : 0;
    if(variant[probe] == v) return;
    probe_t * pr = &probes[probe];
    mark(pr->tile);
    variant[probe] = v;
    for(int32_t i = 0; i < 2; i++) lv_obj_set_state(pr->segs[i], LV_STATE_CHECKED, i == v);
    if(probe == LAB_GLASS) {
        lv_obj_set_hidden(glass_cards[0], v != 0);
        lv_obj_set_hidden(glass_cards[1], v != 1);
    }
#if UI_ORB
    if(probe == LAB_ORB) orb_show(v);
    nav_set_whole(NAV_LAB, variant[LAB_GLASS] == 1 || variant[LAB_ORB] == 1);   /* live blur: no row chunks */
#else
    nav_set_whole(NAV_LAB, variant[LAB_GLASS] == 1);
#endif
    if(probe == LAB_SHADOW) shadow_show(v);
    variant_show(probe);
    sync();
    mark(pr->tile);
}

int32_t scr_lab_variant(lab_probe_t probe)
{
    return probe < LAB_PROBE_COUNT ? variant[probe] : 0;
}

void scr_lab_set_motion(bool on)
{
    if(on == motion) return;
    mark(motion_chip);
    motion = on;
    motion_show();
    sync();
    mark(motion_chip);
}

#endif /* UI_LAB */
