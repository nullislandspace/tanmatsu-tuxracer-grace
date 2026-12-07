#include "course.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "dat.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static char const TAG[] = "course";

static char const COURSE_DIR[]    = "courses";
static char const COURSE_INDEX[]  = "courses/index.dat";
static char const LIGHTING_DIR[]  = "lighting";
// find_course_normal(): how far in from a triangle's edges the smoothed
// vertex normals still dominate (dimensionless), from phys_sim.c.
#define NORMAL_INTERPOLATION_LIMIT 0.05f

static void normalize3(float v[3]) {
    float const len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len > 1e-6f) {
        v[0] /= len;
        v[1] /= len;
        v[2] /= len;
    } else {
        v[0] = 0.0f;
        v[1] = 1.0f;
        v[2] = 0.0f;
    }
}

// The three lighting presets the original race-options menu offers.
static char const* const LIGHTING_NAMES[] = { "sunny", "cloudy", "night" };
static int const LIGHTING_NAME_COUNT =
    (int)(sizeof(LIGHTING_NAMES) / sizeof(LIGHTING_NAMES[0]));

// The original used a textured skybox; we draw a two-colour vertical
// gradient instead, so the zenith colour is authored here per preset and
// blended into the file's fog colour at the horizon.
static uint32_t sky_zenith_for(char const* name) {
    if (!strcmp(name, "sunny")) return 0xFF4777E6u;   // deep blue
    if (!strcmp(name, "cloudy")) return 0xFF7A8290u;  // overcast grey
    if (!strcmp(name, "night"))  return 0xFF050A24u;  // near-black blue
    return 0xFF305070u;
}

// ------------------------------------------------------------------
// courses/index.dat
// ------------------------------------------------------------------
static course_info_t s_index[COURSE_INDEX_MAX];
static int           s_index_count = -1;  // -1 = not loaded yet

static bool index_rec(dat_rec_t const* rec, void* user) {
    course_info_t* list = (course_info_t*)user;
    if (strcmp(rec->kind, "open_course") != 0) return true;  // cup/race rows unused
    if (s_index_count >= COURSE_INDEX_MAX) {
        ESP_LOGW(TAG, "course index full, ignoring further courses");
        return false;
    }
    course_info_t* info = &list[s_index_count];
    memset(info, 0, sizeof(*info));

    char const* slug = dat_field(rec, "course");
    if (!slug) {
        ESP_LOGW(TAG, "index record without a course= slug");
        return true;
    }
    snprintf(info->slug, sizeof(info->slug), "%s", slug);
    char const* name = dat_field(rec, "name");
    snprintf(info->name, sizeof(info->name), "%s", name ? name : slug);
    char const* desc = dat_field(rec, "description");
    snprintf(info->description, sizeof(info->description), "%s", desc ? desc : "");
    char const* preview = dat_field(rec, "preview");
    snprintf(info->preview, sizeof(info->preview), "%s",
             preview ? preview : "courses/nopreview.png");
    if (!dat_get_float(rec, "par_time", &info->par_time)) {
        ESP_LOGW(TAG, "%s has no par_time, assuming 60 s", info->slug);
        info->par_time = 60.0f;
    }
    s_index_count++;
    return true;
}

static void index_load(void) {
    s_index_count = 0;
    char path[256];
    app_asset_path(path, sizeof(path), COURSE_INDEX);
    if (!dat_read_file(path, index_rec, s_index)) {
        ESP_LOGE(TAG, "cannot read course index %s", path);
        s_index_count = 0;
    }
    ESP_LOGI(TAG, "course index: %d courses", s_index_count);
}

int course_index_count(void) {
    if (s_index_count < 0) index_load();
    return s_index_count;
}

course_info_t const* course_index_get(int idx) {
    if (idx < 0 || idx >= course_index_count()) return NULL;
    return &s_index[idx];
}

int course_index_find(char const* slug) {
    if (!slug) return -1;
    for (int i = 0; i < course_index_count(); i++) {
        if (strcmp(s_index[i].slug, slug) == 0) return i;
    }
    return -1;
}

// ------------------------------------------------------------------
// allocation helpers — the heightfields are far too big for internal RAM
// ------------------------------------------------------------------
static void* big_malloc(size_t n) {
    void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    if (!p) p = malloc(n);
    return p;
}

