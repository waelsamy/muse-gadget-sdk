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

// main/wifi_radio.c: which access point to join, when to move off one, and
// the radio's lines for >status and the log.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wifi_radio.h"

#define CHECK(cond, ...) do {                                                \
    if (!(cond)) {                                                           \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
        fprintf(stderr, __VA_ARGS__);                                        \
        fputc('\n', stderr);                                                 \
        exit(1);                                                             \
    }                                                                        \
} while (0)

#define S (1000LL * 1000)

// A mesh's router, a mesh point a little weaker, and a far, weak one.
static const wifi_radio_ap_t ROUTER = {{0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x01}, -47, 6};
static const wifi_radio_ap_t POINT = {{0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x02}, -52, 6};
static const wifi_radio_ap_t FAR = {{0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x03}, -80, 11};

static wifi_radio_ap_t with_rssi(wifi_radio_ap_t ap, int8_t rssi) {
    ap.rssi = rssi;
    return ap;
}

static void strongest(void) {
    CHECK(wifi_radio_strongest(NULL, 0) == -1, "none of none");
    wifi_radio_ap_t aps[] = {POINT, FAR, ROUTER};
    CHECK(wifi_radio_strongest(aps, 3) == 2, "the router, wherever the scan put it");
    CHECK(wifi_radio_strongest(aps, 2) == 0, "of the first two, the point");
    wifi_radio_ap_t equal[] = {POINT, with_rssi(ROUTER, -52)};
    CHECK(wifi_radio_strongest(equal, 2) == 0, "the first of equals");
}

