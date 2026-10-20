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
 * The room picker (HA_SPEC 8): a glass card on nav's overlay with the house's areas in a 2 x 8 grid (name, cards,
 * lights on), the shown room checked and the panel's own room marked with a house. Opened from the Home header it only
 * changes the view (back to the panel's room after 10 min without a touch, model.c); from the Settings Room row it sets
 * the panel's room.
 *
 * P4 techniques, the voice sheet's: the card is a cached glass crop with its dim and tint baked at boot
 * (cache_glass_bake_face: a frame of it is one opaque blit; an opaque panel on a board without the PSRAM for it); its
 * content hides while it moves and each frame redraws only the card's middle band, its corner bands and the strip it
 * uncovered; the shade over the page appears once the card rests, a band per frame. A full-screen catcher under the
 * card takes every press (a tap outside closes it); any page change drops it at once (nav's leave callback).
 */
#include "ui.h"
#include "src/core/lv_obj_draw_private.h"

#define CARD_X      24
#define CARD_W      672
#define CARD_H      680
#define CARD_R      44
#define CARD_DIM    140      /* C_BG over its glass, for the text */
#define CARD_FILL   0x161b26 /* the opaque card */
#define TITLE_X     32
#define TITLE_Y     30
#define CLOSE_D     56
#define GRID_X      20
#define GRID_Y      100
#define ROW_W       312
#define ROW_H       64
#define ROW_GAP     8
#define ROW_R       18
#define NAME_W      224      /* every real area name fits ("Second Bathroom") */
#define SHADE_OPA   110
#define SHADE_STEPS 4
#define CLOSE_AFTER 160      /* ms between a choice and the fall: Home rebuilds under the card first */
#define CLOSE_WAIT  1000     /* the fall waits at most this long for Home's new room */
/* -DPICKER_SLIDE_MS=0: the card appears and goes in place (the fallback if the slide misses 20 ms a frame). */
#ifndef PICKER_SLIDE_MS
#define PICKER_SLIDE_MS 520
#endif

static lv_obj_t * catcher;
static lv_obj_t * shade;
static lv_obj_t * card;
static lv_obj_t * title;
static lv_obj_t * close_btn;
static lv_obj_t * grid;
static lv_obj_t * rows[MODEL_AREAS_MAX];
static int rows_n;
static bool glass = true;
static bool shown;           /* rising or resting */
static bool set_mode;        /* the Settings row opened it: a choice sets the panel's room */
static int32_t prog;         /* 0 down .. 1000 resting */
static int32_t rest_y;
static int32_t off_y;
static lv_timer_t * shade_timer;
static lv_timer_t * watch_timer;
static lv_timer_t * close_timer;
static uint32_t close_at;

static lv_area_t draw_box(lv_obj_t * obj)
{
    lv_area_t a;
    lv_obj_update_layout(obj);
    lv_obj_get_coords(obj, &a);
    int32_t ext = lv_obj_get_ext_draw_size(obj);
    lv_area_increase(&a, ext, ext);
    return a;
}

/* The card's rows that are opaque edge to edge (inside its rounded corners). */
static lv_area_t card_middle(void)
{
    lv_area_t c;
    lv_obj_get_coords(card, &c);
    c.y1 += S(CARD_R) + 2;
    c.y2 -= S(CARD_R) + 2;
    return c;
}

/* The card to display row y: its middle band (LVGL starts that redraw at the card), its corner bands and what it
 * uncovered, reported apart so LVGL does not join them into one box with the page under the corners. */
static void card_move(int32_t y)
{
    lv_display_t * d = lv_obj_get_display(card);
    lv_area_t a, b;
    lv_obj_update_layout(card);
    lv_obj_get_coords(card, &a);
    lv_display_enable_invalidation(d, false);
    lv_obj_set_y(card, y);
    lv_obj_update_layout(card);
    lv_display_enable_invalidation(d, true);
    lv_obj_get_coords(card, &b);
    if(b.y1 == a.y1 || lv_obj_is_hidden(card)) return;
    lv_area_t m = card_middle();
    lv_area_t parts[5] = { m, { b.x1, b.y1, b.x2, m.y1 - 1 }, { b.x1, m.y2 + 1, b.x2, b.y2 },
                           { a.x1, a.y1, a.x2, LV_MIN(a.y2, b.y1 - 1) }, { a.x1, LV_MAX(a.y1, b.y2 + 1), a.x2, a.y2 } };
    for(int i = 0; i < 5; i++) {
        if(parts[i].y1 <= parts[i].y2) lv_obj_invalidate_area(i < 3 ? card : lv_obj_get_parent(card), &parts[i]);
    }
}

/* Around the card only (its corners and beside / above / below it): the shade changed, the card did not. */
static void invalidate_around(const lv_area_t * a)
{
    lv_obj_t * parent = lv_obj_get_parent(card);
    lv_area_t c, in;
    lv_obj_get_coords(card, &c);
    int32_t r = S(CARD_R) + 2;
    if(lv_obj_is_hidden(card)) {
        lv_obj_invalidate_area(parent, a);
        return;
    }
    lv_area_t parts[8] = { { a->x1, a->y1, a->x2, c.y1 - 1 }, { a->x1, c.y2 + 1, a->x2, a->y2 },
                           { a->x1, c.y1, c.x1 - 1, c.y2 }, { c.x2 + 1, c.y1, a->x2, c.y2 },
                           { c.x1, c.y1, c.x1 + r - 1, c.y1 + r - 1 }, { c.x2 - r + 1, c.y1, c.x2, c.y1 + r - 1 },
                           { c.x1, c.y2 - r + 1, c.x1 + r - 1, c.y2 }, { c.x2 - r + 1, c.y2 - r + 1, c.x2, c.y2 } };
    for(int i = 0; i < 8; i++) {
        if(theme_area_intersect(&in, &parts[i], a)) lv_obj_invalidate_area(parent, &in);
    }
}

static lv_area_t shade_place(int32_t y)
{
    lv_display_t * d = lv_obj_get_display(shade);
    lv_display_enable_invalidation(d, false);
    lv_obj_set_pos(shade, 0, y);
    lv_obj_set_size(shade, th.w, th.h - y);
    lv_area_t a = draw_box(shade);
    lv_display_enable_invalidation(d, true);
    return a;
}

/* The page dims once the card rests: around the card first, then a band above it per frame. */
static void shade_timer_cb(lv_timer_t * t)
{
    if(lv_obj_is_hidden(shade)) {
        lv_display_t * d = lv_obj_get_display(shade);
        lv_display_enable_invalidation(d, false);
        lv_obj_set_hidden(shade, false);
        lv_display_enable_invalidation(d, true);
        lv_area_t a = shade_place(rest_y);
        invalidate_around(&a);
        return;
    }
    int32_t y = lv_obj_get_y(shade), step = (rest_y + SHADE_STEPS - 1) / SHADE_STEPS;
    lv_area_t a = shade_place(LV_MAX(0, y - LV_MAX(1, step)));
    a.y2 = a.y1 + y - lv_obj_get_y(shade) - 1;
    if(a.y2 >= a.y1) lv_obj_invalidate_area(shade, &a);
    if(lv_obj_get_y(shade) > 0) return;
    lv_timer_pause(t);
}

static void shade_show(bool on)
{
    lv_timer_pause(shade_timer);
    if(on) {
        lv_timer_reset(shade_timer);
        lv_timer_resume(shade_timer);
        return;
    }
    if(lv_obj_is_hidden(shade)) return;
    lv_display_t * d = lv_obj_get_display(shade);
    lv_display_enable_invalidation(d, false);
    lv_obj_set_hidden(shade, true);
    lv_display_enable_invalidation(d, true);
    lv_area_t a = draw_box(shade);
    invalidate_around(&a);
}

static void content_show(bool on)
{
    lv_obj_set_hidden(title, !on);
    lv_obj_set_hidden(close_btn, !on);
    lv_obj_set_hidden(grid, !on);
}

static void exec_cb(void * var, int32_t v)
{
    prog = v;
    card_move(off_y - (off_y - rest_y) * v / 1000);
}

/* Down at once. */
static void drop(void)
{
    spring_stop(&prog);
    shown = false;
    if(close_timer) {
        lv_timer_delete(close_timer);
        close_timer = NULL;
    }
    lv_timer_pause(watch_timer);
    lv_obj_set_clickable(catcher, false);
    shade_show(false);
    content_show(false);
    lv_obj_set_hidden(card, true);
    prog = 0;
    lv_obj_set_y(card, off_y);
}

static void ready_cb(void * var)
{
    if(shown) {
        content_show(true);
        shade_show(true);
    }
    else drop();
}

/* ---- rows ---- */

/* The card falls once Home shows the chosen room (its rebuild composes under the card), at most CLOSE_WAIT later. */
static void close_timer_cb(lv_timer_t * t)
{
    if(!scr_home_ready() && lv_tick_elaps(close_at) < CLOSE_WAIT) return;
    lv_timer_delete(t);
    close_timer = NULL;
    room_picker_close(true);
}

static void row_cb(lv_event_t * e)
{
    if(!shown || spring_running(&prog)) return;
    int a = (int)(intptr_t)lv_event_get_user_data(e);
    for(int i = 0; i < rows_n; i++) lv_obj_set_state(rows[i], LV_STATE_CHECKED, i == a);
    if(set_mode) model_set_default_room(a);
    else model_show_room(a);
    if(!close_timer) {
        close_at = lv_tick_get();
        close_timer = lv_timer_create(close_timer_cb, CLOSE_AFTER, NULL);
    }
}

static lv_obj_t * row_label(lv_obj_t * row, const lv_font_t * font, lv_color_t c, const char * text)
{
    lv_obj_t * l = theme_label(row, font, c, text);
    lv_obj_set_style_text_color(l, C_DARK_TEXT, LV_STATE_CHECKED);
    return l;
}

/* name (dots at NAME_W), then a warm dot and "2 on" while lights are on, then the card count. */
static lv_obj_t * row_create(int a, bool current)
{
    lv_obj_t * row = theme_plain(grid);
    lv_obj_set_size(row, S(ROW_W), S(ROW_H));
    lv_obj_set_style_radius(row, S(ROW_R), 0);
    lv_obj_set_style_bg_color(row, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(row, 22, 0);
    lv_obj_set_style_bg_opa(row, 48, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_CHECKED);
    lv_obj_set_style_pad_hor(row, S(18), 0);
    lv_obj_set_style_pad_column(row, S(8), 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_clickable(row, true);
    lv_obj_add_event_cb(row, row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)a);
    if(current) lv_obj_set_state(row, LV_STATE_CHECKED, true);

    if(a == model_default_room()) theme_icon(row, ICON_HOME, S(20), current ? C_DARK_TEXT : C_TEXT);
    lv_obj_t * name = row_label(row, th.body, C_TEXT, model_area_name(a));
    lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(name, 1);
    lv_obj_set_flex_grow(name, 1);
    lv_obj_set_style_max_width(name, S(NAME_W), 0);

    int on = model_room_lights_on(a);
    if(on) {
        lv_obj_t * dot = theme_plain(row);
        lv_obj_set_clickable(dot, false);
        lv_obj_set_size(dot, S(8), S(8));
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, C_WARM_A, 0);
        lv_obj_set_style_bg_color(dot, C_WARM_B, LV_STATE_CHECKED);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        if(current) lv_obj_set_state(dot, LV_STATE_CHECKED, true);
        char buf[16];
        lv_snprintf(buf, sizeof(buf), "%d on", on);
        lv_obj_t * l = row_label(row, th.small, C_WARM_A, buf);
        if(current) lv_obj_set_state(l, LV_STATE_CHECKED, true);
    }
    char buf[8];
    lv_snprintf(buf, sizeof(buf), "%d", model_room_cards(a, NULL, 0));
    lv_obj_t * n = row_label(row, th.small, C_DIM, buf);
    lv_obj_set_style_margin_left(n, S(4), 0);
    if(current) {
        lv_obj_set_state(name, LV_STATE_CHECKED, true);
        lv_obj_set_state(n, LV_STATE_CHECKED, true);
    }
    return row;
}

/* Counts as they are now (no live updates while it is up). */
static void rows_build(void)
{
    lv_obj_clean(grid);
    rows_n = LV_MIN(model_area_count(), MODEL_AREAS_MAX);
    int shown_room = set_mode ? model_default_room() : lv_subject_get_int(model_room);
    for(int i = 0; i < rows_n; i++) rows[i] = row_create(i, i == shown_room);
    lv_obj_set_scrollable(grid, rows_n > 16);
    lv_obj_scroll_to_y(grid, 0, LV_ANIM_OFF);
    lv_label_set_text(title, set_mode ? "This panel\xe2\x80\x99s room" : "Rooms");
}

/* ---- events ---- */

static void catcher_cb(lv_event_t * e)
{
    room_picker_close(true);
}

static void close_cb(lv_event_t * e)
{
    room_picker_close(true);
}

static void leave_cb(void)
{
    if(shown || prog) drop();
}

/* The voice sheet rising closes the picker. */
static void watch_cb(lv_timer_t * t)
{
    if(assist_sheet_shown()) drop();
}

/* ---- API ---- */

void room_picker_set_glass(bool on)
{
    glass = on;
}

bool room_picker_create(void)
{
    if(card) return true;
    lv_obj_t * parent = nav_overlay();
    rest_y = th.square ? S(20) : th.h - S(20 + CARD_H);
    off_y = th.h;
    catcher = theme_plain(parent);
    lv_obj_set_size(catcher, th.w, th.h);
    lv_obj_set_clickable(catcher, false);
    lv_obj_add_event_cb(catcher, catcher_cb, LV_EVENT_CLICKED, NULL);
    nav_claim_drag(catcher);
    shade = theme_plain(catcher);
    lv_obj_set_clickable(shade, false);
    lv_obj_set_style_bg_color(shade, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(shade, SHADE_OPA, 0);
    lv_obj_set_hidden(shade, true);
    shade_timer = lv_timer_create(shade_timer_cb, 16, NULL);
    lv_timer_pause(shade_timer);
    watch_timer = lv_timer_create(watch_cb, 100, NULL);
    lv_timer_pause(watch_timer);

    lv_area_t a = { S(CARD_X), rest_y, S(CARD_X + CARD_W) - 1, rest_y + S(CARD_H) - 1 };
    if(glass) {
        card = cache_glass_panel(parent, &a, S(CARD_R));
        cache_glass_set_dim(card, CARD_DIM);
        cache_glass_bake_face(card);
    }
    else {
        card = theme_plain(parent);
        lv_obj_set_pos(card, a.x1, a.y1);
        lv_obj_set_size(card, lv_area_get_width(&a), lv_area_get_height(&a));
        lv_obj_set_style_radius(card, S(CARD_R), 0);
        lv_obj_set_style_bg_color(card, lv_color_hex(CARD_FILL), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(card, lv_color_white(), 0);
        lv_obj_set_style_border_opa(card, T_GLASS_BORDER_OPA, 0);
        lv_obj_set_style_border_width(card, 1, 0);
    }
    lv_obj_set_hidden(card, true);
    lv_obj_set_clickable(card, true);   /* presses between the rows stay on the card */
    nav_claim_drag(card);

    title = theme_label(card, th.title, C_TEXT, "Rooms");
    lv_obj_set_pos(title, S(TITLE_X), S(TITLE_Y));
    close_btn = theme_plain(card);
    lv_obj_set_size(close_btn, S(CLOSE_D), S(CLOSE_D));
    lv_obj_set_pos(close_btn, S(CARD_W - 20 - CLOSE_D), S(TITLE_Y - 6));
    lv_obj_set_style_radius(close_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(close_btn, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(close_btn, 30, 0);
    lv_obj_set_style_bg_opa(close_btn, 60, LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(close_btn, S(12));
    lv_obj_add_event_cb(close_btn, close_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_center(theme_icon(close_btn, ICON_CHEVRON_DOWN, S(28), C_TEXT));
    grid = theme_plain(card);
    lv_obj_set_pos(grid, S(GRID_X), S(GRID_Y));
    lv_obj_set_size(grid, S(2 * ROW_W + ROW_GAP), S(8 * ROW_H + 7 * ROW_GAP));
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(grid, S(ROW_GAP), 0);
    lv_obj_set_style_pad_column(grid, S(ROW_GAP), 0);
    lv_obj_set_scroll_dir(grid, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(grid, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_clickable(grid, false);
    content_show(false);
    /* the row icons, rasterised now (R6) */
    cache_icon(ICON_HOME, S(20), C_TEXT);
    cache_icon(ICON_HOME, S(20), C_DARK_TEXT);
    lv_obj_set_y(card, off_y);
    lv_obj_set_pos(card, S(CARD_X), rest_y);   /* the crop is baked at the resting place */
    nav_add_leave_cb(leave_cb);
    return true;
}

void room_picker_open(bool set_default)
{
    if(!card || shown || model_area_count() < 2 || nav_busy()) return;
    assist_hide(false);
    set_mode = set_default;
    rows_build();
    shown = true;
    lv_obj_set_clickable(catcher, true);
    content_show(false);
    lv_obj_set_y(card, off_y);
    lv_obj_set_hidden(card, false);
    lv_timer_resume(watch_timer);
    if(!PICKER_SLIDE_MS) {
        exec_cb(&prog, 1000);
        ready_cb(&prog);
        return;
    }
    spring_start_ex(&prog, exec_cb, prog, 1000, 0.0f, &SPRING_SHEET, ready_cb);
}

void room_picker_close(bool anim)
{
    if(!shown) {
        if(!anim && prog) drop();
        return;
    }
    shown = false;
    lv_timer_pause(watch_timer);
    lv_obj_set_clickable(catcher, false);
    shade_show(false);
    content_show(false);
    if(!anim || !PICKER_SLIDE_MS) {
        drop();
        return;
    }
    spring_start_ex(&prog, exec_cb, prog, 0, 0.0f, &SPRING_SHEET, ready_cb);
}

bool room_picker_shown(void)
{
    return shown;
}

bool room_picker_moving(void)
{
    return spring_running(&prog) || (shade_timer && !lv_timer_get_paused(shade_timer));
}

bool room_picker_row_area(int a, lv_area_t * out)
{
    if(!shown || a < 0 || a >= rows_n) return false;
    lv_obj_update_layout(rows[a]);
    lv_obj_get_coords(rows[a], out);
    return true;
}

lv_area_t room_picker_card_area(void)
{
    lv_area_t a = { 0 };
    if(card && !lv_obj_is_hidden(card)) lv_obj_get_coords(card, &a);
    return a;
}

void room_picker_scroll_to(int32_t y, bool anim)
{
    if(grid) lv_obj_scroll_to_y(grid, y, anim ? LV_ANIM_ON : LV_ANIM_OFF);
}
