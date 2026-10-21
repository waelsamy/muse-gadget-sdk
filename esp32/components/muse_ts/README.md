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
| `muse_ts.c` | the `muse_ts` task: starts, watches and stops the MicroLink session; NVS; status; Home Assistant's URL; the time floor |
| `ts_config.c`, `ts_config.h` | the settings, their checks, the `ts.*` commands, the status text, the session rules, which URLs Home Assistant may open and which commands are secret: plain C, run on the host by `tests/test_muse_ts.py` |
| `lwip/muse_ts_lwip_hooks.h`, `lwip/muse_ts_lwip_hooks.c` | lwIP's hooks for 100.64.0.0/10, built into lwIP in this build alone: nothing is forwarded into the tailnet, and the panel's own tailnet packets go through the tunnel or nowhere (How it works: the route guard) |
| `include/muse_ts.h` | what the rest of the firmware calls |
| `idf_component.yml` | adds MicroLink (`microlink`, `wireguard_lwip`) by path, for this build alone |
| `Kconfig` | the switch and build-local seeds |

## Build

```sh
MUSE_TAILSCALE=1 tools/muse/board.sh build p4-86    # build-muse-waveshare-p4-86-tailscale/
MUSE_TAILSCALE=1 tools/muse/board.sh flash p4-86
```

`MUSE_TAILSCALE=1` adds
[`devices/sdkconfig.muse-tailscale`](../../devices/sdkconfig.muse-tailscale)
(the switch, 16 lwIP sockets, a 4 KB lwIP task stack, MicroLink sized for a
home tailnet) and builds in its own directory, so the stock 86 panel build is
untouched. Like any build, it
needs the SDK token in that directory's `sdkconfig`; Home Assistant's URL and
token come from NVS, as on the stock build, or from the
`CONFIG_MUSE_HOME_HA_*` seeds in that same `sdkconfig`.
`cmake/validate_config.cmake` stops the build, saying what to fix, if the
switch is on without what MicroLink needs (core locking, the netif bridge,
ChaCha20-Poly1305, 16 sockets, a 4 KB lwIP task stack, PSRAM; turning the
switch on in a build directory's own `sdkconfig` needs the sockets and the
stack too) or with one of MicroLink's own options
that don't belong here (its web server, its modem, its credentials), and if
the fragment is in a build whose switch Kconfig dropped (another board, or
Home Assistant off), which would otherwise quietly be the stock build.

To check that a change leaves another build alone, build that board before
and after it and run `tools/muse/same_build.py <before> <after>` on the two
build directories: the app images must match except the build's own
metadata (compile time, ELF SHA-256, checksum), and the two sdkconfig files
must set the same values.

## Set it up

Home Assistant already has the Tailscale add-on. Then:

1. In Tailscale's admin console (Machines), note Home Assistant's 100.x
   address or MagicDNS name, and turn on "Disable key expiry" for it. From a
   phone on Tailscale with Wi-Fi off, check that `http://<that address>:8123`
   opens Home Assistant.
2. In the tailnet's access controls, add a tag for the panel (`tag:panel`,
   owned by you) and a rule that lets it reach Home Assistant (its tag, say
   `tag:ha`, or its address) on TCP 8123 and nothing else. Don't skip this:
   MicroLink enforces no access rules of its own, and a tailnet's default
   policy lets every machine reach every other. Tailnet Lock must be off:
   MicroLink can't sign.
3. Make an auth key (Settings > Keys): one-off (not reusable), pre-approved,
   tagged `tag:panel`, not ephemeral. The panel needs it once: after it has
   joined, its own node key carries it. Keep it in a file only you can read
   (`~/.tailscale-authkey`, mode 600); don't paste it into chats or docs.