void course_unload(course_t* c) {
    if (!c) return;
    free(c->elev);
    free(c->terrain_map);
    free(c->node_y);
    free(c->node_nml);
    free(c->objects);
    memset(c, 0, sizeof(*c));
}

// ------------------------------------------------------------------
// course.dat records
// ------------------------------------------------------------------
static char const* const TERRAIN_KEYS[COURSE_TERRAIN_KINDS] = { "ice", "rock",
                                                                "snow" };

static bool course_rec(dat_rec_t const* rec, void* user) {
    course_t* c = (course_t*)user;

    if (!strcmp(rec->kind, "course")) {
        char const* v;
        v = dat_field(rec, "slug");
        if (v) snprintf(c->slug, sizeof(c->slug), "%s", v);
        v = dat_field(rec, "name");
        if (v) snprintf(c->name, sizeof(c->name), "%s", v);
        v = dat_field(rec, "author");
        if (v) snprintf(c->author, sizeof(c->author), "%s", v);
        v = dat_field(rec, "description");
        if (v) snprintf(c->description, sizeof(c->description), "%s", v);
    } else if (!strcmp(rec->kind, "dim")) {
        dat_get_float(rec, "course_width", &c->course_width);
        dat_get_float(rec, "course_length", &c->course_length);
        dat_get_float(rec, "play_width", &c->play_width);
        dat_get_float(rec, "play_length", &c->play_length);
    } else if (!strcmp(rec->kind, "grid")) {
        dat_get_int(rec, "nx", &c->nx);
        dat_get_int(rec, "ny", &c->ny);
    } else if (!strcmp(rec->kind, "angle")) {
        dat_get_float(rec, "value", &c->angle_deg);
    } else if (!strcmp(rec->kind, "elev_scale")) {
        dat_get_float(rec, "value", &c->elev_scale);
    } else if (!strcmp(rec->kind, "base_height")) {
        dat_get_float(rec, "value", &c->base_height);
    } else if (!strcmp(rec->kind, "start_pt")) {
        dat_get_float(rec, "x", &c->start_x);
        dat_get_float(rec, "z", &c->start_z);
    } else if (!strcmp(rec->kind, "friction")) {
        for (int k = 0; k < COURSE_TERRAIN_KINDS; k++) {
            dat_get_float(rec, TERRAIN_KEYS[k], &c->terrain[k].friction);
        }
    } else if (!strcmp(rec->kind, "terrain_tex")) {
        char const* kind = dat_field(rec, "kind");
        char const* tex  = dat_field(rec, "texture");
        if (!kind || !tex) return true;
        for (int k = 0; k < COURSE_TERRAIN_KINDS; k++) {
            if (strcmp(kind, TERRAIN_KEYS[k]) != 0) continue;
            c->terrain[k].present = true;
            snprintf(c->terrain[k].name, sizeof(c->terrain[k].name), "%s", kind);
            snprintf(c->terrain[k].texture, sizeof(c->terrain[k].texture), "%s", tex);
        }
    } else if (!strcmp(rec->kind, "tree_type")) {
        int idx = 0;
        dat_get_int(rec, "index", &idx);
        if (idx < 0 || idx >= COURSE_TREE_TYPES_MAX) {
            ESP_LOGW(TAG, "tree_type index %d out of range", idx);
            return true;
        }
        course_tree_type_t* t = &c->trees[idx];
        t->present = true;
        if (idx >= c->tree_type_count) c->tree_type_count = idx + 1;
        char const* v;
        v = dat_field(rec, "name");
        if (v) snprintf(t->name, sizeof(t->name), "%s", v);
        v = dat_field(rec, "texture");
        if (v) snprintf(t->texture, sizeof(t->texture), "%s", v);
        dat_get_float(rec, "diam", &t->diameter);
        dat_get_float(rec, "height", &t->height);
        dat_get_float(rec, "vary", &t->vary);
    } else if (!strcmp(rec->kind, "item_type")) {
        int idx = 0;
        dat_get_int(rec, "index", &idx);
        if (idx < 0 || idx >= COURSE_ITEM_TYPES_MAX) {
            ESP_LOGW(TAG, "item_type index %d out of range", idx);
            return true;
        }
        course_item_type_t* it = &c->items[idx];
        it->present = true;
        if (idx >= c->item_type_count) c->item_type_count = idx + 1;
        char const* v;
        v = dat_field(rec, "name");
        if (v) snprintf(it->name, sizeof(it->name), "%s", v);
        v = dat_field(rec, "texture");
        if (v) snprintf(it->texture, sizeof(it->texture), "%s", v);
        dat_get_float(rec, "diam", &it->diameter);
        dat_get_float(rec, "height", &it->height);
        dat_get_float(rec, "above_ground", &it->above_ground);
        dat_get_bool(rec, "collectable", &it->collectable);
        dat_get_bool(rec, "reset_point", &it->reset_point);
        // A fixed facing, when the course supplies one: read it as given.
        // The renderer trusts it directly (0 0 1 for the finish banner), so
        // it is only normalised to keep a sloppy course.dat from skewing the
        // quad's size.
        if (dat_get_floats(rec, "normal", it->normal, 3) == 3) {
            it->has_normal = true;
            normalize3(it->normal);
        }
    } else if (!strcmp(rec->kind, "preview")) {
        char const* v = dat_field(rec, "value");
        if (v) snprintf(c->preview, sizeof(c->preview), "%s", v);
    }
    return true;
}

