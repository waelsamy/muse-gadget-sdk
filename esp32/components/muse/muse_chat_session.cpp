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
 * The Muse chat session: one HTTP-over-Noise connection to the VM (the transport
 * Home Link uses: TLS, WebSocket upgrade on /v1/noise, Noise handshake, then
 * multiplexed request streams), and the push-to-talk turns that run over it.
 *
 * A turn:
 *   1. POST /api/voice/dictation, request body left open; the mic is streamed
 *      up as 24 kHz PCM16 while the button is held, then half-closed. The VM
 *      answers with NDJSON transcripts (cumulative partials, then a final).
 *   2. POST /chat/stream with the transcript. The reply arrives as events on
 *      the connection's long-lived POST /chat/subscribe stream: one or more
 *      assistant messages, each delta.message_start / text_append / message_done.
 *   3. Each finished message is spoken by ElevenLabs (CONFIG_MUSE_TTS,
 *      muse_tts.c) with the captions following, or else shown at reading
 *      pace; Muse doesn't speak gadget replies itself.
 * A turn has no explicit end event; like Sidekick, it settles once every
 * message is done and nothing has arrived for a few seconds.
 *
 * Everything network-side runs on one task. The voice task talks to it through
 * a command queue, a stream buffer of mic audio, an event queue (captions) and
 * a stream buffer of reply audio. A generation number tags each turn so that
 * events and audio of a cancelled turn are dropped.
 *
 * A typed turn (muse_hatch_text_turn, from the serial console) skips step 1:
 * the text goes to /chat/stream and the reply streams back to the console as
 * "@chat" lines instead of to the voice task, and with CONFIG_MUSE_TTS it's
 * spoken once the turn is over, if it would be heard and wasn't sent quietly.
 *
 * With CONFIG_MUSE_TTS, text spoken outside a turn (a typed turn's reply,
 * voice.say, an answer from the Muse app) waits in a queue until the voice
 * task, idle, asks for it (muse_hatch_speak_begin): a turn of its own,
 * P_SPEAK, that only speaks and needs no connection to the VM. It takes one
 * message from the queue at a time; a typed turn that comes meanwhile waits
 * for the one being spoken to end (text_hold), then goes, and the rest of
 * the queue is spoken after it.
 *
 * Answers from the Muse app: the subscription carries the main chat's events
 * whoever wrote in it. Outside a turn, or rejected by one, they go to
 * app_event(), which logs each and, with "read app answers aloud" on, queues
 * the final assistant messages to be spoken (muse_ro_feed in
 * muse_tts_proto.c decides which). While that's on and they could be heard,
 * the connection stays up: no idle close, reconnecting with backoff even
 * while resting (stay_online).
 */

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

extern "C" {
#include "cJSON.h"
#include "minimp3.h"
#include "muse_account_api.h"
#include "muse_link.h"
#include "muse_settings.h"
#include "muse_wifi.h"
#if CONFIG_MUSE_TTS
#include "muse_state.h"
#include "muse_tts.h"
#include "muse_tts_proto.h"
#endif
}
#include "muse_chat_priv.h"

#include <xplat/noise/core/ClientSession.h>
#include <xplat/noise/core/PsaCryptoBackend.h>
#include <xplat/noise/core/ServiceCodec.h>

using namespace musegadgets::noise::core;

static const char *TAG = "muse_chat_session";

#define NOISE_PATH "/v1/noise"
#define NOISE_PORT 443
#define IO_TIMEOUT_US (15 * 1000000LL)

#define MIC_RATE 16000
#define DICT_RATE 24000
#define DICT_CHUNK_BYTES 8192              /* ~170 ms at 24 kHz, as hatch-test sends */
#define SCRATCH (64 * 1024)                /* inbound frames reassemble up to this */
#define NDJSON_LINE_MAX (16 * 1024)               /* one NDJSON line / the chat ack */
#define SUB_LINE_MAX (256 * 1024)          /* an event line grows its buffer up to this */
#define CHAT_PART (16 * 1024)              /* one body chunk of a long typed message */
#if CONFIG_MUSE_HATCH_COMPACT_BUFFERS       /* 2 MB of PSRAM: see its Kconfig help */
#define MP3_BUF (128 * 1024)
#define IN_BYTES (MIC_RATE * 2 * 2)        /* 2 s of mic backlog while connecting */
#define OUT_BYTES (MIC_RATE * 2 * 1)       /* 1 s of decoded reply */
#else
#define MP3_BUF (512 * 1024)
#define IN_BYTES (MIC_RATE * 2 * 8)        /* 8 s of mic backlog while connecting */
#define OUT_BYTES (MIC_RATE * 2 * 2)       /* 2 s of decoded reply */
#endif
#define MP3_HOLD (1441 + 4)               /* the largest MP3 frame and the next header */
#define MP3_POLL_ROOM (SCRATCH + 8192)     /* stop reading the socket below this much MP3 room */
static_assert(MP3_BUF > MP3_POLL_ROOM + MP3_HOLD, "reads would stall with the MP3 buffer empty");
#define EV_TEXT 72
#define TEXT_MAX 1024                      /* a message's text, for captions timed to its speech */
#define SPEECH_CHARS_PER_S 14              /* until the speech's length is known */
#define TEXT_CHARS_PER_S 16                /* speaker off: reading pace, a little over speech */
#define TEXT_HOLD_S 2                      /* speaker off: how long a message's last lines stay up */
#define SPEECH_MAX 4                       /* messages waiting to be spoken outside a turn */
#define SAY_MAX 4096                       /* what's kept of a text to say */
#define SPOKEN_CAP (3 * 1024)              /* a message as sent to ElevenLabs */
#define TTS_FIRST_US (10 * 1000000LL)      /* no speech by then: the message is shown without it */
#define TTS_BUSY_US (1000000LL)            /* how long to wait for the last message's speech to stop */
#define SPEAK_SETTLE_US (300 * 1000LL)     /* after the last message is spoken */
#define SPEAK_CAP_US (5 * 60 * 1000000LL)
#define STAY_BATTERY_MIN 20                /* %: below it on battery, Wi-Fi naps again */
#define SPOKEN_SAVE_US (2 * 1000000LL)     /* after an answer is read out, its ID is saved */

#define PING_US (20 * 1000000LL)
#define DEAD_US (60 * 1000000LL)           /* nothing from the server, pongs included */
#define SILENT_US (PING_US + 10 * 1000000LL)   /* no pong to the last ping: a turn checks it first */
#define PROBE_US (1500 * 1000LL)           /* ... waiting this long for an answer to a ping */
#define IDLE_CLOSE_US (10 * 60 * 1000000LL)
#define AUTO_RETRY_MIN_US (5 * 1000000LL)  /* connecting without a turn, after a failure */
#define AUTO_RETRY_MAX_US (120 * 1000000LL)
#define AUTO_RETRY_REST_MAX_US (10 * 60 * 1000000LL)   /* resting, on battery */
#define STABLE_US (60 * 1000000LL)         /* a connection that lasted this long starts the backoff over */
#define FINAL_TIMEOUT_US (15 * 1000000LL)  /* release -> final transcript */
#define REPLY_TIMEOUT_US (60 * 1000000LL)  /* chat posted -> first assistant message */
#define TURN_CAP_US (180 * 1000000LL)
#define SETTLE_US (3 * 1000000LL)          /* quiet period that ends a turn */
#define BUSY_HOLD_US (20 * 1000000LL)      /* how long a busy agent keeps it open */
#define TEXT_REPLY_TIMEOUT_US (5 * 60 * 1000000LL)   /* typed turns: agents can work a while */
#define TEXT_TURN_CAP_US (15 * 60 * 1000000LL)
#define TEXT_BUSY_HOLD_US (5 * 60 * 1000000LL)
/*
 * The VM's streaming dictation has no ASR behind it right now, so each press
 * goes to the chat as a voice note, the way the phone app sends them, and the
 * server transcribes it. Set to 0 to stream to /api/voice/dictation instead.
 */
#define VOICE_NOTE 1
#define NOTE_MAX_BYTES (MIC_RATE * 2 * 20) /* 20 s of 16 kHz PCM; Muse stops at 15 */
#define NOTE_PART_BYTES (DICT_CHUNK_BYTES / 4 * 3)   /* staged PCM that base64s to one body chunk */

#define MAX_MSGS 8

/* ---- Voice task <-> session task ---- */

enum cmd_type_t : uint8_t {
    CMD_CONNECT, CMD_FORGET, CMD_BEGIN, CMD_END, CMD_CANCEL, CMD_TEXT, CMD_TEXT_CANCEL, CMD_WAKE, CMD_SPEAK, CMD_SAY,
    CMD_EVENT
};

struct cmd_t {
    cmd_type_t type;
    uint32_t gen;
    char *text;              /* CMD_TEXT, CMD_SAY, CMD_EVENT: malloc'd, freed by the session task */
    bool quiet;              /* CMD_TEXT: its reply isn't spoken */
};

struct ev_t {
    muse_hatch_ev_t type;
    uint32_t gen;
    char text[EV_TEXT];
};

static QueueHandle_t s_cmds, s_events;
static StreamBufferHandle_t s_in, s_out;
static std::atomic<uint32_t> s_gen{0};
static std::atomic<bool> s_resting{false};

/* ---- Connection ---- */

struct conn_t {
    esp_tls_t *tls;
    PsaCryptoBackend *crypto;
    ClientSession *session;
    uint8_t *ws, *rx, *tf, *sr, *svc, *env;   /* PSRAM scratch */
    int64_t next_id;
    int64_t sub_id;
    int64_t since_us, last_rx_us, last_ping_us, last_use_us;
};

static conn_t s_conn;
static bool s_connected;
static muse_hatch_vm_t s_vm;       /* cached per-VM credentials */
static bool s_vm_direct;           /* s_vm.vm_token is the device token itself */
static char s_host[MUSE_HOST_MAX + 1];
/* When to connect without a turn asking: once Wi-Fi is up, again with backoff
 * if that fails or the connection drops, not after an idle close. */
static int64_t s_auto_next_us;
static int64_t s_auto_backoff_us = AUTO_RETRY_MIN_US;

/* ---- Streams on the connection ---- */

enum kind_t : uint8_t { K_NONE, K_SUB, K_DICT, K_CHAT, K_TTS };

struct stream_t {
    int64_t id;
    kind_t kind;
    int status;
    int msg;                 /* K_TTS: index into the turn's messages */
    char *line;              /* NDJSON line / buffered body */
    size_t cap;              /* line's size: NDJSON_LINE_MAX, grown for long event lines */
    size_t len;
    bool overflow;
};

#define MAX_STREAMS 6
static stream_t s_streams[MAX_STREAMS];

/* ---- The current turn ---- */

enum phase_t : uint8_t { P_IDLE, P_LISTEN, P_WAIT_FINAL, P_WAIT_REPLY, P_SPEAK };

enum tts_t : uint8_t { TTS_NONE, TTS_QUEUED, TTS_ACTIVE, TTS_FINISHED };

struct msg_t {
    char id[80];
    size_t len;              /* reply text length so far */
    char tail[128];          /* its last characters, for the caption */
    bool done;
    tts_t tts;
    uint32_t pcm_start;      /* where its speech starts in the reply audio */
    uint32_t pcm_frames;     /* how long it is; 0 until the MP3 has all arrived */
};

struct resampler_t {
    uint32_t step;           /* Q16 input samples per output sample */
    uint32_t pos;
    int16_t prev;
};

struct turn_t {
    phase_t phase;
    uint32_t gen;
    bool text;               /* typed at the console: the reply goes there (and is spoken, unless quiet) */
    bool quiet;              /* a typed turn whose reply isn't spoken (chat.quiet) */
    bool end_requested, end_sent, chat_posted, acked;
    int64_t dict_id, chat_id;
    int64_t start_us, end_sent_us, chat_us, last_event_us, last_content_us;
    uint64_t sent24;         /* 24 kHz frames sent to dictation */
    resampler_t up;
    uint8_t *chunk;          /* DICT_CHUNK_BYTES, plus the note's tail */
    size_t chunk_len;
    uint8_t *note;           /* NOTE_PART_BYTES of 16 kHz PCM waiting for base64 */
    size_t note_len;
    size_t pcm_bytes;        /* the note so far */
    size_t body_sent;
    char *texts;             /* MAX_MSGS * TEXT_MAX: each message's text */
    uint32_t pcm_out;        /* reply audio frames handed to the voice task */
    char committed[512];     /* finals that arrived before the half-close */
    char partial[512];
    char user_ids[2][80];
    bool stopped;            /* by a press or a cancel: replies arriving later aren't read out */
    muse_chat_rejected_t rejected;
    msg_t msgs[MAX_MSGS];
    int nmsgs;
    bool agent_busy;
    /* TTS */
    int tts_msg;             /* message being fetched (or shown, speaker off), or -1 */
    bool silent;             /* speaker off: tts_msg is paced by silence, not fetched */
    uint32_t tts_job;        /* its ElevenLabs job (muse_tts.h), 0 if none */
    int64_t tts_start_us, tts_wait_us;
    bool tts_got;            /* some of its MP3 has arrived */
    uint8_t *mp3;            /* MP3_BUF */
    size_t mp3_len;
    bool mp3_ended;
    mp3dec_t dec;
    resampler_t down;
    int kbps;
    int down_rate;
};

/* 10 KB, most of it the MP3 decoder: in PSRAM on boards that let static data go
 * there (the AIPI), so Wi-Fi setup and TLS have the internal RAM. */
EXT_RAM_BSS_ATTR static turn_t s_turn;

/* Turn milestones, logged together when the turn ends. */
enum mark_t : uint8_t { M_RELEASE, M_SENT, M_ACK, M_TEXT, M_DONE, M_TTS, M_MP3, M_AUDIO, M_COUNT };
static const char *const MARK_NAMES[M_COUNT] = { "release", "sent", "ack", "text", "done", "tts", "mp3", "audio" };
static int64_t s_marks[M_COUNT];
static char s_reply_shown[EV_TEXT];   /* the pre-speech caption last sent */

static void mark(mark_t m);
static bool open_note(void);
static bool poll_socket(void);
static void log_marks(void);
static int16_t *s_pcm;       /* MINIMP3_MAX_SAMPLES_PER_FRAME */
static int16_t *s_pcm16;     /* resampled output */
static int64_t s_last_seq;

