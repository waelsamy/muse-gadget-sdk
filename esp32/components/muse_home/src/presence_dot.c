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
 * The presence "dot" (presence.h; P4 rules R1, R3, R5, R8): a deliberately simple, cheap second implementation that
 * proves the seam and is a low-cost fallback. One A8 sprite per size, baked once (a soft disc, brightest in the middle,
 * inside a crisp ring), drawn with a recolour in the state accent. The opacity breathes: slowly at rest, faster while
 * thinking, with the smoothed level while listening or speaking; OFF is dim and still. A state change lerps the colour
 * over STATE_MS; a poke flashes the dot and sends a ring out past the rim (a live circle border, the only thing drawn
 * that is not baked); a resize crossfades the two baked sizes over SIZE_MS (nothing is scaled at runtime). One object,
 * no anims: everything moves in dot_tick(), at most at REST_MS (TRANS_MS while a change runs).
 */
#include "presence.h"
#include "cache.h"
#include <math.h>

#if UI_PRESENCE_DOT

#define DOT_SIZES  5
#define DOT_ALIGN  64       /* sprite data alignment (>= LV_DRAW_BUF_ALIGN) */
#define BAKE_PX    16384    /* sprite pixels per bake step at most */
#define REST_MS    66       /* redraw period of a settled dot (15 Hz) */
#define TRANS_MS   33       /* and while a state lerp, a crossfade or a poke runs (30 Hz) */
#define TICK_MAX_MS 100     /* a longer gap (host paused) does not jump the motion */
#define STATE_MS   300
#define SIZE_MS    300
#define POKE_MS    520
#define ERROR_MS   1600
#define RING_R     0.47f    /* ring centre, x D */
#define RING_W     0.016f   /* ring half width, x D (at least 1 px) */
#define PULSE_R    0.58f    /* the poke ring's farthest reach, x D */

typedef struct {
    uint32_t rgb;
    uint8_t opa;
    uint8_t weight;     /* of the size fading in (255: alone) */
    uint8_t pulse_opa;  /* the poke ring (0: none) */
    int16_t pulse_r;    /* its radius, px */
} look_t;

typedef struct {
    lv_obj_t * obj;
    presence_state_t state;
    presence_state_t back_to;   /* where ERROR returns */
    uint32_t from_rgb;          /* the colour the state lerp starts from */
    int32_t px;                 /* target diameter */
    int32_t px_from;            /* the size fading out (0: none) */
    uint32_t state_ms, size_ms, poke_ms, error_ms;   /* elapsed (a transition is done at its length) */
    uint32_t due_ms;
    float phase;                /* breath, radians */
    float level, level_target;
    int32_t ext;
    bool dirty;                 /* a setter's change is not drawn yet */
    look_t shown;
} dot_t;

static const int32_t sizes[DOT_SIZES] = { 96, 128, 176, 256, 320 };
static const uint32_t accents[PRESENCE_STATE_COUNT] = { 0x8b7bff, 0x38bdf8, 0xc084fc, 0x34d399, 0xff6b6b, 0x8a94a6 };

static lv_draw_buf_t sprite[DOT_SIZES];   /* data NULL: not baked */
static uint8_t * raw[DOT_SIZES];
static size_t raw_size[DOT_SIZES];
static bool dropped[DOT_SIZES];           /* out of memory: given up */
static int32_t bake_row;
static size_t mem_bytes;
static uint32_t misses;

static int32_t size_d(int32_t i)
{
    return S(sizes[i]);
}

/* Nearest size not given up; baked: only among those baked (-1 if none). */
static int32_t size_of(int32_t px, bool baked)
{
    int32_t best = -1;
    for(int32_t i = 0; i < DOT_SIZES; i++) {
        if(dropped[i] || (baked && !sprite[i].data)) continue;
        if(best < 0 || LV_ABS(size_d(i) - px) < LV_ABS(size_d(best) - px)) best = i;
    }
    return best;
}

