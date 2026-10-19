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
 *
 * CONFIG_MUSE_BOARD_WAVESHARE_P4_86 builds the ESP32-P4-86-Panel-ETH-2RO
 * from this file: the 4B's board (same panel, codecs, C6 and pins, per its
 * wiki's GPIO and I2S tables) on a wall-box base with a DC input (6-30 V per
 * Waveshare, but its input TVS is rated 26 V: bench at 12-24 V), two relays
 * on GPIO32 and GPIO46, RS485 on UART1 (GPIO47/48) and an IP101GRI Ethernet
 * PHY over RMII (GPIO28-31, 34, 35, 49-52). Muse drives only the relays; the
 * RS485 and Ethernet pins are left alone. The wiki doesn't give the relays'
 * active level (CONFIG_MUSE_P4_86_RELAY_ACTIVE_LEVEL). GPIO47/48, and it
 * seems GPIO46, are powered from LDO VO4, which the BSP turns on only when it
 * starts the display, so the relays take it first.
 */
#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_pthread.h"
#include "esp_sleep.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_board.h"
#include "muse_mem.h"

static const char *TAG = "board";

#define BOOT_GPIO GPIO_NUM_35     /* active low; verify against the PHY tap on hardware */
#define AMP_EN_GPIO GPIO_NUM_53   /* NS4150B enable, high */

/* The 86 panel's Ethernet PHY takes GPIO35 as its TXD1. */
#define HAS_BOOT !(CONFIG_MUSE_BOARD_WAVESHARE_P4_86 && CONFIG_MUSE_P4_86_ETHERNET)

static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_touch_handle_t s_tp;
#if HAS_BOOT
static muse_gpio_button_t s_boot;
#endif

#if CONFIG_MUSE_BOARD_WAVESHARE_P4_86
#define RELAY_ON CONFIG_MUSE_P4_86_RELAY_ACTIVE_LEVEL
#define RELAY_MIN_US (500 * 1000)   /* from a relay's last change to it closing again */
#define RELAY_DEAD_US (200 * 1000)  /* interlock: from one relay opening to another closing */
#define RELAY_LDO_CHAN 4            /* VO4, which seems to power GPIO46 */
#define RELAYS 2

static const gpio_num_t RELAY_GPIO[RELAYS] = { GPIO_NUM_32, GPIO_NUM_46 };
static bool s_relay_on[RELAYS];
static int64_t s_relay_at[RELAYS] = { -RELAY_MIN_US, -RELAY_MIN_US };
static portMUX_TYPE s_relay_lock = portMUX_INITIALIZER_UNLOCKED;
static esp_ldo_channel_handle_t s_relay_ldo;

/* Open before anything else: VO4 is on, so the pad can drive, and the level is
 * set while the pin is still an input, so it never drives a relay closed on
 * its way to being an output. Sleep keeps the level. No pulls; before this
 * runs, only the base board's own bias holds them. The BSP later shares VO4
 * at the same fixed 3.3 V. */
static esp_err_t relays_init(void)
{
    const esp_ldo_channel_config_t ldo = { .chan_id = RELAY_LDO_CHAN, .voltage_mv = 3300 };
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo, &s_relay_ldo), TAG, "relay LDO");
    for (int i = 0; i < RELAYS; i++) {
        ESP_RETURN_ON_ERROR(gpio_set_level(RELAY_GPIO[i], !RELAY_ON), TAG, "relay level");
        const gpio_config_t cfg = {
            .pin_bit_mask = 1ULL << RELAY_GPIO[i],
            .mode = GPIO_MODE_OUTPUT,
        };
        ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "relay pin");
        ESP_RETURN_ON_ERROR(gpio_sleep_sel_dis(RELAY_GPIO[i]), TAG, "relay sleep");
    }
    ESP_LOGI(TAG, "relays open (GPIO%d, GPIO%d; closed = %s)", RELAY_GPIO[0], RELAY_GPIO[1], RELAY_ON ? "high" : "low");
    return ESP_OK;
}

/* CONFIG_MUSE_RELAYS_INTERLOCK: another relay is closed, or opened under
 * RELAY_DEAD_US ago. With s_relay_lock held. */
static bool interlocked(int ch, int64_t now)
{
#if CONFIG_MUSE_RELAYS_INTERLOCK
    for (int i = 0; i < RELAYS; i++) {
        if (i != ch && (s_relay_on[i] || now - s_relay_at[i] < RELAY_DEAD_US)) {
            return true;
        }
    }
#endif
    (void)ch;
    (void)now;
    return false;
}

