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
 * Bake-once and cache-at-runtime helpers.
 *
 * Stage: an off-screen screen (never loaded). Objects there are never refreshed, so parked
 * content costs nothing until it is rendered into a cache buffer. The wallpaper scene is rendered
 * once at 1/4 scale and upsampled (dithered) into every full-size copy; icons are rendered once
 * at boot; the Home sheet and nav buffers are patched on change.
 */
#include "cache.h"
#include "pace_api.h"
#include "src/misc/lv_area_private.h"
#include "src/core/lv_obj_draw_private.h"
#include "src/core/lv_obj_event_private.h"
#include "src/widgets/canvas/lv_canvas_private.h"
#include "src/widgets/lottie/lv_lottie_private.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "src/core/lv_refr_private.h"
#include "src/display/lv_display_private.h"
#include "src/draw/lv_draw_private.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char * name;
    uint64_t ns;
    size_t bytes;
    uint32_t n;
    uint64_t max_ns;   /* longest single step */
} bake_rec_t;

typedef struct {
    icon_t icon;
    int32_t size;
    uint32_t rgb;
    lv_draw_buf_t * buf;
} icon_entry_t;

#define ICON_MAX   96
#define BAKE_MAX   16
#define STRIP_W    64   /* gradient strip width: a multiple of the 8x8 dither, few tiles per row */
#define WALL_EXTRA 640  /* wallpaper rows below the display (Home sheet), token px */
#define WALL_EXTRA_SQUARE 1240  /* square: same card list, 560 px shorter viewport */
#define RENDER_MAX_STALLS 512   /* dispatches in a row without a finished task (LVGL's snapshot uses the same) */

static lv_obj_t * stage;
static lv_draw_buf_t * wall_small;       /* XRGB8888 scene at 1/4 scale, display width x wall_rows */
static lv_draw_buf_t * wall_blur_small;  /* the scene at 1/8 scale, blurred by T_BLUR_WALL (smooth enough for x8) */
static lv_draw_buf_t * wall;             /* display size, CACHE_CF_OPAQUE */
static lv_draw_buf_t * wall_blur;        /* display size, CACHE_CF_OPAQUE (glass) */
static lv_draw_buf_t * frost;            /* scratch for cache_draw_wall_blur_scene (one card at a time) */
static int32_t wall_rows;
static icon_entry_t icons[ICON_MAX];
static uint32_t icon_cnt;
static uint64_t icon_ns;
static bool icons_frozen;
static uint32_t icon_misses;
static size_t mem_bytes;
static size_t mem_peak;   /* most mem_bytes at once (bake scratch included) */
static bool peak_new;     /* mem_peak rose since the last cache_bake_record() */
static const char * peak_name;   /* the bake recorded first after it last rose */
static bake_rec_t bakes[BAKE_MAX];
static uint32_t bake_cnt;

static const uint8_t bayer8[8][8] = {
    { 0, 32, 8, 40, 2, 34, 10, 42 },  { 48, 16, 56, 24, 50, 18, 58, 26 },
    { 12, 44, 4, 36, 14, 46, 6, 38 }, { 60, 28, 52, 20, 62, 30, 54, 22 },
    { 3, 35, 11, 43, 1, 33, 9, 41 },  { 51, 19, 59, 27, 49, 17, 57, 25 },
    { 15, 47, 7, 39, 13, 45, 5, 37 }, { 63, 31, 55, 23, 61, 29, 53, 21 },
};

static void account(size_t bytes, bool add)
{
    if(add) mem_bytes += bytes;
    else mem_bytes -= LV_MIN(bytes, mem_bytes);
    if(mem_bytes > mem_peak) {
        mem_peak = mem_bytes;
        peak_new = true;
    }
}

lv_draw_buf_t * cache_buf_try(int32_t w, int32_t h, lv_color_format_t cf)
{
    lv_draw_buf_t * buf = lv_draw_buf_create((uint32_t)w, (uint32_t)h, cf, LV_STRIDE_AUTO);
    if(!buf) {
        LV_LOG_ERROR("cache: out of memory for a %dx%d buffer", (int)w, (int)h);
        return NULL;
    }
    account(buf->data_size, true);
    return buf;
}

void * cache_psram_alloc(size_t bytes)
{
    void * p = lv_malloc(bytes);
    if(!p) {
        LV_LOG_ERROR("cache: out of memory for %u bytes", (unsigned)bytes);
        return NULL;
    }
    lv_memzero(p, bytes);
    account(bytes, true);
    return p;
}

void cache_psram_free(void * p, size_t bytes)
{
    if(!p) return;
    account(bytes, false);
    lv_free(p);
}

lv_draw_buf_t * cache_buf_new(int32_t w, int32_t h, lv_color_format_t cf)
{
    lv_draw_buf_t * buf = cache_buf_try(w, h, cf);
    if(!buf) abort();
    return buf;
}

lv_draw_buf_t * cache_buf_keep_rows(lv_draw_buf_t * buf, int32_t h)
{
    if(h >= (int32_t)buf->header.h) return buf;
    lv_draw_buf_t * out = cache_buf_new((int32_t)buf->header.w, h, buf->header.cf);
    for(int32_t y = 0; y < h; y++) {
        lv_memcpy(out->data + (uint32_t)y * out->header.stride, buf->data + (uint32_t)y * buf->header.stride,
                  LV_MIN(out->header.stride, buf->header.stride));
    }
    cache_buf_destroy(buf);
    return out;
}

void cache_buf_destroy(lv_draw_buf_t * buf)
{
    if(!buf) return;
    lv_image_cache_drop(buf);
    account(buf->data_size, false);
    lv_draw_buf_destroy(buf);
}

void cache_bake_record(const char * name, uint64_t ns, size_t bytes)
{
    if(peak_new) peak_name = name;
    peak_new = false;
    for(uint32_t i = 0; i < bake_cnt; i++) {
        if(strcmp(bakes[i].name, name)) continue;
        bakes[i].ns += ns;
        bakes[i].bytes += bytes;
        bakes[i].n++;
        bakes[i].max_ns = LV_MAX(bakes[i].max_ns, ns);
        return;
    }
    if(bake_cnt < BAKE_MAX) bakes[bake_cnt++] = (bake_rec_t){ name, ns, bytes, 1, ns };
}

static void bake_record(const char * name, uint64_t t0, size_t bytes)
{
    cache_bake_record(name, pace_now_ns() - t0, bytes);
}

/* ---- pixel helpers ---- */

static inline void store_px(uint8_t * row, int32_t x, int32_t y, uint32_t r, uint32_t g, uint32_t b)
{
#if SIM_DEPTH == 16
    uint32_t t = bayer8[y & 7][x & 7];
    r = LV_MIN(255u, r + (t >> 3)) >> 3;
    g = LV_MIN(255u, g + (t >> 4)) >> 2;
    b = LV_MIN(255u, b + (t >> 3)) >> 3;
    uint16_t v = (uint16_t)((r << 11) | (g << 5) | b);
    row[x * 2] = (uint8_t)v;
    row[x * 2 + 1] = (uint8_t)(v >> 8);
#else
    LV_UNUSED(y);
    row[x * 3] = (uint8_t)b;
    row[x * 3 + 1] = (uint8_t)g;
    row[x * 3 + 2] = (uint8_t)r;
#endif
}

