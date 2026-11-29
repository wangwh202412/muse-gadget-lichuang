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

/* On-device JPEG viewer + MP3 player for the TF page. See muse_tf_media.h. */

#include "muse_tf_media.h"

#include <ctype.h>
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "rom/tjpgd.h"

#include "minimp3.h"
#include "muse_audio.h"
#include "muse_png.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_tf.h"
#include "muse_voice.h"

static const char *TAG = "muse_tf_media";

#define COL_BG      0x0a141f
#define COL_TEXT    0xffffff
#define COL_DIM     0x9db4c0
#define COL_PANEL   0x14304a
#define COL_ACCENT  0x4da6ff
#define COL_LINE    0x2a4a66

#define TF_DISP_W 320
#define TF_DISP_H 240

static lv_obj_t *s_list;
static bool s_active;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static bool has_ext(const char *path, const char *ext)
{
    size_t pl = strlen(path), el = strlen(ext);
    if (pl <= el) return false;
    const char *e = path + pl - el;
    for (size_t i = 0; i < el; i++) {
        if (tolower((unsigned char)e[i]) != tolower((unsigned char)ext[i]))
            return false;
    }
    return true;
}

static lv_obj_t *media_label(lv_obj_t *parent, const lv_font_t *font,
                             uint32_t color, int x, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, muse_tf_font(font), 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_pos(l, x, y);
    lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return l;
}

/* A button with a centered label (CJK-capable font). */
static lv_obj_t *media_button(lv_obj_t *parent, int x, int y, int w, int h,
                              const char *text, const lv_font_t *font,
                              uint32_t bg)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
    lv_obj_set_style_radius(b, 6, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, muse_tf_font(font), 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
}

/* ------------------------------------------------------------------ */
/* JPEG viewer                                                         */
/* ------------------------------------------------------------------ */

#define JPEG_POOL_BYTES 3100   /* same work-area size main/image_fetch.c uses */

/* Decode context: streams the file through TJpgDec and maps each MCU
 * rectangle straight into the final RGB565 target buffer (native
 * little-endian, as LVGL wants it -- unlike image_fetch's draw_rect
 * path, which byte-swaps for a raw LCD write). Each source pixel
 * fills the target rectangle it covers, so both down- and up-scaling
 * land without holes. */
typedef struct {
    FILE *f;
    uint16_t *target;
    int tw, th;   /* target size */
    int sw, sh;   /* decoded (TJpgDec-scaled) size */
} jpeg_ctx_t;

static UINT jpeg_in(JDEC *jd, BYTE *buf, UINT len)
{
    jpeg_ctx_t *c = jd->device;
    if (buf) {
        return (UINT)fread(buf, 1, len, c->f);
    }
    /* Skip: read and discard through a scratch buffer. */
    uint8_t tmp[256];
    UINT skipped = 0;
    while (skipped < len) {
        UINT chunk = len - skipped;
        if (chunk > sizeof(tmp)) chunk = sizeof(tmp);
        size_t n = fread(tmp, 1, chunk, c->f);
        if (n == 0) break;
        skipped += (UINT)n;
    }
    return skipped;
}

static UINT jpeg_out(JDEC *jd, void *bitmap, JRECT *rect)
{
    jpeg_ctx_t *c = jd->device;
    int w = rect->right - rect->left + 1;
    int h = rect->bottom - rect->top + 1;
    if (w <= 0 || h <= 0 || w * h > 256) return 0;
    const uint8_t *rgb = bitmap;
    for (int y = 0; y < h; y++) {
        int sy = rect->top + y;
        int ty0 = sy * c->th / c->sh;
        int ty1 = (sy + 1) * c->th / c->sh;
        if (ty1 <= ty0) ty1 = ty0 + 1;
        if (ty1 > c->th) ty1 = c->th;
        for (int x = 0; x < w; x++) {
            int sx = rect->left + x;
            int tx0 = sx * c->tw / c->sw;
            int tx1 = (sx + 1) * c->tw / c->sw;
            if (tx1 <= tx0) tx1 = tx0 + 1;
            if (tx1 > c->tw) tx1 = c->tw;
            const uint8_t *p = rgb + (y * w + x) * 3;
            uint16_t px = (uint16_t)(((p[0] & 0xF8) << 8) |
                                     ((p[1] & 0xFC) << 3) |
                                     (p[2] >> 3));
            for (int ty = ty0; ty < ty1; ty++) {
                uint16_t *row = c->target + (size_t)ty * c->tw;
                for (int tx = tx0; tx < tx1; tx++) row[tx] = px;
            }
        }
    }
    return 1;
}

typedef struct {
    char path[512];
    uint32_t gen;
} jpeg_job_t;

typedef struct {
    uint32_t gen;
    uint16_t *target;   /* PSRAM RGB565, NULL on error */
    int tw, th;
    const char *err;
} view_done_t;

static lv_obj_t *s_view;        /* full-tile overlay */
static lv_obj_t *s_view_img;
static lv_obj_t *s_view_msg;    /* loading / error label */
static lv_image_dsc_t s_view_dsc;
static uint16_t *s_view_buf;    /* shown buffer, freed on close */
static uint32_t s_view_gen;     /* bumped on open/close: stale decodes drop */
static bool s_view_open;

