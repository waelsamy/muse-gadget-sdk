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
    } else if (!strcmp(mode, "ro")) {
        /* One command per line, fields split by '|': SUB|ms, LINE|ms, OWN|id, MUTE|id, MAIN|session,
         * HANDLED|id, RESTORE|id, SPOKE|id, SPOKEN, or an event, a line at its time:
         * event|id|role|session|parent|device|text|ready|thread|ms. */
        static char texts[MUSE_RO_PENDING * MUSE_RO_TEXT_MAX];
        static muse_ro_t ro;
        muse_ro_init(&ro, texts);
        static const char *const verdicts[] = { "none", "seen", "speak", "late", "skip" };
        for (char *line = strtok(in, "\n"); line; line = strtok(NULL, "\n")) {
            char *f[10] = { 0 };
            int nf = 0;
            for (char *p = line; nf < 10; nf++) {
                f[nf] = p;
                char *bar = strchr(p, '|');
                if (!bar) { nf++; break; }
                *bar = '\0';
                p = bar + 1;
            }
            if (!strcmp(f[0], "SUB")) { muse_ro_subscribed(&ro, atoll(f[1]) * 1000); continue; }
            if (!strcmp(f[0], "LINE")) { muse_ro_line(&ro, atoll(f[1]) * 1000); continue; }
            if (!strcmp(f[0], "OWN")) { muse_ro_own(&ro, f[1]); continue; }
            if (!strcmp(f[0], "MUTE")) { muse_ro_mute(&ro, f[1]); continue; }
            if (!strcmp(f[0], "MAIN")) { muse_ro_main_session(&ro, f[1]); continue; }
            if (!strcmp(f[0], "HANDLED")) { muse_ro_handled(&ro, f[1]); continue; }
            if (!strcmp(f[0], "RESTORE")) { uint64_t h = muse_ro_hash(f[1]); muse_ro_restore(&ro, &h, 1); continue; }
            if (!strcmp(f[0], "SPOKE")) { muse_ro_spoke(&ro, f[1]); continue; }
            if (!strcmp(f[0], "SPOKEN")) {
                int n = 0;
                for (int i = 0; i < MUSE_RO_SPOKEN; i++) n += ro.spoken[i] != 0;
                printf("spoken|%d|%d\n", n, ro.spoken_changed);
                ro.spoken_changed = false;
                continue;
            }
            #define FIELD(i) (nf > (i) && f[i][0] ? f[i] : NULL)
            muse_ro_event_t ev = { .event = f[0], .id = FIELD(1), .role = FIELD(2), .session = FIELD(3),
                                   .parent = FIELD(4), .device = FIELD(5), .text = FIELD(6),
                                   .ready = !(nf > 7 && !strcmp(f[7], "0")), .thread = nf > 8 && !strcmp(f[8], "1") };
            int64_t t = nf > 9 ? atoll(f[9]) * 1000 : 100000000;
            muse_ro_line(&ro, t);
            muse_ro_result_t r;
            muse_ro_feed(&ro, &ev, t, &r);
            printf("%s|%s|%zu|%u|%s|%d\n", verdicts[r.verdict], r.why ? r.why : "", r.len, r.pieces,
                   r.text ? r.text : "", r.likely);
        }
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

    # ---- Answers from the Muse app ----

    def ro(self, *lines):
        """Rows of verdict, why, length, pieces, text, likely (texts here hold no '|')."""
        out = self.run_mode('\n'.join(lines) + '\n', 'ro')
        return [tuple(line.split('|')) for line in out.splitlines()]

    LIVE = 100000   # ms after subscribing: past the opening burst

    @classmethod
    def ev(cls, event, id='', role='', session='', parent='', device='', text='', ready=True, thread=False, ms=None):
        return '|'.join((event, id, role, session, parent, device, text, '1' if ready else '0',
                         '1' if thread else '0', str(cls.LIVE if ms is None else ms)))

    def test_streamed_answer_in_the_main_chat_is_spoken_once(self):
        ev = self.ev
        rows = self.ro('SUB|0',
                       ev('delta.message_start', 'a1', 'assistant', 'main'),
                       ev('delta.text_append', 'a1', text='Hello '),
                       ev('delta.text_append', 'a1', text='there.'),
                       ev('delta.message_done', 'a1'),
                       ev('message.assistant', 'a1', 'assistant', 'main', text='Hello there.'),
                       'SPOKEN', 'SPOKE|a1', 'SPOKEN', 'SPOKE|a1', 'SPOKEN')
        self.assertEqual(rows[0], ('seen', 'started', '0', '0', '', '1'))
        self.assertEqual(rows[1][0], 'none')
        self.assertEqual(rows[3], ('speak', '', '12', '2', 'Hello there.', '0'))
        self.assertEqual(rows[4][:2], ('skip', 'already handled'))
        self.assertEqual(rows[5], ('spoken', '0', '0'))   # only once the caller queues it
        self.assertEqual(rows[6], ('spoken', '1', '1'))   # its ID, to save
        self.assertEqual(rows[7], ('spoken', '1', '0'))

    def test_final_text_wins_and_partial_finals_wait(self):
        ev = self.ev
        rows = self.ro('SUB|0',
                       ev('message.assistant', 'b1', 'assistant', ready=False),
                       ev('delta.text_append', 'b1', text='partial text'),
                       ev('message.assistant', 'b1', 'assistant', text='Full answer.'))
        self.assertEqual(rows[0], ('seen', 'not final yet', '0', '0', '', '1'))
        self.assertEqual(rows[2][:5], ('speak', '', '12', '1', 'Full answer.'))
        rows = self.ro('SUB|0', ev('delta.message_done', 'c1'),
                       ev('message.assistant', 'c1', 'assistant', text='Text later.'))
        self.assertEqual(rows[0][:2], ('seen', 'done, its text to follow'))
        self.assertEqual(rows[1][0], 'speak')

    def test_user_messages_tool_events_and_missing_ids_are_skipped(self):
        ev = self.ev
        rows = self.ro('SUB|0',
                       ev('message.user', 'u1', 'user', text='What time is it?'),
                       ev('delta.message_start', 'u2', 'user'),
                       ev('delta.text_append', 'u2', 'user', text='typing'),
                       ev('agent.status', text='thinking'),
                       ev('tool.call', 't1', 'assistant'),
                       ev('message.assistant', '', 'assistant', text='No id.'),
                       ev('message.assistant', 'x' * 80, 'assistant', text='ID too long.'))
        self.assertEqual(rows[0][:2], ('skip', 'user message'))
        self.assertEqual(rows[1][:2], ('skip', 'user message'))
        self.assertEqual(rows[2][0], 'none')
        self.assertEqual(rows[3][:2], ('skip', 'not a message'))
        self.assertEqual(rows[4][:2], ('skip', 'not a message'))
        self.assertEqual(rows[5][:2], ('skip', 'no message ID'))
        self.assertEqual(rows[6][:2], ('skip', 'no message ID'))

    def test_side_chats_and_other_sessions_are_skipped(self):
        ev = self.ev
        rows = self.ro('SUB|0',
                       ev('message.assistant', 's1', 'assistant', 'side', text='Before the main chat is known.'),
                       ev('message.assistant', 's2', 'assistant', 'side', text='Thread.', thread=True),
                       'MAIN|main',
                       ev('message.assistant', 's3', 'assistant', 'side', text='Side chat.'),
                       ev('message.assistant', 's4', 'assistant', 'main', text='Main chat.'),
                       ev('message.assistant', 's5', 'assistant', text='No session given.'))
        self.assertEqual([r[0] for r in rows], ['speak', 'skip', 'skip', 'speak', 'speak'])
        self.assertEqual(rows[1][1], 'another chat')
        self.assertEqual(rows[2][1], 'another chat')

    def test_other_gadgets_turns_and_voice_notes_are_skipped(self):
        ev = self.ev
        rows = self.ro('SUB|0',
                       ev('message.user', 'u9', 'user', device='hatch-link:aa:bb', text='note'),
                       ev('message.assistant', 'g1', 'assistant', parent='u9', text='Answer to the other gadget.'),
                       ev('message.assistant', 'g2', 'assistant', device='homelink-123456', text='Tagged.'),
                       ev('message.assistant', 'g3', 'assistant', parent='g2', text='Its second message.'),
                       ev('message.user', 'v1', 'user', text='[Voice note]'),
                       ev('delta.message_start', 'g4', 'assistant', parent='v1'),
                       ev('message.assistant', 'g4', 'assistant', parent='v1', text='Answer to a voice note.'),
                       ev('message.user', 'v2', 'user', text='Turn on the lights [file:audio/wav voice_note.wav]'),
                       ev('message.assistant', 'g5', 'assistant', parent='v2', text='Done.'),
                       ev('message.assistant', 'g6', 'assistant', parent='g5', text='And more.'),
                       ev('message.user', 'u8', 'user', device='phone-1234', text='typed in the app'),
                       ev('message.assistant', 'g7', 'assistant', parent='u8', text='Answer to the app.'))
        voice = 'answers a voice note or a stopped turn'
        self.assertEqual(rows[1][:2], ('skip', voice))
        self.assertEqual([r[:2] for r in rows[2:4]], [('skip', "another gadget's turn"), ('skip', voice)])
        self.assertEqual(rows[4][:2], ('skip', 'user message, a voice note'))
        self.assertEqual(rows[5][:2] + rows[5][-1:], ('seen', 'started', '0'))   # not worth a connection
        self.assertEqual(rows[6][:2], ('skip', voice))
        self.assertEqual([r[:2] for r in rows[8:10]], [('skip', voice)] * 2)
        self.assertEqual(rows[11][0], 'speak')

    def test_replays_in_the_opening_burst_are_skipped_but_own_late_replies_are_not(self):
        ev = self.ev
        rows = self.ro('SUB|10000', 'LINE|10200',
                       ev('message.assistant', 'r1', 'assistant', text='Old answer.', ms=10500),
                       'OWN|note1',
                       ev('message.assistant', 'r2', 'assistant', parent='note1', text='Late reply.', ms=10600),
                       ev('message.assistant', 'r2b', 'assistant', parent='r2', text='Its second part.', ms=10700),
                       ev('delta.message_start', 'r3', 'assistant', ms=11900),
                       ev('delta.message_done', 'r3', text='Started in the burst.', ms=15000),
                       ev('message.assistant', 'r4', 'assistant', text='New answer.', ms=15100),
                       'HANDLED|r5',
                       ev('message.assistant', 'r5', 'assistant', parent='note1', text='Spoken in the turn.', ms=20000),
                       'RESTORE|r6',
                       ev('message.assistant', 'r6', 'assistant', text='Read before a restart.', ms=20100))
        self.assertEqual(rows[0][:2], ('skip', 'from before the connection'))
        self.assertEqual(rows[1][0], 'late')
        self.assertEqual(rows[2][0], 'late')
        self.assertEqual(rows[3][-1], '0')   # a replay isn't worth a connection
        self.assertEqual(rows[4][:2], ('skip', 'from before the connection'))   # the burst ended at its done
        self.assertEqual(rows[5][0], 'speak')
        self.assertEqual(rows[6][:2], ('skip', 'already handled'))
        self.assertEqual(rows[7][:2], ('skip', 'already handled'))

    def test_the_burst_starts_with_the_first_line_and_has_a_cap(self):
        ev = self.ev
        rows = self.ro('SUB|0', 'LINE|8000',
                       ev('message.assistant', 'b1', 'assistant', text='Replayed after a slow ack.', ms=9000))
        self.assertEqual(rows[0][:2], ('skip', 'from before the connection'))
        lines = ['SUB|0'] + [ev('agent.status', ms=t) for t in range(1000, 31000, 1000)]
        rows = self.ro(*lines, ev('message.assistant', 'b2', 'assistant', text='Live.', ms=31500))
        self.assertEqual(rows[-1][0], 'speak')   # status every second, but the burst ends at 30 s

    def test_replies_to_a_stopped_turn_are_skipped(self):
        ev = self.ev
        rows = self.ro('SUB|0', 'MUTE|note2', 'MUTE|first2',
                       ev('message.assistant', 's1', 'assistant', parent='note2', text='The rest of it.'),
                       ev('message.assistant', 's2', 'assistant', parent='first2', text='Second message.'),
                       ev('message.assistant', 's3', 'assistant', parent='s1', text='And its follow-up.'))
        self.assertEqual([r[:2] for r in rows], [('skip', 'answers a voice note or a stopped turn')] * 3)

    def test_long_streams_keep_the_whole_length_and_the_oldest_message_gives_way(self):
        ev = self.ev
        live = self.LIVE
        piece = 'x' * 300
        rows = self.ro('SUB|0', *[ev('delta.text_append', 'l1', text=piece, ms=live + 1)] * 5,
                       ev('delta.message_done', 'l1', ms=live + 4))
        verdict, _, length, pieces, text, _ = rows[-1]
        self.assertEqual((verdict, int(length), int(pieces), len(text)), ('speak', 1500, 5, 1023))
        # A third message pushes out the oldest; its partial text is never spoken.
        rows = self.ro('SUB|0', ev('delta.text_append', 'm1', text='one', ms=live + 1),
                       ev('delta.text_append', 'm2', text='two', ms=live + 2),
                       ev('delta.text_append', 'm3', text='three', ms=live + 3),
                       ev('delta.message_done', 'm1', ms=live + 4),
                       ev('delta.message_done', 'm3', ms=live + 5))
        self.assertEqual(rows[3][:2], ('seen', 'done, its text to follow'))
        self.assertEqual(rows[4][:2], ('speak', ''))
        self.assertEqual(rows[4][4], 'three')

    def test_handled_ids_go_back_a_thousand_messages(self):
        ev = self.ev
        lines = ['SUB|0'] + [ev('message.assistant', f'h{i}', 'assistant', text='x') for i in range(1000)]
        rows = self.ro(*lines, ev('message.assistant', 'h0', 'assistant', text='x'))
        self.assertEqual(rows[-1][:2], ('skip', 'already handled'))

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


class VoiceSay(unittest.TestCase):
    """voice.say is advertised to Muse and dispatched under the same option."""

    def test_advertised_and_dispatched_with_speech(self):
        noise = (ROOT / 'main/noise_control.cpp').read_text()
        start = noise.index('#if CONFIG_MUSE_TTS')
        block = noise[start:noise.index('#endif', start)]
        self.assertIn('add_command(commands, "voice.say"', block)
        self.assertIn('"text"', block)
        app = (ROOT / 'main/app.c').read_text()
        start = app.index('static cJSON *on_ws_command(')
        dispatch = app[start:app.index('unsupported command', start)]
        block = dispatch[dispatch.index('#if CONFIG_MUSE_TTS'):]
        self.assertIn('"voice.say"', block[:block.index('#endif')])
        handler = app[app.index('static cJSON *voice_say_command('):]
        handler = handler[:handler.index('\n}\n')]
        self.assertIn('muse_hatch_say(', handler)
        self.assertIn('command_error("missing_param"', handler)
        self.assertIn('if (!muse_settings_tts_vm())', handler)
        self.assertIn('command_error("rate_limited"', handler)

    def test_budget_allows_twenty_calls_and_five_thousand_characters_an_hour(self):
        app = (ROOT / 'main/app.c').read_text()
        budget = app[app.index('#define SAY_CALLS'):app.index('// voice.say: queued')]
        code = '#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n#include <stdio.h>\n#include <string.h>\n'
        code += budget + r'''
int main(int argc, char **argv) {
    (void)argc;
    int64_t t = 1000000, s = 1000000;
    int ok = 0;
    if (!strcmp(argv[1], "calls")) {
        for (int i = 0; i < 25; i++) ok += say_allowed(10, t, true);
        printf("%d %d %d %d\n", ok, say_allowed(10, t + 179 * s, false), say_allowed(10, t + 180 * s, false),
               say_allowed(10, t + 180 * s, false));
    } else {
        for (int i = 0; i < 9; i++) ok += say_allowed(600, t, true);
        printf("%d %d %d\n", ok, say_allowed(600, t + 287 * s, true), say_allowed(600, t + 288 * s, true));
    }
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / 'budget.c').write_text(code)
            cc = shlex.split(os.environ.get('CC', 'cc'))
            result = subprocess.run([*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', str(Path(tmp) / 'budget.c'),
                                     '-o', str(Path(tmp) / 'budget')], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            calls = subprocess.run([str(Path(tmp) / 'budget'), 'calls'], capture_output=True, text=True).stdout
            chars = subprocess.run([str(Path(tmp) / 'budget'), 'chars'], capture_output=True, text=True).stdout
        self.assertEqual(calls.split(), ['20', '0', '1', '1'])   # checking doesn't spend
        self.assertEqual(chars.split(), ['8', '0', '1'])   # 8 x 600 at once, 600 more after 288 s


if __name__ == '__main__':
    unittest.main()
