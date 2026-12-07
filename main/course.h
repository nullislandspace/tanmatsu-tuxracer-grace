#pragma once

// Course data. tools/tcl2dat.py transpiled the original game's Tcl level
// scripts into assets/courses/<slug>/course.dat plus the binary heightfield
// blobs, and this module is the only reader for them. Axis convention is
// identical to the original engine: x across the hill, y up, z along the
// track, downhill is -z.

#include <stdbool.h>
#include <stdint.h>

#define COURSE_SLUG_MAX     48
#define COURSE_NAME_MAX     64
#define COURSE_AUTHOR_MAX   48
#define COURSE_DESC_MAX     192
#define COURSE_PATH_MAX     128

#define COURSE_INDEX_MAX    16    // courses/index.dat has 13 open_course rows
#define COURSE_TERRAIN_KINDS 3    // 0 ice, 1 rock, 2 snow (terrain.bin values)
#define COURSE_TREE_TYPES_MAX 8
#define COURSE_ITEM_TYPES_MAX 16

// objects.bin flags bits. The original kept one field per item for three
// states -- collectable == -1 "not a collectable type", 1 "still on the
// hill", 0 "already eaten" -- which is fine when only physics reads it and
// not when a renderer has to tell a banner (drawn forever) from a herring
// that is gone (not drawn). Type and state get one bit each here.
#define COURSE_OBJ_COLLECTABLE (1u << 0)  // this item's type can be collected
#define COURSE_OBJ_DRAWABLE    (1u << 1)  // drawn in the 3D view
#define COURSE_OBJ_NORMAL      (1u << 2)  // the item type supplies a banner normal
#define COURSE_OBJ_EATEN       (1u << 3)  // physics collected it; restart clears it

// Compression depth per surface, from the original phys_sim.c. Kept here so
// physics and rendering agree on which surface Tux is actually touching.
#define COURSE_COMPRESSION_ICE  0.03f
#define COURSE_COMPRESSION_ROCK 0.01f
#define COURSE_COMPRESSION_SNOW 0.11f

// One row of courses/index.dat — everything the course-select menu shows.
typedef struct {
    char  slug[COURSE_SLUG_MAX];
    char  name[COURSE_NAME_MAX];
    char  description[COURSE_DESC_MAX];
    float par_time;
    char  preview[COURSE_PATH_MAX];
} course_info_t;

typedef struct {
    bool  present;
    char  name[16];
    char  texture[COURSE_PATH_MAX];
    float friction;     // course.dat `friction` row
    float compression;  // surface "give" before the glute spring engages
} course_terrain_t;

typedef struct {
    bool  present;
    char  name[32];
    char  texture[COURSE_PATH_MAX];   // empty = drawn as a flat coloured quad
    float diameter;
    float height;
    float vary;                       // per-instance size jitter, baked in objects.bin
} course_tree_type_t;

typedef struct {
    bool  present;
    char  name[32];
    char  texture[COURSE_PATH_MAX];
    float diameter;
    float height;
    float above_ground;
    bool  collectable;   // counts as a herring
    bool  reset_point;   // "float": falling past it drags Tux back upstream
    // Some item types are drawn as a banner with a fixed facing (the finish
    // and start lines) instead of a billboard turned towards the camera.
    // course.dat spells that out with normal="x y z".
    bool  has_normal;
    float normal[3];
} course_item_type_t;

// One row of objects.bin. x/z are already world units (z negative downhill);
// tree size jitter is baked into height/diameter by the transpiler.
typedef struct {
    uint8_t kind;        // 0 tree, 1 item
    uint8_t type_index;  // index into trees[] / items[]
    uint8_t flags;       // mask of COURSE_OBJ_*
    float   x, z;
    // Ground height the transpiler could not know (it needs the heightfield),
    // so course_load() fills it once from the grid: for an item this already
    // includes the type's above_ground, i.e. this is where the quad stands.
    // Cache only -- physics derives the same number from its own sample.
    float   y;
    float   height;
    float   diameter;
} course_object_t;

