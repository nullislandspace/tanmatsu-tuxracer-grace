// =====================================================================
//  Tux Racer  --  player settings (see settings.h)
// =====================================================================

#include "settings.h"

#include <string.h>

#include "esp_timer.h"

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "se_audio.h"   // audio_mixer_set_* gates and levels
#include "render.h"     // RENDER_CAM_MODE_COUNT

#include "sfx.h"        // SFX_GROUP_ONE_SHOT / SFX_GROUP_HUM
#include "course.h"     // course_lighting_count

static char const TAG[] = "settings";
static char const NS[]  = "tuxracer";


// Defaults: sunny, the camera-on-a-string view, unmirrored, no wind, the
// half-resolution upscale on (it is the fast path), first course, everything
// audible at full level. `opt_half` on is safe even when the layer could not
// be allocated: render_set_half_res() records the wish, render_half_res()
// reports what the frames will actually do.
static int  s_lighting = 0;
static int  s_cam      = RENDER_CAM_BEHIND;
static bool s_mirror   = false;
static bool s_windy    = false;
static bool s_half     = true;
static int  s_course   = 0;
static bool s_music    = true;
static bool s_sfx      = true;
static bool s_hum      = false;  // a constant hum is opt-in, not a surprise
static int  s_mvol     = 100;
static int  s_svol     = 100;

static int load_u8(nvs_handle_t h, char const* key, int fallback) {
    uint8_t v = 0;
    esp_err_t err = nvs_get_u8(h, key, &v);
    if (err == ESP_OK) return (int)v;
    if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "nvs_get_u8(%s) failed: %d (using default %d)", key, err, fallback);
    }
    return fallback;
}

// Batched persistence.
//
// A change lands in the RAM copy immediately -- that is what the menus, the
// renderer and the mixer read -- and the flash write waits. Writing NVS is
// not cheap: every open/set/commit/close runs with the data cache disabled,
// which is tens of milliseconds inside the frame loop. One write per volume
// step stalled the very frame that was supposed to show the new number,
// which is what made the menus feel sluggish rather than slow to draw.
//
// So a change sets one bit here and settings_flush() writes every dirty key
// in a single open/commit/close. main.c calls it when a menu closes, when a
// race starts, when the app shuts down, and once the settings have been quiet
// for SETTINGS_QUIET_MS: a setting is never left unwritten for long, but a
// burst of key presses costs one flash write instead of one per press.
#define SETTINGS_QUIET_MS 500

enum {
    DK_LIGHTING, DK_CAM, DK_MIRROR, DK_WINDY, DK_HALF, DK_COURSE,
    DK_MUSIC, DK_SFX, DK_HUM, DK_MVOL, DK_SVOL,
    DK_COUNT
};

static uint32_t s_dirty;
static int64_t  s_dirty_us;   // esp_timer time of the newest unsaved change

static char const* const KEY_TABLE[DK_COUNT] = {
    "opt_lighting", "opt_cam", "opt_mirror", "opt_windy", "opt_half", "opt_course",
    "audio_music", "audio_sfx", "audio_hum", "audio_mvol", "audio_svol",
};

// What that key's value is *now*. RAM is the only copy that matters until the
// flush runs, so this reads the live variable instead of a snapshot taken at
// the time the bit was set.
static uint8_t dirty_value(int idx) {
    switch (idx) {
        case DK_LIGHTING: return (uint8_t)s_lighting;
        case DK_CAM:      return (uint8_t)s_cam;
        case DK_MIRROR:   return s_mirror ? 1u : 0u;
        case DK_WINDY:    return s_windy ? 1u : 0u;
        case DK_HALF:     return s_half ? 1u : 0u;
        case DK_COURSE:   return (uint8_t)s_course;
        case DK_MUSIC:    return s_music ? 1u : 0u;
        case DK_SFX:      return s_sfx ? 1u : 0u;
        case DK_HUM:      return s_hum ? 1u : 0u;
        case DK_MVOL:     return (uint8_t)s_mvol;
        default:          return (uint8_t)s_svol;
    }
}

static void mark_dirty(int idx) {
    s_dirty |= 1u << idx;
    s_dirty_us = esp_timer_get_time();
}

esp_err_t settings_init(void) {
    s_dirty = 0;   // nothing pending until the player changes something

    nvs_handle_t h;
    esp_err_t    err = nvs_open(NS, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "No saved settings yet, using defaults");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open(%s) failed: %d (using defaults)", NS, err);
        return err;
    }

    s_lighting = load_u8(h, KEY_TABLE[DK_LIGHTING], 0);
    s_cam      = load_u8(h, KEY_TABLE[DK_CAM], RENDER_CAM_BEHIND);
    s_mirror   = load_u8(h, KEY_TABLE[DK_MIRROR], 0) != 0;
    s_windy    = load_u8(h, KEY_TABLE[DK_WINDY], 0) != 0;
    s_half     = load_u8(h, KEY_TABLE[DK_HALF], 1) != 0;
    s_course   = load_u8(h, KEY_TABLE[DK_COURSE], 0);
    s_music    = load_u8(h, KEY_TABLE[DK_MUSIC], 1) != 0;
    s_sfx      = load_u8(h, KEY_TABLE[DK_SFX], 1) != 0;
    s_hum      = load_u8(h, KEY_TABLE[DK_HUM], 0) != 0;
    s_mvol     = load_u8(h, KEY_TABLE[DK_MVOL], 100);
    s_svol     = load_u8(h, KEY_TABLE[DK_SVOL], 100);
    nvs_close(h);

    // Clamp whatever came out of NVS: a stale or hand-edited namespace must
    // not select a lighting preset that does not exist or a camera mode the
    // renderer does not implement.
    int const lights = course_lighting_count();
    if (s_lighting < 0 || (lights > 0 && s_lighting >= lights)) s_lighting = 0;
    if (s_cam < 0 || s_cam >= RENDER_CAM_MODE_COUNT) s_cam = RENDER_CAM_BEHIND;
    if (s_course < 0) s_course = 0;
    if (s_mvol < 0) s_mvol = 0;
    if (s_mvol > 100) s_mvol = 100;
    if (s_svol < 0) s_svol = 0;
    if (s_svol > 100) s_svol = 100;

    ESP_LOGI(TAG, "Settings: lighting=%d cam=%d mirror=%d windy=%d half=%d course=%d",
             s_lighting, s_cam, s_mirror, s_windy, s_half, s_course);
    ESP_LOGI(TAG, "Audio: music=%d/%d%% sfx=%d/%d%% hum=%d",
             s_music, s_mvol, s_sfx, s_svol, s_hum);
    return ESP_OK;
}

