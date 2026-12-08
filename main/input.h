// =====================================================================
//  Tux Racer  --  input: remappable controls + the keys the menus need
// ---------------------------------------------------------------------
//  Two halves, because the game needs two kinds of input:
//
//  * Continuous, polled, per frame, for driving: steering, brake, jump
//    charge and paddling must be readable as "held or not" every frame.
//    Those come from the remappable bindings (se_bindings), which the
//    player can rebind anywhere else in the game, plus the D-pad.
//  * Edge-triggered latches for menus: a cursor step, a confirm, a cancel.
//    Those come from the engine's input queue via input_handle_event() and
//    are read once per frame by the consume_* accessors.
//
//  Steering defaults to Esc (left) and Backspace (right), the same racing
//  layout as Race the Synth: they are the two outermost keys the left hand
//  can reach without looking, and both are useless for anything else while
//  racing. That creates one rule this module owns -- Esc and Backspace are
//  steering *only* while racing; in a menu they keep their normal roles
//  (cancel / back) so the player is never trapped by their own keybind.
// =====================================================================

#pragma once

#include <stdbool.h>

#include "bsp/input.h"    // bsp_input_event_t

#include "phys.h"         // phys_input_t

// Which keys mean what right now. RACING is the mode that lets the steering
// bindings steal Esc/Backspace; everything else is menu behaviour.
typedef enum {
    INPUT_MODE_TITLE = 0,   // title, course select, options, settings
    INPUT_MODE_RACING,      // driving down the hill
    INPUT_MODE_PAUSED,      // the pause menu over a frozen race
    INPUT_MODE_COUNT
} input_mode_t;

// The remappable controls, in the order the Controls menu lists them. Every
// one is a BSP scancode, so it is pollable (for driving) and matchable
// against key events (for menus) with the same value.
typedef enum {
    CONTROL_KEY_LEFT = 0,   // steer left   -- default Esc
    CONTROL_KEY_RIGHT,      // steer right  -- default Backspace
    CONTROL_KEY_BRAKE,      // drag a foot / snowplough
    CONTROL_KEY_JUMP,       // hold to crouch, release to launch
    CONTROL_KEY_PADDLE,     // paddle for speed / to flatten a landing
    CONTROL_KEY_TRICK,      // modifier: steering becomes a barrel roll
    CONTROL_KEY_PAUSE,      // pause / resume
    CONTROL_KEY_COUNT
} control_key_t;

// Register the bindings with the engine (which loads whatever the player
// rebound earlier, falling back to the defaults above). Call once at boot.
void input_init(void);

// --- for the Controls menu -----------------------------------------
// Row label for a control, in the order the menu lists them; NULL for an
// index outside the control list.
char const* input_control_label(int idx);
// What a control is bound to now, and what "reset" would put back.
uint16_t input_control_scancode(int idx);
uint16_t input_control_default(int idx);
// Rebind one control (the engine persists it), or all of them at once.
void input_set_control(int idx, uint16_t scancode);
void input_reset_controls(void);

// Which mode the frame loop is in; changes which keys steer.
void input_set_mode(input_mode_t mode);
input_mode_t input_mode(void);

// One event the engine's input pump did not consume itself. Latches the
// menu edges and the pause key; driving state is polled, not latched.
void input_handle_event(bsp_input_event_t const* ev);

// This frame's driving state, straight from the polled keys, ready to hand
// to phys_step(). Both steering keys held at once is deliberately reported
// as both true: physics turns that into "go straight", like the original.
void input_read_drive(phys_input_t* out);

// --- menu edges (each self-clears on read) -------------------------
int  input_consume_menu_nav(void);      // +1 up, -1 down, 0 none
int  input_consume_menu_horiz(void);    // +1 right, -1 left, 0 none
bool input_consume_confirm(void);       // Enter / Space / gamepad A
bool input_consume_cancel(void);        // Esc, outside a race
bool input_consume_backspace(void);     // Backspace, outside a race
bool input_consume_pause(void);         // the pause binding, anywhere

// Hold-to-repeat for the cursor keys, once per frame, before the menus read
// their edges. The BSP does not repeat a held key at all (its repeat task is
// not built for this target), so without this a 15-row course list needs 15
// presses. No-ops while racing, where those same keys are steering and are
// read as held state by input_read_drive().
void input_menu_repeat(void);
