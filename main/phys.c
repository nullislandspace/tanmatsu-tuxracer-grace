// Physics: every constant and formula below comes from tuxracer-0.61
// src/phys_sim.c. Two deliberate deviations, both noted where they happen:
//   - fixed semi-implicit substeps instead of the adaptive ODE23 solver,
//   - cylinder tree collisions instead of polyhedron collisions (the original
//     tests the Tux model against per-tree-type polyhedra, which we do not
//     have because Tux is drawn from triangles, not from a .tcl model file).

#include "phys.h"

#include <math.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

// --- constants (phys_sim.c:38-232, phys_sim.h:31-41) ----------------
#define PHYS_TUX_MASS               20.0f
#define PHYS_TUX_WIDTH              0.45f   // also the air-drag sphere diameter
#define PHYS_EARTH_GRAV             9.81f
#define PHYS_MIN_TUX_SPEED          1.4f
#define PHYS_MIN_FRICTION_SPEED     2.8f
#define PHYS_INIT_TUX_SPEED         3.0f
#define PHYS_MAX_FRICTION_FORCE     800.0f
#define PHYS_MAX_TURN_ANGLE         45.0f
#define PHYS_MAX_TURN_PERP_FORCE    400.0f
#define PHYS_TURN_PENALTY           (1.0f + 0.15f)
#define PHYS_BRAKE_FORCE            200.0f
#define PHYS_MAX_ROLL_ANGLE         30.0f
#define PHYS_BRAKING_ROLL_ANGLE     55.0f
#define PHYS_IDEAL_ROLL_FRIC        0.35f
#define PHYS_IDEAL_ROLL_SPEED       6.0f
#define PHYS_ORIENT_TC              0.14f
#define PHYS_ORIENT_TC_AIR          0.5f
#define PHYS_GLUTE_1_COMPRESS       0.05f
#define PHYS_GLUTE_1_SPRING         1500.0f
#define PHYS_GLUTE_2_COMPRESS       0.12f
#define PHYS_GLUTE_2_SPRING         3000.0f
#define PHYS_GLUTE_2_DAMP           500.0f
#define PHYS_GLUTE_3_SPRING         10000.0f
#define PHYS_GLUTE_3_DAMP           1000.0f
#define PHYS_GLUTE_MAX_SPRING       3000.0f
#define PHYS_MAX_PENETRATION        0.20f
#define PHYS_MAX_STEP_DISTANCE      0.20f
#define PHYS_SUB_STEP_MIN           (1.0f / 240.0f)
#define PHYS_SUB_STEP_MAX           0.10f
#define PHYS_MAX_SUBSTEPS           32
#define PHYS_STOMACH_LIFT           0.33f
#define PHYS_COLLISION_TOLERANCE    0.04f     // m^2, the original's cache radius
#define PHYS_PADDLING_DURATION      0.40f
#define PHYS_MAX_PADDLING_FORCE     122.5f
#define PHYS_IDEAL_PADDLING_FRIC    0.35f
#define PHYS_MAX_PADDLING_SPEED     (60.0f / 3.6f)
#define PHYS_JUMP_BASE_G            1.5f
#define PHYS_JUMP_MAX_G             3.0f
#define PHYS_JUMP_DURATION          0.20f
#define PHYS_JUMP_HEIGHT            0.30f     // "high enough above the snow"
#define PHYS_MAX_JUMP_CHARGE        1.0f
#define PHYS_AIR_DENSITY            1.308f
#define PHYS_AIR_VISCOSITY          17.0e-6f
#define PHYS_TUX_RADIUS             0.25f     // see adjust_for_tree_collision
#define PHYS_ITEM_RADIUS            0.6f
#define PHYS_TRICK_RATE             (0.15f / 0.05f)
#define PHYS_TURN_DECAY_TC          0.2f
#define PHYS_DEG_TO_RAD             0.017453292519943295f

// Hard-coded wind from the original: 250 km/h straight down the hill.
static float const WIND_VEL[3] = { 250.0f / 3.6f, 0.0f, 0.0f };
static float const WIND_SCALE_START = 0.5f;

// Drag coefficient table (Janna, "Introduction to Fluid Mechanics", p. 308),
// logarithmic in the Reynolds number.
static float const AIR_LOG_RE[8] = { -1, 0, 1, 2, 3, 4, 5, 6 };
static float const AIR_LOG_DRAG[8] = { 2.25f, 1.35f, 0.6f, 0.0f,
                                       -0.35f, -0.45f, -0.33f, -0.9f };

// ------------------------------------------------------------------
// Vector helpers
// ------------------------------------------------------------------
static float dot3(float const a[3], float const b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void cross3(float const a[3], float const b[3], float out[3]) {
    float const x = a[1] * b[2] - a[2] * b[1];
    float const y = a[2] * b[0] - a[0] * b[2];
    float const z = a[0] * b[1] - a[1] * b[0];
    out[0] = x; out[1] = y; out[2] = z;
}

static void copy3(float const src[3], float dst[3]) {
    dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2];
}

