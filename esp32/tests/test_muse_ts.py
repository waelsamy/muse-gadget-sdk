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

"""Tailscale on the 86 panel (components/muse_ts): its settings, setup commands
and status on the host, and the build rules that keep it, and the vendored
MicroLink, out of every other build."""

from __future__ import annotations

import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
TS = ROOT / "components" / "muse_ts"
MUSE = ROOT / "components" / "muse"
HOME = ROOT / "components" / "muse_home"
VENDOR = ROOT / "third_party" / "microlink"
ML = VENDOR / "components" / "microlink"
WG = ML / "components" / "wireguard_lwip" / "src"
FRAGMENT = ROOT / "devices" / "sdkconfig.muse-tailscale"
PINNED = "4856f01da173e5ee6011e0f84ff9d51afa807412"
# The vendored files Meta changed (third_party/microlink/README.md lists each).
PATCHED = {
    "components/microlink/include/microlink_internal.h",
    "components/microlink/src/microlink.c",
    "components/microlink/src/ml_coord.c",
    "components/microlink/src/ml_derp.c",
    "components/microlink/src/ml_net_io.c",
    "components/microlink/src/ml_wg_mgr.c",
    "components/microlink/components/wireguard_lwip/src/wireguardif.c",
    "components/microlink/components/wireguard_lwip/src/wireguard-platform.h",
    "components/microlink/components/wireguard_lwip/src/wireguard-platform-esp32.c",
}
# What the Tailscale fragment may set: the switch, lwIP's room for MicroLink,
# and MicroLink's sizes. Never a credential.
FRAGMENT_KEYS = {
    "CONFIG_MUSE_HOME_TAILSCALE": "y",
    "CONFIG_LWIP_MAX_SOCKETS": "16",
    "CONFIG_LWIP_TCPIP_TASK_STACK_SIZE": "4096",
    "CONFIG_ML_MAX_PEERS": "16",
    "CONFIG_ML_NVS_MAX_PEERS": "16",
    "CONFIG_ML_H2_BUFFER_SIZE_KB": "128",
    "CONFIG_ML_JSON_BUFFER_SIZE_KB": "128",
}
SEEDS = ("MUSE_HOME_TS_AUTHKEY", "MUSE_HOME_TS_HA", "MUSE_HOME_TS_HOSTNAME")


def kconfig_block(source: str, symbol: str) -> str:
    start = source.index(f"config {symbol}\n")
    following = re.search(r"\n\s*(config |choice|endchoice|menu|endmenu)", source[start + 1:])
    return source[start:start + 1 + following.start()] if following else source[start:]


def function_body(source: str, signature: str) -> str:
    """From signature to the first closing brace at the start of a line."""
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


def compiler() -> list[str]:
    cc = shlex.split(os.environ.get("CC", "cc"))
    if not cc or shutil.which(cc[0]) is None:
        raise unittest.SkipTest("C compiler not available")
    return cc


def without_comments(source: str) -> str:
    source = re.sub(r"/\*.*?\*/", "", source, flags=re.S)
    return re.sub(r"//[^\n]*", "", source)


def outside_tailscale_blocks(source: str) -> str:
    """The source with every #if CONFIG_MUSE_HOME_TAILSCALE ... #endif block
    taken out (those blocks hold no other #if)."""
    return re.sub(r"^#if CONFIG_MUSE_HOME_TAILSCALE\n.*?^#endif\n", "", source, flags=re.M | re.S)


class SetupCommands(unittest.TestCase):
    """ts_config.c against an in-memory NVS (tests/muse_ts_harness.c)."""

    @classmethod
    def setUpClass(cls):
        cc = compiler()
        cls.tmp = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.tmp.name) / "muse_ts_harness"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                        "-include", str(HERE / "host_compat.h"), f"-I{TS}", str(HERE / "muse_ts_harness.c"),
                        str(TS / "ts_config.c"), "-o", str(cls.binary)], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case: int) -> None:
        run = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr)

    def test_authkey_is_checked_saved_and_never_echoed(self):
        self.run_case(0)

    def test_home_assistant_address_is_a_tailnet_address_or_a_name(self):
        self.run_case(1)

    def test_name_up_down_status_and_unknown_commands(self):
        self.run_case(2)

    def test_forget_erases_the_namespace_and_keeps_the_seed_key_out(self):
        self.run_case(3)

    def test_stored_settings_win_over_seeds(self):
        self.run_case(4)

    def test_status_has_no_secrets_and_is_escaped(self):
        self.run_case(5)

    def test_a_joined_panel_needs_no_key_and_a_new_key_is_sent(self):
        self.run_case(6)

    def test_lwip_never_forwards_into_the_tailnet(self):
        self.run_case(7)

    def test_the_time_floor_stays_ahead(self):
        self.run_case(8)

    def test_home_assistant_opens_a_plain_tailnet_address_only_through_the_tunnel(self):
        self.run_case(9)

    def test_an_auth_key_under_any_command_is_a_secret(self):
        self.run_case(10)

    def test_nvs_keys_fit_and_live_in_ts(self):
        header = (TS / "ts_config.h").read_text()
        self.assertIn('#define TS_NVS_NS       "ts"', header)
        keys = dict(re.findall(r'#define (TS_KEY_\w+)\s+"([^"]+)"', header))
        self.assertEqual(set(keys.values()), {"authkey", "ha", "name", "en", "joined", "tfloor"})
        for name, key in keys.items():
            self.assertLessEqual(len(key), 15, name)
        # The node key muse_ts.c checks MicroLink saved: its namespace and key, as microlink.c has them.
        core = (ML / "src" / "microlink.c").read_text()
        self.assertIn('#define TS_ML_NVS_NS    "microlink"', header)
        self.assertIn('#define TS_ML_NODE_KEY  "wg_private"', header)
        self.assertIn('#define NVS_NAMESPACE       "microlink"', core)
        self.assertIn('#define NVS_KEY_WG_PRI      "wg_private"', core)


