// The renderer: camera, sky, terrain, course objects, Tux.
//
// There is no GL anywhere in here. Geometry goes straight into
// SynthEngine3D's scene pipeline (scene_tri / scene_textured_tri /
// scene_point), which projects, depth-tests and rasterizes it, so the draw
// order does not matter and the camera is ours to place. What came over from
// tuxracer-0.61 is the *scene*: view.c's camera-on-a-string, and
// course_render.c's terrain plates, tree crosses and item banners.
//
// Course space and engine space differ by one reflection, which is the only
// coordinate translation in this file. The course (and everything ported
// from the original) is x across the hill, y up, z along the track, downhill
// towards -z. SynthEngine3D looks along +z. So the scene is handed to the
// engine as (x, y, -z): at yaw 0 the engine is looking straight downhill, and
// yaw stays near zero for the whole race. Every submission below is in that
// engine space; every ported formula (the camera, the clip distances, the
// tree quads) is computed in course space and reflected on the way out.
//
// Two things the original did with GL and this one deliberately does not:
//   - the six-face textured skybox becomes a CPU/PPA gradient, fog colour at
//     the projected horizon out to sky_zenith_argb at the top, plus
//     scene_point stars at night. Six 512x512 faces would be 1.5 MB of PSRAM
//     for what is, in the end, a vertical ramp.
//   - GL's per-fragment linear fog becomes per-triangle fog. Near plates are
//     textured and lit by the engine light; far ones are drawn flat in the
//     texture's mean colour already mixed with the fog. Terrain textures are
//     opaque, so a flat plate is an honest stand-in; the tree and herring
//     sprites are cut-outs, so those stay textured and fog by light level.

#include "render.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "pax_gfx.h"
#include "se_config.h"
#include "se_direct565.h"
#include "se_light.h"
#include "se_ppa.h"
#include "se_run.h"
#include "se_scene.h"
#include "se_texture.h"

#include "app.h"
#include "phys.h"
#include "tux.h"
#include "testkit/profile.h"   // the frame phase split, for the perf records

static char const TAG[] = "render";

// ------------------------------------------------------------------
// Constants
// ------------------------------------------------------------------
#define RAD_PER_DEG  0.017453292519943295f
#define DEG_PER_RAD  57.29577951308232f
#define VEC_EPS      1e-13f

// World units per terrain texture repeat. The original generated the terrain
// texture coordinates with GL object-plane texgen, s = x/TEX_SCALE,
// t = z/TEX_SCALE (textures.h: TEX_SCALE 6).
#define TERRAIN_TILE 6.0f

// view.c's camera.
#define CAMERA_DISTANCE              4.0f
#define CAMERA_ANGLE_ABOVE_SLOPE     10.0f
#define PLAYER_ANGLE_IN_CAMERA       20.0f
#define MAX_CAMERA_PITCH             40.0f
#define MIN_CAMERA_HEIGHT            1.5f
#define ABSOLUTE_MIN_CAMERA_HEIGHT   0.3f
#define ORBIT_TIME_CONSTANT          0.06f
#define ORIENT_TIME_CONSTANT         0.06f
#define MAX_INTERPOLATION_VALUE      0.3f
#define NO_INTERPOLATION_SPEED       2.0f
#define BASELINE_INTERPOLATION_SPEED 4.5f

// The original's clip_course distances (forward/backward_clip_distance,
// tree_detail_distance). Measured along z in course space.
#define FORWARD_CLIP_DISTANCE  75.0f
#define BACKWARD_CLIP_DISTANCE 10.0f
#define TREE_DETAIL_DISTANCE   20.0f

// Terrain level of detail: plate stride in nodes, by forward distance. The
// original did the same thing with a quadtree and a detail-level parameter.
#define LOD_NEAR_DIST   16.0f
#define LOD_MID_DIST    40.0f
#define LOD_NEAR_STRIDE 1
#define LOD_MID_STRIDE  2
#define LOD_FAR_STRIDE  4

// Plates this far into the fog stop being textured; beyond it they are a flat
// mix of the texture's mean colour and the fog colour.
#define TEXTURED_FOG_LIMIT 0.5f

// Floor on how far terrain is drawn, whatever the lighting preset says. A
// preset that fogs out at 15 units would otherwise leave the player running
// inside a 15-unit bubble with the sky gradient closing in around them; 24 is
// roughly the distance the near-LOD band covers on its own, so there is always
// a strip of real ground to look at.
#define MIN_DRAW_DISTANCE 24.0f

// How much of the engine's per-frame lists the course sprites may take. They
// are submitted before the terrain (a tree you are about to hit matters more
// than the ground behind it), and the engine drops what does not fit in
// submission order, so these caps are what stops a dense stand of trees from
// filling the textured list and leaving the hillside itself out of the frame.
#define SPRITE_TEX_BUDGET  1024
#define SPRITE_FLAT_BUDGET 1024

// Flat-triangle headroom held back for Tux. tux_draw() submits its own mesh
// (TUX_FACE_MAX faces, back faces culled, open sheets never culled) straight
// through scene_tri, and the engine drops whatever does not fit in the frame's
// triangle list *in submission order*. Terrain is submitted after Tux, so
// reserving room here is what guarantees Tux is never the thing that got
// dropped.
#define TUX_TRI_RESERVE 192

// Cull threshold on view-space forward depth. The engine clips geometry at the
// near plane (RENDER_NEAR_CLIP_Z 0.1), so anything appreciably behind the eye
// cannot contribute a pixel; -2 keeps a plate the camera is standing on while
// dropping the rows left behind.
#define NEAR_SKIP (-2.0f)

// Night sky (the original's draw_stars()).
// STAR_DIST has to stay inside the depth buffer's far limit, which is
// SCENE_DEPTH_SCALE = 64000 * RENDER_NEAR_CLIP_Z = 6400 units with this game's
// 0.1 near plane: further than that and a point encodes to a depth below 1 and
// is not drawn at all. 3000 is 40 times the draw distance and safely inside.
#define STAR_COUNT 512
#define STAR_DIST  3000.0f

// Sky gradient bands, and the two PPA jobs this file submits. Jobs queue and
// drain in submission order, and se_ppa_wait_job() drains up to and including
// the id it names -- so a game waits on the LAST job it submitted, not on the
// numerically highest one. JOB_SKY is the half-resolution backdrop fill
// (submitted first, before the scene); JOB_UPSCALE is the upscale back to
// full size (submitted last). The gradient bands themselves are CPU drawing
// into the layer, not PPA jobs.
#define SKY_BANDS   8
#define JOB_SKY     0u
#define JOB_UPSCALE 1u
// The flat colour behind a menu that has no race behind it. Submitted and
// waited for inside one call, so it never overlaps the two above.
#define JOB_UI      2u

// How far along the light direction the engine's point light is placed.
// se_light_t wants a position, not a direction; a point far along the course
// light's direction is the same thing for every face within draw distance,
// and far enough that the per-face centroid->light vectors are effectively
// parallel.
#define LIGHT_DISTANCE 10000.0f

// Flat colours for a terrain kind whose PNG is missing.
#define FALLBACK_ICE  0xFF9FB6C8u
#define FALLBACK_ROCK 0xFF8A8A84u
#define FALLBACK_SNOW 0xFFEDEFF5u

// Flat colours for a tree or item whose PNG is missing. The original bound
// texture id 0 in that case, i.e. drew the quad in whatever GL's unbound
// texture happened to be; a fixed colour at least says "something is here".
#define FALLBACK_TREE 0xFF4A6138u
#define FALLBACK_ITEM 0xFFB4AC9Eu

// Screen half-angles of the engine's pinhole camera: a point is on screen
// when |camera x| <= VIEW_TAN_X * z and |camera y| <= VIEW_TAN_Y_UP / _DOWN.
#define VIEW_TAN_X     (RENDER_HALF_W / RENDER_FOCAL_LEN)
#define VIEW_TAN_Y_UP  (RENDER_HORIZON_Y / RENDER_FOCAL_LEN)
#define VIEW_TAN_Y_DOWN (((float)DISPLAY_LOG_H - RENDER_HORIZON_Y) / RENDER_FOCAL_LEN)

// The original kept plyr->view.up as a stored vector that it re-assigned to
// (0,1,0) at the end of every interpolation pass, so in practice the camera
// frame is always being pulled back towards world up.
static float const WORLD_UP[3] = { 0.0f, 1.0f, 0.0f };

// Half-resolution scene buffer, allocated once for the whole session.
static se_ppa_layer_t s_layer;
static bool           s_layer_tried;
static bool           s_layer_ok;
static bool           s_ppa_ok;   // se_ppa_init() worked: fills are available

// The frozen hill a menu is opened over, cached in that same layer (see
// render_backdrop() at the end of this file). s_backdrop_force_half makes
// render_frame() draw into the layer even when the race renders at full
// resolution, because the layer is where the cached picture lives.
static bool  s_backdrop_valid;
static float s_backdrop_pos[3];
static bool  s_backdrop_force_half;

static void backdrop_invalidate(void) {
    s_backdrop_valid = false;
}

