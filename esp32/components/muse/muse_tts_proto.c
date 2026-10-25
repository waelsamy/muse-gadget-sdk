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

#include "muse_tts_proto.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---- Speakable text ---- */

/* Bytes in the UTF-8 sequence c starts, 0 if it can't start one. */
static size_t utf8_len(unsigned char c)
{
    return c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
}

static bool utf8_whole(const unsigned char *p, size_t n)
{
    for (size_t i = 1; i < n; i++) {
        if ((p[i] & 0xC0) != 0x80) {
            return false;
        }
    }
    return true;
}

/* Emoji (everything past the BMP), dingbats and symbols (U+2600-27BF,
 * U+2B00-2BFF), and the joiner and variation selectors emoji are built with. */
static bool unspoken(const unsigned char *p, size_t n)
{
    if (n == 4) {
        return true;
    }
    if (n != 3) {
        return false;
    }
    uint32_t cp = (uint32_t)(p[0] & 0x0F) << 12 | (uint32_t)(p[1] & 0x3F) << 6 | (p[2] & 0x3F);
    return (cp >= 0x2600 && cp <= 0x27BF) || (cp >= 0x2B00 && cp <= 0x2BFF) || cp == 0x200D ||
           (cp >= 0xFE00 && cp <= 0xFE0F);
}

static bool sentence_end(const unsigned char *p, size_t n)
{
    if (n == 1) {
        return *p == '.' || *p == '!' || *p == '?';
    }
    /* 。 ！ ？ */
    return n == 3 && (!memcmp(p, "\xE3\x80\x82", 3) || !memcmp(p, "\xEF\xBC\x81", 3) || !memcmp(p, "\xEF\xBC\x9F", 3));
}

typedef struct {
    char *out;
    size_t cap, len, chars, max;
    bool gap;                    /* a space before the next character */
    size_t gap_src;              /* where in the text the gap started */
    bool full;
    unsigned char last;          /* the last character's first byte */
    size_t sent_len, sent_src, sent_chars;   /* just after the last sentence end */
    size_t word_len, word_src;   /* just before the last space */
} speak_t;

static void gap(speak_t *s, size_t src)
{
    if (!s->gap) {
        s->gap = true;
        s->gap_src = src;
    }
}

/* Writes one character that ends at src_end in the text. */
static bool put(speak_t *s, const unsigned char *p, size_t n, size_t src_end)
{
    if (n == 1 && strchr(".,!?;:", *p)) {
        s->gap = false;   /* no space before punctuation (an emoji or a link left out) */
    }
    if (s->gap && s->len) {
        s->word_len = s->len;
        s->word_src = s->gap_src;
        if (s->chars + 2 > s->max || s->len + 1 + n >= s->cap) {
            s->full = true;
            return false;
        }
        s->out[s->len++] = ' ';
        s->chars++;
    }
    s->gap = false;
    if (s->chars + 1 > s->max || s->len + n >= s->cap) {
        s->full = true;
        return false;
    }
    memcpy(s->out + s->len, p, n);
    s->len += n;
    s->chars++;
    s->last = *p;
    if (sentence_end(p, n)) {
        s->sent_len = s->len;
        s->sent_src = src_end;
        s->sent_chars = s->chars;
    }
    return true;
}

