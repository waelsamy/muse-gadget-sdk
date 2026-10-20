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

# muse_ts: Tailscale on the 86 panel (experimental)

The Waveshare ESP32-P4-86 panel can join your tailnet, so its home pages
reach Home Assistant from anywhere: Home Assistant runs the Tailscale add-on,
which gives it its own tailnet address (100.x, or a MagicDNS name), and the
panel connects to `ws://<that address>:8123` through the tunnel. Tailscale
ships no client for microcontrollers, so this uses MicroLink
([`third_party/microlink`](../../third_party/microlink/README.md)), a client
others built from Tailscale's protocol. Read that README's "Read this first"
before you rely on it.

It's off everywhere (`CONFIG_MUSE_HOME_TAILSCALE`, default n, a menu only the
86 panel has, and only with Home Assistant, `CONFIG_MUSE_HOME_HA`, whose start
starts it). Its own build turns it on, and no other build compiles any of it
or changes.

| Path | What |
|---|---|
| `muse_ts.c` | the `muse_ts` task: starts, watches and stops the MicroLink session; NVS; status; Home Assistant's URL |
| `ts_config.c`, `ts_config.h` | the settings, their checks, the `ts.*` commands and the status text: plain C, run on the host by `tests/test_muse_ts.py` |
| `muse_time.c` | SNTP and the time zone |
| `lwip/muse_ts_lwip_hooks.h` | lwIP's forwarding hook, built into lwIP in this build alone: nothing is forwarded into the tailnet |
| `include/muse_ts.h` | what the rest of the firmware calls |
| `idf_component.yml` | adds MicroLink (`microlink`, `wireguard_lwip`) by path, for this build alone |
| `Kconfig` | the switch, build-local seeds, the time server and zone |

## Build

```sh
MUSE_TAILSCALE=1 tools/muse/board.sh build p4-86    # build-muse-waveshare-p4-86-tailscale/
MUSE_TAILSCALE=1 tools/muse/board.sh flash p4-86
```

`MUSE_TAILSCALE=1` adds
[`devices/sdkconfig.muse-tailscale`](../../devices/sdkconfig.muse-tailscale)
(the switch, 16 lwIP sockets, a 4 KB lwIP task stack, MicroLink sized for a
home tailnet) and builds in its own directory, so the stock 86 panel build
is untouched. Like any build, it needs the SDK token in that directory's
`sdkconfig`; Home Assistant's URL and token come from NVS, as on the stock
build, or from the `CONFIG_MUSE_HOME_HA_*` seeds in that same `sdkconfig`.
`cmake/validate_config.cmake` stops the build, saying what to fix, if the
switch is on without what MicroLink needs (core locking, the netif bridge,
ChaCha20-Poly1305, 16 sockets, PSRAM) or with one of MicroLink's own options
that don't belong here (its web server, its modem, its credentials), and if
the fragment is in a build whose switch Kconfig dropped (another board, or
Home Assistant off), which would otherwise quietly be the stock build.

## Set it up

Home Assistant already has the Tailscale add-on. Then:

1. In Tailscale's admin console (Machines), note Home Assistant's 100.x
   address or MagicDNS name, and turn on "Disable key expiry" for it. From a
   phone on Tailscale with Wi-Fi off, check that `http://<that address>:8123`
   opens Home Assistant.
2. Optional, if you use ACLs: tag the panel (`tag:panel`) and let it reach
   Home Assistant on TCP 8123 only. Tailnet Lock must be off: MicroLink can't
   sign.
3. Make an auth key (Settings > Keys): reusable, pre-approved, tagged if you
   tag, not ephemeral. Keep it in a file only you can read
   (`~/.tailscale-authkey`, mode 600); don't paste it into chats or docs.
4. On the panel (serial lines start with `>`; the Muse app's command
   characteristic takes the same text without it):

   ```
   >ts.ha=100.101.102.103        # Home Assistant's tailnet address or name
   >ts.authkey=tskey-auth-...    # never echoed
   >ts.status                    # until "connected"
   ```

   The panel shows up in the admin console as `muse-p4-86-xxxxxx` (or
   `ts.name`). Turn off key expiry for it too. Until Home Assistant's layer
   tries the tailnet by itself (below), point it there by hand:
   `>ha.url=http://100.101.102.103:8123` then `>ha.connect`. That works at
   home too: the tunnel finds the direct path over the LAN.
5. The user whose token the panel holds must not be "local only" in Home
   Assistant: a 100.x address isn't on its local network.

## Commands

