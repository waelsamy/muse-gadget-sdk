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
 * Snapshot-based navigation over five pages (R7, NAV5_SPEC.md).
 *
 * Root children: [0] live page, [1] xfer, [2] page dots, [3] overlay (nav_overlay). Live pages never move. A page
 * change draws two full-screen snapshots on `xfer`, each clipped to its visible slice, so every frame is one opaque
 * blit. When the spring
 * settles, the final page is swapped in with invalidation disabled: the framebuffer already shows its pixels,
 * and only what changed meanwhile (nav_mark_dirty) is repainted.
 *
 * Start-of-motion cost: the outgoing page is a copy of the framebuffer, the incoming one is usually a kept
 * snapshot (the page left by the last transition, a neighbour pre-rendered while idle, or a page pre-rendered
 * while a finger rests on the control that opens it) patched where its page changed.
 */
#include "nav.h"
#include "cache.h"
#include "motion.h"
#include "src/misc/lv_area_private.h"
#include "src/core/lv_obj_draw_private.h"
#include "src/core/lv_global.h"
#include "src/display/lv_display_private.h"
#include "pace_api.h"

typedef enum { G_IDLE, G_PENDING, G_SWIPE, G_NONE } gmode_t;
typedef enum { CLAIM_NONE, CLAIM_ALL, CLAIM_VER } claim_t;

typedef struct {
    lv_draw_buf_t * buf;
    nav_id_t owner;     /* page in buf, NAV_COUNT = none */
    uint32_t tick;
    bool warm;          /* reusable as owner's incoming snapshot; nav_mark_dirty areas are patched in */
} snap_t;

typedef struct {
    bool on;
    nav_id_t a_id;      /* p = 0 shows A (the from-page) */
    nav_id_t b_id;      /* p = 1000 shows B (NAV_COUNT = rubber band, no B) */
    int sa;
    int sb;
    int dir;            /* +1: B enters from the right, -1: from the left */
    int32_t p;
    int32_t target;
    bool swap_armed;
    bool preview;
    bool snap_failed;   /* a snapshot failed: swap with a full repaint */
} xfer_t;

typedef struct {
    bool on;
    int slot;
    nav_id_t id;
    int32_t step;
} job_t;

typedef struct {
    lv_indev_read_cb_t orig;
    bool down;
    gmode_t mode;
    lv_point_t start;
    lv_point_t last;
    uint32_t t_last;
    float vx;
    float vy;
    claim_t claim;
    int32_t p0;
} gesture_t;

typedef struct {
    lv_obj_t * obj;
    claim_t kind;
} claim_entry_t;

#define CLAIM_MAX    32
#define IDLE_MS      250
#define CHUNK_ROWS   96       /* idle job slice, token px: a few ms of P4 work per idle tick */
#define WARM_PERIOD  10

static lv_display_t * disp;
static lv_indev_t * indev;
static lv_obj_t * root;
static bool is_active = true;
static nav_edge_cb_t edge_cb;
#define LEAVE_CBS 4
static nav_leave_cb_t leave_cbs[LEAVE_CBS];

static void leave_call(void)
{
    for(int i = 0; i < LEAVE_CBS; i++) {
        if(leave_cbs[i]) leave_cbs[i]();
    }
}
static lv_obj_t * xfer;
static lv_obj_t * overlay;
static lv_obj_t * dots_row;
static lv_obj_t * dots[NAV_COUNT];
static lv_obj_t * cont[NAV_COUNT];
static nav_live_cb_t live_cb[NAV_COUNT];
static claim_entry_t claims[CLAIM_MAX];

static nav_id_t page = NAV_HOME;
static nav_id_t live_view = NAV_COUNT;
static int last_dir = 1;

static snap_t snap[2];
static xfer_t x = { .sa = -1, .sb = -1 };
static gesture_t g;
static job_t job;

static lv_area_t dirty[NAV_COUNT];   /* changed since the page's cached image / since it was last live */
static bool dirty_set[NAV_COUNT];
static bool whole[NAV_COUNT];        /* pre-render in one piece (live blur_backdrop samples only its strip) */

static lv_timer_t * idle_timer;
static lv_timer_t * start_timer;
static lv_timer_t * warm_timer;
static uint32_t start_iter;
static uint32_t idle_since;
static nav_id_t warm_id = NAV_COUNT;
static bool warm_held;

static void job_cancel(void);

/* ---- pages ---- */

static void call_live(nav_id_t id, bool live)
{
    if(is_active && id < NAV_COUNT && live_cb[id]) live_cb[id](id, live);
}

