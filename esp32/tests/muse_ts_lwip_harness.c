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
 * components/muse_ts/lwip/muse_ts_lwip_hooks.c on the host, built the way it's built into lwIP (its header
 * as ESP_IDF_LWIP_HOOK_FILENAME, LWIP_HOOK_IP4_ROUTE_SRC first set as lwipopts.h sets it), against a fake
 * netif list (tests/muse_ts_fakes/lwip): where a packet the panel sends goes, asked the way lwIP's ip4.c
 * asks. tests/test_muse_ts.py runs one case per test: muse_ts_lwip_harness CASE.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lwip/priv/tcp_priv.h"
#include "lwip_default_hooks.h"   /* and through it muse_ts_lwip_hooks.h, as in lwIP's ip4.c */
#include "wg_number.h"            /* wg_number(): ml_wg_mgr.c's numbering of its netif, as test_muse_ts.py takes it out */

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                                \
        }                                                                           \
    } while (0)

struct netif *netif_list;
struct tcp_pcb *tcp_active_pcbs;

/* lwIP's tcp_abort(), as tcp_abandon() does it: off the list, then gone (its callback tells the socket). */
static struct tcp_pcb *aborted[8];
static int aborted_n;

void tcp_abort(struct tcp_pcb *pcb)
{
    struct tcp_pcb **p = &tcp_active_pcbs;
    while (*p && *p != pcb) {
        p = &(*p)->next;
    }
    CHECK(*p == pcb);
    *p = pcb->next;
    pcb->next = (struct tcp_pcb *)(uintptr_t)1;   /* freed: never to be followed again */
    CHECK(aborted_n < 8);
    aborted[aborted_n++] = pcb;
}

/* ESP-IDF's own source routing hook: what it was asked, and its answer. */
static struct netif *esp_answer;
static int esp_calls;
static const ip4_addr_t *esp_src;
static uint32_t esp_dest;

struct netif *ip4_route_src_hook(const ip4_addr_t *src, const ip4_addr_t *dest)
{
    esp_calls++;
    esp_src = src;
    esp_dest = ntohl(dest->addr);
    return esp_answer;
}

static err_t sent(struct netif *netif, struct pbuf *p, const ip4_addr_t *dest)
{
    (void)netif;
    (void)p;
    (void)dest;
    return ERR_OK;
}

static ip4_addr_t addr(uint32_t host_order)
{
    ip4_addr_t a = { htonl(host_order) };
    return a;
}

#define UP_LINK (NETIF_FLAG_UP | NETIF_FLAG_LINK_UP)

/* The panel's netifs: Wi-Fi, Muse's own tunnel, and MicroLink's WireGuard netif, which it puts first
 * (ml_wg_mgr.c's wg_init_interface()). */
static struct netif wifi, tn, wg;

static void netifs(uint32_t wifi_ip, uint32_t wifi_mask, bool with_wg, uint8_t wg_flags, uint32_t wg_ip)
{
    wifi = (struct netif){ .ip_addr = addr(wifi_ip), .netmask = addr(wifi_mask), .output = sent, .mtu = 1500,
                           .flags = UP_LINK | NETIF_FLAG_BROADCAST, .name = { 's', 't' } };
    tn = (struct netif){ .ip_addr = addr(0x0A0B0001u), .netmask = addr(0xFFFFFF00u), .output = sent, .mtu = 1400,
                         .flags = UP_LINK, .name = { 't', 'n' } };
    wg = (struct netif){ .ip_addr = addr(wg_ip), .netmask = addr(0xFFC00000u), .output = sent, .mtu = 1420,
                         .flags = wg_flags, .name = { 'w', 'g' } };
    wifi.next = &tn;
    wg.next = &wifi;
    netif_list = with_wg ? &wg : &wifi;
    esp_answer = &wifi;   /* a source address of Wi-Fi's, say */
    esp_calls = 0;
    muse_ts_lwip_set_armed(true);   /* a session can run */
}

static const ip4_addr_t ANY = { 0 };

/* Where lwIP sends a packet to dest: asked with the socket's source address first (ip4_route_src(), "any"
 * for an unbound socket), then with none before the default route (ip4_route()). */
