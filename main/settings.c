// =====================================================================
//  Tux Racer  --  player settings (see settings.h)
// =====================================================================

#include "settings.h"

#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "se_audio.h"   // audio_mixer_set_* gates and levels
#include "render.h"     // RENDER_CAM_MODE_COUNT

#include "sfx.h"        // SFX_GROUP_ONE_SHOT / SFX_GROUP_HUM
#include "course.h"     // course_lighting_count

static char const TAG[] = "settings";
static char const NS[]  = "tuxracer";

static char const KEY_LIGHTING[] = "opt_lighting";
static char const KEY_CAM[]      = "opt_cam";
static char const KEY_MIRROR[]   = "opt_mirror";
static char const KEY_WINDY[]    = "opt_windy";
static char const KEY_HALF[]     = "opt_half";
static char const KEY_COURSE[]   = "opt_course";
static char const KEY_MUSIC[]    = "audio_music";
static char const KEY_SFX[]      = "audio_sfx";
static char const KEY_HUM[]      = "audio_hum";
static char const KEY_MVOL[]     = "audio_mvol";
static char const KEY_SVOL[]     = "audio_svol";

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

static void store_u8(char const* key, uint8_t value) {
    nvs_handle_t h;
    esp_err_t    err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open(%s, RW) failed: %d", NS, err);
        return;
    }
    err = nvs_set_u8(h, key, value);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_set_u8(%s) failed: %d", key, err);
    } else {
        nvs_commit(h);
    }
    nvs_close(h);
}

esp_err_t settings_init(void) {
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

    s_lighting = load_u8(h, KEY_LIGHTING, 0);
    s_cam      = load_u8(h, KEY_CAM, RENDER_CAM_BEHIND);
    s_mirror   = load_u8(h, KEY_MIRROR, 0) != 0;
    s_windy    = load_u8(h, KEY_WINDY, 0) != 0;
    s_half     = load_u8(h, KEY_HALF, 1) != 0;
    s_course   = load_u8(h, KEY_COURSE, 0);
    s_music    = load_u8(h, KEY_MUSIC, 1) != 0;
    s_sfx      = load_u8(h, KEY_SFX, 1) != 0;
    s_hum      = load_u8(h, KEY_HUM, 0) != 0;
    s_mvol     = load_u8(h, KEY_MVOL, 100);
    s_svol     = load_u8(h, KEY_SVOL, 100);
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

int settings_lighting_index(void) { return s_lighting; }
void settings_set_lighting_index(int idx) {
    int const lights = course_lighting_count();
    if (idx < 0) idx = 0;
    if (lights > 0 && idx >= lights) idx = lights - 1;
    if (idx == s_lighting) return;
    s_lighting = idx;
    store_u8(KEY_LIGHTING, (uint8_t)idx);
}

int settings_cam_mode(void) { return s_cam; }
void settings_set_cam_mode(int mode) {
    if (mode < 0 || mode >= RENDER_CAM_MODE_COUNT) return;
    if (mode == s_cam) return;
    s_cam = mode;
    store_u8(KEY_CAM, (uint8_t)mode);
}

bool settings_mirror(void) { return s_mirror; }
void settings_set_mirror(bool on) {
    if (s_mirror == on) return;
    s_mirror = on;
    store_u8(KEY_MIRROR, on ? 1 : 0);
}

bool settings_windy(void) { return s_windy; }
void settings_set_windy(bool on) {
    if (s_windy == on) return;
    s_windy = on;
    store_u8(KEY_WINDY, on ? 1 : 0);
}

bool settings_half_res(void) { return s_half; }
void settings_set_half_res(bool on) {
    if (s_half == on) return;
    s_half = on;
    store_u8(KEY_HALF, on ? 1 : 0);
}

int settings_course_index(void) { return s_course; }
void settings_set_course_index(int idx) {
    int const n = course_index_count();
    if (idx < 0) idx = 0;
    if (n > 0 && idx >= n) idx = n - 1;
    if (idx == s_course) return;
    s_course = idx;
    store_u8(KEY_COURSE, (uint8_t)idx);
}

bool settings_music_on(void) { return s_music; }
bool settings_sfx_on(void) { return s_sfx; }
bool settings_hum_on(void) { return s_hum; }
int  settings_music_volume(void) { return s_mvol; }
int  settings_sfx_volume(void) { return s_svol; }

void settings_set_music_on(bool on) {
    if (s_music == on) return;
    s_music = on;
    store_u8(KEY_MUSIC, on ? 1 : 0);
    settings_apply_audio();
}
void settings_set_sfx_on(bool on) {
    if (s_sfx == on) return;
    s_sfx = on;
    store_u8(KEY_SFX, on ? 1 : 0);
    settings_apply_audio();
}
void settings_set_hum_on(bool on) {
    if (s_hum == on) return;
    s_hum = on;
    store_u8(KEY_HUM, on ? 1 : 0);
    settings_apply_audio();
}
void settings_set_music_volume(int percent) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (percent == s_mvol) return;
    s_mvol = percent;
    store_u8(KEY_MVOL, (uint8_t)percent);
    settings_apply_audio();
}
void settings_set_sfx_volume(int percent) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (percent == s_svol) return;
    s_svol = percent;
    store_u8(KEY_SVOL, (uint8_t)percent);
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
