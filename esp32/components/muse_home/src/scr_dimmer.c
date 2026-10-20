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
 * Dimmer (SPEC 7.2): frosted glass pill with a warm "dim-to-warm" fill, big Inter numerals,
 * spring snap to the nearest 5 % on release, glass back and power buttons.
 *
 * P4 techniques: the pill is blurred-wallpaper glass (R3). The fill is drawn by the pill itself
 * as one rounded rect clipped to the level, so no corner-clipping layers (R9). Its gradient is
 * anchored to the pill, so a level change only redraws the band between the old and new top
 * edge. RGB888 draws the vertical gradient live (R5); RGB565 blits a gradient pre-dithered
 * once at create (R1). The power button glow is the screen's one live box_shadow (R4); its warm face is
 * a live gradient at RGB888 and a pre-dithered strip at RGB565 (R1).
 *
 * Root page 1 (NAV5_SPEC 8.2, 7.3): the pill owns vertical drags only, so a horizontal drag anywhere swipes
 * the page. The level follows the finger once nav has classified the drag as vertical; a tap sets it on release.
 *
 * Kinds (HA_SPEC 7.2): a light (brightness), a fan (speed) or a cover (position; the power button opens or closes it,
 * stops it while it moves). A light with a colour temperature gets a horizontal track (a warm-to-cool strip baked once,
 * a white knob with a hairline and no shadow: the power glow stays the page's one live shadow); its request goes on
 * release. The selection observes only its own entity; a room change selects that room's first dimmable entity.
 * Without one the page says so and the pill and the power button do nothing; an unavailable entity is shown dimmed.
 */
#include "ui.h"

/* Pill geometry (design px): portrait 230,360 260x660; square 456,36 232x620 (right column: top on the header
 * controls, right edge on the 32 px margin, bottom level with the power button). */
#define PILL_X      pill_x
#define PILL_Y      pill_y
#define PILL_W      pill_w
#define PILL_H      pill_h
#define PILL_R      64
#define PILL_ICON   48
#define PILL_ICON_Y 40
#define OFF_OPA     56
#define POWER_D     112
#define CT_H        10    /* colour temperature track */
#define CT_KNOB     32

static int32_t pill_x = 230, pill_y = 360, pill_w = 260, pill_h = 660;
static entity_t * cur;
static lv_obj_t * lbl_name;
static lv_obj_t * lbl_state;
static lv_obj_t * lbl_value;
static lv_obj_t * lbl_pct;
static lv_obj_t * pill;
static lv_obj_t * pill_icon;
static lv_obj_t * power_btn;
static lv_draw_buf_t * fill_img;  /* RGB565 only: pre-dithered fill gradient */
static int32_t shown = -1;        /* level on screen (0..100), also the spring var */
static int32_t aim;               /* level the running spring heads to */
static int32_t last_text = -1;
static int32_t drag_level;
static uint32_t drag_tick;
static float drag_v;
static int32_t press_y;
static int32_t press_level;
static bool engaged;               /* the current pill touch is a vertical drag (nav gave it up) */
static lv_observer_t * obs[6];     /* on the selected entity only */
static uint32_t sel_rev;           /* model revision of the selection */
static char sel_id[HA_ID_MAX];     /* its id: a catalogue change rewrites the slots */
static int32_t sel_room = INT32_MIN;
static lv_obj_t * ct_row;          /* colour temperature: label, track, knob */
static lv_obj_t * ct_lbl;
static lv_obj_t * ct_track;
static lv_obj_t * ct_knob;
static lv_draw_buf_t * ct_strip;
static int32_t ct_shown = -1;      /* K under the knob */
static bool ct_dragging;

static const uint8_t bayer8[8][8] = {
    { 0, 48, 12, 60, 3, 51, 15, 63 }, { 32, 16, 44, 28, 35, 19, 47, 31 },
    { 8, 56, 4, 52, 11, 59, 7, 55 },  { 40, 24, 36, 20, 43, 27, 39, 23 },
    { 2, 50, 14, 62, 1, 49, 13, 61 }, { 34, 18, 46, 30, 33, 17, 45, 29 },
    { 10, 58, 6, 54, 9, 57, 5, 53 },  { 42, 26, 38, 22, 41, 25, 37, 21 },
};

static bool usable(void)
{
    return cur && lv_subject_get_int(cur->avail) != MODEL_UNAVAILABLE;
}

static bool is_on(void)
{
    return usable() && lv_subject_get_int(cur->on);
}

static int32_t fill_px(int32_t level)
{
    return lv_obj_get_height(pill) * LV_CLAMP(0, level, 100) / 100;
}

static icon_t kind_icon(void)
{
    return cur && cur->kind == ENT_FAN ? ICON_FAN : cur && cur->kind == ENT_COVER ? ICON_BLINDS : ICON_BULB;
}

/* Dark icon once the fill reaches the icon centre (iOS style), white over glass. */
static void pill_icon_refresh(void)
{
    static int32_t key = -1;
    bool covered = is_on() && fill_px(shown) >= S(PILL_ICON_Y + PILL_ICON / 2);
    int32_t k = kind_icon() * 3 + (usable() ? covered : 2);
    if(k == key) return;
    key = k;
    nav_mark_dirty(NAV_DIMMER, pill_icon);   /* same box for every icon */
    theme_icon_set(pill_icon, kind_icon(), S(PILL_ICON), !usable() ? C_DIM : covered ? C_DARK_TEXT : C_TEXT);
}

/* Redraws only the rows between the old and the new top edge of the fill. */
static void fill_invalidate(int32_t from, int32_t to)
{
    lv_area_t a;
    lv_obj_get_coords(pill, &a);
    int32_t y_from = a.y2 + 1 - fill_px(from);
    int32_t y_to = a.y2 + 1 - fill_px(to);
    a.y1 = LV_MAX(a.y1, LV_MIN(y_from, y_to) - 1);
    a.y2 = LV_MIN(a.y2, LV_MAX(y_from, y_to) + 1);
    lv_obj_invalidate_area(pill, &a);
}

static void show_level(void * var, int32_t level)
{
    level = LV_CLAMP(0, level, 100);
    if(level == shown) return;
    int32_t old = shown < 0 ? 0 : shown;
    shown = level;
    fill_invalidate(old, level);
    nav_mark_dirty(NAV_DIMMER, pill);
    pill_icon_refresh();
    if(level != last_text) {
        last_text = level;
        nav_mark_dirty(NAV_DIMMER, lv_obj_get_parent(lbl_value));
        lv_label_set_text_fmt(lbl_value, "%d", (int)level);
        nav_mark_dirty(NAV_DIMMER, lv_obj_get_parent(lbl_value));
    }
}

static void fill_draw_cb(lv_event_t * e)
{
    if(!cur || shown <= 0) return;
    lv_layer_t * layer = lv_event_get_layer(e);
    lv_area_t coords;
    lv_area_t clip;
    lv_obj_get_coords(pill, &coords);
    lv_area_t band = coords;
    band.y1 = coords.y2 + 1 - fill_px(shown);
    if(!theme_area_intersect(&clip, &layer->_clip_area, &band)) return;

    lv_area_t saved = layer->_clip_area;
    layer->_clip_area = clip;
    if(fill_img && is_on()) {
        lv_draw_image_dsc_t d;
        lv_draw_image_dsc_init(&d);
        d.src = fill_img;
        d.image_area = coords;
        d.clip_radius = S(PILL_R);
        lv_draw_image(layer, &d, &coords);
    }
    else {
        lv_draw_fill_dsc_t d;
        lv_draw_fill_dsc_init(&d);
        if(is_on()) d.grad = th.grad_fill_v;
        else d.color = lv_color_white();
        d.opa = is_on() ? LV_OPA_COVER : OFF_OPA;
        d.radius = S(PILL_R);
        lv_draw_fill(layer, &d, &coords);
    }
    layer->_clip_area = saved;
}

/* R1: RGB565 cannot hold a tall warm gradient without banding, so bake it once with an
 * 8x8 ordered dither, interpolating the same opaque stops as th.grad_fill_v. */
static void fill_bake_rgb565(void)
{
    int32_t w = S(PILL_W);
    int32_t h = S(PILL_H);
    fill_img = cache_buf_new(w, h, LV_COLOR_FORMAT_RGB565);

    const lv_grad_dsc_t * g = &th.grad_fill_v;
    int32_t last = g->stops_count - 1;
    for(int32_t y = 0; y < h; y++) {
        float t = (float)y * 255.0f / (float)(h - 1);
        int32_t i = 0;
        while(i < last - 1 && t > g->stops[i + 1].frac) i++;
        float span = (float)(g->stops[i + 1].frac - g->stops[i].frac);
        float k = span > 0 ? LV_CLAMP(0.0f, (t - g->stops[i].frac) / span, 1.0f) : 0.0f;
        lv_color_t c0 = g->stops[i].color;
        lv_color_t c1 = g->stops[i + 1].color;
        float r = c0.red + (c1.red - c0.red) * k;
        float gr = c0.green + (c1.green - c0.green) * k;
        float b = c0.blue + (c1.blue - c0.blue) * k;
        uint16_t * row = (uint16_t *)(fill_img->data + (uint32_t)y * fill_img->header.stride);
        for(int32_t x = 0; x < w; x++) {
            float d = (bayer8[y & 7][x & 7] + 0.5f) / 64.0f;
            uint32_t r5 = (uint32_t)LV_MIN(31.0f, r * 31.0f / 255.0f + d);
            uint32_t g6 = (uint32_t)LV_MIN(63.0f, gr * 63.0f / 255.0f + d);
            uint32_t b5 = (uint32_t)LV_MIN(31.0f, b * 31.0f / 255.0f + d);
            row[x] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
        }
    }
}

/* Header labels and the power button: their boxes are reported before and after (nav_mark_dirty). */
static void refresh_mark(void)
{
    nav_mark_dirty(NAV_DIMMER, lbl_name);
    nav_mark_dirty(NAV_DIMMER, lbl_state);
    nav_mark_dirty(NAV_DIMMER, power_btn);
    nav_mark_dirty(NAV_DIMMER, lv_obj_get_parent(lbl_value));
}

/* The state line: a note (2 s), unavailable, a cover's movement, else on / off. */
static void state_text(char * buf, size_t len)
{
    int32_t note = lv_subject_get_int(cur->note);
    int32_t moving = lv_subject_get_int(cur->moving);
    if(note != MODEL_NOTE_NONE) lv_snprintf(buf, len, "%s", note == MODEL_NOTE_OFFLINE ? "Offline" :
                                            note == MODEL_NOTE_FAILED ? "Didn\u2019t respond" : "Not responding");
    else if(!usable()) lv_snprintf(buf, len, "Unavailable");
    else if(cur->kind == ENT_COVER) lv_snprintf(buf, len, "%s", moving > 0 ? "Opening\u2026" : moving < 0 ? "Closing\u2026" :
                                                is_on() ? "Open" : "Closed");
    else lv_snprintf(buf, len, "%s", is_on() ? "On" : "Off");
}

static void ct_refresh(void);

/* No dimmable entity in the room: the page says so, the pill and the power button do nothing. */
static void refresh_empty(void)
{
    char buf[64];
    refresh_mark();
    lv_snprintf(buf, sizeof(buf), "No dimmable lights in %s", model_area_name(lv_subject_get_int(model_room)));
    lv_label_set_text(lbl_name, "Dimmer");
    lv_label_set_text(lbl_state, buf);
    lv_obj_set_style_text_opa(lbl_value, 110, 0);
    lv_obj_set_style_text_opa(lbl_pct, 110, 0);
    if(lv_obj_has_state(power_btn, LV_STATE_CHECKED)) {
        lv_obj_set_state(power_btn, LV_STATE_CHECKED, false);
        theme_icon_set(lv_obj_get_child(power_btn, 0), ICON_POWER, S(44), C_TEXT);
        fill_invalidate(0, shown);
        nav_mark_dirty(NAV_DIMMER, pill);
    }
    pill_icon_refresh();
    ct_refresh();
    refresh_mark();
}

static void refresh(void)
{
    if(!cur) {
        refresh_empty();
        return;
    }
    bool on = is_on();
    char st[48];
    state_text(st, sizeof(st));
    refresh_mark();
    lv_label_set_text(lbl_name, cur->name);
    lv_label_set_text(lbl_state, st);
    lv_obj_set_style_text_opa(lbl_value, on ? LV_OPA_COVER : 110, 0);
    lv_obj_set_style_text_opa(lbl_pct, on ? LV_OPA_COVER : 110, 0);
    if(lv_obj_has_state(power_btn, LV_STATE_CHECKED) != on) {
        lv_obj_set_state(power_btn, LV_STATE_CHECKED, on);
        theme_icon_set(lv_obj_get_child(power_btn, 0), ICON_POWER, S(44), on ? C_DARK_TEXT : C_TEXT);
        fill_invalidate(0, shown);
        nav_mark_dirty(NAV_DIMMER, pill);
    }
    pill_icon_refresh();
    ct_refresh();
    refresh_mark();
}

static void level_observer_cb(lv_observer_t * observer, lv_subject_t * subject)
{
    if(!cur || subject != cur->level) return;
    int32_t v = lv_subject_get_int(subject);
    if(v != aim && !lv_obj_has_state(pill, LV_STATE_PRESSED)) {
        aim = v;
        spring_start_ex(&shown, show_level, shown, v, 0.0f, &SPRING_SETTLE, NULL);
    }
}

static void on_observer_cb(lv_observer_t * observer, lv_subject_t * subject)
{
    if(cur) refresh();
}

/* ---- colour temperature ---- */

static int32_t ct_min(void)
{
    return cur && cur->ct_max > cur->ct_min ? cur->ct_min : 2000;
}

static int32_t ct_max(void)
{
    return cur && cur->ct_max > cur->ct_min ? cur->ct_max : 6500;
}

static void ct_place(int32_t k)
{
    int32_t w = lv_obj_get_width(ct_track);
    int32_t x = lv_obj_get_x(ct_track) + (LV_CLAMP(ct_min(), k, ct_max()) - ct_min()) * w / LV_MAX(1, ct_max() - ct_min());
    nav_mark_dirty(NAV_DIMMER, ct_knob);
    lv_obj_set_x(ct_knob, x - S(CT_KNOB) / 2);
    nav_mark_dirty(NAV_DIMMER, ct_knob);
}

static void ct_show(int32_t k)
{
    char buf[24];
    if(k < 0) lv_snprintf(buf, sizeof(buf), "Colour");
    else if(k == 0) lv_snprintf(buf, sizeof(buf), "Colour temperature");
    else lv_snprintf(buf, sizeof(buf), "%d K", (int)((k + 25) / 50 * 50));
    if(!lv_streq(lv_label_get_text(ct_lbl), buf)) {
        nav_mark_dirty(NAV_DIMMER, ct_lbl);
        lv_label_set_text(ct_lbl, buf);
        nav_mark_dirty(NAV_DIMMER, ct_lbl);
    }
    bool knob = k > 0;
    if(lv_obj_is_hidden(ct_knob) == knob) {
        nav_mark_dirty(NAV_DIMMER, ct_knob);
        lv_obj_set_hidden(ct_knob, !knob);
    }
    if(knob && k != ct_shown) ct_place(k);
    ct_shown = k;
}

/* The row shows for a light with a colour temperature; the knob follows the confirmed value unless held. */
static void ct_refresh(void)
{
    if(!ct_row) return;
    bool show = cur && cur->kind == ENT_LIGHT && (cur->flags & HA_F_CT);
    if(lv_obj_is_hidden(ct_row) == show) {
        nav_mark_dirty(NAV_DIMMER, ct_row);
        lv_obj_set_hidden(ct_row, !show);
    }
    if(!show || ct_dragging) return;
    ct_shown = -2;
    ct_show(lv_subject_get_int(cur->ct));
}

static int32_t ct_at_pointer(void)
{
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    lv_area_t a;
    lv_obj_get_coords(ct_track, &a);
    int32_t k = ct_min() + (p.x - a.x1) * (ct_max() - ct_min()) / LV_MAX(1, lv_area_get_width(&a));
    return LV_CLAMP(ct_min(), k, ct_max());
}

static void ct_event_cb(lv_event_t * e)
{
    if(!usable()) return;
    switch(lv_event_get_code(e)) {
        case LV_EVENT_PRESSED:
        case LV_EVENT_PRESSING:
            ct_dragging = true;
            lv_obj_set_hidden(ct_knob, false);
            ct_show(ct_at_pointer());
            break;
        case LV_EVENT_RELEASED:
            ct_dragging = false;
            model_set_ct(cur, (ct_shown + 25) / 50 * 50);
            break;
        case LV_EVENT_PRESS_LOST:
        case LV_EVENT_INDEV_RESET:
            ct_dragging = false;
            ct_refresh();
            break;
        default:
            break;
    }
}

/* Warm (2000 K) to cool (6500 K) across the track, R1 ordered dither at RGB565. */
static void ct_bake(int32_t w, int32_t h)
{
    static const uint32_t stops[3] = { 0xff9b3d, 0xfff1df, 0xcfe0ff };
    ct_strip = cache_buf_new(w, h, CACHE_CF_OPAQUE);
    for(int32_t x = 0; x < w; x++) {
        float t = (float)x / (float)LV_MAX(1, w - 1) * 2.0f;
        int i = t < 1.0f ? 0 : 1;
        float k = t - (float)i;
        lv_color_t a = lv_color_hex(stops[i]), b = lv_color_hex(stops[i + 1]);
        float r = a.red + (b.red - a.red) * k, g = a.green + (b.green - a.green) * k, bl = a.blue + (b.blue - a.blue) * k;
        for(int32_t y = 0; y < h; y++) {
            uint8_t * row = ct_strip->data + (uint32_t)y * ct_strip->header.stride;
#if SIM_DEPTH == 16
            float d = (bayer8[y & 7][x & 7] + 0.5f) / 64.0f;
            uint16_t v = (uint16_t)(((uint32_t)LV_MIN(31.0f, r * 31.0f / 255.0f + d) << 11) |
                                    ((uint32_t)LV_MIN(63.0f, g * 63.0f / 255.0f + d) << 5) |
                                    (uint32_t)LV_MIN(31.0f, bl * 31.0f / 255.0f + d));
            row[x * 2] = (uint8_t)v;
            row[x * 2 + 1] = (uint8_t)(v >> 8);
#else
            row[x * 3] = (uint8_t)(bl + 0.5f);
            row[x * 3 + 1] = (uint8_t)(g + 0.5f);
            row[x * 3 + 2] = (uint8_t)(r + 0.5f);
#endif
        }
    }
}

static void ct_draw_cb(lv_event_t * e)
{
    lv_area_t c;
    lv_obj_get_coords(ct_track, &c);
    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = ct_strip;
    d.image_area = c;
    d.clip_radius = S(CT_H) / 2;
    d.opa = usable() ? LV_OPA_COVER : 110;
    lv_draw_image(lv_event_get_layer(e), &d, &c);
}

/* Square: in the left column between the numerals and the power button; portrait: left of the power button. */
static void ct_create(lv_obj_t * screen)
{
    int32_t x = T_MARGIN, y = 424, w = 392;
    if(!th.square) {
        y = 1060;
        w = 240;
    }
    ct_row = theme_plain(screen);
    lv_obj_set_pos(ct_row, S(x), S(y));
    lv_obj_set_size(ct_row, S(w) + S(CT_KNOB), S(40) + S(CT_KNOB));
    lv_obj_set_clickable(ct_row, true);
    lv_obj_set_ext_click_area(ct_row, S(12));
    nav_claim_drag(ct_row);
    lv_obj_add_event_cb(ct_row, ct_event_cb, LV_EVENT_ALL, NULL);
    ct_lbl = theme_label(ct_row, th.small, C_DIM, "");
    lv_obj_set_pos(ct_lbl, 0, 0);
    ct_track = theme_plain(ct_row);
    lv_obj_set_clickable(ct_track, false);
    lv_obj_set_pos(ct_track, S(CT_KNOB) / 2, S(40) + (S(CT_KNOB) - S(CT_H)) / 2);
    lv_obj_set_size(ct_track, S(w), S(CT_H));
    lv_obj_add_event_cb(ct_track, ct_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    ct_bake(S(w), S(CT_H));
    ct_knob = theme_plain(ct_row);
    lv_obj_set_clickable(ct_knob, false);
    lv_obj_set_size(ct_knob, S(CT_KNOB), S(CT_KNOB));
    lv_obj_set_y(ct_knob, S(40));
    lv_obj_set_style_radius(ct_knob, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ct_knob, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(ct_knob, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(ct_knob, lv_color_black(), 0);
    lv_obj_set_style_border_opa(ct_knob, 50, 0);
    lv_obj_set_style_border_width(ct_knob, 1, 0);
    lv_obj_set_hidden(ct_row, true);
}

static int32_t pointer_y(void)
{
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    return p.y;
}

/* A tap sets the level where it lands. */
static int32_t level_at_pointer(void)
{
    lv_area_t a;
    lv_obj_get_coords(pill, &a);
    return LV_CLAMP(0, (a.y2 - pointer_y()) * 100 / lv_area_get_height(&a), 100);
}

/* A drag moves the level by the finger's travel since the press: no jump when nav hands the drag over
 * after its swipe slop. */
static int32_t level_from_drag(void)
{
    return LV_CLAMP(0, press_level + (press_y - pointer_y()) * 100 / lv_obj_get_height(pill), 100);
}

static void drag_track(int32_t level, bool first)
{
    uint32_t now = lv_tick_get();
    uint32_t dt = lv_tick_diff(now, drag_tick);
    if(first) drag_v = 0.0f;
    else if(dt > 0) drag_v = 0.6f * ((float)(level - drag_level) * 1000.0f / (float)dt) + 0.4f * drag_v;
    drag_level = level;
    drag_tick = now;
}

/* One request: the level (0 turns it off; a fan snaps to its speed steps). */
static void pill_release(void)
{
    float v = lv_tick_elaps(drag_tick) > 80 ? 0.0f : drag_v;
    aim = (shown + 2) / 5 * 5;
    if(cur->kind == ENT_FAN && cur->step > 0 && aim > 0) {
        int32_t steps = LV_MAX(1, (100 + cur->step / 2) / cur->step);
        aim = LV_CLAMP(1, (aim * steps + 50) / 100, steps) * 100 / steps;
    }
    spring_start_ex(&shown, show_level, shown, aim, v, &SPRING_SNAP, NULL);
    model_set_level(cur, aim);
}

static void pill_follow(int32_t level, bool first)
{
    drag_track(level, first);
    show_level(NULL, level);
}

/* A touch nav took for a page swipe applied nothing; only a spring stopped by the press resumes. */
static void pill_drop(void)
{
    engaged = false;
    if(shown != aim) spring_start_ex(&shown, show_level, shown, aim, 0.0f, &SPRING_SETTLE, NULL);
}

static void pill_event_cb(lv_event_t * e)
{
    if(!usable()) return;
    switch(lv_event_get_code(e)) {
        case LV_EVENT_PRESSED:
            spring_stop(&shown);
            engaged = false;
            press_y = pointer_y();
            press_level = shown;
            break;
        case LV_EVENT_PRESSING:
            if(!engaged && nav_drag_pending()) break;
            pill_follow(level_from_drag(), !engaged);
            engaged = true;
            break;
        case LV_EVENT_RELEASED:
            if(!engaged) pill_follow(level_at_pointer(), true);
            engaged = false;
            pill_release();
            break;
        case LV_EVENT_PRESS_LOST:
        case LV_EVENT_INDEV_RESET:
            if(engaged) {
                engaged = false;
                pill_release();
            }
            else pill_drop();
            break;
        default:
            break;
    }
}

static void power_cb(lv_event_t * e)
{
    if(cur) model_toggle(cur);   /* refused when unavailable (noted); a moving cover stops */
}

static void back_cb(lv_event_t * e)
{
    nav_goto(NAV_HOME, true);
}

static void button_style(lv_obj_t * btn)
{
    lv_obj_set_style_bg_opa(btn, 64, LV_STATE_PRESSED);
}

static lv_obj_t * pill_create(lv_obj_t * screen)
{
    lv_area_t area = { S(PILL_X), S(PILL_Y), S(PILL_X + PILL_W) - 1, S(PILL_Y + PILL_H) - 1 };
    lv_obj_t * obj = cache_glass_panel(screen, &area, S(PILL_R));
    lv_obj_set_clickable(obj, true);
    lv_obj_set_press_lock(obj, true);
    lv_obj_add_event_cb(obj, fill_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_add_event_cb(obj, pill_event_cb, LV_EVENT_ALL, NULL);
    nav_claim_drag_ver(obj);

    pill_icon = theme_icon(obj, ICON_BULB, S(PILL_ICON), C_TEXT);
    lv_obj_align(pill_icon, LV_ALIGN_BOTTOM_MID, 0, -S(PILL_ICON_Y));
    for(int i = 0; i < 3; i++) {
        icon_t icon = i == 2 ? ICON_BLINDS : i ? ICON_FAN : ICON_BULB;
        cache_icon(icon, S(PILL_ICON), C_TEXT);
        cache_icon(icon, S(PILL_ICON), C_DARK_TEXT);
        cache_icon(icon, S(PILL_ICON), C_DIM);
    }
    return obj;
}

#if SIM_DEPTH == 16
/* Drawn after the class draw (shadow), under the icon: the dithered warm face with the circle mask. */
static void power_face_cb(lv_event_t * e)
{
    lv_obj_t * btn = lv_event_get_current_target(e);
    if(!lv_obj_has_state(btn, LV_STATE_CHECKED)) return;
    lv_area_t c;
    lv_obj_get_coords(btn, &c);
    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = lv_event_get_user_data(e);
    d.tile = 1;
    d.image_area = c;
    d.clip_radius = LV_RADIUS_CIRCLE;
    d.opa = lv_obj_has_state(btn, LV_STATE_PRESSED) ? 215 : LV_OPA_COVER;
    lv_draw_image(lv_event_get_layer(e), &d, &c);
}
#endif

static lv_obj_t * power_create(lv_obj_t * screen)
{
    lv_obj_t * btn = theme_glass_button(screen, ICON_POWER, S(POWER_D), S(44));
    if(th.square) lv_obj_set_pos(btn, S(T_MARGIN), S(656 - POWER_D));
    else lv_obj_set_pos(btn, S(304), S(1052));
    button_style(btn);
#if SIM_DEPTH == 16
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, LV_STATE_CHECKED);
    cache_glass_set_own_face(btn, LV_STATE_CHECKED);
    lv_obj_add_event_cb(btn, power_face_cb, LV_EVENT_DRAW_MAIN, (void *)cache_grad_strip(&th.grad_warm_v, S(POWER_D)));
#else
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(btn, C_WARM_A, LV_STATE_CHECKED);
    lv_obj_set_style_bg_grad(btn, &th.grad_warm_v, LV_STATE_CHECKED);
#endif
    lv_obj_set_style_border_opa(btn, LV_OPA_TRANSP, LV_STATE_CHECKED);
    lv_obj_set_style_shadow_width(btn, S(T_SHADOW_LIVE_W), LV_STATE_CHECKED);
    lv_obj_set_style_shadow_offset_y(btn, S(T_SHADOW_LIVE_OFS_Y), LV_STATE_CHECKED);
    lv_obj_set_style_shadow_color(btn, C_WARM_B, LV_STATE_CHECKED);
    lv_obj_set_style_shadow_opa(btn, 150, LV_STATE_CHECKED);
    if(SIM_DEPTH == 24) lv_obj_set_style_bg_opa(btn, 215, LV_STATE_CHECKED | LV_STATE_PRESSED);
    cache_icon(ICON_POWER, S(44), C_DARK_TEXT);
    lv_obj_add_event_cb(btn, power_cb, LV_EVENT_CLICKED, NULL);
    return btn;
}

/* Shrinks a label's box to cap top .. baseline + descent of its glyphs (Tiny TTF leaves
 * cap_height at 0, so the 9.6 text_leading_trim style cannot do it). The 168 px line box is
 * ~60 % taller than the digits, so this cuts the per-frame dirty area of the numerals. */
static int32_t label_trim(lv_obj_t * lbl, uint32_t ref, int32_t descent)
{
    const lv_font_t * f = lv_obj_get_style_text_font(lbl, LV_PART_MAIN);
    lv_font_glyph_dsc_t g;
    if(!lv_font_get_glyph_dsc(f, &g, ref, 0)) return 0;
    int32_t ascent = lv_font_get_line_height(f) - f->base_line;
    int32_t top = ascent - g.box_h - g.ofs_y - S(4);
    lv_obj_set_style_pad_top(lbl, -top, LV_PART_MAIN);
    lv_obj_set_height(lbl, ascent + descent - top);
    return top;
}

static void numerals_create(lv_obj_t * screen)
{
    lv_obj_t * row = theme_plain(screen);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_clickable(row, false);
    lbl_value = theme_label(row, th.huge, C_TEXT, "0");
    lv_obj_set_style_text_letter_space(lbl_value, -S(4), 0);
    int32_t top = label_trim(lbl_value, '0', S(6));
    if(th.square) lv_obj_align(row, LV_ALIGN_TOP_LEFT, S(28), S(200) + top);
    else lv_obj_align(row, LV_ALIGN_TOP_MID, 0, S(140) + top);
    lbl_pct = theme_label(row, th.large, C_DIM, "%");
    label_trim(lbl_pct, '%', S(6));
    lv_obj_set_style_margin_left(lbl_pct, S(6), 0);
}

static void observe(entity_t * e)
{
    for(int i = 0; i < 6; i++) {
        if(obs[i]) lv_observer_delete(obs[i]);
        obs[i] = NULL;
    }
    if(!e) return;
    obs[0] = lv_subject_add_observer(e->level, level_observer_cb, NULL);
    lv_subject_t * subs[5] = { e->on, e->avail, e->note, e->moving, e->ct };
    for(int i = 0; i < 5; i++) obs[i + 1] = lv_subject_add_observer(subs[i], on_observer_cb, NULL);
}

/* Same entity, settled: nothing to do, so a pre-rendered view (Home press) stays valid. NULL: nothing to dim. */
void scr_dimmer_set_entity(entity_t * e)
{
    if(e == cur && e && sel_rev == model_revision() && !spring_running(&shown) && shown == lv_subject_get_int(e->level)) return;
    cur = e;
    sel_rev = model_revision();
    lv_strlcpy(sel_id, e ? e->id : "", sizeof(sel_id));
    spring_stop(&shown);
    observe(NULL);
    aim = e ? lv_subject_get_int(e->level) : 0;
    show_level(NULL, aim);
    if(e) observe(e);
    refresh();
    lv_obj_invalidate(pill);
}

/* The room's first entity the pill can drive: a dimmable light, a fan with a speed, a cover with a position. */
static entity_t * room_first(void)
{
    entity_t * list[HA_ENTITIES_MAX + MODEL_LOCAL_MAX];
    int n = LV_MIN(model_room_cards(lv_subject_get_int(model_room), list, HA_ENTITIES_MAX + MODEL_LOCAL_MAX),
                   HA_ENTITIES_MAX + MODEL_LOCAL_MAX);
    for(int i = 0; i < n; i++) {
        entity_t * e = list[i];
        if((e->kind == ENT_LIGHT && (e->flags & HA_F_LEVEL)) || (e->kind == ENT_FAN && (e->flags & HA_F_SPEED)) ||
           (e->kind == ENT_COVER && (e->flags & HA_F_POSITION))) return e;
    }
    return NULL;
}

/* A room change selects that room's first; a catalogue change keeps the selection by id (its slot may have moved). */
static void rooms_observer_cb(lv_observer_t * o, lv_subject_t * s)
{
    int32_t room = lv_subject_get_int(model_room);
    if(room == sel_room && sel_rev == model_revision()) return;
    entity_t * keep = room == sel_room && sel_id[0] ? model_find(sel_id) : NULL;
    sel_room = room;
    if(cur && sel_rev != model_revision()) observe(NULL);
    scr_dimmer_set_entity(keep && keep->area == room ? keep : room_first());
}

entity_t * scr_dimmer_entity(void)
{
    return cur;
}

void scr_dimmer_ct_preview(int32_t kelvin)
{
    ct_dragging = kelvin > 0;
    if(ct_dragging) ct_show(LV_CLAMP(ct_min(), kelvin, ct_max()));
    else ct_refresh();
}

void scr_dimmer_create(lv_obj_t * screen)
{
    int32_t btn = 72, text_x = 124, title_y = 50, sub_y = 94;
    if(th.square) {
        pill_x = 456;
        pill_y = T_HDR_BTN_Y;
        pill_w = 232;
        pill_h = 656 - T_HDR_BTN_Y;
        btn = T_HDR_BTN;
        text_x = T_MARGIN + T_HDR_BTN + 20;
        title_y = T_HDR_TITLE_Y;
        sub_y = T_HDR_SUB_Y;
    }
    lv_obj_t * back = theme_glass_button(screen, ICON_CHEVRON_LEFT, S(btn), S(32));
    lv_obj_set_pos(back, S(T_MARGIN), S(th.square ? T_HDR_BTN_Y : 48));
    button_style(back);
    lv_obj_add_event_cb(back, back_cb, LV_EVENT_CLICKED, NULL);

    lbl_name = theme_label(screen, th.title, C_TEXT, "");
    lv_obj_set_pos(lbl_name, S(text_x), S(title_y));
    /* one line up to the pill (square) or the margin: a long name ends in an ellipsis */
    lv_obj_set_size(lbl_name, S((th.square ? pill_x - 16 : 720 - T_MARGIN) - text_x), lv_font_get_line_height(th.title));
    lv_label_set_long_mode(lbl_name, LV_LABEL_LONG_MODE_DOTS);
    lbl_state = theme_label(screen, th.small, C_DIM, "");
    lv_obj_set_pos(lbl_state, S(text_x), S(sub_y));

    numerals_create(screen);
    pill = pill_create(screen);
    power_btn = power_create(screen);
    ct_create(screen);
    if(CACHE_CF_OPAQUE == LV_COLOR_FORMAT_RGB565) fill_bake_rgb565();

    lv_subject_add_observer_obj(model_room, rooms_observer_cb, pill, NULL);
    lv_subject_add_observer_obj(model_rev, rooms_observer_cb, pill, NULL);
}
