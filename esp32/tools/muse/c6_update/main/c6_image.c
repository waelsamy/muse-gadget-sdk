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

#include "c6_image.h"

#include <string.h>

#define IMAGE_MAGIC 0xE9
#define CHIP_ID_OFFSET 12          /* in the 24-byte image header */
#define CHIP_ID_ESP32C6 0x000D
#define APP_DESC_OFFSET 0x20       /* after the image header and the first segment's */
#define APP_DESC_MAGIC 0xABCD5432u
#define APP_DESC_VERSION 16        /* esp_app_desc_t's version[32] */
#define APP_DESC_PROJECT 48        /* and project_name[32] */
#define APP_DESC_SIZE 256

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

const char *c6_image_problem(const uint8_t *img, size_t len)
{
    if (len < APP_DESC_OFFSET + APP_DESC_SIZE || img[0] != IMAGE_MAGIC) {
        return "no ESP app image header";
    }
    if ((img[CHIP_ID_OFFSET] | img[CHIP_ID_OFFSET + 1] << 8) != CHIP_ID_ESP32C6) {
        return "not built for the ESP32-C6";
    }
    const uint8_t *desc = img + APP_DESC_OFFSET;
    if (le32(desc) != APP_DESC_MAGIC) {
        return "no app description";
    }
    if (strncmp((const char *)desc + APP_DESC_PROJECT, C6_IMAGE_PROJECT, 32) != 0) {
        return "not ESP-Hosted's co-processor firmware (" C6_IMAGE_PROJECT ")";
    }
    if (strncmp((const char *)desc + APP_DESC_VERSION, C6_IMAGE_VERSION, 32) != 0) {
        return "not version " C6_IMAGE_VERSION;
    }
    return NULL;
}
