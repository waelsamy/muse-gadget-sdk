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

# muse_home

The room panel's five pages (Home, Dimmer, Climate, Settings and the Effects
lab) on the Waveshare P4 panels, on a screen of their own beside Muse's face,
the assistant's orb and voice sheet on them, and the entity store behind them.
`CONFIG_MUSE_HOME_PANEL` turns them on; it's on by default on both P4 panels,
and the 86 panel starts on the Home page (`CONFIG_MUSE_HOME_BOOT_TO_HOME`)
once it's paired: until then the face stays, with the name the Muse app pairs
by.

| Where | What |
|---|---|
| Face | swipe right: the Home page |
| Home page | swipe right: back to the face; hold the orb in the header: talk |
| Last page | swipe left: back to the face |
| A home page | a talk (from the orb, BOOT or the Muse app) raises the voice sheet over the page, which goes `CONFIG_MUSE_HOME_RETURN_S` seconds (8) after the turn (see The assistant) |
| Face | a talk stays on the face; once the turn is over and the screen has rested `CONFIG_MUSE_HOME_RETURN_S` seconds, the pages come back, if the face was opened from them or the panel starts on them |

On the 4B, BOOT talks from any page too. The 86 panel's BOOT is inside the
wall box: hold the orb on the Home page, or the microphone on the face.

## Layout

| Path | What | Source |
|---|---|---|
| `src/` | the pages: theme, caches, navigation, springs, the entity model, the five screens, the room picker, the assistant's surfaces, Home Assistant's protocol (`ha.c`) | generated from the room panel's desktop simulator, lvgl-sim-p4, by `tools/muse/sync_home.sh` (below) |
| `muse_home.c` | starts the pages and bakes them in chunks from an LVGL timer; the assistant's calls (`muse_home_assist_*`) | here |
| `muse_home_store.c` | the entity store (`include/muse_home.h`), the model's backend in place of the simulator's `fake_backend.c` | here |
| `muse_home_clock.c` | the Home header's clock: SNTP, the time zone and `home.tz` (see The clock) | here |
| `port/ha_port.c` | Home Assistant on the device: WebSocket transport and fail-back probe, the `muse_ha` task running `src/ha.c`, settings, catalogue cache, `ha.*` commands | here |
| `port/ext_ram_bss.py` | a build step that moves the component's zero-initialised statics to PSRAM (see Start-up and memory) | here |
| `port/pace_device.c` | the clock and refresh hooks the pages use (`src/pace_api.h`): `esp_timer`, real refreshes, no frame-time model | here |
| `port/model_extra.h` | the board's own entities after the demo ones: the 86 panel's relays | here |
| `port/lv_svg_render_fix.h` | lets LVGL 9.6's SVG renderer build without a warning (see the file) | here |
| `assets/` | Inter Medium and SemiBold, LVGL's "approve" Lottie sample; turned into C arrays at build time by `muse_home_assets.cmake` | see `assets/README.md` |

`src/` is generated from lvgl-sim-p4, the room panel's own desktop
simulator, which isn't part of this repository: `tools/muse/sync_home.sh`
copies it unchanged. Don't edit `src/` here. Edit the simulator first, check
it there (`make`, `make lint`, `--selftest`, `--sdl-selftest`, `make
shots`), then run `tools/muse/sync_home.sh SIM_DIR` with your checkout of it
(without `SIM_DIR`: `$MUSE_HOME_SIM`, else `~/muse-sdk/lvgl-sim-p4`), which
copies the files and prints the diff. `--check` only prints the diff and
fails when they differ.

The pages need LVGL features the face doesn't: snapshots, float coordinates,
vector graphics with ThorVG (SVG icons, a Lottie), Tiny TTF, complex
gradients with eight stops, a shadow cache and 32 KB draw-thread stacks. The
P4 overlays (`devices/sdkconfig.muse-waveshare-p4-*`) turn them on, as does
the desktop simulator's `lv_conf.h`.

## Start-up and memory

