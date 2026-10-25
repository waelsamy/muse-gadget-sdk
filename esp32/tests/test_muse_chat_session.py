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
static int64_t now_us() { return 12345; }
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
static bool ensure_connected() { return true; }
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
int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: rejected_deltas(); break;
    case 1: valid_parents(); break;
    case 2: bounded_rejections(); break;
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


class ChatConnectRetry(unittest.TestCase):
    """ensure_connected(): a stale VM token is fetched again once, and a
    502-504 from the edge (the VM restarting) is tried again once."""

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

    def test_edge_errors_are_tried_again_once(self):
        for status in (502, 503, 504):
            self.assertEqual(self.connect(status, 101), (True, 2, 0, 1000))
            self.assertEqual(self.connect(status, status, 101), (False, 2, 0, 1000))

    def test_stale_token_and_edge_error_each_get_one_more_try(self):
        self.assertEqual(self.connect(401, 502, 101), (True, 3, 1, 1000))
        self.assertEqual(self.connect(403, 403), (False, 2, 1, 0))

    def test_other_failures_are_not_retried(self):
        self.assertEqual(self.connect(0), (False, 1, 0, 0))
        self.assertEqual(self.connect(500, 101), (False, 1, 0, 0))
        self.assertEqual(self.connect(101), (True, 1, 0, 0))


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
static const char *TAG = "t";
''' + constants + types + r'''
static turn_t s_turn;
static char s_reply_shown[EV_TEXT];
static int64_t s_last_seq, clock_us = 10000000;
static muse_ro_t s_ro;
static bool readout = true;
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
static int warms;
static void muse_tts_warm() { warms++; }
static bool speech_push(const char *tag, const char *text, size_t len) {
    queued += std::string(tag) + ":" + text + ":" + std::to_string(len) + "\n";
    return true;
}
''' + handlers + r'''
static void feed(const char *json) {
    cJSON *j = cJSON_Parse(json);
    if (!j) { fprintf(stderr, "bad json %s\n", json); exit(2); }
    on_event(j);
    cJSON_Delete(j);
}
int main(int argc, char **argv) {
    static char texts[MUSE_RO_PENDING * MUSE_RO_TEXT_MAX];
    static char turn_texts[MAX_MSGS * TEXT_MAX];
    muse_ro_init(&s_ro, texts);
    muse_ro_subscribed(&s_ro, 0);
    s_turn.texts = turn_texts;
    s_turn.tts_msg = -1;
    readout = argc < 2 || strcmp(argv[1], "off");
    feed("{\"type\":\"subscribed\",\"session_id\":\"main-session-1\"}");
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
    printf("%d|%d|%s", s_turn.nmsgs, warms, queued.c_str());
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
        nmsgs, warms, queued = head.split('|', 2)
        self.warms = int(warms)
        return int(nmsgs), queued.splitlines(), logs

    def test_final_answers_outside_the_turn_are_queued_once(self):
        nmsgs, queued, logs = self.run_app()
        self.assertEqual(nmsgs, 1)   # the turn's own reply bound to the turn
        self.assertEqual(queued, ['app:SECRETWORD one. Two.:20', 'app:SECRETWORD app answer:21'])
        self.assertIn('subscribed: type,session_id (session ~ession-1)', logs)
        self.assertIn('app chat: delta.message_start id=m-0001 role=assistant sess=~ession-1 parent=- '
                      'dev=- len=0 pieces=0: started', logs)
        self.assertIn('app chat: delta.message_done id=m-0001 role=- sess=- parent=- dev=- len=20 pieces=1: speaking', logs)
        self.assertIn('skipped, already handled', logs)
        self.assertIn('skipped, user message', logs)
        self.assertNotIn('m-dup', logs)   # its seq was already seen
        self.assertNotIn('agent.status', logs)   # the turn's own status
        self.assertEqual(self.warms, 1)   # the answer's start opened the connection to ElevenLabs

    def test_the_log_never_holds_message_text(self):
        for mode in ('on', 'off'):
            _, _, logs = self.run_app(mode)
            self.assertNotIn('SECRETWORD', logs)

    def test_read_app_answers_aloud_off_logs_but_queues_nothing(self):
        _, queued, logs = self.run_app('off')
        self.assertEqual(queued, [])
        self.assertEqual(self.warms, 0)
        self.assertIn('not read (read app answers aloud is off)', logs)
