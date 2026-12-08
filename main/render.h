// The 3D view: the camera, the terrain, the course objects and the sky.
//
// This is the whole renderer. There is no GL compatibility layer anywhere in
// this app: geometry goes straight into SynthEngine3D's scene pipeline
// (scene_tri / scene_textured_tri) and the engine's z-buffered rasterizer
// resolves visibility, so the camera can be moved freely and the course can
// be drawn in any order. What came over from the original engine is the
// *camera math* and the *scene layout* -- view.c's camera-on-a-string and
// course_render.c's terrain plates, tree crosses and item banners -- because
// those are what make Tux Racer feel like Tux Racer. The fixed-function GL
// drawing itself is gone.
//
// Two things the original did with GL and this one cannot, both replaced on
// purpose:
//   - the six-face textured skybox becomes a CPU gradient (fog colour at the
//     projected horizon, sky_zenith_argb at the top) plus scene_point stars
//     at night. Six 512x512 sky faces would be 1.5 MB of PSRAM for a
//     background that is, in the end, a vertical ramp.
//   - GL's per-fragment linear fog becomes per-triangle fog: near plates are
//     textured and lit by the engine light, plates whose fog factor is high
//     are drawn flat in a colour already mixed with the fog colour, using
//     the texture's mean colour. Terrain textures are opaque, so a flat
//     plate is a legitimate far-distance stand-in; the tree and herring
//     sprites are cut-out, so those stay textured and fog by light level.

#pragma once

#include <stdbool.h>

#include "pax_gfx.h"
#include "se_texture.h"

#include "course.h"
#include "phys.h"

// Camera modes, the port of the original's view_mode_t (BEHIND is the
// camera-on-a-string default, FOLLOW keeps the camera uphill of Tux, ABOVE
// looks straight down the hill).
typedef enum {
    RENDER_CAM_BEHIND = 0,
    RENDER_CAM_FOLLOW,
    RENDER_CAM_ABOVE,
    RENDER_CAM_MODE_COUNT
} render_cam_mode_t;

typedef struct {
    course_t const* course;
    course_lighting_t light;

    // Loaded from the course's own `texture=` rows, so a course that uses a
    // tree type this app has no PNG for simply does not draw it.
    se_texture_t* terrain[COURSE_TERRAIN_KINDS];
    uint32_t      terrain_flat[COURSE_TERRAIN_KINDS];  // mean colour, or fallback
    se_texture_t* tree[COURSE_TREE_TYPES_MAX];
    se_texture_t* item[COURSE_ITEM_TYPES_MAX];

    // Camera state, i.e. the original's plyr->view. cam is view.pos, dir is
    // view.dir; both are filtered frame to frame, so they have to survive
    // between render_frame() calls. right/up/fwd are the resulting basis,
    // used for culling before anything gets projected.
    float cam[3], dir[3];
    float right[3], up[3], fwd[3];
    float yaw, pitch, roll;
    // view.plyr_pos: the player position the camera was last filtered
    // against, which FOLLOW mode interpolates from. cam_ready is
    // view.initialized -- false until the first frame has placed the camera.
    float plyr_pos[3];
    bool  cam_ready;
    int   cam_mode;   // render_cam_mode_t

    // Derived from `light` once per lighting change: how much of the
    // illumination is directional, the chromatic cast for the scene tint,
    // and the fog ramp.
    float brightness;
    float tint_rg, tint_b;      // 0..32, 32 = no cast
    float fog_rgb[3];           // 0..255
    float fog_lum;
    bool  fog_on;
    float fog_start, fog_end;
    float draw_distance;

    // Half-resolution rendering: the scene goes into a PSRAM layer at half
    // size and the PPA scales it up. Off unless the layer was allocatable.
    bool half_on, half_ok;

    // Textured-triangle budget left to the terrain after reserving room for
    // the course objects, and last frame's counters for the HUD/stats log.
    int  terrain_budget;
    int  n_tri, n_ttri, n_drop;
    float ms_draw;
} render_t;

// Load `course`'s textures and pick up `lighting_name`. `r` must start
// zeroed (or have render_close() called on it first). Textures are the only
// thing this allocates that render_close() gives back, so switching course
// means close + open.
bool render_open(render_t* r, course_t const* course, char const* lighting_name);
void render_close(render_t* r);

// Swap the lighting preset without touching the textures (the race options
// menu does this between runs). False for an unknown preset name.
bool render_set_lighting(render_t* r, char const* name);

// Half-resolution rendering. Only takes effect when the shared half-size
// layer exists; render_half_res() reports what the next frame will actually
// do, which is what the settings menu should show.
void render_set_half_res(render_t* r, bool on);
bool render_half_res(render_t const* r);

// Camera mode for the next frames. The race options menu sets this from the
// original's "Camera mode" option.
void render_set_camera_mode(render_t* r, int mode);
int  render_camera_mode(render_t const* r);

// The camera on its own, no drawing. A race that gets rebuilt to an instant
// (game_seek()) has to step the camera filters along with the physics, or
// the camera in that frame is whatever the previous position left behind and
// the picture stops being a function of the instant. `dt` is the same step
// each physics step used.
void render_step_camera(render_t* r, phys_t const* p, float dt);

// Drop the smoothed camera state, so the next frame places the camera fresh
// at Tux -- the state a race is in at the start line.
void render_reset_camera(render_t* r);

// One frame: update the camera from `p`, draw sky, Tux, objects and terrain
// into `fb`, and leave `fb` ready for the HUD to be drawn over it. `dt` is
// the same step physics just used, because the camera filters are driven by
// it; pass 0 to re-place the camera without smoothing (the paused screen).
void render_frame(render_t* r, phys_t const* p, pax_buf_t* fb, float dt);

// The frozen hill a menu is opened over. Same picture render_frame() would
// draw with dt == 0, but the first frame caches it in the half-resolution
// layer and every frame after that is one PPA upscale, which is what makes a
// menu over a race answer a key press. `fb` ends up ready for the menu to be
// drawn over it, exactly as after render_frame().
void render_backdrop(render_t* r, phys_t const* p, pax_buf_t* fb);

// Drop that cache. render_frame() itself never fills it, so a race that drew
// full frames does not leave a half-size hill behind by accident -- this is
// for the callers that change what the hill looks like without drawing it.
void render_backdrop_invalidate(render_t* r);

// The flat colour behind a menu, filled by the PPA instead of the CPU.
// Returns false when the PPA is unavailable and the caller should fall back
// to pax_background(). True leaves `fb` cache-invalidated, ready for the
// menu to be drawn over it.
bool render_fill_backdrop(pax_buf_t* fb, uint32_t argb);

// Where the camera ended up, for anything that needs to know what the player
// is looking at (the minimap, a future replay camera).
void render_camera_pos(render_t const* r, float out[3]);

// Engine-space unit vector towards the course light, or false when the active
// lighting preset has none. For geometry this file lights by hand rather than
// submitting to the engine's shading (tux.c's specular term).
bool render_light_dir(float out[3]);
