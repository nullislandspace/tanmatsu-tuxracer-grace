/* See tux.h. Model space: +x right, +y up out of the back, +z forward. */

#include "tux.h"

#include <math.h>

// se_scene.h pulls in stdbool.h, but the model state below is bool on its own.
#include <stdbool.h>

#include "se_scene.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// The original's tux.tcl colours, as plain 8-bit argb. SynthEngine3D lights
// them (they are not emissive), so these are albedos, not screen colours.
#define COL_BODY   0xFF949494u   // 0.58 grey -- belly, the -y side
#define COL_BACK   0xFF1A1A1Au   // 0.10 -- back, head, flippers
#define COL_BEAK   0xFFA38A0Fu   // 0.64 / 0.54 / 0.06 -- beak and feet

// Body faces get their colour from which way they point: belly faces catch
// the light from below and are white, everything else is black. A face added
// with colour 0 asks for that decision instead of specifying one.
#define COL_AUTO   0u

#define FLIPPER_LEAN_MAX 0.45f   // radians at full turn_animation

typedef struct {
    float x, y, z;
    uint8_t spin;   // 1: swings with the flipper lean (about local +z)
} tux_vtx_t;

typedef struct {
    uint8_t v[3];     // CCW seen from outside, like the engine's own normal
    uint32_t argb;
    uint8_t two_sided;   // an open sheet: turn it to face the camera, never cull
} tux_face_t;

// 5 body rings (6 sides each) + crown + a 4-sided beak base + 4 limbs.
#define TUX_VTX_MAX 56
#define TUX_FACE_MAX 96

static tux_vtx_t  s_vtx[TUX_VTX_MAX];
static tux_face_t s_face[TUX_FACE_MAX];
static int        s_nvert;
static int        s_nface;
static bool       s_built;

static int add_vtx(float x, float y, float z, uint8_t spin) {
    if (s_nvert >= TUX_VTX_MAX) {
        return -1;
    }
    s_vtx[s_nvert] = (tux_vtx_t){ x, y, z, spin };
    return s_nvert++;
}

// Local-space face normal; `out` may be NULL. Cross(v1-v0, v2-v0), which is
// exactly what se_light_face_shade() computes, so a face that is outward here
// is outward to the engine too.
static bool face_normal(tux_face_t const* f, float out[3]) {
    tux_vtx_t const* a = &s_vtx[f->v[0]];
    tux_vtx_t const* b = &s_vtx[f->v[1]];
    tux_vtx_t const* c = &s_vtx[f->v[2]];

    float const ux = b->x - a->x, uy = b->y - a->y, uz = b->z - a->z;
    float const vx = c->x - a->x, vy = c->y - a->y, vz = c->z - a->z;
    float const nx = uy * vz - uz * vy;
    float const ny = uz * vx - ux * vz;
    float const nz = ux * vy - uy * vx;
    float const len2 = nx * nx + ny * ny + nz * nz;
    if (len2 < 1e-12f) {
        return false;
    }
    if (out) {
        float const inv = 1.0f / sqrtf(len2);
        out[0] = nx * inv;
        out[1] = ny * inv;
        out[2] = nz * inv;
    }
    return true;
}

static void add_face(int a, int b, int c, uint32_t argb, uint8_t two_sided) {
    if (s_nface >= TUX_FACE_MAX || a < 0 || b < 0 || c < 0) {
        return;
    }
    tux_face_t f;
    f.v[0] = (uint8_t)a;
    f.v[1] = (uint8_t)b;
    f.v[2] = (uint8_t)c;
    f.argb = argb;
    f.two_sided = two_sided;

    if (argb == COL_AUTO) {
        float n[3];
        if (face_normal(&f, n)) {
            f.argb = n[1] < -0.30f ? COL_BODY : COL_BACK;
        } else {
            f.argb = COL_BACK;
        }
    }
    s_face[s_nface++] = f;
}

// A ring of `seg` points around the body axis, ordered counter-clockwise seen
// from +z so that bands between two rings wind outward on their own.
static int add_ring(float z, float cy, float rx, float ry, int seg, float phase,
                    uint8_t spin) {
    int const base = s_nvert;
    for (int k = 0; k < seg; k++) {
        float const a = phase + (2.0f * (float)M_PI * (float)k) / (float)seg;
        add_vtx(rx * cosf(a), cy + ry * sinf(a), z, spin);
    }
    return base;
}

static void add_band(int lo, int hi, int seg) {
    for (int k = 0; k < seg; k++) {
        int const k1 = (k + 1) % seg;
        add_face(lo + k, lo + k1, hi + k1, COL_AUTO, 0);
        add_face(lo + k, hi + k1, hi + k, COL_AUTO, 0);
    }
}

static void add_cap(int ring, int apex, int seg, uint32_t argb) {
    for (int k = 0; k < seg; k++) {
        add_face(ring + k, ring + (k + 1) % seg, apex, argb, 0);
    }
}

