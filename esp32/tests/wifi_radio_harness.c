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

#include <stdbool.h>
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

// wifi_auth_mode_t's values (esp_wifi_types_generic.h).
enum { OPEN = 0, WEP = 1, WPA_PSK = 2, WPA2_PSK = 3, WPA_WPA2_PSK = 4, WPA2_ENTERPRISE = 5, WPA3_PSK = 6,
       WPA2_WPA3_PSK = 7, WAPI_PSK = 8, OWE = 9, WPA3_ENT_192 = 10, DPP = 13, WPA3_ENTERPRISE = 14,
       WPA2_WPA3_ENTERPRISE = 15, WPA_ENTERPRISE = 16 };

// A mesh's router, a mesh point a little weaker, and a far, weak one, all
// WPA2.
static const wifi_radio_ap_t ROUTER = {{0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x01}, -47, 6, WPA2_PSK};
static const wifi_radio_ap_t POINT = {{0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x02}, -52, 6, WPA2_PSK};
static const wifi_radio_ap_t FAR = {{0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x03}, -80, 11, WPA2_PSK};
// Other networks with the mesh's name, louder: a café's open one, a
// neighbour's WPA2 one (another password), an office's enterprise one.
static const wifi_radio_ap_t CAFE = {{0x02, 0x11, 0x22, 0x33, 0x44, 0x55}, -40, 1, OPEN};
static const wifi_radio_ap_t NEIGHBOUR = {{0x02, 0x66, 0x77, 0x88, 0x99, 0xaa}, -42, 11, WPA2_PSK};
static const wifi_radio_ap_t OFFICE = {{0x02, 0xbb, 0xcc, 0xdd, 0xee, 0xff}, -44, 6, WPA2_ENTERPRISE};

static wifi_radio_ap_t with_rssi(wifi_radio_ap_t ap, int8_t rssi) {
    ap.rssi = rssi;
    return ap;
}

static bool same(const wifi_radio_ap_t *a, const wifi_radio_ap_t *b) {
    return memcmp(a->bssid, b->bssid, sizeof(a->bssid)) == 0;
}

static void strongest(void) {
    CHECK(wifi_radio_strongest(NULL, 0) == -1, "none of none");
    wifi_radio_ap_t aps[] = {POINT, FAR, ROUTER};
    CHECK(wifi_radio_strongest(aps, 3) == 2, "the router, wherever the scan put it");
    CHECK(wifi_radio_strongest(aps, 2) == 0, "of the first two, the point");
    wifi_radio_ap_t equal[] = {POINT, with_rssi(ROUTER, -52)};
    CHECK(wifi_radio_strongest(equal, 2) == 0, "the first of equals");
}

static void auth_fits(void) {
    CHECK(wifi_radio_auth_fits(OPEN, false) && !wifi_radio_auth_fits(OPEN, true), "open: without a password");
    static const uint8_t personal[] = {WEP, WPA_PSK, WPA2_PSK, WPA_WPA2_PSK, WPA3_PSK, WPA2_WPA3_PSK, WAPI_PSK};
    for (size_t i = 0; i < sizeof(personal); i++) {
        CHECK(wifi_radio_auth_fits(personal[i], true) && !wifi_radio_auth_fits(personal[i], false),
              "mode %u: with a password", personal[i]);
    }
    static const uint8_t other[] = {WPA2_ENTERPRISE, OWE,      WPA3_ENT_192, 11, 12, DPP, WPA3_ENTERPRISE,
                                    WPA2_WPA3_ENTERPRISE, WPA_ENTERPRISE, 17, 255};
    for (size_t i = 0; i < sizeof(other); i++) {
        CHECK(!wifi_radio_auth_fits(other[i], true) && !wifi_radio_auth_fits(other[i], false),
              "mode %u: neither", other[i]);
    }
}

