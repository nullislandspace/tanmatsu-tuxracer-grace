// =====================================================================
//  Tux Racer  --  sampled sound effects
// ---------------------------------------------------------------------
//  The original played .wav files through SDL/mikmod. SynthEngine's mixer
//  has no file playback voice at all: every sound is a `sfx_voice_t` the
//  game implements (se_audio_source.h). So this module is that voice: the
//  samples themselves were converted at build time (tools/sfx2raw.py) into
//  22050 Hz mono signed-16-bit buffers -- exactly the mixer's rate, so the
//  mixer task only has to copy words and multiply a gain, never resample.
//
//  Two kinds of playback, because Tux Racer needs both:
//    - one-shots (tree hit, herring pickup) that start on an event and end
//      by themselves, in mixer group SFX_GROUP_ONE_SHOT;
//    - the surface hum (snow / rock / ice, and the "flying" sound while
//      airborne), which is one looping voice whose sample changes with the
//      surface under Tux, in SFX_GROUP_HUM so it can be muted on its own.
//  Only one hum exists at a time: switching surface swaps its buffer rather
//  than stacking voices, which is also what the original did.
// =====================================================================

#pragma once

#include <stdbool.h>

#include "phys.h"     // PHYS_TERRAIN_* for the surface selector

// Mixer mute groups (settings.c gates these; the engine assigns no meaning
// to the numbers itself). One group per switch the player gets.
#define SFX_GROUP_ONE_SHOT 0
#define SFX_GROUP_HUM      1

// Sound events, named after the ones tuxracer_init.tcl bound, so a name in
// assets/audio.dat maps straight onto one of these.
typedef enum {
    SFX_TREE_HIT = 0,     // thud into a tree
    SFX_ITEM_COLLECT,     // herring snack (three variants, picked in turn)
    SFX_SNOW,             // looping surface / flying sounds below
    SFX_ROCK,
    SFX_ICE,
    SFX_FLYING,
    SFX_EVENT_COUNT
} sfx_event_t;

// Load every `sound` record in assets/audio.dat into memory. Safe to call
// once at boot; a missing file is logged and that event simply does not
// play (the game keeps running silent rather than failing).
void sfx_init(void);

// Fire a one-shot. A no-op when nothing is loaded or all one-shot voices
// are busy.
void sfx_play(sfx_event_t ev);

// Keep the surface hum going. `terrain` is one PHYS_TERRAIN_* bit: snow,
// rock, ice, or AIR for the airborne "flying" sound; 0 stops the hum.
// `speed_norm` (0..1) scales the volume, so a slow crawl is quieter than
// full speed. Repeated calls with the same surface only update the level.
void sfx_hum(int terrain, float speed_norm);

// Stop the hum and every one-shot (leaving a race, pausing out of it).
void sfx_stop_all(void);

// True if `ev` has at least one sample loaded (for the audio menu).
bool sfx_have(sfx_event_t ev);
