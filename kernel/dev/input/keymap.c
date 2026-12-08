// SPDX-License-Identifier: BSD-3-Clause

#include <core/utils.h>
#include <dev/input/input.h>
#include <dev/tty/vt.h>
#include <sync/spin.h>
#include <stdcountof.h>
#include <string.h>

struct keymap_state {
    bool shift;
    bool ctrl;
    bool alt;
    bool caps_lock;
};

struct key_chars {
    char normal;
    char shifted;
};

static struct spinlock state_lock;
static struct keymap_state state;

static const char* const special_keys[] = {
    [KEY_UP] = "\x1b[A",      [KEY_DOWN] = "\x1b[B",      [KEY_RIGHT] = "\x1b[C",   [KEY_LEFT] = "\x1b[D",
    [KEY_HOME] = "\x1b[H",    [KEY_END] = "\x1b[F",       [KEY_INSERT] = "\x1b[2~", [KEY_DELETE] = "\x1b[3~",
    [KEY_PAGEUP] = "\x1b[5~", [KEY_PAGEDOWN] = "\x1b[6~", [KEY_F1] = "\x1bOP",      [KEY_F2] = "\x1bOQ",
    [KEY_F3] = "\x1bOR",      [KEY_F4] = "\x1bOS",        [KEY_F5] = "\x1b[15~",    [KEY_F6] = "\x1b[17~",
    [KEY_F7] = "\x1b[18~",    [KEY_F8] = "\x1b[19~",      [KEY_F9] = "\x1b[20~",    [KEY_F10] = "\x1b[21~",
    [KEY_F11] = "\x1b[23~",   [KEY_F12] = "\x1b[24~",
};

static const char letter_keys[] = {
    [KEY_A] = 'a', [KEY_B] = 'b', [KEY_C] = 'c', [KEY_D] = 'd', [KEY_E] = 'e', [KEY_F] = 'f', [KEY_G] = 'g',
    [KEY_H] = 'h', [KEY_I] = 'i', [KEY_J] = 'j', [KEY_K] = 'k', [KEY_L] = 'l', [KEY_M] = 'm', [KEY_N] = 'n',
    [KEY_O] = 'o', [KEY_P] = 'p', [KEY_Q] = 'q', [KEY_R] = 'r', [KEY_S] = 's', [KEY_T] = 't', [KEY_U] = 'u',
    [KEY_V] = 'v', [KEY_W] = 'w', [KEY_X] = 'x', [KEY_Y] = 'y', [KEY_Z] = 'z',
};

static const struct key_chars char_keys[] = {
    [KEY_1] = {'1', '!'},           [KEY_2] = {'2', '@'},           [KEY_3] = {'3', '#'},
    [KEY_4] = {'4', '$'},           [KEY_5] = {'5', '%'},           [KEY_6] = {'6', '^'},
    [KEY_7] = {'7', '&'},           [KEY_8] = {'8', '*'},           [KEY_9] = {'9', '('},
    [KEY_0] = {'0', ')'},           [KEY_MINUS] = {'-', '_'},       [KEY_EQUAL] = {'=', '+'},
    [KEY_LEFTBRACE] = {'[', '{'},   [KEY_RIGHTBRACE] = {']', '}'},  [KEY_BACKSLASH] = {'\\', '|'},
    [KEY_SEMICOLON] = {';', ':'},   [KEY_APOSTROPHE] = {'\'', '"'}, [KEY_GRAVE] = {'`', '~'},
    [KEY_COMMA] = {',', '<'},       [KEY_DOT] = {'.', '>'},         [KEY_SLASH] = {'/', '?'},
    [KEY_KPSLASH] = {'/', '/'},     [KEY_KPASTERISK] = {'*', '*'},  [KEY_KPMINUS] = {'-', '-'},
    [KEY_KPPLUS] = {'+', '+'},      [KEY_KPENTER] = {'\r', '\r'},   [KEY_ENTER] = {'\r', '\r'},
    [KEY_BACKSPACE] = {0x7F, 0x7F}, [KEY_TAB] = {'\t', '\t'},       [KEY_ESC] = {0x1B, 0x1B},
    [KEY_SPACE] = {' ', ' '},       [KEY_KP0] = {'0', '0'},         [KEY_KP1] = {'1', '1'},
    [KEY_KP2] = {'2', '2'},         [KEY_KP3] = {'3', '3'},         [KEY_KP4] = {'4', '4'},
    [KEY_KP5] = {'5', '5'},         [KEY_KP6] = {'6', '6'},         [KEY_KP7] = {'7', '7'},
    [KEY_KP8] = {'8', '8'},         [KEY_KP9] = {'9', '9'},         [KEY_KPDOT] = {'.', '.'},
};

