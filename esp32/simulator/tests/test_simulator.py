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

"""Headless smoke and deterministic framebuffer tests for the UI simulator."""

from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
SCENARIOS = tuple(sorted((HERE / "scenarios").glob("*.txt")))
# The home pages (page=), on the boards wide enough for them.
HOME_SCENARIOS = tuple(sorted((HERE / "scenarios/home").glob("*.txt")))
HOME_BOARDS = ("p4-4b",)
# --board profiles: the framebuffer's size and the layout the UI reports,
# Muse's size and how far its centre sits from the screen's (+ is down).
# Muse sits on top of the captions, so the offset moves with them: the 4B's
# 512 px Muse has them pinned near the bottom, the round Watcher its own.
BOARDS = {
    "watcher": {"size": 412, "geometry": "412x412, 256 px Muse -25 px off centre"},
    "p4-4b": {"size": 720, "geometry": "720x720, 512 px Muse +20 px off centre"},
}
# The orb in the Home header moves all the time, so scenarios that end where
# another does are compared without it: its slot, x0, y0, x1, y1 (exclusive),
# scr_home_assist_box()'s 96 px at (312, 20) and ASSIST_SLOT_PAD's 16 px round it.
ORB_SLOT = (296, 4, 424, 132)


def read_ppm(path: Path, size: int) -> bytes:
    raw = path.read_bytes()
    header = f"P6\n{size} {size}\n255\n".encode()
    assert raw.startswith(header), f"{path}: wrong PPM header"
    pixels = raw[len(header) :]
    assert len(pixels) == size * size * 3, f"{path}: truncated framebuffer"
    assert len(set(pixels)) > 8, f"{path}: framebuffer has too few colours"
    return pixels


def masked(pixels: bytes, size: int) -> str:
    """The framebuffer's hash with the orb's slot blacked out."""
    x0, y0, x1, y1 = ORB_SLOT
    out = bytearray(pixels)
    for y in range(y0, y1):
        out[(y * size + x0) * 3 : (y * size + x1) * 3] = bytes((x1 - x0) * 3)
    return hashlib.sha256(out).hexdigest()


def render(
    binary: Path, scenario: Path, output: Path, board: str
) -> tuple[str, str, subprocess.CompletedProcess[str]]:
    env = {**os.environ, "SDL_VIDEODRIVER": "dummy", "SDL_AUDIODRIVER": "dummy"}
    proc = subprocess.run(
        [
            str(binary),
            "--headless",
            "--board",
            board,
            "--scenario",
            str(scenario),
            "--run-ms",
            "200",
            "--screenshot",
            str(output),
        ],
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=60,
    )
    assert proc.returncode == 0, f"{board}/{scenario.name}:\n{proc.stdout}\n{proc.stderr}"
    size = BOARDS[board]["size"]
    pixels = read_ppm(output, size)
    return hashlib.sha256(pixels).hexdigest(), masked(pixels, size), proc


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", type=Path, required=True)
    args = parser.parse_args()
    binary = args.binary.resolve()
    assert binary.is_file(), binary
    assert SCENARIOS, "no simulator scenarios found"

    with tempfile.TemporaryDirectory(prefix="muse-simulator-test-") as tmp:
        tmp_path = Path(tmp)
        hashes: dict[str, str] = {}
        for board, want in BOARDS.items():
            for scenario in SCENARIOS:
                tag = f"{board}-{scenario.stem}"
                first, _, proc = render(binary, scenario, tmp_path / f"{tag}-1.ppm", board)
                second, _, _ = render(binary, scenario, tmp_path / f"{tag}-2.ppm", board)
                assert first == second, f"{tag}: framebuffer is not deterministic"
                hashes[tag] = first
                # Each board keeps its layout.
                assert want["geometry"] in proc.stderr, f"{tag}: unexpected UI geometry:\n{proc.stderr}"

        assert HOME_SCENARIOS, "no home page scenarios found"
        for board in HOME_BOARDS:
            without_orb: dict[str, str] = {}
            logs: dict[str, str] = {}
            for scenario in HOME_SCENARIOS:
                tag = f"{board}-home-{scenario.stem}"
                first, first_masked, proc = render(binary, scenario, tmp_path / f"{tag}-1.ppm", board)
                second, _, _ = render(binary, scenario, tmp_path / f"{tag}-2.ppm", board)
                assert first == second, f"{tag}: framebuffer is not deterministic"
                assert "pages ready" in proc.stderr, f"{tag}: the home pages never baked:\n{proc.stderr}"
                hashes[tag] = first
                without_orb[scenario.stem] = first_masked
                logs[scenario.stem] = proc.stderr

            # The assistant is on, by its default name.
            assert "assistant on the home pages: Assistant" in logs["home"], logs["home"]
            # A hold on the header's orb gives the talk edges the face's
            # microphone would (polled here as the input task does).
            assert "touch talk: press" in logs["hold"] and "touch talk: release" in logs["hold"], logs["hold"]
            # A turn on the home pages raises the voice sheet over Home.
            for path in ("talk", "assist_thinking", "assist_speaking", "hold"):
                assert without_orb[path] != without_orb["home"], f"{board}: no voice sheet in {path}"

            # Each of these ends where another scenario does, but for the orb:
            # the sheet gone after a turn on the home pages, or sent away; the
            # face's return after a turn there; a swipe on the face on Home; a
            # swipe on Home in the Dimmer.
            for path, same in (("return", "home"), ("assist_dismiss", "home"), ("face_return", "home"),
                               ("swipe_open", "home"), ("swipe_next", "dimmer")):
                hashes.pop(f"{board}-home-{path}")
                assert without_orb[path] == without_orb[same], f"{board}: {path} didn't end as {same}"

        assert len(set(hashes.values())) == len(hashes), f"scenarios rendered identically: {hashes}"

        # Showing shutdown must not lock subsequent preview state selections.
        after_off = tmp_path / "after-off.txt"
        after_off.write_text("face=off\n" + (HERE / "scenarios/listening.txt").read_text())
        recovered, _, _ = render(binary, after_off, tmp_path / "after-off.ppm", "watcher")
        assert recovered == hashes["watcher-listening"], "Off prevented the next preview state"

        invalid = tmp_path / "invalid.txt"
        # page= needs a board with the home pages: the default Watcher has none.
        for setting in ("face=definitely-not-a-mode", "level=nan", "page=kitchen", "page=home", "hold=1,2",
                        "hold=1,2,-5", "name="):
            invalid.write_text(f"{setting}\n")
            proc = subprocess.run(
                [str(binary), "--headless", "--scenario", str(invalid)],
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                timeout=10,
            )
            assert proc.returncode == 2
            assert "unsupported or invalid setting" in proc.stderr

        proc = subprocess.run(
            [str(binary), "--headless", "--board", "definitely-not-a-board"],
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=10,
        )
        assert proc.returncode == 2
        assert "unknown board" in proc.stderr

    for name, digest in sorted(hashes.items()):
        print(f"{name}: {digest}")


if __name__ == "__main__":
    main()
