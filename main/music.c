// =====================================================================
//  Tux Racer  --  background music (see music.h)
// =====================================================================

#include "music.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#include "app.h"
#include "dat.h"
#include "se_audio.h"        // audio_mixer_set_music
#include "se_mp3.h"          // se_mp3_create / se_mp3_track_name
#include "settings.h"        // settings_music_on

static char const TAG[] = "music";

#define MUSIC_PATH_MAX 192
#define MUSIC_TRACKS_MAX 16

typedef struct {
    char screen[24];   // the screen name from audio.dat
    char dir[96];      // asset-relative directory holding the track
    bool forever;      // the record asked for an endless loop
} music_rec_t;

static music_rec_t s_tracks[MUSIC_TRACKS_MAX];
static int         s_track_count = 0;

// The directory the decoder task is currently playing, empty when silent.
// Compared so a screen change to the same track costs nothing.
static char s_playing[MUSIC_PATH_MAX];

// Which screen name each of our states answers to. The names are the
// original's (audio.dat was transpiled out of its Tcl), so the data file
// stays the authority on *which track* plays; this table only says which
// of our screens is which of theirs.
static char const* state_screen(app_state_t state) {
    switch (state) {
        case APP_STATE_TITLE:          return "splash_screen";
        case APP_STATE_COURSE_SELECT:  return "start_screen";
        case APP_STATE_RACE_OPTIONS:   return "start_screen";
        case APP_STATE_RACING:         return "racing";
        case APP_STATE_PAUSED:         return "paused";
        case APP_STATE_RESULT:         return "game_over";
        // The port's own screens have no upstream equivalent; the credits
        // track is the original's menu music, so they all use it.
        case APP_STATE_SETTINGS:
        case APP_STATE_CONTROLS:
        case APP_STATE_AUDIO_SETTINGS:
        case APP_STATE_CREDITS:        return "credits_screen";
        default:                       return "splash_screen";
    }
}

static bool music_rec(dat_rec_t const* rec, void* user) {
    (void)user;
    if (strcmp(rec->kind, "music") != 0) return true;
    if (s_track_count >= MUSIC_TRACKS_MAX) {
        ESP_LOGW(TAG, "audio.dat has more music records than %d, ignoring the rest",
                 MUSIC_TRACKS_MAX);
        return false;
    }

    char const* screen = dat_field(rec, "screen");
    char const* dir = dat_field(rec, "dir");
    if (!screen || !dir) {
        ESP_LOGW(TAG, "music record without screen/dir, skipping");
        return true;
    }

    music_rec_t* m = &s_tracks[s_track_count++];
    snprintf(m->screen, sizeof(m->screen), "%s", screen);
    snprintf(m->dir, sizeof(m->dir), "%s", dir);

    // The original counted loops (`-1` forever, `1` twice). Our playlists
    // hold one track, so "forever" maps onto the source's own playlist loop
    // and a counted loop onto a single pass: playing the win sting once and
    // then going silent is closer to upstream than repeating it forever.
    int loop = -1;
    dat_get_int(rec, "loop", &loop);
    m->forever = (loop < 0);
    return true;
}

void music_init(void) {
    char path[MUSIC_PATH_MAX];
    app_asset_path(path, sizeof(path), "audio.dat");
    if (!dat_read_file(path, music_rec, NULL)) {
        ESP_LOGW(TAG, "could not read %s: no music", path);
    }
    ESP_LOGI(TAG, "%d music track(s) available", s_track_count);
}

// The engine owns what it is given and shuts down the source it replaces,
// so this only creates; it never frees.
static void play_dir(char const* rel_dir, bool forever) {
    if (!settings_music_on()) {
        music_stop();
        return;
    }
    if (s_playing[0] != '\0' && strcmp(s_playing, rel_dir) == 0) return;  // already playing it

    char full[MUSIC_PATH_MAX];
    app_asset_path(full, sizeof(full), rel_dir);

    se_mp3_config_t cfg = { .dir = full, .shuffle = false, .loop = forever };
    music_source_t* src = se_mp3_create(&cfg);
    if (!src) {
        ESP_LOGW(TAG, "could not start music in %s", full);
        return;
    }

    audio_mixer_set_music(src);
    snprintf(s_playing, sizeof(s_playing), "%s", rel_dir);
    ESP_LOGI(TAG, "music: %s (%d track(s), %s)", rel_dir, se_mp3_track_count(src),
             forever ? "looping" : "once");
}

void music_for_state(app_state_t state) {
    if (!settings_music_on()) {
        music_stop();
        return;
    }

    char const* screen = state_screen(state);
    music_rec_t* hit = NULL;
    for (int i = 0; i < s_track_count; i++) {
        if (strcmp(s_tracks[i].screen, screen) == 0) {
            hit = &s_tracks[i];
            break;
        }
    }
    // A course set whose audio.dat lacks this screen still gets its menu
    // music rather than silence.
    if (!hit && s_track_count > 0) hit = &s_tracks[0];
    if (!hit) return;

    play_dir(hit->dir, hit->forever);
}

void music_stop(void) {
    if (s_playing[0] == '\0') return;
    audio_mixer_set_music(NULL);
    s_playing[0] = '\0';
}

char const* music_track(void) {
    // The last directory we asked the mixer to play; "" after music_stop().
    char const* slash = strrchr(s_playing, '/');
    return slash ? slash + 1 : s_playing;
}
