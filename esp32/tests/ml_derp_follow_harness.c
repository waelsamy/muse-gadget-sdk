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

/*
 * The vendored MicroLink's priority peer and the home DERP region that follows it (Muse patches in
 * ml_coord.c) on the host: tests/test_muse_ts.py lifts muse_derp_follow_t out of microlink_internal.h, and
 * the MUSE_DERP_* timings, muse_peer_named() and muse_derp_follow() out of ml_coord.c, as they are
 * (ML_DERP_FOLLOW_SRC); with ML_DERP_FOLLOW_CJSON, muse_node_id() and muse_prio_changes() too, against
 * cJSON and the fields of microlink_t they read. The argument is the case.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ML_DERP_FOLLOW_CJSON
#include "cJSON.h"

typedef struct {
    volatile bool muse_prio_known;
    int64_t muse_prio_id;
    volatile uint16_t muse_prio_region;
} microlink_t;
#endif

#include ML_DERP_FOLLOW_SRC

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                                \
        }                                                                           \
    } while (0)

/* 0: a name is a peer's whole MagicDNS name or its first label, in any case, and nothing shorter, longer or
 * merely alike. */
static void names(void)
{
    const char *ha = "homeassistant.tail1234.ts.net";
    CHECK(muse_peer_named(ha, "homeassistant"));
    CHECK(muse_peer_named(ha, "HomeAssistant"));
    CHECK(muse_peer_named("HOMEASSISTANT.tail1234.ts.net", "homeassistant"));
    CHECK(muse_peer_named(ha, "homeassistant.tail1234.ts.net"));
    CHECK(muse_peer_named("homeassistant", "homeassistant"));             /* a name without a domain */
    CHECK(!muse_peer_named("tailscale-homeassistant.tail1234.ts.net", "homeassistant"));
    CHECK(!muse_peer_named(ha, "tailscale-homeassistant"));
    CHECK(!muse_peer_named(ha, "assistant"));
    CHECK(!muse_peer_named(ha, "home"));
    CHECK(!muse_peer_named(ha, "homeassistant.tail1234"));
    CHECK(!muse_peer_named(ha, "homeassistant.tail1234.ts.net.x"));
    CHECK(!muse_peer_named("homeassistant-2.tail1234.ts.net", "homeassistant"));
    CHECK(!muse_peer_named(ha, "homeassistant-2"));
    CHECK(!muse_peer_named("homeassistant", "homeassistant.tail1234.ts.net"));
    CHECK(!muse_peer_named("", "homeassistant"));
    CHECK(!muse_peer_named(ha, ""));
}

/* 1: the home follows the peer's region at once the first time; a move once the new region has held
 * MUSE_DERP_SETTLE_MS, and never sooner than MUSE_DERP_DWELL_MS after the last change; a peer gone from the
 * netmap (0) is followed MUSE_DERP_FORGET_MS on, and none (not named) at once. */
static void follow(void)
{
    muse_derp_follow_t f = { 0 };
    uint64_t t = 1000000;
    CHECK(muse_derp_follow(&f, 0, true, t) == 0);          /* not in the netmap yet */
    CHECK(muse_derp_follow(&f, 3, true, t) == 3);          /* seen: at once */
    CHECK(muse_derp_follow(&f, 3, true, t + 1000) == 3);

    /* It moves: the home waits for the region to hold, and for a minute since the last change. */
    CHECK(muse_derp_follow(&f, 23, true, t + 5000) == 3);
    CHECK(muse_derp_follow(&f, 23, true, t + 5000 + MUSE_DERP_SETTLE_MS - 1) == 3);
    CHECK(muse_derp_follow(&f, 23, true, t + 5000 + MUSE_DERP_SETTLE_MS) == 3);   /* held, but the dwell */
    CHECK(muse_derp_follow(&f, 23, true, t + MUSE_DERP_DWELL_MS - 1) == 3);
    CHECK(muse_derp_follow(&f, 23, true, t + MUSE_DERP_DWELL_MS) == 23);
    t += MUSE_DERP_DWELL_MS;

    /* A flap back and forth inside the settling time changes nothing. */
    CHECK(muse_derp_follow(&f, 3, true, t + MUSE_DERP_DWELL_MS) == 23);
    CHECK(muse_derp_follow(&f, 23, true, t + MUSE_DERP_DWELL_MS + 2000) == 23);
    CHECK(muse_derp_follow(&f, 3, true, t + MUSE_DERP_DWELL_MS + 4000) == 23);
    CHECK(muse_derp_follow(&f, 3, true, t + MUSE_DERP_DWELL_MS + 4000 + MUSE_DERP_SETTLE_MS - 1) == 23);
    CHECK(muse_derp_follow(&f, 3, true, t + MUSE_DERP_DWELL_MS + 4000 + MUSE_DERP_SETTLE_MS) == 3);
    t += MUSE_DERP_DWELL_MS + 4000 + MUSE_DERP_SETTLE_MS;

    /* Gone from the netmap, or in a region that can't be the home: kept a while, then let go. */
    CHECK(muse_derp_follow(&f, 0, true, t + MUSE_DERP_DWELL_MS) == 3);
    t += MUSE_DERP_DWELL_MS;
    CHECK(muse_derp_follow(&f, 0, true, t + MUSE_DERP_FORGET_MS - 1) == 3);
    CHECK(muse_derp_follow(&f, 3, true, t + MUSE_DERP_FORGET_MS - 1) == 3);      /* back in time */
    CHECK(muse_derp_follow(&f, 0, true, t + MUSE_DERP_FORGET_MS) == 3);          /* gone again: a new wait */
    t += MUSE_DERP_FORGET_MS;
    CHECK(muse_derp_follow(&f, 0, true, t + MUSE_DERP_FORGET_MS - 1) == 3);
    CHECK(muse_derp_follow(&f, 0, true, t + MUSE_DERP_FORGET_MS) == 0);
    t += MUSE_DERP_FORGET_MS;

    /* Back in the netmap: followed at once, past the dwell. */
    CHECK(muse_derp_follow(&f, 23, true, t + 1000) == 0);
    CHECK(muse_derp_follow(&f, 23, true, t + MUSE_DERP_DWELL_MS) == 23);
    t += MUSE_DERP_DWELL_MS;

    /* No priority peer any more: MicroLink's own home, as soon as the dwell allows. */
    CHECK(muse_derp_follow(&f, 0, false, t + MUSE_DERP_DWELL_MS) == 0);

    /* A fresh state follows at once whatever the clock says. */
    muse_derp_follow_t g = { 0 };
    CHECK(muse_derp_follow(&g, 5, true, 1) == 5);
}