/* One 4x4 box sum per output pixel; READ(p) adds pixel p to sb, sg, sr. */
#define DOWNSAMPLE4(PX, READ)                                                                       \
    for(int32_t y = 0; y < dh; y++) {                                                               \
        uint8_t * d = dst->data + (uint32_t)(y + oy) * dst->header.stride + (uint32_t)ox * 4;       \
        int32_t j1 = LV_MIN(y * 4 + 4, sh);                                                         \
        for(int32_t x = 0; x < dw; x++) {                                                           \
            uint32_t sr = 0, sg = 0, sb = 0;                                                        \
            int32_t i1 = LV_MIN(x * 4 + 4, sw);                                                     \
            for(int32_t j = y * 4; j < j1; j++) {                                                   \
                const uint8_t * p = src->data + (uint32_t)j * src->header.stride + (uint32_t)x * 4 * (PX); \
                for(int32_t i = x * 4; i < i1; i++, p += (PX)) READ(p);                             \
            }                                                                                       \
            uint32_t n = (uint32_t)((j1 - y * 4) * (i1 - x * 4));                                   \
            d[x * 4] = (uint8_t)(sb / n);                                                           \
            d[x * 4 + 1] = (uint8_t)(sg / n);                                                       \
            d[x * 4 + 2] = (uint8_t)(sr / n);                                                       \
            d[x * 4 + 3] = 0xff;                                                                    \
        }                                                                                           \
    }

#define READ_BGR(p) do { sb += (p)[0]; sg += (p)[1]; sr += (p)[2]; } while(0)
#define READ_PREMUL(p) do { sb += (p)[0] * (p)[3] / 255; sg += (p)[1] * (p)[3] / 255; sr += (p)[2] * (p)[3] / 255; } while(0)
#define READ_565(p) do {                                     \
        uint32_t v = (uint32_t)((p)[0] | ((p)[1] << 8));     \
        sb += ((v & 0x1f) * 527 + 23) >> 6;                  \
        sg += (((v >> 5) & 0x3f) * 259 + 33) >> 6;           \
        sr += ((v >> 11) * 527 + 23) >> 6;                   \
    } while(0)

/* Box-downsample by 4 into a 32-bit buffer. Source: 32-bit (alpha premultiplies when `premul`),
 * RGB888 or RGB565 (e.g. the framebuffer). */
static void downsample4(const lv_draw_buf_t * src, lv_draw_buf_t * dst, int32_t ox, int32_t oy, bool premul)
{
    int32_t sw = src->header.w;
    int32_t sh = src->header.h;
    int32_t dw = (sw + 3) / 4;
    int32_t dh = (sh + 3) / 4;
    switch(lv_color_format_get_size(src->header.cf)) {
        case 2:
            DOWNSAMPLE4(2, READ_565);
            break;
        case 3:
            DOWNSAMPLE4(3, READ_BGR);
            break;
        default:
            if(premul) {
                DOWNSAMPLE4(4, READ_PREMUL);
            }
            else {
                DOWNSAMPLE4(4, READ_BGR);
            }
            break;
    }
}

/* Stores one output row of upsample4: n pixels (b, g, r bytes each) for dst columns x1.. of dst row y. */
typedef void (*up_row_cb_t)(lv_draw_buf_t * dst, int32_t x1, int32_t y, const uint8_t * bgr, int32_t n);

/* Bilinear x(1 << shift) upsample of a 32-bit buffer (pixel centres aligned) into dst columns x1..x2,
 * rows y1..y2; dst row y is virtual row vy0 + y of the full-size grid. Separable: each small row is widened
 * once, then output rows blend two widened rows. The 16-bit fraction is ordered-dithered: rounding alone
 * puts the 1-level steps of dark gradients on the sample lattice (a faint grid). */
static void upsample_rows(const lv_draw_buf_t * small, lv_draw_buf_t * dst, int32_t shift, int32_t x1, int32_t x2,
                          int32_t y1, int32_t y2, int32_t vy0, up_row_cb_t store)
{
    int32_t step = 256 >> shift;
    int32_t ofs = (128 >> shift) - 128;
    int32_t sw = small->header.w;
    int32_t sh = small->header.h;
    int32_t w = x2 - x1 + 1;
    if(w <= 0 || y1 > y2) return;
    uint32_t * xa = lv_malloc(sizeof(uint32_t) * 3 * (size_t)w);
    uint32_t * wide = lv_malloc(sizeof(uint32_t) * 6 * (size_t)w);
    uint8_t * out = lv_malloc(3 * (size_t)w);
    for(int32_t i = 0; i < w; i++) {
        int32_t fx = (x1 + i) * step + ofs;
        xa[i * 3] = (uint32_t)LV_CLAMP(0, fx >> 8, sw - 1) * 4;
        xa[i * 3 + 1] = (uint32_t)LV_CLAMP(0, (fx >> 8) + 1, sw - 1) * 4;
        xa[i * 3 + 2] = (uint32_t)(fx & 0xff);
    }
    int32_t rows[2] = { -1, -1 };
    for(int32_t y = y1; y <= y2; y++) {
        int32_t fy = (vy0 + y) * step + ofs;
        uint32_t wy = (uint32_t)(fy & 0xff);
        for(int k = 0; k < 2; k++) {
            int32_t sy = LV_CLAMP(0, (fy >> 8) + k, sh - 1);
            if(rows[k] == sy) continue;
            uint32_t * wr = wide + (size_t)k * 3 * (size_t)w;
            if(k == 0 && rows[1] == sy) {
                lv_memcpy(wr, wide + 3 * (size_t)w, sizeof(uint32_t) * 3 * (size_t)w);
            }
            else {
                const uint8_t * r = small->data + (uint32_t)sy * small->header.stride;
                for(int32_t i = 0; i < w; i++) {
                    const uint8_t * pa = r + xa[i * 3];
                    const uint8_t * pb = r + xa[i * 3 + 1];
                    uint32_t wx = xa[i * 3 + 2];
                    for(int c = 0; c < 3; c++) wr[i * 3 + c] = pa[c] * (256 - wx) + pb[c] * wx;
                }
            }
            rows[k] = sy;
        }
        const uint32_t * top = wide;
        const uint32_t * bot = wide + 3 * (size_t)w;
        const uint8_t * bay = bayer8[(vy0 + y) & 7];
        for(int32_t i = 0; i < w; i++) {
            uint32_t t = bay[(x1 + i) & 7] * 1024u + 512u;
            for(int c = 0; c < 3; c++) {
                int32_t j = i * 3 + c;
                out[j] = (uint8_t)((top[j] * (256 - wy) + bot[j] * wy + t) >> 16);
            }
        }
        store(dst, x1, y, out, w);
    }
    lv_free(out);
    lv_free(wide);
    lv_free(xa);
}

static void upsample4(const lv_draw_buf_t * small, lv_draw_buf_t * dst, up_row_cb_t store)
{
    upsample_rows(small, dst, 2, 0, (int32_t)dst->header.w - 1, 0, (int32_t)dst->header.h - 1, 0, store);
}