static void dots_update(nav_id_t active)
{
    for(int i = 0; i < NAV_COUNT; i++) lv_obj_set_state(dots[i], LV_STATE_CHECKED, i == (int)active);
}

static void view_show(nav_id_t id)
{
    cache_unpark(cont[id], root);
    lv_obj_move_to_index(cont[id], 0);
    live_view = id;
}

static void view_hide(void)
{
    if(live_view == NAV_COUNT) return;
    cache_park(cont[live_view]);
    live_view = NAV_COUNT;
}

/* A live page's changes are not tracked: a snapshot of it stops being reusable. */
static void snap_unwarm(nav_id_t id)
{
    for(int i = 0; i < 2; i++) {
        if(snap[i].owner == id) snap[i].warm = false;
    }
}

/* Non-animated switch of the live page (normal invalidation, one full repaint). */
static void view_switch(nav_id_t id)
{
    nav_id_t from = live_view;
    leave_call();
    job_cancel();
    call_live(from, false);
    view_hide();
    view_show(id);
    snap_unwarm(id);
    lv_obj_invalidate(root);
    dirty_set[id] = false;
    call_live(id, true);
}

/* ---- dirty areas ---- */

static void area_add(lv_area_t * acc, bool * set, const lv_area_t * a)
{
    if(*set) lv_area_join(acc, acc, a);
    else *acc = *a;
    *set = true;
}

void nav_mark_dirty(nav_id_t id, lv_obj_t * obj)
{
    if(id >= NAV_COUNT || !obj || id == live_view) return;
    lv_obj_update_layout(obj);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    int32_t ext = lv_obj_get_ext_draw_size(obj);
    lv_area_increase(&a, ext, ext);
    area_add(&dirty[id], &dirty_set[id], &a);
}

/* The page is live again where a cached image of it was on screen: repaint what changed meanwhile. */
static void dirty_heal(nav_id_t id)
{
    if(id >= NAV_COUNT || !dirty_set[id]) return;
    lv_obj_invalidate_area(root, &dirty[id]);
    dirty_set[id] = false;
}

/* ---- snapshot slots ---- */

static void job_cancel(void)
{
    if(job.on && job.slot >= 0) snap[job.slot].owner = NAV_COUNT;
    lv_memzero(&job, sizeof(job));
}

static bool snap_is_warm(int i)
{
    return snap[i].warm && snap[i].owner < NAV_COUNT;
}

static int snap_warm_slot(nav_id_t id)
{
    for(int i = 0; i < 2; i++) {
        if(snap[i].owner == id && snap_is_warm(i)) return i;
    }
    return -1;
}

/* 0 = free (includes the live page's slot), 1 = warm for a page that is not a neighbour of cur, 2 = warm
 * for a neighbour. */
static int slot_score(int i, nav_id_t cur)
{
    if(!snap_is_warm(i)) return 0;
    int d = (int)snap[i].owner - (int)cur;
    return d == 1 || d == -1 ? 2 : 1;
}

/* The slot (not `avoid`) cheapest to overwrite; ties: the older one. */
static int slot_pick(nav_id_t cur, int avoid)
{
    int best = -1;
    for(int i = 0; i < 2; i++) {
        if(i == avoid) continue;
        if(best >= 0) {
            int si = slot_score(i, cur);
            int sb = slot_score(best, cur);
            if(si > sb || (si == sb && lv_tick_elaps(snap[i].tick) <= lv_tick_elaps(snap[best].tick))) continue;
        }
        best = i;
    }
    return best;
}

static void slot_claim(int slot, nav_id_t owner)
{
    if(job.on && job.slot == slot) job_cancel();
    snap[slot].owner = owner;
    snap[slot].tick = lv_tick_get();
    snap[slot].warm = false;
}

static void snap_take(nav_id_t id, int slot)
{
    if(id >= NAV_COUNT) return;
    slot_claim(slot, id);
    if(cache_snapshot_into(cont[id], CACHE_CF_OPAQUE, snap[slot].buf) != LV_RESULT_OK) {
        LV_LOG_ERROR("nav: snapshot of page %d failed", (int)id);
        snap[slot].owner = NAV_COUNT;
        x.snap_failed = true;
        return;
    }
    dirty_set[id] = false;
}