void settings_flush(void) {
    if (s_dirty == 0) return;

    nvs_handle_t h;
    esp_err_t    err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        // Leave the bits set: the next flush tries again. RAM holds the
        // values, so the player notices nothing either way.
        ESP_LOGW(TAG, "nvs_open(%s, RW) failed: %d", NS, err);
        return;
    }
    for (int i = 0; i < DK_COUNT; i++) {
        if ((s_dirty & (1u << i)) == 0) continue;
        err = nvs_set_u8(h, KEY_TABLE[i], dirty_value(i));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "nvs_set_u8(%s) failed: %d", KEY_TABLE[i], err);
            continue;   // still dirty, retried on the next flush
        }
        s_dirty &= ~(1u << i);
    }
    nvs_commit(h);
    nvs_close(h);
}

// Called every frame: writes only when something is pending *and* the player
// has stopped changing it for SETTINGS_QUIET_MS. Tells the caller whether a
// flash write happened this frame, so a frame that wrote can be recognised
// as slow for the right reason.
bool settings_flush_idle(void) {
    if (s_dirty == 0) return false;
    if (esp_timer_get_time() - s_dirty_us < (int64_t)SETTINGS_QUIET_MS * 1000) return false;
    settings_flush();
    return true;
}

int settings_lighting_index(void) { return s_lighting; }
void settings_set_lighting_index(int idx) {
    int const lights = course_lighting_count();
    if (idx < 0) idx = 0;
    if (lights > 0 && idx >= lights) idx = lights - 1;
    if (idx == s_lighting) return;
    s_lighting = idx;
    mark_dirty(DK_LIGHTING);
}

int settings_cam_mode(void) { return s_cam; }
void settings_set_cam_mode(int mode) {
    if (mode < 0 || mode >= RENDER_CAM_MODE_COUNT) return;
    if (mode == s_cam) return;
    s_cam = mode;
    mark_dirty(DK_CAM);
}

bool settings_mirror(void) { return s_mirror; }
void settings_set_mirror(bool on) {
    if (s_mirror == on) return;
    s_mirror = on;
    mark_dirty(DK_MIRROR);
}

bool settings_windy(void) { return s_windy; }
void settings_set_windy(bool on) {
    if (s_windy == on) return;
    s_windy = on;
    mark_dirty(DK_WINDY);
}

bool settings_half_res(void) { return s_half; }
void settings_set_half_res(bool on) {
    if (s_half == on) return;
    s_half = on;
    mark_dirty(DK_HALF);
}

int settings_course_index(void) { return s_course; }
void settings_set_course_index(int idx) {
    int const n = course_index_count();
    if (idx < 0) idx = 0;
    if (n > 0 && idx >= n) idx = n - 1;
    if (idx == s_course) return;
    s_course = idx;
    mark_dirty(DK_COURSE);
}

bool settings_music_on(void) { return s_music; }
bool settings_sfx_on(void) { return s_sfx; }
bool settings_hum_on(void) { return s_hum; }
int  settings_music_volume(void) { return s_mvol; }
int  settings_sfx_volume(void) { return s_svol; }

void settings_set_music_on(bool on) {
    if (s_music == on) return;
    s_music = on;
    mark_dirty(DK_MUSIC);
    settings_apply_audio();
}
void settings_set_sfx_on(bool on) {
    if (s_sfx == on) return;
    s_sfx = on;
    mark_dirty(DK_SFX);
    settings_apply_audio();
}
void settings_set_hum_on(bool on) {
    if (s_hum == on) return;
    s_hum = on;
    mark_dirty(DK_HUM);
    settings_apply_audio();
}
void settings_set_music_volume(int percent) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (percent == s_mvol) return;
    s_mvol = percent;
    mark_dirty(DK_MVOL);
    settings_apply_audio();
}
void settings_set_sfx_volume(int percent) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (percent == s_svol) return;
    s_svol = percent;
    mark_dirty(DK_SVOL);
    settings_apply_audio();
}

void settings_apply_audio(void) {
    // The mixer owns the gates and levels; this is the only place that knows
    // what the player asked for, so it is the only place that pushes them.
    audio_mixer_set_music_enabled(s_music);
    audio_mixer_set_group_enabled(SFX_GROUP_ONE_SHOT, s_sfx);
    audio_mixer_set_group_enabled(SFX_GROUP_HUM, s_hum);
    audio_mixer_set_music_volume((uint8_t)s_mvol);
    audio_mixer_set_group_volume(SFX_GROUP_ONE_SHOT, (uint8_t)s_svol);
    audio_mixer_set_group_volume(SFX_GROUP_HUM, (uint8_t)s_svol);
}
