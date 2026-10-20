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

# Tailscale on the 86 panel (CONFIG_MUSE_HOME_TAILSCALE): MicroLink, which
# idf_component.yml adds for that build alone. Every other build registers an
# empty component, so the files that call muse_ts.h build everywhere.
set(srcs)
# Requirements don't follow the config: they're read before it's settled.
set(priv_requires esp_timer nvs_flash esp_netif esp_event esp_app_format esp_hw_support)
if(CONFIG_MUSE_HOME_TAILSCALE)
    list(APPEND srcs "muse_ts.c" "muse_time.c" "ts_config.c")
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "include"
    PRIV_REQUIRES ${priv_requires}
)

if(CONFIG_MUSE_HOME_TAILSCALE AND NOT CMAKE_BUILD_EARLY_EXPANSION)
    idf_build_get_property(build_components BUILD_COMPONENTS)
    if("microlink" IN_LIST build_components)
        # MicroLink's code for size (about 14 KB less flash): its time goes to
        # handshakes and the control plane. wireguard_lwip, which encrypts
        # every tunnelled packet, keeps the project's optimisation.
        idf_component_get_property(ml_lib microlink COMPONENT_LIB)
        target_compile_options(${ml_lib} PRIVATE -Os)
        if(NOT CONFIG_MUSE_HOME_TS_VERBOSE)
            # Its info and debug lines, off at run time anyway (muse_ts.c),
            # aren't built: their strings were about 30 KB of flash.
            target_compile_definitions(${ml_lib} PRIVATE LOG_LOCAL_LEVEL=2)   # ESP_LOG_WARN
        endif()
    endif()
endif()
