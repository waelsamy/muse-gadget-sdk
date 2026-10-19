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
 * Presence registry and handle wrappers (presence.h). The implementations compiled in are a static table (no
 * constructors), the first one the default; presence_register() appends to the free slots after them.
 */
#include "presence.h"
#include <string.h>

#if UI_PRESENCE_ORB
extern const presence_ops_t orb_presence_ops;   /* orb.c */
#endif
#if UI_PRESENCE_DOT
extern const presence_ops_t presence_dot_ops;   /* presence_dot.c */
#endif

static const presence_ops_t * table[PRESENCE_MAX] = {
#if UI_PRESENCE_ORB
    &orb_presence_ops,
#endif
#if UI_PRESENCE_DOT
    &presence_dot_ops,
#endif
};
static uint32_t count = UI_PRESENCE_ORB + UI_PRESENCE_DOT;
static uint32_t selected;
static bool baking;   /* the selection's bakes started: it can no longer change */

const presence_ops_t * const * presence_ops_list(uint32_t * n)
{
    *n = count;
    return table;
}

const presence_ops_t * presence_find(const char * name)
{
    for(uint32_t i = 0; name && i < count; i++) {
        if(!strcmp(table[i]->name, name)) return table[i];
    }
    return NULL;
}

bool presence_register(const presence_ops_t * ops)
{
    if(count == PRESENCE_MAX || !ops || !ops->name || presence_find(ops->name) || !ops->sizes || !ops->create ||
       !ops->destroy || !ops->obj || !ops->set_px || !ops->set_state || !ops->set_level || !ops->poke || !ops->tick ||
       !ops->info || !ops->backdrop_changed || !ops->accent || !ops->bake_step || !ops->mem_bytes || !ops->misses) {
        LV_LOG_WARN("presence: not registered (table full, a field missing or the name taken)");
        return false;
    }
    table[count++] = ops;
    return true;
}

bool presence_select(const char * name)
{
    for(uint32_t i = 0; !baking && name && i < count; i++) {
        if(strcmp(table[i]->name, name)) continue;
        selected = i;
        return true;
    }
    return false;
}

const presence_ops_t * presence_default(void)
{
    return count ? table[selected] : NULL;
}

bool presence_bake_step(int32_t max_px)
{
    baking = true;
    return !count || table[selected]->bake_step(max_px);
}

presence_t presence_create(const presence_ops_t * ops, lv_obj_t * parent, int32_t px)
{
    presence_t p = { ops ? ops : presence_default(), NULL };
    if(p.ops) p.inst = p.ops->create(parent, px);
    return p;
}

void presence_destroy(presence_t * p)
{
    if(!p->inst) return;
    p->ops->destroy(p->inst);
    p->inst = NULL;
}

lv_obj_t * presence_obj(const presence_t * p)
{
    return p->inst ? p->ops->obj(p->inst) : NULL;
}

void presence_set_px(presence_t * p, int32_t px, bool anim)
{
    if(p->inst) p->ops->set_px(p->inst, px, anim);
}

void presence_set_state(presence_t * p, presence_state_t state, bool anim)
{
    if(p->inst && state < PRESENCE_STATE_COUNT) p->ops->set_state(p->inst, state, anim);
}

void presence_set_level(presence_t * p, float level)
{
    if(p->inst) p->ops->set_level(p->inst, level);
}

void presence_poke(presence_t * p)
{
    if(p->inst) p->ops->poke(p->inst);
}

bool presence_tick(presence_t * p, uint32_t ms)
{
    return p->inst && p->ops->tick(p->inst, ms);
}

void presence_info(const presence_t * p, presence_info_t * info)
{
    lv_memzero(info, sizeof(*info));
    if(p->inst) p->ops->info(p->inst, info);
}

bool presence_busy(const presence_t * p)
{
    presence_info_t info;
    presence_info(p, &info);
    return info.settling || info.animated;
}

void presence_backdrop_changed(presence_t * p)
{
    if(p->inst) p->ops->backdrop_changed(p->inst);
}

uint32_t presence_accent(const presence_t * p, presence_state_t state)
{
    return p->ops && state < PRESENCE_STATE_COUNT ? p->ops->accent(state) : 0;
}

int32_t presence_move_max_px(const presence_t * p)
{
    return p->ops ? p->ops->move_max_px : INT32_MAX;
}
