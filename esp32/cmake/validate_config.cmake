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

# Shared build-profile checks. Include after project().
set(GADGET_CONFIG_REGEN_HINT
    "Generated sdkconfig values override newer defaults; regenerate the active isolated profile configuration.")

if(NOT CONFIG_CJSON_NESTING_LIMIT EQUAL 16)
    message(FATAL_ERROR
        "ESP32 Device SDK requires cJSON nesting limit 16. ${GADGET_CONFIG_REGEN_HINT}")
endif()

# Old generated profiles retain 64 KiB TCP buffers and can exhaust the DMA heap
# during tunnel bursts even when sdkconfig.defaults has been updated.
# TCP limits: the no-PSRAM Cardputer and AI Passport have no tunnel and use
# four-MSS windows.
# The C5 may use up to 64 KiB (sdkconfig.defaults.esp32c5), and only with the
# setup that was measured: PSRAM with lwIP and Wi-Fi buffers preferring it, a
# receive path that takes a whole window (at least 64 dynamic RX buffers) and
# a bounded out-of-order queue (1 to 12 segments; 0 means unlimited).
# The data-path bench (CONFIG_HOMEHUB_PIPELINE_BENCH, never shipped) may try
# any window.
if((NOT CONFIG_LWIP_TCP_SND_BUF_DEFAULT EQUAL 16384 OR
    NOT CONFIG_LWIP_TCP_WND_DEFAULT EQUAL 16384) AND
   NOT CONFIG_HOMEHUB_PIPELINE_BENCH AND
   NOT (CONFIG_IDF_TARGET_ESP32C5 AND CONFIG_SPIRAM AND CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP AND
        CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM GREATER_EQUAL 64 AND
        CONFIG_LWIP_TCP_OOSEQ_MAX_PBUFS GREATER 0 AND
        CONFIG_LWIP_TCP_OOSEQ_MAX_PBUFS LESS_EQUAL 12 AND
        CONFIG_LWIP_TCP_SND_BUF_DEFAULT GREATER_EQUAL 16384 AND
        CONFIG_LWIP_TCP_SND_BUF_DEFAULT LESS_EQUAL 65535 AND
        CONFIG_LWIP_TCP_WND_DEFAULT GREATER_EQUAL 16384 AND
        CONFIG_LWIP_TCP_WND_DEFAULT LESS_EQUAL 65535) AND
   NOT ((CONFIG_MUSE_BOARD_M5STACK_CARDPUTER_ADV OR CONFIG_MUSE_BOARD_AI_PASSPORT) AND NOT CONFIG_SPIRAM AND
        NOT CONFIG_HOMEHUB_TUNNEL AND CONFIG_LWIP_TCP_SND_BUF_DEFAULT EQUAL 5760 AND
        CONFIG_LWIP_TCP_WND_DEFAULT EQUAL 5760))
    message(FATAL_ERROR
        "ESP32 Device SDK requires TCP send buffer and receive window 16384 (up to 65535 on the C5 with sdkconfig.defaults.esp32c5: PSRAM, CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP, 64+ dynamic RX buffers and 1-12 out-of-order segments; 5760 on the no-tunnel Cardputer ADV and AI Passport) for DMA headroom. ${GADGET_CONFIG_REGEN_HINT}")
endif()

# With BLE kept up after setup, the gadget keeps advertising a connectable
# service. Any nearby device may connect to it and hold the connection, so a
# single NimBLE connection would let it lock out everything else on BLE (the
# Link's own central connections). Peripheral links stay at one (advertising
# stops while one is up), so two or more leave room.
if(CONFIG_HOMEHUB_BLE_PERSISTENT AND CONFIG_BT_NIMBLE_MAX_CONNECTIONS LESS 2)
    message(FATAL_ERROR
        "CONFIG_HOMEHUB_BLE_PERSISTENT needs CONFIG_BT_NIMBLE_MAX_CONNECTIONS of at least 2, so a device holding the advertised service can't take the only BLE connection (tools/coexist/sdkconfig.ble-persist sets it). ${GADGET_CONFIG_REGEN_HINT}")
endif()

# Skipping TLS server verification is only for the data-path bench, whose
# LAN host has a throwaway self-signed certificate (tools/coexist/sdkconfig.bench).
# Anywhere else it would let anyone on the path impersonate the VM.
if((CONFIG_ESP_TLS_INSECURE OR CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY) AND
   NOT CONFIG_HOMEHUB_PIPELINE_BENCH)
    message(FATAL_ERROR
        "CONFIG_ESP_TLS_INSECURE / CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY are only allowed in the data-path bench (CONFIG_HOMEHUB_PIPELINE_BENCH). ${GADGET_CONFIG_REGEN_HINT}")
