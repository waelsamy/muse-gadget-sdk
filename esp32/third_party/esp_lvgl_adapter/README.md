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

# esp_lvgl_adapter

Espressif's LVGL display and input adapter, which the boards in
`components/muse/idf_component.yml`'s `espressif/esp_lvgl_adapter` rule use.
It's vendored so it builds against LVGL 9.6 without warnings.
`components/muse/idf_component.yml` points the registry dependency here with
`override_path`, so the BSPs that depend on it get this copy too.

It lives outside `components/` on purpose: ESP-IDF reads the manifest of every
component there, so the adapter would pull LVGL into the Link-only builds.

| | |
|---|---|
| Upstream | https://github.com/espressif/esp-iot-solution/tree/master/components/display/tools/esp_lvgl_adapter |
| Version | 0.6.4 (registry `espressif/esp_lvgl_adapter`, commit `5d75f3f0dc499d9ed4b69284a3741187c2b75a70`) |
| License | Apache-2.0. See [`LICENSE`](LICENSE). |

## What's upstream and what's ours

| File | From | License |
|---|---|---|
| `CMakeLists.txt`, `Kconfig`, `LICENSE`, `idf_component.yml`, `include/`, `src/` | upstream, unmodified except below | Apache-2.0 |
| `src/display/bridge/v9/lvgl_ppa_accel_v9.c` | upstream, modified by Meta: drops four includes of headers LVGL 9.6 deprecated (`src/draw/lv_draw.h`, `src/draw/lv_draw_buf.h`, `stdlib/lv_mem.h`, `misc/lv_color.h`), which `lvgl.h` and `lvgl_private.h` already cover | Apache-2.0 |
| `README.md` | Meta | Apache-2.0 |

Upstream's tests, benchmark, documentation and PPA patch are left out.

## Updating

1. Copy `CMakeLists.txt`, `Kconfig`, `LICENSE`, `idf_component.yml`,
   `include/` and `src/` from the new release, keeping its file headers.
2. Build a P4 board (`tools/muse/board.sh build p4-4b`) and fix any LVGL
   deprecation warnings again; record each change in the table above.
3. Update the version in `components/muse/idf_component.yml` and above.
