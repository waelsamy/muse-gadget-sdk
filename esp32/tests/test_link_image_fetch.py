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
import shutil
import shlex
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]

# The JPEG standard's DC and AC luminance code lengths (ITU T.81, Annex K.3),
# for tables as big as an encoder's usual ones.
DC_BITS = (0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0)
AC_BITS = (0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7D)
DC_VALS = tuple(range(12))
# End of block, sixteen zeros, then every (run, size) pair: 162 symbols.
AC_VALS = (0x00, 0xF0) + tuple(run << 4 | size for run in range(16) for size in range(1, 11))


def _huffman_codes(bits: tuple[int, ...], vals: tuple[int, ...]) -> dict[int, tuple[int, int]]:
    """Canonical codes, symbol -> (code, length), as ITU T.81 Annex C assigns them."""
    codes, code, k = {}, 0, 0
    for length, count in enumerate(bits, start=1):
        for _ in range(count):
            codes[vals[k]] = (code, length)
            code += 1
            k += 1
        code <<= 1
    return codes


def _ycbcr(rgb: tuple[int, int, int]) -> tuple[int, int, int]:
    r, g, b = rgb
    y = 0.299 * r + 0.587 * g + 0.114 * b
    return (round(y), round(128 + (b - y) / 1.772), round(128 + (r - y) / 1.402))


def _rgb565(y: int, cb: int, cr: int) -> int:
    def clip(v: float) -> int:
        return max(0, min(255, round(v)))

    r = clip(y + 1.402 * (cr - 128))
    g = clip(y - 0.344136 * (cb - 128) - 0.714136 * (cr - 128))
    b = clip(y + 1.772 * (cb - 128))
    return (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3)


