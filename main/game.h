// =====================================================================
//  Tux Racer  --  one race on one hill
// ---------------------------------------------------------------------
//  The race lifecycle: load a course, open the renderer, put Tux on the
//  start line, step the physics, notice the finish line, keep the clock,
//  count herrings, and hand the result to the scoreboard in records.c.
//
//  There is one race at a time, in one static `game_t`, because the three
//  big allocations it contains (the course's heightfield arrays in PSRAM,
//  the renderer's textures, the half-resolution layer) are per-course and
//  only ever needed once. Switching course is game_stop() + game_start().
//
//  The frame loop in main.c is the only caller of game_update()/game_draw():
//  physics and rendering share one `dt`, because the camera's smoothing
//  filters are driven by the same step the integrator used.
// =====================================================================

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pax_gfx.h"

#include "course.h"
#include "phys.h"
#include "render.h"

#define GAME_MESSAGE_MAX 48

// The game's own frame step, in seconds: the longest dt a frame may be handed
// to physics, and the step game_seek() rebuilds a race in. They are the same
// number on purpose. phys_step() integrates in substeps small enough to keep
// Tux from tunnelling, but runs the original's per-frame corrections --
// surface, velocity, position -- once per *call*, so a rebuilt race is only
// the same race as a played one if it is walked with the same frame step.
// The badge draws a race at roughly this rate anyway.
#define GAME_FRAME_STEP 0.1f

// How long a HUD message stays up. In the header because the HUD fades it
// out over the same interval the race clock counts it down in.
#define GAME_TOAST_SECONDS 1.6f

typedef struct {
    course_t course;
    render_t render;
    phys_t   phys;

    int  course_index;   // row of courses/index.dat, -1 before the first race
    bool active;         // course loaded and renderer open
    bool running;        // physics is stepping (false while paused or over)
    bool aborted;        // the player quit this race
    bool finished;       // this race ended by crossing the line
    bool scored;         // finishing this race may write to the scoreboard

    float time;          // race clock, seconds
    int   herrings;      // collected so far this race

    // The result of the race that just ended, for the result screen.
    uint32_t result_time_cs;
    int      result_herrings;
    bool     new_record;

    // Transient HUD line ("Herring!", "New best time!"), counted down in
    // seconds so the HUD module has nothing to time on its own.
    char  message[GAME_MESSAGE_MAX];
    float message_left;
} game_t;

// Validate the persisted course selection against the index. No allocation.
void game_init(void);

// Load the course, open the renderer with the stored lighting/camera/half-res
// options and place Tux on the start line. False on any failure, leaving no
// half-open race. Starts the race clock.
//
// `scored` is whether crossing the line may write a best time: a race the
// player started is scored, one the test kit started is not. Both because an
// automated run is not a run anybody earned, and because a test that left
// best times behind would change what the next run's course list looks like
// and invalidate the screenshots it is supposed to be checking.
bool game_start(int course_index, bool scored);

// Tear the race down (renderer closed, course freed, hum stopped). Safe to
// call when nothing is open.
void game_stop(void);

// Same course, same options, back at the start line with empty herrings.
void game_restart(void);

// Push the stored lighting/camera/half-res into an already-open race, so
// the options menus take effect while the hill is frozen behind them.
// Lighting and camera are renderer state; mirroring and wind are baked in
// at load time and need a game_start() to change.
void game_apply_options(void);

// Freeze/continue the simulation. Pausing also stops the surface hum.
void game_set_paused(bool paused);

// End the race as if the player quit: the result screen reports it aborted.
void game_abort(void);

// Step physics, drive the surface hum and the collision sounds, tick the
// clock and the HUD message. Returns true on the frame the finish line was
// crossed (which is when main.c moves to the result screen).
bool game_update(float dt);

// Draw the 3D view. `dt` feeds the camera filters; pass 0 to re-place the
// camera without moving it, which is what the paused screens do.
void game_draw(pax_buf_t* fb, float dt);

// The hill as it stands, behind a menu: game_draw() with nobody moving and a
// cache, so a menu over a paused race does not pay for the hill per frame.
void game_draw_backdrop(pax_buf_t* fb);

// Fast-forward the open race to `t` seconds of race time with nobody at the
// wheel: fixed steps, no input, no sounds, no HUD message. Used by the test
// kit (main/testkit/devtest.h), whose shot tests SET the clock to an absolute
// instant and then expect the picture to be whatever the race looks like at
// that instant -- which only holds if the race can be rebuilt from the start
// line rather than nudged forward by whatever the last frame's dt was.
// Seeking backwards restarts the race first, so a shot list in any order
// still shows the same frame twice. A race reached by seeking is reported as
// finished but never submitted to records.c: a test run is not a run.
void game_seek(float t);

// Show a HUD line for `seconds`. An empty or NULL text clears it.
void game_toast(char const* text, float seconds);

// --- read-only views for the HUD and the screens -------------------
game_t const* game_current(void);
bool game_active(void);
int  game_course_index(void);
// Course title for the selected course, "" when none is selected yet.
char const* game_course_name(void);
// Metres of hill left to the finish line (0 once it has been crossed).
float game_distance_left(void);
// index.dat par_time for the selected course, 0 when it has none.
float game_par_time(void);

// "mm:ss.cc" for a race clock, and the same for a stored centisecond count.
void game_format_time(char* out, size_t n, float seconds);
void game_format_time_cs(char* out, size_t n, uint32_t cs);