size_t muse_tts_speakable(const char *text, bool more, size_t max_chars, char *out, size_t cap, size_t *used,
                          bool *cut)
{
    const unsigned char *t = (const unsigned char *)text;
    size_t n = strlen(text);
    speak_t s = { .out = out, .cap = cap, .max = max_chars };
    bool line_start = true, code = false;
    size_t i = 0;
    while (i < n && !s.full) {
        unsigned char c = t[i];
        if (c == '`' && t[i + 1] == '`' && t[i + 2] == '`') {
            code = !code;   /* a code block: in the app, not read out */
            gap(&s, i);
            i += 3;
            continue;
        }
        if (code) {
            i++;
            continue;
        }
        if (c == '\n' || c == '\r') {
            if (s.len && isalnum(s.last)) {
                put(&s, (const unsigned char *)".", 1, i);   /* a list item or paragraph ends a sentence */
            }
            gap(&s, i);
            line_start = true;
            i++;
            continue;
        }
        if (line_start) {
            if (c == ' ' || c == '\t' || c == '#' || c == '>') {
                i++;
                continue;
            }
            if ((c == '-' || c == '*' || c == '+') && t[i + 1] == ' ') {
                i += 2;
                continue;
            }
            line_start = false;
        }
        if (c == ' ' || c == '\t' || c == '|') {
            gap(&s, i);
            i++;
            continue;
        }
        if ((c == '-' || c == '=') && t[i + 1] == c) {
            gap(&s, i);   /* a rule, or a table's divider */
            while (t[i] == c) {
                i++;
            }
            continue;
        }
        if (c < 0x20 || c == 0x7F || c == '*' || c == '~' || c == '`' || c == '[') {
            i++;
            continue;
        }
        if (c == ']') {
            i++;
            if (t[i] == '(') {   /* a link's target */
                while (i < n && t[i] != ')' && t[i] != '\n') {
                    i++;
                }
                i += t[i] == ')';
            }
            continue;
        }
        if (c == 'h' && (!strncmp(text + i, "http://", 7) || !strncmp(text + i, "https://", 8))) {
            size_t end = i;
            while (end < n && !isspace(t[end]) && t[end] != ')') {
                end++;
            }
            while (end > i && strchr(".,!?;:", t[end - 1])) {
                end--;   /* the sentence's punctuation, not the URL's */
            }
            gap(&s, i);
            i = end;
            continue;
        }
        if (c == '_' && !(i && isalnum(t[i - 1]) && isalnum(t[i + 1]))) {
            i++;   /* emphasis, not a snake_case word */
            continue;
        }
        size_t len = utf8_len(c);
        if (!len || i + len > n || !utf8_whole(t + i, len)) {
            i++;   /* not UTF-8, or cut off at the end */
            continue;
        }
        if (!unspoken(t + i, len) && !put(&s, t + i, len, i + len)) {
            break;
        }
        i += len;
    }
    *cut = s.full || more;
    *used = n;
    if (*cut) {
        if (s.sent_len && s.sent_chars * 2 >= s.chars) {
            s.len = s.sent_len;
            *used = s.sent_src;
        } else if (s.word_len) {
            s.len = s.word_len;
            *used = s.word_src;
        } else if (s.full) {
            *used = i;
        }
        if (s.len + 1 + sizeof(MUSE_TTS_REST) <= cap) {
            if (s.len) {
                out[s.len++] = ' ';
            }
            memcpy(out + s.len, MUSE_TTS_REST, sizeof(MUSE_TTS_REST) - 1);
            s.len += sizeof(MUSE_TTS_REST) - 1;
        }
    }
    if (cap) {
        out[s.len < cap ? s.len : cap - 1] = '\0';
    }
    return s.len < cap ? s.len : (cap ? cap - 1 : 0);
}

size_t muse_tts_json_escape(const char *s, char *out, size_t cap)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        char esc[8];
        size_t n = 2;
        esc[0] = '\\';
        if (*p == '"' || *p == '\\') {
            esc[1] = (char)*p;
        } else if (*p == '\n') {
            esc[1] = 'n';
        } else if (*p == '\r') {
            esc[1] = 'r';
        } else if (*p == '\t') {
            esc[1] = 't';
        } else if (*p < 0x20) {
            n = (size_t)snprintf(esc, sizeof(esc), "\\u%04x", *p);
        } else {
            esc[0] = (char)*p;
            n = 1;
        }
        if (o + n >= cap) {
            return 0;
        }
        memcpy(out + o, esc, n);
        o += n;
    }
    if (!cap) {
        return 0;
    }
    out[o] = '\0';
    return o;
}

/* ---- Request ---- */

static bool id_safe(const char *s, const char *extra, size_t max)
{
    size_t n = 0;
    for (; *s; s++, n++) {
        if (!isalnum((unsigned char)*s) && !(extra && strchr(extra, *s))) {
            return false;
        }
    }
    return n && n <= max;
}

static bool header_safe(const char *s, size_t max)
{
    size_t n = 0;
    for (; *s; s++, n++) {
        if ((unsigned char)*s <= 0x20 || (unsigned char)*s >= 0x7F) {
            return false;
        }
    }
    return n && n <= max;
}

