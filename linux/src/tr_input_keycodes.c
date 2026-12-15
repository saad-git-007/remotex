/* DOM KeyboardEvent.code -> Linux evdev keycode table, shared by the
 * Wayland and Xorg input backends (Xorg keycode = evdev + 8). */

#include "tr_input_keycodes.h"

#include <stddef.h>
#include <string.h>

uint32_t tr_input_dom_code_to_evdev(const char *code) {
    if (!code || !code[0]) {
        return 0;
    }

    /* Fast path: KeyA..KeyZ */
    if (strncmp(code, "Key", 3) == 0 && code[3] >= 'A' && code[3] <= 'Z' && code[4] == '\0') {
        static const uint16_t k_letters[26] = {
            30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
            49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,
        };
        return k_letters[code[3] - 'A'];
    }

    /* Fast path: Digit0..Digit9 */
    if (strncmp(code, "Digit", 5) == 0 && code[5] >= '0' && code[5] <= '9' && code[6] == '\0') {
        return code[5] == '0' ? 11u : (uint32_t)(2 + (code[5] - '1'));
    }

    /* Fast path: Numpad0..Numpad9 */
    if (strncmp(code, "Numpad", 6) == 0 && code[6] >= '0' && code[6] <= '9' && code[7] == '\0') {
        static const uint16_t k_numpad[10] = {
            82, 79, 80, 81, 75, 76, 77, 71, 72, 73,
        };
        return k_numpad[code[6] - '0'];
    }

    /* Fast path: F1..F24 */
    if (code[0] == 'F' && code[1] >= '1' && code[1] <= '9') {
        int n = 0;
        if (code[2] == '\0') {
            n = code[1] - '0';
        } else if (code[2] >= '0' && code[2] <= '9' && code[3] == '\0') {
            n = (code[1] - '0') * 10 + (code[2] - '0');
        }
        if (n >= 1 && n <= 24) {
            static const uint16_t k_fkeys[24] = {
                59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88,
                183, 184, 185, 186, 187, 188, 189, 190, 191, 192, 193, 194,
            };
            return k_fkeys[n - 1];
        }
    }

    static const struct {
        const char *name;
        uint16_t keycode;
    } k_table[] = {
        {"Escape",            1},
        {"Minus",             12},
        {"Equal",             13},
        {"Backspace",         14},
        {"Tab",               15},
        {"BracketLeft",       26},
        {"BracketRight",      27},
        {"Enter",             28},
        {"ControlLeft",       29},
        {"Semicolon",         39},
        {"Quote",             40},
        {"Backquote",         41},
        {"ShiftLeft",         42},
        {"Backslash",         43},
        {"IntlHash",          43},
        {"Comma",             51},
        {"Period",            52},
        {"Slash",             53},
        {"ShiftRight",        54},
        {"NumpadMultiply",    55},
        {"AltLeft",           56},
        {"Space",             57},
        {"CapsLock",          58},
        {"NumLock",           69},
        {"ScrollLock",        70},
        {"NumpadSubtract",    74},
        {"NumpadAdd",         78},
        {"NumpadDecimal",     83},
        {"IntlBackslash",     86},
        {"IntlRo",            89},
        {"NumpadEnter",       96},
        {"ControlRight",      97},
        {"NumpadDivide",      98},
        {"PrintScreen",       99},
        {"AltRight",          100},
        {"Home",              102},
        {"ArrowUp",           103},
        {"PageUp",            104},
        {"ArrowLeft",         105},
        {"ArrowRight",        106},
        {"End",               107},
        {"ArrowDown",         108},
        {"PageDown",          109},
        {"Insert",            110},
        {"Delete",            111},
        {"AudioVolumeMute",   113},
        {"AudioVolumeDown",   114},
        {"AudioVolumeUp",     115},
        {"NumpadEqual",       117},
        {"Pause",             119},
        {"NumpadComma",       121},
        {"IntlYen",           124},
        {"MetaLeft",          125},
        {"MetaRight",         126},
        {"ContextMenu",       127},
        {"MediaTrackNext",    163},
        {"MediaPlayPause",    164},
        {"MediaTrackPrevious",165},
        {"MediaStop",         166},
    };

    for (size_t i = 0; i < sizeof(k_table) / sizeof(k_table[0]); ++i) {
        if (strcmp(code, k_table[i].name) == 0) {
            return k_table[i].keycode;
        }
    }
    return 0;
}

