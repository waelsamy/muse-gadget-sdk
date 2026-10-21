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
 * The assistant's surfaces (assist.h). The header slot is a transparent clickable child of Home's glass header with the
 * presence centred in it; it owns its drags (nav_claim_drag), so a hold that wanders never turns into a page swipe. A
 * pose timer ticks the presence at the mode's rate while assist_pose_due() (it runs only while assist is active, the
 * presence docked and Home live); after a gap (a slide, a scroll, another page) the presence is told its backdrop may
 * have changed, and Home tells it when its header dims (assist_backdrop_changed).
 *
 * The sheet is three objects on the overlay: the catcher (transparent, full screen, clickable only while the sheet is
 * up: toggling that does not repaint, hiding it would; its shade, a static dim over the page below Home's header,
 * spreads up from the card once it rests and goes as it starts to fall), the card (cached glass dimmed for the text, or
 * an opaque panel) and, while the sheet has it, the presence. The card is created at its resting place, so its crop is
 * baked with the other glass (its dim and tint blended in, cache_glass_bake_face: a frame of it is one opaque blit),
 * and only ever moves at that size: cache.c draws a crop wherever its object is and gates only a size change (R3), so
 * while the card slides its blurred wallpaper slides with it (a moving pane rather than a window onto the wallpaper,
 * under the dim and for half a second), and at rest it is exact. Its redraws are cut so the page under it is drawn only
 * where it shows (card_move). One spring progress (sheet_p) places the card and the presence: from Home the presence
 * flies from the slot to the holder at 96 px and presence_set_px() grows it to 176 px as the card arrives (GROW_P),
 * over another page it rides in the holder. The card's content is hidden while it moves. A sheet timer ticks the
 * presence at 30 Hz while the sheet has it; a press on it in the card holds to talk like the slot.
 */
#include "ui.h"
#include "src/core/lv_obj_draw_private.h"   /* lv_obj_get_ext_draw_size: the presence's redraw box */

#define SLOT_HIT      12    /* hit area past the box on each side (the slot itself reaches ASSIST_SLOT_PAD) */
#define IDLE_MS       100   /* pose period in IDLE and OFF (10 Hz) */
#define ACTIVE_MS     50    /* in the active modes (20 Hz) */
#define SHEET_MS      33    /* the sheet's presence (30 Hz: the 176 px orb's own rate) */
#define CARD_X        16    /* the card, token px: 16 from the sides and the bottom of the screen */
#define CARD_W        688
#define CARD_H        392
#define CARD_R        40
#define CARD_DIM      120   /* C_BG over its glass, for the text */
#define CARD_FILL     0x161b26   /* the opaque card (assist_set_sheet_glass(false)) */
#define SHADE_OPA     100   /* black over the page behind the sheet */
#define SHADE_STEPS   4     /* frames it spreads up over (a band of the page redrawn per frame) */
#define HOLD_X        24    /* the presence's holder in the card (its halo as far from the left edge as the top) */
#define HOLD_Y        24
#define HOLD_PX       176
#define GROW_P        800   /* a flying presence grows from 96 px once the rise passes this (permille) */
#define TEXT_X        216   /* title, caption and chips in the card */
#define TITLE_Y       28
#define CAPTION_Y     84
#define CAPTION_W     456
#define CAPTION_LINES 5
#define CHIP_Y        300
#define CHIP_H        52
#define CHIP_ICON     24
#define CHIP_PAD      16
#define CHIP_GAP      12
#define CHIP_MORE_W   80    /* room kept beside an important chip for "+n" */
#define DRAG_SLOP     8     /* px before a press on the card drags it */
#define FLICK_V       800   /* px/s down: a release this fast dismisses */

/* The icons a chip shows (rasterised by assist_create, R6): the entity kinds' (entity_kind_t order), then the others
 * assist_chip_text takes; any other icon shows as ICON_CHIP. */
static const icon_t chip_icons[] = { ICON_BULB, ICON_PLUG, ICON_FAN, ICON_BLINDS, ICON_THERMO, ICON_SHIELD, ICON_CHIP };
#define CHIP_ICONS ((int)(sizeof(chip_icons) / sizeof(chip_icons[0])))

static presence_t own;       /* from presence_default(), unless the host passed its own */
static presence_t * pres;
static lv_obj_t * slot;
static lv_obj_t * overlay;
static lv_timer_t * pose_timer;
static int32_t slot_px;      /* the presence's diameter in the slot (the box's width) */
static assist_talk_cb_t talk_cb;
static const lv_font_t * caption_font;
static char name[32] = "Assistant";
static uint32_t hold_ms;
static uint32_t pose_ms;     /* lv_tick of the last pose */
static uint32_t ticks;
static int create_step;
static presence_state_t mode;
static float level;
static bool active;
static bool taken;
static bool talking;
static bool posed;           /* the last pose timer call ticked: false after a gap */
static bool home_live;       /* assist_home_live() */

