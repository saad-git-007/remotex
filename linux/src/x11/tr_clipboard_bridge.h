#pragma once

/* RemoteX: one clipboard for the desktop and its extra displays (Xorg; text only). */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void tr_clipboard_bridge_start(void);
void tr_clipboard_bridge_stop(void);
/* Displays came or went: look again now rather than at the next check. */
void tr_clipboard_bridge_refresh(void);
/*
 * Text a viewer put on the desktop's clipboard: written to every extra display
 * before this returns, so a paste that follows finds it there too. Returns how
 * many extra displays got it.
 */
int tr_clipboard_bridge_share(const char *text, size_t len);

/* The CLIPBOARD selection on another X server (xname "" = $DISPLAY), as UTF-8 text. */
int tr_clipboard_read_text_on(const char *xname, uint8_t **data_out, size_t *len_out);
int tr_clipboard_write_text_on(const char *xname, const char *text, size_t len);

#ifdef __cplusplus
}
#endif
