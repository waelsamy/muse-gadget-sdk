# TJpgDec for targets without the ROM decoder

`tjpgd.c`, `tjpgd.h`, `tjpgdcnf.h` are Tiny JPEG Decompressor R0.03
(C)ChaN, 2021 — the copy LVGL 9 vendors under `src/libs/tjpgd/`, with
only the LVGL-isms removed (`lv_conf_internal.h` include and the
`LV_USE_TJPGD` guards). Same API as the S3/C3/H2 ROM `rom/tjpgd.h`.

The ESP32-P4 ROM has no JPEG decoder, so the `muse` component compiles
this file on P4 only (`idf_component.yml`/CMake gate) and
`main/image_fetch.c` includes `tjpgd/tjpgd.h` there. Other targets keep
using the ROM decoder.

License: see LICENSE.txt (free for any use; keep the copyright notice).
