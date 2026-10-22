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
 * address; a bare IPv6 address isn't one) shows as x.x.x.x. Built on every
 * board with Muse: the setup commands' log (muse_ble.c) and the console's
 * @ha line use it.
 */
void muse_home_redact(char *text, bool url);

/*
 * Whether a setup command's value looks like a credential: an SDK token's
 * "mgst_" or a Tailscale key's "tskey-" anywhere in it, in any case, or a run
 * no name or id makes: 40 base64url characters (letters, digits, '-' and
 * '_') in a row, or 20 letters and digits in a row with capitals, small
 * letters and digits among them. A UUID, Home Assistant's area ids and
 * hyphenated names ("Network-name-that-is-32-bytes-ok") are none of these.
 * The setup commands never log such a value (muse_ble.c).
 */
bool muse_home_looks_secret(const char *text);

/*
 * As muse_home_looks_secret(), for a host name or a URL, where '-' joins
 * words ("homeassistant-raspberrypi-living-room-01"): its 40 in a row are
 * letters, digits and '_'. hatch.host and ha.url refuse what this flags, a
 * CamelCase host name of 20 or more letters and digits among them: DNS
 * takes it in small letters.
 */
bool muse_home_name_looks_secret(const char *text);

/*
 * Whether text holds a control character: a byte below 0x20 or 0x7f, or in
 * UTF-8 a C1 control (U+0080-U+009F, NEL among them) or a line or paragraph
 * separator (U+2028, U+2029), which log viewers and Python's splitlines()
 * take for a line break. With `utf8`, also any byte that isn't part of
 * well-formed UTF-8 (a raw 0x9b is a terminal's 8-bit CSI), as the Settings
 * row shows such bytes as "?". wifi.ssid and wifi.forget refuse the first
 * kind (an SSID in another encoding is still a name); a log line shows no
 * value holding either.
 */
bool muse_home_has_control(const char *text, bool utf8);

/*
 * A network's name as the log shows it: the name, or "(N characters)" in buf
 * where it looks like a credential (muse_home_looks_secret()), as a password
 * typed into the name's field does, holds a control character or bytes that
 * aren't UTF-8 (muse_home_has_control()) or an '=' (a name kept from before
 * wifi.ssid refused one holding a second command, "Home wifi.pass=..."; or
 * one from a scan, which may hold anything), or holds anything
 * muse_home_redact() masks: a tailnet address or a MagicDNS or Home
 * Assistant Cloud name typed into the wrong field. Muse's settings and Link
 * log names so.
 */
#define MUSE_HOME_SSID_SHOWN_MAX 24
const char *muse_home_ssid_shown(const char *ssid, char *buf, size_t len);

/*
 * Whether host[0, n) is a host name, dot-separated labels of up to 63
 * letters, digits and '-', none starting or ending with '-', maybe with a
 * trailing dot (an IPv4 address is one), or, holding a ':', an IPv6 address
 * (hex digits, ':' and '.', two ':' at least): hatch.host's value, and
 * ha.url's host (an IPv6 one in its brackets).
 */
bool muse_home_host_ok(const char *host, size_t n);

/*
 * The Muse server setting's check, for every way a value comes in (the setup
 * commands, the panel's Settings, one kept from before): NULL for a host
 * name or an address it takes (empty: the default server), else the error
 * the setup commands answer. Refused: what isn't a host name or an address,
 * or is a numeric host lwIP reads its own way (not a plain dotted quad: "not
 * a host name"), what muse_home_name_looks_secret() flags ("looks like a
 * secret"), and anything muse_home_redact() masks, a tailnet address, a
 * MagicDNS name or a Home Assistant Cloud host ("private address, not a Muse
 * server"): STATUS shows the setting as it is.
 */
const char *muse_home_hatch_host_error(const char *host);

/*
 * The VM setting's: NULL for empty (the account's default VM) or a VM's id
 * as fetch_vms names it, a UUID (noise_upgrade.h; the first label of the
 * VM's wss:// URL is the same id), else "error: not a VM id".
 */
const char *muse_home_hatch_vm_error(const char *vm);

#ifdef __cplusplus
}
#endif