static void store_native(lv_draw_buf_t * dst, int32_t x1, int32_t y, const uint8_t * bgr, int32_t n)
{
    uint8_t * row = dst->data + (uint32_t)y * dst->header.stride;
#if SIM_DEPTH == 16
    for(int32_t i = 0; i < n; i++) store_px(row, x1 + i, y, bgr[i * 3 + 2], bgr[i * 3 + 1], bgr[i * 3]);
#else
    lv_memcpy(row + x1 * 3, bgr, (size_t)n * 3);
#endif
}

int32_t cache_scrim_h(void)
{
    return S(th.square ? 80 : T_DOTS_H);
}

/* Ease-out: alpha rises fast at the top of the band, so content under it fades out. */
uint8_t cache_scrim_alpha(int32_t row)
{
    int32_t h = cache_scrim_h();
    int32_t n = (h - 1) * (h - 1);
    int32_t t = LV_CLAMP(0, h - 1 - row, h - 1);
    return (uint8_t)(CACHE_SCRIM_OPA * (n - t * t) / n);
}

/* Display-size copies: the bottom scrim is blended in at 8 bits before the single final (dithered) store. */
static void store_wall(lv_draw_buf_t * dst, int32_t x1, int32_t y, const uint8_t * bgr, int32_t n)
{
    int32_t band = y - (th.h - cache_scrim_h());
    if(band < 0) {
        store_native(dst, x1, y, bgr, n);
        return;
    }
    uint32_t a = cache_scrim_alpha(band);
    lv_color_t bg = C_BG;
    uint8_t * row = dst->data + (uint32_t)y * dst->header.stride;
    for(int32_t i = 0; i < n; i++, bgr += 3) {
        uint32_t r = (bgr[2] * (255 - a) + bg.red * a + 127) / 255;
        uint32_t g = (bgr[1] * (255 - a) + bg.green * a + 127) / 255;
        uint32_t b = (bgr[0] * (255 - a) + bg.blue * a + 127) / 255;
        store_px(row, x1 + i, y, r, g, b);
    }
}

/* A glass crop with its face baked (cache_glass_bake_face): over the blurred scene, the scrim (as store_wall), the dim
 * (C_BG at face_dim) and the tint blended at 8 bits before the single dithered store. The crop sits at face_x0, face_y0
 * on the display. */
static int32_t face_x0;
static int32_t face_y0;
static uint32_t face_dim;
static uint32_t face_tint;
static lv_color_t face_tint_c;
static void store_face(lv_draw_buf_t * dst, int32_t x1, int32_t y, const uint8_t * bgr, int32_t n)
{
    int32_t band = face_y0 + y - (th.h - cache_scrim_h());
    float a = band < 0 ? 0.0f : cache_scrim_alpha(band) / 255.0f, d = face_dim / 255.0f, t = face_tint / 255.0f;
    lv_color_t bg = C_BG, tc = face_tint_c;
    const float k[3] = { bg.red, bg.green, bg.blue }, tk[3] = { tc.red, tc.green, tc.blue };
    /* The three blends are one affine map per row: out = in * m + b (16.16 fixed point). */
    uint32_t m = (uint32_t)((1.0f - a) * (1.0f - d) * (1.0f - t) * 65536.0f + 0.5f), b[3];
    for(int j = 0; j < 3; j++) {
        b[j] = (uint32_t)(((k[j] * a * (1.0f - d) + k[j] * d) * (1.0f - t) + tk[j] * t) * 65536.0f + 32768.0f);
    }
    uint8_t * row = dst->data + (uint32_t)y * dst->header.stride;
    for(int32_t i = 0; i < n; i++, bgr += 3) {
        uint32_t r = (bgr[2] * m + b[0]) >> 16, g = (bgr[1] * m + b[1]) >> 16, bl = (bgr[0] * m + b[2]) >> 16;
        store_px(row, x1 - face_x0 + i, y, r, g, bl);
    }
}

/* 32-bit destination, alpha 0xff: 8-bit composition before the single final store (R1). */
static void store_xrgb(lv_draw_buf_t * dst, int32_t x1, int32_t y, const uint8_t * bgr, int32_t n)
{
    uint8_t * p = dst->data + (uint32_t)y * dst->header.stride + (uint32_t)x1 * 4;
    for(int32_t i = 0; i < n; i++, p += 4, bgr += 3) {
        p[0] = bgr[0];
        p[1] = bgr[1];
        p[2] = bgr[2];
        p[3] = 0xff;
    }
}

/* XRGB scratch whose column 0 is dst column x1 of the first call (cache_draw_wall_blur_scene). */
static int32_t frost_x0;
static void store_frost(lv_draw_buf_t * dst, int32_t x1, int32_t y, const uint8_t * bgr, int32_t n)
{
    store_xrgb(dst, x1 - frost_x0, y, bgr, n);
}

/* Glow: alpha derived from the brightest channel, colour un-premultiplied. */
static void store_glow(lv_draw_buf_t * dst, int32_t x1, int32_t y, const uint8_t * bgr, int32_t n)
{
    uint8_t * p = dst->data + (uint32_t)y * dst->header.stride + (uint32_t)x1 * 4;
    for(int32_t x = 0; x < n; x++, p += 4, bgr += 3) {
        uint32_t a = LV_MAX(bgr[0], LV_MAX(bgr[1], bgr[2]));
        if(a == 0) {
            p[0] = p[1] = p[2] = p[3] = 0;
            continue;
        }
        p[0] = (uint8_t)LV_MIN(255u, bgr[0] * 255u / a);
        p[1] = (uint8_t)LV_MIN(255u, bgr[1] * 255u / a);
        p[2] = (uint8_t)LV_MIN(255u, bgr[2] * 255u / a);
        p[3] = (uint8_t)a;
    }
}

/* The 9.6 canvas destructor passes &draw_buf to lv_image_cache_drop ("invalid magic" at delete,
 * e.g. in lv_deinit). It skips that call when draw_buf is NULL; the image destructor still drops the src. */
static void canvas_delete_cb(lv_event_t * e)
{
    ((lv_canvas_t *)lv_event_get_current_target(e))->draw_buf = NULL;
}

void cache_canvas_guard(lv_obj_t * canvas)
{
    lv_obj_add_event_cb(canvas, canvas_delete_cb, LV_EVENT_DELETE, NULL);
}

void cache_lottie_frame(lv_obj_t * lottie, int32_t frame)
{
    lv_lottie_t * l = (lv_lottie_t *)lottie;
    lv_draw_buf_clear(lv_canvas_get_draw_buf(lottie), NULL);
    lv_image_cache_drop(lv_image_get_src(lottie));
    tvg_animation_set_frame(l->tvg_anim, (float)frame);
    tvg_canvas_update(l->tvg_canvas);
    tvg_canvas_draw(l->tvg_canvas);
    tvg_canvas_sync(l->tvg_canvas);
}

extern const uint8_t lv_example_lottie_approve[];
extern const size_t lv_example_lottie_approve_size;