static void scale3(float k, float const src[3], float dst[3]) {
    dst[0] = k * src[0]; dst[1] = k * src[1]; dst[2] = k * src[2];
}

static void add3(float const a[3], float const b[3], float out[3]) {
    out[0] = a[0] + b[0]; out[1] = a[1] + b[1]; out[2] = a[2] + b[2];
}

static void sub3(float const a[3], float const b[3], float out[3]) {
    out[0] = a[0] - b[0]; out[1] = a[1] - b[1]; out[2] = a[2] - b[2];
}

// Returns the magnitude; leaves a degenerate vector untouched, as the
// original's normalize_vector() does.
static float norm3(float v[3]) {
    float const m = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (!(m > 1e-13f)) {
        return 0.0f;
    }
    float const inv = 1.0f / m;
    v[0] *= inv; v[1] *= inv; v[2] *= inv;
    return m;
}

// project_into_plane(): v - (v.n)n
static void project3(float const n[3], float const v[3], float out[3]) {
    float const d = dot3(n, v);
    out[0] = v[0] - d * n[0];
    out[1] = v[1] - d * n[1];
    out[2] = v[2] - d * n[2];
}

// Rodrigues rotation, angle in degrees (the original's
// make_rotation_about_vector_matrix() conjugates a Z rotation into the axis;
// this is the same rotation, including its u=(-1,0,0) sign flip).
static void rotate3(float const axis[3], float deg, float const v[3],
                    float out[3]) {
    float const rad = deg * PHYS_DEG_TO_RAD;
    float const c = cosf(rad);
    float const s = sinf(rad);
    float const kd = dot3(axis, v);
    float kv[3];
    cross3(axis, v, kv);
    float const k = 1.0f - c;
    out[0] = v[0] * c + kv[0] * s + axis[0] * kd * k;
    out[1] = v[1] * c + kv[1] * s + axis[1] * kd * k;
    out[2] = v[2] * c + kv[2] * s + axis[2] * kd * k;
}

// Clamped linear interpolation over the drag table, like nmrcl.c:lin_interp().
static float table_interp(float const xs[8], float const ys[8], float val) {
    int i;
    if (val < xs[0]) {
        i = 0;
    } else if (val >= xs[7]) {
        i = 6;
    } else {
        for (i = 0; i < 7; i++) {
            if (val < xs[i + 1]) break;
        }
    }
    float const m = (ys[i + 1] - ys[i]) / (xs[i + 1] - xs[i]);
    return m * (val - xs[i]) + ys[i];
}

// Rotate a 3x3 basis (three vectors packed x,y,z) about one of its own axes.
static void rotate_basis(float const axis[3], float deg, float basis[9]) {
    for (int k = 0; k < 3; k++) {
        float v[3] = { basis[3 * k], basis[3 * k + 1], basis[3 * k + 2] };
        rotate3(axis, deg, v, v);
        basis[3 * k]     = v[0];
        basis[3 * k + 1] = v[1];
        basis[3 * k + 2] = v[2];
    }
}

static float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

// ------------------------------------------------------------------
// Surface state
// ------------------------------------------------------------------
static void refresh_surface(phys_t* p) {
    course_sample(p->course, p->pos[0], p->pos[2], &p->sample);

    // distance_to_plane() against the plane of the sampled triangle. The
    // plane's anchor point is (x, sample.y, z), so only the y term survives.
    p->surf_dist = p->sample.nml[1] * (p->pos[1] - p->sample.y);

    p->surf_fric_coeff = 0.0f;
    p->comp_depth = 0.0f;
    for (int k = 0; k < COURSE_TERRAIN_KINDS; k++) {
        p->surf_fric_coeff += p->sample.weight[k] * p->course->terrain[k].friction;
        p->comp_depth       += p->sample.weight[k] * p->course->terrain[k].compression;
    }
}

// adjust_surf_nml_for_roll(): lean the surface normal away from Tux while
// he is carving, proportional to turn input, grip and speed.
static void adjust_surf_nml_for_roll(phys_t const* p, float const vel[3],
                                     float fric_coeff, float const nml[3],
                                     float out[3]) {
    float v[3];
    copy3(vel, v);
    float const speed = norm3(v);

    float axis[3];
    project3(nml, v, axis);
    if (norm3(axis) < 1e-13f) {
        copy3(nml, out);
        return;
    }

    float const roll_angle = p->braking ? PHYS_BRAKING_ROLL_ANGLE
                                        : PHYS_MAX_ROLL_ANGLE;
    float const grip  = clampf(fric_coeff / PHYS_IDEAL_ROLL_FRIC, 0.0f, 1.0f);
    float const slide = clampf((speed - PHYS_MIN_TUX_SPEED) /
                               (PHYS_IDEAL_ROLL_SPEED - PHYS_MIN_TUX_SPEED),
                               0.0f, 1.0f);
    rotate3(axis, p->turn_fact * roll_angle * grip * slide, nml, out);
}

