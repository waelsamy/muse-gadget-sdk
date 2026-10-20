// Copyright (c) Meta Platforms, Inc. and affiliates.

#include "muse_vector.h"

#include <math.h>
#include <string.h>

#include "muse_state.h"

/*
 * Layout is in fractions of the root width, mirroring the pixel avatar's
 * composition: body centre x 0.5, half width 0.25, half height ~0.36, face
 * about two thirds of the body width. Geometry is worked out in 128 units
 * across the root, two per cell of the pixel avatar's 64 (MUSE_PX_W), so its
 * sizes and motion amplitudes are twice the pixel avatar's numbers.
 */

#define TAU 6.2831853f

/* Cream fur and a peach face. Keep in sync with muse_pixel.c. */
enum {
    C_OUT = 0x3a2b22,
    C_BD = 0xae987e,
    C_BM = 0xcfbc9f,
    C_BL = 0xe6d7bd,
    C_BH = 0xf8eedc,
    C_SKIND = 0xe9cba4,
    C_SKIN = 0xf6dfbd,
    C_SKINL = 0xfff6e8,
    C_IRIS = 0x201812,
    C_SHINE = 0xffffff,
    C_BROW = 0x6b543c,
    C_BLUSH = 0xf49ac1,
    C_MOUTH = 0x7a4a3a,
    C_TONGUE = 0xe86a7a,
    C_SHADOW = 0x16101f,
    C_HEART = 0xff6b9d,
    C_WHITE = 0xffffff,
};

/* Per-mode glow ramp (bright -> deep) and accent. Keep in sync. */
typedef struct {
    uint32_t f[4];
    uint32_t acc;
} scheme_t;

static const scheme_t SCHEMES[MUSE_MODE_COUNT] = {
    [MUSE_MODE_BOOT]      = { { 0xffffff, 0xcfe0ff, 0x8fa8ff, 0x5a5fe0 }, 0xa9c0ff },
    [MUSE_MODE_IDLE]      = { { 0xf4e8ff, 0xc7a4ff, 0x9a6bff, 0x5b3fd9 }, 0xa77dff },
    [MUSE_MODE_LISTENING] = { { 0xe8faff, 0x8fdcff, 0x3fa2ff, 0x2a5bd7 }, 0x5cb8ff },
    [MUSE_MODE_THINKING]  = { { 0xffe6ff, 0xff9cf0, 0xd35bff, 0x7a2bd9 }, 0xe07bff },
    [MUSE_MODE_SPEAKING]  = { { 0xeafff4, 0x9ff5cf, 0x3fd9a0, 0x1f9a7a }, 0x6ff0bf },
    [MUSE_MODE_ERROR]     = { { 0xffd6d6, 0xff6b6b, 0xc7304a, 0x6b1a3a }, 0xff5c5c },
    [MUSE_MODE_OFF]       = { { 0xd8d4ff, 0x8f86d9, 0x5a4fb0, 0x2e2870 }, 0x7c72d0 },
};

uint32_t muse_vector_accent(muse_mode_t mode)
{
    if ((unsigned)mode >= MUSE_MODE_COUNT) {
        return SCHEMES[MUSE_MODE_IDLE].acc;
    }
    return SCHEMES[mode].acc;
}

/* The UI holds one character, so one tree, like the pixel renderer's one
 * framebuffer. */
typedef struct {
    lv_obj_t *aura;
    lv_obj_t *rings[2];
    lv_obj_t *shadow;
    lv_obj_t *sparks[8];
    lv_obj_t *feet[2];
    lv_obj_t *arms[2];
    lv_obj_t *body;
    lv_obj_t *belly;
    lv_obj_t *rim;
    lv_obj_t *shine;
    lv_obj_t *face;
    lv_obj_t *face_shade;
    struct {
        lv_obj_t *bead;
        lv_obj_t *glint;
        lv_obj_t *happy;
        lv_obj_t *x[2];
        lv_obj_t *lid;
    } eyes[2];
    lv_obj_t *brows[2];
    lv_obj_t *blush[2];
    lv_obj_t *mouth_smile;
    lv_obj_t *mouth_o;
    lv_obj_t *mouth_o_tongue;
    lv_obj_t *mouth_hmm;
    lv_obj_t *mouth_talk;
    lv_obj_t *mouth_talk_tongue;
    lv_obj_t *mouth_grin;
    lv_obj_t *mouth_grin_tongue;
    lv_obj_t *mouth_flat;
    lv_obj_t *waves[2][3];
    lv_obj_t *dots[3];
    struct {
        lv_obj_t *lobes[2];
        lv_obj_t *point;
    } hearts[2];
    lv_obj_t *alert_bar;
    lv_obj_t *alert_dot;
} tree_t;

static tree_t s_t;

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float fracf(float v)
{
    return v - floorf(v);
}

static inline int iround(float v)
{
    return (int)floorf(v + 0.5f);
}

/* ---------------------------------------------------------------------------
 * Widget helpers
 * ------------------------------------------------------------------------- */

static lv_obj_t *mk_plain(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_clickable(o, false);
    lv_obj_set_scrollable(o, false);
    return o;
}

/* A filled circle (or ellipse, when w != h) centred at (cx, cy). */
static lv_obj_t *mk_disc(lv_obj_t *parent, uint32_t color, lv_opa_t opa)
{
    lv_obj_t *o = mk_plain(parent);
    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, opa, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    return o;
}

