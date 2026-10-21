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
 * The assistant orb (P4 rules R3, R5, R8): A8 sprites baked once per size, composited live with a recolour.
 *
 * Layers, back to front: the body (clear glass: 38 % of a cool, dark tint over the backdrop in the middle, rising to
 * 83 % over the outer ~12 % of the radius, the sprite drawn at the look's body opacity; the same in every state but
 * OFF, denser dark glass: 42 % to 92 % of a darker tint) with a faint violet inner glow along the rim (none in OFF), the
 * glass lip (white, one Fresnel lip brightest towards the top-left light) and the highlight (white, a crescent along
 * the rim towards the light), no ribbon ink reaching either, all the same in every active state so a state change does
 * not redraw them; the halo outside the rim (state tint; none in OFF), the ribbon, and over it the poke sparkle
 * (white).
 * Rings are cut into tiles cropped to their ink, so a redraw blends only the tiles it touches. Soft edges are analytic
 * profiles evaluated once at bake time (no blur pass, no radial gradient). Each set's sprites are packed into one block
 * (its arena), and every orb allocation goes through cache_psram_alloc (orb_alloc: PSRAM on the device).
 *
 * The ribbon is a band of variable width along a figure 8 (a lemniscate, geo_t), baked per size from a distance field,
 * so its outline is one continuous anti-aliased curve by construction (no stamps, nothing to bead). The bake rasterises
 * the band as quads across it (tri_fill: each pixel gets its place t along the figure and its distance outside the band
 * edge, per half of the figure, so the two strands at the crossing stay apart), then shades every pixel at its exact
 * distance s from the centre line as a soft tube lit from the top left (rib_rows, rib_shade) and splits the picture
 * into A8 layers that the frame recolours with the state palette:
 *  - glow: a soft fringe outside the band, a tight gaussian over a wide faint one (the state glow colour; it swells with
 *    the level while listening),
 *  - deep: the band's coverage (the deep tone: outline and underside),
 *  - mid: the lit part of the tube (the saturated core colour, cobalt in IDLE),
 *  - ends: the same towards the loop ends (the tip colour, magenta in IDLE),
 *  - light: the white core (a Blinn highlight of the tube, offset towards the light, less at the tips), cut along the
 *    figure into knot tiles: tile k holds the core under a window around knot t_k. A frame draws each tile at the light
 *    level of its knot, so the front-facing half of the twist and the one specular sweep travel along the band
 *    continuously (piecewise linear between knots, no phase steps) while every sprite stays static.
 * The 256 px set's ribbon is not shaded but resampled from the 320 px set's (rs_step: its layers and knot tiles,
 * area-filtered by a tent; the same knots) when both are baked, which costs about three quarters of shading it.
 * The figure is fixed per look family: the ribbon (IDLE, LISTENING, SPEAKING, ERROR, OFF; Bernoulli-like, so the inside
 * of its bends folds over little) with a frozen half twist (the front strand turns edge on where it crosses, 0.72 x the
 * loops, over the back strand at its widest), and THINKING's wider figure with a thin band, whose loop holes stay open
 * (>= 0.12 D). The front
 * strand passes over the back one at the crossing (the back strand is shaded under its edge and fogged towards the
 * glass); where the inside of a tight bend folds over itself the two stretches blend. Motion: the light travels at the
 * state's speed, the level drives the ribbon glow and light (LISTENING) or the ribbon strength (SPEAKING), ERROR shakes
 * the ribbon sideways, a poke flashes the light and lifts the orb (up to HOP_PX); a change to or from THINKING fades
 * through, one figure at a time. Nothing is rotated or scaled.
 *
 * orb_tick() redraws at most at the set's ribbon rate (while a spring runs, at the spring rate) and invalidates the box of
 * the ribbon sprites that changed; a shell change (state lerp, crossfade, hop) redraws the whole orb. One orb from
 * COMP_BASE_PX up owns the comp buffer (comp_t, below): it holds a snapshot of the backdrop with the body, inner glow,
 * lip and highlight over it (the base), so a frame copies it opaque and blends only the halo and the ribbon; a size
 * crossfade with a set from COMP_SLICE_PX up, and a body lerp (to or from OFF) at such a set, composite each frame in
 * the same buffer over COMP_SLICES or COMP_SLICES_BODY ticks, so no tick redraws a whole large orb.
 */
#include "orb.h"
#include "cache.h"
#include "motion.h"
#include "pace_api.h"
#include <math.h>
#include <stddef.h>
#include <string.h>

#if UI_ORB

#define HALO         0.075f   /* halo width outside the rim, x D (part of the glow sprite) */
#define LIGHT_X      -0.53f   /* light direction in the image (top-left, normalised) */
#define LIGHT_Y      -0.85f
#define LIGHT_Z      1.05f    /* and towards the viewer (orb_init normalises the 3D light) */
#define DEEP_RGB     0x0a0b2e /* the tube's underside */
#define RIM_DEEP     0.42f    /* the deep layer mixes the core colour this far towards DEEP_RGB */
#define LUM_LIFT     0.10f    /* the mid and ends layers mix this far towards white (the light everywhere) */
#define END_LIFT     0.06f
#define M_MIN        0.30f    /* the mid layer on the underside (the deep tone shows), 1 where the tube faces the light */
#define BACK_FOG     0.30f    /* the back strand at the crossing is this much more transparent (seen through the body) */
#define SHADOW       0.55f    /* the front strand's edge darkens the back strand this much */
#define SHADOW_D     0.035f   /* over this distance from the edge, x D */
#define END_KEEP     0.65f    /* the core is this much weaker at the loop ends (the tips stay saturated) */
#define LIGHT_PEAK   1.00f    /* the core's baked peak */
#define FRONT_LIFT   0.70f    /* light level of a knot on the front-facing half of the twist, most face on, */
#define SPEC         0.55f    /* and this much more in the specular sweep */
#define FADE_FROM    0.30f    /* between figures (to or from THINKING) the old one fades out from here of the state */
#define FADE_TO      0.85f    /* lerp and the new one in up to here (the shell's lerp ends where the fade starts) */
#define TWIST_START  2.75f    /* a new orb's twist: the light starts on the back strand and reaches the front one */
#define SPEC_AT      0.85f    /* where along the twist (t + twist, rad) the sweep sits; its window cos(t + twist -
                                 SPEC_AT) ^ 4 (half width ~0.59 rad) is one smooth sweep per twist */
#define KNOT_X0      0.72f    /* knot tiles overlap in pairs (linear windows): sized so two tiles at this light level
                                 blend to the level (knot_w) */
#define GLOW_PEAK    0.36f    /* the ribbon glow at the band edge, falling off as a gaussian of GLOW_S x D, */
#define GLOW_S       0.0105f
#define GLOW_WIDE    0.13f    /* over a wide faint one of GLOW_WS x D that softens the band's edge (a bloom) */
#define GLOW_WS      0.025f
#define GLOW_EXT     0.050f   /* the ribbon's ink ends this far outside the band, x D (glow included) */
#define EDGE_PX      0.75f    /* the band's anti-aliased edge: coverage rises over +-this many px around the edge */
#define MERGE_T      1.0f     /* two strands closer than this along the figure (rad) are one band (the loop ends) */
#define FOLD_T       2600     /* two stretches of one half farther apart than this (x 2 pi / 65536) fold over each
                                 other on the inside of a tight bend (tri_fill) */
#define FOLD_D       0.035f   /* where they do, the shading blends over +-this x D of edge distance (rib_rows) */
#define HL_R         0.83f    /* the glass highlight: a crescent along the rim at this radius, x r (0.17 r inside the */
#define HL_ANG       -2.25f   /* edge, just inside the lip), centred towards the top-left light (rad, image y down), */
#define HL_LEN       0.45f    /* its half length along the rim (rad) and half width across it (x r); its square */
#define HL_W         0.055f   /* (ITEM_HL) is centred on (HL_X, HL_Y), well clear of the ribbon */
#define HL_X         -0.521f  /* HL_R (cos, sin) HL_ANG */
#define HL_Y         -0.646f
#define HOLE_N       9        /* loop hole centres tried on a loop's axis (geo_measure): HOLE_X0 + i HOLE_DX, x the */
#define HOLE_X0      0.30f    /* figure's half width; the best one counts (closer to the inscribed circle) */
#define HOLE_DX      0.05f
#define BODY_IN      0.42f    /* body sprite opacity in the middle (look_t.body_opa scales it: 38 % active, 42 % OFF) */
#define BODY_RIM     0.92f    /* and at the rim (83 % active, 92 % OFF) */
#define BODY_FROM    0.86f    /* the rise starts here, x r (the outer ~12 %) */
#define HOP_PX       176      /* up to this size orb_poke() also lifts the whole orb (a full redraw) */
#define LUT_N        2048
#define GT_BITS      10       /* figure table: 2 ^ GT_BITS entries (geo_table) */
#define GT_N         (1 << GT_BITS)
#define LIGHT_AVG    32       /* entries either side whose normals the light averages (0.2 rad, geo_table) */
#define BAKE_PX      16384    /* scratch pixels per bake step at most (a band of rows, or one ring tile kept) */
#define RIB_PX       8000     /* field pixels shaded per bake step at most */
#define RIB_STRIDE   8        /* the field is rasterised as quads across the band, one per RIB_STRIDE table entries */
#define RIB_OVER     56       /* each half of the figure runs this many entries (0.34 rad) past its loop ends */
#define RIB_QUADS    26       /* quads per bake step */
#define GLOW_LUT     64
#define ENDS_FROM    0.55f    /* the tip colour rises from this |cos t| to the loop ends */
#define RING_G       8        /* a ring is cut into up to RING_G x RING_G tiles (fewer on small sets), each cropped */
#define RIB_G        4        /* a ribbon layer into up to RIB_G x RIB_G (d / 80 per side) */
#define KNOTS_MAX    32
#define KNOT_STEP    4        /* knot tiles per bake step */
#define RS_TAPS      3        /* a derived set's resample: tent taps per axis (scale >= RS_MIN_K: 3 pixels in reach) */
#define RS_MIN_K     0.667f
#define RS_PAD       3        /* zero border around a knot tile composed for the resample (taps stay inside) */
#define RS_RUNS      8        /* runs of ink kept per row of the pass between (more are joined) */
#define RS_PX        16000    /* resampled values per bake step at most */
#define BLIT_MAX     384      /* ribbon sprites of two sets and two geometries at most (~2 x 2 x 68) */
#define PACK_CHUNK   65536    /* the bake packs sprites into chunks of this size, then cuts the set's arena */
#define PACK_CHUNKS  48
#define COMP_BASE_PX 96       /* from this size the comp owner draws over its base (all sizes: the 96 px Home header orb
                                 copies one too, a third cheaper per frame than drawing directly) */
#define COMP_SLICE_PX 256     /* a crossfade with a set this large is composited in slices */
#define COMP_SLICES  4        /* ticks per sliced frame of a crossfade (two shells) */
#define COMP_SLICES_BODY 2    /* of a body lerp at one set (one shell, all of it redrawn) */
#define BASE_STEPS   2        /* ticks per base snapshot */
#define BASE_STILL   2        /* a base is started once the orb has not moved for this many updates */
#define COMP_IDLE_MS 300      /* an owner not ticked this long (paused, page parked) lets another orb take the buffer */
#define TICK_MAX_MS  100      /* a longer gap (host paused) does not jump the motion */
#define READ_TTL     6        /* a hidden orb builds frames (not drawn) for this many updates after an orb_dabs() */
#define ORB_ERROR_MS 1600
#define ALLOC_HDR    16       /* orb_alloc's header before the block: its total size and offset */
#define ORB_ALIGN    (LV_DRAW_BUF_ALIGN > 16 ? LV_DRAW_BUF_ALIGN : 16)   /* orb_alloc blocks (sprite arenas, the comp */
#define ALLOC_OVER   (ALLOC_HDR + ORB_ALIGN)                             /* buffer) start at this alignment */
#define TWO_PI       6.2831853f

enum { GEO_RIBBON, GEO_THINK, GEO_COUNT };
enum { RL_GLOW, RL_DEEP, RL_MID, RL_ENDS, RL_COUNT };
enum { RIB_FIELD, RIB_LAYERS, RIB_LIGHTS, RIB_ITEMS };    /* bake items per geometry */
enum { ITEM_BODY, ITEM_INNER, ITEM_GLOW, ITEM_FRONT, ITEM_GLINT, ITEM_HL, ITEM_RIB,
       ITEM_COUNT = ITEM_RIB + GEO_COUNT * RIB_ITEMS };
/* blit_t.k: K_LAYER + (geometry x RL_COUNT + layer) x RIB_G^2 + tile, or K_LIGHT + geometry x KNOTS_MAX + knot */
enum { K_LAYER = 0, K_LIGHT = GEO_COUNT * RL_COUNT * RIB_G * RIB_G };
enum { DRAW_BODY = 1, DRAW_GLOW = 2, DRAW_RIBBON = 4, DRAW_FRONT = 8, DRAW_BASE = 16,
       DRAW_ALL = DRAW_BODY | DRAW_GLOW | DRAW_RIBBON | DRAW_FRONT };

typedef struct {
    lv_draw_buf_t buf;     /* A8 header into the set's arena, cropped to its non-zero pixels (data NULL: empty) */
    int16_t x, y;          /* top-left relative to the sphere centre */
} sprite_t;

/* A ring cut into tiles cropped to their ink, so a redraw blends only the tiles it touches, and few empty pixels. */
typedef struct {
    sprite_t * tile;    /* [n] (g x g), in the set's header block */
    int32_t n;
} ring_t;

/* One geometry's ribbon at one size: the static layers (tiles cropped to their ink) and the light's knot tiles. */
typedef struct {
    sprite_t * layer[RL_COUNT];   /* [rg x rg] each, in the set's header block */
    sprite_t * light;             /* [knots] */
} ribbon_t;

typedef struct {
    int32_t d;
    int32_t g;          /* ring tiles per side, ~40 px each (2 at 96 px), so a redraw skips the empty middle */
    int32_t rg;         /* ribbon layer tiles per side */
    int32_t knots;      /* light knots along the figure */
    bool baked;
    uint8_t * arena;    /* every sprite's pixels (orb_alloc) */
    size_t arena_size;
    ring_t body;        /* body colour: the clear disk, denser towards the rim (from 3 x 3 tiles no middle tiles) */
    sprite_t flat;      /* from 3 x 3 tiles: one middle tile (flat BODY_IN, the largest size), drawn at every middle
                           tile's place (draw_body) */
    ring_t inner;       /* INNER_RGB: the faint inner glow along the rim (drawn with the body, so it is in the base) */
    ring_t glow;        /* glow colour: the halo outside the rim */
    ring_t front;       /* white: the glass lip (drawn with the body, so it is in the base: no ribbon ink reaches it) */
    sprite_t hl;        /* white: the highlight on the rim (drawn with the body, so it is in the base) */
    sprite_t glint;     /* white: poke sparkle */
    ribbon_t rib[GEO_COUNT];
    int32_t hdrs;       /* sprite headers in hdr: the rings' tiles, then per geometry its layers' and knot tiles */
    sprite_t * hdr;     /* sized from g, rg and knots, in the structure's block (set_new) */
} orb_set_t;

/* A figure (x D): the lemniscate x = amp cos t / q, y = amp fig_y sin t cos t / q, q = 1 + round sin^2 t (round 0:
 * Gerono's, 1: Bernoulli's, whose bends are gentler: the band's inside folds over itself less) turned by tilt, its band
 * half width w (edge + (1 - edge) cos^2((t + twist) / 2)) (0.93 + 0.07 z), z = -sin t (the half t in [pi, 2 pi] is in
 * front at the crossing). */
typedef struct {
    float amp, fig_y, round, w, edge, tilt, twist;
    float glow;   /* the glow's width, x GLOW_S (and its extent x GLOW_EXT) */
} geo_t;

static const geo_t geos[GEO_COUNT] = {
    [GEO_RIBBON] = { 0.310f, 1.25f, 1.0f, 0.106f, 0.50f, -0.20f, 4.712f, 1.0f },  /* edge on (0.72 x the loops) where
                                                                                     the front strand crosses, widest
                                                                                     on the back strand under it */
    [GEO_THINK] = { 0.355f, 1.36f, 0.0f, 0.031f, 0.72f, -0.45f, 1.97f, 0.7f },     /* a thin band: a narrower glow */
};

typedef struct {
    uint32_t rgb[3];   /* ribbon: [0] loop ends (the ends layer), [1] crossing (the core: mid and deep layers), [2]
                          between (orb_info; the layers mix [1] into [0]) */
    uint32_t glow;     /* inner glow, halo and the ribbon's glow */
    uint32_t body;     /* the clear body's tint: one cool tint in every state but OFF (dark glass) */
    float speed;       /* the light travelling along the band, rad/s */
    float ribbon;      /* ribbon strength (below 1 every layer fades) */
    float level_opa;   /* ribbon strength added at level 1 (SPEAKING pulse) */
    float rglow;       /* the ribbon glow's opacity */
    float level_glow;  /* added at level 1 (LISTENING: the ribbon swells with the voice) */
    float light;       /* light level of the white core */
    float level_light; /* added at level 1 */
    float glow_opa;    /* inner glow and halo opacity (OFF: none) */
    float front_opa;   /* glass lip and highlight opacity (OFF dims them) */
    float body_opa;    /* body sprite opacity (OFF: denser dark glass) */
    uint8_t geo;       /* GEO_RIBBON or GEO_THINK */
} look_t;

/* No implicit padding: frames are compared bytewise (frame_same) and copied with lv_memcpy (frame_copy). */
typedef struct {
    int8_t set;        /* baked set */
    lv_opa_t opa;
    uint16_t k;        /* K_LAYER + ..., K_LIGHT + ... */
    lv_color_t color;
    uint8_t pad;
    lv_area_t area;    /* relative to the sphere centre */
} blit_t;

/* What one draw shows. Compared bytewise between ticks up to the last blit (the header zeroed, every blit written). */
typedef struct {
    int8_t set[2];        /* baked sets: [0] alone or the smaller, [1] the larger fading (-1 = none) */
    lv_opa_t weight[2];
    uint8_t baked;        /* bit per set index drawn and baked: the first frame after its bake redraws the whole orb */
    lv_color_t body, glow;
    lv_opa_t glow_opa, front_opa;
    uint8_t state;        /* orb_state_t when it was built (orb_info) */
    lv_opa_t body_opa;    /* the body sprite's opacity */
    uint8_t pad;
    int32_t hop;          /* y offset of the whole orb (poke) */
    lv_opa_t glint;       /* the fields from here on change only the ribbon boxes and the glint */
    lv_opa_t ribbon_opa;
    uint16_t n;
    uint8_t geo;          /* the geometry drawn strongest (orb_dabs) */
    uint8_t chain_set;    /* the set it is drawn at (orb_dabs) */
    int16_t box_max;      /* farthest blit box edge from the centre, px */
    lv_area_t box;        /* bounding box of the blits (relative to the sphere centre; empty: x2 < x1) */
    float reach;          /* farthest ribbon ink, x D */
    float hole;           /* smallest loop hole radius, x D */
    uint32_t rgb[3];      /* the palette drawn */
    blit_t blit[BLIT_MAX];     /* in draw order */
} frame_t;

_Static_assert(sizeof(lv_color_t) == 3 && sizeof(blit_t) == 24 && offsetof(blit_t, area) == 8, "blit_t has padding");
_Static_assert(offsetof(frame_t, glint) == 20 && offsetof(frame_t, blit) == 64 &&
               sizeof(frame_t) == 64 + BLIT_MAX * sizeof(blit_t), "frame_t padding");

struct orb_t {
    lv_obj_t * obj;
    orb_state_t state;
    orb_state_t back_to;  /* where ERROR returns */
    look_t from;          /* the look when the last state change started */
    int32_t blend;        /* 0..1000 from `from` to the state's look (SPRING_ORB) */
    int32_t px;           /* target diameter (a baked one) */
    int32_t size;         /* animated diameter (SPRING_ORB_SIZE) */
    int32_t poke;         /* 0..1000 (SPRING_ORB_POKE), 1000 at rest */
    int32_t ext;
    float level_target;
    float level;
    float twist;          /* rad, 0 .. 2 pi */
    uint32_t error_ms;
    uint32_t due_ms;      /* elapsed time not shown yet (ribbon rate) */
    bool dirty;           /* a setter changed something: the next orb_tick() builds a frame */
    bool drew_base;       /* the last draw copied the base */
    uint8_t still;        /* updates since the sphere centre last moved (a moving orb draws directly: no base) */
    uint8_t read_ttl;     /* updates a hidden orb still builds frames for after the last orb_dabs() (READ_TTL) */
    int32_t cx, cy;       /* the sphere centre at the last update */
    uint32_t blits;       /* ribbon sprites drawn by the last direct or base draw */
    frame_t frame;        /* shown */
    frame_t next;         /* update() scratch */
};

/* The comp buffer: an opaque buffer in the display format, the square around the largest set's sphere, owned by one orb
 * at a time (the first that needs it; released when the owner is deleted, hidden, off the active screen or below
 * COMP_BASE_PX, and taken over by another orb once the owner has not been ticked for COMP_IDLE_MS, e.g. paused or on a
 * parked page, or by a larger orb at once). It holds the square around the owner's (larger) sphere, its box: either
 *  - the base: the screen under the orb's box (cache_render of the screen, the owner drawing only its body, inner
 *    glow and lip), rendered in BASE_STEPS row bands over as many ticks; a frame that needs it is drawn the tick after
 *    (update). Frames then copy it under the halo, ribbon and highlight (the cover check stops LVGL drawing the
 *    backdrop there). It stays valid while the set, the centre, the body, the glow and front opacities do; a state
 *    change between active states (halo and ribbon only) keeps it. Anything else on the screen inside the box ends up
 *    in the snapshot under the ribbon (orbs above the owner are left out; orb.h asks the host to keep the sphere
 *    square clear, as the assistant screen does); orb_backdrop_changed() renews it.
 *  - a sliced frame: during a crossfade with a set from COMP_SLICE_PX up, or a body lerp at such a set (and for the
 *    settled frame after either), each frame is composited (the screen, the owner drawing all of it) in COMP_SLICES
 *    (body lerp: COMP_SLICES_BODY) row bands over as many ticks, then shown at once as an opaque copy, the halo outside
 *    the square drawn directly. It is drawn only while the sphere centre is where it was composited (frame_fits).
 * While either is half done the display keeps what it shows; an unrelated redraw of the orb meanwhile draws it
 * directly. */
typedef enum { COMP_NONE, COMP_BASE, COMP_FRAME } comp_kind_t;