size_t muse_tts_request(char *out, size_t cap, const char *voice, const char *key, const char *model,
                        const char *text_json)
{
    if (!id_safe(voice, NULL, 63) || !header_safe(key, 127) || !id_safe(model, "_.-", 63)) {
        return 0;
    }
    size_t body = sizeof("{\"text\":\"\",\"model_id\":\"\"}") - 1 + strlen(text_json) + strlen(model);
    int n = snprintf(out, cap,
                     "POST /v1/text-to-speech/%s/stream?output_format=mp3_22050_32 HTTP/1.1\r\n"
                     "Host: " MUSE_TTS_HOST "\r\n"
                     "xi-api-key: %s\r\n"
                     "Content-Type: application/json\r\n"
                     "Accept: audio/mpeg\r\n"
                     "Content-Length: %u\r\n"
                     "Connection: keep-alive\r\n"
                     "\r\n"
                     "{\"text\":\"%s\",\"model_id\":\"%s\"}",
                     voice, key, (unsigned)body, text_json, model);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

/* ---- Response ---- */

enum { CH_SIZE, CH_EXT, CH_SIZE_LF, CH_DATA, CH_DATA_CR, CH_DATA_LF, CH_TRAILER };

static bool contains_ci(const char *s, const char *word)
{
    size_t n = strlen(word);
    for (; *s; s++) {
        if (!strncasecmp(s, word, n)) {
            return true;
        }
    }
    return false;
}

void muse_tts_resp_init(muse_tts_resp_t *r)
{
    memset(r, 0, sizeof(*r));
    r->left = -1;
}

static void header_line(muse_tts_resp_t *r)
{
    r->line[r->line_len] = '\0';
    if (!r->status) {
        int status = !strncmp(r->line, "HTTP/1.", 7) && r->line_len >= 12 ? atoi(r->line + 9) : 0;
        if (status < 100 || status > 599) {
            r->state = MUSE_TTS_RESP_BAD;
        }
        r->status = status;
        return;
    }
    char *colon = strchr(r->line, ':');
    if (!colon || r->line_long) {
        return;
    }
    *colon = '\0';
    const char *v = colon + 1;
    while (*v == ' ' || *v == '\t') {
        v++;
    }
    if (!strcasecmp(r->line, "content-type")) {
        r->audio = !strncasecmp(v, "audio/", 6);
    } else if (!strcasecmp(r->line, "content-length")) {
        char *end;
        long long n = strtoll(v, &end, 10);
        r->left = end != v && n >= 0 ? n : -1;
    } else if (!strcasecmp(r->line, "transfer-encoding")) {
        r->chunked = contains_ci(v, "chunked");
    } else if (!strcasecmp(r->line, "connection")) {
        r->close = r->close || contains_ci(v, "close");
    }
}

/* The blank line after the headers. */
static void headers_end(muse_tts_resp_t *r)
{
    if (r->status < 200) {
        int keep = r->close;
        muse_tts_resp_init(r);   /* 100 Continue: the real status follows */
        r->close = keep;
        return;
    }
    r->state = MUSE_TTS_RESP_BODY;
    if (r->status == 204 || r->status == 304 || (!r->chunked && r->left == 0)) {
        r->state = MUSE_TTS_RESP_DONE;
    } else if (!r->chunked && r->left < 0) {
        r->close = true;   /* the body runs to the end of the connection */
    }
}

static int hex(unsigned char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

bool muse_tts_resp_feed(muse_tts_resp_t *r, const uint8_t *data, size_t len, muse_tts_sink_t sink, void *ctx)
{
    size_t i = 0;
    while (i < len && (r->state == MUSE_TTS_RESP_HEAD || r->state == MUSE_TTS_RESP_BODY)) {
        if (r->state == MUSE_TTS_RESP_HEAD) {
            char c = (char)data[i++];
            if (c == '\r') {
                continue;
            }
            if (c != '\n') {
                if (r->line_len < sizeof(r->line) - 1) {
                    r->line[r->line_len++] = c;
                } else {
                    r->line_long = true;
                }
                continue;
            }
            if (!r->line_len && r->status) {
                headers_end(r);
            } else if (r->line_len) {
                header_line(r);
            }
            r->line_len = 0;
            r->line_long = false;
            continue;
        }
        if (!r->chunked) {
            size_t take = len - i;
            if (r->left >= 0 && (uint64_t)take > (uint64_t)r->left) {
                take = (size_t)r->left;
            }
            if (take && !sink(ctx, data + i, take)) {
                r->state = MUSE_TTS_RESP_BAD;
                return false;
            }
            i += take;
            if (r->left >= 0 && (r->left -= (int64_t)take) == 0) {
                r->state = MUSE_TTS_RESP_DONE;
            }
            continue;
        }
        unsigned char c = data[i];
        switch (r->chunk) {
        case CH_SIZE:
            i++;
            if (hex(c) >= 0) {
                if (r->chunk_left >> 28) {
                    r->state = MUSE_TTS_RESP_BAD;   /* a chunk over 256 MB is no MP3 */
                    break;
                }
                r->chunk_left = r->chunk_left << 4 | (uint64_t)hex(c);
            } else if (c == ';' || c == ' ' || c == '\t') {
                r->chunk = CH_EXT;
            } else if (c == '\r') {
                r->chunk = CH_SIZE_LF;
            } else if (c == '\n') {
                r->chunk = r->chunk_left ? CH_DATA : CH_TRAILER;
                r->line_len = 0;
            } else {
                r->state = MUSE_TTS_RESP_BAD;
            }
            break;
        case CH_EXT:
        case CH_SIZE_LF:
            i++;
            if (c == '\n') {
                r->chunk = r->chunk_left ? CH_DATA : CH_TRAILER;
                r->line_len = 0;
            } else if (r->chunk == CH_SIZE_LF) {
                r->state = MUSE_TTS_RESP_BAD;
            }
            break;
        case CH_DATA: {
            size_t take = len - i;
            if ((uint64_t)take > r->chunk_left) {
                take = (size_t)r->chunk_left;
            }
            if (!sink(ctx, data + i, take)) {
                r->state = MUSE_TTS_RESP_BAD;
                return false;
            }
            i += take;
            r->chunk_left -= take;
            if (!r->chunk_left) {
                r->chunk = CH_DATA_CR;
            }
            break;
        }
        case CH_DATA_CR:
        case CH_DATA_LF:
            i++;
            if (c == '\n') {
                r->chunk = CH_SIZE;
            } else if (c == '\r' && r->chunk == CH_DATA_CR) {
                r->chunk = CH_DATA_LF;
            } else {
                r->state = MUSE_TTS_RESP_BAD;
            }
            break;
        case CH_TRAILER:
            i++;
            if (c == '\n') {
                if (!r->line_len) {
                    r->state = MUSE_TTS_RESP_DONE;
                }
                r->line_len = 0;
            } else if (c != '\r') {
                r->line_len++;
            }
            break;
        }
    }
    return r->state == MUSE_TTS_RESP_HEAD || r->state == MUSE_TTS_RESP_BODY;
}

void muse_tts_resp_eof(muse_tts_resp_t *r)
{
    if (r->state == MUSE_TTS_RESP_BODY && !r->chunked && r->left < 0) {
        r->state = MUSE_TTS_RESP_DONE;
    } else if (r->state != MUSE_TTS_RESP_DONE) {
        r->state = MUSE_TTS_RESP_BAD;
    }
}

/* ---- Errors ---- */

/* The string value of "key" in body, if it's a short identifier. */
static void json_code(const char *body, const char *key, char *out, size_t cap)
{
    const char *p = body;
    size_t kl = strlen(key);
    while ((p = strstr(p, key))) {
        p += kl;
        while (*p == ' ') {
            p++;
        }
        if (*p != ':') {
            continue;
        }
        p++;
        while (*p == ' ') {
            p++;
        }
        if (*p != '"') {
            continue;
        }
        p++;
        size_t n = 0;
        while (n + 1 < cap && (islower((unsigned char)p[n]) || isdigit((unsigned char)p[n]) || p[n] == '_')) {
            n++;
        }
        if (p[n] == '"' && n) {
            memcpy(out, p, n);
            out[n] = '\0';
            return;
        }
    }
}

muse_tts_err_t muse_tts_classify(int status, const char *body, char *code, size_t code_cap)
{
    if (code_cap) {
        code[0] = '\0';
        if (body) {
            json_code(body, "\"code\"", code, code_cap);
            if (!code[0]) {
                json_code(body, "\"status\"", code, code_cap);
            }
        }
    }
    if (status >= 200 && status < 300) {
        return MUSE_TTS_OK;
    }
    const char *c = code_cap ? code : "";
    if (status == 402 || strstr(c, "quota") || strstr(c, "credit") || strstr(c, "payment") ||
        !strcmp(c, "detected_unusual_activity")) {
        return MUSE_TTS_ERR_QUOTA;
    }
    if (status == 429) {
        return MUSE_TTS_ERR_RETRY;
    }
    if (status == 401 || status == 403 || status == 404 || status == 422) {
        return MUSE_TTS_ERR_CONFIG;
    }
    return MUSE_TTS_ERR_MESSAGE;
}

/* ---- Answers from the Muse app ---- */

/* FNV-1a; 0 stands for none. */
uint64_t muse_ro_hash(const char *id)
{
    uint64_t h = 0xcbf29ce484222325ULL;
    for (const unsigned char *p = (const unsigned char *)id; *p; p++) {
        h = (h ^ *p) * 0x100000001b3ULL;
    }
    return h ? h : 1;
}

static uint64_t id_hash(const char *id)
{
    return id && id[0] && strlen(id) < MUSE_RO_ID_MAX ? muse_ro_hash(id) : 0;
}

static bool in_ring(const uint64_t *ring, unsigned n, uint64_t id)
{
    for (unsigned i = 0; id && i < n; i++) {
        if (ring[i] == id) {
            return true;
        }
    }
    return false;
}

static void ring_add(uint64_t *ring, unsigned n, unsigned *next, uint64_t id)
{
    if (!id || in_ring(ring, n, id)) {
        return;
    }
    ring[*next % n] = id;
    *next = (*next + 1) % n;
}

void muse_ro_init(muse_ro_t *ro, char *texts)
{
    memset(ro, 0, sizeof(*ro));
    for (int i = 0; i < MUSE_RO_PENDING; i++) {
        ro->msgs[i].text = texts + i * MUSE_RO_TEXT_MAX;
    }
}

void muse_ro_restore(muse_ro_t *ro, const uint64_t *ids, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        ring_add(ro->handled, MUSE_RO_HANDLED, &ro->handled_next, ids[i]);
        ring_add(ro->spoken, MUSE_RO_SPOKEN, &ro->spoken_next, ids[i]);
    }
}

void muse_ro_subscribed(muse_ro_t *ro, int64_t now_us)
{
    for (int i = 0; i < MUSE_RO_PENDING; i++) {
        ro->msgs[i].used = false;
    }
    ro->subscribed_us = now_us;
    ro->last_line_us = 0;
    ro->burst = true;
}

void muse_ro_line(muse_ro_t *ro, int64_t now_us)
{
    if (ro->burst && ((ro->last_line_us && now_us - ro->last_line_us >= MUSE_RO_QUIET_US) ||
                      now_us - ro->subscribed_us >= MUSE_RO_BURST_MAX_US)) {
        ro->burst = false;
    }
    if (ro->burst) {
        ro->last_line_us = now_us;
    }
}

void muse_ro_own(muse_ro_t *ro, const char *id)
{
    ring_add(ro->own, MUSE_RO_OWN, &ro->own_next, id_hash(id));
}

void muse_ro_mute(muse_ro_t *ro, const char *id)
{
    ring_add(ro->muted, MUSE_RO_MUTED, &ro->muted_next, id_hash(id));
}

void muse_ro_main_session(muse_ro_t *ro, const char *session)
{
    if (session && strlen(session) < MUSE_RO_ID_MAX) {
        strcpy(ro->main_session, session);
    }
}

void muse_ro_handled(muse_ro_t *ro, const char *id)
{
    ring_add(ro->handled, MUSE_RO_HANDLED, &ro->handled_next, id_hash(id));
}

void muse_ro_spoke(muse_ro_t *ro, const char *id)
{
    uint64_t h = id_hash(id);
    if (h && !in_ring(ro->spoken, MUSE_RO_SPOKEN, h)) {
        ring_add(ro->spoken, MUSE_RO_SPOKEN, &ro->spoken_next, h);
        ro->spoken_changed = true;
    }
}

bool muse_ro_gadget(const char *device)
{
    return device && (!strncmp(device, "homelink-", 9) || !strncmp(device, "hatch-link:", 11));
}

bool muse_ro_voice_note(const char *text)
{
    return text && (!strncmp(text, "[Voice note]", 12) || strstr(text, "[file:audio/"));
}

static muse_ro_msg_t *find_or_add(muse_ro_t *ro, uint64_t id, int64_t now_us)
{
    muse_ro_msg_t *oldest = &ro->msgs[0];
    for (int i = 0; i < MUSE_RO_PENDING; i++) {
        muse_ro_msg_t *m = &ro->msgs[i];
        if (m->used && m->id == id) {
            return m;
        }
        if (!m->used || (oldest->used && m->at_us < oldest->at_us)) {
            oldest = m;
        }
    }
    char *text = oldest->text;
    memset(oldest, 0, sizeof(*oldest));
    oldest->text = text;
    oldest->text[0] = '\0';
    oldest->used = true;
    oldest->id = id;
    oldest->replay = ro->burst;
    oldest->at_us = now_us;
    return oldest;
}

/* Why a message isn't read out, NULL if nothing says so (yet). *late: it answers this gadget's own note. */
static const char *why_not(const muse_ro_t *ro, const muse_ro_msg_t *m, const muse_ro_event_t *ev, bool *late)
{
    *late = false;
    if (ev->thread || (ro->main_session[0] && ev->session && ev->session[0] && strcmp(ev->session, ro->main_session))) {
        return "another chat";
    }
    if (in_ring(ro->own, MUSE_RO_OWN, m->parent)) {
        *late = true;
        return NULL;
    }
    if (in_ring(ro->muted, MUSE_RO_MUTED, m->parent)) {
        return "answers a voice note or a stopped turn";
    }
    if (m->replay) {
        return "from before the connection";
    }
    if (m->gadget) {
        return "another gadget's turn";
    }
    return NULL;
}

void muse_ro_feed(muse_ro_t *ro, const muse_ro_event_t *ev, int64_t now_us, muse_ro_result_t *res)
{
    memset(res, 0, sizeof(*res));
    const char *e = ev->event ? ev->event : "";
    bool start = !strcmp(e, "delta.message_start"), append = !strcmp(e, "delta.text_append");
    bool done = !strcmp(e, "delta.message_done"), full = !strcmp(e, "message.assistant");
    bool user = !strcmp(e, "message.user") || (ev->role && !strcmp(ev->role, "user"));
    res->verdict = MUSE_RO_SKIP;
    if (!start && !append && !done && !full && !user) {
        res->why = "not a message";
        return;
    }
    uint64_t id = id_hash(ev->id);
    if (!id) {
        res->why = "no message ID";
        return;
    }
    if (user) {
        bool voice = muse_ro_voice_note(ev->text);
        if (voice || muse_ro_gadget(ev->device)) {
            ring_add(ro->muted, MUSE_RO_MUTED, &ro->muted_next, id);
        }
        res->verdict = append ? MUSE_RO_NONE : MUSE_RO_SKIP;
        res->why = voice ? "user message, a voice note" : "user message";
        return;
    }
    if (in_ring(ro->handled, MUSE_RO_HANDLED, id)) {
        res->verdict = append ? MUSE_RO_NONE : MUSE_RO_SKIP;
        res->why = "already handled";
        return;
    }
    muse_ro_msg_t *m = find_or_add(ro, id, now_us);
    m->at_us = now_us;
    if (!m->parent) {
        m->parent = id_hash(ev->parent);
    }
    m->gadget = m->gadget || muse_ro_gadget(ev->device);
    if (append) {
        if (ev->text && ev->text[0]) {
            m->len += strlen(ev->text);
            m->pieces++;
            size_t have = strlen(m->text);
            strncat(m->text, ev->text, MUSE_RO_TEXT_MAX - 1 - have);
        }
        res->verdict = MUSE_RO_NONE;
        return;
    }
    res->pieces = m->pieces;
    res->len = m->len;
    bool late;
    const char *why = why_not(ro, m, ev, &late);
    const char *text = ev->text && ev->text[0] ? ev->text : m->text;
    if (start || (full && !ev->ready) || !text[0]) {
        res->verdict = MUSE_RO_SEEN;
        res->why = start ? "started" : full && !ev->ready ? "not final yet" : "done, its text to follow";
        res->likely = !why;
        return;
    }
    res->len = ev->text && ev->text[0] ? strlen(ev->text) : m->len;
    res->why = why;
    res->verdict = why ? MUSE_RO_SKIP : late ? MUSE_RO_SPEAK_LATE : MUSE_RO_SPEAK;
    if (res->verdict != MUSE_RO_SKIP) {
        res->text = text;
    }
    /* Its own replies follow its fate: a late reply's are late, a muted one's muted. */
    if (late) {
        ring_add(ro->own, MUSE_RO_OWN, &ro->own_next, id);
    } else if (why && (in_ring(ro->muted, MUSE_RO_MUTED, m->parent) || m->gadget)) {
        ring_add(ro->muted, MUSE_RO_MUTED, &ro->muted_next, id);
    }
    ring_add(ro->handled, MUSE_RO_HANDLED, &ro->handled_next, id);
    m->used = false;
}