static void failed(void) {
    wifi_radio_failed_t failed = {0};
    int64_t t = 10 * S;
    CHECK(!wifi_radio_failed_lately(&failed, ROUTER.bssid, t), "none yet");
    wifi_radio_failed_add(&failed, ROUTER.bssid, t);
    CHECK(wifi_radio_failed_lately(&failed, ROUTER.bssid, t), "failed now");
    CHECK(wifi_radio_failed_lately(&failed, ROUTER.bssid, t + WIFI_RADIO_FAILED_US - 1), "for half an hour");
    CHECK(!wifi_radio_failed_lately(&failed, ROUTER.bssid, t + WIFI_RADIO_FAILED_US), "not after");
    CHECK(!wifi_radio_failed_lately(&failed, POINT.bssid, t), "only that one");

    // Failing again starts its half hour over, in its own place.
    wifi_radio_failed_add(&failed, POINT.bssid, t + S);
    wifi_radio_failed_add(&failed, ROUTER.bssid, t + 20 * 60 * S);
    CHECK(wifi_radio_failed_lately(&failed, ROUTER.bssid, t + WIFI_RADIO_FAILED_US), "half an hour from the second");
    CHECK(failed.at[0] == t + 20 * 60 * S && failed.at[1] == t + S && failed.at[2] == 0, "in its own place");

    // Four at most: a fifth takes the oldest's place.
    wifi_radio_failed_t full = {0};
    wifi_radio_ap_t five[5];
    for (int i = 0; i < 5; i++) {
        five[i] = FAR;
        five[i].bssid[5] = (uint8_t)(0x10 + i);
        wifi_radio_failed_add(&full, five[i].bssid, t + i * S);
    }
    CHECK(!wifi_radio_failed_lately(&full, five[0].bssid, t + 5 * S), "the oldest gave way");
    for (int i = 1; i < 5; i++) {
        CHECK(wifi_radio_failed_lately(&full, five[i].bssid, t + 5 * S), "the other four stay: %d", i);
    }
}

