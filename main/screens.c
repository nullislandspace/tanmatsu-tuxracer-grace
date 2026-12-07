// =====================================================================
//  Tux Racer  --  every screen that is not a race (see screens.h)
// ---------------------------------------------------------------------
//  Seven menus and one scrolling credits screen, all on the engine's
//  se_ui list menu. The rows are rebuilt from the live settings every
//  frame -- a checked box *is* settings_mirror(), a value *is* the stored
//  volume -- so a menu can never disagree with the setting it edits. The
//  cursor lives here, one per state, so leaving a menu and coming back
//  does not forget where you were.
//
//  Menu input arrives as input.c's latched edges (the engine's nav keys,
//  Enter/Space, Esc, Backspace). Left/Right is the interesting case:
//  se_menu_input() only reports DECREMENT/INCREMENT for RANGE rows, so the
//  discrete cycles (lighting, camera) are read from the raw horizontal
//  edge here and applied to whichever row the cursor is on.
//
//  What a menu cannot show is a result. The finish time is a number the
//  player came for, so the result screen draws it itself, above the panel,
//  in the same vector font the menu rows use.
// =====================================================================

#include "screens.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#include "bsp/input.h"    // scancodes, for naming a bound key
#include "pax_gfx.h"
#include "se_config.h"    // SE_UI_COL_* for the text drawn outside a menu
#include "se_direct565.h" // direct_565_dim_rect for the credits panel
#include "se_text.h"      // rendertext_draw / rendertext_size
#include "se_ui.h"

#include "app.h"
#include "course.h"
#include "game.h"
#include "input.h"
#include "music.h"
#include "records.h"
#include "render.h"       // RENDER_CAM_*
#include "settings.h"

static char const TAG[] = "tux_screens";

// The longest menu is the course list (one row per hill, plus the options
// row). The value column is short by design: "0:42.10", "Behind", "no time".
#define ROW_MAX           16
#define VALUE_MAX         32

// Rows of the course list shown at once. 7 keeps the panel tall enough to
// read from across a room and short enough that the hill still shows above
// it; the engine scrolls the window and marks off-screen rows with a caret.
#define COURSE_VISIBLE_ROWS 7

// The result menu's panel height, named because the headline above the panel
// has to know where the panel starts.
#define RESULT_PANEL_H 0.56f

// A menu is built, fed and drawn inside one frame, so one scratch row table
// serves every state and every label/value pointer stays valid until the
// next frame rebuilds it.
static se_menu_row_t s_rows[ROW_MAX];
static char          s_value[ROW_MAX][VALUE_MAX];
static se_menu_def_t s_def;
static int           s_row_count;

// The frame's live menu (def + cursor). The cursor itself is kept per
// state, so a menu remembers its position across visits.
static se_menu_t s_menu;
static int       s_cursor[APP_STATE_COUNT];

// The state the screens last saw. A change is what resets the cursor and
// runs the entry side effects (the credits restart their scroll, the course
// list jumps to the stored course).
static app_state_t s_shown = APP_STATE_COUNT;

// The hill the menus are pointing at. Persisted when a race starts, so the
// next run of the game opens on the hill you last raced.
static int s_course = 0;

// Where the settings hub (and the menus it opens) should hand control back
// to: the title, or a paused race.
static app_state_t s_back = APP_STATE_TITLE;

// Credits scroll position, in pixels of the first line's baseline; it runs
// down toward the bottom of the screen, restarts when it has gone past.
static float s_credit_y;

// ------------------------------------------------------------------
// Small shared helpers
// ------------------------------------------------------------------
static char const* cam_name(int mode) {
    switch (mode) {
        case RENDER_CAM_BEHIND: return "Behind";
        case RENDER_CAM_FOLLOW: return "Follow";
        case RENDER_CAM_ABOVE:  return "Above";
        default:                return "Behind";
    }
}

// Cycle an option index past either end, which is what "Lighting" and
// "Camera" do: they are lists you walk around, not sliders.
static int wrap_idx(int v, int count) {
    if (count <= 0) return 0;
    while (v < 0) v += count;
    while (v >= count) v -= count;
    return v;
}

// The value-column buffer for a row. snprintf'd into because the engine
// takes a char const* and the text is computed from an int or a float.
static char* slot(int row) {
    if (row < 0 || row >= ROW_MAX) return s_value[0];
    return s_value[row];
}

static int course_count(void) {
    int const n = course_index_count();
    return n > ROW_MAX - 1 ? ROW_MAX - 1 : n;
}

static void clamp_course(void) {
    int const n = course_count();
    if (n <= 0) { s_course = 0; return; }
    if (s_course < 0) s_course = 0;
    if (s_course >= n) s_course = n - 1;
}