| Command | What it does | Answer |
|---|---|---|
| `ts.authkey=K` | saves the auth key (`tskey-`, letters, digits, `-`, `_`; 20 to 127 characters) and restarts the session with it, joined or not; empty clears it, and a panel that has joined stays on the tailnet with its node key | `ok: saved`, `ok: cleared`; never the key |
| `ts.ha=A` | saves Home Assistant's address: a 100.64.0.0/10 address or a host name, `:port` if it isn't 8123, with or without `http://`/`ws://`; empty: none | `ok: http://A:8123`, or `ok: saved (ts.status shows it)` for a name too long to fit a BLE answer |
| `ts.name=N` | the panel's tailnet name (one DNS label); empty: `muse-p4-86-` and the end of its MAC | `ok` |
| `ts.up`, `ts.down` | on or off, kept across restarts | `ok` |
| `ts.status` | the state; over serial `>ts.status` prints `@ts {json}` instead | `connected 100.64.1.2 dxb 3 peers` |
| `ts.forget` | leaves the tailnet: stops, wipes MicroLink's keys and peer cache and the `ts` settings. The panel's next join is a new machine; delete the old one in the admin console | `ok: leaving the tailnet` |

`@ts` has `state`, `enabled`, `key` (set or not), `joined`, the panel's
`ip` and MagicDNS `name`, the home DERP `region` and `code`, `peers`,
Home Assistant's `addr`, what it resolved to, how it's reached (`direct`,
`derp`, or `absent` from the netmap) and the `url` handed out, whether the
clock is set, the node key's expiry, and free internal RAM and PSRAM. No
secrets: the status has no field the key could go in.

## Settings

NVS namespace `ts` (MicroLink keeps its node keys in `microlink` and its peer
cache in `ml_peers`, as upstream does):

| Key | Type | What |
|---|---|---|
| `authkey` | string | the auth key; never logged or echoed |
| `ha` | string | Home Assistant's address, as `host:port` |
| `name` | string | the panel's tailnet name |
| `en` | u8 | 0 after `ts.down`; absent means on |
| `joined` | u8 | 1 once the panel has been on the tailnet; only `ts.forget` clears it |

A string that's there wins, even empty, else its Kconfig seed
(`CONFIG_MUSE_HOME_TS_AUTHKEY`, `_HA`, `_HOSTNAME`, all empty by default)
does. Set seeds only in a build directory's `sdkconfig`, never in `devices/`:
a bin built with a key holds it. A joined panel sends a key only when
`ts.authkey` sets one or its node key alone doesn't connect, so a new key seed
waits for that (or `ts.forget`); `ts.authkey` applies a key at once. The other
options: `CONFIG_MUSE_HOME_TS_CTRL_TLS` (on: Tailscale's
control plane takes HTTPS only), `CONFIG_MUSE_HOME_TS_VERBOSE` (MicroLink's
info lines), `CONFIG_MUSE_SNTP_SERVER` (`pool.ntp.org`) and
`CONFIG_MUSE_TIME_TZ` (empty: UTC; `<+04>-4` for the UAE), which only this
build has.

## How it works

- **Start.** `ha_port_start()` starts the `muse_ts` task (internal stack,
  5 KB: MicroLink's start writes NVS), before anything else there, so Home
  Assistant failing to start doesn't stop it. It joins once Tailscale is on,
  there's an auth key (or the panel has joined before) and an IP, and the
  clock is set or 20 s have passed since the IP came. The first IP starts
  SNTP (`muse_time: SNTP started (pool.ntp.org)`, then `muse_ts: clock set:
  ... UTC`); that also gives the Home page its clock. WireGuard stamps
  handshakes with the wall clock and a peer refuses one older than the last
  it saw, so the clock comes first.
- **The key goes once.** The auth key is sent until the panel has joined
  (`joined`); after that the node's own key, kept by MicroLink in NVS, carries
  each registration, and the key goes again only when `ts.authkey` sets a new
  one (that session sends it whatever `joined` says). An auth key expires (90
  days at most) and MicroLink doesn't read the control server's answer, so
  sending a stale one on every boot could keep the panel off. A joined panel
  needs no key at all: clearing it (`ts.authkey=`) leaves the panel on the
  tailnet. A joined panel whose session isn't connected two minutes after it
  started (with an IP) starts again the other way: with the key if it went
  without and has one (the machine may have been deleted or expired), without
  it if it went with it (a new key may be wrong or revoked: the node key may
  still work). Each switch waits twice as long as the last, up to an hour, so
  a long outage doesn't restart it every two minutes; a connection starts the
  count over. `ts.authkey` is one NVS write, so it's saved or it isn't.
- **Wi-Fi.** Whether there's an IP is read from Wi-Fi's netif every second;
  the IP events only wake the task, so a lost and a got address that arrive
  together can't leave it thinking it has one. When the IP comes back (a
  changed address, or the session isn't connected), the session is rebound
  (`microlink_rebind()`): new sockets, same keys and peers. Wi-Fi being down
  doesn't count toward the two-minute switch.
- **Stop.** `ts.down`, a new key or name, `ts.forget`: the task asks
  MicroLink's four tasks to end and waits until they have (up to 90 s: its
  control task can sit 60 s in a receive, its relay task try three connects
  in a row), and only then frees the session.
  `microlink_stop()` alone waits a fixed 3 s, and `microlink_destroy()` would
  free the memory those tasks use. If they never end, the session's memory is
  kept, the state reads `stuck`, and no session starts until they do.
  `ts.forget` wipes MicroLink's keys and peer cache only once its tasks have
  ended (they write that NVS), however long that takes, and no session starts
  before it has.
