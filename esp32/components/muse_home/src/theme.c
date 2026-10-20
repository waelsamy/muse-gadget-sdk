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

#include "theme.h"
#include "cache.h"
#include "pace_api.h"

theme_t th;

extern const uint8_t inter_medium[];
extern const size_t inter_medium_size;
extern const uint8_t inter_semibold[];
extern const size_t inter_semibold_size;

/* Stroke icons authored on a 24x24 grid; rasterised once by cache_icon(). */
#define SVG_OPEN  "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"#ffffff\" " \
                  "stroke-width=\"1.8\" stroke-linecap=\"round\" stroke-linejoin=\"round\">"
#define SVG_CLOSE "</svg>"

static const char * const icon_svg[ICON_COUNT] = {
    [ICON_BULB] = SVG_OPEN
    "<path d=\"M9 18 L15 18 M10 21 L14 21\"/>"
    "<path d=\"M12 3 C8.7 3 6 5.7 6 9 C6 11.2 7.2 12.6 8.1 13.5 C8.8 14.2 9 15 9 16 L15 16 C15 15 15.2 14.2 15.9 13.5 "
    "C16.8 12.6 18 11.2 18 9 C18 5.7 15.3 3 12 3 Z\"/>" SVG_CLOSE,
    [ICON_PLUG] = SVG_OPEN
    "<path d=\"M9 2 L9 7 M15 2 L15 7 M6.5 7 L17.5 7 L17.5 11 C17.5 14 15 16.5 12 16.5 C9 16.5 6.5 14 6.5 11 Z M12 16.5 L12 22\"/>"
    SVG_CLOSE,
    [ICON_FAN] = SVG_OPEN
    "<circle cx=\"12\" cy=\"12\" r=\"1.8\"/>"
    "<path d=\"M12 10.2 C10.8 6.4 11.8 3 14.6 3 C17.2 3 17.6 6.6 13.4 10.6\"/>"
    "<path d=\"M12 10.2 C10.8 6.4 11.8 3 14.6 3 C17.2 3 17.6 6.6 13.4 10.6\" transform=\"rotate(120 12 12)\"/>"
    "<path d=\"M12 10.2 C10.8 6.4 11.8 3 14.6 3 C17.2 3 17.6 6.6 13.4 10.6\" transform=\"rotate(240 12 12)\"/>"
    SVG_CLOSE,
    [ICON_BLINDS] = SVG_OPEN
    "<path d=\"M3 3.5 L21 3.5 M5 3.5 L5 16 M19 3.5 L19 16 M5 7.5 L19 7.5 M5 11.5 L19 11.5 M5 15.5 L19 15.5 M12 16 L12 19\"/>"
    "<circle cx=\"12\" cy=\"20.5\" r=\"1.5\"/>" SVG_CLOSE,
    [ICON_THERMO] = SVG_OPEN
    "<path d=\"M14 14.8 L14 4.5 C14 3.4 13.1 2.5 12 2.5 C10.9 2.5 10 3.4 10 4.5 L10 14.8 "
    "C8.8 15.5 8 16.8 8 18.2 C8 20.4 9.8 22.2 12 22.2 C14.2 22.2 16 20.4 16 18.2 C16 16.8 15.2 15.5 14 14.8 Z\"/>"
    SVG_CLOSE,
    [ICON_WIFI] = SVG_OPEN
    "<path d=\"M2 8.8 C7.6 3.7 16.4 3.7 22 8.8 M5 12.6 C9 9 15 9 19 12.6 M8.5 16.4 C10.5 14.6 13.5 14.6 15.5 16.4\"/>"
    "<circle cx=\"12\" cy=\"20\" r=\"1\" fill=\"#ffffff\"/>" SVG_CLOSE,
    [ICON_HOME] = SVG_OPEN
    "<path d=\"M3 10.5 L12 3 L21 10.5 L21 20 C21 20.6 20.6 21 20 21 L15 21 L15 15 L9 15 L9 21 L4 21 C3.4 21 3 20.6 3 20 Z\"/>"
    SVG_CLOSE,
    [ICON_DROP] = SVG_OPEN
    "<path d=\"M12 3 C12 3 18 9.5 18 14 C18 17.3 15.3 20 12 20 C8.7 20 6 17.3 6 14 C6 9.5 12 3 12 3 Z\"/>" SVG_CLOSE,
    [ICON_BOLT] = SVG_OPEN "<path fill=\"#ffffff\" d=\"M13 2 L4 14 L11 14 L10 22 L19 10 L12 10 Z\"/>" SVG_CLOSE,
    [ICON_SHIELD] = SVG_OPEN
    "<path d=\"M12 3 L20 6 L20 12 C20 16.8 16.6 20 12 21 C7.4 20 4 16.8 4 12 L4 6 Z M8.8 12 L11 14.2 L15.4 9.8\"/>"
    SVG_CLOSE,
    [ICON_SETTINGS] = SVG_OPEN
    "<path d=\"M4 7 L7 7 M11 7 L20 7 M4 17 L13 17 M17 17 L20 17\"/>"
    "<circle cx=\"9\" cy=\"7\" r=\"2\"/><circle cx=\"15\" cy=\"17\" r=\"2\"/>" SVG_CLOSE,
    [ICON_CHEVRON_LEFT] = SVG_OPEN "<path d=\"M15 5 L8 12 L15 19\"/>" SVG_CLOSE,
    [ICON_POWER] = SVG_OPEN
    "<path d=\"M12 3 L12 12\"/>"
    "<path d=\"M7 6.2 C4.6 7.9 3.5 10.2 3.5 12.6 C3.5 17.3 7.3 21 12 21 C16.7 21 20.5 17.3 20.5 12.6 "
    "C20.5 10.2 19.4 7.9 17 6.2\"/>" SVG_CLOSE,
    [ICON_CHIP] = SVG_OPEN
    "<path d=\"M7 7 L17 7 L17 17 L7 17 Z M10 3 L10 7 M14 3 L14 7 M10 17 L10 21 M14 17 L14 21 M3 10 L7 10 M3 14 L7 14 "
    "M17 10 L21 10 M17 14 L21 14\"/>" SVG_CLOSE,
    [ICON_CHEVRON_DOWN] = SVG_OPEN "<path d=\"M5 9 L12 16 L19 9\"/>" SVG_CLOSE,
    [ICON_ROOM] = SVG_OPEN "<path d=\"M4 4 L20 4 L20 20 L4 20 Z M4 12 L10 12 M14 12 L20 12 M12 4 L12 8\"/>" SVG_CLOSE,
    [ICON_CHEVRON_RIGHT] = SVG_OPEN "<path d=\"M9 5 L16 12 L9 19\"/>" SVG_CLOSE,
};