// ------------------------------------------------------------------
// The key name shown in the Controls menu's value column
// ------------------------------------------------------------------
// The engine's capture modal hands back a BSP scancode; this turns it into
// something readable on one line. Letters and digits come out of the
// scancode runs (the keyboard layout order is contiguous for them), the
// rest by name, and anything unrecognised as its hex code -- which is at
// least stable enough to tell two bindings apart.
static char const* key_name(uint16_t sc, char* buf, size_t n) {
    static char const ROW1[]  = "QWERTYUIOP";   // 0x10..0x19
    static char const HOME[]  = "ASDFGHJKL";    // 0x1E..0x26
    static char const LOW[]   = "ZXCVBNM";      // 0x2C..0x32
    static char const NUMPAD[] = "789-456+123.0";  // 0x47..0x53

    if (sc >= 0x10 && sc <= 0x19) { snprintf(buf, n, "%c", ROW1[sc - 0x10]); return buf; }
    if (sc >= 0x1E && sc <= 0x26) { snprintf(buf, n, "%c", HOME[sc - 0x1E]); return buf; }
    if (sc >= 0x2C && sc <= 0x32) { snprintf(buf, n, "%c", LOW[sc - 0x2C]); return buf; }
    if (sc >= 0x02 && sc <= 0x0A) { snprintf(buf, n, "%c", '1' + (sc - 0x02)); return buf; }
    if (sc == 0x0B) { snprintf(buf, n, "0"); return buf; }
    if (sc >= 0x47 && sc <= 0x53) { snprintf(buf, n, "Num %c", NUMPAD[sc - 0x47]); return buf; }
    if (sc >= BSP_INPUT_SCANCODE_F1 && sc <= BSP_INPUT_SCANCODE_F10) {
        snprintf(buf, n, "F%d", (int)(sc - BSP_INPUT_SCANCODE_F1) + 1);
        return buf;
    }

    switch (sc) {
        case BSP_INPUT_SCANCODE_ESC:         return "Esc";
        case BSP_INPUT_SCANCODE_BACKSPACE:   return "Bksp";
        case BSP_INPUT_SCANCODE_TAB:         return "Tab";
        case BSP_INPUT_SCANCODE_ENTER:       return "Enter";
        case BSP_INPUT_SCANCODE_LEFTCTRL:    return "L-Ctrl";
        case BSP_INPUT_SCANCODE_LEFTSHIFT:   return "L-Shft";
        case BSP_INPUT_SCANCODE_RIGHTSHIFT:  return "R-Shft";
        case BSP_INPUT_SCANCODE_BACKSLASH:   return "\\";
        case BSP_INPUT_SCANCODE_LEFTALT:     return "Alt";
        case BSP_INPUT_SCANCODE_SPACE:       return "Space";
        case BSP_INPUT_SCANCODE_CAPSLOCK:    return "Caps";
        case BSP_INPUT_SCANCODE_MINUS:       return "-";
        case BSP_INPUT_SCANCODE_EQUAL:       return "=";
        case BSP_INPUT_SCANCODE_LEFTBRACE:   return "[";
        case BSP_INPUT_SCANCODE_RIGHTBRACE:  return "]";
        case BSP_INPUT_SCANCODE_SEMICOLON:   return ";";
        case BSP_INPUT_SCANCODE_APOSTROPHE:  return "'";
        case BSP_INPUT_SCANCODE_GRAVE:       return "`";
        case BSP_INPUT_SCANCODE_COMMA:       return ",";
        case BSP_INPUT_SCANCODE_DOT:         return ".";
        case BSP_INPUT_SCANCODE_SLASH:       return "/";
        case BSP_INPUT_SCANCODE_FN:          return "Fn";
        case BSP_INPUT_SCANCODE_NUMLOCK:     return "NumLk";
        case BSP_INPUT_SCANCODE_SCROLLLOCK:  return "ScrLk";
        case BSP_INPUT_SCANCODE_F11:         return "F11";
        case BSP_INPUT_SCANCODE_F12:         return "F12";
        default: break;
    }

    // The grey block arrives escaped (0xE0xx). The arrows and page keys are
    // named after what they are on the keyboard, because "0xE04D" is not
    // something a player can compare against the key they just pressed.
    if ((sc & 0xE000u) == 0xE000u) {
        switch (sc & 0xFFu) {
            case 0x47: return "Home";
            case 0x48: return "Up";
            case 0x49: return "PgUp";
            case 0x4B: return "Left";
            case 0x4D: return "Right";
            case 0x4F: return "End";
            case 0x50: return "Down";
            case 0x51: return "PgDn";
            case 0x1C: return "NumEnter";
            case 0x1D: return "R-Ctrl";
            case 0x38: return "R-Alt";
            case 0x30: return "VolUp";
            case 0x2E: return "VolDn";
            default: break;
        }
    }

    snprintf(buf, n, "0x%02X", (unsigned)sc);
    return buf;
}

// se_ui value drawer for a keybind row: the bound key, as text. The
// scancode rides in the row's `ctx` as the pointer value, which is how the
// engine expects a small scalar to be carried.
static void draw_key_value(pax_buf_t* fb, float x, float y, float h,
                           pax_col_t col, void* ctx) {
    char buf[16];
    uint16_t const sc = (uint16_t)(uintptr_t)ctx;
    rendertext_draw(fb, col, NULL, h, x, y, key_name(sc, buf, sizeof(buf)));
}

// ------------------------------------------------------------------
// Menu construction, one builder per state
// ------------------------------------------------------------------
static se_menu_def_t const* build_title(void) {
    s_row_count = 3;
    s_rows[0] = (se_menu_row_t){ .label = "Race",    .kind = SE_MENU_VAL_NONE };
    s_rows[1] = (se_menu_row_t){ .label = "Options", .kind = SE_MENU_VAL_NONE };
    s_rows[2] = (se_menu_row_t){ .label = "Credits", .kind = SE_MENU_VAL_NONE };

    s_def = (se_menu_def_t){
        .title     = "Tux Racer",
        .subtitle  = "Slide a hill as fast as you can, eating herring on the way",
        .rows      = s_rows,
        .row_count = s_row_count,
        .hint      = "up/down choose   Enter select   F1 quits",
        .title_h   = 56.0f,
        .row_h     = 48.0f,
        .value_dx  = 300.0f,
        .panel_w   = 0.74f,
        .panel_h   = 0.62f,
    };
    return &s_def;
}

