#include "input/input.h"
#include "input/keynames.h"

#include <stdbool.h>
#include <string.h>

#define INPUT_QUEUE_SIZE 256

typedef struct {
    bool down;
    int key;    // CORE_KEY_* / ASCII
} key_event_t;

static const uint8_t action_bits[INPUT_ACTION_COUNT] = {
    [INPUT_UP] = CORE_JOY_UP, [INPUT_DOWN] = CORE_JOY_DOWN, [INPUT_LEFT] = CORE_JOY_LEFT,
    [INPUT_RIGHT] = CORE_JOY_RIGHT, [INPUT_FIRE] = CORE_JOY_FIRE,
};

static struct {
    input_settings_t cfg;
    uint8_t bound_mask[INPUT_MAX_KEYCODE];   // joystick bits per host key (0 = not bound)
    bool host_held[INPUT_MAX_KEYCODE];       // bound host keys currently held
    uint8_t tapped;                          // joystick bits pressed since the last frame (short taps)
    key_event_t queue[INPUT_QUEUE_SIZE];
    int queue_len;
    bool release_all;
    bool c64_down[256];                      // C64 keys currently held via KEY_DOWN
    uint8_t held[INPUT_MAX_KEYCODE];         // C64 key each held host key presses (typed or positional)
    int pending_code;                        // host key whose CHAR event is expected next (typing mode)
    bool suppress_char;                      // drop the next CHAR event (bound key, combination, ...)
    uint8_t pad_mask[32];                    // joystick bits per gamepad button
    uint32_t pad_held, pad_prev;             // gamepad buttons (all pads)
    uint32_t pad_ignore;                     // held since before play resumed
} is;

void input_set_config(const input_settings_t* cfg) {
    input_release_all();
    is.cfg = *cfg;
    if (is.cfg.joystick_port != 1) is.cfg.joystick_port = 2;
    memset(is.bound_mask, 0, sizeof(is.bound_mask));
    memset(is.pad_mask, 0, sizeof(is.pad_mask));
    for (int a = 0; a < INPUT_ACTION_COUNT; a++) {
        for (int b = 0; b < INPUT_MAX_BINDS; b++) {
            const int k = cfg->keys[a][b];
            if (k > 0 && k < INPUT_MAX_KEYCODE) is.bound_mask[k] |= action_bits[a];
            else if (INPUT_IS_GAMEPAD(k)) is.pad_mask[k - INPUT_GAMEPAD_BASE] |= action_bits[a];
        }
    }
}

void input_init(const input_settings_t* cfg) {
    memset(&is, 0, sizeof(is));
    input_set_config(cfg);
}

static void enqueue(bool down, int key) {
    if (is.queue_len < INPUT_QUEUE_SIZE) {
        is.queue[is.queue_len++] = (key_event_t){ .down = down, .key = key };
    }
}