def flat_jpeg(mcu_colors: list[list[tuple[int, int, int]]], y_steps: tuple[int, ...],
              size: tuple[int, int] | None = None) -> tuple[bytes, list[list[int]]]:
    """A baseline 4:2:0 JPEG whose 16x16 MCUs each have one colour, with each
    MCU's four luma blocks brightened by y_steps, and its RGB565 pixels. Its
    width and height are the MCUs', or `size`, which cuts the last MCUs short.

    Flat blocks have only a DC coefficient, so this is the whole encoder; its
    tables are the size an ordinary encoder's are."""
    rows, cols = len(mcu_colors), len(mcu_colors[0])
    width, height = size or (cols * 16, rows * 16)
    assert cols == -(-width // 16) and rows == -(-height // 16), "one MCU per 16x16 or part of one"
    dc, ac = _huffman_codes(DC_BITS, DC_VALS), _huffman_codes(AC_BITS, AC_VALS)
    out = bytearray()
    acc = nbits = 0

    def put(code: int, length: int) -> None:
        nonlocal acc, nbits
        acc, nbits = acc << length | code, nbits + length
        while nbits >= 8:
            byte = acc >> (nbits - 8) & 0xFF
            out.append(byte)
            if byte == 0xFF:
                out.append(0)   # byte stuffing
            nbits -= 8

    pixels = [[0] * (cols * 16) for _ in range(rows * 16)]
    prev = [0, 0, 0]
    for my in range(rows):
        for mx in range(cols):
            y0, cb, cr = _ycbcr(mcu_colors[my][mx])
            lumas = [max(0, min(255, y0 + step)) for step in y_steps]
            for comp, sample in [(0, v) for v in lumas] + [(1, cb), (2, cr)]:
                coef = 8 * (sample - 128)   # a flat block's DC with a quantizer of 1
                diff, prev[comp] = coef - prev[comp], coef
                size = abs(diff).bit_length()
                put(*dc[size])
                if size:
                    put(diff if diff > 0 else diff + (1 << size) - 1, size)
                put(*ac[0x00])   # end of block
            for i, luma in enumerate(lumas):
                bx, by = mx * 16 + i % 2 * 8, my * 16 + i // 2 * 8
                for y in range(by, by + 8):
                    for x in range(bx, bx + 8):
                        pixels[y][x] = _rgb565(luma, cb, cr)
    if nbits:
        put((1 << (8 - nbits)) - 1, 8 - nbits)   # pad with ones

    def segment(marker: int, body: bytes) -> bytes:
        return struct.pack(">HH", marker, len(body) + 2) + body

    def table(tc_th: int, bits: tuple[int, ...], vals: tuple[int, ...]) -> bytes:
        return segment(0xFFC4, bytes([tc_th, *bits, *vals]))

    jpeg = b"\xff\xd8"
    jpeg += segment(0xFFDB, bytes([0x00] + [1] * 64 + [0x01] + [1] * 64))
    jpeg += segment(0xFFC0, struct.pack(">BHHB", 8, height, width, 3)
                    + bytes([1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1]))
    for th in (0, 1):
        jpeg += table(0x00 | th, DC_BITS, DC_VALS) + table(0x10 | th, AC_BITS, AC_VALS)
    jpeg += segment(0xFFDA, bytes([3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0]))
    jpeg += bytes(out) + b"\xff\xd9"
    return jpeg, [row[:width] for row in pixels[:height]]


def mcu_grid(cols: int, rows: int) -> list[list[tuple[int, int, int]]]:
    """A colour for each MCU, different from its neighbours'."""
    return [[((37 * x + 91 * y) % 200 + 30, (53 * x + 17 * y) % 200 + 30, (11 * x + 71 * y) % 200 + 30)
             for x in range(cols)] for y in range(rows)]


def shrunk(pixels: list[list[int]], scale: int) -> list[list[int]]:
    """What a decoder draws of these pixels at 1/scale (2, 4 or 8), averaging
    each scale x scale square and dropping a part square at the edges. In
    flat 8x8 blocks every square is one colour, its top-left pixel's."""
    width, height = len(pixels[0]) // scale, len(pixels) // scale
    return [row[::scale][:width] for row in pixels[::scale][:height]]


def jpeg_vector_header(vectors: list[tuple[str, bytes, int, list[list[int]]]]) -> str:
    """jpeg_vector.h for link_image_fetch_harness.c: each (name, JPEG, the
    scale it should be drawn at, the RGB565 pixels it should draw)."""
    arrays, table = [], []
    for i, (name, jpeg, scale, pixels) in enumerate(vectors):
        data = ",".join(str(b) for b in jpeg)
        rgb = ",\n".join(",".join(f"0x{p:04x}" for p in row) for row in pixels)
        arrays.append(f"static const uint8_t JPEG_{i}[] = {{{data}}};\n"
                      f"static const uint16_t JPEG_{i}_RGB565[] = {{\n{rgb}}};\n")
        table.append(f'    {{"{name}", JPEG_{i}, sizeof(JPEG_{i}), {scale}, {len(pixels[0])}, {len(pixels)},'
                     f" JPEG_{i}_RGB565}},\n")
    return "".join(arrays) + "static const jpeg_vector_t JPEG_VECTORS[] = {\n" + "".join(table) + "};\n"


def _cc_command() -> list[str]:
    cmd = shlex.split(os.environ.get("CC", "cc"))
    if not cmd or shutil.which(cmd[0]) is None:
        raise unittest.SkipTest("C compiler not available")
    return cmd


def _sanitizer_flags(cc: list[str], tmp: Path) -> list[str]:
    probe = tmp / "asan_probe"
    flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    proc = subprocess.run(
        [
            *cc,
            "-x",
            "c",
            "-std=c11",
            *flags,
            "-o",
            str(probe),
            "-",
        ],
        input=b"int main(void) { return 0; }\n",
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if proc.returncode != 0:
        return []
    run = subprocess.run(
        [str(probe)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1"},
    )
    return flags if run.returncode == 0 else []


class LinkImageFetchHarnessTest(unittest.TestCase):
    def run_harness(self, spiram: bool, p4_vector: str | None = None) -> None:
        cc = _cc_command()
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            binary = tmp / "link_image_fetch_harness"
            wrapped_source = tmp / "image_fetch.c"
            wrapped_source.write_text(
                '#include "image_fetch_alloc.h"\n'
                f'#include "{ROOT / "main" / "image_fetch.c"}"\n'
            )
            sanitizer_flags = _sanitizer_flags(cc, tmp)
            p4 = []
            if p4_vector is not None:
                (tmp / "jpeg_vector.h").write_text(p4_vector)
                p4 = [
                    "-DCONFIG_IDF_TARGET_ESP32P4=1",
                    "-I",
                    str(tmp),
                    "-I",
                    str(ROOT / "components" / "muse"),
                    str(ROOT / "components" / "muse" / "tjpgd" / "tjpgd.c"),
                ]
            compile_cmd = [
                *cc,
                "-std=c11",
                "-D_GNU_SOURCE",
                "-Wall",
                "-Wextra",
                # The fake ESP_LOG macros drop their arguments.
                "-Wno-unused-parameter",
                "-Wno-unused-variable",
                "-g",
                "-O1",
                *sanitizer_flags,
                "-DLINK_FAKE_CUSTOM_TASKS",
                "-DLINK_FAKE_CUSTOM_HEAP_CAPS",
                f"-DCONFIG_SPIRAM={int(spiram)}",
                "-I",
                str(ROOT / "tests" / "image_fetch_fakes"),
                "-I",
                str(ROOT / "tests" / "link_fakes"),
                "-I",
                str(ROOT / "main"),
                *p4,
                str(ROOT / "tests" / "link_image_fetch_harness.c"),
                str(wrapped_source),
                "-o",
                str(binary),
            ]
            compile_proc = subprocess.run(
                compile_cmd,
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

            env = os.environ.copy()
            if sanitizer_flags:
                env["ASAN_OPTIONS"] = "detect_leaks=1:abort_on_error=1"
                env["UBSAN_OPTIONS"] = "halt_on_error=1"
            run_proc = subprocess.run(
                [str(binary)],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                env=env,
            )
            self.assertEqual(
                run_proc.returncode,
                0,
                msg=run_proc.stdout + run_proc.stderr,
            )

    def test_downloads_and_memory_without_psram(self) -> None:
        self.run_harness(False)

    def test_downloads_and_memory_with_psram(self) -> None:
        self.run_harness(True)

    def test_p4_decodes_and_shrinks_jpegs_with_its_own_tjpgd(self) -> None:
        # The P4's ROM has no decoder: image_fetch.c takes LVGL's R0.03 from
        # components/muse/tjpgd, whose callbacks, work pool and pixel order
        # differ from the ROM's, and which can't scale, so image_fetch.c
        # shrinks what it puts out. On the harness's 48x32 screen: colours
        # along the top, greys and a dark blue below, at full size; then
        # JPEGs that need 1/2 (cut short at the right and bottom, mid-square),
        # 1/4 and 1/8, with every block a different colour. Each is drawn from
        # a URL and from the VM. The P4 panels have PSRAM, and this build runs
        # the other cases too.
        y_steps = (0, 12, -12, 24)
        jpeg, pixels = flat_jpeg(
            [[(220, 40, 40), (40, 200, 60), (40, 60, 220)],
             [(128, 128, 128), (240, 240, 240), (20, 20, 90)]],
            y_steps,
        )
        vectors = [("48x32 at full size", jpeg, 1, pixels)]
        for cols, rows, size, scale in ((6, 4, (91, 61), 2), (12, 8, None, 4), (24, 16, None, 8)):
            jpeg, pixels = flat_jpeg(mcu_grid(cols, rows), y_steps, size)
            vectors.append((f"{len(pixels[0])}x{len(pixels)} at 1/{scale}", jpeg, scale, shrunk(pixels, scale)))
        self.run_harness(True, p4_vector=jpeg_vector_header(vectors))


if __name__ == "__main__":
    unittest.main()
