#pragma once
/* TF card page (CONFIG_MUSE_LICHUANG_SD): a tile after the Muse face
 * that browses the TF card at /sdcard, and a switch that starts an
 * HTTP file server on port 8080 so a computer on the same LAN can
 * browse, download and upload files from a browser. The server only
 * runs while the switch is on. */
#include <stdbool.h>

#include "lvgl.h"

void muse_tf_build(lv_obj_t *tile);

/* The TF page's font: a Montserrat copy chained to the CJK font, so
 * labels mixing Latin and Chinese render. The media module shares
 * it for the player bar, viewer messages and player UI. */
const lv_font_t *muse_tf_font(const lv_font_t *plain);

/* Copy src to dst, dropping codepoints no device font can draw:
 * combining marks (U+0300-036F, LVGL cannot combine them) and the
 * private-use area (U+E000-F8FF, no standard font has glyphs for
 * them). Everything else passes through unchanged, so a song name
 * keeps its readable characters and loses only the undrawable ones. */
void muse_tf_sanitize_name(char *dst, size_t dst_len, const char *src);

/* Called from muse_ui when the TF tile becomes the visible tile (or
 * stops being it). The page refreshes its file list on activation. */
void muse_tf_set_active(bool active);