typedef struct {
    lv_draw_buf_t * buf;     /* &hdr once allocated (NULL: none, every orb draws directly) */
    lv_draw_buf_t hdr;       /* over mem (orb_alloc: no draw buffer header on the heap) */
    uint8_t * mem;
    size_t bytes;
    int32_t side;            /* buffer side, px */
    orb_t * owner;
    uint32_t tick_ms;        /* lv_tick of the owner's last update */
    comp_kind_t kind;        /* what the buffer holds (or is being rendered) for the owner */
    bool ok;                 /* complete */
    int32_t step;            /* row bands of the content being rendered done (0: none in progress) */
    lv_area_t box;           /* absolute area held (frame's sphere square); buffer pixel (0, 0) is at its top-left */
    int32_t slices;          /* row bands of the sliced frame (COMP_SLICES, or COMP_SLICES_BODY) */
    int32_t cut[COMP_SLICES + 1];   /* its row bands (rows from the box top), by estimated work */
    int32_t * rows;          /* [side + 1]: comp_cuts() scratch */
    int32_t cx, cy;          /* the sphere centre it was rendered around (base: without the hop) */
    int8_t set;              /* base: the set of the body drawn */
    lv_color_t body;         /* base: the body colour drawn */
    lv_opa_t glow_opa;       /* base: the inner glow's opacity drawn */
    lv_opa_t front_opa;      /* base: the glass lip's opacity drawn */
    lv_opa_t body_opa;       /* base: the body's opacity drawn */
    bool rendering;          /* cache_render() is drawing the owner into the buffer */
    bool bypass;             /* orb_comp_bypass(): the owner draws directly */
    frame_t pending;         /* the sliced frame being composited */
} comp_t;

static const int32_t sizes[ORB_SIZES] = { 96, 128, 176, 256, 320 };
static const uint16_t ribbon_ms[ORB_SIZES] = { 100, 66, 33, 40, 40 };   /* 10, 15, 30, 25, 25 Hz */
static const uint16_t spring_ms[ORB_SIZES] = { 33, 33, 33, 40, 40 };    /* while a spring runs */
static const uint8_t knots_of[ORB_SIZES] = { 16, 20, 24, 32, 32 };      /* light knots: ~10-20 px of figure apart */
/* The set whose ribbon is resampled into this one, baked first (the same knots): 256 px from 320 px. */
static const int8_t derive_of[ORB_SIZES] = { -1, -1, -1, 4, -1 };
static const int8_t bake_order[ORB_SIZES] = { 2, 1, 0, 4, 3 };
static const char * const bake_names[ORB_SIZES] = { "orb 96 px", "orb 128 px", "orb 176 px", "orb 256 px",
                                                    "orb 320 px" };

#define BODY_RGB     0x0f1428   /* the active body tint, cool and dark: the backdrop shows through (OFF: dark glass) */
#define BODY_OPA     0.90f      /* the active body's sprite opacity (OFF 1) */
#define INNER_RGB    0x8a6cff   /* the faint inner glow along the rim: violet in every state (glow_opa: none in OFF) */
static const look_t looks[ORB_STATE_COUNT] = {
    [ORB_IDLE] = { { 0xff3cc8, 0x2442ff, 0x7444ff }, 0x8a6cff, BODY_RGB, 0.785f, 1.0f, 0.0f, 0.55f, 0.0f, 1.0f, 0.0f,
                   1.0f, 1.0f, BODY_OPA, GEO_RIBBON },
    [ORB_LISTENING] = { { 0x86ecff, 0x1c52ff, 0x38a2ff }, 0x5ab4ff, BODY_RGB, 1.3f, 1.0f, 0.0f, 0.30f, 0.70f, 0.65f,
                        0.55f, 1.0f, 1.0f, BODY_OPA, GEO_RIBBON },
    [ORB_THINKING] = { { 0xf05cff, 0x5420e8, 0x9e48ff }, 0xa47cff, BODY_RGB, 2.6f, 1.0f, 0.0f, 0.65f, 0.0f, 1.35f, 0.0f,
                       1.0f, 1.0f, BODY_OPA, GEO_THINK },
    [ORB_SPEAKING] = { { 0xa8f7a0, 0x0c9a8c, 0x2fd8a6 }, 0x40dca2, BODY_RGB, 1.1f, 0.80f, 0.20f, 0.45f, 0.35f, 0.80f,
                       0.40f, 1.0f, 1.0f, BODY_OPA, GEO_RIBBON },
    [ORB_ERROR] = { { 0xff7896, 0xe0164a, 0xff466e }, 0xff6684, BODY_RGB, 1.6f, 1.0f, 0.0f, 0.55f, 0.0f, 1.0f, 0.0f,
                    1.0f, 1.0f, BODY_OPA, GEO_RIBBON },
    [ORB_OFF] = { { 0x6b7280, 0x64748b, 0x94a3b8 }, 0x6a7290, 0x1c2030, 0.3f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                  0.0f, 0.42f, 1.0f, GEO_RIBBON },
};
static const uint32_t accents[ORB_STATE_COUNT] = { 0x8b7bff, 0x38bdf8, 0xc084fc, 0x34d399, 0xff6b6b, 0x8a94a6 };

/* Figure table entry (geo_table). */
enum { GT_X, GT_Y, GT_NX, GT_NY, GT_H, GT_IH, GT_RHO, GT_LN, GT_HN, GT_A, GT_E, GT_KEEP, GT_F };

/* Allocated through orb_alloc: a set's structure when its bake starts (none for sizes out of the mask), the comp state
 * on first use (orb_init). */
static orb_set_t * set_mem[ORB_SIZES];
static const orb_set_t set_none;   /* what an unallocated set reads as: nothing baked */

static orb_set_t * set_at(int32_t i)
{
    return set_mem[i] ? set_mem[i] : (orb_set_t *)&set_none;   /* never written through */
}

static comp_t * comp;
static float geo_hole[GEO_COUNT];   /* smallest loop hole of each figure, x D (geo_measure) */
static float geo_reach[GEO_COUNT];  /* farthest ink (glow included), x D */
static float light3[3], half3[3];   /* the light and the Blinn half vector (rib_shade), unit */
static uint32_t bake_mask = ORB_BAKE_MASK & ((1u << ORB_SIZES) - 1);
static int32_t bake_item;
static int32_t bake_row;
static int32_t bake_part;        /* rows done: the next ring tile to keep; ribbon items: their phase */
static bool bake_lut;            /* the item's LUT step is done (item_rows with no rows: body, glow, lip) */
static uint8_t * scratch;        /* bake phase: rows of the item being rendered (ribbon: the layer bands) */
static float * lut;
static float * geo_tab_all;      /* bake phase: both figures' tables [GEO_COUNT][GT_N][GT_F] */
static const float * geo_tab;    /* the one being baked */
static uint16_t * pl_t;          /* bake phase: the distance field, [3][pl_w x pl_h]: per half of the figure and a fold */
static int16_t * pl_s;           /* slot (tri_fill), t (x 2 pi / 65536) and the distance outside the band edge (x 1/32
                                    px, INT16_MAX: none); rib_rows then puts each knot and light weight there */
static int32_t pl_x0, pl_y0, pl_w, pl_h;   /* the field's box in the set's scratch (n x n, sphere centre at n / 2) */
static float glow_lut[GLOW_LUT];
static float rib_glow;           /* the figure being baked: its glow scale */
static uint32_t knot_at[KNOTS_MAX + 1];    /* the knot tiles' pixels by first knot: [k] .. [k + 1] of knot_px */
static uint32_t * knot_mem;      /* bake phase: the field's half-pixels with light (rib_rows), then sorted (rib_bucket) */
static uint32_t * knot_px;       /* into knot_mem */
static uint32_t knot_n;
static uint32_t field_px;        /* half-pixels the field holds (the light list's room) */
static uint8_t * pack_chunk[PACK_CHUNKS];  /* bake phase: sprites of the set being baked, until its arena is cut */
static size_t pack_size[PACK_CHUNKS];
static int32_t pack_n;
static size_t pack_used;         /* bytes used in the last chunk */
static size_t mem_bytes;
static uint32_t misses;
static uint32_t overflows;       /* frames that ran out of blits (orb_overflows) */
static uint32_t fail_at;         /* test hook (orb_test_fail_alloc): the fail_at-th orb_alloc from now fails */
static bool rebaking;            /* orb_test_rebake(): not a boot bake (cache_bake_record) */
static uint64_t bake_ns[2], bake_step_ns[2];   /* the bakes up to a bounded max_px (the boot) and the rest (idle):
                                                   total and longest step (orb_bake_ms) */
static uint32_t allocs;          /* orb_alloc calls (orb_test_allocs) */
static uint8_t * rs_mem;         /* bake phase, derived set: the source layer, the pass between, the taps */
static uint8_t * rs_img;         /* [n_s x n_s] */
static uint16_t * rs_tmp;        /* [n_s x n_t] */
static uint16_t * rs_w;          /* [n_t][RS_TAPS] tent weights, x 4096 */
static int16_t * rs_j0;          /* [n_t] first tap */
static int16_t * rs_lo;          /* [n_s + 1] first target pixel a source pixel reaches */
static int16_t * rs_hi;          /* [n_s + 1] the one after its last */
static int16_t * rs_run;         /* [n_s][1 + 2 RS_RUNS] per row of the pass between: its runs of ink (target pixels) */
static int32_t rs_box[2];        /* the layer being resampled: its source rows y0, y1, */
static int32_t rs_tbox[4];       /* and target box x0, x1, y0, y1 */
static bool warned_depth;

/* ---- memory ---- */

/* Orb memory comes from cache_psram_alloc (PSRAM on the device, counted in cache_mem_bytes), zeroed and aligned to
 * ORB_ALIGN (at least LV_DRAW_BUF_ALIGN: sprite data and the comp buffer are draw buffers; the PSRAM allocator only
 * promises 4 or 8 bytes): the block's total size and the pointer's offset in it are stored in the ALLOC_HDR bytes
 * before the pointer returned. NULL if out of memory. orb_mem_bytes() counts the whole blocks. */
static void * orb_alloc(size_t bytes)
{
    allocs++;
    if(fail_at && --fail_at == 0) return NULL;
    size_t total = bytes + ALLOC_OVER;
    uint8_t * raw = cache_psram_alloc(total);
    if(!raw) return NULL;
    uint8_t * p = (uint8_t *)(((uintptr_t)raw + ALLOC_HDR + ORB_ALIGN - 1) & ~(uintptr_t)(ORB_ALIGN - 1));
    size_t head[2] = { total, (size_t)(p - raw) };
    lv_memcpy(p - sizeof(head), head, sizeof(head));
    mem_bytes += total;
    return p;
}

static void orb_free(void * p)
{
    if(!p) return;
    size_t head[2];
    lv_memcpy(head, (uint8_t *)p - sizeof(head), sizeof(head));
    mem_bytes -= head[0];
    cache_psram_free((uint8_t *)p - head[1], head[0]);
}

static size_t align_up(size_t v)
{
    return (v + LV_DRAW_BUF_ALIGN - 1) & ~(size_t)(LV_DRAW_BUF_ALIGN - 1);
}

/* bytes in the pack (the next chunk if the last one is full; NULL if out of memory). */
static uint8_t * pack_take(size_t bytes)
{
    size_t at = align_up(pack_used);
    if(pack_n == 0 || at + bytes > pack_size[pack_n - 1]) {
        if(pack_n == PACK_CHUNKS) return NULL;
        size_t sz = LV_MAX((size_t)PACK_CHUNK, bytes);
        pack_chunk[pack_n] = orb_alloc(sz);
        if(!pack_chunk[pack_n]) return NULL;
        pack_size[pack_n++] = sz;
        at = 0;
    }
    pack_used = at + bytes;
    return pack_chunk[pack_n - 1] + at;
}

static void pack_free(void)
{
    for(int32_t i = 0; i < pack_n; i++) orb_free(pack_chunk[i]);
    pack_n = 0;
    pack_used = 0;
}

/* ---- bake ---- */

