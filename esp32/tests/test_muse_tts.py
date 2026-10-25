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
"""The ElevenLabs request and response without the network (muse_tts_proto.c):
the text spoken, the request, the streamed response and what errors mean."""
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
REST = 'The rest is in the Muse app.'

HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_tts_proto.h"

static char in[1 << 16];
static size_t in_len;

static void json_out(const char *s)
{
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') printf("\\%c", *p);
        else if (*p < 0x20) printf("\\u%04x", *p);
        else putchar(*p);
    }
    putchar('"');
}

static unsigned char body[1 << 16];
static size_t body_len;
static int stop_after = -1;

static bool sink(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    if (stop_after >= 0 && body_len + len > (size_t)stop_after) return false;
    memcpy(body + body_len, data, len);
    body_len += len;
    return true;
}

int main(int argc, char **argv)
{
    in_len = fread(in, 1, sizeof(in) - 1, stdin);
    in[in_len] = '\0';
    const char *mode = argv[1];
    if (!strcmp(mode, "speak")) {
        static char out[4096];
        size_t used;
        bool cut;
        size_t n = muse_tts_speakable(in, atoi(argv[3]), (size_t)atoi(argv[2]), out, (size_t)atoi(argv[4]), &used, &cut);
        printf("{\"out\":");
        json_out(out);
        printf(",\"len\":%zu,\"used\":%zu,\"cut\":%s}\n", n, used, cut ? "true" : "false");
    } else if (!strcmp(mode, "escape")) {
        static char out[4096];
        size_t n = muse_tts_json_escape(in, out, (size_t)atoi(argv[2]));
        printf("%zu ", n);
        fputs(n ? out : "", stdout);
    } else if (!strcmp(mode, "request")) {
        static char out[8192];
        size_t n = muse_tts_request(out, (size_t)atoi(argv[5]), argv[2], argv[3], argv[4], in);
        if (n) fwrite(out, 1, n, stdout);
        else fputs("NULL", stdout);
    } else if (!strcmp(mode, "resp")) {
        size_t step = (size_t)atoi(argv[2]);
        stop_after = argc > 3 ? atoi(argv[3]) : -1;
        muse_tts_resp_t r;
        muse_tts_resp_init(&r);
        size_t off = 0;
        bool more = true;
        while (more && off < in_len) {
            size_t n = in_len - off < step ? in_len - off : step;
            more = muse_tts_resp_feed(&r, (const uint8_t *)in + off, n, sink, NULL);
            off += n;
        }
        if (more) muse_tts_resp_eof(&r);
        static const char *const states[] = { "head", "body", "done", "bad" };
        printf("{\"status\":%d,\"audio\":%s,\"close\":%s,\"state\":\"%s\",\"body\":", r.status,
               r.audio ? "true" : "false", r.close ? "true" : "false", states[r.state]);
        body[body_len] = '\0';
        json_out((const char *)body);
        printf("}\n");
    } else if (!strcmp(mode, "classify")) {
        char code[32];
        muse_tts_err_t e = muse_tts_classify(atoi(argv[2]), in, code, sizeof(code));
        printf("%d %s\n", (int)e, code);
    }
    return 0;
}
'''


class TtsProto(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        (out / 'harness.c').write_text(HARNESS)
        cc = shlex.split(os.environ.get('CC', 'cc'))
        cls.binary = out / 'tts'
        result = subprocess.run([*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                                 '-I', str(MUSE), str(out / 'harness.c'), str(MUSE / 'muse_tts_proto.c'),
                                 '-o', str(cls.binary)], capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_mode(self, stdin, *args):
        data = stdin if isinstance(stdin, bytes) else stdin.encode()
        result = subprocess.run([str(self.binary), *map(str, args)], input=data, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors='replace'))
        self.assertEqual(result.stderr, b'')
        return result.stdout.decode()

    def speak(self, text, max_chars=600, more=False, cap=4096):
        return json.loads(self.run_mode(text, 'speak', max_chars, int(more), cap))

    # ---- Speakable text ----

    def test_markdown_links_urls_and_emoji_are_left_out(self):
        text = ('## Plan\n\n**Bold** and *italic* and `code` and ~~gone~~.\n'
                '- first item\n- second item\n'
                'See [the docs](https://example.com/docs) or https://example.com/x.\n'
                'Done \U0001F600 ✅ ⭐!')
        out = self.speak(text)
        self.assertEqual(out['out'], 'Plan. Bold and italic and code and gone. first item. second item. '
                                     'See the docs or. Done!')
        self.assertFalse(out['cut'])
        self.assertEqual(out['used'], len(text.encode()))

    def test_code_blocks_tables_and_snake_case(self):
        text = 'Run this:\n```python\nprint("hi")\n```\nThen check my_var.\n| a | b |\n|---|---|\n| 1 | 2 |'
        self.assertEqual(self.speak(text)['out'], 'Run this: Then check my_var. a b. 1 2')

    def test_long_reply_stops_at_a_sentence_and_says_the_rest_is_in_the_app(self):
        sentence = 'This sentence is exactly forty-four chars. '
        text = sentence * 30
        out = self.speak(text, max_chars=200)
        self.assertTrue(out['cut'])
        self.assertTrue(out['out'].endswith(' ' + REST))
        spoken = out['out'][:-len(REST) - 1]
        self.assertTrue(spoken.endswith('chars.'), spoken)
        self.assertLessEqual(len(spoken), 200)
        self.assertGreaterEqual(len(spoken), 200 // 2)
        # The captions stop where the speech does.
        self.assertEqual(text.encode()[:out['used']].decode().rstrip(), spoken)

    def test_long_reply_without_a_late_sentence_end_stops_at_a_word(self):
        text = 'Short. ' + 'word ' * 200
        out = self.speak(text, max_chars=100)
        self.assertTrue(out['cut'])
        spoken = out['out'][:-len(REST) - 1]
        self.assertTrue(spoken.endswith('word'), spoken)
        self.assertLessEqual(len(spoken), 100)
        self.assertEqual(text[:out['used']], spoken)

    def test_text_cut_off_upstream_counts_as_cut(self):
        text = 'Complete sentence here. And then an unfinish'
        out = self.speak(text, more=True)
        self.assertTrue(out['cut'])
        self.assertEqual(out['out'], 'Complete sentence here. ' + REST)
        self.assertEqual(out['used'], len('Complete sentence here.'))

    def test_truncated_utf8_and_controls_are_dropped(self):
        text = 'café ok'.encode() + b'\x01\x7f' + 'naïve '.encode() + 'é'.encode()[:1]
        out = json.loads(self.run_mode(text, 'speak', 600, 0, 4096))
        self.assertEqual(out['out'], 'café oknaïve')

    def test_cjk_sentence_end_and_small_buffers(self):
        text = '你好。' * 50
        out = self.speak(text, max_chars=30)
        self.assertTrue(out['out'].startswith('你好。'))
        self.assertTrue(out['cut'])
        for cap in (1, 2, 8, 40):
            res = self.speak('Hello there. ' * 10, cap=cap)
            self.assertLess(res['len'], cap)

    def test_empty_and_all_code(self):
        self.assertEqual(self.speak('')['out'], '')
        self.assertEqual(self.speak('```\nonly code\n```')['out'], '')

    # ---- Request ----

    def test_json_escape(self):
        self.assertEqual(self.run_mode('a"b\\c\nd\te\x01 é', 'escape', 100), '22 a\\"b\\\\c\\nd\\te\\u0001 é')
        self.assertEqual(self.run_mode('abc', 'escape', 3), '0 ')
        self.assertEqual(self.run_mode('abc', 'escape', 4), '3 abc')

    def test_request(self):
        req = self.run_mode('Hello \\"you\\"', 'request', 'VOICEid123', 'sk_test_key', 'eleven_flash_v2_5', 4096)
        head, body = req.split('\r\n\r\n', 1)
        lines = head.split('\r\n')
        self.assertEqual(lines[0], 'POST /v1/text-to-speech/VOICEid123/stream?output_format=mp3_22050_32 HTTP/1.1')
        self.assertIn('Host: api.elevenlabs.io', lines)
        self.assertIn('xi-api-key: sk_test_key', lines)
        self.assertIn('Content-Type: application/json', lines)
        self.assertIn(f'Content-Length: {len(body.encode())}', lines)
        self.assertEqual(json.loads(body), {'text': 'Hello "you"', 'model_id': 'eleven_flash_v2_5'})

    def test_request_refuses_what_a_path_or_header_cannot_carry(self):
        for voice, key, model in (('voice/../x', 'k', 'm'), ('v', 'key with space', 'm'), ('v', 'k\r\nX: y', 'm'),
                                  ('', 'k', 'm'), ('v', '', 'm'), ('v', 'k', 'model"x'), ('v' * 64, 'k', 'm')):
            self.assertEqual(self.run_mode('hi', 'request', voice, key, model, 4096), 'NULL', (voice, key, model))
        self.assertEqual(self.run_mode('hi', 'request', 'v', 'k', 'm', 40), 'NULL')

    # ---- Response ----

    def resp(self, raw, step=1, stop_after=None):
        args = ['resp', step] + ([stop_after] if stop_after is not None else [])
        return json.loads(self.run_mode(raw, *args))

    def test_chunked_audio_in_any_split(self):
        raw = (b'HTTP/1.1 200 OK\r\nContent-Type: audio/mpeg\r\nTransfer-Encoding: chunked\r\n'
               b'Connection: keep-alive\r\n\r\n'
               b'4\r\nID3\x03\r\na;ext=1\r\n0123456789\r\n0\r\nX-Trailer: 1\r\n\r\n')
        for step in (1, 2, 3, 7, len(raw)):
            out = self.resp(raw, step)
            self.assertEqual((out['status'], out['audio'], out['close'], out['state']), (200, True, False, 'done'), step)
            self.assertEqual(out['body'], 'ID3\u00030123456789')

    def test_content_length_and_read_to_close(self):
        out = self.resp(b'HTTP/1.1 200 OK\r\ncontent-type: Audio/MPEG\r\ncontent-length: 5\r\n\r\nabcdeEXTRA', 4)
        self.assertEqual((out['state'], out['body'], out['audio']), ('done', 'abcde', True))
        out = self.resp(b'HTTP/1.0 200 OK\r\nContent-Type: audio/mpeg\r\n\r\nabc', 2)
        self.assertEqual((out['state'], out['body'], out['close']), ('done', 'abc', True))

    def test_continue_then_error_json(self):
        raw = (b'HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 401 Unauthorized\r\nContent-Type: application/json\r\n'
               b'Content-Length: 20\r\n\r\n{"detail":"invalid"}')
        out = self.resp(raw, 5)
        self.assertEqual((out['status'], out['audio'], out['state']), (401, False, 'done'))
        self.assertEqual(out['body'], '{"detail":"invalid"}')

    def test_bad_and_cut_off_responses(self):
        self.assertEqual(self.resp(b'SMTP ready\r\n\r\n')['state'], 'bad')
        self.assertEqual(self.resp(b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n')['state'], 'bad')
        self.assertEqual(self.resp(b'HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc')['state'], 'bad')
        self.assertEqual(self.resp(b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nab')['state'], 'bad')
        self.assertEqual(self.resp(b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nfffffffff\r\n')['state'],
                         'bad')
        long_header = b'HTTP/1.1 200 OK\r\nX-Long: ' + b'a' * 1000 + b'\r\nContent-Length: 2\r\n\r\nok'
        self.assertEqual(self.resp(long_header, 64)['body'], 'ok')

    def test_sink_can_stop_the_body(self):
        raw = b'HTTP/1.1 200 OK\r\nContent-Type: audio/mpeg\r\nContent-Length: 10\r\n\r\n0123456789'
        out = self.resp(raw, 3, stop_after=4)
        self.assertEqual(out['state'], 'bad')

    # ---- Errors ----

    def classify(self, status, body=''):
        verdict, _, code = self.run_mode(body, 'classify', status).strip().partition(' ')
        return int(verdict), code

    def test_error_classes(self):
        OK, RETRY, MESSAGE, CONFIG, QUOTA = range(5)
        self.assertEqual(self.classify(200), (OK, ''))
        self.assertEqual(self.classify(401, '{"detail":{"status":"quota_exceeded","message":"x"}}'),
                         (QUOTA, 'quota_exceeded'))
        self.assertEqual(self.classify(401, '{"detail":{"type":"auth","code":"invalid_api_key","status":401}}'),
                         (CONFIG, 'invalid_api_key'))
        self.assertEqual(self.classify(402, '{}'), (QUOTA, ''))
        self.assertEqual(self.classify(404, '{"detail": {"status": "voice_not_found"}}'), (CONFIG, 'voice_not_found'))
        self.assertEqual(self.classify(422, '{"detail":[{"msg":"bad"}]}'), (CONFIG, ''))
        self.assertEqual(self.classify(429, '{"detail":{"status":"too_many_concurrent_requests"}}'),
                         (RETRY, 'too_many_concurrent_requests'))
        self.assertEqual(self.classify(503, '<html>'), (MESSAGE, ''))
        self.assertEqual(self.classify(400, '{"detail":{"code":"Not An Identifier"}}'), (MESSAGE, ''))


if __name__ == '__main__':
    unittest.main()
