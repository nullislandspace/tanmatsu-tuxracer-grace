// =====================================================================
//  Tux Racer  --  player settings
// ---------------------------------------------------------------------
//  Everything the player can change and expects to still be changed next
//  time, persisted in the `tuxracer` NVS namespace: the race options the
//  original had (lighting, camera mode, mirrored course, wind), the port's
//  own rendering knob (half resolution), the last course played, and the
//  audio mixer's toggles + volumes.
//
//  Key bindings are NOT here: they live in the engine's se_bindings
//  subsystem (see input.c), which persists them under this same namespace.
//  Save data (best times) is not here either: that is records.c.
// =====================================================================

#pragma once

#include <stdbool.h>

#include "esp_err.h"

// Lighting presets and camera modes are stored as an index into
// course_lighting_*() / render_cam_mode_t, so a preset that fails to load
// falls back to index 0 instead of leaving the race unlit.
esp_err_t settings_init(void);

// --- race options (the original's game options) --------------------
int  settings_lighting_index(void);
void settings_set_lighting_index(int idx);
int  settings_cam_mode(void);
void settings_set_cam_mode(int mode);
bool settings_mirror(void);
void settings_set_mirror(bool on);
bool settings_windy(void);
void settings_set_windy(bool on);

// --- rendering (this port's own options) ---------------------------
bool settings_half_res(void);
void settings_set_half_res(bool on);

// --- selection ------------------------------------------------------
int  settings_course_index(void);
void settings_set_course_index(int idx);

// --- audio ----------------------------------------------------------
// The three toggles map onto the mixer's output gates: music is the single
// music slot, SFX is group 0 (tree hits, herring, start), the surface hum
// is group 1 (it runs continuously, so it deserves its own switch).
bool settings_music_on(void);
bool settings_sfx_on(void);
bool settings_hum_on(void);
void settings_set_music_on(bool on);
void settings_set_sfx_on(bool on);
void settings_set_hum_on(bool on);

// 0..100 percent, mixed into audio_mixer_set_*_volume().
int  settings_music_volume(void);
int  settings_sfx_volume(void);
void settings_set_music_volume(int percent);
void settings_set_sfx_volume(int percent);

// Push every audio setting into the engine mixer. Called once at boot and
// after any change, so the mixer only ever sees the player's intent.
void settings_apply_audio(void);

// --- persistence ----------------------------------------------------
// A change takes effect in RAM at once and only marks the setting dirty; the
// flash write is batched, because an NVS commit runs with the cache off and
// costs more than the frame it is trying to draw. Call settings_flush() at
// any point where losing the change would be annoying (a menu closing, a
// race starting, the app exiting); settings_flush_idle() writes on its own
// once the player has stopped changing things, and reports whether it did.
void settings_flush(void);
bool settings_flush_idle(void);