#if CONFIG_MUSE_TTS
/* Text to speak outside a turn, oldest first. */
struct speech_t {
    char tag[8];             /* where it came from, for the log */
    char src[12];            /* the short ID of the message it came from, or "" */
    size_t len;              /* its whole length; text keeps up to TEXT_MAX - 1 bytes */
    char *text;              /* TEXT_MAX */
};
static speech_t s_speech[SPEECH_MAX];
static int s_speech_head, s_speech_count;
static unsigned s_speech_seq;
static std::atomic<bool> s_speech_ready{false};   /* something waits and no turn runs */
static char *s_text_held;    /* a typed turn waiting for the speaking turn to end (text_hold) */
static bool s_text_held_quiet;
static char *s_spoken;       /* SPOKEN_CAP: the message going to ElevenLabs */
static uint32_t s_tts_seq;
EXT_RAM_BSS_ATTR static muse_ro_t s_ro;   /* answers from the Muse app */
static bool s_sub_first, s_sub_other;   /* sub_line() logged them for this subscription */
static portMUX_TYPE s_spoken_lock = portMUX_INITIALIZER_UNLOCKED;
static uint64_t s_spoken_ids[MUSE_RO_SPOKEN];   /* to save; under s_spoken_lock */
static esp_timer_handle_t s_spoken_timer;

static bool speech_push(const char *tag, const char *src, const char *text, size_t len);

/* "Read app answers aloud" is on. */
static bool readout_on(void)
{
    return muse_settings_tts_on() && muse_settings_tts_app();
}

/* Speech could be heard: a key and a voice set, the speaker on and up. */
static bool speech_audible(void)
{
    return muse_settings_tts_key_len() && muse_settings_tts_voice_len() && muse_settings_speaker_on() &&
           muse_settings_volume();
}
#endif

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static void mark(mark_t m)
{
    if (!s_marks[m]) {
        s_marks[m] = now_us();
    }
}

static void log_marks(void)
{
    char line[160];
    int n = 0;
    for (int i = M_SENT; i < M_COUNT && n < (int)sizeof(line); i++) {
        if (s_marks[M_RELEASE] && s_marks[i]) {
            n += snprintf(line + n, sizeof(line) - n, " %s +%d", MARK_NAMES[i],
                          (int)((s_marks[i] - s_marks[M_RELEASE]) / 1000));
        }
    }
    ESP_LOGI(TAG, "timing (ms after release):%s", n ? line : " none");
}

static void *psram_alloc(size_t n)
{
    return heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
}

static void *json_alloc(size_t n)
{
    return psram_alloc(n);
}

/* ---- Events to the voice task ---- */

static void emit(muse_hatch_ev_t type, const char *text)
{
    if (s_turn.text) {
        return;   /* typed turns report to the console instead */
    }
    ev_t ev = {};
    ev.type = type;
    ev.gen = s_turn.gen;
    if (type == MUSE_HATCH_EV_HEARD) {
        muse_hatch_tail_words(text ? text : "", ev.text, sizeof(ev.text));
    } else if (text) {
        strlcpy(ev.text, text, sizeof(ev.text));
    }
    /* Captions are lossy; the end of a turn, and whether the note got there, must get through. */
    TickType_t wait = (type == MUSE_HATCH_EV_DONE || type == MUSE_HATCH_EV_ERROR || type == MUSE_HATCH_EV_SENT)
                          ? pdMS_TO_TICKS(200)
                          : 0;
    xQueueSend(s_events, &ev, wait);
}

/* ---- TLS / WebSocket (from hatch-link's noise_control.cpp) ---- */

static bool write_all(esp_tls_t *tls, const void *buf, size_t len)
{
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    int64_t deadline = now_us() + IO_TIMEOUT_US;
    while (len) {
        if (now_us() >= deadline) {
            return false;
        }
        ssize_t n = esp_tls_conn_write(tls, p, len);
        if (n > 0) {
            p += n;
            len -= n;
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            ESP_LOGW(TAG, "tls write: %d (errno %d)", (int)n, errno);
            return false;
        }
    }
    return true;
}

/* Reads exactly len bytes, waiting up to the I/O timeout. */
static bool read_all(esp_tls_t *tls, uint8_t *buf, size_t len)
{
    int64_t deadline = now_us() + IO_TIMEOUT_US;
    while (len) {
        if (now_us() >= deadline) {
            return false;
        }
        ssize_t n = esp_tls_conn_read(tls, buf, len);
        if (n > 0) {
            buf += n;
            len -= n;
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            return false;
        }
    }
    return true;
}

static bool ws_send_binary(esp_tls_t *tls, const uint8_t *payload, size_t len)
{
    uint8_t hdr[14];
    size_t hl;
    hdr[0] = 0x82;   /* FIN | binary */
    if (len < 126) {
        hdr[1] = 0x80 | len;
        hl = 2;
    } else if (len <= 65535) {
        hdr[1] = 0x80 | 126;
        hdr[2] = len >> 8;
        hdr[3] = len & 0xff;
        hl = 4;
    } else {
        hdr[1] = 0x80 | 127;
        for (int i = 0; i < 8; i++) {
            hdr[2 + i] = (uint64_t)len >> (56 - 8 * i);
        }
        hl = 10;
    }
    uint32_t key = esp_random();
    memcpy(hdr + hl, &key, 4);
    hl += 4;
    if (!write_all(tls, hdr, hl)) {
        return false;
    }
    const uint8_t *mk = reinterpret_cast<const uint8_t *>(&key);
    uint8_t chunk[512];
    for (size_t off = 0; off < len;) {
        size_t n = len - off < sizeof(chunk) ? len - off : sizeof(chunk);
        for (size_t i = 0; i < n; i++) {
            chunk[i] = payload[off + i] ^ mk[(off + i) & 3];
        }
        if (!write_all(tls, chunk, n)) {
            return false;
        }
        off += n;
    }
    return true;
}

static bool ws_send_ping(esp_tls_t *tls)
{
    uint8_t frame[6] = { 0x89, 0x80 };
    uint32_t key = esp_random();
    memcpy(frame + 2, &key, 4);
    return write_all(tls, frame, sizeof(frame));
}

/*
 * Reads one WebSocket frame. With `wait` false, returns -2 at once if nothing
 * is pending. Returns the payload length, -3 for a ping/pong (answered here),
 * 0 when the peer closed, -1 on error.
 */
static ssize_t ws_recv(esp_tls_t *tls, uint8_t *buf, size_t cap, bool wait)
{
    uint8_t hdr[2];
    int64_t deadline = now_us() + IO_TIMEOUT_US;
    for (;;) {
        ssize_t n = esp_tls_conn_read(tls, hdr, 1);
        if (n == 1) {
            break;
        }
        if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (!wait) {
                return -2;
            }
            if (now_us() >= deadline) {
                return -1;
            }
            vTaskDelay(1);
            continue;
        }
        return n == 0 ? 0 : -1;
    }
    if (!read_all(tls, hdr + 1, 1)) {
        return -1;
    }
    uint8_t opcode = hdr[0] & 0x0f;
    bool masked = hdr[1] & 0x80;
    uint64_t plen = hdr[1] & 0x7f;
    uint8_t ext[8];
    if (plen == 126) {
        if (!read_all(tls, ext, 2)) {
            return -1;
        }
        plen = (ext[0] << 8) | ext[1];
    } else if (plen == 127) {
        if (!read_all(tls, ext, 8)) {
            return -1;
        }
        plen = 0;
        for (int i = 0; i < 8; i++) {
            plen = (plen << 8) | ext[i];
        }
    }
    uint8_t mask[4] = { 0 };
    if (masked && !read_all(tls, mask, 4)) {
        return -1;
    }
    if (plen > cap) {
        ESP_LOGE(TAG, "WS frame too large: %llu", (unsigned long long)plen);
        return -1;
    }
    if (!read_all(tls, buf, plen)) {
        return -1;
    }
    if (masked) {
        for (size_t i = 0; i < plen; i++) {
            buf[i] ^= mask[i & 3];
        }
    }
    if (opcode == 0x8) {
        ESP_LOGW(TAG, "WS close frame");
        return -1;
    }
    if (opcode == 0x9) {
        uint8_t pong[6] = { 0x8A, (uint8_t)(0x80 | plen), 0, 0, 0, 0 };   /* mask key 0 */
        write_all(tls, pong, sizeof(pong));
        if (plen) {
            write_all(tls, buf, plen);
        }
        return -3;
    }
    if (opcode == 0xA) {
        return -3;
    }
    return (ssize_t)plen;
}

/* Query escaping as hatch-link's noise_upgrade.h: keeps RFC 3986 unreserved plus !~*'(). */
static void query_escape(const char *in, char *out, size_t cap)
{
    static const char *hex = "0123456789ABCDEF";
    size_t o = 0;
    for (; *in && o + 4 < cap; in++) {
        unsigned char c = *in;
        if (isalnum(c) || strchr("-_.!~*'()", c)) {
            out[o++] = c;
        } else {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        }
    }
    out[o] = '\0';
}

/* Returns the HTTP status of the upgrade (101 on success), or 0. */
static int ws_upgrade(esp_tls_t *tls, const char *vm_id, const char *token)
{
    char id[3 * 128 + 1];
    query_escape(vm_id, id, sizeof(id));
    size_t cap = 512 + strlen(id) + strlen(token) + strlen(s_host);
    char *req = static_cast<char *>(malloc(cap));
    if (!req) {
        return 0;
    }
    int len = snprintf(req, cap,
                       "GET " NOISE_PATH "?vm_id=%s HTTP/1.1\r\n"
                       "Host: %s\r\n"
                       "Authorization: Bearer %s\r\n"
                       "Upgrade: websocket\r\n"
                       "Connection: Upgrade\r\n"
                       "Sec-WebSocket-Version: 13\r\n"
                       "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                       "\r\n",
                       id, s_host, token);
    bool sent = write_all(tls, req, len);
    free(req);
    if (!sent) {
        return 0;
    }
    /* Edge error responses carry a ~1.4 KB Proxy-Status header. */
    const size_t kCap = 4096;
    char *hdr = static_cast<char *>(malloc(kCap));
    if (!hdr) {
        return 0;
    }
    size_t have = 0;
    int status = 0;
    int64_t deadline = now_us() + IO_TIMEOUT_US;
    while (now_us() < deadline && have < kCap) {
        ssize_t n = esp_tls_conn_read(tls, hdr + have, kCap - have);
        if (n > 0) {
            size_t from = have >= 3 ? have - 3 : 0;
            have += n;
            bool end = false;
            for (size_t i = from; i + 3 < have; i++) {
                if (!memcmp(hdr + i, "\r\n\r\n", 4)) {
                    end = true;
                    break;
                }
            }
            if (end) {
                break;
            }
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            break;
        }
    }
    if (have >= 12 && !memcmp(hdr, "HTTP/", 5)) {
        status = atoi(hdr + 9);
    }
    free(hdr);
    return status;
}

static bool noise_handshake(conn_t *c)
{
    ByteSpan out(c->ws, ClientSession::kMaxOutboundWebSocketPayloadSize);
    auto m1 = c->session->WriteHandshakeMessage1(out);
    if (!m1.ok() || !ws_send_binary(c->tls, c->ws, m1.size())) {
        ESP_LOGE(TAG, "handshake msg1 failed");
        return false;
    }
    ssize_t n = ws_recv(c->tls, c->rx, SCRATCH, true);
    if (n <= 0) {
        ESP_LOGE(TAG, "handshake msg2 not received (%d)", (int)n);
        return false;
    }
    uint8_t extra[256];
    size_t extra_len = 0;
    Status st = c->session->ReadHandshakeMessage2(ConstByteSpan(c->rx, n), ByteSpan(extra, sizeof(extra)), extra_len);
    if (!st.ok()) {
        ESP_LOGE(TAG, "handshake msg2: %s", st.str());
        return false;
    }
    /* The owner's msg3 payload is an empty protobuf; the bearer header authenticated us. */
    auto m3 = c->session->WriteHandshakeMessage3(ConstByteSpan(), out);
    if (!m3.ok() || !ws_send_binary(c->tls, c->ws, m3.size())) {
        ESP_LOGE(TAG, "handshake msg3 failed");
        return false;
    }
    return c->session->isEstablished();
}

static bool flush_outbound(conn_t *c)
{
    while (c->session->HasOutboundWebSocketPayload()) {
        auto r = c->session->WriteNextOutboundWebSocketPayload(
            ByteSpan(c->ws, ClientSession::kMaxOutboundWebSocketPayloadSize));
        if (!r.ok() || !ws_send_binary(c->tls, c->ws, r.size())) {
            ESP_LOGE(TAG, "send failed");
            return false;
        }
    }
    c->last_use_us = now_us();
    return true;
}

/* ---- Streams ---- */

static stream_t *find_stream(int64_t id)
{
    for (auto &s : s_streams) {
        if (s.kind != K_NONE && s.id == id) {
            return &s;
        }
    }
    return nullptr;
}

/* A handler may end a stream and a new one may take its slot. */
static bool alive(const stream_t *s, int64_t id)
{
    return s->kind != K_NONE && s->id == id;
}

static void close_stream(stream_t *s)
{
    if (s) {
        s->kind = K_NONE;
    }
}

static bool send_reset(int64_t id)
{
    if (!s_connected || id <= 0) {
        return true;
    }
    close_stream(find_stream(id));
    ResetView rv{ ResetCode::Cancelled, StringView("cancelled") };
    auto r = s_conn.session->StartOutboundReset(ServiceType::Daemon, id, rv, ByteSpan(s_conn.svc, SCRATCH),
                                                ByteSpan(s_conn.env, SCRATCH));
    return r.ok() && flush_outbound(&s_conn);
}