static void view_done_async(void *arg)
{
    view_done_t *done = arg;
    if (done->gen != s_view_gen || !s_view_open) {
        /* Viewer closed (or a newer image opened) while decoding. */
        heap_caps_free(done->target);
        free(done);
        return;
    }
    if (done->err || !done->target) {
        lv_label_set_text(s_view_msg, done->err ? done->err : "打不开这张图片");
        lv_obj_clear_flag(s_view_msg, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_view_img, LV_OBJ_FLAG_HIDDEN);
    } else {
        if (s_view_buf) heap_caps_free(s_view_buf);
        s_view_buf = done->target;
        s_view_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_view_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_view_dsc.header.w = done->tw;
        s_view_dsc.header.h = done->th;
        s_view_dsc.header.stride = done->tw * 2;
        s_view_dsc.data_size = (size_t)done->tw * done->th * 2;
        s_view_dsc.data = (const uint8_t *)s_view_buf;
        lv_image_set_src(s_view_img, &s_view_dsc);
        lv_obj_set_pos(s_view_img, (TF_DISP_W - done->tw) / 2,
                       (TF_DISP_H - done->th) / 2);
        lv_obj_clear_flag(s_view_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_view_msg, LV_OBJ_FLAG_HIDDEN);
    }
    free(done);
}

static void jpeg_task(void *arg)
{
    jpeg_job_t *job = arg;
    uint32_t gen = job->gen;
    view_done_t *done = malloc(sizeof(*done));
    if (!done) {
        free(job);
        vTaskDelete(NULL);
    }
    done->gen = gen;
    done->target = NULL;
    done->tw = 0;
    done->th = 0;
    done->err = NULL;

    FILE *f = fopen(job->path, "rb");
    if (!f) {
        done->err = "打不开这个文件";
        goto out;
    }
    void *pool = heap_caps_malloc(JPEG_POOL_BYTES,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pool) {
        done->err = "内存不足";
        fclose(f);
        goto out;
    }
    {
        jpeg_ctx_t ctx = {.f = f, .target = NULL};
        JDEC jd = {0};
        JRESULT rc = jd_prepare(&jd, jpeg_in, pool, JPEG_POOL_BYTES, &ctx);
        if (rc != JDR_OK) {
            done->err = "不是 JPEG 文件";
        } else {
            /* Aspect-fit into the 320x240 tile. */
            int tw, th;
            if (jd.width > TF_DISP_W || jd.height > TF_DISP_H) {
                if ((int)jd.width * TF_DISP_H > (int)jd.height * TF_DISP_W) {
                    tw = TF_DISP_W;
                    th = (int)jd.height * TF_DISP_W / (int)jd.width;
                } else {
                    th = TF_DISP_H;
                    tw = (int)jd.width * TF_DISP_H / (int)jd.height;
                }
            } else {
                tw = (int)jd.width;
                th = (int)jd.height;
            }
            /* Decode at the smallest TJpgDec scale (1, 1/2, 1/4, 1/8)
             * whose output is at most ~2x the target: less MCU work,
             * and the output callback downsamples the rest. */
            uint8_t scale = 0;
            while (scale < 3 &&
                   ((jd.width >> scale) > TF_DISP_W * 2 ||
                    (jd.height >> scale) > TF_DISP_H * 2))
                scale++;
            ctx.sw = (int)jd.width >> scale;
            ctx.sh = (int)jd.height >> scale;
            ctx.tw = tw;
            ctx.th = th;
            uint16_t *target = heap_caps_malloc((size_t)tw * th * 2,
                                                MALLOC_CAP_SPIRAM |
                                                    MALLOC_CAP_8BIT);
            if (!target) {
                done->err = "内存不足";
            } else {
                ctx.target = target;
                rc = jd_decomp(&jd, jpeg_out, scale);
                if (rc != JDR_OK) {
                    heap_caps_free(target);
                    done->err = (rc == JDR_FMT3)
                        ? "不支持渐进式 JPEG，请用标准 JPEG"
                        : "图片损坏或格式不对";
                } else {
                    done->target = target;
                    done->tw = tw;
                    done->th = th;
                }
            }
        }
        heap_caps_free(pool);
        fclose(f);
    }
out:
    free(job);
    ESP_LOGI(TAG, "jpeg done: gen=%lu err=%s", (unsigned long)gen,
             done->err ? done->err : "ok");
    lv_async_call(view_done_async, done);
    vTaskDelete(NULL);
}

static void media_close_viewer(void)
{
    if (!s_view_open) return;
    s_view_open = false;
    s_view_gen++;   /* a decode still running drops its result */
    lv_obj_add_flag(s_view, LV_OBJ_FLAG_HIDDEN);
    if (s_view_buf) {
        heap_caps_free(s_view_buf);
        s_view_buf = NULL;
    }
}

static void on_view_click(lv_event_t *e)
{
    (void)e;
    media_close_viewer();
}

