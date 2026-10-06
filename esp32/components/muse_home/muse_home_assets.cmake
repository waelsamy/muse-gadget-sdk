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

# The pages' fonts and Lottie sample as the C arrays they name (src/theme.c,
# src/cache.c): `const uint8_t <name>[]` and `const size_t <name>_size`.
# Shared by the firmware component and the desktop simulator.

set(MUSE_HOME_ASSETS_DIR "${CMAKE_CURRENT_LIST_DIR}/assets")

function(muse_home_embed out name file nul)
    file(READ "${file}" hex HEX)
    if(nul)
        string(APPEND hex "00")   # the Lottie parser reads a C string
    endif()
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
    string(REPEAT "0x..," 16 row)
    string(REGEX REPLACE "(${row})" "\\1\n" bytes "${bytes}")
    file(WRITE "${out}.tmp"
         "#include <stddef.h>\n#include <stdint.h>\n\n"
         "const uint8_t ${name}[] = {\n${bytes}\n};\n"
         "const size_t ${name}_size = sizeof(${name});\n")
    file(COPY_FILE "${out}.tmp" "${out}" ONLY_IF_DIFFERENT)
    file(REMOVE "${out}.tmp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${file}")
endfunction()

# Writes the arrays into `dir` and sets `var` to their sources.
function(muse_home_assets dir var)
    file(MAKE_DIRECTORY "${dir}")
    muse_home_embed("${dir}/inter_medium.c" inter_medium "${MUSE_HOME_ASSETS_DIR}/Inter-Medium.ttf" FALSE)
    muse_home_embed("${dir}/inter_semibold.c" inter_semibold "${MUSE_HOME_ASSETS_DIR}/Inter-SemiBold.ttf" FALSE)
    muse_home_embed("${dir}/lottie_approve.c" lv_example_lottie_approve "${MUSE_HOME_ASSETS_DIR}/lottie_approve.json" TRUE)
    set(${var} "${dir}/inter_medium.c" "${dir}/inter_semibold.c" "${dir}/lottie_approve.c" PARENT_SCOPE)
endfunction()
