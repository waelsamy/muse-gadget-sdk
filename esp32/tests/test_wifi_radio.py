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

"""The Waveshare ESP32-P4 panels' Wi-Fi access points: the strongest joined,
a weak one left for a much stronger one (main/wifi_radio.c, wifi_mgr.c), the
radio in the log and in >status, and every other board built as before."""

from __future__ import annotations

import os
import random
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_link_ble_lifecycle_contract import _function_body, _preprocess


ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / "main"
STATUS = "CONFIG_HOMEHUB_WIFI_RADIO_STATUS"
STRONGEST = "CONFIG_HOMEHUB_WIFI_STRONGEST_AP"
BOTH = (STATUS, STRONGEST)
P4_OVERLAYS = ("sdkconfig.muse-waveshare-p4-4b", "sdkconfig.muse-waveshare-p4-86")
# Macros that compile their own line number into the code: a line added above
# one changes the binary of every board that builds the file.
LINE_MACROS = re.compile(r"\b(ESP_ERROR_CHECK\w*|ESP_RETURN_ON_\w+|ESP_GOTO_ON_\w+|configASSERT|assert)\s*\(|__LINE__")
P4_BLOCK = re.compile(rf"^#\s*if .*\b({STATUS}|{STRONGEST})\b", re.M)


def siphash24(key: bytes, msg: bytes) -> int:
    """SipHash-2-4 (Aumasson and Bernstein), to check wifi_radio_tag()'s."""
    mask = (1 << 64) - 1

    def rotl(x: int, b: int) -> int:
        return ((x << b) | (x >> (64 - b))) & mask

    k0, k1 = int.from_bytes(key[:8], "little"), int.from_bytes(key[8:16], "little")
    v = [0x736F6D6570736575 ^ k0, 0x646F72616E646F6D ^ k1, 0x6C7967656E657261 ^ k0, 0x7465646279746573 ^ k1]

    def sip_round() -> None:
        v[0] = (v[0] + v[1]) & mask
        v[1] = rotl(v[1], 13) ^ v[0]
        v[0] = rotl(v[0], 32)
        v[2] = (v[2] + v[3]) & mask
        v[3] = rotl(v[3], 16) ^ v[2]
        v[0] = (v[0] + v[3]) & mask
        v[3] = rotl(v[3], 21) ^ v[0]
        v[2] = (v[2] + v[1]) & mask
        v[1] = rotl(v[1], 17) ^ v[2]
        v[2] = rotl(v[2], 32)

    whole = len(msg) - len(msg) % 8
    for i in range(0, whole, 8):
        m = int.from_bytes(msg[i:i + 8], "little")
        v[3] ^= m
        sip_round()
        sip_round()
        v[0] ^= m
    last = (len(msg) & 0xFF) << 56 | int.from_bytes(msg[whole:], "little")
    v[3] ^= last
    sip_round()
    sip_round()
    v[0] ^= last
    v[2] ^= 0xFF
    for _ in range(4):
        sip_round()
    return v[0] ^ v[1] ^ v[2] ^ v[3]


def kconfig_block(source: str, symbol: str) -> str:
    start = source.index(f"config {symbol}\n")
    following = re.search(r"\n\s*(config |choice|endchoice|menu|endmenu)", source[start + 1:])
    return source[start:start + 1 + following.start()] if following else source[start:]


