// =====================================================================
//  Tux Racer  --  the frame loop (see se_run.h)
// ---------------------------------------------------------------------
//  The engine owns everything that is not this game: device, display and
//  NVS bootstrap, the frame clock, the input pump, the audio mixer, the
//  page flip, and F1 as "back to the launcher". What is left here is a
//  state machine and the order the pieces run in:
//
//    1. which keys mean what this frame (steering keys mean something
//       different while a race is running);
//    2. the pause key, before anything else can consume it;
//    3. the menus, which are what start, restart, pause and end a race;
//    4. the race itself, one physics step;
//    5. whatever music the state this frame *ended* in wants.
//
//  Drawing is split the same way. on_backdrop paints what is behind the
//  content -- the frozen hill while a menu covers a paused race, a flat
//  colour everywhere else -- and on_render paints the content: the 3D view
//  plus HUD, or the menu. Registering on_backdrop means the engine does not
//  clear for us, so the clear lives in the backdrop callback. Exactly one
//  3D render per frame either way.
//
//  No GL, no SDL, no Tcl, no staging step: courses, textures and MP3s are
//  read straight off the SD card through app_asset_path().
//
//  THE CLOCK IS THE TEST KIT'S (testkit/showtime.h). on_update takes the
//  frame's length from showtime_now() rather than from the engine, so a race
//  advances the same way whether it is being played or photographed, and a
//  stall costs a sample rather than a lurch. While a shot test runs the kit
//  pins that clock to an absolute instant every frame; a race answers by
//  rebuilding itself to that instant (game_seek(), which walks physics and
//  camera to it from the start line) instead of stepping through the gap.
//  Rebuilt, not stepped, is the whole point: stepped, the picture at 5 s
//  would depend on which instants were asked for before it.
//
//  Content is named, not keyed: "title", "courses", ... "paused", "result"
//  are screens (screens_show()), "race" and "race:<slug>" are hills. That is
//  the whole interface the automated tests have.
// =====================================================================

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>   // strtol, for a course named by index.dat row
#include <string.h>

#include "bsp/input.h"    // bsp_input_event_t
#include "esp_log.h"
#include "esp_timer.h"
#include "pax_gfx.h"

#include "se_run.h"

#include "app.h"
#include "course.h"
#include "game.h"
#include "hud.h"
#include "input.h"
#include "music.h"
#include "records.h"
#include "render.h"
#include "screens.h"
#include "settings.h"
#include "sfx.h"

#include "testkit/devtest.h"
#include "testkit/profile.h"
#include "testkit/showtime.h"

static char const TAG[] = "tux_main";

// The colour behind the menus when there is no race to show through them.
// Deliberately close to the shade-blue of the original's title screen.
#define BACKDROP_ARGB 0xFF102028u

// A show-clock gap bigger than this is a jump, not a long frame: the shot
// tests land on instants a second or more apart, and no real frame is a
// quarter of a second on this device.
#define SEEK_JUMP_SECONDS 0.25f

// The longest step physics will be handed, whatever the clock says. A course
// load or a screenshot write is a stall, and integrating a whole stall as one
// step is how Tux ends up under the hill. game_seek() rebuilds a race in the
// same step, so that a photographed race is walked by the frames a played one
// would have had (see game.h).
#define MAX_FRAME_SECONDS GAME_FRAME_STEP

// on_render needs the step physics just used; on_update has it and
// on_render does not, so the frame publishes it.
static float s_dt = 0.0f;

// Whether this frame draws anything at all. on_update decides it, once, after
// the menus have run; on_backdrop and on_render both honour it. See
// screens_frame_can_skip(): the engine presents by page-flip, so a menu nobody
// has touched is already on the display in all three buffers, and repainting
// it -- a 768 KB backdrop fill plus a panel dim plus the text -- is what makes
// the menus feel sluggish under a keypress.
static bool s_skip_frame = false;

// The show clock as the game saw it last frame, and what is playing now.
static double s_show_last;
static char   s_content[48] = "title";
static double s_content_t0;

// Whether the current content has a hill that race time runs on. Only those
// are seeked: a result screen's hill stopped where the race stopped, and
// seeking it would move a headline that is about the past.
static bool s_content_race;

static void set_content(char const* name, bool race) {
    snprintf(s_content, sizeof(s_content), "%s", name);
    s_content_t0   = showtime_now();
    s_content_race = race;
}

