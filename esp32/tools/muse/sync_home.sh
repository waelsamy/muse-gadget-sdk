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
# there are any. main.c, pace.c, pace.h and fake_backend.c are the desktop's
# and stay behind: muse_home brings its own clock (port/pace_device.c) and
# entity store (muse_home_store.c).
set -uo pipefail
check=0
if [ "${1:-}" = "--check" ]; then
    check=1
    shift
fi
sim=${1:-${MUSE_HOME_SIM:-$HOME/muse-sdk/lvgl-sim-p4}}
root=$(cd "$(dirname "$0")/../.." && pwd)
dst=$root/components/muse_home/src
files="cache.c cache.h model.c model.h motion.c motion.h nav.c nav.h pace_api.h
       scr_dimmer.c scr_home.c scr_lab.c scr_settings.c scr_thermo.c theme.c theme.h ui.c ui.h"
[ -d "$sim/src" ] || { echo "no simulator sources in $sim/src" >&2; exit 2; }
mkdir -p "$dst"
changed=0
for f in $files; do
    [ -f "$sim/src/$f" ] || { echo "missing $sim/src/$f" >&2; exit 2; }
    if ! cmp -s "$sim/src/$f" "$dst/$f"; then
        changed=1
        diff -u --label "muse_home/src/$f" --label "sim/src/$f" "$dst/$f" "$sim/src/$f" 2>/dev/null \
            || [ -f "$dst/$f" ] || echo "new: $f"
        [ $check = 1 ] || cp "$sim/src/$f" "$dst/$f"
    fi
done
for f in "$dst"/*; do
    name=$(basename "$f")
    case " $(echo $files) " in
        *" $name "*) ;;
        *) changed=1; echo "not in the simulator: $name" ;;
    esac
done
if [ $changed = 0 ]; then
    echo "muse_home/src matches $sim/src"
elif [ $check = 1 ]; then
    exit 1
else
    echo "copied from $sim/src"
fi
