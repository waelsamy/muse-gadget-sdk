<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# MicroLink

A Tailscale client for ESP-IDF: MicroLink, from espkvm's `idf6` branch (the
mbedTLS 4 / PSA port that builds on the ESP32-P4). Only the 86 panel's
experimental Tailscale build uses it (`components/muse_ts`,
`CONFIG_MUSE_HOME_TAILSCALE`): `components/muse_ts/idf_component.yml` adds
its two components by path for that build alone, so no other build compiles
them or sees their Kconfig.

It lives outside `components/` on purpose: ESP-IDF registers every component
there in every build, Kconfig included.

| | |
|---|---|
| Upstream | https://github.com/espkvm/microlink, branch `idf6` |
| Commit | `4856f01da173e5ee6011e0f84ff9d51afa807412` (2026-10-20, "Keep net_io, derp_tx and coord stacks in PSRAM"), MicroLink 2.2.0 |
| Trees | repository `77a7aa65d02e7d41dd6dcbe7cf32eb30daf81f55`, `components/microlink` `ad8db9c21cfc308ced45d6b24191f4f573415409`, `components/microlink/components/wireguard_lwip` `94d3d283ac35760119a706f05b8af3fa92558e0e` |
| Also pinned by | ESP-KVM 0.67.0 (`7b61f7c`), as its `third_party/microlink` submodule |
| Licenses | MicroLink: MIT, see [`LICENSE`](LICENSE) and its notices. wireguard-lwip: BSD-3-Clause, see [`components/microlink/components/wireguard_lwip/LICENSE`](components/microlink/components/wireguard_lwip/LICENSE). The X25519 code: MIT, see [`x25519-license.txt`](x25519-license.txt). The rest of the crypto code: [Third-party notices](#third-party-notices) |

## Read this first

- MicroLink isn't Tailscale's software. Its `LICENSE` says it "is based on
  reverse engineering of the Tailscale protocol", and that it isn't
  affiliated with or endorsed by Tailscale Inc. That's fine for a person's
  own panel on their own tailnet. Anything that ships needs a legal review
  first (Tailscale's terms of service, section 2.3).
- It trusts the control server and the DERP relays without checking their
  TLS certificates: the Noise handshake authenticates the control server
  against a key compiled into the client. It enforces no ACLs and has no
  Tailnet Lock, so any tailnet node that can reach the panel gets through.
  Its keys sit in plain NVS.

## What's upstream and what's ours

| File | From | License |
|---|---|---|
| `LICENSE`, `x25519-license.txt`, `components/microlink/` | upstream, unmodified except below | MIT, BSD-3-Clause |
| `components/microlink/src/ml_net_io.c` | upstream, modified by Meta: its packet copies come from PSRAM (`ml_psram_malloc`) | MIT |
| `components/microlink/src/ml_derp.c` | upstream, modified by Meta: its packet and frame copies come from PSRAM, and its task closes the relay connection (socket and TLS context) when it ends, which nothing did: each stop leaked one of lwIP's sockets; the connection moves to the home DERP region when that changes (it follows the priority peer's: `ml_coord.c`), reading it once per connect and noting where it went (`muse_derp_region`); a relay that's down is tried again every 30 s (after three failed tries nothing tried again until the control connection came back) | MIT |
| `components/microlink/src/ml_wg_mgr.c` | upstream, modified by Meta: DISCO's decrypted copy comes from PSRAM; when the task ends it clears its netif pointer under lwIP's core lock before freeing anything (it was cleared after the free, outside the lock), and wipes (`mbedtls_platform_zeroize`) and frees the WireGuard device (14 KB with its peers and their keys), which nothing did: each stop leaked it; the peers' endpoints (`wireguardif_update_endpoint`) and the netif's address change under the core lock, as the rest of its lwIP calls did; "DERP output cb: not connected", which runs under the core lock once per dropped packet, logs once every 10 s at most; the WireGuard netif, spliced into lwIP's list without `netif_add()`, gets a number no other netif has, as `netif_add()` would give it (it kept 0, so its index, which `SO_BINDTODEVICE` keeps, was the loopback's too); the lines that name a peer (evicting one for a priority peer, a full table, no UDP path or usable endpoint, a CallMeMaybe that couldn't go) log at info, which the panel's builds leave out, not warning: Home Assistant's MagicDNS name and other nodes' addresses stay out of the log; the priority peer gets a CallMeMaybe with each round of direct-path probes, as tailscaled sends one with its pings, and one with a ping each time the relay connects (after a move to its region, `muse_call_priority()`) | MIT |
| `components/microlink/src/ml_coord.c` | upstream, modified by Meta: notes what the control server made of each registration in `muse_reg` (authorized, refused, a login wanted, the node key expired, waiting for approval) and logs which, never the server's text, and takes an admin's approval from a map's self node (`MachineAuthorized`, in the first map or the long poll's) for a machine that waited for it (its "First 100 chars" line on a parse failure is gone); an HTTP 4xx other than 408 and 429 counts as refused whatever the body, read from the response's `:status` (`muse_h2_status()`, an HPACK reader for how Go's HTTP/2 server sends it); wipes the RegisterRequest's copies of the auth key (cJSON's, the JSON, the HTTP/2 frame) before freeing them; "Peer update queue full, dropping", which names the peer, logs at info, not warning; the priority peer, which the app names by address or by MagicDNS name (`muse_ml_set_priority()`: the whole name or its first label, in any case), is looked for in every netmap as it's read, among all its peers and before wg_mgr takes them, so a name resolves and the peer gets its WireGuard slot on a tailnet bigger than the table, and its node ID and home DERP region are noted, from whole netmaps (a Stream=false answer is one, `Peers` or not), `PeersChanged`, and the long poll's `PeersRemoved` and `PeersChangedPatch`, which name it by node ID (the handlers here take node keys there, so they never match what Tailscale sends); another priority peer brings a fresh netmap (a reconnect); the home DERP region follows the priority peer's, since a DERP server hands a packet only to a client connected to it (`muse_derp_follow()`: at once the first time, then once its new region has held 10 s, at most once a minute, and back to MicroLink's own choice 10 minutes after the peer left the netmap or at once without one), and once the relay is there an endpoint update tells the control server (PreferredDERP); once a session has chosen its home, a map's or a registration's HomeDERP (the PreferredDERP sent, said back) doesn't undo it | MIT |
| `components/microlink/include/microlink_internal.h` | upstream, modified by Meta: `muse_reg` and its `ML_REG_*` values (`ML_REG_NODE_EXPIRED` apart from a login), read by `components/muse_ts`; `muse_ml_set_priority()`, the priority peer's fields (`muse_prio_*`), the home's (`muse_derp_own`, `muse_derp_said`, `muse_follow`) and the relay's region (`muse_derp_region`); `components/muse_ts` reads the priority peer's region and the relay's | MIT |
| `components/microlink/src/microlink.c` | upstream, modified by Meta: its six queues are in PSRAM (`xQueueCreateWithCaps`, about 9 KB) | MIT |
| `components/microlink/components/wireguard_lwip/src/wireguardif.c` | upstream, modified by Meta: no raw `printf` (it ran under lwIP's core lock and stalled lwIP on the UART); accepts only IPv4 packets addressed to this node, so nothing from the tailnet is forwarded on to the LAN or Muse's tunnel (IPv6 was let through unfiltered); `wireguardif_periodic()` holds the core lock while it touches the keypairs and sends keepalives, so they can't share a send counter with a data packet, and `wireguardif_connect_derp()` changes the endpoint under it too (the handshake's X25519 work runs outside it in both). The other way, lwIP forwarding into the tailnet, is refused by a forwarding hook built into lwIP (`components/muse_ts/lwip/muse_ts_lwip_hooks.h`): a check here couldn't tell a forwarded packet from the panel's own | BSD-3-Clause |
| `components/microlink/components/wireguard_lwip/src/wireguard-platform-esp32.c`, `components/microlink/components/wireguard_lwip/src/wireguard-platform.h` | upstream, modified by Meta: the handshake timestamp never goes back: the greatest of the wall clock, a floor the app gives it (`wireguard_platform_set_time_floor()`, kept in NVS by `components/muse_ts`) plus the uptime since, and the last one plus a microsecond; `wireguard_platform_time_now()` says what that clock reads | BSD-3-Clause |
| `README.md`, `UPSTREAM.sha256` | Meta | Apache-2.0 |