static struct netif *route(const ip4_addr_t *src, uint32_t dest)
{
    ip4_addr_t d = addr(dest);
    return LWIP_HOOK_IP4_ROUTE_SRC(src, &d);
}

/* dest goes nowhere: never Wi-Fi or Muse's tunnel, never the default route (a NULL would be), and what's
 * sent there is dropped and counted. */
static void check_nowhere(const ip4_addr_t *src, uint32_t dest)
{
    struct netif *n = route(src, dest);
    CHECK(n != NULL && n != &wifi && n != &tn && n != &wg);
    CHECK(!netif_is_up(n) && n->ip_addr.addr == 0);
    uint32_t before = muse_ts_lwip_dropped();
    ip4_addr_t d = addr(dest);
    CHECK(n->output(n, NULL, &d) == ERR_RTE);
    CHECK(muse_ts_lwip_dropped() == before + 1);
    CHECK(esp_calls == 0);
}

static const uint32_t TAILNET[] = {
    0x64656667u,   /* 100.101.102.103, Home Assistant */
    0x64400000u,   /* the range's first address */
    0x64400102u,   /* 100.64.1.2 */
    0x64646464u,   /* 100.100.100.100, Tailscale's DNS */
    0x647FFFFFu,   /* its last */
};
static const uint32_t ELSEWHERE[] = {
    0x643FFFFFu,   /* 100.63.255.255 */
    0x64800000u,   /* 100.128.0.0 */
    0xC0A8010Au,   /* 192.168.1.10, the LAN */
    0x08080808u,   /* 8.8.8.8 */
    0x0A0B0002u,   /* Muse's tunnel */
};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* Anything but the tailnet is ESP-IDF's hook's to answer, asked just as lwIP asked. */
static void check_elsewhere(void)
{
    for (size_t i = 0; i < COUNT(ELSEWHERE); i++) {
        const ip4_addr_t *srcs[] = { &ANY, NULL };
        for (size_t s = 0; s < 2; s++) {
            esp_calls = 0;
            CHECK(route(srcs[s], ELSEWHERE[i]) == esp_answer);
            CHECK(esp_calls == 1 && esp_src == srcs[s] && esp_dest == ELSEWHERE[i]);
        }
    }
    esp_calls = 0;
}

/* 0: no tunnel (joining, stopped, or WireGuard didn't start): the tailnet goes nowhere. */
static void no_tunnel(void)
{
    netifs(0xC0A80114u, 0xFFFFFF00u, false, 0, 0);
    for (size_t i = 0; i < COUNT(TAILNET); i++) {
        check_nowhere(&ANY, TAILNET[i]);
        check_nowhere(NULL, TAILNET[i]);
    }
    CHECK(!muse_ts_lwip_tunnel_up());
    check_elsewhere();
}

/* 1: the tunnel up: the tailnet goes through it, before lwIP's own routing looks at Wi-Fi. */
static void tunnel_up(void)
{
    netifs(0xC0A80114u, 0xFFFFFF00u, true, UP_LINK, 0x64400102u);
    for (size_t i = 0; i < COUNT(TAILNET); i++) {
        CHECK(route(&ANY, TAILNET[i]) == &wg);
        CHECK(route(NULL, TAILNET[i]) == &wg);
    }
    CHECK(esp_calls == 0);
    CHECK(muse_ts_lwip_tunnel_up());
    check_elsewhere();
}

/* 2: a WireGuard netif that can't carry it: down (a stop sets it down 100 ms before it goes), its link
 * down, no address, an address off the tailnet; and a netif that isn't MicroLink's. */
static void tunnel_not_usable(void)
{
    static const struct {
        uint8_t flags;
        uint32_t ip;
    } cases[] = {
        { 0, 0x64400102u },
        { NETIF_FLAG_UP, 0x64400102u },
        { NETIF_FLAG_LINK_UP, 0x64400102u },
        { UP_LINK, 0 },
        { UP_LINK, 0x0A000001u },
    };
    for (size_t i = 0; i < COUNT(cases); i++) {
        netifs(0xC0A80114u, 0xFFFFFF00u, true, cases[i].flags, cases[i].ip);
        CHECK(!muse_ts_lwip_tunnel_up());
        check_nowhere(&ANY, 0x64656667u);
        check_nowhere(NULL, 0x64656667u);
    }
    netifs(0xC0A80114u, 0xFFFFFF00u, true, UP_LINK, 0x64400102u);
    wg.name[1] = 'x';
    CHECK(!muse_ts_lwip_tunnel_up());
    check_nowhere(&ANY, 0x64656667u);
}