/* Tiny TTF leaves cap_height / x_height at 0, which the 9.6 text_leading_trim style needs. */
static void font_metrics(lv_font_t * f)
{
    lv_font_glyph_dsc_t g;
    if(lv_font_get_glyph_dsc(f, &g, 'H', 0)) f->cap_height = g.box_h + g.ofs_y;
    if(lv_font_get_glyph_dsc(f, &g, 'x', 0)) f->x_height = g.box_h + g.ofs_y;
}

/* Pair kerning. Tiny TTF's stb_truetype reads only GPOS lookups of type 2, and Inter keeps its Latin pairs in an
 * extension lookup (type 9), so LV_FONT_KERNING_NORMAL changed nothing for Latin text (A-V, T-o, ...). The pair
 * lookups of the 'kern' feature (extensions resolved, value format XAdvance only) are read once per face into a
 * printable-ASCII table, KERN_ROWS first glyphs per theme_bake_step(); kerned fonts are Tiny TTF fonts without
 * kerning, wrapped by kern_glyph_dsc_cb. */
#define KERN_FIRST 0x20
#define KERN_N     95
#define KERN_LOOKUPS 16
#define KERN_ROWS  16
#define TAG(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

typedef struct {
    const uint8_t * ttf;
    uint32_t hmtx;
    uint16_t n_hmetrics;
    int32_t em;                     /* ascent - descent: Tiny TTF scales by px / em */
    uint16_t gid[KERN_N];
    int16_t pair[KERN_N][KERN_N];   /* font units */
    uint32_t ll;                    /* GPOS lookup list */
    uint16_t lookups[KERN_LOOKUPS];
    uint32_t n_lookups;
    int row;                        /* next first glyph to read; KERN_N = done */
    uint64_t ns;
} kern_face_t;

