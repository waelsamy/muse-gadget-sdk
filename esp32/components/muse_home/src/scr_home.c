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
 * Home: glass header (clock, room climate, power, settings) over a scrolling grid of entity cards.
 *
 * P4 techniques (SPEC 7.1): the header is a blurred-wallpaper region (R3) that becomes a dim bar once the list
 * rests scrolled (the content under it no longer continues its fixed frost). The cards are rendered straight
 * into one opaque "sheet" image together with a wallpaper laid out for the sheet's full height (the scene
 * continues below the display, nothing is mirrored), so a scroll frame is a single opaque blit (R7). A card
 * change re-renders only that card's box (neighbour shadows included) into the sheet. A pressed card is
 * rendered once into a shared ARGB buffer and scaled over the sheet (R8). No corner clipping layers (R9).
 *
 * Root page 0 (NAV5_SPEC 8.1): a long press on a light or fan card opens it on the Dimmer page. From 120 ms into
 * the press the card is selected in the parked Dimmer so its warm snapshot is patched while the finger rests (a
 * tap reverts it); the settings button pre-renders the Settings page from the press.
 *
 * A confirm_on switch (a relay) turns on only after a HOLD_MS press, shown by a ring around its icon, so a wipe or
 * a stray touch never closes it; a tap still turns it off.
 *
 * The header also holds the assistant's slot (assist.c) around scr_home_assist_box(), centred on the screen between
 * the clock and the power pill; scr_home_busy() tells it when Home can take its redraws, and Home tells it when it goes
 * live or parked and when the header dims.
 *
 * Rooms (HA_SPEC 7.1): the cards are the shown room's (model_room_cards), rebuilt when the room or the catalogue
 * changes. The sheet grows to the biggest room shown (never shrinks). A rebuild on a live Home shows the new header
 * over the bare wallpaper at once, then builds the cards and composes the sheet in idle steps of a band each, revealing
 * it a card row at a time (a scroll composes a band it reaches first); parked, it is all done at once. The header's
 * room name opens the room picker when the house has more than one area; with one area the header line is as before.
 * Unavailable entities show dimmed and refuse a tap; a refused or failed request shows a note on the card for 2 s.
 * Without Home Assistant set up, a wide card says how, above the panel's relays.
 */
#include "ui.h"
#include "pace_api.h"
#include "src/core/lv_obj_draw_private.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include <string.h>

typedef struct {
    entity_t * entity;    /* NULL: the "more in Home Assistant" note */
    lv_obj_t * src;       /* live card tree on the stage, placed at its sheet coordinates (never on screen) */
    lv_obj_t * slot;      /* hit area in the list; holds `img`, shown only while lifted */
    lv_obj_t * img;
    lv_obj_t * badge;
    lv_obj_t * icon;
    lv_obj_t * name;
    lv_obj_t * state;
    lv_obj_t * track;
    lv_obj_t * fill;
    lv_area_t box;        /* card + shadow in sheet coordinates */
    int32_t key;          /* state the sheet shows, -1 = none */
    uint32_t rev;         /* model revision it was built for: callbacks after a catalogue change are ignored */
    lv_draw_buf_t * tmp;  /* box composition in progress (wallpaper done, cards next iteration) */
    bool dirty;           /* re-render pending */
    bool lifted;
} card_t;

#define PRESS_SCALE 245
#define SHEET_EXT   32    /* sheet rows above/below the content: small elastic overscroll stays covered */
#define SHADE_H     24    /* header edge shadow over scrolled content */
#define HEADER_DIM  200   /* C_BG over the header frost once scrolled: an honest bar, not mismatched glass */
#define DIM_REST_MS 120   /* the header changes only once the list is still: its repaint never lands in motion */
#define CARD_H_SQ   208   /* 720x720: rows 1-2 end at 640, above the page dots; row 3 peeks under them */
#define SPEC_DELAY  120   /* one-shot: a resting finger selects the card in the Dimmer (speculative, reverted) */
#define HOLD_MS     600   /* a confirm_on switch turns on after this long a press */
#define ASSIST_X    312   /* the assistant presence's 96 px box in the header (assist.c builds its slot around it):
                             centred on the screen (x 360, over the page dots), between the clock (to ~186 at "23:59")
                             and the power pill (from ~452 at "9999 W"); the same on both boards */
#define ASSIST_Y    20    /* centre y 68, 4 px over the clock's optical centre (digits 52..92) so the disc stays 8 px
                             off the climate line's end; its snapshot (the orb's base) still covers that end, so a
                             climate update tells it first (climate_observer_cb) */
#define ASSIST_PX   96
#define SUB_X       34    /* the climate line */
#define SUB_W       292   /* it ends at x 325 (an ellipsis past that), 8 px off the presence's disc: "Living room" with
                             any 2-digit values fits (~290), a longer room name never runs under the presence */
#define SUB_Y       112
#define CHEV_PX     16    /* the room name's chevron (a house with more than one area) */
#define OFF_GAP     14    /* room name (or its chevron) to the amber "Offline" dot */
#define HOME_CARDS_MAX 24 /* more: a last "N more in Home Assistant" note */
#define SETUP_H     150   /* the "Set up Home Assistant" card (two columns wide) */
#define COMPOSE_BUDGET 16.0f   /* P4 est ms of band composition per idle tick after a rebuild */
#define COMPOSE_REVEAL_MS 1    /* its period while the new room is being revealed: back to back, each within a frame */
#define COMPOSE_IDLE_MS   20   /* after: the rows below the first screen */
#define AMBER       lv_color_hex(0xf5a524)

static card_t cards[HOME_CARDS_MAX + 2];   /* + the "more" note, + the setup card */
static int ncards;
static lv_obj_t * list;
static lv_obj_t * view;
static lv_obj_t * sheet_img;
static lv_obj_t * shade;
static lv_obj_t * header_glass[2];   /* header and its settings button: dimmed together */
static lv_timer_t * dim_timer;
static bool header_dim;
static lv_opa_t shade_opa;
static const lv_draw_buf_t * fade_strip;
static lv_draw_buf_t * sheet;
static lv_draw_buf_t * lift_buf;   /* the one lifted card, ARGB8888; allocated only while a card is lifted */
static int32_t lift_w;
static int32_t lift_h;
static const lv_draw_buf_t * shade_strip;
static int32_t sheet_ext;
static int32_t sheet_vy0;          /* wallpaper scene row of sheet row 0 */
static card_t * pressed;
static int32_t card_h = T_CARD_H;
static lv_timer_t * spec_timer;
static entity_t * spec_prev;       /* Dimmer selection before the speculative one */
static bool spec_on;
static lv_obj_t * hold_ring;       /* the confirm_on hold's progress, on the pressed card's slot */
static bool live;
static uint8_t * band_done;       /* per BAND_H rows of the sheet: composed since the last rebuild */
static int32_t bands_n;
static lv_timer_t * compose_timer;
static int32_t built_room = INT32_MIN;
static uint32_t built_rev = UINT32_MAX;
static bool rebuild_queued;
static bool built_setup;           /* the cards include the "Set up Home Assistant" card */
static bool build_pending;         /* a live rebuild's cards come an iteration after its first frame */
static lv_timer_t * build_timer;
static int32_t shown_rows = INT32_MAX;   /* sheet rows a live rebuild has revealed (INT32_MAX: all) */
static int build_phase;            /* 0: the cards are the old room's, 1: built, not laid out */
static lv_obj_t * screen_obj;
static lv_obj_t * empty_title;
static lv_obj_t * empty_sub;
static lv_obj_t * sub;             /* the room name (a one-area house: the whole climate line, as before) */
static lv_obj_t * chev;
static lv_obj_t * clim_lbl;
static lv_obj_t * off_dot;
static lv_obj_t * off_lbl;
static lv_obj_t * power_chip;
static char hdr_key[96];

static const icon_t kind_icon[] = {
    [ENT_LIGHT] = ICON_BULB, [ENT_SWITCH] = ICON_PLUG, [ENT_FAN] = ICON_FAN, [ENT_COVER] = ICON_BLINDS,
    [ENT_CLIMATE] = ICON_THERMO,
};

static void label_set(lv_obj_t * label, const char * text)
{
    if(strcmp(lv_label_get_text(label), text) == 0) return;
    nav_mark_dirty(NAV_HOME, label);
    lv_label_set_text(label, text);
    nav_mark_dirty(NAV_HOME, label);
}

/* ---- sheet: wallpaper + all resting cards, one opaque image ---- */

/* Composition happens in a display-width scratch whose row 0 is sheet row oy: 8-bit XRGB at RGB565 (one
 * dither on the final store), the display format at RGB888. */
#if SIM_DEPTH == 16
#define COMPOSE_CF LV_COLOR_FORMAT_XRGB8888
#else
#define COMPOSE_CF CACHE_CF_OPAQUE
#endif
#define STRIP_H 128   /* rows per composition pass (the scratch) */
#define BAND_H  32    /* rows per idle composition step after a rebuild (~14 ms P4 est at RGB565) */

