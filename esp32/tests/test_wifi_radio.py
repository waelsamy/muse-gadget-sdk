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

"""Which of a Wi-Fi network's access points to join and when to move off
one, and the radio's lines for the log and >status (main/wifi_radio.c)."""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / "main"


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
                self.assertIn("wifi_radio ok", ran.stdout)


if __name__ == "__main__":
    unittest.main()
