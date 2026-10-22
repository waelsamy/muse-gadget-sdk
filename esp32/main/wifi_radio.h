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

// A Wi-Fi network's access points (a mesh has several, one BSSID each):
// which one to join, when to move to another, and the radio's line for the
// serial console. wifi_mgr.c feeds it scans and the station's signal; it has
// no ESP-IDF calls of its own, so the host tests run it as it is.

// One access point, as a scan or the station saw it.
typedef struct {
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
    uint8_t authmode;   // a wifi_auth_mode_t
} wifi_radio_ap_t;

// The strongest of n access points (its index; the first of equals), or -1
// for none.
int wifi_radio_strongest(const wifi_radio_ap_t *aps, int n);

// Access points that a join naming one (its BSSID) failed to join: left out
// of the choice for WIFI_RADIO_FAILED_US, WIFI_RADIO_FAILED_MAX of them at
// most, the oldest giving way. A stronger access point that can't be joined
// (another network's, of the same name) would be chosen again and again.
#define WIFI_RADIO_FAILED_MAX 4
#define WIFI_RADIO_FAILED_US  (30LL * 60 * 1000 * 1000)

typedef struct {
    uint8_t bssid[WIFI_RADIO_FAILED_MAX][6];
    int64_t at[WIFI_RADIO_FAILED_MAX];   // when the join failed (uptime, above 0); 0: none
} wifi_radio_failed_t;

void wifi_radio_failed_add(wifi_radio_failed_t *failed, const uint8_t bssid[6], int64_t now);

// Whether a join failed to join bssid in the WIFI_RADIO_FAILED_US up to now.
bool wifi_radio_failed_lately(const wifi_radio_failed_t *failed, const uint8_t bssid[6], int64_t now);

// Whether a network's password, or its having none, fits an access point's
// authmode (a wifi_auth_mode_t): WEP, or WPA, WPA2, WPA3 or WAPI personal,
// with a password; open without. Enterprise ones need more than a password.
bool wifi_radio_auth_fits(uint8_t authmode, bool password);

// Moves the access points a join may choose to the front of aps, in their
// order: those whose authmode fits the saved network's password (1 if it
// has one, 0 if not, -1 if that isn't known: either) and that no join has
// failed to join lately. Returns how many.
int wifi_radio_usable(wifi_radio_ap_t *aps, int n, int password, const wifi_radio_failed_t *failed, int64_t now);

// Joining: the probe of the saved channel alone takes a moment, every
// channel's takes over a second. Only when the strongest access point the
// first hears is weaker than this does the join run the second, for a
// stronger one on another channel.
#define WIFI_RADIO_JOIN_STRONG_DBM (-65)

// Moving off a weak access point: once the joined one's signal has stayed
// below WIFI_RADIO_ROAM_FLOOR_DBM for WIFI_RADIO_ROAM_LOW_US, look for one
// at least WIFI_RADIO_ROAM_GAIN_DB stronger. Looks (so moves) are
// WIFI_RADIO_ROAM_EVERY_US apart at least, and each one from the same
// access point doubles that, up to WIFI_RADIO_ROAM_MAX_US, until the panel
// is on another one or its signal has stayed at WIFI_RADIO_ROAM_GOOD_DBM or
// above for WIFI_RADIO_ROAM_GOOD_US: a single access point heard faintly, or
// one whose signal hovers about the floor, isn't scanned for every five
// minutes all day.
#define WIFI_RADIO_ROAM_FLOOR_DBM (-70)
#define WIFI_RADIO_ROAM_GAIN_DB   10
#define WIFI_RADIO_ROAM_LOW_US    (60LL * 1000 * 1000)
#define WIFI_RADIO_ROAM_EVERY_US  (5LL * 60 * 1000 * 1000)
#define WIFI_RADIO_ROAM_MAX_US    (60LL * 60 * 1000 * 1000)
#define WIFI_RADIO_ROAM_GOOD_DBM  (-65)
#define WIFI_RADIO_ROAM_GOOD_US   (10LL * 60 * 1000 * 1000)

typedef struct {
    int64_t low_since;  // when the signal went below the floor; 0 while at it or above
    int64_t good_since; // when it went to WIFI_RADIO_ROAM_GOOD_DBM or above; 0 while below
    int64_t looked;     // the last look; 0 before the first
    int64_t wait;       // from the last look to the next; 0: WIFI_RADIO_ROAM_EVERY_US
    uint8_t bssid[6];   // the access point joined at the last reading
} wifi_radio_roam_t;

// The joined access point (bssid) and its signal now (now: microseconds of
// uptime, above 0): true when it's time to look for a stronger one. On
// another access point than at the last reading, everything but the last
// look starts over.
bool wifi_radio_roam_due(wifi_radio_roam_t *roam, const uint8_t bssid[6], int8_t rssi, int64_t now);

// A look for a stronger one, at now: the next waits longer.
void wifi_radio_roam_looked(wifi_radio_roam_t *roam, int64_t now);

// Off Wi-Fi: the signal's time below the floor, and its time at
// WIFI_RADIO_ROAM_GOOD_DBM or above, start over on the next join.
void wifi_radio_roam_away(wifi_radio_roam_t *roam);

// From a look's scan, the access point to move to (its index), or -1 to stay:
// the strongest other one at least WIFI_RADIO_ROAM_GAIN_DB stronger than the
// joined one (joined: its BSSID), taking the better of rssi, the station's
// reading, and the scan's own reading of it.
int wifi_radio_roam_pick(const wifi_radio_ap_t *aps, int n, const uint8_t joined[6], int8_t rssi);

// The radio for the serial console's >status: the power save mode (ps, a
// wifi_ps_type_t, or -1 when it couldn't be read) and the joined access
// point (NULL off Wi-Fi), as
// {"ps":"none","rssi":-52,"channel":6,"bssid":"aa:bb:cc:dd:ee:ff"}, with 0, 0
// and "" off Wi-Fi. Returns snprintf()'s count.
int wifi_radio_json(char *out, size_t len, int ps, const wifi_radio_ap_t *joined);

// An access point in Link's log (link.*, which a bug report uploads) is a
// tag: "#" and four hex digits of a keyed hash (SipHash-2-4) of its BSSID,
// under a key wifi_mgr.c draws at random each boot. The tags tell that
// boot's access points apart and give nothing of their BSSIDs away: part of
// one, with its maker's prefix guessed, makes the whole, and two or more
// whole ones let a Wi-Fi geolocation service place the home. The @radio
// line, on the serial console alone, has the joined one's whole BSSID.
#define WIFI_RADIO_TAG_KEY_LEN 16
#define WIFI_RADIO_TAG_LEN     6    // "#1a2b" and its terminator

// bssid's tag under key, into out. Returns out.
const char *wifi_radio_tag(char out[WIFI_RADIO_TAG_LEN], const uint8_t key[WIFI_RADIO_TAG_KEY_LEN],
                           const uint8_t bssid[6]);

// Access points for the log, in their order, tagged under key: "#1a2b ch6
// -52, ...", as many as fit. Returns out.
const char *wifi_radio_aps_text(char *out, size_t len, const wifi_radio_ap_t *aps, int n,
                                const uint8_t key[WIFI_RADIO_TAG_KEY_LEN]);
