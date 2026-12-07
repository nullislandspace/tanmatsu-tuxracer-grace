// =====================================================================
//  Tux Racer  --  in-race readouts
// ---------------------------------------------------------------------
//  The original HUD was four GL widgets drawn into the orthographic
//  overlay: a clock, a herring counter, a speed dial and an energy bar.
//  This port draws the same information as Hershey vector text plus one
//  bar, which is what the engine is good at: no texture atlas, no glyph
//  blits, and a number that changes every frame costs a handful of line
//  segments instead of a re-rendered font texture.
//
//  The energy bar of the original is gone on purpose. It metered the
//  player's *stamina*, a resource this port does not model (there is no
//  upstream code for it either -- only the widget exists), so the bar now
//  meters speed, which the player can actually act on.
// =====================================================================

#pragma once

#include "pax_gfx.h"

#include "game.h"

// Clock, herring count, best time, speed bar, distance left and the
// transient message. Drawn over the 3D view, so it dims its own panels.
void hud_draw(pax_buf_t* fb, game_t const* g);
