// =====================================================================
//  Tux Racer  --  input implementation (see input.h)
// =====================================================================

#include "input.h"

#include <stddef.h>

#include "esp_log.h"
#include "esp_timer.h"   // the repeat clock, which is wall time, not the show clock
#include "gl_input.h"      // merged polled key states (native + USB keyboard)
#include "se_bindings.h"   // se_bindings_init / get / set

static char const TAG[] = "tux_input";
static char const NS[]  = "tuxracer";   // same namespace as settings.c

// Steering on Esc / Backspace, like Race the Synth: the two outermost keys
// the left hand finds without looking, both idle during a race. Brake is
// Space (thumb), jump E and paddle K under the fingers, D for tricks.
static se_binding_def_t const BINDINGS[CONTROL_KEY_COUNT] = {
    [CONTROL_KEY_LEFT] = { CONTROL_KEY_LEFT, "Steer left", "ctl_k_left",
                           BSP_INPUT_SCANCODE_ESC },
    [CONTROL_KEY_RIGHT] = { CONTROL_KEY_RIGHT, "Steer right", "ctl_k_right",
                            BSP_INPUT_SCANCODE_BACKSPACE },
    [CONTROL_KEY_BRAKE] = { CONTROL_KEY_BRAKE, "Brake", "ctl_k_brake",
                            BSP_INPUT_SCANCODE_SPACE },
    [CONTROL_KEY_JUMP] = { CONTROL_KEY_JUMP, "Jump", "ctl_k_jump",
                           BSP_INPUT_SCANCODE_E },
    [CONTROL_KEY_PADDLE] = { CONTROL_KEY_PADDLE, "Paddle", "ctl_k_paddle",
                             BSP_INPUT_SCANCODE_K },
    [CONTROL_KEY_TRICK] = { CONTROL_KEY_TRICK, "Trick", "ctl_k_trick",
                            BSP_INPUT_SCANCODE_D },
    [CONTROL_KEY_PAUSE] = { CONTROL_KEY_PAUSE, "Pause", "ctl_k_pause",
                            BSP_INPUT_SCANCODE_F4 },
};
static se_bindings_config_t const BINDINGS_CFG = {
    .nvs_namespace = NS,
    .defs          = BINDINGS,
    .count         = CONTROL_KEY_COUNT,
};

static input_mode_t s_mode = INPUT_MODE_TITLE;

static int  s_menu_nav = 0;      // +1 up / -1 down since last read
static int  s_menu_horiz = 0;    // +1 right / -1 left since last read
static bool s_confirm = false;   // Enter / Space / gamepad A
static bool s_cancel = false;    // Esc, outside a race
static bool s_backspace = false; // Backspace, outside a race
static bool s_pause = false;     // the pause binding, anywhere

// ------------------------------------------------------------------
// Hold-to-repeat for the menu cursor
// ------------------------------------------------------------------
// badge_bsp_input.c does not build its key-repeat task for this target: a
// held key produces exactly one press event, so walking a course list means
// one press per hill. This is the repeat the menus need, synthesised from the
// polled key state the engine already merges for the native keyboard and a
// USB one -- which is also the only way to repeat a key the player rebound,
// since a rebound key is not necessarily one the BSP would repeat.
//
// Timed off the wall clock rather than the frame delta: what a player waits
// for is seconds, and a frame delta clamped for physics would make the menu
// repeat faster or slower depending on the frame rate.
// 450 ms of hold before a list starts walking felt like the menus were
// thinking about it; 250 ms is about how long a player is willing to wait for
// a held key to answer, and 80 ms per step is quick enough that reaching the
// 13th hill takes a moment rather than a second and a half.
#define MENU_REPEAT_START_US 250000   // hold this long before it starts repeating
#define MENU_REPEAT_STEP_US   80000   // then this often

typedef struct {
    bsp_input_navigation_key_t key;
    bool    held;      // held as of last frame (the press itself already latched)
    int64_t stamp;     // us when the last edge -- the press or a repeat -- went out
} menu_repeat_t;

static menu_repeat_t s_repeat[4] = {
    { BSP_INPUT_NAVIGATION_KEY_UP,    false, 0 },
    { BSP_INPUT_NAVIGATION_KEY_DOWN,  false, 0 },
    { BSP_INPUT_NAVIGATION_KEY_LEFT,  false, 0 },
    { BSP_INPUT_NAVIGATION_KEY_RIGHT, false, 0 },
};