typedef struct {
    lv_font_t font;                 /* copy of the base font, get_glyph_dsc replaced */
    const lv_font_t * base;
    const kern_face_t * face;
    float scale;
} kern_font_t;

static kern_face_t kern_faces[2];
static kern_font_t kern_fonts[6];
static uint32_t kern_font_count;

static uint16_t be16(const uint8_t * f, uint32_t o)
{
    return (uint16_t)(f[o] << 8 | f[o + 1]);
}

static uint32_t be32(const uint8_t * f, uint32_t o)
{
    return (uint32_t)be16(f, o) << 16 | be16(f, o + 2);
}

static uint32_t ttf_table(const uint8_t * f, uint32_t tag)
{
    for(uint32_t i = 0, n = be16(f, 4); i < n; i++) {
        if(be32(f, 12 + 16 * i) == tag) return be32(f, 12 + 16 * i + 8);
    }
    return 0;
}

static int32_t gpos_coverage(const uint8_t * f, uint32_t t, uint16_t g)
{
    int32_t lo = 0, hi = (int32_t)be16(f, t + 2) - 1;
    bool ranges = be16(f, t) == 2;
    while(lo <= hi) {
        int32_t m = (lo + hi) / 2;
        uint32_t r = t + 4 + (uint32_t)m * (ranges ? 6 : 2);
        uint16_t first = be16(f, r), last = ranges ? be16(f, r + 2) : first;
        if(g < first) hi = m - 1;
        else if(g > last) lo = m + 1;
        else return ranges ? be16(f, r + 4) + g - first : m;
    }
    return -1;
}

static uint16_t gpos_class(const uint8_t * f, uint32_t t, uint16_t g)
{
    if(be16(f, t) == 1) {
        uint16_t first = be16(f, t + 2);
        return g >= first && g - first < be16(f, t + 4) ? be16(f, t + 6 + 2 * (g - first)) : 0;
    }
    int32_t lo = 0, hi = (int32_t)be16(f, t + 2) - 1;
    while(lo <= hi) {
        int32_t m = (lo + hi) / 2;
        uint32_t r = t + 4 + (uint32_t)m * 6;
        if(g < be16(f, r)) hi = m - 1;
        else if(g > be16(f, r + 2)) lo = m + 1;
        else return be16(f, r + 4);
    }
    return 0;
}

/* One PairPos subtable for first glyph a; pairs found are added and marked done (first subtable wins). */
static void kern_subtable(kern_face_t * k, uint32_t t, int a, bool * done)
{
    const uint8_t * f = k->ttf;
    if(be16(f, t + 4) != 4 || be16(f, t + 6) != 0) return;   /* XAdvance of the first glyph only */
    int32_t ci = gpos_coverage(f, t + be16(f, t + 2), k->gid[a]);
    if(ci < 0) return;
    if(be16(f, t) == 1) {
        uint32_t set = t + be16(f, t + 10 + 2 * (uint32_t)ci);
        for(int b = 0; b < KERN_N; b++) {
            if(done[b]) continue;
            int32_t lo = 0, hi = (int32_t)be16(f, set) - 1;
            while(lo <= hi) {
                int32_t m = (lo + hi) / 2;
                uint16_t g2 = be16(f, set + 2 + 4 * (uint32_t)m);
                if(k->gid[b] < g2) hi = m - 1;
                else if(k->gid[b] > g2) lo = m + 1;
                else {
                    k->pair[a][b] = (int16_t)(k->pair[a][b] + (int16_t)be16(f, set + 4 + 4 * (uint32_t)m));
                    done[b] = true;
                    break;
                }
            }
        }
        return;
    }
    uint16_t c1 = gpos_class(f, t + be16(f, t + 8), k->gid[a]);
    uint16_t n2 = be16(f, t + 14);
    for(int b = 0; b < KERN_N; b++) {
        if(done[b]) continue;
        uint16_t c2 = gpos_class(f, t + be16(f, t + 10), k->gid[b]);
        if(c2 < n2) k->pair[a][b] = (int16_t)(k->pair[a][b] + (int16_t)be16(f, t + 16 + 2 * ((uint32_t)c1 * n2 + c2)));
        done[b] = true;
    }
}

