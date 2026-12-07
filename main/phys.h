#pragma once

// Tux's physics. The force model is a direct transcription of the original
// tuxracer-0.61 src/phys_sim.c (same constants, same order of forces, same
// post-integration corrections) but the adaptive ODE23 solver is replaced by
// fixed semi-implicit substeps: fewer trig calls, no mallocs, and a step size
// bounded by the frame rate instead of by an error estimate.
//
// Axis convention is the course's: x across the hill, y up, z along the
// track, downhill is -z.

#include <stdbool.h>
#include <stdint.h>

#include "course.h"

// Terrain mask, same layout as the original's `new_terrain`: three surface
// bits plus a fourth "airborne" slot (the original's 1 << NumTerrains).
#define PHYS_TERRAIN_ICE   (1u << 0)
#define PHYS_TERRAIN_ROCK  (1u << 1)
#define PHYS_TERRAIN_SNOW  (1u << 2)
#define PHYS_TERRAIN_AIR   (1u << 3)

// What the game layer is asking for this frame. The latching (jump charge on
// press and release, one paddling stroke per press, steering that cancels
// when both sides are held) is physics' business because the forces need it.
typedef struct {
    bool left, right;  // steering; held together = straight, like the original
    bool brake;
    bool jump_held;    // hold to charge, release to jump
    bool paddle;       // flap towards the ground / forwards in the air
    bool trick;        // modifier: steering becomes a barrel roll in the air
} phys_input_t;

// What physics reports back: enough for the HUD, the hum/flying sounds and
// the win/lose check, without the game digging through the state.
typedef struct {
    int   terrain_mask;                 // PHYS_TERRAIN_* bits
    float terrain_weight[3];            // 0 ice, 1 rock, 2 snow
    float speed;                        // m/s
    bool  airborne;                     // clear of the surface by PHYS_JUMP_HEIGHT
    int   items_collected;              // herring picked up this frame
    int   tree_hits;                    // tree collisions this frame
    bool  finished;                     // crossed the far end of the course
} phys_result_t;

typedef struct {
    course_t* course;
    bool      windy;

    // --- state -------------------------------------------------------
    float pos[3];        // body position (pos[1] is the true height)
    float vel[3];
    float net_force[3];
    float speed;
    bool  airborne;      // above the local surface plane
    bool  finished;

    // Body basis: three unit vectors packed as right, forward, down.
    // `down` is the original's plane_nml negated, `forward` its direction.
    float orient[9];
    bool  orient_ready;

    // --- controls ----------------------------------------------------
    float turn_fact;         // -1..1, steers the friction force
    float turn_animation;    // -1..1, decays when idle; drives the model
    bool  braking;
    bool  jump_charging;
    float jump_charge_time;
    bool  begin_jump, jumping;
    float jump_start, jump_amt;
    bool  paddling;
    float paddle_time;
    // Tricks: a barrel roll or flip runs once through when triggered.
    bool  roll_left, roll_right, front_flip, back_flip;
    float barrel_roll, flip;

    // --- cached terrain sample ---------------------------------------
    course_sample_t sample;
    float surf_dist;         // signed distance to the local course plane
    float surf_fric_coeff;   // weight-blended course friction
    float comp_depth;        // how far the surface gives before the spring

    // --- integrator + weather -----------------------------------------
    float sub_left;          // leftover frame time for the next call
    float wind_scale;        // random walk, 0..1
    float wind_last_time;

    // Collision caches: both tests scan the course objects, so they are
    // skipped until Tux has actually moved.
    float tree_cache_pos[3];
    bool  tree_cache_hit;
    float tree_cache_point[3], tree_cache_diam;
    float item_cache_pos[3];
} phys_t;

// Place Tux on the start line and reset every control latch.
void phys_init(phys_t* p, course_t* course, bool windy);

// Same start line again, keeping the course (used by "restart").
void phys_restart(phys_t* p);

// Advance the race by `dt` seconds of game time `game_time`.
void phys_step(phys_t* p, phys_input_t const* in, float dt, float game_time,
               phys_result_t* out);

// --- convenience for the renderer, camera and HUD ------------------
float phys_speed(phys_t const* p);
void  phys_display_pos(phys_t const* p, float out[3]);   // pos + the belly lift
void  phys_basis(phys_t const* p, float out[9]);         // right, forward, down
// Same basis, but with the trick rotation folded in for drawing only: a
// copy, so a barrel roll never accumulates into the smoothed orientation.
void  phys_model_basis(phys_t const* p, float out[9]);
void  phys_down(phys_t const* p, float out[3]);
void  phys_forward(phys_t const* p, float out[3]);
void  phys_velocity(phys_t const* p, float out[3]);
// Surface height under (x,z); uses the cached sample when it is the same spot.
float phys_surface_height(phys_t const* p, float x, float z);