static se_menu_def_t const* build_course_select(void) {
    int const n = course_count();
    for (int i = 0; i < n; i++) {
        course_info_t const* info = course_index_get(i);
        uint32_t const best = records_best_time_cs(i);
        char* val = slot(i);
        if (best) game_format_time_cs(val, VALUE_MAX, best);
        else snprintf(val, VALUE_MAX, "no time");
        s_rows[i] = (se_menu_row_t){
            .label = info ? info->name : "?",
            .kind  = SE_MENU_VAL_TEXT,
            .value = val,
        };
    }
    s_rows[n] = (se_menu_row_t){ .label = "Race options...", .kind = SE_MENU_VAL_NONE };
    s_row_count = n + 1;

    s_def = (se_menu_def_t){
        .title        = "Choose a hill",
        .subtitle     = NULL,
        .rows         = s_rows,
        .row_count    = s_row_count,
        .hint         = "up/down hill   Enter race   Enter on options for lighting and camera",
        .title_h      = 36.0f,
        .row_h        = 40.0f,
        .value_dx     = 420.0f,
        .panel_w      = 0.90f,
        .panel_h      = 0.84f,
        .visible_rows = COURSE_VISIBLE_ROWS,
    };
    return &s_def;
}

// The original's own options: lighting preset, camera mode, mirrored hill,
// wind. The last row's label depends on whether a race is already open
// (paused behind this menu): then it restarts that race with the options
// as they now are.
static se_menu_def_t const* build_race_options(void) {
    int const light_count = course_lighting_count();
    int const light = wrap_idx(settings_lighting_index(), light_count);
    snprintf(slot(0), VALUE_MAX, "%s", light_count ? course_lighting_name(light) : "-");
    snprintf(slot(1), VALUE_MAX, "%s", cam_name(settings_cam_mode()));

    bool const live = game_active();

    s_row_count = 5;
    s_rows[0] = (se_menu_row_t){ .label = "Lighting", .kind = SE_MENU_VAL_TEXT, .value = slot(0) };
    s_rows[1] = (se_menu_row_t){ .label = "Camera",   .kind = SE_MENU_VAL_TEXT, .value = slot(1) };
    s_rows[2] = (se_menu_row_t){ .label = "Mirror hill", .kind = SE_MENU_VAL_CHECK, .checked = settings_mirror() };
    s_rows[3] = (se_menu_row_t){ .label = "Windy",       .kind = SE_MENU_VAL_CHECK, .checked = settings_windy() };
    s_rows[4] = (se_menu_row_t){ .label = live ? "Restart race" : "Start race", .kind = SE_MENU_VAL_NONE };

    s_def = (se_menu_def_t){
        .title     = live ? game_course_name() : "Race options",
        .subtitle  = "Mirroring and wind build the hill, so they apply when a race starts",
        .rows      = s_rows,
        .row_count = s_row_count,
        .hint      = "left/right change   Enter choose",
        .title_h   = 36.0f,
        .row_h     = 46.0f,
        .value_dx  = 340.0f,
        .panel_w   = 0.74f,
        .panel_h   = 0.62f,
    };
    return &s_def;
}

static se_menu_def_t const* build_settings(void) {
    s_row_count = 4;
    s_rows[0] = (se_menu_row_t){ .label = "Race options...",  .kind = SE_MENU_VAL_NONE };
    s_rows[1] = (se_menu_row_t){ .label = "Half resolution",  .kind = SE_MENU_VAL_CHECK, .checked = settings_half_res() };
    s_rows[2] = (se_menu_row_t){ .label = "Audio settings...", .kind = SE_MENU_VAL_NONE };
    s_rows[3] = (se_menu_row_t){ .label = "Controls...",      .kind = SE_MENU_VAL_NONE };

    s_def = (se_menu_def_t){
        .title     = "Options",
        .subtitle  = "Half resolution draws the hill at quarter size and scales it up",
        .rows      = s_rows,
        .row_count = s_row_count,
        .hint      = "up/down choose   Enter open   Esc back",
        .title_h   = 40.0f,
        .row_h     = 50.0f,
        .value_dx  = 360.0f,
        .panel_w   = 0.74f,
        .panel_h   = 0.58f,
    };
    return &s_def;
}

// Every switch the engine's mixer actually has: one gate per group, one
// volume per group, and the music slot. Changing any of them calls
// settings_apply_audio(), which is the only place the mixer is told.
static se_menu_def_t const* build_audio_settings(void) {
    snprintf(slot(5), VALUE_MAX, "%s", music_track()[0] ? music_track() : "silent");

    s_row_count = 6;
    s_rows[0] = (se_menu_row_t){ .label = "Music",         .kind = SE_MENU_VAL_CHECK, .checked = settings_music_on() };
    s_rows[1] = (se_menu_row_t){ .label = "Music volume",  .kind = SE_MENU_VAL_RANGE, .range_pct = settings_music_volume() };
    s_rows[2] = (se_menu_row_t){ .label = "Sound effects", .kind = SE_MENU_VAL_CHECK, .checked = settings_sfx_on() };
    s_rows[3] = (se_menu_row_t){ .label = "Sound volume",  .kind = SE_MENU_VAL_RANGE, .range_pct = settings_sfx_volume() };
    s_rows[4] = (se_menu_row_t){ .label = "Surface hum",   .kind = SE_MENU_VAL_CHECK, .checked = settings_hum_on() };
    s_rows[5] = (se_menu_row_t){ .label = "Track",         .kind = SE_MENU_VAL_TEXT,  .value = slot(5) };

    s_def = (se_menu_def_t){
        .title     = "Audio",
        .subtitle  = "Music, the sampled effects, and the sound of the surface under Tux",
        .rows      = s_rows,
        .row_count = s_row_count,
        .hint      = "left/right volume   Enter toggle   Esc back",
        .title_h   = 36.0f,
        .row_h     = 46.0f,
        .value_dx  = 340.0f,
        .panel_w   = 0.76f,
        .panel_h   = 0.68f,
    };
    return &s_def;
}