static lv_obj_t * catcher;
static lv_obj_t * shade;
static lv_timer_t * shade_timer;
static int32_t shade_top;    /* the shade's top once spread (display row) */
static bool spreading;       /* the shade is on its way (shade_timer) */
static lv_obj_t * card;
static lv_obj_t * title;     /* the card's content (hidden while it moves): title, caption, chip row */
static lv_obj_t * caption;
static lv_obj_t * row;
static lv_obj_t * chips[2];  /* the newest or the important one, and "+n" beside an important one */
static lv_timer_t * sheet_timer;
static lv_timer_t * hold_timer;
static lv_point_t org;       /* where the overlay's content starts on the display */
static lv_point_t from;      /* the slot's centre, where a flying presence starts */
static int32_t sheet_p;      /* 0 down .. 1000 resting: the spring's var */
static int32_t rest_y;       /* the card's top at rest and down, display px */
static int32_t off_y;
static uint32_t sheet_ms;    /* lv_tick of the last sheet tick */
static uint32_t more;        /* chips after the important one */
static char notice[48];      /* what chips[0] did, the caption in notice mode ("Turned on Kitchen") */
static bool glass = true;
static bool cap_set;         /* the caption is the host's (else a muted prompt, a notice or nothing) */
static bool shown;           /* rising, resting or held */
static bool aboard;          /* the presence is the sheet's (on the overlay, in the holder or flying) */
static bool flying;          /* it moves between the slot and the holder with sheet_p */
static bool grown;           /* a flying presence asked for its holder size (else it is at the slot's) */
static bool dismissed;       /* by the user or the host: no rise until IDLE, or a hold on the presence that listens */
static bool preview;
static bool vip;             /* chips[0] is an important chip */
static struct {
    bool on;
    bool moved;
    bool talk;               /* the press is on the presence: a hold to talk, not a drag */
    int32_t y0;
    int32_t p0;
    int32_t last;
    uint32_t t;
    float vy;                /* px/s, down positive */
} drag;

static bool mode_active(presence_state_t s)
{
    return s != PRESENCE_IDLE && s != PRESENCE_OFF;
}

/* The sheet goes hold_ms after these: the turn is over, or its failure has been shown. */
static bool mode_holds(presence_state_t s)
{
    return s == PRESENCE_IDLE || s == PRESENCE_ERROR;
}

static lv_obj_t * layer(void)
{
    return overlay ? overlay : lv_layer_top();
}

/* A presence at the slot's size centred in the slot (not drawn yet); one already springing to that size keeps its
 * spring (a sheet presence shrinking on its way back). */
static void seat(presence_t * p)
{
    lv_obj_t * obj = presence_obj(p);
    if(!obj) return;
    presence_info_t info;
    presence_info(p, &info);
    if(info.px != slot_px) presence_set_px(p, slot_px, false);
    presence_info(p, &info);
    if(lv_obj_get_parent(obj) != slot) lv_obj_set_parent(obj, slot);
    lv_obj_set_pos(obj, S(ASSIST_SLOT_PAD) + (slot_px - info.px) / 2, S(ASSIST_SLOT_PAD) + (slot_px - info.px) / 2);
}

/* The pose timer runs only while a pose can be due soon: active, docked and Home live (a scroll or a slide in between
 * only skips ticks). */
static void timer_sync(void)
{
    if(!pose_timer) return;
    if(active && home_live && !taken && !aboard) lv_timer_resume(pose_timer);
    else lv_timer_pause(pose_timer);
}

/* A presence onto the overlay where it is on screen now (over whatever page is current). Placed by its coordinates
 * at (0, 0) there, so the overlay's padding, border and scroll do not shift it. */
static void undock(presence_t * p)
{
    lv_obj_t * obj = presence_obj(p);
    if(!obj) return;
    lv_area_t c, z;
    lv_obj_update_layout(obj);
    lv_obj_get_coords(obj, &c);
    lv_obj_set_parent(obj, layer());
    lv_obj_set_pos(obj, 0, 0);
    lv_obj_update_layout(obj);
    lv_obj_get_coords(obj, &z);
    lv_obj_set_pos(obj, c.x1 - z.x1, c.y1 - z.y1);
    presence_backdrop_changed(p);
}

static void talk(bool down)
{
    if(down == talking) return;
    talking = down;
    if(down && !taken) {
        presence_poke(pres);
        if(!aboard && pose_timer) lv_timer_ready(pose_timer);   /* the poke shows on the next frame, not 100 ms later */
    }
    if(talk_cb) talk_cb(down);
}

static void slot_event_cb(lv_event_t * e)
{
    switch(lv_event_get_code(e)) {
        case LV_EVENT_PRESSED:   /* off (asleep, unreachable): no hold, e.g. from the touch that wakes the panel */
            if(active) talk(true);
            break;
        case LV_EVENT_RELEASED:
        case LV_EVENT_PRESS_LOST:
        case LV_EVENT_INDEV_RESET:
            talk(false);
            break;
        default:
            break;
    }
}

static void pose_timer_cb(lv_timer_t * t)
{
    if(!assist_pose_due() || !presence_busy(pres)) {
        posed = false;
        return;
    }
    presence_info_t info;
    presence_info(pres, &info);
    uint32_t period = mode_active(info.state) || talking ? ACTIVE_MS : IDLE_MS;
    lv_timer_set_period(t, period);
    if(!posed) presence_backdrop_changed(pres);
    uint32_t ms = posed ? LV_MIN(lv_tick_elaps(pose_ms), 2 * period) : period;
    posed = true;
    pose_ms = lv_tick_get();
    presence_tick(pres, ms);
    ticks++;
}

/* Assist's own presence deleted with its parent (an overlay, or a host's screen, while taken): the handle goes too
 * (dock() makes it again). */
static void own_delete_cb(lv_event_t * e)
{
    own.inst = NULL;
}

/* Assist's own presence, in the slot, or on the overlay at the slot's place while the presence is taken. */
static void own_create(void)
{
    own = presence_create(NULL, slot, slot_px);
    if(presence_obj(&own)) lv_obj_add_event_cb(presence_obj(&own), own_delete_cb, LV_EVENT_DELETE, NULL);
    if(!taken) return;
    seat(&own);
    undock(&own);
}

/* The presence in the slot, its frame built without time passing, so a parked Home's snapshot (patched by the caller)
 * shows it: the one tick outside the pose gating, a single redraw. Assist's own deleted meanwhile is made again. */
