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
 * Tailscale on the 86 panel: lwIP's IPv4 forwarding hook. components/muse_ts/CMakeLists.txt builds it
 * into lwIP (ESP_IDF_LWIP_HOOK_FILENAME) in that build alone.
 *
 * The firmware forwards between its interfaces (CONFIG_LWIP_IP_FORWARD with NAPT, for Muse's own
 * tunnel), so without this a packet that came in on that tunnel or on Wi-Fi for 100.64.0.0/10 would be
 * routed into MicroLink's WireGuard netif, NATed to the panel's tailnet address and sent on to the
 * tailnet. Nothing reaches the tailnet through the panel: lwIP never forwards to 100.64.0.0/10. The
 * panel's own traffic isn't forwarded, so it's untouched. (The other way, MicroLink's netif takes only
 * packets addressed to the panel: third_party/microlink/README.md.)
 *
 * lwIP's ip4_canforward() calls it with the destination in host order, before it looks for a route:
 * 0 drops the packet, -1 leaves it to lwIP's own rules.
 */

#include <stdint.h>

#define MUSE_TS_IN_TAILNET(addr) ((((uint32_t)(addr)) & 0xFFC00000UL) == 0x64400000UL)   /* 100.64.0.0/10 */

#define LWIP_HOOK_IP4_CANFORWARD(p, addr) (MUSE_TS_IN_TAILNET(addr) ? 0 : -1)