/* Re-renders the parts of a kept snapshot whose page changed (cheap: usually a label box). */
static void snap_patch(int i)
{
    nav_id_t id = snap[i].owner;
    if(id >= NAV_COUNT || !dirty_set[id]) return;
    cache_render(cont[id], snap[i].buf, 0, 0, &dirty[id]);
    dirty_set[id] = false;
}

/* The framebuffer that holds the whole screen as shown, or NULL (partial render mode: no buffer does). With two
 * or three buffers LVGL has already moved buf_act to the next one, which lacks the frame just flushed. */
static const lv_draw_buf_t * screen_pixels(void)
{
    pace_refr_sync();   /* pending changes (or the first frame at boot) reach the framebuffer */
    if(disp->render_mode == LV_DISPLAY_RENDER_MODE_PARTIAL) return NULL;
    const lv_draw_buf_t * fb = disp->buf_act;
    if(lv_display_is_double_buffered(disp)) {
        if(fb == disp->buf_1) fb = disp->buf_3 ? disp->buf_3 : disp->buf_2;
        else if(fb == disp->buf_2) fb = disp->buf_1;
        else fb = disp->buf_2;
    }
    if(!fb || !fb->data || (int32_t)fb->header.w < th.w || (int32_t)fb->header.h < th.h) return NULL;
    return fb;
}

/* The page dots and the HUD stay on screen; in the copy their boxes are repainted from the page. */
static void overlays_remove(nav_id_t id, lv_draw_buf_t * d)
{
    lv_area_t a;
    lv_obj_get_coords(dots_row, &a);
    cache_render(cont[id], d, 0, 0, &a);
    if(pace_hud_coords(&a)) cache_render(cont[id], d, 0, 0, &a);
}

/* The outgoing page is already on screen: a copy replaces a full re-render of it. */
static void screen_copy(nav_id_t id, int slot)
{
    const lv_draw_buf_t * fb = screen_pixels();
    lv_draw_buf_t * d = snap[slot].buf;
    if(!fb || fb->header.cf != CACHE_CF_OPAQUE || !lv_draw_buf_reshape(d, CACHE_CF_OPAQUE, th.w, th.h, LV_STRIDE_AUTO)) {
        snap_take(id, slot);
        return;
    }
    slot_claim(slot, id);
    size_t row = (size_t)th.w * lv_color_format_get_size(CACHE_CF_OPAQUE);
    uint64_t t0 = pace_now_ns();
    for(int32_t y = 0; y < th.h; y++) {
        lv_memcpy(d->data + (uint32_t)y * d->header.stride, fb->data + (uint32_t)y * fb->header.stride, row);
    }
    pace_copy_account(row * (size_t)th.h, pace_now_ns() - t0);
    overlays_remove(id, d);
    lv_image_cache_drop(d);
    dirty_set[id] = false;
}

static nav_id_t neighbour(nav_id_t p, int dir)
{
    int n = (int)p + dir;
    return n >= 0 && n < NAV_COUNT ? (nav_id_t)n : NAV_COUNT;
}

/* ---- xfer: page slide ---- */

static void draw_slice(lv_layer_t * layer, const lv_draw_buf_t * buf, int32_t x0, int32_t l, int32_t r)
{
    lv_area_t slice = { LV_MAX(l, 0), 0, LV_MIN(r, th.w - 1), th.h - 1 };
    lv_area_t clip;
    if(slice.x1 > slice.x2 || !lv_area_intersect(&clip, &slice, &layer->_clip_area)) return;

    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = buf;
    lv_area_t a = { x0, 0, x0 + (int32_t)buf->header.w - 1, (int32_t)buf->header.h - 1 };
    lv_area_t saved = layer->_clip_area;
    layer->_clip_area = clip;
    lv_draw_image(layer, &d, &a);
    layer->_clip_area = saved;
}

static void fill_strip(lv_layer_t * layer, int32_t l, int32_t r)
{
    if(l > r) return;
    lv_draw_fill_dsc_t fd;
    lv_draw_fill_dsc_init(&fd);
    fd.color = C_BG;
    lv_area_t a = { l, 0, r, th.h - 1 };
    lv_draw_fill(layer, &fd, &a);
}

