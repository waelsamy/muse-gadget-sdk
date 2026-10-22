/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

/*
 * The part of third_party/microlink's microlink_internal.h that muse_ts.c reads, for the host: the real
 * one needs mbedTLS and lwIP. tests/test_muse_ts.py checks these values against the real header.
 */
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "microlink.h"

#define ML_MAX_DERP_REGIONS 32
#define ML_MAX_PEERS 16   /* CONFIG_ML_MAX_PEERS, as devices/sdkconfig.muse-tailscale sets it */
#define ML_DISCO_TRUST_DURATION_MS 15000
#define ML_EVT_WG_READY (1 << 3)
#define ML_EVT_SHUTDOWN_REQUEST (1 << 6)

enum {
    ML_REG_UNKNOWN = 0,
    ML_REG_OK,
    ML_REG_REFUSED,
    ML_REG_NEEDS_LOGIN,
    ML_REG_UNAPPROVED,
    ML_REG_NODE_EXPIRED,
};

typedef struct {
    uint16_t region_id;
    char code[8];
} ml_derp_region_t;

typedef struct {
    int wg_peer_index;   /* its slot in the WireGuard netif's peers; -1: none */
} ml_peer_t;

struct microlink_s {
    microlink_config_t config;
    microlink_state_t state;
    EventGroupHandle_t events;
    uint32_t vpn_ip;
    ml_derp_region_t derp_regions[ML_MAX_DERP_REGIONS];
    uint8_t derp_region_count;
    uint16_t derp_home_region;
    ml_peer_t peers[ML_MAX_PEERS];
    volatile uint8_t muse_reg;
    volatile bool muse_prio_known;      /* the priority peer is in the netmap, */
    volatile uint16_t muse_prio_region; /* homed in this DERP region (0: none) */
    volatile uint16_t muse_derp_region; /* the region the relay connection is to; 0: none */
};

/* The priority peer, by address or by name: tests/muse_ts_session_harness.c fakes it. */
void muse_ml_set_priority(microlink_t *ml, uint32_t ip, const char *name);
