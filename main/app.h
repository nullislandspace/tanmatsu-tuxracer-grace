#pragma once

#include <stddef.h>

// Top-level screen the frame loop is currently showing. Every state maps
// onto one menus.c draw function; the engine callbacks in main.c switch on
// this and nothing else.
typedef enum {
    APP_STATE_TITLE = 0,
    APP_STATE_COURSE_SELECT,
    APP_STATE_RACE_OPTIONS,
    APP_STATE_RACING,
    APP_STATE_PAUSED,
    APP_STATE_RESULT,
    APP_STATE_SETTINGS,
    APP_STATE_CONTROLS,
    APP_STATE_AUDIO_SETTINGS,
    APP_STATE_CREDITS,
    APP_STATE_COUNT
} app_state_t;

extern app_state_t app_state;

// Where graceloader unpacked this app (e.g. "/sd/tuxracer"). Every resource
// path in assets/ is relative to this, so nothing may hardcode a location.
char const* app_basepath(void);

// basepath + "/" + rel into `out`, e.g. "courses/frozen_river/elev.bin" ->
// "/sd/tuxracer/courses/frozen_river/elev.bin". Truncation is loud: the
// buffer is too small to hold the path and the caller would open garbage.
void app_asset_path(char* out, size_t out_len, char const* rel);

// Leave the game the way F1 does: the mixer down first, then straight back
// to the launcher. This does not return -- graceloader reloads the launcher
// in place -- which is why the menus call it as their last act for a row
// instead of setting app_state and returning.
void app_exit_to_launcher(void);
