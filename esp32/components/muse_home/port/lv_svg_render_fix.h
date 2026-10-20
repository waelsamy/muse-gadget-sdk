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

/*
 * Included first in LVGL 9.6's src/image/svg/lv_svg_render.c only. That file
 * defines MIN and MAX, which newlib's sys/param.h (reached through FreeRTOS)
 * has already defined differently, and GCC has no option to quiet a
 * redefinition. Taking sys/param.h now and dropping its two lets LVGL's stand.
 */
#include <sys/param.h>
#undef MIN
#undef MAX
