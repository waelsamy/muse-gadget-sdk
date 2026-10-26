# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""Exercise production PSRAM reply handlers with host-side event sinks."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
JSON = Path(os.environ.get(
    'CJSON_SOURCE_DIR', ROOT / 'managed_components/espressif__cjson/cJSON'
))


class ChatSession(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = (ROOT / 'components/muse/muse_chat_session.cpp').read_text()
        constants = source[source.index('#define MIC_RATE'):source.index('/* ---- Voice task')]
        types = source[source.index('enum phase_t'):source.index('/* 10 KB')]
        handlers = source[source.index('static int find_msg('):source.index('static void on_chat_ack(')]
        reset = source[source.index('static void turn_reset('):source.index('static void turn_begin(')]
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include "host_compat.h"
#include "cJSON.h"
#include "minimp3.h"
#include "muse_chat_priv.h"
#define ESP_LOGI(...) ((void)0)
''' + constants + types + r'''
static turn_t s_turn;
static char s_reply_shown[EV_TEXT];
static int64_t s_last_seq, s_marks[4];
static int captions, console_events;
enum mark_t { M_TEXT, M_DONE };
static void mark(mark_t) {}
static int64_t clock_us = 12345;
static int64_t now_us() { return clock_us; }
static void emit(muse_hatch_ev_t type, const char *) {
    if (type == MUSE_HATCH_EV_REPLY) captions++;
}
void muse_hatch_console(const char *, const char *, const char *, ...) { console_events++; }
void muse_hatch_tail_words(const char *text, char *out, size_t cap) { strlcpy(out, text, cap); }
bool muse_hatch_caption_at(const char *text, size_t, char *out, size_t cap) {
    strlcpy(out, text, cap); return text[0];
}
static void turn_finish() { s_turn.phase = P_IDLE; }
static void turn_fail(const char *) { turn_finish(); }
static bool s_connected, pong, broken;
static struct { int64_t last_rx_us; void *tls; } s_conn;
static int disconnects, pings;
static void disconnect(const char *) { disconnects++; s_connected = false; }
static bool ensure_connected() { s_connected = true; return true; }
static bool ws_send_ping(void *) { pings++; return true; }
static bool poll_socket() { if (pong) s_conn.last_rx_us = now_us(); return !broken; }
#define pdMS_TO_TICKS(ms) (ms)
static void vTaskDelay(int ms) { clock_us += ms * 1000; }
bool muse_hatch_configured() { return true; }
static void resampler_init(resampler_t *, int, int) {}
''' + reset + handlers + r'''
static void begin(bool typed = false) {
    assert(turn_start(s_turn.gen + 1, typed));
    s_turn.phase = P_WAIT_REPLY;
    s_turn.acked = true;
    strlcpy(s_turn.user_ids[0], "note", sizeof(s_turn.user_ids[0]));
    strlcpy(s_turn.user_ids[1], "parent", sizeof(s_turn.user_ids[1]));
    captions = console_events = 0;
}
static void event(const char *kind, const char *id, const char *parent = "", const char *text = "") {
    cJSON *root = cJSON_CreateObject(), *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "event");
    cJSON_AddStringToObject(root, "event", kind);
    cJSON_AddItemToObject(root, "payload", payload);
    cJSON_AddStringToObject(payload, "message_id", id);
    if (parent[0]) cJSON_AddStringToObject(payload, "reply_to_message_id", parent);
    cJSON_AddStringToObject(payload, "text", text);
    cJSON_AddStringToObject(payload, "display_text", text);
    on_event(root);
    cJSON_Delete(root);
}
static void rejected_deltas() {
    for (bool typed : {false, true}) {
        begin(typed);
        event("delta.message_start", "other", "elsewhere");
        event("delta.text_append", "other", "", "Wrong reply");
        event("delta.message_done", "other");
        event("message.assistant", "other", "", "Wrong final");
        assert(!s_turn.nmsgs && !captions && !console_events);
        assert(!s_turn.last_content_us && !s_turn.last_event_us);
        event("delta.message_start", "reply", "note");
        event("delta.text_append", "reply", "", "Our reply");
        event("delta.message_done", "reply");
        assert(s_turn.nmsgs == 1 && s_turn.msgs[0].done && s_turn.msgs[0].len == 9);
        assert(typed ? console_events == 2 : captions == 1);
        begin(typed);
        event("message.assistant", "other", "", "New turn");
        assert(s_turn.nmsgs == 1 && s_turn.msgs[0].done);
    }
}
static void valid_parents() {
    begin();
    event("message.assistant", "first", "note", "First");
    event("message.assistant", "second", "parent", "Second");
    event("message.assistant", "third", "first", "Third");
    event("message.assistant", "fourth", "", "Live");
    assert(s_turn.nmsgs == 4);
    for (int i = 0; i < s_turn.nmsgs; i++) assert(s_turn.msgs[i].done);
    cJSON *payload = cJSON_Parse("{\"parent_message_id\":\"elsewhere\"}");
    assert(bind_msg("fallback", payload) == -1);
    cJSON_Delete(payload);
    event("message.assistant", "fallback", "", "Wrong final");
    assert(s_turn.nmsgs == 4);
}
static void bounded_rejections() {
    begin();
    event("delta.message_start", "reply", "note");
    char id[20];
    for (int i = 0; i < 9; i++) { /* exceed the eight rejected IDs retained per turn */
        snprintf(id, sizeof(id), "other%d", i);
        event("delta.message_start", id, "elsewhere");
    }
    event("message.assistant", "other0", "", "Wrong final");
    event("message.assistant", id, "", "Overflow final");
    assert(s_turn.nmsgs == 1 && !captions && !console_events);
    event("delta.text_append", "reply", "", "Our reply");
    event("delta.message_done", "reply");
    event("message.assistant", "second", "note", "Second");
    assert(s_turn.nmsgs == 2 && s_turn.msgs[0].done && s_turn.msgs[1].done);
}
static void silent_connection() {
    s_connected = true;
    s_conn.last_rx_us = now_us() - SILENT_US;
    assert(turn_start(1, false) && !disconnects && !pings);   /* a pong due any moment */
    s_conn.last_rx_us = now_us() - SILENT_US - 1;
    pong = true;
    assert(turn_start(2, false) && !disconnects && pings == 1);   /* silent, but it answers a ping */
    s_conn.last_rx_us = now_us() - SILENT_US - 1;
    pong = false;
    int64_t t = now_us();
    assert(turn_start(3, false) && disconnects == 1 && s_connected);   /* no answer: connected afresh */
    assert(now_us() - t >= PROBE_US && now_us() - t < PROBE_US + 100000);
    s_conn.last_rx_us = now_us() - SILENT_US - 1;
    pong = broken = true;
    assert(turn_start(4, false) && disconnects == 2);   /* an answer, but the connection failed reading it */
}
int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: rejected_deltas(); break;
    case 1: valid_parents(); break;
    case 2: bounded_rejections(); break;
    case 3: silent_connection(); break;
    default: return 2;
    }
}
'''
        (out / 'session.cpp').write_text(code)
        flags = ['-Wall', '-Wextra', '-Werror', '-I', str(JSON),
                 '-I', str(ROOT / 'tests'), '-I', str(ROOT / 'components/muse'),
                 '-I', str(ROOT / 'components/minimp3/include')]
        commands = [
            [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', *flags,
             '-c', str(JSON / 'cJSON.c'), '-o', str(out / 'cjson.o')],
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', *flags,
             str(out / 'session.cpp'), str(out / 'cjson.o'), '-o', str(out / 'session')],
        ]
        for command in commands:
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'session'

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_rejected_deltas_do_not_emit_or_complete_voice_or_typed_replies(self):
        self.run_case(0)

    def test_ack_parent_reply_chain_and_parentless_messages_still_work(self):
        self.run_case(1)

    def test_rejection_capacity_preserves_correlation(self):
        self.run_case(2)

    def test_a_turn_pings_a_silent_connection_and_reconnects_if_it_doesnt_answer(self):
        self.run_case(3)


class ChatConnectRetry(unittest.TestCase):
    """ensure_connected(): a stale VM token is fetched again once, and a
    502-504 from the edge (the VM restarting) is tried again after 1, 2 and
    4 s."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = (ROOT / 'components/muse/muse_chat_session.cpp').read_text()
        connect = source[source.index('static bool ensure_connected(void)'):source.index('/* ---- Resampling ---- */')]
        code = r'''
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "host_compat.h"
#include "muse_chat_priv.h"
#define ESP_LOGW(...) ((void)0)
#define MUSE_HOST_MAX 63
#define pdMS_TO_TICKS(ms) (ms)
static const char *TAG = "t";
static bool s_connected, s_vm_direct;
static char s_host[MUSE_HOST_MAX + 1];
static struct { char vm_id[64]; } s_vm;
static int statuses[8], nstatus, calls, forgets, delays;
bool muse_hatch_configured() { return true; }
bool muse_wifi_connected() { return true; }
void muse_hatch_report(muse_hatch_state_t, const char *) {}
void muse_hatch_report_vm(const char *) {}
void muse_settings_hatch_host(char *out) { out[0] = '\0'; }
static bool resolve_vm(char *, size_t) { return true; }
static bool connect_once(char *err, size_t cap, int *status) {
    *status = calls < nstatus ? statuses[calls] : 0;
    calls++;
    snprintf(err, cap, "HTTP %d", *status);
    return *status == 101;
}
static void disconnect(const char *) {}
static void forget_vm() { forgets++; }
static void vTaskDelay(int ms) { delays += ms; }
''' + connect + r'''
int main(int argc, char **argv) {
    (void)TAG;
    for (int i = 1; i < argc; i++) statuses[nstatus++] = atoi(argv[i]);
    bool ok = ensure_connected();
    printf("%d %d %d %d\n", ok, calls, forgets, delays);
}
'''
        (out / 'connect.cpp').write_text(code)
        cxx = shlex.split(os.environ.get('CXX', 'c++'))
        result = subprocess.run([*cxx, '-std=gnu++17', '-Wall', '-Wextra', '-Werror',
                                 '-I', str(ROOT / 'tests'), '-I', str(ROOT / 'components/muse'),
                                 str(out / 'connect.cpp'), '-o', str(out / 'connect')],
                                capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'connect'

    def connect(self, *statuses):
        result = subprocess.run([str(self.binary), *map(str, statuses)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        ok, calls, forgets, delays = map(int, result.stdout.split())
        return bool(ok), calls, forgets, delays

    def test_edge_errors_are_tried_again_through_a_restart(self):
        for status in (502, 503, 504):
            self.assertEqual(self.connect(status, 101), (True, 2, 0, 1000))
            self.assertEqual(self.connect(status, status, 101), (True, 3, 0, 3000))
            self.assertEqual(self.connect(status, status, status, 101), (True, 4, 0, 7000))
            self.assertEqual(self.connect(status, status, status, status, 101), (False, 4, 0, 7000))

    def test_stale_token_and_edge_errors_each_get_their_tries(self):
        self.assertEqual(self.connect(401, 502, 101), (True, 3, 1, 1000))
        self.assertEqual(self.connect(401, 502, 503, 504, 101), (True, 5, 1, 7000))
        self.assertEqual(self.connect(403, 403), (False, 2, 1, 0))

    def test_other_failures_are_not_retried(self):
        self.assertEqual(self.connect(0), (False, 1, 0, 0))
        self.assertEqual(self.connect(500, 101), (False, 1, 0, 0))
        self.assertEqual(self.connect(101), (True, 1, 0, 0))


class ChatReconnectBackoff(unittest.TestCase):
    """drop_connection(): a connection that didn't last a minute (its
    subscription refused, say) waits longer each time, up to 2 min awake and
    10 min resting; one that lasted starts over at 5 s."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = (ROOT / 'components/muse/muse_chat_session.cpp').read_text()
        constants = source[source.index('#define MIC_RATE'):source.index('/* ---- Voice task')]
        types = source[source.index('enum phase_t'):source.index('/* 10 KB')]
        drop = source[source.index('/* The wait after a connect that failed'):source.index('static void handle(')]
        code = r'''
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "host_compat.h"
#include "minimp3.h"
#include "muse_chat_priv.h"
''' + constants + types + r'''
static turn_t s_turn;
static std::atomic<bool> s_resting{false};
static struct { int64_t since_us; } s_conn;
static int64_t s_auto_next_us, s_auto_backoff_us = AUTO_RETRY_MIN_US, clock_us = 1000000;
static int64_t now_us() { return clock_us; }
static void disconnect(const char *) {}
static void turn_fail(const char *) {}
void muse_hatch_report(muse_hatch_state_t, const char *) {}
''' + drop + r'''
int main(int argc, char **argv) {
    /* Each argument: how long a connection lasted, in seconds, "r" if resting. */
    for (int i = 1; i < argc; i++) {
        s_resting = strchr(argv[i], 'r') != nullptr;
        s_conn.since_us = clock_us;
        clock_us += atoll(argv[i]) * 1000000LL;
        drop_connection("test");
        printf("%lld ", (long long)((s_auto_next_us - clock_us) / 1000000));
    }
    printf("\n");
}
'''
        (out / 'backoff.cpp').write_text(code)
        cxx = shlex.split(os.environ.get('CXX', 'c++'))
        result = subprocess.run([*cxx, '-std=gnu++17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                                 '-I', str(ROOT / 'tests'), '-I', str(ROOT / 'components/muse'),
                                 '-I', str(ROOT / 'components/minimp3/include'),
                                 str(out / 'backoff.cpp'), '-o', str(out / 'backoff')],
                                capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'backoff'

    def waits(self, *lasted):
        result = subprocess.run([str(self.binary), *lasted], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        return [int(w) for w in result.stdout.split()]

    def test_connections_that_drop_at_once_back_off_further(self):
        self.assertEqual(self.waits(*['2'] * 7), [5, 10, 20, 40, 80, 120, 120])

    def test_resting_waits_up_to_ten_minutes(self):
        self.assertEqual(self.waits(*['2r'] * 9), [5, 10, 20, 40, 80, 160, 320, 600, 600])

    def test_a_connection_that_lasted_starts_over(self):
        self.assertEqual(self.waits('2', '2', '2', '60', '2', '600'), [5, 10, 20, 5, 5, 5])


class AppAnswers(unittest.TestCase):
    """Chat events outside a turn, or rejected by one, go to app_event(): the
    final answers are queued to be read aloud, and the log never holds their
    text (CONFIG_MUSE_TTS)."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = (ROOT / 'components/muse/muse_chat_session.cpp').read_text()
        constants = source[source.index('#define MIC_RATE'):source.index('/* ---- Voice task')]
        types = source[source.index('enum phase_t'):source.index('/* 10 KB')]
        handlers = source[source.index('static int find_msg('):source.index('static void on_chat_ack(')]
        code = r'''