// Positional mode: the C64 key in each PC key's place (US layout), as a matrix code
// (CORE_KEY_MATRIX(column, line), chips' c64.h numbering). Keys the C64 doesn't have
// in that place: Insert = pound, Delete = up arrow, backslash = '=', Tab = CTRL.
// Cursor keys and F2/F4/F6/F8 keep their typing-mode meaning (SHIFT added for up,
// left and the even F-keys, as on the real machine).
static int map_positional_key(sapp_keycode k) {
#define M(c, l) CORE_KEY_MATRIX(c, l)
    switch (k) {
        case SAPP_KEYCODE_GRAVE_ACCENT: return M(1, 7);     // <-
        case SAPP_KEYCODE_1: return M(0, 7);  case SAPP_KEYCODE_2: return M(3, 7);
        case SAPP_KEYCODE_3: return M(0, 1);  case SAPP_KEYCODE_4: return M(3, 1);
        case SAPP_KEYCODE_5: return M(0, 2);  case SAPP_KEYCODE_6: return M(3, 2);
        case SAPP_KEYCODE_7: return M(0, 3);  case SAPP_KEYCODE_8: return M(3, 3);
        case SAPP_KEYCODE_9: return M(0, 4);  case SAPP_KEYCODE_0: return M(3, 4);
        case SAPP_KEYCODE_MINUS: return M(0, 5);            // +
        case SAPP_KEYCODE_EQUAL: return M(3, 5);            // -
        case SAPP_KEYCODE_INSERT: return M(0, 6);           // pound
        case SAPP_KEYCODE_HOME: return M(3, 6);             // CLR/HOME
        case SAPP_KEYCODE_BACKSPACE: return M(0, 0);        // INST/DEL
        case SAPP_KEYCODE_TAB: return M(2, 7);              // CTRL
        case SAPP_KEYCODE_Q: return M(6, 7);  case SAPP_KEYCODE_W: return M(1, 1);
        case SAPP_KEYCODE_E: return M(6, 1);  case SAPP_KEYCODE_R: return M(1, 2);
        case SAPP_KEYCODE_T: return M(6, 2);  case SAPP_KEYCODE_Y: return M(1, 3);
        case SAPP_KEYCODE_U: return M(6, 3);  case SAPP_KEYCODE_I: return M(1, 4);
        case SAPP_KEYCODE_O: return M(6, 4);  case SAPP_KEYCODE_P: return M(1, 5);
        case SAPP_KEYCODE_LEFT_BRACKET: return M(6, 5);     // @
        case SAPP_KEYCODE_RIGHT_BRACKET: return M(1, 6);    // *
        case SAPP_KEYCODE_DELETE: return M(6, 6);           // up arrow
        case SAPP_KEYCODE_A: return M(2, 1);  case SAPP_KEYCODE_S: return M(5, 1);
        case SAPP_KEYCODE_D: return M(2, 2);  case SAPP_KEYCODE_F: return M(5, 2);
        case SAPP_KEYCODE_G: return M(2, 3);  case SAPP_KEYCODE_H: return M(5, 3);
        case SAPP_KEYCODE_J: return M(2, 4);  case SAPP_KEYCODE_K: return M(5, 4);
        case SAPP_KEYCODE_L: return M(2, 5);
        case SAPP_KEYCODE_SEMICOLON: return M(5, 5);        // :
        case SAPP_KEYCODE_APOSTROPHE: return M(2, 6);       // ;
        case SAPP_KEYCODE_BACKSLASH: return M(5, 6);        // =
        case SAPP_KEYCODE_WORLD_1: return M(5, 6);          // the extra key next to Enter (ISO)
        case SAPP_KEYCODE_ENTER:
        case SAPP_KEYCODE_KP_ENTER: return M(1, 0);         // RETURN
        case SAPP_KEYCODE_LEFT_SHIFT: return CORE_KEY_LSHIFT;
        case SAPP_KEYCODE_Z: return M(4, 1);  case SAPP_KEYCODE_X: return M(7, 2);
        case SAPP_KEYCODE_C: return M(4, 2);  case SAPP_KEYCODE_V: return M(7, 3);
        case SAPP_KEYCODE_B: return M(4, 3);  case SAPP_KEYCODE_N: return M(7, 4);
        case SAPP_KEYCODE_M: return M(4, 4);
        case SAPP_KEYCODE_COMMA: return M(7, 5);
        case SAPP_KEYCODE_PERIOD: return M(4, 5);
        case SAPP_KEYCODE_SLASH: return M(7, 6);
        case SAPP_KEYCODE_RIGHT_SHIFT: return CORE_KEY_RSHIFT;
        case SAPP_KEYCODE_SPACE: return M(4, 7);
        case SAPP_KEYCODE_LEFT_CONTROL: return M(2, 7);     // CTRL
        case SAPP_KEYCODE_LEFT_ALT: return M(5, 7);         // C=
        case SAPP_KEYCODE_END: return M(7, 7);              // RUN/STOP
        case SAPP_KEYCODE_F1: return M(4, 0);
        case SAPP_KEYCODE_F3: return M(5, 0);
        case SAPP_KEYCODE_F5: return M(6, 0);
        case SAPP_KEYCODE_F7: return M(3, 0);
        case SAPP_KEYCODE_RIGHT: return M(2, 0);
        case SAPP_KEYCODE_DOWN: return M(7, 0);
        default: return 0;  // the rest (cursor up/left, F2.., RESTORE): as in typing mode
    }
#undef M
}