/* Opens a request stream. Returns its id, or 0 if the connection failed. */
static int64_t open_stream(kind_t kind, const char *verb, const char *path, const char *content_type,
                           const char *accept, const char *body, bool end_body)
{
    stream_t *slot = nullptr;
    for (auto &s : s_streams) {
        if (s.kind == K_NONE) {
            slot = &s;
            break;
        }
    }
    if (!slot) {
        ESP_LOGE(TAG, "no free stream slot");
        return 0;
    }
    char req_id[40];
    snprintf(req_id, sizeof(req_id), "muse-%08lx-%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
    HeaderView hdrs[4];
    size_t nh = 0;
    hdrs[nh++] = { StringView("x-request-id"), StringView(req_id) };
    hdrs[nh++] = { StringView("x-app-id"), StringView("hatch-web") };
    if (content_type) {
        hdrs[nh++] = { StringView("Content-Type"), StringView(content_type) };
    }
    if (accept) {
        hdrs[nh++] = { StringView("accept"), StringView(accept) };
    }
    int64_t id = s_conn.next_id++;
    ApplicationRequestView req;
    req.verb = StringView(verb);
    req.path = StringView(path);
    req.headers = Span<const HeaderView>(hdrs, nh);
    req.body = body ? ConstByteSpan(reinterpret_cast<const uint8_t *>(body), strlen(body)) : ConstByteSpan();
    req.end_body = end_body;
    auto r = s_conn.session->StartOutboundApplicationRequest(ServiceType::Daemon, id, req,
                                                             ByteSpan(s_conn.svc, SCRATCH),
                                                             ByteSpan(s_conn.env, SCRATCH));
    if (!r.ok()) {
        ESP_LOGE(TAG, "%s %s: %s", verb, path, r.status().str());
        return 0;
    }
    if (!flush_outbound(&s_conn)) {
        return 0;
    }
    slot->id = id;
    slot->kind = kind;
    slot->status = 0;
    slot->msg = -1;
    slot->len = 0;
    slot->overflow = false;
    ESP_LOGI(TAG, "stream %lld: %s %s", (long long)id, verb, path);
    return id;
}

static bool send_body(int64_t id, const uint8_t *data, size_t len, bool end_body)
{
    BodyChunkView chunk{ ConstByteSpan(data, len), end_body };
    auto r = s_conn.session->StartOutboundBodyChunk(ServiceType::Daemon, id, chunk, ByteSpan(s_conn.svc, SCRATCH),
                                                    ByteSpan(s_conn.env, SCRATCH));
    if (!r.ok()) {
        ESP_LOGE(TAG, "body chunk: %s", r.status().str());
        return false;
    }
    return flush_outbound(&s_conn);
}

/* ---- Connect / disconnect ---- */

static void disconnect(const char *why)
{
    if (s_conn.tls) {
        ESP_LOGI(TAG, "disconnect: %s", why);
        esp_tls_conn_destroy(s_conn.tls);
    }
    if (s_conn.session) {
        s_conn.session->~ClientSession();
        heap_caps_free(s_conn.session);
    }
    if (s_conn.crypto) {
        s_conn.crypto->~PsaCryptoBackend();
        heap_caps_free(s_conn.crypto);
    }
    uint8_t *bufs[] = { s_conn.ws, s_conn.rx, s_conn.tf, s_conn.sr, s_conn.svc, s_conn.env };
    for (uint8_t *b : bufs) {
        heap_caps_free(b);
    }
    s_conn = conn_t{};
    for (auto &s : s_streams) {
        s.kind = K_NONE;
    }
    s_connected = false;
}

static void forget_vm(void)
{
    free(s_vm.vm_token);
    s_vm = muse_hatch_vm_t{};
    s_vm_direct = false;
}

/* Fills s_vm from the account API (or the token itself). */
static bool resolve_vm(char *err, size_t err_cap)
{
    if (s_vm.vm_token) {
        return true;
    }
    char want[MUSE_VM_MAX + 1];
    muse_settings_hatch_vm(want);
    if (!muse_settings_hatch_token_len()) {
        /* No token of our own: use Link's Hatch account. */
        if (muse_link_hatch_vm(want, s_vm.vm_id, sizeof(s_vm.vm_id), s_vm.vm_name, sizeof(s_vm.vm_name),
                               &s_vm.vm_token)) {
            ESP_LOGI(TAG, "VM %s (%s) via Link", s_vm.vm_id, s_vm.vm_name);
            return true;
        }
        strlcpy(err, muse_link_hatch_linked() ? "Can't reach Muse's server" : "Not paired", err_cap);
        return false;
    }
    char *token = static_cast<char *>(malloc(MUSE_TOKEN_MAX + 1));
    if (!token) {
        strlcpy(err, "Out of memory", err_cap);
        return false;
    }
    muse_settings_hatch_token(token);
    int rc = muse_hatch_api_find_vm(token, want, &s_vm);
    if (rc == 0) {
        ESP_LOGI(TAG, "VM %s (%s)", s_vm.vm_id, s_vm.vm_name);
        free(token);
        return true;
    }
    if (want[0]) {
        /* Not a device token (or the API is down): try it as the VM's own token. */
        ESP_LOGW(TAG, "account API %s; using the token for VM %s directly",
                 rc == MUSE_HATCH_API_AUTH ? "rejected the token" : "failed", want);
        strlcpy(s_vm.vm_id, want, sizeof(s_vm.vm_id));
        s_vm.vm_token = token;
        s_vm_direct = true;
        return true;
    }
    free(token);
    strlcpy(err, rc == MUSE_HATCH_API_AUTH ? "Token rejected" : "Can't reach Muse's server", err_cap);
    return false;
}

static bool open_subscription(void)
{
    s_last_seq = 0;
#if CONFIG_MUSE_TTS
    muse_ro_subscribed(&s_ro, now_us());
    s_sub_first = s_sub_other = false;
#endif
    s_conn.sub_id = open_stream(K_SUB, "POST", "/chat/subscribe", "application/json", "application/x-ndjson", "{}",
                                true);
    return s_conn.sub_id != 0;
}

static bool connect_once(char *err, size_t err_cap, int *http_status)
{
    *http_status = 0;
    conn_t &c = s_conn;
    c.tls = esp_tls_init();
    if (!c.tls) {
        strlcpy(err, "Out of memory", err_cap);
        return false;
    }
    esp_tls_cfg_t cfg = {};
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.timeout_ms = 15000;
    int64_t t0 = now_us();
    if (esp_tls_conn_new_sync(s_host, strlen(s_host), NOISE_PORT, &cfg, c.tls) != 1) {
        snprintf(err, err_cap, "Can't reach %s", s_host);
        return false;
    }
    int status = ws_upgrade(c.tls, s_vm.vm_id, s_vm.vm_token);
    *http_status = status;
    if (status != 101) {
        ESP_LOGW(TAG, "upgrade rejected: HTTP %d", status);
        if (status == 401 || status == 403) {
            strlcpy(err, "VM refused the token", err_cap);
        } else {
            snprintf(err, err_cap, "VM connect failed (HTTP %d)", status);
        }
        return false;
    }
    void *mem = psram_alloc(sizeof(PsaCryptoBackend));
    c.crypto = mem ? new (mem) PsaCryptoBackend() : nullptr;
    mem = c.crypto ? psram_alloc(sizeof(ClientSession)) : nullptr;
    c.session = mem ? new (mem) ClientSession(*c.crypto) : nullptr;
    c.ws = static_cast<uint8_t *>(psram_alloc(ClientSession::kMaxOutboundWebSocketPayloadSize));
    c.rx = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.tf = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.sr = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.svc = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.env = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    if (!c.session || !c.ws || !c.rx || !c.tf || !c.sr || !c.svc || !c.env) {
        strlcpy(err, "Out of memory", err_cap);
        return false;
    }
    if (!noise_handshake(&c)) {
        strlcpy(err, "Noise handshake failed", err_cap);
        return false;
    }
    int fd = -1;
    if (esp_tls_get_conn_sockfd(c.tls, &fd) != ESP_OK || fd < 0) {
        strlcpy(err, "Socket error", err_cap);
        return false;
    }
    lwip_fcntl(fd, F_SETFL, lwip_fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    c.next_id = 1;
    c.since_us = c.last_rx_us = c.last_ping_us = c.last_use_us = now_us();
    s_connected = true;
    if (!open_subscription()) {
        strlcpy(err, "Subscribe failed", err_cap);
        return false;
    }
    ESP_LOGI(TAG, "connected to VM %s in %d ms", s_vm.vm_id, (int)((now_us() - t0) / 1000));
    return true;
}

static bool ensure_connected(void)
{
    if (s_connected) {
        return true;
    }
    if (!muse_hatch_configured() || !muse_wifi_connected()) {
        return false;
    }
    muse_hatch_report(MUSE_HATCH_TESTING, "Connecting...");
    muse_settings_hatch_host(s_host);
    if (!s_host[0]) {
        strlcpy(s_host, "hatch.metaaivm.com", sizeof(s_host));
    }
    char err[48] = "";
    bool refreshed = false;
    int edge_retries = 0;
    for (int attempt = 0; attempt < 5; attempt++) {
        if (!resolve_vm(err, sizeof(err))) {
            break;
        }
        int status;
        if (connect_once(err, sizeof(err), &status)) {
            /* The settings page shows the VM in its VM ID row. */
            muse_hatch_report_vm(s_vm.vm_id);
            muse_hatch_report(MUSE_HATCH_REACHABLE, "");
            return true;
        }
        disconnect(err);
        /* A refused VM token may just be stale: fetch a fresh one once. */
        if ((status == 401 || status == 403) && !s_vm_direct && !refreshed) {
            refreshed = true;
            forget_vm();
            continue;
        }
        /* The edge answers 502-504 while the VM restarts, for about 15 s: again after 1, 2 and 4 s. */
        if ((status == 502 || status == 503 || status == 504) && edge_retries < 3) {
            int wait_s = 1 << edge_retries++;
            ESP_LOGW(TAG, "trying again in %d s", wait_s);
            vTaskDelay(pdMS_TO_TICKS(wait_s * 1000));
            continue;
        }
        break;
    }
    ESP_LOGW(TAG, "connect failed: %s", err);
    muse_hatch_report(MUSE_HATCH_UNREACHABLE, err);
    return false;
}

/* ---- Resampling ---- */

static void resampler_init(resampler_t *r, int in_rate, int out_rate)
{
    r->step = (uint32_t)(((uint64_t)in_rate << 16) / out_rate);
    r->pos = 0;
    r->prev = 0;
}

/* Linear interpolation; state carries across calls. out must hold n*out/in + 2. */
static size_t resample(resampler_t *r, const int16_t *in, size_t n, int16_t *out)
{
    size_t o = 0;
    if (!n) {
        return 0;
    }
    /* Position 0 is the previous call's last sample, k is in[k-1]. */
    while ((r->pos >> 16) < n) {
        size_t i = r->pos >> 16;
        int32_t a = i ? in[i - 1] : r->prev;
        int32_t b = in[i];
        /* (b - a) spans 17 bits and the fraction 16, so the product needs 64. */
        out[o++] = (int16_t)(a + (int32_t)(((int64_t)(b - a) * (int64_t)(r->pos & 0xffff)) >> 16));
        r->pos += r->step;
    }
    r->pos -= n << 16;
    r->prev = in[n - 1];
    return o;
}

/* ---- Turn: dictation ---- */

static void turn_reset_streams(void)
{
    send_reset(s_turn.dict_id);
    send_reset(s_turn.chat_id);
    for (auto &s : s_streams) {
        if (s.kind == K_TTS) {
            send_reset(s.id);
        }
    }
}

static void turn_finish(void)
{
    turn_reset_streams();
#if CONFIG_MUSE_TTS
    if (s_turn.tts_job) {
        muse_tts_cancel(s_turn.tts_job);
    }
    if (s_turn.phase != P_SPEAK) {
        /* A later reply to this turn is read out as a late one, unless the turn was stopped or quiet. */
        void (*keep)(muse_ro_t *, const char *) = s_turn.stopped || s_turn.quiet ? muse_ro_mute : muse_ro_own;
        keep(&s_ro, s_turn.user_ids[0]);
        keep(&s_ro, s_turn.user_ids[1]);
        for (int i = 0; i < s_turn.nmsgs; i++) {
            muse_ro_handled(&s_ro, s_turn.msgs[i].id);   /* a late copy of one isn't an answer to read out */
            keep(&s_ro, s_turn.msgs[i].id);
        }
    }
#endif
    s_turn.phase = P_IDLE;
    s_turn.dict_id = s_turn.chat_id = 0;
    s_turn.tts_msg = -1;
    s_turn.silent = false;
    s_turn.tts_job = 0;
    s_turn.tts_wait_us = 0;
    s_turn.mp3_len = 0;
}

static void turn_fail(const char *why)
{
    ESP_LOGW(TAG, "turn failed: %s", why);
    if (s_turn.text) {
        muse_hatch_console("error", why, nullptr);
    }
    emit(MUSE_HATCH_EV_ERROR, why);
    turn_finish();
}

/* Ends the turn once its reply is in; `complete` is false when it was cut off. */
static void turn_done(bool complete)
{
    if (s_turn.text) {
        muse_hatch_console("done", nullptr, "\"messages\":%d,\"complete\":%s", s_turn.nmsgs,
                           complete ? "true" : "false");
    }
    emit(MUSE_HATCH_EV_DONE, nullptr);
    turn_finish();
}

/* Ends any turn in progress and clears the turn for a fresh one, keeping its buffers. */
static void turn_reset(uint32_t gen, bool text)
{
    if (s_turn.phase != P_IDLE) {
        s_turn.stopped = true;   /* a new turn took its place */
        if (s_turn.text) {
            turn_fail("INTERRUPTED");
        } else {
            turn_finish();
        }
    }
    uint8_t *chunk = s_turn.chunk, *mp3 = s_turn.mp3, *note = s_turn.note;
    char *texts = s_turn.texts;
    s_turn = turn_t{};
    s_turn.chunk = chunk;
    s_turn.mp3 = mp3;
    s_turn.note = note;
    s_turn.texts = texts;
    s_turn.gen = gen;
    s_turn.text = text;
    s_turn.tts_msg = -1;
    memset(s_marks, 0, sizeof(s_marks));
    s_reply_shown[0] = '\0';
    s_turn.start_us = now_us();
}

/*
 * Long up, a connection may have gone half-open (an AP restart, a roam), and
 * a note sent on it would sit in its send buffer until DEAD_US. One that has
 * heard nothing since a ping was due is pinged; with no answer within
 * PROBE_US, the turn connects afresh.
 */
static void check_silent(void)
{
    if (!s_connected || now_us() - s_conn.last_rx_us <= SILENT_US) {
        return;
    }
    int64_t asked = now_us();
    bool ok = ws_send_ping(s_conn.tls);
    while (ok && s_connected && s_conn.last_rx_us < asked && now_us() - asked < PROBE_US) {
        ok = poll_socket();
        if (ok) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    if (s_connected && (!ok || s_conn.last_rx_us < asked)) {
        disconnect("silent, reconnecting for the turn");
    }
}

/* Ends any turn in progress and starts a fresh one. False if Hatch can't be reached. */
static bool turn_start(uint32_t gen, bool text)
{
    turn_reset(gen, text);
    resampler_init(&s_turn.up, MIC_RATE, DICT_RATE);
    check_silent();
    if (!ensure_connected()) {
        turn_fail(muse_hatch_configured() ? "CAN'T REACH MUSE" : "MUSE NOT SET UP");
        return false;
    }
    return true;
}

static void turn_begin(uint32_t gen)
{
    if (!turn_start(gen, false)) {
        return;
    }
    if (VOICE_NOTE) {
        if (!open_note()) {
            disconnect("chat open failed");
            turn_fail("CAN'T REACH MUSE");
            return;
        }
        s_turn.phase = P_LISTEN;
        return;
    }
    char path[64];
    snprintf(path, sizeof(path), "/api/voice/dictation?sample_rate_hz=%d", DICT_RATE);
    s_turn.dict_id = open_stream(K_DICT, "POST", path, nullptr, "application/x-ndjson", nullptr, false);
    if (!s_turn.dict_id) {
        disconnect("dictation open failed");
        turn_fail("CAN'T REACH MUSE");
        return;
    }
    s_turn.phase = P_LISTEN;
}

/* Moves mic audio to the dictation stream, paced like a live mic. */
static bool pump_mic(void)
{
    static int16_t in[MIC_RATE / 50];
    static int16_t up[MIC_RATE / 50 * DICT_RATE / MIC_RATE + 4];
    bool did = false;
    for (;;) {
        /* Never run more than a second ahead of real time: the ASR upstream drops floods. */
        double elapsed = (now_us() - s_turn.start_us) / 1e6;
        if ((s_turn.sent24 + DICT_CHUNK_BYTES / 2) / (double)DICT_RATE > 1.0 + 1.5 * elapsed) {
            return did;
        }
        size_t got = xStreamBufferReceive(s_in, in, sizeof(in), 0) / sizeof(int16_t);
        if (!got) {
            break;
        }
        did = true;
        size_t n = resample(&s_turn.up, in, got, up);
        const uint8_t *p = reinterpret_cast<const uint8_t *>(up);
        size_t bytes = n * sizeof(int16_t);
        while (bytes) {
            size_t take = DICT_CHUNK_BYTES - s_turn.chunk_len < bytes ? DICT_CHUNK_BYTES - s_turn.chunk_len : bytes;
            memcpy(s_turn.chunk + s_turn.chunk_len, p, take);
            s_turn.chunk_len += take;
            p += take;
            bytes -= take;
            if (s_turn.chunk_len == DICT_CHUNK_BYTES) {
                if (!send_body(s_turn.dict_id, s_turn.chunk, DICT_CHUNK_BYTES, false)) {
                    return false;
                }
                s_turn.sent24 += DICT_CHUNK_BYTES / 2;
                s_turn.chunk_len = 0;
            }
        }
    }
    if (s_turn.end_requested && !s_turn.end_sent) {
        if (s_turn.chunk_len && !send_body(s_turn.dict_id, s_turn.chunk, s_turn.chunk_len, false)) {
            return false;
        }
        s_turn.sent24 += s_turn.chunk_len / 2;
        s_turn.chunk_len = 0;
        if (!send_body(s_turn.dict_id, nullptr, 0, true)) {
            return false;
        }
        s_turn.end_sent = true;
        s_turn.end_sent_us = now_us();
        s_turn.phase = P_WAIT_FINAL;
        ESP_LOGI(TAG, "sent %.2fs of speech", (double)s_turn.sent24 / DICT_RATE);
    }
    return true;
}

/* ---- Turn: voice note ---- */

/* Base64-encodes the staged PCM into one body chunk; `last` pads and closes the request. */
static bool send_note_part(bool last)
{
    char *o = reinterpret_cast<char *>(s_turn.chunk);
    o += muse_hatch_base64(s_turn.note, s_turn.note_len, o);
    if (last) {
        memcpy(o, MUSE_HATCH_NOTE_TAIL, sizeof(MUSE_HATCH_NOTE_TAIL) - 1);
        o += sizeof(MUSE_HATCH_NOTE_TAIL) - 1;
    }
    size_t n = o - reinterpret_cast<char *>(s_turn.chunk);
    s_turn.body_sent += n;
    s_turn.note_len = 0;
    return send_body(s_turn.chat_id, s_turn.chunk, n, last);
}

/*
 * Opens the chat request at the press and streams the note while it's
 * recorded, so only the last chunk goes out after the release. The length
 * isn't known until the end, so the WAV header gives the streaming "unknown"
 * size and the server reads to the end of the data.
 */
static bool open_note(void)
{
    s_turn.chat_id = open_stream(K_CHAT, "POST", "/chat/stream", "application/json", nullptr, nullptr, false);
    if (!s_turn.chat_id) {
        return false;
    }
    s_turn.body_sent = sizeof(MUSE_HATCH_NOTE_HEAD) - 1;
    if (!send_body(s_turn.chat_id, reinterpret_cast<const uint8_t *>(MUSE_HATCH_NOTE_HEAD), sizeof(MUSE_HATCH_NOTE_HEAD) - 1, false)) {
        return false;
    }
    muse_hatch_wav_header(s_turn.note, MIC_RATE);
    s_turn.note_len = MUSE_HATCH_WAV_HEADER;
    return true;
}

/* Moves the mic into the note request; on release, sends the rest and waits for the reply. */
static bool record_note(void)
{
    for (;;) {
        size_t room = NOTE_PART_BYTES - s_turn.note_len;
        size_t left = NOTE_MAX_BYTES - s_turn.pcm_bytes;
        room = (room < left ? room : left) & ~(size_t)1;
        size_t got = room ? xStreamBufferReceive(s_in, s_turn.note + s_turn.note_len, room, 0) : 0;
        if (!got) {
            break;
        }
        s_turn.note_len += got;
        s_turn.pcm_bytes += got;
        if (s_turn.note_len == NOTE_PART_BYTES && !send_note_part(false)) {
            return false;
        }
    }
    if (!s_turn.end_requested && s_turn.pcm_bytes < NOTE_MAX_BYTES) {
        return true;
    }
    mark(M_RELEASE);
    double secs = (double)s_turn.pcm_bytes / (MIC_RATE * 2);
    if (secs < 0.3) {
        turn_fail("DIDN'T CATCH THAT");   /* resets the half-sent request */
        return true;
    }
    if (!send_note_part(true)) {
        return false;
    }
    ESP_LOGI(TAG, "voice note: %.2fs, %u byte request", secs, (unsigned)s_turn.body_sent);
    mark(M_SENT);
#if CONFIG_MUSE_TTS
    if (muse_settings_tts_on() && muse_settings_speaker_on() && muse_settings_volume()) {
        muse_tts_warm();   /* the TLS handshake while Muse thinks */
    }
#endif
    s_turn.chat_posted = true;
    s_turn.chat_us = s_turn.last_event_us = now_us();
    s_turn.phase = P_WAIT_REPLY;
    return true;
}

/*
 * Posts `text` to the chat and waits for the reply. A long message goes up in
 * parts, since each frame has to fit SCRATCH.
 */
static void send_chat(const char *text, const char *modality)
{
    s_turn.chat_posted = true;
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "message", text);
    cJSON_AddStringToObject(body, "output_modality", modality);
    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    size_t len = json ? strlen(json) : 0;
    bool whole = len <= CHAT_PART;
    s_turn.chat_id = json ? open_stream(K_CHAT, "POST", "/chat/stream", "application/json", nullptr,
                                        whole ? json : nullptr, whole) : 0;
    bool ok = s_turn.chat_id != 0;
    for (size_t off = 0; ok && !whole && off < len; off += CHAT_PART) {
        size_t n = len - off < CHAT_PART ? len - off : CHAT_PART;
        ok = send_body(s_turn.chat_id, reinterpret_cast<const uint8_t *>(json) + off, n, off + n == len);
    }
    cJSON_free(json);
    if (!ok) {
        disconnect("chat/stream failed");
        turn_fail("CAN'T REACH MUSE");
        return;
    }
    s_turn.body_sent = len;
    s_turn.chat_us = s_turn.last_event_us = now_us();
    s_turn.phase = P_WAIT_REPLY;
}

static void post_chat(const char *text)
{
    if (s_turn.chat_posted) {
        return;
    }
    s_turn.chat_posted = true;
    send_reset(s_turn.dict_id);
    s_turn.dict_id = 0;
    while (*text == ' ') {
        text++;
    }
    if (!*text) {
        turn_fail("DIDN'T CATCH THAT");
        return;
    }
    ESP_LOGI(TAG, "heard: \"%s\"", text);
    emit(MUSE_HATCH_EV_HEARD, text);
    send_chat(text, "text");
}

/* A typed turn: the text goes straight to the chat. */
static void text_begin(const char *text, bool quiet)
{
    if (!turn_start(0, true)) {
        return;
    }
    s_turn.quiet = quiet;
    ESP_LOGI(TAG, "typed turn: %u bytes%s", (unsigned)strlen(text), quiet ? ", its reply not to be spoken" : "");
    send_chat(text, "text");
    if (s_turn.phase == P_WAIT_REPLY) {
        mark(M_SENT);
        muse_hatch_console("sent", nullptr, "\"bytes\":%u", (unsigned)strlen(text));
    }
}

static void on_dictation_line(cJSON *line)
{
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(line, "type"));
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(line, "text"));
    if (!type) {
        return;
    }
    char heard[1024];
    if (!strcmp(type, "partial") && text) {
        strlcpy(s_turn.partial, text, sizeof(s_turn.partial));
        snprintf(heard, sizeof(heard), "%s%s%s", s_turn.committed, s_turn.committed[0] ? " " : "", text);
        emit(MUSE_HATCH_EV_HEARD, heard);
    } else if (!strcmp(type, "final")) {
        snprintf(heard, sizeof(heard), "%s%s%s", s_turn.committed, s_turn.committed[0] && text ? " " : "",
                 text ? text : "");
        s_turn.partial[0] = '\0';
        if (s_turn.end_sent) {
            post_chat(heard);
        } else {
            /* A mid-utterance segment; the rest follows. */
            strlcpy(s_turn.committed, heard, sizeof(s_turn.committed));
            emit(MUSE_HATCH_EV_HEARD, heard);
        }
    } else if (!strcmp(type, "error")) {
        char *s = cJSON_PrintUnformatted(line);
        ESP_LOGW(TAG, "dictation: %s", s ? s : "error");
        cJSON_free(s);
    }
}