// ------------------------------------------------------------------
// Forces
// ------------------------------------------------------------------
// The wind's random walk, keyed on the game clock instead of on rand(): the
// same instant of the same hill gets the same gust. That is what makes a race
// replayable, and what makes a screenshot of a race at t=2.000s the same
// picture on every run (testkit/devtest.h). Buckets are hundredths of a
// second, coarser than any frame rate here, so the guard below is what keeps
// it to one step per frame.
static float wind_noise(float game_time) {
    uint32_t h = (uint32_t)(game_time * 100.0f) + 0x9E3779B9u;
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    h ^= h >> 15;
    h *= 0x846CA68Bu;
    h ^= h >> 16;
    return (float)h / 4294967295.0f;
}

// calc_wind_force(): quadratic drag against Tux's air speed, with the drag
// coefficient read out of the Reynolds-number table.
static void calc_wind_force(phys_t* p, float const vel[3], float game_time,
                            float out[3]) {
    float total[3];
    scale3(-1.0f, vel, total);

    if (p->windy) {
        // One random-walk step per game frame, not per physics substep.
        if (p->wind_last_time != game_time) {
            p->wind_scale += (wind_noise(game_time) - 0.5f) * 0.15f;
            p->wind_scale = clampf(p->wind_scale, 0.0f, 1.0f);
            p->wind_last_time = game_time;   // the guard's whole point
        }
        float w[3];
        scale3(p->wind_scale, WIND_VEL, w);
        add3(total, w, total);
    }

    float const air_speed = norm3(total);
    float const reynolds = PHYS_AIR_DENSITY * air_speed * PHYS_TUX_WIDTH /
                           PHYS_AIR_VISCOSITY;
    float const drag = powf(10.0f, table_interp(AIR_LOG_RE, AIR_LOG_DRAG,
                                                 log10f(reynolds)));
    float mag = 0.5f * drag * PHYS_AIR_DENSITY * (air_speed * air_speed) *
                (3.14159265358979f * PHYS_TUX_WIDTH * PHYS_TUX_WIDTH * 0.25f);
    if (mag < 0.0f) {
        mag = 0.0f;
    }
    scale3(mag, total, out);
}

// calc_spring_force(): Tux's rear end as a three-stage spring. The stage-1
// damping term really does use the stage-1 *spring* coefficient in the
// original (phys_sim.c:1177); keeping it is what gives landing its stiffness.
static void calc_spring_force(float compression, float const vel[3],
                              float const nml[3], float out[3]) {
    float spring_vel = dot3(vel, nml);

    float mag = compression < PHYS_GLUTE_1_COMPRESS ? compression
                                                    : PHYS_GLUTE_1_COMPRESS;
    mag *= PHYS_GLUTE_1_SPRING;

    float stage2 = clampf(compression - PHYS_GLUTE_1_COMPRESS, 0.0f,
                          PHYS_GLUTE_2_COMPRESS);
    mag += stage2 * PHYS_GLUTE_2_SPRING;

    float stage3 = compression - PHYS_GLUTE_2_COMPRESS - PHYS_GLUTE_1_COMPRESS;
    if (stage3 > 0.0f) mag += stage3 * PHYS_GLUTE_3_SPRING;

    float damp = compression <= PHYS_GLUTE_1_COMPRESS ? PHYS_GLUTE_1_SPRING
             : (compression <= PHYS_GLUTE_2_COMPRESS ? PHYS_GLUTE_2_DAMP
                                                     : PHYS_GLUTE_3_DAMP);
    mag -= spring_vel * damp;

    mag = clampf(mag, 0.0f, PHYS_GLUTE_MAX_SPRING);
    scale3(mag, nml, out);
}

