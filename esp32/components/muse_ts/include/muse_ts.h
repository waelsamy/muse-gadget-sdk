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
 * enough) and never holds the key.
 */
bool muse_ts_command(const char *cmd, const char *value, char *res, size_t len);

/* The console's @ts line: state, tailnet address and name, DERP region, peers, Home Assistant's
 * address and path, the clock, memory. No secrets. Returns snprintf's length. */
int muse_ts_status_json(char *out, size_t len);

/*
 * Home Assistant over the tailnet, for the Home Assistant layer's endpoints: "http://100.x.y.z:8123"
 * while the panel is connected with its WireGuard tunnel up, ts.ha is set and that node is in its netmap;
 * false otherwise. Plain http (ws://) is right here: WireGuard encrypts it, and lwIP sends 100.64.0.0/10
 * through the tunnel or nowhere (components/muse_ts/lwip/muse_ts_lwip_hooks.h).
 */
bool muse_ts_ha_url(char *out, size_t len);

/*
 * Whether Home Assistant's layer may open url (its transport's open): false for a plain ws:// or http://
 * URL to a tailnet address (100.64.0.0/10, or Tailscale's IPv6 range, which MicroLink doesn't carry) that
 * isn't muse_ts_ha_url()'s host, as any is while the tunnel is down: lwIP would drop it, and without that,
 * it would go out on Wi-Fi, Home Assistant's token and all. wss://, https:// and other hosts are fine.
 */
bool muse_ts_url_allowed(const char *url);

/* A setup command whose value mustn't be logged or echoed: ts.authkey in any case, or a tailnet key
 * ("tskey-", any case) in the command or its value, sent by mistake under another command. */
bool muse_ts_secret(const char *cmd, const char *value);

/* text holds a tailnet key ("tskey-", any case): a key sent without its command. */
bool muse_ts_holds_key(const char *text);

/* Zeroes buf (NULL: nothing) in a way the compiler keeps: a command buffer that may have held a key,
 * before it's freed. */
void muse_ts_wipe(void *buf, size_t len);

/* Goes up each time muse_ts_ha_url()'s answer changes. */
uint32_t muse_ts_ha_epoch(void);

/* fn(arg) on the Tailscale task each time muse_ts_ha_url()'s answer changes: post, don't block. */
void muse_ts_set_ha_listener(void (*fn)(void *arg), void *arg);

#ifdef __cplusplus
}
#endif