#if SIM_DEPTH == 16
static const uint8_t bayer8[8][8] = {
    { 0, 32, 8, 40, 2, 34, 10, 42 },  { 48, 16, 56, 24, 50, 18, 58, 26 },
    { 12, 44, 4, 36, 14, 46, 6, 38 }, { 60, 28, 52, 20, 62, 30, 54, 22 },
    { 3, 35, 11, 43, 1, 33, 9, 41 },  { 51, 19, 59, 27, 49, 17, 57, 25 },
    { 15, 47, 7, 39, 13, 45, 5, 37 }, { 63, 31, 55, 23, 61, 29, 53, 21 },
};
#endif

static void compose_wall(lv_draw_buf_t * dst, const lv_area_t * r, int32_t oy)
{
    lv_area_t rel = *r;
    lv_area_move(&rel, 0, -oy);
    cache_wall_fill(dst, &rel, sheet_vy0 + oy, false);
}

static void compose_cards(lv_draw_buf_t * dst, const lv_area_t * r, int32_t oy)
{
    for(int i = 0; i < ncards; i++) {
        card_t * c = &cards[i];
        lv_area_t hit;
        if(c->lifted || !theme_area_intersect(&hit, &c->box, r)) continue;
        cache_render(c->src, dst, 0, oy, &hit);
    }
    cache_scratch_release();
}

/* RGB565 (R1): the 8x8 ordered dither is applied once, here, to the 8-bit composition. RGB888: a plain copy,
 * costed by PSRAM bandwidth (pace_copy_account). */
static void compose_store(const lv_draw_buf_t * src, const lv_area_t * r, int32_t oy)
{
    uint64_t t0 = pace_now_ns();
    for(int32_t y = r->y1; y <= r->y2; y++) {
        const uint8_t * s = src->data + (uint32_t)(y - oy) * src->header.stride;
        uint8_t * d = sheet->data + (uint32_t)y * sheet->header.stride;
#if SIM_DEPTH == 16
        for(int32_t x = r->x1; x <= r->x2; x++) {
            uint32_t t = bayer8[y & 7][x & 7];
            uint32_t cr = LV_MIN(255u, s[x * 4 + 2] + (t >> 3)) >> 3;
            uint32_t cg = LV_MIN(255u, s[x * 4 + 1] + (t >> 4)) >> 2;
            uint32_t cb = LV_MIN(255u, s[x * 4] + (t >> 3)) >> 3;
            uint16_t v = (uint16_t)((cr << 11) | (cg << 5) | cb);
            d[x * 2] = (uint8_t)v;
            d[x * 2 + 1] = (uint8_t)(v >> 8);
        }
#else
        lv_memcpy(d + r->x1 * 3, s + r->x1 * 3, (size_t)lv_area_get_width(r) * 3);
#endif
    }
    if(SIM_DEPTH == 24) pace_copy_account((size_t)lv_area_get_size(r) * 3, pace_now_ns() - t0);
    lv_image_cache_drop(sheet);
}

static bool sheet_clip(lv_area_t * r)
{
    lv_area_t bound = { 0, 0, (int32_t)sheet->header.w - 1, (int32_t)sheet->header.h - 1 };
    return theme_area_intersect(r, r, &bound);
}

static void sheet_compose(const lv_area_t * area)
{
    lv_area_t r = *area;
    if(!sheet_clip(&r)) return;
    lv_draw_buf_t * tmp = cache_buf_new(th.w, LV_MIN(STRIP_H, lv_area_get_height(&r)), COMPOSE_CF);
    for(int32_t y0 = r.y1; y0 <= r.y2; y0 += STRIP_H) {
        lv_area_t strip = { r.x1, y0, r.x2, LV_MIN(y0 + STRIP_H - 1, r.y2) };
        compose_wall(tmp, &strip, y0);
        compose_cards(tmp, &strip, y0);
        compose_store(tmp, &strip, y0);
    }
    cache_buf_destroy(tmp);
}

static void sheet_invalidate(const lv_area_t * area)
{
    lv_area_t vc;
    lv_obj_get_coords(view, &vc);
    lv_area_t a = *area;
    lv_area_move(&a, vc.x1 + lv_obj_get_x(sheet_img), vc.y1 + lv_obj_get_y(sheet_img));
    lv_obj_invalidate_area(view, &a);
}

/* ---- bands: after a rebuild the sheet is composed BAND_H rows at a time (an idle step stays within a frame) ---- */

/* Bands i..j (inclusive) in one composition. */
static void bands_compose(int32_t i, int32_t j)
{
    lv_area_t a = { 0, i * BAND_H, th.w - 1, LV_MIN((j + 1) * BAND_H, (int32_t)sheet->header.h) - 1 };
    sheet_compose(&a);
    lv_memset(band_done + i, 1, (size_t)(j - i + 1));
    sheet_invalidate(&a);
}

static int32_t view_full_h(void)
{
    return th.h - S(T_HEADER_H);
}

/* The bands of the sheet's first screen (at scroll 0). */
static int32_t bands_first_screen(void)
{
    return LV_MIN(bands_n, (sheet_ext + view_full_h() + S(SHEET_EXT)) / BAND_H + 1);
}

static bool first_screen_done(void)
{
    for(int32_t i = 0; i < bands_first_screen(); i++) {
        if(!band_done[i]) return false;
    }
    return true;
}

/* The viewport clips the sheet. While a live rebuild reveals it, the viewport ends at the last revealed sheet row and
 * the page's own wallpaper (the same scene rows at scroll 0) shows below: the new room appears a card row at a time,
 * never a half card or an old one. Only the rows it gains are redrawn. */
static void view_fit(void)
{
    int32_t full = view_full_h();
    int32_t h = shown_rows == INT32_MAX ? full : LV_CLAMP(0, shown_rows - sheet_ext - lv_obj_get_scroll_y(list), full);
    int32_t old = lv_obj_get_height(view);
    if(h == old) return;
    lv_area_t vc;
    lv_obj_get_coords(view, &vc);
    lv_display_t * d = lv_obj_get_display(view);
    lv_display_enable_invalidation(d, false);
    lv_obj_set_height(view, h);
    lv_obj_update_layout(view);
    lv_display_enable_invalidation(d, true);
    lv_area_t a = { vc.x1, vc.y1 + LV_MIN(old, h), vc.x2, vc.y1 + LV_MAX(old, h) - 1 };
    lv_obj_invalidate_area(lv_obj_get_parent(view), &a);
}

static int32_t card_ext(const card_t * c)
{
    return (lv_area_get_width(&c->box) - lv_obj_get_width(c->src)) / 2;
}

/* How far a rebuild may reveal: everything once the first screen is composed, else down to the top of a card row whose
 * upper rows are composed with their shadows (that shadow's tail under the next row shows with it). */
static int32_t reveal_target(void)
{
    if(first_screen_done()) return INT32_MAX;
    int32_t done = 0;
    while(done < bands_n && band_done[done]) done++;
    int32_t rows = done * BAND_H, best = 0;
    for(int i = 0; i < ncards; i++) {
        int32_t top = cards[i].box.y1 + card_ext(&cards[i]);
        if(top <= best || top > rows) continue;
        bool ready = true;
        for(int j = 0; j < ncards && ready; j++) {
            if(cards[j].box.y1 + card_ext(&cards[j]) < top) ready = cards[j].box.y2 < rows;
        }
        if(ready) best = top;
    }
    return best;
}

static bool card_shown(const card_t * c)
{
    return shown_rows == INT32_MAX || c->box.y2 - card_ext(c) < shown_rows;
}

/* Sheet rows y1..y2 composed now (what a scroll is about to show), each run of missing bands at once. */
static void bands_ensure(int32_t y1, int32_t y2)
{
    int32_t last = LV_MIN(y2 / BAND_H, bands_n - 1);
    for(int32_t i = LV_MAX(0, y1 / BAND_H); i <= last; i++) {
        if(band_done[i]) continue;
        int32_t j = i;
        while(j < last && !band_done[j + 1]) j++;
        bands_compose(i, j);
        i = j;
    }
}

static void bands_all(void)
{
    bands_ensure(0, (int32_t)sheet->header.h - 1);
    shown_rows = INT32_MAX;
    view_fit();
    if(compose_timer) {
        lv_timer_delete(compose_timer);
        compose_timer = NULL;
    }
}

/* Idle: the bands not composed yet, up to COMPOSE_BUDGET (P4 est) per tick (at least one), never while the list moves. */
static void compose_timer_cb(lv_timer_t * t)
{
    if(lv_obj_is_scrolling(list) || nav_busy() || pressed) return;
    if(shown_rows != INT32_MAX) {   /* a reveal takes a tick of its own */
        int32_t target = reveal_target();
        if(target > shown_rows) {
            shown_rows = target;
            view_fit();
            if(shown_rows == INT32_MAX) lv_timer_set_period(t, COMPOSE_IDLE_MS);
            return;
        }
    }
    uint64_t t0 = pace_now_ns(), at = t0;
    float last = 0.0f;
    for(int32_t i = 0; i < bands_n; i++) {
        if(band_done[i]) continue;
        if(pace_cpu_est((float)(pace_now_ns() - t0) / 1e6f) + last > COMPOSE_BUDGET) return;
        bands_compose(i, i);
        if(shown_rows != INT32_MAX && reveal_target() > shown_rows) return;
        uint64_t now = pace_now_ns();
        last = pace_cpu_est((float)(now - at) / 1e6f);
        at = now;
    }
    if(shown_rows != INT32_MAX) return;   /* the last reveal, next tick */
    lv_timer_delete(t);
    compose_timer = NULL;
}

