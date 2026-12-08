// =====================================================================
//  Tux Racer  --  one race on one hill (see game.h)
// =====================================================================

#include "game.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#include "input.h"     // input_read_drive
#include "records.h"
#include "se_audio.h"  // audio_mixer_keep_awake
#include "settings.h"
#include "sfx.h"

static char const TAG[] = "tux_game";

// Speed that counts as "flat out" for the surface hum's volume ramp and the
// HUD speed bar. Tux tops out somewhere near this on the steeper hills; a
// higher reference would leave the hum permanently at a third of its level.
#define GAME_FULL_SPEED 18.0f

// game_seek()'s step: the game's own frame step, so a rebuilt race is walked
// by the frames a played race would have run -- per-frame corrections
// included -- and reaches the same Tux at the same instant whichever other
// instants were asked for around it. The last step is shortened to land on
// the instant instead of just past it.
#define GAME_SEEK_STEP GAME_FRAME_STEP

// How far a seek may go before giving up. Two minutes of racing at
// GAME_SEEK_STEP: no hill takes that long, so hitting this means the course
// has no finish line Tux could reach and the seek would otherwise run on.
#define GAME_SEEK_MAX_STEPS 1200

static game_t s_game = {0};

// ------------------------------------------------------------------
// Small shared helpers
// ------------------------------------------------------------------
void game_format_time_cs(char* out, size_t n, uint32_t cs) {
    if (!out || n == 0) return;
    uint32_t const hundredths = cs % 100u;
    uint32_t const total_sec  = cs / 100u;
    snprintf(out, n, "%02u:%02u.%02u", (unsigned)(total_sec / 60u),
             (unsigned)(total_sec % 60u), (unsigned)hundredths);
}

void game_format_time(char* out, size_t n, float seconds) {
    if (!out || n == 0) return;
    if (seconds < 0.0f) seconds = 0.0f;
    game_format_time_cs(out, n, (uint32_t)(seconds * 100.0f + 0.5f));
}

static course_info_t const* selected_info(void) {
    return course_index_get(s_game.course_index);
}

// The name of the stored lighting index, clamped into the presets that
// actually exist so a preset that failed to load cannot index out of range.
static char const* selected_lighting(void) {
    int const count = course_lighting_count();
    if (count <= 0) return NULL;
    int idx = settings_lighting_index();
    if (idx < 0) idx = 0;
    if (idx >= count) idx = 0;
    return course_lighting_name(idx);
}

// The hum wants exactly one surface. phys_step() reports a mask, which is
// several bits wherever two surface types meet in the sampled triangle, so
// pick the heaviest weight instead of handing over the combination.
static int hum_terrain(phys_result_t const* res) {
    if (res->airborne) return (int)PHYS_TERRAIN_AIR;

    int   best_kind = -1;
    float best_w    = 0.0f;
    for (int k = 0; k < COURSE_TERRAIN_KINDS; k++) {
        if (res->terrain_weight[k] > best_w) {
            best_w    = res->terrain_weight[k];
            best_kind = k;
        }
    }
    // Kind order is the terrain.bin order: 0 ice, 1 rock, 2 snow.
    switch (best_kind) {
        case 0:  return (int)PHYS_TERRAIN_ICE;
        case 1:  return (int)PHYS_TERRAIN_ROCK;
        case 2:  return (int)PHYS_TERRAIN_SNOW;
        default: return 0;   // no surface at all: sfx_hum() stops the hum
    }
}

void game_toast(char const* text, float seconds) {
    if (!text || !text[0]) {
        s_game.message[0] = '\0';
        s_game.message_left = 0.0f;
        return;
    }
    snprintf(s_game.message, sizeof(s_game.message), "%s", text);
    s_game.message_left = seconds > 0.0f ? seconds : GAME_TOAST_SECONDS;
}

// ------------------------------------------------------------------
// Race setup
// ------------------------------------------------------------------
void game_init(void) {
    int const count = course_index_count();
    int       idx   = settings_course_index();
    if (idx < 0 || idx >= count) idx = 0;
    settings_set_course_index(idx);
    s_game.course_index = idx;
    ESP_LOGI(TAG, "%d courses available, selected %d", count, idx);
}

// Open the renderer for the loaded course, then push the stored options
// into it. Lighting/camera/half-res can change between runs on the same
// course without reloading it; mirroring cannot, because it is baked into
// the course at load time.
static bool open_renderer(void) {
    char const* lighting = selected_lighting();
    if (!render_open(&s_game.render, &s_game.course, lighting)) {
        ESP_LOGE(TAG, "could not open the renderer for course %s", s_game.course.slug);
        course_unload(&s_game.course);
        return false;
    }
    render_set_camera_mode(&s_game.render, settings_cam_mode());
    render_set_half_res(&s_game.render, settings_half_res());
    return true;
}