// Non-printable host keys -> C64 key code, 0 if unmapped.
static int map_special_key(sapp_keycode k) {
    switch (k) {
        case SAPP_KEYCODE_SPACE:        return CORE_KEY_SPACE;
        case SAPP_KEYCODE_ENTER:
        case SAPP_KEYCODE_KP_ENTER:     return CORE_KEY_RETURN;
        case SAPP_KEYCODE_BACKSPACE:    return CORE_KEY_DEL;
        case SAPP_KEYCODE_INSERT:       return CORE_KEY_INST;
        case SAPP_KEYCODE_HOME:         return CORE_KEY_HOME;
        case SAPP_KEYCODE_END:          return CORE_KEY_STOP;
        case SAPP_KEYCODE_PAGE_UP:      return CORE_KEY_RESTORE;
        case SAPP_KEYCODE_LEFT:         return CORE_KEY_CSRLEFT;
        case SAPP_KEYCODE_RIGHT:        return CORE_KEY_CSRRIGHT;
        case SAPP_KEYCODE_UP:           return CORE_KEY_CSRUP;
        case SAPP_KEYCODE_DOWN:         return CORE_KEY_CSRDOWN;
        case SAPP_KEYCODE_LEFT_CONTROL: return CORE_KEY_CTRL;
        case SAPP_KEYCODE_LEFT_ALT:     return CORE_KEY_CBM;
        case SAPP_KEYCODE_F1:           return CORE_KEY_F1;
        case SAPP_KEYCODE_F2:           return CORE_KEY_F2;
        case SAPP_KEYCODE_F3:           return CORE_KEY_F3;
        case SAPP_KEYCODE_F4:           return CORE_KEY_F4;
        case SAPP_KEYCODE_F5:           return CORE_KEY_F5;
        case SAPP_KEYCODE_F6:           return CORE_KEY_F6;
        case SAPP_KEYCODE_F7:           return CORE_KEY_F7;
        case SAPP_KEYCODE_F8:           return CORE_KEY_F8;
        case SAPP_KEYCODE_GRAVE_ACCENT: return CORE_KEY_LEFTARROW;   // same place as the C64's <- key
        case SAPP_KEYCODE_TAB:          return CORE_KEY_CTRL;        // same place as the C64's CTRL
        default:                        return 0;
    }
}

// A host key presses a C64 key until it is released. Two host keys on the same C64
// key: it stays down until both are up.
static void press(int code, int k) {
    if (code <= 0 || code >= INPUT_MAX_KEYCODE || !k) return;
    if (is.held[code] == k) return;                 // auto-repeat
    if (is.held[code]) {                            // the key now types something else
        const int old = is.held[code];
        is.held[code] = 0;
        bool still = false;
        for (int c = 1; c < INPUT_MAX_KEYCODE; c++) still |= is.held[c] == old;
        if (!still) { is.c64_down[old] = false; enqueue(false, old); }
    }
    is.held[code] = (uint8_t)k;
    if (!is.c64_down[k]) {
        is.c64_down[k] = true;
        enqueue(true, k);
    }
}

static void release(int code) {
    if (code <= 0 || code >= INPUT_MAX_KEYCODE || !is.held[code]) return;
    const int k = is.held[code];
    is.held[code] = 0;
    for (int c = 1; c < INPUT_MAX_KEYCODE; c++) {
        if (is.held[c] == k) return;
    }
    if (is.c64_down[k]) {
        is.c64_down[k] = false;
        enqueue(false, k);
    }
}

// Typing mode, with CTRL or C= held: letters and digits press the plain C64 key (the
// host often sends no character for Ctrl+letter), e.g. CTRL+1 for a colour.
static int combo_key(sapp_keycode k) {
    if (!is.c64_down[CORE_KEY_CTRL] && !is.c64_down[CORE_KEY_CBM]) return 0;
    if (k >= SAPP_KEYCODE_A && k <= SAPP_KEYCODE_Z) return 'A' + (k - SAPP_KEYCODE_A);   // unshifted letters
    if (k >= SAPP_KEYCODE_0 && k <= SAPP_KEYCODE_9) return '0' + (k - SAPP_KEYCODE_0);
    return 0;
}

void input_handle_event(const sapp_event* ev) {
    const bool positional = is.cfg.keyboard == INPUT_KEYBOARD_POSITIONAL;
    switch (ev->type) {
        case SAPP_EVENTTYPE_CHAR: {
            if (is.suppress_char || positional) {
                is.suppress_char = false;
                break;
            }
            uint32_t c = ev->char_code;
            if (c > 0x20 && c < 0x7F) {
                // Host lowercase = C64 unshifted (chips uses 'A'..'Z' for that), and vice versa.
                if (c >= 'a' && c <= 'z')      c -= 0x20;
                else if (c >= 'A' && c <= 'Z') c += 0x20;
                const int code = is.pending_code;
                if (code > 0) {
                    press(code, (int)c);    // held until the key that typed it comes up
                } else {
                    // A character without a key (input method, paste): a short press;
                    // chips' keyboard helper keeps it down long enough to register.
                    enqueue(true, (int)c);
                    enqueue(false, (int)c);
                }
            }
            break;
        }
        case SAPP_EVENTTYPE_KEY_DOWN:
        case SAPP_EVENTTYPE_KEY_UP: {
            const bool down = ev->type == SAPP_EVENTTYPE_KEY_DOWN;
            const int code = (int)ev->key_code;
            is.suppress_char = false;
            if (down) is.pending_code = 0;
            if (code > 0 && code < INPUT_MAX_KEYCODE && is.bound_mask[code]) {
                is.host_held[code] = down;
                if (down) is.tapped |= is.bound_mask[code];
                is.suppress_char = down;    // a bound letter key must not also type
                break;
            }
            if (!down) {
                release(code);              // whatever this key pressed
                break;
            }
            int k = positional ? map_positional_key(ev->key_code) : 0;
            if (!k) k = map_special_key(ev->key_code);
            if (!k && !positional) k = combo_key(ev->key_code);
            if (k) {
                press(code, k);
                is.suppress_char = true;    // e.g. ` is <-, Ctrl+1 is CTRL+1
            } else if (!positional && code > 0 && code < INPUT_MAX_KEYCODE) {
                is.pending_code = code;     // its CHAR event says which C64 key
            }
            break;
        }
        case SAPP_EVENTTYPE_UNFOCUSED:
        case SAPP_EVENTTYPE_SUSPENDED:
            input_release_all();
            break;
        default:
            break;
    }
}

