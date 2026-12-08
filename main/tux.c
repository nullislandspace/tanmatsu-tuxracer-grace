/* See tux.h. Model space: +x right, +y up out of the back, +z forward. */

#include "tux.h"

#include <math.h>

// se_scene.h pulls in stdbool.h, but the model state below is bool on its own.
#include <stdbool.h>

#include "esp_log.h"
#include "se_scene.h"

#include "render.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// The original's tux.tcl colours, as plain 8-bit argb. SynthEngine3D lights
// them (they are not emissive), so these are albedos, not screen colours.
#define COL_BODY   0xFF949494u   // 0.58 grey -- belly, the -y side
#define COL_BACK   0xFF26262Cu   // 0.15 -- back, head, flippers (see below)
#define COL_BEAK   0xFFA38A0Fu   // 0.64 / 0.54 / 0.06 -- beak and feet

// tux.tcl's black_penguin is 0.10 albedo, and this engine's shade floor is
// 1 - brightness: with sunny.dat that is 0.36, so a black face lands between
// 9 and 38 out of 255 on a hillside that reaches 237. Nothing reads there --
// back, head and flippers merge into one dark silhouette and the penguin
// loses its shape. A little more albedo keeps it black next to the snow while
// leaving the light something to model with.

// Body faces get their colour from which way they point, because that is what
// makes a penguin read as a penguin: black over the back, white from the
// flanks down to the belly.
//
// The threshold works with the ring pitch (BODY_SEG / BODY_PHASE). Ring
// vertices sit at 22.5, 67.5, 112.5 ... degrees, so each band face points at
// one of 45, 90, 135, 180 ... and its vertical component -- measured in model
// space, i.e. relative to the slope Tux is lying on, not to the world -- comes
// out at 0.73, 0.99, 0.73, 0.00, -0.72, -0.97, -0.72, 0.00. The threshold
// falls between 0.73 and 0.00, which makes the upper 135 degrees black and
// the rest white: a dark back with white flanks, and the white side of the
// silhouette against the snow.
#define PENGUIN_BLACK_ABOVE 0.55f

// 8 sides per ring, vertices offset by half a step so the faces land on the
// angles the threshold above was measured at.
#define BODY_SEG   8
#define BODY_PHASE ((float)M_PI / 8.0f)

// Body faces get their colour from that pattern. A face added with colour 0
// asks for the decision instead of specifying one.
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
    uint8_t spec;        // specular strength, 0..255 (see tux_draw)
    uint8_t shin;        // specular exponent: how tight the highlight is
} tux_face_t;

// 6 rings (8 sides each: 3 torso bands, neck, head, head cap) + beak + tail
// + (flipper, leg, foot, 3 toes, eye, iris) x 2 sides.
// 116 vertices / 121 faces at those numbers; the tables are roomier so a
// later part can be added without silently truncating an earlier one.
#define TUX_VTX_MAX  144
#define TUX_FACE_MAX 176

static tux_vtx_t  s_vtx[TUX_VTX_MAX];
static tux_face_t s_face[TUX_FACE_MAX];
static int        s_nvert;
static int        s_nface;
static bool       s_built;

