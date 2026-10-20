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

#include "motion.h"
#include <math.h>

const spring_cfg_t SPRING_PAGE = { 0.88f, 17.0f, 480 };
const spring_cfg_t SPRING_SNAP = { 0.42f, 18.0f, 700 };
const spring_cfg_t SPRING_SETTLE = { 0.80f, 16.0f, 520 };
const spring_cfg_t SPRING_PRESS = { 0.50f, 22.0f, 380 };
const spring_cfg_t SPRING_ORB = { 1.00f, 15.0f, 420 };
const spring_cfg_t SPRING_ORB_SIZE = { 1.00f, 11.0f, 650 };
const spring_cfg_t SPRING_ORB_POKE = { 0.38f, 20.0f, 750 };
const spring_cfg_t SPRING_SHEET = { 0.90f, 19.0f, 520 };

/* The lv_anim var is the spring itself, so springs never collide with other anims on the same var. */
typedef struct {
    void * var;
    spring_exec_cb_t exec_cb;
    spring_ready_cb_t ready_cb;
    int32_t from;
    int32_t to;
    uint32_t duration_ms;
    float damping;
    float omega;
    float v;
} spring_t;

#define SPRING_MAX 32
static spring_t * active[SPRING_MAX];

static spring_t ** find(void * var)
{
    for(int i = 0; i < SPRING_MAX; i++) {
        if(active[i] && active[i]->var == var) return &active[i];
    }
    return NULL;
}

static float spring_response(const spring_t * sp, float t)
{
    float z = sp->damping;
    float w = sp->omega;
    if(z >= 1.0f) return 1.0f - expf(-w * t) * (1.0f + (w - sp->v) * t);
    float wd = w * sqrtf(1.0f - z * z);
    return 1.0f - expf(-z * w * t) * (cosf(wd * t) + ((z * w - sp->v) / wd) * sinf(wd * t));
}

static void spring_exec(lv_anim_t * a, int32_t progress)
{
    spring_t * sp = lv_anim_get_user_data(a);
    float x = progress >= 1000 ? 1.0f : spring_response(sp, (float)progress * sp->duration_ms / 1000000.0f);
    sp->exec_cb(sp->var, sp->from + (int32_t)lroundf((float)(sp->to - sp->from) * x));
}

static void forget(const spring_t * sp)
{
    for(int i = 0; i < SPRING_MAX; i++) {
        if(active[i] == sp) active[i] = NULL;
    }
}

/* LVGL has already unlinked the anim here, so ready_cb may start a new spring on the same var. */
static void spring_completed(lv_anim_t * a)
{
    spring_t * sp = lv_anim_get_user_data(a);
    forget(sp);
    if(sp->ready_cb) sp->ready_cb(sp->var);
}

static void spring_deleted(lv_anim_t * a)
{
    spring_t * sp = lv_anim_get_user_data(a);
    forget(sp);
    lv_free(sp);
}

void spring_stop(void * var)
{
    spring_t ** slot = find(var);
    if(slot) lv_anim_delete(*slot, NULL);
}

bool spring_running(void * var)
{
    return find(var) != NULL;
}

void spring_start_ex(void * var, spring_exec_cb_t exec_cb, int32_t from, int32_t to, float v0,
                     const spring_cfg_t * cfg, spring_ready_cb_t ready_cb)
{
    spring_stop(var);

    /* Without a free slot spring_stop() could not find the anim again (it would outlive its var), so the value
     * jumps to the end instead. */
    spring_t ** slot = NULL;
    for(int i = 0; i < SPRING_MAX && !slot; i++) {
        if(!active[i]) slot = &active[i];
    }
    spring_t * sp = slot ? lv_malloc(sizeof(spring_t)) : NULL;
    if(!sp) {
        LV_LOG_ERROR("spring: no free slot (SPRING_MAX %d) or out of memory, jumping to the end", SPRING_MAX);
        exec_cb(var, to);
        if(ready_cb) ready_cb(var);
        return;
    }
    *sp = (spring_t){ var, exec_cb, ready_cb, from, to, cfg->duration_ms, cfg->damping, cfg->omega,
                      to != from ? v0 / (float)(to - from) : 0.0f };
    *slot = sp;

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, sp);
    lv_anim_set_values(&a, 0, 1000);
    lv_anim_set_duration(&a, cfg->duration_ms);
    lv_anim_set_custom_exec_cb(&a, spring_exec);
    lv_anim_set_user_data(&a, sp);
    lv_anim_set_completed_cb(&a, spring_completed);
    lv_anim_set_deleted_cb(&a, spring_deleted);
    lv_anim_start(&a);
}
