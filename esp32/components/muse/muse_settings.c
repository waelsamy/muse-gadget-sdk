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

#include "muse_settings.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "muse_link.h"

static const char *TAG = "muse_settings";

#define NS "muse"
#define DEFAULT_HOST "hatch.metaaivm.com"

static struct {
    uint8_t volume;
    bool speaker_on;
    uint8_t mic_gain;
    uint8_t brightness;
    uint16_t sleep_s;
    bool wifi_on;
    bool ble_on;
    char ssid[MUSE_SSID_MAX + 1];
    char pass[MUSE_PASS_MAX + 1];
    char host[MUSE_HOST_MAX + 1];
    char vm[MUSE_VM_MAX + 1];
    char token[MUSE_TOKEN_MAX + 1];
#if CONFIG_MUSE_TTS
    bool tts_on;
    bool tts_app;
    bool tts_vm;
    char tts_key[MUSE_TTS_KEY_MAX + 1];
    char tts_voice[MUSE_TTS_VOICE_MAX + 1];
#endif
} s = {
    .volume = CONFIG_MUSE_DEFAULT_VOLUME,
    .speaker_on = true,
    .mic_gain = 30,
    .brightness = 100,
    .sleep_s = 120,
    .wifi_on = true,
    .host = DEFAULT_HOST,
#if CONFIG_MUSE_TTS
    .tts_on = true,
    .tts_vm = true,
#if CONFIG_MUSE_TTS_APP_READOUT
    .tts_app = true,
#endif
    .tts_key = CONFIG_MUSE_TTS_KEY,
    .tts_voice = CONFIG_MUSE_TTS_VOICE,
#endif
};

static SemaphoreHandle_t s_lock;
static nvs_handle_t s_nvs;
static muse_setting_cb_t s_listener;

#define LOCKED(body) do { xSemaphoreTake(s_lock, portMAX_DELAY); body; xSemaphoreGive(s_lock); } while (0)

static int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Missing keys leave the default in place. */
static void load_str(const char *key, char *out, size_t len)
{
    size_t n = len;
    nvs_get_str(s_nvs, key, out, &n);
}

static void load_u8(const char *key, uint8_t *out)
{
    nvs_get_u8(s_nvs, key, out);
}

static void save_u8(const char *key, uint8_t v)
{
    nvs_set_u8(s_nvs, key, v);
    nvs_commit(s_nvs);
}

static void save_str(const char *key, const char *v)
{
    nvs_set_str(s_nvs, key, v);
    nvs_commit(s_nvs);
}

static void notify(muse_setting_t what)
{
    if (s_listener) {
        s_listener(what);
    }
}

esp_err_t muse_settings_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS layout changed, erasing");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }
    s_lock = xSemaphoreCreateMutex();
    err = nvs_open(NS, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t b;
    load_u8("volume", &s.volume);
    if (nvs_get_u8(s_nvs, "speaker", &b) == ESP_OK) {
        s.speaker_on = b;
    }
    load_u8("mic_gain", &s.mic_gain);
    load_u8("bright", &s.brightness);
    nvs_get_u16(s_nvs, "sleep_s", &s.sleep_s);
    if (nvs_get_u8(s_nvs, "wifi_on", &b) == ESP_OK) {
        s.wifi_on = b;
    }
    if (nvs_get_u8(s_nvs, "ble_on", &b) == ESP_OK) {
        s.ble_on = b;
    }
    load_str("ssid", s.ssid, sizeof(s.ssid));
    load_str("pass", s.pass, sizeof(s.pass));
    load_str("host", s.host, sizeof(s.host));
    load_str("vm", s.vm, sizeof(s.vm));
    load_str("token", s.token, sizeof(s.token));
#if CONFIG_MUSE_TTS
    if (nvs_get_u8(s_nvs, "tts_on", &b) == ESP_OK) {
        s.tts_on = b;
    }
    if (nvs_get_u8(s_nvs, "tts_app", &b) == ESP_OK) {
        s.tts_app = b;
    }
    if (nvs_get_u8(s_nvs, "tts_vm", &b) == ESP_OK) {
        s.tts_vm = b;
    }
    load_str("tts_key", s.tts_key, sizeof(s.tts_key));
    load_str("tts_voice", s.tts_voice, sizeof(s.tts_voice));
    ESP_LOGI(TAG, "speech %s, ElevenLabs key %s, voice %s, app answers read aloud %s, voice.say %s",
             s.tts_on ? "on" : "off", s.tts_key[0] ? "set" : "not set", s.tts_voice[0] ? "set" : "not set",
             s.tts_app ? "on" : "off", s.tts_vm ? "on" : "off");
#endif

    s.volume = clampi(s.volume, 0, 100);
    s.mic_gain = clampi(s.mic_gain, 0, MUSE_MIC_GAIN_MAX);
    s.brightness = clampi(s.brightness, 10, 100);
    ESP_LOGI(TAG, "vol %d%s, mic %d dB, bright %d, sleep %ds, wifi %s (%s), ble %s, muse %s",
             s.volume, s.speaker_on ? "" : " (speaker off)", s.mic_gain, s.brightness, s.sleep_s, s.wifi_on ? "on" : "off",
             "network saved by Link", s.ble_on ? "on" : "off", s.token[0] ? "token set" : "no token");
    return ESP_OK;
}