`muse_ui.c` gives the pages a second screen and the touch device on a panel
at least 600 px wide. They bake on an LVGL timer, about 25 ms of work per run
with a frame for the face in between: theme and fonts, the wallpaper and its
blur, the five pages, then one glass crop at a time. The boot log shows how
long that took and a table of every bake (`muse_home: pages ready in ...`).
In the simulator the caches take about 10 MB at RGB565 (the P4 overlays'
format), all in PSRAM through Muse's LVGL allocator, plus the panel's frame
buffers. Their zero-initialised statics (the model's slots, Home Assistant's
context, the Lottie canvases, kerning tables: about 130 KB) are moved to
PSRAM after the library is built (`port/ext_ram_bss.py`, renaming `.bss.*`
to `.ext_ram.bss.*`): in internal RAM they left Wi-Fi, TLS and ESP-Hosted's
RPC too little on the 86 panel (free internal 6 KB instead of about 130 KB).

The panels draw into two frame buffers in place (the adapter's
`DOUBLE_DIRECT` mode, as the simulator was calibrated). The pages copy the
screen for a slide only when one buffer holds all of it.

## The assistant

With `CONFIG_MUSE_HOME_ASSIST` (on by default) the assistant has two surfaces
on the pages, both the simulator's (`src/assist.c` on `src/presence.h`, with
the orb, `src/orb.c`). `muse_ui.c` drives them through `muse_home_assist_*` in
`include/muse_home.h`, and never includes `assist.h` or `orb.h`.

- **The orb** in the middle of the Home header (96 px). Holding it talks: it
  calls `muse_input_touch_talk()`, as the face's microphone does, and a press
  on it never swipes the page. It takes presses, and moves, only while the
  pages are showing and Muse can take a turn (paired, with a microphone: when
  the face shows its microphone); otherwise it stands still.