#define CONFIG_MUSE_TTS 1
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "host_compat.h"
#include "cJSON.h"
#include "minimp3.h"
#include "muse_chat_priv.h"
#include "muse_tts_proto.h"
static std::string logs, queued;
static void log_line(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    logs += line;
    logs += "\n";
}
#define ESP_LOGI(tag, ...) ((void)(tag), log_line(__VA_ARGS__))
#define ESP_LOGD(tag, ...) ((void)(tag))
static const char *TAG = "t";
''' + constants + types + r'''
static turn_t s_turn;
static char s_reply_shown[EV_TEXT];
static int64_t s_last_seq, clock_us = 10000000;
static muse_ro_t s_ro;
static bool readout = true;
typedef int portMUX_TYPE;
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m))
typedef void *esp_timer_handle_t;
static portMUX_TYPE s_spoken_lock;
static uint64_t s_spoken_ids[MUSE_RO_SPOKEN];
static esp_timer_handle_t s_spoken_timer = &s_spoken_lock;
static bool s_sub_first, s_sub_other;
static struct { int64_t since_us; } s_conn = { 9000000 };   /* subscribed 1 s before the clock starts */
static int timer_starts;
static bool esp_timer_is_active(esp_timer_handle_t) { return false; }
static int esp_timer_start_once(esp_timer_handle_t, uint64_t) { timer_starts++; return 0; }
static void muse_settings_set_tts_spoken(const uint64_t *, size_t) {}
enum mark_t { M_TEXT, M_DONE };
static void mark(mark_t) {}
static int64_t now_us() { return clock_us; }
static void emit(muse_hatch_ev_t, const char *) {}
void muse_hatch_console(const char *, const char *, const char *, ...) {}
void muse_hatch_tail_words(const char *text, char *out, size_t cap) { strlcpy(out, text, cap); }
bool muse_hatch_caption_at(const char *text, size_t, char *out, size_t cap) { strlcpy(out, text, cap); return text[0]; }
static bool muse_settings_tts_on() { return true; }
static bool muse_settings_speaker_on() { return true; }
static int muse_settings_volume() { return 50; }
static bool readout_on() { return readout; }
static bool audible = true, tts_ready = true;
static bool speech_audible() { return audible; }
static bool muse_tts_ready() { return tts_ready; }
static int warms;
static void muse_tts_warm() { warms++; }
static bool speech_push(const char *tag, const char *src, const char *text, size_t len) {
    queued += std::string(tag) + ":" + src + ":" + text + ":" + std::to_string(len) + "\n";
    return true;
}
''' + handlers + r'''
static void feed(const char *json) {
    cJSON *j = cJSON_Parse(json);
    if (!j) { fprintf(stderr, "bad json %s\n", json); exit(2); }
    on_event(j);
    cJSON_Delete(j);
}
/* A typed turn's reply: queued to be spoken once the turn is over, unless the
 * message was sent quietly or the speech couldn't be heard. */
