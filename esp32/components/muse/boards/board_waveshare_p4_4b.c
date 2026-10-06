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
 * Waveshare ESP32-P4-WIFI6-Touch-LCD-4B: ESP32-P4NRW32 (P4 plus 32 MB octal
 * PSRAM and 32 MB flash), 4 inch 720x720 ST7703 IPS over 2-lane MIPI-DSI,
 * GT911 touch without an interrupt line (polled), ES8311 speaker plus
 * ES7210 triple mic, NS4150B amp enabled from GPIO53, BOOT button on
 * GPIO35, CH343P console UART on GPIO37/38. An ESP32-C6 module on SDIO
 * gives Wi-Fi 6 and BLE through esp_hosted. The panel has no battery, PMU
 * or status LED; it is always on mains power.
 *
 * Facts from the Waveshare wiki's GPIO table (pins, BOOT, UART, TP_INT
 * unconnected), the BSP waveshare/esp32_p4_wifi6_touch_lcd_4b 3.0.1
 * (panel, touch and codec init), the vendor I2S example (amp enable on
 * GPIO53 for the P4) and IDF v6.0.1 (USB-Serial-JTAG exists, UART0 is
 * GPIO37/38). BOOT shares GPIO35 with the Ethernet PHY's TXD1 through the
 * download circuit: with Ethernet uninitialized it should read the button,
 * active low; confirm on hardware. The BSP leaves the GT911's reset
 * (GPIO23) unconnected and never resets it; the vendor example runs that
 * way.
 */
#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_board.h"
#include "muse_mem.h"

static const char *TAG = "board";

#define BOOT_GPIO GPIO_NUM_35     /* active low; verify against the PHY tap on hardware */
#define AMP_EN_GPIO GPIO_NUM_53   /* NS4150B enable, high */

static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_touch_handle_t s_tp;
static muse_gpio_button_t s_boot;

static esp_err_t init(void)
{
    ESP_RETURN_ON_ERROR(bsp_i2c_init(), TAG, "i2c init");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_boot, BOOT_GPIO), TAG, "boot button");
    ESP_RETURN_ON_ERROR(gpio_reset_pin(AMP_EN_GPIO), TAG, "amp enable pin");
    ESP_RETURN_ON_ERROR(gpio_set_direction(AMP_EN_GPIO, GPIO_MODE_OUTPUT), TAG, "amp enable pin");
    ESP_RETURN_ON_ERROR(gpio_set_level(AMP_EN_GPIO, 1), TAG, "amp enable");
    return ESP_OK;
}

/* The BSP builds the DSI panel; the LVGL adapter draws it with partial
 * buffers, since a 720x720 frame is a megabyte. */
static lv_display_t *display_start(lv_indev_t **touch)
{
    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_core_id = MUSE_UI_CORE;
    adapter_cfg.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter_cfg) != ESP_OK) {
        return NULL;
    }

    const bsp_display_config_t panel_cfg = { 0 };
    if (bsp_display_new(&panel_cfg, &s_panel, &s_io) != ESP_OK) {
        return NULL;
    }
    const esp_lv_adapter_display_config_t disp_cfg = ESP_LV_ADAPTER_DISPLAY_MIPI_DEFAULT_CONFIG(
        s_panel, s_io, BSP_LCD_H_RES, BSP_LCD_V_RES, ESP_LV_ADAPTER_ROTATE_0);
    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    if (!disp) {
        return NULL;
    }

    const bsp_touch_config_t touch_cfg = { 0 };   /* GT911, unmirrored like the vendor demo */
    if (bsp_touch_new(&touch_cfg, &s_tp) != ESP_OK) {
        return NULL;
    }
    const esp_lv_adapter_touch_config_t tp_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, s_tp);
    *touch = esp_lv_adapter_register_touch(&tp_cfg);
    if (!*touch || esp_lv_adapter_start() != ESP_OK) {
        return NULL;
    }
    return disp;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void set_brightness(int pct)
{
    if (bsp_display_brightness_set(pct) != ESP_OK) {
        ESP_LOGW(TAG, "backlight stuck");
    }
}

/* Plain SLPIN/SLPOUT over the DSI command path. */
static void panel_sleep(bool sleep)
{
    uint8_t cmd = sleep ? 0x10 : 0x11;
    esp_lcd_panel_io_tx_param(s_io, cmd, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(120));   /* settle before the next command */
}

static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    *spk = bsp_audio_codec_speaker_init();
    *mic = bsp_audio_codec_microphone_init();
    return *spk && *mic ? ESP_OK : ESP_FAIL;
}

static void set_mic_gain(esp_codec_dev_handle_t mic, int db)
{
    /* ES7210 PGA steps are 3 dB; snap so the UI shows what's applied. */
    db = (db / 3) * 3;
    /* esp_codec_dev rounds 33 dB down to 30; the next real step up is 34.5. */
    esp_codec_dev_set_in_gain(mic, db == 33 ? 34.5f : (float)db);
}

/* BOOT talks. There is no second button; sleep and power-off live in the
 * touch menu. */
static unsigned poll_buttons(void)
{
    return muse_gpio_button_poll(&s_boot);
}

static void wait_buttons(int timeout_ms)
{
    muse_gpio_buttons_wait((muse_gpio_button_t *const[]){ &s_boot }, 1, timeout_ms);
}

/* No power latch to open: darken the panel and deep-sleep until BOOT or
 * RESET wakes the chip. The P4 has no ext0, so BOOT wakes through ext1. */
static esp_err_t power_off(void)
{
    set_brightness(0);
    if (s_panel) {
        esp_lcd_panel_disp_on_off(s_panel, false);
    }
    esp_sleep_enable_ext1_wakeup(1ULL << BOOT_GPIO, ESP_EXT1_WAKEUP_ALL_LOW);
    esp_deep_sleep_start();
    return ESP_FAIL;
}

static const muse_board_t s_board = {
    .name = "Waveshare ESP32-P4-WIFI6-Touch-LCD-4B",
    .width = BSP_LCD_H_RES,
    .height = BSP_LCD_V_RES,
    .round = false,
    .touch = true,
    .diagonal_in = 4.0f,
    .talk_button = "boot",
    .aux_button = "boot",   /* captions only; poll_buttons never emits aux */
    .talk_hint = { LV_ALIGN_BOTTOM_MID, 0, -24 },
    .frame_ms = 40,
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .panel_sleep = panel_sleep,
    .audio_init = audio_init,
    .mic_slot = -1,
    .set_mic_gain = set_mic_gain,
    .poll_buttons = poll_buttons,
    .wait_buttons = wait_buttons,
    .power_off = power_off,
};

/* Home Link's app_main starts Muse with this board (main/main.c). */
const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
