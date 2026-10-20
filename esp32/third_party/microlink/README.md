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
| Licenses | MicroLink: MIT, see [`LICENSE`](LICENSE) and its notices. wireguard-lwip: BSD-3-Clause, see [`components/microlink/components/wireguard_lwip/LICENSE`](components/microlink/components/wireguard_lwip/LICENSE). The X25519 code: MIT, see [`x25519-license.txt`](x25519-license.txt) |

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
| `components/microlink/src/ml_derp.c` | upstream, modified by Meta: its packet and frame copies come from PSRAM, and its task closes the relay connection (socket and TLS context) when it ends, which nothing did: each stop leaked one of lwIP's sockets | MIT |
| `components/microlink/src/ml_wg_mgr.c` | upstream, modified by Meta: DISCO's decrypted copy comes from PSRAM; when the task ends it clears its netif pointer under lwIP's core lock before freeing anything (it was cleared after the free, outside the lock), and wipes (`mbedtls_platform_zeroize`) and frees the WireGuard device (14 KB with its peers and their keys), which nothing did: each stop leaked it; the peers' endpoints (`wireguardif_update_endpoint`) and the netif's address change under the core lock, as the rest of its lwIP calls did; "DERP output cb: not connected", which runs under the core lock once per dropped packet, logs once every 10 s at most | MIT |
| `components/microlink/src/microlink.c` | upstream, modified by Meta: its six queues are in PSRAM (`xQueueCreateWithCaps`, about 9 KB) | MIT |
| `components/microlink/components/wireguard_lwip/src/wireguardif.c` | upstream, modified by Meta: no raw `printf` (it ran under lwIP's core lock and stalled lwIP on the UART); accepts only IPv4 packets addressed to this node, so nothing from the tailnet is forwarded on to the LAN or Muse's tunnel (IPv6 was let through unfiltered); `wireguardif_periodic()` holds the core lock while it touches the keypairs and sends keepalives, so they can't share a send counter with a data packet, and `wireguardif_connect_derp()` changes the endpoint under it too (the handshake's X25519 work runs outside it in both). The other way, lwIP forwarding into the tailnet, is refused by a forwarding hook built into lwIP (`components/muse_ts/lwip/muse_ts_lwip_hooks.h`): a check here couldn't tell a forwarded packet from the panel's own | BSD-3-Clause |
| `README.md`, `UPSTREAM.sha256` | Meta | Apache-2.0 |

Every change in the code is marked `Muse:` or is a `malloc` turned into
`ml_psram_malloc` (an `xQueueCreate` into `xQueueCreateWithCaps`).
The PSRAM copies are freed with `free()` as before: `heap_caps_malloc()`
memory can be.

Left out: upstream's examples, docs, `TESTING_GUIDE.md`, root `CMakeLists.txt`
and `README.md`, the `components/wireguard_lwip` symlink, and wireguard-lwip's
`example/` and `src/crypto/cortex/` (ARM Cortex-M0 X25519, which isn't
built).

`UPSTREAM.sha256` holds the SHA-256 of every vendored file as it is at the
pinned commit. `tests/test_muse_ts.py` checks that each file the table above
doesn't list as modified still matches it.

## Updating

1. Check out the new commit, copy the same files, and write
   `UPSTREAM.sha256` from that clean copy (`shasum -a 256`, paths relative to
   this directory, sorted).
2. Apply the changes the table lists as Meta's again, and check each is still
   needed.
3. Build `MUSE_TAILSCALE=1 tools/muse/board.sh build p4-86` and run
   `tests/test_muse_ts.py`.
4. Update the commit, trees and version above.
