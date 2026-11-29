#pragma once
/* On-device media for the TF page (CONFIG_MUSE_LICHUANG_SD).
 *
 * Tap a .jpg/.jpeg/.png file to view it full-screen (tap again to go
 * back); tap a .mp3 file to play it through the speaker, with a
 * now-playing bar on the TF page (tap the bar to pause/resume, 停止 to
 * stop).
 *
 * JPEGs decode with the S3 ROM's TJpgDec (same decoder main/image_fetch.c
 * uses for draw_url), scaled to fit 320x240; progressive JPEGs are not
 * supported by that decoder and report an error. PNGs decode with the
 * streaming decoder in muse_png.c (zlib inflate, 64 KB ring): any size,
 * non-interlaced only, colour types 0/2/3/4/6, bit depths 1/2/4/8/16.
 * MP3s decode with the SDK's minimp3 component and are resampled to the
 * audio pipeline's 16 kHz mono (linear interpolation) before
 * muse_audio_write.
 *
 * Playback stops when the user leaves the TF tile, taps 停止, or when
 * Muse starts listening/speaking/thinking (muse_state_mode), so a
 * voice note or reply never mixes with music. Xiaozhi can only start
 * from its own tile, and leaving the TF tile stops playback first. */
#include <stdbool.h>

#include "lvgl.h"

void muse_tf_media_init(lv_obj_t *tile, lv_obj_t *list);

/* Open a file tapped on the TF page. Returns true if the extension is
 * handled (.jpg/.jpeg/.png/.mp3); false leaves the tap a no-op. */
bool muse_tf_media_open(const char *path);

/* Stop any playback and close the viewer (leaving the TF tile). */
void muse_tf_media_stop(void);

/* Follows the TF tile: false stops playback and closes the viewer. */
void muse_tf_media_set_active(bool active);

/* 1 s tick from the TF page: refreshes the now-playing bar. */
void muse_tf_media_tick(void);