static void typed() {
    static char turn_texts[MAX_MSGS * TEXT_MAX];
    const struct { bool quiet, audible, ready; } cases[] = {
        { false, true, true }, { true, true, true }, { false, false, true }, { false, true, false },
    };
    for (const auto &c : cases) {
        s_turn = turn_t{};
        s_turn.texts = turn_texts;
        s_turn.tts_msg = -1;
        s_turn.phase = P_WAIT_REPLY;
        s_turn.text = true;
        s_turn.quiet = c.quiet;
        s_turn.acked = true;
        strlcpy(s_turn.user_ids[0], "typed-q", sizeof(s_turn.user_ids[0]));
        audible = c.audible;
        tts_ready = c.ready;
        feed("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"t-1\","
             "\"reply_to_message_id\":\"typed-q\",\"display_text\":\"Four.\"}}");
        queued += "|";
    }
    printf("%s", queued.c_str());
}
int main(int argc, char **argv) {
    static char texts[MUSE_RO_PENDING * MUSE_RO_TEXT_MAX];
    static char turn_texts[MAX_MSGS * TEXT_MAX];
    muse_ro_init(&s_ro, texts);
    muse_ro_subscribed(&s_ro, 0);
    if (argc > 1 && !strcmp(argv[1], "typed")) {
        typed();
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "lines")) {
        feed("{\"type\":\"event\",\"seq\":1,\"event\":\"agent.status\",\"payload\":{\"activity_code\":\"online\"}}");
        feed("{\"type\":\"event\",\"seq\":2,\"event\":\"agent.status\",\"payload\":{\"activity_code\":\"idle\"}}");
        feed("{\"type\":\"ping\",\"t\":1}");
        feed("{\"type\":\"ping\",\"t\":2}");
        printf("%s", logs.c_str());
        return 0;
    }
    s_turn.texts = turn_texts;
    s_turn.tts_msg = -1;
    readout = argc < 2 || strcmp(argv[1], "off");
    audible = argc < 2 || strcmp(argv[1], "mute");
    feed("{\"type\":\"subscribed\",\"session_id\":\"main-session-1\"}");
    feed("{\"type\":\"subscribed\",\"session_id\":\"main-session-1\"}");
    /* Right after subscribing: the history replayed. */
    clock_us += 500000;
    feed("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"m-old\",\"content\":\"SECRETWORD old\"}}");
    clock_us += MUSE_RO_QUIET_US;
    /* Outside a turn: an answer typed in the app, streamed. */
    feed("{\"type\":\"event\",\"seq\":1,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"m-0001\",\"role\":\"assistant\",\"session_id\":\"main-session-1\"}}");
    feed("{\"type\":\"event\",\"seq\":2,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"m-0001\",\"text\":\"SECRETWORD one. \"}}");
    feed("{\"type\":\"event\",\"seq\":3,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"m-0001\",\"display_text\":\"SECRETWORD one. Two.\"}}");
    feed("{\"type\":\"event\",\"seq\":4,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"m-0001\",\"content\":\"SECRETWORD one. Two.\"}}");
    feed("{\"type\":\"event\",\"seq\":5,\"event\":\"message.user\",\"payload\":{\"message_id\":\"u-1\",\"role\":\"user\",\"content\":\"SECRETWORD question\"}}");
    feed("{\"type\":\"event\",\"seq\":5,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"m-dup\",\"content\":\"SECRETWORD replayed seq\"}}");
    /* A voice turn: its own reply binds; someone else's is the app's. */
    s_turn.phase = P_WAIT_REPLY;
    s_turn.acked = true;
    strlcpy(s_turn.user_ids[0], "note", sizeof(s_turn.user_ids[0]));
    feed("{\"type\":\"event\",\"seq\":6,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"r-1\",\"reply_to_message_id\":\"note\",\"content\":\"SECRETWORD our reply\"}}");
    feed("{\"type\":\"event\",\"seq\":7,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"a-2\",\"reply_to_message_id\":\"typed\",\"content\":\"SECRETWORD app answer\"}}");
    feed("{\"type\":\"event\",\"seq\":8,\"event\":\"agent.status\",\"payload\":{\"activity_code\":\"thinking\"}}");
    printf("%d|%d|%d|%s", s_turn.nmsgs, warms, timer_starts, queued.c_str());
    printf("--\n%s", logs.c_str());
    return 0;
}
'''
        (out / 'app.cpp').write_text(code)
        flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-I', str(JSON),
                 '-I', str(ROOT / 'tests'), '-I', str(ROOT / 'components/muse'),
                 '-I', str(ROOT / 'components/minimp3/include')]
        commands = [
            [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', *flags,
             '-c', str(JSON / 'cJSON.c'), '-o', str(out / 'cjson.o')],
            [*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', *flags, '-include', str(ROOT / 'tests/host_compat.h'),
             '-c', str(ROOT / 'components/muse/muse_tts_proto.c'), '-o', str(out / 'proto.o')],
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', *flags,
             str(out / 'app.cpp'), str(out / 'cjson.o'), str(out / 'proto.o'), '-o', str(out / 'app')],
        ]
        for command in commands:
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'app'

    def run_app(self, *args):
        result = subprocess.run([str(self.binary), *args], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        head, _, logs = result.stdout.partition('--\n')
        nmsgs, warms, saves, queued = head.split('|', 3)
        self.warms, self.saves = int(warms), int(saves)
        return int(nmsgs), queued.splitlines(), logs

    def test_final_answers_outside_the_turn_are_queued_once(self):
        nmsgs, queued, logs = self.run_app()
        self.assertEqual(nmsgs, 1)   # the turn's own reply bound to the turn
        self.assertEqual(queued, ['app:m-0001:SECRETWORD one. Two.:20', 'app:a-2:SECRETWORD app answer:21'])
        # The first line, and the first that isn't an event: each once, by its key names.
        self.assertEqual(logs.count('subscription: first line after 1000 ms: subscribed  (keys type,session_id)'), 1)
        self.assertEqual(logs.count('subscription: '), 1)
        self.assertNotIn('main-session-1', logs)
        self.assertIn('app chat: message.assistant id=m-old role=- sess=- parent=- dev=- len=14 pieces=0 '
                      'keys=message_id,content: skipped, from before the connection', logs)
        self.assertIn('app chat: delta.message_start id=m-0001 role=assistant sess=~ession-1 parent=- '
                      'dev=- len=0 pieces=0 keys=message_id,role,session_id: started', logs)
        self.assertIn('app chat: delta.message_done id=m-0001 role=- sess=- parent=- dev=- len=20 pieces=1 '
                      'keys=message_id,display_text: speaking', logs)
        self.assertIn('skipped, already handled', logs)
        self.assertIn('skipped, user message', logs)
        self.assertNotIn('m-dup', logs)   # its seq was already seen
        self.assertNotIn('agent.status', logs)   # the turn's own status
        self.assertEqual(self.warms, 1)   # the answer's start opened the connection to ElevenLabs
        self.assertEqual(self.saves, 2)   # each answer read out has its ID saved

    def test_a_subscriptions_first_line_and_first_non_event_are_logged_once(self):
        result = subprocess.run([str(self.binary), 'lines'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout,
                         'subscription: first line after 1000 ms: event agent.status (keys type,seq,event,payload)\n'
                         'subscription: a line that isn\'t an event: ping (keys type,t)\n')

    def test_the_log_never_holds_message_text(self):
        for mode in ('on', 'off'):
            _, _, logs = self.run_app(mode)
            self.assertNotIn('SECRETWORD', logs)

    def test_read_app_answers_aloud_off_logs_but_queues_nothing(self):
        _, queued, logs = self.run_app('off')
        self.assertEqual(queued, [])
        self.assertEqual(self.warms, 0)
        self.assertIn('not read (read app answers aloud is off)', logs)

    def test_a_typed_turns_reply_is_queued_unless_quiet_or_it_could_not_be_heard(self):
        result = subprocess.run([str(self.binary), 'typed'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, 'typed:t-1:Four.:5\n||||')

    def test_answers_that_could_not_be_heard_are_not_queued(self):
        _, queued, logs = self.run_app('mute')
        self.assertEqual(queued, [])
        self.assertEqual(self.warms, 0)
        self.assertIn('not read (no key, voice or speaker)', logs)


class Speech(unittest.TestCase):
    """CONFIG_MUSE_TTS's speech path with ElevenLabs faked: a reply message
    spoken (cut at a sentence, captions too), the fallbacks to captions, and
    the queue that speaks text outside a turn."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = (ROOT / 'components/muse/muse_chat_session.cpp').read_text()

        def cut(start, end):
            a = source.index(start)
            return source[a:source.index(end, a)]

        constants = cut('#define MIC_RATE', '/* ---- Voice task')
        types = cut('enum phase_t', '/* 10 KB')
        state = cut('/* Text to speak outside a turn, oldest first. */', '\n#endif\n')
        speak = cut("#if CONFIG_MUSE_TTS\n/* Ends a message's captions", 'static void tts_data(')
        queue = cut('/* ---- Speech outside a turn ---- */', '/* ---- Inbound dispatch ---- */')
        code = r'''
