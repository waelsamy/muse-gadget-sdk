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
 * Climate: 270-degree setpoint dial (SPEC 7.3).
 * The conic dial colour and its glow are baked once at boot (R5, R4): the main arc is textured
 * with the conic disc, a second wider arc behind it is textured with a pre-blurred ring.
 * The static track is baked into an opaque dial background. A setpoint step invalidates two tight
 * boxes around the ring delta plus one digit box, whose redraw starts at an opaque wallpaper plate.
 * Chips and tiles are wallpaper glass (R3).
 *
 * The page shows the shown room's climate (HA_SPEC 7.3) through the model's view subjects (model_setpoint_x10,
 * model_temp_x10, model_humidity, model_hvac, model_hvac_action): the dial edits the setpoint view while held and asks
 * for it 600 ms after the last change and on release, snapped to the entity's step and clamped to its range (inside
 * the baked 16-30 C scale). Mode chips show the modes the entity has; an Off button (glass, header right) shows when
 * "off" is one of them. A room with several ACs cycles them from the subtitle. No climate in the room, or an
 * unavailable one: the dial dims and its knob goes.
 */
#include "ui.h"

#define SP_MIN 160
#define SP_MAX 300
#define DIAL_CX  360  /* dial centre in the (display-anchored) container */
#define DIAL_CY  dial_cy  /* 560 portrait, 356 square (set in scr_thermo_create) */
#define RING_R   282  /* ring centreline radius (outer 300, width 36) */
#define KNOB_HIT 112  /* knob touch box, inside RING_PAD so moving it adds no dirty area */
#define RING_PAD 58   /* knob radius 26 + shadow ext 30, + AA */
#define PLATE_R  226  /* < glow inner radius 228 */
#define GLOW_W   26   /* glow band beyond each ring edge */
#define GLOW_LAG 4    /* glow cap (r 18 + GLOW_W) ends under the knob instead of bleeding into the track */
#define DOT_X    381  /* fixed decimal point: "22.0" centred; digits never shift while dragging */
#define DOT_W    50   /* "." advance (54) + letter space (-4) */
#define NUM_Y    (DIAL_CY - 108)
#define UNIT_X   (DOT_X + DOT_W + 104)  /* just after the widest digit (112): keeps the group centred */
#define MODES_Y  (th.square ? DIAL_CY + 232 : 930)   /* square: inside the dial's bottom gap */
#define TILE_Y   1056
#define TILE_H   120
#define SEND_MS  600     /* a setpoint goes this long after the dial's last change (and on release) */

static int32_t dial_cy = 560;
static lv_obj_t * touch;
static lv_obj_t * dial;
static lv_obj_t * glow;
static lv_obj_t * lbl_int;
static lv_obj_t * lbl_frac;
static lv_obj_t * lbl_status;
static lv_obj_t * lbl_now;
static lv_obj_t * lbl_hum;
static lv_obj_t * modes[3];
static int32_t mode = -2;   /* 0 Heat, 1 Cool, 2 Auto, -1 none (off, dry, fan); -2 before the first */
static int32_t grab;   /* finger-to-knob offset in value units, so a tap does not move the knob */
static bool live;
static lv_obj_t * lbl_sub;
static lv_obj_t * off_btn;
static lv_obj_t * info_rows[2];
static lv_timer_t * send_timer;
static bool held;
static int32_t bind_key = INT32_MIN;

/* Colour along the dial, t = 0 (cold, start) .. 1 (hot, end). */
static lv_color_t dial_color(int i)
{
    static const uint32_t c[] = { 0x38bdf8, 0x34d399, 0xfacc15, 0xfb923c, 0xef4444 };
    return lv_color_hex(c[i]);
}

/* The dial sweeps 270 degrees clockwise from 135 deg, so conic stops sit at absolute angles. */
static lv_draw_buf_t * bake_dial_texture(int32_t d)
{
    static lv_grad_dsc_t grad;
    lv_color_t colors[7] = {
        lv_color_mix(dial_color(4), dial_color(3), 85), /* 0 deg   = t 0.833 */
        dial_color(4),                                  /* 45 deg  = t 1.0   */
        dial_color(0),                                  /* 135 deg = t 0     */
        dial_color(1),                                  /* 202 deg = t 0.25  */
        dial_color(2),                                  /* 270 deg = t 0.5   */
        dial_color(3),                                  /* 337 deg = t 0.75  */
        lv_color_mix(dial_color(4), dial_color(3), 85), /* 360 deg = t 0.833 */
    };
    uint8_t fracs[7] = { 0, 32, 96, 143, 191, 239, 255 };
    lv_grad_init_stops(&grad, colors, NULL, fracs, 7);
    lv_grad_conical_init(&grad, LV_GRAD_CENTER, LV_GRAD_CENTER, 0, 360, LV_GRAD_EXTEND_PAD);

    lv_obj_t * disc = theme_plain(cache_stage());
    lv_obj_set_size(disc, d, d);
    lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad(disc, &grad, 0);
    lv_draw_buf_t * tex = cache_snapshot(disc, CACHE_CF_OPAQUE);   /* the arc mask supplies the shape */
    lv_obj_delete(disc);
    return tex;
}