static void xfer_draw_cb(lv_event_t * e)
{
    lv_layer_t * layer = lv_event_get_layer(e);
    int32_t w = th.w;
    const lv_draw_buf_t * a = x.sa >= 0 ? snap[x.sa].buf : NULL;
    const lv_draw_buf_t * b = x.sb >= 0 ? snap[x.sb].buf : NULL;
    int32_t off = (int32_t)((int64_t)w * x.p / 1000);
    int32_t xa = -x.dir * off;
    int32_t xb = xa + x.dir * w;
    if(a) draw_slice(layer, a, xa, xa, xa + w - 1);
    if(b) draw_slice(layer, b, xb, xb, xb + w - 1);

    int32_t l = xa, r = xa + w - 1;
    if(b) {
        l = LV_MIN(l, xb);
        r = LV_MAX(r, xb + w - 1);
    }
    fill_strip(layer, 0, LV_MIN(l, w) - 1);
    fill_strip(layer, LV_MAX(r, -1) + 1, w - 1);
}

static void xfer_cover_cb(lv_event_t * e)
{
    cache_cover_force(e);
}

static void xfer_set_p(int32_t p)
{
    x.p = p;
    lv_obj_invalidate(xfer);
}

static void xfer_exec(void * var, int32_t v)
{
    xfer_set_p(v);
}

/* A programmatic transition must not inherit the finger that triggered it (a long press, a tap): it can
 * neither start a gesture nor scroll the page that is being parked. */
static void gesture_drop(void)
{
    g.mode = G_NONE;
    if(g.down && indev) {
        lv_indev_reset(indev, NULL);
        lv_indev_wait_release(indev);
    }
}

static void job_prewarm_step(void);

/* to = target page (NAV_COUNT = rubber band), dir = side B enters from. */
static bool xfer_begin(nav_id_t to, int dir)
{
    if(!is_active || live_view == NAV_COUNT || x.on) return false;
    nav_id_t from = live_view;
    leave_call();   /* before screen_copy(): its pace_refr_sync() repaints where the overlay was */
    gesture_drop();
    if(job.on && job.id == to) {
        while(job.on) job_prewarm_step();   /* the rest of a press pre-render: cheaper than a snapshot */
    }
    job_cancel();
    x.snap_failed = false;
    int pw = to < NAV_COUNT ? snap_warm_slot(to) : -1;
    int s_from = pw >= 0 ? 1 - pw : slot_pick(from, -1);
    int s_to = -1;
    screen_copy(from, s_from);
    call_live(from, false);
    if(to < NAV_COUNT) {
        s_to = pw >= 0 ? pw : 1 - s_from;
        if(pw >= 0) snap_patch(pw);
        else snap_take(to, s_to);
        snap[s_to].warm = false;
    }

    x.on = true;
    x.dir = dir;
    x.a_id = from;
    x.sa = s_from;
    x.b_id = to;
    x.sb = s_to;
    x.p = 0;
    /* At p = 0 xfer shows the live page's own pixels, so swap it in quietly. */
    lv_obj_update_layout(root);
    lv_display_enable_invalidation(disp, false);
    lv_obj_set_hidden(xfer, false);
    view_hide();
    lv_obj_update_layout(root);
    lv_display_enable_invalidation(disp, true);
    return true;
}

/* quiet: the framebuffer already shows the final page, so swap with invalidation disabled and repaint only
 * what changed in it while it was shown as a snapshot. The page left behind keeps its snapshot as a warm one,
 * patched while idle. */
static void xfer_swap(bool quiet)
{
    nav_id_t final = x.p >= 500 ? x.b_id : x.a_id;
    if(final == NAV_COUNT) final = x.a_id;
    quiet = quiet && !x.snap_failed;
    if(quiet) lv_display_enable_invalidation(disp, false);
    view_show(final);
    lv_obj_set_hidden(xfer, true);
    lv_obj_update_layout(root);
    if(quiet) lv_display_enable_invalidation(disp, true);
    else lv_obj_invalidate(root);
    if(quiet) dirty_heal(final);
    else dirty_set[final] = false;

    int keep = final == x.a_id ? x.sb : x.sa;
    if(keep >= 0 && snap[keep].owner < NAV_COUNT) {
        snap[keep].warm = true;
        snap[keep].tick = lv_tick_get();
    }
    snap_unwarm(final);

    if(final != page) last_dir = final > page ? 1 : -1;
    page = final;
    x.on = false;
    x.sa = x.sb = -1;
    idle_since = lv_tick_get();
    dots_update(page);
    call_live(final, true);
}

static void xfer_ready(void * var)
{
    xfer_set_p(x.target);
    x.swap_armed = true;
}

static void xfer_animate(int32_t target, float v0)
{
    x.target = target;
    spring_start_ex(&x, xfer_exec, x.p, target, v0, &SPRING_PAGE, xfer_ready);
}

