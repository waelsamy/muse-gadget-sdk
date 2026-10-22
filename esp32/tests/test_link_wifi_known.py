#!/usr/bin/env python3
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


from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
# CI supplies pinned upstream sources; local IDF builds already have cJSON.
JSON = Path(os.environ.get(
    "CJSON_SOURCE_DIR", ROOT / "managed_components/espressif__cjson/cJSON"
))


# Eight networks, oldest first, each with a password the saved list's JSON
# spells in six bytes a character: the list keeps three after the first and
# drops the oldest for room, one per network saved. The first three dropped
# are named like a token, with a second command's value, and with a line
# break.
EVICT = r"""
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "wifi_known.h"

void harness_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}

int main(void) {
    static const char *const names[] = {
        "DUMMYa1b2C3d4E5f6G7h8I9j0", "Home wifi.pass=DUMMYpw", "Bad\nName", "Plain Net", "Five", "Six", "Seven",
        "Eight",
    };
    char pass[WIFI_KNOWN_PASS_MAX + 1];
    memset(pass, '\x01', WIFI_KNOWN_PASS_MAX);
    pass[WIFI_KNOWN_PASS_MAX] = '\0';
    wifi_known_init();
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (!wifi_known_remember(names[i], pass, 0)) return 1;
    }
    wifi_known_list_t list;
    int n = wifi_known_load(&list);
    wifi_known_wipe(&list);
    return n == 4 ? 0 : 2;
}
"""


class LinkWifiKnownHarnessTest(unittest.TestCase):
    def test_saved_networks(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        if not (JSON / "cJSON.c").exists():
            raise unittest.SkipTest("cJSON sources not available")

        with tempfile.TemporaryDirectory() as tmpdir:
            binary = Path(tmpdir) / "link_wifi_known_harness"
            compile_proc = subprocess.run(
                [
                    *cc,
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-DCJSON_NESTING_LIMIT=16",
                    # Ahead of the fakes, which have a cJSON.h of their own.
                    "-I",
                    str(JSON),
                    "-I",
                    str(ROOT / "tests" / "link_fakes"),
                    "-I",
                    str(ROOT / "main"),
                    str(ROOT / "tests" / "link_wifi_known_harness.c"),
                    str(ROOT / "main" / "wifi_known.c"),
                    str(ROOT / "main" / "config_store.c"),
                    str(JSON / "cJSON.c"),
                    "-lm",
                    "-o",
                    str(binary),
                ],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(
                compile_proc.returncode,
                0,
                msg=compile_proc.stdout + compile_proc.stderr,
            )

            run_proc = subprocess.run(
                [str(binary)],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(
                run_proc.returncode,
                0,
                msg=run_proc.stdout + run_proc.stderr,
            )

    def test_a_network_dropped_for_room_is_logged_through_muse_home_ssid_shown(self) -> None:
        # With Muse, the line naming a network the list drops for room shows it as muse_home_ssid_shown() does: by its
        # length if it looks like a credential or holds an '=' or a control character.
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        if not (JSON / "cJSON.c").exists():
            raise unittest.SkipTest("cJSON sources not available")

        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            (tmp / "log").mkdir()
            (tmp / "log" / "esp_log.h").write_text(
                "#pragma once\n"
                "void harness_log(const char *fmt, ...);\n"
                "#define ESP_LOGE(tag, fmt, ...) harness_log(fmt, ##__VA_ARGS__)\n"
                "#define ESP_LOGW(tag, fmt, ...) harness_log(fmt, ##__VA_ARGS__)\n"
                "#define ESP_LOGI(tag, fmt, ...) harness_log(fmt, ##__VA_ARGS__)\n"
            )
            (tmp / "evict.c").write_text(EVICT)
            binary = tmp / "evict"
            compile_proc = subprocess.run(
                [
                    *cc,
                    "-std=gnu11",
                    "-Wall",
                    "-Wextra",
                    "-Wno-unused-variable",
                    "-DCJSON_NESTING_LIMIT=16",
                    "-DCONFIG_MUSE_ENABLED=1",
                    # The harness's NVS and FreeRTOS fakes, under another main.
                    "-Dmain=wifi_known_harness_main",
                    "-I",
                    str(tmp / "log"),
                    "-I",
                    str(JSON),
                    "-I",
                    str(ROOT / "tests" / "link_fakes"),
                    "-I",
                    str(ROOT / "main"),
                    "-I",
                    str(ROOT / "components" / "muse_home" / "include"),
                    "-c",
                    str(ROOT / "tests" / "link_wifi_known_harness.c"),
                    "-o",
                    str(tmp / "harness.o"),
                ],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(compile_proc.returncode, 0, msg=compile_proc.stdout + compile_proc.stderr)
            compile_proc = subprocess.run(
                [
                    *cc,
                    "-std=gnu11",
                    "-Wall",
                    "-Wextra",
                    "-Wno-unused-variable",
                    "-DCJSON_NESTING_LIMIT=16",
                    "-DCONFIG_MUSE_ENABLED=1",
                    "-I",
                    str(tmp / "log"),
                    "-I",
                    str(JSON),
                    "-I",
                    str(ROOT / "tests" / "link_fakes"),
                    "-I",
                    str(ROOT / "main"),
                    "-I",
                    str(ROOT / "components" / "muse_home" / "include"),
                    str(tmp / "evict.c"),
                    str(tmp / "harness.o"),
                    str(ROOT / "main" / "wifi_known.c"),
                    str(ROOT / "main" / "config_store.c"),
                    str(ROOT / "components" / "muse_home" / "muse_home_redact.c"),
                    str(JSON / "cJSON.c"),
                    "-lm",
                    "-o",
                    str(binary),
                ],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(compile_proc.returncode, 0, msg=compile_proc.stdout + compile_proc.stderr)
            run_proc = subprocess.run([str(binary)], cwd=ROOT, text=True, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE)
            self.assertEqual(run_proc.returncode, 0, msg=run_proc.stdout + run_proc.stderr)
            dropped = [line for line in run_proc.stdout.splitlines() if "saved networks too long" in line]
            self.assertEqual(dropped, [
                "saved networks too long; forgetting (25 characters)",
                "saved networks too long; forgetting (22 characters)",
                "saved networks too long; forgetting (8 characters)",
                "saved networks too long; forgetting Plain Net",
            ])

    def test_setup_reset_forgets_every_network(self) -> None:
        source = (ROOT / "main" / "config_store.c").read_text()
        start = source.index("bool config_clear_setup(")
        body = source[start:source.index("}", start)]
        self.assertIn('"wifi_others"', body)
        self.assertIn('"wifi_hidden"', body)
        start = source.index("bool config_clear_pairing(")
        body = source[start:source.index("}", start)]
        self.assertNotIn('"wifi_others"', body)


if __name__ == "__main__":
    unittest.main()