static void on_dictation_end(bool ok)
{
    s_turn.dict_id = 0;
    if (s_turn.chat_posted || s_turn.phase == P_IDLE) {
        return;
    }
    if (!s_turn.end_sent) {
        turn_fail(ok ? "MUSE STOPPED LISTENING" : "MUSE COULDN'T LISTEN");
        return;
    }
    char heard[1024];
    snprintf(heard, sizeof(heard), "%s%s%s", s_turn.committed, s_turn.committed[0] ? " " : "", s_turn.partial);
    post_chat(heard);
}

/* ---- Turn: reply ---- */

static int find_msg(const char *id)
{
    for (int i = 0; i < s_turn.nmsgs; i++) {
        if (!strcmp(s_turn.msgs[i].id, id)) {
            return i;
        }
    }
    return -1;
}

static bool is_user_id(const char *id)
{
    return id && id[0] && (!strcmp(id, s_turn.user_ids[0]) || !strcmp(id, s_turn.user_ids[1]));
}

/* The message `id` if it belongs to this turn, binding it on first sight; else -1. */
static int bind_msg(const char *id, cJSON *payload)
{
    if (muse_chat_is_rejected(&s_turn.rejected, id)) {
        return -1;
    }
    int i = find_msg(id);
    if (i >= 0 || s_turn.phase != P_WAIT_REPLY) {
        return i;
    }
    const char *parent = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "reply_to_message_id"));
    if (!parent) {
        parent = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "parent_message_id"));
    }
    /* Once the ack names our message, replies to anything else are someone else's. */
    if (parent && parent[0] && s_turn.acked && !is_user_id(parent) && find_msg(parent) < 0) {
        muse_chat_reject(&s_turn.rejected, id);
        return -1;
    }
    if ((!parent || !parent[0]) && s_turn.rejected.overflow) {
        return -1;
    }
    if (s_turn.nmsgs == MAX_MSGS) {
        return -1;
    }
    msg_t &m = s_turn.msgs[s_turn.nmsgs];
    m = msg_t{};
    strlcpy(m.id, id, sizeof(m.id));
    return s_turn.nmsgs++;
}

static void append_text(msg_t &m, const char *text)
{
    size_t add = strlen(text);
    if (s_turn.texts) {
        char *full = s_turn.texts + (&m - s_turn.msgs) * TEXT_MAX;
        if (!m.len) {
            full[0] = '\0';
        }
        strlcat(full, text, TEXT_MAX);
    }
    m.len += add;
    size_t have = strlen(m.tail);
    if (add >= sizeof(m.tail) - 1) {
        strlcpy(m.tail, text + add - (sizeof(m.tail) - 1), sizeof(m.tail));
        return;
    }
    if (have + add >= sizeof(m.tail)) {
        size_t drop = have + add - (sizeof(m.tail) - 1);
        memmove(m.tail, m.tail + drop, have - drop + 1);
    }
    strlcat(m.tail, text, sizeof(m.tail));
}

/*
 * Shows a reply that hasn't started speaking: its opening lines, which the
 * speech starts with, so they can be read while the audio is on its way.
 * The spoken captions carry on from there.
 */
static void show_reply_start(const msg_t &m)
{
    char line[EV_TEXT];
    if (s_turn.texts) {
        if (!muse_hatch_caption_at(s_turn.texts + (&m - s_turn.msgs) * TEXT_MAX, 0, line, sizeof(line))) {
            return;
        }
    } else {
        muse_hatch_tail_words(m.tail, line, sizeof(line));
    }
    if (strcmp(line, s_reply_shown) != 0) {
        strlcpy(s_reply_shown, line, sizeof(s_reply_shown));
        emit(MUSE_HATCH_EV_REPLY, line);
    }
}

#if CONFIG_MUSE_TTS
/* An ID's last characters, for the log. */
static const char *short_id(const char *id, char out[12])
{
    if (!id || !id[0]) {
        return "-";
    }
    size_t n = strlen(id);
    snprintf(out, 12, "%s%s", n > 8 ? "~" : "", id + (n > 8 ? n - 8 : 0));
    return out;
}
#endif

static void message_done(int i, const char *final_text)
{
    msg_t &m = s_turn.msgs[i];
    if (m.done) {
        return;
    }
    m.done = true;
    mark(M_DONE);
    if (s_turn.text) {
        /* The whole text if the pieces didn't add up to it (a line skipped, say): the reader uses it instead. */
        size_t n = m.len;
        if (final_text && final_text[0] && strlen(final_text) != m.len) {
            n = strlen(final_text);
            muse_hatch_console("final", final_text, "\"msg\":%d", i);
        }
        muse_hatch_console("message_done", nullptr, "\"msg\":%d,\"bytes\":%u", i, (unsigned)n);
        ESP_LOGI(TAG, "message %s done (%u chars)", m.id, (unsigned)n);
#if CONFIG_MUSE_TTS
        /* Spoken once the typed turn is over, unless it was sent quietly or wouldn't be
         * heard: it's on the console either way, so it's never only captioned. */
        if (s_turn.texts && !s_turn.quiet && muse_settings_tts_on() && speech_audible() && muse_tts_ready()) {
            const char *said = final_text && final_text[0] ? final_text : s_turn.texts + i * TEXT_MAX;
            char src[12];
            speech_push("typed", short_id(m.id, src), said, final_text && final_text[0] ? strlen(final_text) : m.len);
        }
#endif
        return;
    }
    if (!m.len && final_text && final_text[0]) {
        append_text(m, final_text);
    }
    if (m.len && m.tts == TTS_NONE) {
        m.tts = TTS_QUEUED;
    }
    ESP_LOGI(TAG, "message %s done (%u chars)", m.id, (unsigned)m.len);
}

