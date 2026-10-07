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

# muse_home

The room panel's five pages (Home, Dimmer, Climate, Settings and the Effects
lab) on the Waveshare P4 panels, on a screen of their own beside Muse's face,
and the entity store behind them. `CONFIG_MUSE_HOME_PANEL` turns them on; it's
on by default on both P4 panels, and the 86 panel starts on the Home page
(`CONFIG_MUSE_HOME_BOOT_TO_HOME`) once it's paired: until then the face
stays, with the name the Muse app pairs by.

| Where | What |
|---|---|
| Face | swipe right: the Home page |
| Home page | swipe right: back to the face |
| Last page | swipe left: back to the face |
| Anywhere | a talk (the BOOT button, or the face's talk button) shows the face; once the turn is over and the screen has rested `CONFIG_MUSE_HOME_RETURN_S` seconds (8), the pages come back, if the face was opened from them or the panel starts on them |

## Layout

| Path | What | Source |
|---|---|---|
| `src/` | the pages: theme, caches, navigation, springs, the entity model, the five screens | copied unchanged from the desktop simulator (`~/muse-sdk/lvgl-sim-p4/src`) by `tools/muse/sync_home.sh` |
| `muse_home.c` | starts the pages and bakes them in chunks from an LVGL timer | here |
| `muse_home_store.c` | the entity store (`include/muse_home.h`), in place of the simulator's `fake_backend.c` | here |
| `port/pace_device.c` | the clock and refresh hooks the pages use (`src/pace_api.h`): `esp_timer`, real refreshes, no frame-time model | here |
| `port/model_extra.h` | the board's own entities after the demo ones: the 86 panel's relays | here |
| `port/lv_svg_render_fix.h` | lets LVGL 9.6's SVG renderer build without a warning (see the file) | here |
| `assets/` | Inter Medium and SemiBold, LVGL's "approve" Lottie sample; turned into C arrays at build time by `muse_home_assets.cmake` | see `assets/README.md` |

Don't edit `src/` here: change the simulator, check it there (`make`, `make
lint`, `--selftest`, `--sdl-selftest`, `make shots`), then run
`tools/muse/sync_home.sh`, which copies the files and prints the diff.
`tools/muse/sync_home.sh --check` only prints it and fails when they differ.

The pages need LVGL features the face doesn't: snapshots, float coordinates,
vector graphics with ThorVG (SVG icons, a Lottie), Tiny TTF, complex
gradients with eight stops, a shadow cache and 32 KB draw-thread stacks. The
P4 overlays (`devices/sdkconfig.muse-waveshare-p4-*`) turn them on, as does
the desktop simulator's `lv_conf.h`.

## Start-up and memory

`muse_ui.c` gives the pages a second screen and the touch device on a panel
at least 600 px wide. They bake on an LVGL timer, about 25 ms of work per run
with a frame for the face in between: theme and fonts, the wallpaper and its
blur, the five pages, then one glass crop at a time. The boot log shows how
long that took and a table of every bake (`muse_home: pages ready in ...`).
In the simulator the caches take about 10 MB at RGB565 (the P4 overlays'
format), all in PSRAM through Muse's LVGL allocator, plus the panel's frame
buffers. Neither the bake time nor the memory has been measured on the P4.

`CONFIG_MUSE_P4_TEAR_MODE` picks how LVGL draws into the panel: two frame
buffers drawn in place (the default with the pages, as the simulator was
calibrated) or the adapter's three buffers fed by partial ones. The pages
copy the screen for a slide only when one buffer holds all of it, so both
work.

## Entity store

Entities have Home Assistant style ids: the demo home's ten (`light.ceiling`,
`switch.coffee`, `fan.purifier`, `cover.blinds`...), the 86 panel's
`switch.relay_1` and `switch.relay_2`, and `climate.thermostat` for the
setpoint. `include/muse_home.h` has the API:

- `muse_home_request(id, on, level, setpoint_x10, src)` asks for a change and
  `muse_home_report(...)` gives a backend's confirmed state. Both queue and
  never block, from any task. A 20 ms LVGL timer drains the queues: it calls
  the backend registered for the id's prefix (`muse_home_add_backend`), sets
  the pages' `lv_subject_t`s from reports and calls the listeners
  (`muse_home_add_listener`). Nothing touches a subject off the LVGL task.
- The pages' own taps and drags go through the store as
  `MUSE_HOME_SRC_UI`, so a card shows what the backend confirmed. An entity
  without a backend takes a request at once. `model_toggle()` and
  `model_set_level()` always send `MUSE_HOME_SRC_UI`: call them only from a
  touch handler, never from firmware or a command.
- `muse_home_get(id, &entity)` reads the confirmed state from any task.

`components/muse/muse_home_relays.c` is the relays' backend. The relay cards
are `confirm_on` (`port/model_extra.h`): one closes its relay only after a
600 ms hold, shown by a ring around its icon, and a tap opens it, so a wipe or
a stray touch never closes one. A card's request goes through
`muse_relays_set()`, so the 500 ms limit on closing, the optional interlock
(`CONFIG_MUSE_RELAYS_INTERLOCK`) and the restore state all apply. The card
always shows the relay's real state: after a refused tap, and after a change
on the Relays page in settings. The backend takes only `MUSE_HOME_SRC_UI`: only a person closes a relay (`AGENTS.md`,
"The 86 panel's relays").

## The AI link (not implemented)

How Muse would reach the store once it's wanted, following "Adding a
command" in `AGENTS.md`:

1. Advertise two commands in `build_register_json()` in
   `main/noise_control.cpp` with `add_command()`: `home.list`, no parameters,
   returning each entity's id, name, kind and state; and `home.set`, with a
   required `id` and optional `on`, `level` and `setpoint`.
2. Handle both in `on_ws_command()` in `main/app.c`. `home.list` reads
   `muse_home_count()` and `muse_home_get_index()`. `home.set` checks every
   parameter's presence, type and range, then calls
   `muse_home_request(id, on, level, setpoint, MUSE_HOME_SRC_AI)` and answers
   with its result. Both are quick, so neither needs a task of its own.
3. Gate both on `CONFIG_MUSE_HOME_PANEL`, keep the descriptions short
   (`link.register` is at most 8 KB), and add a host test in `tests/`.

The relay backend refuses `MUSE_HOME_SRC_AI`. Letting Muse switch a relay is
a separate decision: it needs the user's explicit say-so and its own
confirmation path, not just a new command.

## Not verified

Everything here has run in the desktop simulators only. On the P4: the bake
time and PSRAM high-water mark, frame times against the simulator's
estimates, the frame time of the live face-to-Home slide (both screens
redrawn each frame; `CONFIG_MUSE_HOME_SLIDE_MS=0` switches at once if it's
too slow), the polled GT911's touch latency, the screen copy in both tear
modes, ThorVG's stack use in the draw threads, and the relay cards with the
relays' real active level. The clock on the Home page shows 12:00 until the
system time is set, and nothing in the firmware sets it yet.
