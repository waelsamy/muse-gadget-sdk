# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Setup commands (muse_ble.c run_command, shared by BLE and the serial console)
never log or echo a secret, including one in a mistyped command."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
SECRET = 'sk_0123456789abcdefSECRET'

HARNESS = r'''
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_compat.h"

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_INVALID_ARG 0x102
#define MUSE_SSID_MAX 32
#define MUSE_PASS_MAX 64
#define MUSE_MIC_GAIN_MAX 36
#define BLE_HS_CONN_HANDLE_NONE 0xffff
static char s_log[8192];
static void log_line(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    size_t n = strlen(s_log);
    vsnprintf(s_log + n, sizeof(s_log) - n, fmt, ap);
    va_end(ap);
    strlcat(s_log, "\n", sizeof(s_log));
}
#define ESP_LOGI(tag, ...) ((void)(tag), log_line(__VA_ARGS__))
static const char *TAG = "muse_ble";
static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_status_handle;
static char s_last[64];
struct os_mbuf { int unused; };
static struct os_mbuf *ble_hs_mbuf_from_flat(const void *p, size_t n) { (void)p; (void)n; return NULL; }
static int ble_gatts_notify_custom(uint16_t c, uint16_t h, struct os_mbuf *om) { (void)c; (void)h; (void)om; return 0; }
static void muse_state_poke(void) {}
static void muse_settings_set_wifi_on(bool on) { (void)on; }
static void muse_settings_set_wifi(const char *s, const char *p) { (void)s; (void)p; }
static void muse_wifi_forget(const char *s) { (void)s; }
static void muse_settings_set_hatch_host(const char *s) { (void)s; }
static void muse_settings_set_hatch_vm(const char *s) { (void)s; }
static esp_err_t muse_settings_set_hatch_token(const char *t, bool append) { (void)append; return strlen(t) > 1023 ? ESP_ERR_INVALID_SIZE : ESP_OK; }
static void muse_hatch_test(void) {}
static void muse_voice_request_loopback(void) {}
static void muse_settings_set_volume(int v) { (void)v; }
static void muse_settings_set_speaker_on(bool on) { (void)on; }
static void muse_settings_set_mic_gain(int v) { (void)v; }
static void muse_settings_set_brightness(int v) { (void)v; }
static void muse_settings_set_sleep_s(int v) { (void)v; }
EXTRA_STUBS
SLICE
int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        char *line = strdup(argv[i]);
        run_command(line);
        free(line);
        printf("last=%s\n", s_last);
    }
    fputs(s_log, stdout);
    return 0;
}
'''


def build_harness(out, extra_stubs=''):
    source = (MUSE / 'muse_ble.c').read_text()
    start = source.index('static bool parse_int(')
    end = source.index('void muse_ble_command(')
    code = HARNESS.replace('EXTRA_STUBS', extra_stubs).replace('SLICE', source[start:end])
    (out / 'setup.c').write_text(code)
    cc = shlex.split(os.environ.get('CC', 'cc'))
    binary = out / 'setup'
    result = subprocess.run([*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                             '-I', str(ROOT / 'tests'), str(out / 'setup.c'), '-o', str(binary)],
                            capture_output=True, text=True)
    if result.returncode:
        raise AssertionError(result.stdout + result.stderr)
    return binary


