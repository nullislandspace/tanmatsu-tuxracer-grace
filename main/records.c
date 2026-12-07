// =====================================================================
//  Tux Racer  --  per-course best times (see records.h)
// =====================================================================

#include "records.h"

#include <stdio.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "course.h"   // course_index_count

static char const TAG[] = "tux_records";
static char const NS[]  = "tuxracer";   // same namespace as settings/input

// Keyed by index.dat row, and NVS keys stop at 15 characters.
#define RECORDS_KEY_TIME  "best_t"
#define RECORDS_KEY_HERR  "best_h"
#define RECORDS_MAX       COURSE_INDEX_MAX

static uint32_t s_time_cs[RECORDS_MAX];
static int      s_herring[RECORDS_MAX];
static int      s_count = 0;   // rows read; <= course_index_count()

// NVS keys are 15 characters and the two-digit suffix is what makes them
// fixed width, so an index that could not fit is clamped instead of
// silently producing a truncated (and therefore wrong) key.
static int bounded_idx(int idx) {
    if (idx < 0) return 0;
    if (idx > 99) return 99;
    return idx;
}

static void time_key(char* out, size_t n, int idx) {
    snprintf(out, n, "%s%02d", RECORDS_KEY_TIME, bounded_idx(idx));
}

static void herr_key(char* out, size_t n, int idx) {
    snprintf(out, n, "%s%02d", RECORDS_KEY_HERR, bounded_idx(idx));
}

void records_load(void) {
    int count = course_index_count();
    if (count <= 0) {
        ESP_LOGW(TAG, "no courses in the index, nothing to load records for");
        return;
    }
    if (count > RECORDS_MAX) count = RECORDS_MAX;
    s_count = count;

    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "no records yet (fresh install)");
        return;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open(%s) failed: %d (no records this session)", NS, err);
        return;
    }

    for (int i = 0; i < s_count; i++) {
        char key[16];
        uint32_t v = 0;
        time_key(key, sizeof(key), i);
        if (nvs_get_u32(h, key, &v) == ESP_OK) s_time_cs[i] = v;
        herr_key(key, sizeof(key), i);
        v = 0;
        if (nvs_get_u32(h, key, &v) == ESP_OK) s_herring[i] = (int)v;
    }
    nvs_close(h);

    int beaten = 0;
    for (int i = 0; i < s_count; i++) {
        if (s_time_cs[i]) beaten++;
    }
    ESP_LOGI(TAG, "loaded best times for %d of %d courses", beaten, s_count);
}

static bool in_range(int idx) {
    return idx >= 0 && idx < s_count;
}

uint32_t records_best_time_cs(int course_index) {
    return in_range(course_index) ? s_time_cs[course_index] : 0u;
}

int records_best_herring(int course_index) {
    return in_range(course_index) ? s_herring[course_index] : 0;
}

bool records_submit(int course_index, uint32_t time_cs, int herring) {
    if (!in_range(course_index) || time_cs == 0u) return false;

    uint32_t const old = s_time_cs[course_index];
    bool const better = (old == 0u) || (time_cs < old);
    if (!better) return false;

    s_time_cs[course_index] = time_cs;
    s_herring[course_index] = herring;

    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open(%s, RW) failed: %d (record kept in RAM only)", NS, err);
        return true;   // the run still beat the previous best this session
    }
    char key[16];
    time_key(key, sizeof(key), course_index);
    err = nvs_set_u32(h, key, time_cs);
    if (err == ESP_OK) {
        herr_key(key, sizeof(key), course_index);
        err = nvs_set_u32(h, key, (uint32_t)herring);
    }
    if (err == ESP_OK) err = nvs_commit(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "storing the best time for course %d failed: %d", course_index, err);
    }
    nvs_close(h);
    return true;
}