// calc_net_force(): same terms in the same order as the original.
static void calc_net_force(phys_t* p, float game_time) {
    // The original re-samples the terrain for every force evaluation.
    refresh_surface(p);
    p->airborne = (p->surf_dist > 0.0f);

    float const* nml = p->sample.nml;
    float orig_nml[3];
    copy3(nml, orig_nml);

    float surf_nml[3];
    adjust_surf_nml_for_roll(p, p->vel, p->surf_fric_coeff, orig_nml, surf_nml);

    float net[3], tmp[3];

    net[0] = 0.0f;
    net[1] = -PHYS_EARTH_GRAV * PHYS_TUX_MASS;
    net[2] = 0.0f;

    // Normal force: only once Tux has compressed the surface.
    if (p->surf_dist <= -p->comp_depth) {
        float spring[3];
        calc_spring_force(-p->surf_dist - p->comp_depth, p->vel, surf_nml, spring);
        add3(net, spring, net);
    }

    // Jump: consumed here, held for PHYS_JUMP_DURATION.
    if (p->begin_jump) {
        p->begin_jump = false;
        if (p->surf_dist <= 0.0f) {
            p->jumping = true;
            p->jump_start = game_time;
        } else {
            p->jumping = false;
        }
    }
    if (p->jumping && (game_time - p->jump_start < PHYS_JUMP_DURATION)) {
        float const g = PHYS_JUMP_BASE_G * PHYS_TUX_MASS * PHYS_EARTH_GRAV +
                        p->jump_amt * (PHYS_JUMP_MAX_G - PHYS_JUMP_BASE_G) *
                        PHYS_TUX_MASS * PHYS_EARTH_GRAV;
        net[1] += g;
    } else {
        p->jumping = false;
    }

    // Friction, steering and braking.
    float fric_dir[3];
    copy3(p->vel, fric_dir);
    float const speed = norm3(fric_dir);
    scale3(-1.0f, fric_dir, fric_dir);

    if (p->surf_dist < 0.0f && speed > PHYS_MIN_FRICTION_SPEED) {
        float n_mag[3];
        copy3(surf_nml, n_mag);
        float mag = norm3(n_mag) * p->surf_fric_coeff;
        if (mag > PHYS_MAX_FRICTION_FORCE) mag = PHYS_MAX_FRICTION_FORCE;

        float steer = p->turn_fact * PHYS_MAX_TURN_ANGLE;
        if (fabsf(mag * sinf(steer * PHYS_DEG_TO_RAD)) > PHYS_MAX_TURN_PERP_FORCE) {
            // Clamp the sideways component instead of letting Tux slide out.
            float const ratio = PHYS_MAX_TURN_PERP_FORCE / mag;
            steer = asinf(clampf(ratio, -1.0f, 1.0f)) / PHYS_DEG_TO_RAD *
                    (p->turn_fact < 0.0f ? -1.0f : 1.0f);
        }
        rotate3(orig_nml, steer, fric_dir, tmp);
        scale3(mag * PHYS_TURN_PENALTY, tmp, tmp);
        add3(net, tmp, net);

        if (speed > PHYS_MIN_TUX_SPEED && p->braking) {
            scale3(p->surf_fric_coeff * PHYS_BRAKE_FORCE, fric_dir, tmp);
            add3(net, tmp, net);
        }
    }

    // Air resistance.
    calc_wind_force(p, p->vel, game_time, tmp);
    add3(net, tmp, net);

    // Paddling.
    if (p->paddling && (game_time - p->paddle_time >= PHYS_PADDLING_DURATION)) {
        p->paddling = false;
    }
    if (p->paddling) {
        if (p->airborne) {
            float flap[3] = { 0.0f, 0.0f, -PHYS_TUX_MASS * PHYS_EARTH_GRAV / 4.0f };
            // Applied in Tux's own frame, i.e. he paddles along his belly.
            float const* o = p->orient;
            float local[3];
            local[0] = flap[2] * o[6];
            local[1] = flap[2] * o[7];
            local[2] = flap[2] * o[8];
            add3(net, local, net);
        } else {
            float grip = p->surf_fric_coeff / PHYS_IDEAL_PADDLING_FRIC;
            if (grip > 1.0f) grip = 1.0f;
            float mag = PHYS_MAX_PADDLING_SPEED - speed;
            mag = PHYS_MAX_PADDLING_FORCE * mag / PHYS_MAX_PADDLING_SPEED * grip;
            if (mag > PHYS_MAX_PADDLING_FORCE) mag = PHYS_MAX_PADDLING_FORCE;
            if (mag < 0.0f) mag = 0.0f;
            scale3(-mag, fric_dir, tmp);
            add3(net, tmp, net);
        }
    }

    copy3(net, p->net_force);
}

// ------------------------------------------------------------------
// Collisions and pickups
// ------------------------------------------------------------------
// The original built a polyhedron per tree type and tested it against the Tux
// scene graph. We draw trees as camera-facing billboards and Tux as a handful
// of triangles, so a tree is a solid cylinder of its billboard width: same
// broad-phase radius, no polyhedra. PHYS_TUX_RADIUS is the model's own radius
// where the original used a loose 0.6 m bounding sphere.
static bool check_tree_collisions(phys_t* p, float hit[3], float* hit_diam) {
    float moved[3];
    sub3(p->pos, p->tree_cache_pos, moved);
    if (dot3(moved, moved) < PHYS_COLLISION_TOLERANCE) {
        if (p->tree_cache_hit) {
            copy3(p->tree_cache_point, hit);
            *hit_diam = p->tree_cache_diam;
        }
        return p->tree_cache_hit;
    }

    course_t const* c = p->course;
    bool hit_now = false;
    for (int i = 0; i < c->object_count; i++) {
        course_object_t const* o = &c->objects[i];
        if (o->kind != 0) {
            continue;
        }
        course_tree_type_t const* type = &c->trees[o->type_index];
        float const reach = type->diameter * 0.5f + PHYS_TUX_RADIUS;
        float const dx = o->x - p->pos[0];
        float const dz = o->z - p->pos[2];
        if (dx * dx + dz * dz > reach * reach) {
            continue;
        }
        // Trees stand on the surface, so their vertical span is height above it.
        course_sample_t s;
        course_sample(c, o->x, o->z, &s);
        if (p->pos[1] + PHYS_TUX_RADIUS < s.y ||
            p->pos[1] - PHYS_TUX_RADIUS > s.y + o->height) {
            continue;
        }
        hit[0] = o->x; hit[1] = s.y; hit[2] = o->z;
        *hit_diam = type->diameter;
        hit_now = true;
        break;
    }

    copy3(p->pos, p->tree_cache_pos);
    p->tree_cache_hit = hit_now;
    if (hit_now) {
        copy3(hit, p->tree_cache_point);
        p->tree_cache_diam = *hit_diam;
    }
    return hit_now;
}