static const char *msg_id(cJSON *payload, cJSON *event)
{
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "message_id"));
    if (!id || !id[0]) {
        id = cJSON_GetStringValue(cJSON_GetObjectItem(event, "message_id"));
    }
    if (!id || !id[0]) {
        id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "id"));
    }
    return id && id[0] ? id : nullptr;
}

#if CONFIG_MUSE_TTS
static const char *json_str(cJSON *obj, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItem(obj, key));
}

/* An object's key names, for the log: what the server sends, never the values. */
static const char *key_names(cJSON *obj, char *out, size_t cap)
{
    size_t n = 0;
    out[0] = '\0';
    for (cJSON *k = obj ? obj->child : nullptr; k && n < cap - 1; k = k->next) {
        n += snprintf(out + n, cap - n, "%s%s", n ? "," : "", k->string ? k->string : "?");
    }
    return out;
}

/* Saves the IDs of the last answers read out, so a restart doesn't read one
 * again. On the esp_timer task: its stack is in internal RAM, which flash
 * writes need, and the session task's isn't. */
static void save_spoken(void *arg)
{
    (void)arg;
    uint64_t ids[MUSE_RO_SPOKEN];
    portENTER_CRITICAL(&s_spoken_lock);
    memcpy(ids, s_spoken_ids, sizeof(ids));
    portEXIT_CRITICAL(&s_spoken_lock);
    muse_settings_set_tts_spoken(ids, MUSE_RO_SPOKEN);
}

static void spoken_changed(void)
{
    if (!s_ro.spoken_changed) {
        return;
    }
    s_ro.spoken_changed = false;
    portENTER_CRITICAL(&s_spoken_lock);
    memcpy(s_spoken_ids, s_ro.spoken, sizeof(s_spoken_ids));
    portEXIT_CRITICAL(&s_spoken_lock);
    if (s_spoken_timer && !esp_timer_is_active(s_spoken_timer)) {
        esp_timer_start_once(s_spoken_timer, SPOKEN_SAVE_US);
    }
}

/*
 * A chat event that isn't the turn's: an answer to something typed in the
 * Muse app, perhaps. Every message event is logged, with its key names and
 * no text but its length; status and tool events only at debug level.
 */
static void app_event(cJSON *line)
{
    cJSON *payload = cJSON_GetObjectItem(line, "payload");
    muse_ro_event_t ev = {};
    ev.event = json_str(line, "event") ?: "";
    ev.id = msg_id(payload, line);
    ev.role = json_str(payload, "role");
    ev.session = json_str(payload, "session_id") ?: json_str(line, "session_id");
    ev.parent = json_str(payload, "reply_to_message_id") ?: json_str(payload, "parent_message_id");
    ev.device = json_str(payload, "device_id") ?: json_str(payload, "source_device_id");
    bool append = !strcmp(ev.event, "delta.text_append");
    ev.text = append ? json_str(payload, "text")
                     : json_str(payload, "display_text") ?: json_str(payload, "content") ?: json_str(payload, "transcript");
    ev.ready = !cJSON_IsFalse(cJSON_GetObjectItem(payload, "display_text_ready"));
    ev.thread = cJSON_IsTrue(cJSON_GetObjectItem(payload, "is_thread"));
    muse_ro_result_t r;
    muse_ro_feed(&s_ro, &ev, now_us(), &r);
    if (r.verdict == MUSE_RO_NONE) {
        return;
    }
    bool speak = r.verdict == MUSE_RO_SPEAK || r.verdict == MUSE_RO_SPEAK_LATE;
    bool read = readout_on() && speech_audible();
    const char *what = !speak ? r.why : !readout_on() ? "not read (read app answers aloud is off)"
                                      : !read ? "not read (no key, voice or speaker)"
                                      : r.verdict == MUSE_RO_SPEAK_LATE ? "speaking (a late reply to this gadget)"
                                                                        : "speaking";
    char a[12], b[12], c[12], keys[128];
    if (r.verdict == MUSE_RO_SKIP && !strcmp(r.why, "not a message")) {
        ESP_LOGD(TAG, "app chat: %.24s: skipped, not a message", ev.event);
        return;
    }
    ESP_LOGI(TAG, "app chat: %.24s id=%s role=%.12s sess=%s parent=%s dev=%s len=%u pieces=%u keys=%s: %s%s",
             ev.event, short_id(ev.id, a), ev.role ?: "-", short_id(ev.session, b), short_id(ev.parent, c),
             !ev.device ? "-" : muse_ro_gadget(ev.device) ? "gadget" : "other", (unsigned)r.len, r.pieces,
             key_names(payload, keys, sizeof(keys)), r.verdict == MUSE_RO_SKIP ? "skipped, " : "", what);
    if (speak && read) {
        if (speech_push(r.verdict == MUSE_RO_SPEAK_LATE ? "late" : "app", short_id(ev.id, a), r.text, r.len)) {
            muse_ro_spoke(&s_ro, ev.id);
            spoken_changed();
        }
    } else if (r.verdict == MUSE_RO_SEEN && r.likely && read) {
        muse_tts_warm();   /* an answer is on its way: the TLS handshake meanwhile */
    }
}

/*
 * For the log: a subscription's first line, whatever it is (one right after
 * connecting would be the history replayed), and the first that isn't an
 * event, by type, event and key names. Muse acknowledges a subscription with
 * its HTTP response alone ("subscribed:", on_frame), and only events have
 * been seen after it.
 */
static void sub_line(cJSON *line, const char *type, bool event)
{
    if (s_sub_first && (event || s_sub_other)) {
        return;
    }
    char keys[96];
    key_names(line, keys, sizeof(keys));
    if (!s_sub_first) {
        ESP_LOGI(TAG, "subscription: first line after %d ms: %.16s %.32s (keys %s)",
                 (int)((now_us() - s_conn.since_us) / 1000), type[0] ? type : "-",
                 event ? json_str(line, "event") ?: "-" : "", keys);
    } else {
        ESP_LOGI(TAG, "subscription: a line that isn't an event: %.16s (keys %s)", type[0] ? type : "-", keys);
    }
    s_sub_first = true;
    s_sub_other = s_sub_other || !event;
}
#endif

static void on_event(cJSON *line)
{
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(line, "type")) ?: "";
    bool is_event = !strcmp(type, "event");
#if CONFIG_MUSE_TTS
    muse_ro_line(&s_ro, now_us());
    sub_line(line, type, is_event);
#endif
    if (!is_event) {
        return;   /* none seen: Muse acknowledges the subscription with its HTTP response */
    }
    cJSON *seq = cJSON_GetObjectItem(line, "seq");
    if (cJSON_IsNumber(seq)) {
        int64_t v = (int64_t)seq->valuedouble;
        if (v > 0 && v <= s_last_seq) {
            return;
        }
        s_last_seq = v > s_last_seq ? v : s_last_seq;
    }
    if (s_turn.phase != P_WAIT_REPLY) {
#if CONFIG_MUSE_TTS
        app_event(line);
#endif
        return;
    }
    const char *event = cJSON_GetStringValue(cJSON_GetObjectItem(line, "event")) ?: "";
    cJSON *payload = cJSON_GetObjectItem(line, "payload");

    if (!strcmp(event, "agent.status") || !strcmp(event, "task.status")) {
        const char *code = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "activity_code"));
        const char *status = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "status"));
        bool was = s_turn.agent_busy;
        if (code) {
            s_turn.agent_busy = code[0] && strcmp(code, "online") && strcmp(code, "idle");
        } else if (status) {
            s_turn.agent_busy = status[0] && strcmp(status, "completed") && strcmp(status, "failed");
        }
        if (s_turn.text && s_turn.agent_busy != was) {
            muse_hatch_console("busy", nullptr, "\"on\":%s", s_turn.agent_busy ? "true" : "false");
        }
        s_turn.last_event_us = now_us();
        return;
    }
    bool start = !strcmp(event, "delta.message_start");
    bool append = !strcmp(event, "delta.text_append");
    bool done = !strcmp(event, "delta.message_done");
    bool full = !strcmp(event, "message.assistant");
    if (!start && !append && !done && !full) {
#if CONFIG_MUSE_TTS
        app_event(line);
#endif
        return;
    }
    const char *id = msg_id(payload, line);
    int i = id ? bind_msg(id, payload) : -1;
    if (i < 0) {
#if CONFIG_MUSE_TTS
        app_event(line);   /* someone else's: maybe an answer to the Muse app */
#endif
        return;
    }
    s_turn.last_event_us = s_turn.last_content_us = now_us();
    msg_t &m = s_turn.msgs[i];
    if (append) {
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "text"));
        if (text && text[0] && s_turn.text) {
            mark(M_TEXT);
            append_text(m, text);
            muse_hatch_console("text", text, "\"msg\":%d", i);
        } else if (text && text[0]) {
            mark(M_TEXT);
            append_text(m, text);
            show_reply_start(m);   /* ignored once the speech starts */
        }
    } else if (done || full) {
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "display_text"));
        if (!text) {
            text = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "content"));
        }
        cJSON *ready = cJSON_GetObjectItem(payload, "display_text_ready");
        if (done || !cJSON_IsFalse(ready)) {
            message_done(i, text);
        }
    }
}

static void on_chat_ack(stream_t *s)
{
    s->line[s->len] = '\0';
    cJSON *root = cJSON_Parse(s->line);
    cJSON *result = cJSON_GetObjectItem(root, "result");
    cJSON *obj = cJSON_IsObject(result) ? result : root;
    const char *keys[] = { "message_id", "reply_to_message_id" };
    for (int k = 0; k < 2; k++) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(obj, keys[k]));
        if (id) {
            strlcpy(s_turn.user_ids[k], id, sizeof(s_turn.user_ids[k]));
        }
    }
    s_turn.acked = true;
    mark(M_ACK);
    ESP_LOGI(TAG, "chat/stream ack: user message %s", s_turn.user_ids[0]);
#if CONFIG_MUSE_TTS
    /* Posted with no session_id, it went to the main chat: the ack names it. */
    const char *session = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "session_id"));
    if (session && !cJSON_IsTrue(cJSON_GetObjectItem(obj, "is_thread"))) {
        muse_ro_main_session(&s_ro, session);
    }
#endif
    cJSON_Delete(root);
    emit(MUSE_HATCH_EV_SENT, nullptr);
}

/* ---- Turn: speech ---- */

#if CONFIG_MUSE_TTS
/* Ends a message's captions after `used` bytes, saying the rest is in the Muse app. */
static void cut_captions(msg_t &m, size_t used)
{
    char *text = s_turn.texts + (&m - s_turn.msgs) * TEXT_MAX;
    while (used && text[used - 1] == ' ') {
        used--;
    }
    text[used] = '\0';
    strlcat(text, used ? " " MUSE_TTS_REST : MUSE_TTS_REST, TEXT_MAX);
    m.len = strlen(text);
}

/*
 * A message shown without speech: its captions stop where speech would
 * have (CONFIG_MUSE_TTS_MAX_CHARS, at a sentence), and it's paced by what's
 * shown, not by the whole reply, which used to take minutes for a long one.
 */
static void caption_only(msg_t &m)
{
    if (!s_turn.texts) {
        return;
    }
    char *text = s_turn.texts + (&m - s_turn.msgs) * TEXT_MAX;
    size_t used;
    bool cut = false;
    if (s_spoken &&
        muse_tts_speakable(text, m.len > strlen(text), CONFIG_MUSE_TTS_MAX_CHARS, s_spoken, SPOKEN_CAP, &used, &cut) &&
        cut) {
        cut_captions(m, used);
    }
    if (m.len > strlen(text)) {
        m.len = strlen(text);
    }
}

/*
 * Starts ElevenLabs speaking message i: the MP3 arrives in tts_pump(), and
 * decode() plays it at the speaker's volume, captions following. A message
 * longer than CONFIG_MUSE_TTS_MAX_CHARS is cut at a sentence, and so are its
 * captions. True once started, or while the last message's speech is still
 * stopping (briefly); false to show it at reading pace instead.
 */
static bool speak_msg(int i)
{
    msg_t &m = s_turn.msgs[i];
    if (!s_turn.texts || !s_spoken || !muse_settings_tts_on() || !muse_settings_speaker_on() ||
        !muse_settings_volume() || !muse_tts_ready()) {
        return false;
    }
    char *text = s_turn.texts + i * TEXT_MAX;
    size_t used;
    bool cut;
    if (!muse_tts_speakable(text, m.len > strlen(text), CONFIG_MUSE_TTS_MAX_CHARS, s_spoken, SPOKEN_CAP, &used, &cut)) {
        return false;
    }
    uint32_t job = ++s_tts_seq ? s_tts_seq : ++s_tts_seq;
    if (!muse_tts_begin(job, s_spoken)) {
        int64_t t = now_us();
        if (!s_turn.tts_wait_us) {
            s_turn.tts_wait_us = t;
        }
        if (t - s_turn.tts_wait_us < TTS_BUSY_US) {
            return true;
        }
        s_turn.tts_wait_us = 0;
        ESP_LOGW(TAG, "speech still stopping: showing message %s", m.id);
        return false;
    }
    s_turn.tts_wait_us = 0;
    if (cut) {
        cut_captions(m, used);
    }
    m.pcm_start = s_turn.pcm_out;
    m.pcm_frames = 0;
    m.tts = TTS_ACTIVE;
    s_turn.tts_msg = i;
    s_turn.silent = false;
    s_turn.tts_job = job;
    s_turn.tts_start_us = now_us();
    s_turn.tts_got = false;
    s_turn.mp3_len = 0;
    s_turn.mp3_ended = false;
    s_turn.kbps = 0;
    s_turn.down_rate = 0;
    mp3dec_init(&s_turn.dec);
    mark(M_TTS);
    ESP_LOGI(TAG, "speaking message %s (%u bytes%s)", m.id, (unsigned)strlen(s_spoken), cut ? ", cut short" : "");
    show_reply_start(m);
    return true;
}

/* The message's speech didn't come: shown at reading pace from here. */
static void speech_fallback(void)
{
    msg_t &m = s_turn.msgs[s_turn.tts_msg];
    s_turn.tts_job = 0;
    s_turn.silent = true;
    s_turn.mp3_len = 0;
    m.pcm_start = s_turn.pcm_out;
    m.pcm_frames = (uint32_t)(m.len * MIC_RATE / TEXT_CHARS_PER_S);
}
#endif

