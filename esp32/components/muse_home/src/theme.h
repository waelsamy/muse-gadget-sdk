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
 * Design tokens, fonts, styles, gradients and icon sources.
 * All sizes are authored for 720x1280 and scaled with S() for other targets.
 */
#pragma once

#include "lvgl.h"

/* Colour depth: -DSIM_DEPTH on the desktop, else derived from LVGL's default colour format (device builds). */
#ifndef SIM_DEPTH
#define SIM_DEPTH_LV_COLOR_FORMAT_RGB565 16
#define SIM_DEPTH_LV_COLOR_FORMAT_RGB888 24
#define SIM_DEPTH_OF(cf)  SIM_DEPTH_##cf
#define SIM_DEPTH_CF(cf)  SIM_DEPTH_OF(cf)
#define SIM_DEPTH         SIM_DEPTH_CF(LV_COLOR_FORMAT_DEFAULT)
#endif
#if SIM_DEPTH != 16 && SIM_DEPTH != 24
#error "SIM_DEPTH must be 16 or 24 (LV_COLOR_FORMAT_DEFAULT RGB565 or RGB888)"
#endif

typedef struct {
    int32_t w;
    int32_t h;
    float s;                    /* min(w, h) / 720 */
    bool square;                /* 720x720 class panel (Waveshare ESP32-P4-WIFI6-Touch-LCD-4B): square layouts */
    const lv_font_t * small;    /* Inter Medium 22 */
    const lv_font_t * body;     /* Inter Medium 26 */
    const lv_font_t * title;    /* Inter SemiBold 34 */
    const lv_font_t * large;    /* Inter SemiBold 56 */
    const lv_font_t * huge;     /* Inter SemiBold 168 (numerals) */
    const lv_font_t * title_nokern; /* Inter SemiBold 34 without kerning (Lab typography probe only); the others
                                     * are kerned by theme.c (Inter's Latin pairs are not read by Tiny TTF) */
    lv_style_t st_card;         /* card OFF: translucent sheen gradient, faint black shadow (same geometry) */
    lv_style_t st_card_on_warm; /* card ON (lights): vertical warm gradient + warm shadow */
    lv_style_t st_card_on_teal; /* card ON (others): vertical teal gradient + teal shadow */
    lv_style_t st_chip;         /* pill chip geometry/text (glass applied separately) */
    lv_style_t st_chip_on;      /* checked chip: solid white, dark text */
    lv_style_t st_knob;         /* circle knob, the one live box_shadow geometry */
    lv_style_t st_row;          /* settings row: padding, bottom hairline, flex row */
    lv_grad_dsc_t grad_warm_v;
    lv_grad_dsc_t grad_teal_v;
    lv_grad_dsc_t grad_fill_v;
    lv_grad_dsc_t grad_card_off_v; /* white, brighter top 30 % (glass edge); baked into the Home sheet only */
} theme_t;

extern theme_t th;

static inline int32_t S(int32_t px)
{
    return (int32_t)(px * th.s + 0.5f);
}

/* lv_area_intersect is private in 9.6. `res` may alias `a` or `b`. Returns false if they do not overlap. */
static inline bool theme_area_intersect(lv_area_t * res, const lv_area_t * a, const lv_area_t * b)
{
    lv_area_t r = { LV_MAX(a->x1, b->x1), LV_MAX(a->y1, b->y1), LV_MIN(a->x2, b->x2), LV_MIN(a->y2, b->y2) };
    *res = r;
    return r.x1 <= r.x2 && r.y1 <= r.y2;
}

#define C_BG        lv_color_hex(0x07090d)
#define C_TEXT      lv_color_hex(0xf5f7fa)
#define C_DIM       lv_color_hex(0xb4bcc8)
#define C_DARK_TEXT lv_color_hex(0x1b1206)
#define C_TEAL_TEXT lv_color_hex(0x05211d)
#define C_WARM_A    lv_color_hex(0xffd27a)
#define C_WARM_B    lv_color_hex(0xff8a3d)
#define C_TEAL_A    lv_color_hex(0x8ef5dc)
#define C_TEAL_B    lv_color_hex(0x22b8a5)
#define C_GREEN     lv_color_hex(0x34d399)
#define C_RED       lv_color_hex(0xb91c1c)

/* Tokens in px at 720x1280. Always use as S(T_...). */
#define T_MARGIN            32
#define T_GAP               24
#define T_RADIUS_CARD       32
#define T_CARD_W            316
#define T_CARD_H            228   /* rows 1-4 end at 1280 - T_DOTS_H: the fold falls between rows, not on text */
#define T_HEADER_H          176
#define T_DOTS_H            96
#define T_SHADOW_CARD_W     32
#define T_SHADOW_CARD_OFS_Y 14
#define T_SHADOW_LIVE_W     24
#define T_SHADOW_LIVE_OFS_Y 6
#define T_GLASS_TINT_OPA    22
#define T_GLASS_BORDER_OPA  46
#define T_BLUR_WALL         56
#define T_HDR_TITLE_X       36    /* square page headers (Climate, Dimmer, Settings, Lab): one title line, */
#define T_HDR_TITLE_Y       44    /* a subtitle under it and a T_HDR_BTN control whose top is T_HDR_BTN_Y */
#define T_HDR_SUB_Y         88
#define T_HDR_BTN           64
#define T_HDR_BTN_Y         36
#define T_DOTS_KEEP_W       160   /* page dots keep-out: no text or touch target in this bottom-centre box */
#define T_DOTS_KEEP_H       66

typedef enum {
    ICON_BULB,
    ICON_PLUG,
    ICON_FAN,
    ICON_BLINDS,
    ICON_THERMO,
    ICON_WIFI,
    ICON_HOME,
    ICON_DROP,
    ICON_BOLT,
    ICON_SHIELD,
    ICON_SETTINGS,
    ICON_CHEVRON_LEFT,
    ICON_POWER,
    ICON_CHIP,
    ICON_CHEVRON_DOWN,
    ICON_ROOM,
    ICON_CHEVRON_RIGHT,
    ICON_COUNT,
} icon_t;

void theme_init(int32_t w, int32_t h);
/* One chunk of the GPOS kerning pair tables (ui_bake_step); true when none is left. Text measured before is not kerned. */
bool theme_bake_step(void);
const char * theme_icon_svg(icon_t icon);
lv_obj_t * theme_plain(lv_obj_t * parent);
lv_obj_t * theme_label(lv_obj_t * parent, const lv_font_t * font, lv_color_t color, const char * text);
lv_obj_t * theme_icon(lv_obj_t * parent, icon_t icon, int32_t size, lv_color_t color);
void theme_icon_set(lv_obj_t * img, icon_t icon, int32_t size, lv_color_t color);
/* Circular glass button (cache_glass_apply) with a centred icon. Clickable. Returns the button. */
lv_obj_t * theme_glass_button(lv_obj_t * parent, icon_t icon, int32_t diameter, int32_t icon_size);