endif()

# The P4 panels' home pages need partitions_muse_p4_home.csv's 8000 KB app
# slots. A build folder set up before the panels had that table keeps the one
# its sdkconfig names, such as partitions_muse.csv, whose 4 MB slots hold the
# image only until it grows.
if(CONFIG_MUSE_HOME_PANEL AND NOT CONFIG_PARTITION_TABLE_FILENAME STREQUAL "partitions_muse_p4_home.csv")
    message(FATAL_ERROR
        "The home pages (CONFIG_MUSE_HOME_PANEL) need partitions_muse_p4_home.csv, but ${SDKCONFIG} has ${CONFIG_PARTITION_TABLE_FILENAME}, likely from a build before the panels had it. Delete its CONFIG_PARTITION_TABLE_CUSTOM_FILENAME line (the SDK token can stay) and build again.")
endif()

# A token from gadgets.muse.ai is mgst_ plus 43 canonical base64url characters.
# Manufacturer builds pair with fleet attestation instead, and internal builds
# without a token disable CONFIG_GADGET_SDK_TOKEN_WARN.
if("${CONFIG_GADGET_SDK_TOKEN}" STREQUAL "")
    if(CONFIG_GADGET_SDK_TOKEN_WARN AND NOT CONFIG_HOMEHUB_PAIRING_EFUSE_AUTH)
        set(GADGET_SDK_TOKEN_WARNING
            "No SDK token: set CONFIG_GADGET_SDK_TOKEN (idf.py menuconfig > ESP32 Device SDK)"
            "to the token from gadgets.muse.ai. Gadgets without one will stop pairing.")
        list(GET GADGET_SDK_TOKEN_WARNING 0 GADGET_SDK_TOKEN_LINE1)
        list(GET GADGET_SDK_TOKEN_WARNING 1 GADGET_SDK_TOKEN_LINE2)
        string(JOIN " " GADGET_SDK_TOKEN_WARNING_TEXT ${GADGET_SDK_TOKEN_WARNING})
        message(WARNING "${GADGET_SDK_TOKEN_WARNING_TEXT}")
        # Configure-time warnings vanish on incremental builds, so repeat the
        # banner after the app links on every build.
        set(GADGET_SDK_TOKEN_BANNER
            "################################################################################")
        add_custom_target(gadget_sdk_token_warning ALL
            COMMAND ${CMAKE_COMMAND} -E echo ""
            COMMAND ${CMAKE_COMMAND} -E echo "${GADGET_SDK_TOKEN_BANNER}"
            COMMAND ${CMAKE_COMMAND} -E echo "##  WARNING: ${GADGET_SDK_TOKEN_LINE1}"
            COMMAND ${CMAKE_COMMAND} -E echo "##  ${GADGET_SDK_TOKEN_LINE2}"
            COMMAND ${CMAKE_COMMAND} -E echo "${GADGET_SDK_TOKEN_BANNER}"
            COMMAND ${CMAKE_COMMAND} -E echo ""
            COMMENT "Checking SDK token"
            VERBATIM)
        if(TARGET app)
            add_dependencies(gadget_sdk_token_warning app)
        endif()
    endif()
else()
    string(LENGTH "${CONFIG_GADGET_SDK_TOKEN}" GADGET_SDK_TOKEN_LENGTH)
    if(NOT GADGET_SDK_TOKEN_LENGTH EQUAL 48 OR
       NOT CONFIG_GADGET_SDK_TOKEN MATCHES "^mgst_[A-Za-z0-9_-]*[AEIMQUYcgkosw048]$")
        message(FATAL_ERROR
            "CONFIG_GADGET_SDK_TOKEN is not a valid SDK token. Copy it again from gadgets.muse.ai.")
    endif()
endif()

# Manufacturer attestation must remain inaccessible to unsigned firmware.
# Community pairing is independent of logging, OTA signing, and board selection.
if(CONFIG_HOMEHUB_PAIRING_EFUSE_AUTH)
    if(NOT CONFIG_SECURE_BOOT)
        message(FATAL_ERROR
            "The hardware eFuse pairing key requires Secure Boot. ${GADGET_CONFIG_REGEN_HINT}")
    endif()
    if(NOT CONFIG_HOMEHUB_PAIRING_AUTH_EPOCH EQUAL 1)
        message(FATAL_ERROR
            "Manufacturer pairing builds must use production epoch 1. ${GADGET_CONFIG_REGEN_HINT}")
    endif()