// Binary blobs are host-generated (tools/tcl2dat.py): plain little-endian
// bytes with no header, so a single fread covers them.
static uint8_t* load_bytes(char const* path, size_t expected) {
    FILE* fd = fopen(path, "rb");
    if (!fd) {
        ESP_LOGE(TAG, "cannot open %s", path);
        return NULL;
    }
    uint8_t* buf = (uint8_t*)big_malloc(expected);
    if (!buf) {
        ESP_LOGE(TAG, "no memory for %s (%u bytes)", path, (unsigned)expected);
        fclose(fd);
        return NULL;
    }
    size_t const got = fread(buf, 1, expected, fd);
    fclose(fd);
    if (got != expected) {
        ESP_LOGE(TAG, "%s is %u bytes, expected %u", path, (unsigned)got,
                 (unsigned)expected);
        free(buf);
        return NULL;
    }
    return buf;
}

// objects.bin: 20-byte little-endian records, kind/type/flags/pad then
// four floats. Matches tools/tcl2dat.py's struct("<BBBB4f").
static course_object_t* load_objects(char const* path, int* out_count) {
    FILE* fd = fopen(path, "rb");
    if (!fd) {
        ESP_LOGW(TAG, "no objects for this course (%s)", path);
        *out_count = 0;
        return NULL;
    }
    fseek(fd, 0, SEEK_END);
    long const size = ftell(fd);
    fseek(fd, 0, SEEK_SET);
    if (size <= 0) {
        fclose(fd);
        *out_count = 0;
        return NULL;
    }
    int const count = (int)(size / (long)sizeof(course_object_t));
    if ((long)count * (long)sizeof(course_object_t) != size) {
        ESP_LOGE(TAG, "%s size %ld is not a multiple of %u", path, size,
                 (unsigned)sizeof(course_object_t));
        fclose(fd);
        *out_count = 0;
        return NULL;
    }
    course_object_t* objs =
        (course_object_t*)big_malloc((size_t)count * sizeof(course_object_t));
    if (!objs) {
        ESP_LOGE(TAG, "no memory for %s", path);
        fclose(fd);
        *out_count = 0;
        return NULL;
    }
    if (fread(objs, sizeof(course_object_t), (size_t)count, fd) != (size_t)count) {
        ESP_LOGE(TAG, "short read on %s", path);
        free(objs);
        fclose(fd);
        *out_count = 0;
        return NULL;
    }
    fclose(fd);
    *out_count = count;
    return objs;
}

// Height of node (i,j) in world units: the stored 8-bit elevation lifted
// around base_height, then dropped by the hill's slope over j rows. This is
// the post-transpile form of the original course_load.c formula, which
// already flipped the grid so index j runs downhill from the start line.
float course_node_height(course_t const* c, int i, int j) {
    if (!c || !c->node_y) return 0.0f;
    return c->node_y[i + j * c->nx];
}