/* Moves the message's MP3 from ElevenLabs into the reply buffer, while it has room. */
static void tts_pump(void)
{
#if CONFIG_MUSE_TTS
    if (s_turn.tts_msg < 0 || s_turn.silent || !s_turn.tts_job || s_turn.mp3_ended) {
        return;
    }
    if (s_turn.mp3_len < MP3_BUF) {
        size_t n = muse_tts_read(s_turn.tts_job, s_turn.mp3 + s_turn.mp3_len, MP3_BUF - s_turn.mp3_len);
        if (n) {
            mark(M_MP3);
            s_turn.mp3_len += n;
            s_turn.tts_got = true;
        }
    }
    muse_tts_state_t st = muse_tts_poll(s_turn.tts_job);
    if (st == MUSE_TTS_RUNNING) {
        if (!s_turn.tts_got && now_us() - s_turn.tts_start_us > TTS_FIRST_US) {
            ESP_LOGW(TAG, "no speech after %d s: showing the text", (int)(TTS_FIRST_US / 1000000));
            muse_tts_cancel(s_turn.tts_job);
            speech_fallback();
        }
        return;
    }
    if (!s_turn.tts_got) {
        speech_fallback();   /* failed before any audio: the reason is in muse_tts's log */
        return;
    }
    s_turn.mp3_ended = true;   /* all of it, or what came before it failed */
#endif
}

static void start_tts(void)
{
    if (s_turn.tts_msg >= 0) {
        return;
    }
    for (int i = 0; i < s_turn.nmsgs; i++) {
        msg_t &m = s_turn.msgs[i];
        if (m.tts != TTS_QUEUED) {
            continue;
        }
#if CONFIG_MUSE_TTS
        if (speak_msg(i)) {
            return;
        }
        caption_only(m);
#endif
        /* Without speech, silence in place of it paces the captions and ends the turn. */
        m.pcm_start = s_turn.pcm_out;
        m.pcm_frames = (uint32_t)(m.len * MIC_RATE / TEXT_CHARS_PER_S);
        m.tts = TTS_ACTIVE;
        s_turn.tts_msg = i;
        s_turn.silent = true;
        ESP_LOGI(TAG, "showing message %s (%u chars)", m.id, (unsigned)m.len);
        show_reply_start(m);
        return;
    }
}

static void tts_data(const uint8_t *data, size_t len)
{
    if (s_turn.mp3_len + len > MP3_BUF) {
        ESP_LOGW(TAG, "MP3 buffer full, dropping %u bytes", (unsigned)len);
        len = MP3_BUF - s_turn.mp3_len;
    }
    mark(M_MP3);
    memcpy(s_turn.mp3 + s_turn.mp3_len, data, len);
    s_turn.mp3_len += len;
}

static void tts_end(stream_t *s, bool ok)
{
    int i = s->msg;
    close_stream(s);
    if (i < 0 || i != s_turn.tts_msg) {
        return;
    }
    if (ok) {
        s_turn.mp3_ended = true;   /* decode() drains the rest, then finishes */
    } else {
        s_turn.msgs[i].tts = TTS_FINISHED;
        s_turn.tts_msg = -1;
    }
}

/* Speaker off: queues the shown message's silence while the reply buffer has room. */
static void pace_silently(void)
{
    static const int16_t zeros[256] = {};
    msg_t &m = s_turn.msgs[s_turn.tts_msg];
    uint32_t end = m.pcm_start + m.pcm_frames + TEXT_HOLD_S * MIC_RATE;
    while (s_turn.pcm_out < end && xStreamBufferSpacesAvailable(s_out) >= sizeof(zeros)) {
        uint32_t n = end - s_turn.pcm_out < 256 ? end - s_turn.pcm_out : 256;
        xStreamBufferSend(s_out, zeros, n * sizeof(int16_t), 0);
        s_turn.pcm_out += n;
    }
    if (s_turn.pcm_out >= end) {
        m.tts = TTS_FINISHED;
        s_turn.tts_msg = -1;
        s_turn.silent = false;
    }
}

/* Decodes buffered MP3 while the reply buffer has room. */
static void decode(void)
{
    if (s_turn.tts_msg < 0) {
        return;
    }
    if (s_turn.silent) {
        pace_silently();
        return;
    }
    /*
     * minimp3 only takes a frame once it can see the next one's header. Given
     * less, it resets and says to skip all of it, which drops speech and clicks.
     * So until the stream ends, leave the last MP3_HOLD bytes for more to arrive.
     */
    size_t hold = s_turn.mp3_ended ? 0 : MP3_HOLD;
    size_t off = 0;
    while (s_turn.mp3_len - off > hold &&
           xStreamBufferSpacesAvailable(s_out) >= (MINIMP3_MAX_SAMPLES_PER_FRAME / 2 + 8) * sizeof(int16_t)) {
        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(&s_turn.dec, s_turn.mp3 + off, s_turn.mp3_len - off, s_pcm, &info);
        if (!info.frame_bytes) {
            if (s_turn.mp3_ended) {
                off = s_turn.mp3_len;   /* trailing junk */
            }
            break;
        }
        off += info.frame_bytes;
        if (!samples) {
            continue;
        }
        if (info.channels == 2) {
            for (int k = 0; k < samples; k++) {
                s_pcm[k] = (s_pcm[2 * k] + s_pcm[2 * k + 1]) / 2;
            }
        }
        if (s_turn.down_rate != info.hz) {
            ESP_LOGI(TAG, "reply audio: %d Hz, %d ch, %d kbps", info.hz, info.channels, info.bitrate_kbps);
            s_turn.down_rate = info.hz;
            resampler_init(&s_turn.down, info.hz, MIC_RATE);
        }
        size_t n = resample(&s_turn.down, s_pcm, samples, s_pcm16);
        if (s_turn.gen == s_gen.load()) {
            mark(M_AUDIO);
            xStreamBufferSend(s_out, s_pcm16, n * sizeof(int16_t), 0);
        }
        s_turn.pcm_out += n;
        s_turn.kbps = info.bitrate_kbps;
    }
    if (off) {
        memmove(s_turn.mp3, s_turn.mp3 + off, s_turn.mp3_len - off);
        s_turn.mp3_len -= off;
    }
    msg_t &m = s_turn.msgs[s_turn.tts_msg];
    if (s_turn.mp3_ended && s_turn.kbps > 0) {
        /* All of it is here: what's decoded plus what the bitrate says the rest holds. */
        uint32_t rest = (uint32_t)((uint64_t)s_turn.mp3_len * 8 * MIC_RATE / (s_turn.kbps * 1000));
        m.pcm_frames = s_turn.pcm_out - m.pcm_start + rest;
    }
    if (s_turn.mp3_ended && !s_turn.mp3_len) {
        m.pcm_frames = s_turn.pcm_out - m.pcm_start;
        m.tts = TTS_FINISHED;
        s_turn.tts_msg = -1;
    }
}

#if CONFIG_MUSE_TTS
static void check_speak(void);
#endif

/* Ends the turn once the reply is complete and spoken, or on timeouts. */
static void check_turn(void)
{
#if CONFIG_MUSE_TTS
    if (s_turn.phase == P_SPEAK) {
        check_speak();
        return;
    }
#endif
    int64_t t = now_us();
    if (s_turn.phase == P_WAIT_FINAL && t - s_turn.end_sent_us > FINAL_TIMEOUT_US) {
        on_dictation_end(true);
        return;
    }
    if (s_turn.phase != P_WAIT_REPLY) {
        return;
    }
    bool text = s_turn.text;
    if (t - s_turn.start_us > (text ? TEXT_TURN_CAP_US : TURN_CAP_US)) {
        ESP_LOGW(TAG, "turn hit the time cap");
        /* A voice turn that waited out the cap on a busy agent got no reply at all. */
        if (!text && !s_turn.nmsgs) {
            turn_fail("NO REPLY FROM MUSE");
            return;
        }
        turn_done(false);
        return;
    }
    if (!s_turn.nmsgs) {
        /* Wait as long as the agent says it's working; the turn cap still applies. */
        if (t - s_turn.chat_us > (text ? TEXT_REPLY_TIMEOUT_US : REPLY_TIMEOUT_US) && !s_turn.agent_busy) {
            turn_fail("NO REPLY FROM MUSE");
        }
        return;
    }
    for (int i = 0; i < s_turn.nmsgs; i++) {
        if (!s_turn.msgs[i].done || s_turn.msgs[i].tts == TTS_QUEUED || s_turn.msgs[i].tts == TTS_ACTIVE) {
            return;
        }
    }
    if (t - s_turn.last_event_us < SETTLE_US) {
        return;
    }
    if (s_turn.agent_busy && t - s_turn.last_content_us < (text ? TEXT_BUSY_HOLD_US : BUSY_HOLD_US)) {
        return;
    }
    ESP_LOGI(TAG, "turn done: %d message(s) in %.1fs", s_turn.nmsgs, (t - s_turn.start_us) / 1e6);
    log_marks();
    turn_done(true);
}

/* ---- Speech outside a turn ---- */

#if CONFIG_MUSE_TTS
/* Queues text to speak once no turn runs; copies up to TEXT_MAX - 1 bytes of it. len is its whole
 * length; src the short ID of the message it came from, for the log ("" if none). */
static bool speech_push(const char *tag, const char *src, const char *text, size_t len)
{
    if (!len || !text[0] || !s_speech[0].text) {
        return false;
    }
    const char *gap = src[0] ? " " : "";
    if (s_speech_count == SPEECH_MAX) {
        ESP_LOGW(TAG, "speech: %d waiting, dropped a %s message%s%s (%u chars)", s_speech_count, tag, gap, src,
                 (unsigned)len);
        return false;
    }
    speech_t &sp = s_speech[(s_speech_head + s_speech_count++) % SPEECH_MAX];
    strlcpy(sp.tag, tag, sizeof(sp.tag));
    strlcpy(sp.src, src, sizeof(sp.src));
    strlcpy(sp.text, text, TEXT_MAX);
    sp.len = len;
    ESP_LOGI(TAG, "speech: %s message%s%s queued (%u chars, %d waiting)", tag, gap, src, (unsigned)len,
             s_speech_count);
    return true;
}

/* Drops what waits to be said, logging each message the speaking turn won't say (IDs and lengths). */
static void speech_drop(const char *why)
{
    for (int i = 0; s_turn.phase == P_SPEAK && i < s_turn.nmsgs; i++) {
        const msg_t &m = s_turn.msgs[i];
        if (m.tts != TTS_FINISHED) {
            ESP_LOGI(TAG, "speech: %s: %s %s (%u chars)", why, m.id, m.tts == TTS_ACTIVE ? "cut off" : "not said",
                     (unsigned)m.len);
        }
    }
    for (int k = 0; k < s_speech_count; k++) {
        const speech_t &sp = s_speech[(s_speech_head + k) % SPEECH_MAX];
        ESP_LOGI(TAG, "speech: %s: a waiting %s message%s%s not said (%u chars)", why, sp.tag, sp.src[0] ? " " : "",
                 sp.src, (unsigned)sp.len);
    }
    s_speech_head = s_speech_count = 0;
}

/* Moves the next waiting text into the speaking turn's messages once those
 * it has are said, so that a typed turn coming meanwhile (text_hold) waits
 * for one message at most. start_tts() speaks it. */
static void speech_pull(void)
{
    if (!s_speech_count || s_text_held || s_turn.nmsgs == MAX_MSGS) {
        return;
    }
    for (int i = 0; i < s_turn.nmsgs; i++) {
        if (s_turn.msgs[i].tts != TTS_FINISHED) {
            return;
        }
    }
    speech_t &sp = s_speech[s_speech_head];
    s_speech_head = (s_speech_head + 1) % SPEECH_MAX;
    s_speech_count--;
    int i = s_turn.nmsgs++;
    msg_t &m = s_turn.msgs[i];
    m = msg_t{};
    snprintf(m.id, sizeof(m.id), "%s-%u%s%s", sp.tag, ++s_speech_seq, sp.src[0] ? " " : "", sp.src);
    strlcpy(s_turn.texts + i * TEXT_MAX, sp.text, TEXT_MAX);
    muse_hatch_tail_words(sp.text, m.tail, sizeof(m.tail));
    m.len = sp.len;
    m.done = true;
    m.tts = TTS_QUEUED;
}

static void text_drop(const char *why)
{
    if (!s_text_held) {
        return;
    }
    ESP_LOGI(TAG, "typed turn: dropped before it went (%s)", why);
    muse_hatch_console("error", why, nullptr);
    free(s_text_held);
    s_text_held = nullptr;
}

/*
 * CMD_TEXT while the gadget speaks: the typed turn waits for the message
 * being spoken to end, then goes (text_resume), and what else waits to be
 * said follows it. A newer one takes its place, as it would end a running
 * typed turn; a press or chat.cancel drops it. Takes `text`.
 */
static void text_hold(char *text, bool quiet)
{
    text_drop("INTERRUPTED");
    s_text_held = text;
    s_text_held_quiet = quiet;
    ESP_LOGI(TAG, "typed turn: %u bytes, waiting for the speech to end", (unsigned)strlen(text));
}

/* Starts the typed turn that waited, once nothing is speaking. */
static void text_resume(void)
{
    if (!s_text_held || s_turn.phase != P_IDLE) {
        return;
    }
    char *text = s_text_held;
    s_text_held = nullptr;
    text_begin(text, s_text_held_quiet);
    free(text);
}

/* CMD_SPEAK: the voice task is ready to speak what's waiting. */
static void speak_begin(uint32_t gen)
{
    if (s_turn.phase != P_IDLE || s_text_held || !s_speech_count || !s_turn.texts) {
        ev_t ev = {};
        ev.type = MUSE_HATCH_EV_DONE;   /* a turn got there first: the voice task tries again later */
        ev.gen = gen;
        xQueueSend(s_events, &ev, pdMS_TO_TICKS(200));
        return;
    }
    turn_reset(gen, false);
    s_turn.phase = P_SPEAK;
    s_turn.last_event_us = s_turn.start_us;
    speech_pull();
}

static void speak_step(void)
{
    speech_pull();
    start_tts();
    tts_pump();
    decode();
}

/* Ends the speaking turn once everything is said, or what it has once a typed turn waits. */
static void check_speak(void)
{
    int64_t t = now_us();
    if (t - s_turn.start_us > SPEAK_CAP_US) {
        ESP_LOGW(TAG, "speech hit the time cap");
        speech_drop("time cap");
        turn_done(false);
        return;
    }
    for (int i = 0; i < s_turn.nmsgs; i++) {
        if (s_turn.msgs[i].tts != TTS_FINISHED) {
            s_turn.last_event_us = t;
            return;
        }
    }
    if ((s_speech_count && s_turn.nmsgs < MAX_MSGS && !s_text_held) || t - s_turn.last_event_us < SPEAK_SETTLE_US) {
        return;
    }
    turn_done(true);
}

