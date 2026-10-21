<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# UI simulator

This is a desktop preview of the Muse interface in a 412 x 412 SenseCAP
Watcher window, or with `--board p4-4b` a 720 x 720 Waveshare
ESP32-P4-WIFI6-Touch-LCD-4B one. It compiles the production `muse_ui.c`,
state and text code, the avatar renderer (Muse drawn with LVGL's shapes,
`avatar/muse_vector.c`, as on the P4 panels) and, for the 720 x 720 board,
the home pages (`components/muse_home`). SDL supplies the display, mouse input, and timing
while small host adapters stand in for ESP-IDF, FreeRTOS, Wi-Fi, Bluetooth,
Link, settings, and power services.

The simulator is intended for fast UI work and repeatable screenshots. It does
not emulate the ESP32-S3 CPU, the Watcher's Himax camera, audio hardware,
Bluetooth radio, memory pressure, or power timing. Those paths still need a
firmware build and final testing on a device.

## Build

The simulator supports Linux and macOS. The host needs CMake 3.24 or newer,
Ninja, GCC or Clang with C11 and C++ support (LVGL's ThorVG is C++), and
Python 3.9 or newer for the tests. ESP-IDF is not required.

On Debian or Ubuntu, install the build tools with:

```sh
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build python3
```

On a Mac, install the Xcode command-line tools and the remaining tools with
[Homebrew](https://brew.sh/):

```sh
xcode-select --install
brew install cmake ninja python
```

`xcode-select --install` can report that the tools are already installed. The
same build commands work on Apple silicon and Intel Macs and produce a native
binary; Rosetta and ESP-IDF are not needed.

From the repository root:

```sh
cmake -S esp32/simulator -B esp32/simulator/build -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug
cmake --build esp32/simulator/build --parallel
```

CMake uses a compatible system SDL2 (2.26 or newer) when available and
otherwise downloads the pinned SDL 2.32.10 archive. By default it always downloads pinned LVGL
9.6.0 because the production UI needs version-specific private APIs and the
fonts and drivers enabled by this simulator's configuration. Set
`-DMUSE_SIM_FETCH_DEPS=OFF` only when both compatible system packages are
available and LVGL was built with that configuration. After one successful
fetch, CMake's
`-DFETCHCONTENT_FULLY_DISCONNECTED=ON` option reuses the populated dependency
cache without network access. Installing SDL2 with Homebrew is optional.

## Automated tests

After the normal build, run the deterministic headless tests with:

```sh
ctest --test-dir esp32/simulator/build --output-on-failure
```

CTest uses SDL's dummy video driver, validates command-line and scenario error
handling, renders every included scenario twice on each board, and checks that
each pair of framebuffer captures is identical while different scenarios and
boards remain distinct. It also checks each board's layout: a 256 px Muse on
the Watcher, a 512 px one on the 4B, and where each sits, which moves with the
captions. The scenarios in `tests/scenarios/home/` run on `p4-4b` only: each
of the five home pages, the swipes both ways and the assistant: a talk on the
home pages that raises the voice sheet over Home (`talk`), the sheet while
Muse thinks and speaks, a hold on the orb in the Home header (`hold`, after
which the sheet waits with the name `name=` gave it), a barge-in by a hold on
the orb after the sheet was sent away (`bargein_dismissed`) or after a turn
that began on the face (`bargein_face_turn`), a barge-in from a button after
the sheet was sent away, which stays on the pages with the sheet down
(`bargein_button`), the sheet sent away by a drag down (`assist_dismiss`),
the sheet gone 8 s after a turn (`return`, and then the Dimmer:
`return_dimmer`), a turn on the face, opened from the pages, that goes back
to them (`face_return`), the face after a turn on the sheet
(`sheet_then_face`) and a talk while the pages still slide in
(`slide_talk`).

The simulator logs each touch-talk edge with the simulated time, and ends
each headless run with a line such as `end: pages, sheet up, page 34x5`: the
screen, the voice sheet and the reply's page (`muse_state_page()`). Each hold
must give one press and, no sooner than the hold's length, its release. The
scenarios with the sheet up must end on the pages with it up, the orb out of
the header and the sheet's five-line page; `sheet_then_face` and
`face_return` on the face's page; `slide_talk` on the face. Pairs that differ
only in the reply (`assist_speaking`, `assist_speaking_reply`), the voice
level (`talk`, `talk_quiet`) or the last words kept once Muse is idle
(`assist_last_words`, `assist_last_words_other`) must look different. The orb
in the Home header moves all the time, so the scenarios that end where
another does are compared with its slot blacked out: `return`,
`assist_dismiss`, `face_return` and the swipe that opens the pages must end on
`home.txt`'s pixels but for the orb, which must be back in the header (the
middle of its slot shows hundreds of colours then, a handful once it has left
for the sheet), and the swipe on to the Dimmer on `dimmer.txt`'s;
`return_dimmer` must end on exactly `dimmer.txt`'s pixels, the orb in Home's
header rather than left over the page. The swipe back lands on the animated
face, so it's checked like the rest: the same pixels twice, and different
from every other scenario.

For a checked build with AddressSanitizer and UndefinedBehaviorSanitizer:

```sh
cmake -S esp32/simulator -B esp32/simulator/build-asan -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DMUSE_SIM_SANITIZERS=ON
cmake --build esp32/simulator/build-asan --parallel
ctest --test-dir esp32/simulator/build-asan --output-on-failure
```

On macOS, these checks run without leak detection because Apple Clang's
AddressSanitizer runtime does not support it. Linux also enables leak detection.

## Interactive preview

Run this from a terminal in a logged-in Linux or macOS desktop session:

```sh
./esp32/simulator/build/muse_simulator
```

Pass `--board p4-4b` for the 720 x 720 Waveshare ESP32-P4-WIFI6-Touch-LCD-4B
instead of the default Watcher. The flag works for headless and scripted runs
too.

On `p4-4b` the home pages sit beside the face: drag right on the face to open
them, and drag left and right between Home, Dimmer, Climate, Settings and the
Effects lab. A drag right past Home, or left past the lab, goes back to the
face. On the pages, Space (a talk), or holding the orb in the middle of the
Home header with the mouse, raises the voice sheet over the page; it goes 8
seconds after the turn is over (F2 for idle), or at a click outside it or a
drag down. A talk on the face stays there, and once it's over and 8 seconds
pass without a click, the panel goes back to the home pages if the face was
opened from them. They bake for a moment after the window opens, and the
window starts on the face;
`--scenario` with `page=home` starts on them, as `CONFIG_MUSE_HOME_BOOT_TO_HOME`
does on the 86 panel. The pages here use a fake home that carries out every
change at once.

Mouse input acts as touch. The keyboard controls the common UI states:

| Key | Action |
|---|---|
| F1 ... F7 | Boot, idle, listening, thinking, speaking, error, and off |
| H | Happy idle animation |
| Space, held | Listen while held, then switch to thinking |
| `+` / `-` | Raise or lower the audio level |
| `[` / `]` | Lower or raise turn progress |
| S | Toggle sleep |
| P | Save `muse-simulator.ppm` in the current directory |
| Esc | Quit |

Run `muse_simulator --help` for the same controls and all command-line
options. On a MacBook, hold Fn or the Globe key while pressing F1 through F7
unless macOS is configured to use those keys as standard function keys.

For a quick manual smoke test:

1. Confirm that a fixed-size 412 x 412 `Muse Gadget Simulator` window opens.
2. Press F3 for listening mode, then use `+` and `-` to change the level meter.
3. Hold Space to listen and release it to enter thinking mode; the progress
   ring should become a moving segment.
4. Press F5 for speaking mode and use `+` and `-` to animate the mouth.
5. Press H and confirm that the avatar performs the happy animation.
6. Press S to sleep, then click the dark window to wake it.
7. Drag left across the window to open the settings placeholder and drag right
   to return to the avatar. Settings controls are not implemented in the simulator.
8. Press P and confirm that `muse-simulator.ppm` appears in the current
   directory, then press Esc to quit.

An included scenario can also initialize a visible interactive session:

```sh
./esp32/simulator/build/muse_simulator \
  --scenario esp32/simulator/tests/scenarios/pairing.txt
```

An interactive window requires a display session. Use `--headless` when
running over SSH or in CI.

## Scripted and headless runs

A scenario is a text file containing one `key=value` setting per line. Blank
lines and lines beginning with `#` are ignored. Settings are applied in file
order, so `advance` can render an intermediate state before the next change.

```text
face=thinking
caption=Finding a good answer...
progress=0.65
battery=72
usb=false
wifi=connected
ble=connected
paired=true
link=online
advance=800
```

Render it without a display server and save the final composited simulator
display as a binary PPM image:

```sh
./esp32/simulator/build/muse_simulator \
  --headless \
  --scenario esp32/simulator/tests/scenarios/thinking.txt \
  --run-ms 250 \
  --screenshot thinking.ppm
```

Supported scenario keys are:

- `face`: `boot`, `idle`, `listening`, `thinking`, `speaking`, `error`, `off`,
  or `happy`
- `caption`, `level`, `progress`, `battery`, `battery_mv`, `usb`, `charging`,
  and `asleep`
- `wifi`: `off`, `no_network`, `connecting`, `connected`, `failed`, or
  `not_nearby`
- `ble`: `off`, `advertising`, or `connected`; plus `passkey` and `paired`
- `link`: `boot`, `unpaired`, `pairing`, `confirm`, `connecting`, `online`,
  `offline`, or `error`
- `speaker`, `brightness`, and `advance` in milliseconds
- `page`: `home`, `dimmer`, `climate`, `settings`, or `lab`, on `p4-4b` only:
  slides to that home page, once the pages have baked (give it an `advance`)
- `drag`: `X0,Y0,X1,Y1`, a finger drag in window pixels, sent as SDL mouse
  events over 160 ms, so it takes the same path as one in the window
- `hold`: `X,Y,MS`, a finger held still for `MS` ms, the same way: on the orb
  in the Home header (360,68 on `p4-4b`) it talks, its press listening and
  its release thinking, as Space does (each edge logged with the simulated
  time)
- `name`: the assistant's name, the voice sheet's title between turns
  (`CONFIG_MUSE_ASSISTANT_NAME`, "Assistant" by default)

Invalid options and scenario values return a nonzero exit status and identify
the bad line.

See [THIRD_PARTY.md](THIRD_PARTY.md) for the desktop dependency versions and
licenses.
