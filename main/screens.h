// =====================================================================
//  Tux Racer  --  every screen that is not a race
// ---------------------------------------------------------------------
//  Title, course select, race options, the settings hub, audio settings,
//  controls, the pause menu and the result screen. All of them are the
//  engine's list menu (se_ui): the engine draws the panel, the rows and
//  the cursor and owns cursor movement, this module owns what a row *is*
//  (a course, a setting, a keybind) and what activating it does.
//
//  So the player gets the same menu, the same cursor, the same key
//  rebind flow and the same look on every screen, and none of it is
//  hand-drawn here.
// =====================================================================

#pragma once

#include <stdbool.h>

#include "pax_gfx.h"

// Nothing to allocate: every menu is a static table refreshed per frame.
void screens_init(void);

// Read this frame's menu input and act on it for the current state,
// including starting and leaving a race. A no-op while racing, where the
// drive controls are polled instead of latched.
void screens_update(void);

// Draw the current screen. Not called for APP_STATE_RACING, which main.c
// draws as the 3D view plus the HUD.
void screens_draw(pax_buf_t* fb);

// Frame skipping, for main.c's on_backdrop/on_render. The engine presents by
// page-flipping between three framebuffers, so a screen nothing has touched is
// already on the display and drawing it again is pure cost.
//
// screens_frame_can_skip() is true once such a screen has been drawn for three
// frames running -- every buffer then holds this picture. screens_frame_done()
// is called every frame after it, drawn or skipped alike. screens_invalidate()
// forces the next frame to draw, for picture changes that come from somewhere
// other than menu input (the test kit seeking a paused hill).
bool screens_frame_can_skip(void);
void screens_frame_done(void);
void screens_invalidate(void);

// Jump straight to a named screen, no keypresses: for the test kit
// (main/testkit/devtest.h), which has to be able to name a screen and get
// there without a hand at the keyboard. Returns false for a name it does not
// know. Every screen needs the state behind it, so the names that need a
// race start one (see main.c's content_select() for what each one shows).
bool screens_show(char const* name);
