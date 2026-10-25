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
 * ElevenLabs text-to-speech over raw esp-tls, the way the chat session talks
 * to the VM: esp_http_client's small buffers would land in internal RAM, and
 * its debug log prints request headers, the key among them. With
 * CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC mbedTLS keeps its buffers and handshake
 * in PSRAM; a connection holds about 3 KB of internal RAM (the esp-tls handle
 * and the socket).
 */

#include "muse_tts.h"

#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/platform_util.h"
#include "sdkconfig.h"

#include "muse_settings.h"
#include "muse_tts_proto.h"

static const char *TAG = "muse_tts";

#define PORT 443
#define MP3_STREAM (16 * 1024)       /* MP3 on its way to the chat session */
#define TEXT_CAP (3 * 1024)          /* the text of a message */
#define BODY_CAP (4 * 1024)          /* ... escaped */
#define REQ_CAP (BODY_CAP + 1024)
#define ERR_CAP 512                  /* an error response's body */
#define RX_CHUNK 2048
#define STACK_BYTES (16 * 1024)      /* the TLS handshake runs here */
#define CONNECT_MS 8000
#define WRITE_US (5 * 1000000LL)
#define HEADERS_US (8 * 1000000LL)
#define STALE_US (4 * 1000000LL)     /* a reused connection that sends nothing back by then is dead */
#define GAP_US (8 * 1000000LL)       /* between bytes from the server */
#define MESSAGE_US (120 * 1000000LL)
#define IDLE_CLOSE_US (45 * 1000000LL)
#define WAIT_MS 200                  /* a read or write checks for cancel this often */
#define RETRY_MS 1000
#define FAILS_TO_HOLD 3
#define HOLD_FAILS_US (60 * 1000000LL)
#define HOLD_QUOTA_US (30 * 60 * 1000000LL)
/* As main/image_fetch.c asks of HTTPS on boards with the full UI. */
#define MIN_INTERNAL (12 * 1024)
#define MIN_BLOCK (4 * 1024)
#define INTERNAL (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define PSRAM (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_task;
static StreamBufferHandle_t s_mp3;
static char *s_text;
/* Under s_lock. */
static uint32_t s_job, s_cancel;
static bool s_busy;                  /* from muse_tts_begin() until the job has finished */
static bool s_posted;                /* begun, not yet picked up by the task */
static bool s_warm;
static muse_tts_state_t s_state = MUSE_TTS_FAILED;
static int64_t s_hold_until;
static bool s_hold_config;
static int s_fails;
static const char *s_hold_why = "";
/* The connection: the task's alone. */
static esp_tls_t *s_tls;
static int s_fd = -1;
static int64_t s_last_use;

typedef enum { RES_OK, RES_NO_RESPONSE, RES_BAD, RES_TIMEOUT, RES_CANCELLED } result_t;

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static bool cancelled(uint32_t job)
{
    portENTER_CRITICAL(&s_lock);
    bool c = s_cancel == job;
    portEXIT_CRITICAL(&s_lock);
    return c;
}

static void close_conn(const char *why)
{
    if (s_tls) {
        ESP_LOGI(TAG, "connection closed: %s", why);
        esp_tls_conn_destroy(s_tls);
        s_tls = NULL;
        s_fd = -1;
    }
}