static void usable(void) {
    wifi_radio_failed_t failed = {0};
    wifi_radio_failed_add(&failed, ROUTER.bssid, 10 * S);
    const wifi_radio_ap_t heard[] = {CAFE, NEIGHBOUR, OFFICE, ROUTER, POINT};
    wifi_radio_ap_t aps[5];

    // With a password: the WPA2 ones that haven't failed, in their order,
    // then the rest, in theirs.
    memcpy(aps, heard, sizeof(aps));
    CHECK(wifi_radio_usable(aps, 5, 1, &failed, 20 * S) == 2, "two");
    CHECK(same(&aps[0], &NEIGHBOUR) && same(&aps[1], &POINT), "the neighbour's and the point");
    CHECK(same(&aps[2], &CAFE) && same(&aps[3], &OFFICE) && same(&aps[4], &ROUTER), "the rest after them");
    // Without one: the open one.
    memcpy(aps, heard, sizeof(aps));
    CHECK(wifi_radio_usable(aps, 5, 0, &failed, 20 * S) == 1 && same(&aps[0], &CAFE), "the café's");
    // Not known (a probe before the join): either, never the office's.
    memcpy(aps, heard, sizeof(aps));
    CHECK(wifi_radio_usable(aps, 5, -1, &failed, 20 * S) == 3, "three");
    CHECK(same(&aps[0], &CAFE) && same(&aps[1], &NEIGHBOUR) && same(&aps[2], &POINT), "the café's first");
    // Half an hour on, the router is back.
    memcpy(aps, heard, sizeof(aps));
    CHECK(wifi_radio_usable(aps, 5, 1, &failed, 10 * S + WIFI_RADIO_FAILED_US) == 3 && same(&aps[1], &ROUTER),
          "the router again");
    CHECK(wifi_radio_usable(aps, 0, 1, &failed, 20 * S) == 0, "none of none");

    // A join every minute for two hours, the neighbour's louder than the
    // router, and as secure: tried once each half hour, the router the rest
    // of the time. Without the memory it would be tried every time.
    wifi_radio_failed_t lately = {0};
    int tries = 0;
    for (int64_t t = S; t < 2 * 3600 * S; t += 60 * S) {
        const wifi_radio_ap_t mesh[] = {NEIGHBOUR, ROUTER, POINT, FAR};
        memcpy(aps, mesh, sizeof(mesh));
        int best = wifi_radio_strongest(aps, wifi_radio_usable(aps, 4, 1, &lately, t));
        CHECK(best >= 0, "something to join");
        if (same(&aps[best], &NEIGHBOUR)) {
            tries++;
            wifi_radio_failed_add(&lately, NEIGHBOUR.bssid, t);
        } else {
            CHECK(same(&aps[best], &ROUTER), "the router");
        }
    }
    CHECK(tries == 4, "the neighbour's tried %d times", tries);

    // A roam from the far one: never to one it can't join.
    memcpy(aps, heard, sizeof(aps));
    wifi_radio_failed_add(&failed, NEIGHBOUR.bssid, 20 * S);
    int n = wifi_radio_usable(aps, 5, 1, &failed, 30 * S);
    CHECK(n == 1 && wifi_radio_roam_pick(aps, n, FAR.bssid, -80) == 0 && same(&aps[0], &POINT), "to the point");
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

    // A reading at the floor or above starts the minute over, but not the
    // waits: a signal that hovers about the floor looks no more often than a
    // weak one.
    int64_t u = look + 10 * 60 * S;
    CHECK(!wifi_radio_roam_due(&roam, on, -72, u), "weak");
    CHECK(!wifi_radio_roam_due(&roam, on, -60, u + 30 * S), "one strong reading");
    CHECK(roam.low_since == 0 && roam.wait == WIFI_RADIO_ROAM_MAX_US, "starts the minute over, not the waits");
    CHECK(!wifi_radio_roam_due(&roam, on, -72, u + 35 * S), "weak again");
    CHECK(roam.low_since == u + 35 * S && roam.good_since == 0, "a new minute");
    CHECK(!wifi_radio_roam_due(&roam, on, -72, look + WIFI_RADIO_ROAM_MAX_US - 1), "an hour from the last look");
    CHECK(wifi_radio_roam_due(&roam, on, -72, look + WIFI_RADIO_ROAM_MAX_US), "an hour on");
    look += WIFI_RADIO_ROAM_MAX_US;
    wifi_radio_roam_looked(&roam, look);

    // Between the floor and -65 dBm, however long: no look, and the waits go
    // on.
    int64_t m = look + S;
    for (int64_t when = m; when <= m + 2 * WIFI_RADIO_ROAM_GOOD_US; when += 5 * S) {
        CHECK(!wifi_radio_roam_due(&roam, on, -66, when), "-66 at %lld s", (long long)((when - m) / S));
    }
    CHECK(roam.wait == WIFI_RADIO_ROAM_MAX_US && roam.good_since == 0, "the waits go on");

    // Ten minutes at -65 dBm or above start the waits over; a reading below
    // it on the way starts the ten minutes over.
    int64_t g = m + 2 * WIFI_RADIO_ROAM_GOOD_US + 5 * S;
    CHECK(!wifi_radio_roam_due(&roam, on, -65, g), "good");
    CHECK(roam.good_since == g, "good since now");
    CHECK(!wifi_radio_roam_due(&roam, on, -66, g + 9 * 60 * S), "just below it, at nine minutes");
    CHECK(roam.good_since == 0 && roam.wait == WIFI_RADIO_ROAM_MAX_US, "the ten minutes start over");
    int64_t h = g + 9 * 60 * S + 5 * S;
    CHECK(!wifi_radio_roam_due(&roam, on, -60, h), "good again");
    CHECK(!wifi_radio_roam_due(&roam, on, -60, h + WIFI_RADIO_ROAM_GOOD_US - 1), "not quite ten minutes");
    CHECK(roam.wait == WIFI_RADIO_ROAM_MAX_US, "the waits go on");
    CHECK(!wifi_radio_roam_due(&roam, on, -60, h + WIFI_RADIO_ROAM_GOOD_US), "ten minutes");
    CHECK(roam.wait == 0, "the waits start over");

    // Weak again: a minute below the floor looks, five minutes or more since
    // the last look, and the waits double from five minutes again.
    int64_t w = h + WIFI_RADIO_ROAM_GOOD_US + 5 * S;
    CHECK(!wifi_radio_roam_due(&roam, on, -72, w), "weak again");
    CHECK(!wifi_radio_roam_due(&roam, on, -72, w + 59 * S), "59 s since it went weak");
    CHECK(wifi_radio_roam_due(&roam, on, -72, w + 60 * S), "a minute since, and long since the last look");
    look = w + 60 * S;
    wifi_radio_roam_looked(&roam, look);
    CHECK(!wifi_radio_roam_due(&roam, on, -72, look + WIFI_RADIO_ROAM_EVERY_US - 1), "five minutes again");
    CHECK(wifi_radio_roam_due(&roam, on, -72, look + WIFI_RADIO_ROAM_EVERY_US), "five minutes on");
    look += WIFI_RADIO_ROAM_EVERY_US;
    wifi_radio_roam_looked(&roam, look);
    CHECK(roam.wait == 2 * WIFI_RADIO_ROAM_EVERY_US, "then ten");

    // On another access point (a move), the minute and the waits start over,
    // but the next look is still five minutes from the last.
    CHECK(!wifi_radio_roam_due(&roam, ROUTER.bssid, -78, look + S), "moved, and weak there too");
    CHECK(roam.wait == 0 && roam.low_since == look + S && memcmp(roam.bssid, ROUTER.bssid, 6) == 0,
          "the minute and the waits start over");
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

    // Off Wi-Fi or on another access point in the middle of ten good
    // minutes, they start over at the join.
    wifi_radio_roam_t gap = {.wait = WIFI_RADIO_ROAM_MAX_US};
    memcpy(gap.bssid, ROUTER.bssid, sizeof(gap.bssid));
    CHECK(!wifi_radio_roam_due(&gap, ROUTER.bssid, -60, 10 * S), "good");
    wifi_radio_roam_away(&gap);
    CHECK(gap.good_since == 0, "away: the good minutes go");
    int64_t back = 10 * S + WIFI_RADIO_ROAM_GOOD_US;
    CHECK(!wifi_radio_roam_due(&gap, ROUTER.bssid, -60, back), "joined again, good");
    CHECK(gap.good_since == back && gap.wait == WIFI_RADIO_ROAM_MAX_US, "ten minutes from the join");
    CHECK(!wifi_radio_roam_due(&gap, ROUTER.bssid, -60, back + WIFI_RADIO_ROAM_GOOD_US), "ten minutes on");
    CHECK(gap.wait == 0, "the waits start over");
    CHECK(!wifi_radio_roam_due(&gap, POINT.bssid, -60, back + WIFI_RADIO_ROAM_GOOD_US + 5 * S), "moved, good there");
    CHECK(gap.good_since == back + WIFI_RADIO_ROAM_GOOD_US + 5 * S, "good since the move");

    // A move (a look) just before leaving still holds off the next one.
    wifi_radio_roam_t moved = {0};
    wifi_radio_roam_due(&moved, POINT.bssid, -80, 40 * S);
    wifi_radio_roam_looked(&moved, 100 * S);
    CHECK(!wifi_radio_roam_due(&moved, ROUTER.bssid, -80, 101 * S), "weak after the move");
    CHECK(!wifi_radio_roam_due(&moved, ROUTER.bssid, -80, 100 * S + WIFI_RADIO_ROAM_EVERY_US - 1),
          "within five minutes of the last look");
    CHECK(wifi_radio_roam_due(&moved, ROUTER.bssid, -80, 100 * S + WIFI_RADIO_ROAM_EVERY_US), "five minutes on");
}