static void dock(void)
{
    if(pres == &own && !own.inst) {
        own_create();
        presence_set_state(&own, mode, false);
        presence_set_level(&own, level);
    }
    if(!presence_obj(pres)) return;
    seat(pres);
    presence_backdrop_changed(pres);
    presence_tick(pres, 0);
    posed = false;
}

/* ---- sheet ---- */

/* An object at display (x, y) on the overlay. */
static void place(lv_obj_t * obj, int32_t x, int32_t y)
{
    lv_obj_set_pos(obj, x - org.x, y - org.y);
}

static void origin_update(void)
{
    lv_area_t c;
    lv_obj_set_pos(catcher, 0, 0);
    lv_obj_update_layout(catcher);
    lv_obj_get_coords(catcher, &c);
    org.x = c.x1;
    org.y = c.y1;
    place(catcher, 0, 0);
}

static int32_t travel(void)
{
    return off_y - rest_y;
}

/* The presence's size in the holder: 176 px, or less if the implementation may not be moved at that size. */
static int32_t hold_px(void)
{
    int32_t max = pres ? presence_move_max_px(pres) : HOLD_PX;
    return S(LV_MIN(HOLD_PX, max));
}

/* Redraws while the sheet moves. LVGL joins overlapping invalid areas into their bounding box when that is smaller than
 * the two, and redraws a box from the topmost object that covers all of it. Left to lv_obj_set_pos(), the card's old
 * and new boxes join into one that nothing covers, and every frame draws the page under the whole card (~10 ms at
 * RGB565). So the card's box goes to LVGL as three bands, the rounded top and bottom rows (what lies under the corners
 * shows) and the middle, which the card covers (the page under it is not drawn), and the part of the old box it
 * uncovered on its own; the presence's boxes are cut at the middle band's edges, so no piece of them joins it. */
static lv_area_t card_middle(void)
{
    lv_area_t c;
    lv_obj_get_coords(card, &c);
    c.y1 += S(CARD_R) + 2;
    c.y2 -= S(CARD_R) + 2;
    return c;
}

/* `a` to LVGL in pieces: inside the card's middle band, and above, below, left and right of it. */
static void invalidate_cut(const lv_area_t * a)
{
    lv_obj_t * parent = lv_obj_get_parent(card);
    lv_area_t m = card_middle(), in;
    if(lv_obj_is_hidden(card) || !theme_area_intersect(&in, a, &m)) {
        lv_obj_invalidate_area(parent, a);
        return;
    }
    lv_area_t parts[5] = { in, { a->x1, a->y1, a->x2, in.y1 - 1 }, { a->x1, in.y2 + 1, a->x2, a->y2 },
                           { a->x1, in.y1, in.x1 - 1, in.y2 }, { in.x2 + 1, in.y1, a->x2, in.y2 } };
    for(int i = 0; i < 5; i++) {
        if(parts[i].x1 <= parts[i].x2 && parts[i].y1 <= parts[i].y2) lv_obj_invalidate_area(parent, &parts[i]);
    }
}

/* What obj may draw: its box and ext draw area. */
static lv_area_t draw_box(lv_obj_t * obj)
{
    lv_area_t a;
    lv_obj_update_layout(obj);
    lv_obj_get_coords(obj, &a);
    int32_t ext = lv_obj_get_ext_draw_size(obj);
    lv_area_increase(&a, ext, ext);
    return a;
}

/* What changed in `a` when only the card's surroundings did (the shade): the parts of `a` beside the card and its four
 * rounded corners, so nothing the card covers is drawn again (all of `a` while it is hidden). */