static lv_obj_t * dial_arc(lv_obj_t * parent, int32_t d, int32_t width, const void * tex)
{
    lv_obj_t * a = lv_arc_create(parent);
    lv_obj_remove_style_all(a);
    lv_obj_set_size(a, d, d);
    lv_arc_set_rotation(a, 135);
    lv_arc_set_bg_angles(a, 0, 270);
    lv_arc_set_range(a, SP_MIN, SP_MAX);
    lv_obj_set_style_arc_opa(a, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_width(a, width, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(a, true, LV_PART_INDICATOR);
    lv_obj_set_style_arc_image_src(a, tex, LV_PART_INDICATOR);
    return a;
}

/* Glow = the full ring, blurred once, alpha derived from brightness (cache_glow). */
static lv_draw_buf_t * bake_glow_texture(const lv_draw_buf_t * dial_tex, int32_t d)
{
    lv_obj_t * ring = dial_arc(cache_stage(), d, S(36), dial_tex);
    lv_arc_set_value(ring, SP_MAX);
    lv_draw_buf_t * ring_snap = cache_snapshot(ring, CACHE_CF_ALPHA);
    lv_obj_delete(ring);
    lv_draw_buf_t * glow_tex = cache_glow(ring_snap, S(GLOW_W), S(20));
    cache_buf_destroy(ring_snap);
    return glow_tex;
}

/* Static track baked over its wallpaper crop: one opaque blit replaces a live masked arc, and the
 * image covers the dial square so redraws there start at it (R2, R7). */
static lv_draw_buf_t * bake_dial_bg(int32_t x, int32_t y, int32_t d)
{
    lv_obj_t * box = theme_plain(cache_stage());
    lv_obj_set_pos(box, x, y);
    lv_obj_set_size(box, d, d);
    lv_obj_t * wall = lv_image_create(box);
    lv_image_set_src(wall, cache_wallpaper());
    lv_obj_set_pos(wall, -x, -y);
    lv_obj_t * track = dial_arc(box, d, 0, NULL);
    lv_obj_set_style_arc_width(track, S(36), LV_PART_MAIN);
    lv_obj_set_style_arc_color(track, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(track, 34, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(track, true, LV_PART_MAIN);
    lv_draw_buf_t * bg = cache_snapshot(box, CACHE_CF_OPAQUE);
    lv_obj_delete(box);
    return bg;
}

/* Hole plate: redraws whose area lies wholly inside r < PLATE_R (inside the glow's inner edge,
 * clear of the knob shadow) are answered with one opaque wallpaper blit here, so LVGL starts the
 * refresh at the plate and skips the three masked arcs underneath (R2: same cached wallpaper). */
static bool in_hole(const lv_area_t * a)
{
    int32_t cx = S(DIAL_CX);
    int32_t cy = S(DIAL_CY);
    int32_t dx = LV_MAX(LV_ABS(a->x1 - cx), LV_ABS(a->x2 - cx));
    int32_t dy = LV_MAX(LV_ABS(a->y1 - cy), LV_ABS(a->y2 - cy));
    return dx * dx + dy * dy < S(PLATE_R) * S(PLATE_R);
}

static void plate_cb(lv_event_t * e)
{
    if(lv_event_get_code(e) == LV_EVENT_COVER_CHECK) {
        if(in_hole(lv_event_get_cover_area(e))) cache_cover_force(e);
        return;
    }
    lv_layer_t * layer = lv_event_get_layer(e);
    if(!in_hole(&layer->_clip_area)) return;   /* drawn from below: the wallpaper is already there */
    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = cache_wallpaper();
    lv_area_t full = { 0, 0, th.w - 1, th.h - 1 };
    d.image_area = full;
    lv_draw_image(layer, &d, &full);
}

/* Labels reserve font_h / 4 of ext draw for italics (42 px at 168 px); Inter upright needs a few px. */
static void tight_ext_cb(lv_event_t * e)
{
    int32_t * s = lv_event_get_param(e);
    *s = S(8);
}

/* Parked, a change is also reported to nav (box before and after), which patches cached images of Climate. */
static void label_set(lv_obj_t * label, const char * text)
{
    if(lv_strcmp(text, lv_label_get_text(label)) == 0) return;
    nav_mark_dirty(NAV_CLIMATE, label);
    lv_label_set_text(label, text);
    nav_mark_dirty(NAV_CLIMATE, label);
}

static bool climate_usable(void)
{
    return model_climate_entity() && lv_subject_get_int(model_climate_avail) != MODEL_UNAVAILABLE;
}

/* hvac_action when the entity reports one ("Cooling  ·  now 23.1°"), else the setpoint against the room. */
static void status_update(void)
{
    char buf[64];
    entity_t * e = model_climate_entity();
    if(!e) {
        lv_snprintf(buf, sizeof(buf), "No climate in %s", model_area_name(lv_subject_get_int(model_room)));
        label_set(lbl_status, buf);
        return;
    }
    if(!climate_usable()) {
        label_set(lbl_status, "Unavailable");
        return;
    }
    int32_t sp = lv_subject_get_int(model_setpoint_x10);
    int32_t now = lv_subject_get_int(model_temp_x10);
    int32_t hvac = lv_subject_get_int(model_hvac);
    int32_t act = lv_subject_get_int(model_hvac_action);
    const char * what;
    if(hvac == HA_HVAC_OFF) what = "Off";
    else if(act != HA_ACT_NONE) {
        static const char * const names[] = { "", "Off", "Idle", "Cooling", "Heating", "Drying", "Fan" };
        what = names[LV_CLAMP(0, act, 6)];
    }
    else if(hvac == HA_HVAC_DRY) what = "Dry";
    else if(hvac == HA_HVAC_FAN_ONLY) what = "Fan";
    else {
        bool heat = sp > now && mode != 1;
        bool cool = sp < now && mode != 0;
        what = heat ? "Heating" : cool ? "Cooling" : "Holding";
    }
    if(now == INT32_MIN || hvac == HA_HVAC_OFF) lv_snprintf(buf, sizeof(buf), "%s", what);
    else lv_snprintf(buf, sizeof(buf), "%s  ·  now %d.%d°", what, (int)(now / 10), (int)LV_ABS(now % 10));
    label_set(lbl_status, buf);
}

/* Integer and fraction are separate labels, so a 0.1 step redraws one digit box. */
static void label_set_int(lv_obj_t * label, int32_t v)
{
    char buf[8];
    lv_snprintf(buf, sizeof(buf), "%d", (int)v);
    label_set(label, buf);
}

static int32_t value_angle(int32_t v)
{
    return 135 + (v - SP_MIN) * 270 / (SP_MAX - SP_MIN);
}

static lv_point_t ring_point(int32_t deg)
{
    lv_point_t p = { S(DIAL_CX) + ((S(RING_R) * lv_trigo_cos((int16_t)deg)) >> LV_TRIGO_SHIFT),
                     S(DIAL_CY) + ((S(RING_R) * lv_trigo_sin((int16_t)deg)) >> LV_TRIGO_SHIFT) };
    return p;
}

static void area_add_ring_point(lv_area_t * a, int32_t deg)
{
    lv_point_t p = ring_point(deg);
    a->x1 = LV_MIN(a->x1, p.x);
    a->y1 = LV_MIN(a->y1, p.y);
    a->x2 = LV_MAX(a->x2, p.x);
    a->y2 = LV_MAX(a->y2, p.y);
}

/* Pixels a step can change: within RING_PAD (knob + shadow) of the centreline between the two values,
 * and within the glow cap radius of the centreline between the two lagged glow values. Two tight boxes
 * replace LVGL's ~6 arc/knob rects (LVGL joins them when that is smaller). */
static void ring_invalidate(int32_t v0, int32_t v1, int32_t pad)
{
    int32_t a0 = value_angle(LV_MAX(SP_MIN, LV_MIN(v0, v1) - 1));
    int32_t a1 = value_angle(LV_MIN(SP_MAX, LV_MAX(v0, v1) + 1)) + 1;
    lv_area_t a = { INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN };
    area_add_ring_point(&a, a0);
    area_add_ring_point(&a, a1);
    for(int32_t k = 180; k <= 360; k += 90) {
        if(k > a0 && k < a1) area_add_ring_point(&a, k);
    }
    lv_area_t inv = { a.x1 - pad, a.y1 - pad, a.x2 + pad, a.y2 + pad };
    lv_obj_invalidate_area(lv_obj_get_parent(dial), &inv);
}

static void dial_invalidate(int32_t v0, int32_t v1)
{
    ring_invalidate(v0, v1, S(RING_PAD));
    ring_invalidate(LV_MAX(SP_MIN, v0 - GLOW_LAG), LV_MAX(SP_MIN, v1 - GLOW_LAG), S(18 + GLOW_W + 6));   /* + the pad rounding of cache_glow */
}

static void dial_show(int32_t sp)
{
    int32_t old = lv_arc_get_value(dial);
    lv_display_t * disp = lv_obj_get_display(dial);
    bool inv_on = lv_display_is_invalidation_enabled(disp);   /* a counter: only pair our own calls */
    if(inv_on) lv_display_enable_invalidation(disp, false);
    lv_arc_set_value(dial, sp);
    lv_arc_set_value(glow, LV_MAX(SP_MIN, sp - GLOW_LAG));
    lv_point_t k = ring_point(value_angle(sp));
    lv_obj_set_pos(touch, k.x - S(KNOB_HIT) / 2, k.y - S(KNOB_HIT) / 2);
    if(!inv_on) return;
    lv_display_enable_invalidation(disp, true);
    if(old != sp) dial_invalidate(old, sp);
}

static void setpoint_observer_cb(lv_observer_t * observer, lv_subject_t * subject)
{
    int32_t sp = lv_subject_get_int(subject);
    if(!live) nav_mark_dirty(NAV_CLIMATE, glow);   /* the arcs update with invalidation off when parked */
    if(climate_usable() || !model_climate_entity()) {
        label_set_int(lbl_int, sp / 10);
        label_set_int(lbl_frac, sp % 10);
    }
    dial_show(LV_CLAMP(SP_MIN, sp, SP_MAX));
    status_update();
}

static void temp_observer_cb(lv_observer_t * observer, lv_subject_t * subject)
{
    int32_t now = lv_subject_get_int(subject);
    char buf[16];
    if(now == INT32_MIN || !model_climate_entity()) lv_snprintf(buf, sizeof(buf), "\u2014");
    else lv_snprintf(buf, sizeof(buf), "%d.%d°", (int)(now / 10), (int)LV_ABS(now % 10));
    label_set(lbl_now, buf);
    status_update();
}

static void hum_observer_cb(lv_observer_t * observer, lv_subject_t * subject)
{
    char buf[8];
    int32_t h = lv_subject_get_int(subject);
    if(h < 0 || !model_climate_entity()) lv_snprintf(buf, sizeof(buf), "\u2014");
    else lv_snprintf(buf, sizeof(buf), "%d%%", (int)h);
    label_set(lbl_hum, buf);
}

/* Pointer angle as dial value units, unclamped: the bottom gap maps just outside SP_MIN..SP_MAX. */
static int32_t pointer_value(void)
{
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    int32_t rel = (int32_t)lv_atan2(p.y - S(DIAL_CY), p.x - S(DIAL_CX)) - 135;
    if(rel < -45) rel += 360;
    return SP_MIN + rel * (SP_MAX - SP_MIN) / 270;
}

/* The setpoint view goes to the entity, snapped to its step and clamped to its range. */
static void send_setpoint(void)
{
    entity_t * e = model_climate_entity();
    if(send_timer) {
        lv_timer_delete(send_timer);
        send_timer = NULL;
    }
    if(!e) return;
    int32_t sp = lv_subject_get_int(model_setpoint_x10);
    int32_t step = LV_MAX(1, e->sp_step);
    sp = (sp + step / 2) / step * step;
    if(e->sp_max > e->sp_min) sp = LV_CLAMP(LV_MAX(SP_MIN, e->sp_min), sp, LV_MIN(SP_MAX, e->sp_max));
    if(sp != lv_subject_get_int(model_setpoint_x10)) lv_subject_set_int(model_setpoint_x10, sp);
    if(sp != lv_subject_get_int(e->sp_x10)) model_set_setpoint(e, sp);
    if(!held) model_climate_edit(false);
}

static void send_timer_cb(lv_timer_t * t)
{
    send_timer = NULL;   /* one-shot: LVGL deletes it */
    send_setpoint();
}

/* Relative knob drag; values clamp at the ends and never jump across the bottom gap. */
static void knob_cb(lv_event_t * e)
{
    if(!climate_usable()) return;
    lv_event_code_t code = lv_event_get_code(e);
    int32_t cur = lv_subject_get_int(model_setpoint_x10);
    if(code == LV_EVENT_PRESSED) {
        grab = pointer_value() - cur;
        held = true;
        model_climate_edit(true);
        return;
    }
    if(code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        held = false;
        send_setpoint();
        return;
    }
    int32_t v = LV_CLAMP(SP_MIN, pointer_value() - grab, SP_MAX);
    if(v != cur && LV_ABS(v - cur) < (SP_MAX - SP_MIN) / 2) {
        lv_subject_set_int(model_setpoint_x10, v);
        if(send_timer) lv_timer_reset(send_timer);
        else {
            send_timer = lv_timer_create(send_timer_cb, SEND_MS, NULL);
            lv_timer_set_repeat_count(send_timer, 1);
        }
    }
}

/* Parked, this view is shown by cached images. Changes are reported with nav_mark_dirty (box before and
 * after), so nav patches those images and repaints only those boxes when the view is swapped back in. */
static void live_cb(nav_id_t id, bool on)
{
    live = on;
}

/* Chip i: Heat, Cool, Auto (heat_cool, else auto). */
static int32_t chip_mode(int i, const entity_t * e)
{
    if(i == 0) return HA_HVAC_HEAT;
    if(i == 1) return HA_HVAC_COOL;
    return e && !(e->hvac_modes & (1u << HA_HVAC_HEAT_COOL)) && (e->hvac_modes & (1u << HA_HVAC_AUTO)) ? HA_HVAC_AUTO :
           HA_HVAC_HEAT_COOL;
}

static void mode_cb(lv_event_t * e)
{
    lv_obj_t * t = lv_event_get_current_target_obj(e);
    entity_t * c = model_climate_entity();
    if(!c || !climate_usable()) return;
    for(int i = 0; i < 3; i++) {
        if(modes[i] == t) model_set_hvac(c, chip_mode(i, c));
    }
}

/* The checked chip follows the entity's mode. */
static void hvac_observer_cb(lv_observer_t * o, lv_subject_t * s)
{
    int32_t hvac = lv_subject_get_int(model_hvac);
    int32_t m = hvac == HA_HVAC_HEAT ? 0 : hvac == HA_HVAC_COOL ? 1 : hvac == HA_HVAC_HEAT_COOL || hvac == HA_HVAC_AUTO ? 2 : -1;
    if(m != mode) {
        nav_mark_dirty(NAV_CLIMATE, lv_obj_get_parent(modes[0]));
        for(int i = 0; i < 3; i++) lv_obj_set_state(modes[i], LV_STATE_CHECKED, i == m);
        mode = m;
    }
    if(off_btn) {
        bool on = hvac != HA_HVAC_OFF;
        lv_obj_t * icon = lv_obj_get_child(off_btn, 0);
        nav_mark_dirty(NAV_CLIMATE, off_btn);
        theme_icon_set(icon, ICON_POWER, S(28), on ? C_TEXT : C_DIM);
    }
    status_update();
}

static void off_cb(lv_event_t * e)
{
    entity_t * c = model_climate_entity();
    if(c && climate_usable()) model_set_hvac(c, lv_subject_get_int(model_hvac) == HA_HVAC_OFF ? -1 : HA_HVAC_OFF);
}

static void sub_cb(lv_event_t * e)
{
    model_climate_cycle();
}

static void create_header(lv_obj_t * screen)
{
    lv_obj_t * title = theme_label(screen, th.title, C_TEXT, "Climate");
    lbl_sub = theme_label(screen, th.small, C_DIM, "");
    lv_obj_add_event_cb(lbl_sub, sub_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_ext_click_area(lbl_sub, S(16));
    if(th.square) {
        lv_obj_set_pos(title, S(T_HDR_TITLE_X), S(T_HDR_TITLE_Y));
        lv_obj_set_pos(lbl_sub, S(T_HDR_TITLE_X + 2), S(T_HDR_SUB_Y));
        return;
    }
    lv_obj_set_pos(title, S(32), S(48));
    lv_obj_set_pos(lbl_sub, S(34), S(92));
}

/* Off: a glass power button at the header's right (the square page's readouts move left of it). */
static void create_off(lv_obj_t * screen)
{
    int32_t d = th.square ? T_HDR_BTN : 72;
    off_btn = theme_glass_button(screen, ICON_POWER, S(d), S(28));
    lv_obj_set_pos(off_btn, S(688 - d), S(th.square ? T_HDR_BTN_Y : 48));
    lv_obj_set_style_bg_opa(off_btn, 64, LV_STATE_PRESSED);
    lv_obj_add_event_cb(off_btn, off_cb, LV_EVENT_CLICKED, NULL);
    cache_icon(ICON_POWER, S(28), C_DIM);
    lv_obj_set_hidden(off_btn, true);
}

/* The room, the AC (several: "Reception AC  ·  1 of 2 ›", a tap shows the next), the chips and Off it has, the dial
 * dimmed without a usable one. */
static void bind_refresh(void)
{
    entity_t * e = model_climate_entity();
    int32_t slot = lv_subject_get_int(model_climate);
    int32_t key = slot * 64 + model_climate_count() * 8 + model_climate_index() * 2 + climate_usable() +
                  (int32_t)(model_revision() << 16);
    if(key == bind_key) return;
    bind_key = key;
    char buf[80];
    const char * room = model_area_name(lv_subject_get_int(model_room));
    if(e && model_climate_count() > 1)
        lv_snprintf(buf, sizeof(buf), "%s  ·  %d of %d  \u203a", e->name, model_climate_index() + 1, model_climate_count());
    else lv_snprintf(buf, sizeof(buf), "%s", room);
    label_set(lbl_sub, buf);
    lv_obj_set_clickable(lbl_sub, model_climate_count() > 1);

    bool usable = climate_usable();
    nav_mark_dirty(NAV_CLIMATE, lv_obj_get_parent(modes[0]));
    for(int i = 0; i < 3; i++) {
        bool has = !e || (e->hvac_modes & (1u << chip_mode(i, e))) || (i == 2 && (e->hvac_modes & (1u << HA_HVAC_AUTO)));
        lv_obj_set_hidden(modes[i], !has || !e);
    }
    nav_mark_dirty(NAV_CLIMATE, lv_obj_get_parent(modes[0]));
    bool off = e && (e->flags & HA_F_OFF);
    if(lv_obj_is_hidden(off_btn) == off) {
        nav_mark_dirty(NAV_CLIMATE, off_btn);
        lv_obj_set_hidden(off_btn, !off);
        for(int i = 0; i < 2 && th.square; i++) {
            if(!info_rows[i]) continue;
            nav_mark_dirty(NAV_CLIMATE, info_rows[i]);
            lv_obj_align(info_rows[i], LV_ALIGN_TOP_RIGHT, off ? -S(32 + T_HDR_BTN + 16) : -S(32), lv_obj_get_y(info_rows[i]));
            lv_obj_update_layout(info_rows[i]);
            nav_mark_dirty(NAV_CLIMATE, info_rows[i]);
        }
    }
    /* dimmed dial, no knob: nothing to set */
    if(!live) nav_mark_dirty(NAV_CLIMATE, glow);
    lv_obj_set_style_arc_opa(dial, usable ? LV_OPA_COVER : 70, LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(glow, usable ? 190 : 0, LV_PART_INDICATOR);
    lv_obj_set_style_opa(dial, usable ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_clickable(touch, usable);
    if(!usable) {
        label_set(lbl_int, "\u2013");
        label_set(lbl_frac, "\u2013");
    }
    else {
        int32_t sp = lv_subject_get_int(model_setpoint_x10);
        label_set_int(lbl_int, sp / 10);
        label_set_int(lbl_frac, sp % 10);
    }
    lv_obj_invalidate(dial);
    temp_observer_cb(NULL, model_temp_x10);
    hum_observer_cb(NULL, model_humidity);
    status_update();
}

static void bind_observer_cb(lv_observer_t * o, lv_subject_t * s)
{
    bind_refresh();
}

/* Rows of a dial-centred square of size `size` that a 270-degree arc of `width` can touch (+2 px): the
 * bottom gap between the end caps is never drawn, so textures drop those rows. */
static int32_t arc_rows(int32_t size, int32_t width)
{
    int32_t r_mid = (size - width) / 2;
    return size / 2 + r_mid * 7071 / 10000 + width / 2 + 2;
}

static void create_dial(lv_obj_t * screen)
{
    int32_t d = S(600);
    lv_draw_buf_t * tex = bake_dial_texture(d);
    lv_draw_buf_t * halo = bake_glow_texture(tex, d);
    int32_t gp = ((int32_t)halo->header.w - d) / 2;   /* cache_glow rounds the pad up to a multiple of 4 */
    halo = cache_buf_keep_rows(halo, arc_rows(d + 2 * gp, S(36) + 2 * gp));
    tex = cache_buf_keep_rows(tex, arc_rows(d, S(36)));

    lv_obj_t * bg = lv_image_create(screen);
    int32_t top = S(DIAL_CY - 300);
    lv_image_set_src(bg, cache_buf_keep_rows(bake_dial_bg(S(60), top, d), arc_rows(d, S(36))));
    lv_obj_set_pos(bg, S(60), top);
    lv_obj_set_clickable(bg, false);
    cache_set_opaque(bg);

    glow = dial_arc(screen, d + 2 * gp, S(36) + 2 * gp, halo);
    lv_obj_set_pos(glow, S(60) - gp, top - gp);
    lv_obj_set_style_arc_opa(glow, 190, LV_PART_INDICATOR);
    lv_obj_set_clickable(glow, false);

    dial = dial_arc(screen, d, S(36), tex);
    lv_obj_set_pos(dial, S(60), top);
    lv_obj_add_style(dial, &th.st_knob, LV_PART_KNOB);
    lv_obj_set_style_pad_all(dial, S(8), LV_PART_KNOB);
    lv_obj_set_clickable(dial, false);

    /* Input: an invisible box that follows the knob. Page swipes that start elsewhere on the ring
     * still reach nav, and the drawn arcs only update through the observer (dial_show). */
    touch = theme_plain(screen);
    lv_obj_set_size(touch, S(KNOB_HIT), S(KNOB_HIT));
    lv_obj_set_ext_click_area(touch, S(16));
    lv_obj_add_event_cb(touch, knob_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(touch, knob_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(touch, knob_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(touch, knob_cb, LV_EVENT_PRESS_LOST, NULL);
    nav_claim_drag(touch);
}

/* Scale ends: portrait below the end caps; square just inside them (the mode chips use the bottom gap). After
 * the plate, so a plate-started redraw still draws them. */
static void create_ends(lv_obj_t * screen)
{
    static const char * const ends[2] = { "16°", "30°" };
    int32_t dx = th.square ? 163 : 199;
    int32_t dy = th.square ? 150 : 236;
    for(int i = 0; i < 2; i++) {
        lv_obj_t * l = theme_label(screen, th.small, C_DIM, ends[i]);
        lv_obj_align(l, LV_ALIGN_TOP_MID, i ? S(dx) : -S(dx), S(DIAL_CY + dy));
    }
}

static lv_obj_t * numeral(lv_obj_t * parent, const char * text)
{
    lv_obj_t * l = theme_label(parent, th.huge, C_TEXT, text);
    lv_obj_set_style_text_letter_space(l, -S(4), 0);
    lv_obj_add_event_cb(l, tight_ext_cb, LV_EVENT_REFR_EXT_DRAW_SIZE, NULL);
    lv_obj_refresh_ext_draw_size(l);
    return l;
}

static void create_readout(lv_obj_t * screen)
{
    lv_obj_t * plate = theme_plain(screen);
    lv_obj_set_size(plate, S(2 * PLATE_R), S(2 * PLATE_R));
    lv_obj_set_pos(plate, S(DIAL_CX - PLATE_R), S(DIAL_CY - PLATE_R));
    lv_obj_set_clickable(plate, false);
    lv_obj_add_event_cb(plate, plate_cb, LV_EVENT_COVER_CHECK, NULL);
    lv_obj_add_event_cb(plate, plate_cb, LV_EVENT_DRAW_MAIN, NULL);

    lv_obj_t * cap = theme_label(screen, th.small, C_DIM, "SET TO");
    lv_obj_set_style_text_letter_space(cap, S(3), 0);
    lv_obj_align(cap, LV_ALIGN_TOP_MID, 0, S(DIAL_CY - 128));

    lbl_int = numeral(screen, "");
    lv_obj_align(lbl_int, LV_ALIGN_TOP_RIGHT, -(th.w - S(DOT_X)), S(NUM_Y));
    lv_obj_t * dot = numeral(screen, ".");
    lv_obj_set_pos(dot, S(DOT_X), S(NUM_Y));
    lbl_frac = numeral(screen, "");
    lv_obj_set_pos(lbl_frac, S(DOT_X + DOT_W), S(NUM_Y));
    lv_obj_t * unit = theme_label(screen, th.title, C_DIM, "°C");
    lv_obj_set_pos(unit, S(UNIT_X), S(NUM_Y + 34));

    lbl_status = theme_label(screen, th.small, C_DIM, "");
    lv_obj_align(lbl_status, LV_ALIGN_TOP_MID, 0, S(DIAL_CY + 92));
}

static void create_modes(lv_obj_t * screen)
{
    lv_obj_t * row = theme_plain(screen);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, S(16), 0);
    lv_obj_align(row, LV_ALIGN_TOP_MID, 0, S(MODES_Y));

    static const char * const names[3] = { "Heat", "Cool", "Auto" };
    for(int i = 0; i < 3; i++) {
        lv_obj_t * chip = theme_plain(row);
        cache_glass_apply(chip, LV_RADIUS_CIRCLE);
        lv_obj_add_style(chip, &th.st_chip, 0);
        lv_obj_add_style(chip, &th.st_chip_on, LV_STATE_CHECKED);
        lv_obj_set_size(chip, S(th.square ? 136 : 152), LV_SIZE_CONTENT);
        lv_obj_set_clickable(chip, true);
        lv_obj_add_event_cb(chip, mode_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_t * l = lv_label_create(chip);
        lv_label_set_text(l, names[i]);
        lv_obj_center(l);
        modes[i] = chip;
    }
}

static lv_obj_t * create_tile(lv_obj_t * screen, int32_t x, icon_t icon, lv_color_t tint, const char * caption)
{
    lv_area_t a = { S(x), S(TILE_Y), S(x + 316) - 1, S(TILE_Y + TILE_H) - 1 };
    lv_obj_t * tile = cache_glass_panel(screen, &a, S(28));

    lv_obj_t * badge = theme_plain(tile);
    lv_obj_set_size(badge, S(56), S(56));
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(badge, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(badge, 26, 0);
    lv_obj_align(badge, LV_ALIGN_LEFT_MID, S(22), 0);
    lv_obj_center(theme_icon(badge, icon, S(30), tint));

    lv_obj_t * cap = theme_label(tile, th.small, C_DIM, caption);
    lv_obj_set_pos(cap, S(96), S(22));
    lv_obj_t * value = theme_label(tile, th.title, C_TEXT, "");
    lv_obj_set_pos(value, S(96), S(52));
    return value;
}

/* Square: humidity and room temperature as a right-aligned two-line readout opposite the title
 * (no room for the portrait glass tiles below the dial). Plain text over the wallpaper. */
static lv_obj_t * create_info(lv_obj_t * screen, int32_t y, icon_t icon, lv_color_t tint, const lv_font_t * font,
                              lv_color_t color, int32_t icon_px)
{
    lv_obj_t * row = theme_plain(screen);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, S(8), 0);
    lv_obj_set_clickable(row, false);
    theme_icon(row, icon, S(icon_px), tint);
    lv_obj_t * value = theme_label(row, font, color, "");
    lv_obj_align(row, LV_ALIGN_TOP_RIGHT, -S(32), S(y));
    info_rows[info_rows[0] ? 1 : 0] = row;
    return value;
}

void scr_thermo_create(lv_obj_t * screen)
{
    dial_cy = th.square ? 356 : 560;
    create_dial(screen);
    create_header(screen);   /* after the dial: on square its opaque baked background reaches the title */
    create_readout(screen);
    create_ends(screen);
    create_modes(screen);
    create_off(screen);
    if(th.square) {
        lbl_hum = create_info(screen, T_HDR_TITLE_Y, ICON_DROP, lv_color_hex(0x7dd3fc), th.title, C_TEXT, 28);
        lbl_now = create_info(screen, T_HDR_SUB_Y, ICON_THERMO, lv_color_hex(0xfdba74), th.small, C_DIM, 22);
    }
    else {
        lbl_hum = create_tile(screen, 32, ICON_DROP, lv_color_hex(0x7dd3fc), "Humidity");
        lbl_now = create_tile(screen, 372, ICON_THERMO, lv_color_hex(0xfdba74), "Now");
    }

    lv_subject_add_observer_obj(model_setpoint_x10, setpoint_observer_cb, lbl_frac, NULL);
    lv_subject_add_observer_obj(model_temp_x10, temp_observer_cb, lbl_now, NULL);
    lv_subject_add_observer_obj(model_humidity, hum_observer_cb, lbl_hum, NULL);
    lv_subject_t * binds[] = { model_climate, model_climate_avail, model_room, model_rev };
    for(size_t i = 0; i < sizeof(binds) / sizeof(binds[0]); i++) lv_subject_add_observer_obj(binds[i], bind_observer_cb, lbl_sub, NULL);
    lv_subject_add_observer_obj(model_hvac, hvac_observer_cb, modes[0], NULL);
    lv_subject_add_observer_obj(model_hvac_action, hvac_observer_cb, modes[0], NULL);
    nav_set_live_cb(NAV_CLIMATE, live_cb);
}