/* A filled rounded rectangle centred at (cx, cy). radius is in px. */
static lv_obj_t *mk_blob(lv_obj_t *parent, uint32_t color, lv_opa_t opa)
{
    lv_obj_t *o = mk_plain(parent);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, opa, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    return o;
}

/* A bare arc: no knob, caller sets angles, width and colours. */
static lv_obj_t *mk_arc(lv_obj_t *parent)
{
    lv_obj_t *o = lv_arc_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_clickable(o, false);
    lv_obj_set_scrollable(o, false);
    lv_obj_remove_style(o, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_rounded(o, true, LV_PART_INDICATOR);
    lv_arc_set_bg_angles(o, 0, 0);
    return o;
}

static void place(lv_obj_t *o, float cx, float cy, float w, float h)
{
    int iw = iround(w), ih = iround(h);
    if (iw < 1) {
        iw = 1;
    }
    if (ih < 1) {
        ih = 1;
    }
    lv_obj_set_size(o, iw, ih);
    lv_obj_set_pos(o, iround(cx - w / 2), iround(cy - h / 2));
}

static void show(lv_obj_t *o, bool on)
{
    if (on) {
        lv_obj_set_hidden(o, false);
    } else {
        lv_obj_set_hidden(o, true);
    }
}

/* ---------------------------------------------------------------------------
 * Idle behaviour: blinking and gaze. Mirrors the pixel avatar.
 * ------------------------------------------------------------------------- */

static uint32_t s_rng = 0x9e3779b9u;

static float frand(void)
{
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return (float)(s_rng & 0xffffff) / (float)0x1000000;
}

typedef struct {
    float next_blink;
    float blink_start;
    float next_gaze;
    float gx, gy;
    float tgx, tgy;
    float last_t;
} eyes_t;

static eyes_t s_eyes = { .next_blink = 1.5f, .blink_start = -10, .next_gaze = 1.0f };

/* Returns the blink curve: 0 = open, 1 = shut. Gaze lands in gx/gy, -1..1. */
static float eyes_update(const muse_pose_t *p, float dt, float *gx, float *gy)
{
    eyes_t *e = &s_eyes;

    if (p->t >= e->next_blink) {
        e->blink_start = p->t;
        e->next_blink = p->t + (frand() < 0.2f ? 0.28f : 2.2f + frand() * 3.0f);
    }
    if (p->t >= e->next_gaze) {
        e->next_gaze = p->t + 1.2f + frand() * 2.4f;
        if (frand() < 0.35f) {
            e->tgx = 0;
            e->tgy = 0;
        } else {
            e->tgx = frand() * 2 - 1;
            e->tgy = (frand() * 2 - 1) * 0.6f;
        }
    }

    float tgx = e->tgx, tgy = e->tgy;
    switch (p->mode) {
    case MUSE_MODE_LISTENING:
        tgx = 0;
        tgy = 0.1f;
        break;
    case MUSE_MODE_THINKING:
        tgx = 0.75f * sinf(p->mode_t * 1.3f) + 0.25f;
        tgy = -0.85f;
        break;
    case MUSE_MODE_SPEAKING:
        tgx *= 0.3f;
        tgy = 0;
        break;
    default:
        break;
    }
    float k = 1.0f - expf(-dt * 14.0f);
    e->gx += (tgx - e->gx) * k;
    e->gy += (tgy - e->gy) * k;
    *gx = e->gx;
    *gy = e->gy;

    float bt = (p->t - e->blink_start) / 0.16f;
    if (bt < 0 || bt > 1) {
        return 0;
    }
    return 1.0f - fabsf(bt * 2 - 1);
}

/* ---------------------------------------------------------------------------
 * Tree construction. Creation order is back to front.
 * ------------------------------------------------------------------------- */

static void build_background(lv_obj_t *root)
{
    s_t.aura = mk_disc(root, 0x9a6bff, LV_OPA_20);

    for (int k = 0; k < 2; k++) {
        s_t.rings[k] = mk_arc(root);
        show(s_t.rings[k], false);
    }

    s_t.shadow = mk_disc(root, C_SHADOW, LV_OPA_50);

    /* Half the sparkles orbit behind the body, half in front. */
    for (int i = 0; i < 4; i++) {
        s_t.sparks[i] = mk_disc(root, C_WHITE, LV_OPA_COVER);
    }
}

static void build_limbs(lv_obj_t *root)
{
    for (int i = 0; i < 2; i++) {
        s_t.feet[i] = mk_blob(root, C_BM, LV_OPA_COVER);
        lv_obj_set_style_radius(s_t.feet[i], LV_RADIUS_CIRCLE, 0);
    }
}

static void build_arms(lv_obj_t *root)
{
    /* In front of the body, like the pixel avatar's. */
    for (int i = 0; i < 2; i++) {
        s_t.arms[i] = mk_blob(root, C_BM, LV_OPA_COVER);
        lv_obj_set_style_radius(s_t.arms[i], LV_RADIUS_CIRCLE, 0);
    }
}

static void build_body(lv_obj_t *root)
{
    /* Crescent of state light: a tinted disc peeking from behind the body. */
    s_t.rim = mk_disc(root, 0x9a6bff, LV_OPA_70);
    s_t.body = mk_disc(root, C_BL, LV_OPA_COVER);
    /* Soft depth the stippled fur used to give: a darker belly low, a white
     * sheen up top. */
    s_t.belly = mk_disc(root, C_BD, LV_OPA_40);
    s_t.shine = mk_disc(root, C_WHITE, LV_OPA_30);

    s_t.face = mk_blob(root, C_SKIN, LV_OPA_COVER);
    s_t.face_shade = mk_blob(root, C_SKIND, LV_OPA_30);
}

static void build_eye(lv_obj_t *root, int i)
{
    s_t.eyes[i].bead = mk_disc(root, C_IRIS, LV_OPA_COVER);
    s_t.eyes[i].glint = mk_disc(root, C_SHINE, LV_OPA_COVER);
    /* Happy ^^: an arc capped at the top. */
    s_t.eyes[i].happy = mk_arc(root);
    lv_obj_set_style_arc_color(s_t.eyes[i].happy, lv_color_hex(C_IRIS), LV_PART_INDICATOR);
    lv_arc_set_start_angle(s_t.eyes[i].happy, 200);
    lv_arc_set_end_angle(s_t.eyes[i].happy, 340);
    show(s_t.eyes[i].happy, false);
    /* Error XX: two bars crossed. Rotation is set once, positions per frame. */
    for (int k = 0; k < 2; k++) {
        s_t.eyes[i].x[k] = mk_blob(root, C_IRIS, LV_OPA_COVER);
        lv_obj_set_style_radius(s_t.eyes[i].x[k], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_transform_rotation(s_t.eyes[i].x[k], k ? 450 : -450, 0);
        show(s_t.eyes[i].x[k], false);
    }
    /* Shut lids: a shallow arc. */
    s_t.eyes[i].lid = mk_arc(root);
    lv_obj_set_style_arc_color(s_t.eyes[i].lid, lv_color_hex(C_IRIS), LV_PART_INDICATOR);
    lv_arc_set_start_angle(s_t.eyes[i].lid, 20);
    lv_arc_set_end_angle(s_t.eyes[i].lid, 160);
    show(s_t.eyes[i].lid, false);
}

static void build_face(lv_obj_t *root)
{
    build_eye(root, 0);
    build_eye(root, 1);

    for (int i = 0; i < 2; i++) {
        s_t.brows[i] = mk_blob(root, C_BROW, LV_OPA_COVER);
        lv_obj_set_style_radius(s_t.brows[i], LV_RADIUS_CIRCLE, 0);
        show(s_t.brows[i], false);
        s_t.blush[i] = mk_disc(root, C_BLUSH, LV_OPA_60);
    }

    s_t.mouth_smile = mk_arc(root);
    lv_obj_set_style_arc_color(s_t.mouth_smile, lv_color_hex(C_MOUTH), LV_PART_INDICATOR);
    lv_arc_set_start_angle(s_t.mouth_smile, 20);
    lv_arc_set_end_angle(s_t.mouth_smile, 160);

    s_t.mouth_o = mk_arc(root);
    lv_obj_set_style_arc_color(s_t.mouth_o, lv_color_hex(C_MOUTH), LV_PART_INDICATOR);
    lv_arc_set_start_angle(s_t.mouth_o, 0);
    lv_arc_set_end_angle(s_t.mouth_o, 360);
    s_t.mouth_o_tongue = mk_disc(root, C_TONGUE, LV_OPA_COVER);

    s_t.mouth_hmm = mk_arc(root);
    lv_obj_set_style_arc_color(s_t.mouth_hmm, lv_color_hex(C_MOUTH), LV_PART_INDICATOR);
    lv_arc_set_start_angle(s_t.mouth_hmm, 300);
    lv_arc_set_end_angle(s_t.mouth_hmm, 60);

    s_t.mouth_talk = mk_blob(root, C_MOUTH, LV_OPA_COVER);
    s_t.mouth_talk_tongue = mk_blob(root, C_TONGUE, LV_OPA_COVER);
    s_t.mouth_grin = mk_blob(root, C_MOUTH, LV_OPA_COVER);
    s_t.mouth_grin_tongue = mk_blob(root, C_TONGUE, LV_OPA_COVER);
    s_t.mouth_flat = mk_blob(root, C_MOUTH, LV_OPA_COVER);
    lv_obj_set_style_radius(s_t.mouth_flat, LV_RADIUS_CIRCLE, 0);
}

static void build_foreground(lv_obj_t *root)
{
    for (int i = 4; i < 8; i++) {
        s_t.sparks[i] = mk_disc(root, C_WHITE, LV_OPA_COVER);
    }

    for (int side = 0; side < 2; side++) {
        for (int k = 0; k < 3; k++) {
            s_t.waves[side][k] = mk_arc(root);
            show(s_t.waves[side][k], false);
        }
    }

    for (int i = 0; i < 3; i++) {
        s_t.dots[i] = mk_disc(root, 0xa77dff, LV_OPA_COVER);
        show(s_t.dots[i], false);
    }

    for (int i = 0; i < 2; i++) {
        /* Flat under the root: an intermediate 1px anchor clipped its own
         * children no matter the overflow flag. */
        for (int k = 0; k < 2; k++) {
            s_t.hearts[i].lobes[k] = mk_disc(root, C_HEART, LV_OPA_COVER);
            show(s_t.hearts[i].lobes[k], false);
        }
        s_t.hearts[i].point = mk_blob(root, C_HEART, LV_OPA_COVER);
        lv_obj_set_style_transform_rotation(s_t.hearts[i].point, 450, 0);
        show(s_t.hearts[i].point, false);
    }

    s_t.alert_bar = mk_blob(root, 0xff5c5c, LV_OPA_COVER);
    lv_obj_set_style_radius(s_t.alert_bar, LV_RADIUS_CIRCLE, 0);
    s_t.alert_dot = mk_disc(root, 0xff5c5c, LV_OPA_COVER);
    show(s_t.alert_bar, false);
    show(s_t.alert_dot, false);
}

void muse_vector_build(lv_obj_t *root)
{
    memset(&s_t, 0, sizeof(s_t));
    lv_obj_set_scrollable(root, false);
    /* The aura and rings spill past the root; let them show. */
    lv_obj_set_overflow_visible(root, true);
    build_background(root);
    build_limbs(root);
    build_body(root);
    build_arms(root);
    build_face(root);
    build_foreground(root);
}

/* ---------------------------------------------------------------------------
 * Per-frame pose. Geometry is computed in 128 units across the root (two per
 * pixel-avatar cell) and scaled by SC; sizes below are in those units unless
 * noted.
 * ------------------------------------------------------------------------- */

typedef struct {
    float cx, cy, a, b, fx, fy, fa, fb;
    float bob, lean, hop;
} geo_t;

static void update_background(const muse_pose_t *p, const scheme_t *sc, const geo_t *g, float fade,
                              float boot, float sc_, int px)
{
    float aura_r = (58.0f + p->level * 8.0f + sinf(p->t * 1.5f) * 2.0f) * sc_;
    float aura_s = (0.75f * boot + p->level * 0.4f) * fade;
    lv_obj_set_style_bg_color(s_t.aura, lv_color_hex(sc->f[2]), 0);
    place(s_t.aura, g->cx * sc_, (g->cy - 6) * sc_, aura_r * 2, aura_r * 2);
    lv_obj_set_style_bg_opa(s_t.aura, (lv_opa_t)(clampf(aura_s, 0, 1) * 30), 0);

    bool rings = p->mode == MUSE_MODE_LISTENING || p->mode == MUSE_MODE_SPEAKING;
    float speed = p->mode == MUSE_MODE_LISTENING ? 0.9f : 0.6f;
    for (int k = 0; k < 2; k++) {
        show(s_t.rings[k], rings);
        if (!rings) {
            continue;
        }
        float ph = fracf(p->t * speed + k * 0.5f);
        float r = (40 + ph * 22) * sc_;
        float fade_r = (1 - ph) * (0.35f + p->level);
        lv_obj_set_style_arc_color(s_t.rings[k], lv_color_hex(fade_r > 0.6f ? sc->acc : sc->f[1]), 0);
        lv_obj_set_style_arc_width(s_t.rings[k], (int32_t)(px * 0.012f) + 1, LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(s_t.rings[k], (lv_opa_t)(clampf(fade_r, 0, 1) * 255), 0);
        lv_arc_set_start_angle(s_t.rings[k], 0);
        lv_arc_set_end_angle(s_t.rings[k], 360);
        place(s_t.rings[k], g->cx * sc_, (g->fy + 4) * sc_, r * 2, r * 2);
    }

    float hw = (26.0f - g->hop * 0.8f) * sc_;
    place(s_t.shadow, g->cx * sc_, 117.0f * sc_, hw * 2, 6 * sc_);
    lv_obj_set_style_bg_opa(s_t.shadow, (lv_opa_t)(50 * fade + 20), 0);

    float spk_speed = p->mode == MUSE_MODE_THINKING ? 2.8f : p->mode == MUSE_MODE_LISTENING ? 1.2f
                    : p->mode == MUSE_MODE_SPEAKING ? 1.5f : 0.6f;
    int spk_count = p->mode == MUSE_MODE_BOOT ? (int)(boot * 6) : (int)(6 * fade);
    int back = 0, fore = 4;
    for (int i = 0; i < 8; i++) {
        bool on = i < 6 && i < spk_count;
        /* Even orbiters stay behind the body, odd ones in front. */
        lv_obj_t *o = (i % 2 == 0) ? s_t.sparks[back++] : s_t.sparks[fore++];
        if (!on) {
            show(o, false);
            continue;
        }
        float a = p->t * spk_speed + i * TAU / 6;
        float s = sinf(a);
        float rr = (50.0f + 4.0f * sinf(i * 1.9f + p->t * 0.7f)) * sc_;
        float x = g->cx * sc_ + cosf(a) * rr;
        float y = (g->cy - 6) * sc_ + s * rr * 0.42f;
        float tw = 0.5f + 0.5f * sinf(p->t * 5.0f + i * 1.7f);
        bool front = i % 2 == 1;
        float d;
        uint32_t c;
        if (tw > 0.8f) {
            d = 5;
            c = front ? C_WHITE : sc->acc;
        } else if (tw > 0.45f) {
            d = 3;
            c = front ? sc->f[0] : sc->f[1];
        } else if (tw > 0.15f) {
            d = 2;
            c = front ? sc->acc : sc->f[2];
        } else {
            show(o, false);
            continue;
        }
        show(o, true);
        lv_obj_set_style_bg_color(o, lv_color_hex(c), 0);
        place(o, x, y, d * sc_, d * sc_);
    }
}

static void update_limbs(const muse_pose_t *p, const geo_t *g, float sc_)
{
    float base = g->cy + g->b;
    float happy = p->happy;
    float step = p->mode == MUSE_MODE_SPEAKING ? sinf(p->t * 5.0f) * 1.2f : 0.0f;
    float fyo[2] = { happy > 0 ? g->hop * 0.3f : step, happy > 0 ? g->hop * 0.3f : -step };
    for (int i = 0; i < 2; i++) {
        float fx = g->cx + (i ? 14.0f : -14.0f);
        place(s_t.feet[i], fx * sc_, (base - 1.0f + fyo[i]) * sc_, 17.6f * sc_, 10.4f * sc_);
    }

    /* Limb capsules don't rotate yet; positions alone carry the gesture. */
    float adx = g->a + 0.6f;
    float ay = g->cy + 8.0f;
    float ax[2] = { g->cx - adx, g->cx + adx };
    float ayy[2] = { ay, ay };
    switch (p->mode) {
    case MUSE_MODE_LISTENING:
        ax[0] += 2.0f;
        ax[1] -= 2.0f;
        ayy[0] = ayy[1] = g->fy + 10.0f;
        break;
    case MUSE_MODE_THINKING:
        ax[1] = g->cx + 15.0f;
        ayy[1] = g->fy + g->fb + 7.0f;
        break;
    case MUSE_MODE_OFF: {
        ax[1] += 2.0f;
        ayy[1] = g->cy - 8.0f;
        break;
    }
    case MUSE_MODE_SPEAKING:
        ayy[0] -= 2.0f;
        ayy[1] -= 2.0f;
        break;
    default: {
        if (happy > 0) {
            ax[0] -= 2.0f;
            ax[1] += 2.0f;
            ayy[0] = ayy[1] = g->cy - 8.0f;
        }
        break;
    }
    }
    for (int i = 0; i < 2; i++) {
        bool up = (p->mode == MUSE_MODE_OFF && i == 1) || (happy > 0 && p->mode != MUSE_MODE_ERROR);
        /* Raised arms read better upright; resting ones lean outward. */
        float w = up ? 11.6f : 20.8f;
        float h = up ? 20.8f : 11.6f;
        place(s_t.arms[i], ax[i] * sc_, ayy[i] * sc_, w * sc_, h * sc_);
    }
}

static void update_body(const scheme_t *sc, const geo_t *g, float sc_)
{
    float cx = g->cx * sc_, cy = g->cy * sc_;
    float w = 2 * g->a * sc_, h = 2 * g->b * sc_;
    place(s_t.body, cx, cy, w, h);

    float bw = w * 0.62f;
    place(s_t.belly, cx, cy + h * 0.24f, bw, bw * 0.72f);

    /* Crescent of state light: a tinted disc peeking from behind the body. */
    lv_obj_set_style_bg_color(s_t.rim, lv_color_hex(sc->f[1]), 0);
    lv_obj_set_style_bg_opa(s_t.rim, LV_OPA_70, 0);
    place(s_t.rim, cx + w * 0.045f, cy + h * 0.055f, w, h);

    float sw = w * 0.30f;
    place(s_t.shine, cx - w * 0.24f, cy - h * 0.28f, sw, sw * 0.62f);

    float fw = 2 * g->fa * sc_, fh = 2 * g->fb * sc_;
    place(s_t.face, g->fx * sc_, g->fy * sc_, fw, fh);
    lv_obj_set_style_radius(s_t.face, (int32_t)(fh * 0.30f), 0);
    /* The hood shades the top of the face. */
    place(s_t.face_shade, g->fx * sc_, (g->fy - g->fb * 0.78f) * sc_, fw * 0.9f, fh * 0.22f);
    lv_obj_set_style_radius(s_t.face_shade, (int32_t)(fh * 0.11f), 0);
}

typedef enum {
    EYES_BEAD,
    EYES_WIDE,
    EYES_HAPPY,
    EYES_X,
} eye_style_t;

typedef enum {
    MOUTH_SMILE,
    MOUTH_O,
    MOUTH_HMM,
    MOUTH_TALK,
    MOUTH_GRIN,
    MOUTH_FLAT,
} mouth_t;

static void update_eye(int i, float ex, float ey, float openness, eye_style_t style, float sc_)
{
    bool bead = style == EYES_BEAD || style == EYES_WIDE;
    show(s_t.eyes[i].bead, bead && openness >= 0.3f);
    show(s_t.eyes[i].glint, bead && openness >= 0.3f);
    show(s_t.eyes[i].happy, style == EYES_HAPPY);
    show(s_t.eyes[i].x[0], style == EYES_X);
    show(s_t.eyes[i].x[1], style == EYES_X);
    show(s_t.eyes[i].lid, bead && openness < 0.3f);

    float d = 8 * sc_;
    if (style == EYES_WIDE) {
        place(s_t.eyes[i].bead, ex, ey, d, d * 1.25f);
    } else if (bead) {
        /* Lids close from the top: the bead sinks as it shortens. */
        float h = d * (0.25f + 0.75f * openness);
        place(s_t.eyes[i].bead, ex, ey + (d - h) / 2, d, h);
    }
    if (bead && openness >= 0.3f) {
        float gd = 2.4f * sc_;
        float bx = ex - d * 0.16f, by = ey - d * 0.18f + (d - d * (0.25f + 0.75f * openness)) / 2;
        place(s_t.eyes[i].glint, bx, by, gd, gd);
    }
    if (style == EYES_HAPPY) {
        lv_obj_set_style_arc_width(s_t.eyes[i].happy, (int32_t)(1.8f * sc_) + 1, LV_PART_INDICATOR);
        place(s_t.eyes[i].happy, ex, ey + 1 * sc_, 9 * sc_, 9 * sc_);
    }
    if (style == EYES_X) {
        for (int k = 0; k < 2; k++) {
            float len = 8 * sc_, w = 2.2f * sc_;
            lv_obj_set_style_transform_pivot_x(s_t.eyes[i].x[k], (int32_t)(len / 2), 0);
            lv_obj_set_style_transform_pivot_y(s_t.eyes[i].x[k], (int32_t)(w / 2), 0);
            place(s_t.eyes[i].x[k], ex, ey, len, w);
        }
    }
    if (bead && openness < 0.3f) {
        lv_obj_set_style_arc_width(s_t.eyes[i].lid, (int32_t)(1.6f * sc_) + 1, LV_PART_INDICATOR);
        place(s_t.eyes[i].lid, ex, ey - 1 * sc_, 9 * sc_, 9 * sc_);
    }
}

static void update_face(const muse_pose_t *p, const geo_t *g, float sc_, float openness,
                        eye_style_t style, mouth_t mouth, float mouth_open, float gx, float gy)
{
    float eye_y = g->fy - 1.0f;
    float eye_dx = g->fa * 0.48f;
    float ex[2] = { g->fx - eye_dx + gx * 1.6f, g->fx + eye_dx + gx * 1.6f };
    float ey = eye_y + gy * 1.4f;
    update_eye(0, ex[0] * sc_, ey * sc_, openness, style, sc_);
    update_eye(1, ex[1] * sc_, ey * sc_, openness, style, sc_);

    float bl = g->fx - eye_dx, br = g->fx + eye_dx, by = eye_y - 8.0f;
    bool thinking = p->mode == MUSE_MODE_THINKING;
    bool listening = p->mode == MUSE_MODE_LISTENING;
    show(s_t.brows[0], thinking || listening);
    show(s_t.brows[1], thinking || listening);
    if (thinking || listening) {
        float w = 5 * sc_, h = 1.8f * sc_;
        /* Thinking raises the right brow; listening raises both. */
        place(s_t.brows[0], bl * sc_, (by + (thinking ? 2.0f : -2.0f)) * sc_, w, h);
        place(s_t.brows[1], br * sc_, (by - 2.0f) * sc_, w, h);
    }

    float blush = 0.55f + p->happy * 0.45f + (p->mode == MUSE_MODE_SPEAKING ? 0.15f : 0.0f);
    for (int i = 0; i < 2; i++) {
        float bx = g->fx + (i ? 1 : -1) * g->fa * 0.72f;
        place(s_t.blush[i], bx * sc_, (eye_y + 4) * sc_, 7 * sc_, 6 * sc_);
        lv_obj_set_style_bg_opa(s_t.blush[i], (lv_opa_t)(clampf(blush, 0, 1) * 150), 0);
    }

    float mx = g->fx * sc_, my = (eye_y + 6) * sc_;
    show(s_t.mouth_smile, mouth == MOUTH_SMILE);
    show(s_t.mouth_o, mouth == MOUTH_O);
    show(s_t.mouth_o_tongue, mouth == MOUTH_O);
    show(s_t.mouth_hmm, mouth == MOUTH_HMM);
    show(s_t.mouth_talk, mouth == MOUTH_TALK);
    show(s_t.mouth_talk_tongue, mouth == MOUTH_TALK);
    show(s_t.mouth_grin, mouth == MOUTH_GRIN);
    show(s_t.mouth_grin_tongue, mouth == MOUTH_GRIN);
    show(s_t.mouth_flat, mouth == MOUTH_FLAT);
    switch (mouth) {
    case MOUTH_SMILE:
        lv_obj_set_style_arc_width(s_t.mouth_smile, (int32_t)(1.8f * sc_) + 1, LV_PART_INDICATOR);
        place(s_t.mouth_smile, mx, my - 1 * sc_, 9 * sc_, 9 * sc_);
        break;
    case MOUTH_O:
        lv_obj_set_style_arc_width(s_t.mouth_o, (int32_t)(1.8f * sc_) + 1, LV_PART_INDICATOR);
        place(s_t.mouth_o, mx, my, 7 * sc_, 7 * sc_);
        place(s_t.mouth_o_tongue, mx, my + 1 * sc_, 3.4f * sc_, 3.4f * sc_);
        break;
    case MOUTH_HMM:
        lv_obj_set_style_arc_width(s_t.mouth_hmm, (int32_t)(1.8f * sc_) + 1, LV_PART_INDICATOR);
        place(s_t.mouth_hmm, mx + 1 * sc_, my, 6 * sc_, 6 * sc_);
        break;
    case MOUTH_TALK: {
        float h = (2 + iround(clampf(mouth_open, 0, 1) * 6.0f)) * sc_;
        float w = (h > 4 * sc_ ? 8 : 6) * sc_;
        place(s_t.mouth_talk, mx, my + h / 2, w, h);
        lv_obj_set_style_radius(s_t.mouth_talk, (int32_t)(h * 0.45f), 0);
        if (h >= 4 * sc_) {
            place(s_t.mouth_talk_tongue, mx, my + h * 0.78f, w * 0.5f, h * 0.3f);
            lv_obj_set_style_radius(s_t.mouth_talk_tongue, (int32_t)(h * 0.15f), 0);
        } else {
            show(s_t.mouth_talk_tongue, false);
        }
        break;
    }
    case MOUTH_GRIN:
        place(s_t.mouth_grin, mx, my + 2 * sc_, 10 * sc_, 6 * sc_);
        lv_obj_set_style_radius(s_t.mouth_grin, (int32_t)(3 * sc_), 0);
        place(s_t.mouth_grin_tongue, mx, my + 3.4f * sc_, 5 * sc_, 2.6f * sc_);
        lv_obj_set_style_radius(s_t.mouth_grin_tongue, (int32_t)(1.3f * sc_) + 1, 0);
        break;
    case MOUTH_FLAT:
        place(s_t.mouth_flat, mx, my + 2 * sc_, 5 * sc_, 2 * sc_);
        break;
    }
}

static void update_foreground(const muse_pose_t *p, const scheme_t *sc, const geo_t *g, float sc_)
{
    bool sounding = p->mode == MUSE_MODE_LISTENING || p->mode == MUSE_MODE_SPEAKING;
    int n = 1 + (int)(clampf(p->level, 0, 1) * 3.2f);
    if (n > 3) {
        n = 3;
    }
    for (int side = 0; side < 2; side++) {
        for (int k = 0; k < 3; k++) {
            bool on = sounding && k < n;
            show(s_t.waves[side][k], on);
            if (!on) {
                continue;
            }
            float rc = g->a + 10.0f + k * 6.0f;
            float r = rc * sc_;
            /* Short dashes either side of the head, like the pixel avatar's. */
            int half = (int)(atan2f(4.0f + 2 * k, rc) * 180 / 3.1416f);
            if (side == 0) {
                lv_arc_set_start_angle(s_t.waves[side][k], 180 - half);
                lv_arc_set_end_angle(s_t.waves[side][k], 180 + half);
            } else {
                lv_arc_set_start_angle(s_t.waves[side][k], 360 - half);
                lv_arc_set_end_angle(s_t.waves[side][k], half);
            }
            uint32_t c = k == 0 ? sc->acc : (k == 1 ? sc->f[1] : sc->f[2]);
            float flick = 0.5f + 0.5f * sinf(p->t * 12.0f - k * 1.4f);
            lv_obj_set_style_arc_color(s_t.waves[side][k], lv_color_hex(c), 0);
            lv_obj_set_style_arc_width(s_t.waves[side][k], (int32_t)(2 * sc_) + 1, LV_PART_INDICATOR);
            float opa = k == 0 ? 1.0f : 0.35f + flick * 0.65f;
            lv_obj_set_style_arc_opa(s_t.waves[side][k], (lv_opa_t)(opa * 255), 0);
            place(s_t.waves[side][k], g->cx * sc_, (g->fy + 4) * sc_, r * 2, r * 2);
        }
    }

    bool thinking = p->mode == MUSE_MODE_THINKING;
    float top = g->cy - g->b;
    if (thinking) {
        int active = (int)(fracf(p->t * 1.6f) * 3.0f);
        for (int i = 0; i < 3; i++) {
            float bx = g->cx + 28 + i * 8;
            float by = top + 4 - i * 6 - (i == active ? 2 : 0);
            lv_obj_set_style_bg_color(s_t.dots[i], lv_color_hex(i == active ? sc->f[0] : sc->acc), 0);
            place(s_t.dots[i], bx * sc_, by * sc_, 4 * sc_, 4 * sc_);
            show(s_t.dots[i], true);
        }
    } else {
        for (int i = 0; i < 3; i++) {
            show(s_t.dots[i], false);
        }
    }

    for (int i = 0; i < 2; i++) {
        float ph = fracf(p->t * 0.9f + i * 0.5f);
        bool on = p->happy > 0 && ph <= p->happy;
        show(s_t.hearts[i].lobes[0], on);
        show(s_t.hearts[i].lobes[1], on);
        show(s_t.hearts[i].point, on);
        if (!on) {
            continue;
        }
        float hx = g->cx + (i ? 26 : -36) + sinf(ph * TAU + i) * 4;
        float hy = top + 2 - ph * 20;
        float lobe = 4.6f * sc_;
        place(s_t.hearts[i].lobes[0], (hx - 2.2f) * sc_, (hy - 2.4f) * sc_, lobe, lobe);
        place(s_t.hearts[i].lobes[1], (hx + 2.2f) * sc_, (hy - 2.4f) * sc_, lobe, lobe);
        float pw = 5.6f * sc_;
        place(s_t.hearts[i].point, hx * sc_, (hy + 1.2f) * sc_, pw, pw);
        lv_obj_set_style_transform_pivot_x(s_t.hearts[i].point, (int32_t)(pw / 2), 0);
        lv_obj_set_style_transform_pivot_y(s_t.hearts[i].point, (int32_t)(pw / 2), 0);
        lv_obj_set_style_radius(s_t.hearts[i].point, (int32_t)(1.2f * sc_) + 1, 0);
    }

    bool error = p->mode == MUSE_MODE_ERROR;
    show(s_t.alert_bar, error);
    show(s_t.alert_dot, error);
    if (error) {
        float ax = (g->cx + 36) * sc_, ay = (top - 2) * sc_;
        lv_obj_set_style_bg_color(s_t.alert_bar, lv_color_hex(sc->acc), 0);
        lv_obj_set_style_bg_color(s_t.alert_dot, lv_color_hex(sc->acc), 0);
        place(s_t.alert_bar, ax, ay + 4 * sc_, 3 * sc_, 8 * sc_);
        place(s_t.alert_dot, ax, ay + 11 * sc_, 3 * sc_, 3 * sc_);
    }
}

void muse_vector_update(lv_obj_t *root, const muse_pose_t *p, int px)
{
    (void)root;
    static float s_last_t = -1;
    float dt = s_last_t > 0 ? clampf(p->t - s_last_t, 0, 0.2f) : 0.04f;
    s_last_t = p->t;

    muse_mode_t mode = p->mode;
    if ((unsigned)mode >= MUSE_MODE_COUNT) {
        mode = MUSE_MODE_IDLE;
    }
    const scheme_t *sc = &SCHEMES[mode];
    float sc_ = px / 128.0f;
    float t = p->t;
    float happy = p->happy;
    float level = p->level;

    float gx, gy;
    float blink = eyes_update(p, dt, &gx, &gy);

    /* Body motion mirrors the pixel avatar. */
    float bob, lean = 0, hop = 0;
    switch (mode) {
    case MUSE_MODE_LISTENING:
        bob = sinf(t * 3.0f) * 1.2f;
        break;
    case MUSE_MODE_THINKING:
        bob = sinf(t * 2.4f) * 1.6f;
        lean = sinf(t * 1.3f) * 2.4f;
        break;
    case MUSE_MODE_SPEAKING:
        bob = sinf(t * 5.0f) * 1.2f - level * 3.0f;
        break;
    case MUSE_MODE_ERROR:
        bob = 2.0f;
        lean = sinf(t * 18.0f) * (p->mode_t < 0.6f ? 2.0f : 0.0f);
        break;
    default:
        bob = sinf(t * 1.8f) * 2.0f;
        break;
    }
    if (happy > 0) {
        hop = fabsf(sinf(t * 9.0f)) * 6.0f * happy;
    }

    float boot = mode == MUSE_MODE_BOOT ? clampf(p->mode_t / 1.4f, 0, 1) : 1.0f;
    float pop = mode == MUSE_MODE_BOOT ? clampf(p->mode_t / 0.6f, 0, 1) : 1.0f;
    float squash = 1.0f - (1.0f - pop) * 0.35f + sinf(pop * 3.1416f) * 0.06f;
    float fade = mode == MUSE_MODE_OFF ? clampf(1.0f - p->mode_t / 1.3f, 0, 1) : 1.0f;

    float breathe = sinf(t * 2.0f + 1.0f) * 0.03f;
    geo_t g;
    g.a = 32.0f * (1 + breathe) * (2.0f - squash) + level * 1.6f;
    g.b = 46.0f * (1 - breathe) * squash;
    g.cx = 64.0f + lean;
    g.cy = 113.0f - g.b + bob * 0.5f - hop;
    g.fa = g.a * 0.66f;
    g.fb = 14.8f * squash;
    g.fx = g.cx + lean * 0.3f;
    g.fy = g.cy - g.b * 0.30f + bob * 0.3f;
    g.bob = bob;
    g.lean = lean;
    g.hop = hop;

    eye_style_t style = EYES_BEAD;
    float open = 1.0f - blink;
    mouth_t mouth = MOUTH_SMILE;
    float mouth_open = 0;
    switch (mode) {
    case MUSE_MODE_BOOT:
        open = p->mode_t < 0.9f ? 0.0f : clampf((p->mode_t - 0.9f) / 0.3f, 0, 1);
        break;
    case MUSE_MODE_LISTENING:
        style = EYES_WIDE;
        mouth = MOUTH_O;
        break;
    case MUSE_MODE_THINKING:
        open *= 0.85f;
        mouth = MOUTH_HMM;
        break;
    case MUSE_MODE_SPEAKING:
        mouth = MOUTH_TALK;
        mouth_open = level * 1.3f + 0.1f * (0.5f + 0.5f * sinf(t * 22.0f));
        break;
    case MUSE_MODE_ERROR:
        style = EYES_X;
        mouth = MOUTH_FLAT;
        break;
    case MUSE_MODE_OFF:
        open = clampf((1.0f - p->mode_t / 1.0f) * 1.5f, 0, 1);
        mouth = MOUTH_SMILE;
        break;
    default:
        break;
    }
    if (happy > 0.2f && mode != MUSE_MODE_ERROR) {
        style = EYES_HAPPY;
        mouth = MOUTH_GRIN;
    }

    update_background(p, sc, &g, fade, boot, sc_, px);
    update_limbs(p, &g, sc_);
    update_body(sc, &g, sc_);
    update_face(p, &g, sc_, open, style, mouth, mouth_open, gx, gy);
    update_foreground(p, sc, &g, sc_);
}