static se_menu_def_t const* build_controls(void) {
    int const n = CONTROL_KEY_COUNT;
    for (int i = 0; i < n; i++) {
        s_rows[i] = (se_menu_row_t){
            .label      = input_control_label(i),
            .kind       = SE_MENU_VAL_CUSTOM,
            .draw_value = draw_key_value,
            // The scancode rides as the pointer value; the drawer unpacks it.
            .ctx        = (void*)(uintptr_t)input_control_scancode(i),
        };
    }
    s_rows[n] = (se_menu_row_t){ .label = "Reset to defaults", .kind = SE_MENU_VAL_NONE };
    s_row_count = n + 1;

    s_def = (se_menu_def_t){
        .title     = "Controls",
        .subtitle  = "Left and Right default to Esc and Backspace, the racing layout",
        .rows      = s_rows,
        .row_count = s_row_count,
        .hint      = "Enter rebind the key   then press the new key   Esc back",
        .title_h   = 36.0f,
        .row_h     = 42.0f,
        .value_dx  = 320.0f,
        .panel_w   = 0.72f,
        .panel_h   = 0.78f,
    };
    return &s_def;
}

// The pause menu. Lighting and camera are editable here because they show
// up immediately: the hill behind the panel is the frozen race, and the
// options go straight into the open renderer.
static se_menu_def_t const* build_paused(void) {
    int const light_count = course_lighting_count();
    int const light = wrap_idx(settings_lighting_index(), light_count);
    snprintf(slot(0), VALUE_MAX, "%s", light_count ? course_lighting_name(light) : "-");
    snprintf(slot(1), VALUE_MAX, "%s", cam_name(settings_cam_mode()));
    game_format_time(slot(2), VALUE_MAX, game_current()->time);

    s_row_count = 6;
    s_rows[0] = (se_menu_row_t){ .label = "Resume",         .kind = SE_MENU_VAL_NONE };
    s_rows[1] = (se_menu_row_t){ .label = "Restart race",   .kind = SE_MENU_VAL_NONE };
    s_rows[2] = (se_menu_row_t){ .label = "Lighting",       .kind = SE_MENU_VAL_TEXT, .value = slot(0) };
    s_rows[3] = (se_menu_row_t){ .label = "Camera",         .kind = SE_MENU_VAL_TEXT, .value = slot(1) };
    s_rows[4] = (se_menu_row_t){ .label = "Options...",     .kind = SE_MENU_VAL_NONE };
    s_rows[5] = (se_menu_row_t){ .label = "Quit race",      .kind = SE_MENU_VAL_NONE };

    s_def = (se_menu_def_t){
        .title     = "Paused",
        .subtitle  = slot(2),
        .rows      = s_rows,
        .row_count = s_row_count,
        .hint      = "left/right change   Enter choose   Esc resume",
        .title_h   = 40.0f,
        .row_h     = 44.0f,
        .value_dx  = 320.0f,
        .panel_w   = 0.70f,
        .panel_h   = 0.76f,
    };
    return &s_def;
}

static se_menu_def_t const* build_result(void) {
    game_t const* g = game_current();
    uint32_t const best = records_best_time_cs(g->course_index);
    char* head = slot(0);
    char* line = slot(1);
    if (g->aborted) snprintf(head, VALUE_MAX, "Race aborted");
    else game_format_time_cs(head, VALUE_MAX, g->result_time_cs);
    // Both halves are bounded so the line always fits the value column: a
    // herring count is a handful at most, and a time is "mm:ss.cc".
    int herrings = g->result_herrings;
    if (herrings < 0)   herrings = 0;
    if (herrings > 999) herrings = 999;
    char best_text[VALUE_MAX];
    if (best) game_format_time_cs(best_text, VALUE_MAX, best);
    else snprintf(best_text, VALUE_MAX, "none");
    snprintf(line, VALUE_MAX, "%d herring   best %.10s", herrings, best_text);

    s_row_count = 3;
    s_rows[0] = (se_menu_row_t){ .label = "Race again",     .kind = SE_MENU_VAL_NONE };
    s_rows[1] = (se_menu_row_t){ .label = "Choose another hill", .kind = SE_MENU_VAL_NONE };
    s_rows[2] = (se_menu_row_t){ .label = "Title screen",   .kind = SE_MENU_VAL_NONE };

    s_def = (se_menu_def_t){
        .title     = game_course_name(),
        .subtitle  = line,
        .rows      = s_rows,
        .row_count = s_row_count,
        .hint      = g->new_record ? "New best time for this hill!" : "up/down choose   Enter select",
        .title_h   = 36.0f,
        .row_h     = 46.0f,
        .value_dx  = 320.0f,
        .panel_w   = 0.72f,
        .panel_h   = RESULT_PANEL_H,
    };
    return &s_def;
}

static se_menu_def_t const* build_menu(app_state_t state) {
    switch (state) {
        case APP_STATE_TITLE:         return build_title();
        case APP_STATE_COURSE_SELECT: return build_course_select();
        case APP_STATE_RACE_OPTIONS:  return build_race_options();
        case APP_STATE_SETTINGS:      return build_settings();
        case APP_STATE_AUDIO_SETTINGS: return build_audio_settings();
        case APP_STATE_CONTROLS:      return build_controls();
        case APP_STATE_PAUSED:        return build_paused();
        case APP_STATE_RESULT:        return build_result();
        default:                      return build_title();
    }
}