int course_node_index(course_t const* c, int i, int j) {
    if (!c) return 0;
    return i + j * c->nx;
}

void course_node_pos(course_t const* c, int i, int j, float out[3]) {
    out[0] = (float)i / (float)(c->nx - 1) * c->course_width;
    out[1] = course_node_height(c, i, j);
    out[2] = -(float)j / (float)(c->ny - 1) * c->course_length;
}

// One triangle's contribution to a node's normal: cross(v2,v1) of the two
// edges leaving p0, normalised before summing (the original normalises each
// one so no single huge triangle can swamp the vertex). `flip` selects the
// cross(v1,v2) order the original used for two of the eight neighbours.
static void add_tri_normal(float nml[3], float const* y, int nx, float dx,
                           float dz, int i0, int j0, int i1, int j1, int i2,
                           int j2, bool flip) {
    float const px = (float)i0 * dx, py = y[i0 + j0 * nx], pz = (float)j0 * dz;
    float const v1x = (float)i1 * dx - px, v1y = y[i1 + j1 * nx] - py,
                v1z = (float)j1 * dz - pz;
    float const v2x = (float)i2 * dx - px, v2y = y[i2 + j2 * nx] - py,
                v2z = (float)j2 * dz - pz;

    float n[3];
    if (flip) {
        n[0] = v1y * v2z - v1z * v2y;
        n[1] = v1z * v2x - v1x * v2z;
        n[2] = v1x * v2y - v1y * v2x;
    } else {
        n[0] = v2y * v1z - v2z * v1y;
        n[1] = v2z * v1x - v2x * v1z;
        n[2] = v2x * v1y - v2y * v1x;
    }
    float const len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (len <= 1e-6f) return;
    nml[0] += n[0] / len;
    nml[1] += n[1] / len;
    nml[2] += n[2] / len;
}

// Per-node normals, summed over the triangles that touch the node exactly as
// the original calc_normals() does: eight neighbours where (i+j) is even,
// four where it is odd. Stored already normalised.
static void calc_normals(course_t* c) {
    int const nx = c->nx, ny = c->ny;
    float const* y = c->node_y;
    float const dx = c->course_width / (float)(nx - 1);
    float const dz = -c->course_length / (float)(ny - 1);

    for (int j = 0; j < ny; j++) {
        for (int i = 0; i < nx; i++) {
            float nml[3] = { 0.0f, 0.0f, 0.0f };
            bool const even = ((i + j) % 2) == 0;

            if (i > 0 && j > 0) {
                if (even) {
                    add_tri_normal(nml, y, nx, dx, dz, i, j, i, j - 1,
                                   i - 1, j - 1, false);
                    add_tri_normal(nml, y, nx, dx, dz, i, j, i - 1, j - 1,
                                   i - 1, j, false);
                } else {
                    add_tri_normal(nml, y, nx, dx, dz, i, j, i, j - 1,
                                   i - 1, j, false);
                }
            }
            if (i > 0 && j < ny - 1) {
                if (even) {
                    add_tri_normal(nml, y, nx, dx, dz, i, j, i - 1, j,
                                   i - 1, j + 1, false);
                    add_tri_normal(nml, y, nx, dx, dz, i, j, i - 1, j + 1,
                                   i, j + 1, false);
                } else {
                    add_tri_normal(nml, y, nx, dx, dz, i, j, i - 1, j,
                                   i, j + 1, false);
                }
            }
            if (i < nx - 1 && j > 0) {
                if (even) {
                    add_tri_normal(nml, y, nx, dx, dz, i, j, i + 1, j,
                                   i + 1, j - 1, false);
                    add_tri_normal(nml, y, nx, dx, dz, i, j, i + 1, j - 1,
                                   i, j - 1, false);
                } else {
                    add_tri_normal(nml, y, nx, dx, dz, i, j, i + 1, j,
                                   i, j - 1, false);
                }
            }
            if (i < nx - 1 && j < ny - 1) {
                if (even) {
                    add_tri_normal(nml, y, nx, dx, dz, i, j, i + 1, j,
                                   i + 1, j + 1, true);
                    add_tri_normal(nml, y, nx, dx, dz, i, j, i + 1, j + 1,
                                   i, j + 1, true);
                } else {
                    add_tri_normal(nml, y, nx, dx, dz, i, j, i + 1, j,
                                   i, j + 1, true);
                }
            }

            float const len = sqrtf(nml[0] * nml[0] + nml[1] * nml[1] +
                                    nml[2] * nml[2]);
            float* out = &c->node_nml[3 * (i + j * nx)];
            if (len > 1e-6f) {
                out[0] = nml[0] / len;
                out[1] = nml[1] / len;
                out[2] = nml[2] / len;
            } else {
                out[0] = 0.0f;
                out[1] = 1.0f;
                out[2] = 0.0f;
            }
        }
    }
}