void input_init(void) {
    // The engine loads whatever the player rebound earlier out of NVS and
    // falls back to the defaults above. It also caps the set at
    // SE_BINDINGS_MAX; the CMakeLists raises that cap above our count, and
    // a silent clamp here would show up as a control that never rebinds.
    se_bindings_init(&BINDINGS_CFG);
    for (int i = 0; i < CONTROL_KEY_COUNT; i++) {
        if (se_bindings_get(BINDINGS[i].id) == 0) {
            ESP_LOGW(TAG, "binding %s not registered (SE_BINDINGS_MAX too low?)",
                     BINDINGS[i].label);
        }
    }
}

void input_set_mode(input_mode_t mode) {
    if (mode < INPUT_MODE_COUNT) s_mode = mode;
}

static bool valid_control(int idx) {
    return idx >= 0 && idx < CONTROL_KEY_COUNT;
}

char const* input_control_label(int idx) {
    return valid_control(idx) ? BINDINGS[idx].label : NULL;
}

uint16_t input_control_scancode(int idx) {
    return valid_control(idx) ? se_bindings_get(BINDINGS[idx].id) : 0u;
}

uint16_t input_control_default(int idx) {
    return valid_control(idx) ? BINDINGS[idx].default_sc : 0u;
}

void input_set_control(int idx, uint16_t scancode) {
    if (!valid_control(idx) || scancode == 0u) return;
    se_bindings_set(BINDINGS[idx].id, scancode);
}

void input_reset_controls(void) {
    // se_bindings_set() persists, so a reset survives the next run too.
    for (int i = 0; i < CONTROL_KEY_COUNT; i++) {
        se_bindings_set(BINDINGS[i].id, BINDINGS[i].default_sc);
    }
    ESP_LOGI(TAG, "controls reset to defaults (left=Esc, right=Backspace)");
}

input_mode_t input_mode(void) { return s_mode; }

void input_handle_event(bsp_input_event_t const* ev) {
    if (!ev) return;

    switch (ev->type) {
        case INPUT_EVENT_TYPE_NAVIGATION:
            // Navigation events carry their own press/release state, so the
            // edges are the rising ones only.
            if (!ev->args_navigation.state) break;
            switch (ev->args_navigation.key) {
                case BSP_INPUT_NAVIGATION_KEY_UP:    s_menu_nav = +1; break;
                case BSP_INPUT_NAVIGATION_KEY_DOWN:  s_menu_nav = -1; break;
                case BSP_INPUT_NAVIGATION_KEY_LEFT:  s_menu_horiz = -1; break;
                case BSP_INPUT_NAVIGATION_KEY_RIGHT: s_menu_horiz = +1; break;
                case BSP_INPUT_NAVIGATION_KEY_GAMEPAD_A: s_confirm = true; break;
                default: break;
            }
            break;

        case INPUT_EVENT_TYPE_SCANCODE: {
            // gl_hidhost marks a release by setting the 0x80 bit on the
            // scancode; the native keyboard only ever sends presses. Both
            // have to collapse onto the plain code, or a USB keyboard would
            // latch an edge on key-up as well (and pause would toggle twice
            // per press).
            unsigned int const raw = ev->args_scancode.scancode;
            if (raw & BSP_INPUT_SCANCODE_RELEASE_MODIFIER) break;
            int const sc = (int)(raw & (unsigned)~BSP_INPUT_SCANCODE_RELEASE_MODIFIER);

            if (sc == BSP_INPUT_SCANCODE_ENTER || sc == BSP_INPUT_SCANCODE_SPACE) {
                s_confirm = true;
            } else if (sc == BSP_INPUT_SCANCODE_ESC) {
                // Outside a race this is "cancel"; during one it steers
                // (polled in input_read_drive) and must not cancel anything.
                if (s_mode != INPUT_MODE_RACING) s_cancel = true;
            } else if (sc == BSP_INPUT_SCANCODE_BACKSPACE) {
                if (s_mode != INPUT_MODE_RACING) s_backspace = true;
            }

            // Checked separately from the chain above: a player who binds
            // pause onto Enter or Esc gets both behaviours, which is what
            // they asked for by rebinding it there.
            if (sc == (int)se_bindings_get(CONTROL_KEY_PAUSE)) s_pause = true;
            break;
        }

        default:
            break;
    }
}