/* Programmatic springs start on the next loop iteration, after the snapshots that began the transition:
 * the hitch then delays the motion (as on the device) instead of eating its first frames. An async call
 * would run in the same lv_timer_handler() pass, so wait for the iteration to change. */
static void spring_start_cb(lv_timer_t * t)
{
    if(pace_iteration() == start_iter) return;
    lv_timer_pause(t);
    if(x.on) xfer_animate(x.target, 0);
}

static void animate_next(int32_t target)
{
    x.target = target;
    start_iter = pace_iteration();
    lv_timer_resume(start_timer);
}

/* ---- swap after the final frame is on screen ---- */

static void swap_async_cb(void * user_data)
{
    if(x.on) xfer_swap(true);
}

static void refr_ready_cb(lv_event_t * e)
{
    if(!x.swap_armed) return;
    x.swap_armed = false;
    lv_async_call(swap_async_cb, NULL);
}

/* ---- idle: patches and chunked pre-rendering ---- */

/* !endless: an unpaused animation that will end (it blocks idle work until then). endless: an unpaused endless
 * one (Lab probe, looping Lottie), which must not block idle work forever; lv_anim_count_running() counts both.
 * A scroll throw is endless in 9.6 (var = the indev) but ends by itself, so it counts as ending. */
static bool anim_active(bool endless)
{
    lv_ll_t * ll = &LV_GLOBAL_DEFAULT()->anim_state.anim_ll;
    for(lv_anim_t * a = lv_ll_get_head(ll); a; a = lv_ll_get_next(ll, a)) {
        if(lv_anim_is_paused(a)) continue;
        bool scroll = indev && a->var == (void *)indev;
        if((a->repeat_cnt == LV_ANIM_REPEAT_INFINITE && !scroll) == endless) return true;
    }
    return false;
}

static void job_start(int slot, nav_id_t id)
{
    job_cancel();
    slot_claim(slot, NAV_COUNT);
    lv_draw_buf_reshape(snap[slot].buf, CACHE_CF_OPAQUE, th.w, th.h, LV_STRIDE_AUTO);
    job.on = true;
    job.slot = slot;
    job.id = id;
    dirty_set[id] = false;   /* changes from here on are patched afterwards */
}

static void job_prewarm_step(void)
{
    int32_t ch = whole[job.id] ? th.h : S(CHUNK_ROWS);
    lv_area_t strip = { 0, job.step * ch, th.w - 1, LV_MIN((job.step + 1) * ch, th.h) - 1 };
    if(cache_render(cont[job.id], snap[job.slot].buf, 0, 0, &strip) != LV_RESULT_OK) {
        job_cancel();
        return;
    }
    if(strip.y2 < th.h - 1) {
        job.step++;
        return;
    }
    snap[job.slot].owner = job.id;
    snap[job.slot].warm = true;
    snap[job.slot].tick = lv_tick_get();
    lv_image_cache_drop(snap[job.slot].buf);
    lv_memzero(&job, sizeof(job));
}

/* A missing neighbour of the live page, the side last moved towards first. Never evicts a neighbour. */
static void prewarm_neighbour(void)
{
    for(int k = 0; k < 2; k++) {
        int d = k ? -last_dir : last_dir;
        nav_id_t nb = neighbour(page, d);
        if(nb == NAV_COUNT || snap_warm_slot(nb) >= 0) continue;
        nav_id_t other = neighbour(page, -d);
        int slot = slot_pick(page, other < NAV_COUNT ? snap_warm_slot(other) : -1);
        if(slot >= 0 && slot_score(slot, page) < 2) job_start(slot, nb);
        return;
    }
}

/* One small piece of work per idle tick, most useful first. While an endless animation runs (a Lab probe being
 * measured in the HUD), kept snapshots are not patched: xfer_begin patches the one it uses. */
static void idle_work(void)
{
    for(int i = 0; i < 2 && !anim_active(true); i++) {
        if(snap_is_warm(i) && dirty_set[snap[i].owner]) {
            snap_patch(i);
            return;
        }
    }
    if(job.on) {
        job_prewarm_step();
        return;
    }
    if(live_view == NAV_COUNT || x.on) return;
    prewarm_neighbour();
}

/* Press pre-render: patch or chunks every WARM_PERIOD ms while the finger rests. */
static void warm_timer_cb(lv_timer_t * t)
{
    int w = warm_held && warm_id < NAV_COUNT ? snap_warm_slot(warm_id) : -1;
    if(w >= 0) snap_patch(w);
    else if(warm_held && job.on && job.id == warm_id) job_prewarm_step();
    else lv_timer_pause(t);
}

