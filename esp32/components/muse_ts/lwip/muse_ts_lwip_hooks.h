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
 * Tailscale on the 86 panel: lwIP's hooks for the tailnet's addresses, 100.64.0.0/10.
 * components/muse_ts/CMakeLists.txt builds them into lwIP in that build alone: this header as
 * ESP_IDF_LWIP_HOOK_FILENAME, muse_ts_lwip_hooks.c as one of lwIP's sources.
 *
 * Forwarding. The firmware forwards between its interfaces (CONFIG_LWIP_IP_FORWARD with NAPT, for Muse's
 * own tunnel), so without this a packet that came in on that tunnel or on Wi-Fi for 100.64.0.0/10 would be
 * routed into MicroLink's WireGuard netif, NATed to the panel's tailnet address and sent on to the tailnet.
 * lwIP's ip4_canforward() calls LWIP_HOOK_IP4_CANFORWARD with the destination in host order, before it
 * looks for a route: 0 drops the packet, -1 leaves it to lwIP's own rules. (The other way, MicroLink's
 * netif takes only packets addressed to the panel: third_party/microlink/README.md.)
 *
 * The panel's own packets. A tailnet address goes through MicroLink's netif or nowhere: never out on Wi-Fi,
 * where whatever answers that address on the network or past its gateway would get what was meant for the
 * tailnet (Home Assistant's token over plain ws://, for one). That netif is there only once a session has
 * registered: not while it joins, after a stop, or when WireGuard didn't start, and lwIP would then send a
 * tailnet address by the default route. So LWIP_HOOK_IP4_ROUTE_SRC, ESP-IDF's ip4_route_src_hook otherwise,
 * is muse_ts_ip4_route_src() here: for 100.64.0.0/10 it returns MicroLink's netif while it's up, and
 * otherwise a netif whose output drops every packet; anything else goes on to ESP-IDF's hook. lwIP asks it
 * before its own routing for everything the panel sends (ip4_route_src() with the socket's source address,
 * "any" included), so a network that itself uses 100.64.0.0/10 doesn't get those packets either.
 *
 * Both hold only while a Tailscale session can run (muse_ts_lwip_set_armed(): Tailscale on, with an auth key
 * or a joined node key, or a session not yet gone). Otherwise there's no tailnet, and lwIP routes and forwards
 * 100.64.0.0/10 as in every other build: a network that uses it (a carrier's hotspot) works as it does there.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MUSE_TS_IN_TAILNET(addr) ((((uint32_t)(addr)) & 0xFFC00000UL) == 0x64400000UL)   /* 100.64.0.0/10 */

#define LWIP_HOOK_IP4_CANFORWARD(p, addr) (MUSE_TS_IN_TAILNET(addr) && muse_ts_lwip_armed() ? 0 : -1)

/* For muse_ts.c: a Tailscale session can run, so the hooks hold the tailnet's addresses (above). */
void muse_ts_lwip_set_armed(bool armed);

/* The hooks hold the tailnet's addresses now. */
bool muse_ts_lwip_armed(void);

/* For muse_ts.c. With lwIP's core lock held: whether MicroLink's netif is up, which is when the panel's
 * tailnet packets go through it. */
bool muse_ts_lwip_tunnel_up(void);

/* Tailnet packets dropped since the start for want of the tunnel. */
uint32_t muse_ts_lwip_dropped(void);

/* With lwIP's core lock held: the tunnel's lwIP name ("wg" and its number, what netif_find() and so
 * SO_BINDTODEVICE take) while it's up; false otherwise. */
bool muse_ts_lwip_tunnel_name(char *out, size_t len);

/* With lwIP's core lock held: aborts every TCP connection to ip (host order), an RST each, nothing more
 * sent and nothing left to retransmit. Returns how many. */
int muse_ts_lwip_abort(uint32_t ip);

#ifdef ESP_IDF_LWIP_HOOK_FILENAME   /* lwIP's own sources, after lwipopts.h */
#ifndef LWIP_HOOK_IP4_ROUTE_SRC
#error "muse_ts: lwipopts.h no longer sets LWIP_HOOK_IP4_ROUTE_SRC, so the tailnet's route guard can't take its place"
#endif
struct netif;
struct netif *muse_ts_ip4_route_src(const ip4_addr_t *src, const ip4_addr_t *dest);
#undef LWIP_HOOK_IP4_ROUTE_SRC
#define LWIP_HOOK_IP4_ROUTE_SRC muse_ts_ip4_route_src
#endif
