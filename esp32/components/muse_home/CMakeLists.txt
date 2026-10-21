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
# builds with Muse get only the log's redaction and the setup values' checks
# (muse_home_redact.h), which its setup commands use on every board; Link-only
# builds register an empty component. LVGL comes from idf_component.yml, whose rule keeps it out of
# Link-only builds.
set(srcs)
set(priv_includes)
if(CONFIG_MUSE_ENABLED)
    list(APPEND srcs "muse_home_redact.c")
endif()
# Requirements don't follow the config: they're read before it's settled.
set(priv_requires esp_timer nvs_flash esp_netif esp_event lwip mbedtls tcp_transport http_parser
    muse_ts)   # muse_ts: the tailnet endpoint (CONFIG_MUSE_HOME_TAILSCALE); empty elsewhere
if(CONFIG_MUSE_HOME_PANEL)
    list(APPEND srcs
        "muse_home.c"
        "muse_home_clock.c"
        "muse_home_store.c"
        "port/pace_device.c"
        "src/assist.c"
        "src/cache.c"
        "src/ha.c"
        "src/model.c"
        "src/motion.c"
        "src/nav.c"
        "src/orb.c"
        "src/presence.c"
        "src/presence_dot.c"
        "src/room_picker.c"
        "src/scr_dimmer.c"
        "src/scr_home.c"
        "src/scr_settings.c"
        "src/scr_thermo.c"
        "src/theme.c"
        "src/ui.c")
    if(CONFIG_MUSE_HOME_LAB)
        list(APPEND srcs "src/scr_lab.c")
    endif()
    if(CONFIG_MUSE_HOME_HA)
        list(APPEND srcs "port/ha_port.c")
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
    PRIV_REQUIRES ${priv_requires}
)

if(CONFIG_MUSE_HOME_PANEL)
    # The pages are the simulator's, built as it builds them: no deprecated
    # LVGL names, and the Effects lab only when it's wanted. The assistant's
    # presence is the orb with CONFIG_MUSE_HOME_ASSIST, baked only at the two
    # sizes the pages show (ORB_BAKE_MASK: 96 px in the Home header, 176 px in
    # the voice sheet and the Lab); without it, the dot, which nothing drives.
    if(CONFIG_MUSE_HOME_LAB)
        set(lab 1)
    else()
        set(lab 0)
    endif()
    if(CONFIG_MUSE_HOME_ASSIST)
        set(orb 1)
    else()
        set(orb 0)
    endif()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE LV_DISABLE_API_MAPPING UI_LAB=${lab} UI_ORB=${orb}
                               ORB_BAKE_MASK=0x5)
endif()

if(CONFIG_MUSE_HOME_PANEL AND CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY AND NOT CMAKE_BUILD_EARLY_EXPANSION)
    # The pages' and Home Assistant's zero-initialised statics (the model's
    # slots, ha.c's context, the Lottie canvases: about 85 KB) go to PSRAM.
    # Internal RAM is what Wi-Fi, TLS and ESP-Hosted run short of on the P4,
    # and the sources are the simulator's, without EXT_RAM_BSS_ATTR. (The
    # extram_bss linker fragment scheme isn't applied on the P4 by IDF 6.0.)
    idf_build_get_property(python PYTHON)
    add_custom_command(TARGET ${COMPONENT_LIB} POST_BUILD
        COMMAND ${python} "${CMAKE_CURRENT_LIST_DIR}/port/ext_ram_bss.py" "${CMAKE_OBJDUMP}" "${CMAKE_OBJCOPY}"
                "$<TARGET_FILE:${COMPONENT_LIB}>"
        VERBATIM)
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
