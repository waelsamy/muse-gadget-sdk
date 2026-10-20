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

"""Move a static library's zero-initialised data to PSRAM.

  ext_ram_bss.py OBJDUMP OBJCOPY LIBRARY

Renames every .bss.NAME section in LIBRARY to .ext_ram.bss.NAME, which the
ESP-IDF linker script places in PSRAM (and zeroes at boot) when
CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY is on: what EXT_RAM_BSS_ATTR does
for one variable, for the room panel's sources, which are the simulator's and
carry no attributes. Initialised data (.data, spinlocks among it) stays put.
Running it twice changes nothing.
"""
import re
import subprocess
import sys


def main():
    objdump, objcopy, lib = sys.argv[1:4]
    listing = subprocess.run([objdump, "-h", lib], capture_output=True, text=True, check=True).stdout
    names = sorted(set(re.findall(r"^\s*\d+\s+(\.bss\.\S+)", listing, re.M)))
    if not names:
        return
    args = []
    for name in names:
        args += ["--rename-section", f"{name}=.ext_ram{name}"]
    subprocess.run([objcopy, *args, lib], check=True)


if __name__ == "__main__":
    main()
