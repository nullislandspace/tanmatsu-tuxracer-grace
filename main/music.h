// =====================================================================
//  Tux Racer  --  background music
// ---------------------------------------------------------------------
//  The original bound an Impulse Tracker module to each screen through Tcl
//  (`music_bind screen=racing music=race1-jt loop=-1`); tools/tcl2dat.py
//  transpiled that into assets/audio.dat, and tools/it2mp3.py rendered each
//  module to a 22050 Hz stereo MP3 -- the mixer's own format. So this module
//  is only a switcher: it reads the screen -> track mapping and points the
//  engine's MP3 source (se_mp3_create) at the right directory.
//
//  One source at a time, replaced on screen changes. The engine's contract
//  is that audio_mixer_set_music() takes ownership and shuts down the one it
//  replaces, so a switch is one create + one shutdown, and only happens when
//  the track actually changes (staying in a race and pausing use the same
//  track, and therefore the same running decoder task).
// =====================================================================

#pragma once

#include <stdbool.h>

#include "app.h"   // app_state_t

// Read the `music` records out of assets/audio.dat. Once at boot; a missing
// file just means the game runs without music rather than without a game.
void music_init(void);

// Point the music at whatever `state` uses. Cheap to call every frame: it
// does nothing unless the required track differs from the one playing, and
// nothing at all while the music setting is off.
void music_for_state(app_state_t state);

// Cut the music and release the decoder (leaving a race, shutting down).
void music_stop(void);

// Directory the music is playing from, without the basepath ("race1-jt"),
// or "" when silent. Named after the directory rather than asked of the
// source: the mixer takes ownership of what it is given and may shut it
// down at any replacement, so the game may not keep the source pointer.
char const* music_track(void);