static bool jpeg_open(const char *path)
{
    s_view_gen++;
    s_view_open = true;
    lv_label_set_text(s_view_msg, "正在打开...");
    lv_obj_clear_flag(s_view_msg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_view_img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_view);
    jpeg_job_t *job = malloc(sizeof(*job));
    if (!job) {
        lv_label_set_text(s_view_msg, "内存不足");
        return true;
    }
    snprintf(job->path, sizeof(job->path), "%s", path);
    job->gen = s_view_gen;
    if (xTaskCreateWithCaps(jpeg_task, "tf_jpeg", 16384, job, 5, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        free(job);
        lv_label_set_text(s_view_msg, "内存不足");
    }
    return true;
}

typedef struct {
    char path[512];
    uint32_t gen;
} png_job_t;

static void png_task(void *arg)
{
    png_job_t *job = arg;
    uint32_t gen = job->gen;
    view_done_t *done = malloc(sizeof(*done));
    if (!done) {
        free(job);
        vTaskDelete(NULL);
    }
    done->gen = gen;
    done->target = NULL;
    done->tw = 0;
    done->th = 0;
    done->err = NULL;

    FILE *f = fopen(job->path, "rb");
    if (!f) {
        done->err = "打不开这个文件";
    } else {
        const char *err = NULL;
        uint16_t *pixels = NULL;
        int tw = 0, th = 0;
        if (muse_png_decode(f, TF_DISP_W, TF_DISP_H, &pixels, &tw, &th,
                            &err) != 0) {
            done->err = err ? err : "图片损坏或格式不对";
        } else {
            done->target = pixels;
            done->tw = tw;
            done->th = th;
        }
        fclose(f);
    }
    free(job);
    ESP_LOGI(TAG, "png done: gen=%lu err=%s stack free %u bytes",
             (unsigned long)gen, done->err ? done->err : "ok",
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    lv_async_call(view_done_async, done);
    vTaskDelete(NULL);
}

static bool png_open(const char *path)
{
    s_view_gen++;
    s_view_open = true;
    lv_label_set_text(s_view_msg, "正在打开...");
    lv_obj_clear_flag(s_view_msg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_view_img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_view);
    png_job_t *job = malloc(sizeof(*job));
    if (!job) {
        lv_label_set_text(s_view_msg, "内存不足");
        return true;
    }
    snprintf(job->path, sizeof(job->path), "%s", path);
    job->gen = s_view_gen;
    if (xTaskCreateWithCaps(png_task, "tf_png", 16384, job, 5, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        free(job);
        lv_label_set_text(s_view_msg, "内存不足");
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* MP3 player                                                          */
/* ------------------------------------------------------------------ */

#define MP3_IN_BYTES 8192    /* compressed input buffer */
#define MP3_MONO_CAP 8192    /* mono resample input, samples */
#define MP3_NAME_MAX 128
#define MP3_LIST_MAX 64      /* playlist entries (names live in PSRAM) */

typedef struct {
    char path[512];
    uint32_t gen;
} mp3_job_t;

typedef struct {
    uint32_t gen;
    bool finished;   /* the file played to its end (not stopped) */
} mp3_done_t;

static lv_obj_t *s_play_bar;
static lv_obj_t *s_play_lbl;
static lv_obj_t *s_play_prog;
static volatile TaskHandle_t s_mp3_task;   /* read on the LVGL task, cleared by the player task */
static volatile bool s_mp3_stop;
static volatile bool s_mp3_paused;
static volatile uint32_t s_mp3_gen;
static volatile uint32_t s_mp3_bytes;  /* compressed bytes read */
static volatile uint32_t s_mp3_total;  /* file size */
static volatile uint32_t s_mp3_out;    /* 16 kHz samples written */
static volatile bool s_mp3_playing;
static volatile uint32_t s_mp3_hz;     /* first frame's sample rate */
static volatile int s_mp3_ch;          /* first frame's channel count */
static volatile uint32_t s_mp3_bitrate; /* first frame's kbps (0: unknown) */
static char s_mp3_name[MP3_NAME_MAX];

/* Playlist: the .mp3 files in the directory of the playing file,
 * strcasecmp-sorted like the TF list. Names live in PSRAM (16 KB). */
static char (*s_pl_names)[256];
static char s_pl_dir[512];
static int s_pl_count;
static int s_pl_idx;

/* Player overlay (full tile, above the list). */
static lv_obj_t *s_player;
static lv_obj_t *s_pl_name;    /* song name, scrolling */
static lv_obj_t *s_pl_sub;     /* track position + format */
static lv_obj_t *s_pl_prog;    /* progress bar */
static lv_obj_t *s_pl_el;      /* elapsed time */
static lv_obj_t *s_pl_tot;     /* total time (estimate) */
static lv_obj_t *s_pl_toggle;  /* play/pause button */
static lv_obj_t *s_pl_toggle_lbl;
static lv_obj_t *s_pl_vol;     /* volume slider */
static lv_obj_t *s_pl_vol_lbl; /* "音量 80%" */
static bool s_vol_dragging;

static bool mp3_start(const char *path, const char *name);
static bool mp3_next(int delta);
static void player_show(void);
static void player_hide(void);

static void mp3_show_bar(void)
{
    if (!s_play_bar) return;
    lv_obj_set_size(s_list, 304, 92);
    lv_obj_clear_flag(s_play_bar, LV_OBJ_FLAG_HIDDEN);
}

static void mp3_hide_bar(void)
{
    if (!s_play_bar) return;
    lv_obj_add_flag(s_play_bar, LV_OBJ_FLAG_HIDDEN);
    if (s_list) lv_obj_set_size(s_list, 304, 132);
}

static void player_show(void)
{
    if (!s_player) return;
    /* Show first: the name label's scroll animation only starts while
     * it is visible, so set the text after this. */
    lv_obj_clear_flag(s_player, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_player);
    char disp[MP3_NAME_MAX];
    muse_tf_sanitize_name(disp, sizeof(disp), s_mp3_name);
    lv_label_set_text(s_pl_name, disp);
    lv_label_set_text(s_pl_toggle_lbl, s_mp3_paused ? "播放" : "暂停");
    if (s_pl_vol) {
        lv_slider_set_value(s_pl_vol, muse_settings_volume(), LV_ANIM_OFF);
        char buf[16];
        snprintf(buf, sizeof(buf), "音量 %d%%", muse_settings_volume());
        lv_label_set_text(s_pl_vol_lbl, buf);
    }
}

static void player_hide(void)
{
    if (!s_player) return;
    lv_obj_add_flag(s_player, LV_OBJ_FLAG_HIDDEN);
}

static void mp3_done_async(void *arg)
{
    mp3_done_t *done = arg;
    bool current = (done->gen == s_mp3_gen);
    bool next_started = false;
    /* A track that played to its end advances to the next one in
     * the same directory; a stop, a Muse interruption, or leaving
     * the tile ends playback instead. */
    if (current && done->finished && s_active) {
        next_started = mp3_next(1);
    }
    if (current && !next_started) {
        s_mp3_playing = false;
        mp3_hide_bar();
        player_hide();
    }
    free(done);
}

/* Generate up to out_cap resampled samples from the mono input.
 * Consumes input up to the read position, always keeping the last
 * sample as the interpolation anchor for the next call. */
static size_t mp3_resample(int16_t *in, size_t *mono_len, uint32_t *pos,
                           uint32_t step, int16_t *out, size_t out_cap)
{
    size_t n = 0;
    while (n < out_cap && (int)*mono_len - (int)(*pos >> 16) >= 2) {
        size_t idx = *pos >> 16;
        uint32_t frac = *pos & 0xFFFF;
        int32_t a = in[idx], b = in[idx + 1];
        out[n++] = (int16_t)(a + (((b - a) * (int32_t)frac) >> 16));
        *pos += step;
    }
    /* Drop consumed input, but keep the last sample: the next output
     * position may sit past the buffer end (large step), and the
     * anchor must stay. */
    size_t k = *pos >> 16;
    if (*mono_len > 0) {
        if (k >= *mono_len) k = *mono_len - 1;
        if (k > 0) {
            memmove(in, in + k, (*mono_len - k) * sizeof(int16_t));
            *mono_len -= k;
            *pos -= (uint32_t)k << 16;
        }
    }
    return n;
}

static void mp3_task(void *arg)
{
    mp3_job_t *job = arg;
    uint32_t gen = job->gen;
    mp3_done_t *done = malloc(sizeof(*done));
    if (!done) {
        free(job);
        vTaskDelete(NULL);
    }
    done->gen = gen;
    done->finished = false;

    FILE *f = fopen(job->path, "rb");
    uint8_t *inbuf = heap_caps_malloc(MP3_IN_BYTES,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *pcm = heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME *
                                        sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *in = heap_caps_malloc(MP3_MONO_CAP * sizeof(int16_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *out = heap_caps_malloc(MUSE_AUDIO_CHUNK * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* The decoder state is ~7 KB and mp3dec_decode_frame keeps a
     * ~15.5 KB scratch struct on the stack: both stay off the task
     * stack, and the task stack is sized for the scratch. */
    mp3dec_t *dec = heap_caps_malloc(sizeof(mp3dec_t),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!f || !inbuf || !pcm || !in || !out || !dec) {
        ESP_LOGE(TAG, "mp3 open/alloc failed");
        goto cleanup;
    }
    {
        mp3dec_init(dec);
        size_t in_off = 0, in_len = 0;   /* valid bytes in inbuf from in_off */
        bool eof = false;
        size_t mono_len = 0;
        uint32_t resamp_pos = 0;         /* 16.16 */
        uint32_t step = 0;               /* set from the first frame's hz */
        size_t out_len = 0;
        bool stopped = false;
        bool eof_done = false;   /* input exhausted: a natural finish */
        while (!stopped) {
            if (s_mp3_stop) break;
            if (s_mp3_paused) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            /* Muse started talking: stop, don't mix with the reply. */
            if (muse_state_mode(NULL) != MUSE_MODE_IDLE ||
                muse_voice_mic_live()) {
                ESP_LOGI(TAG, "mp3 stopped: Muse voice active");
                break;
            }
            if (in_len < 4096 && !eof) {
                if (in_len > 0) memmove(inbuf, inbuf + in_off, in_len);
                in_off = 0;
                size_t got = fread(inbuf + in_len, 1, MP3_IN_BYTES - in_len, f);
                s_mp3_bytes += (uint32_t)got;
                in_len += got;
                if (got == 0) eof = true;
            }
            if (in_len == 0) {
                eof_done = true;
                break;
            }
            mp3dec_frame_info_t info;
            int samples = mp3dec_decode_frame(dec, inbuf + in_off,
                                              (int)in_len, pcm, &info);
            in_off += (size_t)info.frame_bytes;
            in_len -= (size_t)info.frame_bytes;
            if (samples <= 0) {
                if (eof) {
                    eof_done = true;
                    break;
                }
                if (info.frame_bytes == 0) {
                    /* No frame found yet: wait for more data, or drop a
                     * byte if the buffer is full of junk. */
                    if (in_len >= MP3_IN_BYTES) {
                        in_off++;
                        in_len--;
                    } else {
                        vTaskDelay(pdMS_TO_TICKS(10));
                    }
                }
                continue;
            }
            if (step == 0) {
                if (info.hz <= 0) break;
                step = (uint32_t)(((uint64_t)info.hz << 16) / MUSE_AUDIO_RATE);
                s_mp3_hz = (uint32_t)info.hz;
                s_mp3_ch = info.channels;
                s_mp3_bitrate = (uint32_t)info.bitrate_kbps;
                ESP_LOGI(TAG, "mp3: %d Hz %d ch", info.hz, info.channels);
            }
            int ch = info.channels > 0 ? info.channels : 1;
            for (int i = 0; i < samples; i++) {
                if (mono_len >= MP3_MONO_CAP) break;
                int32_t v = (ch >= 2)
                    ? ((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) / 2
                    : pcm[i];
                in[mono_len++] = (int16_t)v;
            }
            while (!stopped) {
                size_t n = mp3_resample(in, &mono_len, &resamp_pos, step,
                                        out + out_len,
                                        MUSE_AUDIO_CHUNK - out_len);
                out_len += n;
                if (out_len < MUSE_AUDIO_CHUNK) break;
                if (muse_audio_write(out, MUSE_AUDIO_CHUNK) != ESP_OK) {
                    stopped = true;
                    break;
                }
                s_mp3_out += MUSE_AUDIO_CHUNK;
                out_len = 0;
                if (s_mp3_stop) {
                    stopped = true;
                    break;
                }
            }
        }
        /* Drain the tail: a few copies of the last sample give the
         * resampler the one-sample lookahead it needs to emit what
         * is left, then write the final partial chunk. */
        if (!s_mp3_stop && mono_len > 0) {
            int16_t last = in[mono_len - 1];
            for (int i = 0; i < 4 && mono_len < MP3_MONO_CAP; i++)
                in[mono_len++] = last;
            while (1) {
                size_t n = mp3_resample(in, &mono_len, &resamp_pos, step,
                                        out + out_len,
                                        MUSE_AUDIO_CHUNK - out_len);
                out_len += n;
                if (out_len < MUSE_AUDIO_CHUNK) break;
                if (muse_audio_write(out, MUSE_AUDIO_CHUNK) != ESP_OK)
                    break;
                s_mp3_out += MUSE_AUDIO_CHUNK;
                out_len = 0;
            }
            if (out_len > 0) {
                if (muse_audio_write(out, out_len) == ESP_OK)
                    s_mp3_out += (uint32_t)out_len;
            }
        }
        /* Only an exhausted input counts as a natural finish: a stop
         * or a Muse interruption must not auto-advance. */
        done->finished = eof_done && !s_mp3_stop;
    }
cleanup:
    if (f) fclose(f);
    heap_caps_free(inbuf);
    heap_caps_free(pcm);
    heap_caps_free(in);
    heap_caps_free(out);
    heap_caps_free(dec);
    free(job);
    ESP_LOGI(TAG, "mp3 done: gen=%lu, stack free %u bytes",
             (unsigned long)gen,
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    lv_async_call(mp3_done_async, done);
    s_mp3_task = NULL;
    vTaskDelete(NULL);
}

static void mp3_stop_task(void)
{
    s_mp3_stop = true;
}

static void on_play_bar_click(lv_event_t *e)
{
    /* Tap the bar itself (not the stop button) to open the player. */
    if (lv_event_get_target(e) != s_play_bar) return;
    if (!s_mp3_playing) return;
    player_show();
}

static void on_play_stop_click(lv_event_t *e)
{
    (void)e;
    mp3_stop_task();
    mp3_hide_bar();
    player_hide();
}

/* ------------------------------------------------------------------ */
/* Player overlay controls                                             */
/* ------------------------------------------------------------------ */

static void on_player_toggle_click(lv_event_t *e)
{
    (void)e;
    if (!s_mp3_playing) return;
    s_mp3_paused = !s_mp3_paused;
    lv_label_set_text(s_pl_toggle_lbl, s_mp3_paused ? "播放" : "暂停");
}

static void on_player_prev_click(lv_event_t *e)
{
    (void)e;
    (void)mp3_next(-1);
}

static void on_player_next_click(lv_event_t *e)
{
    (void)e;
    (void)mp3_next(1);
}

static void on_player_back_click(lv_event_t *e)
{
    (void)e;
    player_hide();   /* playback continues; the mini bar stays */
}

static void on_player_stop_click(lv_event_t *e)
{
    (void)e;
    mp3_stop_task();
    mp3_hide_bar();
    player_hide();
}

/* One volume for the whole device (same as the Settings slider):
 * persist it and apply it now. */
static void player_set_volume(int v)
{
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    muse_settings_set_volume(v);
    muse_audio_set_volume(v);
    if (s_pl_vol) lv_slider_set_value(s_pl_vol, v, LV_ANIM_OFF);
    if (s_pl_vol_lbl) {
        char buf[16];
        snprintf(buf, sizeof(buf), "音量 %d%%", v);
        lv_label_set_text(s_pl_vol_lbl, buf);
    }
}

static void on_vol_slider(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    player_set_volume((int)lv_slider_get_value(sl));
}

static void on_vol_slider_press(lv_event_t *e)
{
    (void)e;
    s_vol_dragging = true;
}

static void on_vol_slider_release(lv_event_t *e)
{
    (void)e;
    s_vol_dragging = false;
}

static void on_vol_minus_click(lv_event_t *e)
{
    (void)e;
    player_set_volume(muse_settings_volume() - 10);
}

static void on_vol_plus_click(lv_event_t *e)
{
    (void)e;
    player_set_volume(muse_settings_volume() + 10);
}

/* ------------------------------------------------------------------ */
/* Playlist                                                            */
/* ------------------------------------------------------------------ */

static int mp3_name_cmp(const void *a, const void *b)
{
    return strcasecmp((const char *)a, (const char *)b);
}

/* (Re)scan the directory of `path` for .mp3 files, sorted like the
 * TF list; remember where the playing file sits in it. */
static void mp3_scan_playlist(const char *path, const char *name)
{
    s_pl_count = 0;
    s_pl_idx = -1;
    if (!s_pl_names) return;
    const char *slash = strrchr(path, '/');
    size_t dlen = slash ? (size_t)(slash - path) : 0;
    if (dlen == 0 || dlen >= sizeof(s_pl_dir)) return;
    memcpy(s_pl_dir, path, dlen);
    s_pl_dir[dlen] = '\0';
    DIR *d = opendir(s_pl_dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && s_pl_count < MP3_LIST_MAX) {
        if (!has_ext(e->d_name, ".mp3")) continue;
        char full[512];
        if (snprintf(full, sizeof(full), "%s/%s", s_pl_dir, e->d_name) >=
            (int)sizeof(full))
            continue;
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        snprintf(s_pl_names[s_pl_count], 256, "%s", e->d_name);
        s_pl_count++;
    }
    closedir(d);
    qsort(s_pl_names, s_pl_count, 256, mp3_name_cmp);
    for (int i = 0; i < s_pl_count; i++) {
        if (strcmp(s_pl_names[i], name) == 0) {
            s_pl_idx = i;
            break;
        }
    }
}

/* Start the track `delta` steps away in the playlist (wraps around). */
static bool mp3_next(int delta)
{
    if (s_pl_count <= 0 || s_pl_idx < 0) return false;
    int idx = s_pl_idx + delta;
    idx %= s_pl_count;
    if (idx < 0) idx += s_pl_count;
    char full[512];
    if (snprintf(full, sizeof(full), "%s/%s", s_pl_dir,
                 s_pl_names[idx]) >= (int)sizeof(full))
        return false;
    return mp3_start(full, s_pl_names[idx]);
}

static bool mp3_start(const char *path, const char *name)
{
    /* Don't start over Muse's own audio. */
    if (muse_state_mode(NULL) != MUSE_MODE_IDLE || muse_voice_mic_live())
        return false;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    /* Stop any current playback first, and wait for its task to leave
     * the codec: two writers to muse_audio_write must never overlap. */
    mp3_stop_task();
    for (int i = 0; i < 20 && s_mp3_task; i++)
        vTaskDelay(pdMS_TO_TICKS(5));
    s_mp3_stop = false;
    s_mp3_paused = false;
    s_mp3_gen++;
    s_mp3_bytes = 0;
    s_mp3_total = (uint32_t)st.st_size;
    s_mp3_out = 0;
    s_mp3_hz = 0;
    s_mp3_ch = 0;
    s_mp3_bitrate = 0;
    snprintf(s_mp3_name, sizeof(s_mp3_name), "%s", name);
    mp3_scan_playlist(path, name);
    mp3_job_t *job = malloc(sizeof(*job));
    if (!job) return false;
    snprintf(job->path, sizeof(job->path), "%s", path);
    job->gen = s_mp3_gen;
    TaskHandle_t created = NULL;
    /* 32K stack: mp3dec_decode_frame keeps a ~15.5 KB scratch struct
     * on the stack, plus ~4 KB of synthesis locals below it. */
    if (xTaskCreateWithCaps(mp3_task, "tf_mp3", 32768, job, 5, &created,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        free(job);
        s_mp3_task = NULL;
        return false;
    }
    s_mp3_task = created;
    s_mp3_playing = true;
    mp3_show_bar();
    player_show();
    return true;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void muse_tf_media_init(lv_obj_t *tile, lv_obj_t *list)
{
    s_list = list;

    /* Now-playing bar: hidden until a file plays. It takes the bottom
     * of the tile, and the list shrinks above it. */
    s_play_bar = lv_obj_create(tile);
    lv_obj_remove_style_all(s_play_bar);
    lv_obj_set_pos(s_play_bar, 8, 196);
    lv_obj_set_size(s_play_bar, 304, 36);
    lv_obj_set_style_bg_color(s_play_bar, lv_color_hex(COL_PANEL), 0);
    lv_obj_set_style_bg_opa(s_play_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_play_bar, 6, 0);
    s_play_lbl = media_label(s_play_bar, &lv_font_montserrat_14, COL_TEXT,
                             8, 3);
    lv_obj_set_width(s_play_lbl, 216);
    lv_label_set_long_mode(s_play_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_t *stop = lv_button_create(s_play_bar);
    lv_obj_set_pos(stop, 232, 3);
    lv_obj_set_size(stop, 64, 20);
    lv_obj_set_style_bg_color(stop, lv_color_hex(0x7a2e2e), 0);
    lv_obj_set_style_radius(stop, 6, 0);
    lv_obj_t *stop_lbl = lv_label_create(stop);
    lv_obj_set_style_text_font(stop_lbl, muse_tf_font(&lv_font_montserrat_14),
                               0);
    lv_obj_set_style_text_color(stop_lbl, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(stop_lbl, "停止");
    lv_obj_center(stop_lbl);
    lv_obj_add_event_cb(stop, on_play_stop_click, LV_EVENT_CLICKED, NULL);
    s_play_prog = lv_bar_create(s_play_bar);
    lv_obj_set_pos(s_play_prog, 8, 24);
    lv_obj_set_size(s_play_prog, 288, 8);
    lv_obj_set_style_bg_color(s_play_prog, lv_color_hex(COL_LINE),
                              LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_play_prog, lv_color_hex(COL_ACCENT),
                              LV_PART_INDICATOR);
    lv_bar_set_range(s_play_prog, 0, 100);
    lv_bar_set_value(s_play_prog, 0, LV_ANIM_OFF);
    lv_obj_add_event_cb(s_play_bar, on_play_bar_click, LV_EVENT_CLICKED,
                        NULL);
    lv_obj_add_flag(s_play_bar, LV_OBJ_FLAG_HIDDEN);

    /* Image viewer overlay: full tile, black, above everything else. */
    s_view = lv_obj_create(tile);
    lv_obj_remove_style_all(s_view);
    lv_obj_set_pos(s_view, 0, 0);
    lv_obj_set_size(s_view, TF_DISP_W, TF_DISP_H);
    lv_obj_set_style_bg_color(s_view, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_view, LV_OPA_COVER, 0);
    s_view_img = lv_image_create(s_view);
    lv_obj_remove_flag(s_view_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_view_img, LV_OBJ_FLAG_HIDDEN);
    s_view_msg = media_label(s_view, &lv_font_montserrat_14, COL_TEXT, 0, 0);
    lv_obj_set_width(s_view_msg, 280);
    lv_obj_set_style_text_align(s_view_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_view_msg, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_event_cb(s_view, on_view_click, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_view, LV_OBJ_FLAG_HIDDEN);

    /* Player overlay: full tile, above the list and the mini bar. */
    s_player = lv_obj_create(tile);
    lv_obj_remove_style_all(s_player);
    lv_obj_set_pos(s_player, 0, 0);
    lv_obj_set_size(s_player, TF_DISP_W, TF_DISP_H);
    lv_obj_set_style_bg_color(s_player, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_player, LV_OPA_COVER, 0);
    s_pl_name = media_label(s_player, &lv_font_montserrat_20, COL_TEXT,
                            12, 8);
    lv_obj_set_width(s_pl_name, 296);
    /* media_label strips SCROLLABLE, but the circular scroll below
     * animates the label's content offset, which needs it back. */
    lv_obj_add_flag(s_pl_name, LV_OBJ_FLAG_SCROLLABLE);
    lv_label_set_long_mode(s_pl_name, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    s_pl_sub = media_label(s_player, &lv_font_montserrat_14, COL_DIM,
                           12, 40);
    lv_obj_set_width(s_pl_sub, 296);
    s_pl_prog = lv_bar_create(s_player);
    lv_obj_set_pos(s_pl_prog, 12, 64);
    lv_obj_set_size(s_pl_prog, 296, 10);
    lv_obj_set_style_bg_color(s_pl_prog, lv_color_hex(COL_LINE),
                              LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_pl_prog, lv_color_hex(COL_ACCENT),
                              LV_PART_INDICATOR);
    lv_bar_set_range(s_pl_prog, 0, 100);
    lv_bar_set_value(s_pl_prog, 0, LV_ANIM_OFF);
    s_pl_el = media_label(s_player, &lv_font_montserrat_14, COL_DIM, 12, 80);
    lv_obj_set_width(s_pl_el, 100);
    s_pl_tot = media_label(s_player, &lv_font_montserrat_14, COL_DIM, 208, 80);
    lv_obj_set_width(s_pl_tot, 100);
    lv_obj_set_style_text_align(s_pl_tot, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_t *prev = media_button(s_player, 12, 104, 88, 40, "上一首",
                                  &lv_font_montserrat_14, COL_PANEL);
    lv_obj_add_event_cb(prev, on_player_prev_click, LV_EVENT_CLICKED, NULL);
    s_pl_toggle = media_button(s_player, 116, 104, 88, 40, "暂停",
                               &lv_font_montserrat_14, COL_ACCENT);
    s_pl_toggle_lbl = lv_obj_get_child(s_pl_toggle, 0);
    lv_obj_add_event_cb(s_pl_toggle, on_player_toggle_click,
                        LV_EVENT_CLICKED, NULL);
    lv_obj_t *next = media_button(s_player, 220, 104, 88, 40, "下一首",
                                  &lv_font_montserrat_14, COL_PANEL);
    lv_obj_add_event_cb(next, on_player_next_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *vminus = media_button(s_player, 12, 156, 40, 28, "-",
                                    &lv_font_montserrat_14, COL_PANEL);
    lv_obj_add_event_cb(vminus, on_vol_minus_click, LV_EVENT_CLICKED, NULL);
    s_pl_vol = lv_slider_create(s_player);
    lv_obj_set_pos(s_pl_vol, 60, 158);
    lv_obj_set_size(s_pl_vol, 200, 24);
    lv_obj_set_style_bg_color(s_pl_vol, lv_color_hex(COL_LINE),
                              LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_pl_vol, lv_color_hex(COL_ACCENT),
                              LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_pl_vol, lv_color_hex(COL_TEXT),
                              LV_PART_KNOB);
    lv_slider_set_range(s_pl_vol, 0, 100);
    lv_slider_set_value(s_pl_vol, muse_settings_volume(), LV_ANIM_OFF);
    lv_obj_add_event_cb(s_pl_vol, on_vol_slider, LV_EVENT_VALUE_CHANGED,
                        NULL);
    lv_obj_add_event_cb(s_pl_vol, on_vol_slider_press, LV_EVENT_PRESSED,
                        NULL);
    lv_obj_add_event_cb(s_pl_vol, on_vol_slider_release, LV_EVENT_RELEASED,
                        NULL);
    lv_obj_t *vplus = media_button(s_player, 268, 156, 40, 28, "+",
                                   &lv_font_montserrat_14, COL_PANEL);
    lv_obj_add_event_cb(vplus, on_vol_plus_click, LV_EVENT_CLICKED, NULL);
    s_pl_vol_lbl = media_label(s_player, &lv_font_montserrat_14, COL_DIM,
                               12, 188);
    lv_obj_set_width(s_pl_vol_lbl, 296);
    lv_obj_set_style_text_align(s_pl_vol_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *back = media_button(s_player, 12, 212, 140, 24, "返回列表",
                                  &lv_font_montserrat_14, COL_PANEL);
    lv_obj_add_event_cb(back, on_player_back_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *pstop = media_button(s_player, 168, 212, 140, 24, "停止",
                                   &lv_font_montserrat_14, 0x7a2e2e);
    lv_obj_add_event_cb(pstop, on_player_stop_click, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_player, LV_OBJ_FLAG_HIDDEN);

    /* Playlist names (16 KB PSRAM); without it, prev/next just
     * does nothing. */
    s_pl_names = heap_caps_malloc(MP3_LIST_MAX * 256,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

bool muse_tf_media_open(const char *path)
{
    const char *base = strrchr(path, '/');
    const char *name = base ? base + 1 : path;
    if (has_ext(path, ".jpg") || has_ext(path, ".jpeg")) {
        return jpeg_open(path);
    }
    if (has_ext(path, ".png")) {
        return png_open(path);
    }
    if (has_ext(path, ".mp3")) {
        if (mp3_start(path, name)) return true;
        /* Already playing this file? Tapping its row stops it. */
        if (s_mp3_playing && strcmp(s_mp3_name, name) == 0) {
            mp3_stop_task();
            mp3_hide_bar();
            player_hide();
            return true;
        }
        return false;
    }
    return false;
}

void muse_tf_media_stop(void)
{
    mp3_stop_task();
    mp3_hide_bar();
    player_hide();
    media_close_viewer();
}

void muse_tf_media_tick(void)
{
    if (!s_active) return;
    if (!s_mp3_playing || !s_play_bar) return;
    char buf[192];
    unsigned el = s_mp3_out / MUSE_AUDIO_RATE;
    snprintf(buf, sizeof(buf), "%s %u:%02u | %s",
             s_mp3_paused ? "已暂停" : "播放中", el / 60, el % 60, s_mp3_name);
    lv_label_set_text(s_play_lbl, buf);
    int pct = 0;
    if (s_mp3_total > 0) {
        pct = (int)(s_mp3_bytes * 100 / s_mp3_total);
        if (pct > 100) pct = 100;
        lv_bar_set_value(s_play_prog, pct, LV_ANIM_OFF);
    }
    if (!s_player || lv_obj_has_flag(s_player, LV_OBJ_FLAG_HIDDEN)) return;
    /* Player overlay: position + format, times, progress, toggle. */
    if (s_pl_count > 0 && s_mp3_hz > 0) {
        snprintf(buf, sizeof(buf), "第 %d/%d 首 | %lu Hz %s",
                 s_pl_idx + 1, s_pl_count, (unsigned long)s_mp3_hz,
                 s_mp3_ch >= 2 ? "立体声" : "单声道");
    } else if (s_pl_count > 0) {
        snprintf(buf, sizeof(buf), "第 %d/%d 首", s_pl_idx + 1, s_pl_count);
    } else if (s_mp3_hz > 0) {
        snprintf(buf, sizeof(buf), "%lu Hz %s", (unsigned long)s_mp3_hz,
                 s_mp3_ch >= 2 ? "立体声" : "单声道");
    } else {
        buf[0] = '\0';
    }
    lv_label_set_text(s_pl_sub, buf);
    snprintf(buf, sizeof(buf), "%u:%02u", el / 60, el % 60);
    lv_label_set_text(s_pl_el, buf);
    /* Total time is an estimate from file size / first-frame bitrate
     * (VBR files drift); "--:--" until the first frame decodes. */
    if (s_mp3_bitrate > 0 && s_mp3_total > 0) {
        unsigned tot = (unsigned)((uint64_t)s_mp3_total * 8 /
                                  ((uint64_t)s_mp3_bitrate * 1000));
        snprintf(buf, sizeof(buf), "%u:%02u", tot / 60, tot % 60);
    } else {
        snprintf(buf, sizeof(buf), "--:--");
    }
    lv_label_set_text(s_pl_tot, buf);
    lv_bar_set_value(s_pl_prog, pct, LV_ANIM_OFF);
    lv_label_set_text(s_pl_toggle_lbl, s_mp3_paused ? "播放" : "暂停");
    /* Keep the slider in step with the system volume, unless the
     * user is dragging it right now. */
    if (!s_vol_dragging && s_pl_vol) {
        int v = muse_settings_volume();
        if ((int)lv_slider_get_value(s_pl_vol) != v)
            lv_slider_set_value(s_pl_vol, v, LV_ANIM_OFF);
        snprintf(buf, sizeof(buf), "音量 %d%%", v);
        lv_label_set_text(s_pl_vol_lbl, buf);
    }
}

/* The TF page marks itself active through muse_tf_set_active; the
 * media module follows the tile instead of tracking it separately. */
void muse_tf_media_set_active(bool active)
{
    s_active = active;
    if (!active) muse_tf_media_stop();
}