static uint32_t kern_feature_lookups(const uint8_t * f, uint32_t gpos, uint16_t * out)
{
    uint32_t fl = gpos + be16(f, gpos + 6), n = 0;
    for(uint32_t i = 0; i < be16(f, fl); i++) {
        if(be32(f, fl + 2 + 6 * i) != TAG('k', 'e', 'r', 'n')) continue;
        uint32_t ft = fl + be16(f, fl + 6 + 6 * i);
        for(uint32_t j = 0; j < be16(f, ft + 2); j++) {
            uint16_t li = be16(f, ft + 4 + 2 * j);
            bool seen = false;
            for(uint32_t s = 0; s < n; s++) seen |= out[s] == li;
            if(!seen && n < KERN_LOOKUPS) out[n++] = li;
        }
    }
    return n;
}

/* Header, glyph ids and the 'kern' lookups; the pairs are read by kern_face_rows(). */
static void kern_face_begin(kern_face_t * k, const uint8_t * ttf, const lv_font_t * base)
{
    uint64_t t0 = pace_now_ns();
    k->ttf = ttf;
    uint32_t hhea = ttf_table(ttf, TAG('h', 'h', 'e', 'a'));
    uint32_t gpos = ttf_table(ttf, TAG('G', 'P', 'O', 'S'));
    k->hmtx = ttf_table(ttf, TAG('h', 'm', 't', 'x'));
    k->em = (int16_t)be16(ttf, hhea + 4) - (int16_t)be16(ttf, hhea + 6);
    k->n_hmetrics = be16(ttf, hhea + 34);
    for(int c = 0; c < KERN_N; c++) {
        lv_font_glyph_dsc_t g;
        k->gid[c] = base->get_glyph_dsc(base, &g, KERN_FIRST + (uint32_t)c, 0) ? (uint16_t)g.gid.index : 0;
    }
    if(gpos) {
        k->n_lookups = kern_feature_lookups(ttf, gpos, k->lookups);
        k->ll = gpos + be16(ttf, gpos + 8);
    }
    k->ns = pace_now_ns() - t0;
}

/* Pairs of first glyphs [a0, a1) from every 'kern' lookup, in lookup order. */
static void kern_face_rows(kern_face_t * k, int a0, int a1)
{
    const uint8_t * ttf = k->ttf;
    for(int a = a0; a < a1; a++) {
        for(uint32_t i = 0; i < k->n_lookups; i++) {
            uint32_t lt = k->ll + be16(ttf, k->ll + 2 + 2 * k->lookups[i]);
            uint16_t type = be16(ttf, lt);
            bool done[KERN_N] = { false };
            for(uint32_t s = 0; s < be16(ttf, lt + 4) && k->gid[a]; s++) {
                uint32_t t = lt + be16(ttf, lt + 6 + 2 * s);
                if(type == 9 && be16(ttf, t + 2) == 2) kern_subtable(k, t + be32(ttf, t + 4), a, done);
                else if(type == 2) kern_subtable(k, t, a, done);
            }
        }
    }
}

bool theme_bake_step(void)
{
    for(int f = 0; f < 2; f++) {
        kern_face_t * k = &kern_faces[f];
        if(!k->ttf || k->row >= KERN_N) continue;
        uint64_t t0 = pace_now_ns();
        int a1 = LV_MIN(k->row + KERN_ROWS, KERN_N);
        kern_face_rows(k, k->row, a1);
        k->row = a1;
        k->ns += pace_now_ns() - t0;
        if(k->row == KERN_N) cache_bake_record("kerning pairs", k->ns, sizeof(*k));
        return false;
    }
    return true;
}

static bool kern_glyph_dsc_cb(const lv_font_t * font, lv_font_glyph_dsc_t * dsc, uint32_t letter, uint32_t next)
{
    const kern_font_t * kf = (const kern_font_t *)font;
    if(!kf->base->get_glyph_dsc(kf->base, dsc, letter, 0)) return false;
    uint32_t a = letter - KERN_FIRST, b = next - KERN_FIRST;
    if(a >= KERN_N || b >= KERN_N || !kf->face->pair[a][b]) return true;
    const kern_face_t * k = kf->face;
    uint32_t g = LV_MIN(dsc->gid.index, (uint32_t)k->n_hmetrics - 1);
    int32_t adv = be16(k->ttf, k->hmtx + 4 * g);
    dsc->adv_w = (uint16_t)(kf->scale * (float)(adv + k->pair[a][b]) + 0.5f);
    return true;
}