static void invalidate_around(const lv_area_t * a)
{
    lv_obj_t * parent = lv_obj_get_parent(card);   /* not the shade: hidden, it reports nothing */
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

/* The card to display row y (see above). */
static void card_move(int32_t y)
{
    lv_display_t * d = lv_obj_get_display(card);
    lv_area_t a, b;
    lv_obj_update_layout(card);
    lv_obj_get_coords(card, &a);
    lv_display_enable_invalidation(d, false);
    place(card, S(CARD_X), y);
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

/* The sheet's presence to (x, y), its old and new boxes cut (above). */
static void presence_move(lv_obj_t * obj, int32_t x, int32_t y)
{
    lv_display_t * d = lv_obj_get_display(obj);
    lv_area_t a = draw_box(obj);
    lv_display_enable_invalidation(d, false);
    place(obj, x, y);
    lv_area_t b = draw_box(obj);
    lv_display_enable_invalidation(d, true);
    if(a.x1 == b.x1 && a.y1 == b.y1) return;
    invalidate_cut(&a);
    invalidate_cut(&b);
}

/* The card at progress p, and the sheet's presence centred in the holder or, flying, on the line from the slot. A
 * flying presence grows once a rise passes GROW_P (also one that rises again while it falls and shrinks): its
 * crossfade drawn while it moves fast, with the card's bands, cost two slots a frame. */
static void sheet_place(int32_t p)
{
    int32_t y = off_y - travel() * p / 1000;
    card_move(y);
    lv_obj_t * obj = aboard ? presence_obj(pres) : NULL;
    if(!obj) return;
    presence_info_t info;
    presence_info(pres, &info);
    if(flying && shown && !grown && p >= GROW_P) {
        grown = true;
        presence_set_px(pres, hold_px(), true);
        presence_info(pres, &info);
    }
    int32_t cx = S(CARD_X + HOLD_X + HOLD_PX / 2), cy = y + S(HOLD_Y + HOLD_PX / 2);
    if(flying) {
        int32_t t = LV_CLAMP(0, p, 1000);
        cx = from.x + (cx - from.x) * t / 1000;
        cy = from.y + (cy - from.y) * t / 1000;
    }
    presence_move(obj, cx - info.px / 2, cy - info.px / 2);
}

static void sheet_exec(void * var, int32_t v)
{
    sheet_p = v;
    sheet_place(v);
}

static void label_set(lv_obj_t * l, const char * text, lv_color_t c)
{
    if(!lv_streq(lv_label_get_text(l), text)) lv_label_set_text(l, text);
    if(!lv_color_eq(lv_obj_get_style_text_color(l, LV_PART_MAIN), c)) lv_obj_set_style_text_color(l, c, 0);
}

/* Without the host's caption: a muted prompt while listening, what the chips did in notice mode (IDLE), else none. */
static void caption_update(void)
{
    if(cap_set) return;
    char buf[sizeof(notice) + 16];
    if(mode == PRESENCE_LISTENING) lv_strlcpy(buf, "Go ahead, I\xe2\x80\x99m listening", sizeof(buf));
    else if(mode == PRESENCE_IDLE && more) lv_snprintf(buf, sizeof(buf), "%s and %u more", notice, (unsigned)more);
    else lv_strlcpy(buf, mode == PRESENCE_IDLE ? notice : "", sizeof(buf));
    label_set(caption, buf, C_DIM);
}

static void title_update(void)
{
    if(!card) return;
    const char * t = mode == PRESENCE_LISTENING ? "Listening" : mode == PRESENCE_THINKING ? "Thinking" :
                     mode == PRESENCE_SPEAKING ? "Speaking" : mode == PRESENCE_ERROR ? "Something went wrong" : name;
    label_set(title, t, lv_color_hex(presence_accent(pres, mode)));
    caption_update();
}

static int32_t caption_lines(void)
{
    int32_t lh = lv_font_get_line_height(caption_font ? caption_font : th.body);
    return LV_CLAMP(1, S(CHIP_Y - CAPTION_Y - 8) / lh, CAPTION_LINES);
}

static void caption_size(void)
{
    const lv_font_t * font = caption_font ? caption_font : th.body;
    lv_obj_set_style_text_font(caption, font, 0);
    lv_obj_set_size(caption, S(CAPTION_W), caption_lines() * lv_font_get_line_height(font));
}

/* Chip i: text after icon (icon < 0: none, the "+n" chip), warm with a bolt for an important one. A text too wide for
 * the row is cut with an ellipsis. */
static void chip_show(int i, int icon, bool important, const char * text)
{
    lv_obj_t * c = chips[i], * img = lv_obj_get_child(c, 0), * l = lv_obj_get_child(c, 1);
    lv_obj_set_style_border_color(c, important ? C_WARM_A : lv_color_white(), 0);
    lv_obj_set_style_border_opa(c, important ? 230 : 34, 0);
    lv_obj_set_style_border_width(c, important ? 2 : 1, 0);
    lv_obj_set_hidden(img, icon < 0);
    if(icon >= 0) {
        theme_icon_set(img, important ? ICON_BOLT : (icon_t)icon, S(CHIP_ICON), important ? C_WARM_A : C_TEXT);
    }
    int32_t max = S(CAPTION_W - 2 * CHIP_PAD - CHIP_ICON - 8 - CHIP_GAP - CHIP_MORE_W);
    lv_point_t sz;
    lv_text_get_size(&sz, text, th.small, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_obj_set_width(l, sz.x > max ? max : LV_SIZE_CONTENT);
    lv_label_set_text(l, text);
    lv_obj_set_hidden(c, false);
}

/* The content shows or hides as three objects clear of the holder, so the presence is not redrawn with it. */
static void content_show(bool on)
{
    lv_obj_set_hidden(title, !on);
    lv_obj_set_hidden(caption, !on);
    lv_obj_set_hidden(row, !on);
}

static void chips_clear(void)
{
    for(int i = 0; i < 2; i++) lv_obj_set_hidden(chips[i], true);
    vip = false;
    more = 0;
    notice[0] = '\0';
}

static void content_clear(void)
{
    chips_clear();
    cap_set = false;
    caption_update();
}

static void hold_start(void)
{
    if(!hold_ms || !shown) return;
    lv_timer_set_period(hold_timer, hold_ms);
    lv_timer_reset(hold_timer);
    lv_timer_resume(hold_timer);
}

/* The presence leaves the slot for the sheet: flying from the slot (it grows near the holder, sheet_place), or
 * straight into the holder (over another page, Home's snapshot patched). */
static void board(bool fly)
{
    lv_obj_t * obj = presence_obj(pres);
    if(aboard || taken || !obj) return;
    lv_area_t s = assist_slot_area();
    from.x = (s.x1 + s.x2 + 1) / 2;
    from.y = (s.y1 + s.y2 + 1) / 2;
    nav_mark_dirty(NAV_HOME, slot);
    undock(pres);
    nav_mark_dirty(NAV_HOME, slot);
    aboard = true;
    flying = fly;
    grown = !fly;
    if(!fly) presence_set_px(pres, hold_px(), false);
    sheet_place(sheet_p);
    sheet_ms = lv_tick_get();
    lv_timer_resume(sheet_timer);
    timer_sync();
}

/* The sheet's presence back into the slot (a parked Home's snapshot patched). Where it drew on the overlay is redrawn
 * first: lv_obj_set_parent() invalidates only the new place, which the slot clips, and a shrink still running reaches
 * past it. */
static void land(void)
{
    if(!aboard) return;
    aboard = false;
    flying = false;
    lv_timer_pause(sheet_timer);
    lv_obj_t * obj = presence_obj(pres);
    if(obj) {
        lv_area_t a = draw_box(obj);
        lv_obj_invalidate_area(lv_obj_get_parent(obj), &a);
    }
    nav_mark_dirty(NAV_HOME, slot);
    dock();
    nav_mark_dirty(NAV_HOME, slot);
    timer_sync();
}

/* The shade's box from display row y down, the change not reported (the caller reports what it uncovered). Its layout
 * is applied here too: applied later, a new place is a redraw of its whole box. */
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

/* The page behind the sheet dimmed (below Home's header; all of another page) or not: shown once the card rests, from
 * the next frame (the resting one draws the card's content), spreading from the card's top edge up in SHADE_STEPS
 * frames; hidden as it starts to fall. The page under it is drawn again only around the card and a band at a time (as
 * one box with the card it took ~100 ms at RGB565 on the 4B and ~120 ms at RGB888 on the 720x1280 board). */
static void shade_show(bool on)
{
    lv_timer_pause(shade_timer);
    spreading = on;
    if(on) {
        shade_top = nav_current() == NAV_HOME ? S(T_HEADER_H) : 0;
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

/* First around the card (its rounded rows and the strips beside and below it), then a band above it per frame. */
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
    int32_t y = lv_obj_get_y(shade), step = (rest_y - shade_top + SHADE_STEPS - 1) / SHADE_STEPS;
    lv_area_t a = shade_place(LV_MAX(shade_top, y - step));
    a.y2 = a.y1 + y - lv_obj_get_y(shade) - 1;   /* the band it now covers */
    if(a.y2 >= a.y1) lv_obj_invalidate_area(shade, &a);
    if(lv_obj_get_y(shade) > shade_top) return;
    lv_timer_pause(t);
    spreading = false;
}

/* Down at once: the card hidden, the presence back in the slot, caption and chips cleared. */
static void sheet_drop(void)
{
    if(!card) return;
    spring_stop(&sheet_p);
    shown = false;
    preview = false;
    drag.on = false;
    bool held = drag.talk;
    drag.talk = false;
    lv_timer_pause(hold_timer);
    lv_obj_set_clickable(catcher, false);
    shade_show(false);
    lv_obj_set_hidden(card, true);
    sheet_exec(&sheet_p, 0);
    land();
    content_clear();
    if(held) talk(false);   /* last: the host may change the mode */
}

static void sheet_ready(void * var)
{
    if(shown) {   /* resting */
        content_show(true);
        shade_show(true);
    }
    else sheet_drop();   /* down */
}

static void sheet_rise(void)
{
    if(shown) return;
    shown = true;
    lv_obj_set_clickable(catcher, true);
    content_show(false);
    lv_obj_set_hidden(card, false);
    title_update();
    board(ASSIST_SLIDE_MS && sheet_p == 0 && nav_current() == NAV_HOME && home_live && !nav_busy());
    if(!ASSIST_SLIDE_MS) {
        sheet_exec(&sheet_p, 1000);
        sheet_ready(&sheet_p);
        return;
    }
    spring_start_ex(&sheet_p, sheet_exec, sheet_p, 1000, 0.0f, &SPRING_SHEET, sheet_ready);
}

/* v0: progress per s (a flick's velocity). */
static void sheet_fall(float v0)
{
    if(!shown) return;
    shown = false;
    drag.on = false;
    lv_timer_pause(hold_timer);
    lv_obj_set_clickable(catcher, false);
    shade_show(false);
    content_show(false);
    if(!ASSIST_SLIDE_MS || preview) {
        sheet_drop();
        return;
    }
    if(aboard && flying) {
        grown = false;
        presence_set_px(pres, slot_px, true);
    }
    spring_start_ex(&sheet_p, sheet_exec, sheet_p, 0, v0, &SPRING_SHEET, sheet_ready);
}

static bool sheet_up(void)
{
    return shown || sheet_p != 0;
}

/* Gone by the user's hand or the host's: it stays down until the mode returns to IDLE, or a hold on the presence brings
 * LISTENING (a notice, shown in IDLE, does not block the next one). */
static void dismiss(float v0)
{
    if(mode_active(mode)) dismissed = true;
    sheet_fall(v0);
}

static void catcher_event_cb(lv_event_t * e)
{
    dismiss(0.0f);
}

/* Held, the card follows the finger down (up only a little); released past a quarter of its height or flicked down it
 * falls, else it springs back. A press on the resting presence holds to talk instead (a barge-in while it speaks: the
 * catcher covers the slot). */
static void card_event_cb(lv_event_t * e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_point_t pt = { 0, 0 };
    if(lv_indev_active()) lv_indev_get_point(lv_indev_active(), &pt);
    if(drag.talk && code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING) {
        drag.talk = false;
        talk(false);
        if(mode_holds(mode)) hold_start();   /* the wait the hold paused */
        return;
    }
    if(code == LV_EVENT_PRESSED) {
        if(!shown || preview) return;
        lv_area_t c;
        lv_obj_get_coords(card, &c);
        int32_t hx = pt.x - c.x1 - S(HOLD_X), hy = pt.y - c.y1 - S(HOLD_Y);
        bool held = hx >= 0 && hx < S(HOLD_PX) && hy >= 0 && hy < S(HOLD_PX);
        if(held && active && aboard && !spring_running(&sheet_p)) {
            drag.talk = true;
            lv_timer_pause(hold_timer);   /* the sheet does not fall under the finger */
            talk(true);
            return;
        }
        drag.on = true;
        drag.moved = false;
        drag.y0 = drag.last = pt.y;
        drag.p0 = sheet_p;
        drag.t = lv_tick_get();
        drag.vy = 0.0f;
        return;
    }
    if(!drag.on) return;
    if(code == LV_EVENT_PRESSING) {
        uint32_t dt = lv_tick_elaps(drag.t);
        if(dt > 0) {
            drag.vy = 0.6f * drag.vy + 0.4f * (float)(pt.y - drag.last) * 1000.0f / (float)dt;
            drag.last = pt.y;
            drag.t = lv_tick_get();
        }
        int32_t dy = pt.y - drag.y0;
        if(!drag.moved && LV_ABS(dy) < S(DRAG_SLOP)) return;
        if(!drag.moved) {
            drag.moved = true;
            spring_stop(&sheet_p);
            lv_timer_pause(hold_timer);
            content_show(false);
        }
        int32_t p = drag.p0 - dy * 1000 / travel();
        if(p > 1000) p = 1000 + (p - 1000) / 4;
        sheet_exec(&sheet_p, LV_MAX(p, 0));
        return;
    }
    drag.on = false;   /* released, lost or reset */
    float v = drag.vy * 1000.0f / (float)travel();
    if(drag.moved && ((1000 - sheet_p) * travel() / 1000 > S(CARD_H) / 4 || drag.vy > (float)S(FLICK_V))) dismiss(-v);
    else if(drag.moved) spring_start_ex(&sheet_p, sheet_exec, sheet_p, 1000, -v, &SPRING_SHEET, sheet_ready);
    if(mode_holds(mode)) hold_start();   /* a hand on the card holds it up */
}

static void hold_timer_cb(lv_timer_t * t)
{
    lv_timer_pause(t);
    if(!drag.on && !drag.talk) sheet_fall(0.0f);   /* a hand on the card: its release starts the wait again */
}

static void sheet_timer_cb(lv_timer_t * t)
{
    if(!aboard || taken) {
        lv_timer_pause(t);
        return;
    }
    uint32_t ms = LV_MIN(lv_tick_elaps(sheet_ms), 2 * SHEET_MS);
    sheet_ms = lv_tick_get();
    if(!presence_busy(pres)) return;
    if(!spring_running(&sheet_p) && !(drag.on && drag.moved)) {
        presence_tick(pres, ms);
        return;
    }
    lv_obj_t * obj = presence_obj(pres);   /* moving: its redraw cut like its moves (it draws directly then) */
    lv_display_t * d = lv_obj_get_display(obj);
    lv_area_t a = draw_box(obj);
    lv_display_enable_invalidation(d, false);
    bool changed = presence_tick(pres, ms);
    lv_area_t b = draw_box(obj);
    lv_display_enable_invalidation(d, true);
    if(!changed) return;
    invalidate_cut(&a);
    invalidate_cut(&b);
}

/* A page change: down before the slide copies the screen. */
static void leave_cb(void)
{
    if(!sheet_up()) return;
    if(mode_active(mode)) dismissed = true;
    sheet_drop();
}

static void chip_create(lv_obj_t * parent, int i)
{
    lv_obj_t * c = theme_plain(parent);
    chips[i] = c;
    lv_obj_set_size(c, LV_SIZE_CONTENT, S(CHIP_H));
    lv_obj_set_clickable(c, false);
    lv_obj_set_style_radius(c, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(c, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(c, 30, 0);
    lv_obj_set_style_pad_hor(c, S(CHIP_PAD), 0);
    lv_obj_set_style_pad_column(c, S(8), 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(c, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    theme_icon(c, ICON_BULB, S(CHIP_ICON), C_TEXT);
    lv_obj_t * l = theme_label(c, th.small, C_TEXT, "");
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_hidden(c, true);
}

/* The catcher, the card at its resting place (hidden; its glass crop is baked there) and its content. */
static void sheet_create(void)
{
    lv_obj_t * parent = layer();
    rest_y = th.h - S(CARD_X + CARD_H);
    off_y = th.h;
    catcher = theme_plain(parent);
    lv_obj_set_size(catcher, th.w, th.h);
    lv_obj_set_clickable(catcher, false);
    lv_obj_add_event_cb(catcher, catcher_event_cb, LV_EVENT_CLICKED, NULL);
    nav_claim_drag(catcher);   /* an overlay under the pages' screen: no swipe starts on it either */
    shade = theme_plain(catcher);
    lv_obj_set_clickable(shade, false);   /* its presses are the catcher's */
    lv_obj_set_style_bg_color(shade, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(shade, SHADE_OPA, 0);
    lv_obj_set_hidden(shade, true);
    shade_timer = lv_timer_create(shade_timer_cb, 16, NULL);
    lv_timer_pause(shade_timer);
    origin_update();
    lv_area_t a = { S(CARD_X) - org.x, rest_y - org.y, S(CARD_X + CARD_W) - 1 - org.x, rest_y + S(CARD_H) - 1 - org.y };
    if(glass) {
        card = cache_glass_panel(parent, &a, S(CARD_R));
        cache_glass_set_dim(card, CARD_DIM);
        cache_glass_bake_face(card);   /* it moves: one opaque blit a frame, no blended fills */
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
    lv_obj_set_clickable(card, true);
    lv_obj_set_press_lock(card, true);
    lv_obj_add_event_cb(card, card_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(card, card_event_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(card, card_event_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(card, card_event_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(card, card_event_cb, LV_EVENT_INDEV_RESET, NULL);
    nav_claim_drag(card);

    title = theme_label(card, th.title, C_TEXT, "");
    lv_obj_set_pos(title, S(TEXT_X), S(TITLE_Y));
    lv_obj_set_size(title, S(CAPTION_W), lv_font_get_line_height(th.title));
    lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
    caption = theme_label(card, th.body, C_TEXT, "");
    lv_obj_set_pos(caption, S(TEXT_X), S(CAPTION_Y));
    lv_label_set_long_mode(caption, LV_LABEL_LONG_MODE_WRAP);   /* in its box: what passes the last line is cut */
    caption_size();
    row = theme_plain(card);
    lv_obj_set_pos(row, S(TEXT_X), S(CHIP_Y));
    lv_obj_set_size(row, S(CAPTION_W), S(CHIP_H));
    lv_obj_set_clickable(row, false);
    lv_obj_set_style_pad_column(row, S(CHIP_GAP), 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    for(int i = 0; i < 2; i++) chip_create(row, i);

    sheet_timer = lv_timer_create(sheet_timer_cb, SHEET_MS, NULL);
    lv_timer_pause(sheet_timer);
    hold_timer = lv_timer_create(hold_timer_cb, 1000, NULL);
    lv_timer_pause(hold_timer);
    nav_add_leave_cb(leave_cb);
}

static void slot_create(lv_obj_t * header)
{
    lv_area_t box = scr_home_assist_box();
    slot_px = lv_area_get_width(&box);
    slot = theme_plain(header);
    lv_obj_set_pos(slot, box.x1 - S(ASSIST_SLOT_PAD), box.y1 - S(ASSIST_SLOT_PAD));
    lv_obj_set_size(slot, slot_px + 2 * S(ASSIST_SLOT_PAD), lv_area_get_height(&box) + 2 * S(ASSIST_SLOT_PAD));
    lv_obj_set_clickable(slot, true);
    lv_obj_set_press_lock(slot, true);   /* a drag off the slot keeps the hold */
    lv_obj_set_ext_click_area(slot, S(SLOT_HIT - ASSIST_SLOT_PAD));   /* negative: the hit area is inside the slot */
    lv_obj_add_event_cb(slot, slot_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(slot, slot_event_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(slot, slot_event_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(slot, slot_event_cb, LV_EVENT_INDEV_RESET, NULL);
    nav_claim_drag(slot);
    if(!pres || pres == &own) {
        pres = &own;
        own_create();
    }
    presence_set_state(pres, mode, false);
    presence_set_level(pres, level);
    if(!taken) dock();
    pose_timer = lv_timer_create(pose_timer_cb, IDLE_MS, NULL);
    timer_sync();
}

bool assist_create(void)
{
    lv_obj_t * header = scr_home_header();
    if(!header) return true;
    switch(create_step) {
        case 0:
            slot_create(header);
            break;
        case 1:
            sheet_create();
            break;
        default:   /* the chip icons (R6), and the important chip's bolt */
            if(create_step - 2 < CHIP_ICONS) cache_icon(chip_icons[create_step - 2], S(CHIP_ICON), C_TEXT);
            else if(create_step - 2 == CHIP_ICONS) cache_icon(ICON_BOLT, S(CHIP_ICON), C_WARM_A);
            else return true;
            break;
    }
    create_step++;
    return false;
}

void assist_set_sheet_glass(bool on)
{
    glass = on;
}

void assist_set_overlay(lv_obj_t * obj)
{
    lv_obj_t * old = layer();
    overlay = obj;
    lv_obj_t * p = pres ? presence_obj(pres) : NULL;   /* none before assist_create() or the host's */
    if(card && layer() != old) {   /* the sheet moves (its crop stays valid: the same place on the display) */
        lv_obj_set_parent(catcher, layer());
        lv_obj_set_parent(card, layer());
        origin_update();
        if(aboard && p) lv_obj_set_parent(p, layer());
        sheet_place(sheet_p);
    }
    if(taken && p && lv_obj_get_parent(p) == old) undock(pres);   /* not if the host has moved it */
}

void assist_set_talk_cb(assist_talk_cb_t cb)
{
    if(talking) talk(false);   /* a hold ends with the callback it started with */
    talk_cb = cb;
}

void assist_set_presence(presence_t * p)
{
    if(p == pres || (!p && pres == &own && own.inst)) return;   /* assist's own deleted: made again below */
    bool sheet = aboard;
    land();   /* the sheet's presence goes back first; the new one boards below */
    bool docked = slot && !taken;
    if(docked) nav_mark_dirty(NAV_HOME, slot);
    if(pres == &own) presence_destroy(&own);
    else if(pres && docked) undock(pres);   /* the host's, replaced: it frees it */
    pres = p ? p : &own;
    if(slot && pres == &own) own_create();
    if(slot) {
        presence_set_state(pres, mode, false);
        presence_set_level(pres, level);
    }
    if(docked) {
        dock();
        nav_mark_dirty(NAV_HOME, slot);
    }
    if(sheet && shown) board(false);
}

void assist_take_presence(bool take)
{
    if(take == taken) return;
    if(take && aboard) {   /* it stays where it is on the overlay */
        aboard = false;
        flying = false;
        taken = true;
        timer_sync();
        return;
    }
    taken = take;
    if(!slot) return;
    if(!take && shown) {
        board(false);
        return;
    }
    nav_mark_dirty(NAV_HOME, slot);
    if(take) undock(pres);
    else dock();
    nav_mark_dirty(NAV_HOME, slot);
    timer_sync();
}

/* Cut at a whole UTF-8 character when it is longer than name[]. */
void assist_set_name(const char * text)
{
    const char * src = text ? text : "Assistant";
    if(lv_strlcpy(name, src, sizeof(name)) >= sizeof(name)) {
        size_t n = sizeof(name) - 1;
        while(n > 0 && ((uint8_t)src[n] & 0xc0) == 0x80) n--;   /* from the first byte cut back to its lead */
        name[n] = '\0';
    }
    title_update();
}

void assist_set_hold_ms(uint32_t ms)
{
    hold_ms = ms;
}

void assist_set_caption_font(const lv_font_t * font)
{
    caption_font = font;
    if(caption) caption_size();
}

void assist_set_active(bool on)
{
    if(on == active) return;
    active = on;
    if(!on && talking) talk(false);
    if(!on && sheet_up()) sheet_drop();
    posed = false;
    timer_sync();   /* asleep: no wake-ups to find nothing due */
}

void assist_set_mode(presence_state_t m)
{
    presence_state_t prev = mode;
    mode = m;
    if(!slot) return;
    presence_set_state(pres, m, true);
    if(mode_active(m) && pose_timer) lv_timer_set_period(pose_timer, ACTIVE_MS);
    if(!card) return;
    if(m == PRESENCE_OFF) {
        if(sheet_up()) sheet_drop();
        return;
    }
    if(m == PRESENCE_IDLE) {
        dismissed = false;
        if(!sheet_up()) content_clear();   /* what a dismissed turn left */
    }
    if(mode_holds(m) && shown) hold_start();
    else lv_timer_pause(hold_timer);
    if(m == PRESENCE_ERROR) chips_clear();   /* what the turn changed does not sit beside its failure */
    bool turn = m == PRESENCE_LISTENING && prev != PRESENCE_LISTENING;   /* a new turn, a barge-in among them */
    if(turn && talking) dismissed = false;   /* held on the presence: the user asked for the sheet */
    if(mode_active(m) && m != PRESENCE_ERROR && (mode_holds(prev) || turn) && active && !dismissed) sheet_rise();
    title_update();
}

void assist_set_level(float l)
{
    level = l;
    if(slot) presence_set_level(pres, l);
}

void assist_home_live(bool live)
{
    home_live = live;
    posed = false;
    timer_sync();
}

void assist_backdrop_changed(void)
{
    if(slot && !taken && !aboard) presence_backdrop_changed(pres);
}

bool assist_pose_due(void)
{
    return active && !taken && !aboard && slot && presence_obj(pres) && nav_current() == NAV_HOME && !nav_busy() &&
           !scr_home_busy();
}

lv_area_t assist_slot_area(void)
{
    lv_area_t a = { 0 };
    if(!slot) return a;
    lv_obj_update_layout(slot);
    lv_obj_get_coords(slot, &a);
    lv_area_increase(&a, -S(ASSIST_SLOT_PAD), -S(ASSIST_SLOT_PAD));
    return a;
}

presence_t * assist_presence(void)
{
    return pres;
}

uint32_t assist_ticks(void)
{
    return ticks;
}

void assist_set_caption(const char * text)
{
    if(!caption) return;
    cap_set = text && *text;
    if(cap_set) label_set(caption, text, C_TEXT);
    else caption_update();
}

/* A chip while the sheet is down raises it in notice mode; in IDLE each one restarts the auto-hide. The first important
 * chip stays: anything after it, important or not, is counted. what: the notice caption for it. */
static void chip_add(int icon, const char * text, bool important, const char * what)
{
    if(!card) return;
    if(!shown) {
        if(!active || dismissed || mode == PRESENCE_OFF) return;
        sheet_rise();
    }
    if(mode == PRESENCE_IDLE) hold_start();
    if(!vip) {
        vip = important;
        chip_show(0, icon, important, text);
        lv_strlcpy(notice, what, sizeof(notice));
    }
    else more++;
    if(more) {
        char buf[12];
        lv_snprintf(buf, sizeof(buf), "+%u", (unsigned)more);
        chip_show(1, -1, false, buf);
    }
    caption_update();
}

void assist_chip_entity(const entity_t * e)
{
    if(!e) return;
    bool on = lv_subject_get_int(e->on);
    char buf[64], what[sizeof(notice)];
    lv_snprintf(buf, sizeof(buf), "%s \xc2\xb7 %s", e->name, on ? (e->on_text ? e->on_text : "On") : "Off");
    lv_snprintf(what, sizeof(what), "Turned %s %s", on ? "on" : "off", e->name);
    chip_add(chip_icons[e->kind], buf, e->confirm_on, what);
}

void assist_chip_text(icon_t icon, const char * text, bool important)
{
    int i = 0;
    while(i < CHIP_ICONS - 1 && chip_icons[i] != icon) i++;
    chip_add(chip_icons[i], text ? text : "", important, text ? text : "");
}

void assist_hide(bool anim)
{
    if(!card || !sheet_up()) return;
    if(mode_active(mode)) dismissed = true;
    if(anim && shown) sheet_fall(0.0f);
    else if(!anim) sheet_drop();
}

bool assist_sheet_shown(void)
{
    return shown;
}

bool assist_sheet_moving(void)
{
    return spring_running(&sheet_p) || (drag.on && drag.moved) || spreading;
}

int32_t assist_sheet_progress(void)
{
    return sheet_p;
}

lv_area_t assist_sheet_area(void)
{
    lv_area_t a = { 0 };
    if(!card || lv_obj_is_hidden(card)) return a;
    lv_obj_update_layout(card);
    lv_obj_get_coords(card, &a);
    return a;
}

void assist_page(int32_t * cols, int32_t * lines)
{
    static const char sample[] = "Turning on the Kitchen lights for you";
    const lv_font_t * font = caption_font ? caption_font : th.body;
    lv_point_t sz;
    lv_text_get_size(&sz, sample, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int32_t n = (int32_t)sizeof(sample) - 1;
    if(cols) *cols = sz.x > 0 ? S(CAPTION_W) * n * 100 / (sz.x * 112) : 0;
    if(lines) *lines = caption_lines();
}

void assist_preview(int32_t permille)
{
    if(!card) return;
    sheet_rise();
    spring_stop(&sheet_p);
    preview = true;
    sheet_exec(&sheet_p, LV_CLAMP(0, permille, 1000));
}

void assist_preview_end(void)
{
    if(preview) sheet_drop();
}
