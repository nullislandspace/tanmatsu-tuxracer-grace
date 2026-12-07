// =====================================================================
//  Tux Racer  --  per-course best times
// ---------------------------------------------------------------------
//  The original kept a whole championship tree (cups, races, medians) in
//  ~/.tuxracer/save as Tcl source, which is why it needed an interpreter
//  to read its own saves. This port has no championship: what a player
//  actually wants kept is "what was my best run on this hill", which is
//  two integers per course.
//
//  Those live in NVS, not in the engine's se_save slots. se_save is for
//  savable *game state* you resume later (position, inventory, a named
//  slot); a best time is a scoreboard, there is nothing to resume, and
//  slots would ask the player to pick one for no benefit. NVS keys are
//  15 characters, so the key is the index.dat row number: best_tNN for
//  the time, best_hNN for the herring count that goes with it.
// =====================================================================

#pragma once

#include <stdbool.h>
#include <stdint.h>

// Read every course's stored best time and herring count. Once at boot.
void records_load(void);

// Hundredths of a second; 0 means "never finished this course".
uint32_t records_best_time_cs(int course_index);

// Herrings collected on the best run; 0 when there is none.
int records_best_herring(int course_index);

// A finished run's result. Returns true when the time is a new best (and
// stores it); the herring count is kept for whichever run was faster.
bool records_submit(int course_index, uint32_t time_cs, int herring);