/* Opening, the safe direction, is never refused. */
static esp_err_t relay_set(int ch, bool on)
{
    if (ch < 0 || ch >= RELAYS) {
        return ESP_ERR_INVALID_ARG;
    }
    int64_t now = esp_timer_get_time();
    esp_err_t err = ESP_OK;
    bool changed = false;
    portENTER_CRITICAL(&s_relay_lock);
    if (on != s_relay_on[ch]) {
        if (on && now - s_relay_at[ch] < RELAY_MIN_US) {
            err = ESP_ERR_INVALID_STATE;
        } else if (on && interlocked(ch, now)) {
            err = ESP_ERR_NOT_ALLOWED;
        } else {
            gpio_set_level(RELAY_GPIO[ch], on ? RELAY_ON : !RELAY_ON);
            s_relay_on[ch] = on;
            s_relay_at[ch] = now;
            changed = true;
        }
    }
    portEXIT_CRITICAL(&s_relay_lock);
    if (err == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "relay %d: close refused, changed under 500 ms ago", ch + 1);
    } else if (err == ESP_ERR_NOT_ALLOWED) {
        ESP_LOGW(TAG, "relay %d: close refused, another relay is closed or just opened (interlock)", ch + 1);
    } else if (changed) {
        ESP_LOGI(TAG, "relay %d %s", ch + 1, on ? "closed" : "open");
    }
    return err;
}

static bool relay_get(int ch)
{
    return ch >= 0 && ch < RELAYS && s_relay_on[ch];
}
#endif

#if CONFIG_MUSE_BOARD_WAVESHARE_P4_86
static esp_err_t s_relays_err = ESP_ERR_INVALID_STATE;

/* As early as the app gets: before app_main, so before Home Link's start-up
 * (NVS, identity) and Muse's. The ROM and the bootloader still run first. */
__attribute__((constructor)) static void relays_early(void)
{
    s_relays_err = relays_init();
}

#if !CONFIG_ESP_TASK_WDT_INIT
/* An older build directory keeps its own sdkconfig's watchdog setting over the overlay's. */
#error "The 86 panel needs its task watchdog, or a hung UI leaves the relays as they are: set CONFIG_ESP_TASK_WDT_EN=y in this build's sdkconfig (devices/sdkconfig.muse-waveshare-p4-86)"
#else
/* On the LVGL task, each second: a UI that hangs for
 * CONFIG_ESP_TASK_WDT_TIMEOUT_S panics and restarts, which opens the relays
 * and skips a restore. */
static void feed_watchdog(lv_timer_t *t)
{
    static bool watched;
    if (watched) {
        esp_task_wdt_reset();
    } else if (esp_task_wdt_add(NULL) == ESP_OK) {
        watched = true;
    } else {
        ESP_LOGE(TAG, "LVGL task not watched");
        lv_timer_delete(t);
    }
}
#endif
#endif

static esp_err_t init(void)
{
#if CONFIG_MUSE_BOARD_WAVESHARE_P4_86
    ESP_RETURN_ON_ERROR(s_relays_err, TAG, "relays");
#endif
    ESP_RETURN_ON_ERROR(bsp_i2c_init(), TAG, "i2c init");
#if HAS_BOOT
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_boot, BOOT_GPIO), TAG, "boot button");
#endif
    ESP_RETURN_ON_ERROR(gpio_reset_pin(AMP_EN_GPIO), TAG, "amp enable pin");
    ESP_RETURN_ON_ERROR(gpio_set_direction(AMP_EN_GPIO, GPIO_MODE_OUTPUT), TAG, "amp enable pin");
    ESP_RETURN_ON_ERROR(gpio_set_level(AMP_EN_GPIO, 1), TAG, "amp enable");
    return ESP_OK;
}

/* The BSP builds the DSI panel and its frame buffers; the LVGL adapter draws
 * into two of them in place, or into three through small partial buffers
 * (CONFIG_MUSE_P4_TEAR_MODE). The overlays give it two. */