// ------------------------------------------------------------------
// One frame's worth of menu
// ------------------------------------------------------------------
// The definition is rebuilt before the menu is *fed* and again before it is
// drawn, because handling this frame's input can change which state is
// showing -- and the frame must show the menu of the state it ends in, not
// the one it started in. Rebuilding is a handful of snprintf calls, so
// doing it twice is cheaper than reasoning about which rows are stale.
static void prepare_menu(app_state_t state) {
    s_menu.def = build_menu(state);

    int       c = s_cursor[state];
    int const n = s_menu.def ? s_menu.def->row_count : 0;
    if (c < 0) c = 0;
    if (n > 0 && c >= n) c = n - 1;
    s_cursor[state] = c;
    s_menu.cursor   = c;
}

// What this frame's input did to the menu. `horiz` is the raw left/right
// edge: se_menu_input() only answers for RANGE rows, so the discrete
// options (a lighting preset, a camera mode) are read from here instead.
typedef struct {
    se_menu_result_t result;
    int              horiz;
    int              cursor;
} menu_nav_t;

static menu_nav_t pump_menu(app_state_t state) {
    menu_nav_t nav = { SE_MENU_RESULT_NONE, 0, 0 };

    prepare_menu(state);

    int const nav_step = input_consume_menu_nav();
    if (nav_step > 0)      se_menu_input(&s_menu, SE_MENU_ACT_UP);
    else if (nav_step < 0) se_menu_input(&s_menu, SE_MENU_ACT_DOWN);

    nav.horiz = input_consume_menu_horiz();
    if (nav.horiz < 0) {
        if (se_menu_input(&s_menu, SE_MENU_ACT_LEFT) == SE_MENU_RESULT_DECREMENT) {
            nav.result = SE_MENU_RESULT_DECREMENT;
        }
    } else if (nav.horiz > 0) {
        if (se_menu_input(&s_menu, SE_MENU_ACT_RIGHT) == SE_MENU_RESULT_INCREMENT) {
            nav.result = SE_MENU_RESULT_INCREMENT;
        }
    }

    if (input_consume_confirm()) {
        nav.result = se_menu_input(&s_menu, SE_MENU_ACT_ACTIVATE);
    }
    if (input_consume_cancel() || input_consume_backspace()) {
        // Back wins over a change made in the same frame: nothing was asked
        // for but leaving.
        nav.result = se_menu_input(&s_menu, SE_MENU_ACT_BACK);
    }

    s_cursor[state] = s_menu.cursor;
    nav.cursor      = s_menu.cursor;
    return nav;
}

// ------------------------------------------------------------------
// Actions shared by the menus that edit the same settings
// ------------------------------------------------------------------
static void cycle_lighting(int dir) {
    int const count = course_lighting_count();
    if (count <= 0 || dir == 0) return;
    settings_set_lighting_index(wrap_idx(settings_lighting_index() + dir, count));
    game_apply_options();
}

static void cycle_camera(int dir) {
    if (dir == 0) return;
    settings_set_cam_mode(wrap_idx(settings_cam_mode() + dir, RENDER_CAM_MODE_COUNT));
    game_apply_options();
}

// Left/right on the two option rows. Used by both the race options menu and
// the pause menu, which is the point: the same two rows, the same keys.
static void handle_option_rows(menu_nav_t const nav) {
    if (nav.result != SE_MENU_RESULT_NONE || nav.horiz == 0) return;
    if (nav.cursor == 0)      cycle_lighting(nav.horiz);
    else if (nav.cursor == 1) cycle_camera(nav.horiz);
}

static void resume_race(void) {
    game_set_paused(false);
    app_state = APP_STATE_RACING;
}

// Start a race on the hill the course list is pointing at.
static void race_selected_course(void) {
    clamp_course();
    if (game_start(s_course, true)) {
        app_state = APP_STATE_RACING;
    } else {
        ESP_LOGW(TAG, "hill %d could not be opened, staying on the list", s_course);
    }
}

// ------------------------------------------------------------------
// What each menu does with an activated / changed row
// ------------------------------------------------------------------
static void handle_title(menu_nav_t const nav) {
    if (nav.result != SE_MENU_RESULT_ACTIVATED) return;   // the title has nowhere to go back to
    switch (nav.cursor) {
        case 0: app_state = APP_STATE_COURSE_SELECT; break;
        case 1: s_back = APP_STATE_TITLE;   app_state = APP_STATE_SETTINGS; break;
        case 2: app_state = APP_STATE_CREDITS; break;
        default: break;
    }
}

// The course list has no values to edit: its rows *are* the races, so the
// cursor is the selection and Enter is the race. The last row dips into the
// options so a hill can be mirrored or lit before you run it.
static void handle_course_select(menu_nav_t const nav) {
    int const n = course_count();
    if (nav.cursor < n) s_course = nav.cursor;

    if (nav.result == SE_MENU_RESULT_BACK) { app_state = APP_STATE_TITLE; return; }
    if (nav.result != SE_MENU_RESULT_ACTIVATED) return;

    if (nav.cursor >= n) {
        s_back = APP_STATE_COURSE_SELECT;
        app_state = APP_STATE_RACE_OPTIONS;
        return;
    }
    s_course = nav.cursor;
    race_selected_course();
}

static void handle_race_options(menu_nav_t const nav) {
    if (nav.result == SE_MENU_RESULT_BACK) { app_state = s_back; return; }

    handle_option_rows(nav);
    if (nav.result != SE_MENU_RESULT_ACTIVATED) return;

    switch (nav.cursor) {
        case 2: settings_set_mirror(!settings_mirror()); break;
        case 3: settings_set_windy(!settings_windy()); break;
        case 4:
            if (game_active()) {
                // A paused race is open behind this menu. game_start() keeps
                // the loaded hill when the options allow it and rebuilds it
                // when mirroring changed, which is exactly the difference
                // between these two kinds of option.
                if (game_start(game_course_index(), true)) app_state = APP_STATE_RACING;
            } else {
                race_selected_course();
            }
            break;
        default: break;
    }
}

