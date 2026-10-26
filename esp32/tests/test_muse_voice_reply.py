# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""The voice task's reply loop (hatch_reply in muse_voice.c) on a fake clock:
speech, and the reading time after it, count as activity, so the screen's
auto-sleep doesn't turn the captions off as soon as a reply nobody pressed
for (an app answer, voice.say) ends."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class VoiceReply(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = (ROOT / 'components/muse/muse_voice.c').read_text()
        start = source.index('static bool s_press_stopped_speech;')
        reply = source[start:source.index('\n#if CONFIG_MUSE_TTS\n/* Speaks what waits', start)]
        code = r'''
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_compat.h"
#include "muse_chat.h"
#include "muse_state.h"
#define MUSE_AUDIO_RATE 16000
#define MUSE_AUDIO_CHUNK 320
static void log_line(const char *fmt, ...) { (void)fmt; }
#define ESP_LOGI(tag, ...) ((void)(tag), log_line(__VA_ARGS__))
#define ESP_LOGW(tag, ...) ((void)(tag), log_line(__VA_ARGS__))
#define pdMS_TO_TICKS(ms) (ms)
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(3); } } while (0)
static const char *TAG = "t";
typedef enum { MUSE_PTT_DOWN, MUSE_PTT_UP } muse_ptt_t;
static int64_t clock_us = 1000 * 1000000LL;   /* the last press was long ago */
static int64_t first_poke_us, poked_us;
static int64_t esp_timer_get_time(void) { return clock_us; }
static void vTaskDelay(int ms) { clock_us += ms * 1000LL; }
void muse_state_poke(void) { if (!first_poke_us) first_poke_us = clock_us; poked_us = clock_us; }
void muse_state_set_mode(muse_mode_t mode) { (void)mode; }
void muse_state_set_caption(const char *fmt, ...) { (void)fmt; }
void muse_state_set_level(float level) { (void)level; }
static float muse_audio_level(const int16_t *pcm, size_t n) { (void)pcm; (void)n; return 0; }
static int muse_audio_write(const int16_t *pcm, size_t n) {
    (void)pcm;
    clock_us += (int64_t)n * 1000000 / MUSE_AUDIO_RATE;   /* the speaker takes it in real time */
    return 0;
}
static bool got_event(muse_ptt_t type) { (void)type; return false; }
static void go_idle(const char *caption) { (void)caption; }
void muse_hatch_turn_cancel(void) {}
bool muse_hatch_turn_caption(size_t played, char *out, size_t cap) { (void)played; (void)out; (void)cap; return false; }
/* The reply: its text at reply_at, then audio_left frames of speech from audio_at, done at done_at. */
static int64_t reply_at, audio_at, done_at;
static size_t audio_left;
muse_hatch_ev_t muse_hatch_turn_event(char *text, size_t cap) {
    if (reply_at && clock_us >= reply_at) {
        reply_at = 0;
        strlcpy(text, "Four.", cap);
        return MUSE_HATCH_EV_REPLY;
    }
    if (done_at && clock_us >= done_at) {
        done_at = 0;
        return MUSE_HATCH_EV_DONE;
    }
    return MUSE_HATCH_EV_NONE;
}
size_t muse_hatch_turn_read(int16_t *pcm, size_t frames, int wait_ms) {
    if (audio_left && clock_us >= audio_at) {
        size_t n = frames < audio_left ? frames : audio_left;
        memset(pcm, 0, n * sizeof(int16_t));
        audio_left -= n;
        return n;
    }
    clock_us += wait_ms * 1000LL;
    return 0;
}
''' + reply + r'''
int main(int argc, char **argv) {
    CHECK(argc == 2);
    int64_t t0 = clock_us;
    bool delivered;
    switch (atoi(argv[1])) {
    case 0:   /* spoken: 2 s of speech, done once it's all handed over */
        reply_at = t0 + 500000;
        audio_at = t0 + 1000000;
        audio_left = 2 * MUSE_AUDIO_RATE;
        done_at = t0 + 2900000;
        CHECK(!hatch_reply(&delivered, ""));
        CHECK(first_poke_us >= audio_at && first_poke_us < audio_at + 100000);   /* from the first audio */
        CHECK(clock_us >= audio_at + 2000000 && poked_us == clock_us);   /* and up to the end */
        break;
    case 1:   /* not spoken: the captions stay up a moment, and that counts too */
        reply_at = t0 + 500000;
        done_at = t0 + 1000000;
        CHECK(!hatch_reply(&delivered, ""));
        CHECK(clock_us >= t0 + 1000000 + 2500000 && poked_us == clock_us);
        break;
    default:
        return 2;
    }
    return 0;
}
'''
        (out / 'reply.c').write_text(code)
        cc = shlex.split(os.environ.get('CC', 'cc'))
        result = subprocess.run([*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                                 '-I', str(ROOT / 'tests'), '-I', str(ROOT / 'components/muse'),
                                 str(out / 'reply.c'), '-o', str(out / 'reply')],
                                capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'reply'

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_speech_keeps_the_screen_awake_until_it_ends(self):
        self.run_case(0)

    def test_captions_shown_without_speech_count_too(self):
        self.run_case(1)
