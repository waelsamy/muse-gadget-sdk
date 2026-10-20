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
#include <stdint.h>

/*
 * The wall clock: SNTP from CONFIG_MUSE_SNTP_SERVER once there's an IP, and the time zone
 * (CONFIG_MUSE_TIME_TZ) for the Home page's clock. WireGuard stamps its handshakes with this clock,
 * and a peer refuses a handshake older than the last one it saw, so it must be set before the first
 * one. Smooth sync: once set, later corrections slew it rather than step it back.
 */

/* The time zone; from the Tailscale task's start. */
void muse_time_set_zone(void);

/* SNTP, once (later calls do nothing); notify() runs on lwIP's task after each sync: don't block. */
void muse_time_start(void (*notify)(void));

/* The clock has been set by SNTP at least once. */
bool muse_time_synced(void);

/* SNTP syncs so far: the Tailscale task logs a new one. */
uint32_t muse_time_syncs(void);

const char *muse_time_server(void);
