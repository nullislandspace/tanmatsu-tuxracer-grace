#include "dat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

static char const TAG[] = "dat";

// Split `line` on tabs in place and record each "key=value" field. Field 0
// has no "=", which is what makes it the record kind.
static int split_fields(char* line, dat_rec_t* rec) {
    rec->kind        = NULL;
    rec->field_count = 0;

    char* field = line;
    bool  first = true;
    while (field && *field) {
        char* next = strchr(field, '\t');
        if (next) *next++ = '\0';

        char* eq = strchr(field, '=');
        if (first) {
            rec->kind = field;
            first     = false;
        } else if (eq && rec->field_count < DAT_MAX_FIELDS) {
            *eq = '\0';
            char* value = eq + 1;
            size_t const len = strlen(value);
            if (len >= 2 && value[0] == '"' && value[len - 1] == '"') {
                value[len - 1] = '\0';
                value++;
            }
            rec->keys[rec->field_count]   = field;
            rec->values[rec->field_count] = value;
            rec->field_count++;
        } else if (!eq) {
            ESP_LOGW(TAG, "field without '=' in a %s record: %s",
                     rec->kind ? rec->kind : "?", field);
        }
        field = next;
    }
    return rec->kind != NULL;
}

bool dat_read_file(char const* path, dat_rec_fn on_rec, void* user) {
    FILE* fd = fopen(path, "rb");
    if (!fd) {
        ESP_LOGW(TAG, "cannot open %s", path);
        return false;
    }
    fseek(fd, 0, SEEK_END);
    long const size = ftell(fd);
    fseek(fd, 0, SEEK_SET);
    if (size <= 0) {
        ESP_LOGW(TAG, "%s is empty", path);
        fclose(fd);
        return false;
    }

    // Whole file at once: these are menu-sized text files (a course is a
    // couple of KB), and holding the text lets split_fields NUL-terminate
    // in place instead of copying every field out.
    char* text = malloc((size_t)size + 1);
    if (!text) {
        ESP_LOGE(TAG, "no memory for %s (%ld bytes)", path, size);
        fclose(fd);
        return false;
    }
    size_t const got = fread(text, 1, (size_t)size, fd);
    fclose(fd);
    text[got] = '\0';

    bool ok = true;
    char* line = text;
    int   line_no = 0;
    while (line && *line) {
        char* next = strchr(line, '\n');
        if (next) *next++ = '\0';
        line_no++;

        size_t const len = strlen(line);
        if (len && line[len - 1] == '\r') line[len - 1] = '\0';

        if (*line && *line != '#') {
            dat_rec_t rec;
            if (!split_fields(line, &rec)) {
                ESP_LOGW(TAG, "%s:%d: unparsable record", path, line_no);
                continue;
            }
            if (!on_rec(&rec, user)) {
                ok = false;  // the reader asked us to stop
                break;
            }
        }
        line = next;
    }

    free(text);
    return ok;
}

char const* dat_field(dat_rec_t const* rec, char const* key) {
    char const* found = NULL;
    for (int i = 0; i < rec->field_count; i++) {
        if (strcmp(rec->keys[i], key) == 0) found = rec->values[i];
    }
    return found;
}

// A float out of a text field, by sscanf's %f and nothing else: graceloader
// exports neither strtof nor strtod (fakelib/liball.so is exactly the symbol
// list it does export, and `make verify` is what catches a call to a symbol
// that is not on it). %n is the end of the number, which is what
// dat_get_floats needs to walk the rest of a list; NULL means "this does not
// start with a number", the same thing strtof's end == v meant.
static char const* scan_float(char const* v, float* out) {
    float f;
    int   consumed = 0;
    if (sscanf(v, "%f %n", &f, &consumed) != 1) return NULL;
    if (out) *out = f;
    return v + consumed;
}

bool dat_get_float(dat_rec_t const* rec, char const* key, float* out) {
    char const* v = dat_field(rec, key);
    if (!v) return false;
    return scan_float(v, out) != NULL;
}

bool dat_get_int(dat_rec_t const* rec, char const* key, int* out) {
    char const* v = dat_field(rec, key);
    if (!v) return false;
    char* end = NULL;
    long const l = strtol(v, &end, 10);
    if (end == v) return false;
    if (out) *out = (int)l;
    return true;
}

bool dat_get_bool(dat_rec_t const* rec, char const* key, bool* out) {
    char const* v = dat_field(rec, key);
    if (!v) return false;
    if (!strcmp(v, "1") || !strcmp(v, "yes") || !strcmp(v, "true")) {
        if (out) *out = true;
        return true;
    }
    if (!strcmp(v, "0") || !strcmp(v, "no") || !strcmp(v, "false")) {
        if (out) *out = false;
        return true;
    }
    return false;
}

int dat_get_floats(dat_rec_t const* rec, char const* key, float* out, int max) {
    char const* v = dat_field(rec, key);
    if (!v) return 0;
    int n = 0;
    while (*v && n < max) {
        while (*v == ' ') v++;
        if (!*v) break;
        char const* const end = scan_float(v, out ? &out[n] : NULL);
        if (!end) break;  // not a number, stop rather than guess
        n++;
        v = end;
    }
    return n;
}
