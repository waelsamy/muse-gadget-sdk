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

# TJpgDec for chips without the ROM decoder

ChaN's Tiny JPEG Decompressor, for `main/image_fetch.c` on chips whose ROM
has no JPEG decoder.

| | |
|---|---|
| Upstream | http://elm-chan.org/fsw/tjpgd/, as LVGL 9 vendors it in `src/libs/tjpgd/` |
| Version | R0.03 (2021) |
| License | ChaN's own: free for any use, keep the copyright notice. See [`LICENSE.txt`](LICENSE.txt). |

## What's upstream and what's ours

| File | From | License |
|---|---|---|
| `tjpgd.c`, `tjpgd.h`, `tjpgdcnf.h` | LVGL 9.5's copy, without its `lv_conf_internal.h` include and `LV_USE_TJPGD` guards | ChaN |
| `LICENSE.txt` | the notice from `tjpgd.c`'s header | ChaN |
| `README.md` | Meta | Apache-2.0 |

Don't restyle the three source files or give them a Meta header.

LVGL changed two things in ChaN's code, and `image_fetch.c` allows for both on
the P4:

- It puts out each pixel as B, G, R; ChaN's and the ROM's put out R, G, B.
- It took the descaler out: `jd_decomp` refuses any scale but 0, whatever
  `JD_USE_SCALE` says. `image_fetch.c` decodes at full size, and its output
  callback shrinks each block by averaging, as the ROM's decoder does.

## Where it's used

The ESP32-P4's ROM has no JPEG decoder, so `components/muse/CMakeLists.txt`
compiles `tjpgd.c` for the P4 only (`CONFIG_IDF_TARGET_ESP32P4`), and
`main/image_fetch.c` includes `tjpgd/tjpgd.h` there. Other chips keep the one
in their ROM (`rom/tjpgd.h`), an older release (R0.01) whose callbacks take
and return `UINT` and `BYTE`; R0.03's take `size_t` and `uint8_t`, and its
output callback returns `int`. `image_fetch.c` picks the types by target, and
`tests/test_link_image_fetch.py` decodes JPEGs with this copy, at full size
and shrunk to 1/2, 1/4 and 1/8.
