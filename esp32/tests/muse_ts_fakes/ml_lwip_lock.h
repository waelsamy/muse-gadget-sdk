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

/*
 * third_party/microlink's ml_lwip_lock.h for the host, and the one setting of lwIP's that muse_ts.c reads
 * through it (lwipopts.h's TCPIP_THREAD_NAME). tests/muse_ts_session_harness.c counts the lock.
 */
#include <stdbool.h>

#define TCPIP_THREAD_NAME "tcpip"

bool ml_lwip_lock(void);
void ml_lwip_unlock(bool acquired);
