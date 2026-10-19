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

#include "sdkconfig.h"

/* The board's own entities, the model's locals (src/model.h): the 86 panel's
 * two relays, as Home cards in the panel's room, driven by
 * muse_home_relays.c. A card closes its relay only after a hold (confirm_on);
 * a tap opens it. */
#if CONFIG_MUSE_RELAYS
#define MODEL_EXTRA_ENTITY_COUNT 2
#define MODEL_EXTRA_ENTITIES                                                               \
    { .id = "switch.relay_1", .name = "Relay 1", .kind = ENT_SWITCH, .confirm_on = true }, \
    { .id = "switch.relay_2", .name = "Relay 2", .kind = ENT_SWITCH, .confirm_on = true },
#endif