// A day of the heartbeat's readings, every 5 s, each look staying where it
// is: how many looks.
#define DAY (24LL * 3600 * S)
#define BEAT (5 * S)

static int day_of_looks(int8_t (*signal)(int64_t t)) {
    wifi_radio_roam_t roam = {0};
    int looks = 0;
    for (int64_t t = BEAT; t < DAY; t += BEAT) {
        if (wifi_radio_roam_due(&roam, POINT.bssid, signal(t), t)) {
            wifi_radio_roam_looked(&roam, t);
            looks++;
        }
    }
    return looks;
}

// A signal about s_mean dBm, give or take s_sd (twelve uniform draws, close
// to normal), from a fixed sequence.
static int s_mean;
static int s_sd;
static uint32_t s_draw;

static int8_t hovering(int64_t t) {
    (void)t;
    int64_t sum = 0;
    for (int i = 0; i < 12; i++) {
        s_draw ^= s_draw << 13;
        s_draw ^= s_draw >> 17;
        s_draw ^= s_draw << 5;
        sum += s_draw >> 16;
    }
    int64_t scaled = (int64_t)s_mean * 65536 + (int64_t)s_sd * (sum - 6 * 65536);
    int64_t dbm = (scaled + (scaled < 0 ? -32768 : 32768)) / 65536;
    return (int8_t)(dbm > 0 ? 0 : dbm < -100 ? -100 : dbm);
}