#if CONFIG_BSP_LCD_DPI_BUFFER_NUMS < 3 && CONFIG_MUSE_P4_TEAR_TRIPLE_PARTIAL
#error "CONFIG_MUSE_P4_TEAR_TRIPLE_PARTIAL needs CONFIG_BSP_LCD_DPI_BUFFER_NUMS=3"
#elif CONFIG_BSP_LCD_DPI_BUFFER_NUMS < 2
#error "CONFIG_MUSE_P4_TEAR_DOUBLE_DIRECT needs CONFIG_BSP_LCD_DPI_BUFFER_NUMS of 2 or more"
#endif
static lv_display_t *display_start(lv_indev_t **touch)
{
    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_core_id = MUSE_UI_CORE;
    adapter_cfg.task_priority = MUSE_UI_PRIORITY;
    /* lv_init starts ThorVG's workers, one per draw unit, as pthreads, and its
     * rasterizer takes ~19 KB of stack: the 3 KB pthread default overflowed on
     * the home pages' first SVG icon. The threads made here get 32 KB in PSRAM,
     * then the default comes back. */
    esp_pthread_cfg_t tvg_cfg = esp_pthread_get_default_config();
    tvg_cfg.stack_size = 32 * 1024;
    tvg_cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    tvg_cfg.thread_name = "thorvg";
    esp_pthread_set_cfg(&tvg_cfg);
    esp_err_t err = esp_lv_adapter_init(&adapter_cfg);
    esp_pthread_cfg_t default_cfg = esp_pthread_get_default_config();
    esp_pthread_set_cfg(&default_cfg);
    if (err != ESP_OK) {
        return NULL;
    }

    const bsp_display_config_t panel_cfg = { 0 };
    if (bsp_display_new(&panel_cfg, &s_panel, &s_io) != ESP_OK) {
        return NULL;
    }
    esp_lv_adapter_display_config_t disp_cfg = ESP_LV_ADAPTER_DISPLAY_MIPI_DEFAULT_CONFIG(
        s_panel, s_io, BSP_LCD_H_RES, BSP_LCD_V_RES, ESP_LV_ADAPTER_ROTATE_0);
#if CONFIG_MUSE_P4_TEAR_DOUBLE_DIRECT
    disp_cfg.tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT;
#else
    disp_cfg.tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL;
#endif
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
#if CONFIG_MUSE_BOARD_WAVESHARE_P4_86 && CONFIG_ESP_TASK_WDT_INIT
    esp_lv_adapter_lock(-1);
    lv_timer_create(feed_watchdog, 1000, NULL);
    esp_lv_adapter_unlock();
#endif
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
#if HAS_BOOT
    return muse_gpio_button_poll(&s_boot);
#else
    return 0;
#endif
}

static void wait_buttons(int timeout_ms)
{
#if HAS_BOOT
    muse_gpio_buttons_wait((muse_gpio_button_t *const[]){ &s_boot }, 1, timeout_ms);
#else
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeout_ms));
#endif
}

#if CONFIG_MUSE_BOARD_WAVESHARE_P4_86
/* No deep sleep: it would let go of the relays, and BOOT, which would wake
 * it, is out of reach in the wall box. Just the screen; Muse sleeps, and a
 * touch wakes it. */
static esp_err_t power_off(void)
{
    set_brightness(0);
    return ESP_OK;
}
#else
/* No power latch to open: darken the panel and deep-sleep until BOOT or
 * RESET wakes the chip. The P4 has no ext0, so BOOT wakes through ext1. */
static esp_err_t power_off(void)
{
    set_brightness(0);
    if (s_panel) {
        esp_lcd_panel_disp_on_off(s_panel, false);
    }
    esp_sleep_enable_ext1_wakeup(1ULL << BOOT_GPIO, ESP_EXT1_WAKEUP_ANY_LOW);
    esp_deep_sleep_start();
    return ESP_FAIL;
}
#endif

static const muse_board_t s_board = {
#if CONFIG_MUSE_BOARD_WAVESHARE_P4_86
    .name = "Waveshare ESP32-P4-86-Panel-ETH-2RO",
#if CONFIG_MUSE_TOUCH_TALK
    .talk_button = "talk",
    .talk_hint = { LV_ALIGN_BOTTOM_RIGHT, -24, -24 },   /* in the corner outside the ring, under a thumb */
#else
    .talk_button = "boot",
    .talk_hint = { LV_ALIGN_BOTTOM_MID, 0, -24 },
#endif
    .relay_count = RELAYS,
    .relay_set = relay_set,
    .relay_get = relay_get,
#else
    .name = "Waveshare ESP32-P4-WIFI6-Touch-LCD-4B",
    .talk_button = "boot",
    .talk_hint = { LV_ALIGN_BOTTOM_MID, 0, -24 },
#endif
    .width = BSP_LCD_H_RES,
    .height = BSP_LCD_V_RES,
    .round = false,
    .touch = true,
    .diagonal_in = 4.0f,
    .aux_button = "boot",   /* captions only; poll_buttons never emits aux */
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
