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

# The room panel's pages beside Muse's face (CONFIG_MUSE_HOME_PANEL). Other
# builds register an empty component; LVGL comes from idf_component.yml, whose
# rule keeps it out of Link-only builds.
set(srcs)
set(priv_includes)
if(CONFIG_MUSE_HOME_PANEL)
    list(APPEND srcs
        "muse_home.c"
        "muse_home_store.c"
        "port/pace_device.c"
        "src/cache.c"
        "src/model.c"
        "src/motion.c"
        "src/nav.c"
        "src/scr_dimmer.c"
        "src/scr_home.c"
        "src/scr_settings.c"
        "src/scr_thermo.c"
        "src/theme.c"
        "src/ui.c")
    if(CONFIG_MUSE_HOME_LAB)
        list(APPEND srcs "src/scr_lab.c")
    endif()
    if(NOT CMAKE_BUILD_EARLY_EXPANSION)
        include("${CMAKE_CURRENT_LIST_DIR}/muse_home_assets.cmake")
        muse_home_assets("${CMAKE_CURRENT_BINARY_DIR}/assets" asset_srcs)
        list(APPEND srcs ${asset_srcs})
    endif()
    set(priv_includes "." "port" "src")
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS ${priv_includes}
    PRIV_REQUIRES esp_timer
)

if(CONFIG_MUSE_HOME_PANEL)
    # The pages are the simulator's, built as it builds them: no deprecated
    # LVGL names, and the Effects lab only when it's wanted.
    if(CONFIG_MUSE_HOME_LAB)
        set(lab 1)
    else()
        set(lab 0)
    endif()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE LV_DISABLE_API_MAPPING UI_LAB=${lab})
endif()

if(CONFIG_LV_USE_SVG AND NOT CMAKE_BUILD_EARLY_EXPANSION)
    # LVGL 9.6's SVG code, which draws the pages' icons, trips two of ESP-IDF's
    # warnings on the P4: a %u for a uint32_t (a long here) and MIN/MAX
    # redefined over newlib's.
    idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
    idf_component_get_property(lvgl_dir lvgl__lvgl COMPONENT_DIR)
    set_source_files_properties("${lvgl_dir}/src/image/svg/lv_svg_decoder.c"
        TARGET_DIRECTORY ${lvgl_lib} PROPERTIES COMPILE_OPTIONS "-Wno-format")
    set_source_files_properties("${lvgl_dir}/src/image/svg/lv_svg_render.c"
        TARGET_DIRECTORY ${lvgl_lib} PROPERTIES
        COMPILE_OPTIONS "-include;${CMAKE_CURRENT_LIST_DIR}/port/lv_svg_render_fix.h")
endif()
