#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Map a DOM KeyboardEvent.code (e.g. "KeyA", "ArrowUp") to a Linux evdev
 * keycode. Returns 0 for unknown codes. */
uint32_t tr_input_dom_code_to_evdev(const char *code);

#ifdef __cplusplus
}
#endif
