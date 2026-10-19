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
 * One-shot updater for the Waveshare ESP32-P4 panels' ESP32-C6 co-processor
 * (README.md). It pushes the embedded ESP-Hosted 2.13.0 image to the C6 over
 * SDIO with ESP-Hosted's OTA RPCs, then restarts the P4. Back up, it finds
 * the C6 on 2.13.0, starts its Bluetooth controller (the RPC factory C6
 * firmware doesn't answer) and stops there. Everything for the person
 * running it is logged on the C6UPD tag.
 */
#include <inttypes.h>
#include <stdbool.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_err.h"
#include "esp_hosted.h"
#include "esp_hosted_misc.h"
#include "esp_hosted_ota.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "c6_image.h"

static const char *TAG = "C6UPD";

#define TARGET_MAJOR 2
#define TARGET_MINOR 13
#define TARGET_PATCH 0
#define CHUNK_SIZE 1400             /* inside the 1536-byte SDIO buffer */
#define MAX_ATTEMPTS 2              /* per power-on */
#define RUN_MAGIC 0xC6C6A55Au
#define RESYNC_MS 7000              /* longer than old C6 firmware's 5 s restart after ota_end */

/* The project's CMakeLists.txt copies -DC6_IMAGE to c6_image.bin. */
extern const uint8_t s_image[] asm("_binary_c6_image_bin_start");
extern const uint8_t s_image_end[] asm("_binary_c6_image_bin_end");

/* Kept through esp_restart(), lost at power-on: an image the C6 never comes
 * up on can't keep the panel restarting. */
static RTC_NOINIT_ATTR uint32_t s_run_magic;
static RTC_NOINIT_ATTR uint32_t s_attempts;

static uint32_t version(uint32_t major, uint32_t minor, uint32_t patch)
{
    return major << 16 | minor << 8 | patch;
}

/* Firmware before ESP-Hosted 1.0.2 doesn't answer. */
static bool read_c6_version(esp_hosted_coprocessor_fwver_t *ver)
{
    for (int i = 0; i < 3; i++) {
        memset(ver, 0, sizeof(*ver));
        if (esp_hosted_get_coprocessor_fwversion(ver) == ESP_OK) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    return false;
}

static esp_err_t push_image(const uint8_t *img, size_t len)
{
    int64_t start = esp_timer_get_time();
    esp_err_t err = esp_hosted_slave_ota_begin();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ota_begin failed: %s (no OTA slot on the C6?)", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "ota_begin ok after %" PRId64 " ms", (esp_timer_get_time() - start) / 1000);

    int shown = -1;
    for (size_t at = 0; at < len; at += CHUNK_SIZE) {
        uint32_t n = len - at > CHUNK_SIZE ? CHUNK_SIZE : (uint32_t)(len - at);
        err = esp_hosted_slave_ota_write((uint8_t *)img + at, n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ota_write failed at %u: %s", (unsigned)at, esp_err_to_name(err));
            esp_hosted_slave_ota_end();
            return err;
        }
        int pct = (int)((at + n) * 100 / len);
        if (pct / 10 != shown / 10) {
            ESP_LOGI(TAG, "%d%%", pct);
            shown = pct;
        }
    }

    err = esp_hosted_slave_ota_end();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ota_end failed: %s (image refused; the C6 keeps its firmware)", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "ota_end ok, %" PRId64 " ms in all", (esp_timer_get_time() - start) / 1000);
    return ESP_OK;
}

static void stay(void)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(60000));
    }
}

void app_main(void)
{
    if (s_run_magic != RUN_MAGIC) {
        s_run_magic = RUN_MAGIC;
        s_attempts = 0;
    }

    ESP_ERROR_CHECK(esp_hosted_init());
    ESP_ERROR_CHECK(esp_hosted_connect_to_slave());

    esp_hosted_coprocessor_fwver_t ver;
    bool known = read_c6_version(&ver);
    uint32_t have = known ? version(ver.major1, ver.minor1, ver.patch1) : 0;
    if (known) {
        ESP_LOGI(TAG, "C6 reports ESP-Hosted %" PRIu32 ".%" PRIu32 ".%" PRIu32, ver.major1, ver.minor1,
                 ver.patch1);
    } else {
        ESP_LOGW(TAG, "C6 didn't answer GetCoprocessorFwVersion (firmware before 1.0.2?)");
    }

    if (have >= version(TARGET_MAJOR, TARGET_MINOR, TARGET_PATCH)) {
        esp_err_t bt = esp_hosted_bt_controller_init();
        ESP_LOGI(TAG, "bt_controller_init (FeatureControl): %s", esp_err_to_name(bt));
        if (bt == ESP_OK) {
            bt = esp_hosted_bt_controller_enable();
            ESP_LOGI(TAG, "bt_controller_enable: %s", esp_err_to_name(bt));
        }
        ESP_LOGI(TAG, "DONE - the C6 is up to date. Flash Muse again now.");
        s_run_magic = 0;
        stay();
    }

    if (s_attempts >= MAX_ATTEMPTS) {
        ESP_LOGE(TAG, "GAVE UP after %" PRIu32 " attempts: the C6 still isn't on %s. Power-cycle to try again.",
                 s_attempts, C6_IMAGE_VERSION);
        stay();
    }

    size_t len = s_image_end - s_image;
    const char *problem = c6_image_problem(s_image, len);
    if (problem) {
        ESP_LOGE(TAG, "NOT FLASHING: the embedded image is %s", problem);
        stay();
    }
    ESP_LOGI(TAG, "image ok: %s %s, %u bytes", C6_IMAGE_PROJECT, C6_IMAGE_VERSION, (unsigned)len);

    s_attempts++;
    ESP_LOGW(TAG, "attempt %" PRIu32 ": updating the C6, keep the panel powered", s_attempts);
    if (push_image(s_image, len) != ESP_OK) {
        ESP_LOGE(TAG, "FAILED - the C6 still runs its old firmware. Power-cycle to try again.");
        stay();
    }

    /* Before 2.6.0 the C6 switches to the new slot in ota_end and restarts 5 s
     * later by itself; from 2.6.0 it waits to be told. */
    if (have >= version(2, 6, 0)) {
        esp_err_t err = esp_hosted_slave_ota_activate();
        ESP_LOGI(TAG, "ota_activate: %s", esp_err_to_name(err));
    }

    ESP_LOGW(TAG, "restarting in %d s to meet the C6's new firmware", RESYNC_MS / 1000);
    vTaskDelay(pdMS_TO_TICKS(RESYNC_MS));
    esp_restart();
}
