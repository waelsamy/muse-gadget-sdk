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

#include "wifi_radio.h"

#include <stdio.h>
#include <string.h>

#define BSSID_FMT "%02x:%02x:%02x:%02x:%02x:%02x"
#define BSSID_ARGS(b) (b)[0], (b)[1], (b)[2], (b)[3], (b)[4], (b)[5]

int wifi_radio_strongest(const wifi_radio_ap_t *aps, int n) {
    int best = -1;
    for (int i = 0; i < n; i++) {
        if (best < 0 || aps[i].rssi > aps[best].rssi) best = i;
    }
    return best;
}

void wifi_radio_failed_add(wifi_radio_failed_t *failed, const uint8_t bssid[6], int64_t now) {
    int slot = 0;
    for (int i = 0; i < WIFI_RADIO_FAILED_MAX; i++) {
        if (failed->at[i] && memcmp(failed->bssid[i], bssid, sizeof(failed->bssid[i])) == 0) {
            slot = i;
            break;
        }
        if (failed->at[i] < failed->at[slot]) slot = i;
    }
    memcpy(failed->bssid[slot], bssid, sizeof(failed->bssid[slot]));
    failed->at[slot] = now;
}

bool wifi_radio_failed_lately(const wifi_radio_failed_t *failed, const uint8_t bssid[6], int64_t now) {
    for (int i = 0; i < WIFI_RADIO_FAILED_MAX; i++) {
        if (failed->at[i] && now - failed->at[i] < WIFI_RADIO_FAILED_US
            && memcmp(failed->bssid[i], bssid, sizeof(failed->bssid[i])) == 0) {
            return true;
        }
    }
    return false;
}

bool wifi_radio_auth_fits(uint8_t authmode, bool password) {
    switch (authmode) {
        case 0:     // open
            return !password;
        case 1:     // WEP
        case 2:     // WPA
        case 3:     // WPA2
        case 4:     // WPA/WPA2
        case 6:     // WPA3
        case 7:     // WPA2/WPA3
        case 8:     // WAPI
            return password;
        default:    // enterprise, OWE, DPP
            return false;
    }
}

int wifi_radio_usable(wifi_radio_ap_t *aps, int n, int password, const wifi_radio_failed_t *failed, int64_t now) {
    int usable = 0;
    for (int i = 0; i < n; i++) {
        bool fits = password < 0 ? wifi_radio_auth_fits(aps[i].authmode, false)
                                       || wifi_radio_auth_fits(aps[i].authmode, true)
                                 : wifi_radio_auth_fits(aps[i].authmode, password != 0);
        if (!fits || wifi_radio_failed_lately(failed, aps[i].bssid, now)) continue;
        wifi_radio_ap_t ap = aps[i];
        memmove(&aps[usable + 1], &aps[usable], (size_t)(i - usable) * sizeof(*aps));
        aps[usable++] = ap;
    }
    return usable;
}

bool wifi_radio_roam_due(wifi_radio_roam_t *roam, const uint8_t bssid[6], int8_t rssi, int64_t now) {
    if (memcmp(roam->bssid, bssid, sizeof(roam->bssid)) != 0) {
        memcpy(roam->bssid, bssid, sizeof(roam->bssid));
        roam->low_since = 0;
        roam->good_since = 0;
        roam->wait = 0;
    }
    if (rssi >= WIFI_RADIO_ROAM_GOOD_DBM) {
        if (!roam->good_since) roam->good_since = now;
        if (now - roam->good_since >= WIFI_RADIO_ROAM_GOOD_US) roam->wait = 0;
    } else {
        roam->good_since = 0;
    }
    if (rssi >= WIFI_RADIO_ROAM_FLOOR_DBM) {
        roam->low_since = 0;
        return false;
    }
    if (!roam->low_since) roam->low_since = now;
    if (now - roam->low_since < WIFI_RADIO_ROAM_LOW_US) return false;
    int64_t wait = roam->wait ? roam->wait : WIFI_RADIO_ROAM_EVERY_US;
    return !roam->looked || now - roam->looked >= wait;
}

void wifi_radio_roam_looked(wifi_radio_roam_t *roam, int64_t now) {
    roam->looked = now;
    if (!roam->wait) {
        roam->wait = WIFI_RADIO_ROAM_EVERY_US;
    } else {
        roam->wait = roam->wait >= WIFI_RADIO_ROAM_MAX_US / 2 ? WIFI_RADIO_ROAM_MAX_US : roam->wait * 2;
    }
}

