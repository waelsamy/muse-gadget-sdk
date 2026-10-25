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

/*
 * Answers from the Muse app, read aloud: which chat events outside the
 * gadget's own turns are final assistant messages of the user's main chat.
 * Not the user's own messages, not partial text, not tool or status events,
 * not side chats (is_thread, or another session than the main chat once a
 * turn's acknowledgement has named it), not another gadget's turns (an event,
 * or the message it answers, naming a gadget's device ID), and never one
 * already handled: spoken, skipped, or a turn's own. A message that first
 * shows up within MUSE_RO_REPLAY_US of subscribing is taken for a replay of
 * the history, unless it answers one of this gadget's own notes: a reply that
 * came after its turn gave up on it, which is read out as well.
 */
#define MUSE_RO_ID_MAX 80
#define MUSE_RO_TEXT_MAX 1024
#define MUSE_RO_REPLAY_US (2 * 1000000LL)
#define MUSE_RO_PENDING 2           /* messages being received at once */
#define MUSE_RO_HANDLED 16
#define MUSE_RO_OWN 4
#define MUSE_RO_USERS 8

typedef struct {
    char id[MUSE_RO_ID_MAX];
    char parent[MUSE_RO_ID_MAX];
    char *text;                     /* MUSE_RO_TEXT_MAX, from muse_ro_init */
    size_t len;                     /* its whole length; text keeps what fits */
    unsigned pieces;
    bool used, replay, gadget;
    int64_t at_us;
} muse_ro_msg_t;

typedef struct {
    muse_ro_msg_t msgs[MUSE_RO_PENDING];
    char handled[MUSE_RO_HANDLED][MUSE_RO_ID_MAX];
    unsigned handled_next;
    char own[MUSE_RO_OWN][MUSE_RO_ID_MAX];      /* this gadget's notes, from acknowledgements */
    unsigned own_next;
    char users[MUSE_RO_USERS][MUSE_RO_ID_MAX];  /* user messages a gadget sent */
    unsigned users_next;
    char main_session[MUSE_RO_ID_MAX];
    int64_t subscribed_us;
} muse_ro_t;

typedef struct {
    const char *event;              /* "delta.message_start", "message.assistant", ... */
    const char *id;
    const char *role;
    const char *session;
    const char *parent;             /* reply_to_message_id or parent_message_id */
    const char *device;             /* a device ID the event names */
    const char *text;               /* text_append's piece, or the final text */
    bool ready;                     /* display_text_ready isn't false */
    bool thread;                    /* is_thread */
} muse_ro_event_t;

typedef enum {
    MUSE_RO_NONE,                   /* a piece of text: nothing to log */
    MUSE_RO_SEEN,                   /* logged, nothing decided yet */
    MUSE_RO_SPEAK,
    MUSE_RO_SPEAK_LATE,             /* answers this gadget's own note */
    MUSE_RO_SKIP,
} muse_ro_verdict_t;

typedef struct {
    muse_ro_verdict_t verdict;
    const char *why;                /* SKIP and SEEN: what it is */
    const char *text;               /* SPEAK: valid until the next call */
    size_t len;                     /* the text's whole length */
    unsigned pieces;                /* how many text_append events it came in */
} muse_ro_result_t;

/* texts: MUSE_RO_PENDING * MUSE_RO_TEXT_MAX bytes. */
void muse_ro_init(muse_ro_t *ro, char *texts);
/* A new subscription: messages in progress are dropped and replays expected. */
void muse_ro_subscribed(muse_ro_t *ro, int64_t now_us);
void muse_ro_own(muse_ro_t *ro, const char *id);
void muse_ro_main_session(muse_ro_t *ro, const char *session);
void muse_ro_handled(muse_ro_t *ro, const char *id);
/* A device ID that is a gadget's: Home Link's node ID or device ID. */
bool muse_ro_gadget(const char *device);
void muse_ro_feed(muse_ro_t *ro, const muse_ro_event_t *ev, int64_t now_us, muse_ro_result_t *res);

#ifdef __cplusplus
}
#endif