4. On the panel (serial lines start with `>`; the Muse app's command
   characteristic takes the same text without it):

   ```
   >ts.ha=100.101.102.103        # Home Assistant's tailnet address or name
   >ts.authkey=tskey-auth-...    # never echoed
   >ts.status                    # until "connected"
   >ts.authkey=                  # once connected: the key isn't needed any more
   ```

   The panel shows up in the admin console as `muse-p4-86-xxxxxx` (or
   `ts.name`). Turn off key expiry for it too: an expired node key means a new
   machine (`ts.status` says `node key expired`; then `>ts.forget` and a new
   `>ts.authkey`). `ts.status` says `auth key
   refused` for a key Tailscale turned down (wrong, used, expired or revoked:
   make a new one), and `waiting for approval` if the tailnet wants new
   machines approved and the key wasn't pre-approved. Keys are only for
   `ts.authkey`: the console hides any line holding one, but don't send one
   under another command.
5. Until Home Assistant's layer tries the tailnet by itself (below), point it
   there by hand while you're away: `>ha.url=http://100.101.102.103:8123`,
   then `>ha.connect`. Put the LAN address back at home: the tailnet address
   works only while the panel is on the tailnet, which needs the internet and
   Tailscale's control server (the tunnel comes up only once the panel has
   registered). Until then Home Assistant stays offline rather than try it:
   a plain `ws://` tailnet address opens only while the tunnel to it is up
   (`ts.status`'s Home Assistant `url`), and lwIP drops anything else sent to
   100.64.0.0/10 without the tunnel, so the token never goes out on Wi-Fi to
   whatever answers that address there (How it works: the route guard).
6. The user whose token the panel holds must not be "local only" in Home
   Assistant: a 100.x address isn't on its local network.

The seeds (`CONFIG_MUSE_HOME_TS_AUTHKEY` and the others, under Settings) do
the same at build time. Set them with `idf.py menuconfig` on the build
directory, not by editing its `sdkconfig`: ESP-IDF prints a value typed in
under the generated `# default:` line, so a key put there by hand ends up in
the build log (`/tmp/muse_build_p4-86-tailscale.log`). `ts.authkey` keeps the
key out of both the bin and the log.

## Commands

| Command | What it does | Answer |
|---|---|---|
| `ts.authkey=K` | saves the auth key (`tskey-`, letters, digits, `-`, `_`; 20 to 127 characters; not one of Tailscale's OAuth, API, SCIM or webhook secrets, which can't register a machine) and restarts the session with it, joined or not; empty clears it, and a panel that has joined stays on the tailnet with its node key | `ok: saved`, `ok: cleared`, `error: an OAuth or API secret, not an auth key`; never the key |
| `ts.ha=A` | saves Home Assistant's address: a 100.64.0.0/10 address or a host name, `:port` if it isn't 8123, with or without `http://`/`ws://`; empty: none | `ok: http://A:8123`, or `ok: saved (ts.status shows it)` for a name too long to fit a BLE answer |
| `ts.name=N` | the panel's tailnet name (one DNS label); empty: `muse-p4-86-` and the end of its MAC | `ok` |
| `ts.up`, `ts.down` | on or off, kept across restarts | `ok` |
| `ts.status` | the state; over serial `>ts.status` prints `@ts {json}` instead | `connected 100.64.1.2 dbi 3 peers` |
| `ts.forget` | leaves the tailnet: stops, wipes MicroLink's keys and peer cache and the `ts` settings, then keeps an empty auth key there (so a key seed doesn't join again at once as a new machine) and `ts.down` if Tailscale was down; `ts.ha` and `ts.name` go back to their seeds. The panel joins again, as a new machine, once `ts.authkey` sets a key; delete the old machine in the admin console | `ok: leaving the tailnet`, or `error: leaving, but a key seed may join again` if the empty key couldn't be saved |

The states: `off`, `no auth key`, `waiting for Wi-Fi`, `waiting for the
clock`, `starting`, `connecting`, `registering`, `connected`,
`reconnecting`, `error`, `waiting for approval`, `auth key refused`, `node
key refused` (a joined panel whose machine was removed, with no key to join
again with), `node key expired` (only a new machine helps: `ts.forget`, then
`ts.authkey`), `node key not saved` (NVS full), `stopping`, `stuck`,
`retrying`, and `not started` before the task runs.