static void handle_settings(menu_nav_t const nav) {
    if (nav.result == SE_MENU_RESULT_BACK) { app_state = s_back; return; }
    if (nav.result != SE_MENU_RESULT_ACTIVATED) return;

    switch (nav.cursor) {
        case 0: s_back = APP_STATE_SETTINGS; app_state = APP_STATE_RACE_OPTIONS; break;
        case 1:
            settings_set_half_res(!settings_half_res());
            game_apply_options();   // no-op unless a race is open behind the panel
            break;
        case 2: s_back = APP_STATE_SETTINGS; app_state = APP_STATE_AUDIO_SETTINGS; break;
        case 3: s_back = APP_STATE_SETTINGS; app_state = APP_STATE_CONTROLS; break;
        default: break;
    }
}

// Volumes step by 5 so a slider is usable with a keyboard: 20 presses
// corner to corner, one per click.
#define AUDIO_VOLUME_STEP 5

static void handle_audio_settings(menu_nav_t const nav) {
    if (nav.result == SE_MENU_RESULT_BACK) { app_state = s_back; return; }

    if (nav.result == SE_MENU_RESULT_DECREMENT || nav.result == SE_MENU_RESULT_INCREMENT) {
        int const dir = (nav.result == SE_MENU_RESULT_INCREMENT) ? +1 : -1;
        if (nav.cursor == 1) {
            int v = settings_music_volume() + dir * AUDIO_VOLUME_STEP;
            if (v < 0)   v = 0;
            if (v > 100) v = 100;
            settings_set_music_volume(v);
        } else if (nav.cursor == 3) {
            int v = settings_sfx_volume() + dir * AUDIO_VOLUME_STEP;
            if (v < 0)   v = 0;
            if (v > 100) v = 100;
            settings_set_sfx_volume(v);
        }
        return;
    }

    if (nav.result != SE_MENU_RESULT_ACTIVATED) return;
    switch (nav.cursor) {
        case 0: settings_set_music_on(!settings_music_on()); break;
        case 2: settings_set_sfx_on(!settings_sfx_on()); break;
        case 4: settings_set_hum_on(!settings_hum_on()); break;
        default: break;   // row 5 is the track name, nothing to activate
    }
}

static void handle_controls(menu_nav_t const nav) {
    if (nav.result == SE_MENU_RESULT_BACK) { app_state = s_back; return; }
    if (nav.result != SE_MENU_RESULT_ACTIVATED) return;

    if (nav.cursor == CONTROL_KEY_COUNT) {
        input_reset_controls();
        return;
    }
    if (nav.cursor < 0 || nav.cursor >= CONTROL_KEY_COUNT) return;

    // The engine's capture modal takes over the frame loop for the duration
    // of the rebind: it draws the frozen hill as its backdrop and waits for
    // one key. It only ever returns 0 when the app was asked to exit.
    char const* const label = input_control_label(nav.cursor);
    uint16_t const      sc  = se_ui_capture_key(label);
    if (sc) {
        input_set_control(nav.cursor, sc);
        ESP_LOGI(TAG, "%s bound to 0x%02X", label ? label : "?", (unsigned)sc);
    }
}

static void handle_paused(menu_nav_t const nav) {
    if (nav.result == SE_MENU_RESULT_BACK) { resume_race(); return; }

    handle_option_rows(nav);
    if (nav.result != SE_MENU_RESULT_ACTIVATED) return;

    switch (nav.cursor) {
        case 0: resume_race(); break;
        case 1:
            game_restart();
            app_state = APP_STATE_RACING;
            break;
        case 4:
            s_back = APP_STATE_PAUSED;
            app_state = APP_STATE_SETTINGS;
            break;
        case 5:
            game_abort();
            app_state = APP_STATE_RESULT;
            break;
        default: break;   // rows 2 and 3 are the option rows, handled above
    }
}

// The race is already torn down by the time this screen shows (the renderer
// stays open, only the simulation stopped), so leaving means closing it for
// real -- which is also what frees the hill's PSRAM for the next one.
static void handle_result(menu_nav_t const nav) {
    if (nav.result == SE_MENU_RESULT_BACK) {
        game_stop();
        app_state = APP_STATE_COURSE_SELECT;
        return;
    }
    if (nav.result != SE_MENU_RESULT_ACTIVATED) return;

    switch (nav.cursor) {
        case 0:
            if (game_start(game_course_index(), true)) app_state = APP_STATE_RACING;
            else { game_stop(); app_state = APP_STATE_COURSE_SELECT; }
            break;
        case 1:
            game_stop();
            app_state = APP_STATE_COURSE_SELECT;
            break;
        case 2:
            game_stop();
            app_state = APP_STATE_TITLE;
            break;
        default: break;
    }
}

// ------------------------------------------------------------------
// Credits
// ------------------------------------------------------------------
// The original's own list, verbatim, plus the port's. Sizes are the only
// thing that distinguishes a heading from a name, so the colour follows the
// size instead of being written out per line.
typedef struct {
    char const* text;
    float       h;
} credit_line_t;