static int8_t weak(int64_t t) {
    (void)t;
    return -80;
}

// Two hours at -78 dBm, then s_good_min minutes at -58, over and over.
static int s_good_min;

static int8_t evenings(int64_t t) {
    int64_t cycle = (120 + s_good_min) * 60 * S;
    return t % cycle < 120 * 60 * S ? -78 : -58;
}

static void roam_day(void) {
    // Weak all day: a look at a minute, then 5, 10, 20 and 40 minutes
    // apart, then hourly.
    int steady = day_of_looks(weak);
    CHECK(steady == 27, "weak all day: %d looks", steady);

    // A signal hovering about the floor, at it or above now and then (at -65
    // or better, for a reading or two): no more looks than weak all day. A
    // single reading at the floor used to start the waits over: up to a look
    // every five minutes, 288 a day.
    static const int hover[][2] = {{-71, 1}, {-72, 1}, {-72, 2}, {-72, 3}, {-74, 2}, {-74, 3},
                                   {-74, 4}, {-76, 3}, {-76, 4}, {-80, 4}, {-80, 6}};
    printf("looks a day: weak %d", steady);
    for (size_t i = 0; i < sizeof(hover) / sizeof(hover[0]); i++) {
        for (uint32_t seed = 1; seed <= 3; seed++) {
            s_mean = hover[i][0];
            s_sd = hover[i][1];
            s_draw = seed * 2654435761u;
            int looks = day_of_looks(hovering);
            CHECK(looks <= steady, "%d dBm give or take %d (seed %u): %d looks", s_mean, s_sd, seed, looks);
            if (seed == 1) printf(", %d sd %d: %d", s_mean, s_sd, looks);
        }
    }
    s_mean = -76;
    s_sd = 3;
    s_draw = 2654435761u;
    CHECK(day_of_looks(hovering) >= 24, "still looks from an access point heard faintly");
    s_mean = -67;
    s_sd = 1;
    CHECK(day_of_looks(hovering) == 0, "never a minute below the floor: no look");

    // Back at -58 for 15 minutes every two hours: each time, the waits start
    // over, five looks in each two hours (at 1, 6, 16, 36 and 76 minutes).
    // For nine minutes, never ten: they go on as if weak all day.
    s_good_min = 15;
    int evening = day_of_looks(evenings);
    CHECK(evening == 55, "15 good minutes every two hours: %d looks", evening);
    s_good_min = 9;
    int short_good = day_of_looks(evenings);
    CHECK(short_good <= steady, "9 good minutes every two hours: %d looks", short_good);
    printf(", 15 good minutes every 2 h: %d, 9: %d\n", evening, short_good);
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
    wifi_radio_ap_t longest = {{0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, -128, 255, 255};
    w = wifi_radio_json(out, sizeof(out), -1, &longest);
    CHECK(w < (int)sizeof(out), "longest is %d bytes", w);
    CHECK(strstr(out, "\"rssi\":-128,\"channel\":255,\"bssid\":\"ff:ff:ff:ff:ff:ff\"") != NULL, "%s", out);
}

// SipHash's own test key: 00 01 .. 0f.
static const uint8_t KEY[WIFI_RADIO_TAG_KEY_LEN] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                                   0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};