void muse_settings_set_listener(muse_setting_cb_t cb)
{
    s_listener = cb;
}

int muse_settings_volume(void) { return s.volume; }
bool muse_settings_speaker_on(void) { return s.speaker_on; }
int muse_settings_mic_gain(void) { return s.mic_gain; }
int muse_settings_brightness(void) { return s.brightness; }
int muse_settings_sleep_s(void) { return s.sleep_s; }
bool muse_settings_wifi_on(void) { return s.wifi_on; }
bool muse_settings_ble_on(void) { return s.ble_on; }

/* Home Link owns the saved networks (this is the first); the local copy is only a fallback. */
void muse_settings_wifi(char ssid[MUSE_SSID_MAX + 1], char pass[MUSE_PASS_MAX + 1])
{
    if (muse_link_wifi_get(ssid, pass)) {
        return;
    }
    LOCKED({
        strlcpy(ssid, s.ssid, MUSE_SSID_MAX + 1);
        if (pass) {
            strlcpy(pass, s.pass, MUSE_PASS_MAX + 1);
        }
    });
}

void muse_settings_hatch_host(char out[MUSE_HOST_MAX + 1])
{
    LOCKED(strlcpy(out, s.host, MUSE_HOST_MAX + 1));
}

void muse_settings_hatch_vm(char out[MUSE_VM_MAX + 1])
{
    LOCKED(strlcpy(out, s.vm, MUSE_VM_MAX + 1));
}

void muse_settings_hatch_token(char out[MUSE_TOKEN_MAX + 1])
{
    LOCKED(strlcpy(out, s.token, MUSE_TOKEN_MAX + 1));
}

size_t muse_settings_hatch_token_len(void)
{
    size_t n;
    LOCKED(n = strlen(s.token));
    return n;
}

void muse_settings_set_volume(int pct)
{
    s.volume = clampi(pct, 0, 100);
    save_u8("volume", s.volume);
    notify(MUSE_SETTING_VOLUME);
}

void muse_settings_set_speaker_on(bool on)
{
    s.speaker_on = on;
    save_u8("speaker", on);
    notify(MUSE_SETTING_SPEAKER);
}

void muse_settings_set_mic_gain(int db)
{
    s.mic_gain = clampi(db, 0, MUSE_MIC_GAIN_MAX);
    save_u8("mic_gain", s.mic_gain);
    notify(MUSE_SETTING_MIC_GAIN);
}

void muse_settings_set_brightness(int pct)
{
    s.brightness = clampi(pct, 10, 100);
    save_u8("bright", s.brightness);
    notify(MUSE_SETTING_BRIGHTNESS);
}

void muse_settings_set_sleep_s(int secs)
{
    s.sleep_s = clampi(secs, 0, 3600);
    nvs_set_u16(s_nvs, "sleep_s", s.sleep_s);
    nvs_commit(s_nvs);
    notify(MUSE_SETTING_SLEEP);
}

void muse_settings_set_wifi_on(bool on)
{
    s.wifi_on = on;
    save_u8("wifi_on", on);
    notify(MUSE_SETTING_WIFI);
}

void muse_settings_set_ble_on(bool on)
{
    s.ble_on = on;
    save_u8("ble_on", on);
    notify(MUSE_SETTING_BLE);
}

void muse_settings_set_wifi(const char *ssid, const char *pass)
{
    if (muse_link_wifi_set(ssid ? ssid : "", ssid && ssid[0] && pass ? pass : "")) {
        ESP_LOGI(TAG, "wifi network: %s", ssid && ssid[0] ? ssid : "(all forgotten)");
        notify(MUSE_SETTING_WIFI);
        return;
    }
    LOCKED({
        strlcpy(s.ssid, ssid ? ssid : "", sizeof(s.ssid));
        strlcpy(s.pass, s.ssid[0] && pass ? pass : "", sizeof(s.pass));
        save_str("ssid", s.ssid);
        save_str("pass", s.pass);
    });
    ESP_LOGI(TAG, "wifi network: %s", s.ssid[0] ? s.ssid : "(forgotten)");
    notify(MUSE_SETTING_WIFI);
}

