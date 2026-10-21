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

#ifdef __cplusplus
extern "C" {
#endif

/*
 * A value made fit for the log or the console, in place: every mask is no
 * longer than what it replaces. Anywhere in it, a tailnet address
 * (100.64.0.0/10) shows as 100.x.y.z, an address in Tailscale's IPv6 range
 * (fd7a:115c:a1e0::/48) as fd7a:115c:a1e0:x, a MagicDNS name (*.ts.net) as
 * x.ts.net and a Home Assistant Cloud host (*.nabu.casa) as x.nabu.casa.
 * With `url` (a URL, or a host with or without a port: ha.url, hatch.host)
 * also no user:password@ (up to the last '@' after the scheme; without a
 * scheme, only a "user:password@"), and a numeric host other than a plain
 * dotted quad (100.64.1, 1681915905, 0x64.0x40.0.1: forms lwIP reads as an
 * address) shows as x.x.x.x. Built on every board with Muse: the setup
 * commands' log (muse_ble.c) and the console's @ha line use it.
 */
void muse_home_redact(char *text, bool url);

#ifdef __cplusplus
}
#endif