endif()

# The 86 panel's Tailscale build (components/muse_ts, CONFIG_MUSE_HOME_TAILSCALE)
# needs what MicroLink runs on, and none of MicroLink's own setup that would
# open a web server, drive a modem or put a credential in the bin
# (MUSE_TAILSCALE=1 tools/muse/board.sh build p4-86 gets it right).
if(CONFIG_MUSE_HOME_TAILSCALE)
    set(ts_missing)
    if(NOT CONFIG_SPIRAM)
        list(APPEND ts_missing "CONFIG_SPIRAM=y (MicroLink's buffers and three of its stacks)")
    endif()
    if(NOT CONFIG_LWIP_TCPIP_CORE_LOCKING)
        list(APPEND ts_missing "CONFIG_LWIP_TCPIP_CORE_LOCKING=y (MicroLink calls lwIP from its own tasks)")
    endif()
    if(NOT CONFIG_ESP_NETIF_BRIDGE_EN AND NOT CONFIG_LWIP_PPP_SUPPORT)
        list(APPEND ts_missing "CONFIG_ESP_NETIF_BRIDGE_EN=y (else esp_netif reads the WireGuard netif's state as its own and crashes)")
    endif()
    if(NOT CONFIG_MBEDTLS_CHACHA20_C OR NOT CONFIG_MBEDTLS_CHACHAPOLY_C)
        list(APPEND ts_missing "CONFIG_MBEDTLS_CHACHA20_C=y and CONFIG_MBEDTLS_CHACHAPOLY_C=y (the control plane's Noise layer)")
    endif()
    if(CONFIG_LWIP_MAX_SOCKETS LESS 16)
        list(APPEND ts_missing "CONFIG_LWIP_MAX_SOCKETS of 16 or more (MicroLink keeps five open)")
    endif()
    if(CONFIG_LWIP_TCPIP_TASK_STACK_SIZE LESS 4096)
        list(APPEND ts_missing "CONFIG_LWIP_TCPIP_TASK_STACK_SIZE of 4096 or more (lwIP's task encrypts what it sends into the tunnel: ACKs, retransmissions)")
    endif()
    if(CONFIG_ML_ENABLE_CONFIG_HTTPD OR CONFIG_ML_ENABLE_CELLULAR OR CONFIG_ML_ZERO_COPY_WG)
        list(APPEND ts_missing "CONFIG_ML_ENABLE_CONFIG_HTTPD, CONFIG_ML_ENABLE_CELLULAR and CONFIG_ML_ZERO_COPY_WG off (not for this panel)")
    endif()
    if(NOT "${CONFIG_ML_TAILSCALE_AUTH_KEY}${CONFIG_ML_WIFI_SSID}${CONFIG_ML_WIFI_PASSWORD}" STREQUAL "")
        list(APPEND ts_missing "MicroLink's credentials (CONFIG_ML_TAILSCALE_AUTH_KEY, CONFIG_ML_WIFI_*) empty: the key goes in ts.authkey")
    endif()
    if(ts_missing)
        string(JOIN "; " ts_text ${ts_missing})
        message(FATAL_ERROR "CONFIG_MUSE_HOME_TAILSCALE needs ${ts_text}. ${GADGET_CONFIG_REGEN_HINT}")
    endif()
    if(COMMAND idf_build_get_property)
        idf_build_get_property(ts_components BUILD_COMPONENTS)
        if(NOT "microlink" IN_LIST ts_components)
            message(FATAL_ERROR
                "CONFIG_MUSE_HOME_TAILSCALE is on but MicroLink isn't in the build (components/muse_ts/idf_component.yml): delete dependencies.lock and managed_components/ and build again.")
        endif()
    endif()
endif()
# MUSE_TAILSCALE=1 adds devices/sdkconfig.muse-tailscale. Kconfig drops the
# switch it sets on any board but the 86 panel, or without Home Assistant, and
# the build would quietly be the stock one.
if(SDKCONFIG_DEFAULTS MATCHES "sdkconfig\\.muse-tailscale" AND NOT CONFIG_MUSE_HOME_TAILSCALE)
    message(FATAL_ERROR
        "devices/sdkconfig.muse-tailscale is in this build but CONFIG_MUSE_HOME_TAILSCALE is off: it needs the 86 panel (CONFIG_MUSE_BOARD_WAVESHARE_P4_86) with CONFIG_MUSE_HOME_HA=y. ${GADGET_CONFIG_REGEN_HINT}")
endif()