class WifiRadioHarnessTest(unittest.TestCase):
    def test_choice_roam_and_lines(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        for opt in ("-O0", "-O2"):
            with self.subTest(opt=opt), tempfile.TemporaryDirectory() as tmp:
                binary = Path(tmp) / "wifi_radio"
                built = subprocess.run(
                    [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", opt,
                     "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                     "-I", str(MAIN), str(ROOT / "tests" / "wifi_radio_harness.c"),
                     str(MAIN / "wifi_radio.c"), "-o", str(binary)],
                    capture_output=True, text=True)
                self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                self.assertIn("looks a day: weak 27, ", ran.stdout)   # roam_day(), a day of readings
                self.assertIn("wifi_radio ok", ran.stdout)
                self.check_tags(binary)

    def check_tags(self, binary: Path) -> None:
        # wifi_radio_tag() is "#" and the low 16 bits of SipHash-2-4 of the
        # BSSID, for any key and BSSID, high bytes too.
        draw = random.Random(20261023)
        keys = [bytes(16), bytes([0xFF] * 16)] + [draw.randbytes(16) for _ in range(4)]
        bssids = [bytes(6), bytes([0xFF] * 6)] + [draw.randbytes(6) for _ in range(6)]
        for key in keys:
            ran = subprocess.run([str(binary), "tags", key.hex(), *(b.hex() for b in bssids)],
                                 capture_output=True, text=True, timeout=60)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            want = ["#%04x" % (siphash24(key, b) & 0xFFFF) for b in bssids]
            self.assertEqual(ran.stdout.split(), want, key.hex())

    def test_siphash_matches_its_reference(self) -> None:
        key = bytes(range(16))
        self.assertEqual(siphash24(key, b""), 0x726FDB47DD0E0E31)
        self.assertEqual(siphash24(key, bytes(range(1))), 0x74F839C593DC67FD)
        self.assertEqual(siphash24(key, bytes(range(6))), 0xCBC9466E58FEE3CE)
        self.assertEqual(siphash24(key, bytes(range(15))), 0xA129CA6149BE45E5)   # the paper's


class WifiRadioP4OnlyTest(unittest.TestCase):
    """Only the P4 panels build any of it: every other board's image stays
    byte for byte what it was."""

    def test_kconfig_needs_a_p4(self) -> None:
        kconfig = (MAIN / "Kconfig.projbuild").read_text()
        status = kconfig_block(kconfig, "HOMEHUB_WIFI_RADIO_STATUS")
        strongest = kconfig_block(kconfig, "HOMEHUB_WIFI_STRONGEST_AP")
        for block in (status, strongest):
            self.assertIn("depends on IDF_TARGET_ESP32P4\n", block)
        self.assertIn("default y\n", status)
        self.assertIn("default n\n", strongest)

    def test_only_the_p4_overlays_turn_on_the_choice(self) -> None:
        for path in sorted((ROOT / "devices").glob("sdkconfig.*")) + sorted(ROOT.glob("sdkconfig.defaults*")):
            text = path.read_text()
            with self.subTest(file=path.name):
                if path.name in P4_OVERLAYS:
                    self.assertIn(f"\n{STRONGEST}=y\n", text)
                    self.assertNotIn(STATUS, text)   # on with the target
                else:
                    self.assertNotIn("HOMEHUB_WIFI_RADIO_STATUS", text)
                    self.assertNotIn("HOMEHUB_WIFI_STRONGEST_AP", text)

    def test_cmake_builds_wifi_radio_only_with_an_option(self) -> None:
        cmake = (MAIN / "CMakeLists.txt").read_text()
        self.assertEqual(cmake.count('"wifi_radio.c"'), 1)
        self.assertRegex(cmake, rf'if\({STATUS} OR {STRONGEST}\)\n    list\(APPEND GADGET_SRCS "wifi_radio.c"\)\nendif\(\)')
        self.assertNotIn('"wifi_radio.c"', cmake[:cmake.index("set(GADGET_REQUIRES")])

    def test_p4_code_sits_below_every_line_numbered_macro(self) -> None:
        # The other boards compile these files too: a P4 block above a line
        # that compiles its own number (wifi_mgr_init()'s ESP_ERROR_CHECKs)
        # would move it.
        for name in ("wifi_mgr.c", "app.c", "muse_glue.c"):
            source = (MAIN / name).read_text()
            with self.subTest(file=name):
                first = P4_BLOCK.search(source)
                self.assertIsNotNone(first)
                below = source[first.start():]
                self.assertIsNone(LINE_MACROS.search(below), LINE_MACROS.search(below))
        wifi_mgr = (MAIN / "wifi_mgr.c").read_text()
        self.assertLess(wifi_mgr.rindex("ESP_ERROR_CHECK("), P4_BLOCK.search(wifi_mgr).start())

    def test_without_the_options_nothing_of_it_is_left(self) -> None:
        for name in ("wifi_mgr.c", "app.c", "muse_glue.c", "wifi_mgr.h"):
            code = _preprocess((MAIN / name).read_text(), "CONFIG_MUSE_ENABLED")
            with self.subTest(file=name):
                for word in ("wifi_radio", "roam", "@radio", "choose_ap_locked", "s_bssid_seen_us",
                             "scan_aps_locked", "ap_event_handler", "s_failed", "s_bssid_auth", "s_tag_key"):
                    self.assertNotIn(word, code)
        glue = _preprocess((MAIN / "muse_glue.c").read_text(), "CONFIG_MUSE_ENABLED")
        self.assertIn("muse_input_set_console_hook(sdk_token_console_command)", glue)
        app = _preprocess((MAIN / "app.c").read_text(), "CONFIG_MUSE_ENABLED")
        self.assertIn("n = join_scan(deadline, seen, channel, list->nets[0].ssid);", app)


class WifiRadioWiringTest(unittest.TestCase):
    def setUp(self) -> None:
        self.source = (MAIN / "wifi_mgr.c").read_text()   # its own macros unexpanded
        self.wifi_mgr = _preprocess(self.source, "CONFIG_MUSE_ENABLED", *BOTH)

    def test_each_association_is_logged_from_init(self) -> None:
        init = _function_body(self.wifi_mgr, "void wifi_mgr_init(void) {")
        self.assertIn("wifi_mgr_radio_start();", init)
        self.assertLess(init.rindex("ESP_ERROR_CHECK("), init.index("wifi_mgr_radio_start();"))
        start = _function_body(self.wifi_mgr, "void wifi_mgr_radio_start(void) {")
        self.assertIn("WIFI_EVENT_STA_CONNECTED", start)
        self.assertIn("WIFI_EVENT_STA_DISCONNECTED", start)
        handler = _function_body(self.wifi_mgr, "static void ap_event_handler(")
        connected = handler[handler.index("WIFI_EVENT_STA_CONNECTED"):]
        self.assertIn("esp_wifi_sta_get_ap_info(&ap)", connected)
        self.assertIn('"associated with %s ch%u (rssi %d)", wifi_radio_tag(tag, s_tag_key, ev->bssid)', connected)

    def test_connect_joins_the_strongest_from_a_fresh_scan(self) -> None:
        connect = _function_body(self.wifi_mgr, "bool wifi_mgr_connect(")
        self.assertIn("have_bssid = choose_ap_locked(ssid, password && password[0], &wc);", connect)
        self.assertNotIn("using cached BSSID", connect)
        self.assertLess(connect.index("xSemaphoreTake(s_scan_mutex, 0)"), connect.index("choose_ap_locked"))
        choose = _function_body(self.source, "static bool choose_ap_locked(")
        self.assertIn("now - s_bssid_seen_us[i] <= AP_FRESH_US", choose)
        self.assertIn("scan_aps_locked(ssid, password, aps)", choose)
        self.assertIn("wc->sta.bssid_set = true;", choose)
        note = _function_body(self.wifi_mgr, "static int note_aps(")
        self.assertIn("wifi_radio_strongest(aps, usable)", note)
        scan = _function_body(self.wifi_mgr, "int wifi_mgr_scan(")
        self.assertIn("s_bssid_seen_us[cached] = esp_timer_get_time();", scan)
        self.assertIn("if (target_ssid) note_aps(target_ssid, -1, recs, want, aps);", scan)

    def test_a_join_leaves_out_what_it_cant_join(self) -> None:
        # A stronger access point with the network's name that can't be
        # joined (another network's) would be pinned on every join and every
        # roam: one whose pinned join failed is left out for half an hour,
        # and one whose security the password doesn't fit always.
        connect = _function_body(self.wifi_mgr, "bool wifi_mgr_connect(")
        failed = connect[connect.index("if (!connected && have_bssid) {"):connect.index("done:")]
        self.assertIn("wifi_radio_failed_add(&s_failed, wc.sta.bssid, esp_timer_get_time());", failed)
        self.assertIn("s_bssid_cache_count = 0;", failed)
        choose = _function_body(self.wifi_mgr, "static bool choose_ap_locked(")
        fresh = choose[choose.index("bool fresh = "):choose.index("if (!fresh) {")]
        self.assertIn("&& wifi_radio_auth_fits(s_bssid_auth[i], password)", fresh)
        self.assertIn("&& !wifi_radio_failed_lately(&s_failed, s_bssid_cache[i].bssid, now);", fresh)
        note = _function_body(self.wifi_mgr, "static int note_aps(")
        self.assertIn("aps[n].authmode = (uint8_t)recs[i].authmode;", note)
        usable = note.index("int usable = wifi_radio_usable(aps, n, password, &s_failed, esp_timer_get_time());")
        self.assertLess(note.index('"%d access point%s: %s"'), usable)   # all of them in the log
        self.assertLess(usable, note.index("int best = wifi_radio_strongest(aps, usable);"))
        self.assertIn("return usable;", note)
        remember = _function_body(self.wifi_mgr, "static void remember_ap(")
        self.assertIn("s_bssid_auth[i] = ap->authmode;", remember)
        scan = _function_body(self.wifi_mgr, "int wifi_mgr_scan(")
        self.assertIn("s_bssid_auth[cached] = (uint8_t)recs[i].authmode;", scan)
        roam = _function_body(self.wifi_mgr, "bool wifi_mgr_roam(void) {")
        self.assertIn("n = scan_aps_locked(ssid, joined.authmode != WIFI_AUTH_OPEN, aps);", roam)
        self.assertIn(".authmode = (uint8_t)joined.authmode};", roam)   # the way back fits too
        self.assertRegex(self.wifi_mgr, r"_Static_assert\(WIFI_AUTH_OPEN == 0 && WIFI_AUTH_WEP == 1 && "
                                        r"WIFI_AUTH_WPA_PSK == 2 && WIFI_AUTH_WPA2_PSK == 3\s+&& "
                                        r"WIFI_AUTH_WPA_WPA2_PSK == 4 && WIFI_AUTH_WPA3_PSK == 6 && "
                                        r"WIFI_AUTH_WPA2_WPA3_PSK == 7\s+&& WIFI_AUTH_WAPI_PSK == 8,")
        for name in ("static int note_aps(", "static bool choose_ap_locked(", "static int scan_aps_locked("):
            self.assertIn("s_scan_mutex held", self.source[self.source.rindex("\n\n", 0, self.source.index(name)):
                                                             self.source.index(name)])

    def test_a_drop_reconnects_to_the_strongest(self) -> None:
        handler = _function_body(self.wifi_mgr, "static void ap_event_handler(")
        dropped = handler[handler.index("WIFI_EVENT_STA_DISCONNECTED"):]
        self.assertIn("!s_connecting && s_keep_connected\n        && atomic_exchange(&s_bssid_pinned, false)) {",
                      dropped)
        self.assertIn("wc.sta.bssid_set = false;", dropped)
        self.assertIn("wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;", dropped)
        self.assertIn("mbedtls_platform_zeroize(&wc, sizeof(wc));", dropped)
        self.assertNotIn("memset(", dropped)   # a dead store the compiler drops
        # Pinned once per join that names an access point: a drop reads the
        # config (the password, and ESP-Hosted's log of the name) once.
        connect = _function_body(self.wifi_mgr, "bool wifi_mgr_connect(")
        applied = connect.index("err = esp_wifi_set_config(WIFI_IF_STA, &wc);")
        pinned = connect.index("atomic_store(&s_bssid_pinned, wc.sta.bssid_set);")
        self.assertLess(connect.index('ESP_LOGE(TAG, "wifi set_config failed'), pinned)
        self.assertLess(applied, pinned)
        self.assertLess(pinned, connect.index("err = esp_wifi_connect();"))

    def test_the_join_probes_every_channel_only_for_a_weak_access_point(self) -> None:
        # Back on its saved channel a boot probes that channel alone (a
        # quarter of a second), as before; every channel (over a second)
        # only when the strongest one there is weak.
        app = _preprocess((MAIN / "app.c").read_text(), "CONFIG_MUSE_ENABLED", STRONGEST)
        join = _function_body(app, "static app_wifi_join_t join_saved_networks(")
        saved = join.index("n = join_scan(deadline, seen, channel, list->nets[0].ssid);")
        weak = join.index("if (n > 0 && seen[0].rssi < WIFI_RADIO_JOIN_STRONG_DBM) {")
        every = join.index("int all = join_scan(deadline, seen, 0, list->nets[0].ssid);")
        self.assertLess(saved, weak)
        self.assertLess(weak, every)
        self.assertIn("if (all > 0) n = all;", join[every:])
        self.assertLess(every, join.index("scanned = n >= 0;"))
        self.assertEqual(join.count("join_scan(deadline, seen, 0, list->nets[0].ssid)"), 1)
        self.assertIn("#define WIFI_RADIO_JOIN_STRONG_DBM (-65)\n", (MAIN / "wifi_radio.h").read_text())

    def test_the_heartbeat_roams_under_the_gate(self) -> None:
        # Between voice turns, and with the gate taken quietly: a busy gate
        # neither logs a warning every tick nor uses up the look, which only
        # wifi_mgr_roam() counts.
        app = _preprocess((MAIN / "app.c").read_text(), "CONFIG_MUSE_ENABLED", STRONGEST)
        run = _function_body(app, "void app_run(void) {")
        beat = run[run.index("while (1) {"):]
        self.assertIn("if (!voice_turn_active() && wifi_mgr_roam_due() && s_operation_gate\n"
                      "            && xSemaphoreTake(s_operation_gate, 0) == pdTRUE) {", beat)
        self.assertNotIn('"Wi-Fi roam"', beat)
        self.assertIn("if (wifi_mgr_roam()) persist_connected_wifi_channel();", beat)
        self.assertLess(beat.index("wifi_mgr_roam()"), beat.index("operation_gate_give();"))
        turn = _function_body(app, "static bool voice_turn_active(void) {")
        for mode in ("MUSE_MODE_LISTENING", "MUSE_MODE_THINKING", "MUSE_MODE_SPEAKING"):
            self.assertIn(f"mode == {mode}", turn)
        self.assertIn("muse_mode_t mode = muse_state_mode(NULL);", turn)
        due = _function_body(self.wifi_mgr, "bool wifi_mgr_roam_due(void) {")
        self.assertIn("wifi_radio_roam_due(&s_roam, ap.bssid, ap.rssi, esp_timer_get_time())", due)
        roam = _function_body(self.wifi_mgr, "bool wifi_mgr_roam(void) {")
        looked = roam.index("wifi_radio_roam_looked(&s_roam, esp_timer_get_time());")
        self.assertLess(roam.index("if (esp_wifi_sta_get_ap_info(&joined) != ESP_OK) return false;"), looked)
        self.assertLess(looked, roam.index("scan_aps_locked(ssid, joined.authmode != WIFI_AUTH_OPEN, aps)"))

    def test_a_roam_never_leaves_wifi_without_trying_back(self) -> None:
        roam = _function_body(self.source, "bool wifi_mgr_roam(void) {")
        tries = [m.start() for m in re.finditer(r"wifi_mgr_connect\(ssid, pass, ROAM_JOIN_MS\)", roam)]
        self.assertEqual(len(tries), 3)   # the stronger one, the one it left, any
        self.assertIn("remember_ap(ssid, &aps[pick])", roam[:tries[0]])
        self.assertIn("remember_ap(ssid, &left)", roam[tries[0]:tries[1]])
        self.assertIn("mbedtls_platform_zeroize(pass, sizeof(pass));", roam[tries[2]:])
        self.assertIn("wifi_radio_roam_pick(aps, n, joined.bssid, joined.rssi)", roam)

    def test_a_roam_reads_the_password_only_to_move(self) -> None:
        # A look that stays reads no config: the name comes from the access
        # point (from the config only for one that hides it), the password
        # once there's somewhere to move, wiped on every way out.
        roam = _function_body(self.source, "bool wifi_mgr_roam(void) {")
        self.assertNotIn("esp_wifi_get_config", roam)
        self.assertNotIn("memset(", roam)
        name = roam.index("memcpy(ssid, joined.ssid, strnlen((const char *)joined.ssid, sizeof(joined.ssid)));")
        self.assertIn("if (!ssid[0] && !sta_config_creds(ssid, NULL)) return false;", roam[name:])
        pick = roam.index("int pick = ")
        read = roam.index("if (!sta_config_creds(named, pass) || strcmp(named, ssid) != 0) {")
        self.assertLess(pick, read)
        self.assertEqual(roam.count("sta_config_creds("), 2)
        after = roam[read:]
        self.assertEqual(after.count("return"), 2)
        refused = after[:after.index("return false;")]
        self.assertIn("mbedtls_platform_zeroize(pass, sizeof(pass));", refused)
        self.assertLess(after.rindex("mbedtls_platform_zeroize(pass, sizeof(pass));"), after.rindex("return ok;"))
        creds = _function_body(self.source, "static bool sta_config_creds(char ssid[33], char pass[65]) {")
        self.assertIn("mbedtls_platform_zeroize(&wc, sizeof(wc));", creds)
        self.assertLess(creds.index("esp_wifi_get_config(WIFI_IF_STA, &wc)"), creds.index("mbedtls_platform_zeroize"))

    def test_status_prints_the_radio_before_muse(self) -> None:
        glue = _preprocess((MAIN / "muse_glue.c").read_text(), "CONFIG_MUSE_ENABLED", STATUS)
        hook = _function_body(glue, "static bool console_command(const char *line) {")
        self.assertIn('strcmp(line, "status") == 0', hook)
        self.assertIn('printf("@radio %s\\n", radio);', hook)
        status = hook[hook.index('strcmp(line, "status")'):hook.index("return sdk_token_console_command(line)")]
        self.assertIn("return false;", status)   # and on to Muse's own "@status"
        self.assertIn("muse_input_set_console_hook(console_command)",
                      _function_body(glue, "void muse_glue_start(void) {"))
        radio = _function_body(self.wifi_mgr, "int wifi_mgr_radio_json(char *out, size_t len) {")
        self.assertIn("esp_wifi_get_ps(&ps)", radio)
        self.assertIn("esp_wifi_sta_get_ap_info(&ap)", radio)

    def test_links_log_tags_each_bssid(self) -> None:
        # link.* lines go into the support log a bug report uploads: each
        # access point there is a tag (wifi_radio_tag(), a keyed hash under a
        # key drawn each boot), no part of its BSSID. Its last three octets,
        # with the maker's prefix guessed, make the whole, and two or more
        # whole BSSIDs place a home on a geolocation service's map. >status's
        # @radio line, on the console alone, has the joined one's whole.
        header = (MAIN / "wifi_radio.h").read_text()
        self.assertNotIn("WIFI_RADIO_LOG_BSSID", header)
        self.assertIn("#define WIFI_RADIO_TAG_KEY_LEN 16\n", header)
        for name in ("wifi_mgr.c", "app.c", "muse_glue.c"):
            self.assertNotIn("WIFI_RADIO_LOG_BSSID", (MAIN / name).read_text())
        for name in ("static int note_aps(", "static bool choose_ap_locked(", "static void ap_event_handler(",
                     "bool wifi_mgr_roam(void) {"):
            body = _function_body(self.wifi_mgr, name)
            with self.subTest(function=name):
                self.assertNotIn("%02x", body)
                self.assertNotIn("%02X", body)
                self.assertNotRegex(body, r"bssid\)?\[\d\]")
        logged = re.findall(r"wifi_radio_tag\(\w+, s_tag_key, ([\w>.-]+)\)", self.wifi_mgr)
        self.assertEqual(sorted(logged), ["ap->bssid", "ev->bssid", "joined.bssid", "left.bssid", "left.bssid", "to",
                                          "wc.sta.bssid"])
        texts = re.findall(r"wifi_radio_aps_text\(text, sizeof\(text\), ([^;]*)\)", self.wifi_mgr)
        self.assertEqual(texts, ["aps, n, s_tag_key)", "aps + usable, n - usable, s_tag_key)"])
        # The key: random, drawn before anything is logged.
        start = _function_body(self.wifi_mgr, "void wifi_mgr_radio_start(void) {")
        self.assertLess(start.index("esp_fill_random(s_tag_key, sizeof(s_tag_key));"),
                        start.index("esp_event_handler_instance_register("))
        self.assertEqual(self.wifi_mgr.count("s_tag_key[WIFI_RADIO_TAG_KEY_LEN]"), 1)
        self.assertEqual(self.wifi_mgr.count("esp_fill_random("), 1)
        radio = (MAIN / "wifi_radio.c").read_text()
        aps = _function_body(radio, "const char *wifi_radio_aps_text(")
        self.assertIn("wifi_radio_tag(tag, key, aps[i].bssid)", aps)
        self.assertIn("BSSID_ARGS(joined->bssid)", _function_body(radio, "int wifi_radio_json("))
        self.assertEqual(radio.count("BSSID_ARGS("), 2)   # its definition and the @radio line's

    def test_no_80211kv_on_the_c6(self) -> None:
        # ESP-Hosted 2.13.0's RPC carries rm/btm/mbo_enabled to the C6, but
        # the C6 image is built without CONFIG_ESP_WIFI_11KV_SUPPORT and
        # CONFIG_ESP_WIFI_MBO_SUPPORT, so its supplicant ignores them.
        for word in ("rm_enabled", "btm_enabled", "mbo_enabled", "ft_enabled"):
            self.assertNotIn(word, self.wifi_mgr)


if __name__ == "__main__":
    unittest.main()
