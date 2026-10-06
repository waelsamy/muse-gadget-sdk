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

# Home page assets

Third-party files the home pages embed. Each keeps its upstream license;
`../muse_home_assets.cmake` turns them into the C arrays `src/theme.c` and
`src/cache.c` name, at build time.

| File | What | From | License |
|---|---|---|---|
| `Inter-Medium.ttf`, `Inter-SemiBold.ttf` | Inter 4.1, every text on the pages (Tiny TTF) | https://github.com/rsms/inter, `extras/ttf/` of the 4.1 release | SIL Open Font License 1.1, see [`OFL.txt`](OFL.txt) |
| `lottie_approve.json` | the green check on the Settings page and in the Effects lab | LVGL v9.6.0, `examples/widgets/lottie/lv_example_lottie_approve.json` (commit `80ca777e`) | MIT, see [`LVGL-LICENCE.txt`](LVGL-LICENCE.txt) |

The fonts are the files the desktop simulator embeds (byte for byte; SHA-256
`97ad806f…a872` and `78a843fa…cde3`). The Lottie array gets a terminating NUL,
as LVGL's own example array has.
