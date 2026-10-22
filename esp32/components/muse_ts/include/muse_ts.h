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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Tailscale on the 86 panel (CONFIG_MUSE_HOME_TAILSCALE, experimental): the
 * panel joins the tailnet with MicroLink (third_party/microlink) so it can
 * reach Home Assistant's own tailnet address from anywhere. Only that build
 * compiles this; callers wrap their calls in #if CONFIG_MUSE_HOME_TAILSCALE.
 *
 * Settings are in NVS (namespace "ts", see ts_config.h), set with the ts.*
 * setup commands; the auth key is never logged or echoed. The panel joins
 * once it has an IP and an auth key (none once it has joined), and never
 * before the clock is set (the home pages' SNTP: WireGuard stamps its
 * handshakes with it).
 */

/* Once, from muse_home's start (the LVGL task): starts the Tailscale task and returns at once. */
void muse_ts_start(void);

/*
 * A "ts.*" setup command (cmd without the '=', value after it): ts.authkey, ts.ha, ts.name, ts.up,
 * ts.down, ts.status and ts.forget. False for any other command. The result fits res (56 bytes is
 * enough) and never holds the key, nor Home Assistant's address.
 */
bool muse_ts_command(const char *cmd, const char *value, char *res, size_t len);

/* The console's @ts line: state, tailnet address and name, DERP region, peers, what the panel knows of
 * Home Assistant's address (never the address: it's private), the clock, memory. No secrets. Returns
 * snprintf's length. */
int muse_ts_status_json(char *out, size_t len);

/* url's host is a tailnet address (100.64.0.0/10): Home Assistant's layer refuses one in ha.url, which would
 * carry the token in clear by the default route whenever no session can run; ts.ha takes it. */
bool muse_ts_url_in_tailnet(const char *url);

/*
 * Home Assistant's tailnet endpoint, ha.c's cfg.url_tailnet (HA_SPEC 3.7, 4.2): "http://100.x.y.z:8123",
 * from ts.ha when it's an address, else the address a ts.ha name last resolved to among the tunnel's peers
 * (a name never goes to ha.c: the panel's own DNS would resolve it outside the tunnel); false while there's
 * none. It stays while the tunnel comes and goes, and changes only with ts.ha or what its name resolves to.
 */
bool muse_ts_ha_tailnet_url(char *out, size_t len);

/*
 * The tunnel to Home Assistant: "http://100.x.y.z:8123" while MicroLink's WireGuard netif is up and Home
 * Assistant's node is one of its WireGuard peers, so lwIP sends that address into the tunnel; false
 * otherwise. MicroLink's control connection doesn't count: WireGuard carries on while it reconnects. Home
 * Assistant's port takes the tunnel as up only while this is its url_tailnet (ha_set_tailnet_up()). Plain
 * http (ws://) is right there: WireGuard encrypts it.
 */
bool muse_ts_ha_url(char *out, size_t len);

/* The WireGuard netif's lwIP name ("wg" and its number: esp_websocket_client's and esp-tls's if_name, for
 * SO_BINDTODEVICE) while it's up; false otherwise. out has room for 6 bytes. */
bool muse_ts_tunnel_ifname(char *out, size_t len);

/*
 * Aborts every TCP connection to url's host, a tailnet address as muse_ts_ha_tailnet_url() gives it: an RST
 * each, nothing more sent and nothing left for lwIP to retransmit (the token, say) by whatever route is
 * left. Home Assistant's port calls it for its tailnet connection and probe when the tunnel goes down.
 * Returns how many.
 */
int muse_ts_abort(const char *url);

/* Whether a setup line is ts.authkey (any case) or holds a tailnet key ("tskey-", any case) in its command or
 * value. Nothing calls it: what a setup command logs is muse_ble.c's allowlist's to decide (VALUE_LOGGED,
 * COMMANDS), in every build, and a key under another command is refused with muse_ts_misplaced_key(). */
bool muse_ts_secret(const char *cmd, const char *value);

/* text holds a tailnet key ("tskey-", any case): a key sent without its command. */
bool muse_ts_holds_key(const char *text);

/* The answer that refuses a line whose command or value holds a tailnet key when the command isn't
 * ts.authkey, whatever the command, so the key is neither saved (as a name, a host or an SSID), shown nor
 * sent on (a chat=); NULL for any other line. */
const char *muse_ts_misplaced_key(const char *cmd, const char *value);

/* Zeroes buf (NULL: nothing) in a way the compiler keeps. Nothing calls it: muse_ble.c and the console wipe
 * every command buffer with mbedtls_platform_zeroize(). */
void muse_ts_wipe(void *buf, size_t len);

/* Goes up each time muse_ts_ha_url()'s or muse_ts_ha_tailnet_url()'s answer changes. */
uint32_t muse_ts_ha_epoch(void);

/* fn(arg) on the Tailscale task each time muse_ts_ha_url()'s or muse_ts_ha_tailnet_url()'s answer changes:
 * post, don't block. */
void muse_ts_set_ha_listener(void (*fn)(void *arg), void *arg);

#ifdef __cplusplus
}
#endif