#ifdef ML_DERP_FOLLOW_CJSON
static void apply(microlink_t *ml, const char *json)
{
    cJSON *root = cJSON_Parse(json);
    CHECK(root);
    muse_prio_changes(ml, root);
    cJSON_Delete(root);
}

/* 2: a long poll's deltas, as Tailscale sends them (tailcfg's MapResponse): PeersChangedPatch, a list of
 * PeerChange with the node's NodeID, moves the priority peer to its DERPRegion; PeersRemoved, a list of
 * NodeIDs, takes it out of the netmap. Another node, another shape, or a region that can't be one changes
 * nothing. */
static void deltas(void)
{
    microlink_t ml = { .muse_prio_known = true, .muse_prio_id = 4507393386537573, .muse_prio_region = 3 };
    apply(&ml, "{\"PeersChangedPatch\":[{\"NodeID\":4507393386537573,\"DERPRegion\":23,\"Online\":true}]}");
    CHECK(ml.muse_prio_known && ml.muse_prio_region == 23);
    apply(&ml, "{\"PeersChangedPatch\":[{\"NodeID\":4507393386537574,\"DERPRegion\":3},"
               "{\"NodeID\":4507393386537573,\"Endpoints\":[\"192.0.2.1:41641\"]}]}");
    CHECK(ml.muse_prio_region == 23);
    const char *bad[] = {
        "{\"PeersChangedPatch\":[{\"NodeID\":4507393386537573,\"DERPRegion\":0}]}",
        "{\"PeersChangedPatch\":[{\"NodeID\":4507393386537573,\"DERPRegion\":-3}]}",
        "{\"PeersChangedPatch\":[{\"NodeID\":4507393386537573,\"DERPRegion\":70000}]}",
        "{\"PeersChangedPatch\":[{\"NodeID\":4507393386537573,\"DERPRegion\":\"3\"}]}",
        "{\"PeersChangedPatch\":[{\"NodeID\":\"4507393386537573\",\"DERPRegion\":3}]}",
        "{\"PeersChangedPatch\":[{\"NodeID\":1e300,\"DERPRegion\":3}]}",
        "{\"PeersChangedPatch\":{\"nodekey:00\":{\"NodeID\":4507393386537573,\"DERPRegion\":3}}}",
        "{\"PeersChangedPatch\":[3,null,\"x\"]}",
        "{\"PeersRemoved\":[\"nodekey:00\",4507393386537574,-4507393386537573,null]}",
        "{\"PeersRemoved\":{\"4507393386537573\":true}}",
        "{\"PeersRemoved\":4507393386537573}",
        "{}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        apply(&ml, bad[i]);
        CHECK(ml.muse_prio_known && ml.muse_prio_region == 23);
    }
    apply(&ml, "{\"PeersRemoved\":[12,4507393386537573]}");
    CHECK(!ml.muse_prio_known);
    apply(&ml, "{\"PeersChangedPatch\":[{\"NodeID\":4507393386537573,\"DERPRegion\":3}]}");
    CHECK(!ml.muse_prio_known && ml.muse_prio_region == 23);   /* not in the netmap: nothing to move */

    /* A peer the netmap gave no node ID is never taken for one in a delta. */
    microlink_t none = { .muse_prio_known = true, .muse_prio_id = 0, .muse_prio_region = 3 };
    apply(&none, "{\"PeersChangedPatch\":[{\"NodeID\":0,\"DERPRegion\":23}],\"PeersRemoved\":[0]}");
    CHECK(none.muse_prio_known && none.muse_prio_region == 3);

    const double ids[] = { 4507393386537573.0, 1, 0, 0.5, -7, 1e300, -1e300 };
    const int64_t want[] = { 4507393386537573, 1, 0, 0, 0, 0, 0 };   /* what isn't a node ID is none */
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        cJSON *id = cJSON_CreateNumber(ids[i]);
        CHECK(muse_node_id(id) == want[i]);
        cJSON_Delete(id);
    }
    CHECK(muse_node_id(NULL) == 0);
}
#endif

int main(int argc, char **argv)
{
    switch (argc > 1 ? atoi(argv[1]) : -1) {
    case 0: names(); break;
    case 1: follow(); break;
#ifdef ML_DERP_FOLLOW_CJSON
    case 2: deltas(); break;
#endif
    default: return 2;
    }
    return 0;
}