static bool open_conn(void)
{
    size_t free_int = heap_caps_get_free_size(INTERNAL), block = heap_caps_get_largest_free_block(INTERNAL);
    if (free_int < MIN_INTERNAL || block < MIN_BLOCK) {
        ESP_LOGW(TAG, "skipped, internal RAM low (%uK free, %uK block)", (unsigned)(free_int / 1024),
                 (unsigned)(block / 1024));
        return false;
    }
    int64_t t0 = now_us();
    esp_tls_t *tls = esp_tls_init();
    if (!tls) {
        return false;
    }
    esp_tls_cfg_t cfg = { .crt_bundle_attach = esp_crt_bundle_attach, .timeout_ms = CONNECT_MS };
    int fd = -1;
    if (esp_tls_conn_new_sync(MUSE_TTS_HOST, strlen(MUSE_TTS_HOST), PORT, &cfg, tls) != 1 ||
        esp_tls_get_conn_sockfd(tls, &fd) != ESP_OK || fd < 0) {
        esp_tls_error_handle_t h = NULL;
        int code = 0, flags = 0;
        esp_err_t err = esp_tls_get_error_handle(tls, &h) == ESP_OK && h
                            ? esp_tls_get_and_clear_last_error(h, &code, &flags)
                            : ESP_FAIL;
        if (flags) {
            ESP_LOGW(TAG, "can't reach " MUSE_TTS_HOST ": its certificate didn't verify (flags 0x%x)", flags);
        } else {
            ESP_LOGW(TAG, "can't reach " MUSE_TTS_HOST ": %s (-0x%04x)", esp_err_to_name(err), (unsigned)-code);
        }
        esp_tls_conn_destroy(tls);
        return false;
    }
    lwip_fcntl(fd, F_SETFL, lwip_fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    s_tls = tls;
    s_fd = fd;
    s_last_use = now_us();
    ESP_LOGI(TAG, "connected in %d ms (int=%uK/%uK)", (int)((now_us() - t0) / 1000),
             (unsigned)(heap_caps_get_free_size(INTERNAL) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(INTERNAL) / 1024));
    return true;
}

/* Waits up to WAIT_MS for the socket to be ready. */
static void wait_fd(bool write)
{
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s_fd, &set);
    struct timeval tv = { .tv_sec = 0, .tv_usec = WAIT_MS * 1000 };
    select(s_fd + 1, write ? NULL : &set, write ? &set : NULL, NULL, &tv);
}

static bool write_all(const char *p, size_t len, uint32_t job)
{
    int64_t deadline = now_us() + WRITE_US;
    while (len) {
        if (cancelled(job) || now_us() > deadline) {
            return false;
        }
        ssize_t n = esp_tls_conn_write(s_tls, p, len);
        if (n > 0) {
            p += n;
            len -= n;
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            wait_fd(n == ESP_TLS_ERR_SSL_WANT_WRITE);
        } else {
            return false;
        }
    }
    return true;
}

typedef struct {
    uint32_t job;
    const muse_tts_resp_t *resp;
    int64_t first_us;
    size_t bytes;
    char *err;                       /* ERR_CAP */
    size_t err_len;
} rx_t;

/* Body bytes: audio to the chat session, waiting while it has no room; an error's text kept. */
static bool sink(void *ctx, const uint8_t *data, size_t len)
{
    rx_t *rx = ctx;
    if (rx->resp->status != 200 || !rx->resp->audio) {
        size_t take = ERR_CAP - 1 - rx->err_len < len ? ERR_CAP - 1 - rx->err_len : len;
        memcpy(rx->err + rx->err_len, data, take);
        rx->err_len += take;
        rx->err[rx->err_len] = '\0';
        return true;
    }
    if (!rx->first_us) {
        rx->first_us = now_us();
    }
    while (len) {
        if (cancelled(rx->job)) {
            return false;
        }
        size_t n = xStreamBufferSend(s_mp3, data, len, pdMS_TO_TICKS(WAIT_MS));
        data += n;
        len -= n;
        rx->bytes += n;
    }
    return true;
}

/* Nothing at all from a reused connection (it may have died while idle, in a
 * Wi-Fi rejoin say) is RES_NO_RESPONSE, after STALE_US, so it's replaced. */