// adjust_for_tree_collision(): bounce off the tree's near side, losing at
// least 30% of the speed and up to (1 + cos theta)^2 of it.
static bool adjust_for_tree_collision(phys_t* p) {
    float tree[3], diam = 0.0f;
    if (!check_tree_collisions(p, tree, &diam)) {
        return false;
    }

    float tree_nml[3] = { p->pos[0] - tree[0], 0.0f, p->pos[2] - tree[2] };
    if (norm3(tree_nml) < 1e-13f) {
        tree_nml[0] = 0.0f; tree_nml[1] = 0.0f; tree_nml[2] = -1.0f;
    }

    float speed = norm3(p->vel) * 0.7f;
    float const cos_theta = dot3(p->vel, tree_nml);
    if (cos_theta < 0.0f) {
        speed *= (1.0f + cos_theta);
        speed *= (1.0f + cos_theta);
        float reflect[3];
        scale3(-2.0f * dot3(p->vel, tree_nml), tree_nml, reflect);
        add3(reflect, p->vel, p->vel);
        norm3(p->vel);
    }
    if (speed < PHYS_MIN_TUX_SPEED) {
        speed = PHYS_MIN_TUX_SPEED;
    }
    scale3(speed, p->vel, p->vel);
    p->speed = speed;
    return true;
}

// check_item_collection(): the original's generous 0.6 m grab radius and the
// same vertical overlap test against the item's height.
static bool check_item_collection(phys_t* p) {
    float moved[3];
    sub3(p->pos, p->item_cache_pos, moved);
    if (dot3(moved, moved) < PHYS_COLLISION_TOLERANCE) {
        return false;
    }
    copy3(p->pos, p->item_cache_pos);

    course_t* c = p->course;
    bool got = false;
    for (int i = 0; i < c->object_count; i++) {
        course_object_t* o = &c->objects[i];
        if (o->kind != 1 || !(o->flags & COURSE_OBJ_COLLECTABLE) ||
            (o->flags & COURSE_OBJ_EATEN)) {
            continue;   // not an item, not a collectable type, or already eaten
        }
        float const reach = o->diameter * 0.5f + PHYS_ITEM_RADIUS;
        float const dx = o->x - p->pos[0];
        float const dz = o->z - p->pos[2];
        if (dx * dx + dz * dz > reach * reach) {
            continue;
        }
        course_item_type_t const* type = &c->items[o->type_index];
        course_sample_t s;
        course_sample(c, o->x, o->z, &s);
        float const base = s.y + type->above_ground;
        float const top = base + o->height;
        float const low = p->pos[1] - PHYS_ITEM_RADIUS;
        float const high = p->pos[1] + PHYS_ITEM_RADIUS;
        bool const overlap = (low >= base && low <= top) ||
                             (high >= base && high <= top) ||
                             (low <= base && high >= top);
        if (!overlap) {
            continue;
        }
        o->flags |= COURSE_OBJ_EATEN;
        got = true;
    }
    return got;
}

// Put every herring back on the hill after a restart. Collectability comes
// from the item type, so the flag can be rebuilt instead of remembered.
static void restore_items(course_t* c) {
    for (int i = 0; i < c->object_count; i++) {
        course_object_t* o = &c->objects[i];
        if (o->kind != 1) {
            continue;
        }
        if (c->items[o->type_index].collectable) {
            o->flags |= COURSE_OBJ_COLLECTABLE;
        } else {
            o->flags &= (uint8_t)~(COURSE_OBJ_COLLECTABLE | COURSE_OBJ_EATEN);
        }
    }
}

// ------------------------------------------------------------------
// Integration
// ------------------------------------------------------------------
// adjust_time_step_size(): keep any single step under MAX_STEP_DISTANCE so
// fast Tux cannot tunnel through a tree. The original floored its step at
// 0.01 s and refined it with an error estimate; the tighter floor here is what
// replaces that whole machinery.
static float sub_step_size(float const vel[3]) {
    float v[3];
    copy3(vel, v);
    float const speed = norm3(v);
    float h = PHYS_SUB_STEP_MAX;
    if (speed > 1e-6f) {
        float const limit = PHYS_MAX_STEP_DISTANCE / speed;
        if (limit < h) h = limit;
    }
    if (h < PHYS_SUB_STEP_MIN) h = PHYS_SUB_STEP_MIN;
    return h;
}

