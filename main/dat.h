#pragma once

#include <stdbool.h>

// Reader for the flat record files under assets/ (audio.dat, courses/*.dat,
// lighting/*.dat). tools/tcl2dat.py transpiled them out of the original
// game's Tcl scripts: one record per line, tab-separated fields, field 0
// is the record kind and every later field is "key=value". A value is
// quoted when it contains spaces ("1 1 0 0", "Frozen River").

#define DAT_MAX_FIELDS 16

typedef struct {
    char const* kind;              // field 0, never NULL
    char const* keys[DAT_MAX_FIELDS];
    char const* values[DAT_MAX_FIELDS];
    int         field_count;       // key/value pairs after the kind
} dat_rec_t;

// Return false to stop reading (dat_read_file then returns false too).
typedef bool (*dat_rec_fn)(dat_rec_t const* rec, void* user);

// Read `path` and hand every record to `on_rec`. False if the file could
// not be opened/read, or if `on_rec` stopped us. Fields are only valid
// while the callback runs.
bool dat_read_file(char const* path, dat_rec_fn on_rec, void* user);

// Value for `key`, or NULL. Later fields win, so a duplicated key reads as
// its last occurrence.
char const* dat_field(dat_rec_t const* rec, char const* key);
bool dat_get_float(dat_rec_t const* rec, char const* key, float* out);
bool dat_get_int(dat_rec_t const* rec, char const* key, int* out);
// "1"/"yes"/"true" -> true, "0"/"no"/"false" -> false. Leaves *out alone
// and returns false when the key is missing or unreadable.
bool dat_get_bool(dat_rec_t const* rec, char const* key, bool* out);

// Space-separated number list ("23 23 23 23"). Writes up to `max` values
// into `out` and returns how many it wrote (0 when the key is missing).
int dat_get_floats(dat_rec_t const* rec, char const* key, float* out, int max);
