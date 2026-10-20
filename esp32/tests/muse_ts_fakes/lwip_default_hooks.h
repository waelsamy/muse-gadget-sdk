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
 * ESP-IDF's lwip/port/include/lwip_default_hooks.h for the host, laid out as it is: lwIP's types, then the
 * app's ESP_IDF_LWIP_HOOK_FILENAME, then ESP-IDF's own source routing hook, which
 * tests/muse_ts_lwip_harness.c stands in for. The harness is built as lwIP's sources are in the Tailscale
 * build: with ESP_IDF_LWIP_HOOK_FILENAME, and LWIP_HOOK_IP4_ROUTE_SRC set as lwipopts.h sets it.
 */
#include "lwip/netif.h"

#ifdef ESP_IDF_LWIP_HOOK_FILENAME
#include ESP_IDF_LWIP_HOOK_FILENAME
#endif

struct netif *ip4_route_src_hook(const ip4_addr_t *src, const ip4_addr_t *dest);
