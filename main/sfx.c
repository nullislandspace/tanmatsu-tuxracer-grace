// =====================================================================
//  Tux Racer  --  sampled sound effects (see sfx.h)
// =====================================================================

#include "sfx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "app.h"        // app_asset_path
#include "dat.h"
#include "se_audio.h"   // audio_mixer_register_voice / sfx_voice_t
#include "settings.h"   // settings_hum_on, to skip work when the hum is off

static char const TAG[] = "sfx";

// Longest asset path this module will build (basepath + "courses/.../x.png"
// comfortably fits; app_asset_path logs if a path is truncated).
#define SFX_PATH_MAX 192

// The events as tuxracer_init.tcl named them; assets/audio.dat uses the
// same spellings, so a course could in principle pick up any of them.
static char const* const EVENT_NAMES[SFX_EVENT_COUNT] = {
    [SFX_TREE_HIT]     = "tree_hit",
    [SFX_ITEM_COLLECT] = "item_collect",
    [SFX_SNOW]         = "snow_sound",
    [SFX_ROCK]         = "rock_sound",
    [SFX_ICE]          = "ice_sound",
    [SFX_FLYING]       = "flying_sound",
};

// How many samples an event may have (item_collect has three variants, the
// rest have one) and how many one-shots may overlap. Tree hits and herring
// pickups can genuinely arrive in the same frame, so more than one slot.
#define SFX_VARIANTS_MAX 4
#define SFX_ONESHOT_SLOTS 6

// Fixed-point gain, Q8: 256 is unity. Kept integer because the mixer task
// should not be doing more floating point than it has to.
#define SFX_GAIN_UNITY 256

typedef struct {
    sfx_voice_t voice;         // first: the callbacks cast self to this struct
    int16_t const* samples;    // mono s16le @ 22050 Hz
    uint32_t      count;
    uint32_t      pos;
    int32_t       gain;        // 0..SFX_GAIN_UNITY
    bool          loop;
    bool          active;      // ours: registered with the mixer, not reaped yet
} pcm_voice_t;

typedef struct {
    int16_t const* samples[SFX_VARIANTS_MAX];
    uint32_t       count[SFX_VARIANTS_MAX];
    int            variants;
    int            next;       // round-robin over the variants
} sfx_store_t;

static sfx_store_t   s_events[SFX_EVENT_COUNT];
static pcm_voice_t   s_oneshots[SFX_ONESHOT_SLOTS];
static pcm_voice_t   s_hum;

// --- the voice ------------------------------------------------------
// Renders `frames` stereo frames out of a mono buffer: one sample read, two
// writes. Looping wraps; a one-shot marks itself finished, which is all the
// mixer needs to know (se_audio_source.h).
static void pcm_render(sfx_voice_t* self, int16_t* out, size_t frames) {
    pcm_voice_t* v = (pcm_voice_t*)self;

    if (!v->samples || v->count == 0) {
        self->finished = true;
        return;
    }
    if (!settings_sfx_on()) {
        // Gated off by the player: contribute nothing but stay registered, so
        // switching the toggle back on costs nothing. The mixer pre-zeroes
        // `out`, so there is nothing to write.
        if (!v->loop) self->finished = true;
        return;
    }

    int32_t const gain   = v->gain;
    uint32_t      pos    = v->pos;
    uint32_t const count = v->count;
    int16_t const* samples = v->samples;
    bool const loop = v->loop;

    for (size_t i = 0; i < frames; i++) {
        if (pos >= count) {
            if (!loop) {
                self->finished = true;
                break;
            }
            pos = 0;
        }
        int32_t const s = ((int32_t)samples[pos++] * gain) >> 8;
        out[2 * i]     = (int16_t)s;
        out[2 * i + 1] = (int16_t)s;
    }
    v->pos = pos;
}

// The mixer calls this when it reaps the voice, which is the one moment we
// know for sure the storage is no longer being read. Clearing `active` here
// is what makes a slot reusable without racing the audio task.
static void pcm_shutdown(sfx_voice_t* self) {
    pcm_voice_t* v = (pcm_voice_t*)self;
    v->active      = false;
    v->pos         = 0;
    self->finished = true;
}