/* The header frost shows the fixed wallpaper, which stops continuing the scene below once the list scrolls:
 * at rest it becomes a dim bar (a full header repaint, so never during motion). */
static void dim_timer_cb(lv_timer_t * t)
{
    lv_timer_pause(t);
    bool dim = lv_obj_get_scroll_y(list) > 0;
    if(dim == header_dim) return;
    header_dim = dim;
    assist_backdrop_changed();   /* before the repaint: the presence must not show a snapshot of the old header */
    nav_mark_dirty(NAV_HOME, header_glass[0]);
    for(int i = 0; i < 2; i++) cache_glass_set_dim(header_glass[i], dim ? HEADER_DIM : 0);
}

/* Over the first S(48) px of scroll the header shadow fades in (24 rows, cheap). A scroll animation (elastic
 * snap-back, throw) may still run after Home is parked: the viewport (shade included) is reported then. */
static void sheet_follow_cb(lv_event_t * e)
{
    int32_t sy = lv_obj_get_scroll_y(list);
    if(compose_timer) bands_ensure(sheet_ext + sy - S(SHEET_EXT), sheet_ext + sy + view_full_h() + S(SHEET_EXT));
    if(shown_rows != INT32_MAX) view_fit();
    nav_mark_dirty(NAV_HOME, view);
    lv_obj_set_y(sheet_img, -sheet_ext - sy);
    lv_timer_reset(dim_timer);
    lv_timer_resume(dim_timer);
    lv_opa_t opa = (lv_opa_t)(LV_CLAMP(0, sy, S(48)) * 255 / S(48));
    if(opa == shade_opa) return;
    shade_opa = opa;
    lv_obj_set_hidden(shade, opa == 0);
    lv_obj_invalidate(shade);
}

static void strip_draw(lv_event_t * e, const lv_draw_buf_t * strip, lv_opa_t opa)
{
    lv_layer_t * layer = lv_event_get_layer(e);
    lv_area_t c;
    lv_obj_get_coords(lv_event_get_current_target(e), &c);
    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = strip;
    d.tile = 1;
    d.image_area = c;
    d.opa = opa;
    lv_draw_image(layer, &d, &c);
}

static void shade_draw_cb(lv_event_t * e)
{
    strip_draw(e, shade_strip, shade_opa);
}

static void fade_draw_cb(lv_event_t * e)
{
    strip_draw(e, fade_strip, LV_OPA_COVER);
}

/* 64 x h ARGB8888 of `color`. Edge shadow (!scrim): alpha `max` at the top, falling off quadratically. Scrim:
 * the page scrim ramp (cache_scrim_alpha, h = cache_scrim_h()), the one baked into the other pages' wallpaper. */
static const lv_draw_buf_t * bake_ramp_strip(int32_t h, lv_color_t color, uint8_t max, bool scrim)
{
    lv_draw_buf_t * b = cache_buf_new(64, h, CACHE_CF_ALPHA);
    int32_t n = (h - 1) * (h - 1);
    for(int32_t y = 0; y < h; y++) {
        uint8_t * row = b->data + (uint32_t)y * b->header.stride;
        int32_t t = h - 1 - y;
        uint8_t a = scrim ? cache_scrim_alpha(y) : (uint8_t)(max * t * t / n);
        for(int32_t x = 0; x < 64; x++) {
            row[x * 4] = color.blue;
            row[x * 4 + 1] = color.green;
            row[x * 4 + 2] = color.red;
            row[x * 4 + 3] = a;
        }
    }
    return b;
}

/* ---- cards ---- */

static lv_color_t card_ink(const card_t * c, bool on)
{
    if(!on) return C_TEXT;
    return c->entity->kind == ENT_LIGHT ? C_DARK_TEXT : C_TEAL_TEXT;
}

/* A level bar: dimmable lights, fans with a speed. */
static bool entity_has_bar(const entity_t * e)
{
    return (e->kind == ENT_LIGHT && (e->flags & HA_F_LEVEL)) || (e->kind == ENT_FAN && (e->flags & HA_F_SPEED));
}

static void card_state_text(const card_t * c, bool on, int32_t level, char * buf, uint32_t len)
{
    const entity_t * e = c->entity;
    int32_t note = lv_subject_get_int(e->note);
    if(note != MODEL_NOTE_NONE) {
        lv_snprintf(buf, len, "%s", note == MODEL_NOTE_OFFLINE ? "Offline" : note == MODEL_NOTE_FAILED ? "Didn\u2019t respond" :
                    "Not responding");
        return;
    }
    if(lv_subject_get_int(e->avail) == MODEL_UNAVAILABLE) {
        lv_snprintf(buf, len, "Unavailable");
        return;
    }
    switch(e->kind) {
        case ENT_LIGHT:
        case ENT_FAN:
            if(on && entity_has_bar(e)) lv_snprintf(buf, len, "On  ·  %d%%", (int)level);
            else lv_snprintf(buf, len, on ? "On" : "Off");
            break;
        case ENT_COVER: {
            int32_t moving = lv_subject_get_int(e->moving);
            if(moving) lv_snprintf(buf, len, moving > 0 ? "Opening\u2026" : "Closing\u2026");
            else if(!on && e->confirm_on) lv_snprintf(buf, len, "Hold to open");
            else if(!(e->flags & HA_F_POSITION)) lv_snprintf(buf, len, on ? "Open" : "Closed");
            else if(level <= 0) lv_snprintf(buf, len, "Closed");
            else if(level >= 100) lv_snprintf(buf, len, "Open");
            else lv_snprintf(buf, len, "%d%% open", (int)level);
            break;
        }
        case ENT_SWITCH:
        default:
            lv_snprintf(buf, len, "%s", on ? (e->on_text ? e->on_text : "On")
                        : e->confirm_on ? "Hold to turn on" : "Off");
            break;
    }
}

/* Applies the entity state to the stage tree. Returns false if nothing changed. */
static bool card_apply(card_t * c)
{
    entity_t * e = c->entity;
    if(!e || c->rev != model_revision()) return false;
    bool avail = lv_subject_get_int(e->avail) != MODEL_UNAVAILABLE;
    bool on = avail && lv_subject_get_int(e->on);
    int32_t level = lv_subject_get_int(e->level);
    int32_t key = (on ? 1000 : 0) + LV_CLAMP(0, level, 100) + (avail ? 0 : 2000) + lv_subject_get_int(e->note) * 4000 +
                  (lv_subject_get_int(e->moving) + 1) * 20000;
    if(key == c->key) return false;
    c->key = key;

    lv_obj_set_state(c->src, LV_STATE_CHECKED, on);
    theme_icon_set(c->icon, kind_icon[e->kind], S(40), avail ? card_ink(c, on) : C_DIM);
    lv_obj_set_style_bg_opa(c->badge, on ? 110 : avail ? 30 : 14, 0);
    lv_obj_set_style_text_opa(c->name, avail ? LV_OPA_COVER : 130, 0);

    char buf[48];
    card_state_text(c, on, level, buf, sizeof(buf));
    if(strcmp(lv_label_get_text(c->state), buf)) lv_label_set_text(c->state, buf);
    if(c->track) {
        lv_obj_set_hidden(c->track, !on);
        lv_obj_set_width(c->fill, lv_pct(LV_MAX(level, 4)));
    }
    return true;
}

/* Frosted glass for the translucent (off) card: the blurred wallpaper under it, at its sheet position (R3).
 * Drawn before the card's own sheen gradient; baked with the card, never live. */
static void card_frost_cb(lv_event_t * e)
{
    lv_obj_t * obj = lv_event_get_current_target(e);
    if(lv_obj_has_state(obj, LV_STATE_CHECKED)) return;
    lv_area_t c;
    lv_obj_get_coords(obj, &c);
    cache_draw_wall_blur_scene(lv_event_get_layer(e), &c, lv_obj_get_style_radius(obj, LV_PART_MAIN), sheet_vy0);
}

/* Renders the card into the shared lift buffer and points the (hidden) slot image at it. */
static void card_lift_render(card_t * c)
{
    if(!lift_buf) lift_buf = cache_buf_new(lift_w, lift_h, CACHE_CF_ALPHA);
    lv_draw_buf_clear(lift_buf, NULL);
    cache_render(c->src, lift_buf, c->box.x1, c->box.y1, NULL);
    cache_scratch_release();
    int32_t ext = lv_area_get_width(&c->box) - lv_obj_get_width(c->src);
    ext /= 2;
    lv_image_set_src(c->img, lift_buf);
    lv_obj_set_pos(c->img, -ext, -ext);
    lv_image_set_pivot(c->img, ext + lv_obj_get_width(c->src) / 2, ext + lv_obj_get_height(c->src) / 2);
    lv_obj_invalidate(c->img);
}

