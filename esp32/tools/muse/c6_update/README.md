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

# C6 updater for the Waveshare ESP32-P4 panels

The Waveshare ESP32-P4-WIFI6-Touch-LCD-4B and ESP32-P4-86-Panel-ETH-2RO get
Wi-Fi and Bluetooth from an ESP32-C6 on SDIO, running ESP-Hosted's
co-processor firmware. Muse runs the ESP-Hosted 2.13 host, which has to match
the C6's major.minor. The C6 ships with much older firmware (2.0.17 or
before; on the 86 panel it didn't answer the version request at all). Muse
still works with it, but logs `Version mismatch`, stalls about 5 s at each
Bluetooth start and has a slower, lossier link.

This is a one-shot P4 app that updates the C6 over SDIO, with no soldering:

1. It asks the C6 for its version. If it's 2.13.0 already, it starts the
   C6's Bluetooth controller (the request old firmware doesn't answer),
   logs `DONE` and stops there.
2. Otherwise it checks the image built into it (an ESP app image for the C6,
   project `network_adapter`, version `2.13.0`) and sends it with
   ESP-Hosted's OTA requests in 1400-byte pieces, with progress every 10%.
3. It calls `ota_activate` only for a C6 on 2.6.0 or later (older firmware
   switches slots in `ota_end` and restarts itself 5 s later), waits 7 s and
   restarts the P4, which takes it back to step 1.

It tries twice per power-on at most, then logs `GAVE UP`. It uses Muse's
standard partition table (`partitions_muse.csv`, with NVS and `ota_0` where
the panels' `partitions_muse_p4_home.csv` has them) and goes into `ota_0`,
where Muse is, so flash Muse again afterwards. NVS (pairing, Wi-Fi,
settings) is never touched. Every line for you is on the `C6UPD` tag.

## The C6 image

The image isn't in this repository. Build ESP-Hosted 2.13.0's co-processor
project (`slave/` in the `espressif/esp_hosted` 2.13.0 component, commit
`721a5818`) for the `esp32c6` with ESP-IDF v6.0.1, its defaults and these
settings:

```
CONFIG_ESP_SDIO_HOST_INTERFACE=y
CONFIG_ESP_SDIO_STREAMING_MODE=y
CONFIG_ESP_SDIO_HIGH_SPEED=y          # 40 MHz, as the P4 side runs it
CONFIG_ESP_HOSTED_CP_BT=y
CONFIG_BT_LE_HCI_INTERFACE_USE_RAM=y  # Bluetooth over the same SDIO (VHCI)
CONFIG_ESPTOOLPY_FLASHMODE_DIO=y
```

Its `build/network_adapter.bin` is the image (1,250,272 bytes). The one the
86 panel was updated with has SHA-256
`6ce3551d3a5c260424562f95534aaaad42de2673a5eb1c61daf63167430837df`; yours
may differ in the build date and paths, which is fine: the updater checks the
chip, project and version, not the hash.

Never use an image from 2.1.x to 2.8.x. Those build the app for QIO flash,
and with the C6's factory bootloader (DIO) every OTA after them fails for
good. Use 2.9.0 or later; this 2.13.0 image is DIO.

## Update a panel

You need the panel on steady power (don't unplug it during step 3), and its
programming port (the CH343, `/dev/cu.usbmodem*`). Opening that port resets
the panel.

On the 86 panel, the relay terminals must be empty, or the circuit breaker of
whatever is wired to them off. The updater never drives the relay pins: from
the moment it's flashed until Muse is back, only the base board's 10k
pull-downs hold the relays open (its schematic; not measured on hardware).
With anything wired to them, also turn Settings > Relays > Restore after
power loss off first: the resets count as power-ons, so Muse would close the
relays again once it's back.

1. Build the updater, from this directory:

   ```sh
   idf.py -B build -DC6_IMAGE=/path/to/network_adapter.bin build
   ```

2. Flash the updater and an empty otadata only, so the panel boots it.
   Never erase the flash: that would lose pairing and Wi-Fi.

   ```sh
   cd build
   python -m esptool --chip esp32p4 -p PORT -b 460800 write-flash \
     --flash-mode dio --flash-size 32MB --flash-freq 40m \
     0x1d000 ota_data_initial.bin 0x20000 c6_update.bin
   ```

3. Watch the console at 115200 (for example `idf.py -B build -p PORT
   monitor`). A good run logs:

   ```
   C6UPD: C6 didn't answer GetCoprocessorFwVersion   (or: C6 reports ESP-Hosted x.y.z)
   C6UPD: image ok: network_adapter 2.13.0, 1250272 bytes
   C6UPD: attempt 1: updating the C6, keep the panel powered
   C6UPD: ota_begin ok after ... ms
   C6UPD: 10% ... 100%
   C6UPD: ota_end ok, ... ms in all
   C6UPD: restarting in 7 s to meet the C6's new firmware
   ... the P4 restarts, with no "Version mismatch" this time ...
   C6UPD: C6 reports ESP-Hosted 2.13.0
   C6UPD: bt_controller_init (FeatureControl): ESP_OK
   C6UPD: bt_controller_enable: ESP_OK
   C6UPD: DONE - the C6 is up to date. Flash Muse again now.
   ```

   On the 86 panel the transfer took about 10 s.

4. Flash Muse again (`tools/muse/board.sh flash p4-86`, or esptool with the
   build's `@flash_args`), which puts Muse back in `ota_0` and resets
   otadata. Check that its log has no `Version mismatch`, that Bluetooth
   starts with no 5 s stall, and that Wi-Fi comes up.

| What it logs | What it means | What to do |
|---|---|---|
| `NOT FLASHING` | The embedded image isn't ESP-Hosted 2.13.0 for the C6 | Build it as above; nothing was sent |
| `ota_begin failed` | The C6 has no OTA slot, or erasing it took over 15 s | Nothing was written. Power-cycle and try once more, then use the UART below |
| `ota_write failed`, `ota_end failed` | The transfer or the C6's check of it failed | The C6 still runs its old firmware. Power-cycle and try once more |
| `GAVE UP` | The C6 took the image but still reports the old version (a bootloader rollback, or an old `ota_end` that didn't switch slots) | The C6 still works on its old firmware. Use the UART below |
| No Wi-Fi or Bluetooth after the update, `SDIO slave unresponsive` | The new firmware boots but SDIO fails | Only the UART below can fix this: the C6 keeps booting the new slot |

## If SDIO can't do it: the C6's UART

The board has an unpopulated 4-pin pad, P1, for the C6: `1 C6_U0TXD`,
`2 C6_U0RXD`, `3 C6_IO9` (boot strap), `4 GND` (from the 4B's schematic, which
the 86 panel's wiki links to; not checked on hardware). It needs a soldered
header and a 3.3 V USB-UART adapter: its RX to P1-1, TX to P1-2, GND to P1-4.
P1 has no 3.3 V and no EN.

To start the C6's download mode, tie P1-3 to GND and power-cycle the whole
panel while holding the P4's BOOT button: the P4 then sits in its own
download mode and leaves the C6's EN (P4 GPIO54) alone. Use
`--before no-reset --after no-reset`. Back up the C6's flash first
(`read-flash 0 ALL`), then write ESP-Hosted's bootloader at `0x0`, its
partition table at `0x8000`, `ota_data_initial.bin` at `0xd000` and
`network_adapter.bin` at `0x10000`, with `--flash-mode dio --flash-size keep`.
Take P1-3 off GND and power-cycle afterwards.
