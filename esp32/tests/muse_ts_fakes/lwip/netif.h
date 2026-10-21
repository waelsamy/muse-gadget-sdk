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
 * The part of lwIP's netif.h (and the types under it) that components/muse_ts/lwip/muse_ts_lwip_hooks.c
 * uses, for the host: tests/muse_ts_lwip_harness.c builds the netif list. Addresses are kept in network
 * order, as lwIP keeps them; the flags have lwIP's values.
 */
#include <stddef.h>
#include <stdint.h>

#include "lwip/def.h"

typedef int8_t err_t;
#define ERR_OK 0
#define ERR_RTE -4
#define LWIP_UNUSED_ARG(x) (void)(x)

typedef struct {
    uint32_t addr;
} ip4_addr_t;
#define ip4_addr_get_u32(a) ((a)->addr)

struct pbuf;
struct netif;
typedef err_t (*netif_output_fn)(struct netif *netif, struct pbuf *p, const ip4_addr_t *ipaddr);

#define NETIF_FLAG_UP 0x01U
#define NETIF_FLAG_BROADCAST 0x02U
#define NETIF_FLAG_LINK_UP 0x04U

struct netif {
    struct netif *next;
    ip4_addr_t ip_addr;
    ip4_addr_t netmask;
    netif_output_fn output;
    uint16_t mtu;
    uint8_t flags;
    char name[2];
    uint8_t num;
};

extern struct netif *netif_list;

#define NETIF_FOREACH(netif) for ((netif) = netif_list; (netif) != NULL; (netif) = (netif)->next)
#define netif_is_up(netif) (((netif)->flags & NETIF_FLAG_UP) ? (uint8_t)1 : (uint8_t)0)
#define netif_is_link_up(netif) (((netif)->flags & NETIF_FLAG_LINK_UP) ? (uint8_t)1 : (uint8_t)0)
#define netif_ip4_addr(netif) ((const ip4_addr_t *)&((netif)->ip_addr))
