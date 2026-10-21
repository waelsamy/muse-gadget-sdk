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
 * The part of lwIP's tcp.h that components/muse_ts/lwip/muse_ts_lwip_hooks.c uses, for the host: a TCP
 * connection's remote address (dual-stack lwIP's ip_addr_t) and tcp_abort(), which the harness defines.
 */
#include <stdint.h>

#include "lwip/netif.h"

#define IPADDR_TYPE_V4 0U
#define IPADDR_TYPE_V6 6U

typedef struct {
    union {
        uint32_t ip6[4];
        ip4_addr_t ip4;
    } u_addr;
    uint8_t type;
} ip_addr_t;

#define IP_IS_V4_VAL(ipaddr) ((ipaddr).type == IPADDR_TYPE_V4)
#define ip_2_ip4(ipaddr) (&((ipaddr)->u_addr.ip4))

struct tcp_pcb {
    struct tcp_pcb *next;
    ip_addr_t remote_ip;
    uint16_t remote_port;
};

void tcp_abort(struct tcp_pcb *pcb);