// ------------------------------------------------------------------
// Content, as the test kit names it (testkit/devtest.h)
// ------------------------------------------------------------------
// "race" is the stored hill; "race:<slug>" is a named one, and a bare number
// is the row of index.dat, which is how a manifest says "the fifth hill"
// without hardcoding a slug a course pack could rename.
static bool select_race(char const* arg) {
    int idx = game_course_index();

    if (arg[0]) {
        int const found = course_index_find(arg);
        if (found >= 0) {
            idx = found;
        } else {
            char* end = NULL;
            long  row = strtol(arg, &end, 10);
            if (!end || *end != '\0') {
                ESP_LOGW(TAG, "no hill called %s", arg);
                return false;
            }
            idx = (int)row;
        }
    }

    if (course_index_get(idx) == NULL) {
        ESP_LOGW(TAG, "hill %d is not in index.dat", idx);
        return false;
    }
    // Not scored: content_select() is only ever called by the test kit, and a
    // hill it drives on its own is not a time anybody raced.
    if (!game_start(idx, false)) return false;

    app_state = APP_STATE_RACING;
    return true;
}

static bool content_select(char const* name) {
    if (!name || !name[0]) return false;

    if (strncmp(name, "race", 4) == 0) {
        if (!select_race(name[4] == ':' ? name + 5 : "")) return false;
        set_content(name, true);
        return true;
    }

    // "paused" is the one menu with a live hill behind it, so it is the one
    // menu the kit can move down the slope.
    bool const race = (strcmp(name, "paused") == 0);
    if (!screens_show(name)) return false;
    set_content(name, race);
    return true;
}

// Endless: a hill runs until it is finished or quit, and a perf test says how
// long it wants to watch (secs=), which is the only sensible answer here.
static float content_duration(void) {
    return -1.0f;
}
static double content_started(void) {
    return s_content_t0;
}
static char const* content_name(void) {
    return s_content;
}
static char const* content_shot(void) {
    return "";   // one hill is one piece of content; no sections inside it
}

static devtest_content_t const CONTENT = {
    .select    = content_select,
    .duration  = content_duration,
    .started   = content_started,
    .name      = content_name,
    .shot_name = content_shot,
};

static void stats_restart(void) {
    prof_reset();
}

static devtest_config_t const TEST = {
    .app           = "at.cavac.tuxracer",
    .shot_dir      = SCREENSHOT_DIR,
    .content       = &CONTENT,
    .stats_restart = stats_restart,
};

// Once a second: frame rate, the phase split, and what the renderer actually
// put on the screen this frame.
static void frame_stats(void) {
    static int64_t s_window_us;
    static int     s_frames;
    static int64_t s_last_us;

    int64_t const now = esp_timer_get_time();
    if (s_last_us != 0) s_window_us += now - s_last_us;
    s_last_us = now;
    s_frames++;

    // The present is the one phase on_render cannot wrap in a begin/end pair
    // -- it happens after on_render returns -- so it reports the previous
    // frame's. Over a reporting period that is the same number, and without
    // it the blit and the vsync wait hide in the residual.
    int64_t blit_us = 0, vsync_us = 0;
    se_present_stats(&blit_us, &vsync_us);
    prof_add(PROF_BLIT, blit_us);
    prof_add(PROF_VSYNC, vsync_us);
    prof_frame();

    if (s_window_us < 1000000) return;

    float const fps      = (float)s_frames * 1000000.0f / (float)s_window_us;
    float const frame_ms = (float)s_window_us / 1000.0f / (float)s_frames;
    devtest_period(fps, frame_ms);

    char split[192];
    prof_flush(split, sizeof(split), frame_ms);

    game_t const* const g = game_current();
    if (g->active) {
        ESP_LOGI(TAG, "%s | %s t=%.1f  %d flat + %d textured, %d dropped", split, s_content,
                 showtime_now() - s_content_t0, g->render.n_tri, g->render.n_ttri, g->render.n_drop);
    } else {
        ESP_LOGI(TAG, "%s | %s t=%.1f", split, s_content, showtime_now() - s_content_t0);
    }

    s_window_us = 0;
    s_frames    = 0;
}