static float smooth01(float e0, float e1, float x)
{
    float t = LV_CLAMP(0.0f, (x - e0) / (e1 - e0), 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

/* Quintic ease 0..1 (zero slope and curvature at both ends: no visible edge on a broad highlight). */
static float smoother01(float t)
{
    t = LV_CLAMP(0.0f, t, 1.0f);
    return t * t * t * (t * (6.0f * t - 15.0f) + 10.0f);
}

static float gauss(float x, float c, float w)
{
    float t = (x - c) / w;
    return expf(-t * t);
}

static uint8_t to_a8(float a)
{
    return (uint8_t)LV_CLAMP(0.0f, a * 255.0f + 0.5f, 255.0f);
}

static int32_t set_d(int32_t i)
{
    return S(sizes[i]);
}

#if SIM_DEPTH == 16
/* RGB565 (R1): soft alpha ramps band after the blend, so partial alpha gets a 16x16 blue-noise dither of about one 565
 * step of the colour it blends over (px8; amplitude per layer: +-2-3 levels for the body, halo, glow and ribbon colours
 * over dark glass, +-3-4 for the white light, lip and highlight; none for the ribbon's opaque deep layer; once per
 * pixel), never more than the value's distance to 0 or 255 (unbiased). Blue noise has no pattern the eye locks onto
 * (the 8x8 Bayer matrix read as a cross-hatch on the halo). Each layer offsets the matrix, so overlapping edges do not quantise alike.
 * Opaque and empty pixels stay as they are. */
static const uint8_t blue16[16][16] = {
    { 236, 102, 128,  70, 147, 186,  94, 166,  53,   1, 240, 208,  15, 144, 172,  24 },
    {  54, 191,   6, 210,  48, 121,  12, 215, 110, 145,  73, 127,  97, 189,  85, 119 },
    { 156,  90, 249, 171,  82, 238, 194,  68, 246, 178,  28, 198,  58, 252,  39, 222 },
    {  19,  63, 134,  30, 112, 158,  22, 129,  42,  88, 227, 157, 115,   5, 136, 200 },
    { 237, 164, 218, 190,  44, 225,  96, 151, 206,  10, 138,  46, 233, 175,  77, 106 },
    {  45,  99,  11, 122,  76, 180,  60, 254, 176, 109, 220,  83, 193,  32, 148, 182 },
    { 209,  69, 146, 235, 203,   2, 117,  27,  74,  51, 168,  20, 103,  62, 241,  16 },
    { 135, 248, 173,  33,  89, 160, 214, 139, 232, 199, 124, 250, 159, 205, 120,  93 },
    { 196,  23, 108,  56, 130, 242,  47, 100, 153,   8,  92,  43, 140,   0, 226,  55 },
    { 152,  80, 224, 204, 183,  14,  81, 195,  34, 181, 229,  72, 188,  86, 167,  35 },
    { 185, 125,   7, 150,  65, 114, 163, 247,  67, 113, 132, 213,  29, 245, 105, 217 },
    {  71, 255, 101,  37, 239, 216,  26, 137, 211,  13, 170,  57, 155, 123,  61,  18 },
    { 165,  49, 207, 174,  84, 126,  52, 179,  87,  41, 253,  98,   9, 231, 202, 143 },
    { 228, 116,  17, 141, 197,   4, 234, 104, 154, 223, 142, 192,  78, 177,  40,  95 },
    { 187,  79, 243,  59, 107, 161,  75, 201,  21,  64, 118,  31, 219, 111, 133,   3 },
    { 149,  36, 169, 221,  25, 251,  38, 131, 230, 184,  91, 162,  50, 244,  66, 212 },
};

#endif

/* Alpha a (px8v: v = 255 a, rounded) of scratch pixel (x, y) as A8, as the bakes write it: the last faint tail
 * (<= 3 / 255) cleared (LVGL blends a partial pixel ~7x slower than a clear or opaque one, and it is not worth a wider
 * box); at RGB565 partial alpha dithered by up to +-amp levels (the blue-noise matrix, offset by sh per layer, so
 * overlapping layers do not quantise alike). */
static uint8_t px8v(int32_t v, int32_t x, int32_t y, int32_t amp, int32_t sh)
{
    if(v <= 3) return 0;
    if(amp == 0) return (uint8_t)v;
#if SIM_DEPTH == 16
    int32_t d = LV_MIN(amp, LV_MIN(v, 255 - v));
    if(d > 0) v = LV_CLAMP(1, v + (((2 * blue16[(y + sh) & 15][(x + 3 * sh) & 15] - 255) * d * 257 + 32768) >> 16), 254);
#else
    LV_UNUSED(x);
    LV_UNUSED(y);
    LV_UNUSED(amp);
    LV_UNUSED(sh);
#endif
    return (uint8_t)v;
}

static uint8_t px8(float a, int32_t x, int32_t y, int32_t amp, int32_t sh)
{
    return px8v((int32_t)LV_CLAMP(0.0f, a * 255.0f + 0.5f, 255.0f), x, y, amp, sh);
}

/* Keeps the non-zero box of the scratch rectangle (x0, y0, w, h) (scratch row stride `stride`) in the pack as an A8
 * sprite (the bakes write their pixels as px8 does); offsets are measured from scratch pixel (cx, cy). An empty
 * rectangle keeps nothing. False if out of memory (the set is dropped). */
static bool sprite_keep(sprite_t * sp, const uint8_t * a, int32_t stride, int32_t x0, int32_t y0, int32_t w, int32_t h,
                        int32_t cx, int32_t cy)
{
    int32_t x1 = x0 + w, y1 = y0 + h, x2 = -1, y2 = -1;
    for(int32_t y = y0; y < y0 + h; y++) {   /* the last faint tail (<= 3 / 255) is not worth a wider box */
        const uint8_t * r = a + (size_t)y * (size_t)stride;
        int32_t x = x0, xe = x0 + w;
        for(uint64_t v; x + 8 <= xe; x += 8) {   /* eight empty pixels at a time */
            memcpy(&v, r + x, 8);
            if(v & 0xfcfcfcfcfcfcfcfcull) break;
        }
        while(x < xe && r[x] <= 3) x++;
        if(x == xe) continue;
        int32_t xr = xe;   /* and from the right */
        for(uint64_t v; xr - 8 >= x; xr -= 8) {
            memcpy(&v, r + xr - 8, 8);
            if(v & 0xfcfcfcfcfcfcfcfcull) break;
        }
        while(r[xr - 1] <= 3) xr--;
        xr--;
        x1 = LV_MIN(x1, x);
        x2 = LV_MAX(x2, xr);
        y1 = LV_MIN(y1, y);
        y2 = y;
    }
    lv_memzero(sp, sizeof(*sp));
    if(x2 < 0) return true;
    uint32_t sw = (uint32_t)(x2 - x1 + 1), sh = (uint32_t)(y2 - y1 + 1);
    uint32_t st = lv_draw_buf_width_to_stride(sw, LV_COLOR_FORMAT_A8);
    uint8_t * data = pack_take((size_t)st * sh);
    if(!data) return false;
    lv_draw_buf_init(&sp->buf, sw, sh, LV_COLOR_FORMAT_A8, st, data, st * sh);
    for(int32_t y = y1; y <= y2; y++) {
        uint8_t * row = data + (uint32_t)(y - y1) * st;
        lv_memcpy(row, a + (size_t)y * (size_t)stride + x1, sw);
    }
    sp->x = (int16_t)(x1 - cx);
    sp->y = (int16_t)(y1 - cy);
    return true;
}

/* Tile i (x or y) of the g of an n px ring: its first pixel and its size. */
static int32_t tile_x(int32_t n, int32_t g, int32_t i, int32_t * w)
{
    *w = n * (i + 1) / g - n * i / g;
    return n * i / g;
}

/* Whether tile (tx, ty) of set s is a middle tile of the body: wholly inside the flat middle (BODY_IN up to
 * BODY_FROM of the radius, less a pixel), so it is drawn from s->flat. */
static bool body_middle(const orb_set_t * s, int32_t tx, int32_t ty)
{
    int32_t n = s->d + 2, w, h, x0 = tile_x(n, s->g, tx, &w), y0 = tile_x(n, s->g, ty, &h);
    float c = (float)n / 2.0f, dx = LV_MAX(fabsf((float)x0 - c), fabsf((float)(x0 + w) - c));
    float dy = LV_MAX(fabsf((float)y0 - c), fabsf((float)(y0 + h) - c)), lim = BODY_FROM * (float)s->d / 2.0f - 2.0f;
    return s->g >= 3 && dx * dx + dy * dy < lim * lim;
}

/* Tile i of the g x g tiles of an n x n scratch centred on the sphere keeps its non-zero box (an empty tile keeps
 * nothing). */
static bool ring_keep_tile(ring_t * r, const uint8_t * a, int32_t n, int32_t i, int32_t g)
{
    int32_t c = n / 2;
    int32_t x0 = n * (i % g) / g, x1 = n * (i % g + 1) / g;
    int32_t y0 = n * (i / g) / g, y1 = n * (i / g + 1) / g;
    return sprite_keep(&r->tile[i], a, n, x0, y0, x1 - x0, y1 - y0, c, c);
}

static int32_t halo_px(int32_t d)
{
    return (int32_t)lroundf(HALO * (float)d);
}

/* Scratch side of a shell item (square) of set si; ribbon items use the sphere square too. */
static int32_t item_n(int32_t si, int32_t item)
{
    int32_t d = set_d(si);
    switch(item) {
        case ITEM_GLOW:
            return d + 2 * halo_px(d);
        case ITEM_GLINT:
            return LV_MAX(9, (int32_t)lroundf(0.24f * (float)d)) | 1;
        case ITEM_HL:   /* a square around the highlight (its arc reaches 0.41 r from its centre) */
            return 2 * (int32_t)ceilf(0.21f * (float)d) + 3;
        default:
            return d + 2;
    }
}

/* The first column of an n wide row (fy: its centre's height, x the radius r0 px) whose pixel centre lies within radius
 * rad (x r0) of the centre: from it to n / 2 the row is inside (n / 2 if none is). */
static int32_t row_inside(float fy, float rad, float c, float r0, int32_t n)
{
    float q = rad * rad - fy * fy;
    if(q <= 0.0f) return n / 2;
    return LV_CLAMP(0, (int32_t)ceilf(c - sqrtf(q) * r0 - 0.5f), n / 2);
}

/* Body: the clear disk, BODY_IN in the middle rising to BODY_RIM over the outer ~12 % (there up to 6 % denser at the
 * bottom, where light pools in the glass; the middle is flat, set_geometry's fill), and its anti-aliased edge. LUT by
 * rho^2; only the rim is evaluated (outside the disk and inside the rise each row is one value). */
static void body_rows(const orb_set_t * s, uint8_t * a, int32_t n, int32_t y0, int32_t y1)
{
    float r0 = (float)s->d / 2.0f, c = (float)n / 2.0f, rmax = c * 1.42f / r0;
    float sc = (LUT_N - 1) / (rmax * rmax);
    if(y1 == 0) {   /* the LUT step */
        for(int32_t i = 0; i < LUT_N; i++) {
            float rho = sqrtf((float)i / (LUT_N - 1)) * rmax;
            float edge = LV_CLAMP(0.0f, (1.0f - rho) * r0 + 0.5f, 1.0f);
            lut[i] = edge * (BODY_IN + (BODY_RIM - BODY_IN) * smoother01((rho - BODY_FROM) / (0.99f - BODY_FROM)));
        }
    }
    const float in2 = BODY_FROM * BODY_FROM, out2 = 0.95f * 0.95f;   /* the bottom pooling from the rise on */
    for(int32_t y = y0; y < y1; y++) {
        float fy = ((float)y + 0.5f - c) / r0, down = 0.06f * LV_CLAMP(0.0f, fy, 1.0f);
        uint8_t * r = a + (size_t)y * (size_t)n;
        int32_t xo = row_inside(fy, 1.0f + 1.0f / r0, c, r0, n), xi = row_inside(fy, BODY_FROM - 0.5f / r0, c, r0, n);
        lv_memzero(r, (size_t)xo);
        lv_memzero(r + n - xo, (size_t)xo);
        if(xi < n / 2) lv_memset(r + xi, to_a8(BODY_IN), (size_t)(n - 2 * xi));
        for(int32_t x = xo; x < xi; x++) {
            float fx = ((float)x + 0.5f - c) / r0, rr = fx * fx + fy * fy;
            int32_t i = LV_MIN((int32_t)(rr * sc), LUT_N - 1);
            float v = lut[i] * (1.0f + down * smooth01(in2, out2, rr));
            r[x] = px8(v, x, y, 3, 1);
            r[n - 1 - x] = px8(v, n - 1 - x, y, 3, 1);
        }
    }
}

/* Glow: inside the disk the faint inner glow rising from 0.78 r to the rim (inner; stronger at the bottom, where light
 * pools in the glass), or outside it the halo (weaker at the bottom). No ring peak: the glass lip of the front is the
 * only contour. Mirror symmetric. LUTs by rho^2 with the disk edge folded in: [0] inside, [1] halo. */
static void glow_rows(const orb_set_t * s, uint8_t * a, int32_t n, int32_t y0, int32_t y1, bool inner)
{
    float r0 = (float)s->d / 2.0f, c = (float)n / 2.0f;
    float rmax = c * 1.42f / r0, rh = 1.0f + 2.0f * HALO;
    float * in_l = lut;
    float * halo_l = lut + LUT_N;
    if(y1 == 0) {   /* the LUT step */
        for(int32_t i = 0; i < LUT_N; i++) {
            float rho = sqrtf((float)i / (LUT_N - 1)) * rmax;
            float disk = LV_CLAMP(0.0f, (1.0f - rho) * r0 + 0.5f, 1.0f);
            float g = smooth01(0.78f, 1.0f, rho);
            in_l[i] = disk * 0.30f * g * g;
            halo_l[i] = (1.0f - disk) * 0.36f * gauss(rho, 1.0f, 0.065f) * (1.0f - smooth01(rh - 0.05f, rh, rho));
        }
    }
    float sc = (LUT_N - 1) / (rmax * rmax), rin = inner ? 0.78f : 1.0f - 1.0f / r0;   /* nothing inside rin */
    for(int32_t y = y0; y < y1; y++) {
        float fy = ((float)y + 0.5f - c) / r0;
        float down = LV_CLAMP(0.0f, (fy + 1.0f) / 2.0f, 1.0f);
        float row_in = inner ? 0.70f + 0.45f * down : 0.0f, row_out = inner ? 0.0f : 1.0f - 0.35f * down;
        uint8_t * r = a + (size_t)y * (size_t)n;
        int32_t x_in = fy * fy < rin * rin ? (int32_t)(c - sqrtf(rin * rin - fy * fy) * r0) : n / 2;   /* rows skip */
        if(x_in < n / 2) lv_memzero(r + x_in, (size_t)(n - 2 * x_in));                              /* the middle */
        int32_t xo = row_inside(fy, inner ? 1.0f + 1.0f / r0 : rh, c, r0, n);   /* and the corners outside */
        lv_memzero(r, (size_t)LV_MIN(xo, x_in));
        lv_memzero(r + n - LV_MIN(xo, x_in), (size_t)LV_MIN(xo, x_in));
        for(int32_t x = xo; x < LV_MIN(x_in, n / 2); x++) {
            float fx = ((float)x + 0.5f - c) / r0;
            int32_t i = LV_MIN((int32_t)((fx * fx + fy * fy) * sc), LUT_N - 1);
            float v = in_l[i] * row_in + halo_l[i] * row_out;
            r[x] = px8(v, x, y, inner ? 3 : 2, inner ? 2 : 3);
            r[n - 1 - x] = px8(v, n - 1 - x, y, inner ? 3 : 2, inner ? 2 : 3);
        }
    }
}

/* A highlight coordinate (HL_X or HL_Y) of the set of diameter d, whole px from the sphere centre. */
static float hl_px(int32_t d, float h)
{
    return (float)lroundf(h * (float)d / 2.0f);
}

/* Glass front, white, both drawn with the body (no ribbon ink reaches them): one Fresnel lip (lip_part; rising over the
 * outer ~9 % of the radius to the edge, never narrower than 3 px; 90 % towards the top-left light, 30 % away from it)
 * or the reflection of the light on the glass just inside it: a crescent along the rim (HL_R, HL_ANG; +-HL_LEN along
 * the rim, +-HL_W across it, so it follows the curvature: a faint 24 % skirt and a tight bright core, 62 % peak, both
 * quintic). LUT by rho^2: the lip. */
static void front_rows(const orb_set_t * s, uint8_t * a, int32_t n, int32_t y0, int32_t y1, bool lip_part)
{
    float r0 = (float)s->d / 2.0f, c = (float)n / 2.0f;
    float * lip_l = lut;
    if(y1 == 0 && lip_part) {   /* the LUT step */
        float w = LV_MAX(0.09f, 3.0f / r0);
        for(int32_t i = 0; i < LUT_N; i++) {
            float e = smooth01(1.0f - w, 1.0f, sqrtf((float)i / (LUT_N - 1)));
            lip_l[i] = e * e * e;
        }
    }
    const float hc = cosf(HL_ANG), hs = sinf(HL_ANG);   /* the crescent's middle, a unit vector */
    const float r_in = HL_R - 1.25f * HL_W, r_out = HL_R + 1.25f * HL_W, a_in = r_in * r_in, a_out = r_out * r_out;
    float sc = (float)(LUT_N - 1), in = 1.0f - LV_MAX(0.09f, 3.0f / r0), lip_in = in * in;   /* no lip inside it */
    float ox = lip_part ? 0.0f : hl_px(s->d, HL_X) / r0;   /* the highlight's square is centred on it */
    float oy = lip_part ? 0.0f : hl_px(s->d, HL_Y) / r0;
    for(int32_t y = y0; y < y1; y++) {
        float fy = ((float)y + 0.5f - c) / r0 + oy;
        uint8_t * r = a + (size_t)y * (size_t)n;
        int32_t x_in = n, x_out = n, xo = 0;   /* the lip: the middle of the row is empty, and the corners */
        if(lip_part && fy * fy < lip_in) {
            x_in = (int32_t)(c - sqrtf(lip_in - fy * fy) * r0);
            x_out = n - x_in;
            lv_memzero(r + x_in, (size_t)(x_out - x_in));
        }
        if(lip_part) {
            xo = LV_MIN(row_inside(fy, 1.0f + 1.0f / r0, c, r0, n), x_in);
            lv_memzero(r, (size_t)xo);
            lv_memzero(r + n - xo, (size_t)xo);
        }
        for(int32_t x = xo; x < n - xo; x++) {
            if(x == x_in) x = x_out;
            if(x >= n) break;
            float fx = ((float)x + 0.5f - c) / r0 + ox;
            float rr = fx * fx + fy * fy;
            if(rr >= 1.0f || (lip_part ? rr <= lip_in : rr <= a_in || rr >= a_out)) {   /* outside the lip, or */
                r[x] = 0;                                                               /* off the crescent */
                continue;
            }
            float rho = sqrtf(rr), edge = LV_CLAMP(0.0f, (1.0f - rho) * r0, 1.0f);
            if(lip_part) {
                float dir = (fx * LIGHT_X + fy * LIGHT_Y) / LV_MAX(rho, 1e-3f);
                float lit = 0.5f + 0.5f * dir;
                r[x] = px8(lip_l[(int32_t)(rr * sc)] * (0.30f + 0.60f * lit * lit) * edge, x, y, 4, 4);
                continue;
            }
            float u = atan2f(fx * hs - fy * hc, fx * hc + fy * hs) / HL_LEN;   /* along the rim, */
            float v = (rho - HL_R) / HL_W, q = sqrtf(u * u + v * v);             /* across it */
            float a = 0.24f * smoother01(1.0f - q / 1.25f) + 0.38f * smoother01(1.0f - q / 0.50f);
            r[x] = px8(a * edge, x, y, 3, 5);
        }
    }
}

/* Poke glint: a small four-point star at the highlight. */
static void glint_rows(const orb_set_t * s, uint8_t * a, int32_t n, int32_t y0, int32_t y1)
{
    float c = (float)n / 2.0f;
    float w = 0.010f * (float)s->d + 0.7f;
    for(int32_t y = y0; y < y1; y++) {
        float fy = (float)y + 0.5f - c;
        uint8_t * r = a + (size_t)y * (size_t)n;
        for(int32_t x = 0; x < n; x++) {
            float fx = (float)x + 0.5f - c;
            float th = 1.0f - LV_MIN(1.0f, fabsf(fx) / c);
            float tv = 1.0f - LV_MIN(1.0f, fabsf(fy) / c);
            float ray = LV_MAX(gauss(fy, 0.0f, w) * th * th, gauss(fx, 0.0f, w) * tv * tv);
            float core = gauss(sqrtf(fx * fx + fy * fy), 0.0f, 2.2f * w);
            r[x] = px8(1.0f - (1.0f - ray) * (1.0f - core), x, y, 4, 6);
        }
    }
}

static void item_rows(const orb_set_t * s, int32_t item, uint8_t * a, int32_t n, int32_t y0, int32_t y1)
{
    switch(item) {
        case ITEM_BODY:
            body_rows(s, a, n, y0, y1);
            break;
        case ITEM_INNER:
        case ITEM_GLOW:
            glow_rows(s, a, n, y0, y1, item == ITEM_INNER);
            break;
        case ITEM_FRONT:
        case ITEM_HL:
            front_rows(s, a, n, y0, y1, item == ITEM_FRONT);
            break;
        default:
            glint_rows(s, a, n, y0, y1);
            break;
    }
}

/* Keeps part `part` of a shell item from the scratch: one tile of a ring per step, any other item at once. *done: the
 * item is kept completely. False if out of memory. */
static bool item_keep(orb_set_t * s, int32_t item, uint8_t * a, int32_t n, int32_t part, bool * done)
{
    *done = true;
    switch(item) {
        case ITEM_BODY:
        case ITEM_INNER:
        case ITEM_GLOW:
        case ITEM_FRONT: {
            ring_t * r = item == ITEM_BODY ? &s->body : item == ITEM_INNER ? &s->inner : item == ITEM_GLOW ? &s->glow :
                         &s->front;
            *done = part == s->g * s->g - 1;
            if(item == ITEM_BODY && body_middle(s, part % s->g, part / s->g)) {
                if(part != (s->g / 2) * (s->g + 1)) return true;
                int32_t w = 0, x0 = tile_x(n, s->g, s->g / 2, &w);   /* the middle one: the flat tile at the */
                for(int32_t k = 0; k < s->g; k++) {                  /* largest tile size */
                    int32_t wk;
                    tile_x(n, s->g, k, &wk);
                    w = LV_MAX(w, wk);
                }
                return sprite_keep(&s->flat, a, n, x0, x0, w, w, n / 2, n / 2);
            }
            return ring_keep_tile(r, a, n, part, s->g);
        }
        case ITEM_HL:
            return sprite_keep(&s->hl, a, n, 0, 0, n, n, n / 2 - (int32_t)hl_px(s->d, HL_X),
                               n / 2 - (int32_t)hl_px(s->d, HL_Y));
        default: {
            int32_t ox = (int32_t)hl_px(s->d, HL_X), oy = (int32_t)hl_px(s->d, HL_Y);
            return sprite_keep(&s->glint, a, n, 0, 0, n, n, n / 2 - ox, n / 2 - oy);
        }
    }
}

/* ---- ribbon bake ---- */

/* The table of figure gi (GT_N entries, t = 2 pi i / GT_N, x D): position, unit normal (-tangent y, tangent x), band
 * half width (and its inverse), signed radius of curvature (> 0: the centre is on the normal's side), n . L and n . H
 * of the light in the image plane, opacity (the back strand's fog), palette place (0 core .. 1 loop ends), and the core
 * light kept towards the loop ends. Sines by rotation (no libm call per entry); tangent and curvature from the
 * neighbouring positions. */
static void geo_table(int32_t gi, float * tab)
{
    const geo_t * g = &geos[gi];
    float cr = cosf(g->tilt), sr = sinf(g->tilt), dt = TWO_PI / GT_N;
    float cd = cosf(dt), sd = sinf(dt), hd = cosf(0.5f * dt), hs = sinf(0.5f * dt);
    float c = 1.0f, s = 0.0f, hc = cosf(0.5f * g->twist), hn = sinf(0.5f * g->twist);
    for(int32_t i = 0; i < GT_N; i++) {
        float * o = tab + (size_t)i * GT_F;
        float den = 1.0f + g->round * s * s, x = g->amp * c / den, y = g->amp * g->fig_y * s * c / den;
        float z = -s, ac = fabsf(c);
        o[GT_X] = x * cr - y * sr;
        o[GT_Y] = x * sr + y * cr;
        o[GT_H] = g->w * (g->edge + (1.0f - g->edge) * hc * hc) * (0.93f + 0.07f * z);
        o[GT_IH] = 1.0f / o[GT_H];
        o[GT_A] = 1.0f - BACK_FOG * smooth01(0.0f, 1.0f, -z);
        o[GT_E] = smooth01(ENDS_FROM, 0.98f, ac);
        o[GT_KEEP] = 1.0f - END_KEEP * smooth01(0.70f, 1.0f, ac);
        float c2 = c * cd - s * sd, h2 = hc * hd - hn * hs;   /* the next t, and half of it plus the twist */
        s = s * cd + c * sd;
        c = c2;
        hn = hn * hd + hc * hs;
        hc = h2;
        if((i & 63) == 63) {   /* renormalise the rotations */
            float l = 1.0f / sqrtf(c * c + s * s), m = 1.0f / sqrtf(hc * hc + hn * hn);
            c *= l;
            s *= l;
            hc *= m;
            hn *= m;
        }
    }
    for(int32_t i = 0; i < GT_N; i++) {
        float * o = tab + (size_t)i * GT_F;
        const float * a = tab + (size_t)((i + GT_N - 1) % GT_N) * GT_F, * b = tab + (size_t)((i + 1) % GT_N) * GT_F;
        float dx = (b[GT_X] - a[GT_X]) * 0.5f, dy = (b[GT_Y] - a[GT_Y]) * 0.5f;
        float ddx = b[GT_X] - 2.0f * o[GT_X] + a[GT_X], ddy = b[GT_Y] - 2.0f * o[GT_Y] + a[GT_Y];
        float v = sqrtf(dx * dx + dy * dy), tx = dx / v, ty = dy / v, k = (dx * ddy - dy * ddx) / (v * v * v);
        o[GT_NX] = -ty;
        o[GT_NY] = tx;
        o[GT_RHO] = fabsf(k) > 1e-4f ? 1.0f / k : 1e4f;
    }
    /* The light sees the normal averaged over +-LIGHT_AVG entries: inside a tight bend the nearest point of the centre
     * line turns fast from pixel to pixel, and a light of the exact normal fanned out in rays there. */
    float sx = 0.0f, sy = 0.0f;
    for(int32_t i = -LIGHT_AVG; i <= LIGHT_AVG; i++) {
        sx += tab[(size_t)((i + GT_N) % GT_N) * GT_F + GT_NX];
        sy += tab[(size_t)((i + GT_N) % GT_N) * GT_F + GT_NY];
    }
    for(int32_t i = 0; i < GT_N; i++) {
        float * o = tab + (size_t)i * GT_F, l = 1.0f / LV_MAX(1e-6f, sqrtf(sx * sx + sy * sy));
        o[GT_LN] = (sx * light3[0] + sy * light3[1]) * l;
        o[GT_HN] = (sx * half3[0] + sy * half3[1]) * l;
        const float * in = tab + (size_t)((i + LIGHT_AVG + 1) % GT_N) * GT_F;   /* the window moves on */
        const float * out = tab + (size_t)((i - LIGHT_AVG + GT_N) % GT_N) * GT_F;
        sx += in[GT_NX] - out[GT_NX];
        sy += in[GT_NY] - out[GT_NY];
    }
}

/* Smallest loop hole and farthest ink of figure gi from its table, x D: per loop the best of HOLE_N centres on its
 * axis, from the centre to the band edge (half alpha); the farthest point of the band plus its glow. */
static void geo_measure(int32_t gi, const float * tab)
{
    const geo_t * g = &geos[gi];
    float best[2] = { 0.0f, 0.0f }, reach = 0.0f;
    for(int32_t i = 0; i < GT_N; i++) {
        const float * p = tab + (size_t)i * GT_F;
        reach = LV_MAX(reach, sqrtf(p[GT_X] * p[GT_X] + p[GT_Y] * p[GT_Y]) + p[GT_H]);
    }
    for(int side = 0; side < 2; side++) {
        for(int k = 0; k < HOLE_N; k++) {
            float hx = (side ? -1.0f : 1.0f) * (HOLE_X0 + HOLE_DX * (float)k) * g->amp;
            float qx = hx * cosf(g->tilt), qy = hx * sinf(g->tilt), near = 1.0f;
            for(int32_t i = 0; i < GT_N; i += 2) {
                const float * p = tab + (size_t)i * GT_F;
                float dx = qx - p[GT_X], dy = qy - p[GT_Y];
                near = LV_MIN(near, sqrtf(dx * dx + dy * dy) - p[GT_H]);
            }
            best[side] = LV_MAX(best[side], near);
        }
    }
    geo_hole[gi] = LV_MAX(0.0f, LV_MIN(best[0], best[1]));
    geo_reach[gi] = reach + GLOW_EXT * g->glow;
}

/* Light tile weight at window w (0..1, linear from the knot to the next): a little over w, so two tiles that overlap
 * at the light level KNOT_X0 blend to it (LVGL composites them, it does not add them). */
static float knot_w(float w)
{
    return w + KNOT_X0 * w * (1.0f - w) / (2.0f - KNOT_X0);
}

static const float * gt_at(int32_t i)
{
    return geo_tab + (size_t)(((i % GT_N) + GT_N) % GT_N) * GT_F;
}

/* The field's box: the band of the table's figure with its glow at diameter d, in the n x n scratch (sphere centre at
 * n / 2). */
static void rib_plane_box(const float * tab, float d, int32_t n)
{
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, c = (float)(n / 2);
    for(int32_t i = 0; i < GT_N; i += 4) {
        const float * p = tab + (size_t)i * GT_F;
        float e = (p[GT_H] + GLOW_EXT * rib_glow) * d + 2.0f;
        x0 = LV_MIN(x0, p[GT_X] * d - e);
        x1 = LV_MAX(x1, p[GT_X] * d + e);
        y0 = LV_MIN(y0, p[GT_Y] * d - e);
        y1 = LV_MAX(y1, p[GT_Y] * d + e);
    }
    pl_x0 = LV_MAX(0, (int32_t)floorf(c + x0));
    pl_y0 = LV_MAX(0, (int32_t)floorf(c + y0));
    pl_w = LV_MIN(n, (int32_t)ceilf(c + x1) + 1) - pl_x0;
    pl_h = LV_MIN(n, (int32_t)ceilf(c + y1) + 1) - pl_y0;
}

/* Triangle v (x, y in field pixels, t, s, band half width) into half h of the field: every pixel whose centre lies
 * inside (rows and columns half open, so triangles sharing an edge leave no gap) gets t and its distance outside the
 * band edge (|s| - half width, < 0 inside) interpolated, where that is less than what it holds: on the inside of a
 * tight bend two stretches of one half overlap, and the one whose band reaches deepest wins (the nearer centre line may
 * have the narrower band); the other goes to the fold slot (plane 2, its half in the lowest bit), so rib_rows can
 * blend the two. rib_rows refines t and recomputes s exactly. */
static void tri_fill(int32_t h, const float v[3][5])
{
    float ax = v[1][0] - v[0][0], ay = v[1][1] - v[0][1], bx = v[2][0] - v[0][0], by = v[2][1] - v[0][1];
    float det = ax * by - ay * bx;
    if(fabsf(det) < 1e-6f) return;
    float dtx = ((v[1][2] - v[0][2]) * by - (v[2][2] - v[0][2]) * ay) / det;   /* attribute gradients */
    float dty = ((v[2][2] - v[0][2]) * ax - (v[1][2] - v[0][2]) * bx) / det;
    float dsx = ((v[1][3] - v[0][3]) * by - (v[2][3] - v[0][3]) * ay) / det;
    float dsy = ((v[2][3] - v[0][3]) * ax - (v[1][3] - v[0][3]) * bx) / det;
    float dhx = ((v[1][4] - v[0][4]) * by - (v[2][4] - v[0][4]) * ay) / det;
    float dhy = ((v[2][4] - v[0][4]) * ax - (v[1][4] - v[0][4]) * bx) / det;
    float ymin = LV_MIN(v[0][1], LV_MIN(v[1][1], v[2][1])), ymax = LV_MAX(v[0][1], LV_MAX(v[1][1], v[2][1]));
    int32_t y0 = LV_MAX(0, (int32_t)ceilf(ymin - 0.5f)), y1 = LV_MIN(pl_h, (int32_t)ceilf(ymax - 0.5f));
    size_t plane = (size_t)pl_w * (size_t)pl_h;
    uint16_t * tp = pl_t + (size_t)h * plane, * ft = pl_t + 2 * plane;
    int16_t * sp = pl_s + (size_t)h * plane, * fs = pl_s + 2 * plane;
    float ex[3], ey[3], es[3], eb[3];   /* per edge: its upper vertex, slope dx / dy and lower y */
    for(int e = 0; e < 3; e++) {
        const float * a = v[e], * b = v[(e + 1) % 3];
        if(a[1] > b[1]) {
            const float * t = a;
            a = b;
            b = t;
        }
        ex[e] = a[0];
        ey[e] = a[1];
        eb[e] = b[1];
        es[e] = b[1] > a[1] ? (b[0] - a[0]) / (b[1] - a[1]) : 0.0f;
    }
    for(int32_t y = y0; y < y1; y++) {
        float yc = (float)y + 0.5f, xl = 1e9f, xr = -1e9f;
        for(int e = 0; e < 3; e++) {
            if(yc < ey[e] || yc >= eb[e]) continue;   /* the edge does not cross this row */
            float x = ex[e] + es[e] * (yc - ey[e]);
            xl = LV_MIN(xl, x);
            xr = LV_MAX(xr, x);
        }
        int32_t x0 = LV_MAX(0, (int32_t)ceilf(xl - 0.5f)), x1 = LV_MIN(pl_w, (int32_t)ceilf(xr - 0.5f));
        if(x0 >= x1) continue;
        float ox = (float)x0 + 0.5f - v[0][0], oy = yc - v[0][1];
        float t = v[0][2] + dtx * ox + dty * oy, s = v[0][3] + dsx * ox + dsy * oy, hw = v[0][4] + dhx * ox + dhy * oy;
        size_t q = (size_t)y * (size_t)pl_w + (size_t)x0;
        for(int32_t x = x0; x < x1; x++, q++, t += dtx, s += dsx, hw += dhx) {
            int32_t oq = (int32_t)((fabsf(s) - hw) * 32.0f + 16.5f) - 16;   /* rounded, x 1/32 px */
            uint16_t tq = (uint16_t)((int32_t)(t * (65536.0f / TWO_PI)) & 0xffff);
            int32_t cur = sp[q];
            if(cur != INT16_MAX) {   /* another stretch of this half here too: the loser goes to the fold slot */
                int32_t dt = LV_ABS((int32_t)tp[q] - (int32_t)tq);
                if(LV_MIN(dt, 65536 - dt) > FOLD_T) {
                    int32_t lose = LV_MAX(oq, cur);
                    uint16_t lt = oq < cur ? tp[q] : tq;
                    if(lose < (fs[q] & ~1)) {
                        field_px += fs[q] == INT16_MAX;
                        fs[q] = (int16_t)((lose & ~1) | h);
                        ft[q] = lt;
                    }
                }
            }
            if(oq >= cur) continue;
            field_px += cur == INT16_MAX;
            sp[q] = (int16_t)oq;
            tp[q] = tq;
        }
    }
}

/* Quads of the band (and its glow) along half `half` of the figure (0: t in [0, pi], 1: [pi, 2 pi], each RIB_OVER
 * table entries past its loop ends), RIB_STRIDE entries per quad, from quad q0 on, up to RIB_QUADS quads; true when
 * the half is done. */
static bool rib_raster(int32_t half, int32_t q0, float d, int32_t n)
{
    float c = (float)(n / 2);
    int32_t i0 = half * (GT_N / 2) - RIB_OVER, quads = (GT_N / 2 + 2 * RIB_OVER) / RIB_STRIDE;
    for(int32_t q = q0; q < LV_MIN(quads, q0 + RIB_QUADS); q++) {
        float v[4][5];   /* the quad's corners: left and right at entry i, then at i + RIB_STRIDE */
        for(int k = 0; k < 2; k++) {
            int32_t i = i0 + (q + k) * RIB_STRIDE;
            const float * p = gt_at(i);
            float e = (p[GT_H] + GLOW_EXT * rib_glow) * d + 1.0f, px = c + p[GT_X] * d - (float)pl_x0;
            float py = c + p[GT_Y] * d - (float)pl_y0, t = TWO_PI * (float)i / GT_N;
            float r = 0.95f * fabsf(p[GT_RHO]) * d;   /* no further than the centre of curvature on the inside */
            float el = p[GT_RHO] > 0.0f ? LV_MIN(e, r) : e, er = p[GT_RHO] < 0.0f ? LV_MIN(e, r) : e;
            v[2 * k][0] = px + p[GT_NX] * el;
            v[2 * k][1] = py + p[GT_NY] * el;
            v[2 * k + 1][0] = px - p[GT_NX] * er;
            v[2 * k + 1][1] = py - p[GT_NY] * er;
            v[2 * k][2] = v[2 * k + 1][2] = t;
            v[2 * k][3] = el;
            v[2 * k + 1][3] = -er;
            v[2 * k][4] = v[2 * k + 1][4] = p[GT_H] * d;
        }
        const float t0[3][5] = { { v[0][0], v[0][1], v[0][2], v[0][3], v[0][4] },
                                 { v[1][0], v[1][1], v[1][2], v[1][3], v[1][4] },
                                 { v[3][0], v[3][1], v[3][2], v[3][3], v[3][4] } };
        const float t1[3][5] = { { v[0][0], v[0][1], v[0][2], v[0][3], v[0][4] },
                                 { v[3][0], v[3][1], v[3][2], v[3][3], v[3][4] },
                                 { v[2][0], v[2][1], v[2][2], v[2][3], v[2][4] } };
        tri_fill(half, t0);
        tri_fill(half, t1);
    }
    return q0 + RIB_QUADS >= quads;
}

static float step01(float t)
{
    t = LV_CLAMP(0.0f, t, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

/* The exact signed distance of pixel centre (px, py) (px from the sphere centre) from the centre line at field t
 * (t16: x 2 pi / 65536; the table interpolated between its entries), at diameter d: the raster's s is linear inside
 * each triangle, and the light's high power would show its kinks as facets. */
static float rib_s(uint16_t t16, float px, float py, float d)
{
    const float * a = geo_tab + (size_t)(t16 >> (16 - GT_BITS)) * GT_F;
    const float * b = geo_tab + (size_t)(((t16 >> (16 - GT_BITS)) + 1) & (GT_N - 1)) * GT_F;
    float f = (float)(t16 & ((1 << (16 - GT_BITS)) - 1)) * (1.0f / (1 << (16 - GT_BITS)));
    float x = (a[GT_X] + (b[GT_X] - a[GT_X]) * f) * d, y = (a[GT_Y] + (b[GT_Y] - a[GT_Y]) * f) * d;
    return (px - x) * (a[GT_NX] + (b[GT_NX] - a[GT_NX]) * f) + (py - y) * (a[GT_NY] + (b[GT_NY] - a[GT_NY]) * f);
}

/* Field t (t16) moved to the exact nearest point of the centre line from pixel centre (px, py) at diameter d: one
 * Newton step along the curve (the raster's t is linear inside each triangle, which shows as rays where the triangles
 * fan out inside a tight bend). */
static uint16_t rib_t(uint16_t t16, float px, float py, float d)
{
    int32_t i = t16 >> (16 - GT_BITS);
    const float * a = geo_tab + (size_t)((i + GT_N - 1) & (GT_N - 1)) * GT_F;
    const float * b = geo_tab + (size_t)((i + 1) & (GT_N - 1)) * GT_F, * o = geo_tab + (size_t)i * GT_F;
    float f = (float)(t16 & ((1 << (16 - GT_BITS)) - 1)) * (1.0f / (1 << (16 - GT_BITS)));
    float tx = (b[GT_X] - a[GT_X]) * 0.5f, ty = (b[GT_Y] - a[GT_Y]) * 0.5f;   /* per entry, x D */
    float x = o[GT_X] + tx * f, y = o[GT_Y] + ty * f, v2 = (tx * tx + ty * ty) * d;
    float de = ((px / d - x) * tx + (py / d - y) * ty) * d / LV_MAX(v2, 1e-9f);   /* entries to move */
    de = LV_CLAMP(-4.0f, de, 4.0f);
    return (uint16_t)((int32_t)t16 + (int32_t)(de * (float)(1 << (16 - GT_BITS))));
}

/* The context of one bake's shading (rib_rows). */
typedef struct {
    float d, inv_d, gl_k, gl_end, shadow_k, lz, hz;
    int32_t knots;
    size_t plane;
} shade_t;

/* One visible strand of a field pixel: weight a (coverage, less the back strand's fog), its share of the mid and ends
 * layers and its light into the field (knot, place in it, weight; listed for the knot tiles). */
static void rib_shade(const shade_t * c, const float * p, float s, float vis, float dim, size_t qq,
                      float * deep, float * mid, float * ends)
{
    float sg = LV_CLAMP(-1.0f, s * p[GT_IH] * c->inv_d, 1.0f), nz = sqrtf(1.0f - sg * sg);
    float a = vis * p[GT_A];
    float m = (M_MIN + (1.0f - M_MIN) * step01((sg * p[GT_LN] + nz * c->lz - 0.05f) * 1.25f)) * dim;
    float nh = LV_MAX(0.0f, sg * p[GT_HN] + nz * c->hz), n2 = nh * nh, n4 = n2 * n2;
    *deep += a;
    *mid += a * m;
    *ends += a * m * p[GT_E];
    float l = a * LIGHT_PEAK * n4 * n2 * p[GT_KEEP] * dim;   /* (N . H) ^ 6 */
    uint32_t u = (uint32_t)pl_t[qq] * (uint32_t)c->knots;   /* knot << 16 | place in it */
    pl_t[qq] = (uint16_t)((u >> 16) << 8 | ((u >> 8) & 0xff));
    pl_s[qq] = -1;
    if(l > 3.5f / 255.0f && knot_n < field_px) {   /* fainter is cleared when kept anyway */
        pl_s[qq] = (int16_t)(LV_MIN(l, 1.0f) * 32767.0f);
        knot_at[(u >> 16) + 1]++;
        knot_px[knot_n++] = (uint32_t)qq;
    }
}

/* Rows y0 .. y1 - 1 of the field (field rows) shaded into the four layer bands (rows from band_y0 in the scratch, n
 * wide). Well outside the band a pixel is glow only (from the raster's distance); else its t is refined (rib_t), s
 * computed exactly (rib_s) and the halves resolved: two near the same t are one band (the loop ends, where the halves
 * overlap: the one reaching deeper counts), else they cross and half 1 is in front (it shades the back strand under
 * its edge); a half folding over itself blends its two stretches by how deep each reaches (FOLD_D). The tube is lit
 * from light3: its normal across the band is (sigma n, sqrt(1 - sigma^2)), sigma = s / h; diffuse light makes the mid
 * layer (the underside keeps the deep tone), a Blinn highlight the white core, whose weight then replaces the distance
 * in the field (-1: none) and the knot and window replace t (rib_knot). */
static void rib_rows(float d, int32_t n, int32_t knots, int32_t y0, int32_t y1, int32_t band_y0, int32_t band_rows)
{
    size_t band = (size_t)n * (size_t)band_rows;
    float ge = GLOW_EXT * rib_glow * d;
    shade_t sc = { d, 1.0f / d, (float)(GLOW_LUT - 1) / ge, ge, 1.0f / (SHADOW_D * d), light3[2], half3[2], knots,
                   (size_t)pl_w * (size_t)pl_h };
    float c = (float)(n / 2), ie = 0.5f / EDGE_PX;
    const int32_t merge = (int32_t)(MERGE_T * (65536.0f / TWO_PI)), glow_key = (int32_t)((EDGE_PX + 1.0f) * 32.0f);
    for(int32_t y = y0; y < y1; y++) {
        uint8_t * row = scratch + (size_t)(y + pl_y0 - band_y0) * (size_t)n;
        float fy = (float)(y + pl_y0) + 0.5f - c;
        size_t q = (size_t)y * (size_t)pl_w;
        for(int32_t x = 0; x < pl_w; x++, q++) {
            int32_t s0 = pl_s[q], s1 = pl_s[sc.plane + q];
            if(s0 == INT16_MAX && s1 == INT16_MAX) continue;
            int32_t f0 = pl_s[2 * sc.plane + q], k0 = LV_MIN(LV_MIN(s0, s1), f0 & ~1);
            if(k0 >= glow_key) {   /* well outside the band (the raster's distance is close enough): the glow only */
                float og = (float)k0 * (1.0f / 32.0f);
                if(og < sc.gl_end) row[x + pl_x0 + RL_GLOW * band] = px8(glow_lut[(int32_t)(og * sc.gl_k)], x, y, 2, 7);
                if(s0 != INT16_MAX) pl_s[q] = -1;
                if(s1 != INT16_MAX) pl_s[sc.plane + q] = -1;
                if(f0 != INT16_MAX) pl_s[2 * sc.plane + q] = -1;
                continue;
            }
            uint8_t * at = row + x + pl_x0;
            float fx = (float)(x + pl_x0) + 0.5f - c;
            float deep = 0.0f, mid = 0.0f, ends = 0.0f, cover, o;
            size_t fq = 2 * sc.plane + q;
            int32_t f2 = pl_s[fq];
            if(s0 == INT16_MAX || s1 == INT16_MAX) {   /* one half here (most of the band) */
                size_t qq = s0 == INT16_MAX ? sc.plane + q : q;
                pl_t[qq] = rib_t(pl_t[qq], fx, fy, d);
                const float * p = geo_tab + (size_t)(pl_t[qq] >> (16 - GT_BITS)) * GT_F;
                float sp = rib_s(pl_t[qq], fx, fy, d);
                o = fabsf(sp) - p[GT_H] * d;
                float of = 1e9f, spf = 0.0f;
                const float * pf = p;
                if(f2 != INT16_MAX && (size_t)(f2 & 1) == qq / sc.plane) {   /* this half folds over itself here */
                    pl_t[fq] = rib_t(pl_t[fq], fx, fy, d);
                    pf = geo_tab + (size_t)(pl_t[fq] >> (16 - GT_BITS)) * GT_F;
                    spf = rib_s(pl_t[fq], fx, fy, d);
                    of = fabsf(spf) - pf[GT_H] * d;
                }
                pl_s[fq] = -1;
                if(of < o) {   /* the exact distances may rank them the other way round */
                    float ts = sp, to = o;
                    const float * tpp = p;
                    size_t tq = qq;
                    sp = spf, o = of, p = pf, qq = fq;
                    spf = ts, of = to, pf = tpp, fq = tq;
                }
                if(o >= EDGE_PX) {   /* outside the band: the glow only */
                    if(o < sc.gl_end) at[RL_GLOW * band] = px8(glow_lut[(int32_t)(o * sc.gl_k)], x, y, 2, 7);
                    pl_s[qq] = -1;
                    pl_s[fq] = -1;
                    continue;
                }
                cover = step01((EDGE_PX - o) * ie);
                float cf = of < EDGE_PX ? step01((EDGE_PX - of) * ie) : 0.0f;
                float w = cf > 0.0f ? 0.5f + 0.5f * step01((of - o) / (FOLD_D * d)) : 1.0f;   /* 0.5 where they tie */
                pl_s[fq] = -1;
                rib_shade(&sc, p, sp, cover * w, 1.0f, qq, &deep, &mid, &ends);
                if(w < 1.0f) rib_shade(&sc, pf, spf, cf * (1.0f - w), 1.0f, fq, &deep, &mid, &ends);
                cover = LV_MIN(1.0f, cover * w + cf * (1.0f - w));
            }
            else {   /* both: one band where they overlap, else the crossing (a fold here is left out) */
                pl_s[fq] = -1;
                pl_t[q] = rib_t(pl_t[q], fx, fy, d);
                pl_t[sc.plane + q] = rib_t(pl_t[sc.plane + q], fx, fy, d);
                const float * p0 = geo_tab + (size_t)(pl_t[q] >> (16 - GT_BITS)) * GT_F;
                const float * p1 = geo_tab + (size_t)(pl_t[sc.plane + q] >> (16 - GT_BITS)) * GT_F;
                float sp0 = rib_s(pl_t[q], fx, fy, d), sp1 = rib_s(pl_t[sc.plane + q], fx, fy, d);
                float o0 = fabsf(sp0) - p0[GT_H] * d, o1 = fabsf(sp1) - p1[GT_H] * d;
                int32_t dt = LV_ABS((int32_t)pl_t[q] - (int32_t)pl_t[sc.plane + q]);
                o = LV_MIN(o0, o1);
                if(o >= EDGE_PX) {
                    if(o < sc.gl_end) at[RL_GLOW * band] = px8(glow_lut[(int32_t)(o * sc.gl_k)], x, y, 2, 7);
                    pl_s[q] = pl_s[sc.plane + q] = -1;
                    continue;
                }
                float c0 = step01((EDGE_PX - o0) * ie), c1 = step01((EDGE_PX - o1) * ie);
                if(LV_MIN(dt, 65536 - dt) < merge) {
                    bool first = o0 <= o1;
                    size_t qq = first ? q : sc.plane + q;
                    pl_s[first ? sc.plane + q : q] = -1;
                    cover = first ? c0 : c1;
                    rib_shade(&sc, first ? p0 : p1, first ? sp0 : sp1, cover, 1.0f, qq, &deep, &mid, &ends);
                }
                else {
                    float dim0 = 1.0f - SHADOW * (1.0f - step01(o1 * sc.shadow_k)) * (1.0f - c1);
                    cover = c1 + c0 * (1.0f - c1);
                    pl_s[q] = -1;
                    pl_s[sc.plane + q] = -1;
                    if(c1 > 0.0f) rib_shade(&sc, p1, sp1, c1, 1.0f, sc.plane + q, &deep, &mid, &ends);
                    if(c0 * (1.0f - c1) > 0.0f) {
                        rib_shade(&sc, p0, sp0, c0 * (1.0f - c1), dim0, q, &deep, &mid, &ends);
                    }
                }
            }
            if(o > -EDGE_PX) {
                at[RL_GLOW * band] = px8(glow_lut[(int32_t)(LV_MAX(0.0f, o) * sc.gl_k)] * (1.0f - cover), x, y, 2, 7);
            }
            at[RL_DEEP * band] = px8(deep, x, y, 0, 0);
            at[RL_MID * band] = px8(mid, x, y, 3, 9);
            at[RL_ENDS * band] = px8(ends, x, y, 3, 11);
        }
    }
}

/* The knot tiles' pixels (rib_rows listed them in knot_px), sorted by the knot they start in (a counting sort into
 * the list's second half), so each knot tile visits only its own. */
static void rib_bucket(int32_t knots)
{
    uint32_t next[KNOTS_MAX];
    for(int32_t k = 0; k < knots; k++) knot_at[k + 1] += knot_at[k];
    lv_memcpy(next, knot_at, sizeof(uint32_t) * (size_t)knots);
    uint32_t * out = knot_px + field_px;
    for(uint32_t e = 0; e < knot_n; e++) out[next[pl_t[knot_px[e]] >> 8]++] = knot_px[e];
    knot_px = out;   /* rib_knot reads the sorted half (the list is freed by its block) */
}

/* Knot tile k: the light of the pixels starting in knot k (window 1 - w) and in knot k - 1 (w), summed at 16 bits over
 * their box in the scratch (a pixel can be listed for both strands), then written as A8 (dithered once) over the
 * first half of the sums (scratch coordinates, row stride bw). False if it has none. */
static bool rib_knot(int32_t k, int32_t knots, int32_t * bx, int32_t * by, int32_t * bw, int32_t * bh)
{
    size_t plane = (size_t)pl_w * (size_t)pl_h;
    int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = -1, y1 = -1, b[2] = { k, (k + knots - 1) % knots };
    for(int j = 0; j < 2; j++) {
        for(uint32_t e = knot_at[b[j]]; e < knot_at[b[j] + 1]; e++) {
            uint32_t q = knot_px[e] % plane, y = q / (uint32_t)pl_w, x = q % (uint32_t)pl_w;
            x0 = LV_MIN(x0, (int32_t)x);
            x1 = LV_MAX(x1, (int32_t)x);
            y0 = LV_MIN(y0, (int32_t)y);
            y1 = LV_MAX(y1, (int32_t)y);
        }
    }
    if(x1 < 0) return false;
    *bw = x1 - x0 + 1;
    *bh = y1 - y0 + 1;
    size_t box = (size_t)*bw * (size_t)*bh;
    uint16_t * sum = (uint16_t *)scratch;   /* scratch_bytes() holds two bytes a pixel of any box */
    lv_memzero(sum, box * sizeof(uint16_t));
    for(int j = 0; j < 2; j++) {
        for(uint32_t e = knot_at[b[j]]; e < knot_at[b[j] + 1]; e++) {
            uint32_t qq = knot_px[e], q = qq % plane, y = q / (uint32_t)pl_w, x = q % (uint32_t)pl_w;
            float w = (float)(pl_t[qq] & 0xff) * (1.0f / 256.0f);
            float a = (float)pl_s[qq] * (1.0f / 32767.0f) * knot_w(j == 0 ? 1.0f - w : w);
            uint16_t * px = sum + (size_t)((int32_t)y - y0) * (size_t)*bw + (size_t)((int32_t)x - x0);
            *px = (uint16_t)LV_MIN(65535.0f, (float)*px + a * 65535.0f + 0.5f);
        }
    }
    for(int32_t y = 0, i = 0; y < *bh; y++) {   /* in place, forwards: byte i is written after sum i is read */
        for(int32_t x = 0; x < *bw; x++, i++) {
            scratch[i] = sum[i] ? px8v((sum[i] * 255 + 32767) / 65535, x + x0, y + y0, 3, k) : 0;
        }
    }
    *bx = x0 + pl_x0;
    *by = y0 + pl_y0;
    return true;
}

/* Ribbon item of the set (bake_item from ITEM_RIB: per geometry the field, the layers, the knot tiles), one step:
 * 1 when the item is done, 0 when not, -1 if out of memory. */
static int32_t rib_step(orb_set_t * s)
{
    int32_t gi = (bake_item - ITEM_RIB) / RIB_ITEMS, what = (bake_item - ITEM_RIB) % RIB_ITEMS;
    int32_t n = s->d + 2, c = n / 2;
    float d = (float)s->d;
    ribbon_t * rb = &s->rib[gi];
    if(!geo_tab) {   /* both figures' tables, for this call phase */
        geo_tab_all = orb_alloc(sizeof(float) * GEO_COUNT * GT_N * GT_F);
        if(!geo_tab_all) return -1;
        for(int32_t g = 0; g < GEO_COUNT; g++) geo_table(g, geo_tab_all + (size_t)g * GT_N * GT_F);
        geo_tab = geo_tab_all;
    }
    geo_tab = geo_tab_all + (size_t)gi * GT_N * GT_F;
    rib_glow = geos[gi].glow;
    if(what == RIB_FIELD) {
        if(bake_part == 0 && bake_row == 0) {   /* the field, cleared, and the glow profile */
            rib_plane_box(geo_tab, d, n);
            size_t plane = (size_t)pl_w * (size_t)pl_h;
            orb_free(pl_t);
            orb_free(pl_s);
            pl_t = orb_alloc(3 * plane * sizeof(uint16_t));
            pl_s = pl_t ? orb_alloc(3 * plane * sizeof(int16_t)) : NULL;
            if(!pl_s) return -1;
            for(size_t q = 0; q < 3 * plane; q++) pl_s[q] = INT16_MAX;
            field_px = 0;
            for(int32_t i = 0; i < GLOW_LUT; i++) {   /* over the glow's extent, x D */
                float od = GLOW_EXT * rib_glow * (float)i / (GLOW_LUT - 1);
                glow_lut[i] = GLOW_PEAK * gauss(od, 0.0f, GLOW_S * rib_glow) +
                              GLOW_WIDE * gauss(od, 0.0f, GLOW_WS * rib_glow);
            }
        }
        bool half_done = rib_raster(bake_part, bake_row, d, n);
        bake_row += RIB_QUADS;
        if(!half_done) return 0;
        bake_row = 0;
        return ++bake_part == 2 ? 1 : 0;
    }
    if(what == RIB_LAYERS) {   /* per row of tiles: its rows shaded (bake_row), then its tiles kept */
        int32_t bh, b0 = tile_x(n, s->rg, bake_part, &bh);
        size_t band = (size_t)n * (size_t)bh;
        if(bake_part == 0 && bake_row == 0) {   /* the light list, as long as the field, twice (rib_bucket) */
            orb_free(knot_mem);
            knot_mem = orb_alloc(2 * (size_t)LV_MAX(1u, field_px) * sizeof(uint32_t));
            if(!knot_mem) return -1;
            knot_px = knot_mem;
            knot_n = 0;
            lv_memzero(knot_at, sizeof(knot_at));
        }
        if(bake_row == 0) lv_memzero(scratch, RL_COUNT * band);
        int32_t f0 = LV_MAX(b0, pl_y0), f1 = LV_MIN(b0 + bh, pl_y0 + pl_h);   /* the band's rows in the field */
        if(bake_row < f1 - f0) {
            int32_t rows = LV_MAX(1, RIB_PX / LV_MAX(1, pl_w)), y1 = LV_MIN(f1 - f0, bake_row + rows);
            rib_rows(d, n, s->knots, f0 - pl_y0 + bake_row, f0 - pl_y0 + y1, b0, bh);
            bake_row = y1;
            if(bake_row < f1 - f0) return 0;
        }
        for(int32_t l = 0; l < RL_COUNT; l++) {
            for(int32_t tx = 0; tx < s->rg; tx++) {
                int32_t w, x0 = tile_x(n, s->rg, tx, &w), sx0 = LV_MAX(x0, pl_x0), sx1 = LV_MIN(x0 + w, pl_x0 + pl_w);
                sprite_t * sp = &rb->layer[l][bake_part * s->rg + tx];
                if(sx1 <= sx0 || f1 <= f0) {
                    lv_memzero(sp, sizeof(*sp));
                    continue;
                }
                if(!sprite_keep(sp, scratch + l * band, n, sx0, f0 - b0, sx1 - sx0, f1 - f0, c, c - b0)) {
                    return -1;
                }
            }
        }
        bake_row = 0;
        if(++bake_part < s->rg) return 0;
        rib_bucket(s->knots);
        return 1;
    }
    /* RIB_LIGHTS: KNOT_STEP knot tiles per step; the field goes after the last */
    for(int32_t j = 0; j < KNOT_STEP && bake_part < s->knots; j++, bake_part++) {
        int32_t bx, by, bw, bh;
        if(rib_knot(bake_part, s->knots, &bx, &by, &bw, &bh) &&
           !sprite_keep(&rb->light[bake_part], scratch, bw, 0, 0, bw, bh, c - bx, c - by)) {
            return -1;
        }
    }
    if(bake_part < s->knots) return 0;
    orb_free(pl_t);
    orb_free(pl_s);
    orb_free(knot_mem);
    pl_t = NULL;
    pl_s = NULL;
    knot_mem = NULL;
    knot_px = NULL;
    return 1;
}

/* ---- derived ribbon: resampled from a larger set ---- */

/* An A8 image in its set's scratch coordinates: pixel (x0, y0) at px, w x h, row stride `stride`. */
typedef struct {
    const uint8_t * px;
    int32_t stride, x0, y0, w, h;
} rs_img_t;

static const uint8_t rl_amp[RL_COUNT] = { 2, 0, 3, 3 };   /* px8 dither per layer, as rib_rows writes them */
static const uint8_t rl_sh[RL_COUNT] = { 7, 0, 9, 11 };

/* The tent taps from source diameter ds to target dt (k = dt / ds >= RS_MIN_K): target pixel x (its scratch centre at
 * nt / 2) sits at source x' = (x + 0.5 - nt / 2) / k + ns / 2 and takes the RS_TAPS source pixels from rs_j0[x] (all
 * within 1 / k of it), weighted 1 - |offset| k and normalised to 4096, so the downscale is area filtered (no aliasing
 * on the band's edge); per source pixel, the target pixels that take it are rs_lo .. rs_hi - 1. */
static void rs_taps(int32_t ds, int32_t dt)
{
    int32_t ns = ds + 2, nt = dt + 2;
    float k = (float)dt / (float)ds;
    for(int32_t j = 0; j <= ns; j++) {
        rs_lo[j] = (int16_t)nt;
        rs_hi[j] = 0;
    }
    for(int32_t x = 0; x < nt; x++) {
        float xs = ((float)x + 0.5f - (float)(nt / 2)) / k + (float)(ns / 2), w[RS_TAPS], sum = 0.0f;
        int32_t j0 = (int32_t)ceilf(xs - 1.0f / k - 0.5f), q[RS_TAPS], left = 4096, big = 0;
        for(int32_t t = 0; t < RS_TAPS; t++) {
            w[t] = LV_MAX(0.0f, 1.0f - fabsf((float)(j0 + t) + 0.5f - xs) * k);
            sum += w[t];
        }
        for(int32_t t = 0; t < RS_TAPS; t++) {
            q[t] = (int32_t)lroundf(w[t] * 4096.0f / sum);
            left -= q[t];
            if(q[t] > q[big]) big = t;
        }
        q[big] += left;   /* the rounding rest on the largest tap: the weights sum to 4096 exactly */
        for(int32_t t = 0; t < RS_TAPS; t++) {
            rs_w[x * RS_TAPS + t] = (uint16_t)q[t];
            int32_t j = LV_CLAMP(0, j0 + t, ns);
            rs_lo[j] = (int16_t)LV_MIN(rs_lo[j], x);
            rs_hi[j] = (int16_t)LV_MAX(rs_hi[j], x + 1);
        }
        rs_j0[x] = (int16_t)j0;
    }
}

/* The target pixels whose taps reach source pixels a .. b - 1 (a < b): *x0 .. *x1 - 1. */
static void rs_span(int32_t a, int32_t b, int32_t * x0, int32_t * x1)
{
    *x0 = INT16_MAX;
    *x1 = 0;
    for(int32_t j = a; j < LV_MIN(b, a + RS_TAPS); j++) *x0 = LV_MIN(*x0, rs_lo[j]);
    for(int32_t j = LV_MAX(a, b - RS_TAPS); j < b; j++) *x1 = LV_MAX(*x1, rs_hi[j]);
}

/* Appends target run x0 .. x1 - 1 to run list rl ([0] count, then pairs), joined to the last if they touch or the list
 * is full. */
static void rs_run_add(int16_t * rl, int32_t x0, int32_t x1)
{
    int32_t n = rl[0];
    if(n > 0 && (x0 <= rl[2 * n] || n == RS_RUNS)) {
        rl[2 * n - 1] = (int16_t)LV_MIN(rl[2 * n - 1], x0);
        rl[2 * n] = (int16_t)LV_MAX(rl[2 * n], x1);
        return;
    }
    rl[2 * n + 1] = (int16_t)x0;
    rl[2 * n + 2] = (int16_t)x1;
    rl[0] = (int16_t)(n + 1);
}

/* Horizontal pass: rows y0 .. y1 - 1 of img (scratch rows; rs_tmp row 0 is row ry, tw target pixels from tx0 wide),
 * x 256: each row only over the target pixels its runs of ink reach (listed in rs_run), the rest zero. */
static void rs_hpass(const rs_img_t * img, int32_t y0, int32_t y1, int32_t ry, int32_t tx0, int32_t tw)
{
    for(int32_t y = y0; y < y1; y++) {
        const uint8_t * row = img->px + (size_t)(y - img->y0) * (size_t)img->stride;
        uint16_t * out = rs_tmp + (size_t)(y - ry) * (size_t)tw;
        int16_t * rl = rs_run + (size_t)(y - ry) * (1 + 2 * RS_RUNS);
        lv_memzero(out, (size_t)tw * sizeof(uint16_t));
        rl[0] = 0;
        for(int32_t x = 0; x < img->w;) {   /* runs of ink, gaps narrower than the taps joined */
            for(uint64_t v; x + 8 <= img->w; x += 8) {
                memcpy(&v, row + x, 8);
                if(v) break;
            }
            while(x < img->w && !row[x]) x++;
            if(x == img->w) break;
            int32_t a = x, gap = 0;
            for(; x < img->w && gap < RS_TAPS; x++) gap = row[x] ? 0 : gap + 1;
            int32_t r0, r1;
            rs_span(a + img->x0, x - gap + img->x0, &r0, &r1);
            rs_run_add(rl, LV_MAX(r0, tx0) - tx0, LV_MIN(r1, tx0 + tw) - tx0);
        }
        for(int32_t r = 0; r < rl[0]; r++) {
            for(int32_t x = rl[2 * r + 1] + tx0; x < rl[2 * r + 2] + tx0; x++) {
                int32_t j = rs_j0[x] - img->x0, acc = 0;
                const uint16_t * w = rs_w + x * RS_TAPS;
                if(j >= 0 && j + RS_TAPS <= img->w) acc = w[0] * row[j] + w[1] * row[j + 1] + w[2] * row[j + 2];
                else {
                    for(int32_t t = LV_MAX(0, -j); t < LV_MIN(RS_TAPS, img->w - j); t++) acc += w[t] * row[j + t];
                }
                out[x - tx0] = (uint16_t)((acc + 8) >> 4);
            }
        }
    }
}

/* Vertical pass: target rows ty0 .. ty1 - 1 from rs_tmp (rh rows from scratch row ry, tw target pixels from tx0 wide)
 * into dst (row stride ds, its pixel (0, 0) at target (dx, dy); zero, and left so, where no run of the rows taken
 * reaches), written as the bakes write A8 (px8v with amp, sh). */
static void rs_vpass(int32_t ty0, int32_t ty1, int32_t tx0, int32_t tw, int32_t ry, int32_t rh, uint8_t * dst,
                     int32_t ds, int32_t dx, int32_t dy, int32_t amp, int32_t sh)
{
    for(int32_t y = ty0; y < ty1; y++) {
        const uint16_t * w = rs_w + y * RS_TAPS;
        int32_t j = rs_j0[y] - ry, ta = LV_MAX(0, -j), tb = LV_MIN(RS_TAPS, rh - j), n = 0;
        int16_t iv[RS_TAPS * RS_RUNS][2];
        for(int32_t t = ta; t < tb; t++) {   /* the runs of the rows taken, sorted by start (insertion) */
            const int16_t * rl = rs_run + (size_t)(j + t) * (1 + 2 * RS_RUNS);
            for(int32_t r = 0; r < rl[0]; r++, n++) {
                int32_t at = n;
                while(at > 0 && iv[at - 1][0] > rl[2 * r + 1]) {
                    iv[at][0] = iv[at - 1][0];
                    iv[at][1] = iv[at - 1][1];
                    at--;
                }
                iv[at][0] = rl[2 * r + 1];
                iv[at][1] = rl[2 * r + 2];
            }
        }
        uint8_t * out = dst + (size_t)(y - dy) * (size_t)ds + (size_t)(tx0 - dx);
        bool all = ta == 0 && tb == RS_TAPS;   /* the three rows are all there */
        const uint16_t * r = rs_tmp + (all ? (size_t)j * (size_t)tw : 0);
        int32_t done = 0;
        for(int32_t i = 0; i < n; i++) {
            for(int32_t x = LV_MAX(done, iv[i][0]); x < iv[i][1]; x++) {
                int32_t acc = 0;   /* at most 65280 x 4096 */
                if(all) acc = w[0] * r[x] + w[1] * r[x + tw] + w[2] * r[x + 2 * tw];
                else {
                    for(int32_t t = ta; t < tb; t++) acc += w[t] * rs_tmp[(size_t)(j + t) * (size_t)tw + (size_t)x];
                }
                if(acc) out[x] = px8v((acc + 524288) >> 20, x + tx0, y, amp, sh);
            }
            done = LV_MAX(done, iv[i][1]);
        }
    }
}

/* Ribbon item of a derived set s (derive_of; ITEM_RIB order as rib_step) from its source src, one step: 1 when the item
 * is done, 0 when not, -1 if out of memory. The field item allocates the resample buffers (once per set) and builds the
 * taps; the layers item per layer composes the source tiles into one image, then runs the horizontal and the vertical
 * pass in bands of up to RS_PX values and keeps a row of tiles per step; the knot item resamples KNOT_STEP knot tiles
 * per step (the same knots), each composed with a zero border. */
static int32_t rs_step(orb_set_t * s, const orb_set_t * src)
{
    int32_t gi = (bake_item - ITEM_RIB) / RIB_ITEMS, what = (bake_item - ITEM_RIB) % RIB_ITEMS;
    int32_t ns = src->d + 2, nt = s->d + 2, cs = ns / 2, ct = nt / 2;
    ribbon_t * rb = &s->rib[gi];
    const ribbon_t * sr = &src->rib[gi];
    if(what == RIB_FIELD) {
        if(!rs_mem) {
            size_t img = (size_t)ns * (size_t)ns, tmp = (size_t)ns * (size_t)nt;
            rs_mem = orb_alloc(img + 2 * tmp + (size_t)nt * (RS_TAPS + 1) * 2 + (size_t)(ns + 1) * 4 +
                               (size_t)ns * (1 + 2 * RS_RUNS) * 2);
            if(!rs_mem) return -1;
            rs_img = rs_mem;
            rs_tmp = (uint16_t *)(rs_mem + img);   /* ns is even: 2-byte aligned */
            rs_w = rs_tmp + tmp;
            rs_j0 = (int16_t *)(rs_w + (size_t)nt * RS_TAPS);
            rs_lo = rs_j0 + nt;
            rs_hi = rs_lo + ns + 1;
            rs_run = rs_hi + ns + 1;
            rs_taps(src->d, s->d);
        }
        return 1;
    }
    if(what == RIB_LAYERS) {
        int32_t l = bake_part / 4, phase = bake_part % 4, tw = rs_tbox[1] - rs_tbox[0];
        sprite_t * tiles = rb->layer[l];
        if(phase == 0) {   /* the source layer composed */
            int32_t x0 = ns, y0 = ns, x1 = 0, y1 = 0;
            lv_memzero(rs_img, (size_t)ns * (size_t)ns);
            for(int32_t i = 0; i < src->rg * src->rg; i++) {
                const sprite_t * sp = &sr->layer[l][i];
                if(!sp->buf.data) continue;
                int32_t ax = sp->x + cs, ay = sp->y + cs, w = (int32_t)sp->buf.header.w, h = (int32_t)sp->buf.header.h;
                for(int32_t y = 0; y < h; y++) {
                    lv_memcpy(rs_img + (size_t)(ay + y) * (size_t)ns + (size_t)ax,
                              sp->buf.data + (size_t)y * sp->buf.header.stride, (size_t)w);
                }
                x0 = LV_MIN(x0, ax);
                y0 = LV_MIN(y0, ay);
                x1 = LV_MAX(x1, ax + w);
                y1 = LV_MAX(y1, ay + h);
            }
            lv_memzero(tiles, sizeof(sprite_t) * (size_t)(s->rg * s->rg));
            if(x1 <= x0) {   /* an empty layer */
                bake_part = (l + 1) * 4;
                return l == RL_COUNT - 1 ? 1 : 0;
            }
            rs_box[0] = y0;
            rs_box[1] = y1;
            rs_span(x0, x1, &rs_tbox[0], &rs_tbox[1]);
            rs_span(y0, y1, &rs_tbox[2], &rs_tbox[3]);
            lv_memzero(scratch, (size_t)nt * (size_t)nt);
            bake_part++;
            return 0;
        }
        if(phase == 1) {   /* horizontal, source rows */
            rs_img_t im = { rs_img, ns, 0, 0, ns, ns };
            int32_t y = rs_box[0] + bake_row, ye = LV_MIN(rs_box[1], y + LV_MAX(1, RS_PX / tw));
            rs_hpass(&im, y, ye, rs_box[0], rs_tbox[0], tw);
            bake_row = ye - rs_box[0];
            if(ye == rs_box[1]) {
                bake_part++;
                bake_row = 0;
            }
            return 0;
        }
        if(phase == 2) {   /* vertical, target rows */
            int32_t y = rs_tbox[2] + bake_row, ye = LV_MIN(rs_tbox[3], y + LV_MAX(1, RS_PX / tw));
            rs_vpass(y, ye, rs_tbox[0], tw, rs_box[0], rs_box[1] - rs_box[0], scratch, nt, 0, 0, rl_amp[l], rl_sh[l]);
            bake_row = ye - rs_tbox[2];
            if(ye == rs_tbox[3]) {
                bake_part++;
                bake_row = 0;
            }
            return 0;
        }
        int32_t h, y0 = tile_x(nt, s->rg, bake_row, &h);   /* a row of tiles kept */
        for(int32_t tx = 0; tx < s->rg; tx++) {
            int32_t w, x0 = tile_x(nt, s->rg, tx, &w);
            if(!sprite_keep(&tiles[bake_row * s->rg + tx], scratch, nt, x0, y0, w, h, ct, ct)) return -1;
        }
        if(++bake_row < s->rg) return 0;
        bake_row = 0;
        bake_part = (l + 1) * 4;
        return l == RL_COUNT - 1 ? 1 : 0;
    }
    for(int32_t j = 0; j < KNOT_STEP && bake_part < s->knots; j++, bake_part++) {   /* RIB_LIGHTS */
        const sprite_t * sp = &sr->light[bake_part];
        lv_memzero(&rb->light[bake_part], sizeof(sprite_t));
        if(!sp->buf.data) continue;
        int32_t w = (int32_t)sp->buf.header.w, h = (int32_t)sp->buf.header.h, pw = w + 2 * RS_PAD;
        int32_t x0, x1, y0, y1;
        rs_span(sp->x + cs, sp->x + cs + w, &x0, &x1);
        rs_span(sp->y + cs, sp->y + cs + h, &y0, &y1);
        if(x1 <= x0 || y1 <= y0) continue;
        lv_memzero(rs_img, (size_t)pw * (size_t)(h + 2 * RS_PAD));
        for(int32_t y = 0; y < h; y++) {
            lv_memcpy(rs_img + (size_t)(y + RS_PAD) * (size_t)pw + RS_PAD,
                      sp->buf.data + (size_t)y * sp->buf.header.stride, (size_t)w);
        }
        rs_img_t im = { rs_img, pw, sp->x + cs - RS_PAD, sp->y + cs - RS_PAD, pw, h + 2 * RS_PAD };
        lv_memzero(scratch, (size_t)(x1 - x0) * (size_t)(y1 - y0));
        rs_hpass(&im, im.y0, im.y0 + im.h, im.y0, x0, x1 - x0);
        rs_vpass(y0, y1, x0, x1 - x0, im.y0, im.h, scratch, x1 - x0, x0, y0, 3, bake_part);
        if(!sprite_keep(&rb->light[bake_part], scratch, x1 - x0, 0, 0, x1 - x0, y1 - y0, ct - x0, ct - y0)) return -1;
    }
    if(bake_part < s->knots) return 0;
    if(gi == GEO_COUNT - 1) {
        orb_free(rs_mem);
        rs_mem = NULL;
    }
    return 1;
}

/* First use: the sets and the comp state (through orb_alloc), and the figures' holes and reach. False if out of
 * memory. */
static bool orb_init(void)
{
    if(!comp) {
        comp = orb_alloc(sizeof(comp_t));
        if(!comp) return false;
        float l = sqrtf(LIGHT_X * LIGHT_X + LIGHT_Y * LIGHT_Y + LIGHT_Z * LIGHT_Z);
        light3[0] = LIGHT_X / l;
        light3[1] = LIGHT_Y / l;
        light3[2] = LIGHT_Z / l;
        float h = sqrtf(light3[0] * light3[0] + light3[1] * light3[1] + (light3[2] + 1.0f) * (light3[2] + 1.0f));
        half3[0] = light3[0] / h;
        half3[1] = light3[1] / h;
        half3[2] = (light3[2] + 1.0f) / h;
        float * tab = orb_alloc(sizeof(float) * GT_N * GT_F);
        if(!tab) {
            orb_free(comp);
            comp = NULL;
            return false;
        }
        for(int32_t g = 0; g < GEO_COUNT; g++) {
            geo_table(g, tab);
            geo_measure(g, tab);
        }
        orb_free(tab);
    }
    return true;
}

static void set_geometry(orb_set_t * s, int32_t i)
{
    s->d = set_d(i);
    s->g = LV_CLAMP(1, s->d / 40, RING_G);
    s->rg = LV_CLAMP(1, s->d / 80, RIB_G);
    s->knots = knots_of[i];
}

/* Set i's structure with its sprite headers after it, as many as its tiles and knots (96 px: 59, 320 px: 451), so a
 * small set does not carry the largest one's header arrays. NULL if out of memory. */
static orb_set_t * set_new(int32_t i)
{
    orb_set_t tmp;
    set_geometry(&tmp, i);
    int32_t n = 4 * tmp.g * tmp.g + GEO_COUNT * (RL_COUNT * tmp.rg * tmp.rg + tmp.knots);
    size_t at = (sizeof(orb_set_t) + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
    orb_set_t * s = orb_alloc(at + (size_t)n * sizeof(sprite_t));
    if(!s) return NULL;
    set_geometry(s, i);
    s->hdrs = n;
    s->hdr = (sprite_t *)((uint8_t *)s + at);
    sprite_t * h = s->hdr;
    ring_t * rings[4] = { &s->body, &s->inner, &s->glow, &s->front };
    for(int32_t r = 0; r < 4; r++, h += s->g * s->g) {
        rings[r]->tile = h;
        rings[r]->n = s->g * s->g;
    }
    for(int32_t g = 0; g < GEO_COUNT; g++) {
        for(int32_t l = 0; l < RL_COUNT; l++, h += s->rg * s->rg) s->rib[g].layer[l] = h;
        s->rib[g].light = h;
        h += s->knots;
    }
    return s;
}

/* Scratch bytes of set s: the largest shell item, the ribbon's four layer bands, or two bytes a pixel of the sphere
 * square (a knot tile's sums, rib_knot; a resampled layer, rs_step). */
static size_t scratch_bytes(const orb_set_t * s, int32_t si)
{
    int32_t n = s->d + 2, bh, g = item_n(si, ITEM_GLOW);
    tile_x(n, s->rg, 0, &bh);
    bh = LV_MAX(bh, n - (n * (s->rg - 1)) / s->rg);
    size_t m = LV_MAX((size_t)g * (size_t)g, (size_t)RL_COUNT * (size_t)n * (size_t)bh);
    return LV_MAX(m, 2 * (size_t)n * (size_t)n);
}

/* Index of the next set to bake (bake_order), or -1: one up to max_px, or the source of one up to max_px (derive_of:
 * the 320 px set, whose ribbon the 256 px one is resampled from, bakes first even when only 256 px is asked for). */
static int32_t bake_next(int32_t max_px)
{
    for(int32_t k = 0; k < ORB_SIZES; k++) {
        int32_t i = bake_order[k];
        if(!(bake_mask & (1u << i)) || set_at(i)->baked) continue;
        if(sizes[i] <= max_px) return i;
        for(int32_t j = 0; j < ORB_SIZES; j++) {
            if(derive_of[j] == i && (bake_mask & (1u << j)) && !set_at(j)->baked && sizes[j] <= max_px) return i;
        }
    }
    return -1;
}

/* The baked set that set i's ribbon is resampled from (derive_of, the same knots, scale >= RS_MIN_K), or NULL: its own
 * field is shaded (its source is not in the mask, or was dropped). */
static const orb_set_t * derive_src(int32_t i)
{
    int32_t j = derive_of[i];
    if(j < 0 || !set_at(j)->baked || set_at(j)->knots != knots_of[i] || set_d(i) < RS_MIN_K * (float)set_d(j)) {
        return NULL;
    }
    return set_at(j);
}

static void bake_free(void)
{
    pack_free();
    orb_free(scratch);
    orb_free(lut);
    orb_free(geo_tab_all);
    orb_free(pl_t);
    orb_free(pl_s);
    orb_free(knot_mem);
    orb_free(rs_mem);
    rs_mem = NULL;
    scratch = NULL;
    lut = NULL;
    geo_tab_all = NULL;
    geo_tab = NULL;
    pl_t = NULL;
    pl_s = NULL;
    knot_mem = NULL;
    knot_px = NULL;
}

/* Sprite header i of set si (NULL past the last), for the arena cut. */
static sprite_t * set_sprite(int32_t si, int32_t i)
{
    orb_set_t * s = set_at(si);
    sprite_t * own[3] = { &s->glint, &s->hl, &s->flat };
    if(i < 3) return own[i];
    return i - 3 < s->hdrs ? &s->hdr[i - 3] : NULL;
}

static void comp_alloc(void);

/* Out of memory in set i: it is dropped (its mask bit cleared, so orbs snap to the other sets; a set derived from it
 * shades its own field); the boot goes on. */
static void set_drop(int32_t i, const char * what)
{
    LV_LOG_ERROR("orb: %s: the %d px set is dropped", what, (int)sizes[i]);
    bake_mask &= ~(1u << i);
    bake_free();
    orb_free(set_at(i)->arena);
    orb_free(set_mem[i]);
    set_mem[i] = NULL;
    bake_item = 0;
    bake_row = 0;
    bake_part = 0;
    bake_lut = false;
}

/* After a step or a drop: when no set up to max_px is left, the bake buffers go and the comp buffer comes (last, so it
 * is not held through the bakes); true then. */
static bool bake_end(int32_t max_px)
{
    if(bake_next(max_px) >= 0) return false;
    bake_free();
    comp_alloc();
    return true;
}

/* The finished set's sprites move from the pack's chunks into one arena (one counted buffer), each LV_DRAW_BUF_ALIGNed
 * (the arena is ORB_ALIGNed); the chunks go. */
static bool set_cut_arena(int32_t si)
{
    orb_set_t * s = set_at(si);
    size_t total = 0;
    for(int32_t i = 0; set_sprite(si, i); i++) {
        if(set_sprite(si, i)->buf.data) total = align_up(total) + set_sprite(si, i)->buf.data_size;
    }
    s->arena_size = LV_MAX(1, total);
    s->arena = orb_alloc(s->arena_size);
    if(!s->arena) return false;
    size_t at = 0;
    for(int32_t i = 0; set_sprite(si, i); i++) {
        sprite_t * sp = set_sprite(si, i);
        if(!sp->buf.data) continue;
        at = align_up(at);
        lv_memcpy(s->arena + at, sp->buf.data, sp->buf.data_size);
        lv_draw_buf_init(&sp->buf, sp->buf.header.w, sp->buf.header.h, LV_COLOR_FORMAT_A8, sp->buf.header.stride,
                         s->arena + at, sp->buf.data_size);
        at += sp->buf.data_size;
    }
    pack_free();
    return true;
}

void orb_bake_mask(uint32_t mask)
{
    bake_mask = mask & ((1u << ORB_SIZES) - 1);
}

/* Sets bake in bake_order (176, 128, 96 px, then 320, 256), so a derived set's source is ready: item order per size:
 * body, inner glow, halo, lip, glint, highlight, then per geometry the ribbon's field, layers and knot tiles. A shell
 * item takes a step per band of up to BAKE_PX scratch pixels (rows), then a step per ring tile kept (scanned, cropped
 * and packed); a shaded ribbon a step per RIB_QUADS field quads, per RIB_PX pixels shaded, per row of layer tiles kept
 * and per KNOT_STEP knot tiles; a derived one (rs_step) per layer composed, per RS_PX values resampled, per row of
 * tiles and per KNOT_STEP knot tiles, so no step handles much more than that. The LUTs live from the first step to the last of
 * each call phase, the scratch, field, resample buffers and pack for one set: a finished set frees them and is cut into
 * its arena; once the phase has no set left, the largest set from COMP_BASE_PX up allocates the comp buffer. Out of
 * memory drops the set, not the boot. */
bool orb_bake_step(int32_t max_px)
{
    if(!orb_init()) {
        LV_LOG_ERROR("orb: out of memory for the sprite sets: no orb");
        bake_mask = 0;
        return true;
    }
    if(!warned_depth && lv_display_get_default() &&
       lv_display_get_color_format(lv_display_get_default()) != LV_COLOR_FORMAT_RGB565) {
        LV_LOG_WARN("orb: tuned for RGB565 (the Muse P4 builds); at other depths the transitions of the large sizes "
                    "miss their frame budget");
        warned_depth = true;
    }
    int32_t i = bake_next(max_px);
    if(i < 0) return bake_end(max_px);
    uint64_t t0 = pace_now_ns();
    size_t kept = 0;
    if(!set_mem[i]) set_mem[i] = set_new(i);   /* its structure, when its bake starts */
    if(!set_mem[i]) {
        set_drop(i, "out of memory for the set");
        return bake_end(max_px);
    }
    orb_set_t * s = set_mem[i];
    if(!scratch) scratch = orb_alloc(scratch_bytes(s, i));   /* for this set (the scratch goes after each set) */
    if(!lut) lut = orb_alloc(sizeof(float) * 2 * LUT_N);
    if(!scratch || !lut) {
        set_drop(i, "out of memory for the bake scratch");
        return bake_end(max_px);
    }
    bool done = false;
    if(bake_item >= ITEM_RIB) {
        const orb_set_t * src = derive_src(i);
        int32_t r = src ? rs_step(s, src) : rib_step(s);
        if(r < 0) {
            set_drop(i, "out of memory in the ribbon bake");
            return bake_end(max_px);
        }
        done = r == 1;
    }
    else {
        int32_t n = item_n(i, bake_item);
        if(!bake_lut && bake_item <= ITEM_FRONT) {   /* a LUT of 2048 entries: a step */
            item_rows(s, bake_item, scratch, n, 0, 0);
            bake_lut = true;
        }
        else if(bake_row < n) {
            int32_t y1 = LV_MIN(n, bake_row + LV_MAX(1, BAKE_PX / n));
            item_rows(s, bake_item, scratch, n, bake_row, y1);
            bake_row = y1;
        }
        else {   /* a row of ring tiles per step (one tile: about a row's worth of pixels) */
            int32_t row_end = (bake_part / LV_MAX(1, s->g) + 1) * LV_MAX(1, s->g);
            do {
                if(!item_keep(s, bake_item, scratch, n, bake_part++, &done)) {
                    set_drop(i, "out of memory for the sprite pack");
                    return bake_end(max_px);
                }
            } while(!done && bake_part < row_end);
        }
    }
    if(done) {
        bake_row = 0;
        bake_part = 0;
        bake_lut = false;
        if(++bake_item == ITEM_COUNT) {   /* the scratch and field go before the cut, the chunks with it */
            bake_item = 0;
            orb_free(scratch);
            scratch = NULL;
            if(!set_cut_arena(i)) {
                set_drop(i, "out of memory for the sprite arena");
                return bake_end(max_px);
            }
            s->baked = true;
            kept = s->arena_size;
        }
    }
    size_t before = orb_comp_bytes();
    bool end = bake_end(max_px);
    kept += orb_comp_bytes() - before;
    if(!rebaking) {
        uint64_t ns = pace_now_ns() - t0;
        int32_t idle = max_px == INT32_MAX;
        if(!idle) cache_bake_record(bake_names[i], ns, kept);
        bake_ns[idle] += ns;
        bake_step_ns[idle] = LV_MAX(bake_step_ns[idle], ns);
    }
    return end;
}

float orb_bake_ms(bool idle, float * longest_ms)
{
    if(longest_ms) *longest_ms = (float)bake_step_ns[idle] / 1e6f;
    return (float)bake_ns[idle] / 1e6f;
}

size_t orb_mem_bytes(void)
{
    return mem_bytes;
}

size_t orb_comp_bytes(void)
{
    return comp && comp->buf ? comp->bytes + ALLOC_OVER : 0;
}

uint32_t orb_misses(void)
{
    return misses;
}

uint32_t orb_overflows(void)
{
    return overflows;
}

void orb_test_fail_alloc(uint32_t nth)
{
    fail_at = nth;
}

uint32_t orb_test_allocs(void)
{
    return allocs;
}

uint32_t orb_accent(orb_state_t state)
{
    return state < ORB_STATE_COUNT ? accents[state] : accents[ORB_IDLE];
}

/* ---- motion ---- */

/* t in 1/256 steps (integer channels). */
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

#if SIM_DEPTH == 16
/* A recolour (shell tints, ribbon layers) for RGB565, which keeps the top 5 / 6 bits: half a step up first, so it
 * rounds instead of truncating (the dark OFF glass read greener and darker than at RGB888, the ribbon ~8 levels
 * darker). */
static lv_color_t tint(uint32_t rgb)
{
    uint32_t r = LV_MIN(255u, (rgb >> 16 & 0xffu) + 4u), g = LV_MIN(255u, (rgb >> 8 & 0xffu) + 2u);
    return lv_color_make((uint8_t)r, (uint8_t)g, (uint8_t)LV_MIN(255u, (rgb & 0xffu) + 4u));
}
#else
static lv_color_t tint(uint32_t rgb)
{
    return lv_color_hex(rgb);
}
#endif

static float mixf(float a, float b, float t)
{
    return a + (b - a) * t;
}

static look_t look_now(const orb_t * o)
{
    const look_t * to = &looks[o->state];
    float t = (float)LV_CLAMP(0, o->blend, 1000) / 1000.0f;
    if(t >= 1.0f) return *to;
    look_t l = *to;
    /* Between figures the shell (halo, body, lip) settles before the ribbon fades through (frame_build), so a fading
     * frame redraws the ribbon's box, not the whole orb as well. */
    float ts = o->from.geo != to->geo ? smooth01(0.0f, FADE_FROM, t) : t;
    for(int i = 0; i < 3; i++) l.rgb[i] = mix_rgb(o->from.rgb[i], to->rgb[i], t);
    l.glow = mix_rgb(o->from.glow, to->glow, ts);
    l.body = mix_rgb(o->from.body, to->body, ts);
    l.speed = mixf(o->from.speed, to->speed, t);
    l.ribbon = mixf(o->from.ribbon, to->ribbon, t);
    l.level_opa = mixf(o->from.level_opa, to->level_opa, t);
    l.rglow = mixf(o->from.rglow, to->rglow, t);
    l.level_glow = mixf(o->from.level_glow, to->level_glow, t);
    l.light = mixf(o->from.light, to->light, t);
    l.level_light = mixf(o->from.level_light, to->level_light, t);
    l.glow_opa = mixf(o->from.glow_opa, to->glow_opa, ts);
    l.front_opa = mixf(o->from.front_opa, to->front_opa, ts);
    l.body_opa = mixf(o->from.body_opa, to->body_opa, ts);
    l.geo = t < 0.5f ? o->from.geo : to->geo;
    return l;
}

static bool set_ok(int32_t i)
{
    return (bake_mask & (1u << i)) != 0;
}

/* Nearest baked (or to be baked) size. */
static int32_t set_of(int32_t px)
{
    int32_t best = -1;
    for(int32_t i = 0; i < ORB_SIZES; i++) {
        if(!set_ok(i)) continue;
        if(best < 0 || LV_ABS(set_d(i) - px) < LV_ABS(set_d(best) - px)) best = i;
    }
    return best < 0 ? 0 : best;
}

/* The baked set nearest to set i (i itself once baked; i if none is): the 256 and 320 px sets bake after the boot, and
 * an orb asking for them meanwhile shows the nearest one baked. */
static int32_t set_shown(int32_t i)
{
    int32_t best = i;
    for(int32_t j = 0; j < ORB_SIZES && !set_at(i)->baked; j++) {
        if(!set_at(j)->baked) continue;
        if(best == i || LV_ABS(set_d(j) - set_d(i)) < LV_ABS(set_d(best) - set_d(i))) best = j;
    }
    return best;
}

/* The baked sets around the animated diameter and the weight of the larger one. */
static void sets_at(int32_t size, int8_t set[2], lv_opa_t weight[2])
{
    set[0] = (int8_t)set_of(size);
    set[1] = -1;
    weight[0] = LV_OPA_COVER;
    weight[1] = 0;
    int32_t lo = -1;
    for(int32_t i = 0; i < ORB_SIZES; i++) {
        if(!set_ok(i)) continue;
        if(lo >= 0 && size > set_d(lo) && size < set_d(i)) {
            int32_t f = (size - set_d(lo)) * 255 / (set_d(i) - set_d(lo));
            set[0] = (int8_t)lo;
            set[1] = (int8_t)i;
            weight[0] = (lv_opa_t)(255 - f);
            weight[1] = (lv_opa_t)f;
        }
        lo = i;
    }
}

/* Frames are compared and copied up to their last blit (a frame is ~9.3 KB, a typical one uses a fifth of it). */
static size_t frame_size(const frame_t * f)
{
    return offsetof(frame_t, blit) + f->n * sizeof(blit_t);
}

static bool frame_same(const frame_t * a, const frame_t * b)
{
    return a->n == b->n && !memcmp(a, b, frame_size(a));
}

static void frame_copy(frame_t * dst, const frame_t * src)
{
    lv_memcpy(dst, src, frame_size(src));
}

static void area_join(lv_area_t * u, const lv_area_t * a)
{
    if(u->x2 < u->x1) {
        *u = *a;
        return;
    }
    u->x1 = LV_MIN(u->x1, a->x1);
    u->y1 = LV_MIN(u->y1, a->y1);
    u->x2 = LV_MAX(u->x2, a->x2);
    u->y2 = LV_MAX(u->y2, a->y2);
}

/* Sprite sp (blit_t.k = k) of set `set`, its baked place moved by (x, y) px. */
static void blit_add(frame_t * f, int32_t set, int32_t k, const sprite_t * sp, float x, float y, float opa,
                     lv_color_t color)
{
    if(!sp->buf.data || opa < 2.0f / 255.0f) return;
    if(f->n >= BLIT_MAX) {   /* a missing layer: counted, fails --selftest and --bench */
        overflows++;
        return;
    }
    blit_t * b = &f->blit[f->n++];
    b->set = (int8_t)set;
    b->k = (uint16_t)k;
    b->opa = (lv_opa_t)LV_MIN(255, (int32_t)(255.0f * opa + 0.5f));
    b->color = color;
    b->pad = 0;
    b->area.x1 = (int32_t)floorf(x + 0.5f) + sp->x;
    b->area.y1 = (int32_t)floorf(y + 0.5f) + sp->y;
    b->area.x2 = b->area.x1 + (int32_t)sp->buf.header.w - 1;
    b->area.y2 = b->area.y1 + (int32_t)sp->buf.header.h - 1;
    int32_t m = LV_MAX(LV_MAX(-b->area.x1, b->area.x2 + 1), LV_MAX(-b->area.y1, b->area.y2 + 1));
    f->box_max = (int16_t)LV_MAX(f->box_max, m);
    area_join(&f->box, &b->area);
}

/* The light level of a knot at twist angle a = t_k + twist: on the front-facing half of the twist (most face on), and
 * the specular sweep's window cos(a - SPEC_AT) ^ 4 there. */
static float light_at(float a)
{
    float sa = sinf(a), ca = cosf(a);
    float front = smooth01(-0.2f, 0.9f, sa), c = ca * 0.65998f + sa * 0.75128f;   /* cos, sin SPEC_AT */
    float sp = c > 0.0f ? c * c * c * c : 0.0f;
    return (FRONT_LIFT + SPEC * sp) * front;
}

/* The ribbon of geometry gi at set si, weight gw (crossfades), moved dx px: its layers recoloured with the look, then
 * each knot tile at the light level of its knot. */
static void ribbon_add(frame_t * f, int32_t si, int32_t gi, const look_t * l, float gw, float ribbon, float rglow,
                       float light, float twist, float dx)
{
    const orb_set_t * s = set_at(si);
    const ribbon_t * rb = &s->rib[gi];
    const lv_color_t col[RL_COUNT] = { tint(l->glow), tint(mix_rgb(l->rgb[1], DEEP_RGB, RIM_DEEP)),
                                       tint(mix_rgb(l->rgb[1], 0xffffff, LUM_LIFT)),
                                       tint(mix_rgb(l->rgb[0], 0xffffff, END_LIFT)) };
    const float opa[RL_COUNT] = { rglow * gw, ribbon * gw, ribbon * gw, ribbon * gw };
    for(int32_t ly = 0; ly < RL_COUNT; ly++) {
        for(int32_t i = 0; i < s->rg * s->rg; i++) {
            blit_add(f, si, K_LAYER + (gi * RL_COUNT + ly) * RIB_G * RIB_G + i, &rb->layer[ly][i], dx, 0.0f, opa[ly],
                     col[ly]);
        }
    }
    for(int32_t k = 0; k < s->knots; k++) {
        float a = light * light_at(TWO_PI * (float)k / (float)s->knots + twist) * ribbon * gw;
        blit_add(f, si, K_LIGHT + gi * KNOTS_MAX + k, &rb->light[k], dx, 0.0f, a, lv_color_white());
    }
}

/* A size crossfade's handover at weight w1 of the larger set (ribbon, inner glow, lip, halo, highlight): the smaller
 * set's until half way, the larger one's from there (out[0] + out[1] = 1), so neither two contours 16-64 px apart nor a
 * gap (no ribbon at all) ever show, and no frame draws two ribbons (a dissolve over 45-55 % cost a 176 -> 96 px frame
 * 18 ms); the bodies crossfade by weight. */
static void handover(lv_opa_t w1, float out[2])
{
    out[1] = w1 >= 128 ? 1.0f : 0.0f;
    out[0] = 1.0f - out[1];
}

static bool comp_free_for(const orb_t * o);

/* Whether the crossfade at the animated size has a set from COMP_SLICE_PX up but the comp buffer is not available to
 * o (out of memory, too small, owned by another orb, or the orb moved since the last update: slices need a still
 * box): a two-shell frame would then hold LVGL for 35-50 ms in one tick, so the frame shows the nearest set alone (it
 * snaps half way). */
static bool fade_solo(const orb_t * o, const frame_t * f)
{
    if(f->set[1] < 0 || set_d(f->set[1]) < S(COMP_SLICE_PX)) return false;
    return !comp || !comp->buf || set_d(f->set[1]) / 2 + 2 > comp->side / 2 || !comp_free_for(o) || !o->still;
}

static void frame_build(orb_t * o, frame_t * f)
{
    lv_memzero(f, offsetof(frame_t, blit));
    f->box = (lv_area_t){ 0, 0, -1, -1 };
    look_t l = look_now(o);
    f->state = (uint8_t)o->state;
    sets_at(o->size, f->set, f->weight);
    if(fade_solo(o, f)) {
        f->set[0] = (int8_t)set_of(o->size);
        f->set[1] = -1;
        f->weight[0] = LV_OPA_COVER;
        f->weight[1] = 0;
    }
    for(int si = 0; si < 2; si++) {
        if(f->set[si] >= 0) f->set[si] = (int8_t)set_shown(f->set[si]);
    }
    if(f->set[1] >= 0 && (f->set[1] == f->set[0] || set_d(f->set[1]) < set_d(f->set[0]))) {
        if(f->weight[1] >= 128) f->set[0] = f->set[1];   /* both stand in for one: the nearer alone */
        f->set[1] = -1;
        f->weight[0] = LV_OPA_COVER;
        f->weight[1] = 0;
    }
    float pv = (float)o->poke / 1000.0f;
    float bump = 4.0f * pv * (1.0f - pv);                 /* 0 at rest, 1 at the top of the bounce, < 0 when it dips */
    float lvl = o->level;
    for(int si = 0; si < 2; si++) {
        if(f->set[si] >= 0 && set_at(f->set[si])->baked) f->baked |= (uint8_t)(1u << f->set[si]);
    }
    f->body = tint(l.body);
    f->glow = tint(l.glow);
    f->glow_opa = (lv_opa_t)lroundf(255.0f * LV_CLAMP(0.0f, l.glow_opa, 1.0f));
    f->front_opa = (lv_opa_t)lroundf(255.0f * LV_CLAMP(0.0f, l.front_opa, 1.0f));
    f->body_opa = (lv_opa_t)lroundf(255.0f * LV_CLAMP(0.0f, l.body_opa, 1.0f));
    f->glint = (lv_opa_t)lroundf(255.0f * LV_CLAMP(0.0f, bump, 1.0f));
    for(int i = 0; i < 3; i++) f->rgb[i] = l.rgb[i];
    if(f->set[1] < 0 && set_d(f->set[0]) <= S(HOP_PX)) {
        f->hop = (int32_t)lroundf(-0.05f * (float)set_d(f->set[0]) * bump);
    }
    float ribbon = LV_CLAMP(0.0f, l.ribbon + l.level_opa * (2.0f * lvl - 1.0f), 1.0f);
    if(ribbon < 2.0f / 255.0f) return;
    f->ribbon_opa = (lv_opa_t)lroundf(255.0f * ribbon);
    float rglow = ribbon * LV_CLAMP(0.0f, l.rglow + l.level_glow * lvl, 1.0f);
    float light = (l.light + l.level_light * lvl) * (1.0f + 0.8f * LV_MAX(0.0f, bump));
    float shake = 0.0f;
    if(o->state == ORB_ERROR) {
        float te = (float)o->error_ms / 1000.0f;
        shake = 0.035f * sinf(31.4159f * te) * expf(-te / 0.25f);
    }
    /* Geometries: a state change between figures fades through (the old one out over the first half of the lerp, the
     * new one in over the second), so a frame draws one figure: both at once cost a 320 px frame 27-29 ms. Sets: a
     * size crossfade hands the ribbon over from the smaller set to the larger half way (handover). */
    float gw[GEO_COUNT] = { 0.0f, 0.0f };
    float bt = (float)LV_CLAMP(0, o->blend, 1000) / 1000.0f;
    const float mid = 0.5f * (FADE_FROM + FADE_TO);
    if(o->from.geo == looks[o->state].geo || bt >= 1.0f) gw[looks[o->state].geo] = 1.0f;
    else if(bt < mid) gw[o->from.geo] = 1.0f - smooth01(FADE_FROM, mid, bt);
    else gw[looks[o->state].geo] = smooth01(mid, FADE_TO, bt);
    float sw[2] = { 1.0f, 0.0f };
    if(f->set[1] >= 0) handover(f->weight[1], sw);
    f->hole = 1.0f;
    for(int si = 0; si < 2; si++) {
        if(f->set[si] < 0 || sw[si] <= 0.0f) continue;
        for(int32_t g = 0; g < GEO_COUNT; g++) {
            if(gw[g] <= 0.0f) continue;
            ribbon_add(f, f->set[si], g, &l, gw[g] * sw[si], ribbon, rglow, light, o->twist,
                       shake * (float)set_d(f->set[si]));
            f->hole = LV_MIN(f->hole, geo_hole[g]);
            f->reach = LV_MAX(f->reach, geo_reach[g] + fabsf(shake));
        }
    }
    f->geo = (uint8_t)(gw[GEO_THINK] > gw[GEO_RIBBON] ? GEO_THINK : GEO_RIBBON);
    f->chain_set = (uint8_t)(sw[1] > sw[0] ? f->set[1] : f->set[0]);
}

/* ---- object ---- */

static void sphere_centre(const orb_t * o, int32_t hop, int32_t * cx, int32_t * cy)
{
    lv_area_t c;
    lv_obj_get_coords(o->obj, &c);
    *cx = c.x1 + lv_area_get_width(&c) / 2;
    *cy = c.y1 + lv_area_get_height(&c) / 2 + hop;
}

/* An A8 sprite recoloured, unless it misses the area being redrawn (lv_draw_image would still queue a task). */
static bool draw_a8(lv_layer_t * layer, const lv_draw_buf_t * buf, const lv_area_t * a, lv_color_t color, int32_t opa)
{
    lv_area_t clip;
    if(opa < 2 || !buf->data || !theme_area_intersect(&clip, a, &layer->_clip_area)) return false;
    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = buf;
    d.recolor = color;
    d.opa = (lv_opa_t)LV_MIN(opa, 255);
    lv_draw_image(layer, &d, a);
    return true;
}

static void draw_sprite(lv_layer_t * layer, const sprite_t * sp, int32_t x, int32_t y, lv_color_t color, int32_t opa)
{
    if(!sp->buf.data) return;
    lv_area_t a = { x + sp->x, y + sp->y, x + sp->x + (int32_t)sp->buf.header.w - 1,
                    y + sp->y + (int32_t)sp->buf.header.h - 1 };
    draw_a8(layer, &sp->buf, &a, color, opa);
}

static void draw_ring(lv_layer_t * layer, const ring_t * r, int32_t x, int32_t y, lv_color_t color, int32_t opa)
{
    for(int32_t i = 0; i < r->n; i++) draw_sprite(layer, &r->tile[i], x, y, color, opa);
}

/* The body of set s: its ring tiles, and its flat middle tiles as the one flat tile drawn at each of their places,
 * clipped to the place (33 K bytes of sprite less at 320 px). */
static void draw_body(lv_layer_t * layer, const orb_set_t * s, int32_t x, int32_t y, lv_color_t color, int32_t opa)
{
    draw_ring(layer, &s->body, x, y, color, opa);
    if(!s->flat.buf.data) return;
    lv_area_t clip = layer->_clip_area;
    int32_t n = s->d + 2, c = n / 2;
    for(int32_t ty = 1; ty < s->g - 1; ty++) {
        for(int32_t tx = 1; tx < s->g - 1; tx++) {
            if(!body_middle(s, tx, ty)) continue;
            int32_t w, h, x0 = tile_x(n, s->g, tx, &w) - c + x, y0 = tile_x(n, s->g, ty, &h) - c + y;
            lv_area_t place = { x0, y0, x0 + w - 1, y0 + h - 1 };
            if(!theme_area_intersect(&layer->_clip_area, &place, &clip)) continue;
            lv_area_t a = { x0, y0, x0 + (int32_t)s->flat.buf.header.w - 1, y0 + (int32_t)s->flat.buf.header.h - 1 };
            draw_a8(layer, &s->flat.buf, &a, color, opa);
        }
    }
    layer->_clip_area = clip;
}

static const sprite_t * blit_sprite(const blit_t * b)
{
    const orb_set_t * s = set_at(b->set);
    if(b->k >= K_LIGHT) return &s->rib[(b->k - K_LIGHT) / KNOTS_MAX].light[(b->k - K_LIGHT) % KNOTS_MAX];
    int32_t i = b->k - K_LAYER, per = RL_COUNT * RIB_G * RIB_G;
    return &s->rib[i / per].layer[i % per / (RIB_G * RIB_G)][i % (RIB_G * RIB_G)];
}

/* The comp buffer copied opaque where it meets the area being redrawn. */
static void comp_copy(lv_layer_t * layer)
{
    lv_area_t clip = layer->_clip_area, c;
    if(!theme_area_intersect(&c, &clip, &comp->box)) return;
    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = comp->buf;
    lv_area_t a = { comp->box.x1, comp->box.y1, comp->box.x1 + comp->side - 1, comp->box.y1 + comp->side - 1 };
    layer->_clip_area = c;
    lv_draw_image(layer, &d, &a);
    layer->_clip_area = clip;
}

/* The parts of frame f (DRAW_*) around (cx, cy); returns the ribbon sprites drawn. Crossfading sets draw their bodies
 * by weight (the larger one over the smaller at weight a is drawn at (1 - a) / (1 - m a), m the middle's opacity, which
 * keeps the clear middle as it is: plain weights lightened it ~5 levels mid-way, selftest 35), and hand the inner glow,
 * lip, halo and highlight over like the ribbon (handover: never two contours at once). An unbaked set (a miss) is left
 * out and the other drawn at full weight. DRAW_BODY includes the inner glow, the lip and the highlight (all clear of
 * the ribbon), DRAW_GLOW is the halo, DRAW_FRONT the poke glint. DRAW_BASE: the comp buffer's base (backdrop, body,
 * inner glow, lip and highlight) copied opaque in place of DRAW_BODY. */
static uint32_t draw_frame(lv_layer_t * layer, const frame_t * f, int32_t cx, int32_t cy, uint32_t parts)
{
    uint32_t blits = 0;
    bool both = f->set[1] >= 0 && set_at(f->set[0])->baked && set_at(f->set[1])->baked;
    float hw[2] = { 1.0f, 1.0f };
    if(both) handover(f->weight[1], hw);
    if(parts & DRAW_BASE) comp_copy(layer);
    for(int si = 0; si < 2; si++) {
        if(f->set[si] < 0 || !set_at(f->set[si])->baked) continue;
        const orb_set_t * s = set_at(f->set[si]);
        int32_t w = (int32_t)lroundf(255.0f * hw[si]);
        if((parts & DRAW_BODY) && both && si == 1) {   /* over the smaller body: the middle keeps its opacity */
            float a = (float)f->weight[0] / 255.0f, m = BODY_IN * (float)f->body_opa / 255.0f;
            draw_body(layer, s, cx, cy, f->body, (int32_t)lroundf((float)f->body_opa * (1.0f - a) / (1.0f - m * a)));
        }
        else if(parts & DRAW_BODY) {
            draw_body(layer, s, cx, cy, f->body, f->body_opa * (both ? f->weight[si] : LV_OPA_COVER) / 255);
        }
        if(parts & DRAW_BODY) {
            draw_ring(layer, &s->inner, cx, cy, tint(INNER_RGB), f->glow_opa * w / 255);
            draw_ring(layer, &s->front, cx, cy, lv_color_white(), f->front_opa * w / 255);
            draw_sprite(layer, &s->hl, cx, cy, lv_color_white(), f->front_opa * w / 255);
        }
        if(parts & DRAW_GLOW) draw_ring(layer, &s->glow, cx, cy, f->glow, f->glow_opa * w / 255);
    }
    for(uint32_t i = 0; (parts & DRAW_RIBBON) && i < f->n; i++) {
        const blit_t * b = &f->blit[i];
        if(!set_at(b->set)->baked) continue;
        lv_area_t a = b->area;
        lv_area_move(&a, cx, cy);
        if(draw_a8(layer, &blit_sprite(b)->buf, &a, b->color, b->opa)) blits++;
    }
    for(int si = 0; si < 2 && (parts & DRAW_FRONT); si++) {
        if(f->set[si] < 0 || !set_at(f->set[si])->baked) continue;
        const orb_set_t * s = set_at(f->set[si]);
        int32_t w = (int32_t)lroundf(255.0f * hw[si]);
        draw_sprite(layer, &s->glint, cx, cy, lv_color_white(), f->glint * w / 255);
    }
    return blits;
}

/* Half side of the square around frame f's larger sphere (everything but the halo lies inside). */
static int32_t sphere_half(const frame_t * f)
{
    int32_t h = 0;
    for(int si = 0; si < 2; si++) {
        if(f->set[si] >= 0) h = LV_MAX(h, set_d(f->set[si]) / 2 + 2);
    }
    return h;
}

/* The glow (the halo) of frame f where the area being redrawn lies outside the comp box: a sliced frame holds the rest
 * inside it. */
static void draw_halo_outside(lv_layer_t * layer, const frame_t * f, int32_t cx, int32_t cy)
{
    lv_area_t clip = layer->_clip_area, b = comp->box;
    const lv_area_t r[4] = { { clip.x1, clip.y1, clip.x2, b.y1 - 1 }, { clip.x1, b.y2 + 1, clip.x2, clip.y2 },
                             { clip.x1, b.y1, b.x1 - 1, b.y2 }, { b.x2 + 1, b.y1, clip.x2, b.y2 } };
    for(int i = 0; i < 4; i++) {
        if(!theme_area_intersect(&layer->_clip_area, &r[i], &clip)) continue;
        draw_frame(layer, f, cx, cy, DRAW_GLOW);
    }
    layer->_clip_area = clip;
}

/* Whether the owner's base holds what frame f needs under its halo, ribbon and highlight: the same set alone, the same
 * body (colour and opacity), glow opacity (the inner glow), front opacity (the lip) and centre (a hop is drawn
 * directly). */
static bool base_fits(const orb_t * o, const frame_t * f)
{
    if(!comp || comp->owner != o || comp->kind != COMP_BASE || !comp->ok || comp->bypass) return false;
    if(f->set[1] >= 0 || f->set[0] != comp->set || f->hop != 0 || !lv_color_eq(f->body, comp->body) ||
       f->body_opa != comp->body_opa || f->glow_opa != comp->glow_opa || f->front_opa != comp->front_opa) {
        return false;
    }
    int32_t cx, cy;
    sphere_centre(o, 0, &cx, &cy);
    return cx == comp->cx && cy == comp->cy;
}

/* Whether the comp buffer holds o's shown sliced frame around the sphere's centre of now (after a host move it is
 * drawn directly: the copy would show where the orb was). */
static bool frame_fits(const orb_t * o)
{
    if(!comp || comp->owner != o || comp->kind != COMP_FRAME || !comp->ok || comp->bypass) return false;
    int32_t cx, cy;
    sphere_centre(o, o->frame.hop, &cx, &cy);
    return cx == comp->cx && cy == comp->cy;
}

/* Whether the area being redrawn misses all the orb draws: the disk and its halo (to d / 2 + halo_px(d) of the larger
 * set, plus 2 px) around the sphere centre, e.g. a neighbour's redraw reaching only a corner of its square. */
static bool clip_misses(const lv_layer_t * layer, const frame_t * f, int32_t cx, int32_t cy)
{
    int32_t r = 0;
    for(int si = 0; si < 2; si++) {
        if(f->set[si] >= 0) r = LV_MAX(r, set_d(f->set[si]) / 2 + halo_px(set_d(f->set[si])) + 2);
    }
    const lv_area_t * c = &layer->_clip_area;
    int32_t dx = LV_MAX(0, LV_MAX(c->x1 - cx, cx - c->x2)), dy = LV_MAX(0, LV_MAX(c->y1 - cy, cy - c->y2));
    return dx * dx + dy * dy > r * r;
}

static void draw_cb(lv_event_t * e)
{
    orb_t * o = lv_event_get_user_data(e);
    lv_layer_t * layer = lv_event_get_layer(e);
    bool render = comp && comp->rendering && comp->owner == o;
    if(comp && comp->rendering && !render && lv_obj_get_parent(o->obj) == lv_obj_get_parent(comp->owner->obj) &&
       lv_obj_get_index(o->obj) > lv_obj_get_index(comp->owner->obj)) {
        return;   /* an orb above the owner is not part of what lies behind it */
    }
    if(render && comp->kind == COMP_BASE) {   /* the base: the body of its set over the screen */
        draw_body(layer, set_at(comp->set), comp->cx, comp->cy, comp->body, comp->body_opa);
        draw_ring(layer, &set_at(comp->set)->inner, comp->cx, comp->cy, tint(INNER_RGB), comp->glow_opa);
        draw_ring(layer, &set_at(comp->set)->front, comp->cx, comp->cy, lv_color_white(), comp->front_opa);
        draw_sprite(layer, &set_at(comp->set)->hl, comp->cx, comp->cy, lv_color_white(), comp->front_opa);
        return;
    }
    const frame_t * f = render ? &comp->pending : &o->frame;
    int32_t cx, cy;
    sphere_centre(o, f->hop, &cx, &cy);
    bool any = false, all = true;
    for(int si = 0; si < 2; si++) {
        if(f->set[si] < 0) continue;
        any = any || set_at(f->set[si])->baked;
        all = all && set_at(f->set[si])->baked;
    }
    if(!all) misses++;   /* gated like cache_icon_misses; the baked set of a crossfade is still drawn */
    if(!any) return;
    if(render) {
        draw_frame(layer, f, cx, cy, DRAW_ALL);
        return;
    }
    if(clip_misses(layer, f, cx, cy)) return;   /* no draw tasks for transparent corners */
    o->drew_base = false;
    if(frame_fits(o)) {   /* a sliced frame */
        comp_copy(layer);
        draw_halo_outside(layer, f, cx, cy);
        o->blits = 0;
        return;
    }
    o->drew_base = base_fits(o, f);
    o->blits = draw_frame(layer, f, cx, cy, o->drew_base ? DRAW_BASE | DRAW_GLOW | DRAW_RIBBON | DRAW_FRONT : DRAW_ALL);
}

static void ext_cb(lv_event_t * e)
{
    orb_t * o = lv_event_get_user_data(e);
    lv_event_set_ext_draw_size(e, o->ext);
}

/* The comp buffer holds the screen under its box opaque (a base, or a whole sliced frame), so inside the box nothing
 * under the orb needs drawing. */
static void cover_cb(lv_event_t * e)
{
    orb_t * o = lv_event_get_user_data(e);
    if(!comp || comp->owner != o || !comp->ok || comp->bypass || comp->rendering) return;
    if(comp->kind == COMP_BASE ? !base_fits(o, &o->frame) : !frame_fits(o)) return;
    const lv_area_t * a = lv_event_get_cover_area(e);
    if(a->x1 >= comp->box.x1 && a->y1 >= comp->box.y1 && a->x2 <= comp->box.x2 && a->y2 <= comp->box.y2) {
        cache_cover_force(e);
    }
}

static void comp_release(orb_t * o)
{
    if(!comp || comp->owner != o) return;
    comp->owner = NULL;
    comp->kind = COMP_NONE;
    comp->ok = false;
    comp->step = 0;
}

static void delete_cb(lv_event_t * e)
{
    orb_t * o = lv_event_get_user_data(e);
    comp_release(o);
    spring_stop(&o->blend);
    spring_stop(&o->size);
    spring_stop(&o->poke);
    orb_free(o);
}

/* Room outside the object for the halo of the larger set drawn and, up to HOP_PX, the hop (the shake moves only the
 * ribbon, which stays inside the lip). Measured from the baked diameter, so it is right before the set is baked too.
 * A smaller extent invalidates the old one first: refreshing the ext draw size invalidates only the new one, which
 * would leave the ring between them showing the larger set. */
static void ext_update(orb_t * o, const frame_t * f)
{
    int32_t r = 0;
    for(int si = 0; si < 2; si++) {
        if(f->set[si] < 0) continue;
        int32_t d = set_d(f->set[si]);
        r = LV_MAX(r, d / 2 + halo_px(d) + (d <= S(HOP_PX) ? (int32_t)lroundf(0.06f * (float)d) : 0) + 2);
    }
    int32_t ext = LV_MAX(0, r - o->px / 2);
    if(ext == o->ext) return;
    if(ext < o->ext) lv_obj_invalidate(o->obj);
    o->ext = ext;
    lv_obj_refresh_ext_draw_size(o->obj);
}


static void frame_show(orb_t * o, const frame_t * f)
{
    frame_copy(&o->frame, f);
}

/* Invalidates the object's draw area as the comp box and the four strips of the halo ring around it: the box passes
 * the cover check (one area larger than the box would make LVGL draw the backdrop under all of it first). */
static void invalidate_split(orb_t * o)
{
    lv_area_t a, b = comp->box;
    lv_obj_get_coords(o->obj, &a);
    lv_area_increase(&a, o->ext, o->ext);
    const lv_area_t r[5] = { b, { a.x1, a.y1, a.x2, b.y1 - 1 }, { a.x1, b.y2 + 1, a.x2, a.y2 },
                             { a.x1, b.y1, b.x1 - 1, b.y2 }, { b.x2 + 1, b.y1, a.x2, b.y2 } };
    for(int i = 0; i < 5; i++) {
        if(r[i].x1 <= r[i].x2 && r[i].y1 <= r[i].y2) lv_obj_invalidate_area(o->obj, &r[i]);
    }
}

/* Shows f directly (or over the base): invalidates what differs from the shown frame, the whole orb when the shell
 * changed, else the box of the ribbon sprites that changed and the glint (one area: strips would cost each sprite
 * crossing them a second draw task, more than the corners they spare). */
static bool frame_present(orb_t * o, const frame_t * f)
{
    frame_t * old = &o->frame;
    if(frame_same(f, old)) return false;
    if(memcmp(f, old, offsetof(frame_t, glint)) != 0) {
        bool split = base_fits(o, f) && old->set[0] == f->set[0] && old->set[1] < 0 && old->hop == 0;
        ext_update(o, f);
        if(split) invalidate_split(o);
        else lv_obj_invalidate(o->obj);
        frame_show(o, f);
        return true;
    }
    /* The same blits but some changed (the light's knot tiles, the glow while the level moves): only those boxes;
     * else the box of all of them, old and new. */
    lv_area_t box = { 0, 0, -1, -1 };
    if(f->n == old->n) {
        for(uint32_t i = 0; i < f->n; i++) {
            if(memcmp(&f->blit[i], &old->blit[i], sizeof(blit_t)) == 0) continue;
            area_join(&box, &f->blit[i].area);
            area_join(&box, &old->blit[i].area);
        }
    }
    else {
        box = old->box;
        if(f->box.x2 >= f->box.x1) area_join(&box, &f->box);
    }
    if(f->glint != old->glint) {
        for(int si = 0; si < 2; si++) {
            if(f->set[si] < 0 || !set_at(f->set[si])->glint.buf.data) continue;
            const sprite_t * g = &set_at(f->set[si])->glint;
            lv_area_t a = { g->x, g->y, g->x + (int32_t)g->buf.header.w - 1, g->y + (int32_t)g->buf.header.h - 1 };
            area_join(&box, &a);
        }
    }
    frame_show(o, f);
    if(box.x2 < box.x1) return true;
    int32_t cx, cy;
    sphere_centre(o, f->hop, &cx, &cy);
    lv_area_move(&box, cx, cy);
    lv_obj_invalidate_area(o->obj, &box);
    return true;
}

/* ---- comp buffer ---- */

/* After each set's bake (or drop): the buffer for the largest set from COMP_BASE_PX up in the mask, once that set is
 * baked (out of memory: no comp, every orb draws directly). */
static void comp_alloc(void)
{
    int32_t big = -1;
    for(int32_t i = 0; i < ORB_SIZES; i++) {
        if(set_ok(i) && sizes[i] >= COMP_BASE_PX) big = i;
    }
    if(big < 0 || !set_at(big)->baked || comp->buf) return;
    int32_t d = set_d(big);
    comp->side = 2 * (d / 2 + 2);
    uint32_t stride = lv_draw_buf_width_to_stride((uint32_t)comp->side, CACHE_CF_OPAQUE);
    comp->bytes = (size_t)stride * (size_t)comp->side;
    comp->rows = orb_alloc((size_t)(comp->side + 1) * sizeof(int32_t));
    comp->mem = comp->rows ? orb_alloc(comp->bytes) : NULL;   /* ORB_ALIGNed, so LV_DRAW_BUF_ALIGNed */
    if(!comp->mem) {
        LV_LOG_ERROR("orb: out of memory for the comp buffer: orbs draw directly");
        orb_free(comp->rows);
        comp->rows = NULL;
        return;
    }
    lv_draw_buf_init(&comp->hdr, (uint32_t)comp->side, (uint32_t)comp->side, CACHE_CF_OPAQUE, stride, comp->mem,
                     (uint32_t)comp->bytes);
    comp->buf = &comp->hdr;
}

/* Whether the comp buffer is free for o: no owner, o itself, an owner no longer ticked, or a smaller one (a large orb
 * gains the most from it, e.g. the voice sheet's over the Home header's); the old owner then draws directly. */
static bool comp_free_for(const orb_t * o)
{
    return !comp->owner || comp->owner == o || lv_tick_elaps(comp->tick_ms) >= COMP_IDLE_MS || o->px > comp->owner->px;
}

/* Whether o may use the comp buffer for frame f (it takes the buffer if it is free). */
static bool comp_take(orb_t * o, const frame_t * f)
{
    if(!comp->buf || sphere_half(f) > comp->side / 2 || !comp_free_for(o)) return false;
    if(comp->owner != o) {
        comp_release(comp->owner);
        comp->owner = o;
    }
    comp->tick_ms = lv_tick_get();
    return true;
}

/* Renders rows y0 .. y1 - 1 of the comp box: the active screen (and the orb's own screen if it is a layer above it),
 * the owner drawing its base body or the pending frame (draw_cb). */
static void comp_render(orb_t * o, int32_t y0, int32_t y1)
{
    lv_area_t a = comp->box;
    a.y1 = comp->box.y1 + y0;
    a.y2 = comp->box.y1 + y1 - 1;
    lv_obj_t * scr = lv_obj_get_screen(o->obj), * act = lv_screen_active();
    comp->rendering = true;
    if(scr != act) cache_render(act, comp->buf, comp->box.x1, comp->box.y1, &a);
    cache_render(scr, comp->buf, comp->box.x1, comp->box.y1, &a);
    comp->rendering = false;
}

/* Places the comp box, the square around frame f's larger sphere (not the buffer's side: what else lies around a
 * smaller orb stays out of the snapshot), centred on the sphere centre of the moment; the layout first, so a
 * just-placed object is not rendered around its old coordinates. */
static void comp_place(orb_t * o, const frame_t * f, int32_t hop)
{
    int32_t h = sphere_half(f);
    lv_obj_update_layout(o->obj);
    sphere_centre(o, hop, &comp->cx, &comp->cy);
    comp->box = (lv_area_t){ comp->cx - h, comp->cy - h, comp->cx + h - 1, comp->cy + h - 1 };
}

/* Row bands of sliced frame f (sphere centre at the box centre), cut so each takes about the same work: a row costs its
 * width (the backdrop), five times its chord through the shell (the layers blended there) and three times the ribbon
 * sprite pixels on it. */
static void comp_cuts(const frame_t * f)
{
    int32_t side = lv_area_get_height(&comp->box), half = side / 2, h = sphere_half(f);
    int32_t * rows = comp->rows;
    lv_memzero(rows, (size_t)(side + 1) * sizeof(int32_t));
    for(uint32_t i = 0; i < f->n; i++) {   /* ribbon width per row, as a difference array */
        const lv_area_t * a = &f->blit[i].area;
        int32_t y1 = LV_CLAMP(0, a->y1 + half, side), y2 = LV_CLAMP(0, a->y2 + half + 1, side);
        rows[y1] += lv_area_get_width(a);
        rows[y2] -= lv_area_get_width(a);
    }
    float total = 0.0f, acc = 0.0f, ribbon = 0.0f;
    for(int pass = 0; pass < 2; pass++) {
        int32_t k = 1;
        ribbon = 0.0f;
        for(int32_t y = 0; y < side && (pass == 0 || k < comp->slices); y++) {
            float dy = (float)(y - half) + 0.5f;
            ribbon += (float)rows[y];
            float c = (float)side + 5.0f * sqrtf(LV_MAX(0.0f, (float)(h * h) - dy * dy)) + 3.0f * ribbon;
            if(pass == 0) {
                total += c;
                continue;
            }
            acc += c;
            if(acc * (float)comp->slices >= total * (float)k) comp->cut[k++] = y + 1;
        }
        if(pass == 1) {
            while(k <= comp->slices) comp->cut[k++] = side;
        }
    }
    comp->cut[0] = 0;
}

/* One step of a sliced frame (a crossfade with a set from COMP_SLICE_PX up, a body lerp at such a set, and the settled
 * frame after either): a new frame starts from f once the last one is shown (nothing to do if f equals the shown
 * frame), each step renders a row band of its box, the last shows it: the box and the strips around it invalidated
 * apart (invalidate_split), so the box passes the cover check and only the strips redraw the backdrop; a smaller extent
 * invalidates the old one first (ext_update, at the end of a shrink). Returns whether the shown frame changed. */
static bool comp_slice(orb_t * o, const frame_t * f)
{
    if(comp->kind != COMP_FRAME || comp->step == 0) {   /* new content (a half-rendered base is dropped) */
        if(frame_same(f, &o->frame)) return false;
        frame_copy(&comp->pending, f);
        comp->kind = COMP_FRAME;
        comp->ok = false;
        comp->step = 0;
        comp->slices = f->set[1] >= 0 ? COMP_SLICES : COMP_SLICES_BODY;
        comp_place(o, f, f->hop);
        comp_cuts(f);
    }
    comp_render(o, comp->cut[comp->step], comp->cut[comp->step + 1]);
    if(++comp->step < comp->slices) return false;
    comp->step = 0;
    comp->ok = true;
    ext_update(o, &comp->pending);
    invalidate_split(o);
    frame_show(o, &comp->pending);
    return true;
}

/* One step of the base for frame f (its set alone, no hop): the box around the centre, the body over the screen. */
static void comp_base_step(orb_t * o, const frame_t * f)
{
    if(comp->kind != COMP_BASE || comp->step == 0) {   /* new content (a half-rendered sliced frame is dropped) */
        comp->kind = COMP_BASE;
        comp->ok = false;
        comp->step = 0;
        comp->set = f->set[0];
        comp->body = f->body;
        comp->glow_opa = f->glow_opa;
        comp->front_opa = f->front_opa;
        comp->body_opa = f->body_opa;
        comp_place(o, f, 0);
    }
    int32_t side = lv_area_get_height(&comp->box);
    comp_render(o, side * comp->step / BASE_STEPS, side * (comp->step + 1) / BASE_STEPS);
    if(++comp->step < BASE_STEPS) return;
    comp->step = 0;
    comp->ok = true;
}

/* Builds the next frame and shows it: directly, over the base, or in slices. The comp owner renders a missing base
 * (after a move, a resize, a body change, a crossfade, a backdrop change, or when the orb comes back on screen) one row
 * band per call while the shown frame holds, and the new frame follows over it the call after (the first frame of a
 * new orb is drawn directly). A hidden orb, or one off the active screen, gives the buffer up and builds no frame,
 * unless orb_dabs() was read in its last READ_TTL updates (then the frame is built, not drawn); one no longer ticked
 * loses the buffer to the next orb that needs it (comp_take). */
static bool update(orb_t * o)
{
    lv_obj_t * scr = lv_obj_get_screen(o->obj);
    bool vis = lv_obj_is_visible(o->obj) &&
               (scr == lv_screen_active() || scr == lv_layer_top() || scr == lv_layer_sys());
    if(!vis) {
        comp_release(o);
        if(!o->read_ttl) return false;   /* dirty stays set: the change is drawn once the orb is visible again */
        o->read_ttl--;   /* orb_dabs() / orb_info() readers (the Lab's live variant) see it move: built, not drawn */
        frame_build(o, &o->next);
        if(frame_same(&o->next, &o->frame)) return false;
        ext_update(o, &o->next);   /* the shown frame's sets: frame_present skips an equal frame once visible */
        frame_show(o, &o->next);
        return true;
    }
    o->dirty = false;
    int32_t cx, cy;
    sphere_centre(o, 0, &cx, &cy);
    bool moved = cx != o->cx || cy != o->cy;
    o->cx = cx;
    o->cy = cy;
    o->still = moved ? 0 : (uint8_t)LV_MIN(o->still + 1, 255);
    if(moved && comp && comp->owner == o && comp->kind == COMP_FRAME) {   /* a sliced frame for where the orb was */
        if(comp->ok) lv_obj_invalidate_area(lv_obj_get_screen(o->obj), &comp->box);
        comp->kind = COMP_NONE;
        comp->ok = false;
        comp->step = 0;
    }
    if(moved && comp && comp->owner == o && comp->kind == COMP_BASE && comp->step > 0) {   /* a base half rendered */
        comp->ok = false;                                                                  /* in the old box */
        comp->step = 0;
    }
    frame_t * f = &o->next;
    if(comp && comp->owner == o) comp->tick_ms = lv_tick_get();
    frame_build(o, f);
    if(!comp) return frame_present(o, f);
    /* Sliced: a frame half done; a crossfade with a large set, or a body lerp at one; the first frame after one whose
     * shell differs from the sliced frame shown while it still has a set from COMP_SLICE_PX up (a whole-orb redraw at
     * 320 px would cost ~20 ms in one tick; below it a direct frame is cheaper than four sliced ticks). */
    bool owner = comp->owner == o;
    bool slicing = owner && comp->kind == COMP_FRAME && comp->step > 0;
    bool after = owner && comp->kind == COMP_FRAME && comp->ok && sphere_half(f) * 2 - 4 >= S(COMP_SLICE_PX) &&
                 memcmp(f, &o->frame, offsetof(frame_t, glint));
    bool big = f->set[1] < 0 && set_d(f->set[0]) >= S(COMP_BASE_PX);
    bool body_lerp = spring_running(&o->blend) && (!lv_color_eq(f->body, tint(looks[o->state].body)) ||
                                                   f->body_opa != lroundf(255.0f * looks[o->state].body_opa) ||
                                                   f->glow_opa != lroundf(255.0f * looks[o->state].glow_opa) ||
                                                   f->front_opa != lroundf(255.0f * looks[o->state].front_opa));
    if(slicing || after || (f->set[1] >= 0 && set_d(f->set[1]) >= S(COMP_SLICE_PX) && comp_take(o, f)) ||
       (big && body_lerp && set_d(f->set[0]) >= S(COMP_SLICE_PX) && f->hop == 0 && !comp->bypass && comp_take(o, f))) {
        return comp_slice(o, f);
    }
    if(comp->owner == o && comp->kind == COMP_FRAME) {   /* the crossfade or body lerp ended: the base comes next */
        comp->kind = COMP_NONE;
        comp->ok = false;
    }
    /* Over the base, or directly: while the body still lerps (to or from OFF) a base would be stale before it is
     * done, so those frames are drawn directly (from COMP_SLICE_PX up in slices, above) until it settles. */
    if(!big && f->set[1] < 0) comp_release(o);
    if(!big || f->hop != 0 || o->frame.set[0] < 0 || base_fits(o, f) || body_lerp || o->still < BASE_STILL ||
       !comp_take(o, f) || comp->bypass) {
        return frame_present(o, f);   /* a moving orb too: a base would be stale before it is done */
    }
    /* The base first, then the frame over it: a frame that differs from the one shown keeps the orb dirty (busy, and
     * due at the next tick), so it is drawn the tick after the base is done, even by a host that stops ticking when
     * orb_tick() returns false and orb_busy() turns false. */
    comp_base_step(o, f);
    if(!frame_same(f, &o->frame)) o->dirty = true;
    return false;
}

static void blend_exec(void * var, int32_t v)
{
    *(int32_t *)var = v;
}

orb_t * orb_create(lv_obj_t * parent, int32_t px)
{
    orb_t * o = orb_init() && bake_mask ? orb_alloc(sizeof(orb_t)) : NULL;
    if(!o) {
        LV_LOG_WARN("orb: out of memory (or no sprite set left)");
        return NULL;
    }
    o->obj = theme_plain(parent);
    o->state = o->back_to = ORB_IDLE;
    o->from = looks[ORB_IDLE];
    o->blend = 1000;
    o->poke = 1000;
    o->twist = TWIST_START;
    o->px = o->size = set_d(set_of(px));
    o->frame.set[0] = o->frame.set[1] = -1;
    lv_obj_set_size(o->obj, o->px, o->px);
    lv_obj_set_clickable(o->obj, false);
    lv_obj_add_event_cb(o->obj, draw_cb, LV_EVENT_DRAW_MAIN, o);
    lv_obj_add_event_cb(o->obj, ext_cb, LV_EVENT_REFR_EXT_DRAW_SIZE, o);
    lv_obj_add_event_cb(o->obj, cover_cb, LV_EVENT_COVER_CHECK, o);
    lv_obj_add_event_cb(o->obj, delete_cb, LV_EVENT_DELETE, o);
    frame_build(o, &o->next);   /* shown at once and directly (the draw reads the coordinates the host sets next) */
    frame_present(o, &o->next);
    return o;
}

lv_obj_t * orb_obj(orb_t * o)
{
    return o->obj;
}

/* The setters only record the change: the next orb_tick() draws it (the host may move the object first), and
 * orb_busy() stays true until then. */
void orb_set_px(orb_t * o, int32_t px, bool anim)
{
    px = set_d(set_of(px));
    if(px == o->px && (anim || !spring_running(&o->size))) return;   /* a resize under way keeps its spring */
    o->px = px;
    lv_obj_set_size(o->obj, px, px);
    if(anim) spring_start_ex(&o->size, blend_exec, o->size, px, 0.0f, &SPRING_ORB_SIZE, NULL);
    else {
        spring_stop(&o->size);
        o->size = px;
    }
    o->dirty = true;
}

/* Starts a state change; orb_tick draws it. */
static void state_begin(orb_t * o, orb_state_t state, bool anim)
{
    o->from = look_now(o);
    if(state == ORB_ERROR) {
        o->back_to = o->state;
        o->error_ms = 0;
    }
    o->state = state;
    if(anim) spring_start_ex(&o->blend, blend_exec, 0, 1000, 0.0f, &SPRING_ORB, NULL);
    else {
        spring_stop(&o->blend);
        o->blend = 1000;
    }
    o->dirty = true;
}

void orb_set_state(orb_t * o, orb_state_t state, bool anim)
{
    if(state >= ORB_STATE_COUNT) return;
    if(state == o->state) {
        if(state == ORB_ERROR) o->error_ms = 0;   /* a new error: the full 1.6 s again */
        return;
    }
    state_begin(o, state, anim);
}

void orb_set_level(orb_t * o, float level)
{
    o->level_target = LV_CLAMP(0.0f, level, 1.0f);
}

void orb_poke(orb_t * o)
{
    if(spring_running(&o->poke)) return;
    spring_start_ex(&o->poke, blend_exec, 0, 1000, 0.0f, &SPRING_ORB_POKE, NULL);
    o->dirty = true;
}

static bool springing(const orb_t * o)
{
    return spring_running((void *)&o->blend) || spring_running((void *)&o->size) || spring_running((void *)&o->poke);
}

bool orb_tick(orb_t * o, uint32_t ms)
{
    float dt = (float)LV_MIN(ms, TICK_MAX_MS) / 1000.0f;
    look_t l = look_now(o);
    float k = o->level_target > o->level ? 0.06f : 0.18f;   /* attack / release, s */
    o->level += (o->level_target - o->level) * (1.0f - expf(-dt / k));
    o->twist = fmodf(o->twist + l.speed * dt, TWO_PI);
    if(o->state == ORB_ERROR) {
        o->error_ms += ms;
        if(o->error_ms >= ORB_ERROR_MS) state_begin(o, o->back_to, true);   /* drawn by the update below */
    }
    /* The ribbon rate of the largest set drawn, or while a spring runs the faster spring rate (the springs are not
     * stepped at 10 Hz): the remainder is kept, so a 25 Hz host gets 15 Hz exactly at 128 px; 4 ms of slack keeps a
     * host ticking at the rate itself from being halved by jitter. A setter's change or a comp step in progress is due
     * at once. */
    int32_t big = set_of(o->px);
    for(int si = 0; si < 2; si++) big = LV_MAX(big, o->frame.set[si]);
    uint32_t rate = springing(o) ? spring_ms[big] : ribbon_ms[big];
    o->due_ms = LV_MIN(o->due_ms + ms, 2 * rate);
    bool now = o->dirty || (comp && comp->owner == o && comp->step > 0);
    if(o->due_ms + 4 < rate && !now) return false;
    o->due_ms = o->due_ms > rate ? o->due_ms - rate : 0;
    return update(o);
}

bool orb_busy(const orb_t * o)
{
    return o->state != ORB_OFF || o->dirty || springing(o) || (comp && comp->owner == o && comp->step > 0);
}

void orb_backdrop_changed(orb_t * o)
{
    if(!comp || comp->owner != o) return;
    if(comp->kind == COMP_FRAME) comp->kind = COMP_NONE;   /* a sliced frame holds the old backdrop: drawn directly */
    comp->ok = false;
    comp->step = 0;   /* a base half rendered starts again: its first rows hold the old backdrop */
}

void orb_comp_bypass(bool on)
{
    if(comp) comp->bypass = on;
}

void orb_info(const orb_t * o, orb_info_t * info)
{
    const frame_t * f = &o->frame;
    lv_memzero(info, sizeof(*info));
    info->state = f->set[0] < 0 ? o->state : (orb_state_t)f->state;
    for(int i = 0; i < 3; i++) info->rgb[i] = f->rgb[i];
    info->body = lv_color_to_u32(f->body) & 0xffffff;
    info->glow = lv_color_to_u32(f->glow) & 0xffffff;
    for(int si = 0; si < 2; si++) info->set_px[si] = f->set[si] < 0 ? 0 : set_d(f->set[si]);
    info->weight = f->set[1] < 0 ? 0 : f->weight[1];
    info->px = o->px;
    info->ribbon_opa = f->n ? f->ribbon_opa : 0;
    info->chain = f->n ? ORB_DABS : 0;
    info->ribbon_blits = o->blits;
    info->reach = f->reach;
    info->hole = f->hole;
    info->box_max = f->box_max;
    info->ext = o->ext;
    info->base = o->drew_base;
    info->sliced = comp && comp->owner == o && comp->kind == COMP_FRAME && comp->ok;
    info->slice = comp && comp->owner == o ? comp->step : 0;
}

uint32_t orb_baked_mask(void)
{
    uint32_t m = 0;
    for(int32_t i = 0; i < ORB_SIZES; i++) m |= set_at(i)->baked ? 1u << i : 0;
    return m;
}

/* Test hook: every set and the comp buffer are freed and baked again for `mask` (no orb may draw
 * meanwhile; one shown later snaps to the sets left). */
void orb_test_rebake(uint32_t mask)
{
    if(!orb_init()) return;
    if(comp->owner) comp_release(comp->owner);
    if(comp->buf) {
        orb_free(comp->mem);
        orb_free(comp->rows);
        comp->mem = NULL;
        comp->rows = NULL;
        comp->buf = NULL;
    }
    bake_free();
    for(int32_t i = 0; i < ORB_SIZES; i++) {
        orb_free(set_at(i)->arena);
        orb_free(set_mem[i]);
        set_mem[i] = NULL;
    }
    bake_item = 0;
    bake_row = 0;
    bake_part = 0;
    bake_lut = false;
    orb_bake_mask(mask);
    rebaking = true;
    while(!orb_bake_step(INT32_MAX)) {}
    rebaking = false;
}

/* Test hook: per loop the best of the HOLE_N centres on its axis (as geo_measure), from the centre to the nearest pixel
 * centre of the baked deep layer at or over 90 / 255 (half the back strand's fogged coverage), x D. */
float orb_test_hole(int32_t px, orb_state_t state)
{
    const orb_set_t * s = set_at(set_of(px));
    if(!s->baked || state >= ORB_STATE_COUNT) return 0.0f;
    int32_t gi = looks[state].geo;
    const geo_t * g = &geos[gi];
    float d = (float)s->d, best[2] = { 0.0f, 0.0f };
    for(int side = 0; side < 2; side++) {
        for(int k = 0; k < HOLE_N; k++) {
            float hx = (side ? -1.0f : 1.0f) * (HOLE_X0 + HOLE_DX * (float)k) * g->amp * d;
            float qx = hx * cosf(g->tilt), qy = hx * sinf(g->tilt), near2 = 1e12f;
            for(int32_t t = 0; t < s->rg * s->rg; t++) {
                const sprite_t * sp = &s->rib[gi].layer[RL_DEEP][t];
                for(uint32_t y = 0; sp->buf.data && y < sp->buf.header.h; y++) {
                    const uint8_t * row = sp->buf.data + (size_t)y * sp->buf.header.stride;
                    float dy = (float)sp->y + (float)y + 0.5f - qy;
                    for(uint32_t x = 0; x < sp->buf.header.w; x++) {
                        float dx = (float)sp->x + (float)x + 0.5f - qx;
                        if(row[x] >= 90) near2 = LV_MIN(near2, dx * dx + dy * dy);
                    }
                }
            }
            best[side] = LV_MAX(best[side], sqrtf(near2));
        }
    }
    return LV_MIN(best[0], best[1]) / d;
}

uint32_t orb_dabs(orb_t * o, orb_dab_t * out, uint32_t max)
{
    o->read_ttl = READ_TTL;
    const frame_t * f = &o->frame;
    if(!f->n || f->set[0] < 0) return 0;
    const geo_t * g = &geos[f->geo];
    float d = (float)set_d(f->chain_set), cr = cosf(g->tilt), sr = sinf(g->tilt);
    uint32_t n = LV_MIN((uint32_t)ORB_DABS, max);
    for(uint32_t i = 0; i < n; i++) {
        float t = TWO_PI * (float)i / (float)ORB_DABS, sn = sinf(t), cs = cosf(t), ch = cosf(0.5f * (t + g->twist));
        float q = 1.0f + g->round * sn * sn, x = g->amp * cs / q, y = g->amp * g->fig_y * sn * cs / q;
        float h = g->w * (g->edge + (1.0f - g->edge) * ch * ch) * (0.93f - 0.07f * sn);
        out[i] = (orb_dab_t){ (int16_t)lroundf((x * cr - y * sr) * d), (int16_t)lroundf((x * sr + y * cr) * d),
                              (int16_t)lroundf(h * d),
                              mix_rgb(f->rgb[1], f->rgb[0], smooth01(ENDS_FROM, 0.98f, fabsf(cs))) };
    }
    return n;
}

/* ---- presence implementation "orb" (presence.h) ---- */

_Static_assert((int)ORB_IDLE == (int)PRESENCE_IDLE && (int)ORB_LISTENING == (int)PRESENCE_LISTENING &&
               (int)ORB_THINKING == (int)PRESENCE_THINKING && (int)ORB_SPEAKING == (int)PRESENCE_SPEAKING &&
               (int)ORB_ERROR == (int)PRESENCE_ERROR && (int)ORB_OFF == (int)PRESENCE_OFF &&
               (int)ORB_STATE_COUNT == (int)PRESENCE_STATE_COUNT, "orb_state_t follows presence_state_t");

static uint32_t ops_sizes(int32_t * out)
{
    uint32_t n = 0;
    for(int32_t i = 0; i < ORB_SIZES; i++) {
        if(set_ok(i)) out[n++] = set_d(i);
    }
    return n;
}

static void * ops_create(lv_obj_t * parent, int32_t px)
{
    return orb_create(parent, px);
}

static void ops_destroy(void * p)
{
    lv_obj_delete(((orb_t *)p)->obj);
}

static lv_obj_t * ops_obj(void * p)
{
    return ((orb_t *)p)->obj;
}

static void ops_set_px(void * p, int32_t px, bool anim)
{
    orb_set_px(p, px, anim);
}

static void ops_set_state(void * p, presence_state_t state, bool anim)
{
    orb_set_state(p, (orb_state_t)state, anim);
}

static void ops_set_level(void * p, float level)
{
    orb_set_level(p, level);
}

static void ops_poke(void * p)
{
    orb_poke(p);
}

static bool ops_tick(void * p, uint32_t ms)
{
    return orb_tick(p, ms);
}

/* orb_busy() less the motion of a state that moves on its own. */
static void ops_info(void * p, presence_info_t * info)
{
    const orb_t * o = p;
    info->state = (presence_state_t)(o->frame.set[0] < 0 ? o->state : (orb_state_t)o->frame.state);
    info->px = o->px;
    info->settling = o->dirty || springing(o) || (comp && comp->owner == o && comp->step > 0);
    info->animated = o->state != ORB_OFF;
}

static void ops_backdrop_changed(void * p)
{
    orb_backdrop_changed(p);
}

static uint32_t ops_accent(presence_state_t state)
{
    return orb_accent((orb_state_t)state);
}

const presence_ops_t orb_presence_ops = {
    "orb", ops_sizes, 256, ops_create, ops_destroy, ops_obj, ops_set_px, ops_set_state, ops_set_level, ops_poke,
    ops_tick, ops_info, ops_backdrop_changed, ops_accent, orb_bake_step, orb_mem_bytes, orb_misses,
};

#endif /* UI_ORB */