void wifi_radio_roam_away(wifi_radio_roam_t *roam) {
    roam->low_since = 0;
    roam->good_since = 0;
}

int wifi_radio_roam_pick(const wifi_radio_ap_t *aps, int n, const uint8_t joined[6], int8_t rssi) {
    int own = rssi;
    for (int i = 0; i < n; i++) {
        if (memcmp(aps[i].bssid, joined, sizeof(aps[i].bssid)) == 0 && aps[i].rssi > own) {
            own = aps[i].rssi;
        }
    }
    int best = -1;
    for (int i = 0; i < n; i++) {
        if (memcmp(aps[i].bssid, joined, sizeof(aps[i].bssid)) == 0
            || aps[i].rssi < own + WIFI_RADIO_ROAM_GAIN_DB) {
            continue;
        }
        if (best < 0 || aps[i].rssi > aps[best].rssi) best = i;
    }
    return best;
}

static const char *ps_name(int ps) {
    switch (ps) {
        case 0: return "none";
        case 1: return "min_modem";
        case 2: return "max_modem";
        default: return "unknown";
    }
}

int wifi_radio_json(char *out, size_t len, int ps, const wifi_radio_ap_t *joined) {
    char bssid[18] = "";
    if (joined) snprintf(bssid, sizeof(bssid), BSSID_FMT, BSSID_ARGS(joined->bssid));
    return snprintf(out, len, "{\"ps\":\"%s\",\"rssi\":%d,\"channel\":%u,\"bssid\":\"%s\"}",
                    ps_name(ps), joined ? joined->rssi : 0, joined ? (unsigned)joined->channel : 0u,
                    bssid);
}

#define ROTL(x, b) (((x) << (b)) | ((x) >> (64 - (b))))

static void sip_round(uint64_t v[4]) {
    v[0] += v[1];
    v[1] = ROTL(v[1], 13) ^ v[0];
    v[0] = ROTL(v[0], 32);
    v[2] += v[3];
    v[3] = ROTL(v[3], 16) ^ v[2];
    v[0] += v[3];
    v[3] = ROTL(v[3], 21) ^ v[0];
    v[2] += v[1];
    v[1] = ROTL(v[1], 17) ^ v[2];
    v[2] = ROTL(v[2], 32);
}

static uint64_t le64(const uint8_t *p) {
    uint64_t x = 0;
    for (int i = 7; i >= 0; i--) x = x << 8 | p[i];
    return x;
}

// SipHash-2-4 of a BSSID: six bytes, so one block, with the length.
static uint64_t siphash_bssid(const uint8_t key[WIFI_RADIO_TAG_KEY_LEN], const uint8_t bssid[6]) {
    uint64_t k0 = le64(key);
    uint64_t k1 = le64(key + 8);
    uint64_t v[4] = {0x736f6d6570736575ULL ^ k0, 0x646f72616e646f6dULL ^ k1,
                     0x6c7967656e657261ULL ^ k0, 0x7465646279746573ULL ^ k1};
    uint64_t m = 6ULL << 56;
    for (int i = 0; i < 6; i++) m |= (uint64_t)bssid[i] << (8 * i);
    v[3] ^= m;
    sip_round(v);
    sip_round(v);
    v[0] ^= m;
    v[2] ^= 0xff;
    for (int i = 0; i < 4; i++) sip_round(v);
    return v[0] ^ v[1] ^ v[2] ^ v[3];
}

const char *wifi_radio_tag(char out[WIFI_RADIO_TAG_LEN], const uint8_t key[WIFI_RADIO_TAG_KEY_LEN],
                           const uint8_t bssid[6]) {
    snprintf(out, WIFI_RADIO_TAG_LEN, "#%04x", (unsigned)(siphash_bssid(key, bssid) & 0xffff));
    return out;
}

const char *wifi_radio_aps_text(char *out, size_t len, const wifi_radio_ap_t *aps, int n,
                                const uint8_t key[WIFI_RADIO_TAG_KEY_LEN]) {
    size_t used = 0;
    if (len) out[0] = '\0';
    for (int i = 0; i < n; i++) {
        char tag[WIFI_RADIO_TAG_LEN];
        char one[32];
        int w = snprintf(one, sizeof(one), "%s%s ch%u %d", i ? ", " : "",
                         wifi_radio_tag(tag, key, aps[i].bssid), (unsigned)aps[i].channel, aps[i].rssi);
        if (w < 0 || used + (size_t)w >= len) break;
        memcpy(out + used, one, (size_t)w + 1);
        used += (size_t)w;
    }
    return out;
}