static credit_line_t const CREDITS[] = {
    { "Tux Racer",                             40.0f },
    { "A Sunspire Studios Production",         18.0f },
    { "www.sunspirestudios.com",               18.0f },
    { "",                                      18.0f },
    { "Core Development Team",                 28.0f },
    { "(Alphabetical Order)",                  14.0f },
    { "Patrick \"Pog\" Gilhuly",               18.0f },
    { "Eric \"Monster\" Hall",                 18.0f },
    { "Rick Knowles",                          18.0f },
    { "Vincent Ma",                            18.0f },
    { "Jasmin Patry",                          18.0f },
    { "Mark Riddell",                          18.0f },
    { "",                                      18.0f },
    { "Music",                                 28.0f },
    { "Joseph Toscano",                        18.0f },
    { "",                                      18.0f },
    { "Thanks To:",                            28.0f },
    { "(In No Particular Order)",              14.0f },
    { "Larry Ewing",                           18.0f },
    { "Thatcher Ulrich",                       18.0f },
    { "Steve Baker",                           18.0f },
    { "Ingo Ruhnke",                           18.0f },
    { "James Barnard",                         18.0f },
    { "Alan Levy",                             18.0f },
    { "University of Waterloo Computer Graphics Lab", 18.0f },
    { "",                                      18.0f },
    { "Tux Racer is a trademark of Jasmin F. Patry", 14.0f },
    { "Tux Racer is copyright 1999, 2000, 2001 Jasmin F. Patry", 14.0f },
    { "",                                      18.0f },
    { "Tanmatsu port",                         28.0f },
    { "SynthEngine3D",                         28.0f },
    { "github.com/nullislandspace/synthengine3D", 14.0f },
    { "Source: sourceforge.net/projects/tuxracer", 14.0f },
    { "GPL-2.0-or-later",                      14.0f },
};

#define CREDIT_LINE_COUNT ((int)(sizeof(CREDITS) / sizeof(CREDITS[0])))
#define CREDIT_GAP        12.0f    // empty space between two lines
#define CREDIT_STEP       36.0f    // px moved per up/down press

// Where each line's text box starts, and the height of the whole list. The
// scroll is clamped to total - viewport, so the last line can always be
// brought up to the bottom edge and no amount of pressing reveals blanks.
static float s_credit_off[CREDIT_LINE_COUNT];
static float s_credit_total;

static pax_col_t credit_col(float h) {
    if (h >= 24.0f) return SE_UI_COL_TITLE;
    if (h <= 15.0f) return SE_UI_COL_SUB;
    return SE_UI_COL_NORMAL;
}

static void credits_layout(void) {
    float off  = 0.0f;
    for (int i = 0; i < CREDIT_LINE_COUNT; i++) {
        s_credit_off[i] = off;
        off += CREDITS[i].h + CREDIT_GAP;
    }
    s_credit_total = off - CREDIT_GAP;
}

static void credits_box(pax_buf_t* fb, float* top, float* bot, float* text_x) {
    float const fbw = pax_buf_get_widthf(fb);
    float const fbh = pax_buf_get_heightf(fb);
    int   const pw  = (int)(fbw * 0.78f);
    int   const ph  = (int)(fbh * 0.86f);
    int   const px  = (int)((fbw - (float)pw) * 0.5f);
    int   const py  = (int)((fbh - (float)ph) * 0.5f);

    direct_565_dim_rect((uint16_t*)pax_buf_get_pixels(fb), fb->reverse_endianness,
                        px, py, pw, ph);

    *top    = (float)py + SE_UI_TOP_PAD;
    *bot    = (float)py + (float)ph - SE_UI_FOOTER_PAD - 18.0f;
    *text_x = (float)px + SE_UI_TEXT_INSET;
}

static void handle_credits(void) {
    int const nav_step = input_consume_menu_nav();
    if (nav_step < 0) s_credit_y += CREDIT_STEP;
    else if (nav_step > 0) s_credit_y -= CREDIT_STEP;
    if (s_credit_y < 0.0f)      s_credit_y = 0.0f;
    // The lower end is clamped here, the upper one in screens_draw(): only
    // the draw knows how tall the viewport on this screen actually is.

    // Any of the three "leave" keys, because on a credits screen there is
    // nothing else to do and the player should not have to guess which one.
    (void)input_consume_menu_horiz();
    if (input_consume_confirm() || input_consume_cancel() || input_consume_backspace()) {
        app_state = APP_STATE_TITLE;
    }
}

// ------------------------------------------------------------------
// Public entry points
// ------------------------------------------------------------------
void screens_init(void) {
    credits_layout();
    s_course = settings_course_index();
    clamp_course();
    for (int i = 0; i < APP_STATE_COUNT; i++) s_cursor[i] = 0;
    s_shown = APP_STATE_COUNT;
    ESP_LOGI(TAG, "%d hills available, last raced %d", course_count(), s_course);
}

// Side effects that must happen once, when a screen is entered rather than
// on every frame it is showing.
static void on_entry(app_state_t state) {
    s_cursor[state] = 0;
    switch (state) {
        case APP_STATE_CREDITS:
            s_credit_y = 0.0f;
            break;
        case APP_STATE_COURSE_SELECT:
            // Jump straight to the hill you last raced, so a second run of
            // the same hill is two presses from the title.
            s_course = settings_course_index();
            clamp_course();
            s_cursor[state] = s_course;
            break;
        default:
            break;
    }
    s_shown = state;
}