static const lv_font_t * ttf_ex(bool semibold, int32_t px, lv_font_kerning_t kerning)
{
    const uint8_t * data = semibold ? inter_semibold : inter_medium;
    lv_font_t * f = lv_tiny_ttf_create_data_ex(data, semibold ? inter_semibold_size : inter_medium_size, S(px),
                                               LV_FONT_KERNING_NONE, 256);
    font_metrics(f);
    if(kerning == LV_FONT_KERNING_NONE || kern_font_count >= sizeof(kern_fonts) / sizeof(kern_fonts[0])) return f;
    kern_face_t * face = &kern_faces[semibold];
    if(!face->ttf) kern_face_begin(face, data, f);
    kern_font_t * kf = &kern_fonts[kern_font_count++];
    kf->font = *f;
    kf->font.get_glyph_dsc = kern_glyph_dsc_cb;
    kf->font.kerning = LV_FONT_KERNING_NORMAL;
    kf->base = f;
    kf->face = face;
    kf->scale = (float)S(px) / (float)face->em;
    return &kf->font;
}

static const lv_font_t * ttf(bool semibold, int32_t px)
{
    return ttf_ex(semibold, px, LV_FONT_KERNING_NORMAL);
}

static void grad_v(lv_grad_dsc_t * g, const uint32_t * hex, uint32_t cnt)
{
    lv_color_t colors[3];
    lv_opa_t opas[3];
    for(uint32_t i = 0; i < cnt; i++) {
        colors[i] = lv_color_hex(hex[i]);
        opas[i] = LV_OPA_COVER;
    }
    lv_grad_init_stops(g, colors, opas, NULL, (int)cnt);
    lv_grad_vertical_init(g);
}

static void init_grads(void)
{
    static const uint32_t warm[] = { 0xffe3a3, 0xffd27a, 0xff8a3d };
    static const uint32_t teal[] = { 0x8ef5dc, 0x22b8a5 };
    static const uint32_t fill[] = { 0xfff8ea, 0xffd27a, 0xff8a3d };
    grad_v(&th.grad_warm_v, warm, 3);
    grad_v(&th.grad_teal_v, teal, 2);
    grad_v(&th.grad_fill_v, fill, 3);

    lv_color_t white[3] = { lv_color_white(), lv_color_white(), lv_color_white() };
    lv_opa_t opas[3] = { 46, 24, 22 };
    uint8_t fracs[3] = { 0, 77, 255 };
    lv_grad_init_stops(&th.grad_card_off_v, white, opas, fracs, 3);
    lv_grad_vertical_init(&th.grad_card_off_v);
}

/* One shadow geometry for every card, on or off (R4): only colour and opacity differ. */
static void card_shadow(lv_style_t * st, lv_color_t color, lv_opa_t opa)
{
    lv_style_set_shadow_width(st, S(T_SHADOW_CARD_W));
    lv_style_set_shadow_offset_y(st, S(T_SHADOW_CARD_OFS_Y));
    lv_style_set_shadow_spread(st, 0);
    lv_style_set_shadow_color(st, color);
    lv_style_set_shadow_opa(st, opa);
}

static void init_card_on(lv_style_t * st, lv_grad_dsc_t * grad, lv_color_t text, lv_color_t shadow, lv_opa_t opa)
{
    lv_style_init(st);
    lv_style_set_bg_opa(st, LV_OPA_COVER);
    lv_style_set_bg_grad(st, grad);
    lv_style_set_border_opa(st, LV_OPA_TRANSP);
    lv_style_set_text_color(st, text);
    card_shadow(st, shadow, opa);
}

