#pragma once
/* Streamed PNG decoder for the TF page (CONFIG_MUSE_LICHUANG_SD).
 *
 * LVGL's bundled lodepng decodes whole images (file in RAM + a w*h*4
 * RGBA buffer), so a phone screenshot (~3M pixels) needs ~12 MB of
 * PSRAM and cannot work here. This decoder streams instead: zlib's
 * inflate expands the IDAT data into a 64 KB PSRAM ring, rows are
 * unfiltered and converted to RGB565 one at a time and downsampled
 * into a 320x240 target, so peak memory is the ring + two rows + the
 * target, independent of the image size. (zlib replaced vendored
 * miniz tinfl on 2026-11-29: tinfl's Huffman path corrupted the
 * PSRAM heap on the first call of every Huffman-coded PNG.)
 *
 * Only non-interlaced PNGs are supported (interlaced ones report an
 * error); colour types 0/2/3/4/6 and bit depths 1/2/4/8/16. Width is
 * capped at 4096 (a row must fit the 64 KB ring) and height at 16384.
 * Alpha is ignored. Chunk CRCs are not verified; inflate errors and
 * truncation are. This file is pure C + stdio + heap_caps_malloc, so
 * it also builds on a host with -DMUSE_PNG_HOST for testing. */

#include <stdint.h>
#include <stdio.h>

/* Decode a PNG from an open FILE* into an RGB565 image aspect-fit into
 * max_w x max_h. Returns 0 on success; *out_pixels is a PSRAM buffer
 * the caller frees with heap_caps_free (malloc under MUSE_PNG_HOST).
 * On failure returns -1 and *err points at a user-facing message
 * (a static string; never NULL on failure). */
int muse_png_decode(FILE *f, int max_w, int max_h,
                    uint16_t **out_pixels, int *out_w, int *out_h,
                    const char **err);