static size_t function_key(uint16_t code) {
    if (code >= KEY_F1 && code <= KEY_F10)
        return code - KEY_F1 + 1;
    if (code == KEY_F11)
        return 11;
    if (code == KEY_F12)
        return 12;
    return 0;
}

static char letter_key(uint16_t code) {
    return code < countof(letter_keys) ? letter_keys[code] : 0;
}

static bool ctrl_key_byte(uint16_t code, char* out) {
    const char letter = letter_key(code);
    if (letter) {
        // Ctrl plus a letter gives a control byte.
        *out = letter - 'a' + 1;
        return true;
    }

    switch (code) {
    case KEY_LEFTBRACE:
    case KEY_ESC:
        *out = 0x1B;
        return true;
    case KEY_BACKSLASH:
        *out = 0x1C;
        return true;
    case KEY_RIGHTBRACE:
        *out = 0x1D;
        return true;
    case KEY_6:
        *out = 0x1E;
        return true;
    case KEY_MINUS:
        *out = 0x1F;
        return true;
    case KEY_2:
        *out = 0x00;
        return true;
    case KEY_8:
    case KEY_BACKSPACE:
        *out = 0x7F;
        return true;
    case KEY_KPENTER:
    case KEY_ENTER:
        *out = '\r';
        return true;
    case KEY_TAB:
        *out = '\t';
        return true;
    default:
        return false;
    }
}

static bool key_byte(uint16_t code, const struct keymap_state* st, char* out) {
    if (st->ctrl)
        return ctrl_key_byte(code, out);

    const char letter = letter_key(code);
    if (letter) {
        // Caps lock only flips letters, shift flips them back.
        *out = (st->shift ^ st->caps_lock) ? letter - 'a' + 'A' : letter;
        return true;
    }

    if (code >= countof(char_keys) || !char_keys[code].normal)
        return false;
    *out = st->shift ? char_keys[code].shifted : char_keys[code].normal;
    return true;
}

static void emit(const char* buf, size_t len) {
    vt_input(buf, len);
}

void input_keymap_event(enum input_ev_type type, uint16_t code, int32_t value) {
    if (type != EV_KEY)
        return;

    spin_lock(&state_lock);
    switch (code) {
    case KEY_LEFTSHIFT:
    case KEY_RIGHTSHIFT:
        state.shift = value != 0;
        spin_unlock(&state_lock);
        return;
    case KEY_LEFTCTRL:
    case KEY_RIGHTCTRL:
        state.ctrl = value != 0;
        spin_unlock(&state_lock);
        return;
    case KEY_LEFTALT:
    case KEY_RIGHTALT:
        state.alt = value != 0;
        spin_unlock(&state_lock);
        return;
    case KEY_CAPSLOCK:
        if (value == 1)
            state.caps_lock = !state.caps_lock;
        spin_unlock(&state_lock);
        return;
    default:
        break;
    }

    const struct keymap_state st = state;
    spin_unlock(&state_lock);

    // Key releases don't type anything.
    if (value == 0)
        return;

    const size_t fn = function_key(code);
    // Alt+Fn switches to another console.
    if (fn && st.alt) {
        vt_hotkey(fn);
        return;
    }

    if (code < countof(special_keys) && special_keys[code]) {
        emit(special_keys[code], strlen(special_keys[code]));
        return;
    }

    char byte;
    if (!key_byte(code, &st, &byte))
        return;

    if (st.alt) {
        const char seq[] = {0x1B, byte};
        emit(seq, sizeof(seq));
    } else {
        emit(&byte, 1);
    }
}