class SessionDecisions(unittest.TestCase):
    """muse_ts.c itself, one pass at a time (ts_step), against a fake clock, NVS, Wi-Fi and MicroLink
    (tests/muse_ts_session_harness.c, tests/muse_ts_fakes)."""

    @classmethod
    def setUpClass(cls):
        cc = compiler()
        cls.tmp = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.tmp.name) / "muse_ts_session_harness"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                        "-include", str(HERE / "host_compat.h"), f"-I{HERE / 'muse_ts_fakes'}", f"-I{TS}",
                        f"-I{TS / 'include'}", f"-I{ML / 'include'}", f"-I{WG}",
                        str(HERE / "muse_ts_session_harness.c"), str(TS / "ts_config.c"), "-o", str(cls.binary)],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case: int) -> None:
        run = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr[-3000:])

    def test_the_first_join_sends_the_key_once(self):
        self.run_case(0)

    def test_no_address_or_no_approval_isnt_joined(self):
        self.run_case(1)

    def test_a_refused_first_key_waits_for_a_new_one(self):
        self.run_case(2)

    def test_a_refused_node_key_turns_to_the_auth_key(self):
        self.run_case(3)

    def test_a_refused_node_key_without_a_key_waits(self):
        self.run_case(4)

    def test_a_joined_panel_switches_ways_more_slowly_each_time(self):
        self.run_case(5)

    def test_tasks_that_dont_end_hold_off_the_next_session(self):
        self.run_case(6)

    def test_forget_wipes_microlinks_keys_only_after_its_tasks(self):
        self.run_case(7)

    def test_an_unsaved_node_key_never_registers(self):
        self.run_case(8)

    def test_the_time_floor_is_kept_while_a_session_runs(self):
        self.run_case(9)

    def test_no_session_before_the_clock_is_set(self):
        self.run_case(10)

    def test_the_clock_is_the_home_pages(self):
        # One SNTP client and one time zone on the panel, the home pages' (components/muse_home/muse_home_clock.c):
        # muse_ts sets neither, and takes the clock as set by the Home header's own rule.
        for path in TS.rglob("*.[ch]"):
            with self.subTest(file=path.name):
                source = without_comments(path.read_text())
                self.assertNotRegex(source, r"sntp|setenv\(|tzset\(|settimeofday\(")
        self.assertFalse((TS / "muse_time.c").exists())
        clock = (HOME / "muse_home_clock.c").read_text()
        threshold = re.search(r"#define CLOCK_VALID_AFTER (\d+)", clock).group(1)
        self.assertIn(f"#define TS_CLOCK_SET_AFTER {threshold}\n", (TS / "ts_config.h").read_text())
        self.assertNotRegex((TS / "Kconfig").read_text(), r"SNTP_SERVER|_TZ\b")

    def test_home_assistants_url_and_its_listener(self):
        self.run_case(11)

    def test_home_assistants_url_needs_the_tunnel_up(self):
        self.run_case(12)

    def test_a_connected_session_reconnects_by_itself(self):
        self.run_case(13)

    def test_an_expired_node_key_says_so(self):
        self.run_case(14)

    def test_the_fakes_match_microlink(self):
        fake = (HERE / "muse_ts_fakes" / "microlink_internal.h").read_text()
        real = (ML / "include" / "microlink_internal.h").read_text()
        for name in ("ML_MAX_DERP_REGIONS", "ML_DISCO_TRUST_DURATION_MS"):
            with self.subTest(constant=name):
                value = re.search(rf"#define {name}\s+(\d+)", real).group(1)
                self.assertIn(f"#define {name} {value}\n", fake)
        for name in ("ML_EVT_WG_READY", "ML_EVT_SHUTDOWN_REQUEST"):
            with self.subTest(event=name):
                bit = re.search(rf"#define {name}\s+BIT(\d+)\n", real).group(1)
                self.assertIn(f"#define {name} (1 << {bit})\n", fake)
        idf = os.environ.get("IDF_PATH")
        if idf and Path(idf, "components/lwip/port/include/lwipopts.h").is_file():
            lwipopts = Path(idf, "components/lwip/port/include/lwipopts.h").read_text()
            name = re.search(r'#define TCPIP_THREAD_NAME\s+("\w+")', lwipopts).group(1)
            self.assertIn(f"#define TCPIP_THREAD_NAME {name}\n", (HERE / "muse_ts_fakes" / "ml_lwip_lock.h").read_text())
        enum = lambda text: re.findall(r"^\s*(ML_REG_\w+)", text, re.M)
        self.assertEqual(enum(fake), enum(real))
        self.assertEqual(enum(real)[0], "ML_REG_UNKNOWN")
        self.assertIn("ML_REG_UNKNOWN = 0,", real)
        for field in ("microlink_config_t config;", "EventGroupHandle_t events;", "uint32_t vpn_ip;",
                      "ml_derp_region_t derp_regions[ML_MAX_DERP_REGIONS];", "uint8_t derp_region_count;",
                      "uint16_t derp_home_region;", "volatile uint8_t muse_reg;", "uint16_t region_id;",
                      "char code[8];", "microlink_state_t state;"):
            with self.subTest(field=field):
                self.assertIn(field, real)