- **The voice sheet**, a glass card that rises over the page shown when a
  voice turn starts there, from the orb, BOOT or the Muse app, where the
  panel used to switch to the face: the orb at 176 px, the mode as its title
  (Listening, Thinking, Speaking, Something went wrong; between turns the
  assistant's name, `CONFIG_MUSE_ASSISTANT_NAME`, "Assistant" by default) and
  Muse's captions. While it's up, Muse pages its replies to fit it
  (`muse_state_set_page()`) until the face reads the captions again; a line
  that's still too wide wraps, and a turn's last words stay until the sheet
  goes. A turn started on the face stays there, and the face's return to the
  pages works as before.

A talk while Muse thinks or speaks (a barge-in) raises the sheet if it's
down, unless it was sent away during the turn: then only a hold on the orb
brings it back, and a barge-in from BOOT or the Muse app shows on the orb in
the header alone. While the pages are still sliding in the sheet can't rise,
so the face takes the turn; once they're live it never does, since leaving
them would end a hold on the orb.

The sheet goes `CONFIG_MUSE_HOME_RETURN_S` seconds after the turn, or after an
error has shown its caption (0: it stays), counted from the release of a
finger on it; on a tap outside it or a drag down, after which it stays down
until the turn is over (or a hold on the orb starts another); and at once
when the screen sleeps, when the face takes the screen (an image from Muse,
say, after which the pages come back as after a turn on the face), on a page
change and in Muse's off mode. It sits on the pages' own overlay, under
everything on `lv_layer_top()` (the pairing card, the sleep cover, the relays'
restore banner). On `lv_layer_top()` itself LVGL would draw the page under it
at every redraw: a scratch copy of the simulator with the sheet there put it
at 8.3 ms a frame resting while speaking, against 4.2 on the overlay (P4
estimates at RGB565; `make bench` doesn't build that copy). The simulator's
own `--bench` (4B, RGB565) puts the sheet on the overlay at 16-19 ms a frame
rising (longest frames 32-35 ms), 16-18 falling (longest 39-48) and 4.3-4.7
resting while speaking, over three runs on a busy host: the rise and fall
meet their 20 ms mean, not on every frame.

The orb's sprites are baked only at the two sizes the pages show
(`ORB_BAKE_MASK` in `CMakeLists.txt`: 96 and 176 px), about 0.3 MB of PSRAM and
0.15 s of the pages' bake by the simulator's estimate. Without
`CONFIG_MUSE_HOME_ASSIST` the header shows the dot, standing still, and a talk
shows the face, as before.

Muse can't switch the house's devices by voice yet, so no chip on the sheet
says what it changed (see The AI link). The sheet's font (Inter) has no CJK:
Chinese or Japanese in a caption shows as boxes there, as it does on the face
unless `CONFIG_MUSE_CJK_FONT` is on (it's off on both panels).

## Entity store

Entities have Home Assistant ids. The catalogue is Home Assistant's
(`CONFIG_MUSE_HOME_HA`): every area and its lights, switches, fans, covers
and ACs, which change at run time; the 86 panel's `switch.relay_1` and
`switch.relay_2` are the model's locals, always in the panel's room.
`include/muse_home.h` has the API:

- `muse_home_request_ex(&req)` (or `muse_home_request(id, on, level,
  setpoint_x10, src)`) asks for a change and `muse_home_report(...)` gives a
  backend's confirmed state. Both queue and never block, from any task. A
  20 ms LVGL timer drains the queues: a request goes through the model, which
  shows it at once and waits up to 5 s for the confirmation (else the card
  goes back with "Didn't respond"); the backend registered for the id's
  longest prefix (`muse_home_add_backend`) carries it out: `""` is Home
  Assistant, `switch.relay_` the relays. Nothing touches a subject off the
  LVGL task.
- Home Assistant's task hands catalogues, states and call results to the
  store through one ordered 64-deep queue in PSRAM; when it's full, the
  newest state per entity waits in the HA task.
- The pages' own taps and drags go through the store as `MUSE_HOME_SRC_UI`.
  `model_toggle()` and `model_set_level()` always send `MUSE_HOME_SRC_UI`:
  call them only from a touch handler, never from firmware or a command.
- `muse_home_get(id, &entity)` reads the confirmed state (never an
  unconfirmed request) from any task, as a copy; listeners hear confirmed
  changes only.
- Without Home Assistant set up the Home page asks for it and lists the
  relays; `CONFIG_MUSE_HOME_DEMO` shows the simulator's demo house instead.

`components/muse/muse_home_relays.c` is the relays' backend. The relay cards
are `confirm_on` (`port/model_extra.h`): one closes its relay only after a
600 ms hold, shown by a ring around its icon, and a tap opens it, so a wipe or
a stray touch never closes one. A card's request goes through
`muse_relays_set()`, so the 500 ms limit on closing, the optional interlock
(`CONFIG_MUSE_RELAYS_INTERLOCK`) and the restore state all apply. The card
always shows the relay's real state: after a refused tap, and after a change
on the Relays page in settings. The backend takes only `MUSE_HOME_SRC_UI`: only a person closes a relay (`AGENTS.md`,
"The 86 panel's relays").

## The clock

The Home header shows the panel's local time once SNTP has set the clock,
and no time before that (`muse_home_clock.c`). `muse_app.c` starts it at
boot. SNTP (esp_netif's) is set up as soon as Link has made the station's
netif, so lwIP takes the NTP server the network's DHCP offers
(`CONFIG_LWIP_DHCP_GET_NTP_SRV` and two SNTP servers, in the P4 overlays),
and starts once the station has an address. Until a DHCP lease offers a
server, the first slot holds one name of ours at a time:
`CONFIG_MUSE_HOME_SNTP_SERVER` (`pool.ntp.org`), then
`CONFIG_MUSE_HOME_SNTP_SERVER_2` (`time.cloudflare.com`) once 20 s have
passed without an answer (the first request's 15 s timeout, after up to 5 s
of SNTP's startup delay), and each in turn every 150 s while neither
answers. SNTP asks the new name at its next try, so a `pool.ntp.org` server
that doesn't answer costs a timeout and one retry, about 30 to 35 s, rather
than retry after retry to it (one first sync on the 86 panel took 76 s with
only `pool.ntp.org`). One name at a time because with both in the slots, a
lookup that fails has lwIP ask the other at once: a resolver that answers
SERVFAIL straight away (the router up, the internet down) then got a DNS
query per round trip, some 200,000 in ten minutes in the host test, where
one name gets SNTP's own pace (7). A lease that offers a server puts it in
the first slot by address and clears the second, at every lease, renewals
included, and the clock puts its current name in the second slot within a
minute; DHCP's server paces that pair with its own timeout. It never names
one server in both slots: after a failed lookup, lwIP's SNTP would ask DNS
for that name again while the failed request was being torn down, get no
answer, and stop asking (`tests/test_muse_home.py` runs both on IDF's own
lwIP). lwIP asks again every hour (`CONFIG_LWIP_SNTP_UPDATE_DELAY`); a name
that has gone that long and 150 s more without answering hands over to the
other. The
first sync steps the clock (SNTP's immediate mode), so a clock a software
restart kept is right at once, however far out it was; later syncs slew
small corrections (smooth mode). The first sync logs one line, naming the server
that answered by lwIP's reachability register for each server:

```
muse_home: clock set: 2026-10-21 14:03:07, time zone <+04>-4 (SNTP from pool.ntp.org)
```

When the registers don't single one out, the line says `(SNTP, first server
pool.ntp.org)` instead: the server SNTP asks first, which may not be the one
that answered.

A software restart (an update, a crash) keeps the clock running, so the time
shows again before SNTP answers. A power cut or a reset (a RESET press, or
the serial port's reset when it opens) loses it: no time until SNTP has set
it again.

The time zone is a POSIX TZ string, applied at once with `setenv("TZ")` and
`tzset()`; the panel has no zone database, so `Asia/Dubai` isn't one:

| Key (NVS `muse_home`) | Default | Set with |
|---|---|---|
| `tz` | `CONFIG_MUSE_HOME_TZ`, empty: UTC | `>home.tz=<+04>-4` (the UAE, UTC+4), `>home.tz=CET-1CEST,M3.5.0,M10.5.0/3` (Central Europe), `>home.tz=` (UTC) |

Once the key exists it wins, even empty, and one NVS can't read counts as
empty (logged), as with Home Assistant's settings; without NVS to read,
`CONFIG_MUSE_HOME_TZ` applies. Unlike Home Assistant's settings
(`ha.forget`), nothing erases the key: to go back to the Kconfig zone, set
that zone with `home.tz`. `home.tz` works over USB serial and the BLE CMD
characteristic and answers `ok`, or `error: not a POSIX TZ (e.g. <+04>-4)`.
A Kconfig zone that isn't one is logged and UTC is used. `>status` shows the clock:
`"clock":{"set":true,"time":"2026-10-21 14:03:07","tz":"<+04>-4","syncs":1,"ntp":"pool.ntp.org"}`.
`set` is false and `time` null until the clock is set, `syncs` counts SNTP's
syncs since boot, and `ntp` is the server that answered the last of them
(DHCP's by its address), else the first server, as of the clock's last look
(a minute at most after a sync).

## Home Assistant

`port/ha_port.c` runs the simulator's `src/ha.c` (the protocol, the house
catalogue, the service calls; HA_SPEC.md in the simulator) on a `muse_ha`
task (6 KB internal stack, core 0, below LVGL) over `esp_websocket_client`
(`ws://`, or `wss://` with the certificate bundle). The client's task copies
each received chunk to PSRAM and queues it; the HA task assembles messages,
parses them with cJSON (hooked to PSRAM) and reconnects with backoff
(1 s to 60 s). It connects once the station has an IP. A token Home
Assistant rejects stops it until the settings change: no retry loop that
could get the panel's IP banned.

Settings (NVS namespace `muse_home`; a key that exists wins, even empty,
else the Kconfig seed):

| Key | Seed | Set with |
|---|---|---|
| `ha_url` | `CONFIG_MUSE_HOME_HA_URL` | `>ha.url=http://192.168.1.10:8123` |
| `ha_token` | `CONFIG_MUSE_HOME_HA_TOKEN` | `>ha.token=...`, `>ha.token+=...` (chunks, for BLE) |
| `ha_room` | `CONFIG_MUSE_HOME_HA_ROOM` | `>ha.room=reception` (an area id), or Settings > Room |
| `ha_url_remote` | `CONFIG_MUSE_HOME_HA_URL_REMOTE` | `>ha.remote=https://<id>.ui.nabu.casa` (Home Assistant Cloud, below) |
| `ha_cat` | | the catalogue cache: rooms and names show at boot, states "unknown" until the sync |

The commands work over USB serial and the BLE CMD characteristic.
`ha.url` takes only an `http://`, `https://`, `ws://` or `wss://` URL with
a host (an IPv6 one in brackets), maybe a port and a path: no
`user:password@`, query or fragment, and nothing like a secret (an SDK
token, a Tailscale key, a long token: `error: looks like a secret`; a long
CamelCase host name with a digit looks like one, so type it in small
letters). It refuses a Home Assistant Cloud URL (`error: Home Assistant
Cloud: use ha.remote`). Muse's `hatch.host` takes a host name or an address
only, never a tailnet address, a MagicDNS name or a Home Assistant Cloud
host (`error: private address, not a Muse server`), and the panel's own
Settings take the server and VM ID only as the setup commands do; one kept
from before that they'd refuse is dropped at boot. A local URL the log
masks (a tailnet address, say) also quiets esp-tls's and the WebSocket
client's lines that would name it. `ha.room` takes an area id, as Home
Assistant makes them: small letters, digits and `_`.
`>ha.connect` applies a new URL, token or remote URL,
`>ha.forget` erases the four settings, `>ha.status` prints `@ha {...}` with
the URL redacted as the command log shows it (never the token or the remote
URL). The token and the remote URL are never echoed or logged.
Seeds belong only in a build directory's `sdkconfig`, never in `devices/`:
a bin built with a token seed holds it, and the remote URL is private too.
`CONFIG_MUSE_HOME_HA_DEBUG` adds `>ha.req=ID,on=1,level=30,ct=2700,sp=215`,
`>ha.test=1|0` (light.storage_spot) and `>ha.drop`, and logs memory once a
minute.

### Home Assistant Cloud, the fallback

With a Home Assistant Cloud (Nabu Casa) subscription, the panel can reach
Home Assistant through its remote URL when the LAN address doesn't answer:

```
>ha.remote=https://<id>.ui.nabu.casa
>ha.connect
```

The URL has to be `https://` or `wss://` (the panel checks the certificate
against its bundle); `>ha.remote=` clears it and keeps it cleared over a
seed. The same token is used on both. `@ha` says `"remote":true` and which
endpoint the link uses (`"via":"local"` or `"remote"`), never the URL.

What fails over (`src/ha.c`, HA_SPEC 3.7):

- Two attempts in a row on the LAN address that fail before Home Assistant
  answers (refused, unreachable, or nothing within 10 s) move the next one
  to the cloud. A single failure doesn't, and neither does a rejected
  token, which stops the panel as before (Home Assistant counts failed
  logins).
- On the cloud, any failure or drop sends the next attempt to the LAN
  address first. A new IP address or a retry from the Settings row starts
  over there too.
- Online on the cloud, the panel checks the LAN address 1 minute later, then
  after 2 and 4 minutes and every 5 (each ±20 %): a WebSocket Upgrade and
  Home Assistant's `auth_required`, then a close frame, never the token, on
  a short-lived task with its stack in PSRAM. Once Home Assistant answers
  there and no call has been sent, answered or timed out for 3 s, the panel
  reconnects on the LAN: about a second of "Connecting…".

The Settings row names the endpoint while a fallback is set: "Connected ·
local · 93 devices", "Connected via Home Assistant Cloud" (the count doesn't
fit), "Connecting via Home Assistant Cloud…". Without one it reads as
before ("Connected · 93 devices"). The Home header shows "Offline" only
while Home Assistant isn't online, on either endpoint.

Each endpoint gets its own `esp_websocket_client`: a switch destroys the
old one once its task has ended (`esp_websocket_client_set_uri()` would
keep the LAN address's port for the cloud), and retries on one endpoint
reuse it. While a remote URL is set, the `esp-tls`, `transport_ws` and
`websocket_client` tags log nothing, since some of their errors name the
host they connect to; that hides those errors for Muse's own connections
too. It needs log levels set per tag at run time: a build without
`CONFIG_LOG_DYNAMIC_LEVEL_CONTROL`, or with `CONFIG_LOG_TAG_LEVEL_IMPL_NONE`,
stops with an error in `port/ha_port.c`. HA_SPEC's tailnet endpoint is only
in the 86 panel's Tailscale build, which sets `url_tailnet` and the tunnel's
state (`components/muse_ts/README.md`, Home Assistant); elsewhere nothing
sets them.

## The AI link (not implemented)

How Muse would reach the store once it's wanted, following "Adding a
command" in `AGENTS.md`:

1. Advertise two commands in `build_register_json()` in
   `main/noise_control.cpp` with `add_command()`: `home.list`, no parameters,
   returning each entity's id, name, kind and state; and `home.set`, with a
   required `id` and optional `on`, `level` and `setpoint`.
2. Handle both in `on_ws_command()` in `main/app.c`. `home.list` reads
   `muse_home_count()` and `muse_home_get_index()`. `home.set` checks every
   parameter's presence, type and range, then calls
   `muse_home_request(id, on, level, setpoint, MUSE_HOME_SRC_AI)` and answers
   with its result. Both are quick, so neither needs a task of its own.
3. Gate both on `CONFIG_MUSE_HOME_PANEL`, keep the descriptions short
   (`link.register` is at most 8 KB), and add a host test in `tests/`.

The relay backend refuses `MUSE_HOME_SRC_AI`. Letting Muse switch a relay is
a separate decision: it needs the user's explicit say-so and its own
confirmation path, not just a new command.

## Hardware verification

The pages and their Home Assistant connection have run on one 86 panel,
against a real Home Assistant with 15 areas and 93 entities. Each check
says which build it ran on: a commit of this branch from before the board
branch's Bluetooth change (708cfb3, 279eab2) went under it, or of the
branch's first version, 2c31e07 and 8fa4278, from before both branches
were rebased onto a newer upstream. Here, with that change under them,
those commits are 2c31e07 b1cde4c, 8fa4278 524ad62, 3d63886 d0635cf,
09141ef dcccdaa, d0d7172 fd5f22b, 84c7d23 dc38b4f, 5382a9e 8a702fb,
d5073a0 2a283ef and 7260fb6 5577ada. "Debug" means
`CONFIG_MUSE_HOME_HA_DEBUG` was on, for the test commands.

- Start-up (2c31e07, debug, 2026-10-20): `auth ok` 8 s after boot, then the
  sync (`online: 93 entities`) and the panel's room, Reception, with its 14
  cards. The pages baked in 3.1 s, with 12 MB of caches.
- From Home Assistant (2c31e07, debug): a light switched on and off reached
  the panel about 150 ms later, and a dimmer at half brightness arrived as
  level 50.
- To Home Assistant (2c31e07, debug): `>ha.test` switched a light, and Home
  Assistant confirmed each call within 300 ms.
- `>ha.drop` (2c31e07, debug): online again 6 s later, and changes from
  Home Assistant still arrived.
- A Home Assistant restart (the bring-up's build, 2026-10-19: an
  uncommitted tree of p4-86-panel-home from before its snapshot, e9875c7):
  an update to Home Assistant 2026.10.2 (not started by the tests)
  restarted it twice, and both times the panel waited through its start-up
  and synced again. That build came before the last changes to the
  connection's timeouts and pings.
- A 15-minute soak with the screen asleep (2c31e07, debug): no Home
  Assistant disconnect, no reset, every WebSocket ping answered and memory
  steady (`muse_ha: mem:`).
- Boot to Home (8fa4278, 2026-10-20): after a reset, with no touch, the
  paired panel opened the Home page by itself.
- Home Assistant Cloud (3d63886, 2026-10-21, `ha.url` pointed at a TCP relay
  on a Mac to the LAN Home Assistant): with the relay stopped, the LAN
  address was refused twice and the panel was online through the cloud
  19.5 s and 18.8 s later. It probed the LAN address 1, 2 and 4 minutes
  after going online there, then 5 minutes after that (each ±20 %), and
  once the relay was back it was on the LAN again 102.8 s and 79.4 s later,
  about 0.3 s after the probe's answer, with no tap. A 10-minute soak on the
  cloud had no disconnect and no reset, and calls through it took 284-527
  ms. Free internal RAM ran 4-8 KB lower on the cloud, and its floor stayed
  at the boot-time minimum (112 KB) throughout. The probes sent the Upgrade
  and a close frame, never the token, and no log line held the token or the
  remote's host.
- By hand on the panel (3d63886, 2026-10-21): touch, a voice turn from the
  on-screen microphone, both relays (a second close within half a second
  refused), Restore after power loss's countdown and its Cancel, and a power
  cycle.
- The clock (09141ef, with a comment changed in `port/ha_port.c`, as
  d0d7172 committed it, 2026-10-21): SNTP set it 1.4 and 1.9 s after the
  station had an address (`clock set: ..., time zone <+04>-4 (SNTP,
  pool.ntp.org)`, the line as it was then), and until then `>status` said
  `"set":false`. `>home.tz=<+04>-4` applied at once and was still the zone
  after a reset, `>home.tz=` went back to UTC, and `>home.tz=Asia/Dubai` was
  refused. The free internal RAM's floor after boot was 113 KB.
- Secret commands typed with a space instead of '=' (the same 09141ef
  build): `>ha.token X`, `>wifi.pass X` and `>ha.remote URL` were logged by
  name alone, and the STATUS result kept no value.
- The clock again (84c7d23, 2026-10-21): after the flash the first sync came
  76 s after the address, which fits lwIP's retries to one server that
  didn't answer (`pool.ntp.org` was the only name then), and 4.5 s after it
  on the next boot; `>status` said `"set":false` until then, and the panel's
  time was 0.09-0.12 s behind the Mac's. A light switched in Home Assistant
  reached the panel within 0.75 s. `>ha.remote URL` (a space, not '=') was
  logged as `cmd ha.remote -> error: unknown ha command`, saved nothing, and
  `>ha.connect` was back online via the LAN 3.9 s later.
- The assistant, the clock and the setup log (7260fb6, 2026-10-22): after a
  voice turn started from the serial console's talk key, the voice sheet
  was up over the Home page with the orb and its title, Assistant (the
  name it shows between turns); then the sheet went and the orb was back in
  the Home header. The header's clock showed the local time. SNTP's first
  sync came 1.5-2.0 s after the station had an address, and the panel's
  time was within 0.19 s of the Mac's. Setup lines holding dummy secrets
  kept them out of the log, and a light made the round trip through Home
  Assistant. The free internal RAM's floor was 105-108 KiB, against
  113-115 KiB on 84c7d23, from before the orb and the voice sheet.

Not verified yet:

- The live face-to-Home slide on the panel (`CONFIG_MUSE_HOME_SLIDE_MS=0`
  switches at once if it's too slow), frame times against the simulator's
  estimates, the polled GT911's touch latency, and ThorVG's stack use in the
  draw threads.
- The return to the pages after a voice turn.
- An unpaired panel staying on the face at boot, a soak with the screen
  awake, a Home Assistant restart with the connection's current timeouts and
  pings, and anything on a 4B.
- The rest of the Home Assistant Cloud fallback: the quiet esp-tls log with
  the remote's host unresolvable, the cloud failing or both endpoints down
  (and the heap over 50 switches between them, HA_SPEC 10.3), the TLS
  tasks' stack use (8 KB each for the client and a `wss://` probe),
  `ha.remote=` sent over BLE or serial, a LAN lost without a close (found by
  the ping), a soak longer than 10 minutes, the 3 s quiet wait before a
  switch, and a Home Assistant restart or a Wi-Fi loss while on the cloud.
  Host tests cover the logic against fakes (`tests/test_muse_home.py`).
- An NTP server from DHCP (this network's offers none, so the panel used
  `pool.ntp.org`) and a software restart keeping the time.
- The assistant on the home pages beyond what 7260fb6 showed: holding the
  orb by touch to talk, a barge-in, and sending the sheet away (a tap
  outside it or a drag down) have run only in the simulators and host
  tests, and so have the orb's frame times on the P4.
- Of the changes between 84c7d23 and 7260fb6, besides what that run shows:
  the clock's second server, first step and named server (d5073a0), the
  serial console's lines ending at a CR, the log's redaction
  (`muse_home_redact.c`), `ha.url`'s refusals and the clock's one name at a
  time have run only in host tests. After 7260fb6, the setup values' own
  forms (a VM's id, an area id, a URL without `user:password@`, nothing
  like a secret), a mistyped line shown by its namespace, and STATUS
  notified only to a subscribed phone on a paired link have run only in
  host tests too.
