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
 * components/muse_home/port/ha_port.c's Tailscale hook on the host: its tailnet_kick() and the flag it
 * keeps, which tests/test_muse_ts.py lifts out of ha_port.c as they are (HA_TAILNET_SRC), against Home
 * Assistant's own statuses (src/ha.h) and fakes for ha_status(), ha_kick() and muse_ts_ha_url(). One case
 * per test: ha_tailnet_harness CASE.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ha.h"

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                                \
        }                                                                           \
    } while (0)

static ha_status_t status;
static int kicks;
static bool url;   /* muse_ts_ha_url()'s answer: the tunnel to Home Assistant is there */

ha_status_t ha_status(void)
{
    return status;
}

void ha_kick(void)
{
    kicks++;
}

bool muse_ts_ha_url(char *out, size_t len);
bool muse_ts_ha_url(char *out, size_t len)
{
    if (url) {
        snprintf(out, len, "http://100.101.102.103:8123");
    }
    return url;
}

#include HA_TAILNET_SRC   /* static bool s_tailnet_kick; static void tailnet_kick(void) { ... } */

/* What the Home Assistant task does: on EV_TAILNET, and on every pass of its loop (ha_port.c). */
static void event(void)
{
    s_tailnet_kick = true;
    tailnet_kick();
}

static void tick(void)
{
    tailnet_kick();
}

static void reset(ha_status_t st, bool there)
{
    s_tailnet_kick = false;
    kicks = 0;
    status = st;
    url = there;
}

/* 0: Tailscale's way appears or goes, whatever Home Assistant's link is doing: only an offline link with
 * the way there is kicked, at once and once; an attempt under way is waited for; nothing else, ever. */
static void each_status(void)
{
    for (int st = HA_OFF; st <= HA_TOO_LARGE; st++) {
        for (int there = 0; there < 2; there++) {
            reset((ha_status_t)st, there);
            event();
            bool waiting = st == HA_CONNECTING || st == HA_AUTH;
            int want = st == HA_OFFLINE && there ? 1 : 0;
            if (kicks != want || s_tailnet_kick != waiting) {
                fprintf(stderr, "status %d, way %s: %d kicks, %s\n", st, there ? "there" : "gone", kicks,
                        s_tailnet_kick ? "waiting" : "done");
                exit(1);
            }
            status = HA_OFFLINE;   /* later, offline anyway (its backoff): no kick unless it waited */
            for (int i = 0; i < 5; i++) {
                tick();
            }
            CHECK(kicks == want + (waiting && there ? 1 : 0));
            CHECK(!s_tailnet_kick);
        }
    }
}

/* 1: an attempt under way: waited out, then kicked only if it ended offline with the way still there. */
static void attempt_under_way(void)
{
    static const ha_status_t ends[] = { HA_ONLINE, HA_SYNCING, HA_STARTING, HA_AUTH_FAILED, HA_OFF, HA_TOO_LARGE };
    for (size_t i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
        reset(HA_CONNECTING, true);
        event();
        status = HA_AUTH;
        tick();
        CHECK(kicks == 0 && s_tailnet_kick);
        status = ends[i];   /* never a kick from AUTH_FAILED: a rejected token isn't tried again */
        tick();
        CHECK(kicks == 0 && !s_tailnet_kick);
    }
    reset(HA_CONNECTING, true);
    event();
    url = false;            /* the way went before the attempt ended offline */
    status = HA_OFFLINE;
    tick();
    CHECK(kicks == 0 && !s_tailnet_kick);
    reset(HA_AUTH, true);
    event();
    status = HA_OFFLINE;
    tick();
    tick();
    CHECK(kicks == 1);
}

/* 2: the way going away leaves an offline link's backoff alone, and a way that comes back without an
 * event (it never does: every change is one) isn't acted on. */
static void way_gone(void)
{
    reset(HA_OFFLINE, false);
    event();
    CHECK(kicks == 0 && !s_tailnet_kick);
    url = true;
    tick();
    CHECK(kicks == 0);
    event();
    CHECK(kicks == 1);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        return 2;
    }
    switch (atoi(argv[1])) {
    case 0: each_status(); break;
    case 1: attempt_under_way(); break;
    case 2: way_gone(); break;
    default: return 2;
    }
    return 0;
}