const char * cache_lottie_check(size_t * len)
{
    static const char * const from[2] = { "0.298039215686,0.686274509804,0.313725490196",
                                          "0.219607843137,0.556862745098,0.235294117647" };
    static const char * const to[2] = { "0.203922,0.827451,0.600000", "0.062745,0.725490,0.505882" };
    static char * out;
    static size_t out_len;
    if(out) {
        *len = out_len;
        return out;
    }
    const uint8_t * src = lv_example_lottie_approve;
    size_t n = lv_example_lottie_approve_size;
    out = lv_malloc(n + 1);
    for(size_t i = 0; i < n;) {
        int k = -1;
        for(int j = 0; j < 2 && k < 0; j++) {
            if(i + strlen(from[j]) <= n && memcmp(src + i, from[j], strlen(from[j])) == 0) k = j;
        }
        if(k < 0) {
            out[out_len++] = (char)src[i++];
            continue;
        }
        memcpy(out + out_len, to[k], strlen(to[k]));
        out_len += strlen(to[k]);
        i += strlen(from[k]);
    }
    out[out_len] = '\0';
    *len = out_len;
    return out;
}

lv_obj_t * cache_canvas_create(lv_obj_t * parent)
{
    lv_obj_t * canvas = lv_canvas_create(parent);
    cache_canvas_guard(canvas);
    return canvas;
}

