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

/* The ElevenLabs request and response (muse_tts.c), without the network:
 * the text it speaks, the HTTP request, the streamed response and what an
 * error means. Host-tested (tests/test_muse_tts.py). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUSE_TTS_HOST "api.elevenlabs.io"
/* Said, and captioned, after a reply cut short. */
#define MUSE_TTS_REST "The rest is in the Muse app."

/*
 * The spoken form of a reply: markdown marks, code blocks, links' targets,
 * bare URLs and emoji left out, line breaks and spaces run together. At most
 * max_chars characters of `text` are spoken: a longer reply (or one that
 * `more` says goes on past `text`) stops at a sentence end in the second half,
 * or at a word, and MUSE_TTS_REST follows. *used is how many bytes of `text`
 * were spoken, so the captions can stop at the same place, and *cut whether
 * it stopped early. Returns the length written to out (always terminated).
 */
size_t muse_tts_speakable(const char *text, bool more, size_t max_chars, char *out, size_t cap, size_t *used,
                          bool *cut);

/* JSON string escaping; returns the length, or 0 if it doesn't fit in cap. */
size_t muse_tts_json_escape(const char *s, char *out, size_t cap);

/*
 * The streaming text-to-speech request: POST, the key in xi-api-key, the
 * escaped text and the model in the body, MP3 at 22.05 kHz and 32 kb/s.
 * Returns its length, or 0 if it doesn't fit, or the voice ID, key or model
 * holds something a path or header can't carry.
 */
size_t muse_tts_request(char *out, size_t cap, const char *voice, const char *key, const char *model,
                        const char *text_json);

/* An HTTP/1.1 response, fed as it arrives. */
typedef enum {
    MUSE_TTS_RESP_HEAD,
    MUSE_TTS_RESP_BODY,
    MUSE_TTS_RESP_DONE,
    MUSE_TTS_RESP_BAD,
} muse_tts_resp_state_t;

typedef struct {
    muse_tts_resp_state_t state;
    int status;
    bool audio;              /* Content-Type audio/... */
    bool chunked;
    bool close;              /* Connection: close, or no length: read to the end */
    int64_t left;            /* Content-Length bytes still to come, -1 unknown */
    char line[160];          /* a header line so far */
    size_t line_len;
    bool line_long;
    uint8_t chunk;           /* chunked decoding step */
    uint64_t chunk_left;
} muse_tts_resp_t;

/* Takes body bytes; false stops the response (cancelled). */
typedef bool (*muse_tts_sink_t)(void *ctx, const uint8_t *data, size_t len);

void muse_tts_resp_init(muse_tts_resp_t *r);
/* Consumes data; body bytes go to sink. Returns false once the response is
 * done, bad or stopped by the sink (r->state says which). */
bool muse_tts_resp_feed(muse_tts_resp_t *r, const uint8_t *data, size_t len, muse_tts_sink_t sink, void *ctx);
/* The connection closed: a body read to its end is done, anything else bad. */
void muse_tts_resp_eof(muse_tts_resp_t *r);

typedef enum {
    MUSE_TTS_OK,
    MUSE_TTS_ERR_RETRY,      /* busy or rate limited: once more after a second */
    MUSE_TTS_ERR_MESSAGE,    /* this message is shown without speech */
    MUSE_TTS_ERR_CONFIG,     /* key, voice or model refused: no speech until a setting changes */
    MUSE_TTS_ERR_QUOTA,      /* out of credits: no speech for a while */
} muse_tts_err_t;

/* What an error response means; its code ("quota_exceeded") goes in code. */
muse_tts_err_t muse_tts_classify(int status, const char *body, char *code, size_t code_cap);

#ifdef __cplusplus
}
#endif