static void integrate(phys_t* p, float h, float game_time, phys_result_t* out) {
    calc_net_force(p, game_time);

    float const acc = h / PHYS_TUX_MASS;
    for (int k = 0; k < 3; k++) {
        p->vel[k] += p->net_force[k] * acc;   // semi-implicit: velocity first
        p->pos[k] += p->vel[k] * h;
    }

    // Trees are handled inside the step, not after it: at 60 km/h a whole
    // frame is several metres, which is wider than a tree.
    if (adjust_for_tree_collision(p)) out->tree_hits++;
    if (check_item_collection(p)) out->items_collected++;
}

// ------------------------------------------------------------------
// Post-step corrections (phys_sim.c: adjust_velocity/adjust_position/set_tux_pos)
// ------------------------------------------------------------------
static float adjust_velocity(phys_t* p) {
    float speed = norm3(p->vel);
    if (speed < 1e-13f) {
        float const* n = p->sample.nml;
        if (fabsf(n[0]) + fabsf(n[2]) > 1e-13f) {
            float down[3] = { 0.0f, -1.0f, 0.0f };
            project3(n, down, p->vel);
            if (norm3(p->vel) < 1e-13f) {
                p->vel[0] = 0.0f; p->vel[1] = 0.0f; p->vel[2] = -1.0f;
            }
        } else {
            p->vel[0] = 0.0f; p->vel[1] = 0.0f; p->vel[2] = -1.0f;
        }
    }
    if (speed < PHYS_MIN_TUX_SPEED) speed = PHYS_MIN_TUX_SPEED;
    scale3(speed, p->vel, p->vel);
    return speed;
}

static void adjust_position(phys_t* p) {
    if (p->surf_dist < -PHYS_MAX_PENETRATION) {
        float const push = -PHYS_MAX_PENETRATION - p->surf_dist;
        for (int k = 0; k < 3; k++) {
            p->pos[k] += push * p->sample.nml[k];
        }
    }
}

// set_tux_pos(): hold Tux inside the play width, end the race at its far end.
static void clamp_position(phys_t* p) {
    course_t const* c = p->course;
    float const bound = (c->course_width - c->play_width) * 0.5f;

    if (p->pos[0] < bound) {
        p->pos[0] = bound;
    } else if (p->pos[0] > c->course_width - bound) {
        p->pos[0] = c->course_width - bound;
    }
    if (p->pos[2] > 0.0f) {
        p->pos[2] = 0.0f;
    } else if (-p->pos[2] >= c->play_length) {
        p->pos[2] = -c->play_length;
        p->finished = true;
    }
}

// adjust_tux_zvec_for_roll(): the belly axis leans with the steering, further
// while braking.
static void zvec_for_roll(phys_t const* p, float const vel[3], float zvec[3]) {
    float axis[3];
    project3(zvec, vel, axis);
    if (norm3(axis) < 1e-13f) {
        return;
    }
    float const angle = p->braking ? PHYS_BRAKING_ROLL_ANGLE : PHYS_MAX_ROLL_ANGLE;
    rotate3(axis, p->turn_fact * angle, zvec, zvec);
}

// adjust_orientation(): the original interpolates a quaternion. Interpolating
// the three basis vectors and re-orthonormalising converges to the same pose
// at these time constants without quaternion maths.
static void adjust_orientation(phys_t* p, float dt) {
    float down[3], forward[3], right[3];

    if (p->surf_dist > 0.0f) {
        copy3(p->vel, forward);
        if (norm3(forward) < 1e-13f) {
            phys_forward(p, forward);
        }
        float const gravity[3] = { 0.0f, -1.0f, 0.0f };
        project3(forward, gravity, down);
        if (norm3(down) < 1e-13f) {
            phys_down(p, down);
        }
        zvec_for_roll(p, forward, down);
    } else {
        scale3(-1.0f, p->sample.nml, down);
        zvec_for_roll(p, p->vel, down);
        project3(p->sample.nml, p->vel, forward);
        if (norm3(forward) < 1e-13f) {
            phys_forward(p, forward);
        }
    }
    cross3(forward, down, right);
    norm3(right);

    float const target[9] = { right[0],   right[1],   right[2],
                              forward[0], forward[1], forward[2],
                              down[0],    down[1],    down[2] };

    if (!p->orient_ready) {
        for (int k = 0; k < 9; k++) p->orient[k] = target[k];
        p->orient_ready = true;
    } else {
        float const tc = p->surf_dist > 0.0f ? PHYS_ORIENT_TC_AIR : PHYS_ORIENT_TC;
        float f = dt / tc;
        if (f > 1.0f) f = 1.0f;
        for (int k = 0; k < 9; k++) {
            p->orient[k] += (target[k] - p->orient[k]) * f;
        }

        // Re-orthonormalise, keeping `down` (it carries the surface/roll).
        float d[3] = { p->orient[6], p->orient[7], p->orient[8] };
        if (norm3(d) < 1e-13f) copy3(down, d);
        float f2[3] = { p->orient[3], p->orient[4], p->orient[5] };
        project3(d, f2, f2);
        if (norm3(f2) < 1e-13f) {
            copy3(forward, f2);
            norm3(f2);
        }
        float r2[3];
        cross3(f2, d, r2);
        norm3(r2);
        for (int k = 0; k < 3; k++) {
            p->orient[k]     = r2[k];
            p->orient[3 + k] = f2[k];
            p->orient[6 + k] = d[k];
        }
    }

    // Tricks are NOT folded in here. The original rotates a copy of the
    // smoothed matrix for the model only (adjust_orientation's cob_mat), so
    // the trick never leaks back into the orientation the next frame
    // interpolates from. phys_model_basis() does the same thing.
}