- **Tasks.** MicroLink's `ml_net_io`, `ml_derp_tx` and `ml_coord` have PSRAM
  stacks; `ml_wg_mgr` (8 KB) is internal, since it writes NVS. All four are on
  core 1 at priority 3 to 4, under the LVGL task (5), so they can't hold up
  the watchdog it feeds. MicroLink's log tags are at warnings unless
  `CONFIG_MUSE_HOME_TS_VERBOSE`. On connecting and every 10 minutes the task
  logs internal RAM (free, low-water, largest block), PSRAM, and the stack
  left in its own task, MicroLink's four and lwIP's (`tiT`).
- **Routing.** MicroLink's WireGuard netif takes 100.64.0.0/10 and nothing
  else, so only tailnet traffic goes through it and the default route stays
  on Wi-Fi. Peers get a /32 each: no subnet routes, which is why Home
  Assistant needs its own tailnet address. A Wi-Fi network that itself uses
  100.64.0.0/10 (some carrier hotspots) would clash. Home Assistant's node is
  MicroLink's priority peer, which keeps its WireGuard slot in a full peer
  table: set from `ts.ha` (or what its name resolves to) as it changes,
  without a restart.

- **Forwarding.** The firmware forwards between its interfaces
  (`CONFIG_LWIP_IP_FORWARD`, with NAPT on Muse's own tunnel), so lwIP would
  forward a packet that came in on that tunnel or on Wi-Fi for 100.64.0.0/10
  into the tailnet, NATed to the panel's address: the Muse VM could reach
  every machine the panel can. `lwip/muse_ts_lwip_hooks.h` is lwIP's
  `LWIP_HOOK_IP4_CANFORWARD` in this build (`CMakeLists.txt` adds it to lwIP
  with `ESP_IDF_LWIP_HOOK_FILENAME`), so lwIP never forwards to
  100.64.0.0/10. The panel's own traffic isn't forwarded, so it's untouched,
  and Muse's tunnel still reaches the LAN. The other way, MicroLink's netif
  takes only packets addressed to the panel, so nothing from the tailnet goes
  on to the LAN or the tunnel.

## Home Assistant

`muse_ts_ha_url()` hands out `http://<HA's tailnet address>:<port>` while the
panel is connected, `ts.ha` is set and that node is in the netmap (a name is
resolved there with `microlink_resolve()`), and nothing otherwise. Plain
`ws://` is right for this endpoint: WireGuard encrypts it. Each time the
answer changes, `muse_ts_ha_epoch()` goes up and the listener runs on the
`muse_ts` task.

`port/ha_port.c` has the only hook, all inside
`#if CONFIG_MUSE_HOME_TAILSCALE`: it starts this task first thing in
`ha_port_start()`, and when the answer changes it posts `EV_TAILNET`. The
Home Assistant task kicks (`ha_kick()`) a link that's `HA_OFFLINE` at once;
if an attempt is under way (`HA_CONNECTING`, `HA_AUTH`), it waits for the
outcome and kicks only if that ends offline. It never kicks from
`HA_AUTH_FAILED` (a rejected token isn't tried again, so it never adds to Home
Assistant's IP ban count), and it never drops a connection: when the tunnel
stops, lwIP aborts every TCP connection on its address, so a link over the
tailnet closes by itself, and a path that dies with the tunnel still up is
caught by Home Assistant's pings (about a minute). The answer also goes away
while MicroLink's control connection reconnects with WireGuard still
carrying traffic, so dropping on it would cut working links. Nothing in
`ha.c` changes: until the endpoint failover below lands, `ha.url` pointing at
the tailnet address is how the panel uses it.

### Plugging into the failover

The simulator copy that's adding local-first with a Home Assistant Cloud
fallback (`~/muse-sdk/lvgl-sim-p4-failover/src/ha.h`) has `cfg.url` (local),
`cfg.url_remote` (`wss://` only, unless `remote_insecure`), `HA_EP_LOCAL` /
`HA_EP_REMOTE` with `ha_endpoint()`, "two local attempts in a row that fail
before HA answers, then remote", "a remote failure or drop, a kick or a
reconnect go back to local", "a rejected token never switches endpoints",
and the remote URL never logged. The tailnet fits between the two:

- `ha_endpoint_t`, in the order tried: `HA_EP_LOCAL, HA_EP_TAILNET,
  HA_EP_REMOTE`; `ha_endpoint_name()` gains `"tailnet"`.
- `ha_config_t` gains `bool (*url_tailnet)(void *ctx, char *out, size_t len)`
  and its `ctx`, asked at every attempt on that endpoint (the address comes
  and goes with the tunnel). False skips the endpoint without counting a
  failure. Plain `http://` and `ws://` are allowed for this endpoint only.
- Order: two local failures, then two tailnet failures, then remote. A
  failure or drop on the tailnet or remote endpoint, a kick and a reconnect
  go back to local first. A rejected token still never switches.
- `ha_port.c` passes, inside `#if CONFIG_MUSE_HOME_TAILSCALE`, a wrapper
  around `muse_ts_ha_url()`, and keeps the `EV_TAILNET` hook as it is: a
  dead tailnet link is still lwIP's and the pings' to find (above), which
  the failover then answers by going back to local.
- Self-tests to add in the simulator: no tailnet behaves as today; the LAN
  refused twice tries the `ws://100.x` URL next; the tailnet refused twice
  tries remote; `auth_invalid` on the tailnet endpoint gives `AUTH_FAILED`
  with no switch; a kick while offline starts at local; a tailnet drop goes
  back to local; the tailnet URL is never logged.

## Memory and size

Measured from the build (`esp_idf_size` on the map files, Tailscale build
against the stock 86 panel build on the same commit), not yet on a panel:

| | Stock | Tailscale | Difference |
|---|---|---|---|
| Code and read-only data | | | +107.3 KB: MicroLink 46.1 KB, string literals 20.3 KB (the linker merges them, mostly MicroLink's log lines), wireguard-lwip 19.2 KB, this component 10.5 KB, mbedTLS's ChaCha20-Poly1305 and X.509 parts 5.9 KB, lwIP and esp_netif (the bridge) 3.5 KB, the rest 1.9 KB |
| App image | `0x3C1000` | `0x3E1000` | +128 KiB (64 KiB pages): `0x1F000` (124 KiB) left in a 4 MiB app slot |
| Static internal RAM | 161,914 B | 164,730 B | +2,816 B: MicroLink's statics 1.5 KB, this component's 0.8 KB, lwIP's six more sockets 0.4 KB |

At run time, while joined, about 18 KB more internal RAM: `ml_wg_mgr`'s
8 KB stack, this task's 5 KB, lwIP's task 1 KB more, five task control
blocks, five sockets with their mailboxes (about 3 KB), the netif and its
output pcb. Without a session (off, or no key and never joined), about 6 KB:
this task and lwIP's larger stack. Everything big is in PSRAM: MicroLink's
context (24 KB), the WireGuard device (14 KB with its peers), three of
MicroLink's stacks (28 KB), its queues (9 KB), packet copies, map buffers
(128 KB each, freed after the first map) and TLS buffers. The home build's
low-water mark was 111 KB of internal RAM, so about 90 KB is what to expect;
the `mem` lines the task logs (on connecting, then every 10 minutes) are
where to check.

## Not verified

None of this has run on a panel or against a tailnet yet:

- joining, the tunnel to Home Assistant, a rebind after Wi-Fi drops, a stop
  and a `ts.forget`, the switch between the node key and the auth key, and
  the Home Assistant hook's kicks;
- Tailscale over the panel's ESP32-C6 and ESP-Hosted (ESP-KVM runs MicroLink
  on a P4 over Ethernet, and lists a P4 with a C6 as tested, but nobody has
  said Tailscale ran over it);
- internal RAM at run time (the goal: no lower than 80 KB free at the
  low-water mark; the home build's was 111 KB), stack use, and the lwIP task
  with WireGuard on it;
- how Tailscale's control server answers a registration without the auth
  key for a joined node, and a re-sent used or expired key;
- the add-on's networking mode (Home Assistant should answer on its tailnet
  address either way), and the clock and its time zone on the Home page.

## Security and license

MicroLink is MIT-licensed and says it's built by reverse engineering
Tailscale's protocol; it isn't Tailscale's software or endorsed by Tailscale.
Fine for your own panel on your own tailnet; anything that ships needs a
legal review first. It doesn't check the control server's or the relays'
TLS certificates (the Noise handshake authenticates the control server,
against a key compiled in), enforces no ACLs and has no Tailnet Lock, so use
ACLs on the other nodes and tag the panel. The auth key and the node keys
are in plain NVS. Two changes close paths that lwIP's IP forwarding
(`CONFIG_LWIP_IP_FORWARD`, for Muse's own tunnel) would otherwise open: lwIP
never forwards into the tailnet (`lwip/muse_ts_lwip_hooks.h`), and the tunnel
takes only packets addressed to the panel.