bool game_start(int course_index, bool scored) {
    course_info_t const* info = course_index_get(course_index);
    if (!info) {
        ESP_LOGW(TAG, "course index %d is not a course", course_index);
        return false;
    }

    bool const mirror = settings_mirror();
    bool const same   = s_game.active && s_game.course.loaded &&
                        s_game.course_index == course_index &&
                        s_game.course.mirrored == mirror;

    if (same) {
        // Keep the heightfield and the textures; re-apply the options that
        // live in the renderer instead of the course.
        if (!render_set_lighting(&s_game.render, selected_lighting())) {
            ESP_LOGW(TAG, "lighting preset did not apply, keeping the previous one");
        }
        render_set_camera_mode(&s_game.render, settings_cam_mode());
        render_set_half_res(&s_game.render, settings_half_res());
        phys_restart(&s_game.phys);
        render_backdrop_invalidate(&s_game.render);
    } else {
        game_stop();
        if (!course_load(&s_game.course, info->slug, mirror)) {
            ESP_LOGE(TAG, "could not load course %s", info->slug);
            return false;
        }
        if (!open_renderer()) return false;
        s_game.active       = true;
        s_game.course_index = course_index;
        phys_init(&s_game.phys, &s_game.course, settings_windy());
    }

    s_game.running        = true;
    s_game.aborted        = false;
    s_game.finished       = false;
    s_game.scored         = scored;
    s_game.time           = 0.0f;
    s_game.herrings       = 0;
    s_game.result_time_cs = 0u;
    s_game.result_herrings = 0;
    s_game.new_record     = false;
    game_toast(NULL, 0.0f);

    settings_set_course_index(course_index);

    // Tux Racer's sounds are short (a herring snack is well under the
    // mixer's idle timeout), so the amplifier has to stay awake for the
    // whole race rather than be woken up per hit.
    audio_mixer_keep_awake(true);

    ESP_LOGI(TAG, "race start: %s%s lighting=%s cam=%d", info->name,
             mirror ? " (mirrored)" : "", selected_lighting() ? selected_lighting() : "-",
             settings_cam_mode());
    return true;
}

void game_stop(void) {
    if (s_game.active) {
        render_close(&s_game.render);
        course_unload(&s_game.course);
    }
    s_game.active  = false;
    s_game.running = false;
    sfx_stop_all();
    audio_mixer_keep_awake(false);
}

void game_restart(void) {
    if (!s_game.active) return;
    phys_restart(&s_game.phys);   // also puts the herrings back on the hill
    render_backdrop_invalidate(&s_game.render);
    s_game.running         = true;
    s_game.aborted         = false;
    s_game.finished        = false;
    s_game.time            = 0.0f;
    s_game.herrings        = 0;
    s_game.result_time_cs  = 0u;
    s_game.result_herrings = 0;
    s_game.new_record      = false;
    game_toast(NULL, 0.0f);
    audio_mixer_keep_awake(true);
}

void game_set_paused(bool paused) {
    if (!s_game.active) return;
    if (paused) {
        s_game.running = false;
        sfx_hum(0, 0.0f);   // the hill is not moving, so neither is its sound
    } else if (!s_game.finished && !s_game.aborted) {
        s_game.running = true;
    }
}

void game_apply_options(void) {
    if (!s_game.active) return;
    if (!render_set_lighting(&s_game.render, selected_lighting())) {
        ESP_LOGW(TAG, "lighting preset did not apply, keeping the previous one");
    }
    render_set_camera_mode(&s_game.render, settings_cam_mode());
    render_set_half_res(&s_game.render, settings_half_res());
}

void game_abort(void) {
    if (!s_game.active) return;
    s_game.running         = false;
    s_game.aborted         = true;
    s_game.result_time_cs  = 0u;   // an aborted run is not a time
    s_game.result_herrings = s_game.herrings;
    s_game.new_record      = false;
    sfx_stop_all();
    audio_mixer_keep_awake(false);
}

// ------------------------------------------------------------------
// One frame
// ------------------------------------------------------------------
// Close out the race and report the time. `submit` is whether this finish
// counts on the scoreboard (see game_seek()).
static void finish_race(bool submit) {
    s_game.running   = false;
    s_game.finished  = true;
    uint32_t cs      = (uint32_t)(s_game.time * 100.0f + 0.5f);
    if (cs == 0u) cs = 1u;
    s_game.result_time_cs  = cs;
    s_game.result_herrings = s_game.herrings;
    // Only a run the player drove counts. A race rebuilt by game_seek()
    // crosses the line too, and a test race that finished on its own under
    // nobody at the wheel is not a time anybody earned.
    s_game.new_record      = (submit && s_game.scored)
                                 ? records_submit(s_game.course_index, cs, s_game.herrings)
                                 : false;
    sfx_stop_all();
    audio_mixer_keep_awake(false);
    ESP_LOGI(TAG, "finished in %02u.%02us with %d herring (%s)",
             (unsigned)(cs / 100u), (unsigned)(cs % 100u), s_game.herrings,
             s_game.new_record ? "new best" : "not a best time");
}

