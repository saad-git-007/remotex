#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Map a DOM KeyboardEvent.code (e.g. "KeyA", "ArrowUp") to a Linux evdev
 * keycode. Returns 0 for unknown codes. */
uint32_t tr_input_dom_code_to_evdev(const char *code);

/* Decode one UTF-8 code point from *s. Returns the bytes consumed (0 at the end
 * of the string); malformed input yields U+FFFD and consumes one byte. */
size_t tr_utf8_next(const char *s, uint32_t *cp);

/* US-layout fallback: DOM code (and whether Shift is needed) that types an
 * ASCII character, including '\n' (Enter) and '\t' (Tab). */
bool tr_input_ascii_to_dom_code(uint32_t cp, const char **code, bool *shift);

#ifdef __cplusplus
}
#endif
