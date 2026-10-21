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

/* The desktop target models a PSRAM-equipped, dual-core board. */
#define CONFIG_SPIRAM 1
#define CONFIG_FREERTOS_UNICORE 0
#define CONFIG_MUSE_WATCHER_CAMERA 0
#define CONFIG_MUSE_HATCH 1
#define CONFIG_MUSE_CONSOLE_UART 0
#define CONFIG_PM_PROFILING 0
#define CONFIG_MUSE_BOARD_SIMULATOR 1
#define CONFIG_MUSE_VECTOR_AVATAR 1
/* The home pages beside the face (components/muse_home), on boards wide
 * enough for them; scenarios open them with page=. */
#define CONFIG_MUSE_HOME_PANEL 1
#define CONFIG_MUSE_HOME_BOOT_TO_HOME 0
#define CONFIG_MUSE_HOME_RETURN_S 8
#define CONFIG_MUSE_HOME_SLIDE_MS 250
#define CONFIG_MUSE_HOME_LAB 1
#define CONFIG_MUSE_HOME_DEMO 1   /* no Home Assistant here: the demo house */
/* The orb in the Home header and the voice sheet; scenarios rename it with
 * name=. */
#define CONFIG_MUSE_HOME_ASSIST 1
#define CONFIG_MUSE_ASSISTANT_NAME "Assistant"
