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

"""tools/muse/c6_update, the P4 panels' C6 updater: the check it makes before
sending an image, and the settings it shares with Muse."""

from __future__ import annotations

import os
import re
import shlex
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
UPDATER = ROOT / "tools" / "muse" / "c6_update"

HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include "c6_image.h"
int main(int argc, char **argv) {
    FILE *f = fopen(argv[1], "rb");
    static uint8_t img[4096];
    size_t len = fread(img, 1, sizeof(img), f);
    fclose(f);
    const char *problem = c6_image_problem(img, len);
    puts(problem ? problem : "ok");
    return argc == 2 ? 0 : 2;
}
'''


def image(*, magic=0xE9, chip=0x000D, desc=0xABCD5432, project=b"network_adapter", version=b"2.13.0",
          size=1024) -> bytes:
    """The start of an ESP app image: its header, the first segment's, and
    the app description."""
    header = bytes([magic, 4, 2, 0x20]) + b"\0" * 8 + struct.pack("<H", chip) + b"\0" * 10
    segment = b"\0" * 8
    description = (struct.pack("<II", desc, 0) + b"\0" * 8 + version.ljust(32, b"\0")
                   + project.ljust(32, b"\0") + b"\0" * 176)
    return (header + segment + description).ljust(size, b"\xff")[:size]


class C6ImageCheckTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        cls.tmp = tempfile.TemporaryDirectory()
        harness = Path(cls.tmp.name) / "harness.c"
        harness.write_text(HARNESS)
        cls.binary = Path(cls.tmp.name) / "harness"
        subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(UPDATER / "main"),
                        str(harness), str(UPDATER / "main" / "c6_image.c"), "-o", str(cls.binary)],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def check(self, data: bytes) -> str:
        path = Path(self.tmp.name) / "image.bin"
        path.write_bytes(data)
        return subprocess.run([str(self.binary), str(path)], check=True, capture_output=True,
                              text=True).stdout.strip()

    def test_takes_esp_hosted_2_13_0_for_the_c6(self) -> None:
        self.assertEqual(self.check(image()), "ok")

    def test_refuses_anything_else(self) -> None:
        for name, data, problem in (
            ("not an app image", image(magic=0x00), "no ESP app image header"),
            ("too short", image(size=200), "no ESP app image header"),
            ("for the S3", image(chip=0x0009), "not built for the ESP32-C6"),
            ("no app description", image(desc=0x12345678), "no app description"),
            ("another project", image(project=b"muse-gadget"), "not ESP-Hosted's co-processor firmware"),
            ("2.12.13", image(version=b"2.12.13"), "not version 2.13.0"),
            ("2.13.0-rc", image(version=b"2.13.0-rc"), "not version 2.13.0"),
        ):
            with self.subTest(name):
                self.assertIn(problem, self.check(data))


class C6UpdaterProjectTest(unittest.TestCase):
    def config(self) -> dict[str, str]:
        values = {}
        for line in (UPDATER / "sdkconfig.defaults").read_text().splitlines():
            if line.startswith("CONFIG_"):
                key, value = line.split("=", 1)
                values[key] = value
        return values

    def test_it_talks_to_the_c6_as_muse_does(self) -> None:
        config = self.config()
        pins = {name: config[f"CONFIG_ESP_HOSTED_SDIO_PIN_{name}"]
                for name in ("D0", "D1", "D2", "D3", "CLK", "CMD")}
        self.assertEqual(pins, {"D0": "14", "D1": "15", "D2": "16", "D3": "17", "CLK": "18", "CMD": "19"})
        self.assertEqual(config["CONFIG_ESP_HOSTED_SDIO_GPIO_RESET_SLAVE"], "54")
        self.assertEqual(config["CONFIG_ESP_HOSTED_SDIO_SLOT_1"], "y")
        self.assertEqual(config["CONFIG_ESP_HOSTED_SDIO_4_BIT_BUS"], "y")
        self.assertEqual(config["CONFIG_ESP_HOSTED_SDIO_CLOCK_FREQ_KHZ"], "40000")
        self.assertEqual(config["CONFIG_ESP_HOSTED_P4_DEV_BOARD_FUNC_BOARD"], "y")
        self.assertEqual(config["CONFIG_BT_ENABLED"], "n")
        self.assertEqual(config["CONFIG_ESP32P4_SELECTS_REV_LESS_V3"], "y")

    def test_it_keeps_muses_partition_table(self) -> None:
        config = self.config()
        table = config["CONFIG_PARTITION_TABLE_CUSTOM_FILENAME"].strip('"')
        self.assertEqual((UPDATER / table).resolve(), (ROOT / "partitions_muse_p4.csv").resolve())
        self.assertEqual(config["CONFIG_PARTITION_TABLE_OFFSET"], "0x10000")

    def test_esp_hosted_is_muses(self) -> None:
        manifest = (UPDATER / "main" / "idf_component.yml").read_text()
        self.assertIn('espressif/esp_hosted: "~2.13.0"', manifest)
        self.assertIn('espressif/esp_wifi_remote: "~1.6.5"', manifest)

    def test_no_images_are_committed(self) -> None:
        if shutil.which("git") is None:
            self.skipTest("git not available")
        listed = subprocess.run(["git", "ls-files", "--", str(UPDATER)], cwd=ROOT, capture_output=True, text=True)
        if listed.returncode != 0:
            self.skipTest("not a git checkout")
        self.assertTrue(listed.stdout, "the updater isn't tracked")
        for name in listed.stdout.split():
            self.assertNotRegex(name, r"\.(bin|elf)$")

    def test_a_build_without_the_image_stops_and_says_why(self) -> None:
        cmake = shutil.which("cmake")
        if cmake is None:
            self.skipTest("cmake not available")
        with tempfile.TemporaryDirectory() as tmp:
            for extra, message in (([], "No C6 image"), ([f"-DC6_IMAGE={tmp}/missing.bin"], "C6 image not found")):
                with self.subTest(message):
                    proc = subprocess.run([cmake, "-S", str(UPDATER), "-B", str(Path(tmp) / "build"), *extra],
                                          capture_output=True, text=True, env={**os.environ, "IDF_PATH": tmp})
                    self.assertNotEqual(proc.returncode, 0)
                    self.assertIn(message, re.sub(r"\s+", " ", proc.stderr))


if __name__ == "__main__":
    unittest.main()
