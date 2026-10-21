#!/bin/bash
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

# Copy the room panel's portable sources from the desktop simulator into
# components/muse_home/src/, unchanged, and show what changed:
#   tools/muse/sync_home.sh [--check] [SIM_DIR]
# SIM_DIR is the simulator checkout (default: $MUSE_HOME_SIM, else
# ~/muse-sdk/lvgl-sim-p4). --check only shows the differences and exits 1 if
# there are any. main.c, pace.c, pace.h, fake_backend.c, fake_assist.[ch] and
# the Home Assistant transports and fakes (ha_ws_desktop.[ch], fake_ha.[ch],
# fake_ui_ha.[ch]) are the desktop's and stay behind: muse_home brings its
# own clock (port/pace_device.c), entity store (muse_home_store.c) and Home
# Assistant transport (port/ha_port.c). The assistant's surfaces (assist,
# presence, the dot and the orb) are copied because the pages call them; the
# device builds the orb in with CONFIG_MUSE_HOME_ASSIST, at two sizes (UI_ORB
# and ORB_BAKE_MASK in CMakeLists.txt). Nothing is copied
# unless every file is there, src/ has no file the simulator lacks, and the
# simulator's `make lint` passes.
set -euo pipefail
check=0
if [ "${1:-}" = "--check" ]; then
    check=1
    shift
fi
sim=${1:-${MUSE_HOME_SIM:-$HOME/muse-sdk/lvgl-sim-p4}}
root=$(cd "$(dirname "$0")/../.." && pwd)
dst=$root/components/muse_home/src
files="assist.c assist.h cache.c cache.h ha.c ha.h model.c model.h motion.c motion.h nav.c nav.h orb.c orb.h
       pace_api.h presence.c presence.h presence_dot.c room_picker.c scr_dimmer.c scr_home.c scr_lab.c
       scr_settings.c scr_thermo.c theme.c theme.h ui.c ui.h"
desktop="main.c pace.c pace.h fake_backend.c fake_assist.c fake_assist.h ha_ws_desktop.c ha_ws_desktop.h fake_ha.c
         fake_ha.h fake_ui_ha.c fake_ui_ha.h"
listed() { case " $(echo $2) " in *" $1 "*) return 0 ;; esac; return 1; }
[ -d "$sim/src" ] || { echo "no simulator sources in $sim/src" >&2; exit 2; }
for f in $files; do
    [ -f "$sim/src/$f" ] || { echo "missing $sim/src/$f" >&2; exit 2; }
done
for f in "$sim"/src/*.[ch]; do
    [ -e "$f" ] || continue
    name=$(basename "$f")
    listed "$name" "$files $desktop" || echo "warning: $name is in the simulator but not in sync_home.sh's lists" >&2
done
stray=0
for f in "$dst"/*; do
    [ -e "$f" ] || continue
    name=$(basename "$f")
    listed "$name" "$files" || { stray=1; echo "not in the simulator: $name (remove it, or add it there)"; }
done
if [ $check = 0 ]; then
    [ $stray = 0 ] || { echo "nothing copied" >&2; exit 1; }
    make -s -C "$sim" lint || { echo "the simulator's lint fails: nothing copied" >&2; exit 1; }
fi
mkdir -p "$dst"
changed=$stray
for f in $files; do
    if ! cmp -s "$sim/src/$f" "$dst/$f"; then
        changed=1
        diff -u --label "muse_home/src/$f" --label "sim/src/$f" "$dst/$f" "$sim/src/$f" 2>/dev/null \
            || [ -f "$dst/$f" ] || echo "new: $f"
        [ $check = 1 ] || cp "$sim/src/$f" "$dst/$f"
    fi
done
if [ $changed = 0 ]; then
    echo "muse_home/src matches $sim/src"
elif [ $check = 1 ]; then
    exit 1
else
    echo "copied from $sim/src"
fi
