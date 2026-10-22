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

#include "esp_err.h"

/*
 * BLE "phone setup" service. Home Link owns the NimBLE stack and advertises as
 * "Muse-XXXXXX"; this adds one GATT service to Link's server:
 *
 *   CMD    (write)       "key=value" text: wifi.ssid, wifi.pass, wifi.connect,
 *                        wifi.forget (=ssid forgets that one, bare forgets all
 *                        saved networks), hatch.host, hatch.vm, hatch.token,
 *                        hatch.token+ (append chunk), hatch.test,
 *                        test.loopback, volume, speaker, mic_gain, brightness,
 *                        sleep; on the P4 panels also home.tz and the ha.*
 *                        commands (components/muse_home), and in the 86
 *                        panel's Tailscale build the ts.* ones
 *                        (components/muse_ts)
 *   STATUS (read/notify) JSON snapshot; notifies "name: result" after each CMD,
 *                        a serial console line's too, to a phone that
 *                        subscribed to it
 *
 * Both require an encrypted, MITM-protected link: the phone pairs with the
 * 6-digit passkey Muse shows on screen, and no notification goes out on a
 * link without it. See tools/ble_setup.html.
 */

typedef enum {
    MUSE_BLE_OFF,
    MUSE_BLE_ADVERTISING,
    MUSE_BLE_CONNECTED,
} muse_ble_state_t;

typedef struct {
    muse_ble_state_t state;
    uint32_t passkey;       /* non-zero while a phone is pairing: show it */
    bool secure;            /* current link is encrypted + authenticated */
    /* Long enough for the full "MuseGadget-XXXXXX": the last hex digits are
     * what tells two gadgets apart, so this must not truncate. */
    char name[32];
} muse_ble_status_t;

struct ble_gatt_svc_def;
struct ble_gap_event;

/* Hooks for Link's BLE server (ble_server_set_companion), set before it starts. */
const struct ble_gatt_svc_def *muse_ble_services(void);
/* Security manager config: display-only passkey pairing with bonding. */
void muse_ble_configure_host(void);
/* Sees every GAP event on Link's connection; returns the event's result code. */
int muse_ble_gap_event(struct ble_gap_event *ev);
void muse_ble_set_name(const char *name);

/* Keeps advertising after Link setup to match settings. */
void muse_ble_apply(void);
void muse_ble_status(muse_ble_status_t *out);
void muse_ble_forget_all(void);
/* Runs one CMD line ("key=value", no newline) as if written over BLE; the
 * serial console uses it for USB setup. The log shows a value only for
 * wifi.ssid, wifi.forget, hatch.host, hatch.vm, volume, speaker, mic_gain,
 * brightness, sleep, home.tz, ha.url, ha.room, ha.req and ha.test, once the
 * command has taken it (a value longer than the setting keeps is refused, and
 * so is one not of the command's form: hatch.host takes a host name or an
 * address but no private one (muse_home_hatch_host_error()), hatch.vm a VM's
 * id (a UUID), ha.url an http(s) or ws(s) URL without user:password@, query
 * or fragment, ha.room an area id, and neither hatch.host nor ha.url anything
 * muse_home_name_looks_secret() flags), only if it
 * holds no '=', no command's name and nothing like a secret, and through
 * muse_home_redact(): tailnet addresses, MagicDNS names and Home Assistant
 * Cloud hosts masked. Any other line, a secret's (wifi.pass, hatch.token,
 * ha.token, ha.remote, sdk_token...), a misspelled, an unknown or a refused
 * one, is logged by its name: the command it starts with, else the namespace
 * it starts with alone (wifi., hatch., ha., home., ts., test.:
 * "wifi.pasiloveyou" shows "wifi."), or a plain command's name if it is one,
 * else "?"; never anything else the line holds. The STATUS result (and its
 * notify) holds only that name and the result. The line is wiped once run.
 * In the 86 panel's Tailscale build ts.name's value is logged too, ts.authkey
 * and ts.ha (Home Assistant's tailnet address) only by their names, and a
 * line holding an auth key under any command but ts.authkey is refused. */
void muse_ble_command(char *cmd);
/* The STATUS characteristic's JSON; returns its length, as snprintf does. */
int muse_ble_status_json(char *out, size_t len);
/* Whether a network's name holds a setup command and its value: a command's
 * name followed by '=', or a namespace's name and '=' starting a word ("Home
 * wifi.pass=...", "Home ha.tokn=..."), which wifi.ssid took before it refused
 * one, and which no real network's name is. muse_glue.c forgets a saved
 * network so named at boot. */
bool muse_ble_ssid_holds_setting(const char *ssid);