// --- loading --------------------------------------------------------
static int16_t* load_raw(char const* rel, uint32_t* out_count) {
    char path[SFX_PATH_MAX];
    app_asset_path(path, sizeof(path), rel);

    FILE* f = fopen(path, "rb");
    if (!f) {
        ESP_LOGW(TAG, "cannot open %s (sound unavailable)", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        ESP_LOGW(TAG, "cannot size %s", path);
        return NULL;
    }
    long const bytes = ftell(f);
    // fseek, not rewind: graceloader does not export rewind.
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        ESP_LOGW(TAG, "cannot rewind %s", path);
        return NULL;
    }
    if (bytes <= 0 || (bytes & 1)) {
        fclose(f);
        ESP_LOGW(TAG, "%s is empty or not 16-bit PCM (%ld bytes)", path, bytes);
        return NULL;
    }

    size_t const n = (size_t)bytes / 2;
    int16_t* buf = (int16_t*)heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!buf) buf = (int16_t*)malloc(n * sizeof(int16_t));
    if (!buf) {
        fclose(f);
        ESP_LOGE(TAG, "no memory for %s (%lu samples)", path, (unsigned long)n);
        return NULL;
    }
    if (fread(buf, sizeof(int16_t), n, f) != n) {
        fclose(f);
        free(buf);
        ESP_LOGW(TAG, "short read on %s", path);
        return NULL;
    }
    fclose(f);
    *out_count = (uint32_t)n;
    return buf;
}

static bool sound_rec(dat_rec_t const* rec, void* user) {
    (void)user;
    if (strcmp(rec->kind, "sound") != 0) return true;

    char const* name  = dat_field(rec, "event");
    char const* files = dat_field(rec, "files");
    if (!name || !files) {
        ESP_LOGW(TAG, "sound record without event=/files=, ignored");
        return true;
    }

    int ev = -1;
    for (int i = 0; i < SFX_EVENT_COUNT; i++) {
        if (EVENT_NAMES[i] && strcmp(EVENT_NAMES[i], name) == 0) {
            ev = i;
            break;
        }
    }
    if (ev < 0) {
        ESP_LOGW(TAG, "unknown sound event %s, ignored", name);
        return true;
    }

    sfx_store_t* store = &s_events[ev];
    char const* p = files;
    while (*p && store->variants < SFX_VARIANTS_MAX) {
        while (*p == ' ') p++;
        char const* start = p;
        while (*p && *p != ' ') p++;
        if (p == start) break;

        char rel[128];
        size_t const len = (size_t)(p - start);
        if (len >= sizeof(rel)) {
            ESP_LOGW(TAG, "sound file name too long, skipped");
            continue;
        }
        memcpy(rel, start, len);
        rel[len] = '\0';

        uint32_t count = 0;
        int16_t* buf = load_raw(rel, &count);
        if (buf) {
            store->samples[store->variants] = buf;
            store->count[store->variants]   = count;
            store->variants++;
        }
    }
    if (store->variants == 0) {
        ESP_LOGW(TAG, "sound event %s has no playable file", name);
    } else {
        double const secs = (double)store->count[0] / (double)AUDIO_SAMPLE_RATE_HZ;
        ESP_LOGI(TAG, "sound %s: %d sample set(s), first %.2f s", name, store->variants, secs);
    }
    return true;
}

void sfx_init(void) {
    char path[SFX_PATH_MAX];
    app_asset_path(path, sizeof(path), "audio.dat");
    if (!dat_read_file(path, sound_rec, NULL)) {
        ESP_LOGW(TAG, "could not read %s: no sound effects", path);
    }
}