#define CONFIG_MUSE_TTS 1
#define CONFIG_MUSE_TTS_MAX_CHARS 120
#define EXT_RAM_BSS_ATTR
#define pdMS_TO_TICKS(ms) (ms)
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "host_compat.h"
#include "minimp3.h"
#include "muse_chat_priv.h"
#include "muse_tts_proto.h"
static std::string logs;
__attribute__((format(printf, 1, 2))) static void log_line(const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    logs += line;
    logs += "\n";
}
#define ESP_LOGI(tag, ...) ((void)(tag), log_line(__VA_ARGS__))
#define ESP_LOGW(tag, ...) ((void)(tag), log_line(__VA_ARGS__))
static const char *TAG = "t";
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(3); } } while (0)
typedef enum { MUSE_TTS_RUNNING, MUSE_TTS_DONE, MUSE_TTS_FAILED } muse_tts_state_t;   /* muse_tts.h */
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
typedef void *esp_timer_handle_t;
''' + constants + types + r'''
enum mark_t { M_TTS, M_MP3 };
static void mark(mark_t) {}
static turn_t s_turn;
static int64_t clock_us = 1000000;
static int64_t now_us() { return clock_us; }
static bool speaker = true, ready = true, busy = false;
static int volume = 70, nudges, pokes, dones, done_gen, begins, cancels;
static std::string begun_text;
static uint32_t job_now;
static muse_tts_state_t tts_state = MUSE_TTS_RUNNING;
static std::string mp3_waiting;
bool muse_settings_tts_on() { return true; }
bool muse_settings_tts_app() { return true; }
size_t muse_settings_tts_key_len() { return ready ? 40 : 0; }
size_t muse_settings_tts_voice_len() { return ready ? 20 : 0; }
bool muse_settings_speaker_on() { return speaker; }
int muse_settings_volume() { return volume; }
bool muse_tts_ready() { return ready; }
bool muse_tts_begin(uint32_t job, const char *text) {
    if (busy) return false;
    begins++; job_now = job; begun_text = text; tts_state = MUSE_TTS_RUNNING; mp3_waiting.clear();
    return true;
}
size_t muse_tts_read(uint32_t job, uint8_t *out, size_t cap) {
    if (job != job_now) return 0;
    size_t n = mp3_waiting.size() < cap ? mp3_waiting.size() : cap;
    memcpy(out, mp3_waiting.data(), n);
    mp3_waiting.erase(0, n);
    return n;
}
muse_tts_state_t muse_tts_poll(uint32_t job) {
    if (job != job_now) return MUSE_TTS_FAILED;
    return tts_state != MUSE_TTS_RUNNING && !mp3_waiting.empty() ? MUSE_TTS_RUNNING : tts_state;
}
void muse_tts_cancel(uint32_t) { cancels++; }
void mp3dec_init(mp3dec_t *) {}
void muse_state_nudge() { nudges++; }
void muse_state_poke() { pokes++; }
void muse_hatch_tail_words(const char *text, char *out, size_t cap) { strlcpy(out, text, cap); }
static std::string console, typed;
void muse_hatch_console(const char *type, const char *text, const char *, ...) {
    console += std::string(type) + ":" + (text ? text : "") + "\n";
}
static void text_begin(const char *text, bool quiet) {
    typed += std::string(quiet ? "quiet:" : "") + text + "\n"; s_turn.phase = P_WAIT_REPLY;
}
static std::string shown;
static void show_reply_start(const msg_t &m) { shown = m.id; }
struct ev_t { muse_hatch_ev_t type; uint32_t gen; char text[EV_TEXT]; };
static int s_events;
static int xQueueSend(int, const ev_t *ev, int) { dones++; done_gen = ev->gen; return 1; }
static void turn_reset(uint32_t gen, bool text) {
    char *texts = s_turn.texts; uint8_t *mp3 = s_turn.mp3;
    s_turn = turn_t{}; s_turn.texts = texts; s_turn.mp3 = mp3; s_turn.gen = gen; s_turn.text = text;
    s_turn.tts_msg = -1; s_turn.start_us = now_us();
}
static void decode() {}
static void turn_done(bool) { dones++; s_turn.phase = P_IDLE; }
''' + state + '\n' + speak + '\n' + queue + r'''
static char texts[MAX_MSGS * TEXT_MAX], spoken[SPOKEN_CAP], speech[SPEECH_MAX * TEXT_MAX];
static uint8_t mp3[MP3_BUF];
static void setup() {
    s_turn = turn_t{};
    s_turn.texts = texts; s_turn.mp3 = mp3; s_turn.tts_msg = -1; s_turn.phase = P_WAIT_REPLY;
    s_spoken = spoken;
    for (int i = 0; i < SPEECH_MAX; i++) s_speech[i].text = speech + i * TEXT_MAX;
}
static int add_msg(const char *text, size_t len = 0) {
    int i = s_turn.nmsgs++;
    msg_t &m = s_turn.msgs[i];
    m = msg_t{};
    snprintf(m.id, sizeof(m.id), "m%d", i);
    strlcpy(texts + i * TEXT_MAX, text, TEXT_MAX);
    m.len = len ? len : strlen(text);
    m.done = true;
    m.tts = TTS_QUEUED;
    return i;
}
static void spoken_reply() {
    setup();
    add_msg("**Sure.** Here is the answer.");
    start_tts();
    CHECK(begins == 1 && begun_text == "Sure. Here is the answer.");
    CHECK(s_turn.tts_msg == 0 && !s_turn.silent && s_turn.msgs[0].tts == TTS_ACTIVE && shown == "m0");
    mp3_waiting = "ID3 frames";
    tts_pump();
    CHECK(s_turn.mp3_len == 10 && s_turn.tts_got && !s_turn.mp3_ended);
    tts_state = MUSE_TTS_DONE;
    mp3_waiting = "more";
    tts_pump();
    CHECK(s_turn.mp3_len == 14 && s_turn.mp3_ended);   /* the rest taken, then it's over */
    /* With the reply buffer full, the rest waits for room. */
    setup();
    add_msg("Hello there.");
    start_tts();
    s_turn.mp3_len = MP3_BUF - 2;
    mp3_waiting = "abcd";
    tts_state = MUSE_TTS_DONE;
    tts_pump();
    CHECK(s_turn.mp3_len == MP3_BUF && !s_turn.mp3_ended && mp3_waiting == "cd");
    s_turn.mp3_len = 0;
    tts_pump();
    CHECK(s_turn.mp3_len == 2 && s_turn.mp3_ended);
}
static void long_reply_is_cut_with_its_captions() {
    setup();
    std::string text;
    for (int i = 0; i < 8; i++) text += "This is sentence number " + std::to_string(i) + ". ";
    add_msg(text.c_str());
    start_tts();
    CHECK(begun_text.size() <= 120 + 30 && begun_text.find("The rest is in the Muse app.") != std::string::npos);
    std::string caption = texts;
    CHECK(caption.find("The rest is in the Muse app.") != std::string::npos);
    CHECK(caption.substr(0, caption.size() - 29) == begun_text.substr(0, begun_text.size() - 29));
    CHECK(s_turn.msgs[0].len == caption.size());
}
static void fallbacks() {
    /* Failed before any audio. */
    setup();
    add_msg("Hello there.");
    start_tts();
    tts_state = MUSE_TTS_FAILED;
    tts_pump();
    CHECK(s_turn.silent && !s_turn.tts_job && s_turn.msgs[0].pcm_frames == 12 * MIC_RATE / TEXT_CHARS_PER_S);
    /* Failed partway: what came plays. */
    setup();
    add_msg("Hello there.");
    start_tts();
    mp3_waiting = "abc";
    tts_pump();
    tts_state = MUSE_TTS_FAILED;
    tts_pump();
    CHECK(!s_turn.silent && s_turn.mp3_ended && s_turn.mp3_len == 3);
    /* No audio in 10 s. */
    setup();
    add_msg("Hello there.");
    start_tts();
    clock_us += TTS_FIRST_US + 1;
    int was = cancels;
    tts_pump();
    CHECK(cancels == was + 1 && s_turn.silent);
    /* Speaker off, volume 0, or not ready: shown at reading pace, nothing sent. */
    for (int k = 0; k < 3; k++) {
        setup();
        speaker = k != 0; volume = k == 1 ? 0 : 70; ready = k != 2;
        int b = begins;
        add_msg("Hello there.");
        start_tts();
        CHECK(begins == b && s_turn.silent && s_turn.msgs[0].tts == TTS_ACTIVE);
    }
    speaker = true; volume = 70; ready = true;
    /* Not spoken, a long reply's captions stop where speech would have, and it's paced by what's shown. */
    setup();
    speaker = false;
    std::string text;
    for (int i = 0; i < 8; i++) text += "This is sentence number " + std::to_string(i) + ". ";
    add_msg(text.c_str(), 4000);
    start_tts();
    std::string caption = texts;
    CHECK(caption.find("The rest is in the Muse app.") != std::string::npos && caption.size() <= 120 + 30);
    CHECK(s_turn.msgs[0].len == caption.size());
    CHECK(s_turn.msgs[0].pcm_frames == caption.size() * MIC_RATE / TEXT_CHARS_PER_S);
    setup();
    add_msg("```\nall code\n```", 3000);
    start_tts();
    CHECK(s_turn.silent && s_turn.msgs[0].len == strlen(texts));
    speaker = true;
    /* The last message's speech still stopping: wait up to a second, then show it. */
    setup();
    busy = true;
    add_msg("Hello there.");
    start_tts();
    CHECK(s_turn.msgs[0].tts == TTS_QUEUED && s_turn.tts_msg < 0);
    clock_us += TTS_BUSY_US / 2;
    start_tts();
    CHECK(s_turn.msgs[0].tts == TTS_QUEUED);
    clock_us += TTS_BUSY_US;
    start_tts();
    CHECK(s_turn.silent && s_turn.msgs[0].tts == TTS_ACTIVE);
    busy = false;
}
static void queue_outside_a_turn() {
    setup();
    s_turn.phase = P_IDLE;
    std::string longtext(1500, 'x');
    for (int i = 0; i < 5; i++) {
        bool ok = speech_push("app", "", i == 4 ? "dropped" : i == 3 ? longtext.c_str() : "Hello.", i == 3 ? 1500 : 6);
        CHECK(ok == (i < 4));
    }
    speech_flag();
    speech_flag();
    CHECK(s_speech_ready && nudges == 1 && pokes == 1);   /* about to speak: activity, once */
    /* A turn running: the voice task is told to come back later. */
    s_turn.phase = P_WAIT_REPLY;
    speech_flag();
    CHECK(!s_speech_ready);
    int d = dones;
    speak_begin(7);
    CHECK(dones == d + 1 && done_gen == 7 && s_speech_count == 4);
    s_turn.phase = P_IDLE;
    speak_begin(8);
    CHECK(s_turn.phase == P_SPEAK && s_turn.gen == 8 && s_turn.nmsgs == 1 && s_speech_count == 3);
    CHECK(!strncmp(s_turn.msgs[0].id, "app-", 4));
    /* Spoken one at a time, each taken from the queue once the last is said;
     * the turn ends once all are said and it has been quiet a moment. */
    for (int i = 0; i < 4; i++) {
        if (i) speech_pull();   /* speak_begin took the first */
        CHECK(s_turn.nmsgs == i + 1 && s_speech_count == 3 - i);
        if (i == 3) CHECK(s_turn.msgs[3].len == 1500 && strlen(texts + 3 * TEXT_MAX) == TEXT_MAX - 1);
        speak_step();
        CHECK(s_turn.nmsgs == i + 1 && s_turn.tts_msg == i);   /* no other taken while one is said */
        check_speak();
        CHECK(s_turn.phase == P_SPEAK);
        s_turn.msgs[i].tts = TTS_FINISHED;
        s_turn.tts_msg = -1;
        check_speak();
        CHECK(s_turn.phase == P_SPEAK);
    }
    clock_us += SPEAK_SETTLE_US + 1;
    d = dones;
    check_speak();
    CHECK(dones == d + 1 && s_turn.phase == P_IDLE);
    /* A press drops what waits. */
    speech_push("say", "", "One.", 4);
    speech_push("say", "", "Two.", 4);
    speech_drop("stopped by a press");
    CHECK(!s_speech_count);
}
static void typed_turn_waits_for_speech() {
    setup();
    s_turn.phase = P_IDLE;
    speech_push("app", "", "First answer.", 13);
    speech_push("app", "", "Second answer.", 14);
    speak_begin(9);
    speak_step();
    CHECK(s_turn.phase == P_SPEAK && s_turn.nmsgs == 1 && s_turn.tts_msg == 0 && s_speech_count == 1);
    /* A typed turn while the first is said: it waits, it isn't refused. */
    text_hold(strdup("What time is it?"), false);
    CHECK(s_text_held && console.empty() && typed.empty());
    /* The message being said ends: no other is taken, and once it's quiet the speaking turn ends. */
    s_turn.msgs[0].tts = TTS_FINISHED;
    s_turn.tts_msg = -1;
    speak_step();
    check_speak();
    CHECK(s_turn.nmsgs == 1 && s_speech_count == 1 && s_turn.phase == P_SPEAK);
    clock_us += SPEAK_SETTLE_US + 1;
    check_speak();
    CHECK(s_turn.phase == P_IDLE);
    /* Then the typed turn goes, ahead of the answer still waiting. */
    speech_flag();
    CHECK(!s_speech_ready);
    int d = dones;
    speak_begin(10);   /* the voice task asking: the typed turn comes first */
    CHECK(dones == d + 1 && done_gen == 10 && s_turn.phase == P_IDLE);
    text_resume();
    CHECK(typed == "What time is it?\n" && !s_text_held && s_turn.phase == P_WAIT_REPLY && console.empty());
    speech_flag();
    CHECK(!s_speech_ready);
    /* Once it's over, the rest is said. */
    s_turn.phase = P_IDLE;
    speech_flag();
    CHECK(s_speech_ready);
    speak_begin(11);
    CHECK(s_turn.phase == P_SPEAK && s_turn.nmsgs == 1 && !strcmp(texts, "Second answer.") && !s_speech_count);
    /* Not while the voice task speaks it: text_resume waits, a newer typed turn takes the
     * place of one waiting, chat.cancel or a press drops it, each told on the console. */
    text_hold(strdup("One"), false);
    text_resume();
    CHECK(typed == "What time is it?\n" && s_text_held);
    text_hold(strdup("Two"), true);
    CHECK(console == "error:INTERRUPTED\n" && !strcmp(s_text_held, "Two"));
    text_drop("CANCELLED");
    CHECK(console == "error:INTERRUPTED\nerror:CANCELLED\n" && !s_text_held);
    text_drop("INTERRUPTED");
    CHECK(console == "error:INTERRUPTED\nerror:CANCELLED\n");   /* nothing waited */
    /* A quiet one stays quiet once it goes. */
    text_hold(strdup("Three"), true);
    s_turn.phase = P_IDLE;
    text_resume();
    CHECK(typed == "What time is it?\nquiet:Three\n" && !s_text_held);
}
static void a_press_logs_what_it_drops() {
    setup();
    s_turn.phase = P_IDLE;
    speech_push("app", "~b65efded", "SECRETWORD first.", 17);
    speech_push("say", "", "SECRETWORD second.", 18);
    speech_push("late", "~d67cf228", "SECRETWORD third.", 17);
    speak_begin(5);
    speak_step();
    CHECK(s_turn.tts_msg == 0 && !strcmp(s_turn.msgs[0].id, "app-1 ~b65efded"));
    logs.clear();
    speech_drop("stopped by a press");
    CHECK(logs == "speech: stopped by a press: app-1 ~b65efded cut off (17 chars)\n"
                  "speech: stopped by a press: a waiting say message not said (18 chars)\n"
                  "speech: stopped by a press: a waiting late message ~d67cf228 not said (17 chars)\n");
    CHECK(!s_speech_count);
    /* Taken but not started yet: "not said"; one that was said isn't listed. */
    s_turn.phase = P_SPEAK;
    s_turn.msgs[0].tts = TTS_FINISHED;
    s_turn.msgs[1] = msg_t{};
    strlcpy(s_turn.msgs[1].id, "app-4", sizeof(s_turn.msgs[1].id));
    s_turn.msgs[1].len = 5;
    s_turn.msgs[1].tts = TTS_QUEUED;
    s_turn.nmsgs = 2;
    logs.clear();
    speech_drop("time cap");
    CHECK(logs == "speech: time cap: app-4 not said (5 chars)\n");
    CHECK(logs.find("SECRETWORD") == std::string::npos);
}
int main(int argc, char **argv) {
    CHECK(argc == 2);
    switch (atoi(argv[1])) {
    case 0: spoken_reply(); break;
    case 1: long_reply_is_cut_with_its_captions(); break;
    case 2: fallbacks(); break;
    case 3: queue_outside_a_turn(); break;
    case 4: typed_turn_waits_for_speech(); break;
    case 5: a_press_logs_what_it_drops(); break;
    default: return 2;
    }
}
'''
        (out / 'speech.cpp').write_text(code)
        flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
                 '-Wno-unused-variable', '-I', str(ROOT / 'tests'), '-I', str(ROOT / 'components/muse'),
                 '-I', str(ROOT / 'components/minimp3/include')]
        commands = [
            [*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', *flags, '-include', str(ROOT / 'tests/host_compat.h'),
             '-c', str(ROOT / 'components/muse/muse_tts_proto.c'), '-o', str(out / 'proto.o')],
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', *flags,
             str(out / 'speech.cpp'), str(out / 'proto.o'), '-o', str(out / 'speech')],
        ]
        for command in commands:
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'speech'

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_a_reply_is_spoken_and_its_mp3_drained(self):
        self.run_case(0)

    def test_a_long_reply_is_cut_at_a_sentence_and_so_are_its_captions(self):
        self.run_case(1)

    def test_speech_falls_back_to_captions(self):
        self.run_case(2)

    def test_text_outside_a_turn_waits_and_is_spoken_in_order(self):
        self.run_case(3)

    def test_a_typed_turn_during_speech_waits_for_the_message_being_said(self):
        self.run_case(4)

    def test_what_a_press_stops_from_being_said_is_logged_by_id_and_length(self):
        self.run_case(5)