/* Lets the voice task know when there's something to say and nothing in the
 * way. Speech about to start counts as activity, so the screen doesn't sleep
 * just as an answer arrives near its timeout. */
static void speech_flag(void)
{
    bool ready = s_speech_count && s_turn.phase == P_IDLE && !s_text_held;
    if (ready && !s_speech_ready.exchange(ready)) {
        muse_state_poke();
        muse_state_nudge();   /* out of the voice task's resting wait */
    } else if (!ready) {
        s_speech_ready = false;
    }
}
#endif

/* ---- Inbound dispatch ---- */

/* Splits NDJSON; calls fn for each complete line. */
static void feed_lines(stream_t *s, const uint8_t *data, size_t len, void (*fn)(cJSON *))
{
    int64_t id = s->id;
    for (size_t i = 0; i < len; i++) {
        char ch = data[i];
        if (ch != '\n') {
            if (s->len == s->cap - 1 && !s->overflow && s->cap < SUB_LINE_MAX) {
                /* A long reply's done event carries its whole text. */
                char *grown = static_cast<char *>(heap_caps_realloc(s->line, s->cap * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (grown) {
                    s->line = grown;
                    s->cap *= 2;
                }
            }
            if (s->len < s->cap - 1) {
                s->line[s->len++] = ch;
            } else {
                s->overflow = true;
            }
            continue;
        }
        if (s->overflow) {
            ESP_LOGW(TAG, "stream %lld: skipped a line over %u bytes", (long long)s->id, (unsigned)s->cap);
        } else if (s->len) {
            cJSON *j = cJSON_ParseWithLength(s->line, s->len);
            if (j) {
                fn(j);
                cJSON_Delete(j);
            }
        }
        if (!alive(s, id)) {
            return;   /* fn ended the stream */
        }
        s->len = 0;
        s->overflow = false;
    }
}

static void stream_data(stream_t *s, ConstByteSpan data)
{
    if (data.empty()) {
        return;
    }
    switch (s->kind) {
    case K_SUB:
        feed_lines(s, data.data(), data.size(), on_event);
        break;
    case K_DICT:
        feed_lines(s, data.data(), data.size(), on_dictation_line);
        break;
    case K_CHAT: {
        size_t take = data.size() < s->cap - 1 - s->len ? data.size() : s->cap - 1 - s->len;
        memcpy(s->line + s->len, data.data(), take);
        s->len += take;
        break;
    }
    case K_TTS:
        if (s->msg == s_turn.tts_msg) {
            tts_data(data.data(), data.size());
        }
        break;
    default:
        break;
    }
}

/* Returns false when the connection has to go. */
static bool stream_end(stream_t *s, bool ok)
{
    switch (s->kind) {
    case K_SUB:
        ESP_LOGW(TAG, "subscription ended");
        return false;
    case K_DICT:
        close_stream(s);
        on_dictation_end(ok);
        break;
    case K_CHAT:
        if (ok) {
            on_chat_ack(s);
        }
        close_stream(s);
        s_turn.chat_id = 0;
        if (!ok) {
            turn_fail("MUSE DIDN'T TAKE IT");
        }
        break;
    case K_TTS:
        tts_end(s, ok);
        break;
    default:
        break;
    }
    return true;
}

static bool on_http_error(stream_t *s, const ApplicationResponseView &resp)
{
    char body[160];
    size_t n = resp.body.size() < sizeof(body) - 1 ? resp.body.size() : sizeof(body) - 1;
    memcpy(body, resp.body.data(), n);
    body[n] = '\0';
    ESP_LOGW(TAG, "stream %lld: HTTP %d %s", (long long)s->id, (int)resp.status, body);
    return stream_end(s, false);
}

static bool on_frame(const DecodedServiceFrame &f)
{
    stream_t *s = find_stream(f.stream_id);
    if (!s) {
        return true;
    }
    switch (f.kind) {
    case ServiceFrameKind::Response:
        s->status = f.response.status;
        if (s->kind == K_SUB && f.response.status < 300) {
            /* Muse's acknowledgement: no line of its own follows it. */
            ESP_LOGI(TAG, "subscribed: HTTP %d after %d ms", (int)f.response.status,
                     (int)((now_us() - s_conn.since_us) / 1000));
        }
        if (f.response.status >= 400) {
            return on_http_error(s, f.response);
        }
        stream_data(s, f.response.body);
        if (f.response.end_body && alive(s, f.stream_id)) {
            return stream_end(s, true);
        }
        break;
    case ServiceFrameKind::BodyChunk:
        stream_data(s, f.body_chunk.data);
        if (f.body_chunk.end_body && alive(s, f.stream_id)) {
            return stream_end(s, true);
        }
        break;
    case ServiceFrameKind::Reset:
        ESP_LOGW(TAG, "stream %lld reset: %.*s", (long long)f.stream_id, (int)f.reset.reason.size(),
                 f.reset.reason.data());
        return stream_end(s, false);
    default:
        break;
    }
    return true;
}

/* Handles whatever the server sent. Returns false if the connection failed. */
static bool poll_socket(void)
{
    static HeaderView hdrs[16];
    for (int budget = 0; budget < 8; budget++) {
        /* Hold off while the MP3 buffer is nearly full: TCP pushes back on the VM.
         * ElevenLabs' MP3 (tts_job) has a connection of its own. */
        if (s_turn.tts_msg >= 0 && !s_turn.tts_job && MP3_BUF - s_turn.mp3_len < MP3_POLL_ROOM) {
            return true;
        }
        ssize_t n = ws_recv(s_conn.tls, s_conn.rx, SCRATCH, false);
        if (n == -2) {
            return true;
        }
        if (n == 0 || n == -1) {
            ESP_LOGW(TAG, "%s", n ? "receive error" : "server closed the connection");
            return false;
        }
        s_conn.last_rx_us = now_us();
        if (n == -3) {
            continue;
        }
        auto in = s_conn.session->ProcessInboundWebSocketPayload(ConstByteSpan(s_conn.rx, n),
                                                                 ByteSpan(s_conn.tf, SCRATCH),
                                                                 ByteSpan(s_conn.sr, SCRATCH),
                                                                 Span<HeaderView>(hdrs, 16));
        if (!in.ok()) {
            ESP_LOGW(TAG, "inbound frame: %s", in.status.str());
            return false;
        }
        if (in.frame_status == InboundFrameStatus::Complete && !on_frame(in.frame)) {
            return false;
        }
        if (!s_connected) {
            return false;   /* a handler hit a send failure */
        }
    }
    return true;
}

/* ---- Task ---- */

/* The wait after a connect that failed or didn't last, doubling up to a cap. */
static int64_t next_backoff(int64_t us)
{
    int64_t cap = s_resting ? AUTO_RETRY_REST_MAX_US : AUTO_RETRY_MAX_US;
    return us * 2 < cap ? us * 2 : cap;
}

static void drop_connection(const char *why)
{
    bool in_turn = s_turn.phase != P_IDLE && s_turn.phase != P_SPEAK;   /* speaking needs no connection */
    /* One that didn't last (the subscription refused or ended at once, say) backs off further. */
    bool lasted = now_us() - s_conn.since_us >= STABLE_US;
    disconnect(why);
    if (lasted) {
        s_auto_backoff_us = AUTO_RETRY_MIN_US;
    }
    s_auto_next_us = now_us() + s_auto_backoff_us;
    if (!lasted) {
        s_auto_backoff_us = next_backoff(s_auto_backoff_us);
    }
    if (in_turn) {
        turn_fail("LOST CONNECTION TO MUSE");
    }
    muse_hatch_report(MUSE_HATCH_UNTESTED, "");
}

static void handle(const cmd_t &cmd)
{
    switch (cmd.type) {
    case CMD_CONNECT:
        if (s_turn.phase == P_IDLE) {
            disconnect("reconnect requested");
            ensure_connected();
        }
        break;
    case CMD_FORGET:
        if (s_turn.phase != P_IDLE) {
            turn_fail("SETTINGS CHANGED");
        }
        disconnect("settings changed");
        forget_vm();
        s_auto_next_us = 0;
        s_auto_backoff_us = AUTO_RETRY_MIN_US;
        break;
    case CMD_BEGIN:
        if (cmd.gen == s_gen.load()) {
#if CONFIG_MUSE_TTS
            text_drop("INTERRUPTED");   /* a press ends a typed turn, waiting or not */
#endif
            turn_begin(cmd.gen);
        }
        break;
    case CMD_END:
        if (cmd.gen == s_turn.gen && !s_turn.text && s_turn.phase == P_LISTEN) {
            s_turn.end_requested = true;
        }
        break;
    case CMD_CANCEL:
        if (cmd.gen == s_turn.gen && !s_turn.text && s_turn.phase != P_IDLE) {
            ESP_LOGI(TAG, "turn cancelled");
            s_turn.stopped = true;
#if CONFIG_MUSE_TTS
            if (s_turn.phase == P_SPEAK) {
                speech_drop("stopped by a press");
                text_drop("INTERRUPTED");
            }
#endif
            turn_finish();
        }
        break;
    case CMD_TEXT:
#if CONFIG_MUSE_TTS
        if (s_turn.phase == P_SPEAK) {
            text_hold(cmd.text, cmd.quiet);   /* takes it */
            break;
        }
#endif
        if (s_turn.phase != P_IDLE && !s_turn.text) {
            muse_hatch_console("error", "BUSY WITH A VOICE TURN", nullptr);
        } else {
            text_begin(cmd.text, cmd.quiet);
        }
        free(cmd.text);
        break;
    case CMD_TEXT_CANCEL:
#if CONFIG_MUSE_TTS
        text_drop("CANCELLED");
#endif
        if (s_turn.text && s_turn.phase != P_IDLE) {
            s_turn.stopped = true;
            turn_fail("CANCELLED");
        }
        break;
    case CMD_WAKE:   /* only ends hatch_task's resting wait */
        break;
    case CMD_SPEAK:
#if CONFIG_MUSE_TTS
        if (cmd.gen == s_gen.load()) {
            speak_begin(cmd.gen);
        }
#endif
        break;
    case CMD_SAY:
#if CONFIG_MUSE_TTS
        speech_push("say", "", cmd.text, strlen(cmd.text));
#endif
        free(cmd.text);
        break;
    case CMD_EVENT:
#if CONFIG_MUSE_TTS
        if (cJSON *j = cJSON_Parse(cmd.text)) {
            ESP_LOGI(TAG, "console: a chat event, as if from the subscription");
            on_event(j);
            cJSON_Delete(j);
        } else {
            ESP_LOGW(TAG, "console: not a chat event");
        }
#endif
        free(cmd.text);
        break;
    }
}

#if CONFIG_MUSE_TTS
/* The connection stays up for app answers: reading them aloud is on and
 * could be heard, and on battery the charge is above STAY_BATTERY_MIN. */
static bool stay_online(void)
{
    if (!readout_on() || !speech_audible() || !muse_hatch_configured()) {
        return false;
    }
    muse_power_t p = muse_state_power();
    return !muse_state_on_battery() || p.battery_pct < 0 || p.battery_pct >= STAY_BATTERY_MIN;
}
#endif

static void hatch_task(void *arg)
{
    (void)arg;
    for (;;) {
#if CONFIG_MUSE_TTS
        text_resume();   /* before speech_flag(): the typed turn goes before what else waits */
        speech_flag();
#endif
        cmd_t cmd;
        /* Resting, the socket's keepalive (PING_US) needs no quicker polls.
         * Resting unconnected, Wi-Fi may nap (muse_wifi_nap): wait for a
         * turn or for waking (CMD_WAKE) instead of watching it. Speaking
         * needs no connection. */
        bool stay = false;
#if CONFIG_MUSE_TTS
        stay = stay_online();   /* app answers can come any time: reconnect, even resting */
        static bool stayed;
        if (stay != stayed) {
            stayed = stay;
            ESP_LOGI(TAG, "staying connected for answers from the Muse app: %s", stay ? "yes" : "no");
        }
#endif
        int wait_ms = s_turn.phase == P_SPEAK  ? 2
                      : !s_connected           ? (s_resting ? (stay ? 1000 : -1) : 200)
                      : s_turn.phase != P_IDLE ? 2
                      : s_resting              ? 500
                                               : 20;
        TickType_t wait = wait_ms < 0 ? portMAX_DELAY : pdMS_TO_TICKS(wait_ms);
        if (xQueueReceive(s_cmds, &cmd, wait) == pdTRUE) {
            handle(cmd);
            while (xQueueReceive(s_cmds, &cmd, 0) == pdTRUE) {
                handle(cmd);
            }
        }
        if (!s_connected) {
#if CONFIG_MUSE_TTS
            if (s_turn.phase == P_SPEAK) {
                speak_step();   /* not connecting meanwhile: that would hold up the audio */
                check_turn();
                continue;
            }
#endif
            if (stay && s_auto_next_us == INT64_MAX) {
                s_auto_next_us = 0;   /* closed for idle before reading app answers was turned on */
            }
            if (!muse_wifi_connected()) {
                s_auto_next_us = 0;
                s_auto_backoff_us = AUTO_RETRY_MIN_US;
            } else if (muse_hatch_configured() && now_us() >= s_auto_next_us) {
                if (ensure_connected()) {
                    s_auto_next_us = INT64_MAX;   /* until it drops; the backoff starts over once it lasts */
                } else {
                    s_auto_next_us = now_us() + s_auto_backoff_us;
                    s_auto_backoff_us = next_backoff(s_auto_backoff_us);
                }
            }
            continue;
        }

        /* Resting, Wi-Fi may nap; don't wait for the server to go quiet. */
        if (s_resting && !muse_wifi_connected()) {
            drop_connection("Wi-Fi down");
            continue;
        }
        if (!poll_socket()) {
            drop_connection("receive failed");
            continue;
        }
        bool sent = true;
        if (s_turn.phase == P_LISTEN) {
            sent = VOICE_NOTE ? record_note() : pump_mic();
        }
        if (!sent) {
            drop_connection("send failed");
            continue;
        }
        if (s_turn.phase == P_WAIT_REPLY) {
            start_tts();
            tts_pump();
            decode();
        }
#if CONFIG_MUSE_TTS
        if (s_turn.phase == P_SPEAK) {
            speak_step();
        }
#endif
        if (!s_connected) {
            continue;
        }
        check_turn();

        int64_t t = now_us();
        if (t - s_conn.last_rx_us > DEAD_US) {
            drop_connection("server went quiet");
        } else if (s_turn.phase == P_IDLE && t - s_conn.last_use_us > IDLE_CLOSE_US && !stay) {
            disconnect("idle");
            muse_hatch_report(MUSE_HATCH_UNTESTED, "");
            s_auto_next_us = INT64_MAX;   /* the next turn connects */
        } else if (t - s_conn.last_ping_us > PING_US) {
            s_conn.last_ping_us = t;
            if (!ws_send_ping(s_conn.tls)) {
                drop_connection("ping failed");
            }
        }
    }
}

/* ---- Public API ---- */

static void post(cmd_type_t type, uint32_t gen)
{
    if (s_cmds) {
        cmd_t cmd{ type, gen, nullptr, false };
        xQueueSend(s_cmds, &cmd, pdMS_TO_TICKS(100));
    }
}

static void drain_out(void)
{
    static int16_t junk[256];
    while (xStreamBufferReceive(s_out, junk, sizeof(junk), 0)) {
    }
}

extern "C" void muse_hatch_start(void)
{
    if (s_cmds) {
        return;
    }
    cJSON_Hooks hooks = { json_alloc, heap_caps_free };
    cJSON_InitHooks(&hooks);
    /* Keep the command/event queues out of internal DRAM, which Wi-Fi, BLE and
     * mbedTLS can exhaust: when the allocation failed here hatch_task never
     * started and every turn was silently dropped. Fall back to internal RAM
     * on parts without usable PSRAM. */
    s_cmds = xQueueCreateWithCaps(16, sizeof(cmd_t), MALLOC_CAP_SPIRAM);
    if (!s_cmds) {
        s_cmds = xQueueCreate(16, sizeof(cmd_t));
    }
    s_events = xQueueCreateWithCaps(16, sizeof(ev_t), MALLOC_CAP_SPIRAM);
    if (!s_events) {
        s_events = xQueueCreate(16, sizeof(ev_t));
    }
    s_in = xStreamBufferCreateWithCaps(IN_BYTES, 1, MALLOC_CAP_SPIRAM);
    s_out = xStreamBufferCreateWithCaps(OUT_BYTES, 1, MALLOC_CAP_SPIRAM);
    s_turn.chunk = static_cast<uint8_t *>(psram_alloc(DICT_CHUNK_BYTES + sizeof(MUSE_HATCH_NOTE_TAIL)));
    s_turn.mp3 = static_cast<uint8_t *>(psram_alloc(MP3_BUF));
    s_turn.note = VOICE_NOTE ? static_cast<uint8_t *>(psram_alloc(NOTE_PART_BYTES)) : nullptr;
    s_turn.texts = static_cast<char *>(psram_alloc(MAX_MSGS * TEXT_MAX));   /* captions just stay untimed without it */
#if CONFIG_MUSE_TTS
    s_spoken = static_cast<char *>(psram_alloc(SPOKEN_CAP));
    char *speech = static_cast<char *>(psram_alloc(SPEECH_MAX * TEXT_MAX));
    for (int i = 0; speech && i < SPEECH_MAX; i++) {
        s_speech[i].text = speech + i * TEXT_MAX;
    }
    char *pending = static_cast<char *>(psram_alloc(MUSE_RO_PENDING * MUSE_RO_TEXT_MAX));
    if (pending) {
        muse_ro_init(&s_ro, pending);
        uint64_t spoken[MUSE_RO_SPOKEN];
        muse_ro_restore(&s_ro, spoken, muse_settings_tts_spoken(spoken, MUSE_RO_SPOKEN));
    }
    esp_timer_create_args_t save = {};
    save.callback = save_spoken;
    save.name = "tts_spoken";
    esp_timer_create(&save, &s_spoken_timer);
    muse_tts_init();
#endif
    s_pcm = static_cast<int16_t *>(psram_alloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t)));
    s_pcm16 = static_cast<int16_t *>(psram_alloc((MINIMP3_MAX_SAMPLES_PER_FRAME + 8) * sizeof(int16_t)));
    for (auto &s : s_streams) {
        s.line = static_cast<char *>(psram_alloc(NDJSON_LINE_MAX));
        s.cap = NDJSON_LINE_MAX;
    }
    s_turn.tts_msg = -1;
    /* Stack in PSRAM: TLS, Noise and the MP3 decoder (~16 KB of scratch) all run here. */
    if (!s_cmds || !s_events || !s_in || !s_out || !s_turn.chunk || !s_turn.mp3 || (VOICE_NOTE && !s_turn.note) || !s_pcm || !s_pcm16 ||
        xTaskCreatePinnedToCoreWithCaps(hatch_task, "muse_chat", 48 * 1024, nullptr, 5, nullptr, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "start failed");
    }
}