static void card_publish(card_t * c, uint64_t ns)
{
    cache_bake_record("home card renders", ns, 0);
    sheet_invalidate(&c->box);
    nav_mark_dirty(NAV_HOME, c->slot);
}

static void card_tmp_drop(card_t * c)
{
    cache_buf_destroy(c->tmp);
    c->tmp = NULL;
}

/* Re-renders this card's box into the sheet now (wallpaper, then every card touching it, in order). */
static void card_sync(card_t * c)
{
    card_tmp_drop(c);
    uint64_t t0 = pace_now_ns();
    sheet_compose(&c->box);
    card_publish(c, pace_now_ns() - t0);
}

/* Second half of a state change: cards over the wallpaper prepared one iteration earlier, then one copy. */
static void card_finish_cb(lv_timer_t * t)
{
    card_t * c = lv_timer_get_user_data(t);
    if(!c->src || !c->tmp || c->lifted) return;
    uint64_t t0 = pace_now_ns();
    lv_area_t r = c->box;
    sheet_clip(&r);
    compose_cards(c->tmp, &r, r.y1);
    compose_store(c->tmp, &r, r.y1);
    card_tmp_drop(c);
    card_publish(c, pace_now_ns() - t0);
}

/* A state change is composed in two iterations (wallpaper, then cards) into a scratch, so the sheet never
 * shows half a composition and the press spring keeps more of its frames. */
static void card_async_cb(void * user_data)
{
    card_t * c = user_data;
    c->dirty = false;
    if(!c->src) return;   /* rebuilt meanwhile */
    if(c->lifted) {
        card_lift_render(c);
        return;
    }
    if(c->tmp) return;   /* the pending second half renders the current state */
    lv_area_t r = c->box;
    if(!sheet_clip(&r)) return;
    c->tmp = cache_buf_new(th.w, lv_area_get_height(&r), COMPOSE_CF);
    compose_wall(c->tmp, &r, r.y1);
    lv_timer_t * t = lv_timer_create(card_finish_cb, 1, c);
    lv_timer_set_repeat_count(t, 1);
}

static void card_observer_cb(lv_observer_t * o, lv_subject_t * s)
{
    card_t * c = lv_observer_get_user_data(o);
    if(!card_apply(c) || c->dirty) return;
    c->dirty = true;
    lv_async_call(card_async_cb, c);   /* on + level in one tick give one render */
}

static void card_ext_cb(lv_event_t * e)
{
    card_t * c = lv_event_get_user_data(e);
    int32_t ext = (lv_area_get_width(&c->box) - lv_obj_get_width(c->src)) / 2;
    lv_event_set_ext_draw_size(e, ext + S(8));
}

/* ---- press: lift the card out of the sheet, scale its image, bake it back ---- */

static void scale_exec(void * img, int32_t v)
{
    lv_image_set_scale(img, (uint32_t)v);
}

static void press_reset(card_t * c);

static void card_lift(card_t * c, bool lift)
{
    if(c->lifted == lift) return;
    if(lift) {
        for(int i = 0; i < ncards; i++) {
            if(cards[i].lifted) press_reset(&cards[i]);   /* one shared lift buffer */
        }
        card_lift_render(c);
    }
    c->lifted = lift;
    card_sync(c);
    lv_obj_set_hidden(c->img, !lift);
    if(!lift) {
        lv_image_set_src(c->img, NULL);
        cache_buf_destroy(lift_buf);
        lift_buf = NULL;
    }
}

static void press_stop(card_t * c)
{
    lv_anim_delete(c->img, scale_exec);
    spring_stop(c->img);
}

static void press_done_cb(void * img)
{
    card_lift(lv_obj_get_user_data(img), false);
}

static void press_reset(card_t * c)
{
    press_stop(c);
    lv_image_set_scale(c->img, LV_SCALE_NONE);
    card_lift(c, false);
    if(pressed == c) pressed = NULL;
}

static void press_release(card_t * c)
{
    if(pressed == c) pressed = NULL;
    if(!c->lifted) return;
    press_stop(c);
    spring_start_ex(c->img, scale_exec, (int32_t)lv_image_get_scale(c->img), LV_SCALE_NONE, 0, &SPRING_PRESS,
                    press_done_cb);
}

static void press_begin(card_t * c)
{
    press_stop(c);
    card_lift(c, true);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, c->img);
    lv_anim_set_exec_cb(&a, scale_exec);
    lv_anim_set_values(&a, (int32_t)lv_image_get_scale(c->img), PRESS_SCALE);
    lv_anim_set_duration(&a, 90);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
    pressed = c;
}

/* ---- long press -> Dimmer: speculative selection while the finger rests ---- */

static bool card_opens_dimmer(const card_t * c)
{
    const entity_t * e = c->entity;
    if(!e || lv_subject_get_int(e->avail) == MODEL_UNAVAILABLE) return false;
    return entity_has_bar(e) || (e->kind == ENT_COVER && (e->flags & HA_F_POSITION));
}

static void spec_timer_cb(lv_timer_t * t)
{
    lv_timer_pause(t);
    card_t * c = lv_timer_get_user_data(t);
    if(pressed != c || nav_busy()) return;
    spec_prev = scr_dimmer_entity();
    scr_dimmer_set_entity(c->entity);
    spec_on = true;
    nav_prewarm(NAV_DIMMER);
}

static void spec_begin(card_t * c)
{
    lv_timer_set_user_data(spec_timer, c);
    lv_timer_reset(spec_timer);
    lv_timer_resume(spec_timer);
}

/* A tap, a scroll or a page swipe never changes the Dimmer selection. */
static void spec_end(void)
{
    lv_timer_pause(spec_timer);
    nav_prewarm_release();
    if(spec_on) scr_dimmer_set_entity(spec_prev);
    spec_on = false;
}

/* ---- hold to turn on: a confirm_on switch ---- */

static bool card_needs_hold(const card_t * c)
{
    return c->entity->confirm_on && !lv_subject_get_int(c->entity->on) &&
           lv_subject_get_int(c->entity->avail) != MODEL_UNAVAILABLE;
}

static void hold_exec(void * ring, int32_t v)
{
    lv_arc_set_value(ring, v);
}

static void hold_stop(void)
{
    if(!hold_ring) return;
    lv_anim_delete(hold_ring, hold_exec);
    lv_obj_set_hidden(hold_ring, true);
}

static void hold_done_cb(lv_anim_t * a)
{
    card_t * c = lv_anim_get_user_data(a);
    lv_obj_set_hidden(hold_ring, true);
    if(pressed == c && card_needs_hold(c)) model_toggle(c->entity);
}

