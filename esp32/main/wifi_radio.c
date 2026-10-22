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

const char *wifi_radio_aps_text(char *out, size_t len, const wifi_radio_ap_t *aps, int n) {
    size_t used = 0;
    if (len) out[0] = '\0';
    for (int i = 0; i < n; i++) {
        char one[40];
        int w = snprintf(one, sizeof(one), "%s" WIFI_RADIO_LOG_BSSID " ch%u %d", i ? ", " : "",
                         WIFI_RADIO_LOG_BSSID_ARGS(aps[i].bssid), (unsigned)aps[i].channel, aps[i].rssi);
        if (w < 0 || used + (size_t)w >= len) break;
        memcpy(out + used, one, (size_t)w + 1);
        used += (size_t)w;
    }
    return out;
}