/* 3: a network that itself uses 100.64.0.0/10 (a carrier hotspot): its hosts there, its router included,
 * are the tailnet's to the panel: nowhere without the tunnel, through it with it (MicroLink's /10 netif,
 * first in the list, would take them anyway). Everything else is ESP-IDF's as ever. */
static void cgnat_network(void)
{
    netifs(0x64460105u, 0xFFFFFF00u, false, 0, 0);   /* Wi-Fi on a /24 inside 100.64.0.0/10 */
    check_nowhere(&ANY, 0x64460101u);                /* its router */
    check_nowhere(NULL, 0x64460101u);
    check_nowhere(&ANY, 0x64656667u);
    check_elsewhere();
    netifs(0x64460105u, 0xFFFFFF00u, true, UP_LINK, 0x64400102u);
    CHECK(route(&ANY, 0x64460101u) == &wg);
    CHECK(route(&ANY, 0x64656667u) == &wg);
}

/* 4: the tunnel's lwIP name, "wg" and its number (what netif_find() and so SO_BINDTODEVICE take), only
 * while it's up. */
static void tunnel_name(void)
{
    char name[6];
    netifs(0xC0A80114u, 0xFFFFFF00u, false, 0, 0);
    CHECK(!muse_ts_lwip_tunnel_name(name, sizeof(name)));
    netifs(0xC0A80114u, 0xFFFFFF00u, true, NETIF_FLAG_UP, 0x64400102u);
    CHECK(!muse_ts_lwip_tunnel_name(name, sizeof(name)));
    netifs(0xC0A80114u, 0xFFFFFF00u, true, UP_LINK, 0x64400102u);
    wg.num = 3;
    CHECK(muse_ts_lwip_tunnel_name(name, sizeof(name)) && !strcmp(name, "wg3"));
    wg.num = 255;
    CHECK(muse_ts_lwip_tunnel_name(name, sizeof(name)) && !strcmp(name, "wg255"));   /* IFNAMSIZ is 6 */
}

static struct tcp_pcb connection(uint32_t remote, uint16_t port, uint8_t type)
{
    struct tcp_pcb pcb = { .remote_port = port };
    pcb.remote_ip.u_addr.ip4 = addr(remote);
    pcb.remote_ip.type = type;
    return pcb;
}

/* 5: every TCP connection to Home Assistant's tailnet address, the session's and a probe's, aborted, and
 * nothing else: the LAN, another tailnet host, an IPv6 connection whatever its bytes. */
static void abort_connections(void)
{
    static struct tcp_pcb session, lan, probe, v6, other;
    session = connection(0x64656667u, 8123, IPADDR_TYPE_V4);
    lan = connection(0xC0A8010Au, 8123, IPADDR_TYPE_V4);
    probe = connection(0x64656667u, 8123, IPADDR_TYPE_V4);
    v6 = connection(0x64656667u, 8123, IPADDR_TYPE_V6);
    other = connection(0x64400102u, 443, IPADDR_TYPE_V4);
    session.next = &lan;
    lan.next = &probe;
    probe.next = &v6;
    v6.next = &other;
    tcp_active_pcbs = &session;
    CHECK(muse_ts_lwip_abort(0x64656667u) == 2);
    CHECK(aborted_n == 2 && aborted[0] == &session && aborted[1] == &probe);
    CHECK(tcp_active_pcbs == &lan && lan.next == &v6 && v6.next == &other && other.next == NULL);
    CHECK(muse_ts_lwip_abort(0x64656667u) == 0);
    tcp_active_pcbs = NULL;
    CHECK(muse_ts_lwip_abort(0x64656667u) == 0 && aborted_n == 2);
}

