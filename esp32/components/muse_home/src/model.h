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

/**
 * Home entities: the store the UI reads and writes.
 *
 * The UI only reads these lv_subject_t values and changes entities through model_toggle / model_set_level. The
 * store forwards every change to a backend (model_backend_*), which owns the real state and sets the subjects when
 * it changes. fake_backend.c simulates a home; a real client (Home Assistant, the panel's relays) replaces it and
 * keeps the same subjects and entity ids, so no UI code changes.
 */
#pragma once

#include "lvgl.h"

typedef enum {
    ENT_LIGHT,
    ENT_SWITCH,
    ENT_FAN,
    ENT_COVER,
} entity_kind_t;

typedef struct {
    const char * id;      /* Home Assistant style entity id: "light.ceiling", "switch.coffee" */
    const char * name;
    entity_kind_t kind;
    lv_subject_t * on;    /* int: 0/1 */
    lv_subject_t * level; /* int: 0..100 (brightness, speed, position) */
    const char * on_text; /* a switch card's state while on; NULL: "On" */
    bool confirm_on;      /* a switch whose card turns it on only with a hold (scr_home.c), e.g. a relay */
} entity_t;

/* A device build can append entities (e.g. the panel's relays) with a model_extra.h on its include path that
 * defines MODEL_EXTRA_ENTITY_COUNT and MODEL_EXTRA_ENTITIES (a list of entity_t initialisers). */
#if defined(__has_include)
#if __has_include("model_extra.h")
#include "model_extra.h"
#endif
#endif
#ifndef MODEL_EXTRA_ENTITY_COUNT
#define MODEL_EXTRA_ENTITY_COUNT 0
#endif
#define MODEL_ENTITY_COUNT (10 + MODEL_EXTRA_ENTITY_COUNT)

extern entity_t model_entities[MODEL_ENTITY_COUNT];
extern lv_subject_t * model_temp_x10;     /* room temperature, 0.1 C */
extern lv_subject_t * model_setpoint_x10; /* thermostat setpoint, 0.1 C, 160..300 */
extern lv_subject_t * model_humidity;     /* % */
extern lv_subject_t * model_wifi_rssi;    /* dBm, -71..-46, 1 Hz random walk; 0: not connected */
extern lv_subject_t * model_power_w;      /* W */
extern lv_subject_t * model_clock_min;    /* minutes since midnight */
extern lv_subject_t * model_local_ctrl;   /* int 0/1 */
extern lv_subject_t * model_brightness;   /* int 0..100 */

void model_init(void);                    /* creates the subjects, then model_backend_init() */
entity_t * model_find(const char * id);   /* NULL if no entity has this id */
void model_toggle(entity_t * e);
void model_set_level(entity_t * e, int32_t level);   /* clamped to 0..100; a level above 0 also turns e on */

/* Backend (fake_backend.c). init: set the initial state of every subject and start updating them. request: the UI
 * asks for on (0/1) and level (0..100), -1 = leave as is; apply it now or forward it and set the subjects when the
 * device confirms. */
void model_backend_init(void);
void model_backend_request(entity_t * e, int32_t on, int32_t level);