static lv_obj_t * hold_ring_create(lv_obj_t * parent)
{
    lv_obj_t * r = lv_arc_create(parent);
    lv_obj_remove_style_all(r);
    lv_obj_set_clickable(r, false);
    lv_arc_set_rotation(r, 270);
    lv_arc_set_bg_angles(r, 0, 360);
    lv_arc_set_range(r, 0, HOLD_MS);
    lv_obj_set_style_arc_width(r, S(6), LV_PART_MAIN);
    lv_obj_set_style_arc_color(r, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(r, 50, LV_PART_MAIN);
    lv_obj_set_style_arc_width(r, S(6), LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(r, C_TEAL_A, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(r, true, LV_PART_INDICATOR);
    return r;
}

/* The ring goes around the icon of the lifted card, scaled to PRESS_SCALE about the card's centre. */
static void hold_begin(card_t * c)
{
    if(!hold_ring) hold_ring = hold_ring_create(c->slot);
    lv_obj_set_parent(hold_ring, c->slot);
    lv_area_t s, b;
    lv_obj_get_coords(c->src, &s);
    lv_obj_get_coords(c->badge, &b);
    int32_t cx = lv_area_get_width(&s) / 2;
    int32_t cy = lv_area_get_height(&s) / 2;
    int32_t bx = (b.x1 + b.x2) / 2 - s.x1;
    int32_t by = (b.y1 + b.y2) / 2 - s.y1;
    int32_t d = (lv_area_get_width(&b) + S(16)) * PRESS_SCALE / LV_SCALE_NONE;
    lv_obj_set_size(hold_ring, d, d);
    lv_obj_set_pos(hold_ring, cx + (bx - cx) * PRESS_SCALE / LV_SCALE_NONE - d / 2,
                   cy + (by - cy) * PRESS_SCALE / LV_SCALE_NONE - d / 2);
    lv_arc_set_value(hold_ring, 0);
    lv_obj_set_hidden(hold_ring, false);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, hold_ring);
    lv_anim_set_exec_cb(&a, hold_exec);
    lv_anim_set_values(&a, 0, HOLD_MS);
    lv_anim_set_duration(&a, HOLD_MS);
    lv_anim_set_user_data(&a, c);
    lv_anim_set_completed_cb(&a, hold_done_cb);
    lv_anim_start(&a);
}

static void card_event_cb(lv_event_t * e)
{
    card_t * c = lv_event_get_user_data(e);
    if(!c->entity || !card_shown(c)) return;   /* not revealed yet */
    switch(lv_event_get_code(e)) {
        case LV_EVENT_PRESSED:
            press_begin(c);
            if(card_opens_dimmer(c)) spec_begin(c);
            if(card_needs_hold(c)) hold_begin(c);
            break;
        case LV_EVENT_RELEASED:
            press_release(c);
            spec_end();
            hold_stop();
            break;
        case LV_EVENT_PRESS_LOST:
        case LV_EVENT_INDEV_RESET:
            press_reset(c);
            spec_end();
            hold_stop();
            break;
        case LV_EVENT_SHORT_CLICKED:
            if(!card_needs_hold(c)) model_toggle(c->entity);
            break;
        case LV_EVENT_LONG_PRESSED:
            if(!card_opens_dimmer(c) || nav_busy()) break;
            press_reset(c);   /* nav copies the screen right away */
            lv_timer_pause(spec_timer);
            spec_on = false;   /* committed */
            ui_open_dimmer(c->entity);
            break;
        default:
            break;
    }
}

/* A press that turns into a scroll springs the card back. */
static void list_scroll_begin_cb(lv_event_t * e)
{
    if(pressed) press_release(pressed);
    spec_end();
    hold_stop();
}

/* ---- card construction ---- */

static lv_obj_t * card_label(lv_obj_t * parent, const lv_font_t * font, int32_t y)
{
    lv_obj_t * label = lv_label_create(parent);   /* colour inherited: CHECKED flips it */
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_align(label, LV_ALIGN_BOTTOM_LEFT, 0, y);
    lv_obj_set_size(label, lv_pct(100), lv_font_get_line_height(font));   /* one line: a long name ends in an
                                                                             ellipsis (the Dimmer shows it all) */
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
    return label;
}

/* One baseline for every kind: the text sits above the level bar slot, empty on switches and covers. */
static void card_src_create(card_t * c)
{
    entity_t * e = c->entity;
    bool level_bar = entity_has_bar(e);

    c->src = theme_plain(cache_stage());
    lv_obj_set_size(c->src, S(T_CARD_W), S(card_h));
    lv_obj_add_style(c->src, &th.st_card, 0);
    lv_obj_add_style(c->src, e->kind == ENT_LIGHT ? &th.st_card_on_warm : &th.st_card_on_teal, LV_STATE_CHECKED);
    lv_obj_add_event_cb(c->src, card_frost_cb, LV_EVENT_DRAW_MAIN_BEGIN, NULL);

    c->badge = theme_plain(c->src);
    lv_obj_set_size(c->badge, S(72), S(72));
    lv_obj_set_style_radius(c->badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(c->badge, lv_color_white(), 0);
    lv_obj_align(c->badge, LV_ALIGN_TOP_LEFT, 0, 0);
    /* Both ink colours are rasterised now, so toggles never hit the SVG path (R6). */
    cache_icon(kind_icon[e->kind], S(40), card_ink(c, true));
    c->icon = theme_icon(c->badge, kind_icon[e->kind], S(40), C_TEXT);
    lv_obj_center(c->icon);

    c->name = card_label(c->src, th.body, -S(48));
    lv_label_set_text(c->name, e->name);
    c->state = card_label(c->src, th.small, -S(18));
    lv_obj_set_style_text_opa(c->state, 190, 0);

    if(level_bar) {
        c->track = theme_plain(c->src);
        lv_obj_set_size(c->track, lv_pct(100), S(6));
        lv_obj_set_style_radius(c->track, S(3), 0);
        lv_obj_set_style_bg_color(c->track, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(c->track, 40, 0);
        lv_obj_align(c->track, LV_ALIGN_BOTTOM_LEFT, 0, 0);
        c->fill = theme_plain(c->track);
        lv_obj_set_height(c->fill, lv_pct(100));
        lv_obj_set_style_radius(c->fill, S(3), 0);
        lv_obj_set_style_bg_color(c->fill, card_ink(c, true), 0);
        lv_obj_set_style_bg_opa(c->fill, 200, 0);
    }
}

static void card_create(card_t * c, entity_t * e)
{
    static const lv_event_code_t codes[] = {
        LV_EVENT_PRESSED, LV_EVENT_RELEASED, LV_EVENT_PRESS_LOST, LV_EVENT_INDEV_RESET,
        LV_EVENT_SHORT_CLICKED, LV_EVENT_LONG_PRESSED,
    };
    c->entity = e;
    c->key = -1;
    c->rev = model_revision();
    card_src_create(c);
    card_apply(c);

    c->slot = theme_plain(list);
    lv_obj_set_size(c->slot, S(T_CARD_W), S(card_h));
    lv_obj_set_clickable(c->slot, true);
    lv_obj_set_overflow_visible(c->slot, true);
    lv_obj_add_event_cb(c->slot, card_ext_cb, LV_EVENT_REFR_EXT_DRAW_SIZE, c);
    c->img = lv_image_create(c->slot);
    lv_obj_set_clickable(c->img, false);
    lv_obj_set_hidden(c->img, true);
    lv_image_set_antialias(c->img, false);   /* press scale: nearest is ~2x cheaper, 0.4 s only */
    lv_obj_set_user_data(c->img, c);

    for(size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        lv_obj_add_event_cb(c->slot, card_event_cb, codes[i], c);
    }
    lv_subject_t * subs[] = { e->on, e->level, e->avail, e->note, e->moving };
    for(size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) lv_subject_add_observer_obj(subs[i], card_observer_cb, c->slot, c);
}

/* The last cell when a room has more than HOME_CARDS_MAX cards: a note, no entity. */
static void card_more_create(card_t * c, int more)
{
    c->entity = NULL;
    c->key = -1;
    c->rev = model_revision();
    c->src = theme_plain(cache_stage());
    lv_obj_set_size(c->src, S(T_CARD_W), S(card_h));
    lv_obj_add_style(c->src, &th.st_card, 0);   /* an off card's frost, no badge: a count, not a device */
    lv_obj_add_event_cb(c->src, card_frost_cb, LV_EVENT_DRAW_MAIN_BEGIN, NULL);
    lv_obj_set_flex_flow(c->src, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(c->src, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(c->src, S(4), 0);
    lv_obj_t * l = theme_label(c->src, th.body, C_TEXT, "");
    lv_label_set_text_fmt(l, "%d more", more);
    theme_label(c->src, th.small, C_DIM, "in Home Assistant");
    c->slot = theme_plain(list);
    lv_obj_set_size(c->slot, S(T_CARD_W), S(card_h));
    c->img = lv_image_create(c->slot);
    lv_obj_set_hidden(c->img, true);
    lv_obj_set_clickable(c->img, false);
}

/* No Home Assistant set up (no areas, no link): a wide card first, the panel's relays under it. */
static bool setup_needed(void)
{
    return model_area_count() == 0 && lv_subject_get_int(model_link) == MODEL_LINK_NONE;
}

static void card_setup_create(card_t * c)
{
    int32_t w = 2 * S(T_CARD_W) + S(T_GAP), h = S(SETUP_H);
    c->entity = NULL;
    c->key = -1;
    c->rev = model_revision();
    c->src = theme_plain(cache_stage());
    lv_obj_set_size(c->src, w, h);
    lv_obj_add_style(c->src, &th.st_card, 0);
    lv_obj_add_event_cb(c->src, card_frost_cb, LV_EVENT_DRAW_MAIN_BEGIN, NULL);
    lv_obj_t * badge = theme_plain(c->src);
    lv_obj_set_size(badge, S(72), S(72));
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(badge, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(badge, 30, 0);
    lv_obj_align(badge, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_center(theme_icon(badge, ICON_HOME, S(40), C_TEXT));
    lv_obj_t * title = theme_label(c->src, th.body, C_TEXT, "Set up Home Assistant");
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, S(96), S(4));
    lv_obj_t * sub = theme_label(c->src, th.small, C_DIM, "Send ha.url and ha.token\nfrom the Muse app or USB");
    lv_obj_set_width(sub, w - S(2 * 24 + 96));
    lv_obj_align(sub, LV_ALIGN_TOP_LEFT, S(96), S(44));
    c->slot = theme_plain(list);
    lv_obj_set_size(c->slot, w, h);
    c->img = lv_image_create(c->slot);
    lv_obj_set_hidden(c->img, true);
    lv_obj_set_clickable(c->img, false);
}

static void card_destroy(card_t * c)
{
    lv_async_call_cancel(card_async_cb, c);
    card_tmp_drop(c);
    if(c->src) lv_obj_delete(c->src);
    if(c->slot) lv_obj_delete(c->slot);
    lv_memzero(c, sizeof(*c));
}

/* Places each stage tree at its sheet coordinates; box = card + its shadow (same in both states, R4). */
static void card_place(card_t * c)
{
    lv_area_t s, l;
    lv_obj_get_coords(c->slot, &s);
    lv_obj_get_coords(list, &l);
    int32_t x = s.x1 - l.x1;
    int32_t y = s.y1 - l.y1 + lv_obj_get_scroll_y(list) + sheet_ext;
    lv_obj_set_pos(c->src, x, y);
    lv_obj_update_layout(c->src);
    int32_t ext = lv_obj_get_ext_draw_size(c->src);
    c->box = (lv_area_t){ x - ext, y - ext, x + lv_obj_get_width(c->src) - 1 + ext, y + lv_obj_get_height(c->src) - 1 + ext };
    lv_obj_refresh_ext_draw_size(c->slot);
}

/* ---- rooms: the cards of the shown room ---- */

static void empty_update(void)
{
    if(!empty_title || build_pending) return;
    char title[96] = "", line[96] = "";
    int room = lv_subject_get_int(model_room);
    int32_t link = lv_subject_get_int(model_link);
    if(ncards == 0) {   /* never without Home Assistant set up: the setup card is there (card_setup_create) */
        if(model_area_count() > 0) {
            lv_snprintf(title, sizeof(title), "No devices in %s", model_area_name(room));
            lv_snprintf(line, sizeof(line), "Add them to this area in Home Assistant");
        }
        else if(link == MODEL_LINK_AUTH_FAILED) {
            lv_snprintf(title, sizeof(title), "Home Assistant rejected the token");
            lv_snprintf(line, sizeof(line), "Send a new ha.token from the Muse app or USB");
        }
        else if(link == MODEL_LINK_OFFLINE || link == MODEL_LINK_TOO_LARGE) {
            lv_snprintf(title, sizeof(title), "Home Assistant is offline");
            lv_snprintf(line, sizeof(line), "Rooms appear once it answers");
        }
        else lv_snprintf(title, sizeof(title), "Connecting to Home Assistant\u2026");
    }
    bool hide = ncards > 0;
    if(lv_obj_is_hidden(empty_title) == hide && lv_streq(lv_label_get_text(empty_title), title) &&
       lv_streq(lv_label_get_text(empty_sub), line)) return;
    nav_mark_dirty(NAV_HOME, empty_title);
    nav_mark_dirty(NAV_HOME, empty_sub);
    lv_label_set_text(empty_title, title);
    lv_label_set_text(empty_sub, line);
    lv_obj_set_hidden(empty_title, hide);
    lv_obj_set_hidden(empty_sub, hide || !line[0]);
    lv_obj_update_layout(empty_title);
    nav_mark_dirty(NAV_HOME, empty_title);
    nav_mark_dirty(NAV_HOME, empty_sub);
}

static void cards_build(void)
{
    entity_t * ents[HOME_CARDS_MAX];
    int room = lv_subject_get_int(model_room);
    int n = model_room_cards(room, ents, HOME_CARDS_MAX);
    built_room = room;
    built_rev = model_revision();
    built_setup = setup_needed();
    if(built_setup) card_setup_create(&cards[ncards++]);
    for(int i = 0; i < LV_MIN(n, HOME_CARDS_MAX); i++) card_create(&cards[ncards++], ents[i]);
    if(n > HOME_CARDS_MAX) card_more_create(&cards[ncards++], n - HOME_CARDS_MAX);
}

static void header_refresh(void);
static void sheet_layout(bool all);

/* A live rebuild after its first frame, one iteration each: the new cards, then their layout (the sheet hidden until
 * the bands of its first screen are composed in idle steps). Nothing of it shows before the reveal: no redraw. */
static void rebuild_quiet(bool on)
{
    lv_display_t * d = lv_obj_get_display(list);
    if(shown_rows == 0) lv_display_enable_invalidation(d, !on);
}

static void rebuild_cards(void)
{
    rebuild_quiet(true);
    for(int i = 0; i < ncards; i++) card_destroy(&cards[i]);
    ncards = 0;
    cards_build();
    lv_obj_update_layout(list);   /* here, not in the next refresh: the new slots' layout must not redraw */
    rebuild_quiet(false);
    build_phase = 1;
}

static void rebuild_layout(bool parked)
{
    rebuild_quiet(!parked);
    lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF);
    sheet_layout(parked);
    if(!parked) rebuild_quiet(false);
    build_pending = false;
    empty_update();
    header_refresh();
}

/* Whatever is left of a rebuild, now (parked: the sheet composed whole). */
static void cards_rebuild(bool parked)
{
    if(build_timer) {
        lv_timer_delete(build_timer);
        build_timer = NULL;
    }
    uint64_t t0 = pace_now_ns();
    if(build_phase == 0) rebuild_cards();
    rebuild_layout(parked);
    cache_bake_record("home room rebuilds", pace_now_ns() - t0, 0);
}

static void build_timer_cb(lv_timer_t * t)
{
    uint64_t t0 = pace_now_ns();
    if(build_phase == 0) rebuild_cards();
    else {
        lv_timer_delete(t);
        build_timer = NULL;
        rebuild_layout(false);
    }
    cache_bake_record("home room rebuilds", pace_now_ns() - t0, 0);
}

/* The room or the catalogue changed: new cards. Live, the first frame shows the new header over the wallpaper and the
 * cards follow (cards_rebuild); parked, it is all done now and reported to nav. */
static void home_rebuild(void)
{
    rebuild_queued = false;
    if(built_room == lv_subject_get_int(model_room) && built_rev == model_revision() && built_setup == setup_needed()) return;
    if(pressed) press_reset(pressed);
    spec_end();
    hold_stop();
    if(hold_ring) {
        lv_obj_delete(hold_ring);   /* it lives on a card's slot */
        hold_ring = NULL;
    }
    bool parked = !live;
    if(parked) {
        nav_mark_dirty(NAV_HOME, view);
        nav_mark_dirty(NAV_HOME, header_glass[0]);
    }
    built_room = lv_subject_get_int(model_room);
    built_rev = model_revision();
    build_pending = true;
    build_phase = 0;
    if(parked) {
        cards_rebuild(true);
        nav_mark_dirty(NAV_HOME, view);
        nav_mark_dirty(NAV_HOME, header_glass[0]);
        return;
    }
    if(compose_timer) {   /* the old room's strips are moot */
        lv_timer_delete(compose_timer);
        compose_timer = NULL;
    }
    shown_rows = 0;   /* the old cards stay (unshown, untouchable) until the next iteration replaces them */
    view_fit();
    header_refresh();
    if(!build_timer) build_timer = lv_timer_create(build_timer_cb, 1, NULL);   /* not an async call: that would run in
                                                                                  this same timer pass */
}

static void rebuild_async_cb(void * user_data)
{
    home_rebuild();
}

static void rooms_observer_cb(lv_observer_t * o, lv_subject_t * s)
{
    if(!sheet || rebuild_queued) return;
    if(built_room == lv_subject_get_int(model_room) && built_rev == model_revision() && built_setup == setup_needed()) {
        empty_update();
        return;
    }
    rebuild_queued = true;
    lv_async_call(rebuild_async_cb, NULL);
}

/* ---- list ---- */

/* Sizes the sheet for the cards (it grows, never shrinks: rows past the wallpaper scene repeat its last row, C_BG),
 * places them and composes: everything now (all), else the visible strips now and the rest in idle steps. */
static void sheet_layout(bool all)
{
    lv_obj_update_layout(list);
    int32_t h = lv_obj_get_height(list) + lv_obj_get_scroll_bottom(list) + 2 * sheet_ext;
    if(!sheet || (int32_t)sheet->header.h < h) {
        if(sheet) {
            lv_image_set_src(sheet_img, NULL);
            lv_image_cache_drop(sheet);
            cache_buf_destroy(sheet);
        }
        sheet = cache_buf_new(th.w, h, CACHE_CF_OPAQUE);
        lv_free(band_done);
        bands_n = (h + BAND_H - 1) / BAND_H;
        band_done = lv_malloc_zeroed((size_t)bands_n);
        LV_ASSERT_MALLOC(band_done);
    }
    for(int i = 0; i < ncards; i++) {
        card_place(&cards[i]);
        lift_w = LV_MAX(lift_w, lv_area_get_width(&cards[i].box));
        lift_h = LV_MAX(lift_h, lv_area_get_height(&cards[i].box));
    }
    lv_memzero(band_done, (size_t)bands_n);
    if(all) {
        lv_area_t whole = { 0, 0, th.w - 1, (int32_t)sheet->header.h - 1 };
        sheet_compose(&whole);
        lv_memset(band_done, 1, (size_t)bands_n);
        shown_rows = INT32_MAX;
        view_fit();
    }
    else {
        shown_rows = 0;   /* revealed a card row at a time as the bands compose, a band per loop iteration */
        view_fit();
        if(!compose_timer) compose_timer = lv_timer_create(compose_timer_cb, COMPOSE_REVEAL_MS, NULL);
        lv_timer_set_period(compose_timer, COMPOSE_REVEAL_MS);
    }
    lv_image_set_src(sheet_img, sheet);
    lv_obj_invalidate(view);
}

static void sheet_create(void)
{
    sheet_ext = S(SHEET_EXT);
    sheet_vy0 = lv_obj_get_y(view) - sheet_ext;
    sheet_img = lv_image_create(view);
    lv_obj_set_clickable(sheet_img, false);
    lv_obj_set_pos(sheet_img, 0, -sheet_ext);
    cache_set_opaque(sheet_img);
    uint64_t t0 = pace_now_ns();
    sheet_layout(true);
    cache_bake_record("home sheet", pace_now_ns() - t0, sheet->data_size);
}

static void list_create(lv_obj_t * screen)
{
    /* The list starts below the opaque glass header (same pixels as scrolling under it), so the
     * header is outside the scroll dirty area. The sheet viewport sits under it, same rect. */
    int32_t top = S(T_HEADER_H);
    view = theme_plain(screen);
    lv_obj_set_pos(view, 0, top);
    lv_obj_set_size(view, th.w, th.h - top);
    lv_obj_set_clickable(view, false);

    shade_strip = bake_ramp_strip(S(SHADE_H), lv_color_black(), 110, false);
    shade = theme_plain(screen);
    lv_obj_set_pos(shade, 0, top);
    lv_obj_set_size(shade, th.w, S(SHADE_H));
    lv_obj_set_clickable(shade, false);
    lv_obj_set_hidden(shade, true);
    lv_obj_add_event_cb(shade, shade_draw_cb, LV_EVENT_DRAW_MAIN, NULL);

    list = theme_plain(screen);
    lv_obj_set_pos(list, 0, top);
    lv_obj_set_size(list, th.w, th.h - top);
    lv_obj_set_scrollable(list, true);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_elastic(list, true);
    lv_obj_set_scroll_momentum(list, true);
    lv_obj_set_style_pad_top(list, S(200) - top, 0);
    lv_obj_set_style_pad_bottom(list, S(T_DOTS_H), 0);   /* the last row ends above the page dots */
    lv_obj_set_style_pad_hor(list, S(T_MARGIN), 0);
    lv_obj_set_style_pad_row(list, S(T_GAP), 0);
    lv_obj_set_style_pad_column(list, S(T_GAP), 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_add_event_cb(list, sheet_follow_cb, LV_EVENT_SCROLL, NULL);
    dim_timer = lv_timer_create(dim_timer_cb, DIM_REST_MS, NULL);
    lv_timer_pause(dim_timer);
    spec_timer = lv_timer_create(spec_timer_cb, SPEC_DELAY, NULL);
    lv_timer_pause(spec_timer);
    lv_obj_add_event_cb(list, list_scroll_begin_cb, LV_EVENT_SCROLL_BEGIN, NULL);

    /* Every kind's icon in each ink it can show (off, on, unavailable) now: a rebuild for another room never
     * rasterises at run time (R6). */
    static const icon_t icons[] = { ICON_BULB, ICON_PLUG, ICON_FAN, ICON_BLINDS };
    for(size_t i = 0; i < sizeof(icons) / sizeof(icons[0]); i++) {
        cache_icon(icons[i], S(40), C_TEXT);
        cache_icon(icons[i], S(40), icons[i] == ICON_BULB ? C_DARK_TEXT : C_TEAL_TEXT);
        cache_icon(icons[i], S(40), C_DIM);
    }
    cache_icon(ICON_HOME, S(40), C_TEXT);   /* the setup card */
    cards_build();
    sheet_create();

    /* From the end of the last full row (square 640, portrait 1184) to the bottom edge, over the list: at rest
     * the same pixels as the scrim in the other pages' wallpaper, so a page swipe has no seam there. */
    int32_t fh = cache_scrim_h();
    fade_strip = bake_ramp_strip(fh, C_BG, CACHE_SCRIM_OPA, true);
    lv_obj_t * fade = theme_plain(screen);
    lv_obj_set_pos(fade, 0, th.h - fh);
    lv_obj_set_size(fade, th.w, fh);
    lv_obj_set_clickable(fade, false);
    lv_obj_add_event_cb(fade, fade_draw_cb, LV_EVENT_DRAW_MAIN, NULL);

    /* A room without cards, or no house yet: two centred lines over the empty list. */
    int32_t mid = (S(T_HEADER_H) + th.h - S(T_DOTS_H)) / 2;
    empty_title = theme_label(screen, th.body, C_TEXT, "");
    lv_obj_set_width(empty_title, th.w - 2 * S(T_MARGIN));
    lv_obj_set_style_text_align(empty_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(empty_title, LV_ALIGN_TOP_MID, 0, mid - S(44));
    empty_sub = theme_label(screen, th.small, C_DIM, "");
    lv_obj_set_width(empty_sub, th.w - 2 * S(T_MARGIN));
    lv_obj_set_style_text_align(empty_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(empty_sub, LV_ALIGN_TOP_MID, 0, mid + S(4));
    lv_obj_set_hidden(empty_title, true);
    lv_obj_set_hidden(empty_sub, true);
    empty_update();
    lv_subject_add_observer_obj(model_room, rooms_observer_cb, list, NULL);
    lv_subject_add_observer_obj(model_rev, rooms_observer_cb, list, NULL);
    lv_subject_add_observer_obj(model_link, rooms_observer_cb, list, NULL);
}

/* ---- header ---- */

/* Negative: a time the panel doesn't know yet (a device before its clock is set): no time rather than a wrong one. */
static void clock_observer_cb(lv_observer_t * o, lv_subject_t * s)
{
    char buf[8] = "";
    int32_t m = lv_subject_get_int(s);
    if(m >= 0) lv_snprintf(buf, sizeof(buf), "%02d:%02d", (int)(m / 60 % 24), (int)(m % 60));
    label_set(lv_observer_get_target_obj(o), buf);
}

static int32_t text_w(const char * text)
{
    lv_point_t p;
    lv_text_get_size(&p, text, th.small, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return p.x;
}

static void hdr_mark(void)
{
    nav_mark_dirty(NAV_HOME, sub);
    nav_mark_dirty(NAV_HOME, chev);
    nav_mark_dirty(NAV_HOME, clim_lbl);
    nav_mark_dirty(NAV_HOME, off_dot);
    nav_mark_dirty(NAV_HOME, off_lbl);
}

/* "Reception ⌄  ·  23.1°  ·  51%": the room name (it ellipsises first), its chevron when the house has more than one
 * area, the room's climate, or "Offline" while Home Assistant is not connected. A one-area house shows one label,
 * "Living room  ·  20.3°  ·  44%", as before rooms existed. The line's end lies under the assistant slot's corner: the
 * presence drops its snapshot of it before the repaint. */
static void header_refresh(void)
{
    if(!sub) return;
    int room = lv_subject_get_int(model_room);
    const char * name = model_area_name(room);
    int32_t link = lv_subject_get_int(model_link);
    bool offline = link != MODEL_LINK_ONLINE && link != MODEL_LINK_NONE;
    bool picker = model_area_count() > 1;
    char clim[40] = "";
    char temp[16] = "";
    if(lv_subject_get_int(model_climate) >= 0 && lv_subject_get_int(model_climate_avail) != MODEL_UNAVAILABLE) {
        int32_t t = lv_subject_get_int(model_temp_x10);
        int32_t h = lv_subject_get_int(model_humidity);
        if(t != INT32_MIN) lv_snprintf(temp, sizeof(temp), "%d.%d°", (int)(t / 10), (int)LV_ABS(t % 10));
        if(t != INT32_MIN && h >= 0) lv_snprintf(clim, sizeof(clim), "%s  ·  %d%%", temp, (int)h);
        else lv_strlcpy(clim, temp, sizeof(clim));
    }
    char key[96];
    lv_snprintf(key, sizeof(key), "%s|%d|%d|%s", name, (int)offline, (int)picker, clim);
    if(lv_streq(key, hdr_key)) return;
    lv_strlcpy(hdr_key, key, sizeof(hdr_key));
    assist_backdrop_changed();
    hdr_mark();
    if(!picker && !offline) {
        char line[96];
        if(clim[0]) lv_snprintf(line, sizeof(line), "%s  ·  %s", name, clim);
        else lv_snprintf(line, sizeof(line), "%s", name);
        lv_obj_set_width(sub, S(SUB_W));
        lv_label_set_text(sub, line);
        lv_obj_set_hidden(chev, true);
        lv_obj_set_hidden(clim_lbl, true);
        lv_obj_set_hidden(off_dot, true);
        lv_obj_set_hidden(off_lbl, true);
        hdr_mark();
        return;
    }
    char right[48] = "";
    int32_t chev_w = picker ? S(4) + S(CHEV_PX) : 0;
    if(!offline && clim[0]) {   /* a long room name keeps the temperature and drops the humidity first */
        lv_snprintf(right, sizeof(right), "  ·  %s", clim);
        if(text_w(name) + chev_w + text_w(right) > S(SUB_W)) lv_snprintf(right, sizeof(right), "  ·  %s", temp);
    }
    int32_t right_w = right[0] ? text_w(right) : 0;
    if(offline) right_w = S(OFF_GAP) + S(10) + S(6) + text_w("Offline");
    int32_t name_w = LV_MAX(LV_MIN(text_w(name) + 1, S(SUB_W) - right_w - chev_w), S(40));
    lv_obj_set_width(sub, name_w);
    lv_label_set_text(sub, name);
    int32_t lh = lv_font_get_line_height(th.small);
    int32_t x = S(SUB_X) + name_w;
    lv_obj_set_hidden(chev, !picker);
    if(picker) {
        lv_obj_set_pos(chev, x + S(4), S(SUB_Y) + (lh - S(CHEV_PX)) / 2);
        x += chev_w;
    }
    lv_obj_set_hidden(clim_lbl, right[0] == '\0');
    lv_label_set_text(clim_lbl, right);
    lv_obj_set_pos(clim_lbl, x, S(SUB_Y));
    x += right[0] ? text_w(right) : 0;
    lv_obj_set_hidden(off_dot, !offline);
    lv_obj_set_hidden(off_lbl, !offline);
    if(offline) {
        lv_obj_set_pos(off_dot, x + S(OFF_GAP), S(SUB_Y) + (lh - S(10)) / 2);
        lv_obj_set_pos(off_lbl, x + S(OFF_GAP + 16), S(SUB_Y));
    }
    hdr_mark();
}

static void header_observer_cb(lv_observer_t * o, lv_subject_t * s)
{
    header_refresh();
}

static void room_tap_cb(lv_event_t * e)
{
    if(model_area_count() > 1 && !nav_busy()) ui_open_room_picker(false);
}

/* The chip is content-sized: its box changes with the text. Hidden when the backend has no power figure (-1). */
static void power_observer_cb(lv_observer_t * o, lv_subject_t * s)
{
    char buf[16];
    lv_obj_t * label = lv_observer_get_target_obj(o);
    int32_t w = lv_subject_get_int(s);
    bool hide = w < 0;
    if(hide != lv_obj_is_hidden(power_chip)) {
        nav_mark_dirty(NAV_HOME, power_chip);
        lv_obj_set_hidden(power_chip, hide);
    }
    if(hide) return;
    lv_snprintf(buf, sizeof(buf), "%d W", (int)w);
    if(strcmp(lv_label_get_text(label), buf) == 0) return;
    nav_mark_dirty(NAV_HOME, lv_obj_get_parent(label));
    lv_label_set_text(label, buf);
    nav_mark_dirty(NAV_HOME, lv_obj_get_parent(label));
}

/* Settings is not Home's neighbour, so it is pre-rendered from the press: the click slides in a ready page. */
static void settings_cb(lv_event_t * e)
{
    switch(lv_event_get_code(e)) {
        case LV_EVENT_PRESSED:
            nav_prewarm(NAV_SETTINGS);
            break;
        case LV_EVENT_RELEASED:
        case LV_EVENT_PRESS_LOST:
        case LV_EVENT_INDEV_RESET:
            nav_prewarm_release();
            break;
        case LV_EVENT_CLICKED:
            ui_open_settings();
            break;
        default:
            break;
    }
}

static void power_chip_create(lv_obj_t * parent)
{
    lv_obj_t * chip = theme_plain(parent);
    lv_obj_set_size(chip, LV_SIZE_CONTENT, S(48));
    lv_obj_set_style_radius(chip, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(chip, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(chip, 30, 0);
    lv_obj_set_style_border_color(chip, lv_color_white(), 0);
    lv_obj_set_style_border_opa(chip, 34, 0);
    lv_obj_set_style_border_width(chip, 1, 0);
    lv_obj_set_style_pad_hor(chip, S(16), 0);
    lv_obj_set_style_pad_column(chip, S(8), 0);
    lv_obj_set_flex_flow(chip, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(chip, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(chip, LV_ALIGN_TOP_RIGHT, -(th.w - S(600)), S(64));
    power_chip = chip;

    theme_icon(chip, ICON_BOLT, S(22), C_WARM_A);
    lv_obj_t * watts = theme_label(chip, th.small, C_TEXT, "");
    lv_subject_add_observer_obj(model_power_w, power_observer_cb, watts, NULL);
}

static void header_create(lv_obj_t * screen)
{
    lv_area_t a = { 0, 0, th.w - 1, S(T_HEADER_H) - 1 };
    lv_obj_t * header = cache_glass_panel(screen, &a, 0);
    header_glass[0] = header;
    lv_obj_set_style_border_side(header, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_opa(header, 40, 0);

    lv_obj_t * clock = theme_label(header, th.large, C_TEXT, "");
    lv_obj_set_style_text_letter_space(clock, -S(1), 0);
    lv_obj_set_pos(clock, S(32), S(40));
    lv_subject_add_observer_obj(model_clock_min, clock_observer_cb, clock, NULL);

    sub = theme_label(header, th.small, C_DIM, "");
    lv_obj_set_pos(sub, S(SUB_X), S(SUB_Y));
    lv_obj_set_size(sub, S(SUB_W), lv_font_get_line_height(th.small));   /* one line; fixed: no relayout per update */
    lv_label_set_long_mode(sub, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_clickable(sub, true);   /* the room picker (more than one area) */
    lv_obj_set_ext_click_area(sub, S(16));
    lv_obj_add_event_cb(sub, room_tap_cb, LV_EVENT_CLICKED, NULL);
    chev = theme_icon(header, ICON_CHEVRON_DOWN, S(CHEV_PX), C_DIM);
    lv_obj_set_hidden(chev, true);
    clim_lbl = theme_label(header, th.small, C_DIM, "");
    lv_obj_set_hidden(clim_lbl, true);
    off_dot = theme_plain(header);
    lv_obj_set_clickable(off_dot, false);
    lv_obj_set_size(off_dot, S(10), S(10));
    lv_obj_set_style_radius(off_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(off_dot, AMBER, 0);
    lv_obj_set_style_bg_opa(off_dot, LV_OPA_COVER, 0);
    lv_obj_set_hidden(off_dot, true);
    off_lbl = theme_label(header, th.small, C_DIM, "Offline");
    lv_obj_set_hidden(off_lbl, true);
    lv_subject_t * subs[] = { model_temp_x10, model_humidity, model_climate, model_climate_avail, model_room, model_link,
                              model_rev };
    for(size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) lv_subject_add_observer_obj(subs[i], header_observer_cb, sub, NULL);

    power_chip_create(header);

    lv_obj_t * btn = theme_glass_button(header, ICON_SETTINGS, S(72), S(32));
    header_glass[1] = btn;
    lv_obj_set_pos(btn, S(616), S(52));
    lv_obj_add_event_cb(btn, settings_cb, LV_EVENT_ALL, NULL);
}

/* Parked, Home is a snapshot: the strips still to compose go in now, before nav copies it. */
static void live_cb(nav_id_t id, bool on)
{
    live = on;
    if(!on && build_pending) cards_rebuild(true);
    if(!on && compose_timer) bands_all();
    assist_home_live(on);
}

void scr_home_create(lv_obj_t * screen)
{
    if(th.square) card_h = CARD_H_SQ;
    screen_obj = screen;
    list_create(screen);
    header_create(screen);
    nav_set_live_cb(NAV_HOME, live_cb);
}

int scr_home_cards(entity_t ** out, int max)
{
    int n = 0;
    for(int i = 0; i < ncards; i++) {
        if(!cards[i].entity) continue;
        if(n < max && out) out[n] = cards[i].entity;
        n++;
    }
    return n;
}

bool scr_home_card_area(const entity_t * e, lv_area_t * out)
{
    for(int i = 0; i < ncards; i++) {
        if(cards[i].entity != e) continue;
        lv_obj_get_coords(cards[i].slot, out);
        return true;
    }
    return false;
}

bool scr_home_card_text(const entity_t * e, const char ** name, const char ** state)
{
    for(int i = 0; i < ncards; i++) {
        if(cards[i].entity != e) continue;
        if(name) *name = lv_label_get_text(cards[i].name);
        if(state) *state = lv_label_get_text(cards[i].state);
        return true;
    }
    return false;
}

lv_area_t scr_home_room_area(void)
{
    lv_area_t a = { 0 };
    if(sub) lv_obj_get_coords(sub, &a);
    return a;
}

bool scr_home_composing(void)
{
    return compose_timer != NULL || rebuild_queued || build_pending;
}

bool scr_home_ready(void)
{
    return !rebuild_queued && !build_pending && shown_rows == INT32_MAX;
}

void scr_home_scroll_to(int32_t y, bool anim)
{
    if(list) lv_obj_scroll_to_y(list, y, anim ? LV_ANIM_ON : LV_ANIM_OFF);
}

lv_obj_t * scr_home_header(void)
{
    return header_glass[0];
}

lv_area_t scr_home_assist_box(void)
{
    lv_area_t a = { S(ASSIST_X), S(ASSIST_Y), S(ASSIST_X + ASSIST_PX) - 1, S(ASSIST_Y + ASSIST_PX) - 1 };
    return a;
}

bool scr_home_busy(void)
{
    return !live || !list || lv_obj_is_scrolling(list) || !lv_timer_get_paused(dim_timer) || lift_buf;
}