size_t tr_utf8_next(const char *s, uint32_t *cp) {
    const unsigned char *u = (const unsigned char *)s;
    if (!u || !u[0]) {
        return 0;
    }
    uint32_t c = u[0];
    size_t n;
    uint32_t min;
    if (c < 0x80) {
        *cp = c;
        return 1;
    } else if ((c & 0xE0) == 0xC0) {
        n = 2; c &= 0x1F; min = 0x80;
    } else if ((c & 0xF0) == 0xE0) {
        n = 3; c &= 0x0F; min = 0x800;
    } else if ((c & 0xF8) == 0xF0) {
        n = 4; c &= 0x07; min = 0x10000;
    } else {
        *cp = 0xFFFD;
        return 1;
    }
    for (size_t i = 1; i < n; ++i) {
        if ((u[i] & 0xC0) != 0x80) {
            *cp = 0xFFFD;
            return 1;
        }
        c = (c << 6) | (u[i] & 0x3F);
    }
    if (c < min || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) {
        *cp = 0xFFFD;
        return n;
    }
    *cp = c;
    return n;
}

bool tr_input_ascii_to_dom_code(uint32_t cp, const char **code, bool *shift) {
    static const char *const letters[26] = {
        "KeyA", "KeyB", "KeyC", "KeyD", "KeyE", "KeyF", "KeyG", "KeyH", "KeyI",
        "KeyJ", "KeyK", "KeyL", "KeyM", "KeyN", "KeyO", "KeyP", "KeyQ", "KeyR",
        "KeyS", "KeyT", "KeyU", "KeyV", "KeyW", "KeyX", "KeyY", "KeyZ",
    };
    static const char *const digits[10] = {
        "Digit0", "Digit1", "Digit2", "Digit3", "Digit4",
        "Digit5", "Digit6", "Digit7", "Digit8", "Digit9",
    };
    static const char shifted_digits[] = ")!@#$%^&*(";
    static const struct { char plain; char shifted; const char *code; } punct[] = {
        {'-', '_', "Minus"}, {'=', '+', "Equal"}, {'[', '{', "BracketLeft"},
        {']', '}', "BracketRight"}, {'\\', '|', "Backslash"}, {';', ':', "Semicolon"},
        {'\'', '"', "Quote"}, {'`', '~', "Backquote"}, {',', '<', "Comma"},
        {'.', '>', "Period"}, {'/', '?', "Slash"},
    };
    *shift = false;
    if (cp >= 'a' && cp <= 'z') { *code = letters[cp - 'a']; return true; }
    if (cp >= 'A' && cp <= 'Z') { *code = letters[cp - 'A']; *shift = true; return true; }
    if (cp >= '0' && cp <= '9') { *code = digits[cp - '0']; return true; }
    if (cp == ' ') { *code = "Space"; return true; }
    if (cp == '\n' || cp == '\r') { *code = "Enter"; return true; }
    if (cp == '\t') { *code = "Tab"; return true; }
    for (size_t i = 0; i < 10; ++i) {
        if ((uint32_t)(unsigned char)shifted_digits[i] == cp) {
            *code = digits[i];
            *shift = true;
            return true;
        }
    }
    for (size_t i = 0; i < sizeof(punct) / sizeof(punct[0]); ++i) {
        if ((uint32_t)(unsigned char)punct[i].plain == cp) { *code = punct[i].code; return true; }
        if ((uint32_t)(unsigned char)punct[i].shifted == cp) {
            *code = punct[i].code;
            *shift = true;
            return true;
        }
    }
    return false;
}