extern "C" void muse_hatch_chat_connect(void)
{
    post(CMD_CONNECT, 0);
}

extern "C" void muse_hatch_chat_forget(void)
{
    post(CMD_FORGET, 0);
}

extern "C" bool muse_hatch_ready(void)
{
    return s_cmds && muse_hatch_configured() && muse_wifi_connected();
}

extern "C" void muse_hatch_turn_begin(void)
{
    uint32_t gen = ++s_gen;
    xStreamBufferReset(s_in);
    drain_out();
    post(CMD_BEGIN, gen);
}

extern "C" void muse_hatch_turn_audio(const int16_t *pcm, size_t frames)
{
    size_t bytes = frames * sizeof(int16_t);
    if (xStreamBufferSend(s_in, pcm, bytes, 0) != bytes) {
        ESP_LOGW(TAG, "mic backlog full, dropped audio");
    }
}

/* Both ends move whole frames, so the buffer never splits one. */
extern "C" size_t muse_hatch_turn_audio_wait(const int16_t *pcm, size_t frames, int wait_ms)
{
    return xStreamBufferSend(s_in, pcm, frames * sizeof(int16_t), pdMS_TO_TICKS(wait_ms)) / sizeof(int16_t);
}

extern "C" void muse_hatch_turn_end(void)
{
    post(CMD_END, s_gen.load());
}

extern "C" void muse_hatch_turn_cancel(void)
{
    uint32_t gen = s_gen.load();
    ++s_gen;
    post(CMD_CANCEL, gen);
    drain_out();
}

extern "C" void muse_hatch_set_resting(bool resting)
{
    if (s_resting.exchange(resting) && !resting) {
        post(CMD_WAKE, 0);
    }
}

extern "C" void muse_hatch_text_turn(char *text, bool quiet)
{
    cmd_t cmd{ CMD_TEXT, 0, text, quiet };
    if (!s_cmds || !muse_hatch_configured()) {
        muse_hatch_console("error", "MUSE NOT SET UP", nullptr);
        free(text);
    } else if (xQueueSend(s_cmds, &cmd, pdMS_TO_TICKS(1000)) != pdTRUE) {
        muse_hatch_console("error", "BUSY", nullptr);
        free(text);
    }
}

extern "C" void muse_hatch_text_cancel(void)
{
    post(CMD_TEXT_CANCEL, 0);
}

extern "C" const char *muse_hatch_inject(const char *line, bool raw)
{
#if CONFIG_MUSE_TTS
    if (!s_cmds) {
        return "Muse isn't running";
    }
    char *json;
    if (raw) {
        json = static_cast<char *>(psram_alloc(strlen(line) + 1));
        if (json) {
            strcpy(json, line);
        }
    } else {
        /* A final assistant message outside any turn, as an answer typed in the app would be;
         * its ID new across restarts, since spoken IDs are kept. */
        char id[24];
        snprintf(id, sizeof(id), "console-%08lx", (unsigned long)esp_random());
        cJSON *root = cJSON_CreateObject(), *payload = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "event");
        cJSON_AddStringToObject(root, "event", "message.assistant");
        cJSON_AddItemToObject(root, "payload", payload);
        cJSON_AddStringToObject(payload, "message_id", id);
        cJSON_AddStringToObject(payload, "role", "assistant");
        cJSON_AddStringToObject(payload, "display_text", line);
        cJSON_AddBoolToObject(payload, "display_text_ready", true);
        json = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
    }
    if (!json) {
        return "out of memory";
    }
    cmd_t cmd{ CMD_EVENT, 0, json, false };
    if (xQueueSend(s_cmds, &cmd, 0) != pdTRUE) {
        free(json);
        return "busy";
    }
    return nullptr;
#else
    (void)line;
    (void)raw;
    return "no speech in this build";
#endif
}

extern "C" bool muse_hatch_stay_online(void)
{
#if CONFIG_MUSE_TTS
    return s_cmds && stay_online();
#else
    return false;
#endif
}

extern "C" bool muse_hatch_speech_waiting(void)
{
#if CONFIG_MUSE_TTS
    return s_speech_ready.load();
#else
    return false;
#endif
}

extern "C" void muse_hatch_speak_begin(void)
{
    uint32_t gen = ++s_gen;
    drain_out();
    post(CMD_SPEAK, gen);
}

extern "C" const char *muse_hatch_say(const char *text)
{
#if CONFIG_MUSE_TTS
    if (!s_cmds) {
        return "Muse isn't running";
    }
    if (!muse_settings_tts_on()) {
        return "speech is off";
    }
    size_t len = text ? strnlen(text, SAY_MAX) : 0;
    if (!len) {
        return "nothing to say";
    }
    if (s_speech_count >= SPEECH_MAX) {
        return "busy";   /* the queue is full: it would only be dropped */
    }
    char *copy = static_cast<char *>(psram_alloc(len + 1));
    if (!copy) {
        return "out of memory";
    }
    memcpy(copy, text, len);
    copy[len] = '\0';
    cmd_t cmd{ CMD_SAY, 0, copy, false };
    if (xQueueSend(s_cmds, &cmd, 0) != pdTRUE) {
        free(copy);
        return "busy";
    }
    return nullptr;
#else
    (void)text;
    return "no speech in this build";
#endif
}

extern "C" muse_hatch_ev_t muse_hatch_turn_event(char *text, size_t cap)
{
    ev_t ev;
    while (xQueueReceive(s_events, &ev, 0) == pdTRUE) {
        if (ev.gen == s_gen.load()) {
            strlcpy(text, ev.text, cap);
            return ev.type;
        }
    }
    return MUSE_HATCH_EV_NONE;
}

extern "C" bool muse_hatch_turn_caption(size_t played, char *out, size_t cap)
{
    /* The message being spoken: the last one whose speech has started. */
    const msg_t *m = nullptr;
    const char *text = nullptr;
    for (int i = 0; i < s_turn.nmsgs && s_turn.texts; i++) {
        const msg_t &c = s_turn.msgs[i];
        if (c.tts >= TTS_ACTIVE && c.len && c.pcm_start <= played) {
            m = &c;
            text = s_turn.texts + i * TEXT_MAX;
        }
    }
    if (!m) {
        /* Nothing said yet: the reply's opening page, to read while the speech is on its way. */
        for (int i = 0; i < s_turn.nmsgs && s_turn.texts; i++) {
            if (s_turn.msgs[i].len) {
                return muse_hatch_caption_at(s_turn.texts + i * TEXT_MAX, 0, out, cap);
            }
        }
        return false;
    }
    size_t len = strlen(text);
    uint32_t frames = m->pcm_frames ? m->pcm_frames : (uint32_t)(len * MIC_RATE / SPEECH_CHARS_PER_S);
    size_t at = frames ? (size_t)((uint64_t)(played - m->pcm_start) * len / frames) : 0;
    if (at >= len) {
        at = len ? len - 1 : 0;
    }

    return muse_hatch_caption_at(text, at, out, cap);
}

extern "C" size_t muse_hatch_turn_read(int16_t *pcm, size_t frames, int wait_ms)
{
    return xStreamBufferReceive(s_out, pcm, frames * sizeof(int16_t), pdMS_TO_TICKS(wait_ms)) / sizeof(int16_t);
}

/* Bench test: decodes the embedded test_reply.mp3 exactly as a reply is decoded. */
static size_t mp3_selftest(int16_t **pcm_out)
{
    extern const uint8_t mp3_start[] asm("_binary_test_reply_mp3_start");
    extern const uint8_t mp3_end[] asm("_binary_test_reply_mp3_end");
    size_t len = mp3_end - mp3_start;
    mp3dec_t *dec = (mp3dec_t *)psram_alloc(sizeof(mp3dec_t));
    int16_t *pcm = (int16_t *)psram_alloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t));
    size_t cap = MIC_RATE * 10;
    int16_t *out = (int16_t *)psram_alloc(cap * sizeof(int16_t));
    if (!dec || !pcm || !out) {
        free(dec);
        free(pcm);
        free(out);
        return 0;
    }
    mp3dec_init(dec);
    resampler_t rs;
    int rate = 0, frames = 0;
    size_t off = 0, n = 0;
    int64_t t0 = now_us();
    while (off < len) {
        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(dec, mp3_start + off, len - off, pcm, &info);
        if (!info.frame_bytes) {
            break;
        }
        off += info.frame_bytes;
        if (!samples) {
            continue;
        }
        frames++;
        if (info.channels == 2) {
            for (int k = 0; k < samples; k++) {
                pcm[k] = (pcm[2 * k] + pcm[2 * k + 1]) / 2;
            }
        }
        if (rate != info.hz) {
            rate = info.hz;
            resampler_init(&rs, info.hz, MIC_RATE);
        }
        if (n + (size_t)samples * MIC_RATE / rate + 2 > cap) {
            break;
        }
        n += resample(&rs, pcm, samples, out + n);
    }
    ESP_LOGI(TAG, "mp3 selftest: %u bytes, %d frames at %d Hz -> %u samples (%.2f s) in %lld ms",
             (unsigned)len, frames, rate, (unsigned)n, n / (double)MIC_RATE, (now_us() - t0) / 1000);
    free(dec);
    free(pcm);
    *pcm_out = out;
    return n;
}

struct selftest_t {
    TaskHandle_t caller;
    int16_t *pcm;
    size_t n;
};

/* minimp3 wants ~16 KB of stack, more than the voice task has. */
extern "C" size_t muse_hatch_mp3_selftest(int16_t **pcm_out)
{
    selftest_t st = { xTaskGetCurrentTaskHandle(), nullptr, 0 };
    auto body = [](void *arg) {
        auto *st = (selftest_t *)arg;
        st->n = mp3_selftest(&st->pcm);
        xTaskNotifyGive(st->caller);
        vTaskSuspend(NULL);   /* the caller deletes it, which frees the PSRAM stack */
    };
    TaskHandle_t task;
    if (xTaskCreatePinnedToCoreWithCaps(body, "mp3_selftest", 32 * 1024, &st, 5, &task, 0,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        return 0;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    vTaskDeleteWithCaps(task);
    *pcm_out = st.pcm;
    return st.n;
}