// ------------------------------------------------------------------
// Startup
// ------------------------------------------------------------------
static void on_init(void* user) {
    (void)user;

    // Settings before anything that reads them. Key bindings are the
    // engine's own persisted set; the mixer gates and volumes are ours.
    settings_init();
    settings_apply_audio();

    input_init();
    sfx_init();       // the .raw sample tables and the sound-event map
    music_init();     // the screen -> track table from audio.dat
    records_load();   // best times, for the course list
    game_init();
    screens_init();

    app_state = APP_STATE_TITLE;
    set_content("title", false);
    ESP_LOGI(TAG, "Tux Racer on Tanmatsu, title screen ready");

    // Last, so nothing the tests do can be undone by the game's own startup.
    devtest_start(&TEST);
}

// Leaving the app: the setting the player changed half a second ago is still
// worth having, and se_run() gets here before the display and audio go down.
static void on_shutdown(void* user) {
    (void)user;
    settings_flush();
}

static void on_input(bsp_input_event_t const* ev, void* user) {
    (void)user;
    input_handle_event(ev);
}

// ------------------------------------------------------------------
// One frame of logic
// ------------------------------------------------------------------
static void handle_pause_key(void) {
    if (!input_consume_pause()) return;

    // Outside a race the pause key does nothing, on purpose: every other
    // screen already has an obvious way out, and a stray press should not
    // look like a broken key.
    if (app_state == APP_STATE_RACING) {
        game_set_paused(true);
        app_state = APP_STATE_PAUSED;
    } else if (app_state == APP_STATE_PAUSED) {
        game_set_paused(false);
        app_state = APP_STATE_RACING;
    }
}

static void on_update(float dt, void* user) {
    (void)user;
    (void)dt;   // the frame's length comes from the show clock, not the engine's

    showtime_frame();
    devtest_update();

    // The frame's length as the show sees it. Taken from the show clock rather
    // than from the engine, which is what makes a race and a screenshot of
    // that race advance by the same amount; the clamp is what keeps a stall
    // from becoming one enormous physics step.
    double const now = showtime_now();
    double const raw = (s_show_last > 0.0) ? (now - s_show_last) : 0.0;
    s_show_last = now;

    bool const jumped = (raw < 0.0) || (raw > (double)SEEK_JUMP_SECONDS);

    // Photographed this frame? A gap too big to be a frame is one answer,
    // but not the only one: while a shot test runs, every frame is one,
    // including the frames whose instants happen to sit a tenth of a second
    // apart. Those are the ones a gap test gets wrong -- 100 ms in a single
    // integrator call is not the same race as 10 steps of 10 ms -- and the
    // difference would show up as a different picture at the same instant.
    bool const seeking = s_content_race && (jumped || devtest_shot_mode());

    double frame_dt = raw;
    if (frame_dt < 0.0) frame_dt = 0.0;
    if (frame_dt > (double)MAX_FRAME_SECONDS) frame_dt = (double)MAX_FRAME_SECONDS;
    s_dt = (float)frame_dt;

    // First, so the edges latched this frame are read with the keys as they
    // are meant: Esc and Backspace steer during a race and cancel in a menu.
    switch (app_state) {
        case APP_STATE_RACING: input_set_mode(INPUT_MODE_RACING); break;
        case APP_STATE_PAUSED: input_set_mode(INPUT_MODE_PAUSED); break;
        default:               input_set_mode(INPUT_MODE_TITLE); break;
    }

    handle_pause_key();

    // Held cursor keys repeat here, before the menus read their edges. The
    // BSP does not repeat a key for this target, so without this a course
    // list needs one press per hill.
    input_menu_repeat();

    // Menus before the race: a menu can end a pause or start a race, and
    // the result of that should be visible in this same frame.
    screens_update();

    // Seconds of race time this frame is supposed to be showing. In a shot
    // test this is exactly the instant the kit asked for.
    float const race_t = (float)(now - s_content_t0);

    if (app_state == APP_STATE_RACING) {
        if (seeking) {
            // Put the hill at race_t with nobody at the wheel, so the same
            // instant is the same picture every run.
            game_seek(race_t);
            // Already smoothed by the seek itself. Non-zero here and
            // render_frame() would filter the camera a second time, by an
            // amount that depends on the gap between shots.
            s_dt = 0.0f;
        } else if (game_update(s_dt)) {
            app_state = APP_STATE_RESULT;
        }
    } else if (app_state == APP_STATE_PAUSED && seeking) {
        // The hill behind the pause menu, at the instants the race would have
        // been at. A paused picture does not move on its own, so this is the
        // only way to see it further down the slope.
        game_seek(race_t);
        screens_invalidate();   // a different hill behind the panel is a new picture
    }

    // Persistence, batched: a setting lands in RAM the moment it is changed
    // and only reaches the flash once the player has stopped changing it. A
    // setting that survives to a state change is written there instead, so
    // whatever the player was looking at when they left the menu is what the
    // next menu -- or the next boot -- shows.
    static app_state_t s_prev_state;
    if (app_state != s_prev_state) {
        settings_flush();
        s_prev_state = app_state;
    }
    settings_flush_idle();

    // Last, so a menu that changed state this frame already gets the music
    // that state uses.
    music_for_state(app_state);

    // Whether this frame has to be drawn. A race always is. A menu is only
    // worth drawing when something changed it, or when the flip buffers have
    // not all caught up with the picture they are supposed to be showing.
    s_skip_frame = (app_state != APP_STATE_RACING) && screens_frame_can_skip();
}