`@ts` has `state`, `enabled`, `key` (set or not), `joined`, the panel's
`ip` and MagicDNS `name`, the home DERP `region` and `code`, `peers`,
Home Assistant's `addr`, what it resolved to, how it's reached (`direct`,
`derp`, or `absent` from the netmap) and the `url` handed out, whether the
clock is set, the node key's expiry, and free internal RAM and PSRAM. No
secrets: the status has no field the key could go in.

## Settings

NVS namespace `ts`:

| Key | Type | What |
|---|---|---|
| `authkey` | string | the auth key; never logged or echoed; empty after `ts.forget` |
| `ha` | string | Home Assistant's address, as `host:port` |
| `name` | string | the panel's tailnet name |
| `en` | u8 | 0 after `ts.down`; absent means on |
| `joined` | u8 | 1 once the panel has been on the tailnet; only `ts.forget` clears it |
| `tfloor` | u32 | the WireGuard timestamps' floor, Unix seconds (How it works) |

MicroLink keeps its node keys in its own namespace, `microlink`, and its
peer cache in `ml_peers`, as upstream does, rather than in `ts`: moving them
would mean changing how MicroLink erases them too (its factory reset and its
peer cache wipe a whole namespace, which would take the `ts` settings with
them). `ts.forget` wipes all three.
The 48 KB NVS partition is shared with Home Assistant's catalogue cache, and
MicroLink rewrites its peer cache (a 1.5 KB blob) as peers arrive, so the
task's `mem` lines include NVS's free entries.