static void build(void) {
    s_nvert = 0;
    s_nface = 0;

    // Prone penguin: tail behind and low, widest at the belly, neck, head.
    int const r0 = add_ring(-0.42f, -0.02f, 0.12f, 0.11f, 6, 0.0f, 0);
    int const r1 = add_ring(-0.16f, -0.05f, 0.20f, 0.18f, 6, 0.0f, 0);
    int const r2 = add_ring( 0.08f,  0.00f, 0.24f, 0.22f, 6, 0.0f, 0);
    int const r3 = add_ring( 0.30f,  0.03f, 0.21f, 0.20f, 6, 0.0f, 0);
    int const r4 = add_ring( 0.50f,  0.09f, 0.17f, 0.18f, 6, 0.0f, 0);
    add_band(r0, r1, 6);
    add_band(r1, r2, 6);
    add_band(r2, r3, 6);
    add_band(r3, r4, 6);
    add_cap(r4, add_vtx(0.0f, 0.24f, 0.60f, 0), 6, COL_BACK);

    // Beak: a cone whose base sits inside the head, so there is no opening
    // to see from behind and it needs no cap of its own.
    int const beak = add_ring(0.44f, 0.05f, 0.07f, 0.07f, 4, (float)M_PI / 4.0f, 0);
    add_cap(beak, add_vtx(0.0f, 0.01f, 0.86f, 0), 4, COL_BEAK);

    for (int side = -1; side <= 1; side += 2) {
        float const s = (float)side;
        int const a = add_vtx(s * 0.18f,  0.03f,  0.18f, 1);
        int const b = add_vtx(s * 0.17f, -0.10f, -0.06f, 1);
        int const c = add_vtx(s * 0.40f, -0.13f, -0.22f, 1);
        int const d = add_vtx(s * 0.34f,  0.01f,  0.02f, 1);
        add_face(a, b, c, COL_BACK, 1);
        add_face(a, c, d, COL_BACK, 1);

        int const e = add_vtx(s * 0.07f, -0.15f, -0.30f, 0);
        int const g = add_vtx(s * 0.21f, -0.15f, -0.26f, 0);
        int const h = add_vtx(s * 0.23f, -0.12f, -0.54f, 0);
        int const i = add_vtx(s * 0.09f, -0.12f, -0.58f, 0);
        add_face(e, g, h, COL_BEAK, 1);
        add_face(e, h, i, COL_BEAK, 1);
    }

    s_built = true;
}

void tux_draw(float const pos[3], float const basis[9], float flipper_lean,
              bool engine_mirror) {
    if (!s_built) {
        build();
    }

    // Model axes from the body basis: x = right, y = -down, z = forward.
    // right x (-down) == forward for physics' basis, so this mapping is a
    // rotation, not a reflection, and CCW-outward winding survives it.
    float const* right    = &basis[0];
    float const* forward  = &basis[3];
    float const* down     = &basis[6];

    if (flipper_lean >  FLIPPER_LEAN_MAX) flipper_lean =  FLIPPER_LEAN_MAX;
    if (flipper_lean < -FLIPPER_LEAN_MAX) flipper_lean = -FLIPPER_LEAN_MAX;
    float const cl = cosf(flipper_lean), sl = sinf(flipper_lean);

    float w[TUX_VTX_MAX][3];
    for (int i = 0; i < s_nvert; i++) {
        float lx = s_vtx[i].x, ly = s_vtx[i].y, lz = s_vtx[i].z;
        if (s_vtx[i].spin) {
            float const t = lx * cl - ly * sl;
            ly = lx * sl + ly * cl;
            lx = t;
        }
        w[i][0] = pos[0] + lx * right[0] - ly * down[0] + lz * forward[0];
        w[i][1] = pos[1] + lx * right[1] - ly * down[1] + lz * forward[1];
        w[i][2] = pos[2] + lx * right[2] - ly * down[2] + lz * forward[2];
        if (engine_mirror) {
            // Course space -> engine space. A reflection, which is why the
            // face winding gets swapped below (see tux.h).
            w[i][2] = -w[i][2];
        }
    }

    render_camera_t const cam = render_camera();

    for (int i = 0; i < s_nface; i++) {
        tux_face_t const* f = &s_face[i];
        // Swapping the last two corners turns the reflection above back into
        // a rotation, so the cross product below is still the outward normal
        // -- in engine space, which is the space `cam` lives in.
        int const v1 = engine_mirror ? f->v[2] : f->v[1];
        int const v2 = engine_mirror ? f->v[1] : f->v[2];
        float const* p0 = w[f->v[0]];
        float const* p1 = w[v1];
        float const* p2 = w[v2];

        // Back-face cull here: SynthEngine3D deliberately does not cull, it
        // rasterizes whatever it is given. Half of the mesh is hidden, so
        // dropping those faces before submitting them is free performance.
        float const ux = p1[0] - p0[0], uy = p1[1] - p0[1], uz = p1[2] - p0[2];
        float const vx = p2[0] - p0[0], vy = p2[1] - p0[1], vz = p2[2] - p0[2];
        float const nx = uy * vz - uz * vy;
        float const ny = uz * vx - ux * vz;
        float const nz = ux * vy - uy * vx;
        if (nx * nx + ny * ny + nz * nz < 1e-12f) {
            continue;
        }

        float const cx = (p0[0] + p1[0] + p2[0]) * (1.0f / 3.0f);
        float const cy = (p0[1] + p1[1] + p2[1]) * (1.0f / 3.0f);
        float const cz = (p0[2] + p1[2] + p2[2]) * (1.0f / 3.0f);
        if (nx * (cam.x - cx) + ny * (cam.y - cy) + nz * (cam.z - cz) <= 0.0f) {
            if (!f->two_sided) {
                continue;
            }
            // An open sheet seen from behind: swap two corners so the engine
            // derives the flipped normal and lights the visible side.
            p1 = w[v2];
            p2 = w[v1];
        }

        scene_tri(p0[0], p0[1], p0[2], p1[0], p1[1], p1[2],
                  p2[0], p2[1], p2[2], f->argb, 0u);
    }
}