static void idle_timer_cb(lv_timer_t * t)
{
    bool busy = x.on || x.swap_armed || g.down || anim_active(false);
    if(busy) {
        idle_since = lv_tick_get();
        return;
    }
    if(lv_tick_elaps(idle_since) < IDLE_MS) return;
    idle_work();
}

/* ---- gestures ---- */

/* The nearest claimed ancestor decides. */
static claim_t claim_of(lv_obj_t * obj)
{
    for(; obj; obj = lv_obj_get_parent(obj)) {
        for(int i = 0; i < CLAIM_MAX; i++) {
            if(claims[i].obj == obj) return claims[i].kind;
        }
    }
    return CLAIM_NONE;
}

static void claim_add(lv_obj_t * obj, claim_t kind)
{
    for(int i = 0; i < CLAIM_MAX; i++) {
        if(!claims[i].obj || claims[i].obj == obj) {
            claims[i].obj = obj;
            claims[i].kind = kind;
            return;
        }
    }
    LV_LOG_WARN("nav: claim table full");
}

/* A press on another screen or layer (an overlay above the pages) is never a page swipe. */
static void indev_pressed_cb(lv_event_t * e)
{
    if(!is_active) return;
    lv_obj_t * target = lv_event_get_param(e);
    g.claim = target && lv_obj_get_screen(target) != lv_obj_get_screen(root) ? CLAIM_ALL : claim_of(target);
    if(g.claim == CLAIM_ALL && g.mode == G_PENDING) g.mode = G_NONE;
}

static void steal(void)
{
    lv_indev_reset(indev, NULL);
    lv_indev_wait_release(indev);
}

static void gesture_press(void)
{
    g.mode = G_NONE;
    if(x.swap_armed || x.preview) return;
    if(x.on) {
        if(!spring_running(&x)) return;
        spring_stop(&x);
        steal();
        g.p0 = x.p;
        g.mode = G_SWIPE;
        return;
    }
    g.mode = G_PENDING;
}

static void swipe_drag(int32_t dx)
{
    int32_t d = -x.dir * dx;
    int32_t p = g.p0 + d * (x.sb < 0 ? 350 : 1000) / th.w;
    xfer_set_p(LV_CLAMP(0, p, 1000));
}

static void gesture_start_swipe(int32_t dx)
{
    int dir = dx < 0 ? 1 : -1;
    steal();
    if(neighbour(page, dir) == NAV_COUNT && edge_cb && edge_cb(dir)) {
        g.mode = G_NONE;
        return;
    }
    bool ok = xfer_begin(neighbour(page, dir), dir);
    g.p0 = 0;
    g.mode = ok ? G_SWIPE : G_NONE;
}

static void gesture_move(lv_point_t pt)
{
    int32_t dx = pt.x - g.start.x;
    int32_t dy = pt.y - g.start.y;
    switch(g.mode) {
        case G_PENDING:
            if(x.on || x.swap_armed) g.mode = G_NONE;
            else if(g.claim == CLAIM_ALL || lv_indev_get_scroll_obj(indev)) g.mode = G_NONE;
            else if(LV_ABS(dx) >= S(16) && LV_ABS(dx) * 2 > LV_ABS(dy) * 3) gesture_start_swipe(dx);
            else if(LV_ABS(dy) >= S(16)) g.mode = G_NONE;
            break;
        case G_SWIPE:
            swipe_drag(dx);
            break;
        default:
            break;
    }
}

static void gesture_release(void)
{
    if(g.mode == G_SWIPE) {
        float vp = -x.dir * g.vx * 1000.0f / (float)th.w;
        float vmin = 600.0f * 1000.0f / (float)th.w;
        int32_t thr = g.p0 == 0 ? 300 : 500;
        int32_t target;
        if(x.sb < 0) target = 0;
        else if(vp > vmin) target = 1000;
        else if(vp < -vmin) target = 0;
        else target = x.p >= thr ? 1000 : 0;
        xfer_animate(target, x.sb < 0 ? 0 : vp);
        dots_update(target ? x.b_id : x.a_id);
    }
    g.mode = G_IDLE;
}