class HandshakeTimestamps(unittest.TestCase):
    """The vendored wireguard-lwip's timestamps with Muse's floor (wireguard-platform-esp32.c), on the host
    against a fake clock (tests/wg_time_harness.c)."""

    @classmethod
    def setUpClass(cls):
        cc = compiler()
        cls.tmp = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.tmp.name) / "wg_time_harness"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Dgettimeofday=fake_gettimeofday",
                        f"-I{HERE / 'muse_ts_fakes'}", f"-I{WG}", str(HERE / "wg_time_harness.c"),
                        str(WG / "wireguard-platform-esp32.c"), "-o", str(cls.binary)],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case: int) -> None:
        run = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr)

    def test_without_a_clock_or_a_floor_its_the_uptime(self):
        self.run_case(0)

    def test_the_floor_holds_after_a_restart_without_a_clock(self):
        self.run_case(1)

    def test_a_clock_stepped_back_never_takes_them_back(self):
        self.run_case(2)


class RouteGuard(unittest.TestCase):
    """lwIP's route guard for the tailnet (components/muse_ts/lwip/muse_ts_lwip_hooks.c), built as it's built
    into lwIP and asked as lwIP's ip4.c asks, against a fake netif list (tests/muse_ts_lwip_harness.c)."""

    @classmethod
    def setUpClass(cls):
        cc = compiler()
        cls.tmp = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.tmp.name) / "muse_ts_lwip_harness"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                        '-DESP_IDF_LWIP_HOOK_FILENAME="muse_ts_lwip_hooks.h"',
                        "-DLWIP_HOOK_IP4_ROUTE_SRC=ip4_route_src_hook",   # as lwipopts.h sets it
                        f"-I{HERE / 'muse_ts_fakes'}", f"-I{TS / 'lwip'}", str(HERE / "muse_ts_lwip_harness.c"),
                        str(TS / "lwip" / "muse_ts_lwip_hooks.c"), "-o", str(cls.binary)],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case: int) -> None:
        run = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr)

    def test_without_the_tunnel_the_tailnet_goes_nowhere(self):
        self.run_case(0)

    def test_with_the_tunnel_the_tailnet_goes_through_it(self):
        self.run_case(1)

    def test_a_tunnel_netif_that_isnt_up_carries_nothing(self):
        self.run_case(2)

    def test_a_network_on_100_64_10_gets_no_tailnet_packets(self):
        self.run_case(3)


class HomeAssistantHook(unittest.TestCase):
    """ha_port.c's Tailscale hook: its tailnet_kick() lifted out of ha_port.c as it is and run against Home
    Assistant's own statuses (tests/ha_tailnet_harness.c), and how ha_port.c wires it in."""

    @classmethod
    def setUpClass(cls):
        cc = compiler()
        cls.tmp = tempfile.TemporaryDirectory()
        cls.port = (HOME / "port" / "ha_port.c").read_text()
        kick = function_body(cls.port, "static void tailnet_kick(void)\n")
        lifted = cls.port[cls.port.index("static bool s_tailnet_kick;\n"):cls.port.index(kick) + len(kick)]
        (Path(cls.tmp.name) / "ha_tailnet_kick.inc").write_text(lifted)
        cls.binary = Path(cls.tmp.name) / "ha_tailnet_harness"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", '-DHA_TAILNET_SRC="ha_tailnet_kick.inc"',
                        f"-I{cls.tmp.name}", f"-I{HOME / 'src'}", str(HERE / "ha_tailnet_harness.c"),
                        "-o", str(cls.binary)], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case: int) -> None:
        run = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr)

    def test_only_an_offline_link_is_kicked_whatever_the_status(self):
        self.run_case(0)

    def test_an_attempt_under_way_is_waited_out(self):
        self.run_case(1)

    def test_the_way_going_away_leaves_the_backoff_alone(self):
        self.run_case(2)

    def test_ha_port_wires_it_in(self):
        port = self.port
        # EV_TAILNET sets the flag and tries; each pass of the task's loop tries again.
        case = re.search(r"    case EV_TAILNET:\n(.*?)        break;\n", port, re.S)
        self.assertIsNotNone(case)
        self.assertEqual(case.group(1), "        s_tailnet_kick = true;\n        tailnet_kick();\n")
        self.assertIn("            ha_tick();\n        }\n#if CONFIG_MUSE_HOME_TAILSCALE\n        tailnet_kick();\n#endif\n",
                      port)
        hooks = "".join(re.findall(r"^#if CONFIG_MUSE_HOME_TAILSCALE\n.*?^#endif\n", port, re.M | re.S))
        self.assertNotRegex(without_comments(hooks), r"ha_reconnect|ws_stop|ha_on_close")   # never a drop
        # Tailscale starts first: nothing in Home Assistant's start keeps it from starting.
        self.assertRegex(port, r"void ha_port_start\(void\)\n\{\n#if CONFIG_MUSE_HOME_TAILSCALE\n(?:    /\*[^\n]*\n)?"
                               r"    muse_ts_set_ha_listener\(on_tailnet, NULL\);\n    muse_ts_start\(\);\n#endif\n")
        # The transport opens a plain tailnet address only through the tunnel, before the client is touched.
        ws_open = function_body(port, "static int ws_open(void *ctx, const char *url)\n")
        self.assertRegex(ws_open, r"#if CONFIG_MUSE_HOME_TAILSCALE\n(?:    /\*[^\n]*\n)?    if \(!muse_ts_url_allowed\(url\)\) \{\n"
                                  r"        ESP_LOGW\([^;]*\);\n        return -1;\n    \}\n#endif\n")
        allowed = ws_open.index("muse_ts_url_allowed(url)")
        self.assertLess(ws_open.index("ws_stop();"), allowed)
        for call in ("esp_websocket_client_init(", "esp_websocket_client_set_uri(", "esp_websocket_client_start("):
            self.assertLess(allowed, ws_open.index(call), call)