class SetupSecrets(unittest.TestCase):
    EXTRA_STUBS = ''

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.binary = build_harness(Path(cls.tmp.name), cls.EXTRA_STUBS)

    def run_lines(self, *lines):
        result = subprocess.run([str(self.binary), *lines], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout

    def test_secret_commands_log_only_their_length(self):
        out = self.run_lines(f'wifi.pass={SECRET}', f'hatch.token={SECRET}', f'hatch.token+={SECRET}')
        self.assertNotIn('SECRET', out)
        self.assertIn(f'cmd hatch.token ({len(SECRET)} bytes) -> ok', out)
        self.assertIn('last=wifi.pass: ok', out)

    def test_mistyped_secret_commands_show_neither_name_nor_value(self):
        out = self.run_lines(f'hatch.token {SECRET}', f'hatch.tokn={SECRET}', SECRET, f'wifi.pas={SECRET}')
        self.assertNotIn('SECRET', out)
        self.assertNotIn('tokn', out)
        self.assertEqual(out.count('last=unknown: error: unknown command or bad value'), 4)
        self.assertIn('cmd not recognised', out)

    def test_public_commands_log_only_accepted_values(self):
        out = self.run_lines('volume=40', 'hatch.vm=vm-1', 'volume=400', 'volume=+40', f'volume={SECRET}',
                             f'speaker={SECRET}', f'hatch.test={SECRET}', f'wifi.connect={SECRET}',
                             f'test.loopback={SECRET}')
        self.assertNotIn('SECRET', out)
        self.assertNotIn('400', out)
        self.assertEqual(out.count('cmd volume=40 -> ok'), 2)   # "+40" as read
        self.assertIn('cmd hatch.vm=vm-1 -> ok', out)
        self.assertIn('cmd volume (3 bytes) -> error: unknown command or bad value', out)
        self.assertIn(f'cmd hatch.test ({len(SECRET)} bytes) -> ok', out)
        self.assertIn(f'cmd wifi.connect ({len(SECRET)} bytes) -> error: send wifi.ssid first', out)
        self.assertIn('last=volume: error: unknown command or bad value', out)


class SpeechSetupSecrets(SetupSecrets):
    """The same with CONFIG_MUSE_TTS: the ElevenLabs key and voice ID are never shown."""

    EXTRA_STUBS = r'''
#define CONFIG_MUSE_TTS 1
static void muse_settings_set_tts_on(bool on) { (void)on; }
static void muse_settings_set_tts_app(bool on) { (void)on; }
static void muse_settings_set_tts_vm(bool on) { (void)on; }
static esp_err_t muse_settings_set_tts_key(const char *k) { return strchr(k, ' ') ? ESP_ERR_INVALID_ARG : ESP_OK; }
static esp_err_t muse_settings_set_tts_voice(const char *v) { return strchr(v, '_') ? ESP_ERR_INVALID_ARG : ESP_OK; }
static const char *muse_hatch_say(const char *t) { return strlen(t) > 20 ? "busy" : NULL; }
'''

    def test_key_and_voice_never_shown(self):
        out = self.run_lines(f'tts.key={SECRET}', 'tts.voice=PRIVATEvoice01', f'tts.key={SECRET} x',
                             f'tts.voice={SECRET}', f'tts.key {SECRET}', f'tts.ky={SECRET}', 'tts.voice PRIVATEvoice01',
                             f'tts={SECRET}', f'tts.app={SECRET}', 'tts.app=PRIVATEvoice01', f'tts.vm={SECRET}')
        self.assertNotIn('SECRET', out)
        self.assertNotIn('PRIVATEvoice01', out)
        self.assertIn(f'cmd tts.key ({len(SECRET)} bytes) -> ok', out)
        self.assertIn(f'cmd tts ({len(SECRET)} bytes) -> error: unknown command or bad value', out)
        self.assertIn('last=tts.key: error: not a key', out)
        self.assertIn('last=tts.voice: error: not a voice ID', out)
        self.assertIn('last=tts.app: error: unknown command or bad value', out)
        self.assertEqual(out.count('last=unknown: error: unknown command or bad value'), 3)

    def test_text_to_say_is_logged_by_length(self):
        out = self.run_lines('tts.say=Hello there', f'tts.say={SECRET} is long')
        self.assertNotIn('Hello', out)
        self.assertNotIn('SECRET', out)
        self.assertIn('cmd tts.say (11 bytes) -> ok', out)
        self.assertIn('last=tts.say: error: busy', out)

    def test_speech_switch_is_public(self):
        out = self.run_lines('tts=0', 'tts=2', 'tts.app=1', 'tts.vm=0')
        self.assertIn('cmd tts.app=1 -> ok', out)
        self.assertIn('cmd tts.vm=0 -> ok', out)
        self.assertIn('cmd tts=0 -> ok', out)
        self.assertIn('cmd tts (1 bytes) -> error: unknown command or bad value', out)


if __name__ == '__main__':
    unittest.main()