static void nav_read_cb(lv_indev_t * i, lv_indev_data_t * data)
{
    g.orig(i, data);
    if(!is_active) return;
    lv_point_t pt = data->point;
    uint32_t now = lv_tick_get();
    bool pressed = data->state == LV_INDEV_STATE_PRESSED;
    if(pressed && !g.down) {
        g.down = true;
        g.start = g.last = pt;
        g.t_last = now;
        g.vx = g.vy = 0;
        g.claim = CLAIM_NONE;
        gesture_press();
    }
    else if(pressed) {
        uint32_t dt = now - g.t_last;
        if(dt > 0) {
            g.vx = 0.6f * g.vx + 0.4f * (float)(pt.x - g.last.x) * 1000.0f / (float)dt;
            g.vy = 0.6f * g.vy + 0.4f * (float)(pt.y - g.last.y) * 1000.0f / (float)dt;
            g.last = pt;
            g.t_last = now;
        }
        gesture_move(pt);
    }
    else if(g.down) {
        g.down = false;
        gesture_release();
    }
}

/* ---- construction ---- */

/* A defined capsule (darker fill + hairline) reads as a control over cards rather than a smudge. */
static void create_dots(void)
{
    static lv_style_t st_dot, st_dot_on;
    static lv_style_transition_dsc_t tr;
    static const lv_style_prop_t props[] = { LV_STYLE_WIDTH, LV_STYLE_BG_OPA, 0 };
    lv_style_transition_dsc_init(&tr, props, lv_anim_path_ease_out, 220, 0, NULL);

    lv_style_init(&st_dot);
    lv_style_set_width(&st_dot, S(10));
    lv_style_set_height(&st_dot, S(10));
    lv_style_set_radius(&st_dot, LV_RADIUS_CIRCLE);
    lv_style_set_bg_color(&st_dot, lv_color_white());
    lv_style_set_bg_opa(&st_dot, 100);
    lv_style_set_transition(&st_dot, &tr);

    lv_style_init(&st_dot_on);
    lv_style_set_width(&st_dot_on, S(30));
    lv_style_set_bg_opa(&st_dot_on, LV_OPA_COVER);

    dots_row = theme_plain(root);
    lv_obj_set_size(dots_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(dots_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dots_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(dots_row, S(10), 0);
    lv_obj_set_style_pad_ver(dots_row, S(11), 0);
    lv_obj_set_style_pad_hor(dots_row, S(14), 0);
    lv_obj_set_style_radius(dots_row, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dots_row, C_BG, 0);
    lv_obj_set_style_bg_opa(dots_row, 150, 0);
    lv_obj_set_style_border_color(dots_row, lv_color_white(), 0);
    lv_obj_set_style_border_opa(dots_row, 36, 0);
    lv_obj_set_style_border_width(dots_row, 1, 0);
    lv_obj_align(dots_row, LV_ALIGN_BOTTOM_MID, 0, -S(22));
    lv_obj_set_clickable(dots_row, false);

    for(int i = 0; i < NAV_COUNT; i++) {
        dots[i] = theme_plain(dots_row);
        lv_obj_add_style(dots[i], &st_dot, 0);
        lv_obj_add_style(dots[i], &st_dot_on, LV_STATE_CHECKED);
    }
}

static lv_obj_t * create_page(void)
{
    lv_obj_t * c = theme_plain(cache_stage());
    lv_obj_set_pos(c, 0, 0);
    lv_obj_set_size(c, th.w, th.h);
    cache_wallpaper_add(c);
    return c;
}

void nav_init(lv_obj_t * r, lv_indev_t * in)
{
    root = r;
    disp = lv_obj_get_display(root);
    indev = in;
    lv_obj_remove_style_all(root);
    lv_obj_set_scrollable(root, false);

    for(int i = 0; i < 2; i++) {
        snap[i].buf = cache_buf_new(th.w, th.h, CACHE_CF_OPAQUE);
        snap[i].owner = NAV_COUNT;
    }

    xfer = theme_plain(root);
    lv_obj_set_size(xfer, th.w, th.h);
    lv_obj_set_clickable(xfer, true);
    lv_obj_set_hidden(xfer, true);
    lv_obj_add_event_cb(xfer, xfer_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_add_event_cb(xfer, xfer_cover_cb, LV_EVENT_COVER_CHECK, NULL);

    for(int i = 0; i < NAV_COUNT; i++) cont[i] = create_page();

    create_dots();
    overlay = theme_plain(root);
    lv_obj_set_size(overlay, th.w, th.h);
    lv_obj_set_clickable(overlay, false);
    lv_display_add_event_cb(disp, refr_ready_cb, LV_EVENT_REFR_READY, NULL);
    idle_timer = lv_timer_create(idle_timer_cb, 30, NULL);
    start_timer = lv_timer_create(spring_start_cb, 0, NULL);
    lv_timer_pause(start_timer);
    warm_timer = lv_timer_create(warm_timer_cb, WARM_PERIOD, NULL);
    lv_timer_pause(warm_timer);
    idle_since = lv_tick_get();

    if(indev) {
        g.orig = lv_indev_get_read_cb(indev);
        lv_indev_set_read_cb(indev, nav_read_cb);
        lv_indev_add_event_cb(indev, indev_pressed_cb, LV_EVENT_PRESSED, NULL);
    }
}

/* ---- public API ---- */

lv_obj_t * nav_container(nav_id_t id)
{
    return id < NAV_COUNT ? cont[id] : NULL;
}

lv_obj_t * nav_overlay(void)
{
    return overlay;
}

void nav_set_live_cb(nav_id_t id, nav_live_cb_t cb)
{
    if(id < NAV_COUNT) live_cb[id] = cb;
}

void nav_set_whole(nav_id_t id, bool on)
{
    if(id < NAV_COUNT) whole[id] = on;
}

void nav_claim_drag(lv_obj_t * obj)
{
    claim_add(obj, CLAIM_ALL);
}

void nav_claim_drag_ver(lv_obj_t * obj)
{
    claim_add(obj, CLAIM_VER);
}

bool nav_drag_pending(void)
{
    return g.down && g.mode == G_PENDING;
}

void nav_prewarm(nav_id_t id)
{
    if(!is_active || id >= NAV_COUNT || id == page || nav_busy() || live_view == NAV_COUNT) return;
    warm_held = true;
    warm_id = id;
    lv_timer_resume(warm_timer);
    if(snap_warm_slot(id) >= 0 || (job.on && job.id == id)) return;
    job_start(slot_pick(page, -1), id);
}

void nav_prewarm_release(void)
{
    warm_held = false;
}

void nav_start(nav_id_t id)
{
    if(id >= NAV_COUNT) id = NAV_HOME;
    view_show(id);
    snap_unwarm(id);
    page = id;
    call_live(id, true);
    lv_obj_invalidate(root);
    dots_update(id);
}

nav_id_t nav_current(void)
{
    return page;
}

bool nav_busy(void)
{
    return x.on || x.swap_armed || g.mode == G_SWIPE;
}

void nav_goto(nav_id_t id, bool anim)
{
    if(id >= NAV_COUNT || id == page || nav_busy() || live_view == NAV_COUNT) return;
    if(!anim || !is_active) {
        view_switch(id);
        page = id;
        dots_update(id);
        return;
    }
    if(!xfer_begin(id, id > page ? 1 : -1)) return;
    dots_update(id);
    animate_next(1000);
}

void nav_preview(nav_id_t to, int32_t permille)
{
    if(to >= NAV_COUNT || to == page || nav_busy()) return;
    if(!xfer_begin(to, to > page ? 1 : -1)) return;
    xfer_set_p(permille);
    x.preview = true;
}

void nav_preview_end(bool commit)
{
    if(!x.preview) return;
    x.preview = false;
    x.p = commit ? 1000 : 0;
    xfer_swap(false);
}

void nav_set_edge_cb(nav_edge_cb_t cb)
{
    edge_cb = cb;
}

void nav_add_leave_cb(nav_leave_cb_t cb)
{
    for(int i = 0; i < LEAVE_CBS; i++) {
        if(leave_cbs[i] == cb) return;
    }
    for(int i = 0; i < LEAVE_CBS; i++) {
        if(!leave_cbs[i]) {
            leave_cbs[i] = cb;
            return;
        }
    }
}

void nav_set_active(bool on)
{
    if(on == is_active) return;
    if(on) {
        is_active = true;
        g.down = true;   /* a touch already down when the pages come back is ignored until it lifts */
        g.mode = G_NONE;
        idle_since = lv_tick_get();
        lv_timer_resume(idle_timer);
        call_live(live_view, true);
        return;
    }
    if(x.on && !x.preview) {
        bool dragged = g.down && g.mode == G_SWIPE;
        spring_stop(&x);
        if(!dragged) x.p = x.target;
        xfer_swap(false);
    }
    x.swap_armed = false;
    call_live(live_view, false);
    is_active = false;
    job_cancel();
    warm_held = false;
    g.down = false;
    g.mode = G_IDLE;
    lv_timer_pause(idle_timer);
    lv_timer_pause(start_timer);
    lv_timer_pause(warm_timer);
}