// Result of sampling the heightfield at one (x,z). One traversal computes
// everything the physics step and the renderer need, so callers cache it.
typedef struct {
    float y;                 // surface height
    float nml[3];            // interpolated+flattened course normal, unit length
    float weight[COURSE_TERRAIN_KINDS]; // surface-type weights, sum ~1
    int   dominant;          // heaviest weight's kind
    float dist_down;         // -z, how far down the hill
} course_sample_t;

typedef struct {
    bool loaded;
    char slug[COURSE_SLUG_MAX];
    char name[COURSE_NAME_MAX];
    char author[COURSE_AUTHOR_MAX];
    char description[COURSE_DESC_MAX];
    char preview[COURSE_PATH_MAX];

    int   nx, ny;
    float course_width, course_length;
    float play_width, play_length;   // Tux is clamped inside these
    float angle_deg;                 // hill slope, degrees
    float elev_scale, base_height;
    float start_x, start_z;

    course_terrain_t   terrain[COURSE_TERRAIN_KINDS];
    course_tree_type_t trees[COURSE_TREE_TYPES_MAX];
    course_item_type_t items[COURSE_ITEM_TYPES_MAX];
    int                tree_type_count;
    int                item_type_count;

    // Mirrored courses are baked at load time (see course_load) rather than
    // flipped at draw time, so nothing downstream needs a mirror flag.
    bool mirrored;

    uint8_t*        elev;         // nx*ny, source bytes
    uint8_t*        terrain_map;  // nx*ny, 0 ice / 1 rock / 2 snow
    float*          node_y;       // nx*ny world heights (PSRAM)
    float*          node_nml;     // nx*ny*3 unit normals (PSRAM)
    course_object_t* objects;
    int             object_count;
} course_t;

// courses/index.dat. Loaded once; order is the menu order.
int                  course_index_count(void);
course_info_t const* course_index_get(int idx);            // NULL when out of range
int                  course_index_find(char const* slug);  // -1 when unknown

// Load `slug` into `c`, freeing anything it already holds. `mirrored` flips
// the course left/right, exactly like the original "Mirror course" option.
// False on any failure; `c` is left unloaded.
bool course_load(course_t* c, char const* slug, bool mirrored);
void course_unload(course_t* c);

// Node access: i across (0..nx-1), j down the hill (0 = start line).
int  course_node_index(course_t const* c, int i, int j);
float course_node_height(course_t const* c, int i, int j);
void  course_node_pos(course_t const* c, int i, int j, float out[3]);

// Sampling of the heightfield, copied from the original phys_sim.c:
// clamped grid indices, the half-cell triangle choice, then barycentric
// interpolation of height, normal and surface type.
void course_sample(course_t const* c, float x, float z, course_sample_t* out);

// Signed distance from `pos` to the local course plane: negative = below the
// surface. Same construction as the original get_local_course_plane().
float course_plane_distance(course_t const* c, float const pos[3],
                            course_sample_t* sample);

// Play bounds: Tux may not leave these, and passing the far end of the
// course ends the race.
float course_bound_min_x(course_t const* c);
float course_bound_max_x(course_t const* c);

// Lighting presets as offered by the race options menu (assets/lighting/).
typedef struct {
    bool  present;
    char  name[16];
    bool  light_on;
    // As authored in the .dat: an OpenGL light position with w == 0, i.e. a
    // direction vector. The original called setup_view_matrix() before
    // setup_course_lighting(), so GL multiplied this into *eye* space: its
    // three components are along the camera's right / up / backward axes, and
    // the light followed the camera. render.c un-applies that basis every
    // frame, which is what keeps the slope lit the way the original lit it.
    float light_dir[3];
    float diffuse[3];
    float ambient[3];
    bool  fog_on;
    float fog_start, fog_end;
    uint32_t fog_argb;         // fog colour, 8-bit per channel
    uint32_t sky_zenith_argb;  // top of the sky gradient
    float  draw_distance;      // far geometry cull, world units
    bool   night;              // drives stars + the darker tint
} course_lighting_t;

int         course_lighting_count(void);
char const* course_lighting_name(int idx);
bool        course_lighting_load(char const* name, course_lighting_t* out);
