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
 * The vendored wireguard-lwip's handshake timestamps (wireguard-platform-esp32.c, with Muse's floor) on
 * the host, against a fake wall clock and uptime: they never go back, the floor holds after a restart
 * with no clock, and the TAI64N bytes are right. tests/test_muse_ts.py builds it with
 * -Dgettimeofday=fake_gettimeofday.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "wireguard-platform.h"

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                                \
        }                                                                           \
    } while (0)

static int64_t uptime_us = 5000000;
static int64_t wall_s;             /* 0: not set (1970) */
static int64_t wall_us_part;

int64_t esp_timer_get_time(void)
{
    return uptime_us;
}

int fake_gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    tv->tv_sec = wall_s ? wall_s : uptime_us / 1000000;   /* unset: a clock still near 1970 */
    tv->tv_usec = wall_s ? wall_us_part : uptime_us % 1000000;
    return 0;
}

void esp_fill_random(void *buf, size_t len)
{
    memset(buf, 0x5a, len);
}

uint32_t sys_now(void)
{
    return (uint32_t)(uptime_us / 1000);
}

/* The timestamp as Unix microseconds, from the TAI64N bytes. */
static uint64_t stamp(void)
{
    uint8_t out[12];
    wireguard_tai64n_now(out);
    uint64_t s = 0;
    for (int i = 0; i < 8; i++) {
        s = s << 8 | out[i];
    }
    uint32_t ns = (uint32_t)out[8] << 24 | (uint32_t)out[9] << 16 | (uint32_t)out[10] << 8 | out[11];
    CHECK(s >= 0x400000000000000AULL);
    CHECK(ns % 1000 == 0 && ns < 1000000000u);
    return (s - 0x400000000000000AULL) * 1000000ULL + ns / 1000;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        return 2;
    }
    switch (atoi(argv[1])) {
    case 0: {
        /* No clock, no floor: uptime, as upstream, and never the same twice. */
        CHECK(wireguard_platform_time_now() == 0);
        uint64_t a = stamp();
        CHECK(a == 5000000);
        uint64_t b = stamp();
        CHECK(b == a + 1);
        uptime_us += 2000000;
        CHECK(stamp() == 7000000);
        /* A floor past those stamps helps after a restart even with no clock ever set. */
        CHECK(wireguard_platform_time_now() == 7);
        break;
    }
    case 1: {
        /* A restart with no clock: the floor plus the uptime since it was given. */
        wireguard_platform_set_time_floor(1800000000u);
        CHECK(wireguard_platform_time_now() == 1800000000u);
        uptime_us += 90 * 1000000LL;
        CHECK(stamp() == 1800000090ULL * 1000000ULL);
        CHECK(wireguard_platform_time_now() == 1800000090u);
        /* The clock set below the floor: the floor still wins; above it, the clock. */
        wall_s = 1799999000;
        CHECK(stamp() > 1800000090ULL * 1000000ULL);
        CHECK(wireguard_platform_time_now() == 1800000090u);
        wall_s = 1800005000;
        wall_us_part = 250000;
        CHECK(stamp() == 1800005000ULL * 1000000ULL + 250000);
        CHECK(wireguard_platform_time_now() == 1800005000u);
        break;
    }
    case 2: {
        /* The clock stepped back (an SNTP correction): never a timestamp below the last one. */
        wall_s = 1800000000;
        uint64_t a = stamp();
        wall_s = 1799990000;
        uint64_t b = stamp();
        CHECK(b == a + 1);
        CHECK(wireguard_platform_time_now() == 1800000000u);
        wall_s = 1800000001;
        CHECK(stamp() == 1800000001ULL * 1000000ULL);
        break;
    }
    default:
        return 2;
    }
    return 0;
}
