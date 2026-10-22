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
 * Settings page (NAV5_SPEC 8.4): two grouped lists on cached-crop glass panels over the page wallpaper.
 * No live blur, no scrolling: each group shows the blurred wallpaper under it, cropped once at boot (R3, R9, R12).
 * Live parts are small: RSSI label/bars (1 Hz), switch, slider (one knob shadow geometry, R4)
 * and a 40 px (portrait 44) Lottie (recoloured to the app's green) that plays once per live and is idle otherwise (R10).
 * Every change while parked is reported to nav (nav_mark_dirty), which keeps the page snapshot in step.
 *
 * Group 1 (HA_SPEC 7.4): Wi-Fi (the network's name from the backend, escaped and cut to fit, and the link's state);
 * Home Assistant (the link's state, its endpoint when a fallback, the tailnet or the remote, is configured, and a
 * coloured dot; a tap retries while offline or after a rejected token); Room (the panel's own room: a tap opens the
 * room picker in "set default" mode).
 */
#include "ui.h"
#include "src/widgets/lottie/lv_lottie_private.h"
#include "pace_api.h"

#define ROW_H    (th.square ? 76 : 128)   /* square: all six rows end above the page dots */
#define BAND_H   (th.square ? 44 : 72)
#define GROUP_W  656
#define BADGE    56
#define KNOB_D   36
#define LOTTIE_MAX 44
#define LOTTIE_PX  (th.square ? 40 : LOTTIE_MAX)   /* the size of the other row accessories */
#define TEXT_X   (24 + BADGE + 20)   /* text column from the group's inner left edge */

static lv_obj_t * lbl_wifi;
static lv_obj_t * bars[4];
static int32_t bars_level = -1;
static lv_obj_t * lbl_ha;
static lv_obj_t * ha_halo;
static lv_obj_t * ha_dot;
static lv_obj_t * lbl_room;
static lv_obj_t * room_chev;
static lv_obj_t * slider;
static lv_obj_t * lbl_bright;
static lv_obj_t * lottie;
static lv_anim_exec_xcb_t lottie_exec;
static int32_t lottie_frames;
static int32_t lottie_ms;

static lv_obj_t * group_create(lv_obj_t * screen, int32_t y)
{
    lv_obj_t * g = cache_glass_panel(screen, NULL, S(28));
    lv_obj_set_pos(g, S(T_MARGIN), S(y));
    lv_obj_set_size(g, S(GROUP_W), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(g, LV_FLEX_FLOW_COLUMN);
    return g;
}

typedef struct {
    icon_t icon;
    uint32_t top;
    uint32_t bottom;
    bool dark_ink;
} badge_t;

static const badge_t B_WIFI = { ICON_WIFI, 0x5ea8ff, 0x2f6fe4, false };
static const badge_t B_HA = { ICON_HOME, 0x4fd4ea, 0x1590b8, false };
static const badge_t B_ROOM = { ICON_ROOM, 0x5be39a, 0x17a35a, false };
static const badge_t B_DISPLAY = { ICON_BULB, 0xffe3a3, 0xff9a4a, true };
static const badge_t B_FW = { ICON_BOLT, 0xb39cff, 0x7a4fe6, false };
static const badge_t B_DEVICE = { ICON_CHIP, 0xa3adbb, 0x5d6676, false };

static lv_obj_t * row_create(lv_obj_t * group, const badge_t * b, const char * title, lv_obj_t ** value_out)
{
    lv_obj_t * row = theme_plain(group);
    lv_obj_add_style(row, &th.st_row, 0);
    lv_obj_set_size(row, lv_pct(100), S(ROW_H));
    lv_obj_set_style_pad_ver(row, 0, 0);
    lv_obj_set_style_border_width(row, 0, 0);

    lv_obj_t * badge = theme_plain(row);
    lv_obj_set_clickable(badge, false);   /* a tap anywhere on a row is the row's */
    lv_obj_set_size(badge, S(BADGE), S(BADGE));
    lv_obj_set_style_radius(badge, S(16), 0);
    lv_obj_set_style_bg_color(badge, lv_color_hex(b->top), 0);
    lv_obj_set_style_bg_grad_color(badge, lv_color_hex(b->bottom), 0);
    lv_obj_set_style_bg_grad_dir(badge, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_center(theme_icon(badge, b->icon, S(30), b->dark_ink ? C_DARK_TEXT : C_TEXT));

    lv_obj_t * col = theme_plain(row);
    lv_obj_set_clickable(col, false);
    lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, S(4), 0);
    theme_label(col, th.body, C_TEXT, title);
    lv_obj_t * value = theme_label(col, th.small, C_DIM, "");
    if(value_out) *value_out = value;
    return row;
}

/* Hairline inset to the text column (iOS grouped-list style). */
static void sep_add(lv_obj_t * parent, int32_t pad_left, int32_t h)
{
    lv_obj_t * sep = theme_plain(parent);
    lv_obj_set_ignore_layout(sep, true);
    lv_obj_set_size(sep, S(GROUP_W) - 2 - S(TEXT_X), 1);
    lv_obj_set_pos(sep, S(TEXT_X) - pad_left, h - 1);
    lv_obj_set_style_bg_color(sep, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(sep, 24, 0);
}

static void label_mark_set(lv_obj_t * label, const char * text)
{
    if(lv_strcmp(lv_label_get_text(label), text) == 0) return;
    nav_mark_dirty(NAV_SETTINGS, label);
    lv_label_set_text(label, text);
    nav_mark_dirty(NAV_SETTINGS, label);
}

/* A network's name as the Wi-Fi row shows it: an SSID is up to 32 bytes of anything. Well-formed UTF-8 is kept; a
 * control character, or a byte that isn't part of a well-formed character, shows as "?", so the row stays one line. */
static void wifi_name_escape(char * out, size_t cap, const char * name)
{
    static const uint32_t least[] = { 0, 0, 0x80, 0x800, 0x10000 };   /* below it, an overlong form */
    size_t o = 0;
    for(const uint8_t * s = (const uint8_t *)name; *s;) {
        size_t n = *s < 0x80 ? 1 : (*s & 0xe0) == 0xc0 ? 2 : (*s & 0xf0) == 0xe0 ? 3 : (*s & 0xf8) == 0xf0 ? 4 : 0;
        uint32_t c = n == 1 ? *s : *s & (0x7f >> n);
        for(size_t k = 1; k < n; k++) {
            if((s[k] & 0xc0) != 0x80) {
                n = 0;
                break;
            }
            c = c << 6 | (s[k] & 0x3f);
        }
        bool shown = n && c >= least[n] && c <= 0x10ffff && (c < 0xd800 || c > 0xdfff) && c >= 0x20 &&
                     (c < 0x7f || c >= 0xa0);
        if(o + (shown ? n : 1) >= cap) break;
        if(shown) lv_memcpy(out + o, s, n);
        else out[o] = '?';
        o += shown ? n : 1;
        s += n ? n : 1;
    }
    out[o] = '\0';
}

/* "name · state" in out, the name cut with an ellipsis, by whole characters, until the text fits the value's column. */
static void wifi_text_fit(char * out, size_t cap, const char * name, const char * state)
{
    lv_obj_update_layout(lbl_wifi);   /* the column's width, before the page is first drawn too */
    int32_t room = lv_obj_get_content_width(lv_obj_get_parent(lbl_wifi));
    const lv_font_t * font = lv_obj_get_style_text_font(lbl_wifi, LV_PART_MAIN);
    int32_t space = lv_obj_get_style_text_letter_space(lbl_wifi, LV_PART_MAIN);
    size_t len = lv_strlen(name), n = len;
    for(;;) {
        lv_snprintf(out, cap, "%.*s%s \xc2\xb7 %s", (int)n, name, n < len ? "\xe2\x80\xa6" : "", state);
        lv_point_t sz;
        lv_text_get_size(&sz, out, font, space, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if(sz.x <= room || n == 0) return;
        do n--; while(n > 0 && ((uint8_t)name[n] & 0xc0) == 0x80);
    }
}

/* The Wi-Fi row: the network's name and the link's state, on one line (a name too long for it is cut, the state
 * kept), and the signal's bars while connected. */
static void wifi_observer_cb(lv_observer_t * o, lv_subject_t * s)
{
    int32_t wifi = lv_subject_get_int(model_wifi);
    int32_t rssi = lv_subject_get_int(model_wifi_rssi);
    char name[MODEL_WIFI_NAME_MAX + 1], state[32], buf[96];
    if(wifi == MODEL_WIFI_UP && rssi) lv_snprintf(state, sizeof(state), "connected \xc2\xb7 %d dBm", (int)rssi);
    else lv_snprintf(state, sizeof(state), "%s", wifi == MODEL_WIFI_UP ? "connected" : "connecting\xe2\x80\xa6");
    wifi_name_escape(name, sizeof(name), lv_subject_get_string(model_wifi_name));
    if(wifi == MODEL_WIFI_DOWN) lv_snprintf(buf, sizeof(buf), "Not connected");
    else if(name[0]) wifi_text_fit(buf, sizeof(buf), name, state);
    else lv_snprintf(buf, sizeof(buf), "C%s", state + 1);   /* "Connected · -54 dBm", "Connecting…" */
    label_mark_set(lbl_wifi, buf);
    int32_t level = wifi != MODEL_WIFI_UP || rssi == 0 ? 0 : rssi > -55 ? 4 : rssi > -62 ? 3 : rssi > -68 ? 2 : 1;
    if(level == bars_level) return;
    bars_level = level;
    for(int i = 0; i < 4; i++) lv_obj_set_style_bg_opa(bars[i], i < level ? LV_OPA_COVER : 60, 0);
    nav_mark_dirty(NAV_SETTINGS, lv_obj_get_parent(bars[0]));
}

static void wifi_bars_create(lv_obj_t * row)
{
    lv_obj_t * box = theme_plain(row);
    lv_obj_set_size(box, LV_SIZE_CONTENT, S(28));
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(box, S(5), 0);
    for(int i = 0; i < 4; i++) {
        bars[i] = theme_plain(box);
        lv_obj_set_size(bars[i], S(6), S(10 + i * 6));
        lv_obj_set_style_radius(bars[i], S(3), 0);
        lv_obj_set_style_bg_color(bars[i], C_TEXT, 0);
        lv_obj_set_style_bg_opa(bars[i], LV_OPA_COVER, 0);
    }
}

static void status_dot_create(lv_obj_t * row)
{
    ha_halo = theme_plain(row);
    lv_obj_set_clickable(ha_halo, false);
    lv_obj_set_size(ha_halo, S(30), S(30));
    lv_obj_set_style_radius(ha_halo, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ha_halo, C_GREEN, 0);
    lv_obj_set_style_bg_opa(ha_halo, 46, 0);
    ha_dot = theme_plain(ha_halo);
    lv_obj_set_clickable(ha_dot, false);
    lv_obj_set_size(ha_dot, S(14), S(14));
    lv_obj_set_style_radius(ha_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ha_dot, C_GREEN, 0);
    lv_obj_set_style_bg_opa(ha_dot, LV_OPA_COVER, 0);
    lv_obj_center(ha_dot);
}

/* The Home Assistant row: the link's state, a dot in grey (not set up), amber (on its way, offline), green or red.
 * With a fallback configured it also names the endpoint: "local", Tailscale or Home Assistant Cloud while on it. */
static void link_observer_cb(lv_observer_t * o, lv_subject_t * s)
{
    int32_t link = lv_subject_get_int(model_link);
    int32_t n = lv_subject_get_int(model_link_count);
    int32_t via = lv_subject_get_int(model_link_via);
    const char * cloud = via == MODEL_VIA_REMOTE ? " via Home Assistant Cloud" :
                         via == MODEL_VIA_TAILNET ? " via Tailscale" : "";
    char buf[80];
    lv_color_t c = lv_color_hex(0xf5a524);
    switch(link) {
        case MODEL_LINK_NONE:
            lv_snprintf(buf, sizeof(buf), "Not set up \xc2\xb7 use the Muse app or USB");
            c = lv_color_hex(0x8a93a0);
            break;
        case MODEL_LINK_CONNECTING: lv_snprintf(buf, sizeof(buf), "Connecting%s\xe2\x80\xa6", cloud); break;
        case MODEL_LINK_SYNCING: lv_snprintf(buf, sizeof(buf), "Syncing%s\xe2\x80\xa6", cloud); break;
        case MODEL_LINK_ONLINE:
            if(via == MODEL_VIA_REMOTE) lv_snprintf(buf, sizeof(buf), "Connected via Home Assistant Cloud");
            else if(via == MODEL_VIA_TAILNET)
                lv_snprintf(buf, sizeof(buf), "Connected via Tailscale \xc2\xb7 %d devices", (int)n);
            else lv_snprintf(buf, sizeof(buf), "Connected \xc2\xb7 %s%d devices",
                             via == MODEL_VIA_LOCAL ? "local \xc2\xb7 " : "", (int)n);
            c = C_GREEN;
            break;
        case MODEL_LINK_STARTING: lv_snprintf(buf, sizeof(buf), "Home Assistant is starting"); break;
        case MODEL_LINK_OFFLINE: lv_snprintf(buf, sizeof(buf), "Offline \xc2\xb7 retrying \xc2\xb7 tap to retry now"); break;
        case MODEL_LINK_AUTH_FAILED:
            lv_snprintf(buf, sizeof(buf), "Token rejected \xc2\xb7 tap to retry");
            c = lv_color_hex(0xef4444);
            break;
        default:
            lv_snprintf(buf, sizeof(buf), "Home too large for the panel");
            c = lv_color_hex(0xef4444);
            break;
    }
    label_mark_set(lbl_ha, buf);
    if(!lv_color_eq(lv_obj_get_style_bg_color(ha_dot, 0), c)) {
        lv_obj_set_style_bg_color(ha_halo, c, 0);
        lv_obj_set_style_bg_color(ha_dot, c, 0);
        nav_mark_dirty(NAV_SETTINGS, ha_halo);
    }
}

static void ha_tap_cb(lv_event_t * e)
{
    int32_t link = lv_subject_get_int(model_link);
    if(link == MODEL_LINK_OFFLINE || link == MODEL_LINK_AUTH_FAILED) model_retry();
}

/* The panel's room; with more than one area a chevron says the row opens the picker. */
static void room_observer_cb(lv_observer_t * o, lv_subject_t * s)
{
    char buf[80];
    lv_snprintf(buf, sizeof(buf), "%s \xc2\xb7 this panel", model_area_name(model_default_room()));
    label_mark_set(lbl_room, buf);
    bool pick = model_area_count() > 1;
    if(lv_obj_is_hidden(room_chev) == pick) {
        nav_mark_dirty(NAV_SETTINGS, room_chev);
        lv_obj_set_hidden(room_chev, !pick);
    }
}

static void room_tap_cb(lv_event_t * e)
{
    if(model_area_count() > 1 && !nav_busy()) ui_open_room_picker(true);
}

static void bright_observer_cb(lv_observer_t * o, lv_subject_t * s)
{
    int32_t v = lv_subject_get_int(s);
    char buf[32];
    lv_snprintf(buf, sizeof(buf), "Brightness \xc2\xb7 %d%%", (int)v);
    label_mark_set(lbl_bright, buf);
    if(lv_slider_get_value(slider) != v && !lv_slider_is_dragged(slider)) lv_slider_set_value(slider, v, LV_ANIM_OFF);
    nav_mark_dirty(NAV_SETTINGS, slider);
}

static void bright_changed_cb(lv_event_t * e)
{
    lv_subject_set_int(model_brightness, lv_slider_get_value(slider));
}

static void slider_band_create(lv_obj_t * group)
{
    lv_obj_t * band = theme_plain(group);
    lv_obj_set_size(band, lv_pct(100), S(BAND_H));
    lv_obj_set_style_pad_left(band, S(TEXT_X), 0);
    lv_obj_set_style_pad_right(band, S(24 + KNOB_D / 2), 0);
    sep_add(band, S(TEXT_X), S(BAND_H));

    slider = lv_slider_create(band);
    lv_obj_remove_style_all(slider);
    lv_obj_set_size(slider, lv_pct(100), S(10));
    lv_obj_align(slider, LV_ALIGN_TOP_MID, 0, S(KNOB_D / 2 - 5));   /* the knob's top on the band's top edge */
    lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(slider, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(slider, 50, 0);
    lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider, C_WARM_A, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_add_style(slider, &th.st_knob, LV_PART_KNOB);
    lv_obj_set_style_pad_all(slider, S((KNOB_D - 10) / 2), LV_PART_KNOB);
    lv_obj_set_ext_click_area(slider, S(24));
    lv_slider_set_range(slider, 0, 100);
    nav_claim_drag(slider);
    lv_obj_add_event_cb(slider, bright_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);
}

/* Lottie: LVGL's built-in infinite anim is replaced by a one-shot anim per live, so ThorVG
 * renders only for ~1 s after the page settles and lv_anim_count_running() returns to 0. */
static void lottie_deleted_cb(lv_anim_t * a)
{
    ((lv_lottie_t *)lottie)->anim = NULL;
}

static void lottie_stop(void)
{
    lv_anim_delete(lottie, lottie_exec);
    ((lv_lottie_t *)lottie)->anim = NULL;
}

static void lottie_play(void)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, lottie);
    lv_anim_set_exec_cb(&a, lottie_exec);
    lv_anim_set_values(&a, 0, lottie_frames);
    lv_anim_set_duration(&a, (uint32_t)lottie_ms);
    lv_anim_set_deleted_cb(&a, lottie_deleted_cb);
    ((lv_lottie_t *)lottie)->anim = lv_anim_start(&a);
}

/* Frame 0 is rendered directly (cache_lottie_frame): LVGL's exec cb skips objects parked off-screen. */
static void lottie_rewind_cb(void * user_data)
{
    if(((lv_lottie_t *)lottie)->anim) return;
    cache_lottie_frame(lottie, 0);
    nav_mark_dirty(NAV_SETTINGS, lottie);
}

static void lottie_create(lv_obj_t * row)
{
    static uint8_t buf[LOTTIE_MAX * LOTTIE_MAX * 4];
    size_t len;
    const char * json = cache_lottie_check(&len);
    lottie = lv_lottie_create(row);
    cache_canvas_guard(lottie);
    lv_lottie_set_buffer(lottie, LOTTIE_PX, LOTTIE_PX, buf);
    lv_lottie_set_src_data(lottie, json, len);
    lv_obj_set_size(lottie, LOTTIE_PX, LOTTIE_PX);
    lv_obj_set_clickable(lottie, false);

    lv_anim_t * a = lv_lottie_get_anim(lottie);
    lottie_exec = a->exec_cb;
    lottie_frames = a->end_value;
    lottie_ms = a->duration;
    lottie_stop();
}

/* The rewind is deferred: nav parks the page right after live = false. */
static void live_cb(nav_id_t id, bool live)
{
    if(live) {
        lottie_play();
        return;
    }
    nav_mark_dirty(NAV_SETTINGS, lottie);
    lottie_stop();
    lv_async_call(lottie_rewind_cb, NULL);
}

static void home_event_cb(lv_event_t * e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if(code == LV_EVENT_PRESSED) nav_prewarm(NAV_HOME);
    else if(code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST || code == LV_EVENT_INDEV_RESET) nav_prewarm_release();
    else if(code == LV_EVENT_CLICKED) nav_goto(NAV_HOME, true);
}

static void header_create(lv_obj_t * screen)
{
    lv_obj_t * title = theme_label(screen, th.title, C_TEXT, "Settings");
    lv_obj_set_pos(title, S(T_HDR_TITLE_X), S(th.square ? T_HDR_TITLE_Y : 72));

    int32_t d = th.square ? T_HDR_BTN : 72;
    lv_obj_t * home = theme_glass_button(screen, ICON_HOME, S(d), S(th.square ? 28 : 32));
    lv_obj_set_pos(home, S(688 - d), S(th.square ? T_HDR_BTN_Y : 56));
    lv_obj_set_style_bg_opa(home, 64, LV_STATE_PRESSED);
    lv_obj_add_event_cb(home, home_event_cb, LV_EVENT_ALL, NULL);
}

static void detail_chip_create(lv_obj_t * row)
{
    lv_obj_t * chip = theme_plain(row);
    lv_obj_set_size(chip, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(chip, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(chip, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(chip, 26, 0);
    lv_obj_set_style_pad_hor(chip, S(14), 0);
    lv_obj_set_style_pad_ver(chip, S(6), 0);
    lv_obj_t * l = theme_label(chip, th.small, C_TEXT, "");
    lv_label_set_text_fmt(l, "%d\xc3\x97%d", (int)th.w, (int)th.h);
}

/* Portrait only (iOS grouped list): the square page has no room above its groups. */
static void section_label(lv_obj_t * screen, int32_t y, const char * text)
{
    if(th.square) return;
    lv_obj_set_pos(theme_label(screen, th.small, C_DIM, text), S(T_MARGIN + 24), S(y));
}

static void group_network_create(lv_obj_t * screen)
{
    section_label(screen, 152, "Network");
    lv_obj_t * g = group_create(screen, th.square ? 112 : 192);
    lv_obj_t * v;

    lv_obj_t * wifi = row_create(g, &B_WIFI, "Wi-Fi", &lbl_wifi);
    wifi_bars_create(wifi);
    sep_add(wifi, S(24), S(ROW_H));
    lv_subject_add_observer_obj(model_wifi, wifi_observer_cb, lbl_wifi, NULL);
    lv_subject_add_observer_obj(model_wifi_name, wifi_observer_cb, lbl_wifi, NULL);
    lv_subject_add_observer_obj(model_wifi_rssi, wifi_observer_cb, lbl_wifi, NULL);

    lv_obj_t * ha = row_create(g, &B_HA, "Home Assistant", &lbl_ha);
    status_dot_create(ha);
    sep_add(ha, S(24), S(ROW_H));
    lv_obj_set_clickable(ha, true);
    lv_obj_set_style_bg_opa(ha, 20, LV_STATE_PRESSED);
    lv_obj_add_event_cb(ha, ha_tap_cb, LV_EVENT_CLICKED, NULL);
    lv_subject_add_observer_obj(model_link, link_observer_cb, lbl_ha, NULL);
    lv_subject_add_observer_obj(model_link_count, link_observer_cb, lbl_ha, NULL);
    lv_subject_add_observer_obj(model_link_via, link_observer_cb, lbl_ha, NULL);

    lv_obj_t * room = row_create(g, &B_ROOM, "Room", &lbl_room);
    lv_obj_set_clickable(room, true);
    lv_obj_set_style_bg_opa(room, 20, LV_STATE_PRESSED);
    lv_obj_add_event_cb(room, room_tap_cb, LV_EVENT_CLICKED, NULL);
    room_chev = theme_icon(room, ICON_CHEVRON_RIGHT, S(28), C_DIM);
    lv_obj_set_hidden(room_chev, true);
    lv_subject_add_observer_obj(model_rev, room_observer_cb, lbl_room, NULL);
    lv_subject_add_observer_obj(model_room, room_observer_cb, lbl_room, NULL);
    (void)v;
}

static void group_device_create(lv_obj_t * screen)
{
    section_label(screen, 616, "This panel");
    lv_obj_t * g = group_create(screen, th.square ? 356 : 656);
    lv_obj_t * v;

    row_create(g, &B_DISPLAY, "Display", &lbl_bright);
    slider_band_create(g);
    lv_subject_add_observer_obj(model_brightness, bright_observer_cb, lbl_bright, NULL);

    lv_obj_t * fw = row_create(g, &B_FW, "Firmware", &v);
    lv_label_set_text(v, "Up to date \xc2\xb7 0.1.0");
    lottie_create(fw);
    sep_add(fw, S(24), S(ROW_H));

    lv_obj_t * dev = row_create(g, &B_DEVICE, "Device", &v);
    lv_label_set_text_fmt(v, "%s \xc2\xb7 ESP32-P4 \xc2\xb7 %s", pace_board_name(), pace_depth_name());
    detail_chip_create(dev);
}

void scr_settings_create(lv_obj_t * screen)
{
    header_create(screen);
    group_network_create(screen);
    group_device_create(screen);
    nav_set_live_cb(NAV_SETTINGS, live_cb);
}