// ------------------------------------------------------------------
// Controls (racing.c:135-390, calc_jump_amt())
// ------------------------------------------------------------------
// "Clear of the surface" for tricks and the flying sound: the original
// compares the body height against find_y_coord() plus JUMP_MAX_START_HEIGHT,
// not against the contact distance the force model uses.
static bool height_air(phys_t const* p) {
    return p->pos[1] > p->sample.y + PHYS_JUMP_HEIGHT;
}

static void calc_jump_amt(phys_t* p, float game_time) {
    if (p->jump_charging) {
        p->jump_amt = clampf(game_time - p->jump_charge_time, 0.0f,
                             PHYS_MAX_JUMP_CHARGE);
    } else if (p->jumping) {
        p->jump_amt *= 1.0f - (game_time - p->jump_start) / PHYS_JUMP_DURATION;
        if (p->jump_amt < 0.0f) {
            p->jump_amt = 0.0f;
        }
    } else {
        p->jump_amt = 0.0f;
    }
}

static void apply_controls(phys_t* p, phys_input_t const* in, float dt,
                           float game_time) {
    p->braking = in->brake;

    // Tricks only start while airborne, and each one runs once through.
    if (height_air(p) && in->trick) {
        if (in->left)  p->roll_left = true;
        if (in->right) p->roll_right = true;
        if (in->paddle) p->front_flip = true;
        if (p->braking) p->back_flip = true;
    }

    calc_jump_amt(p, game_time);

    if (in->jump_held && !p->jump_charging && !p->jumping) {
        p->jump_charging = true;
        p->jump_charge_time = game_time;
    }
    if (!in->jump_held && p->jump_charging) {
        p->jump_charging = false;
        p->begin_jump = true;
    }

    // Steering is an XOR in the original: both sides held means straight.
    if (in->left != in->right) {
        bool const turning_left = in->left;
        p->turn_fact = turning_left ? -1.0f : 1.0f;
        p->turn_animation += (turning_left ? -1.0f : 1.0f) * dt * PHYS_TRICK_RATE;
        p->turn_animation = clampf(p->turn_animation, -1.0f, 1.0f);
    } else {
        p->turn_fact = 0.0f;
        if (dt < PHYS_TURN_DECAY_TC) {
            p->turn_animation *= 1.0f - dt / PHYS_TURN_DECAY_TC;
        } else {
            p->turn_animation = 0.0f;
        }
    }

    // One stroke per key press; calc_net_force() ends it after the duration.
    if (in->paddle && !p->paddling) {
        p->paddling = true;
        p->paddle_time = game_time;
    }

    if (p->roll_left || p->roll_right) {
        p->barrel_roll += (p->roll_left ? -1.0f : 1.0f) * dt * PHYS_TRICK_RATE;
        if (p->barrel_roll > 1.0f || p->barrel_roll < -1.0f) {
            p->barrel_roll = 0.0f;
            p->roll_left = false;
            p->roll_right = false;
        }
    }
    if (p->front_flip || p->back_flip) {
        p->flip += (p->back_flip ? -1.0f : 1.0f) * dt * PHYS_TRICK_RATE;
        if (p->flip > 1.0f || p->flip < -1.0f) {
            p->flip = 0.0f;
            p->front_flip = false;
            p->back_flip = false;
        }
    }
}

// ------------------------------------------------------------------
// Start line (phys_sim.c:init_physical_simulation())
// ------------------------------------------------------------------
static void reset_to_start(phys_t* p) {
    course_t* c = p->course;

    p->pos[0] = c->start_x;
    p->pos[2] = c->start_z;
    refresh_surface(p);
    p->pos[1] = p->sample.y;
    p->surf_dist = 0.0f;

    // make_rotation_matrix(-90, 'x') applied to the surface normal. alglib
    // transforms row vectors, so that rotation maps (x,y,z) -> (x,z,-y):
    // Tux starts off pointing downhill, along the slope.
    float const* n = p->sample.nml;
    p->vel[0] = PHYS_INIT_TUX_SPEED * n[0];
    p->vel[1] = PHYS_INIT_TUX_SPEED * n[2];
    p->vel[2] = -PHYS_INIT_TUX_SPEED * n[1];
    p->speed = PHYS_INIT_TUX_SPEED;

    p->net_force[0] = 0.0f;
    p->net_force[1] = 0.0f;
    p->net_force[2] = 0.0f;

    p->airborne = false;
    p->finished = false;

    p->turn_fact = 0.0f;
    p->turn_animation = 0.0f;
    p->braking = false;
    p->jump_charging = false;
    p->jump_charge_time = 0.0f;
    p->begin_jump = false;
    p->jumping = false;
    p->jump_start = 0.0f;
    p->jump_amt = 0.0f;
    p->paddling = false;
    p->paddle_time = 0.0f;
    p->roll_left = false;
    p->roll_right = false;
    p->front_flip = false;
    p->back_flip = false;
    p->barrel_roll = 0.0f;
    p->flip = 0.0f;

    p->sub_left = 0.0f;
    p->wind_scale = WIND_SCALE_START;
    p->wind_last_time = -1.0f;

    // Force the first step to re-run both scans, and drop any stale hit.
    p->tree_cache_pos[0] = -999.0f;
    p->tree_cache_pos[1] = -999.0f;
    p->tree_cache_pos[2] = -999.0f;
    p->tree_cache_hit = false;
    p->item_cache_pos[0] = -999.0f;
    p->item_cache_pos[1] = -999.0f;
    p->item_cache_pos[2] = -999.0f;

    p->orient_ready = false;
    adjust_orientation(p, 0.0f);

    restore_items(c);
}

