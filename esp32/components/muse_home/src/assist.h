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
 * The assistant's on-screen surfaces, built on presence.h only (any implementation, or the host's own presence): the
 * presence in a slot of the Home header, where a press holds to talk, and the voice sheet on an overlay above the
 * pages. The host drives it with a mode (the presence state) and a level; the talk callback reports the hold.
 *
 * The header presence is ticked only while Home is live and still (assist_pose_due): a parked Home is a snapshot, and
 * a redraw under a slide or a scroll would cost frames there. 10 Hz in IDLE and OFF (no ticks once OFF has settled),
 * 20 Hz in the active modes. The one exception: a presence docked (assist_create, assist_take_presence(false),
 * assist_set_presence) has its frame built at once, so a parked Home's snapshot shows it. Every move of the presence
 * into or out of the slot reports the slot to a parked Home (nav_mark_dirty) before and after.
 *
 * The sheet is a floating glass card at the bottom of the screen (the header stays visible above it) with the presence
 * at 176 px, the mode as a title in its accent, a caption of up to five lines and a row of chips for what the assistant
 * changed. It rises when the mode goes from IDLE or ERROR to LISTENING, THINKING or SPEAKING, on any other change to
 * LISTENING (a barge-in), or for a chip while it is down ("notice" mode: the title is the assistant's name), with the
 * presence flying out of the header slot into it when Home is the page shown (over other pages it is in the card from
 * the start, and goes back to the parked header). It goes on a tap outside it, a drag down past a quarter of its height
 * or a flick, hold_ms after the mode returns to IDLE or turns ERROR (its title and caption read by then), and at once
 * on OFF, assist_set_active(false), assist_hide(false) or any page change (nav's leave callback: a slide copies the
 * screen, so the sheet must not be on it). A dismissal stays until the mode returns to IDLE, or until a hold on the
 * presence brings LISTENING (the user asked for the sheet). While it is up a full-screen catcher under it takes every
 * press, so no page swipe starts, and dims the page below Home's header (all of another page); a press on the presence
 * in the card holds to talk like the slot.
 *
 * Where the slot sits is the Home header's layout (scr_home_assist_box()); assist owns only its behaviour. Anything on
 * the overlay (a presence taken or replaced, the sheet) is not part of a page: a presence left there shows over
 * whatever page is current, and a slide copies it with the screen, so the host moves or hides it.
 */
#pragma once

#include "lvgl.h"
#include "model.h"
#include "theme.h"
#include "presence.h"

typedef void (*assist_talk_cb_t)(bool down);

/* The slot reaches this far past the presence's box (token px) and clips there: every presence's ext draw area must
 * fit (selftest A5), and the Home header keeps it clear of its other content. */
#define ASSIST_SLOT_PAD 16

/* The sheet slides in and out on SPRING_SHEET (one progress moves the card and the presence; motion.c sets its 520 ms,
 * this value is not read); -DASSIST_SLIDE_MS=0 makes it appear and go in place, the fallback for a board where the
 * slide misses its 20 ms frame budget. Only 0 or not matters. */
#ifndef ASSIST_SLIDE_MS
#define ASSIST_SLIDE_MS 520
#endif

/* Bake steps (ui_bake_step: after the pages, before the glass crops): the header slot around scr_home_assist_box()
 * and, unless the host passed one, a presence from presence_default() of the box's size in it (96 px); then the sheet
 * (hidden, its glass at its resting place so the crop is baked with the others); then the chip icons, one per step.
 * True when done; without a Home header it does nothing. */
bool assist_create(void);
/* Before assist_create(): false makes the sheet's card an opaque dark panel instead of glass, for a board without the
 * PSRAM for its crop (688 x 392 px: 0.77 MB at RGB888, 0.51 at RGB565). Default true. */
void assist_set_sheet_glass(bool glass);

/* Any time. overlay: the sheet's parent and where a presence taken out of the slot goes (NULL: lv_layer_top(); ui.c
 * passes nav_overlay(), where the card's and the presence's cover checks hold); it covers the display from (0, 0). The
 * sheet, and a presence taken and still on the old overlay, move to the new one. The overlay must outlive its use here:
 * before deleting it, pass another (or NULL), or take the presence back. */
void assist_set_overlay(lv_obj_t * overlay);
/* down: a press on the slot while active (its hit area reaches 12 px past the presence); !down: its release, or the
 * press lost or reset, assist_set_active(false), or the callback replaced mid-hold (the old one gets it). A drag that
 * starts on the slot never swipes the page and does not end the hold. */
void assist_set_talk_cb(assist_talk_cb_t cb);
/* The host's presence (kept by pointer: it must outlive its use here) or NULL for assist's own, which goes when the
 * host passes one. It is moved into the slot at 96 px in the current mode and level (once assist_create() ran; while
 * taken it is left where it is, and assist's own is made on the overlay); a host's presence replaced later is left on
 * the overlay, at the slot's place over whatever page is current, for the host to move or free. */
void assist_set_presence(presence_t * p);
/* take: the presence leaves the slot (or the sheet) for the overlay, at the same place on screen (over whatever page is
 * current), and assist no longer ticks or moves it (the host may reparent it: assist_presence()); !take: back into the
 * slot at 96 px, or into the sheet while it is up. */
void assist_take_presence(bool take);
void assist_set_name(const char * name);              /* the notice title (copied, 31 bytes; default "Assistant") */
void assist_set_hold_ms(uint32_t ms);                 /* auto-hide after IDLE or ERROR (0, default: it stays) */
void assist_set_caption_font(const lv_font_t * font); /* the sheet's caption (default th.body; assist_page() follows) */
presence_t * assist_presence(void);                   /* the host's or assist's own (NULL before either exists) */

/* Default off: nothing is ticked (the frame shown stays, the pose timer paused), a press on the slot is ignored (no
 * talk edges) and the sheet does not rise, e.g. while the assistant is unreachable or the panel sleeps (the touch that
 * wakes it starts no hold); off also ends a hold and drops the sheet. */
void assist_set_active(bool on);
void assist_set_mode(presence_state_t mode);   /* the presence state; raises or drops the sheet (see above) */
void assist_set_level(float level);            /* 0..1: microphone or speech level (LISTENING, SPEAKING); kept */

/* From scr_home.c: Home went live or was parked (the pose timer runs only while it is live), and its header behind the
 * slot changed (dimmed or undimmed): the presence drops any snapshot of its backdrop before the repaint. */
void assist_home_live(bool live);
void assist_backdrop_changed(void);
/* The header presence may be ticked now: active, in the slot, Home the current page, live (not parked, no slide, nav
 * active) and still (scr_home_busy() false). */
bool assist_pose_due(void);
lv_area_t assist_slot_area(void);   /* the slot in display coordinates (zero before assist_create()) */
uint32_t assist_ticks(void);        /* header presence ticks so far (selftest, bench) */

/* Voice sheet. The caption is kept until the sheet hides (or, while it is down, until the mode returns to IDLE);
 * without one it shows a muted prompt while LISTENING and what the chips did in IDLE ("Turned on Kitchen"). A chip
 * while the sheet is down raises it in notice mode (unless dismissed or off), and in IDLE each chip restarts the
 * auto-hide. Chips: an entity's reads "Kitchen · On" with its kind's icon; one with confirm_on (a relay) is important:
 * a warm border and a bolt, kept until the sheet hides, every later chip (important too) counted beside it ("+1");
 * otherwise the newest chip replaces the last. ERROR clears them. */
/* Wrapped to at most assist_page() (a line too wide wraps, and what passes the last line is cut off); "": none. */
void assist_set_caption(const char * text);
/* Reads the entity's state now: call it once the backend has confirmed the change (the model's subjects set), not
 * when it is requested. */
void assist_chip_entity(const entity_t * e);
void assist_chip_text(icon_t icon, const char * text, bool important);   /* icon: a kind's, THERMO, SHIELD or CHIP */
void assist_hide(bool anim);                  /* anim: it falls; else it goes at once. Dismisses it (above) */
bool assist_sheet_shown(void);                /* rising, resting or held (false once it falls) */
bool assist_sheet_moving(void);               /* its spring runs, a finger drags it, or its shade spreads */
int32_t assist_sheet_progress(void);          /* 0 down .. 1000 resting (overshoots a little on the way) */
lv_area_t assist_sheet_area(void);            /* the card in display coordinates (zero while it is down) */
/* A caption page: columns (by character count, from the caption font's mixed-case advance with a 12 % margin) x
 * lines (5, fewer if a larger caption font would not fit) that always fit the sheet's caption box. */
void assist_page(int32_t * cols, int32_t * lines);
void assist_preview(int32_t permille);   /* headless: the sheet frozen at permille of its rise (raised if down) */
void assist_preview_end(void);           /* the sheet goes at once */