// World-space corners, filled in once per frame. File scope rather than a
// local: it is over a kilobyte, tux_draw() is called from one task at a time,
// and a model draw should not be what fills up the stack.
static float s_world[TUX_VTX_MAX][3];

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
            f.argb = n[1] > PENGUIN_BLACK_ABOVE ? COL_BACK : COL_BODY;
        } else {
            f.argb = COL_BACK;
        }
    }

    // tux.tcl gives each material a specular colour and a shininess, and
    // black_penguin's is the *strongest* of them (0.5 at exponent 20 against
    // white_penguin's 0.2 at 50). That highlight is a large part of why the
    // original's black back reads as a glossy rounded shape instead of a
    // silhouette, and SynthEngine3D has no specular term at all (se_light.h),
    // so the game adds one -- see tux_draw().
    //
    // The exponents are the original's quartered. Those are per-fragment;
    // here a whole face gets one value, and a face is a fair fraction of
    // Tux's silhouette, so exponent 20 would put a highlight on one face of
    // ~120 in a hundred frames. Quartering keeps the *ordering* the materials
    // had (black glossiest, white tightest, beak a wet sheen) at a size that
    // actually shows up.
    if (f.argb == COL_BACK) {
        f.spec = 128;   // 0.5
        f.shin = 5;
    } else if (f.argb == COL_BODY) {
        f.spec = 51;    // 0.2
        f.shin = 12;
    } else {
        f.spec = 48;    // the beak and feet: 0.4, and yellow saturates fast
        f.shin = 3;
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

// The same band with a fixed colour: the neck and head are black all over in
// the original, so they do not get the black-back/white-flank pattern.
static void add_band_col(int lo, int hi, int seg, uint32_t argb) {
    for (int k = 0; k < seg; k++) {
        int const k1 = (k + 1) % seg;
        add_face(lo + k, lo + k1, hi + k1, argb, 0);
        add_face(lo + k, hi + k1, hi + k, argb, 0);
    }
}

static void add_cap(int ring, int apex, int seg, uint32_t argb) {
    for (int k = 0; k < seg; k++) {
        add_face(ring + k, ring + (k + 1) % seg, apex, argb, 0);
    }
}

// A four-corner sheet as two triangles. `two_sided` because every sheet here
// (flipper, foot, toes, eye) is a flat piece of skin with no back to it.
static void add_quad(int a, int b, int c, int d, uint32_t argb, uint8_t two_sided) {
    add_face(a, b, c, argb, two_sided);
    add_face(a, c, d, argb, two_sided);
}

static char const TAG[] = "tux_model";

// Brighten one face's colour by a specular bonus, per channel, saturating at
// full rather than wrapping. The alpha is the engine's blend/flag channel and
// stays as it is.
static uint32_t add_spec(uint32_t argb, int add) {
    int r = (int)((argb >> 16) & 0xFFu) + add;
    int g = (int)((argb >> 8) & 0xFFu) + add;
    int b = (int)(argb & 0xFFu) + add;
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return (argb & 0xFF000000u) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static void build(void) {
    s_nvert = 0;
    s_nface = 0;

    // Prone penguin: tail behind and low, widest at the belly, neck, head.
    //
    // Sized off tux.tcl rather than eyeballed. With its root scale (0.35) the
    // original is 1.18 m from head top to foot sole, 0.60 m across the widest
    // ring of its torso and 0.50 m tall; its feet trail 0.52 m behind the
    // origin with toes 0.23 m to the side, well inside that body width. Lying
    // belly-down, the torso's own semi-axes are 0.30 across, 0.25 out of the
    // back and 0.32 along the hill -- wider than tall, which is why rx and ry
    // differ. Everything else (beak, tail, flippers, legs, feet, eyes) is kept
    // inside those numbers, because an elongated body with feet splayed wider
    // than it is what makes a penguin read as a dark blob with two yellow
    // wings and nothing else.
    //
    // Six rings rather than five, because the last two are a head with *sides*
    // and a top: the eye patches need something to sit on, and a single cone
    // on the last ring buries them inside it.
    int const r0 = add_ring(-0.32f, -0.02f, 0.16f, 0.14f, BODY_SEG, BODY_PHASE, 0);
    int const r1 = add_ring(-0.16f, -0.04f, 0.26f, 0.22f, BODY_SEG, BODY_PHASE, 0);
    int const r2 = add_ring( 0.02f, -0.05f, 0.29f, 0.24f, BODY_SEG, BODY_PHASE, 0);
    int const r3 = add_ring( 0.20f, -0.02f, 0.26f, 0.22f, BODY_SEG, BODY_PHASE, 0);
    int const r4 = add_ring( 0.38f,  0.03f, 0.18f, 0.17f, BODY_SEG, BODY_PHASE, 0);
    int const r5 = add_ring( 0.54f,  0.09f, 0.15f, 0.15f, BODY_SEG, BODY_PHASE, 0);

    // The torso takes the black-back / white-belly pattern. Neck and head are
    // black all over, which is what tux.tcl's neck and head spheres are.
    add_band(r0, r1, BODY_SEG);
    add_band(r1, r2, BODY_SEG);
    add_band(r2, r3, BODY_SEG);
    add_band_col(r3, r4, BODY_SEG, COL_BACK);
    add_band_col(r4, r5, BODY_SEG, COL_BACK);
    add_cap(r5, add_vtx(0.0f, 0.16f, 0.62f, 0), BODY_SEG, COL_BACK);

    // Tail: tux.tcl hangs a squashed sphere (0.2 x 0.3 x 0.1, black) off a
    // joint below and behind the body and tips it back by 60 deg, which is
    // *up* relative to the belly. Three faces is enough to read as a tail from
    // a camera behind and above. It also has to stay clear of the feet: the
    // version here used to hang low and wide, straight over both of them,
    // which is one way to make a penguin look like it has no legs.
    int const tl1 = add_vtx(-0.08f,  0.00f, -0.30f, 0);
    int const tl2 = add_vtx( 0.08f,  0.00f, -0.30f, 0);
    int const tl3 = add_vtx( 0.00f, -0.09f, -0.32f, 0);
    int const tl4 = add_vtx( 0.00f,  0.10f, -0.45f, 0);
    add_face(tl1, tl2, tl4, COL_BACK, 0);
    add_face(tl2, tl3, tl4, COL_BACK, 0);
    add_face(tl3, tl1, tl4, COL_BACK, 0);

    // Beak: a cone whose base sits inside the head, so there is no opening
    // to see from behind and it needs no cap of its own.
    // tux.tcl's beak is a flat ellipse 0.13 x 0.07 x 0.22 (unscaled), i.e.
    // barely 0.11 m long once the root scale is applied -- not the 0.4 m spike
    // this used to be, which was a third of the bird and the first thing you
    // saw instead of the body.
    int const beak = add_ring(0.58f, 0.02f, 0.065f, 0.05f, 4, (float)M_PI / 4.0f, 0);
    add_cap(beak, add_vtx(0.0f, -0.01f, 0.71f, 0), 4, COL_BEAK);

    // Eyes: tux.tcl puts a white ellipse (0.1 x 0.13 x 0.03, so a disc facing
    // forward) on each side of the head with a dark iris on top of it. Facing
    // forward is exactly what makes them invisible here: the camera sits behind
    // and above, and the head is in the way. Laid flat on the head's upper
    // flank instead, a little above the ring surface wherever it sits so the
    // zbuffer never has to resolve an eye that is half inside a head, with the
    // iris a little above the white of it. Two-sided because a patch of skin
    // has no inside to cull by.
    for (int side = -1; side <= 1; side += 2) {
        float const s = (float)side;
        int const e1 = add_vtx(s * 0.055f, 0.245f, 0.505f, 0);
        int const e2 = add_vtx(s * 0.125f, 0.192f, 0.505f, 0);
        int const e3 = add_vtx(s * 0.125f, 0.177f, 0.405f, 0);
        int const e4 = add_vtx(s * 0.055f, 0.223f, 0.405f, 0);
        add_quad(e1, e2, e3, e4, COL_BODY, 1);

        int const i1 = add_vtx(s * 0.075f, 0.262f, 0.492f, 0);
        int const i2 = add_vtx(s * 0.112f, 0.210f, 0.492f, 0);
        int const i3 = add_vtx(s * 0.112f, 0.194f, 0.418f, 0);
        int const i4 = add_vtx(s * 0.075f, 0.246f, 0.418f, 0);
        add_quad(i1, i2, i3, i4, COL_BACK, 1);
    }

    for (int side = -1; side <= 1; side += 2) {
        float const s = (float)side;
        // Flippers lie along the flank: tux.tcl's shoulder joint is 0.20 m off
        // the axis and its upper arm 0.12 m long, so a flipper only clears the
        // 0.30 m half-width of the torso by a few centimetres. Reaching 0.40 m
        // here made them the widest thing about the bird, which is a large part
        // of why the silhouette read as two wings instead of a penguin.
        int const a = add_vtx(s * 0.16f,  0.04f,  0.16f, 1);
        int const b = add_vtx(s * 0.15f, -0.09f, -0.04f, 1);
        int const c = add_vtx(s * 0.33f, -0.11f, -0.18f, 1);
        int const d = add_vtx(s * 0.27f,  0.03f,  0.04f, 1);
        add_face(a, b, c, COL_BACK, 1);
        add_face(a, c, d, COL_BACK, 1);

        // Legs: tux.tcl's thigh and calf are beak_colour, not black -- yellow
        // legs -- and they are thin rods (0.02 x 0.11 x 0.02 and 0.02 x 0.06 x
        // 0.02 after the root scale) hanging from a hip 0.10 m off the axis,
        // under the rear of the body. Upright "down" is prone "behind", so a
        // leg trails the body's rear end at hip height rather than sticking
        // down beside it: the part that reads is the stretch between the rear
        // ring and the sole, which is why hip, knee and ankle below all stay
        // within the 0.30 m half-width of the torso.
        int const l1 = add_vtx(s * 0.11f, -0.03f, -0.27f, 0);
        int const l2 = add_vtx(s * 0.14f, -0.15f, -0.34f, 0);
        int const l3 = add_vtx(s * 0.18f, -0.13f, -0.44f, 0);
        int const l4 = add_vtx(s * 0.14f, -0.01f, -0.40f, 0);
        add_face(l1, l2, l3, COL_BEAK, 1);
        add_face(l1, l3, l4, COL_BEAK, 1);

        // Foot: makeFoot() is a flat base (0.25 x 0.08 x 0.18) under a scale of
        // (1.1, 1.0, 1.3), i.e. a sole 0.13 m across and 0.11 m long once the
        // root scale is applied, centred 0.17 m off the axis. That is well
        // inside the 0.30 m half-width of the torso, and its own thin axis
        // points at the sky here, so the sole is the face the chase camera
        // looks down onto -- which is what makes trailing feet read at all.
        int const f1 = add_vtx(s * 0.130f,  0.00f, -0.39f, 0);
        int const f2 = add_vtx(s * 0.190f, -0.13f, -0.44f, 0);
        int const f3 = add_vtx(s * 0.250f, -0.11f, -0.52f, 0);
        int const f4 = add_vtx(s * 0.185f,  0.01f, -0.50f, 0);
        add_quad(f1, f2, f3, f4, COL_BEAK, 1);

        // Toes: three flattened spheres fanned out of the foot base, one
        // straight and two at +/-30 deg. Same fan, off the back edge of the
        // sole, where they land as three yellow points behind Tux.
        int const b1 = add_vtx(s * 0.240f, -0.04f, -0.53f, 0);
        int const b2 = add_vtx(s * 0.175f, -0.09f, -0.55f, 0);
        add_face(f3, add_vtx(s * 0.270f, -0.04f, -0.57f, 0), b1, COL_BEAK, 1);
        add_face(b1, add_vtx(s * 0.195f, -0.09f, -0.60f, 0), b2, COL_BEAK, 1);
        add_face(b2, add_vtx(s * 0.100f, -0.09f, -0.54f, 0), f2, COL_BEAK, 1);
    }

    s_built = true;

    // add_vtx()/add_face() drop what does not fit rather than grow the
    // tables, so a truncated mesh would simply be a penguin with a piece
    // missing -- which is exactly the kind of bug that is invisible from a
    // screenshot. Say so once, at the moment it happens.
    if (s_nvert >= TUX_VTX_MAX || s_nface >= TUX_FACE_MAX) {
        ESP_LOGE(TAG, "mesh truncated: %d/%d verts, %d/%d faces", s_nvert, TUX_VTX_MAX,
                 s_nface, TUX_FACE_MAX);
    } else {
        ESP_LOGI(TAG, "mesh built: %d verts, %d faces", s_nvert, s_nface);
    }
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

    for (int i = 0; i < s_nvert; i++) {
        float lx = s_vtx[i].x, ly = s_vtx[i].y, lz = s_vtx[i].z;
        if (s_vtx[i].spin) {
            float const t = lx * cl - ly * sl;
            ly = lx * sl + ly * cl;
            lx = t;
        }
        s_world[i][0] = pos[0] + lx * right[0] - ly * down[0] + lz * forward[0];
        s_world[i][1] = pos[1] + lx * right[1] - ly * down[1] + lz * forward[1];
        s_world[i][2] = pos[2] + lx * right[2] - ly * down[2] + lz * forward[2];
        if (engine_mirror) {
            // Course space -> engine space. A reflection, which is why the
            // face winding gets swapped below (see tux.h).
            s_world[i][2] = -s_world[i][2];
        }
    }

    render_camera_t const cam = render_camera();

    // The course light, for the specular term below. Read once, because it is
    // the same directional light for every face of a 1.5 m penguin.
    float light[3];
    bool const lit = render_light_dir(light);

    for (int i = 0; i < s_nface; i++) {
        tux_face_t const* f = &s_face[i];
        // Swapping the last two corners turns the reflection above back into
        // a rotation, so the cross product below is still the outward normal
        // -- in engine space, which is the space `cam` lives in.
        int const v1 = engine_mirror ? f->v[2] : f->v[1];
        int const v2 = engine_mirror ? f->v[1] : f->v[2];
        float const* p0 = s_world[f->v[0]];
        float const* p1 = s_world[v1];
        float const* p2 = s_world[v2];

        // Back-face cull here: SynthEngine3D deliberately does not cull, it
        // rasterizes whatever it is given. Half of the mesh is hidden, so
        // dropping those faces before submitting them is free performance.
        float const ux = p1[0] - p0[0], uy = p1[1] - p0[1], uz = p1[2] - p0[2];
        float const vx = p2[0] - p0[0], vy = p2[1] - p0[1], vz = p2[2] - p0[2];
        float nx = uy * vz - uz * vy;
        float ny = uz * vx - ux * vz;
        float nz = ux * vy - uy * vx;
        float const nlen2 = nx * nx + ny * ny + nz * nz;
        if (nlen2 < 1e-12f) {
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
            p1 = s_world[v2];
            p2 = s_world[v1];
            nx = -nx;
            ny = -ny;
            nz = -nz;
        }

        // Specular. The engine shades diffuse only (se_light.h), and tux.tcl's
        // materials all ask for a highlight -- black_penguin's the strongest,
        // which is what makes the original's back look wet and rounded instead
        // of flat. Blinn-Phong on the face's own normal and centroid, added to
        // the albedo the engine then lights: cheap, and it lands on the faces
        // that already face between the eye and the sun, i.e. the bright ones.
        uint32_t argb = f->argb;
        if (lit && f->spec) {
            float ex = cam.x - cx, ey = cam.y - cy, ez = cam.z - cz;
            float const elen2 = ex * ex + ey * ey + ez * ez;
            if (elen2 > 1e-12f) {
                float const einv = 1.0f / sqrtf(elen2);
                ex *= einv;
                ey *= einv;
                ez *= einv;
                float const hx = light[0] + ex, hy = light[1] + ey, hz = light[2] + ez;
                float const hlen2 = hx * hx + hy * hy + hz * hz;
                if (hlen2 > 1e-12f) {
                    float d = (hx * nx + hy * ny + hz * nz) / sqrtf(nlen2 * hlen2);
                    if (d > 0.0f) {
                        int const add = (int)(((float)f->spec / 255.0f) *
                                              powf(d, (float)f->shin) * 255.0f + 0.5f);
                        if (add > 0) {
                            argb = add_spec(argb, add);
                        }
                    }
                }
            }
        }

        scene_tri(p0[0], p0[1], p0[2], p1[0], p1[1], p1[2],
                  p2[0], p2[1], p2[2], argb, 0u);
    }
}
