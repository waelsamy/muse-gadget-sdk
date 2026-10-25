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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Speech from ElevenLabs (CONFIG_MUSE_TTS): one message at a time, as MP3,
 * on a task of its own so the Muse chat session never waits on DNS or a TLS
 * handshake. It keeps its HTTPS connection open between messages and closes
 * it after 45 s without one. The key and voice come from muse_settings and
 * are never logged.
 *
 * Errors hold speech off: a refused key, voice or model until a tts setting
 * changes, running out of credits for 30 minutes, three failures in a row
 * for a minute. The chat session then shows the reply as captions.
 */

typedef enum {
    MUSE_TTS_RUNNING,
    MUSE_TTS_DONE,       /* all of the MP3 has been read */
    MUSE_TTS_FAILED,     /* stopped; whatever arrived has been read */
} muse_tts_state_t;

esp_err_t muse_tts_init(void);

/* A key and voice are set and no error holds speech off. */
bool muse_tts_ready(void);
/* Why muse_tts_ready() is false, or "ready"; for the status JSON. */
const char *muse_tts_status(void);

/* Starts speaking `text` (already speakable, muse_tts_speakable) as job `job`
 * (non-zero). False while the last job is still winding down. */
bool muse_tts_begin(uint32_t job, const char *text);
/* Takes up to cap bytes of the job's MP3. Never waits. */
size_t muse_tts_read(uint32_t job, uint8_t *out, size_t cap);
muse_tts_state_t muse_tts_poll(uint32_t job);
/* Stops the job; it fails within about 200 ms. */
void muse_tts_cancel(uint32_t job);

/* Opens the connection ahead of a reply, if speech is ready. */
void muse_tts_warm(void);
/* A tts setting changed: clears any hold. */
void muse_tts_settings_changed(void);

#ifdef __cplusplus
}
#endif