static result_t read_response(rx_t *rx, muse_tts_resp_t *r, bool reused)
{
    uint8_t buf[RX_CHUNK];
    bool any = false;
    int64_t start = now_us(), last = start;
    for (;;) {
        if (cancelled(rx->job)) {
            return RES_CANCELLED;
        }
        int64_t t = now_us();
        int64_t quiet = r->state != MUSE_TTS_RESP_HEAD ? GAP_US : reused && !any ? STALE_US : HEADERS_US;
        if (t - start > MESSAGE_US || t - last > quiet) {
            return any ? RES_TIMEOUT : RES_NO_RESPONSE;
        }
        ssize_t n = esp_tls_conn_read(s_tls, (char *)buf, sizeof(buf));
        if (n > 0) {
            any = true;
            bool more = muse_tts_resp_feed(r, buf, (size_t)n, sink, rx);
            last = now_us();
            if (!more) {
                return r->state == MUSE_TTS_RESP_DONE ? RES_OK : cancelled(rx->job) ? RES_CANCELLED : RES_BAD;
            }
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            wait_fd(n == ESP_TLS_ERR_SSL_WANT_WRITE);
        } else if (n == 0) {
            muse_tts_resp_eof(r);
            return r->state == MUSE_TTS_RESP_DONE ? RES_OK : any ? RES_BAD : RES_NO_RESPONSE;
        } else {
            return any ? RES_BAD : RES_NO_RESPONSE;
        }
    }
}

/* Waits out the retry delay; false if the job is cancelled meanwhile. */
static bool pause_for_retry(uint32_t job)
{
    for (int waited = 0; waited < RETRY_MS; waited += WAIT_MS) {
        if (cancelled(job)) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(WAIT_MS));
    }
    return !cancelled(job);
}

static void finish(uint32_t job, muse_tts_err_t verdict, bool stopped)
{
    int64_t t = now_us();
    const char *hold = NULL;
    portENTER_CRITICAL(&s_lock);
    if (verdict == MUSE_TTS_OK) {
        s_fails = 0;
    } else if (stopped) {
        /* cancelled: not the server's doing */
    } else if (verdict == MUSE_TTS_ERR_CONFIG) {
        s_hold_config = true;
        hold = "until a tts setting changes";
    } else if (verdict == MUSE_TTS_ERR_QUOTA) {
        s_hold_until = t + HOLD_QUOTA_US;
        s_hold_why = "out of credits";
        hold = "for 30 min";
    } else if (++s_fails >= FAILS_TO_HOLD) {
        s_fails = 0;
        s_hold_until = t + HOLD_FAILS_US;
        s_hold_why = "failing";
        hold = "for 60 s";
    }
    if (s_job == job) {
        s_state = verdict == MUSE_TTS_OK ? MUSE_TTS_DONE : MUSE_TTS_FAILED;
    }
    s_busy = false;
    portEXIT_CRITICAL(&s_lock);
    if (hold) {
        ESP_LOGW(TAG, "captions only %s", hold);
    }
}