// --- one-shots ------------------------------------------------------
void sfx_play(sfx_event_t ev) {
    if (ev < 0 || ev >= SFX_EVENT_COUNT) return;
    if (!settings_sfx_on()) return;

    sfx_store_t* store = &s_events[ev];
    if (store->variants == 0) return;

    pcm_voice_t* slot = NULL;
    for (int i = 0; i < SFX_ONESHOT_SLOTS; i++) {
        if (!s_oneshots[i].active) {
            slot = &s_oneshots[i];
            break;
        }
    }
    if (!slot) {
        ESP_LOGD(TAG, "all one-shot voices busy, dropping event %d", (int)ev);
        return;
    }

    int const which = store->next;
    store->next = (which + 1) % store->variants;   // herring pickup cycles

    memset(&slot->voice, 0, sizeof(slot->voice));
    slot->voice.render   = pcm_render;
    slot->voice.shutdown = pcm_shutdown;
    slot->voice.finished = false;
    slot->voice.group    = SFX_GROUP_ONE_SHOT;

    slot->samples = store->samples[which];
    slot->count   = store->count[which];
    slot->pos     = 0;
    slot->gain    = SFX_GAIN_UNITY;
    slot->loop    = false;
    slot->active  = true;

    if (!audio_mixer_register_voice(&slot->voice)) {
        slot->active = false;
        ESP_LOGD(TAG, "mixer has no free voice slot for event %d", (int)ev);
    }
}

// --- the surface hum ------------------------------------------------
// One looping voice for the whole game. Changing surface swaps the buffer it
// reads instead of stopping and restarting it: the sample pointer is a single
// aligned word, so the mixer task sees either the old or the new one, and a
// surface change mid-chunk is inaudible either way.
static int hum_event_for(int terrain) {
    switch (terrain) {
        case PHYS_TERRAIN_SNOW: return SFX_SNOW;
        case PHYS_TERRAIN_ROCK: return SFX_ROCK;
        case PHYS_TERRAIN_ICE:  return SFX_ICE;
        case PHYS_TERRAIN_AIR:  return SFX_FLYING;
        default:                return -1;
    }
}

static void hum_stop(void) {
    if (s_hum.active) audio_mixer_stop_voice(&s_hum.voice);
}

void sfx_hum(int terrain, float speed_norm) {
    int const ev = hum_event_for(terrain);
    if (ev < 0 || !settings_hum_on() || s_events[ev].variants == 0) {
        hum_stop();
        return;
    }

    if (speed_norm < 0.0f) speed_norm = 0.0f;
    if (speed_norm > 1.0f) speed_norm = 1.0f;
    // A third of full level at a standstill up to full at race speed: the hum
    // should read as the hill pulling Tux along, not as a floor noise.
    s_hum.gain = (int32_t)(64.0f + (float)(SFX_GAIN_UNITY - 64) * speed_norm);

    if (s_hum.active) {
        int16_t const* samples = s_events[ev].samples[0];
        if (s_hum.samples != samples) {
            s_hum.samples = samples;
            s_hum.count   = s_events[ev].count[0];
            s_hum.pos     = 0;
        }
        return;
    }

    memset(&s_hum.voice, 0, sizeof(s_hum.voice));
    s_hum.voice.render   = pcm_render;
    s_hum.voice.shutdown = pcm_shutdown;
    s_hum.voice.finished = false;
    s_hum.voice.group    = SFX_GROUP_HUM;
    s_hum.samples = s_events[ev].samples[0];
    s_hum.count   = s_events[ev].count[0];
    s_hum.pos     = 0;
    s_hum.loop    = true;
    s_hum.active  = true;

    if (!audio_mixer_register_voice(&s_hum.voice)) {
        s_hum.active = false;
        ESP_LOGD(TAG, "no voice slot for the surface hum");
    }
}

void sfx_stop_all(void) {
    for (int i = 0; i < SFX_ONESHOT_SLOTS; i++) {
        if (s_oneshots[i].active) audio_mixer_stop_voice(&s_oneshots[i].voice);
    }
    hum_stop();
    // The mixer reaps these on its next tick; `active` clears in pcm_shutdown.
}

bool sfx_have(sfx_event_t ev) {
    if (ev < 0 || ev >= SFX_EVENT_COUNT) return false;
    return s_events[ev].variants > 0;
}