void muse_settings_set_hatch_host(const char *host)
{
    LOCKED({
        strlcpy(s.host, host && host[0] ? host : DEFAULT_HOST, sizeof(s.host));
        save_str("host", s.host);
    });
    notify(MUSE_SETTING_HATCH);
}

void muse_settings_set_hatch_vm(const char *vm)
{
    LOCKED({
        strlcpy(s.vm, vm ? vm : "", sizeof(s.vm));
        save_str("vm", s.vm);
    });
    notify(MUSE_SETTING_HATCH);
}

esp_err_t muse_settings_set_hatch_token(const char *token, bool append)
{
    esp_err_t err = ESP_OK;
    LOCKED({
        size_t have = append ? strlen(s.token) : 0;
        size_t add = strlen(token ? token : "");
        if (have + add > MUSE_TOKEN_MAX) {
            err = ESP_ERR_INVALID_SIZE;
        } else {
            memcpy(s.token + have, token, add);
            s.token[have + add] = '\0';
            save_str("token", s.token);
        }
    });
    if (err == ESP_OK) {
        notify(MUSE_SETTING_HATCH);
    }
    return err;
}

#if CONFIG_MUSE_TTS
/* What a header (the key) or a URL path (the voice ID) can carry. */
static bool tts_value_ok(const char *v, size_t max, bool voice)
{
    size_t n = 0;
    for (; v[n]; n++) {
        unsigned char c = (unsigned char)v[n];
        bool ok = voice ? (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                        : c > 0x20 && c < 0x7F;
        if (!ok) {
            return false;
        }
    }
    return n <= max;
}

/* Saves `value`, or forgets the saved one for the built-in default when it's empty. */
static void save_or_forget(const char *key, char *field, size_t cap, const char *value, const char *builtin)
{
    LOCKED({
        if (value[0]) {
            strlcpy(field, value, cap);
            nvs_set_str(s_nvs, key, field);
        } else {
            strlcpy(field, builtin, cap);
            nvs_erase_key(s_nvs, key);
        }
        nvs_commit(s_nvs);
    });
}

bool muse_settings_tts_on(void) { return s.tts_on; }
bool muse_settings_tts_app(void) { return s.tts_app; }
bool muse_settings_tts_vm(void) { return s.tts_vm; }

size_t muse_settings_tts_key_len(void)
{
    size_t n;
    LOCKED(n = strlen(s.tts_key));
    return n;
}

size_t muse_settings_tts_voice_len(void)
{
    size_t n;
    LOCKED(n = strlen(s.tts_voice));
    return n;
}

void muse_settings_tts_key(char out[MUSE_TTS_KEY_MAX + 1])
{
    LOCKED(strlcpy(out, s.tts_key, MUSE_TTS_KEY_MAX + 1));
}

void muse_settings_tts_voice(char out[MUSE_TTS_VOICE_MAX + 1])
{
    LOCKED(strlcpy(out, s.tts_voice, MUSE_TTS_VOICE_MAX + 1));
}

void muse_settings_set_tts_on(bool on)
{
    s.tts_on = on;
    save_u8("tts_on", on);
    notify(MUSE_SETTING_TTS);
}

void muse_settings_set_tts_app(bool on)
{
    s.tts_app = on;
    save_u8("tts_app", on);
    notify(MUSE_SETTING_TTS);
}

void muse_settings_set_tts_vm(bool on)
{
    s.tts_vm = on;
    save_u8("tts_vm", on);
}

esp_err_t muse_settings_set_tts_key(const char *key)
{
    if (!tts_value_ok(key, MUSE_TTS_KEY_MAX, false)) {
        return ESP_ERR_INVALID_ARG;
    }
    save_or_forget("tts_key", s.tts_key, sizeof(s.tts_key), key, CONFIG_MUSE_TTS_KEY);
    notify(MUSE_SETTING_TTS);
    return ESP_OK;
}

size_t muse_settings_tts_spoken(uint64_t *ids, size_t max)
{
    size_t n = max * sizeof(*ids);
    esp_err_t err;
    LOCKED(err = nvs_get_blob(s_nvs, "tts_spoken", ids, &n));
    return err == ESP_OK ? n / sizeof(*ids) : 0;
}

void muse_settings_set_tts_spoken(const uint64_t *ids, size_t n)
{
    LOCKED({
        nvs_set_blob(s_nvs, "tts_spoken", ids, n * sizeof(*ids));
        nvs_commit(s_nvs);
    });
}

esp_err_t muse_settings_set_tts_voice(const char *voice)
{
    if (!tts_value_ok(voice, MUSE_TTS_VOICE_MAX, true)) {
        return ESP_ERR_INVALID_ARG;
    }
    save_or_forget("tts_voice", s.tts_voice, sizeof(s.tts_voice), voice, CONFIG_MUSE_TTS_VOICE);
    notify(MUSE_SETTING_TTS);
    return ESP_OK;
}
#endif
