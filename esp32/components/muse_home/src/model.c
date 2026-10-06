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

#include "model.h"

entity_t model_entities[MODEL_ENTITY_COUNT] = {
    { .id = "light.ceiling", .name = "Ceiling", .kind = ENT_LIGHT },
    { .id = "light.floor_lamp", .name = "Floor lamp", .kind = ENT_LIGHT },
    { .id = "light.reading", .name = "Reading", .kind = ENT_LIGHT },
    { .id = "light.kitchen", .name = "Kitchen", .kind = ENT_LIGHT },
    { .id = "light.hallway", .name = "Hallway", .kind = ENT_LIGHT },
    { .id = "light.desk_lamp", .name = "Desk lamp", .kind = ENT_LIGHT },
    { .id = "switch.coffee", .name = "Coffee", .kind = ENT_SWITCH, .on_text = "Brewing" },
    { .id = "fan.fan", .name = "Fan", .kind = ENT_FAN },
    { .id = "fan.purifier", .name = "Purifier", .kind = ENT_FAN },
    { .id = "cover.blinds", .name = "Blinds", .kind = ENT_COVER },
#ifdef MODEL_EXTRA_ENTITIES
    MODEL_EXTRA_ENTITIES
#endif
};

lv_subject_t * model_temp_x10;
lv_subject_t * model_setpoint_x10;
lv_subject_t * model_humidity;
lv_subject_t * model_wifi_rssi;
lv_subject_t * model_power_w;
lv_subject_t * model_clock_min;
lv_subject_t * model_local_ctrl;
lv_subject_t * model_brightness;

static lv_subject_t * int_subject(void)
{
    return lv_subject_create(LV_SUBJECT_TYPE_INT);
}

void model_init(void)
{
    for(int i = 0; i < MODEL_ENTITY_COUNT; i++) {
        model_entities[i].on = int_subject();
        model_entities[i].level = int_subject();
    }
    model_temp_x10 = int_subject();
    model_setpoint_x10 = int_subject();
    model_humidity = int_subject();
    model_wifi_rssi = int_subject();
    model_power_w = int_subject();
    model_clock_min = int_subject();
    model_local_ctrl = int_subject();
    model_brightness = int_subject();
    model_backend_init();
}

entity_t * model_find(const char * id)
{
    for(int i = 0; i < MODEL_ENTITY_COUNT; i++) {
        if(lv_streq(model_entities[i].id, id)) return &model_entities[i];
    }
    return NULL;
}

void model_toggle(entity_t * e)
{
    model_backend_request(e, !lv_subject_get_int(e->on), -1);
}

void model_set_level(entity_t * e, int32_t level)
{
    model_backend_request(e, level > 0 ? 1 : -1, LV_CLAMP(0, level, 100));
}