static void roam_due(void) {
    const uint8_t *on = POINT.bssid;
    wifi_radio_roam_t roam = {0};
    int64_t t = 10 * S;
    CHECK(!wifi_radio_roam_due(&roam, on, -50, t), "a strong signal never looks");
    CHECK(!wifi_radio_roam_due(&roam, on, -70, t), "-70 is not below the floor");
    CHECK(!wifi_radio_roam_due(&roam, on, -71, t), "below it, not for long yet");
    CHECK(roam.low_since == t, "the low signal started now");
    CHECK(!wifi_radio_roam_due(&roam, on, -75, t + 59 * S), "59 s isn't a minute");
    CHECK(wifi_radio_roam_due(&roam, on, -75, t + 60 * S), "a minute below the floor looks");
    CHECK(wifi_radio_roam_due(&roam, on, -75, t + 65 * S), "and until it does (the gate was busy), it's due");
    int64_t look = t + 65 * S;
    wifi_radio_roam_looked(&roam, look);
    CHECK(roam.looked == look, "the look");
    CHECK(!wifi_radio_roam_due(&roam, on, -75, look + S), "not again straight away");

    // Each look from the same access point waits twice as long for the next:
    // 5, 10, 20, 40 minutes, then an hour.
    static const int minutes[] = {5, 10, 20, 40, 60, 60};
    for (size_t i = 0; i < sizeof(minutes) / sizeof(minutes[0]); i++) {
        int64_t next = look + minutes[i] * 60 * S;
        CHECK(!wifi_radio_roam_due(&roam, on, -75, next - 1), "look %zu: not before %d minutes", i, minutes[i]);
        CHECK(wifi_radio_roam_due(&roam, on, -75, next), "look %zu: %d minutes on, still weak", i, minutes[i]);
        look = next;
        wifi_radio_roam_looked(&roam, look);
    }
    CHECK(roam.wait == WIFI_RADIO_ROAM_MAX_US, "an hour at most");

    // A reading at the floor or above starts the minute over, and the waits.
    int64_t u = look + 10 * 60 * S;
    CHECK(!wifi_radio_roam_due(&roam, on, -72, u), "weak");
    CHECK(!wifi_radio_roam_due(&roam, on, -69, u + 30 * S), "a better reading");
    CHECK(roam.low_since == 0 && roam.wait == 0, "clears the low signal and the waits");
    CHECK(!wifi_radio_roam_due(&roam, on, -72, u + 40 * S), "weak again");
    CHECK(!wifi_radio_roam_due(&roam, on, -72, u + 99 * S), "59 s since it went weak again");
    CHECK(wifi_radio_roam_due(&roam, on, -72, u + 100 * S), "a minute since, and over five since the last look");
    look = u + 100 * S;
    wifi_radio_roam_looked(&roam, look);
    CHECK(!wifi_radio_roam_due(&roam, on, -72, look + WIFI_RADIO_ROAM_EVERY_US - 1), "five minutes again");
    CHECK(wifi_radio_roam_due(&roam, on, -72, look + WIFI_RADIO_ROAM_EVERY_US), "five minutes on");
    look += WIFI_RADIO_ROAM_EVERY_US;
    wifi_radio_roam_looked(&roam, look);
    CHECK(roam.wait == 2 * WIFI_RADIO_ROAM_EVERY_US, "then ten");

    // On another access point (a move), the waits start over, but the next
    // look is still five minutes from the last.
    CHECK(!wifi_radio_roam_due(&roam, ROUTER.bssid, -78, look + S), "moved, and weak there too");
    CHECK(roam.wait == 0 && memcmp(roam.bssid, ROUTER.bssid, 6) == 0, "the waits start over");
    CHECK(!wifi_radio_roam_due(&roam, ROUTER.bssid, -78, look + WIFI_RADIO_ROAM_EVERY_US - 1),
          "within five minutes of the last look");
    CHECK(wifi_radio_roam_due(&roam, ROUTER.bssid, -78, look + WIFI_RADIO_ROAM_EVERY_US), "five minutes on");

    // Leaving Wi-Fi starts the minute over, but keeps the last look and the
    // waits for the access point it was on.
    look += WIFI_RADIO_ROAM_EVERY_US;
    wifi_radio_roam_looked(&roam, look);
    int64_t v = look + 30 * S;
    CHECK(!wifi_radio_roam_due(&roam, ROUTER.bssid, -80, v), "weak");
    wifi_radio_roam_away(&roam);
    CHECK(roam.low_since == 0 && roam.looked == look && roam.wait == WIFI_RADIO_ROAM_EVERY_US,
          "away: the minute goes, the look and the wait stay");
    CHECK(!wifi_radio_roam_due(&roam, ROUTER.bssid, -80, v + 30 * S), "joined again, weak");
    CHECK(!wifi_radio_roam_due(&roam, ROUTER.bssid, -80, v + 89 * S), "59 s since the join");
    CHECK(!wifi_radio_roam_due(&roam, ROUTER.bssid, -80, look + WIFI_RADIO_ROAM_EVERY_US - 1),
          "a minute since the join, but not five since the look");
    CHECK(wifi_radio_roam_due(&roam, ROUTER.bssid, -80, look + WIFI_RADIO_ROAM_EVERY_US), "five minutes on");

    // A move (a look) just before leaving still holds off the next one.
    wifi_radio_roam_t moved = {0};
    wifi_radio_roam_due(&moved, POINT.bssid, -80, 40 * S);
    wifi_radio_roam_looked(&moved, 100 * S);
    CHECK(!wifi_radio_roam_due(&moved, ROUTER.bssid, -80, 101 * S), "weak after the move");
    CHECK(!wifi_radio_roam_due(&moved, ROUTER.bssid, -80, 100 * S + WIFI_RADIO_ROAM_EVERY_US - 1),
          "within five minutes of the last look");
    CHECK(wifi_radio_roam_due(&moved, ROUTER.bssid, -80, 100 * S + WIFI_RADIO_ROAM_EVERY_US), "five minutes on");
}