static void terrain_defaults(course_t* c) {
    float const compression[COURSE_TERRAIN_KINDS] = { COURSE_COMPRESSION_ICE,
                                                      COURSE_COMPRESSION_ROCK,
                                                      COURSE_COMPRESSION_SNOW };
    for (int k = 0; k < COURSE_TERRAIN_KINDS; k++) {
        if (!c->terrain[k].present) {
            snprintf(c->terrain[k].name, sizeof(c->terrain[k].name), "%s",
                     TERRAIN_KEYS[k]);
            c->terrain[k].present = true;
        }
        if (c->terrain[k].friction <= 0.0f) c->terrain[k].friction = 0.35f;
        c->terrain[k].compression = compression[k];
    }
}

bool course_load(course_t* c, char const* slug, bool mirrored) {
    if (!c || !slug) return false;
    course_unload(c);

    char path[256];
    char rel[192];

    snprintf(rel, sizeof(rel), "%s/%s/course.dat", COURSE_DIR, slug);
    app_asset_path(path, sizeof(path), rel);
    if (!dat_read_file(path, course_rec, c)) {
        ESP_LOGE(TAG, "cannot load %s", path);
        course_unload(c);
        return false;
    }
    if (c->nx < 2 || c->ny < 2 || c->course_width <= 0.0f ||
        c->course_length <= 0.0f) {
        ESP_LOGE(TAG, "%s has a broken grid/dim (nx=%d ny=%d w=%.1f l=%.1f)",
                 slug, c->nx, c->ny, c->course_width, c->course_length);
        course_unload(c);
        return false;
    }
    if (c->play_width <= 0.0f) c->play_width = c->course_width;
    if (c->play_length <= 0.0f) c->play_length = c->course_length;
    if (!c->slug[0]) snprintf(c->slug, sizeof(c->slug), "%s", slug);
    if (!c->name[0]) snprintf(c->name, sizeof(c->name), "%s", slug);

    int const n = c->nx * c->ny;

    snprintf(rel, sizeof(rel), "%s/%s/elev.bin", COURSE_DIR, slug);
    app_asset_path(path, sizeof(path), rel);
    uint8_t* raw = load_bytes(path, (size_t)n);
    if (!raw) {
        course_unload(c);
        return false;
    }
    snprintf(rel, sizeof(rel), "%s/%s/terrain.bin", COURSE_DIR, slug);
    app_asset_path(path, sizeof(path), rel);
    uint8_t* terr = load_bytes(path, (size_t)n);
    if (!terr) {
        free(raw);
        course_unload(c);
        return false;
    }

    c->elev = (uint8_t*)big_malloc((size_t)n);
    c->terrain_map = (uint8_t*)big_malloc((size_t)n);
    c->node_y = (float*)big_malloc((size_t)n * sizeof(float));
    c->node_nml = (float*)big_malloc((size_t)n * 3 * sizeof(float));
    if (!c->elev || !c->terrain_map || !c->node_y || !c->node_nml) {
        ESP_LOGE(TAG, "out of memory for course %s (%d nodes)", slug, n);
        free(raw);
        free(terr);
        course_unload(c);
        return false;
    }

    // Mirroring swaps the heightfield and terrain left/right. Doing it here
    // (rather than at draw time) also makes the computed normals come out
    // with the negated x component the original mirror_course.c applied by
    // hand, for free.
    c->mirrored = mirrored;
    for (int j = 0; j < c->ny; j++) {
        for (int i = 0; i < c->nx; i++) {
            int const src  = i + j * c->nx;
            int const dst  = mirrored ? (c->nx - 1 - i) + j * c->nx : src;
            c->elev[dst]        = raw[src];
            c->terrain_map[dst] = terr[src];
            if (c->terrain_map[dst] >= COURSE_TERRAIN_KINDS)
                c->terrain_map[dst] = 0;
        }
    }
    free(raw);
    free(terr);

    float const slope = tanf(c->angle_deg * (float)M_PI / 180.0f);
    for (int j = 0; j < c->ny; j++) {
        float const drop = (float)j / (float)c->ny * c->course_length * slope;
        for (int i = 0; i < c->nx; i++) {
            int const idx = i + j * c->nx;
            c->node_y[idx] =
                ((float)c->elev[idx] - c->base_height) / 255.0f * c->elev_scale -
                drop;
        }
    }

    calc_normals(c);
    terrain_defaults(c);

    snprintf(rel, sizeof(rel), "%s/%s/objects.bin", COURSE_DIR, slug);
    app_asset_path(path, sizeof(path), rel);
    c->objects = load_objects(path, &c->object_count);
    if (mirrored) {
        for (int k = 0; k < c->object_count; k++) {
            c->objects[k].x = c->course_width - c->objects[k].x;
        }
        c->start_x = c->course_width - c->start_x;
    }

    // Ground heights are not in objects.bin -- the original computed them
    // with find_y_coord() during the load. Computing them once here (after
    // the mirror flip, so x is already the final one) keeps the renderer
    // from sampling the heightfield once per tree per frame. Physics gets
    // the same number from its own sample in phys.c.
    for (int k = 0; k < c->object_count; k++) {
        course_object_t* o = &c->objects[k];
        course_sample_t  s;
        course_sample(c, o->x, o->z, &s);
        o->y = s.y;
        if (o->kind == 1 && o->type_index < COURSE_ITEM_TYPES_MAX &&
            c->items[o->type_index].present) {
            o->y += c->items[o->type_index].above_ground;
        }
    }

    if (c->start_z >= 0.0f) c->start_z = -3.5f;  // start line is just downhill

    c->loaded = true;
    ESP_LOGI(TAG, "loaded %s (%s): %dx%d grid, %.0f degrees, %d objects%s",
             c->name, slug, c->nx, c->ny, c->angle_deg, c->object_count,
             mirrored ? " [mirrored]" : "");
    return true;
}