void input_release_all(void) {
    is.release_all = true;
    is.queue_len = 0;
    is.suppress_char = false;
    is.pending_code = 0;
    memset(is.held, 0, sizeof(is.held));
    memset(is.host_held, 0, sizeof(is.host_held));
    is.tapped = 0;
    is.pad_held = 0;
}

static uint8_t pad_bits(uint32_t buttons) {
    uint8_t joy = 0;
    for (int b = 0; b < 32; b++) {
        if (buttons & (1u << b)) joy |= is.pad_mask[b];
    }
    return joy;
}

void input_set_gamepad(uint32_t buttons, bool playing) {
    if (!playing) {
        // Keys a button still holds are released (the menu opened or the game paused).
        for (int b = 0; b < 32; b++) {
            const int k = is.cfg.pad_c64_key[b];
            if (k && (is.pad_prev & (1u << b)) && is.c64_down[k]) {
                is.c64_down[k] = false;
                enqueue(false, k);
            }
        }
        is.pad_ignore = buttons;
        is.pad_prev = buttons;
        is.pad_held = 0;
        return;
    }
    is.pad_ignore &= buttons;   // released buttons count again
    buttons &= ~is.pad_ignore;
    is.tapped |= pad_bits(buttons & ~is.pad_prev);
    // Buttons bound to C64 keys ([input.c64_keys]) press and release them like the
    // keyboard does, through the same queue (so replays record them).
    const uint32_t changed = buttons ^ is.pad_prev;
    for (int b = 0; b < 32; b++) {
        const int k = is.cfg.pad_c64_key[b];
        if (!k || !(changed & (1u << b))) continue;
        const bool down = (buttons >> b) & 1;
        if (down == is.c64_down[k]) continue;
        is.c64_down[k] = down;
        enqueue(down, k);
    }
    is.pad_prev = buttons;
    is.pad_held = buttons;
}

void input_collect(replay_input_t* out) {
    memset(out, 0, sizeof(*out));
    // releases first; anything that doesn't fit this frame goes out the next
    if (is.release_all) {
        bool all = true;
        for (int k = 0; k < 256; k++) {
            if (!is.c64_down[k]) continue;
            if (out->nkeys == REPLAY_MAX_KEYS) { all = false; break; }
            out->keys[out->nkeys].key = (uint8_t)k;
            out->keys[out->nkeys].down = 0;
            out->nkeys++;
            is.c64_down[k] = false;
        }
        if (all) is.release_all = false;
    }
    int used = 0;
    while (used < is.queue_len && out->nkeys < REPLAY_MAX_KEYS && !is.release_all) {
        const key_event_t* ev = &is.queue[used++];
        out->keys[out->nkeys].key = (uint8_t)ev->key;
        out->keys[out->nkeys].down = ev->down ? 1 : 0;
        out->nkeys++;
    }
    memmove(is.queue, is.queue + used, (size_t)(is.queue_len - used) * sizeof(is.queue[0]));
    is.queue_len -= used;
    // a press that was released before this frame still counts for one frame
    uint8_t joy = is.tapped;
    is.tapped = 0;
    for (int k = 1; k < INPUT_MAX_KEYCODE; k++) {
        if (is.host_held[k]) joy |= is.bound_mask[k];
    }
    joy |= pad_bits(is.pad_held);
    out->joy[is.cfg.joystick_port == 2 ? 1 : 0] = joy;
}

void input_apply(core_t* core) {
    replay_input_t in;
    input_collect(&in);
    replay_input_apply(core, &in);
}