static void roam_pick(void) {
    // On the point at -75: the router 10 dB stronger or more is worth it.
    wifi_radio_ap_t aps[] = {with_rssi(ROUTER, -65), with_rssi(POINT, -75), FAR};
    CHECK(wifi_radio_roam_pick(aps, 3, POINT.bssid, -75) == 0, "to the router, 10 dB up");
    aps[0].rssi = -66;
    CHECK(wifi_radio_roam_pick(aps, 3, POINT.bssid, -75) == -1, "9 dB isn't enough");

    // The better of the station's and the scan's readings of the joined one.
    aps[0].rssi = -62;
    aps[1].rssi = -70;
    CHECK(wifi_radio_roam_pick(aps, 3, POINT.bssid, -75) == -1, "the scan heard the point at -70");
    aps[1].rssi = -79;
    CHECK(wifi_radio_roam_pick(aps, 3, POINT.bssid, -71) == -1, "the station's -71 holds, not the scan's -79");
    CHECK(wifi_radio_roam_pick(aps, 3, POINT.bssid, -72) == 0, "-62 is 10 dB up on -72");
    aps[0].rssi = -61;
    CHECK(wifi_radio_roam_pick(aps, 3, POINT.bssid, -71) == 0, "-61 is 10 dB up on -71");

    // Never the joined one itself, and the strongest of those worth it.
    wifi_radio_ap_t alone[] = {with_rssi(POINT, -50)};
    CHECK(wifi_radio_roam_pick(alone, 1, POINT.bssid, -80) == -1, "only the joined one");
    wifi_radio_ap_t two[] = {with_rssi(FAR, -60), with_rssi(ROUTER, -55), with_rssi(POINT, -78)};
    CHECK(wifi_radio_roam_pick(two, 3, POINT.bssid, -78) == 1, "the stronger of two better ones");
    CHECK(wifi_radio_roam_pick(two, 0, POINT.bssid, -78) == -1, "an empty scan stays");
    CHECK(wifi_radio_roam_pick(two, 3, POINT.bssid, -40) == -1, "nothing beats a strong signal");
}

static void json(void) {
    char out[96];
    wifi_radio_ap_t joined = ROUTER;
    int w = wifi_radio_json(out, sizeof(out), 0, &joined);
    CHECK(strcmp(out, "{\"ps\":\"none\",\"rssi\":-47,\"channel\":6,\"bssid\":\"aa:bb:cc:00:00:01\"}") == 0,
          "joined: %s", out);
    CHECK(w == (int)strlen(out), "the count");
    wifi_radio_json(out, sizeof(out), 1, NULL);
    CHECK(strcmp(out, "{\"ps\":\"min_modem\",\"rssi\":0,\"channel\":0,\"bssid\":\"\"}") == 0,
          "off Wi-Fi: %s", out);
    wifi_radio_json(out, sizeof(out), 2, NULL);
    CHECK(strstr(out, "\"ps\":\"max_modem\"") != NULL, "max modem: %s", out);
    wifi_radio_json(out, sizeof(out), -1, NULL);
    CHECK(strstr(out, "\"ps\":\"unknown\"") != NULL, "unreadable: %s", out);
    wifi_radio_json(out, sizeof(out), 7, NULL);
    CHECK(strstr(out, "\"ps\":\"unknown\"") != NULL, "out of range: %s", out);

    // At its longest it fits muse_glue.c's 96-byte line.
    wifi_radio_ap_t longest = {{0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, -128, 255};
    w = wifi_radio_json(out, sizeof(out), -1, &longest);
    CHECK(w < (int)sizeof(out), "longest is %d bytes", w);
    CHECK(strstr(out, "\"rssi\":-128,\"channel\":255,\"bssid\":\"ff:ff:ff:ff:ff:ff\"") != NULL, "%s", out);
}

static void aps_text(void) {
    char out[200];
    wifi_radio_ap_t aps[] = {ROUTER, POINT, FAR};
    wifi_radio_aps_text(out, sizeof(out), aps, 3);
    CHECK(strcmp(out, "aa:bb:cc:00:00:01 ch6 -47, aa:bb:cc:00:00:02 ch6 -52, aa:bb:cc:00:00:03 ch11 -80") == 0,
          "%s", out);
    CHECK(wifi_radio_aps_text(out, sizeof(out), aps, 0) == out && out[0] == '\0', "none");

    // As many as fit, whole.
    char small[40];
    wifi_radio_aps_text(small, sizeof(small), aps, 3);
    CHECK(strcmp(small, "aa:bb:cc:00:00:01 ch6 -47") == 0, "%s", small);
    char tiny[8];
    wifi_radio_aps_text(tiny, sizeof(tiny), aps, 3);
    CHECK(tiny[0] == '\0', "none fits: %s", tiny);
    wifi_radio_ap_t many[8];
    for (int i = 0; i < 8; i++) many[i] = with_rssi(FAR, -128);
    wifi_radio_aps_text(out, sizeof(out), many, 8);
    CHECK(strlen(out) < sizeof(out), "eight weak ones fit or stop short");
}

int main(void) {
    strongest();
    roam_due();
    roam_pick();
    json();
    aps_text();
    puts("wifi_radio ok");
    return 0;
}