float course_bound_min_x(course_t const* c) {
    return (c->course_width - c->play_width) * 0.5f;
}

float course_bound_max_x(course_t const* c) {
    return c->course_width - (c->course_width - c->play_width) * 0.5f;
}

// ------------------------------------------------------------------
// Heightfield sampling (phys_sim.c: get_indices_for_point,
// find_barycentric_coords, find_y_coord, get_surface_type,
// find_course_normal) folded into one traversal.
// ------------------------------------------------------------------
void course_sample(course_t const* c, float x, float z, course_sample_t* out) {
    int const nx = c->nx, ny = c->ny;
    float const step_x = c->course_width / (float)(nx - 1);
    float const step_z = -c->course_length / (float)(ny - 1);

    float xidx = x / c->course_width * (float)(nx - 1);
    float yidx = -z / c->course_length * (float)(ny - 1);

    // Clamped indices pick the grid cell; the barycentric weights below use
    // the unclamped ones, exactly like the original, so a Tux that has slid
    // past the edge keeps the plane of the boundary cell instead of jumping.
    float cxidx = xidx, cyidx = yidx;
    if (cxidx < 0.0f) cxidx = 0.0f;
    else if (cxidx > (float)(nx - 1)) cxidx = (float)(nx - 1);
    if (cyidx < 0.0f) cyidx = 0.0f;
    else if (cyidx > (float)(ny - 1)) cyidx = (float)(ny - 1);

    int x0 = (int)cxidx;
    int x1 = (int)(cxidx + 0.9999f);
    int y0 = (int)cyidx;
    int y1 = (int)(cyidx + 0.9999f);
    if (x0 == x1) {
        if (x1 < nx - 1) x1++;
        else             x0--;
    }
    if (y0 == y1) {
        if (y1 < ny - 1) y1++;
        else             y0--;
    }

    int i0, j0, i1, j1, i2, j2;
    if (((x0 + y0) % 2) == 0) {
        if (cyidx - y0 < cxidx - x0) {
            i0 = x0; j0 = y0; i1 = x1; j1 = y0; i2 = x1; j2 = y1;
        } else {
            i0 = x1; j0 = y1; i1 = x0; j1 = y1; i2 = x0; j2 = y0;
        }
    } else {
        if ((cyidx - y0) + (cxidx - x0) < 1.0f) {
            i0 = x0; j0 = y0; i1 = x1; j1 = y0; i2 = x0; j2 = y1;
        } else {
            i0 = x1; j0 = y1; i1 = x0; j1 = y1; i2 = x1; j2 = y0;
        }
    }

    // Weights relative to node 2, matching the original's qx/qz around i2/j2.
    float const dxw = cxidx - (float)i2;
    float const dzw = cyidx - (float)j2;
    float const exw = (float)i1 - (float)i2;
    float const ezw = (float)j1 - (float)j2;
    float const qx  = xidx - (float)i2;
    float const qz  = yidx - (float)j2;

    float const det = dxw * ezw - dzw * exw;
    float u = 1.0f, v = 0.0f;
    if (fabsf(det) > 1e-9f) {
        float const invdet = 1.0f / det;
        u = (qx * ezw - qz * exw) * invdet;
        v = (qz * dxw - qx * dzw) * invdet;
    }
    float const w = 1.0f - u - v;

    int const n0 = i0 + j0 * nx;
    int const n1 = i1 + j1 * nx;
    int const n2 = i2 + j2 * nx;

    float const p0y = c->node_y[n0], p1y = c->node_y[n1], p2y = c->node_y[n2];
    out->y = u * p0y + v * p1y + w * p2y;

    // Smooth (vertex-interpolated) normal...
    float smooth[3] = { 0.0f, 0.0f, 0.0f };
    for (int k = 0; k < 3; k++) {
        smooth[k] = u * c->node_nml[3 * n0 + k] + v * c->node_nml[3 * n1 + k] +
                    w * c->node_nml[3 * n2 + k];
    }
    normalize3(smooth);

    // ...and the raw triangle normal. find_course_normal() blends the two so
    // that a triangle's own flat face wins in its middle and the surrounding
    // vertices' averaged normal takes over within NORMAL_INTERPOLATION_LIMIT
    // of an edge — that is what keeps ridges sharp but slopes continuous.
    float const e1x = ((float)i1 - (float)i0) * step_x;
    float const e1y = p1y - p0y;
    float const e1z = ((float)j1 - (float)j0) * step_z;
    float const e2x = ((float)i2 - (float)i0) * step_x;
    float const e2y = p2y - p0y;
    float const e2z = ((float)j2 - (float)j0) * step_z;
    float tri[3] = { e1y * e2z - e1z * e2y, e1z * e2x - e1x * e2z,
                     e1x * e2y - e1y * e2x };
    normalize3(tri);

    float min_bary = u;
    if (v < min_bary) min_bary = v;
    if (w < min_bary) min_bary = w;
    float interp = min_bary / NORMAL_INTERPOLATION_LIMIT;
    if (interp > 1.0f) interp = 1.0f;

    for (int k = 0; k < 3; k++) {
        out->nml[k] = interp * tri[k] + (1.0f - interp) * smooth[k];
    }
    normalize3(out->nml);

    out->dominant = 0;
    float best = -1.0f;
    for (int k = 0; k < COURSE_TERRAIN_KINDS; k++) {
        float sum = 0.0f;
        if (c->terrain_map[n0] == k) sum += u;
        if (c->terrain_map[n1] == k) sum += v;
        if (c->terrain_map[n2] == k) sum += w;
        out->weight[k] = sum;
        if (sum > best) {
            best      = sum;
            out->dominant = k;
        }
    }
    out->dist_down = -z;
}