bool game_update(float dt) {
    if (!s_game.active || !s_game.running) return false;
    if (dt <= 0.0f) return false;

    phys_input_t in;
    input_read_drive(&in);

    phys_result_t res;
    phys_step(&s_game.phys, &in, dt, s_game.time, &res);
    s_game.time += dt;

    if (s_game.message_left > 0.0f) {
        s_game.message_left -= dt;
        if (s_game.message_left <= 0.0f) s_game.message[0] = '\0';
    }

    if (res.tree_hits > 0) {
        sfx_play(SFX_TREE_HIT);
        game_toast("Ouch!", GAME_TOAST_SECONDS);
    }
    if (res.items_collected > 0) {
        s_game.herrings += res.items_collected;
        sfx_play(SFX_ITEM_COLLECT);
        char buf[32];
        snprintf(buf, sizeof(buf), "Herring! %d", s_game.herrings);
        game_toast(buf, GAME_TOAST_SECONDS);
    }

    float const speed_norm = res.speed / GAME_FULL_SPEED;
    sfx_hum(hum_terrain(&res), speed_norm);

    if (res.finished) {
        finish_race(true);
        return true;
    }
    return false;
}

// One seeked frame: physics, the herrings it swept up, and the camera filters
// through the same dt. Silent on purpose -- a seek is not something the player
// is watching happen, so no snack sound and no HUD line. The camera has to
// come along or the frame at 5 s would show it still catching up from wherever
// the previous shot left it, since a seeked frame is drawn with dt == 0.
static void seek_step(float dt) {
    phys_input_t const idle = {0};   // nobody at the wheel: straight down the hill
    phys_result_t      res;

    phys_step(&s_game.phys, &idle, dt, s_game.time, &res);
    s_game.time += dt;
    s_game.herrings += res.items_collected;
    render_step_camera(&s_game.render, &s_game.phys, dt);

    if (res.finished) finish_race(false);
}

void game_seek(float t) {
    // A paused race can be seeked too -- that is how the shot tests get a
    // pause menu with a hill behind it. A finished or aborted one has no
    // run left to walk.
    if (!s_game.active || s_game.finished || s_game.aborted) return;

    bool const was_running = s_game.running;

    // Always from the start line, whether `t` is ahead of the race or behind
    // it. Forward from here and back from a later instant are two different
    // walks down the hill, and the only version of the race they can agree on
    // is the one that starts at t = 0: seeked that way, an instant is the
    // same run of steps whoever asked for it, in whatever order.
    game_restart();
    render_reset_camera(&s_game.render);

    int steps = 0;

    while (!s_game.finished && !s_game.aborted && s_game.time + 1e-4f < t &&
           steps < GAME_SEEK_MAX_STEPS) {
        float dt = GAME_SEEK_STEP;
        if (s_game.time + dt > t) dt = t - s_game.time;
        seek_step(dt);
        steps++;
    }

    if (!was_running && !s_game.finished && !s_game.aborted) {
        // Seeking under a pause menu hands the pause back: game_restart() had
        // to un-pause to get anywhere, and the race must not be running again
        // just because the test kit walked it forward.
        s_game.running = false;
        sfx_hum(0, 0.0f);
    }

    if (steps >= GAME_SEEK_MAX_STEPS) {
        ESP_LOGW(TAG, "seek to %.2fs hit the %d step limit at %.2fs", t, GAME_SEEK_MAX_STEPS,
                 s_game.time);
    }
}

void game_draw(pax_buf_t* fb, float dt) {
    if (!s_game.active || !fb) return;
    render_frame(&s_game.render, &s_game.phys, fb, dt);
}

// The hill behind a menu. Where game_draw() is the race drawing itself, this
// is the same view kept still, and cached: see render_backdrop().
void game_draw_backdrop(pax_buf_t* fb) {
    if (!s_game.active || !fb) return;
    render_backdrop(&s_game.render, &s_game.phys, fb);
}

// ------------------------------------------------------------------
// Accessors
// ------------------------------------------------------------------
game_t const* game_current(void) { return &s_game; }
bool game_active(void) { return s_game.active; }
int  game_course_index(void) { return s_game.course_index; }

char const* game_course_name(void) {
    course_info_t const* info = selected_info();
    return info ? info->name : "";
}

float game_par_time(void) {
    course_info_t const* info = selected_info();
    return info ? info->par_time : 0.0f;
}

float game_distance_left(void) {
    if (!s_game.active) return 0.0f;
    // The course runs along -z and the finish is at -pos[2] == play_length.
    float left = s_game.course.play_length + s_game.phys.pos[2];
    return left > 0.0f ? left : 0.0f;
}