A string that's there wins, even empty, else its Kconfig seed
(`CONFIG_MUSE_HOME_TS_AUTHKEY`, `_HA`, `_HOSTNAME`, all empty by default)
does. Set seeds only in a build directory's `sdkconfig`, with menuconfig (Set
it up), never in `devices/`: a bin built with a key holds it. A joined panel
sends a key only when `ts.authkey` sets one or its node key alone doesn't
connect, so a new key seed waits for that; `ts.authkey` applies a key at
once. After `ts.forget` the key seed doesn't apply at all (an empty key is
kept). The other options: `CONFIG_MUSE_HOME_TS_CTRL_TLS` (on: the control
protocol over TLS on port 443, which gets through networks that block port
80; Tailscale's own control plane takes either) and
`CONFIG_MUSE_HOME_TS_VERBOSE` (MicroLink's info lines), which only this build
has. The clock and its time zone are the home pages' (`home.tz`,
`CONFIG_MUSE_HOME_SNTP_SERVER`, `CONFIG_MUSE_HOME_TZ`: the muse_home README's
The clock), the same in both builds.

## How it works

- **Start.** `ha_port_start()` starts the `muse_ts` task (internal stack,
  5 KB: MicroLink's start writes NVS), before anything else there, so Home
  Assistant failing to start doesn't stop it. It joins once Tailscale is on,
  there's an auth key (or the panel has joined before) and an IP, and the
  clock is set. The clock is the home pages' (`muse_home_clock.c`): SNTP from
  the NTP server the network's DHCP offers, else `pool.ntp.org`, about 1.5 s
  after the IP comes (`muse_home: clock set: ...`); this task runs no
  SNTP of its own and sets no time zone. It takes the clock as set the way
  the Home header does (from 2023-11-14 on: `TS_CLOCK_SET_AFTER`), so a clock
  the RTC kept through a reset counts, and `@ts` says whether it is
  (`"clock"`).
- **The clock and WireGuard.** WireGuard stamps each handshake with the time,
  and a peer ignores one that isn't newer than the last it saw from that node
  key. No session starts before the clock is set, however long that takes, so
  no handshake is ever stamped with a time from before it (MicroLink's own
  fallback, the uptime since boot, would be 1970). The stamps also never go
  back (a Muse change to wireguard-lwip): they're the greatest of the wall
  clock, a floor the task keeps in NVS (`tfloor`) plus the uptime since the
  start, and the last stamp. While a session runs the task keeps `tfloor` 10
  to 20 minutes ahead of the stamps (a write about every ten minutes), so a
  clock that goes back after a restart (the RTC's drift through a reset, an
  NTP server that's wrong) still gives stamps past the last one sent. The
  cost: on a network that blocks NTP the panel doesn't join (`ts.status`
  says `waiting for the clock`), and the Home page shows no time there
  either.
- **The key goes once.** The auth key is sent until the panel has joined
  (`joined`); after that the node's own key, kept by MicroLink in NVS, carries
  each registration, and the key goes again only when `ts.authkey` sets a new
  one (that session sends it whatever `joined` says). A session counts as
  joined only once it's connected with a tailnet address and a registration
  the control server didn't turn down. A joined panel needs no key at all:
  clearing it (`ts.authkey=`) leaves the panel on the tailnet. A joined panel
  whose session hasn't connected two minutes after it started (with an IP)
  starts again the other way: with the key if it went without and has one,
  without it if it went with it. Each switch waits twice as long as the last,
  up to an hour, so a long outage doesn't restart it every two minutes; a
  connection starts the count over. A session that has connected is never
  switched: MicroLink retries its control connection by itself, for ever,
  while WireGuard and the relay carry on, so a control server outage doesn't
  take the tunnel to Home Assistant down with it, and a refusal when it's
  back stops the session anyway (Refusals). `ts.authkey` is one NVS write, so
  it's saved or it isn't.
- **Refusals.** MicroLink notes what the control server answered each
  registration (a Muse change): authorized; an error or an HTTP 4xx (a bad,
  used, expired or revoked key; 408 and 429 are only a pause); a login URL (a
  new key is needed); an expired node key; or waiting for an admin's
  approval. The 4xx is read from the response's `:status`, so a refusal whose
  body isn't JSON counts too. A way the server turns down stops the session
  at once and isn't tried again until a `ts.*` setting changes, the panel
  restarts or an hour has passed (one more try, in case it wasn't the key: no
  answer from Tailscale's server has been captured yet): a joined panel goes
  on the other way five seconds later if it has one, else the state says
  which key was refused. An expired node key is said as such: MicroLink never
  makes a new one, so a new auth key may not bring it back (it gets one try),
  and `ts.forget` (a new machine) then `ts.authkey` does. Without this
  MicroLink would register again every 20 to 30 s, for ever, and the state
  would only say `registering`. A machine waiting for approval keeps its
  session, so it connects once it's approved. The server's text is never
  logged.
- **The node key must be kept.** MicroLink falls back, silently, to new keys
  at each start when it can't write them to NVS. A session whose node key
  isn't in NVS after MicroLink's start never registers (`node key not
  saved`, then a retry after 5 s, 10 s and so on up to a minute): otherwise
  every start would be a new machine.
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
  logs internal RAM (free, low-water, largest block), PSRAM, the stack left
  in its own task, MicroLink's four, lwIP's (`tcpip`) and Home Assistant's
  two (`muse_ha`, `muse_ha_ws`; 0 while it's not connected), NVS's free
  entries, and the tailnet packets the route guard dropped. With lwIP's core
  locking, whichever task sends into the tunnel encrypts there: Home
  Assistant's sends run WireGuard's ChaCha20-Poly1305 on `muse_ha` (6 KB) and
  `muse_ha_ws` (4 KB), lwIP's ACKs and retransmissions on `tcpip` (4 KB, which
  `validate_config.cmake` requires).
- **Direct paths.** A direct path to a peer is pinged every 5 s
  (`disco_heartbeat_ms`; MicroLink's default is 3 s). MicroLink trusts a
  direct path for 15 s from its last answer, so one lost answer doesn't drop
  it to the DERP relay; a ping slower than that window would flap between the
  two.
- **Routing.** MicroLink's WireGuard netif takes 100.64.0.0/10 and nothing
  else, so only tailnet traffic goes through it and the default route stays
  on Wi-Fi. Peers get a /32 each: no subnet routes, which is why Home
  Assistant needs its own tailnet address. Home Assistant's node is
  MicroLink's priority peer, which keeps its WireGuard slot in a full peer
  table: set from `ts.ha` (or what its name resolves to) as it changes,
  without a restart.
- **The route guard.** That netif exists only once a session has
  registered: not while the panel waits for the clock or joins at each
  start, not after `ts.down`, a refusal or a restart, not for the 100 ms a
  stop sets it down before it goes, and not at all if WireGuard didn't start
  (MicroLink carries on without it). Without it lwIP would send a tailnet
  address by the default route, out on Wi-Fi to whatever answers it there or
  past the gateway: Home Assistant's token, over the interim plain `ws://`
  setup, at every start away from home. So `lwip/muse_ts_lwip_hooks.c` is
  lwIP's source routing hook in this build, in ESP-IDF's place
  (`LWIP_HOOK_IP4_ROUTE_SRC`, which lwIP asks first for everything the panel
  sends): 100.64.0.0/10 goes to MicroLink's netif (`wg`) while it's up, and
  otherwise to a netif that drops every packet (counted in the `mem` lines);
  anything else goes on to ESP-IDF's own hook. Home Assistant's URL is handed
  out only while that netif is up, and Home Assistant's transport opens a
  plain tailnet address only when it's that URL's host (`muse_ts_url_allowed()`,
  so it fails at once rather than time out). One cost: on a Wi-Fi network
  that itself uses 100.64.0.0/10 (some carrier hotspots), the panel can't
  reach that network's own hosts in it, its router's DNS among them, in this
  build, Tailscale up or down (up, MicroLink's /10 netif takes them anyway):
  use another network, or the stock build.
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
panel is connected with MicroLink's WireGuard netif up, `ts.ha` is set and
that node is in the netmap (a name is resolved there with
`microlink_resolve()`), and nothing otherwise. Plain `ws://` is right for
this endpoint, and only through the tunnel: WireGuard encrypts it, and the
route guard sends 100.64.0.0/10 through the tunnel or nowhere. Each time the
answer changes, `muse_ts_ha_epoch()` goes up and the listener runs on the
`muse_ts` task.

`port/ha_port.c` has the only hook, all inside
`#if CONFIG_MUSE_HOME_TAILSCALE`: it starts this task first thing in
`ha_port_start()`; its transport's open refuses a plain (`ws://`, `http://`)
URL whose host is a tailnet address (or Tailscale's IPv6 range, which
MicroLink doesn't carry) unless it's the host of `muse_ts_ha_url()`'s answer
(`muse_ts_url_allowed()`; `wss://` and other hosts are untouched), so Home
Assistant's token never goes to a tailnet address outside the tunnel and an
attempt without it fails at once; and when the answer changes it posts
`EV_TAILNET`. While there is an answer, the Home Assistant task kicks
(`ha_kick()`) a link that's `HA_OFFLINE` at once; if an attempt is under way (`HA_CONNECTING`,
`HA_AUTH`), it waits for the outcome and kicks only if that ends offline and
the answer is still there. When the answer goes away it does nothing: a kick
resets the backoff, and there's nothing new to try. It never kicks from
`HA_AUTH_FAILED` (a rejected token isn't tried again, so it never adds to
Home Assistant's IP ban count), and it never drops a connection: when the
tunnel stops, lwIP aborts every TCP connection on its address, so a link over
the tailnet closes by itself, and a path that dies with the tunnel still up
is caught by Home Assistant's pings (about a minute). The answer also goes
away while MicroLink's control connection reconnects with WireGuard still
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
the transport's `probe` op for fail-back (while online on remote, local is
probed 1 minute after going online, then every 2, 4 and 5 minutes, and the
panel switches back once local answers and no call is in flight), and the
remote URL never logged. The tailnet fits between local and remote:

- `ha_endpoint_t`, in the order tried: `HA_EP_LOCAL, HA_EP_TAILNET,
  HA_EP_REMOTE`; `ha_endpoint_name()` gains `"tailnet"`.
- `ha_config_t` gains `bool (*url_tailnet)(void *ctx, char *out, size_t len)`
  and its `ctx`, asked at every attempt or probe on that endpoint (the
  address comes and goes with the tunnel). False skips the endpoint without
  counting a failure. Plain `http://` and `ws://` are allowed for this
  endpoint only, and only through the tunnel: the transport refuses a plain
  tailnet URL that isn't `muse_ts_ha_url()`'s (above), and lwIP drops
  100.64.0.0/10 without the tunnel, so a stale URL fails at once rather than
  go out on Wi-Fi. Never a plain local URL to a 100.x address either: the
  same check refuses it.
- Order: two local failures, then two tailnet failures, then remote. A
  failure or drop on the tailnet or remote endpoint, a kick and a reconnect
  go back to local first. A rejected token still never switches.
- Fail-back prefers the tailnet to remote: while online on remote, each
  probe tries local, then the tailnet if it has a URL, and the panel switches
  to the first that answers. While online on the tailnet, local is probed on
  the same schedule. A new `void ha_probe_soon(void)` runs the next probe
  now, for when a better endpoint may have appeared.
- `ha_port.c` passes, inside `#if CONFIG_MUSE_HOME_TAILSCALE`, a wrapper
  around `muse_ts_ha_url()`, and its `EV_TAILNET` hook becomes: offline,
  kick as now; online on remote with a tailnet URL there, `ha_probe_soon()`.
  A dead tailnet link is still lwIP's and the pings' to find (above), which
  the failover then answers by going back to local.
- Self-tests to add in the simulator: no tailnet behaves as today; the LAN
  refused twice tries the `ws://100.x` URL next; the tailnet refused twice
  tries remote; `auth_invalid` on the tailnet endpoint gives `AUTH_FAILED`
  with no switch; a kick while offline starts at local; a tailnet drop goes
  back to local; online on remote, a tailnet URL that appears switches to the
  tailnet after `ha_probe_soon()` once HA answers there; online on the
  tailnet, local answering a probe switches back to local; the tailnet URL is
  never logged.

## Memory and size

Measured from the build (`esp_idf_size` on the map files, Tailscale build
against the stock 86 panel build on the same commit), not yet on a panel:

| | Stock | Tailscale | Difference |
|---|---|---|---|
| Code and read-only data | | | +112.2 KB: MicroLink 46.1 KB, string literals 21.0 KB (the linker merges them, mostly MicroLink's log lines), wireguard-lwip 19.4 KB, this component 13.7 KB, mbedTLS's ChaCha20-Poly1305 and X.509 parts 5.8 KB, lwIP and esp_netif (the bridge, the hooks) 3.9 KB, the rest 2.4 KB |
| App image | `0x3C1000` | `0x3E1000` | +128 KiB (64 KiB pages): `0x3EF000` (3.9 MiB, 50%) left in the 8000 KB (`0x7D0000`) app slot |
| Static internal RAM | 161,914 B | 165,074 B | +3,160 B: MicroLink's statics 1.4 KB, this component's 0.8 KB, lwIP's 0.7 KB (six more sockets, and the route guard's dropping netif), wireguard-lwip's 0.1 KB |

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
  the Home Assistant hook's kicks (the task's decisions run on the host, in
  `tests/muse_ts_session_harness.c`, against a fake MicroLink);
- what Tailscale's control server answers a refused, used or expired key, a
  joined node registering without its key, an expired node key with an auth
  key, and a machine waiting for approval: the fields MicroLink now reads
  (`Error`, `AuthURL`, `NodeKeyExpired`, `MachineAuthorized`) are Tailscale's
  `RegisterResponse`'s, and the `:status` reader runs on the host against
  every status encoded the way Go's HTTP/2 server encodes it
  (`tests/ml_h2_status_harness.c`), but no answer has been captured;
- Tailscale over the panel's ESP32-C6 and ESP-Hosted (ESP-KVM runs MicroLink
  on a P4 over Ethernet, and lists a P4 with a C6 as tested, but nobody has
  said Tailscale ran over it);
- internal RAM at run time (the goal: no lower than 80 KB free at the
  low-water mark; the home build's was 111 KB), and the stacks of the tasks
  that encrypt for the tunnel: lwIP's (`tcpip`, 4 KB) and, with core locking,
  Home Assistant's `muse_ha` (6 KB; 3.7 KB used without Tailscale) and
  `muse_ha_ws` (4 KB; 1.4 KB used), which now run WireGuard's output path
  (ChaCha20-Poly1305, a `mem_malloc`, the UDP send to ESP-Hosted) inside each
  send. The `mem` lines give all three: check them on the bench with Home
  Assistant connected over the tailnet, a big catalogue syncing, and grow
  `muse_ha`'s and the client's stacks (`TASK_STACK`, `WS_STACK` in
  `ha_port.c`) if fewer than about 1 KB is left;
- the route guard on the panel (the host test runs `muse_ts_lwip_hooks.c`
  against a fake netif list, asked the way `ip4.c` asks, and the build test
  checks lwIP compiles it in the Tailscale build alone): that a tailnet
  address without the tunnel is dropped rather than sent on Wi-Fi, and goes
  through the tunnel once it's up;
- CPU: MicroLink's four tasks share core 1 with LVGL and audio, and nothing
  has measured whether they starve each other while the pages animate
  (MicroLink would drop from its queues). If they do, pin them to core 0
  (`ML_TASK_*_CORE` in `microlink_internal.h`, one more change to carry);
- the forwarding hook against a real packet from Muse's tunnel (the build
  test checks it's compiled into lwIP's `ip4.c`, and a host test checks its
  decisions);
- the time floor across a real restart with the clock set back, a join that
  waits for the clock (the home pages' SNTP set it about 1.5 s after the IP
  on the 86 panel, so the wait hasn't been seen), and the add-on's networking
  mode (Home Assistant should answer on its tailnet address either way).

## Security and license

MicroLink is MIT-licensed and says it's built by reverse engineering
Tailscale's protocol; it isn't Tailscale's software or endorsed by Tailscale.
Fine for your own panel on your own tailnet; anything that ships needs a
legal review first. The crypto code it carries comes from elsewhere under its
own terms (RFC 7693's BLAKE2s under the IETF Trust's BSD license,
poly1305-donna, TweetNaCl, STROBE's X25519): `third_party/microlink/README.md`
lists them. It doesn't check the control server's or the relays' TLS
certificates (the Noise handshake authenticates the control server, against a
key compiled in), enforces no access rules and has no Tailnet Lock: the tag
and the rule in Set it up are what limit the panel. The auth key and the node
keys are in plain NVS, so a panel's flash, read out, gives them away: a
one-off key that's been used can't add another machine, and clearing it once
the panel has joined leaves only the panel's own node key (remove the machine
in the admin console if a panel goes missing). The key never reaches a log,
an answer or the status, not even sent under the wrong command or with no
command at all (the console then hides the command too); the serial and BLE
command buffers are wiped before they're freed; and MicroLink's copies of it
in the registration are wiped before they're freed. Two changes close paths
that forwarding would open: lwIP never forwards into the tailnet
(`lwip/muse_ts_lwip_hooks.h`), and the tunnel takes only packets addressed to
the panel. And the panel's own tailnet packets go through the tunnel or
nowhere (the route guard), so nothing meant for the tailnet, Home Assistant's
token least of all, goes out on Wi-Fi.
