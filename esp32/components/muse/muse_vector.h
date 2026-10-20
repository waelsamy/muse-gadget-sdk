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

#pragma once

#include <stdint.h>

#include "lvgl.h"
#include "muse_pixel.h"   /* muse_pose_t, muse_mode_t */

/*
 * Smooth LVGL-native renderer for the Muse character (CONFIG_MUSE_VECTOR_AVATAR,
 * avatar/muse_vector.c): the same poses as the pixel avatar (muse_pixel.c),
 * built from anti-aliased circles, arcs and rounded rectangles at the
 * display's own resolution instead of a coarse grid. The object tree is built
 * once under the UI's character root and re-posed every frame; LVGL redraws
 * only what moved.
 *
 * The palette and the motion/behaviour tunables intentionally mirror the
 * pixel avatar so both renderers show the same character. Where they differ
 * (no fur stipple, no rotation on the limbs yet) the vector file says so.
 */

/* Build the character's object tree under `root`, an empty container. */
void muse_vector_build(lv_obj_t *root);

/* Pose the character for this frame; `px` is the root's current width. */
void muse_vector_update(lv_obj_t *root, const muse_pose_t *pose, int px);

/* Accent colour of a mode (for the surrounding UI), as 0xRRGGBB. Matches the
 * pixel avatar. */
uint32_t muse_vector_accent(muse_mode_t mode);
