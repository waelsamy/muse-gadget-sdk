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

"""tools/muse/same_build.py against two made-up build directories."""

from __future__ import annotations

import json
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools" / "muse" / "same_build.py"


def app_image(code: bytes, time: bytes = b"12:00:00", elf: bytes = b"\x11" * 32, digest: bytes = b"\x22" * 32) -> bytes:
    """An ESP app image: its header, one segment opening with esp_app_desc_t, then the code, the checksum
    and an appended SHA-256 (both made up: the tool doesn't check them, it skips them)."""
    desc = bytearray(256)
    desc[0:4] = struct.pack("<I", 0xABCD5432)
    desc[16:20] = b"v1.0"
    desc[80:80 + len(time)] = time
    desc[96:107] = b"Oct 20 2026"
    desc[144:176] = elf
    segment = bytes(desc) + code
    header = bytearray(24)
    header[0] = 0xE9
    header[1] = 1        # one segment
    header[23] = 1       # a SHA-256 appended
    body = bytes(header) + struct.pack("<II", 0x4FF00000, len(segment)) + segment
    pad = 15 - len(body) % 16
    return body + b"\x00" * pad + bytes([sum(segment) & 0xFF]) + digest


class SameBuild(unittest.TestCase):
    def build(self, root: Path, name: str, image: bytes, config: str, components: list[str]) -> Path:
        d = root / name
        d.mkdir()
        (d / "muse-gadget-unsigned.bin").write_bytes(image)
        (d / "sdkconfig").write_text(config)
        (d / "project_description.json").write_text(json.dumps({"build_components": components}))
        return d

    def run_tool(self, a: Path, b: Path) -> subprocess.CompletedProcess:
        return subprocess.run([sys.executable, str(TOOL), str(a), str(b)], capture_output=True, text=True)

    def test_only_the_build_metadata_differs(self):
        config = "CONFIG_A=y\nCONFIG_B=\"x\"\n# CONFIG_C is not set\n"
        with tempfile.TemporaryDirectory() as tmp:
            a = self.build(Path(tmp), "a", app_image(b"\x01\x02" * 100), config, ["main", "lwip"])
            b = self.build(Path(tmp), "b", app_image(b"\x01\x02" * 100, time=b"13:14:15", elf=b"\x33" * 32,
                                                     digest=b"\x44" * 32),
                           config + "# A new menu\n# CONFIG_D is not set\n", ["main", "lwip", "muse_ts"])
            ran = self.run_tool(a, b)
            self.assertEqual(ran.returncode, 0, ran.stdout)
            self.assertIn("same firmware", ran.stdout)
            self.assertIn("note: components only in the second build: muse_ts", ran.stdout)

    def test_a_code_byte_differs(self):
        with tempfile.TemporaryDirectory() as tmp:
            a = self.build(Path(tmp), "a", app_image(b"\x01\x02" * 100), "CONFIG_A=y\n", [])
            b = self.build(Path(tmp), "b", app_image(b"\x01\x02" * 99 + b"\x01\x03"), "CONFIG_A=y\n", [])
            ran = self.run_tool(a, b)
            self.assertEqual(ran.returncode, 1)
            self.assertIn("differ at 1 bytes beyond the build metadata", ran.stdout)

    def test_a_size_or_a_value_differs(self):
        with tempfile.TemporaryDirectory() as tmp:
            a = self.build(Path(tmp), "a", app_image(b"\x01" * 200), "CONFIG_A=y\nCONFIG_N=16\n", [])
            b = self.build(Path(tmp), "b", app_image(b"\x01" * 216), "CONFIG_A=y\nCONFIG_N=10\n", [])
            ran = self.run_tool(a, b)
            self.assertEqual(ran.returncode, 1)
            self.assertIn("differ in size", ran.stdout)
            self.assertIn("  - CONFIG_N=16", ran.stdout)
            self.assertIn("  + CONFIG_N=10", ran.stdout)

    def test_a_secret_that_differs_is_named_never_shown(self):
        secrets = {
            "CONFIG_MUSE_HOME_TS_AUTHKEY": "tskey-auth-kAbCdEf1CNTRL-0123456789abcdefghij",
            "CONFIG_ML_TAILSCALE_AUTH_KEY": "tskey-auth-kZyXwVu2CNTRL-9876543210zyxwvutsrq",
            "CONFIG_MUSE_HOME_HA_TOKEN": "made-up-ha-token-0123456789",
            "CONFIG_GADGET_SDK_TOKEN": "sdk-made-up-0123456789",
            "CONFIG_HOMEHUB_WIFI_PASSWORD": "hunter2-made-up",
            # Private, not credentials: Home Assistant's URLs and tailnet address, and the rest of the home pages'
            # and MicroLink's strings.
            "CONFIG_MUSE_HOME_HA_URL_REMOTE": "https://example.ui.nabu.casa",
            "CONFIG_MUSE_HOME_TS_HA": "100.101.102.103:8123",
            "CONFIG_MUSE_HOME_HA_URL": "http://192.0.2.10:8123",
            "CONFIG_MUSE_HOME_HA_ROOM": "made-up-room",
            "CONFIG_ML_PRIORITY_PEER_IP": "100.64.1.2",
            "CONFIG_HOMEHUB_WIFI_SSID": "made-up-ssid",
            "CONFIG_EXAMPLE_SERVER_URL": "wss://made-up.example",   # any URL
        }
        plain = ('CONFIG_A=y\nCONFIG_HOMEHUB_TOKEN_REFRESH_INTERVAL_DAYS=7\nCONFIG_MUSE_HOME_TZ="<+04>-4"\n'
                 'CONFIG_IDF_TARGET="esp32p4"\n')
        seeded = "".join(f'{key}="{value}"\n' for key, value in secrets.items())
        with tempfile.TemporaryDirectory() as tmp:
            a = self.build(Path(tmp), "a", app_image(b"\x01" * 200),
                           plain + "".join(f'{key}=""\n' for key in secrets), [])
            b = self.build(Path(tmp), "b", app_image(b"\x01" * 200),
                           plain.replace("=7", "=8").replace("<+04>-4", "UTC0").replace("esp32p4", "esp32s3") + seeded,
                           [])
            ran = self.run_tool(a, b)
            self.assertEqual(ran.returncode, 1)
            for key, value in secrets.items():
                with self.subTest(setting=key):
                    self.assertIn(f'  - {key}=""', ran.stdout)          # an empty one says nothing
                    self.assertIn(f"  + {key}=<redacted>", ran.stdout)
                    self.assertNotIn(value, ran.stdout)
                    self.assertNotIn(value[:8], ran.stdout)
            # Values that aren't secrets are still shown, a number under a "TOKEN" name included, but never a home
            # pages' string, however harmless.
            self.assertIn("  + CONFIG_HOMEHUB_TOKEN_REFRESH_INTERVAL_DAYS=8", ran.stdout)
            self.assertIn('  - CONFIG_IDF_TARGET="esp32p4"', ran.stdout)
            self.assertIn('  + CONFIG_IDF_TARGET="esp32s3"', ran.stdout)
            self.assertIn("  - CONFIG_MUSE_HOME_TZ=<redacted>", ran.stdout)
            self.assertNotIn("<+04>-4", ran.stdout)

    def test_not_an_app_image(self):
        sys.path.insert(0, str(TOOL.parent))
        try:
            import same_build
        finally:
            sys.path.pop(0)
        with self.assertRaises(ValueError):
            same_build.build_metadata(b"\x00" * 64)


if __name__ == "__main__":
    unittest.main()