/* One persistent scratch canvas on the stage, parked on a 1x1 buffer between uses. */
static lv_obj_t * canvas_begin(lv_draw_buf_t * buf, lv_layer_t * layer)
{
    static lv_obj_t * canvas;
    static lv_draw_buf_t * idle_buf;
    if(!canvas) {
        canvas = cache_canvas_create(stage);
        idle_buf = lv_draw_buf_create(1, 1, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    }
    if(!buf) {
        lv_canvas_set_draw_buf(canvas, idle_buf);
        return canvas;
    }
    lv_canvas_set_draw_buf(canvas, buf);
    lv_obj_update_layout(canvas);   /* SVG custom draw clips to the owner's coords */
    lv_canvas_init_layer(canvas, layer);
    return canvas;
}

static void canvas_end(lv_obj_t * canvas, lv_layer_t * layer)
{
    lv_canvas_finish_layer(canvas, layer);
    canvas_begin(NULL, NULL);
}

/* lv_draw_blur (and an optional fill) on a 32-bit buffer through the scratch canvas. */
static void canvas_blur(lv_draw_buf_t * buf, int32_t radius, lv_color_t dim, lv_opa_t dim_opa)
{
    lv_layer_t layer;
    lv_obj_t * canvas = canvas_begin(buf, &layer);

    lv_area_t a = { 0, 0, buf->header.w - 1, buf->header.h - 1 };
    lv_draw_blur_dsc_t bd;
    lv_draw_blur_dsc_init(&bd);
    bd.blur_radius = LV_MAX(radius, 1);
    bd.corner_radius = 0;
    bd.quality = LV_BLUR_QUALITY_PRECISION;
    lv_draw_blur(&layer, &bd, &a);
    lv_draw_blur(&layer, &bd, &a);   /* second IIR pass: closer to gaussian, no streaks */

    if(dim_opa) {
        lv_draw_fill_dsc_t fd;
        lv_draw_fill_dsc_init(&fd);
        fd.color = dim;
        fd.opa = dim_opa;
        lv_draw_fill(&layer, &fd, &a);
    }
    canvas_end(canvas, &layer);
}

/* The source lands at small offset pad / 4, so pad is rounded up to a multiple of 4 (centred output). */
lv_draw_buf_t * cache_glow(const lv_draw_buf_t * src, int32_t pad, int32_t radius)
{
    pad = (pad + 3) & ~3;
    int32_t w = src->header.w + 2 * pad;
    int32_t h = src->header.h + 2 * pad;
    lv_draw_buf_t * small = lv_draw_buf_create((uint32_t)(w + 3) / 4, (uint32_t)(h + 3) / 4,
                                               LV_COLOR_FORMAT_XRGB8888, LV_STRIDE_AUTO);
    lv_draw_buf_clear(small, NULL);
    downsample4(src, small, pad / 4, pad / 4, true);
    canvas_blur(small, radius / 4, lv_color_black(), 0);
    lv_draw_buf_t * out = cache_buf_new(w, h, CACHE_CF_ALPHA);
    upsample4(small, out, store_glow);
    lv_draw_buf_destroy(small);
    return out;
}

/* ---- stage, wallpaper ---- */

lv_obj_t * cache_stage(void)
{
    return stage;
}

void cache_park(lv_obj_t * obj)
{
    lv_obj_set_parent(obj, stage);
}

void cache_unpark(lv_obj_t * obj, lv_obj_t * parent)
{
    lv_obj_set_parent(obj, parent);
}

/* 2x2 box downsample of a 32-bit buffer (edge pixels repeat). */
static void half_xrgb(const lv_draw_buf_t * src, lv_draw_buf_t * dst)
{
    int32_t sw = src->header.w;
    int32_t sh = src->header.h;
    for(int32_t y = 0; y < (int32_t)dst->header.h; y++) {
        const uint8_t * r0 = src->data + (uint32_t)LV_MIN(y * 2, sh - 1) * src->header.stride;
        const uint8_t * r1 = src->data + (uint32_t)LV_MIN(y * 2 + 1, sh - 1) * src->header.stride;
        uint8_t * d = dst->data + (uint32_t)y * dst->header.stride;
        for(int32_t x = 0; x < (int32_t)dst->header.w; x++) {
            int32_t x0 = LV_MIN(x * 2, sw - 1) * 4;
            int32_t x1 = LV_MIN(x * 2 + 1, sw - 1) * 4;
            for(int c = 0; c < 3; c++) d[x * 4 + c] = (uint8_t)((r0[x0 + c] + r0[x1 + c] + r1[x0 + c] + r1[x1 + c] + 2) / 4);
            d[x * 4 + 3] = 0xff;
        }
    }
}

/* Soft radial light fading to transparent (same blobs as lvgl-sim). Radial lives only here (R5). */
static void blob(lv_obj_t * parent, lv_grad_dsc_t * grad, int32_t x, int32_t y, int32_t size, lv_color_t color,
                 lv_opa_t opa)
{
    lv_color_t colors[2] = { color, color };
    lv_opa_t opas[2] = { opa, LV_OPA_TRANSP };
    lv_grad_init_stops(grad, colors, opas, NULL, 2);
    lv_grad_radial_init(grad, LV_GRAD_CENTER, LV_GRAD_CENTER, LV_GRAD_RIGHT, LV_GRAD_CENTER, LV_GRAD_EXTEND_PAD);

    lv_obj_t * b = theme_plain(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, size, size);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad(b, grad, 0);
}

/* The blob scene at 1/4 scale, laid out for the display and continued below it (wall_rows rows), so the
 * Home sheet never mirrors. Each blob is repeated at +-display width: the scene wraps horizontally and
 * neighbouring page snapshots join without a seam during a swipe. The 4th blob, below the display, keeps
 * the scrolled-in rows teal / indigo instead of falling to C_BG (a scrolled Home next to a fixed page). */
static lv_draw_buf_t * bake_scene_small(void)
{
    static lv_grad_dsc_t grads[4];
    static const struct { int32_t size_pm; int32_t dx_pm; int32_t dy_pm; uint32_t hex; lv_opa_t opa; } spec[4] = {
        { 1100, -450, -400, 0x5b4bff, 150 }, { 1000, 450, 350, 0x00c2a8, 120 }, { 800, 400, -450, 0xff7a45, 90 },
        { 1000, -250, 810, 0x00c2a8, 110 },
    };
    int32_t sw = (th.w + 3) / 4;
    int32_t sh = (wall_rows + 3) / 4;
    lv_obj_t * bg = theme_plain(stage);
    lv_obj_set_size(bg, sw, sh);
    lv_obj_set_style_bg_color(bg, C_BG, 0);
    lv_obj_set_style_bg_opa(bg, LV_OPA_COVER, 0);

    int32_t d = LV_MAX(th.w, th.h);
    for(int i = 0; i < 4; i++) {
        int32_t size = d * spec[i].size_pm / 1000;
        int32_t cx = th.w / 2 + th.w * spec[i].dx_pm / 1000;
        int32_t cy = th.h / 2 + th.h * spec[i].dy_pm / 1000;
        for(int k = -1; k <= 1; k++) {
            int32_t x = cx + k * th.w;
            if(x + size / 2 < 0 || x - size / 2 >= th.w) continue;
            blob(bg, &grads[i], (x - size / 2) / 4, (cy - size / 2) / 4, size / 4, lv_color_hex(spec[i].hex), spec[i].opa);
        }
    }
    lv_obj_update_layout(bg);
    lv_draw_buf_t * snap = lv_snapshot_take(bg, LV_COLOR_FORMAT_XRGB8888);
    lv_obj_delete(bg);
    if(!snap) {
        LV_LOG_ERROR("cache: wallpaper snapshot failed");
        abort();
    }
    account(snap->data_size, true);
    return snap;
}

const lv_draw_buf_t * cache_grad_strip(const lv_grad_dsc_t * grad, int32_t h)
{
    uint64_t t0 = pace_now_ns();
    lv_draw_buf_t * buf = cache_buf_new(STRIP_W, h, CACHE_CF_OPAQUE);
    int32_t last = grad->stops_count - 1;
    for(int32_t y = 0; y < h; y++) {
        int32_t f = y * 255 * 256 / LV_MAX(h - 1, 1);   /* 8.8 fixed position on the 0..255 stop scale */
        int32_t i = 0;
        while(i < last - 1 && f > grad->stops[i + 1].frac * 256) i++;
        int32_t span = (grad->stops[i + 1].frac - grad->stops[i].frac) * 256;
        int32_t k = span > 0 ? LV_CLAMP(0, (f - grad->stops[i].frac * 256) * 256 / span, 256) : 0;
        lv_color_t a = grad->stops[i].color;
        lv_color_t b = grad->stops[i + 1].color;
        uint8_t * row = buf->data + (uint32_t)y * buf->header.stride;
        for(int32_t x = 0; x < STRIP_W; x++) {
            store_px(row, x, y, (uint32_t)(a.red + ((b.red - a.red) * k + 128) / 256),
                     (uint32_t)(a.green + ((b.green - a.green) * k + 128) / 256),
                     (uint32_t)(a.blue + ((b.blue - a.blue) * k + 128) / 256));
        }
    }
    bake_record("gradient strips", t0, buf->data_size);
    return buf;
}

void cache_init(void)
{
    stage = lv_obj_create(NULL);
    lv_obj_remove_style_all(stage);
    lv_obj_set_size(stage, th.w, th.h);
    lv_obj_set_scrollable(stage, false);
    wall_rows = th.h + S(th.square ? WALL_EXTRA_SQUARE : WALL_EXTRA);

    uint64_t t0 = pace_now_ns();
    wall_small = bake_scene_small();
    wall = cache_buf_new(th.w, th.h, CACHE_CF_OPAQUE);
    upsample4(wall_small, wall, store_wall);
    bake_record("wallpaper", t0, wall->data_size + wall_small->data_size);

    t0 = pace_now_ns();
    wall_blur_small = cache_buf_new(((int32_t)wall_small->header.w + 1) / 2, ((int32_t)wall_small->header.h + 1) / 2,
                                    LV_COLOR_FORMAT_XRGB8888);
    half_xrgb(wall_small, wall_blur_small);
    canvas_blur(wall_blur_small, S(T_BLUR_WALL) / 8, lv_color_black(), 0);
    wall_blur = cache_buf_new(th.w, th.h, CACHE_CF_OPAQUE);
    upsample_rows(wall_blur_small, wall_blur, 3, 0, th.w - 1, 0, th.h - 1, 0, store_wall);
    bake_record("wallpaper blur", t0, wall_blur_small->data_size + wall_blur->data_size);
}

const lv_draw_buf_t * cache_wallpaper(void)
{
    return wall;
}

int32_t cache_wall_rows(void)
{
    return wall_rows;
}

void cache_wall_fill(lv_draw_buf_t * dst, const lv_area_t * a, int32_t vy0, bool blurred)
{
    bool xrgb = lv_color_format_get_size(dst->header.cf) == 4;
    upsample_rows(blurred ? wall_blur_small : wall_small, dst, blurred ? 3 : 2, a->x1, a->x2, a->y1, a->y2, vy0,
                  xrgb ? store_xrgb : store_native);
}

/* Keeps the wallpaper at display (0,0) even if a screen adds padding/border to the container. */
static void wall_place_cb(lv_event_t * e)
{
    lv_obj_t * obj = lv_event_get_current_target(e);
    lv_obj_t * img = lv_event_get_user_data(e);
    lv_obj_set_pos(img, -lv_obj_get_style_space_left(obj, LV_PART_MAIN), -lv_obj_get_style_space_top(obj, LV_PART_MAIN));
}

void cache_cover_force(lv_event_t * e)
{
    lv_cover_check_info_t * info = lv_event_get_param(e);
    if(info->res == LV_COVER_RES_NOT_COVER) info->res = LV_COVER_RES_COVER;
}

static void opaque_cover_cb(lv_event_t * e)
{
    lv_obj_t * obj = lv_event_get_current_target(e);
    const lv_area_t * a = lv_event_get_cover_area(e);
    if(lv_obj_get_style_opa(obj, LV_PART_MAIN) < LV_OPA_MAX) return;
    lv_area_t c;
    lv_obj_get_coords(obj, &c);
    if(a->x1 >= c.x1 && a->y1 >= c.y1 && a->x2 <= c.x2 && a->y2 <= c.y2) cache_cover_force(e);
}

void cache_set_opaque(lv_obj_t * obj)
{
    lv_obj_add_event_cb(obj, opaque_cover_cb, LV_EVENT_COVER_CHECK, NULL);
}

lv_obj_t * cache_wallpaper_add(lv_obj_t * obj)
{
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_t * img = lv_image_create(obj);
    lv_image_set_src(img, wall);
    lv_obj_set_ignore_layout(img, true);
    lv_obj_set_clickable(img, false);
    lv_obj_move_to_index(img, 0);
    lv_obj_set_pos(img, 0, 0);
    cache_set_opaque(img);
    lv_obj_add_event_cb(obj, wall_place_cb, LV_EVENT_STYLE_CHANGED, img);
    return img;
}

/* ---- glass ---- */

typedef struct {
    lv_obj_t * obj;
    lv_draw_buf_t * crop;   /* the blurred wallpaper under obj, baked by cache_glass_bake_step() */
    lv_state_t own;         /* state in which obj paints its own opaque face */
    lv_opa_t dim;           /* C_BG over the blurred wallpaper */
    bool face;              /* cache_glass_bake_face(): dim and tint baked into the crop */
    int32_t rows;           /* rows of a baked face done so far */
    bool warned;
} glass_t;

#define FACE_ROWS 48        /* rows of a baked face per bake step (the scene upsampled and blended: ~20 ms at 688 px) */

#define GLASS_MAX 32

static glass_t glass[GLASS_MAX];
static uint32_t glass_cnt;
static uint32_t glass_misses;
static uint32_t glass_baked;
static uint64_t glass_ns;
static size_t glass_bytes;

/* The blurred wallpaper under `area` (display coordinates), rounded by `radius`: one opaque blit. Valid until
 * cache_glass_bake_step() frees the full-size copy. (A scaled 1/4-size copy would be smaller, but LVGL 9.6 ignores
 * clip_radius on transformed images, and RGB565 would lose its dither.) */
void cache_draw_wall_blur(lv_layer_t * layer, const lv_area_t * area, int32_t radius)
{
    if(!wall_blur) return;
    lv_area_t clip;
    if(!theme_area_intersect(&clip, &layer->_clip_area, area)) return;
    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = wall_blur;
    d.image_area = *area;
    d.clip_radius = radius;
    lv_area_t img = { 0, 0, th.w - 1, th.h - 1 };
    lv_area_t saved = layer->_clip_area;
    layer->_clip_area = clip;
    lv_draw_image(layer, &d, &img);
    layer->_clip_area = saved;
}

/* The crop is only valid for the size baked (the SW image blend reads image_area rows with the crop's stride):
 * a resized panel is drawn at the crop size from its top-left corner, logged once and counted (R3 gate). */
static void glass_check_size(glass_t * gl, lv_area_t * coords)
{
    int32_t w = (int32_t)gl->crop->header.w;
    int32_t h = (int32_t)gl->crop->header.h;
    if(lv_area_get_width(coords) == w && lv_area_get_height(coords) == h) return;
    glass_misses++;
    if(!gl->warned) {
        LV_LOG_WARN("cache: glass %dx%d drawn at %dx%d after the bake", (int)w, (int)h,
                    (int)lv_area_get_width(coords), (int)lv_area_get_height(coords));
        gl->warned = true;
    }
    coords->x2 = coords->x1 + w - 1;
    coords->y2 = coords->y1 + h - 1;
}

static void glass_draw_cb(lv_event_t * e)
{
    glass_t * gl = lv_event_get_user_data(e);
    lv_obj_t * obj = gl->obj;
    if(lv_obj_get_style_bg_opa(obj, LV_PART_MAIN) >= LV_OPA_MAX) return;
    if(gl->own && lv_obj_has_state(obj, gl->own)) return;
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    int32_t radius = lv_obj_get_style_radius(obj, LV_PART_MAIN);
    lv_layer_t * layer = lv_event_get_layer(e);
    if(!gl->crop) {
        cache_draw_wall_blur(layer, &coords, radius);
    }
    else {
        glass_check_size(gl, &coords);
        lv_draw_image_dsc_t d;
        lv_draw_image_dsc_init(&d);
        d.src = gl->crop;
        d.image_area = coords;
        d.clip_radius = radius;
        lv_draw_image(layer, &d, &coords);
    }
    if(!gl->dim) return;
    lv_draw_fill_dsc_t fd;
    lv_draw_fill_dsc_init(&fd);
    fd.color = C_BG;
    fd.opa = gl->dim;
    fd.radius = radius;
    lv_draw_fill(layer, &fd, &coords);
}

/* With its crop the panel paints every pixel inside its rounded box opaque: a redraw there starts at the panel, and
 * the wallpaper under it is not drawn (the Home header presence redraws over the header 10-20 times a second). */
static void glass_cover_cb(lv_event_t * e)
{
    glass_t * gl = lv_event_get_user_data(e);
    lv_obj_t * obj = gl->obj;
    if(!gl->crop || lv_obj_get_style_opa(obj, LV_PART_MAIN) < LV_OPA_MAX) return;
    if(gl->own && lv_obj_has_state(obj, gl->own)) return;   /* its own face then, maybe translucent (glass_draw_cb) */
    lv_area_t c;
    lv_obj_get_coords(obj, &c);
    if(lv_area_get_width(&c) != (int32_t)gl->crop->header.w || lv_area_get_height(&c) != (int32_t)gl->crop->header.h) return;
    if(lv_area_is_in(lv_event_get_cover_area(e), &c, lv_obj_get_style_radius(obj, LV_PART_MAIN))) cache_cover_force(e);
}

void cache_glass_set_own_face(lv_obj_t * obj, lv_state_t state)
{
    for(uint32_t i = 0; i < glass_cnt; i++) {
        if(glass[i].obj == obj) glass[i].own = state;
    }
}

void cache_glass_bake_face(lv_obj_t * obj)
{
    for(uint32_t i = 0; i < glass_cnt; i++) {
        if(glass[i].obj == obj && !glass[i].crop) glass[i].face = true;
    }
}

void cache_glass_set_dim(lv_obj_t * obj, lv_opa_t opa)
{
    for(uint32_t i = 0; i < glass_cnt; i++) {
        if(glass[i].obj != obj || glass[i].dim == opa) continue;
        glass[i].dim = opa;
        lv_obj_invalidate(obj);
    }
}

/* One step of a panel's crop; true when it is done. A plain crop is copied from the full-size blurred copy at once; a
 * baked face is upsampled from the small blurred scene FACE_ROWS rows a step, with the dim and the tint blended in, and
 * the tint then comes off the object (LVGL would draw it again). */
static bool glass_crop(glass_t * gl)
{
    lv_obj_update_layout(gl->obj);
    lv_area_t c, scr = { 0, 0, th.w - 1, th.h - 1 };
    lv_obj_get_coords(gl->obj, &c);
    if(!theme_area_intersect(&c, &c, &scr) || lv_area_get_width(&c) != lv_obj_get_width(gl->obj) ||
       lv_area_get_height(&c) != lv_obj_get_height(gl->obj)) {
        LV_LOG_WARN("cache: glass %u is not fully on screen; left without glass", (unsigned)(gl - glass));
        return true;
    }
    int32_t w = lv_area_get_width(&c);
    int32_t h = lv_area_get_height(&c);
    if(!gl->crop) {
        gl->crop = cache_buf_new(w, h, CACHE_CF_OPAQUE);
        glass_bytes += gl->crop->data_size;
    }
    if(gl->face) {
        face_x0 = c.x1;
        face_y0 = c.y1;
        face_dim = gl->dim;
        face_tint = lv_obj_get_style_bg_opa(gl->obj, LV_PART_MAIN);
        face_tint_c = lv_obj_get_style_bg_color(gl->obj, LV_PART_MAIN);
        int32_t y2 = LV_MIN(gl->rows + S(FACE_ROWS), h) - 1;
        upsample_rows(wall_blur_small, gl->crop, 3, c.x1, c.x2, gl->rows, y2, c.y1, store_face);
        gl->rows = y2 + 1;
        if(gl->rows < h) return false;
        gl->dim = 0;
        lv_obj_set_style_bg_opa(gl->obj, LV_OPA_TRANSP, 0);
        lv_image_cache_drop(gl->crop);
        return true;
    }
    uint32_t px = lv_color_format_get_size(CACHE_CF_OPAQUE);
    for(int32_t y = 0; y < h; y++) {
        lv_memcpy(gl->crop->data + (uint32_t)y * gl->crop->header.stride,
                  wall_blur->data + (uint32_t)(c.y1 + y) * wall_blur->header.stride + (uint32_t)c.x1 * px, (size_t)w * px);
    }
    return true;
}

/* Glass keeps its size (it may move at that size, its crop with it), so each panel keeps only the blurred pixels under
 * its baked place and the full-size blurred copy is freed: about half of its 2.6 MB at RGB888. */
bool cache_glass_bake_step(void)
{
    if(!wall_blur) return true;
    uint64_t t0 = pace_now_ns();
    if(glass_baked < glass_cnt && glass_crop(&glass[glass_baked])) glass_baked++;
    if(glass_baked < glass_cnt) {
        glass_ns += pace_now_ns() - t0;
        return false;
    }
    cache_buf_destroy(wall_blur);
    wall_blur = NULL;
    cache_bake_record("glass crops", glass_ns + (pace_now_ns() - t0), glass_bytes);
    return true;
}

void cache_scratch_release(void)
{
    cache_buf_destroy(frost);
    frost = NULL;
}

void cache_draw_wall_blur_scene(lv_layer_t * layer, const lv_area_t * area, int32_t radius, int32_t vy0)
{
    lv_area_t a;
    if(!theme_area_intersect(&a, &layer->_clip_area, area)) return;
    int32_t w = lv_area_get_width(&a);
    int32_t h = lv_area_get_height(&a);
    if(!frost || (int32_t)frost->header.w < w || (int32_t)frost->header.h < h) {
        cache_buf_destroy(frost);
        frost = cache_buf_new(LV_MAX(w, th.w / 2), LV_MAX(h, th.h / 4), LV_COLOR_FORMAT_XRGB8888);
    }
    static lv_draw_buf_t view;   /* read when the draw task runs, before cache_render returns */
    lv_draw_buf_init(&view, (uint32_t)w, (uint32_t)h, LV_COLOR_FORMAT_XRGB8888, frost->header.stride, frost->data,
                     frost->data_size);
    frost_x0 = a.x1;
    upsample_rows(wall_blur_small, frost, 3, a.x1, a.x2, 0, h - 1, vy0 + a.y1, store_frost);
    lv_image_cache_drop(&view);

    /* Only the corner rows need the (per-row) radius mask; the rows between are a plain blit. */
    int32_t r = LV_MIN(radius, LV_MIN(lv_area_get_width(area), lv_area_get_height(area)) / 2);
    lv_area_t bands[3] = { { a.x1, area->y1, a.x2, area->y1 + r - 1 }, { a.x1, area->y1 + r, a.x2, area->y2 - r },
                           { a.x1, area->y2 - r + 1, a.x2, area->y2 } };
    lv_area_t saved = layer->_clip_area;
    for(int i = 0; i < 3; i++) {
        lv_area_t clip;
        if(!theme_area_intersect(&clip, &bands[i], &saved)) continue;
        lv_draw_image_dsc_t d;
        lv_draw_image_dsc_init(&d);
        d.src = &view;
        d.image_area = *area;
        d.clip_radius = i == 1 ? 0 : r;
        layer->_clip_area = clip;
        lv_draw_image(layer, &d, &a);
    }
    layer->_clip_area = saved;
}

void cache_glass_apply(lv_obj_t * obj, int32_t radius)
{
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_bg_color(obj, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(obj, T_GLASS_TINT_OPA, 0);
    lv_obj_set_style_border_color(obj, lv_color_white(), 0);
    lv_obj_set_style_border_opa(obj, T_GLASS_BORDER_OPA, 0);
    lv_obj_set_style_border_width(obj, 1, 0);
    if(glass_cnt >= GLASS_MAX) {
        LV_LOG_ERROR("cache: glass table full");
        return;
    }
    glass_t * gl = &glass[glass_cnt++];
    gl->obj = obj;
    lv_obj_add_event_cb(obj, glass_draw_cb, LV_EVENT_DRAW_MAIN_BEGIN, gl);
    lv_obj_add_event_cb(obj, glass_cover_cb, LV_EVENT_COVER_CHECK, gl);
}

lv_obj_t * cache_glass_panel(lv_obj_t * parent, const lv_area_t * area, int32_t radius)
{
    lv_obj_t * obj = theme_plain(parent);
    if(area) {
        lv_obj_set_pos(obj, area->x1, area->y1);
        lv_obj_set_size(obj, lv_area_get_width(area), lv_area_get_height(area));
    }
    cache_glass_apply(obj, radius);
    return obj;
}

/* ---- icons ---- */

static lv_draw_buf_t * raster_svg(icon_t icon, int32_t size, uint32_t rgb)
{
    /* The decoder sizes the image from the SVG's own width/height, so write the target size in. */
    const char * body = theme_icon_svg(icon) + 5; /* skip "<svg " */
    size_t cap = lv_strlen(body) + 48;
    char * svg = lv_malloc(cap);
    lv_snprintf(svg, (uint32_t)cap, "<svg width=\"%d\" height=\"%d\" %s", (int)size, (int)size, body);
    char hex[8];
    lv_snprintf(hex, sizeof(hex), "#%06x", (unsigned)rgb);
    for(char * p = svg; (p = strstr(p, "#ffffff")) != NULL; p += 7) lv_memcpy(p, hex, 7);

    lv_image_dsc_t dsc;
    lv_memzero(&dsc, sizeof(dsc));
    dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc.header.w = (uint32_t)size;
    dsc.header.h = (uint32_t)size;
    dsc.data = (const uint8_t *)svg;
    dsc.data_size = (uint32_t)lv_strlen(svg);

    lv_draw_buf_t * buf = cache_buf_new(size, size, CACHE_CF_ALPHA);
    lv_draw_buf_clear(buf, NULL);
    lv_layer_t layer;
    lv_obj_t * canvas = canvas_begin(buf, &layer);
    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = &dsc;
    d.base.obj = canvas;   /* the SVG custom-draw path reads the owner's coords */
    lv_area_t a = { 0, 0, size - 1, size - 1 };
    lv_draw_image(&layer, &d, &a);
    canvas_end(canvas, &layer);
    lv_image_cache_drop(&dsc);
    lv_free(svg);
    return buf;
}

/* After cache_icons_freeze() a miss is an SVG parse + raster in a redraw path (R6): it still works, but it
 * is logged, counted and fails --selftest / --bench. */
const lv_image_dsc_t * cache_icon(icon_t icon, int32_t size, lv_color_t color)
{
    uint32_t rgb = lv_color_to_u32(color) & 0xffffff;
    for(uint32_t i = 0; i < icon_cnt; i++) {
        icon_entry_t * e = &icons[i];
        if(e->icon == icon && e->size == size && e->rgb == rgb) return (const lv_image_dsc_t *)e->buf;
    }
    if(icon_cnt >= ICON_MAX) {
        LV_LOG_ERROR("cache: icon table full (%d), icon %d size %d not rasterised", ICON_MAX, (int)icon, (int)size);
        icon_misses++;
        return (const lv_image_dsc_t *)icons[0].buf;
    }
    if(icons_frozen) {
        LV_LOG_WARN("cache: runtime SVG raster: icon %d, %d px, #%06x", (int)icon, (int)size, (unsigned)rgb);
        icon_misses++;
    }
    uint64_t t0 = pace_now_ns();
    icon_entry_t * e = &icons[icon_cnt++];
    *e = (icon_entry_t){ icon, size, rgb, raster_svg(icon, size, rgb) };
    if(icons_frozen) bake_record("runtime SVG (R6)", t0, e->buf->data_size);
    else icon_ns += pace_now_ns() - t0;
    return (const lv_image_dsc_t *)e->buf;
}

void cache_icons_freeze(void)
{
    icons_frozen = true;
}

uint32_t cache_icon_misses(void)
{
    return icon_misses;
}

uint32_t cache_glass_misses(void)
{
    return glass_misses;
}

/* ---- snapshots ---- */

lv_draw_buf_t * cache_snapshot(lv_obj_t * obj, lv_color_format_t cf)
{
    lv_obj_update_layout(obj);
    lv_draw_buf_t * buf = lv_snapshot_take(obj, cf);
    if(!buf) {
        LV_LOG_ERROR("cache: snapshot failed (out of memory?)");
        abort();
    }
    account(buf->data_size, true);
    return buf;
}

lv_result_t cache_snapshot_into(lv_obj_t * obj, lv_color_format_t cf, lv_draw_buf_t * buf)
{
    lv_obj_update_layout(obj);
    lv_result_t res = lv_snapshot_take_to_draw_buf(obj, cf, buf);
    lv_image_cache_drop(buf);
    return res;
}

/* ---- render into an existing buffer ---- */

/* Draw tasks still queued on layer and the layers after it (sub-layers of the render). */
static uint32_t render_tasks_left(const lv_layer_t * layer)
{
    uint32_t n = 0;
    for(; layer; layer = layer->next) {
        for(const lv_draw_task_t * t = layer->draw_task_head; t; t = t->next) n++;
    }
    return n;
}

/* After a stall: drops the queued tasks of layer and of the sub-layers they draw. */
static void render_tasks_discard(lv_layer_t * layer)
{
    lv_draw_task_t * t = layer->draw_task_head;
    while(t) {
        lv_draw_task_t * next = t->next;
        if(t->type == LV_DRAW_TASK_TYPE_LAYER) {
            lv_layer_t * sub = (lv_layer_t *)((lv_draw_image_dsc_t *)t->draw_dsc)->src;
            if(sub) render_tasks_discard(sub);
        }
        lv_draw_cleanup_task(t);
        t = next;
    }
    layer->draw_task_head = NULL;
}

/* lv_snapshot without the clear and without reshaping: draws obj and its children into `buf`, whose pixel
 * (0,0) is at absolute (x0, y0), limited to `clip` (absolute; NULL = all of buf). The caller provides what is
 * under obj (wallpaper rows, a cleared ARGB area, or the previous pixels of a patched snapshot). */
lv_result_t cache_render(lv_obj_t * obj, lv_draw_buf_t * buf, int32_t x0, int32_t y0, const lv_area_t * clip)
{
    lv_area_t buf_area = { x0, y0, x0 + (int32_t)buf->header.w - 1, y0 + (int32_t)buf->header.h - 1 };
    lv_area_t area = buf_area;
    if(clip && !theme_area_intersect(&area, clip, &buf_area)) return LV_RESULT_OK;
    lv_obj_update_layout(obj);

    lv_layer_t layer;
    lv_layer_init(&layer);
    layer.draw_buf = buf;
    layer.display = lv_obj_get_display(obj);
    layer.buf_area = buf_area;
    layer.color_format = buf->header.cf;
    layer._clip_area = area;
    layer.phy_clip_area = area;
    lv_draw_unit_send_event(NULL, LV_EVENT_CHILD_CREATED, &layer);

    lv_display_t * disp_old = lv_refr_get_disp_refreshing();
    lv_display_t * disp = layer.display;
    lv_layer_t * layer_old = disp->layer_head;
    disp->layer_head = &layer;
    lv_refr_set_disp_refreshing(disp);
    lv_obj_redraw(&layer, obj);
    layer.all_tasks_added = true;
    uint32_t stalls = 0;
    uint32_t left = render_tasks_left(&layer);
    while(layer.draw_task_head && stalls <= RENDER_MAX_STALLS) {
#if LV_USE_OS
        lv_draw_dispatch_wait_for_request();   /* draw threads: sleep until a unit finishes or asks for work */
#endif
        lv_draw_dispatch();
        uint32_t n = render_tasks_left(&layer);
        stalls = n == left ? stalls + 1 : 0;
        left = n;
    }
    lv_result_t res = LV_RESULT_OK;
    if(layer.draw_task_head) {
        LV_LOG_ERROR("cache: render queue stalled");
        lv_draw_wait_for_finish();
        render_tasks_discard(&layer);
        res = LV_RESULT_INVALID;
    }
    disp->layer_head = layer_old;
    lv_refr_set_disp_refreshing(disp_old);
    lv_draw_unit_send_event(NULL, LV_EVENT_SCREEN_LOAD_START, &layer);
    lv_draw_unit_send_event(NULL, LV_EVENT_CHILD_DELETED, &layer);
    lv_image_cache_drop(buf);
    return res;
}

/* ---- report ---- */

size_t cache_mem_bytes(void)
{
    return mem_bytes;
}

size_t cache_mem_peak(void)
{
    return mem_peak;
}

const char * cache_mem_peak_name(void)
{
    return peak_name ? peak_name : "-";
}

void cache_print_report(void)
{
    printf("boot bakes (desktop ms -> P4 est ms, K median):\n");
    for(uint32_t i = 0; i < bake_cnt; i++) {
        float ms = (float)bakes[i].ns / 1e6f;
        printf("  %-16s %7.2f ms -> %6.0f ms   %6.2f MB", bakes[i].name, (double)ms, (double)pace_cpu_est(ms),
               bakes[i].bytes / 1048576.0);
        if(bakes[i].n > 1) {
            printf("   (x%u, longest step %.0f ms)", (unsigned)bakes[i].n,
                   (double)pace_cpu_est((float)bakes[i].max_ns / 1e6f));
        }
        printf("\n");
    }
    float ims = (float)icon_ns / 1e6f;
    printf("  %-16s %7.2f ms -> %6.0f ms   (%u rasters, SVG once each)\n", "icons", (double)ims,
           (double)pace_cpu_est(ims), (unsigned)icon_cnt);
}