void phys_init(phys_t* p, course_t* course, bool windy) {
    memset(p, 0, sizeof *p);
    p->course = course;
    p->windy = windy;
    reset_to_start(p);
}

void phys_restart(phys_t* p) {
    reset_to_start(p);
}

// ------------------------------------------------------------------
// Frame step
// ------------------------------------------------------------------
void phys_step(phys_t* p, phys_input_t const* in, float dt, float game_time,
               phys_result_t* out) {
    memset(out, 0, sizeof *out);

    course_t* c = p->course;
    if (!c || !c->loaded || dt <= 0.0f) {
        return;
    }

    apply_controls(p, in, dt, game_time);

    // Fixed semi-implicit substeps instead of the ODE23 solver: dt is split
    // so that no single step moves Tux further than PHYS_MAX_STEP_DISTANCE,
    // and the leftover time carries into the next frame.
    float rem = p->sub_left + dt;
    for (int guard = 0; rem > 1e-4f && guard < PHYS_MAX_SUBSTEPS; guard++) {
        float h = sub_step_size(p->vel);
        if (h > rem) {
            h = rem;
        }
        integrate(p, h, game_time, out);
        rem -= h;
    }
    p->sub_left = rem;

    // The same post-step corrections the original ran once per frame.
    refresh_surface(p);
    adjust_velocity(p);
    adjust_position(p);
    clamp_position(p);
    refresh_surface(p);

    p->speed = sqrtf(dot3(p->vel, p->vel));
    adjust_orientation(p, dt);

    bool const air = height_air(p);
    out->speed = p->speed;
    out->finished = p->finished;
    out->airborne = air;
    for (int k = 0; k < COURSE_TERRAIN_KINDS; k++) {
        out->terrain_weight[k] = p->sample.weight[k];
        if (!air && out->terrain_weight[k] > 0.0f) {
            out->terrain_mask |= 1 << k;
        }
    }
    if (air) {
        out->terrain_mask = (int)PHYS_TERRAIN_AIR;
    }
}

// ------------------------------------------------------------------
// Accessors
// ------------------------------------------------------------------
float phys_speed(phys_t const* p) {
    return p->speed;
}

void phys_display_pos(phys_t const* p, float out[3]) {
    out[0] = p->pos[0];
    // The original drew the model with its belly at pos, not its centre.
    out[1] = p->pos[1] + PHYS_STOMACH_LIFT;
    out[2] = p->pos[2];
}

void phys_basis(phys_t const* p, float out[9]) {
    for (int k = 0; k < 9; k++) {
        out[k] = p->orient[k];
    }
}

void phys_down(phys_t const* p, float out[3]) {
    copy3(&p->orient[6], out);
}

void phys_forward(phys_t const* p, float out[3]) {
    copy3(&p->orient[3], out);
}

void phys_velocity(phys_t const* p, float out[3]) {
    copy3(p->vel, out);
}

float phys_surface_height(phys_t const* p, float x, float z) {
    // The cached sample belongs to p->pos; reuse it for anything inside the
    // same small radius instead of re-traversing the heightfield.
    float const dx = x - p->pos[0];
    float const dz = z - p->pos[2];
    if (dx * dx + dz * dz < PHYS_COLLISION_TOLERANCE) {
        return p->sample.y;
    }

    course_sample_t s;
    course_sample(p->course, x, z, &s);
    return s.y;
}

// The pose the model is drawn with: the smoothed basis plus the trick
// rotation, applied to a copy so the trick never accumulates. Same order as
// the original's adjust_orientation(): roll about forward, then flip about
// the (already rolled) right.
void phys_model_basis(phys_t const* p, float out[9]) {
    for (int k = 0; k < 9; k++) {
        out[k] = p->orient[k];
    }

    if (p->barrel_roll != 0.0f) {
        rotate_basis(&out[3], p->barrel_roll * 360.0f, out);
    }
    if (p->flip != 0.0f) {
        rotate_basis(&out[0], p->flip * 360.0f, out);
    }
}