Every change in the code is marked `Muse:` or is a `malloc` turned into
`ml_psram_malloc` (an `xQueueCreate` into `xQueueCreateWithCaps`, a `free` of
the RegisterRequest's buffers into `free_wiped`).
The PSRAM copies are freed with `free()` as before: `heap_caps_malloc()`
memory can be.

Left out: upstream's examples, docs, `TESTING_GUIDE.md`, root `CMakeLists.txt`
and `README.md`, the `components/wireguard_lwip` symlink, and wireguard-lwip's
`example/` and `src/crypto/cortex/` (ARM Cortex-M0 X25519, which isn't
built).

`UPSTREAM.sha256` holds the SHA-256 of every vendored file as it is at the
pinned commit. `tests/test_muse_ts.py` checks that each file the table above
doesn't list as modified still matches it.

## Third-party notices

The code MicroLink and wireguard-lwip carry from elsewhere, as their headers
say:

| Files | From | License |
|---|---|---|
| `components/microlink/src/x25519.c`, `components/microlink/components/wireguard_lwip/src/crypto/refc/x25519.c` | STROBE, Mike Hamburg, Copyright (c) 2015-2016 Cryptography Research, Inc. | MIT, [`x25519-license.txt`](x25519-license.txt) |
| `components/microlink/components/wireguard_lwip/src/crypto/refc/blake2s.c`, `blake2s.h` | the reference code of RFC 7693 (BLAKE2), M-J. Saarinen and J-P. Aumasson, an IETF Trust Code Component | Simplified BSD License, below |
| `components/microlink/components/wireguard_lwip/src/crypto/refc/poly1305-donna*` | poly1305-donna, Andrew Moon (https://github.com/floodyberry/poly1305-donna) | public domain or MIT |
| `components/microlink/src/nacl_box.c`, `nacl_box.h` | after TweetNaCl (Bernstein, van Gastel, Janssen, Lange, Schwabe, Smetsers) and D. J. Bernstein's reference code | public domain |
| `components/microlink/components/wireguard_lwip/src/crypto/refc/chacha20.c`, `chacha20poly1305.c` | wireguard-lwip, Daniel Hope, after D. J. Bernstein's ChaCha20 and the RFC 7539 construction | BSD-3-Clause, wireguard-lwip's `LICENSE` |

RFC 7693's code, under the IETF Trust's Legal Provisions (section 4.e):

> Copyright (c) 2015 IETF Trust and the persons identified as authors of the
> code. All rights reserved.
>
> Redistribution and use in source and binary forms, with or without
> modification, are permitted provided that the following conditions are
> met:
>
> - Redistributions of source code must retain the above copyright notice,
>   this list of conditions and the following disclaimer.
> - Redistributions in binary form must reproduce the above copyright
>   notice, this list of conditions and the following disclaimer in the
>   documentation and/or other materials provided with the distribution.
> - Neither the name of Internet Society, IETF or IETF Trust, nor the names
>   of specific contributors, may be used to endorse or promote products
>   derived from this software without specific prior written permission.
>
> THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS
> IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
> THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
> PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR
> CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
> EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
> PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
> PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
> LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
> NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
> SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

## Updating

1. Check out the new commit, copy the same files, and write
   `UPSTREAM.sha256` from that clean copy (`shasum -a 256`, paths relative to
   this directory, sorted).
2. Apply the changes the table lists as Meta's again, and check each is still
   needed.
3. Build `MUSE_TAILSCALE=1 tools/muse/board.sh build p4-86` and run
   `tests/test_muse_ts.py`.
4. Update the commit, trees and version above.
