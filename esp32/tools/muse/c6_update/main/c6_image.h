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

#include <stddef.h>
#include <stdint.h>

/* The image the updater pushes: ESP-Hosted's co-processor firmware at this
 * version, built for the ESP32-C6. Never 2.1.x to 2.8.x, which break every
 * later OTA on the panels' C6 (README.md). */
#define C6_IMAGE_PROJECT "network_adapter"
#define C6_IMAGE_VERSION "2.13.0"

/* NULL when the LEN bytes at IMG are that image: an ESP app image for the C6
 * whose app description names that project and version. Otherwise, what's
 * wrong with them. */
const char *c6_image_problem(const uint8_t *img, size_t len);