/* 6: no session can run (Tailscale off, or never set up): no tailnet, so 100.64.0.0/10 is ESP-IDF's to route,
 * a carrier hotspot's router included, and lwIP's to forward; armed again, it's held again. */
static void disarmed(void)
{
    netifs(0x64460105u, 0xFFFFFF00u, false, 0, 0);   /* Wi-Fi on a /24 inside 100.64.0.0/10 */
    muse_ts_lwip_set_armed(false);
    CHECK(!muse_ts_lwip_armed());
    uint32_t dropped = muse_ts_lwip_dropped();
    for (size_t i = 0; i < COUNT(TAILNET); i++) {
        esp_calls = 0;
        CHECK(route(&ANY, TAILNET[i]) == esp_answer && esp_calls == 1 && esp_dest == TAILNET[i]);
        CHECK(LWIP_HOOK_IP4_CANFORWARD(NULL, TAILNET[i]) == -1);
    }
    esp_calls = 0;
    CHECK(route(&ANY, 0x64460101u) == esp_answer && esp_calls == 1);   /* its router */
    CHECK(muse_ts_lwip_dropped() == dropped);
    check_elsewhere();
    muse_ts_lwip_set_armed(true);
    check_nowhere(&ANY, 0x64460101u);
    CHECK(LWIP_HOOK_IP4_CANFORWARD(NULL, 0x64656667u) == 0);
}

/* lwIP's netif_get_by_index(): what a socket bound with SO_BINDTODEVICE sends through, by the index it kept. */
static struct netif *by_index(unsigned idx)
{
    struct netif *n;
    NETIF_FOREACH(n) {
        if (idx == (unsigned)n->num + 1) {
            return n;
        }
    }
    return NULL;
}

/* 7: MicroLink numbers its netif as netif_add() would (ml_wg_mgr.c), so the index a bound socket keeps is the
 * tunnel's alone: with lwIP's loopback at 0 it never takes 0, and once the tunnel is gone the index finds nothing,
 * never the loopback, as upstream's number 0 did. */
static void numbered_like_netif_add(void)
{
    static struct netif lo;
    char name[6];
    netifs(0xC0A80114u, 0xFFFFFF00u, false, 0, 0);
    lo = (struct netif){ .ip_addr = addr(0x7F000001u), .netmask = addr(0xFF000000u), .output = sent, .mtu = 16384,
                         .flags = UP_LINK, .name = { 'l', 'o' }, .num = 0 };
    wifi.num = 2;
    tn.num = 3;
    tn.next = &lo;   /* lwIP adds the loopback first, and netif_add() puts each new netif in front */
    wg = (struct netif){ .ip_addr = addr(0x64400102u), .netmask = addr(0xFFC00000u), .output = sent, .mtu = 1420,
                         .flags = UP_LINK, .name = { 'w', 'g' } };
    wg_number(&wg);
    CHECK(wg.num == 1);   /* the lowest free */
    wg.next = netif_list;
    netif_list = &wg;   /* spliced in front, as wg_init_interface() does */
    CHECK(muse_ts_lwip_tunnel_name(name, sizeof(name)) && !strcmp(name, "wg1"));
    unsigned bound = (unsigned)wg.num + 1;
    CHECK(by_index(bound) == &wg && by_index(1) == &lo);
    netif_list = wg.next;   /* netif_remove() */
    CHECK(by_index(bound) == NULL);
    wifi.num = 1;           /* 0 to 2 taken, in no order: 3 */
    tn.num = 2;
    wg_number(&wg);
    CHECK(wg.num == 3);
    wg.num = 0;             /* upstream's: the loopback's index, once the tunnel is gone */
    wg.next = netif_list;
    netif_list = &wg;
    CHECK(by_index(1) == &wg);
    netif_list = wg.next;
    CHECK(by_index(1) == &lo);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        return 2;
    }
    switch (atoi(argv[1])) {
    case 0: no_tunnel(); break;
    case 1: tunnel_up(); break;
    case 2: tunnel_not_usable(); break;
    case 3: cgnat_network(); break;
    case 4: tunnel_name(); break;
    case 5: abort_connections(); break;
    case 6: disarmed(); break;
    case 7: numbered_like_netif_add(); break;
    default: return 2;
    }
    return 0;
}
