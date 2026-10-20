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

#include "muse_time.h"

#include <stdlib.h>
#include <sys/time.h>
#include <time.h>

#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "sdkconfig.h"

static const char *TAG = "muse_time";

static bool s_started;
static volatile uint32_t s_syncs;
static void (*s_notify)(void);

/* On lwIP's task, holding its core lock: count and pass on, nothing slow (no log line). */
static void on_sync(struct timeval *tv)
{
    (void)tv;
    s_syncs++;
    if (s_notify) {
        s_notify();
    }
}

void muse_time_set_zone(void)
{
    if (CONFIG_MUSE_TIME_TZ[0]) {
        setenv("TZ", CONFIG_MUSE_TIME_TZ, 1);
        tzset();
    }
}

void muse_time_start(void (*notify)(void))
{
    if (s_started) {
        return;
    }
    s_notify = notify;
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_MUSE_SNTP_SERVER);
    cfg.smooth_sync = true;
    cfg.wait_for_sync = false;
    cfg.sync_cb = on_sync;
    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SNTP not started (%s)", esp_err_to_name(err));
        return;
    }
    s_started = true;
    ESP_LOGI(TAG, "SNTP started (%s)", CONFIG_MUSE_SNTP_SERVER);
}

bool muse_time_synced(void)
{
    return s_syncs > 0;
}

uint32_t muse_time_syncs(void)
{
    return s_syncs;
}

const char *muse_time_server(void)
{
    return CONFIG_MUSE_SNTP_SERVER;
}