static void run(uint32_t job)
{
    int64_t t0 = now_us();
    if (cancelled(job)) {
        finish(job, MUSE_TTS_ERR_MESSAGE, true);
        return;
    }
    char *req = heap_caps_malloc(REQ_CAP, PSRAM);
    char *body = heap_caps_malloc(BODY_CAP, PSRAM);
    char *err = heap_caps_malloc(ERR_CAP, PSRAM);
    size_t len = 0, text_len = 0;
    if (req && body && err) {
        char key[MUSE_TTS_KEY_MAX + 1], voice[MUSE_TTS_VOICE_MAX + 1];
        muse_settings_tts_key(key);
        muse_settings_tts_voice(voice);
        text_len = muse_tts_json_escape(s_text, body, BODY_CAP);
        len = text_len ? muse_tts_request(req, REQ_CAP, voice, key, CONFIG_MUSE_TTS_MODEL, body) : 0;
        mbedtls_platform_zeroize(key, sizeof(key));
        mbedtls_platform_zeroize(voice, sizeof(voice));
    }
    /* With the text in, only a key, voice ID or model a request can't carry leaves no request. */
    muse_tts_err_t verdict = len || !text_len ? MUSE_TTS_ERR_MESSAGE : MUSE_TTS_ERR_CONFIG;
    const char *why = len ? "no connection" : text_len ? "key, voice ID or model not usable" : "no request";
    int status = 0;
    char code[32] = "";
    bool retried = false, stopped = false;
    rx_t rx = { .job = job, .err = err };
    for (int attempt = 0; len && attempt < 3; attempt++) {
        bool reused = s_tls != NULL;
        if (!reused && !open_conn()) {
            break;
        }
        muse_tts_resp_t r;
        muse_tts_resp_init(&r);
        rx.resp = &r;
        rx.err_len = 0;
        err[0] = '\0';
        result_t res = write_all(req, len, job) ? read_response(&rx, &r, reused)
                       : cancelled(job)         ? RES_CANCELLED
                                                : RES_NO_RESPONSE;
        s_last_use = now_us();
        if (res == RES_CANCELLED) {
            close_conn("cancelled");
            stopped = true;
            why = "cancelled";
            break;
        }
        if (res == RES_NO_RESPONSE && reused) {
            close_conn("stale");   /* the server dropped the idle connection: a new one */
            continue;
        }
        status = r.status;
        if (res == RES_OK && status == 200 && r.audio) {
            verdict = MUSE_TTS_OK;
            if (r.close) {
                close_conn("server closes it");
            }
            break;
        }
        close_conn(res == RES_TIMEOUT ? "timed out" : "error");
        why = res == RES_TIMEOUT ? "timed out" : status == 200 ? "not audio" : status ? "refused" : "no answer";
        verdict = status && status != 200 ? muse_tts_classify(status, err, code, sizeof(code)) : MUSE_TTS_ERR_MESSAGE;
        if (verdict == MUSE_TTS_ERR_RETRY && !retried && !rx.bytes) {
            retried = true;
            ESP_LOGW(TAG, "HTTP %d (%s): trying again in 1 s", status, code[0] ? code : "busy");
            if (!pause_for_retry(job)) {
                stopped = true;
                why = "cancelled";
                break;
            }
            continue;
        }
        if (verdict == MUSE_TTS_ERR_RETRY) {
            verdict = MUSE_TTS_ERR_MESSAGE;
        }
        break;
    }
    if (req) {
        mbedtls_platform_zeroize(req, REQ_CAP);
    }
    heap_caps_free(req);
    heap_caps_free(body);
    heap_caps_free(err);
    int64_t t = now_us();
    if (verdict == MUSE_TTS_OK) {
        ESP_LOGI(TAG, "message %lu: %u bytes of text, first audio after %d ms, %u KB in %d ms", (unsigned long)job,
                 (unsigned)strlen(s_text), rx.first_us ? (int)((rx.first_us - t0) / 1000) : -1,
                 (unsigned)(rx.bytes / 1024), (int)((t - t0) / 1000));
    } else if (status) {
        ESP_LOGW(TAG, "message %lu: HTTP %d%s%s%s, %s after %d ms", (unsigned long)job, status, code[0] ? " (" : "",
                 code, code[0] ? ")" : "", why, (int)((t - t0) / 1000));
    } else {
        ESP_LOGW(TAG, "message %lu: %s after %d ms", (unsigned long)job, why, (int)((t - t0) / 1000));
    }
    finish(job, verdict, stopped);
}

static void tts_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, s_tls ? pdMS_TO_TICKS(1000) : portMAX_DELAY);
        uint32_t job = 0;
        bool warm;
        portENTER_CRITICAL(&s_lock);
        if (s_posted) {
            s_posted = false;
            job = s_job;
        }
        warm = s_warm;
        s_warm = false;
        portEXIT_CRITICAL(&s_lock);
        if (job) {
            run(job);
        } else if (warm && !s_tls && muse_tts_ready()) {
            open_conn();
        }
        if (s_tls && now_us() - s_last_use > IDLE_CLOSE_US) {
            close_conn("idle");
        }
    }
}