static float smooth01(float t)
{
    t = LV_CLAMP(0.0f, t, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static uint32_t mix_rgb(uint32_t a, uint32_t b, float t)
{
    int32_t ti = (int32_t)(LV_CLAMP(0.0f, t, 1.0f) * 256.0f + 0.5f);
    uint32_t out = 0;
    for(int sh = 0; sh <= 16; sh += 8) {
        int32_t ca = (int32_t)((a >> sh) & 0xff), cb = (int32_t)((b >> sh) & 0xff);
        out |= (uint32_t)(ca + (((cb - ca) * ti + 128) >> 8)) << sh;
    }
    return out;
}

/* ---- bake ---- */

/* Alpha of the sprite at distance r px from the centre of a d px dot: the disc from 0.80 in the middle down to 0.22 at
 * 0.40 D and 0.12 at the ring (no gap of bare backdrop inside it: that read as a dark inner shadow), ending under the
 * ring at RING_R, anti-aliased over a pixel. At RGB565 partial alpha gets a hashed noise dither of up to +-3 levels
 * (R1: the soft ramp would band after the blend); the faint tail is cleared (LVGL blends a partial pixel several times
 * slower than a clear one). */
static uint8_t dot_alpha(float r, float d, int32_t x, int32_t y)
{
    float u = r / d;
    float disc = u < 0.40f ? 0.22f + 0.58f * powf(1.0f - u / 0.40f, 1.6f)
                           : 0.22f - 0.10f * smooth01((u - 0.40f) / 0.07f);
    if(u > RING_R) disc = 0.0f;
    float hw = LV_MAX(1.0f, RING_W * d);
    float ring = LV_CLAMP(0.0f, hw + 0.5f - fabsf(r - RING_R * d), 1.0f);
    float a = disc + ring * (1.0f - disc);
    int32_t v = (int32_t)(a * 255.0f + 0.5f);
#if SIM_DEPTH == 16
    if(v > 3 && v < 252) {
        uint32_t h = (uint32_t)x * 0x9e3779b1u ^ (uint32_t)y * 0x85ebca77u;
        h ^= h >> 15;
        h *= 0x2c1b3c6du;
        h ^= h >> 12;
        v += (int32_t)(h % 7u) - 3;
    }
#else
    LV_UNUSED(x);
    LV_UNUSED(y);
#endif
    return v <= 3 ? 0 : (uint8_t)LV_CLAMP(0, v, 255);
}

static bool bake_step(int32_t max_px)
{
    int32_t i = 0;
    while(i < DOT_SIZES && (sprite[i].data || dropped[i] || sizes[i] > max_px)) i++;
    if(i == DOT_SIZES) return true;
    int32_t n = size_d(i);
    uint32_t stride = lv_draw_buf_width_to_stride((uint32_t)n, LV_COLOR_FORMAT_A8);
    if(!raw[i]) {
        raw_size[i] = (size_t)stride * (size_t)n + DOT_ALIGN;
        raw[i] = cache_psram_alloc(raw_size[i]);
        if(!raw[i]) {
            LV_LOG_WARN("presence dot: out of memory for the %d px sprite (dropped)", (int)sizes[i]);
            dropped[i] = true;
            return false;
        }
        mem_bytes += raw_size[i];
        bake_row = 0;
    }
    uint8_t * data = (uint8_t *)(((uintptr_t)raw[i] + DOT_ALIGN - 1) & ~(uintptr_t)(DOT_ALIGN - 1));
    int32_t y1 = LV_MIN(n, bake_row + LV_MAX(1, BAKE_PX / n));
    float c = (float)n / 2.0f;
    for(int32_t y = bake_row; y < y1; y++) {
        uint8_t * row = data + (size_t)y * stride;
        float dy = (float)y + 0.5f - c;
        for(int32_t x = 0; x < n; x++) {
            float dx = (float)x + 0.5f - c;
            row[x] = dot_alpha(sqrtf(dx * dx + dy * dy), (float)n, x, y);
        }
    }
    bake_row = y1;
    if(bake_row == n) lv_draw_buf_init(&sprite[i], (uint32_t)n, (uint32_t)n, LV_COLOR_FORMAT_A8, stride, data,
                                       stride * (uint32_t)n);
    return false;
}

/* ---- motion ---- */

static bool settling(const dot_t * d)
{
    return d->dirty || d->state_ms < STATE_MS || d->size_ms < SIZE_MS || d->poke_ms < POKE_MS;
}

/* The frame for the current time: colour (lerped), breath, crossfade weight and poke ring. */
static look_t look_now(const dot_t * d)
{
    look_t l;
    lv_memzero(&l, sizeof(l));   /* compared whole (show) */
    l.rgb = mix_rgb(d->from_rgb, accents[d->state], smooth01((float)d->state_ms / STATE_MS));
    float b = 0.5f + 0.5f * sinf(d->phase), f;
    switch(d->state) {
        case PRESENCE_LISTENING:
        case PRESENCE_SPEAKING:
            f = 0.62f + 0.38f * d->level;
            break;
        case PRESENCE_THINKING:
            f = 0.74f + 0.22f * b;
            break;
        case PRESENCE_ERROR:
            f = 1.0f;
            break;
        case PRESENCE_OFF:
            f = 0.45f;
            break;
        default:
            f = 0.80f + 0.16f * b;
            break;
    }
    float poke = d->poke_ms < POKE_MS ? (float)d->poke_ms / POKE_MS : 1.0f;
    if(poke < 1.0f) f = LV_MIN(1.0f, f + 0.30f * (1.0f - smooth01(poke * 2.5f)));   /* the flash */
    l.opa = (uint8_t)(LV_CLAMP(0.0f, f, 1.0f) * 255.0f + 0.5f) & 0xfc;   /* steps of 4: level jitter is not redrawn */
    l.weight = d->px_from ? (uint8_t)(smooth01((float)d->size_ms / SIZE_MS) * 255.0f + 0.5f) : 255;
    l.pulse_opa = poke < 1.0f ? (uint8_t)(200.0f * (1.0f - poke)) : 0;
    l.pulse_r = (int16_t)lroundf((float)d->px * (RING_R + (PULSE_R - RING_R) * smooth01(poke)));
    if(!l.pulse_opa) l.pulse_r = 0;
    return l;
}

/* Room outside the object for the poke ring and a larger size fading out. A smaller extent invalidates the old one
 * first (refreshing the ext draw size invalidates only the new one). */
static void ext_update(dot_t * d)
{
    int32_t big = LV_MAX(d->px, d->px_from);
    int32_t ext = LV_MAX((int32_t)lroundf((float)d->px * PULSE_R) + 2, big / 2) - d->px / 2 + 2;
    if(ext == d->ext) return;
    if(ext < d->ext) lv_obj_invalidate(d->obj);
    d->ext = ext;
    lv_obj_refresh_ext_draw_size(d->obj);
}

static void draw_size(lv_layer_t * layer, int32_t px, int32_t cx, int32_t cy, lv_color_t color, int32_t opa)
{
    int32_t i = size_of(px, true);   /* the nearest baked size stands in until its own is baked */
    if(i < 0) {
        misses++;
        return;
    }
    if(opa < 2) return;
    int32_t n = size_d(i);
    lv_draw_image_dsc_t dsc;
    lv_draw_image_dsc_init(&dsc);
    dsc.src = &sprite[i];
    dsc.recolor = color;
    dsc.opa = (lv_opa_t)LV_MIN(opa, 255);
    lv_area_t a = { cx - n / 2, cy - n / 2, cx - n / 2 + n - 1, cy - n / 2 + n - 1 };
    lv_draw_image(layer, &dsc, &a);
}

static void draw_cb(lv_event_t * e)
{
    dot_t * d = lv_event_get_user_data(e);
    lv_layer_t * layer = lv_event_get_layer(e);
    const look_t * l = &d->shown;
    lv_area_t c;
    lv_obj_get_coords(d->obj, &c);
    int32_t cx = c.x1 + lv_area_get_width(&c) / 2, cy = c.y1 + lv_area_get_height(&c) / 2;
    lv_color_t color = lv_color_hex(l->rgb);
    if(l->weight < 255 && d->px_from) draw_size(layer, d->px_from, cx, cy, color, l->opa * (255 - l->weight) / 255);
    draw_size(layer, d->px, cx, cy, color, l->opa * l->weight / 255);
    if(!l->pulse_opa) return;
    lv_draw_rect_dsc_t r;
    lv_draw_rect_dsc_init(&r);
    r.radius = LV_RADIUS_CIRCLE;
    r.bg_opa = LV_OPA_TRANSP;
    r.border_color = color;
    r.border_opa = l->pulse_opa;
    r.border_width = LV_MAX(2, d->px / 48);
    lv_area_t a = { cx - l->pulse_r, cy - l->pulse_r, cx + l->pulse_r - 1, cy + l->pulse_r - 1 };
    lv_draw_rect(layer, &r, &a);
}

static void ext_cb(lv_event_t * e)
{
    dot_t * d = lv_event_get_user_data(e);
    lv_event_set_ext_draw_size(e, d->ext);
}

static void delete_cb(lv_event_t * e)
{
    dot_t * d = lv_event_get_user_data(e);
    mem_bytes -= sizeof(dot_t);
    cache_psram_free(d, sizeof(dot_t));
}

/* Shows l: the whole extent while a poke ring or a crossfade is drawn (or was, in the frame shown), else the object. */
static bool show(dot_t * d, const look_t * l)
{
    if(!lv_memcmp(l, &d->shown, sizeof(*l))) return false;
    bool wide = l->pulse_opa || d->shown.pulse_opa || l->weight < 255 || d->shown.weight < 255;
    d->shown = *l;
    if(wide) lv_obj_invalidate(d->obj);
    else {
        lv_area_t c;
        lv_obj_get_coords(d->obj, &c);
        lv_obj_invalidate_area(d->obj, &c);
    }
    return true;
}

/* ---- ops ---- */

static uint32_t dot_sizes(int32_t * out)
{
    uint32_t n = 0;
    for(int32_t i = 0; i < DOT_SIZES; i++) {
        if(!dropped[i]) out[n++] = size_d(i);
    }
    return n;
}

static void * dot_create(lv_obj_t * parent, int32_t px)
{
    int32_t i = size_of(px, false);
    dot_t * d = i >= 0 ? cache_psram_alloc(sizeof(dot_t)) : NULL;   /* no size left: out of memory in every bake */
    if(!d) return NULL;
    mem_bytes += sizeof(dot_t);
    d->obj = theme_plain(parent);
    d->state = d->back_to = PRESENCE_IDLE;
    d->from_rgb = accents[PRESENCE_IDLE];
    d->px = size_d(i);
    d->state_ms = STATE_MS;
    d->size_ms = SIZE_MS;
    d->poke_ms = POKE_MS;
    lv_obj_set_size(d->obj, d->px, d->px);
    lv_obj_set_clickable(d->obj, false);
    lv_obj_add_event_cb(d->obj, draw_cb, LV_EVENT_DRAW_MAIN, d);
    lv_obj_add_event_cb(d->obj, ext_cb, LV_EVENT_REFR_EXT_DRAW_SIZE, d);
    lv_obj_add_event_cb(d->obj, delete_cb, LV_EVENT_DELETE, d);
    ext_update(d);
    d->shown = look_now(d);
    return d;
}

static void dot_destroy(void * p)
{
    lv_obj_delete(((dot_t *)p)->obj);
}

static lv_obj_t * dot_obj(void * p)
{
    return ((dot_t *)p)->obj;
}

static void dot_set_px(void * p, int32_t px, bool anim)
{
    dot_t * d = p;
    int32_t i = size_of(px, false);
    if(i < 0 || size_d(i) == d->px) return;
    px = size_d(i);
    d->px_from = anim ? d->px : 0;
    d->size_ms = anim ? 0 : SIZE_MS;
    d->px = px;
    lv_obj_set_size(d->obj, px, px);
    ext_update(d);
    d->dirty = true;
}

static void state_begin(dot_t * d, presence_state_t state, bool anim)
{
    d->from_rgb = look_now(d).rgb;
    if(state == PRESENCE_ERROR) {
        d->back_to = d->state;
        d->error_ms = 0;
    }
    d->state = state;
    d->state_ms = anim ? 0 : STATE_MS;
    d->dirty = true;
}

static void dot_set_state(void * p, presence_state_t state, bool anim)
{
    dot_t * d = p;
    if(state >= PRESENCE_STATE_COUNT) return;
    if(state == d->state) {
        if(state == PRESENCE_ERROR) d->error_ms = 0;
        return;
    }
    state_begin(d, state, anim);
}

static void dot_set_level(void * p, float level)
{
    ((dot_t *)p)->level_target = LV_CLAMP(0.0f, level, 1.0f);
}

static void dot_poke(void * p)
{
    dot_t * d = p;
    if(d->poke_ms < POKE_MS) return;
    d->poke_ms = 0;
    d->dirty = true;
}

static bool dot_tick(void * p, uint32_t ms)
{
    dot_t * d = p;
    uint32_t dt = LV_MIN(ms, TICK_MAX_MS);
    float k = d->level_target > d->level ? 0.06f : 0.18f;   /* attack / release, s */
    d->level += (d->level_target - d->level) * (1.0f - expf(-(float)dt / 1000.0f / k));
    if(d->state != PRESENCE_OFF) {
        float period = d->state == PRESENCE_THINKING ? 1.2f : 4.0f;   /* breath, s */
        d->phase = fmodf(d->phase + 6.2831853f * (float)dt / 1000.0f / period, 6.2831853f);
    }
    d->state_ms = LV_MIN(d->state_ms + dt, STATE_MS);
    d->poke_ms = LV_MIN(d->poke_ms + dt, POKE_MS);
    if(d->size_ms < SIZE_MS && (d->size_ms = LV_MIN(d->size_ms + dt, SIZE_MS)) == SIZE_MS) {
        d->px_from = 0;   /* the frame without it is shown below, now */
        d->dirty = true;
        ext_update(d);
    }
    if(d->state == PRESENCE_ERROR && (d->error_ms += dt) >= ERROR_MS) state_begin(d, d->back_to, true);
    uint32_t rate = settling(d) ? TRANS_MS : REST_MS;
    d->due_ms = LV_MIN(d->due_ms + dt, 2 * rate);
    if(d->due_ms + 4 < rate && !d->dirty) return false;
    d->due_ms = d->due_ms > rate ? d->due_ms - rate : 0;
    d->dirty = false;
    look_t l = look_now(d);
    return show(d, &l);
}

static void dot_info(void * p, presence_info_t * info)
{
    const dot_t * d = p;
    info->state = d->state;
    info->px = d->px;
    info->settling = settling(d);
    info->animated = d->state != PRESENCE_OFF;
}

static void dot_backdrop_changed(void * p)
{
    LV_UNUSED(p);   /* nothing of the backdrop is kept */
}

static uint32_t dot_accent(presence_state_t state)
{
    return state < PRESENCE_STATE_COUNT ? accents[state] : accents[PRESENCE_IDLE];
}

static size_t dot_mem_bytes(void)
{
    return mem_bytes;
}

static uint32_t dot_misses(void)
{
    return misses;
}

const presence_ops_t presence_dot_ops = {
    "dot", dot_sizes, 320, dot_create, dot_destroy, dot_obj, dot_set_px, dot_set_state, dot_set_level, dot_poke,
    dot_tick, dot_info, dot_backdrop_changed, dot_accent, bake_step, dot_mem_bytes, dot_misses,
};

#endif /* UI_PRESENCE_DOT */