# RFC 7541 Appendix B: the digits' Huffman codes.
HUFFMAN_DIGITS = {"0": "00000", "1": "00001", "2": "00010", "3": "011001", "4": "011010", "5": "011011",
                  "6": "011100", "7": "011101", "8": "011110", "9": "011111"}


def huffman(digits: str) -> bytes:
    bits = "".join(HUFFMAN_DIGITS[c] for c in digits)
    bits += "1" * (-len(bits) % 8)   # padding: the start of EOS
    return bytes(int(bits[i:i + 8], 2) for i in range(0, len(bits), 8))


def literal_status(status: str, first: int = 0x48, coded: bool | None = None) -> bytes:
    """:status as Go's hpack encoder writes one that isn't in the static table: a literal with :status's
    name (index 8, with incremental indexing unless first says otherwise), its value Huffman-coded when
    that's shorter, or as coded says."""
    code = huffman(status)
    if coded is None:
        coded = len(code) < len(status)
    value = bytes([0x80 | len(code)]) + code if coded else bytes([len(status)]) + status.encode()
    return bytes([first]) + value


class RegisterStatus(unittest.TestCase):
    """The RegisterResponse's :status (a Muse patch in the vendored ml_coord.c): muse_h2_status() lifted out
    as it is (tests/ml_h2_status_harness.c) and given header blocks HPACK-encoded here."""

    @classmethod
    def setUpClass(cls):
        cc = compiler()
        cls.tmp = tempfile.TemporaryDirectory()
        coord = (ML / "src" / "ml_coord.c").read_text()
        lifted = function_body(coord, "static int muse_hpack_int(") + function_body(coord, "static int muse_h2_status(")
        (Path(cls.tmp.name) / "ml_h2_status.inc").write_text(lifted)
        cls.binary = Path(cls.tmp.name) / "ml_h2_status_harness"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", '-DML_H2_STATUS_SRC="ml_h2_status.inc"',
                        f"-I{cls.tmp.name}", str(HERE / "ml_h2_status_harness.c"), "-o", str(cls.binary)],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def statuses(self, *blocks: bytes) -> list[int]:
        run = subprocess.run([str(self.binary), *(b.hex() for b in blocks)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr)
        return [int(line) for line in run.stdout.split()]

    def test_every_status_as_go_sends_it(self):
        codes = [str(s) for s in range(100, 600)]
        want = [int(c) for c in codes]
        self.assertEqual(self.statuses(*(literal_status(c) for c in codes)), want)
        for coded in (True, False):
            self.assertEqual(self.statuses(*(literal_status(c, coded=coded) for c in codes)), want)
        for first in (0x08, 0x18):   # without indexing, never indexed
            self.assertEqual(self.statuses(*(literal_status(c, first) for c in codes)), want)
        self.assertEqual(self.statuses(*(bytes([0x88 + i]) for i in range(7))), [200, 204, 206, 304, 400, 404, 500])
        # After dynamic table size updates (4096, 0), and whatever follows in the block.
        self.assertEqual(self.statuses(bytes([0x3F, 0xE1, 0x1F, 0x88]), bytes([0x20]) + literal_status("401"),
                                       literal_status("403") + bytes([0x5F, 0x10]) + b"application/json"),
                         [200, 401, 403])

    def test_what_isnt_a_status_is_not_known(self):
        blocks = [
            b"",
            bytes([0xBE]),                                          # the dynamic table
            bytes([0x87]),                                          # :scheme https
            bytes([0x8F]),                                          # accept-charset
            bytes([0x48]),                                          # cut off
            bytes([0x48, 0x03]) + b"40",
            bytes([0x48, 0x82, 0x68]),
            bytes([0x5F, 0x03]) + b"401",                           # content-type's name
            bytes([0x40, 0x07]) + b":status" + bytes([0x03]) + b"401",   # a new name: not read
            literal_status("40"),
            literal_status("4011"),
            bytes([0x48, 0x03]) + b"4a1",
            bytes([0x48, 0x82, 0x10, 0x02]),                        # "201" with a 0 in its padding
            bytes([0x48, 0x82]) + huffman("01"),
            bytes([0x48, 0x83]) + huffman("40") + b"\xff",          # a byte of padding too many
            bytes([0x3F]),                                          # a size update cut off
            bytes([0xFF] * 6),                                      # an index too big to read
        ]
        self.assertEqual(self.statuses(*blocks), [0] * len(blocks))


class KconfigRules(unittest.TestCase):
    def setUp(self):
        self.kconfig = (TS / "Kconfig").read_text()

    def test_only_the_86_panel_has_the_menu(self):
        menu = self.kconfig[self.kconfig.index("menu "):]
        self.assertTrue(menu.split("\n", 2)[1].strip() == "depends on MUSE_BOARD_WAVESHARE_P4_86")
        self.assertEqual(self.kconfig.count("\nmenu "), 1)

    def test_off_by_default_and_selects_what_microlink_needs(self):
        block = kconfig_block(self.kconfig, "MUSE_HOME_TAILSCALE")
        self.assertIn("default n", block)
        self.assertIn("depends on MUSE_HOME_HA", block)   # ha_port_start() starts it
        selects = set(re.findall(r"^\s*select (\w+)", block, re.M))
        self.assertEqual(selects, {"MBEDTLS_CHACHA20_C", "MBEDTLS_CHACHAPOLY_C", "ESP_NETIF_BRIDGE_EN"})

    def test_seeds_default_empty_and_stay_out_of_tracked_overlays(self):
        for seed in SEEDS:
            block = kconfig_block(self.kconfig, seed)
            self.assertIn('default ""', block)
            self.assertIn("depends on MUSE_HOME_TAILSCALE", block)
        for overlay in (ROOT / "devices").glob("sdkconfig*"):
            text = overlay.read_text()
            for seed in SEEDS:
                self.assertNotIn(seed, text, overlay.name)
            self.assertNotIn("tskey-", text, overlay.name)
            self.assertNotIn("ML_TAILSCALE_AUTH_KEY", text, overlay.name)

    def test_the_fragment_holds_only_its_own_keys(self):
        values = {}
        for line in FRAGMENT.read_text().splitlines():
            if line.startswith("CONFIG_"):
                key, value = line.split("=", 1)
                values[key] = value
            else:
                self.assertTrue(line == "" or line.startswith("#"), line)
        self.assertEqual(values, FRAGMENT_KEYS)

    def test_board_sh_adds_the_fragment_for_the_86_panel_only(self):
        board_sh = (ROOT / "tools" / "muse" / "board.sh").read_text()
        block = re.search(r'if \[ -n "\$\{MUSE_TAILSCALE:-\}" \]; then\n(.*?)\nfi\n', board_sh, re.S)
        self.assertIsNotNone(block)
        self.assertIn('[ "$board" = p4-86 ] || {', block.group(1))
        self.assertIn('B=$B-tailscale; defaults="$defaults;devices/sdkconfig.muse-tailscale"', block.group(1))
        self.assertIn("log=/tmp/muse_build_$board${MUSE_TAILSCALE:+-tailscale}.log", board_sh)


class BuildRules(unittest.TestCase):
    def test_microlink_comes_only_with_the_86_panels_switch(self):
        manifest = (TS / "idf_component.yml").read_text()
        deps = re.findall(r'^  (\w+):\n    path: "([^"]+)"\n    rules:\n((?:      - if: .*\n)+)', manifest, re.M)
        self.assertEqual([d[0] for d in deps], ["microlink", "wireguard_lwip"])
        for name, path, rules in deps:
            with self.subTest(dependency=name):
                self.assertTrue((TS / path / "CMakeLists.txt").is_file(), path)
                self.assertTrue(str((TS / path).resolve()).startswith(str(VENDOR)), path)
                # Board first: MUSE_HOME_TAILSCALE exists only once it matched.
                self.assertEqual(re.findall(r'- if: "(.*)"', rules),
                                 ['$CONFIG{MUSE_BOARD_ID} == \\"waveshare_p4_86\\"',
                                  "$CONFIG{MUSE_HOME_TAILSCALE} == True"])

    def test_sources_build_only_with_the_switch(self):
        cmake = (TS / "CMakeLists.txt").read_text()
        self.assertRegex(cmake, r'if\(CONFIG_MUSE_HOME_TAILSCALE\)\n    list\(APPEND srcs "muse_ts.c" "ts_config.c"\)\nendif\(\)')
        self.assertRegex(cmake, r"idf_component_register\(\n    SRCS \$\{srcs\}\n")
        for owner in (MUSE, HOME):
            with self.subTest(component=owner.name):
                self.assertRegex((owner / "CMakeLists.txt").read_text(), r"\bmuse_ts\b")

    def test_every_tailscale_call_sits_inside_its_switch(self):
        for path in (MUSE / "muse_ble.c", MUSE / "muse_input.c", HOME / "port" / "ha_port.c"):
            with self.subTest(file=str(path.relative_to(ROOT))):
                source = path.read_text()
                self.assertIn("#if CONFIG_MUSE_HOME_TAILSCALE\n", source)
                rest = without_comments(outside_tailscale_blocks(source))
                # muse_ble.c's secret-command list names ts.authkey in every build, so a line that starts with it
                # never reaches the log, whichever build reads it.
                rest = re.sub(r"static const char \*const SECRET_COMMANDS\[\] = \{.*?\};", "", rest, flags=re.S)
                self.assertNotRegex(rest, r"muse_ts|EV_TAILNET|on_tailnet|tailnet_kick|ts_res|\"ts\.|ts\.authkey")

    def test_the_auth_key_is_never_echoed_and_its_buffers_are_wiped(self):
        # Which commands are secret is ts_secret()'s (SetupCommands); here, that the console uses it before
        # it logs or answers, hides a command that is itself a key, and wipes both command buffers.
        ble = (MUSE / "muse_ble.c").read_text()
        run = function_body(ble, "static void run_command(char *cmd)\n")
        block = re.search(r"#if CONFIG_MUSE_HOME_TAILSCALE\n    if \(!secret && muse_ts_secret\(cmd, v\)\) \{[^\n]*\n"
                          r"        secret = cmd;\n    \}\n    if \(muse_ts_holds_key\(cmd\)\) \{\n(.*?)    \}\n#endif\n", run, re.S)
        self.assertIsNotNone(block)
        self.assertIn('shown = secret = "?";', block.group(1))
        self.assertLess(run.index("muse_ts_secret(cmd, v)"), run.index('snprintf(s_last, sizeof(s_last), "%s: %s", shown, res);'))
        self.assertLess(run.index("muse_ts_holds_key(cmd)"), run.index('ESP_LOGI(TAG, "cmd %s%s%s -> %s"'))
        access = function_body(ble, "static int on_access(")
        self.assertRegex(access, r"run_command\(cmd\);\n        \}\n#if CONFIG_MUSE_HOME_TAILSCALE\n"
                                 r"        muse_ts_wipe\(cmd, CMD_MAX \+ 1\);[^\n]*\n#endif\n        free\(cmd\);")
        serial = (MUSE / "muse_input.c").read_text()
        self.assertRegex(serial, r"muse_ble_command\(line\);\n            \}\n#if CONFIG_MUSE_HOME_TAILSCALE\n"
                                 r"            muse_ts_wipe\(line, SERIAL_LINE\);[^\n]*\n#endif\n            free\(line\);")

    def test_lwip_gets_the_tailnet_hooks_with_the_switch_alone(self):
        cmake = (TS / "CMakeLists.txt").read_text()
        block = cmake[cmake.index("if(CONFIG_MUSE_HOME_TAILSCALE AND NOT CMAKE_BUILD_EARLY_EXPANSION)"):]
        self.assertEqual(cmake.count("ESP_IDF_LWIP_HOOK_FILENAME"), 1)
        self.assertIn('target_compile_definitions(${lwip_lib} PRIVATE '
                      '"-DESP_IDF_LWIP_HOOK_FILENAME=\\"muse_ts_lwip_hooks.h\\"")', block)
        self.assertIn('target_include_directories(${lwip_lib} PRIVATE "${COMPONENT_DIR}/lwip")', block)
        self.assertIn('target_sources(${lwip_lib} PRIVATE "${COMPONENT_DIR}/lwip/muse_ts_lwip_hooks.c")', block)
        self.assertIn("message(FATAL_ERROR", block[:block.index("target_include_directories")])   # never without it
        hook = (TS / "lwip" / "muse_ts_lwip_hooks.h").read_text()
        self.assertIn("#define LWIP_HOOK_IP4_CANFORWARD(p, addr)", hook)
        # The route guard takes ESP-IDF's source routing hook's place in lwIP's own sources, and stops the
        # build if lwipopts.h ever stops setting it.
        self.assertRegex(hook, r"#ifdef ESP_IDF_LWIP_HOOK_FILENAME[^\n]*\n#ifndef LWIP_HOOK_IP4_ROUTE_SRC\n#error [^\n]*\n#endif\n"
                               r"(?:.*\n)*?#undef LWIP_HOOK_IP4_ROUTE_SRC\n#define LWIP_HOOK_IP4_ROUTE_SRC muse_ts_ip4_route_src\n#endif\n")
        idf = os.environ.get("IDF_PATH")
        if idf and Path(idf, "components/lwip/port/include/lwipopts.h").is_file():
            lwipopts = Path(idf, "components/lwip/port/include/lwipopts.h").read_text()
            self.assertRegex(lwipopts, r"\n#define LWIP_HOOK_IP4_ROUTE_SRC\s+ip4_route_src_hook\n")
        # Every build directory there is: lwIP's ip4.c has the hooks, and lwIP builds the guard, in the
        # Tailscale build alone.
        checked = 0
        for commands in ROOT.glob("build*/compile_commands.json"):
            config = commands.parent / "sdkconfig"
            if not config.is_file():
                continue
            entries = json.loads(commands.read_text())
            ip4 = [e for e in entries if e["file"].endswith("/core/ipv4/ip4.c")]
            if not ip4:
                continue
            checked += 1
            variant = "CONFIG_MUSE_HOME_TAILSCALE=y" in config.read_text()
            with self.subTest(build=commands.parent.name):
                command = ip4[0].get("command", " ".join(ip4[0].get("arguments", [])))
                self.assertEqual("ESP_IDF_LWIP_HOOK_FILENAME" in command, variant)
                guard = [e for e in entries if e["file"].endswith("/muse_ts/lwip/muse_ts_lwip_hooks.c")]
                self.assertEqual(len(guard), 1 if variant else 0)
                if guard:   # one of lwIP's own objects, so its ip4.c links against it
                    self.assertIn("__idf_lwip.dir", guard[0].get("output", "") + guard[0].get("command", ""))
        if not checked:
            self.skipTest("no build directory")

    def test_validate_config_refuses_what_microlink_cant_run_on(self):
        source = (ROOT / "cmake" / "validate_config.cmake").read_text()
        start = source.index("if(CONFIG_MUSE_HOME_TAILSCALE)")
        guard = source[start:]
        if shutil.which("cmake") is None:
            self.skipTest("cmake not available")
        good = {
            "CONFIG_MUSE_HOME_TAILSCALE": "y", "CONFIG_MUSE_HOME_HA": "y", "CONFIG_SPIRAM": "y",
            "CONFIG_LWIP_TCPIP_CORE_LOCKING": "y", "CONFIG_ESP_NETIF_BRIDGE_EN": "y",
            "CONFIG_MBEDTLS_CHACHA20_C": "y", "CONFIG_MBEDTLS_CHACHAPOLY_C": "y", "CONFIG_LWIP_MAX_SOCKETS": "16",
            "CONFIG_LWIP_TCPIP_TASK_STACK_SIZE": "4096",
        }
        fragment = "sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-tailscale"
        cases = [
            ({}, True),
            ({"SDKCONFIG_DEFAULTS": fragment}, True),
            ({"CONFIG_MUSE_HOME_TAILSCALE": ""}, True),
            # The variant's fragment, with the switch Kconfig dropped (another board, no Home Assistant).
            ({"CONFIG_MUSE_HOME_TAILSCALE": "", "SDKCONFIG_DEFAULTS": fragment}, False),
            ({"CONFIG_MUSE_HOME_TAILSCALE": "", "SDKCONFIG_DEFAULTS": "sdkconfig.defaults;devices/sdkconfig.muse"}, True),
            ({"CONFIG_SPIRAM": ""}, False),
            ({"CONFIG_LWIP_TCPIP_CORE_LOCKING": ""}, False),
            ({"CONFIG_ESP_NETIF_BRIDGE_EN": ""}, False),
            ({"CONFIG_ESP_NETIF_BRIDGE_EN": "", "CONFIG_LWIP_PPP_SUPPORT": "y"}, True),
            ({"CONFIG_MBEDTLS_CHACHAPOLY_C": ""}, False),
            ({"CONFIG_LWIP_MAX_SOCKETS": "10"}, False),
            # The stock stack, as turning the switch on in a build directory's own sdkconfig leaves it.
            ({"CONFIG_LWIP_TCPIP_TASK_STACK_SIZE": "3072"}, False),
            ({"CONFIG_LWIP_TCPIP_TASK_STACK_SIZE": "6144"}, True),
            ({"CONFIG_ML_ENABLE_CONFIG_HTTPD": "y"}, False),
            ({"CONFIG_ML_ENABLE_CELLULAR": "y"}, False),
            ({"CONFIG_ML_ZERO_COPY_WG": "y"}, False),
            ({"CONFIG_ML_TAILSCALE_AUTH_KEY": "tskey-auth-x"}, False),
            ({"CONFIG_ML_WIFI_PASSWORD": "pw"}, False),
        ]
        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / "guard.cmake"
            for change, accepted in cases:
                with self.subTest(change=change):
                    values = {**good, **change}
                    lines = "".join(f'set({k} "{v}")\n' for k, v in values.items())
                    script.write_text(lines + "set(GADGET_CONFIG_REGEN_HINT x)\n" + guard)
                    ran = subprocess.run(["cmake", "-P", str(script)], capture_output=True, text=True)
                    self.assertEqual(ran.returncode == 0, accepted, ran.stderr)
                    if not accepted:
                        self.assertNotIn("tskey-auth-x", ran.stderr)   # the message never shows a value

    def test_other_builds_gain_no_tailscale_settings(self):
        # Checked against any build directory there is: only the Tailscale
        # variant has MicroLink's or the panel's Tailscale settings.
        checked = 0
        for config in ROOT.glob("build*/sdkconfig"):
            text = config.read_text()
            variant = "CONFIG_MUSE_HOME_TAILSCALE=y" in text
            checked += 1
            with self.subTest(build=config.parent.name):
                if not variant:
                    self.assertNotRegex(text, r"CONFIG_ML_\w+=")
                if "CONFIG_MUSE_BOARD_WAVESHARE_P4_86=y" not in text:
                    self.assertNotIn("MUSE_HOME_TAILSCALE", text)
                    self.assertNotIn("CONFIG_MUSE_HOME_TS_", text)
        if not checked:
            self.skipTest("no build directory")


class VendoredMicroLink(unittest.TestCase):
    def test_pinned_and_licensed(self):
        readme = (VENDOR / "README.md").read_text()
        self.assertIn(PINNED, readme)
        self.assertIn("https://github.com/espkvm/microlink", readme)
        self.assertIn("based on reverse engineering of the Tailscale protocol", (VENDOR / "LICENSE").read_text())
        self.assertIn("MIT License", (VENDOR / "LICENSE").read_text())
        wg_license = (VENDOR / "components/microlink/components/wireguard_lwip/LICENSE").read_text()
        self.assertIn("Daniel Hope", wg_license)
        self.assertTrue((VENDOR / "x25519-license.txt").is_file())

    def test_only_the_listed_files_differ_from_upstream(self):
        listed = {}
        for line in (VENDOR / "UPSTREAM.sha256").read_text().splitlines():
            digest, path = line.split("  ", 1)
            listed[path] = digest
        vendored = {str(p.relative_to(VENDOR)) for p in VENDOR.rglob("*") if p.is_file()}
        self.assertEqual(vendored - set(listed), {"README.md", "UPSTREAM.sha256"})
        self.assertEqual(set(listed) - vendored, set())
        readme = (VENDOR / "README.md").read_text()
        for path, digest in sorted(listed.items()):
            with self.subTest(file=path):
                same = hashlib.sha256((VENDOR / path).read_bytes()).hexdigest() == digest
                self.assertEqual(same, path not in PATCHED)
                if path in PATCHED:
                    self.assertIn(f"`{path}`", readme)

    def test_patches_are_the_ones_described(self):
        wg = (WG / "wireguardif.c").read_text()
        # printf only inside WG_DEBUG, which is compiled out (WG_DEBUG_LOGGING 0).
        self.assertIn("#define WG_DEBUG_LOGGING 0\n", wg)
        code = re.sub(r"^#define WG_DEBUG\(\.\.\.\) .*$", "", without_comments(wg), flags=re.M)
        self.assertNotRegex(code, r"\bprintf\(")
        # Forwarding is lwIP's hook's to refuse (components/muse_ts/lwip): the output function is upstream's.
        # ip_current_input_netif() is NULL while lwIP forwards, so a check on it there never fired.
        self.assertNotIn("ip_current_input_netif", wg)
        self.assertNotIn("Muse", function_body(wg, "static err_t wireguardif_output(struct netif *netif,"))
        self.assertIn("!ip4_addr_eq(ip_2_ip4(&dest), netif_ip4_addr(device->netif))", wg)
        # The endpoint wireguardif_output() reads changes under the core lock; the handshake runs outside it.
        derp = function_body(wg, "err_t wireguardif_connect_derp(struct netif *netif, u8_t peer_index) {")
        self.assertLess(derp.index("bool locked = wg_core_lock();"), derp.index("ip_addr_set_any(false, &peer->ip);"))
        self.assertLess(derp.index("peer->last_initiation_tx = 0;"), derp.index("wg_core_unlock(locked);"))
        self.assertLess(derp.index("wg_core_unlock(locked);"), derp.index("wireguard_start_handshake(netif, peer);"))
        periodic = wg[wg.index("void wireguardif_periodic(struct netif *netif) {"):]
        periodic = periodic[:periodic.index("\n}\n")]
        lock, unlock, start = (periodic.index(s) for s in ("bool locked = wg_core_lock();", "wg_core_unlock(locked);",
                                                           "wireguard_start_handshake("))
        self.assertLess(lock, periodic.index("wireguardif_send_keepalive("))
        self.assertLess(periodic.index("wireguardif_send_keepalive("), unlock)
        self.assertLess(unlock, start)   # the handshake's X25519 work runs unlocked
        derp = (VENDOR / "components/microlink/src/ml_derp.c").read_text()
        self.assertRegex(derp, r"ml_derp_disconnect\(ml\);\r?\n    ESP_LOGI\(TAG, \"DERP I/O task exiting\"\);")
        wg_mgr = (VENDOR / "components/microlink/src/ml_wg_mgr.c").read_text()
        exit_block = wg_mgr[wg_mgr.index("/* Shutdown WireGuard interface */"):wg_mgr.index('"WG Manager task exiting"')]
        self.assertIn("void *device = netif->state;", exit_block)
        # The pointer goes under the core lock, right after netif_remove() and before any free.
        self.assertRegex(without_comments(exit_block),
                         r"netif_remove\(netif\);\s*ml->wg_netif = NULL;\s*ml_lwip_unlock\(_wl\);\s*\}\s*free\(netif\);")
        self.assertEqual(exit_block.count("ml->wg_netif = NULL;"), 1)
        self.assertLess(exit_block.index("netif_remove(netif);"), exit_block.index("mem_free(device);"))
        self.assertLess(exit_block.index("mbedtls_platform_zeroize(device, sizeof(struct wireguard_device));"),
                        exit_block.index("mem_free(device);"))
        # Every endpoint and address write is under the core lock; the relay-down line is rate-limited.
        self.assertEqual(len(re.findall(r"wireguardif_update_endpoint\(", wg_mgr)), 3)
        self.assertEqual(len(re.findall(r"ml_lwip_lock\(\);   /\* Muse: the peer is lwIP's too \*/\s*"
                                        r"wireguardif_update_endpoint\(", wg_mgr)), 3)
        vpn_ip = function_body(wg_mgr, "static void wg_update_vpn_ip(microlink_t *ml) {")
        self.assertLess(vpn_ip.index("ml_lwip_lock();"), vpn_ip.index("IP4_ADDR(&netif->ip_addr.u_addr.ip4"))
        derp_cb = function_body(wg_mgr, "static err_t wg_derp_output_cb(")
        self.assertIn("now_ms - s_dropped_logged_ms >= 10000", derp_cb)
        # The registration: its answer noted, never its text, and the key's copies wiped.
        coord = (ML / "src" / "ml_coord.c").read_text()
        register = function_body(coord, "static int do_register(microlink_t *ml, ml_noise_state_t *noise) {")
        self.assertIn("ml->muse_reg = ML_REG_UNKNOWN;", "\n".join(register.split("\n")[:4]))
        for answer in ("ML_REG_REFUSED", "ML_REG_NEEDS_LOGIN", "ML_REG_UNAPPROVED", "ML_REG_NODE_EXPIRED", "ML_REG_OK"):
            self.assertIn(f"ml->muse_reg = {answer};", register)
        self.assertNotRegex(register, r"ESP_LOG\w\([^;]*(reg_err|auth_url|parse_start|json_data)")
        self.assertNotIn("First 100 chars", coord)
        # A 4xx (but a timeout or too many requests) is a refusal, read from the first HEADERS frame's
        # :status (RegisterStatus checks the reader) before the body, which needn't be JSON.
        refusal = "if (http_status >= 400 && http_status < 500 && http_status != 408 && http_status != 429) {"
        self.assertIn(refusal, register)
        self.assertIn("ml->muse_reg = ML_REG_REFUSED;", register[register.index(refusal):][:200])
        self.assertLess(register.index("http_status = muse_h2_status(hb, hl);"), register.index(refusal))
        self.assertLess(register.index(refusal), register.index("cJSON_Parse(parse_start)"))
        self.assertLess(register.index(refusal), register.index('"No DATA frame in RegisterResponse"'))
        self.assertNotRegex(without_comments(register), r"\bfree\((json_str|h2_buf)\)")
        self.assertIn("mbedtls_platform_zeroize(auth_key->valuestring, strlen(auth_key->valuestring));", register)
        self.assertLess(register.index("mbedtls_platform_zeroize(auth_key->valuestring"),
                        register.index("cJSON_Delete(root);"))
        internal = (ML / "include" / "microlink_internal.h").read_text()
        self.assertIn("volatile uint8_t muse_reg;", internal)
        # The handshake timestamps: never back, the app's floor in, the clock read outside the spinlock.
        platform = (WG / "wireguard-platform-esp32.c").read_text()
        tai = function_body(platform, "void wireguard_tai64n_now(uint8_t *output) {")
        self.assertLess(tai.index("uint64_t wall = wall_us();"), tai.index("portENTER_CRITICAL(&s_time_lock);"))
        self.assertIn("if (now_us <= s_last_us) {\n        now_us = s_last_us + 1;\n    }", tai)
        header = (WG / "wireguard-platform.h").read_text()
        self.assertIn("void wireguard_platform_set_time_floor(uint64_t unix_seconds);", header)
        self.assertIn("uint64_t wireguard_platform_time_now(void);", header)
        core = (VENDOR / "components/microlink/src/microlink.c").read_text()
        self.assertEqual(len(re.findall(r"xQueueCreateWithCaps\(", core)), 6)
        self.assertNotRegex(core, r"xQueueCreate\(|vQueueDelete\(")


if __name__ == "__main__":
    unittest.main()