static void init_styles(void)
{
    lv_style_t * st = &th.st_card;
    lv_style_init(st);
    lv_style_set_radius(st, S(T_RADIUS_CARD));
    lv_style_set_bg_color(st, lv_color_white());
    lv_style_set_bg_opa(st, LV_OPA_COVER);
    lv_style_set_bg_grad(st, &th.grad_card_off_v);
    lv_style_set_border_color(st, lv_color_white());
    lv_style_set_border_opa(st, 40);
    lv_style_set_border_width(st, 1);
    lv_style_set_pad_all(st, S(24));
    lv_style_set_text_color(st, C_TEXT);
    card_shadow(st, lv_color_black(), 40);

    init_card_on(&th.st_card_on_warm, &th.grad_warm_v, C_DARK_TEXT, C_WARM_B, 66);
    init_card_on(&th.st_card_on_teal, &th.grad_teal_v, C_TEAL_TEXT, C_TEAL_B, 62);

    st = &th.st_chip;
    lv_style_init(st);
    lv_style_set_radius(st, LV_RADIUS_CIRCLE);
    lv_style_set_pad_hor(st, S(28));
    lv_style_set_pad_ver(st, S(14));
    lv_style_set_text_font(st, th.body);
    lv_style_set_text_color(st, C_TEXT);

    st = &th.st_chip_on;
    lv_style_init(st);
    lv_style_set_bg_color(st, lv_color_white());
    lv_style_set_bg_opa(st, LV_OPA_COVER);
    lv_style_set_text_color(st, C_DARK_TEXT);

    st = &th.st_knob;
    lv_style_init(st);
    lv_style_set_bg_color(st, lv_color_white());
    lv_style_set_bg_opa(st, LV_OPA_COVER);
    lv_style_set_radius(st, LV_RADIUS_CIRCLE);
    lv_style_set_shadow_width(st, S(T_SHADOW_LIVE_W));
    lv_style_set_shadow_offset_y(st, S(T_SHADOW_LIVE_OFS_Y));
    lv_style_set_shadow_color(st, lv_color_black());
    lv_style_set_shadow_opa(st, 120);

    st = &th.st_row;
    lv_style_init(st);
    lv_style_set_pad_ver(st, S(22));
    lv_style_set_pad_hor(st, S(24));
    lv_style_set_border_side(st, LV_BORDER_SIDE_BOTTOM);
    lv_style_set_border_color(st, lv_color_white());
    lv_style_set_border_opa(st, 22);
    lv_style_set_border_width(st, 1);
    lv_style_set_layout(st, LV_LAYOUT_FLEX);
    lv_style_set_flex_flow(st, LV_FLEX_FLOW_ROW);
    lv_style_set_flex_main_place(st, LV_FLEX_ALIGN_START);
    lv_style_set_flex_cross_place(st, LV_FLEX_ALIGN_CENTER);
    lv_style_set_flex_track_place(st, LV_FLEX_ALIGN_CENTER);
    lv_style_set_pad_column(st, S(20));
}

void theme_init(int32_t w, int32_t h)
{
    th.w = w;
    th.h = h;
    th.s = (float)LV_MIN(w, h) / 720.0f;
    th.square = h * 10 < w * 12;
    th.small = ttf(false, 22);
    th.body = ttf(false, 26);
    th.title = ttf(true, 34);
    th.large = ttf(true, 56);
    th.huge = ttf(true, 168);
    th.title_nokern = ttf_ex(true, 34, LV_FONT_KERNING_NONE);
    init_grads();
    init_styles();
}

const char * theme_icon_svg(icon_t icon)
{
    return icon_svg[icon];
}

lv_obj_t * theme_plain(lv_obj_t * parent)
{
    lv_obj_t * obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_scrollable(obj, false);
    return obj;
}

lv_obj_t * theme_label(lv_obj_t * parent, const lv_font_t * font, lv_color_t color, const char * text)
{
    lv_obj_t * label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_label_set_text(label, text);
    return label;
}

void theme_icon_set(lv_obj_t * img, icon_t icon, int32_t size, lv_color_t color)
{
    lv_image_set_src(img, cache_icon(icon, size, color));
}

lv_obj_t * theme_icon(lv_obj_t * parent, icon_t icon, int32_t size, lv_color_t color)
{
    lv_obj_t * img = lv_image_create(parent);
    theme_icon_set(img, icon, size, color);
    lv_obj_set_size(img, size, size);
    lv_obj_set_clickable(img, false);
    return img;
}

lv_obj_t * theme_glass_button(lv_obj_t * parent, icon_t icon, int32_t diameter, int32_t icon_size)
{
    lv_obj_t * btn = theme_plain(parent);
    lv_obj_set_size(btn, diameter, diameter);
    cache_glass_apply(btn, LV_RADIUS_CIRCLE);
    lv_obj_set_clickable(btn, true);
    lv_obj_t * img = theme_icon(btn, icon, icon_size, C_TEXT);
    lv_obj_center(img);
    return btn;
}
