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

"""Says whether two builds of one board are the same firmware.

  tools/muse/same_build.py BUILD_DIR_A BUILD_DIR_B

For a change that must leave a build alone (a feature behind a switch that is
off there), build the board before and after it and compare the two build
directories. The app images (muse-gadget-unsigned.bin, else muse-gadget.bin)
must match byte for byte except what every build changes: the app
description's compile time and date and its ELF SHA-256, the image checksum
and the SHA-256 appended to it. The sdkconfig files must set the same values
(their CONFIG_ lines: a new option that's off adds only a comment). Prints
each difference and exits 1 if there is one, 0 if they're the same; a
component in only one build (project_description.json) is noted, since an
empty one changes nothing. A secret's value (a token, an auth key, a
password) is never printed, nor a private setting's (Home Assistant's URLs
and tailnet address, any other string of the home pages' or MicroLink's, a
Wi-Fi name): a difference names the setting only.
"""

import json
import re
import struct
import sys
from pathlib import Path

# Settings whose string values are never printed: secrets (the SDK token, Home
# Assistant's, the Tailscale auth key seeds, Wi-Fi passwords) and private
# configuration (Home Assistant's URLs and tailnet address, the home pages' and
# MicroLink's other strings, Wi-Fi names).
SECRET_KEY = re.compile(r"TOKEN|AUTH_?KEY|PASSW(OR)?D|SECRET|PSK|PRIVATE|URL|SSID|^CONFIG_(MUSE_HOME|ML)_")

APP_DESC_MAGIC = struct.pack("<I", 0xABCD5432)
# esp_app_desc_t: magic, secure_version, reserv1[2], version[32], project_name[32],
# time[16], date[16], idf_ver[32], app_elf_sha256[32], ...
TIME_DATE = (80, 112)
ELF_SHA256 = (144, 176)


def image(build: Path) -> bytes:
    for name in ("muse-gadget-unsigned.bin", "muse-gadget.bin"):
        if (build / name).is_file():
            return (build / name).read_bytes()
    raise SystemExit(f"{build}: no muse-gadget-unsigned.bin or muse-gadget.bin")


def build_metadata(img: bytes) -> list[tuple[int, int, str]]:
    """The byte ranges every build changes, with what they are."""
    start = img.find(APP_DESC_MAGIC, 0, 4096)
    if len(img) < 24 or img[0] != 0xE9 or start < 0:
        raise ValueError("not an ESP app image")
    ranges = [(start + TIME_DATE[0], start + TIME_DATE[1], "the app description's time and date"),
              (start + ELF_SHA256[0], start + ELF_SHA256[1], "the app description's ELF SHA-256")]
    pos = 24   # the image header and its extension
    for _ in range(img[1]):
        _, length = struct.unpack_from("<II", img, pos)
        pos += 8 + length
    checksum = pos + 15 - pos % 16   # padded so the checksum ends a 16-byte block
    ranges.append((checksum, checksum + 1, "the image checksum"))
    if img[23]:   # hash_appended
        ranges.append((checksum + 1, checksum + 33, "the appended SHA-256"))
    return ranges


def compare_images(a: bytes, b: bytes) -> list[str]:
    if len(a) != len(b):
        return [f"the app images differ in size: {len(a):#x} and {len(b):#x}"]
    ranges = build_metadata(a)
    if ranges != build_metadata(b):
        return ["the app images' layouts differ"]
    differing = [i for i in range(len(a)) if a[i] != b[i]]
    other = [i for i in differing if not any(lo <= i < hi for lo, hi, _ in ranges)]
    if other:
        shown = ", ".join(f"{i:#x}" for i in other[:8])
        return [f"the app images differ at {len(other)} bytes beyond the build metadata, first at {shown}"]
    return []


def shown(line: str) -> str:
    """A CONFIG_ line as it may be printed: a secret's or private setting's string value, unless empty, is
    redacted."""
    key, _, value = line.partition("=")
    if SECRET_KEY.search(key) and value.startswith('"') and value != '""':
        return f"{key}=<redacted>"
    return line


def compare_config(a: Path, b: Path, what: str) -> list[str]:
    if not a.is_file() or not b.is_file():
        return [f"{what}: missing in {a.parent if not a.is_file() else b.parent}"]
    la, lb = ([line for line in f.read_text().splitlines() if line.startswith("CONFIG_")] for f in (a, b))
    if la == lb:
        return []
    only_a = sorted(set(la) - set(lb))
    only_b = sorted(set(lb) - set(la))
    lines = [f"{what} differs:"]
    lines += [f"  - {shown(line)}" for line in only_a[:20]]
    lines += [f"  + {shown(line)}" for line in only_b[:20]]
    return lines


def component_notes(a: Path, b: Path) -> list[str]:
    files = [d / "project_description.json" for d in (a, b)]
    if not all(f.is_file() for f in files):
        return []
    ca, cb = (set(json.loads(f.read_text()).get("build_components", [])) for f in files)
    lines = []
    if ca - cb:
        lines.append("note: components only in the first build: " + ", ".join(sorted(ca - cb)))
    if cb - ca:
        lines.append("note: components only in the second build: " + ", ".join(sorted(cb - ca)))
    return lines


def compare(a: Path, b: Path) -> list[str]:
    return compare_images(image(a), image(b)) + compare_config(a / "sdkconfig", b / "sdkconfig", "sdkconfig")


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    a, b = Path(argv[1]), Path(argv[2])
    differences = compare(a, b)
    for line in differences + component_notes(a, b):
        print(line)
    if not differences:
        print("same firmware (only the build metadata differs)")
    return 1 if differences else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