// Go to a screen as if the player had walked the menus to it, for the test
// kit. Nothing here invents a state the menus could not reach: every name
// leaves the same app_state, the same "where do I go back to", and the same
// race behind it as the keypresses would have. screens_update() runs this
// screen's on_entry() on the next frame, so the cursor and the credits scroll
// start where they always start.
bool screens_show(char const* name) {
    if (!name || !name[0]) return false;

    // Screens with no race behind them: a race left open here would show
    // through the menu as a frozen hill, which is what a *pause* menu is for
    // and not what the title looks like.
    if (strcmp(name, "title") == 0) {
        game_stop();
        s_back = APP_STATE_TITLE;
        app_state = APP_STATE_TITLE;
        return true;
    }
    if (strcmp(name, "courses") == 0) {
        game_stop();
        s_back = APP_STATE_TITLE;
        app_state = APP_STATE_COURSE_SELECT;
        return true;
    }
    if (strcmp(name, "options") == 0) {
        game_stop();
        s_back = APP_STATE_COURSE_SELECT;   // where this menu is reached from
        app_state = APP_STATE_RACE_OPTIONS;
        return true;
    }
    if (strcmp(name, "settings") == 0) {
        game_stop();
        s_back = APP_STATE_TITLE;
        app_state = APP_STATE_SETTINGS;
        return true;
    }
    if (strcmp(name, "audio") == 0) {
        game_stop();
        s_back = APP_STATE_SETTINGS;
        app_state = APP_STATE_AUDIO_SETTINGS;
        return true;
    }
    if (strcmp(name, "controls") == 0) {
        game_stop();
        s_back = APP_STATE_SETTINGS;
        app_state = APP_STATE_CONTROLS;
        return true;
    }
    if (strcmp(name, "credits") == 0) {
        game_stop();
        app_state = APP_STATE_CREDITS;
        return true;
    }

    // Screens that only exist over a hill. On a real run the hill is the one
    // the player just raced; here it is the stored one, opened cold, so the
    // picture is the same on every run of the manifest.
    if (strcmp(name, "paused") == 0) {
        if (!game_active() && !game_start(game_course_index(), false)) return false;
        game_set_paused(true);
        app_state = APP_STATE_PAUSED;
        return true;
    }
    if (strcmp(name, "result") == 0) {
        if (!game_active() && !game_start(game_course_index(), false)) return false;
        // Aborted rather than finished: a race that was never driven has no
        // time to report, and "Race aborted" is the headline a real player
        // would have gotten from the pause menu's Quit row.
        game_abort();
        app_state = APP_STATE_RESULT;
        return true;
    }

    ESP_LOGW(TAG, "no screen called %s", name);
    return false;
}

void screens_update(void) {
    if (app_state == APP_STATE_RACING) {
        // Driving input is polled, and the edges that menus act on must be
        // thrown away: the key that steered Tux over the line (or the pause
        // key) would otherwise move a cursor or start another race the
        // moment the result or pause menu appears.
        (void)input_consume_menu_nav();
        (void)input_consume_menu_horiz();
        (void)input_consume_confirm();
        (void)input_consume_cancel();
        (void)input_consume_backspace();
        (void)input_consume_pause();
        s_shown = APP_STATE_RACING;
        return;
    }

    if (app_state != s_shown) on_entry(app_state);

    if (app_state == APP_STATE_CREDITS) {
        // The credits screen is not a menu, so it reads the edges itself.
        handle_credits();
        return;
    }

    menu_nav_t const nav = pump_menu(app_state);
    switch (app_state) {
        case APP_STATE_TITLE:          handle_title(nav); break;
        case APP_STATE_COURSE_SELECT:  handle_course_select(nav); break;
        case APP_STATE_RACE_OPTIONS:   handle_race_options(nav); break;
        case APP_STATE_SETTINGS:       handle_settings(nav); break;
        case APP_STATE_AUDIO_SETTINGS: handle_audio_settings(nav); break;
        case APP_STATE_CONTROLS:       handle_controls(nav); break;
        case APP_STATE_PAUSED:         handle_paused(nav); break;
        case APP_STATE_RESULT:         handle_result(nav); break;
        default: break;
    }
}

// The finish time is the number the player came for, so it is drawn bigger
// than anything in the menu, above the panel rather than inside it.
static void draw_result_headline(pax_buf_t* fb) {
    game_t const* const g   = game_current();
    float const         fbw = pax_buf_get_widthf(fb);
    float const         fbh = pax_buf_get_heightf(fb);
    char const* const   text = slot(0);
    float const         h    = 56.0f;
    pax_vec2f const     size = rendertext_size(NULL, h, text);
    float const         x    = (fbw - size.x) * 0.5f;
    // Just above the result panel, whose top edge is this menu's panel_h
    // fraction of the screen (see build_result).
    float const panel_top = fbh * (1.0f - RESULT_PANEL_H) * 0.5f;
    float const         y    = panel_top - 24.0f;
    rendertext_draw(fb, g->aborted ? SE_UI_COL_NORMAL : SE_UI_COL_TITLE, NULL, h, x, y, text);
}

void screens_draw(pax_buf_t* fb) {
    if (!fb) return;

    if (app_state == APP_STATE_CREDITS) {
        float top, bot, text_x;
        credits_box(fb, &top, &bot, &text_x);
        (void)text_x;   // the credits are centred, not left-aligned like a menu

        float max_scroll = s_credit_total - (bot - top);
        if (max_scroll < 0.0f) max_scroll = 0.0f;
        if (s_credit_y > max_scroll) s_credit_y = max_scroll;

        for (int i = 0; i < CREDIT_LINE_COUNT; i++) {
            float const box_top = top + s_credit_off[i] - s_credit_y;
            if (box_top > bot) break;                       // the rest is below the panel
            if (box_top + CREDITS[i].h < top) continue;     // scrolled past the top
            char const* const text = CREDITS[i].text;
            if (!text[0]) continue;
            float const h = CREDITS[i].h;
            pax_vec2f const size = rendertext_size(NULL, h, text);
            rendertext_draw(fb, credit_col(h), NULL, h,
                            (pax_buf_get_widthf(fb) - size.x) * 0.5f, box_top + h, text);
        }

        char const* const hint = "up/down scroll   Enter or Esc back to the title";
        pax_vec2f const size = rendertext_size(NULL, 14.0f, hint);
        rendertext_draw(fb, SE_UI_COL_HINT, NULL, 14.0f,
                        (pax_buf_get_widthf(fb) - size.x) * 0.5f,
                        bot + 18.0f + 14.0f, hint);
        return;
    }

    prepare_menu(app_state);
    if (app_state == APP_STATE_RESULT) draw_result_headline(fb);
    se_menu_draw(&s_menu, fb);
}