static void tags(void) {
    // SipHash-2-4's reference vector for the message 00 01 .. 05 under that
    // key ends in e3ce (vectors_sip64[6]: ce e3 fe 58 6e 46 c9 cb).
    char a[WIFI_RADIO_TAG_LEN];
    const uint8_t counting[6] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05};
    CHECK(wifi_radio_tag(a, KEY, counting) == a && strcmp(a, "#e3ce") == 0, "the reference vector: %s", a);

    // The same each time under one key; another access point's differs, and
    // under another boot's key so does the same one's.
    char b[WIFI_RADIO_TAG_LEN];
    wifi_radio_tag(a, KEY, ROUTER.bssid);
    CHECK(strlen(a) == 5 && a[0] == '#' && strspn(a + 1, "0123456789abcdef") == 4, "%s", a);
    CHECK(strcmp(wifi_radio_tag(b, KEY, ROUTER.bssid), a) == 0, "the same tag each time");
    CHECK(strcmp(wifi_radio_tag(b, KEY, POINT.bssid), a) != 0, "the point's isn't the router's: %s", b);
    uint8_t next_boot[WIFI_RADIO_TAG_KEY_LEN];
    memcpy(next_boot, KEY, sizeof(next_boot));
    next_boot[15] ^= 0x80;
    CHECK(strcmp(wifi_radio_tag(b, next_boot, ROUTER.bssid), a) != 0, "another key, another tag: %s", b);
}

static void aps_text(void) {
    char out[200];
    char want[200];
    char t[3][WIFI_RADIO_TAG_LEN];
    wifi_radio_ap_t aps[] = {ROUTER, POINT, FAR};
    wifi_radio_aps_text(out, sizeof(out), aps, 3, KEY);
    snprintf(want, sizeof(want), "%s ch6 -47, %s ch6 -52, %s ch11 -80", wifi_radio_tag(t[0], KEY, ROUTER.bssid),
             wifi_radio_tag(t[1], KEY, POINT.bssid), wifi_radio_tag(t[2], KEY, FAR.bssid));
    CHECK(strcmp(out, want) == 0, "%s", out);
    CHECK(strchr(out, ':') == NULL, "no BSSID, whole or part: %s", out);
    CHECK(wifi_radio_aps_text(out, sizeof(out), aps, 0, KEY) == out && out[0] == '\0', "none");

    // As many as fit, whole.
    char small[20];
    wifi_radio_aps_text(small, sizeof(small), aps, 3, KEY);
    snprintf(want, sizeof(want), "%s ch6 -47", t[0]);
    CHECK(strcmp(small, want) == 0, "%s", small);
    char tiny[8];
    wifi_radio_aps_text(tiny, sizeof(tiny), aps, 3, KEY);
    CHECK(tiny[0] == '\0', "none fits: %s", tiny);
    wifi_radio_ap_t many[8];
    for (int i = 0; i < 8; i++) many[i] = with_rssi(FAR, -128);
    wifi_radio_aps_text(out, sizeof(out), many, 8, KEY);
    CHECK(strlen(out) < sizeof(out), "eight weak ones fit or stop short");
}

static int hex_bytes(const char *hex, uint8_t *out, size_t len) {
    if (strlen(hex) != 2 * len) return -1;
    for (size_t i = 0; i < len; i++) {
        unsigned byte;
        if (sscanf(hex + 2 * i, "%2x", &byte) != 1) return -1;
        out[i] = (uint8_t)byte;
    }
    return 0;
}

// "tags KEY BSSID...", in hex: each BSSID's tag under KEY, a line each, for
// tests/test_wifi_radio.py to check against its own SipHash.
static int print_tags(int argc, char **argv) {
    uint8_t key[WIFI_RADIO_TAG_KEY_LEN];
    if (argc < 1 || hex_bytes(argv[0], key, sizeof(key)) != 0) return 2;
    for (int i = 1; i < argc; i++) {
        uint8_t bssid[6];
        char tag[WIFI_RADIO_TAG_LEN];
        if (hex_bytes(argv[i], bssid, sizeof(bssid)) != 0) return 2;
        puts(wifi_radio_tag(tag, key, bssid));
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "tags") == 0) return print_tags(argc - 2, argv + 2);
    strongest();
    auth_fits();
    failed();
    usable();
    roam_due();
    roam_day();
    roam_pick();
    json();
    tags();
    aps_text();
    puts("wifi_radio ok");
    return 0;
}