esp_err_t muse_tts_init(void)
{
    if (s_task) {
        return ESP_OK;
    }
    s_mp3 = xStreamBufferCreateWithCaps(MP3_STREAM, 1, MALLOC_CAP_SPIRAM);
    s_text = heap_caps_malloc(TEXT_CAP, PSRAM);
    if (!s_mp3 || !s_text ||
        xTaskCreatePinnedToCoreWithCaps(tts_task, "muse_tts", STACK_BYTES, NULL, 4, &s_task, 0, PSRAM) != pdPASS) {
        ESP_LOGE(TAG, "start failed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static bool voice_set(void)
{
    return muse_settings_tts_voice_len() != 0;
}

bool muse_tts_ready(void)
{
    if (!s_task || !muse_settings_tts_key_len() || !voice_set()) {
        return false;
    }
    portENTER_CRITICAL(&s_lock);
    bool held = s_hold_config || now_us() < s_hold_until;
    portEXIT_CRITICAL(&s_lock);
    return !held;
}

const char *muse_tts_status(void)
{
    if (!muse_settings_tts_key_len()) {
        return "no key";
    }
    if (!voice_set()) {
        return "no voice";
    }
    portENTER_CRITICAL(&s_lock);
    const char *why = s_hold_config ? "refused" : now_us() < s_hold_until ? s_hold_why : "ready";
    portEXIT_CRITICAL(&s_lock);
    return why;
}

bool muse_tts_begin(uint32_t job, const char *text)
{
    if (!s_task || !job) {
        return false;
    }
    portENTER_CRITICAL(&s_lock);
    bool busy = s_busy;
    s_busy = true;
    portEXIT_CRITICAL(&s_lock);
    if (busy) {
        return false;
    }
    /* The task isn't writing (not busy), and the caller is the only reader. */
    xStreamBufferReset(s_mp3);
    strlcpy(s_text, text, TEXT_CAP);
    portENTER_CRITICAL(&s_lock);
    s_job = job;
    s_cancel = 0;
    s_state = MUSE_TTS_RUNNING;
    s_posted = true;
    portEXIT_CRITICAL(&s_lock);
    xTaskNotifyGive(s_task);
    return true;
}

size_t muse_tts_read(uint32_t job, uint8_t *out, size_t cap)
{
    portENTER_CRITICAL(&s_lock);
    bool mine = s_job == job;
    portEXIT_CRITICAL(&s_lock);
    return mine && s_mp3 ? xStreamBufferReceive(s_mp3, out, cap, 0) : 0;
}

muse_tts_state_t muse_tts_poll(uint32_t job)
{
    portENTER_CRITICAL(&s_lock);
    bool mine = s_job == job;
    muse_tts_state_t st = s_state;
    portEXIT_CRITICAL(&s_lock);
    if (!mine) {
        return MUSE_TTS_FAILED;
    }
    /* Finished: running still, to the reader, until it has all of it. */
    return st != MUSE_TTS_RUNNING && !xStreamBufferIsEmpty(s_mp3) ? MUSE_TTS_RUNNING : st;
}

void muse_tts_cancel(uint32_t job)
{
    if (!s_task) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    bool stop = s_job == job && s_busy;
    if (stop) {
        s_cancel = job;
    }
    portEXIT_CRITICAL(&s_lock);
    if (stop) {
        xTaskNotifyGive(s_task);
    }
}

void muse_tts_warm(void)
{
    if (!muse_tts_ready()) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    s_warm = true;
    portEXIT_CRITICAL(&s_lock);
    xTaskNotifyGive(s_task);
}

void muse_tts_settings_changed(void)
{
    portENTER_CRITICAL(&s_lock);
    s_hold_config = false;
    s_hold_until = 0;
    s_fails = 0;
    portEXIT_CRITICAL(&s_lock);
}
