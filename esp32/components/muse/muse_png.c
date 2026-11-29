/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Streamed PNG decoder for the TF page. See muse_png.h. */

#include "muse_png.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef MUSE_PNG_HOST
#define png_malloc(n) malloc(n)
#define png_free(p) free(p)
#else
#include "esp_heap_caps.h"
#define png_malloc(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define png_free(p) heap_caps_free(p)
#endif

/* 2026-11-29: inflate is zlib (espressif/zlib), NOT vendored miniz
 * tinfl. miniz's Huffman path corrupted the PSRAM heap on the first
 * tinfl_decompress call of every Huffman-coded PNG (input bytes
 * verified identical to the host, which decodes cleanly; the
 * uncompressed-block PNG opened fine, so the ring/output path was
 * proven and the bug was inside tinfl's Huffman decoding). zlib's
 * inflate keeps its own 32 KB window internally, so the ring below
 * is only an output staging buffer now, not a dictionary. */
#include "zlib.h"

/* Error logging only. The per-chunk diagnostic logging (inbuf head +
 * checksum, per-IDAT and per-128-row progress, pointer dumps) and the
 * heap-integrity probe after every fread/inflate/drain were removed
 * 2026-11-29 once zlib inflate was confirmed working: they cost ~120
 * log lines per image plus a full heap walk per chunk, for a crash
 * that no longer exists. Only the bad-pointer guard still logs, and
 * only when it fires. */
#ifdef MUSE_PNG_HOST
#define PNG_LOGE(...) do {} while (0)
#else
#include "esp_log.h"
#define PNG_LOGE(...) ESP_LOGE("muse_png", __VA_ARGS__)
#endif

#define PNG_RING_BYTES 65536   /* output staging ring (power of two) */
#define PNG_IN_BYTES 8192      /* compressed input buffer */
#define PNG_MAX_W 4096         /* a row must fit the ring */
#define PNG_MAX_H 16384        /* bounds decode time on absurd images */

static const uint8_t PNG_SIG[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};

static const char *ERR_NOT_PNG = "不是 PNG 文件";
static const char *ERR_CORRUPT = "图片损坏或格式不对";
static const char *ERR_NO_MEM = "内存不足";
static const char *ERR_INTERLACED = "不支持交错 PNG，请用非交错 PNG";
static const char *ERR_TOO_WIDE = "图片太宽";
static const char *ERR_TOO_TALL = "图片太高";
static const char *ERR_NO_FILE = "打不开这个文件";

typedef struct {
    FILE *f;
    uint32_t w, h;
    int bitdepth;      /* 1/2/4/8/16 */
    int colortype;     /* 0 gray, 2 RGB, 3 palette, 4 gray+alpha, 6 RGBA */
    int channels;
    size_t row_bytes;  /* 1 filter byte + packed pixel data */
    size_t filter_bpp; /* bytes per pixel for filtering (min 1) */
    uint8_t palette[768];
    int palette_n;     /* entries (0: no PLTE seen) */
    uint16_t *target;
    int tw, th;
    uint8_t *ring;     /* 64 KB output staging ring (zlib keeps its own
                        * 32 KB window internally; the ring is not a
                        * dictionary) */
    uint8_t *inbuf;    /* 8 KB compressed input */
    uint8_t *cur;      /* current row being assembled (row_bytes) */
    size_t cur_len;    /* bytes assembled in cur so far */
    uint8_t *prev;     /* previous unfiltered row (row_bytes) */
    z_stream zs;       /* zlib inflate state (window in PSRAM via
                        * png_zalloc below) */
    bool zs_init;      /* inflateInit succeeded: inflateEnd in free */
    uint64_t produced; /* bytes inflate wrote into the ring */
    uint64_t consumed; /* bytes copied out of the ring into rows */
    uint32_t rows_done;
    bool stream_done;
} png_dec_t;

static uint32_t rd32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* zlib's inflate state (its 32 KB window + ~7 KB struct) must live in
 * PSRAM, not internal RAM: give inflate PSRAM allocators so it does. */