// ------------------------------------------------------------------
// Vector helpers (the same set main/phys.c uses)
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
    if (!(m > VEC_EPS)) {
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

// Rodrigues rotation, angle in degrees. Stands in for the original's
// make_rotation_about_vector_matrix() + transform_vector().
static void rotate3(float const axis[3], float deg, float const v[3], float out[3]) {
    float const rad = deg * RAD_PER_DEG;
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

static float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static uint32_t mix_argb(uint32_t a, uint32_t b, float t) {
    t = clampf(t, 0.0f, 1.0f);
    uint32_t const r = (uint32_t)(((float)((a >> 16) & 0xFF) * (1.0f - t)) +
                                  ((float)((b >> 16) & 0xFF) * t) + 0.5f);
    uint32_t const g = (uint32_t)(((float)((a >> 8) & 0xFF) * (1.0f - t)) +
                                  ((float)((b >> 8) & 0xFF) * t) + 0.5f);
    uint32_t const bl = (uint32_t)(((float)(a & 0xFF) * (1.0f - t)) +
                                   ((float)(b & 0xFF) * t) + 0.5f);
    return 0xFF000000u | (r << 16) | (g << 8) | bl;
}

// ------------------------------------------------------------------
// Quaternions (alglib's, which is what view.c was calling)
// ------------------------------------------------------------------
//
// alglib stores every matrix it hands around transposed: transform_vector()
// computes m^T v, and make_change_of_basis_matrix() puts its three basis
// vectors into the *rows*. So "the matrix for basis x,y,z" is the matrix whose
// rows are x, y and z, and make_matrix_from_quaternion() is the ordinary
// R(q)^T of that. Row 1 is the up vector, row 2 the negative view direction,
// exactly as interpolate_view_frame() reads them out. That round trip is what
// quat_from_basis() and quat_basis_up()/quat_basis_dir() replace.

typedef struct { float x, y, z, w; } quat_t;

// make_quaternion_from_matrix() on a matrix whose rows are a, b and c.
static quat_t quat_from_basis(float const a[3], float const b[3], float const c[3]) {
    quat_t q = { 0.0f, 0.0f, 0.0f, 0.0f };
    float const tr = a[0] + b[1] + c[2];
    if (tr > 0.0f) {
        float s = sqrtf(tr + 1.0f);
        q.w = 0.5f * s;
        s = 0.5f / s;
        q.x = (b[2] - c[1]) * s;
        q.y = (c[0] - a[2]) * s;
        q.z = (a[1] - b[0]) * s;
        return q;
    }
    static int const nxt[3] = { 1, 2, 0 };
    int i = 0;
    if (b[1] > a[0]) i = 1;
    if (c[2] > ((i == 0) ? a[0] : (i == 1) ? b[1] : c[2])) i = 2;
    int const j = nxt[i], k = nxt[j];
    float const di = (i == 0) ? a[0] : (i == 1) ? b[1] : c[2];
    float const dj = (j == 0) ? a[0] : (j == 1) ? b[1] : c[2];
    float const dk = (k == 0) ? a[0] : (k == 1) ? b[1] : c[2];
    float s = sqrtf(di - dj - dk + 1.0f);
    float* const comp[3] = { &q.x, &q.y, &q.z };
    *comp[i] = 0.5f * s;
    if (s > 0.0f) {
        s = 0.5f / s;
        q.w = (((j == 0 ? a[k] : (j == 1 ? b[k] : c[k])) -
                (k == 0 ? a[j] : (k == 1 ? b[j] : c[j]))) * s);
        *comp[j] = (((i == 0 ? a[j] : (i == 1 ? b[j] : c[j])) +
                     (j == 0 ? a[i] : (j == 1 ? b[i] : c[i]))) * s);
        *comp[k] = (((i == 0 ? a[k] : (i == 1 ? b[k] : c[k])) +
                     (k == 0 ? a[i] : (k == 1 ? b[i] : c[i]))) * s);
    }
    return q;
}

static void quat_basis_dir(quat_t q, float out[3]) {
    out[0] = -2.0f * (q.x * q.z + q.y * q.w);
    out[1] = -2.0f * (q.y * q.z - q.x * q.w);
    out[2] = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
}

// make_rotation_quaternion(): the shortest rotation that carries s onto t.
static quat_t quat_rot_between(float const s[3], float const t[3]) {
    float u[3];
    cross3(s, t, u);
    float const m = sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
    if (m < VEC_EPS) {
        quat_t const same = { 0.0f, 0.0f, 0.0f, 1.0f };
        return same;
    }
    float const cosphi = dot3(s, t);
    float const sp = sqrtf((1.0f - cosphi) * 0.5f);
    float const cp = sqrtf((1.0f + cosphi) * 0.5f);
    float const inv = sp / m;
    quat_t q;
    q.x = u[0] * inv; q.y = u[1] * inv; q.z = u[2] * inv; q.w = cp;
    return q;
}

// rotate_vector(): q v q^-1, in the form alglib uses (t = 2 q x v).
static void quat_rotate(quat_t q, float const v[3], float out[3]) {
    float t[3];
    t[0] = 2.0f * (q.y * v[2] - q.z * v[1]);
    t[1] = 2.0f * (q.z * v[0] - q.x * v[2]);
    t[2] = 2.0f * (q.x * v[1] - q.y * v[0]);
    out[0] = v[0] + q.w * t[0] + (q.y * t[2] - q.z * t[1]);
    out[1] = v[1] + q.w * t[1] + (q.z * t[0] - q.x * t[2]);
    out[2] = v[2] + q.w * t[2] + (q.x * t[1] - q.y * t[0]);
}

// interpolate_quaternions().
static quat_t quat_slerp(quat_t p, quat_t q, float alpha) {
    float cosphi = p.x * q.x + p.y * q.y + p.z * q.z + p.w * q.w;
    if (cosphi < 0.0f) {
        q.x = -q.x; q.y = -q.y; q.z = -q.z; q.w = -q.w;
        cosphi = -cosphi;
    }
    if (1.0f - cosphi > VEC_EPS) {
        float const phi = acosf(clampf(cosphi, -1.0f, 1.0f));
        float const sn = sinf(phi);
        float const ka = sinf((1.0f - alpha) * phi) / sn;
        float const kb = sinf(alpha * phi) / sn;
        quat_t r;
        r.x = ka * p.x + kb * q.x;
        r.y = ka * p.y + kb * q.y;
        r.z = ka * p.z + kb * q.z;
        r.w = ka * p.w + kb * q.w;
        return r;
    }
    quat_t r;
    r.x = p.x + alpha * (q.x - p.x);
    r.y = p.y + alpha * (q.y - p.y);
    r.z = p.z + alpha * (q.z - p.z);
    r.w = p.w + alpha * (q.w - p.w);
    // Normalize as a quaternion. Handing it to norm3() instead normalizes only
    // x/y/z and leaves w alone, which is no longer a unit quaternion and no
    // longer a rotation. That shortcut only bites when p and q are the same
    // quaternion -- once the camera has converged, or a frame drawn with
    // dt == 0 -- which is exactly the case the second pass of the camera filter
    // is always in.
    float const m = sqrtf(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
    if (m > VEC_EPS) {
        float const inv = 1.0f / m;
        r.x *= inv; r.y *= inv; r.z *= inv; r.w *= inv;
    }
    return r;
}

// ------------------------------------------------------------------
// Face shading, for the colours this file computes itself
// ------------------------------------------------------------------
//
// se_light_face_shade() is not part of the engine's public API: the scene
// pipeline calls it internally for every triangle it accepts. Anything drawn
// as a flat fill (the sky gradient, the CPU fog wedge) or as an unlit
// scene_point (the stars) has to be shaded here instead, so that the game's
// tint and the terrain's flat far plates land on the same colour as the
// engine would have produced for the equivalent face.
//
// s_floor/s_range/s_light_pos are this file's copy of what se_light_set()
// installed in the engine, so the CPU-drawn colours land on the same values.
static bool  s_light_on;
static float s_floor, s_range;
static float s_light_pos[3];
// The same light as a direction. se_light_t only takes a position, so the
// per-centroid vectors are effectively this one vector; a game that lights
// something by hand (Tux's specular term, see tux.c) needs the direction.
static float s_light_dir[3];

static float face_shade(float const p0[3], float const p1[3], float const p2[3],
                        float const cam[3], bool two_sided) {
    float const ux = p1[0] - p0[0], uy = p1[1] - p0[1], uz = p1[2] - p0[2];
    float const vx = p2[0] - p0[0], vy = p2[1] - p0[1], vz = p2[2] - p0[2];
    float const nx = uy * vz - uz * vy;
    float const ny = uz * vx - ux * vz;
    float const nz = ux * vy - uy * vx;
    float const cx = (p0[0] + p1[0] + p2[0]) * (1.0f / 3.0f);
    float const cy = (p0[1] + p1[1] + p2[1]) * (1.0f / 3.0f);
    float const cz = (p0[2] + p1[2] + p2[2]) * (1.0f / 3.0f);
    float const lx = s_light_pos[0] - cx;
    float const ly = s_light_pos[1] - cy;
    float const lz = s_light_pos[2] - cz;
    float const denom2 = (nx * nx + ny * ny + nz * nz) * (lx * lx + ly * ly + lz * lz);
    if (denom2 < 1e-24f) {
        return 1.0f;
    }
    float ndotl = nx * lx + ny * ly + nz * lz;
    if (two_sided && (nx * (cam[0] - cx) + ny * (cam[1] - cy) + nz * (cam[2] - cz)) < 0.0f) {
        ndotl = -ndotl;
    }
    float d = ndotl / sqrtf(denom2);
    if (d < 0.0f) {
        d = 0.0f;
    }
    return s_floor + s_range * d;
}

// se_light_shade_tri(): scale RGB by a face shade, keep alpha as the engine does.
static uint32_t shade_argb(uint32_t argb, float shade) {
    uint32_t const r = (uint32_t)((float)((argb >> 16) & 0xFF) * shade);
    uint32_t const g = (uint32_t)((float)((argb >> 8) & 0xFF) * shade);
    uint32_t const b = (uint32_t)((float)(argb & 0xFF) * shade);
    return (argb & 0xFF000000u) | (r << 16) | (g << 8) | b;
}

// The scene tint (se_scene_set_tint) on a colour that will never pass through
// the scene pipeline: the CPU sky bands and the stars, because scene_point is
// neither lit nor tinted. Never call this for a value handed to scene_tri(),
// which the engine tints by itself.
static uint32_t tint_argb(render_t const* r, uint32_t argb) {
    uint32_t const rg = (uint32_t)(r->tint_rg + 0.5f);
    uint32_t const bl = (uint32_t)(r->tint_b + 0.5f);
    if (rg >= 32u && bl >= 32u) {
        return argb;
    }
    uint32_t const tr = ((argb >> 16) & 0xFFu) * rg / 32u;
    uint32_t const tg = ((argb >> 8) & 0xFFu) * rg / 32u;
    uint32_t const tb = (argb & 0xFFu) * bl / 32u;
    return (argb & 0xFF000000u) | (tr << 16) | (tg << 8) | tb;
}

// Rec. 709 luma of a 0..255 rgb triple: the one number the fog colour and the
// light strengths are compared through.
static float rgb_lum(float const c[3]) {
    return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
}

// ------------------------------------------------------------------
// Lighting presets -> engine parameters
// ------------------------------------------------------------------
//
// The course presets are authored for OpenGL's fixed-function model: a
// directional light plus a constant ambient, both multiplied into the
// material colour. The engine's model is shade = (1 - brightness) +
// brightness * d, with the game's colour standing in for "this material at
// ambient + diffuse, fully lit". So
//
//     brightness = diffuse / (ambient + diffuse)
//
// with each term's strength taken as its luma. What is left over is the
// *ratio* between the channels: a course lit with a blue ambient has a bluer
// floor than ceiling, and se_scene_set_tint() is exactly a pair of per-channel
// multipliers, so that cast gets baked there instead of into every terrain and
// sprite colour this file would otherwise have to carry.
static void derive_lighting(render_t* r) {
    course_lighting_t const* l = &r->light;

    float const a_lum = rgb_lum(l->ambient);
    float const d_lum = rgb_lum(l->diffuse);
    float const total_lum = a_lum + d_lum;
    r->brightness = total_lum > VEC_EPS ? clampf(d_lum / total_lum, 0.0f, 1.0f) : 0.0f;

    float total[3];
    for (int k = 0; k < 3; k++) {
        total[k] = l->ambient[k] + l->diffuse[k];
    }
    float max_total = total[0];
    for (int k = 1; k < 3; k++) {
        if (total[k] > max_total) max_total = total[k];
    }
    if (!(max_total > VEC_EPS)) {
        max_total = 1.0f;
    }
    // Normalise so the strongest channel keeps all of its colour and the other
    // two are scaled by the same ratio. Red and green share one factor because
    // the engine tints them with one multiplier.
    r->tint_rg = clampf((total[0] + total[1]) * 16.0f / max_total, 0.0f, 32.0f);
    r->tint_b = clampf(total[2] * 32.0f / max_total, 0.0f, 32.0f);

    r->fog_on = l->fog_on;
    r->fog_start = l->fog_start;
    r->fog_end = l->fog_end;
    r->draw_distance = l->draw_distance;
    r->fog_rgb[0] = (float)((l->fog_argb >> 16) & 0xFF);
    r->fog_rgb[1] = (float)((l->fog_argb >> 8) & 0xFF);
    r->fog_rgb[2] = (float)(l->fog_argb & 0xFF);
    r->fog_lum = rgb_lum(r->fog_rgb);
}

// GL's linear fog, evaluated for one face: 0 = clear, 1 = fully fogged. The
// presets disagree about where fog starts (cloudy_ridge starts it at -10, in
// front of the eye), so the span is not assumed positive.
static float fog_factor(render_t const* r, float dist) {
    if (!r->fog_on) {
        return 0.0f;
    }
    float const span = r->fog_end - r->fog_start;
    if (!(span > VEC_EPS)) {
        return 1.0f;
    }
    return clampf((dist - r->fog_start) / span, 0.0f, 1.0f);
}

// Install the frame's light. The preset's light_dir is a *course space*
// direction towards the light, fixed in the course rather than following the
// camera: the original called setup_view_matrix() before setup_course_lighting(),
// so GL multiplied the authored (w == 0) position by the view matrix, which is
// what a world-space direction looks like in eye space. The engine wants a
// position, not a direction, so the light sits LIGHT_DISTANCE along that
// direction from the eye -- near enough that every face inside draw_distance
// sees effectively parallel centroid->light vectors, i.e. the directional
// light the course asked for.
static void apply_scene_light(render_t const* r, float const eye[3]) {
    if (!r->light.light_on) {
        se_light_set(NULL);
        s_light_on = false;
        s_floor = 1.0f;
        s_range = 0.0f;
        s_light_pos[0] = eye[0];
        s_light_pos[1] = eye[1];
        s_light_pos[2] = eye[2];
        return;
    }
    se_light_t light;
    light.x = eye[0] + r->light.light_dir[0] * LIGHT_DISTANCE;
    light.y = eye[1] + r->light.light_dir[1] * LIGHT_DISTANCE;
    light.z = eye[2] - r->light.light_dir[2] * LIGHT_DISTANCE;   // course -> engine
    light.brightness = r->brightness;
    // Terrain plates, tree quads and item banners are submitted with mixed
    // winding (and a tree quad is visible from both sides), so orient each
    // normal towards the eye instead of relying on a winding convention.
    light.two_sided = true;
    se_light_set(&light);
    s_light_on = true;
    s_floor = 1.0f - r->brightness;
    s_range = r->brightness;
    s_light_pos[0] = light.x;
    s_light_pos[1] = light.y;
    s_light_pos[2] = light.z;

    // Engine space, like s_light_pos: the z axis is what a course direction
    // negates on the way in. Normalized so a caller can dot against it no
    // matter what length its own vectors have.
    float const ll = sqrtf(r->light.light_dir[0] * r->light.light_dir[0] +
                           r->light.light_dir[1] * r->light.light_dir[1] +
                           r->light.light_dir[2] * r->light.light_dir[2]);
    if (ll > VEC_EPS) {
        s_light_dir[0] = r->light.light_dir[0] / ll;
        s_light_dir[1] = r->light.light_dir[1] / ll;
        s_light_dir[2] = -r->light.light_dir[2] / ll;
    } else {
        s_light_dir[0] = 0.0f;
        s_light_dir[1] = 1.0f;
        s_light_dir[2] = 0.0f;
    }
}

// ------------------------------------------------------------------
// Camera: view.c's camera-on-a-string
// ------------------------------------------------------------------
//
// All of this is course space (x across the hill, y up, z along the track,
// downhill towards -z), because that is what the formulas were written in and
// what physics produces. The reflection to engine space happens once, in
// render_frame(), on the way into se_scene.
//
// alpha is view.c's min(MAX_INTERPOLATION_VALUE, 1 - exp(-dt/time_constant)).
// Two cases are worth stating out loud:
//   - dt == 0 (a paused or menu frame) gives alpha 0, which is *not* "frozen":
//     interpolate_view_pos() still re-anchors the camera at Tux with the
//     direction it already had, which is the right thing for a still screen.
//   - time_constant == +inf (Tux slower than NO_INTERPOLATION_SPEED, where the
//     original's 1 / max(0, ...) overflows) also gives alpha 0, i.e. the
//     camera keeps its orientation and drags along behind Tux. That is what
//     the original did at low speed, and it is why the camera stops hunting
//     when Tux is crawling.
static float interp_alpha(float dt, float time_constant) {
    if (!(dt > 0.0f) || isinf(time_constant)) {
        return 0.0f;
    }
    if (!(time_constant > 0.0f)) {
        return MAX_INTERPOLATION_VALUE;
    }
    return clampf(1.0f - expf(-dt / time_constant), 0.0f, MAX_INTERPOLATION_VALUE);
}

// interpolate_view_pos(): move the camera to the new player position while
// rotating its offset vector (as a quaternion about world up) towards the
// offset the fresh camera would have had. Then re-limit that offset to
// max_vec_angle from the horizontal, and put the camera back at `dist` along
// it. plyr1 is the player position the *old* camera was anchored to, which is
// what makes FOLLOW mode lag and BEHIND mode not.
static void interp_view_pos(float const plyr1[3], float const plyr2[3],
                            float const pos1[3], float const pos2[3],
                            float dist, float alpha, float out[3]) {
    float vec1[3], vec2[3];
    sub3(pos1, plyr1, vec1);
    sub3(pos2, plyr2, vec2);
    norm3(vec1);
    norm3(vec2);

    quat_t q = quat_slerp(quat_rot_between(WORLD_UP, vec1),
                          quat_rot_between(WORLD_UP, vec2), alpha);
    quat_rotate(q, WORLD_UP, vec2);

    // Constrain the angle with the x-z plane: theta is the offset's elevation
    // above the horizontal, and the camera may not look down steeper than
    // MAX_CAMERA_PITCH. Pull it back up about the vertical axis it swings on.
    float const theta = DEG_PER_RAD *
        ((float)M_PI / 2.0f - acosf(clampf(dot3(vec2, WORLD_UP), -1.0f, 1.0f)));
    if (theta > MAX_CAMERA_PITCH) {
        float axis[3];
        cross3(WORLD_UP, vec2, axis);
        if (norm3(axis) > VEC_EPS) {
            float lifted[3];
            rotate3(axis, theta - MAX_CAMERA_PITCH, vec2, lifted);
            memcpy(vec2, lifted, sizeof(vec2));
        }
    }

    scale3(dist, vec2, out);
    add3(plyr2, out, out);
}

// interpolate_view_frame(): the orientation filter. dir_in is this frame's
// freshly built view direction on entry and the filtered one on the way out.
// up is always world up: view.c re-assigned its stored up vector to (0,1,0)
// after every pass, so the up half of the frame is never actually filtered,
// which is why the derived basis below comes straight from dir.
static void interp_view_frame(float const dir1[3], float const dir_in[3],
                              float alpha, float out[3]) {
    float z1[3], y1[3], x1[3];
    float z2[3], y2[3], x2[3];

    scale3(-1.0f, dir1, z1);
    norm3(z1);
    project3(z1, WORLD_UP, y1);
    norm3(y1);
    cross3(y1, z1, x1);
    quat_t const q1 = quat_from_basis(x1, y1, z1);

    scale3(-1.0f, dir_in, z2);
    norm3(z2);
    project3(z2, WORLD_UP, y2);
    norm3(y2);
    cross3(y2, z2, x2);
    quat_t const q2 = quat_from_basis(x2, y2, z2);

    quat_basis_dir(quat_slerp(q1, q2, alpha), out);
    norm3(out);
}

// One camera update, i.e. update_view() plus the part of setup_view_matrix()
// that picks the basis. The engine does not get to roll, so pitch and yaw are
// all that survive into se_scene -- but the basis is still derived the way the
// engine derives it (up = world up with the forward component removed, right
// = up x forward) so what this file culls with is exactly what the engine
// projects.
static void update_camera(render_t* r, phys_t const* p, float dt) {
    float plyr[3];
    phys_display_pos(p, plyr);

    float vel[3];
    phys_velocity(p, vel);
    float const speed = norm3(vel);   // vel is now vel_dir

    float tc_mult = 1.0f / clampf((speed - NO_INTERPOLATION_SPEED) /
                                  (BASELINE_INTERPOLATION_SPEED - NO_INTERPOLATION_SPEED),
                                  0.0f, 1.0f);

    // Vector from Tux to the camera: CAMERA_ANGLE_ABOVE_SLOPE above the slope,
    // then PLAYER_ANGLE_IN_CAMERA back down again, so the camera looks a
    // little down the hill from just above and behind.
    float const ang = (r->course->angle_deg - CAMERA_ANGLE_ABOVE_SLOPE +
                       PLAYER_ANGLE_IN_CAMERA) * RAD_PER_DEG;
    float view_vec[3] = { 0.0f, CAMERA_DISTANCE * sinf(ang), CAMERA_DISTANCE * cosf(ang) };

    float view_pt[3], view_dir[3];
    bool const above = (r->cam_mode == RENDER_CAM_ABOVE);

    if (!above) {
        // Swing that vector around so the camera sits behind wherever Tux is
        // headed: the shortest rotation from -z onto the velocity flattened
        // into the horizontal plane. A degenerate velocity (straight up or
        // down) leaves the rotation as the identity, as in the original.
        float const mz[3] = { 0.0f, 0.0f, -1.0f };
        float vel_proj[3];
        project3(WORLD_UP, vel, vel_proj);
        norm3(vel_proj);
        float spun[3];
        quat_rotate(quat_rot_between(mz, vel_proj), view_vec, spun);
        memcpy(view_vec, spun, sizeof(view_vec));
    }

    add3(plyr, view_vec, view_pt);

    float ycoord = phys_surface_height(p, view_pt[0], view_pt[2]);
    if (view_pt[1] < ycoord + MIN_CAMERA_HEIGHT) {
        view_pt[1] = ycoord + MIN_CAMERA_HEIGHT;
    }

    if (r->cam_ready && !above) {
        // Twice, for the second-order filter view.c wanted.
        float const alpha = interp_alpha(dt, ORBIT_TIME_CONSTANT * tc_mult);
        for (int i = 0; i < 2; i++) {
            float filtered[3];
            // FOLLOW interpolates from the player position the previous camera
            // was anchored to; BEHIND re-anchors from Tux's own position, which
            // is why BEHIND hugs Tux and FOLLOW swings wide on a corner.
            interp_view_pos(r->plyr_pos, plyr, r->cam, view_pt,
                            CAMERA_DISTANCE, alpha, filtered);
            memcpy(view_pt, filtered, sizeof(view_pt));
        }
    }

    if (!above) {
        ycoord = phys_surface_height(p, view_pt[0], view_pt[2]);
        if (view_pt[1] < ycoord + ABSOLUTE_MIN_CAMERA_HEIGHT) {
            view_pt[1] = ycoord + ABSOLUTE_MIN_CAMERA_HEIGHT;
        }
    }

    // Look at Tux from wherever the camera ended up, tipped by the same angle
    // the offset was tipped by.
    sub3(view_pt, plyr, view_vec);
    if (above) {
        float const x_axis[3] = { 1.0f, 0.0f, 0.0f };
        rotate3(x_axis, PLAYER_ANGLE_IN_CAMERA, view_vec, view_dir);
    } else {
        float axis[3];
        cross3(WORLD_UP, view_vec, axis);
        norm3(axis);
        rotate3(axis, PLAYER_ANGLE_IN_CAMERA, view_vec, view_dir);
    }
    scale3(-1.0f, view_dir, view_dir);
    // view_dir is CAMERA_DISTANCE long here. Everything downstream -- r->fwd,
    // the clip-distance math, the pitch read off the engine-space forward
    // vector -- wants a unit direction, and the orientation filter normalizes
    // its own output, so this is the one route to r->dir that does not: the
    // first frame after render_open() or render_reset_camera(). Without it a
    // fresh camera reads as pitch 90 and the sky fill eats the whole frame.
    norm3(view_dir);

    if (r->cam_ready && !above) {
        float const alpha = interp_alpha(dt, ORIENT_TIME_CONSTANT);
        for (int i = 0; i < 2; i++) {
            float smoothed[3];
            interp_view_frame(r->dir, view_dir, alpha, smoothed);
            memcpy(view_dir, smoothed, sizeof(view_dir));
        }
    }

    memcpy(r->cam, view_pt, sizeof(r->cam));
    memcpy(r->dir, view_dir, sizeof(r->dir));
    memcpy(r->plyr_pos, plyr, sizeof(r->plyr_pos));
    r->cam_ready = true;

    // Course-space viewing basis: forward along dir, up = world up minus its
    // own forward component, right = dir x up. (In engine space the same basis
    // is right = up x forward; the reflection flips the cross product's order,
    // which is the only place the two spaces differ here.)
    memcpy(r->fwd, view_dir, sizeof(r->fwd));
    project3(view_dir, WORLD_UP, r->up);
    norm3(r->up);
    cross3(r->fwd, r->up, r->right);
    norm3(r->right);

    // What se_scene wants: yaw about +y and pitch about +x, both read off the
    // engine-space forward vector, whose y component is -sin(pitch) exactly.
    float fwd_e[3];
    fwd_e[0] = view_dir[0];
    fwd_e[1] = view_dir[1];
    fwd_e[2] = -view_dir[2];
    r->pitch = asinf(clampf(fwd_e[1] * -1.0f, -1.0f, 1.0f));
    r->yaw = atan2f(fwd_e[0], fwd_e[2]);
    r->roll = 0.0f;
}

void render_camera_pos(render_t const* r, float out[3]) {
    out[0] = r->cam[0];
    out[1] = r->cam[1];
    out[2] = r->cam[2];
}

// Engine-space unit vector towards the course light, for the one thing this
// game shades itself instead of handing to the engine (tux.c's specular).
// False when the preset has no light, which is the caller's cue to skip the
// term rather than light a face the engine is about to draw unlit.
bool render_light_dir(float out[3]) {
    if (!s_light_on) {
        return false;
    }
    out[0] = s_light_dir[0];
    out[1] = s_light_dir[1];
    out[2] = s_light_dir[2];
    return true;
}

// ------------------------------------------------------------------
// Textures and the half-resolution layer
// ------------------------------------------------------------------
//
// Every texture path in course.dat is relative to where graceloader unpacked
// the app, so it goes through app_asset_path() and nothing is hardcoded.
//
// None of them can be SE_TEXTURE_INTERNAL: that flag is for small textures
// that fit in internal SRAM alongside everything else the engine keeps there,
// and the terrain sheets are 256x256 opaque = 128 KB of RGB565 each. The
// sprites (tree, shrub, herring, flag, start, finish) are cut-outs, so their
// holes are free: the textured pass skips a cut-out texel whether or not
// SE_TRI_BLEND is set, which is what makes a tree cross look like a tree.
static se_texture_t* load_tex(char const* rel) {
    if (rel == NULL || rel[0] == '\0') {
        return NULL;
    }
    char path[COURSE_PATH_MAX + 64];
    app_asset_path(path, sizeof(path), rel);
    se_texture_t* tex = se_texture_load(path, 0u);
    if (tex == NULL) {
        ESP_LOGW(TAG, "texture %s missing or unusable", path);
    }
    return tex;
}

// The half-resolution scene buffer, allocated once. Half size in each
// direction (scene_set_render_scale(2) draws into exactly that), same format
// and orientation as the engine's own framebuffers so the PPA upscale is a
// plain scaled blit. 800x480 logical -> 400x240 -> 192 KB of PSRAM.
static void ensure_layer(void) {
    if (s_layer_tried) {
        return;
    }
    s_layer_tried = true;
    if (!se_ppa_init()) {
        ESP_LOGW(TAG, "no PPA: half-resolution rendering unavailable");
        return;
    }
    s_ppa_ok = true;
    se_display_info_t info;
    se_display_info(&info);
    s_layer_ok = se_ppa_layer_alloc(&s_layer, DISPLAY_LOG_W / 2, DISPLAY_LOG_H / 2,
                                    info.pax_format, info.reversed, info.orientation);
    if (s_layer_ok) {
        se_ppa_layer_flush(&s_layer);
        ESP_LOGI(TAG, "half-resolution layer: %dx%d",
                 DISPLAY_LOG_W / 2, DISPLAY_LOG_H / 2);
    }
}

// A course's lighting preset is chosen by the race options menu, so an
// unknown name here is not fatal: fall back to the first preset and carry on.
static void pick_lighting(render_t* r, char const* name) {
    if (name != NULL && course_lighting_load(name, &r->light)) {
        return;
    }
    char const* first = course_lighting_name(0);
    if (first != NULL && course_lighting_load(first, &r->light)) {
        return;
    }
    // No preset file readable at all: keep something sane rather than a
    // zeroed struct, which would mean an unlit scene with fog spanning 0..0.
    ESP_LOGE(TAG, "no lighting preset readable");
    memset(&r->light, 0, sizeof(r->light));
    r->light.present = true;
    r->light.light_on = false;
    r->light.draw_distance = FORWARD_CLIP_DISTANCE;
    r->light.fog_argb = 0xFFFFFFFFu;
    r->light.sky_zenith_argb = 0xFF808080u;
}

bool render_open(render_t* r, course_t const* course, char const* lighting_name) {
    if (r == NULL || course == NULL || !course->loaded) {
        return false;
    }
    render_close(r);
    r->course = course;
    pick_lighting(r, lighting_name);
    derive_lighting(r);

    for (int k = 0; k < COURSE_TERRAIN_KINDS; k++) {
        r->terrain[k] = load_tex(course->terrain[k].texture);
        if (r->terrain[k] != NULL) {
            // Mean colour of the sheet, which is what a plate that has faded
            // fully into the fog is drawn in.
            r->terrain_flat[k] = r->terrain[k]->mean_argb;
        } else {
            r->terrain_flat[k] = (k == 1) ? FALLBACK_ROCK :
                                 (k == 2) ? FALLBACK_SNOW : FALLBACK_ICE;
        }
    }
    for (int k = 0; k < COURSE_TREE_TYPES_MAX; k++) {
        r->tree[k] = course->trees[k].present ? load_tex(course->trees[k].texture) : NULL;
    }
    for (int k = 0; k < COURSE_ITEM_TYPES_MAX; k++) {
        r->item[k] = course->items[k].present ? load_tex(course->items[k].texture) : NULL;
    }

    ensure_layer();
    r->cam_mode = RENDER_CAM_BEHIND;
    r->half_on = true;
    r->half_ok = s_layer_ok;
    r->cam_ready = false;
    memset(r->plyr_pos, 0, sizeof(r->plyr_pos));
    backdrop_invalidate();

    ESP_LOGI(TAG, "course %s: %d objects, lighting %s, fog %s %.0f..%.0f, brightness %.2f, tint %d/%d",
             course->slug, course->object_count, r->light.name,
             r->fog_on ? "on" : "off", r->fog_start, r->fog_end,
             r->brightness, (int)(r->tint_rg + 0.5f), (int)(r->tint_b + 0.5f));
    return true;
}

void render_close(render_t* r) {
    if (r == NULL) {
        return;
    }
    // Safe after a zeroed render_t, and only textures are reclaimed: the
    // half-resolution layer is shared for the whole session.
    for (int k = 0; k < COURSE_TERRAIN_KINDS; k++) {
        se_texture_unload(r->terrain[k]);
        r->terrain[k] = NULL;
    }
    for (int k = 0; k < COURSE_TREE_TYPES_MAX; k++) {
        se_texture_unload(r->tree[k]);
        r->tree[k] = NULL;
    }
    for (int k = 0; k < COURSE_ITEM_TYPES_MAX; k++) {
        se_texture_unload(r->item[k]);
        r->item[k] = NULL;
    }
    r->course = NULL;
    r->cam_ready = false;
    backdrop_invalidate();
}

bool render_set_lighting(render_t* r, char const* name) {
    if (r == NULL || name == NULL) {
        return false;
    }
    if (!course_lighting_load(name, &r->light)) {
        return false;
    }
    derive_lighting(r);
    // A different preset is a different picture of the same hill.
    backdrop_invalidate();
    return true;
}

void render_set_half_res(render_t* r, bool on) {
    if (r == NULL) {
        return;
    }
    r->half_on = on;
    r->half_ok = on && s_layer_ok;
}

bool render_half_res(render_t const* r) {
    return (r != NULL) && r->half_on && s_layer_ok;
}

void render_set_camera_mode(render_t* r, int mode) {
    if (r == NULL) {
        return;
    }
    if (mode < RENDER_CAM_BEHIND || mode >= RENDER_CAM_MODE_COUNT) {
        mode = RENDER_CAM_BEHIND;
    }
    // The filters have to start over: a camera that was smoothing along in one
    // mode has no business interpolating into a completely different one.
    if (r->cam_mode != mode) {
        r->cam_mode = mode;
        r->cam_ready = false;
        backdrop_invalidate();
    }
}

int render_camera_mode(render_t const* r) {
    return (r != NULL) ? r->cam_mode : RENDER_CAM_BEHIND;
}

void render_step_camera(render_t* r, phys_t const* p, float dt) {
    if (r == NULL || p == NULL || r->course == NULL || !r->course->loaded) {
        return;
    }
    update_camera(r, p, dt);
}

void render_reset_camera(render_t* r) {
    if (r == NULL) {
        return;
    }
    // Same state render_open() leaves: the first frame after this puts the
    // camera where the course puts it, with nothing to interpolate from.
    r->cam_ready = false;
    memset(r->plyr_pos, 0, sizeof(r->plyr_pos));
    backdrop_invalidate();
}

// ------------------------------------------------------------------
// Sky: a CPU gradient, plus stars at night
// ------------------------------------------------------------------
//
// The original drew a six-face textured skybox and then a fog plane at the far
// clip distance. Both become one backdrop here: the PPA fills the whole frame
// with the fog colour below the projected horizon (that far plane is what you
// actually see at draw distance), and the CPU paints SKY_BANDS above it
// fading from that fog colour up to the preset's sky_zenith_argb. Nothing in
// the scene reaches above the horizon line -- terrain stops at draw_distance
// -- so the bands never need to be depth-tested against anything.
//
// Both halves are deliberately pre-tinted, which is the one place in this
// file where that is correct: they never pass through the scene pipeline, and
// se_scene_set_tint() only touches what the pipeline rasterizes.

// How much brighter than fully lit a plate has to be to read as the fog it is
// standing in: the fog's own luma against mid grey. sunny_ridge fogs to
// nearly white (255), so a plate deep in that fog needs SE_TRI_GLOW on top of
// full light to wash out; night fogs to something darker than the snow it
// hides, which SE_TRI_LIGHT alone can express.
static float fog_gain(render_t const* r) {
    return clampf(r->fog_lum * (1.0f / 128.0f), 0.0f, 2.0f);
}

// The screen row the world horizon projects to, in `target`'s pixels. r->pitch
// is positive when the camera looks down, and looking down lifts the horizon
// up the screen. A frame drawn at scale 2 has every projected coordinate
// divided by 2 by the engine, so the horizon has to be divided the same way to
// line up with the geometry drawn next to it.
static int horizon_row(render_t const* r, pax_buf_t const* target) {
    int div = scene_render_scale();
    if (div < 1) {
        div = 1;
    }
    // tan() is only there to be bounded: camera pitch is limited by
    // MAX_CAMERA_PITCH in BEHIND/FOLLOW, but ABOVE mode and a first frame are
    // not, and a band row has to be a real row.
    float const pitch = clampf(r->pitch, -1.2f, 1.2f);
    int row = (int)((RENDER_HORIZON_Y - RENDER_FOCAL_LEN * tanf(pitch)) / (float)div);

    int const last = pax_buf_get_height(target) - 1;
    if (row < 0) {
        row = 0;
    }
    if (row > last) {
        row = last;
    }
    return row;
}

// The colour at the bottom of the gradient, i.e. what the original's
// draw_fog_plane() was filled with. A preset with no fog gets the sky colour
// all the way down to the ground instead.
static uint32_t sky_base_argb(render_t const* r) {
    return r->fog_on ? r->light.fog_argb : r->light.sky_zenith_argb;
}

// One fixed dome of directions, spread by the golden angle so the sky is the
// same stars in every frame and has no visible clumping either. Quantised to
// int8 (-127..127): 512 directions is 1.5 KB, and a star is one pixel.
static int8_t s_stars[STAR_COUNT][3];
static bool   s_stars_ready;

static void build_stars(void) {
    float const golden = 2.399963229728653f;   // 2 * PI * (1 - 1/PHI)
    for (int k = 0; k < STAR_COUNT; k++) {
        // Uniform in y over the upper hemisphere is uniform in area, which is
        // the only distribution that does not bunch them at the zenith.
        float const y = ((float)k + 0.5f) / (float)STAR_COUNT;
        float const rad = sqrtf(1.0f - y * y);
        float const phi = (float)k * golden;
        float const v[3] = { rad * cosf(phi), y, rad * sinf(phi) };
        for (int c = 0; c < 3; c++) {
            s_stars[k][c] = (int8_t)(v[c] * 127.0f);
        }
    }
    s_stars_ready = true;
}

// scene_point is unlit and untinted, so a star carries its tint with it. They
// sit STAR_DIST out from the eye: inside the depth buffer's far limit
// (SCENE_DEPTH_SCALE = 64000 * RENDER_NEAR_CLIP_Z, 6400 units here) and far
// enough behind every triangle in draw distance to lose every depth test it
// is in, which is what keeps them out of the terrain instead of on it.
static void draw_stars(render_t const* r, float const eye[3]) {
    if (!s_stars_ready) {
        build_stars();
    }

    // Cull in the engine's own basis. forward is where the view points; a star
    // is sky only if it is above the horizon line, which for a camera pitched
    // down by theta sits tan(theta) above the camera's own axis.
    float const fwd_e[3] = { r->fwd[0], r->fwd[1], -r->fwd[2] };
    float const up_e[3]  = { r->up[0],  r->up[1],  -r->up[2] };
    float const tan_pitch = tanf(clampf(r->pitch, -1.2f, 1.2f));

    for (int k = 0; k < STAR_COUNT; k++) {
        float const sx = (float)s_stars[k][0] * (1.0f / 127.0f);
        float const sy = (float)s_stars[k][1] * (1.0f / 127.0f);
        float const sz = (float)s_stars[k][2] * (1.0f / 127.0f);

        float const ahead = fwd_e[0] * sx + fwd_e[1] * sy + fwd_e[2] * sz;
        if (ahead < 0.68f) {
            continue;   // ~47 deg off axis: wider than the 41.6 deg half-angle
        }
        float const above = up_e[0] * sx + up_e[1] * sy + up_e[2] * sz;
        if (above < tan_pitch * ahead) {
            continue;   // on or below the horizon: the terrain is in front of it
        }

        int const b = 128 + (k * 37) % 128;   // stable per-star brightness
        uint32_t const argb = tint_argb(r, 0xFF000000u | ((uint32_t)b << 16) |
                                               ((uint32_t)b << 8) | (uint32_t)b);
        scene_point(eye[0] + sx * STAR_DIST, eye[1] + sy * STAR_DIST,
                    eye[2] + sz * STAR_DIST, argb);
    }
}

// The gradient itself: bands instead of a per-pixel ramp, because a band is a
// pax_simple_rect() and a ramp is a multiply per pixel. Eight bands across the
// sky is smooth enough to be invisible and costs eight fills.
static void draw_sky_bands(render_t const* r, pax_buf_t* target, int horizon) {
    int const w = pax_buf_get_width(target);
    uint32_t const top = tint_argb(r, r->light.sky_zenith_argb);
    uint32_t const base = tint_argb(r, sky_base_argb(r));

    for (int b = 0; b < SKY_BANDS; b++) {
        int const y0 = (horizon * b) / SKY_BANDS;
        int const y1 = (horizon * (b + 1)) / SKY_BANDS;
        if (y1 <= y0) {
            continue;   // horizon too high for this band to have a row in it
        }
        pax_simple_rect(target, mix_argb(top, base, (float)(b + 1) / (float)SKY_BANDS),
                        0.0f, (float)y0, (float)w, (float)(y1 - y0));
    }
}

// ------------------------------------------------------------------
// Submission: the reflection, the fog flags, and the budget
// ------------------------------------------------------------------
//
// Everything below is built in *course* space -- that is what the heightfield,
// the ported clip distances and the ported quad corners are in -- and a vtx_t
// carries course coordinates. emit_tex()/emit_flat() are the only places the
// (x, y, -z) reflection happens, and they do it before shading for a reason:
// s_light_pos and render_camera() are engine-space values, so a face normal
// has to be engine-space to be comparable with them.
//
// The budget exists because the engine fails silently. scene_tri() and
// scene_textured_tri() accept geometry until their per-frame lists are full and
// then throw the rest away, in submission order, so submission order *is* the
// priority and being a few triangles over the cap means losing the last few
// hundred submitted. s_used_tri/s_used_tex are what this file has offered;
// s_dropped is what it refused itself for want of room, which is what the
// per-frame log reports next to the engine's own drop count.
static int s_used_tri;
static int s_used_tex;
static int s_dropped;

typedef struct { float x, y, z, u, v; } vtx_t;

static void emit_tex(se_texture_t* tex, uint32_t flags, int* budget, vtx_t const a,
                     vtx_t const b, vtx_t const c) {
    if (tex == NULL) {
        return;   // a course that names a texture this app has no PNG for
    }
    if (*budget <= 0) {
        s_dropped++;
        return;
    }
    (*budget)--;
    s_used_tex++;

    se_tex_vertex_t const tri[3] = {
        { a.x, a.y, -a.z, a.u, a.v },
        { b.x, b.y, -b.z, b.u, b.v },
        { c.x, c.y, -c.z, c.u, c.v },
    };
    scene_textured_tri(tri, tex, flags);
}

// A far plate the fog has made a colour rather than a surface: shaded here,
// submitted emissive, which is the one combination that reproduces what the
// engine would have done with a lit textured plate. face_shade() is this file's
// copy of se_light_face_shade() with the same two_sided setting the light was
// installed with, and the scene tint is folded in at setup by the engine just
// as it is for a textured triangle -- so neither is applied here.
//
// Fog goes in as a colour mix, not as a light level: at this point the plate
// *is* the fog colour, which is exactly what GL's linear fog had made it.
static void emit_flat(render_t const* r, float const eye[3], int* budget, vtx_t const a,
                      vtx_t const b, vtx_t const c, uint32_t base_argb, float fog) {
    if (*budget <= 0) {
        s_dropped++;
        return;
    }
    (*budget)--;
    s_used_tri++;

    float const p0[3] = { a.x, a.y, -a.z };
    float const p1[3] = { b.x, b.y, -b.z };
    float const p2[3] = { c.x, c.y, -c.z };
    uint32_t const lit = shade_argb(base_argb, face_shade(p0, p1, p2, eye, true));

    scene_tri(p0[0], p0[1], p0[2], p1[0], p1[1], p1[2], p2[0], p2[1], p2[2],
              mix_argb(lit, r->light.fog_argb, fog), SE_TRI_EMISSIVE);
}

// Fog on geometry that has no single colour to mix a fog colour into: the only
// thing fog can be is a light level. Whether that level goes up or down depends
// on the fog's own brightness -- a plate standing in white fog is brighter than
// the same plate in clear air (SE_TRI_GLOW), one standing in night fog is
// darker (SE_TRI_LIGHT) -- and fog_gain() is the crossover. 1.0 means the fog
// colour is the brightness of a fully lit surface, i.e. there is nothing to add
// or take away, and the plate fades only by disappearing into the sky gradient.
static uint32_t fog_flags(render_t const* r, float fog) {
    if (fog <= 0.0f) {
        return 0u;
    }
    float const k = clampf(fog * (fog_gain(r) - 1.0f), -1.0f, 1.0f);
    if (k > 0.0f) {
        return SE_TRI_GLOW((uint32_t)(k * (float)SE_TRI_GLOW_MAX + 0.5f));
    }
    return SE_TRI_LIGHT((uint32_t)((1.0f + k) * (float)SE_TRI_LIGHT_MAX));
}

// A cut-out sprite cannot glow: the engine clamps a cut-out triangle's shade
// back to full light, so the bright-fog half of fog_flags() would be computed
// and then thrown away. The darkening half still works, and for a tree standing
// in white fog the honest answer is to draw it exactly as it would be nearby.
static uint32_t fog_flags_cutout(render_t const* r, float fog) {
    if (fog <= 0.0f || fog_gain(r) >= 1.0f) {
        return 0u;
    }
    float const k = clampf(fog * (fog_gain(r) - 1.0f), -1.0f, 1.0f);
    return SE_TRI_LIGHT((uint32_t)((1.0f + k) * (float)SE_TRI_LIGHT_MAX));
}

// ------------------------------------------------------------------
// Terrain: one level-of-detail sweep over the heightfield grid
// ------------------------------------------------------------------
//
// The heightfield is a regular grid, so a stride sweep replaces the original's
// quadtree: plates step 1 node near the camera, 2 out to LOD_MID_DIST and 4
// beyond, with the *same* stride in both directions so a plate's corners are
// real nodes and neighbouring bands share their edges. Two details that matter
// more than the stride itself:
//
//   - bands are contiguous. The stride is picked from a band's near edge and
//     the band stops early if the next step would overshoot the far limit, so
//     a band's far edge is always the next band's near edge and there is never
//     an unpainted gap where the level of detail changes, or at draw distance.
//   - the lateral window is a bound, not an exact frustum slice. Any plate that
//     could put a pixel on screen satisfies |u| <= VIEW_TAN_X * depth with u the
//     lateral offset and depth the view-space distance; bounding both by the
//     worst case in x gives |dx| <= VIEW_TAN_X * |dz| / (1 - VIEW_TAN_X*|fwd.x|),
//     which is exact when looking straight down the hill and merely wider than
//     necessary when looking across it. The denominator cannot reach zero:
//     VIEW_TAN_X is 0.889, so it never goes below 0.111.
static int clampi(int v, int lo, int hi) {
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

// Node spacing, as magnitudes: node (i,j) stands at x = i*dx, z = -j*dz, with
// j running downhill from the start line exactly as course.c indexes it.
static void grid_steps(course_t const* c, float* dx, float* dz) {
    *dx = c->course_width / (float)(c->nx - 1);
    *dz = c->course_length / (float)(c->ny - 1);
}

// How far ahead terrain is drawn: the original's forward clip, the lighting
// preset's own draw distance, and the far edge of its fog, whichever is
// closest -- because a plate the fog has fully covered is the same colour as
// the sky gradient behind it, so drawing past the fog is pixels for nothing.
static float terrain_far_limit(render_t const* r) {
    float far = FORWARD_CLIP_DISTANCE;
    if (r->draw_distance > 0.0f && r->draw_distance < far) {
        far = r->draw_distance;
    }
    if (r->fog_on && r->fog_end < far) {
        far = r->fog_end;
    }
    return (far > MIN_DRAW_DISTANCE) ? far : MIN_DRAW_DISTANCE;
}

// Which surface a plate is drawn in: the plurality of its four corner nodes,
// ties going to the lower kind index. course.dat's terrain rows are per node,
// and a stride-2 or stride-4 plate covers several different surfaces at once,
// so the corner that agrees with the majority is the one whose texture is the
// least wrong for the whole plate.
static int plate_kind(course_t const* c, int i0, int j0, int i1, int j1) {
    int tally[COURSE_TERRAIN_KINDS] = { 0, 0, 0 };
    int const corners[4][2] = { { i0, j0 }, { i1, j0 }, { i1, j1 }, { i0, j1 } };
    for (int k = 0; k < 4; k++) {
        int const v = c->terrain_map[corners[k][0] + corners[k][1] * c->nx];
        if (v >= 0 && v < COURSE_TERRAIN_KINDS) {
            tally[v]++;
        }
    }
    int best = 0;
    for (int k = 1; k < COURSE_TERRAIN_KINDS; k++) {
        if (tally[k] > tally[best]) {
            best = k;
        }
    }
    return best;
}

// One terrain triangle: textured while the fog is thin, and flat -- the
// texture's own mean colour fading into the fog -- once texels are not worth
// their cost. TEXTURED_FOG_LIMIT is the crossover; past it a plate is more
// fog than surface anyway, which is what makes a flat stand-in honest.
static void emit_plate_tri(render_t* r, float const eye[3], se_texture_t* tex,
                           uint32_t tex_flags, uint32_t base_argb, float fog, bool textured,
                           vtx_t const a, vtx_t const b, vtx_t const c, int* flat_budget,
                           int* tex_budget) {
    if (textured) {
        emit_tex(tex, tex_flags, tex_budget, a, b, c);
    } else {
        emit_flat(r, eye, flat_budget, a, b, c, base_argb, fog);
    }
}

static void draw_plate(render_t* r, float const eye[3], int i0, int j0, int i1, int j1,
                       float dx, float dz, int* flat_budget, int* tex_budget) {
    course_t const* c = r->course;
    int const kind = plate_kind(c, i0, j0, i1, j1);

    float const x0 = (float)i0 * dx, x1 = (float)i1 * dx;
    float const z0 = -(float)j0 * dz, z1 = -(float)j1 * dz;

    // Texture coordinates follow the original's object-plane texgen, s = x/6
    // and t = z/6 (textures.h: TEX_SCALE), with t negated because sgi2png.py
    // stores these textures picture-order while GL's t=0 was the SGI file's
    // bottom row. Over a repeating terrain sheet the two differ by one full
    // period, which is invisible.
    vtx_t const A = { x0, course_node_height(c, i0, j0), z0, x0 / TERRAIN_TILE,
                      (float)j0 * dz / TERRAIN_TILE };
    vtx_t const B = { x1, course_node_height(c, i1, j0), z0, x1 / TERRAIN_TILE,
                      (float)j0 * dz / TERRAIN_TILE };
    vtx_t const C = { x1, course_node_height(c, i1, j1), z1, x1 / TERRAIN_TILE,
                      (float)j1 * dz / TERRAIN_TILE };
    vtx_t const D = { x0, course_node_height(c, i0, j1), z1, x0 / TERRAIN_TILE,
                      (float)j1 * dz / TERRAIN_TILE };

    // View-space forward depth of the plate's centre, which is the number the
    // engine will clip against and the number GL's fog was measured along.
    float const rel[3] = { (x0 + x1) * 0.5f - r->cam[0], (A.y + B.y + C.y + D.y) * 0.25f - r->cam[1],
                           (z0 + z1) * 0.5f - r->cam[2] };
    float const depth = dot3(rel, r->fwd);
    if (depth < NEAR_SKIP) {
        return;   // behind the near plane: it cannot contribute a pixel
    }
    float const fog = fog_factor(r, depth);
    bool const textured = fog < TEXTURED_FOG_LIMIT;

    // The diagonal follows the grid's own parity, which is the split
    // course.c's calc_normals() sums its node normals over. A flat far plate
    // shaded across the same diagonal reads as the same surface as the
    // textured near plates around it; the opposite diagonal would show up as
    // a seam where the level of detail changes.
    uint32_t const flags = textured ? fog_flags(r, fog) : 0u;
    uint32_t const base = r->terrain_flat[kind];
    if (((i0 + j0) & 1) == 0) {
        emit_plate_tri(r, eye, r->terrain[kind], flags, base, fog, textured, A, B, C,
                       flat_budget, tex_budget);
        emit_plate_tri(r, eye, r->terrain[kind], flags, base, fog, textured, A, C, D,
                       flat_budget, tex_budget);
    } else {
        emit_plate_tri(r, eye, r->terrain[kind], flags, base, fog, textured, A, B, D,
                       flat_budget, tex_budget);
        emit_plate_tri(r, eye, r->terrain[kind], flags, base, fog, textured, B, C, D,
                       flat_budget, tex_budget);
    }
}

static void draw_terrain(render_t* r, float const eye[3], float far, int* flat_budget,
                         int* tex_budget) {
    course_t const* c = r->course;
    if (c->nx < 2 || c->ny < 2) {
        return;
    }
    float dx, dz;
    grid_steps(c, &dx, &dz);

    int const nx = c->nx, ny = c->ny;
    float const cam_z = r->cam[2];

    // Rows whose z is inside [cam_z - BACKWARD, cam_z + far], in j: a row's z
    // is -j*dz, so its distance ahead of the camera is cam_z + j*dz.
    int j_first = clampi((int)floorf((-cam_z - BACKWARD_CLIP_DISTANCE) / dz), 0, ny - 1);
    int j_last = clampi((int)ceilf((far - cam_z) / dz), 0, ny - 1);

    float const fwd_x = fabsf(r->fwd[0]);
    float const lateral_slack = 1.0f / (1.0f - VIEW_TAN_X * fwd_x);

    int j = j_first;
    while (j < j_last) {
        float const d_near = cam_z + (float)j * dz;
        int const stride = (d_near < LOD_NEAR_DIST) ? LOD_NEAR_STRIDE
                       : (d_near < LOD_MID_DIST) ? LOD_MID_STRIDE : LOD_FAR_STRIDE;
        int const j1 = clampi(j + stride, 0, j_last);
        if (j1 <= j) {
            break;
        }

        float const d_far = cam_z + (float)j1 * dz;
        float const reach = VIEW_TAN_X * fabsf(d_far) * lateral_slack + (float)stride * dx;
        int i_lo = clampi((int)floorf((r->cam[0] - reach) / dx), 0, nx - 1);
        int i_hi = clampi((int)ceilf((r->cam[0] + reach) / dx), 0, nx - 1);

        int i = i_lo;
        while (i < i_hi) {
            int const i1 = clampi(i + stride, 0, i_hi);
            if (i1 <= i) {
                break;
            }
            draw_plate(r, eye, i, j, i1, j1, dx, dz, flat_budget, tex_budget);
            i = i1;
        }
        j = j1;
    }
}

// ------------------------------------------------------------------
// Course objects: tree crosses and item banners
// ------------------------------------------------------------------
//
// Ported from course_render.c:418 draw_trees(), which draws both lists. Two
// things in it are easy to get wrong:
//
//   - a tree is *not* a billboard. It is two axis-aligned quads crossing at
//     the trunk: one spanning x (always) and one spanning z (only within
//     tree_detail_distance), which is why a tree reads as a cross from any
//     angle without the engine having to rotate anything. The normal draw_trees
//     computes is handed to glNormal3f for lighting only and never moves the
//     geometry; here it becomes the engine's per-face shading.
//   - an item *is* a banner, and its facing is either the item type's authored
//     normal (the start and finish lines, so they stay flat across the track
//     however the camera swings) or the direction to the eye. Either way the
//     normal is flattened to horizontal before the corners are built, so a
//     banner is always vertical.
//
// The sprite V is flipped relative to the original: draw_trees puts v = 0 at
// the bottom edge of the quad, because GL's v = 0 was the bottom row of the
// SGI texture. sgi2png.py stores these PNGs picture-order, so v = 1 is the
// ground edge and v = 0 the top of the plant.

// View-space cull for a sprite. `rel` is the object's offset from the camera
// in course space, `reach` its half-extent, so the test is the frustum bound
// widened by the quad's own size: a sprite whose centre is off to the side but
// whose inner edge still covers a column is kept.
static bool sprite_depth(render_t const* r, float const rel[3], float reach, float* depth) {
    float const d = dot3(rel, r->fwd);
    if (d < NEAR_SKIP) {
        return false;   // behind the near plane
    }
    if (fabsf(dot3(rel, r->right)) > VIEW_TAN_X * d + reach) {
        return false;   // fully off to one side
    }
    *depth = d;
    return true;
}

static void emit_sprite_quad(render_t* r, float const eye[3], se_texture_t* tex, uint32_t flags,
                            float fog, uint32_t fallback_argb, vtx_t const q[4], int* flat_budget,
                            int* tex_budget) {
    if (tex != NULL) {
        emit_tex(tex, flags, tex_budget, q[0], q[1], q[2]);
        emit_tex(tex, flags, tex_budget, q[0], q[2], q[3]);
        return;
    }
    emit_flat(r, eye, flat_budget, q[0], q[1], q[2], fallback_argb, fog);
    emit_flat(r, eye, flat_budget, q[0], q[2], q[3], fallback_argb, fog);
}

// The tree cross: the x-quad, then the z-quad when close enough for the
// second card to be worth the texels. Corners are the original's, translated
// from the trunk-relative ones draw_trees builds after glTranslatef().
static void draw_tree_object(render_t* r, float const eye[3], course_object_t const* o,
                            int* flat_budget, int* tex_budget) {
    float const radius = o->diameter * 0.5f;
    float const height = o->height;
    float const rel[3] = { o->x - r->cam[0], o->y - r->cam[1], o->z - r->cam[2] };

    float depth;
    if (!sprite_depth(r, rel, radius, &depth)) {
        return;
    }

    float const fog = fog_factor(r, depth);
    uint32_t const flags = fog_flags_cutout(r, fog);
    se_texture_t* const tex = r->tree[o->type_index];

    vtx_t const q[4] = { { o->x - radius, o->y, o->z, 0.0f, 1.0f },
                         { o->x + radius, o->y, o->z, 1.0f, 1.0f },
                         { o->x + radius, o->y + height, o->z, 1.0f, 0.0f },
                         { o->x - radius, o->y + height, o->z, 0.0f, 0.0f } };
    emit_sprite_quad(r, eye, tex, flags, fog, FALLBACK_TREE, q, flat_budget, tex_budget);

    if (depth < TREE_DETAIL_DISTANCE) {
        vtx_t const s[4] = { { o->x, o->y, o->z - radius, 0.0f, 1.0f },
                             { o->x, o->y, o->z + radius, 1.0f, 1.0f },
                             { o->x, o->y + height, o->z + radius, 1.0f, 0.0f },
                             { o->x, o->y + height, o->z - radius, 0.0f, 0.0f } };
        emit_sprite_quad(r, eye, tex, flags, fog, FALLBACK_TREE, s, flat_budget, tex_budget);
    }
}

static void draw_item_object(render_t* r, float const eye[3], course_object_t const* o,
                            course_item_type_t const* type, int* flat_budget, int* tex_budget) {
    float const radius = o->diameter * 0.5f;
    float const height = o->height;
    float const rel[3] = { o->x - r->cam[0], o->y - r->cam[1], o->z - r->cam[2] };

    // A banner's facing is known before its depth is, because the "flat
    // normal" case is the one where the quad would be edge-on to nothing and
    // the degenerate case has to be dropped exactly as the original dropped it.
    float n[3];
    if (o->flags & COURSE_OBJ_NORMAL) {
        memcpy(n, type->normal, sizeof(n));
        if (fabsf(n[1]) > 1.0f - VEC_EPS) {
            return;   // straight up: the original's `if (normal.y == 1.0) continue`
        }
    } else {
        n[0] = -rel[0];
        n[1] = -rel[1];
        n[2] = -rel[2];
    }
    n[1] = 0.0f;   // horizontal only, so the banner stands up
    if (norm3(n) <= 0.0f) {
        return;   // degenerate: the four corners would be one point
    }

    float depth;
    if (!sprite_depth(r, rel, radius, &depth)) {
        return;
    }

    float const fog = fog_factor(r, depth);
    uint32_t const flags = fog_flags_cutout(r, fog);
    se_texture_t* const tex = r->item[o->type_index];

    vtx_t const q[4] = { { o->x - radius * n[2], o->y, o->z + radius * n[0], 0.0f, 1.0f },
                         { o->x + radius * n[2], o->y, o->z - radius * n[0], 1.0f, 1.0f },
                         { o->x + radius * n[2], o->y + height, o->z - radius * n[0], 1.0f, 0.0f },
                         { o->x - radius * n[2], o->y + height, o->z + radius * n[0], 0.0f, 0.0f } };
    emit_sprite_quad(r, eye, tex, flags, fog, FALLBACK_ITEM, q, flat_budget, tex_budget);
}

// The z clipping is the original's, kept in course space: the course runs
// downhill towards -z, so "in front" means a smaller z than the eye's. The
// far limit is this lighting preset's draw distance rather than GL's fixed
// forward_clip_distance, because the terrain stops there too and a tree
// floating past the end of the ground looks worse than a tree not drawn.
static void draw_objects(render_t* r, float const eye[3], float far, int* flat_budget,
                        int* tex_budget) {
    course_t const* c = r->course;
    for (int k = 0; k < c->object_count; k++) {
        course_object_t const* o = &c->objects[k];

        if (r->cam[2] - o->z > far) {
            continue;
        }
        if (o->z - r->cam[2] > BACKWARD_CLIP_DISTANCE) {
            continue;
        }

        if (o->kind == 0) {
            if (o->type_index >= c->tree_type_count || !c->trees[o->type_index].present) {
                continue;
            }
            draw_tree_object(r, eye, o, flat_budget, tex_budget);
        } else {
            if (o->type_index >= c->item_type_count || !c->items[o->type_index].present) {
                continue;
            }
            if (!(o->flags & COURSE_OBJ_DRAWABLE) || (o->flags & COURSE_OBJ_EATEN)) {
                continue;
            }
            draw_item_object(r, eye, o, &c->items[o->type_index], flat_budget, tex_budget);
        }
    }
}

// ------------------------------------------------------------------
// One frame
// ------------------------------------------------------------------
//
// Order matters less than it used to -- the engine z-buffers, so Tux can be
// submitted before the hill he is standing on -- but it still decides what
// survives a full list, since the engine drops in submission order. So:
// stars (cheapest, and never occlude anything that matters), Tux, the course
// objects, then the terrain, which is the bulk of the frame and the thing it
// is least painful to lose at the far end.
void render_frame(render_t* r, phys_t const* p, pax_buf_t* fb, float dt) {
    if (r == NULL || p == NULL || fb == NULL || r->course == NULL || !r->course->loaded) {
        return;
    }

    update_camera(r, p, dt);

    // Engine-space eye. Everything else in this file is course space until
    // emit_tex()/emit_flat() reflect it, so the camera and the light have to
    // be reflected here to match.
    float const eye[3] = { r->cam[0], r->cam[1], -r->cam[2] };

    apply_scene_light(r, eye);
    se_scene_set_tint((uint8_t)(r->tint_rg + 0.5f), (uint8_t)(r->tint_b + 0.5f));
    scene_set_options(&(se_scene_options_t){.frustum_cull = true, .depth_order = true});

    bool const       half   = (r->half_on || s_backdrop_force_half) && s_layer_ok;
    pax_buf_t* const target = half ? &s_layer.buf : fb;
    scene_set_render_scale(half ? 2 : 1);

    // The sky goes in before scene_begin(): the engine's scene pass only
    // rasterizes what it is given, so whatever the triangles miss stays as
    // whatever was already in the buffer. Half resolution has to fill the
    // layer (the framebuffer is not touched until the upscale), full
    // resolution paints the framebuffer on the CPU, which is also what the
    // gradient bands and the HUD will be drawn into.
    int const horizon = horizon_row(r, target);
    // Painting the empty background. The bands own rows 0..horizon and the
    // fill owns the rest, so the two never touch the same row: the fill is a
    // DMA that lands whenever the pump gets to it, and a fill of the whole
    // layer would quietly paint over a gradient the CPU has already drawn.
    // Split that way the fill and the CPU bands overlap, which is what the
    // PPA is for, and the wait only has to cover the rows the scene pass is
    // about to depth-test into.
    int const last = pax_buf_get_height(target);
    prof_begin(PROF_FILL);
    if (half) {
        if (horizon < last) {
            se_ppa_fill(target, JOB_SKY, horizon, last - horizon, tint_argb(r, sky_base_argb(r)));
        }
    } else {
        pax_background(target, tint_argb(r, sky_base_argb(r)));
    }
    draw_sky_bands(r, target, horizon);
    prof_end(PROF_FILL);
    if (half) {
        prof_begin(PROF_WAIT);
        se_ppa_wait_job(JOB_SKY);
        prof_end(PROF_WAIT);
    }

    prof_begin(PROF_SUBMIT);
    scene_begin(target);
    render_set_camera_6dof(eye[0], eye[1], eye[2], r->yaw, r->pitch, r->roll);

    s_used_tri = s_used_tex = s_dropped = 0;
    int64_t const t0 = esp_timer_get_time();

    if (r->light.night) {
        draw_stars(r, eye);
    }

    float pos[3], basis[9];
    phys_display_pos(p, pos);
    phys_model_basis(p, basis);
    tux_draw(pos, basis, p->turn_animation, true);

    // The objects get a capped slice of both lists: a stand of trees should
    // never be able to eat the textured list whole and leave the hillside out.
    int flat_budget = SPRITE_FLAT_BUDGET;
    int tex_budget  = SPRITE_TEX_BUDGET;
    float const far = terrain_far_limit(r);
    draw_objects(r, eye, far, &flat_budget, &tex_budget);

    tex_budget  = SE_SCENE_TEXTURED_TRI_CAP - s_used_tex;
    flat_budget = SE_SCENE_TRI_CAP - TUX_TRI_RESERVE - s_used_tri;
    r->terrain_budget = tex_budget;
    draw_terrain(r, eye, far, &flat_budget, &tex_budget);
    prof_end(PROF_SUBMIT);

    // The engine's cull, ordering and rasterizing, plus getting the half-size
    // layer onto the screen. Kept as one phase because this app calls the
    // combined scene_render(): splitting it into prepare + rasterize is the
    // obvious first move if "rast" ever becomes the fat part of the frame.
    prof_begin(PROF_RASTER);
    scene_render(SE_RENDER_ZBUFFER);

    if (half) {
        se_ppa_layer_sync(&s_layer);
        if (se_ppa_blit_scaled(fb, JOB_UPSCALE, &s_layer, 2)) {
            se_ppa_wait_job(JOB_UPSCALE);
            se_ppa_buf_invalidate(fb);   // the HUD draws into fb next
        }
    }
    prof_end(PROF_RASTER);

    int drop_tri = 0, drop_ttri = 0;
    scene_drop_stats(&drop_tri, &drop_ttri);

    r->ms_draw = (float)(esp_timer_get_time() - t0) * 1e-3f;
    r->n_tri = s_used_tri;
    r->n_ttri = s_used_tex;
    r->n_drop = s_dropped + drop_tri + drop_ttri;
    ESP_LOGD(TAG, "draw %.1f ms: %d flat + %d textured, %d dropped",
             r->ms_draw, r->n_tri, r->n_ttri, r->n_drop);
}

// ------------------------------------------------------------------
// The frozen hill behind a menu
// ------------------------------------------------------------------
// Every menu that can open over a race shows the hill it paused on, and that
// picture does not move. Drawing it again anyway is what made those menus
// answer a key press at the speed of a full 3D frame: the hill is the whole
// cost of a menu frame. After the first frame the layer already holds it, so
// a hit is one PPA upscale and nothing else.
//
// What moves the hill and the camera is where Tux is, so that is the cache
// key. Everything that changes the picture without moving him -- another
// course, another lighting preset, another camera mode, a camera that was
// reset -- throws the cache away where it happens (see backdrop_invalidate()
// at the top of this file).

// Throw the cached backdrop away. Called by anything that puts Tux back at the
// start line, which is a new hill to photograph without moving him anywhere.
void render_backdrop_invalidate(render_t* r) {
    if (r == NULL) {
        return;
    }
    backdrop_invalidate();
}

void render_backdrop(render_t* r, phys_t const* p, pax_buf_t* fb) {
    if (r == NULL || p == NULL || fb == NULL || r->course == NULL || !r->course->loaded) {
        return;
    }
    if (!s_layer_ok) {
        // No PPA, no layer: the only option left is to draw the hill again.
        render_frame(r, p, fb, 0.0f);
        return;
    }

    float pos[3];
    phys_display_pos(p, pos);
    bool hit = s_backdrop_valid;
    for (int i = 0; i < 3 && hit; i++) {
        hit = fabsf(pos[i] - s_backdrop_pos[i]) <= 1e-4f;
    }

    if (hit) {
        int64_t const t0 = esp_timer_get_time();
        se_ppa_layer_sync(&s_layer);
        if (se_ppa_blit_scaled(fb, JOB_UPSCALE, &s_layer, 2)) {
            se_ppa_wait_job(JOB_UPSCALE);
            se_ppa_buf_invalidate(fb);   // the menu draws into fb next
        }
        r->ms_draw = (float)(esp_timer_get_time() - t0) * 1e-3f;
        r->n_tri   = 0;
        r->n_ttri  = 0;
        r->n_drop  = 0;
        return;
    }

    // Cold. The layer is half size, so this frame renders at half resolution
    // whatever the race setting says: the cached picture has to be the one the
    // upscale can put back, and a backdrop half a panel wide is not the place
    // to spend the frame on detail.
    s_backdrop_force_half = true;
    render_frame(r, p, fb, 0.0f);
    s_backdrop_force_half = false;

    memcpy(s_backdrop_pos, pos, sizeof(s_backdrop_pos));
    s_backdrop_valid = true;
}

// ------------------------------------------------------------------
// The flat colour behind a menu
// ------------------------------------------------------------------
// A menu with no race behind it sits on one flat colour, and filling a whole
// panel of it on the CPU is 768 KB of PSRAM writes -- the most expensive part
// of a frame whose only other work is drawing a panel of text. The PPA fills
// the same rect in well under a millisecond, which matters most on exactly
// the frames that matter: a key press dirties the menu, so that frame has to
// repaint, and it is the frame the player is waiting to see.
//
// Returns false when the PPA could not take the job, which is main.c's cue to
// do it with pax_background() instead. After a true, `fb` is dropped from the
// cache so the menu's panel dim reads the colour the PPA actually wrote.
bool render_fill_backdrop(pax_buf_t* fb, uint32_t argb) {
    if (fb == NULL) {
        return false;
    }
    ensure_layer();   // the title screen needs the PPA too, before any course is open
    if (!s_ppa_ok) {
        return false;
    }
    if (!se_ppa_fill(fb, JOB_UI, 0, DISPLAY_LOG_H, argb)) {
        return false;
    }
    se_ppa_wait_job(JOB_UI);
    se_ppa_buf_invalidate(fb);   // the menu reads fb after this
    return true;
}