static bool held_scancode(int sc) {
    if (sc == 0) return false;
    bool      held = false;
    esp_err_t res  = gl_input_read_scancode((bsp_input_scancode_t)sc, &held);
    return (res == ESP_OK) && held;
}

static bool held_nav(bsp_input_navigation_key_t key) {
    bool      held = false;
    esp_err_t res  = gl_input_read_navigation_key(key, &held);
    return (res == ESP_OK) && held;
}

void input_menu_repeat(void) {
    // While racing, UP/DOWN/LEFT/RIGHT are not menu keys: LEFT/RIGHT steer
    // (polled below) and everything a menu would act on is thrown away.
    if (s_mode == INPUT_MODE_RACING) {
        for (size_t i = 0; i < sizeof(s_repeat) / sizeof(s_repeat[0]); i++) {
            s_repeat[i].held = false;
        }
        return;
    }

    int64_t const now = esp_timer_get_time();
    for (size_t i = 0; i < sizeof(s_repeat) / sizeof(s_repeat[0]); i++) {
        menu_repeat_t* const r = &s_repeat[i];
        bool const held = held_nav(r->key);

        if (!held) {
            r->held = false;
            continue;
        }
        if (!r->held) {
            // First frame this key is seen held. input_handle_event() already
            // latched the press, so this frame only starts the stopwatch.
            r->held  = true;
            r->stamp = now;
            continue;
        }
        if (now - r->stamp < MENU_REPEAT_START_US) continue;

        r->stamp = now;
        switch (r->key) {
            case BSP_INPUT_NAVIGATION_KEY_UP:    s_menu_nav    += +1; break;
            case BSP_INPUT_NAVIGATION_KEY_DOWN:  s_menu_nav    += -1; break;
            case BSP_INPUT_NAVIGATION_KEY_LEFT:  s_menu_horiz  += -1; break;
            case BSP_INPUT_NAVIGATION_KEY_RIGHT: s_menu_horiz  += +1; break;
            default: break;
        }
    }
}

void input_read_drive(phys_input_t* out) {
    if (!out) return;

    // The D-pad always steers; the remappable pair only does so while a
    // race is running, which is the other half of the modal rule.
    bool left = held_nav(BSP_INPUT_NAVIGATION_KEY_LEFT);
    bool right = held_nav(BSP_INPUT_NAVIGATION_KEY_RIGHT);
    if (s_mode == INPUT_MODE_RACING) {
        left = left || held_scancode((int)se_bindings_get(CONTROL_KEY_LEFT));
        right = right || held_scancode((int)se_bindings_get(CONTROL_KEY_RIGHT));
    }

    out->left = left;
    out->right = right;
    // Both keys at once stays both-true on purpose: phys_step() turns that
    // into "go straight", exactly like the original's key handler.
    out->brake = (s_mode == INPUT_MODE_RACING) &&
                 held_scancode((int)se_bindings_get(CONTROL_KEY_BRAKE));
    out->jump_held = (s_mode == INPUT_MODE_RACING) &&
                     held_scancode((int)se_bindings_get(CONTROL_KEY_JUMP));
    out->paddle = (s_mode == INPUT_MODE_RACING) &&
                  held_scancode((int)se_bindings_get(CONTROL_KEY_PADDLE));
    out->trick = (s_mode == INPUT_MODE_RACING) &&
                 held_scancode((int)se_bindings_get(CONTROL_KEY_TRICK));
}

int input_consume_menu_nav(void) {
    int const n = s_menu_nav;
    s_menu_nav = 0;
    return n;
}

int input_consume_menu_horiz(void) {
    int const n = s_menu_horiz;
    s_menu_horiz = 0;
    return n;
}

bool input_consume_confirm(void) {
    bool const e = s_confirm;
    s_confirm = false;
    return e;
}

bool input_consume_cancel(void) {
    bool const e = s_cancel;
    s_cancel = false;
    return e;
}

bool input_consume_backspace(void) {
    bool const e = s_backspace;
    s_backspace = false;
    return e;
}

bool input_consume_pause(void) {
    bool const e = s_pause;
    s_pause = false;
    return e;
}
