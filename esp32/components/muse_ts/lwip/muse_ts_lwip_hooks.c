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

/*
 * Tailscale on the 86 panel: the tailnet's route guard (muse_ts_lwip_hooks.h), one of lwIP's sources in
 * that build alone (CMakeLists.txt). lwIP calls it with its core lock held, and muse_ts.c holds it for
 * the rest. tests/muse_ts_lwip_harness.c runs it on the host against a fake lwIP.
 */
#include <stdio.h>

#include "lwip/def.h"
#include "lwip/netif.h"
#include "lwip/priv/tcp_priv.h"   /* tcp_active_pcbs */
#include "lwip/tcp.h"
#include "lwip_default_hooks.h"   /* ESP-IDF's ip4_route_src_hook(); it includes muse_ts_lwip_hooks.h */

#include "muse_ts_lwip_hooks.h"

static volatile uint32_t s_dropped;
static volatile bool s_armed;   /* a Tailscale session can run: muse_ts.c sets it, lwIP's task reads it */

/* MicroLink's WireGuard netif (wireguardif_init() names it "wg"), while it's up with its tailnet address. */
static struct netif *tunnel(void)
{
    struct netif *n;
    NETIF_FOREACH(n) {
        if (n->name[0] == 'w' && n->name[1] == 'g' && netif_is_up(n) && netif_is_link_up(n)
            && MUSE_TS_IN_TAILNET(lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(n))))) {
            return n;
        }
    }
    return NULL;
}

static err_t drop(struct netif *netif, struct pbuf *p, const ip4_addr_t *dest)
{
    LWIP_UNUSED_ARG(netif);
    LWIP_UNUSED_ARG(p);
    LWIP_UNUSED_ARG(dest);
    s_dropped++;
    return ERR_RTE;   /* the caller frees p */
}

/* Where a tailnet packet goes without the tunnel: never in netif_list, never up, no address, and its output
 * drops every packet. */
static struct netif s_nowhere = { .output = drop, .name = { 'n', 'o' } };

struct netif *muse_ts_ip4_route_src(const ip4_addr_t *src, const ip4_addr_t *dest)
{
    if (s_armed && dest && MUSE_TS_IN_TAILNET(lwip_ntohl(ip4_addr_get_u32(dest)))) {
        struct netif *wg = tunnel();
        return wg ? wg : &s_nowhere;
    }
    return ip4_route_src_hook(src, dest);
}

bool muse_ts_lwip_tunnel_up(void)
{
    return tunnel() != NULL;
}

void muse_ts_lwip_set_armed(bool armed)
{
    s_armed = armed;
}

bool muse_ts_lwip_armed(void)
{
    return s_armed;
}

uint32_t muse_ts_lwip_dropped(void)
{
    return s_dropped;
}

bool muse_ts_lwip_tunnel_name(char *out, size_t len)
{
    struct netif *wg = tunnel();
    if (!wg) {
        return false;
    }
    snprintf(out, len, "%c%c%u", wg->name[0], wg->name[1], (unsigned)wg->num);
    return true;
}

int muse_ts_lwip_abort(uint32_t ip)
{
    int n = 0;
    for (struct tcp_pcb *pcb = tcp_active_pcbs; pcb != NULL;) {
        struct tcp_pcb *next = pcb->next;   /* tcp_abort() takes pcb off the list and frees it */
        if (IP_IS_V4_VAL(pcb->remote_ip) && lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(&pcb->remote_ip))) == ip) {
            tcp_abort(pcb);
            n++;
        }
        pcb = next;
    }
    return n;
}