static void *png_zalloc(void *opaque, uInt items, uInt size)
{
    (void)opaque;
    return png_malloc((size_t)items * size);
}

static void png_zfree(void *opaque, void *ptr)
{
    (void)opaque;
    png_free(ptr);
}

/* Skip n bytes of the file by reading and discarding (fseek is avoided:
 * it is the one stdio call whose behaviour on the FATFS VFS is least
 * worth assuming). Returns false on EOF. */
static bool skip_bytes(FILE *f, uint32_t n)
{
    uint8_t scratch[512];
    while (n > 0) {
        size_t want = n < sizeof(scratch) ? n : sizeof(scratch);
        if (fread(scratch, 1, want, f) != want) return false;
        n -= (uint32_t)want;
    }
    return true;
}

static int paeth_pred(int a, int b, int c)
{
    int p = a + b - c;
    int pa = p - a < 0 ? a - p : p - a;
    int pb = p - b < 0 ? b - p : p - b;
    int pc = p - c < 0 ? c - p : p - c;
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

/* Unfilter one row in place. cur[0] is the filter byte; the pixel data
 * is cur[1..row_bytes). prev is the previous UNFILTERED row (same
 * layout; prev[0] is unused). Returns false on an unknown filter. */
static bool png_unfilter(uint8_t *cur, const uint8_t *prev, size_t row_bytes,
                         size_t filter_bpp)
{
    int filter = cur[0];
    uint8_t *data = cur + 1;
    const uint8_t *pdata = prev + 1;
    size_t len = row_bytes - 1;
    size_t i;
    switch (filter) {
    case 0:
        break;
    case 1: /* Sub */
        for (i = filter_bpp; i < len; i++)
            data[i] = (uint8_t)(data[i] + data[i - filter_bpp]);
        break;
    case 2: /* Up */
        for (i = 0; i < len; i++)
            data[i] = (uint8_t)(data[i] + pdata[i]);
        break;
    case 3: /* Average */
        for (i = 0; i < len; i++) {
            int a = i >= filter_bpp ? data[i - filter_bpp] : 0;
            data[i] = (uint8_t)(data[i] + (a + pdata[i]) / 2);
        }
        break;
    case 4: /* Paeth */
        for (i = 0; i < len; i++) {
            int a = i >= filter_bpp ? data[i - filter_bpp] : 0;
            int b = pdata[i];
            int c = i >= filter_bpp ? pdata[i - filter_bpp] : 0;
            data[i] = (uint8_t)(data[i] + paeth_pred(a, b, c));
        }
        break;
    default:
        return false;
    }
    return true;
}

/* One packed sample of `depth` bits at pixel sx (MSB first). */
static uint32_t png_bits(const uint8_t *data, uint32_t sx, int depth)
{
    uint32_t bitpos = sx * (uint32_t)depth;
    uint8_t byte = data[bitpos >> 3];
    int shift = 8 - depth - (int)(bitpos & 7);
    return (byte >> shift) & ((1u << depth) - 1);
}

/* Grey sample -> 0..255 (depth 16 uses the high byte). */
static uint8_t png_gray(png_dec_t *d, const uint8_t *data, uint32_t sx)
{
    switch (d->bitdepth) {
    case 1:
        return (uint8_t)(png_bits(data, sx, 1) * 255);
    case 2:
        return (uint8_t)(png_bits(data, sx, 2) * 85);
    case 4:
        return (uint8_t)(png_bits(data, sx, 4) * 17);
    case 8:
        return data[sx];
    default: /* 16 */
        return data[sx * 2];
    }
}

/* Palette index (depth 8 is a plain byte). */
static uint32_t png_index(png_dec_t *d, const uint8_t *data, uint32_t sx)
{
    if (d->bitdepth == 8) return data[sx];
    return png_bits(data, sx, d->bitdepth);
}

/* One source pixel as RGB565 (native little-endian, like the JPEG
 * viewer's output: LVGL wants it unswapped). Alpha is ignored. */
static uint16_t png_pixel(png_dec_t *d, const uint8_t *data, uint32_t sx)
{
    uint8_t r, g, b;
    switch (d->colortype) {
    case 0: /* grey */
        r = g = b = png_gray(d, data, sx);
        break;
    case 2: /* RGB */
        if (d->bitdepth == 16) {
            r = data[sx * 6];
            g = data[sx * 6 + 2];
            b = data[sx * 6 + 4];
        } else {
            r = data[sx * 3];
            g = data[sx * 3 + 1];
            b = data[sx * 3 + 2];
        }
        break;
    case 3: { /* palette */
        uint32_t idx = png_index(d, data, sx);
        if (idx >= (uint32_t)d->palette_n) {
            r = g = b = 0; /* bad index: black, never crash */
        } else {
            r = d->palette[idx * 3];
            g = d->palette[idx * 3 + 1];
            b = d->palette[idx * 3 + 2];
        }
        break;
    }
    case 4: /* grey + alpha */
        r = g = b = (d->bitdepth == 16) ? data[sx * 4] : data[sx * 2];
        break;
    default: /* 6: RGBA */
        if (d->bitdepth == 16) {
            r = data[sx * 8];
            g = data[sx * 8 + 2];
            b = data[sx * 8 + 4];
        } else {
            r = data[sx * 4];
            g = data[sx * 4 + 1];
            b = data[sx * 4 + 2];
        }
        break;
    }
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

/* Convert one unfiltered row into the target. Same source->target rect
 * mapping as the JPEG viewer's output callback, so down- and up-scaling
 * leave no holes; when the image already fits, the row is written
 * directly (no rect math). */
static void png_convert_row(png_dec_t *d, const uint8_t *data)
{
    int sy = (int)d->rows_done;
    if (d->tw == (int)d->w && d->th == (int)d->h) {
        uint16_t *row = d->target + (size_t)sy * d->tw;
        for (uint32_t sx = 0; sx < d->w; sx++)
            row[sx] = png_pixel(d, data, sx);
        return;
    }
    int ty0 = sy * d->th / (int)d->h;
    int ty1 = (sy + 1) * d->th / (int)d->h;
    if (ty1 <= ty0) ty1 = ty0 + 1;
    if (ty1 > d->th) ty1 = d->th;
    for (uint32_t sx = 0; sx < d->w; sx++) {
        int tx0 = (int)(sx * (uint32_t)d->tw / d->w);
        int tx1 = (int)((sx + 1) * (uint32_t)d->tw / d->w);
        if (tx1 <= tx0) tx1 = tx0 + 1;
        if (tx1 > d->tw) tx1 = d->tw;
        uint16_t px = png_pixel(d, data, sx);
        for (int ty = ty0; ty < ty1; ty++) {
            uint16_t *row = d->target + (size_t)ty * d->tw;
            for (int tx = tx0; tx < tx1; tx++) row[tx] = px;
        }
    }
}

/* Drain every byte inflate produced out of the ring into the row-assembly
 * buffer, converting each row as soon as it is complete. The partial row
 * is copied out too: inflate always writes a full window up to the ring
 * end, so any byte left in the ring when the next call starts would be
 * overwritten by it (the writer laps the reader) - on a wide image that
 * corrupts the next row's filter byte and the decode fails as "corrupt".
 * Draining everything after each call leaves nothing pending, so the
 * next window can never lap the reader. Returns false on a bad filter
 * type. */
static bool png_drain(png_dec_t *d)
{
    while (d->produced > d->consumed && d->rows_done < d->h) {
        size_t avail = (size_t)(d->produced - d->consumed);
        size_t off = (size_t)(d->consumed & (PNG_RING_BYTES - 1));
        size_t first = PNG_RING_BYTES - off;
        size_t want = d->row_bytes - d->cur_len;
        size_t n = avail < want ? avail : want;
        if (n > first) n = first; /* one memcpy never crosses the ring end */
        memcpy(d->cur + d->cur_len, d->ring + off, n);
        d->consumed += n;
        d->cur_len += n;
        if (d->cur_len == d->row_bytes) {
            if (!png_unfilter(d->cur, d->prev, d->row_bytes, d->filter_bpp))
                return false;
            png_convert_row(d, d->cur + 1);
            d->rows_done++;
            /* The next row filters against this one. */
            uint8_t *tmp = d->prev;
            d->prev = d->cur;
            d->cur = tmp;
            d->cur_len = 0;
        }
    }
    return true;
}

/* Feed one IDAT chunk's `len` bytes through zlib inflate. Consumes the whole
 * chunk (draining it once the stream is done) unless the image is
 * complete first, in which case it returns at once and the caller
 * stops reading the file. Returns false on truncation or inflate
 * failure. */
static bool png_feed_idat(png_dec_t *d, uint32_t len)
{
    uint32_t remaining = len;
    while (remaining > 0) {
        size_t want = remaining < PNG_IN_BYTES ? remaining : PNG_IN_BYTES;
        size_t got = fread(d->inbuf, 1, want, d->f);
        if (got == 0) return false;
        remaining -= (uint32_t)got;
        if (d->stream_done) continue; /* stream finished: drain the chunk */
        size_t in_off = 0;
        while (in_off < got) {
            size_t in_size = got - in_off;
            size_t out_off = (size_t)(d->produced & (PNG_RING_BYTES - 1));
            size_t out_size = PNG_RING_BYTES - out_off;
            {
                bool bad = !d->ring || !d->inbuf || !d->cur || !d->prev ||
                           !d->target;
#ifndef MUSE_PNG_HOST
                bad = bad ||
                      (uintptr_t)d->ring < 0x3C000000u ||
                      (uintptr_t)d->ring >= 0x3C800000u ||
                      (uintptr_t)d->inbuf < 0x3C000000u ||
                      (uintptr_t)d->inbuf >= 0x3C800000u ||
                      (uintptr_t)d->cur < 0x3C000000u ||
                      (uintptr_t)d->cur >= 0x3C800000u ||
                      (uintptr_t)d->prev < 0x3C000000u ||
                      (uintptr_t)d->prev >= 0x3C800000u ||
                      (uintptr_t)d->target < 0x3C000000u ||
                      (uintptr_t)d->target >= 0x3C800000u;
#endif
                if (bad) {
                    PNG_LOGE("bad ptr d=%p ring=%p inbuf=%p cur=%p prev=%p target=%p rows=%lu",
                             (void *)d, (void *)d->ring, (void *)d->inbuf,
                             (void *)d->cur, (void *)d->prev,
                             (void *)d->target,
                             (unsigned long)d->rows_done);
                    return false;
                }
            }
            d->zs.next_in = d->inbuf + in_off;
            d->zs.avail_in = (uInt)in_size;
            d->zs.next_out = d->ring + out_off;
            d->zs.avail_out = (uInt)out_size;
            int zret = inflate(&d->zs, Z_NO_FLUSH);
            size_t in_used = in_size - d->zs.avail_in;
            size_t out_made = out_size - d->zs.avail_out;
            in_off += in_used;
            d->produced += out_made;
            if (!png_drain(d)) return false; /* bad filter type */
            if (zret == Z_DATA_ERROR || zret == Z_MEM_ERROR ||
                zret == Z_NEED_DICT)
                return false; /* corrupt stream / bad adler */
            if (zret == Z_STREAM_END) {
                d->stream_done = true;
                break; /* drain the rest of this chunk below */
            }
            if (d->rows_done == d->h) return true; /* image complete */
            if (in_used == 0 && out_made == 0) break; /* no progress: refill */
        }
    }
    return true;
}

static void png_free_all(png_dec_t *d)
{
    if (d->zs_init) {
        inflateEnd(&d->zs);
        d->zs_init = false;
    }
    if (d->target) png_free(d->target);
    if (d->ring) png_free(d->ring);
    if (d->inbuf) png_free(d->inbuf);
    if (d->cur) png_free(d->cur);
    if (d->prev) png_free(d->prev);
}

int muse_png_decode(FILE *f, int max_w, int max_h,
                    uint16_t **out_pixels, int *out_w, int *out_h,
                    const char **err)
{
    *out_pixels = NULL;
    if (!f) {
        *err = ERR_NO_FILE;
        return -1;
    }
    /* 2026-11-29: the decoder state lives in PSRAM (png_malloc).
     * It was briefly moved to internal RAM as a diagnostic (16:20
     * build) to test whether the heap corruption after the first
     * tinfl call follows the state; it did not fix the crash. The
     * stored-block test then proved the bug was inside tinfl's
     * Huffman decoding (the uncompressed PNG opened fine), so tinfl
     * was replaced by zlib inflate (see the note at the top). The
     * z_stream itself is small; its 32 KB window is allocated by
     * inflateInit into PSRAM via png_zalloc. Internal RAM stays too
     * tight and fragmented for a multi-KB state block. */
    png_dec_t *d = png_malloc(sizeof(*d));
    if (!d) {
        *err = ERR_NO_MEM;
        return -1;
    }
    memset(d, 0, sizeof(*d));
    d->f = f;
    d->colortype = -1;

    uint8_t sig[8];
    if (fread(sig, 1, sizeof(sig), f) != sizeof(sig) ||
        memcmp(sig, PNG_SIG, sizeof(sig)) != 0) {
        *err = ERR_NOT_PNG;
        return -1;
    }

    bool have_ihdr = false;
    bool ok = false;
    while (!d->stream_done && (!have_ihdr || d->rows_done < d->h)) {
        uint8_t hdr[8];
        if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
            *err = ERR_CORRUPT; /* EOF before the image is complete */
            goto done;
        }
        uint32_t len = rd32be(hdr);
        char type[5];
        memcpy(type, hdr + 4, 4);
        type[4] = '\0';

        if (memcmp(type, "IHDR", 4) == 0) {
            if (have_ihdr || len != 13) {
                *err = ERR_CORRUPT;
                goto done;
            }
            uint8_t ihdr[13];
            if (fread(ihdr, 1, sizeof(ihdr), f) != sizeof(ihdr)) {
                *err = ERR_CORRUPT;
                goto done;
            }
            if (!skip_bytes(f, 4)) { /* CRC */
                *err = ERR_CORRUPT;
                goto done;
            }
            d->w = rd32be(ihdr);
            d->h = rd32be(ihdr + 4);
            d->bitdepth = ihdr[8];
            d->colortype = ihdr[9];
            if (ihdr[10] != 0 || ihdr[11] != 0) { /* compression/filter */
                *err = ERR_CORRUPT;
                goto done;
            }
            if (d->w == 0 || d->h == 0) {
                *err = ERR_CORRUPT;
                goto done;
            }
            if (d->w > PNG_MAX_W) {
                *err = ERR_TOO_WIDE;
                goto done;
            }
            if (d->h > PNG_MAX_H) {
                *err = ERR_TOO_TALL;
                goto done;
            }
            if (ihdr[12] == 1) {
                *err = ERR_INTERLACED;
                goto done;
            }
            if (ihdr[12] != 0) {
                *err = ERR_CORRUPT;
                goto done;
            }
            switch (d->colortype) {
            case 0:
                d->channels = 1;
                if (d->bitdepth != 1 && d->bitdepth != 2 &&
                    d->bitdepth != 4 && d->bitdepth != 8 &&
                    d->bitdepth != 16) {
                    *err = ERR_CORRUPT;
                    goto done;
                }
                break;
            case 2:
                d->channels = 3;
                if (d->bitdepth != 8 && d->bitdepth != 16) {
                    *err = ERR_CORRUPT;
                    goto done;
                }
                break;
            case 3:
                d->channels = 1;
                if (d->bitdepth != 1 && d->bitdepth != 2 &&
                    d->bitdepth != 4 && d->bitdepth != 8) {
                    *err = ERR_CORRUPT;
                    goto done;
                }
                break;
            case 4:
                d->channels = 2;
                if (d->bitdepth != 8 && d->bitdepth != 16) {
                    *err = ERR_CORRUPT;
                    goto done;
                }
                break;
            case 6:
                d->channels = 4;
                if (d->bitdepth != 8 && d->bitdepth != 16) {
                    *err = ERR_CORRUPT;
                    goto done;
                }
                break;
            default:
                *err = ERR_CORRUPT;
                goto done;
            }
            /* Geometry + buffers. */
            d->row_bytes = 1 + ((size_t)d->w * d->channels * d->bitdepth + 7) / 8;
            d->filter_bpp = ((size_t)d->channels * d->bitdepth + 7) / 8;
            if (d->filter_bpp < 1) d->filter_bpp = 1;
            if (d->w > (uint32_t)max_w || d->h > (uint32_t)max_h) {
                if ((int)d->w * max_h > (int)d->h * max_w) {
                    d->tw = max_w;
                    d->th = (int)d->h * max_w / (int)d->w;
                } else {
                    d->th = max_h;
                    d->tw = (int)d->w * max_h / (int)d->h;
                }
            } else {
                d->tw = (int)d->w;
                d->th = (int)d->h;
            }
            if (d->tw < 1) d->tw = 1;
            if (d->th < 1) d->th = 1;
            d->target = png_malloc((size_t)d->tw * d->th * 2);
            d->ring = png_malloc(PNG_RING_BYTES);
            d->inbuf = png_malloc(PNG_IN_BYTES);
            d->cur = png_malloc(d->row_bytes);
            d->prev = png_malloc(d->row_bytes);
            if (!d->target || !d->ring || !d->inbuf || !d->cur || !d->prev) {
                *err = ERR_NO_MEM;
                goto done;
            }
            memset(d->prev, 0, d->row_bytes);
            /* zlib inflate: parses the zlib header itself (IDAT data
             * is a zlib stream) and verifies the Adler-32 at the end.
             * Its window lives in PSRAM via png_zalloc. */
            d->zs.zalloc = png_zalloc;
            d->zs.zfree = png_zfree;
            d->zs.opaque = Z_NULL;
            if (inflateInit(&d->zs) != Z_OK) {
                *err = ERR_NO_MEM;
                goto done;
            }
            d->zs_init = true;
            have_ihdr = true;
        } else if (memcmp(type, "PLTE", 4) == 0) {
            if (!have_ihdr || len > 768 || len % 3 != 0) {
                *err = ERR_CORRUPT;
                goto done;
            }
            if (fread(d->palette, 1, len, f) != len) {
                *err = ERR_CORRUPT;
                goto done;
            }
            if (!skip_bytes(f, 4)) { /* CRC */
                *err = ERR_CORRUPT;
                goto done;
            }
            d->palette_n = (int)len / 3;
        } else if (memcmp(type, "IDAT", 4) == 0) {
            if (!have_ihdr) {
                *err = ERR_CORRUPT;
                goto done;
            }
            if (d->colortype == 3 && d->palette_n == 0) {
                *err = ERR_CORRUPT; /* palette image without a palette */
                goto done;
            }
            if (!png_feed_idat(d, len)) {
                *err = ERR_CORRUPT;
                goto done;
            }
            if (d->rows_done == d->h) {
                ok = true;
                break; /* image complete: file position no longer matters */
            }
            if (!skip_bytes(f, 4)) { /* CRC */
                *err = ERR_CORRUPT;
                goto done;
            }
        } else if (memcmp(type, "IEND", 4) == 0) {
            break; /* rows complete or truncated; decided below */
        } else {
            if (!skip_bytes(f, len) || !skip_bytes(f, 4)) { /* data + CRC */
                *err = ERR_CORRUPT;
                goto done;
            }
        }
    }

    /* rows_done can only reach exactly h: the drain stops there. If it
     * is ever greater, the decoder state was corrupted mid-decode (seen
     * on device: rows_done came back huge and the success path then
     * stored through a smashed output pointer), so fail cleanly. */
    if (d->rows_done == d->h && have_ihdr) {
        ok = true;
    } else if (!ok) {
        *err = ERR_CORRUPT;
    }

done:
    if (ok) {
        *out_pixels = d->target;
        *out_w = d->tw;
        *out_h = d->th;
        /* Free everything except the target the caller owns. */
        d->target = NULL;
        png_free_all(d);
        png_free(d);
        return 0;
    }
    png_free_all(d);
    png_free(d);
    return -1;
}