// ------------------------------------------------------------------
// One frame of drawing
// ------------------------------------------------------------------
// What is behind the content. While a menu is open over a race the hill is
// still there, frozen, which is the point of pausing into a menu: you can
// see what a camera or lighting change did to the view you are about to go
// back to.
static void on_backdrop(pax_buf_t* fb, void* user) {
    (void)user;
    if (!fb) return;

    if (s_skip_frame) return;   // the buffer already shows this frame's backdrop

    if (app_state == APP_STATE_RACING) {
        // Nothing to do: the 3D pass paints every row of the panel itself,
        // gradient bands above the horizon and a fill below it, and at half
        // resolution the upscale overwrites the whole framebuffer. Filling a
        // panel of backdrop here was ~10 ms of work thrown straight away.
        if (!game_active()) {
            pax_background(fb, BACKDROP_ARGB);   // no hill to draw: stay clean
        }
        return;
    }

    if (game_active()) {
        game_draw_backdrop(fb);
    } else {
        // The PPA fills a whole panel of flat colour; the CPU only does it
        // when the PPA refused. That fill is the bulk of a menu frame, and a
        // menu frame is what a key press is waiting for.
        prof_begin(PROF_UI);
        if (!render_fill_backdrop(fb, BACKDROP_ARGB)) {
            pax_background(fb, BACKDROP_ARGB);
        }
        prof_end(PROF_UI);
    }
}

static void on_render(pax_buf_t* fb, void* user) {
    (void)user;
    if (!fb) return;

    if (app_state == APP_STATE_RACING) {
        game_draw(fb, s_dt);
        hud_draw(fb, game_current());
    } else if (s_skip_frame) {
        // Nothing to draw: see on_update. The picture is already in this
        // buffer, left there by the frame three frames back.
        (void)0;
    } else {
        prof_begin(PROF_UI);
        screens_draw(fb);
        prof_end(PROF_UI);
    }

    // What the renderer spent on the frame, for the kit's shot statistics. A
    // menu frame has no 3D work of its own, but on_backdrop may have drawn the
    // frozen hill behind it, and render_frame() timed that.
    game_t const* const g       = game_current();
    int64_t const       rast_us = g->active ? (int64_t)(g->render.ms_draw * 1000.0f) : 0;
    devtest_after_render(fb, rast_us);

    frame_stats();

    // Every frame, drawn or skipped: publishes the picture as "already on the
    // display" and runs the rotation count that makes a skip legal.
    screens_frame_done();
}

// ------------------------------------------------------------------
// Entry point (crt0.c calls app_main)
// ------------------------------------------------------------------
void app_main(void) {
    static se_app_config_t const cfg = {
        // F1 is the way out of the game and back to the launcher. Every
        // in-game screen has its own way back, so the engine keeping F1
        // costs the game nothing.
        .f1_exits      = true,
        .backdrop_argb = BACKDROP_ARGB,
    };
    static se_app_callbacks_t const cb = {
        .on_init     = on_init,
        .on_input    = on_input,
        .on_update   = on_update,
        .on_backdrop = on_backdrop,
        .on_render   = on_render,
        .on_shutdown = on_shutdown,
    };
    se_run(&cfg, &cb, NULL);   // no user context: every module keeps its own state
}
