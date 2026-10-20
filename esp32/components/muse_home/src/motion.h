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
 * Spring motion on top of lv_anim.
 * A linear lv_anim (0..1000 progress) mapped through a damped harmonic oscillator,
 * so frames are dropped by elapsed time exactly like on the device.
 */
#pragma once

#include "lvgl.h"

typedef void (*spring_exec_cb_t)(void * var, int32_t value);
typedef void (*spring_ready_cb_t)(void * var);

typedef struct {
    float damping;        /* zeta: <1 overshoots */
    float omega;          /* natural frequency, rad/s */
    uint32_t duration_ms; /* anim length; must cover settling, the last frame jumps to `to` */
} spring_cfg_t;

extern const spring_cfg_t SPRING_PAGE;   /* page swipe and every programmatic page change */
extern const spring_cfg_t SPRING_SNAP;   /* dimmer release to nearest 5 % */
extern const spring_cfg_t SPRING_SETTLE; /* value follows external change */
extern const spring_cfg_t SPRING_PRESS;  /* card scale back after press */
extern const spring_cfg_t SPRING_ORB;    /* orb state: palette and motion lerp, ~400 ms, no overshoot */
extern const spring_cfg_t SPRING_ORB_SIZE; /* orb size: crossfade between baked sets */
extern const spring_cfg_t SPRING_ORB_POKE; /* orb poke: bounce, overshoots */
extern const spring_cfg_t SPRING_SHEET;   /* assistant voice sheet: rise, fall, spring back after a drag */

/* v0 = initial velocity in value units per second (gesture hand-off). ready_cb may be NULL. */
void spring_start_ex(void * var, spring_exec_cb_t exec_cb, int32_t from, int32_t to, float v0,
                     const spring_cfg_t * cfg, spring_ready_cb_t ready_cb);
void spring_stop(void * var);     /* ready_cb is NOT called */
bool spring_running(void * var);