float course_plane_distance(course_t const* c, float const pos[3],
                            course_sample_t* sample) {
    course_sample_t local;
    if (!sample) sample = &local;
    course_sample(c, pos[0], pos[2], sample);

    // The sample y is the height at the point's (x,z) column; the plane is
    // the triangle's own plane through that point.
    float const n[3] = { sample->nml[0], sample->nml[1], sample->nml[2] };
    float const pt[3] = { pos[0], sample->y, pos[2] };
    float const d = -(n[0] * pt[0] + n[1] * pt[1] + n[2] * pt[2]);
    return n[0] * pos[0] + n[1] * pos[1] + n[2] * pos[2] + d;
}

// ------------------------------------------------------------------
// Lighting presets
// ------------------------------------------------------------------
int course_lighting_count(void) { return LIGHTING_NAME_COUNT; }

char const* course_lighting_name(int idx) {
    if (idx < 0 || idx >= LIGHTING_NAME_COUNT) return NULL;
    return LIGHTING_NAMES[idx];
}

typedef struct {
    course_lighting_t* out;
    char const*        name;
} lighting_ctx_t;

static bool lighting_rec(dat_rec_t const* rec, void* user) {
    lighting_ctx_t* ctx = (lighting_ctx_t*)user;
    course_lighting_t* l = ctx->out;

    if (!strcmp(rec->kind, "light")) {
        int idx = 0;
        dat_get_int(rec, "index", &idx);
        if (idx != 0) return true;  // the second light is specular-only

        bool on = false;
        dat_get_bool(rec, "on", &on);
        l->light_on = on;

        float pos[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
        dat_get_floats(rec, "position", pos, 4);
        // OpenGL light position w==0 means "direction at infinity".
        float len = sqrtf(pos[0] * pos[0] + pos[1] * pos[1] + pos[2] * pos[2]);
        if (len > 1e-6f) {
            l->light_dir[0] = pos[0] / len;
            l->light_dir[1] = pos[1] / len;
            l->light_dir[2] = pos[2] / len;
        }
        dat_get_floats(rec, "diffuse", l->diffuse, 3);
        dat_get_floats(rec, "ambient", l->ambient, 3);
    } else if (!strcmp(rec->kind, "fog")) {
        dat_get_bool(rec, "on", &l->fog_on);
        dat_get_float(rec, "start", &l->fog_start);
        dat_get_float(rec, "end", &l->fog_end);
        float col[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        int const got = dat_get_floats(rec, "colour", col, 4);
        if (got > 0) {
            uint8_t r = (uint8_t)(l->fog_on ? col[0] * 255.0f : 0);
            uint8_t g = (uint8_t)(l->fog_on ? col[1] * 255.0f : 0);
            uint8_t b = (uint8_t)(l->fog_on ? col[2] * 255.0f : 0);
            l->fog_argb = 0xFF000000u | ((uint32_t)r << 16) |
                          ((uint32_t)g << 8) | (uint32_t)b;
        }
    } else if (!strcmp(rec->kind, "draw_distance")) {
        dat_get_float(rec, "value", &l->draw_distance);
    }
    return true;
}

bool course_lighting_load(char const* name, course_lighting_t* out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "%s", name ? name : "sunny");
    out->light_on   = true;
    out->fog_start  = 0.0f;
    out->fog_end    = 75.0f;
    out->fog_argb   = 0xFFFFFFFFu;
    out->draw_distance = 75.0f;
    out->light_dir[2] = 1.0f;
    out->diffuse[0] = out->diffuse[1] = out->diffuse[2] = 0.7f;
    out->ambient[0] = out->ambient[1] = out->ambient[2] = 0.3f;
    out->sky_zenith_argb = sky_zenith_for(out->name);
    out->night = (strcmp(out->name, "night") == 0);

    char path[256], rel[128];
    snprintf(rel, sizeof(rel), "%s/%s.dat", LIGHTING_DIR, out->name);
    app_asset_path(path, sizeof(path), rel);

    lighting_ctx_t ctx = { out, out->name };
    if (!dat_read_file(path, lighting_rec, &ctx)) {
        ESP_LOGW(TAG, "cannot read %s, using defaults", path);
        return false;
    }
    out->present = true;
    if (out->draw_distance <= 0.0f) out->draw_distance = 75.0f;
    if (out->fog_end <= out->fog_start) out->fog_end = out->fog_start + 25.0f;
    ESP_LOGI(TAG, "lighting %s: fog %s %.0f..%.0f, draw %.0f", out->name,
             out->fog_on ? "on" : "off", out->fog_start, out->fog_end,
             out->draw_distance);
    return true;
}
