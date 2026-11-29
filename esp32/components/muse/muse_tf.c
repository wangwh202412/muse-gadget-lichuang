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

/* TF card page (CONFIG_MUSE_LICHUANG_SD): a tile after the Muse face
 * that browses the TF card at /sdcard, plus an HTTP file server on
 * port 8080 behind a switch, so a computer on the same LAN can
 * browse, download, upload, create, delete, rename and text-edit
 * files from a browser. A card that answers SD init but has no FAT
 * filesystem (e.g. exFAT) can be formatted to FAT32 from the page
 * or the browser, with a two-step confirmation; the format runs as
 * a one-shot mount flag in lichuang_sd, never automatically.
 *
 * Memory discipline: the page is PSRAM-first. The directory entries
 * (128 x 264 B) live in PSRAM, the HTTP transfer buffers are PSRAM,
 * and the mount monitor task has a PSRAM stack. The only internal
 * RAM the feature takes is the httpd server task's 8 KB stack, and
 * only while the server is switched on. Nothing here touches LVGL
 * from the httpd task: the handlers only do file I/O.
 *
 * FATFS passes a caller's buffer straight to the SDMMC DMA when a
 * write is sector-aligned and at least one sector, so the upload
 * path receives into a PSRAM buffer (DMA-capable on the S3); a
 * pointer into flash would silently write zeroes. */

#include "muse_tf.h"

#include "boards/lichuang_sd.h"
#include "muse_tf_media.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char *TAG = "muse_tf";

#define COL_BG 0x0a141f
#define COL_TEXT 0xffffff
#define COL_DIM 0x9db4c0
#define COL_PANEL 0x14304a
#define COL_ACCENT 0x4da6ff
#define COL_LINE 0x2a4a66

#define TF_HTTP_PORT 8080
#define TF_CHUNK 2048 /* 2026-11-29: 4096 -> 2048. The SDMMC driver's DMA
                         * buffer for a write is the transfer size; with
                         * internal RAM fragmented (largest block often
                         * 3-8 KB) a 4 KB DMA alloc failed and uploads
                         * 500'd. A 2 KB chunk halves the DMA ask. */
#define TF_HDR_MAX 2048
#define TF_MAX_ENTRIES 128
#define TF_MAX_NAME 256
#define TF_MAX_DIR 512
#define TF_EDIT_MAX 131072 /* largest file the web text editor handles */

LV_FONT_DECLARE(muse_font_cjk_noto_16);
LV_FONT_DECLARE(muse_font_cjk_extra_16);
#define TF_CJK_FONT muse_font_cjk_noto_16

/* A Montserrat font chained to the CJK font, so file names and
 * labels that mix Latin and Chinese render (same trick as home).
 * The CJK font itself falls back to the extra-glyph font: 36 glyphs
 * Noto Sans SC has but GB2312 does not (traditional/rare hanzi,
 * Cyrillic, Greek, enclosed and symbol forms), so song names that
 * use them render instead of showing boxes. */
static const lv_font_t *tf_font(const lv_font_t *plain)
{
    static lv_font_t s_copies[8];
    static lv_font_t s_cjk_copy;
    static bool s_cjk_ready = false;
    static const lv_font_t *s_plains[8];
    if (!s_cjk_ready) {
        s_cjk_copy = TF_CJK_FONT;
        s_cjk_copy.fallback = &muse_font_cjk_extra_16;
        s_cjk_ready = true;
    }
    for (int i = 0; i < 8; i++) {
        if (s_plains[i] == plain) return &s_copies[i];
        if (!s_plains[i]) {
            s_plains[i] = plain;
            s_copies[i] = *plain;
            s_copies[i].fallback = &s_cjk_copy;
            return &s_copies[i];
        }
    }
    return plain;
}

/* Shared by the media module (player bar, viewer, player UI). */
const lv_font_t *muse_tf_font(const lv_font_t *plain)
{
    return tf_font(plain);
}

/* Drop the codepoints no device font can draw. Decodes UTF-8; a
 * combining mark (U+0300-036F) or a private-use codepoint
 * (U+E000-F8FF) is skipped, everything else is copied byte for
 * byte. A malformed byte is passed through so the string stays
 * usable. dst is always NUL-terminated. */
void muse_tf_sanitize_name(char *dst, size_t dst_len, const char *src)
{
    if (dst_len == 0) return;
    size_t di = 0;
    const unsigned char *p = (const unsigned char *)src;
    while (*p && di + 1 < dst_len) {
        uint32_t cp;
        int len;
        unsigned char b0 = p[0];
        if (b0 < 0x80) {
            cp = b0;
            len = 1;
        } else if ((b0 & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
            cp = ((uint32_t)(b0 & 0x1F) << 6) | (p[1] & 0x3F);
            len = 2;
        } else if ((b0 & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 &&
                   (p[2] & 0xC0) == 0x80) {
            cp = ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) |
                 (p[2] & 0x3F);
            len = 3;
        } else if ((b0 & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 &&
                   (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
            cp = ((uint32_t)(b0 & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
                 ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
            len = 4;
        } else {
            /* Malformed: pass the byte through and move on. */
            dst[di++] = (char)*p++;
            continue;
        }
        if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0xE000 && cp <= 0xF8FF)) {
            p += len; /* undrawable: drop it */
            continue;
        }
        if (di + (size_t)len >= dst_len) break;
        for (int i = 0; i < len; i++) dst[di++] = (char)p[i];
        p += len;
    }
    dst[di] = '\0';
}

static lv_obj_t *mk_label(lv_obj_t *parent, const lv_font_t *font,
                          uint32_t color, int x, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, tf_font(font), 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_pos(l, x, y);
    return l;
}

/* ------------------------------------------------------------------ */
/* Directory scan                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    char name[TF_MAX_NAME];
    bool is_dir;
    uint32_t size;
} tf_entry_t;

static int tf_entry_cmp(const void *a, const void *b)
{
    const tf_entry_t *ea = a, *eb = b;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    return strcasecmp(ea->name, eb->name);
}

/* Read a directory into out[0..cap). Returns the count; *truncated
 * when the directory holds more than cap entries. */
static int tf_scan(const char *dir, tf_entry_t *out, int cap, bool *truncated)
{
    if (truncated) *truncated = false;
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (n >= cap) {
            if (truncated) *truncated = true;
            break;
        }
        char full[TF_MAX_DIR];
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        snprintf(out[n].name, TF_MAX_NAME, "%s", e->d_name);
        out[n].is_dir = S_ISDIR(st.st_mode);
        out[n].size = (uint32_t)st.st_size;
        n++;
    }
    closedir(d);
    qsort(out, (size_t)n, sizeof(tf_entry_t), tf_entry_cmp);
    return n;
}

static void tf_parent_dir(char *out, size_t out_len, const char *dir)
{
    size_t len = strlen(dir);
    while (len > 1 && dir[len - 1] == '/') len--;
    size_t i = len;
    while (i > 0 && dir[i - 1] != '/') i--;
    if (i <= 1) {
        snprintf(out, out_len, "/sdcard");
        return;
    }
    size_t plen = i - 1;
    if (plen >= out_len) plen = out_len - 1;
    memcpy(out, dir, plen);
    out[plen] = '\0';
}

static void tf_fmt_size(char *buf, size_t len, uint64_t bytes)
{
    if (bytes >= 1024ULL * 1024 * 1024)
        snprintf(buf, len, "%.1fG", bytes / 1073741824.0);
    else if (bytes >= 1024ULL * 1024)
        snprintf(buf, len, "%.1fM", bytes / 1048576.0);
    else if (bytes >= 1024)
        snprintf(buf, len, "%.1fK", bytes / 1024.0);
    else
        snprintf(buf, len, "%lluB", (unsigned long long)bytes);
}

/* ------------------------------------------------------------------ */
/* URL / HTML helpers                                                  */
/* ------------------------------------------------------------------ */

static void tf_url_decode(char *dst, size_t dst_len, const char *src)
{
    size_t di = 0;
    for (size_t i = 0; src[i] && di + 1 < dst_len; i++) {
        if (src[i] == '%' && isxdigit((unsigned char)src[i + 1]) &&
            isxdigit((unsigned char)src[i + 2])) {
            int hi = src[i + 1], lo = src[i + 2];
            hi = (hi >= 'a') ? hi - 'a' + 10 : (hi >= 'A') ? hi - 'A' + 10 : hi - '0';
            lo = (lo >= 'a') ? lo - 'a' + 10 : (lo >= 'A') ? lo - 'A' + 10 : lo - '0';
            dst[di++] = (char)((hi << 4) | lo);
            i += 2;
        } else if (src[i] == '+') {
            dst[di++] = ' ';
        } else {
            dst[di++] = src[i];
        }
    }
    dst[di] = '\0';
}

static void tf_url_encode(char *dst, size_t dst_len, const char *src)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t di = 0;
    for (size_t i = 0; src[i] && di + 3 < dst_len; i++) {
        unsigned char c = (unsigned char)src[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == '~' || c == '/') {
            dst[di++] = (char)c;
        } else {
            dst[di++] = '%';
            dst[di++] = hex[c >> 4];
            dst[di++] = hex[c & 0xF];
        }
    }
    dst[di] = '\0';
}

static void tf_html_escape(char *dst, size_t dst_len, const char *src)
{
    size_t di = 0;
    for (size_t i = 0; src[i] && di + 6 < dst_len; i++) {
        switch (src[i]) {
            case '&': memcpy(dst + di, "&amp;", 5); di += 5; break;
            case '<': memcpy(dst + di, "&lt;", 4); di += 4; break;
            case '>': memcpy(dst + di, "&gt;", 4); di += 4; break;
            case '"': memcpy(dst + di, "&quot;", 6); di += 6; break;
            default: dst[di++] = src[i]; break;
        }
    }
    dst[di] = '\0';
}

/* The path must stay under /sdcard and contain no ".." component. */
static bool tf_path_is_safe(const char *path)
{
    if (strncmp(path, "/sdcard", 7) != 0) return false;
    if (path[7] != '\0' && path[7] != '/') return false;
    const char *p = path;
    while ((p = strstr(p, "..")) != NULL) {
        bool before = (p == path) || (p[-1] == '/');
        bool after = (p[2] == '\0') || (p[2] == '/');
        if (before && after) return false;
        p += 2;
    }
    return true;
}

/* A single file/folder name: no separators, not "." or "..". */
static bool tf_valid_name(const char *name)
{
    if (!name[0] || strlen(name) >= TF_MAX_NAME) return false;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return false;
    return strchr(name, '/') == NULL && strchr(name, '\\') == NULL;
}

/* dir + "/" + name into out; false when it would not fit. Written
 * with memcpy (not snprintf) so -Werror=format-truncation stays
 * quiet about the longest possible path. */
static bool tf_join_path(char *out, size_t out_len, const char *dir,
                         const char *name)
{
    size_t dl = strlen(dir), nl = strlen(name);
    if (dl + 1 + nl >= out_len) return false;
    memcpy(out, dir, dl);
    out[dl] = '/';
    memcpy(out + dl + 1, name, nl + 1);
    return true;
}

/* Recursive delete. path is one shared mutable buffer (its tail is
 * restored on the way back up), so a deep tree costs no extra
 * stack per level. Depth is capped. */
static bool tf_rm_recursive(char *path, size_t path_len, int depth)
{
    struct stat st;
    /* stat, not lstat: the IDF VFS does not implement lstat, and
     * FAT has no symlinks, so the two are equivalent here. */
    if (stat(path, &st) != 0) return false;
    if (!S_ISDIR(st.st_mode)) return remove(path) == 0;
    if (depth <= 0) return false;
    DIR *d = opendir(path);
    if (!d) return false;
    size_t base = strlen(path);
    struct dirent *e;
    bool ok = true;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (base + 1 + strlen(e->d_name) >= path_len) {
            ok = false;
            break;
        }
        path[base] = '/';
        strcpy(path + base + 1, e->d_name);
        if (!tf_rm_recursive(path, path_len, depth - 1)) ok = false;
        path[base] = '\0';
    }
    closedir(d);
    if (ok && rmdir(path) != 0) ok = false;
    return ok;
}

/* Read one URL query value into out (decoded); false when absent. */
static bool tf_query_param(httpd_req_t *req, const char *key, char *out,
                           size_t out_len)
{
    char qbuf[TF_MAX_DIR];
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) != ESP_OK)
        return false;
    char val[TF_MAX_DIR];
    if (httpd_query_key_value(qbuf, key, val, sizeof(val)) != ESP_OK)
        return false;
    tf_url_decode(out, out_len, val);
    return true;
}

/* Read one field of a small application/x-www-form-urlencoded POST
 * body into out (decoded); false when absent or the body is larger
 * than 1 KB. The body is consumed, so call at most once per request
 * (handlers that need two values take the other from the query). */
static bool tf_form_field(httpd_req_t *req, const char *key, char *out,
                          size_t out_len)
{
    if (req->content_len <= 0 || req->content_len > 1024) return false;
    char *body = heap_caps_malloc((size_t)req->content_len + 1,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body) return false;
    size_t got = 0;
    while (got < (size_t)req->content_len) {
        int n = httpd_req_recv(req, body + got,
                               (size_t)req->content_len - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    bool ok = false;
    if (got == (size_t)req->content_len) {
        body[got] = '\0';
        /* The value arrives still URL-encoded, so it can be up to
         * 3x the decoded name. */
        char val[TF_MAX_NAME * 3];
        if (httpd_query_key_value(body, key, val, sizeof(val)) == ESP_OK) {
            tf_url_decode(out, out_len, val);
            ok = true;
        }
    }
    heap_caps_free(body);
    return ok;
}

/* 302 back to the browse page of dir. */
static void tf_redirect_dir(httpd_req_t *req, const char *dir)
{
    char loc[TF_MAX_DIR + 128];
    char enc[TF_MAX_DIR + 64];
    tf_url_encode(enc, sizeof(enc), dir);
    snprintf(loc, sizeof(loc), "/?dir=%s", enc);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", loc);
    httpd_resp_send(req, NULL, 0);
}

static const char *tf_content_type(const char *path)
{
    const char *ext = strrchr(path, '.');
    if (!ext) return "application/octet-stream";
    if (!strcasecmp(ext, ".jpg") || !strcasecmp(ext, ".jpeg")) return "image/jpeg";
    if (!strcasecmp(ext, ".png")) return "image/png";
    if (!strcasecmp(ext, ".gif")) return "image/gif";
    if (!strcasecmp(ext, ".mp3")) return "audio/mpeg";
    if (!strcasecmp(ext, ".wav")) return "audio/wav";
    if (!strcasecmp(ext, ".txt")) return "text/plain; charset=utf-8";
    if (!strcasecmp(ext, ".html") || !strcasecmp(ext, ".htm"))
        return "text/html; charset=utf-8";
    if (!strcasecmp(ext, ".pdf")) return "application/pdf";
    if (!strcasecmp(ext, ".zip")) return "application/zip";
    return "application/octet-stream";
}

/* Find needle (nlen bytes) in hay[0..hlen); offset or -1. */
static long tf_memfind(const char *hay, size_t hlen, const char *needle,
                       size_t nlen)
{
    if (nlen == 0 || hlen < nlen) return -1;
    for (size_t i = 0; i + nlen <= hlen; i++) {
        if (memcmp(hay + i, needle, nlen) == 0) return (long)i;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* HTTP server                                                         */
/* ------------------------------------------------------------------ */

static httpd_handle_t s_httpd;

/* Shared page chrome for the browser UI: one inline stylesheet so
 * every page (browse, edit, unmounted) looks the same -- a centred
 * 720 px column, white cards on a light background, one button style,
 * and the table's size/ops columns right-aligned so the rows line up.
 * Sent as a fixed chunk, never through snprintf. */
static const char TF_PAGE_HEAD[] =
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<style>"
    "body{font-family:-apple-system,BlinkMacSystemFont,\"PingFang SC\",\"Hiragino Sans GB\",\"Microsoft YaHei\",sans-serif;margin:0;background:#f5f7fa;color:#1f2937;font-size:14px;line-height:1.5}"
    ".wrap{max-width:720px;margin:0 auto;padding:16px}"
    "h1{font-size:20px;margin:2px 0 4px}"
    "h3{font-size:15px;margin:0 0 10px}"
    "p{margin:0 0 10px}"
    ".card{background:#fff;border-radius:12px;padding:14px 16px;box-shadow:0 1px 3px rgba(0,0,0,.08);margin-bottom:16px}"
    ".path{color:#6b7280;font-size:13px;margin:0 0 12px;word-break:break-all}"
    ".muted{color:#6b7280;font-size:13px}"
    "table{width:100%;border-collapse:collapse}"
    "th,td{padding:9px 10px;text-align:left;border-bottom:1px solid #eef2f7;vertical-align:middle}"
    "th{color:#6b7280;font-size:12px;font-weight:600}"
    "tr:last-child td{border-bottom:none}"
    ".size{text-align:right;white-space:nowrap;color:#6b7280}"
    ".ops{text-align:right;white-space:nowrap}"
    ".name{word-break:break-all}"
    ".name a{color:#2563eb;text-decoration:none}"
    ".name a.dir{font-weight:600}"
    ".btn{display:inline-block;padding:5px 12px;border:1px solid #d1d5db;border-radius:6px;background:#fff;color:#374151;font-size:13px;cursor:pointer;text-decoration:none;line-height:1.4}"
    ".btn-primary{background:#2563eb;border-color:#2563eb;color:#fff}"
    ".btn-danger{color:#dc2626;border-color:#fecaca}"
    ".txt{padding:6px 8px;border:1px solid #d1d5db;border-radius:6px;font-size:13px;width:120px}"
    ".rowform{display:inline}"
    ".prog{height:10px;background:#e5e7eb;border-radius:5px;overflow:hidden;margin:8px 0 4px}"
    ".prog>i{display:block;height:100%;background:#2563eb;width:0%}"
    ".progtext{font-size:13px;color:#374151}"
    "textarea{width:100%;box-sizing:border-box;font-family:ui-monospace,Menlo,Consolas,monospace;font-size:13px;line-height:1.5;padding:10px;border:1px solid #d1d5db;border-radius:8px}"
    "</style>";
static const char TF_PAGE_FOOT[] = "</div></body></html>";

/* Opens a chunked HTML page: fixed head + escaped title + the .wrap
 * container. refresh_s > 0 adds a meta refresh (the formatting page
 * polls until the card mounts). */
static void tf_send_head(httpd_req_t *req, const char *esc_title,
                         int refresh_s)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr_chunk(req, TF_PAGE_HEAD);
    char tmp[1536];
    if (refresh_s > 0) {
        snprintf(tmp, sizeof(tmp),
                 "<meta http-equiv=\"refresh\" content=\"%d\">"
                 "<title>%s</title></head><body><div class=\"wrap\">",
                 refresh_s, esc_title);
    } else {
        snprintf(tmp, sizeof(tmp),
                 "<title>%s</title></head><body><div class=\"wrap\">",
                 esc_title);
    }
    httpd_resp_sendstr_chunk(req, tmp);
}

/* Page-building scratch for h_browse: ~7 KB of buffers (dir, query,
 * row cells, encoded paths). They lived on the httpd task's 8 KB stack
 * and overflowed it on the first page load (2026-11-29, 17:01 build:
 * "stack overflow in task httpd"); they now come from one PSRAM
 * allocation, freed at the end of the request. */
typedef struct {
    char dir[TF_MAX_DIR];
    char qbuf[TF_MAX_DIR];
    char val[TF_MAX_DIR];
    char tmp[1536];
    char esc_dir[1024];
    char parent[TF_MAX_DIR];
    char enc_parent[TF_MAX_DIR + 64];
    char esc_name[TF_MAX_NAME * 2];
    char enc_path[TF_MAX_DIR + 128];
    char full[TF_MAX_DIR];
    char sz[32];
    char enc_dir[TF_MAX_DIR + 64];
} tf_browse_scratch_t;

static esp_err_t h_browse(httpd_req_t *req)
{
    tf_browse_scratch_t *sc =
        heap_caps_malloc(sizeof(*sc), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!sc) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    char *dir = sc->dir;
    char *qbuf = sc->qbuf;
    char *tmp = sc->tmp;
    char *esc_dir = sc->esc_dir;
    char *enc_dir = sc->enc_dir;
    strcpy(dir, "/sdcard");
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(sc->qbuf)) == ESP_OK) {
        char *val = sc->val;
        if (httpd_query_key_value(qbuf, "dir", val, sizeof(sc->val)) == ESP_OK)
            tf_url_decode(dir, sizeof(sc->dir), val);
    }
    if (!tf_path_is_safe(dir)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad path");
        heap_caps_free(sc);
        return ESP_FAIL;
    }
    if (!lichuang_sd_mounted()) {
        /* No card mounted: render a status page instead of a 404,
         * so the format action stays reachable from the browser. */
        tf_send_head(req, "TF 卡",
                     lichuang_sd_formatting() ? 3 : 0);
        if (lichuang_sd_formatting()) {
            snprintf(tmp, sizeof(sc->tmp),
                     "<div class=\"card\"><h1>TF 卡</h1>"
                     "<p>正在格式化...</p></div>");
        } else if (lichuang_sd_state() == LICHUANG_SD_UNREADABLE) {
            snprintf(tmp, sizeof(sc->tmp),
                     "<div class=\"card\"><h1>TF 卡</h1>"
                     "<p>卡无法识别（不是 FAT32，可能是 exFAT）。</p>"
                     "<form method=\"POST\" action=\"/format\" "
                     "onsubmit=\"return confirm('格式化会清空卡内所有文件，确定？')\">"
                     "<input class=\"btn btn-danger\" type=\"submit\" value=\"格式化为 FAT32\"></form>"
                     "</div>");
        } else {
            snprintf(tmp, sizeof(sc->tmp),
                     "<div class=\"card\"><h1>TF 卡</h1>"
                     "<p>未插入卡。</p></div>");
        }
        httpd_resp_sendstr_chunk(req, tmp);
        httpd_resp_sendstr_chunk(req, TF_PAGE_FOOT);
        httpd_resp_send_chunk(req, NULL, 0);
        heap_caps_free(sc);
        return ESP_OK;
    }
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such directory");
        heap_caps_free(sc);
        return ESP_FAIL;
    }
    tf_entry_t *ents = heap_caps_malloc(sizeof(tf_entry_t) * TF_MAX_ENTRIES,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ents) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        heap_caps_free(sc);
        return ESP_FAIL;
    }
    bool truncated = false;
    int n = tf_scan(dir, ents, TF_MAX_ENTRIES, &truncated);

    /* 1536 not 1024: a row embeds an encoded path (<=639) plus an escaped
     * name (<=511); GCC -Werror=format-truncation needs that headroom. */
    tf_html_escape(esc_dir, sizeof(sc->esc_dir), dir);
    tf_send_head(req, "TF 卡", 0);
    snprintf(tmp, sizeof(sc->tmp),
             "<h1>TF 卡</h1><p class=\"path\">当前目录：%s</p>",
             esc_dir);
    httpd_resp_sendstr_chunk(req, tmp);
    if (strcmp(dir, "/sdcard") != 0) {
        char *parent = sc->parent;
        char *enc_parent = sc->enc_parent;
        tf_parent_dir(parent, sizeof(sc->parent), dir);
        tf_url_encode(enc_parent, sizeof(sc->enc_parent), parent);
        snprintf(tmp, sizeof(sc->tmp),
                 "<p><a class=\"btn\" href=\"/?dir=%s\">← 上一级</a></p>",
                 enc_parent);
        httpd_resp_sendstr_chunk(req, tmp);
    }
    httpd_resp_sendstr_chunk(req, "<div class=\"card\"><table>"
                                  "<tr><th>名称</th><th class=\"size\">大小</th><th class=\"ops\">操作</th></tr>");
    for (int i = 0; i < n; i++) {
        char *esc_name = sc->esc_name;
        char *enc_path = sc->enc_path;
        char *full = sc->full;
        tf_html_escape(esc_name, sizeof(sc->esc_name), ents[i].name);
        snprintf(full, sizeof(sc->full), "%s/%s", dir, ents[i].name);
        tf_url_encode(enc_path, sizeof(sc->enc_path), full);
        /* One chunk per cell: a whole row (encoded path + escaped
         * name, twice) no longer fits tmp, so it goes out in pieces. */
        if (ents[i].is_dir) {
            snprintf(tmp, sizeof(sc->tmp),
                     "<tr><td class=\"name\"><a class=\"dir\" href=\"/?dir=%s\">%s/</a></td><td class=\"size\"></td>",
                     enc_path, esc_name);
        } else {
            char *sz = sc->sz;
            tf_fmt_size(sz, sizeof(sc->sz), ents[i].size);
            snprintf(tmp, sizeof(sc->tmp),
                     "<tr><td class=\"name\"><a href=\"/download?path=%s\">%s</a></td><td class=\"size\">%s</td>",
                     enc_path, esc_name, sz);
        }
        httpd_resp_sendstr_chunk(req, tmp);
        if (!ents[i].is_dir) {
            snprintf(tmp, sizeof(sc->tmp),
                     "<td class=\"ops\"><a class=\"btn\" href=\"/edit?path=%s\">编辑</a> ",
                     enc_path);
            httpd_resp_sendstr_chunk(req, tmp);
        } else {
            httpd_resp_sendstr_chunk(req, "<td class=\"ops\">");
        }
        snprintf(tmp, sizeof(sc->tmp),
                 "<form class=\"rowform\" method=\"POST\" action=\"/rename?path=%s\">"
                 "<input class=\"txt\" type=\"text\" name=\"name\" "
                 "value=\"%s\"><input class=\"btn\" type=\"submit\" value=\"改名\"></form> ",
                 enc_path, esc_name);
        httpd_resp_sendstr_chunk(req, tmp);
        if (ents[i].is_dir) {
            snprintf(tmp, sizeof(sc->tmp),
                     "<form class=\"rowform\" method=\"POST\" action=\"/delete?path=%s\" "
                     "onsubmit=\"return confirm('确定删除文件夹？里面的文件会一起删除。')\">"
                     "<input class=\"btn btn-danger\" type=\"submit\" value=\"删除\"></form></td></tr>",
                     enc_path);
        } else {
            snprintf(tmp, sizeof(sc->tmp),
                     "<form class=\"rowform\" method=\"POST\" action=\"/delete?path=%s\" "
                     "onsubmit=\"return confirm('确定删除这个文件？')\">"
                     "<input class=\"btn btn-danger\" type=\"submit\" value=\"删除\"></form></td></tr>",
                     enc_path);
        }
        httpd_resp_sendstr_chunk(req, tmp);
    }
    httpd_resp_sendstr_chunk(req, "</table>");
    if (truncated)
        httpd_resp_sendstr_chunk(req, "<p class=\"muted\">（仅显示前 128 项）</p>");
    httpd_resp_sendstr_chunk(req, "</div>");
    tf_url_encode(enc_dir, sizeof(sc->enc_dir), dir);
    snprintf(tmp, sizeof(sc->tmp),
             "<div class=\"card\"><h3>新建</h3>"
             "<p><form class=\"rowform\" method=\"POST\" action=\"/mkdir?dir=%s\">"
             "文件夹名 <input class=\"txt\" type=\"text\" name=\"name\"> "
             "<input class=\"btn btn-primary\" type=\"submit\" value=\"新建文件夹\"></form></p>",
             enc_dir);
    httpd_resp_sendstr_chunk(req, tmp);
    snprintf(tmp, sizeof(sc->tmp),
             "<p><form class=\"rowform\" method=\"POST\" action=\"/newfile?dir=%s\">"
             "文件名 <input class=\"txt\" type=\"text\" name=\"name\"> "
             "<input class=\"btn btn-primary\" type=\"submit\" value=\"新建文件\"></form></p></div>",
             enc_dir);
    httpd_resp_sendstr_chunk(req, tmp);
    snprintf(tmp, sizeof(sc->tmp),
             "<div class=\"card\"><h3>上传文件（可多选）</h3>"
             "<form id=\"upform\" method=\"POST\" action=\"/upload?dir=%s\" "
             "enctype=\"multipart/form-data\">"
             "<input id=\"upfiles\" type=\"file\" name=\"file\" multiple> "
             "<input class=\"btn btn-primary\" type=\"submit\" value=\"上传\"></form>"
             "<div id=\"upprog\" style=\"display:none\">"
             "<div class=\"prog\"><i id=\"upbar\"></i></div>"
             "<div class=\"progtext\" id=\"uptext\"></div>"
             "<div class=\"muted\" id=\"uplist\"></div></div>"
             "<p class=\"muted\">按住 Ctrl / Cmd 可一次选多个文件，一起上传。</p></div>",
             enc_dir);
    httpd_resp_sendstr_chunk(req, tmp);
    httpd_resp_sendstr_chunk(req,
             "<script>(function(){var f=document.getElementById('upform');"
             "if(!f||!window.FormData||!window.XMLHttpRequest)return;"
             "var input=document.getElementById('upfiles');"
             "var prog=document.getElementById('upprog');"
             "var bar=document.getElementById('upbar');"
             "var text=document.getElementById('uptext');"
             "var list=document.getElementById('uplist');"
             "function fmt(n){if(n<1024)return n+' B';"
             "if(n<1048576)return (n/1024).toFixed(1)+' KB';"
             "return (n/1048576).toFixed(2)+' MB';}"
             "f.addEventListener('submit',function(ev){"
             "var files=input.files;"
             "if(!files||files.length===0)return;"
             "ev.preventDefault();"
             "var total=0,names=[];"
             "for(var i=0;i<files.length;i++){total+=files[i].size;names.push(files[i].name);}"
             "prog.style.display='block';"
             "list.textContent='共 '+files.length+' 个文件：'+names.join('、');"
             "bar.style.width='0%';"
             "text.textContent='正在上传… 0 / '+fmt(total)+'（0%）';"
             "var xhr=new XMLHttpRequest();"
             "xhr.open('POST',f.action,true);"
             "xhr.upload.onprogress=function(e){"
             "if(!e.lengthComputable){text.textContent='正在上传… '+fmt(e.loaded);return;}"
             "var p=Math.round(e.loaded/e.total*100);"
             "bar.style.width=p+'%';"
             "text.textContent='正在上传… '+fmt(e.loaded)+' / '+fmt(e.total)+'（'+p+'%）';};"
             "xhr.onload=function(){"
             "if(xhr.status>=200&&xhr.status<300){"
             "bar.style.width='100%';text.textContent='上传完成，正在刷新…';"
             "setTimeout(function(){window.location.reload();},400);"
             "}else{text.textContent='上传失败（HTTP '+xhr.status+'），请重试。';}};"
             "xhr.onerror=function(){text.textContent='上传失败：网络错误，请重试。';};"
             "xhr.send(new FormData(f));});})();</script>");
    httpd_resp_sendstr_chunk(req, TF_PAGE_FOOT);
    httpd_resp_send_chunk(req, NULL, 0);
    heap_caps_free(ents);
    heap_caps_free(sc);
    return ESP_OK;
}

static esp_err_t h_download(httpd_req_t *req)
{
    char path[TF_MAX_DIR] = "";
    char qbuf[TF_MAX_DIR];
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        char val[TF_MAX_DIR];
        if (httpd_query_key_value(qbuf, "path", val, sizeof(val)) == ESP_OK)
            tf_url_decode(path, sizeof(path), val);
    }
    if (!tf_path_is_safe(path)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad path");
        return ESP_FAIL;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such file");
        return ESP_FAIL;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "cannot open");
        return ESP_FAIL;
    }
    char *buf = heap_caps_malloc(TF_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        fclose(f);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, tf_content_type(path));
    const char *base = strrchr(path, '/');
    char disp[TF_MAX_NAME + 32];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"",
             base ? base + 1 : path);
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    size_t n;
    while ((n = fread(buf, 1, TF_CHUNK, f)) > 0) {
        if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) break;
    }
    heap_caps_free(buf);
    fclose(f);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* Feed a block of newly received file data through the boundary
 * search. work holds TF_CHUNK + delim_len bytes; *tail_len bytes at
 * its start are held back from the previous block (they may be the
 * start of a delimiter split across two chunks). Sets *done when the
 * delimiter is found. False on a write error. When the delimiter is
 * found, the bytes after it are kept at the start of work and
 * *tail_len is their count: they are the next part's headers
 * (starting "\r\n") or the final "--". f may be NULL to discard the
 * data (a part with no filename). data may overlap work (the first
 * block of a part whose headers already sit in work), so the copy
 * is a memmove. */
static bool tf_upload_feed(FILE *f, char *work, size_t *tail_len,
                           const char *data, size_t len, const char *delim,
                           size_t delim_len, bool *done)
{
    memmove(work + *tail_len, data, len);
    size_t total = *tail_len + len;
    long found = (total >= delim_len)
                     ? tf_memfind(work, total, delim, delim_len)
                     : -1;
    if (found >= 0) {
        if (f && found > 0 && fwrite(work, 1, (size_t)found, f) != (size_t)found)
            return false;
        size_t after = (size_t)found + delim_len;
        size_t left = total - after;
        if (left > 0) memmove(work, work + after, left);
        *tail_len = left;
        *done = true;
        return true;
    }
    if (total > delim_len) {
        size_t w = total - delim_len;
        if (f && fwrite(work, 1, w, f) != w) return false;
        memmove(work, work + w, delim_len);
        *tail_len = delim_len;
    } else {
        *tail_len = total;
    }
    return true;
}

/* Pull filename="..." out of a multipart part's headers and strip any
 * directory part (some browsers send a full path). False when there
 * is no filename, it is empty, or it is "." / "..". */
static bool tf_header_filename(const char *hdr, size_t hdr_len,
                               char *filename, size_t filename_size)
{
    long fn_off = tf_memfind(hdr, hdr_len, "filename=\"", 10);
    if (fn_off < 0) return false;
    const char *fn_start = hdr + fn_off + 10;
    size_t fn_max = hdr_len - (size_t)(fn_off + 10);
    const char *fn_end = memchr(fn_start, '"', fn_max);
    if (!fn_end) return false;
    size_t fl = (size_t)(fn_end - fn_start);
    if (fl == 0 || fl >= filename_size) return false;
    memcpy(filename, fn_start, fl);
    filename[fl] = '\0';
    /* Some browsers send a full path; keep the last part. */
    char *slash = strrchr(filename, '/');
    char *bslash = strrchr(filename, '\\');
    char *base = filename;
    if (slash && slash > base) base = slash + 1;
    if (bslash && bslash > base) base = bslash + 1;
    if (base != filename) memmove(filename, base, strlen(base) + 1);
    if (filename[0] == '\0' || strcmp(filename, ".") == 0 ||
        strcmp(filename, "..") == 0)
        return false;
    return true;
}

static esp_err_t h_upload(httpd_req_t *req)
{
    char dir[TF_MAX_DIR] = "/sdcard";
    char qbuf[TF_MAX_DIR];
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        char val[TF_MAX_DIR];
        if (httpd_query_key_value(qbuf, "dir", val, sizeof(val)) == ESP_OK)
            tf_url_decode(dir, sizeof(dir), val);
    }
    if (!tf_path_is_safe(dir)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad path");
        return ESP_FAIL;
    }
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such directory");
        return ESP_FAIL;
    }
    if (!lichuang_sd_mounted()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no TF card");
        return ESP_FAIL;
    }
    uint64_t free_b = 0;
    if (lichuang_sd_space(&free_b, NULL) && req->content_len > 0 &&
        (uint64_t)req->content_len > free_b) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "TF card full");
        return ESP_FAIL;
    }
    char ctype[160];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", ctype,
                                    sizeof(ctype)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no content type");
        return ESP_FAIL;
    }
    const char *b = strstr(ctype, "boundary=");
    if (!b) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no boundary");
        return ESP_FAIL;
    }
    b += 9;
    char boundary[128];
    size_t bi = 0;
    if (*b == '"') b++;
    while (*b && *b != '"' && *b != ';' && *b != '\r' && *b != '\n' &&
           bi + 1 < sizeof(boundary))
        boundary[bi++] = *b++;
    boundary[bi] = '\0';
    if (bi == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty boundary");
        return ESP_FAIL;
    }
    char delim[140];
    size_t delim_len = (size_t)snprintf(delim, sizeof(delim), "\r\n--%s",
                                         boundary);

    char *chunk = heap_caps_malloc(TF_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *work = heap_caps_malloc(TF_CHUNK + delim_len,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *hdr = heap_caps_malloc(TF_HDR_MAX + 1,
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!chunk || !work || !hdr) {
        heap_caps_free(chunk);
        heap_caps_free(work);
        heap_caps_free(hdr);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }

    /* Multipart body layout, one part per file:
     *   --boundary\r\n headers \r\n\r\n data \r\n --boundary \r\n ...
     *   ... data \r\n --boundary-- \r\n
     * The loop below handles one part per pass. After a part's data
     * ends at its delimiter, the bytes after it (kept in work) are
     * the next part's headers (starting "\r\n") or the final "--". */
    int uploaded = 0;
    bool failed = false;
    bool final_boundary = false;
    size_t pend_len = 0; /* bytes in work[] carried over from the last part */

    while (!failed && !final_boundary) {
        FILE *f = NULL;
        char target[TF_MAX_DIR + TF_MAX_NAME] = "";
        char filename[TF_MAX_NAME] = "";
        bool done = false;
        size_t tail_len = 0;

        /* ---- Phase 1: this part's headers, up to the blank line.
         * They start with the carried-over bytes (for part 2+ these
         * begin "\r\n" after the previous delimiter) and continue
         * with freshly received data. If the carried-over bytes
         * already hold the blank line, the headers (and the first
         * file data) are read straight out of work. */
        const char *data0 = NULL;
        size_t data0_len = 0;
        const char *hdr_text = NULL;
        size_t hdr_text_len = 0;
        bool have_headers = false;

        if (pend_len > 0) {
            long off = tf_memfind(work, pend_len, "\r\n\r\n", 4);
            if (off >= 0) {
                hdr_text = work;
                hdr_text_len = (size_t)off + 4;
                data0 = work + off + 4;
                data0_len = pend_len - ((size_t)off + 4);
                have_headers = true;
                pend_len = 0;
            } else if (pend_len > TF_HDR_MAX) {
                failed = true;
            } else {
                memcpy(hdr, work, pend_len);
                size_t hdr_len = pend_len;
                pend_len = 0;
                hdr[hdr_len] = '\0';
                while (!have_headers && !failed) {
                    long o2 = tf_memfind(hdr, hdr_len, "\r\n\r\n", 4);
                    if (o2 >= 0) {
                        hdr_text = hdr;
                        hdr_text_len = (size_t)o2 + 4;
                        data0 = hdr + o2 + 4;
                        data0_len = hdr_len - ((size_t)o2 + 4);
                        have_headers = true;
                        break;
                    }
                    if (hdr_len >= TF_HDR_MAX) { failed = true; break; }
                    int n = httpd_req_recv(req, hdr + hdr_len,
                                           TF_HDR_MAX - hdr_len);
                    if (n <= 0) { failed = true; break; }
                    hdr_len += (size_t)n;
                    hdr[hdr_len] = '\0';
                }
            }
        }
        if (!failed && !have_headers) {
            /* First part (no carried-over bytes): the body starts
             * with "--boundary\r\n" then the headers. */
            size_t hdr_len = 0;
            while (!have_headers && !failed) {
                long o2 = tf_memfind(hdr, hdr_len, "\r\n\r\n", 4);
                if (o2 >= 0) {
                    hdr_text = hdr;
                    hdr_text_len = (size_t)o2 + 4;
                    data0 = hdr + o2 + 4;
                    data0_len = hdr_len - ((size_t)o2 + 4);
                    have_headers = true;
                    break;
                }
                if (hdr_len >= TF_HDR_MAX) { failed = true; break; }
                int n = httpd_req_recv(req, hdr + hdr_len,
                                       TF_HDR_MAX - hdr_len);
                if (n <= 0) { failed = true; break; }
                hdr_len += (size_t)n;
                hdr[hdr_len] = '\0';
            }
        }
        if (failed) break;
        if (!have_headers) { failed = true; break; }

        /* ---- Open the file, or discard this part when it has no
         * filename (an empty file input submits filename=""). ---- */
        if (tf_header_filename(hdr_text, hdr_text_len, filename,
                               sizeof(filename))) {
            snprintf(target, sizeof(target), "%s/%s", dir, filename);
            f = fopen(target, "wb");
            if (!f) failed = true;
        }
        if (failed) break;

        /* ---- Phase 2: stream the file data to the delimiter. ---- */
        if (data0_len > 0) {
            if (!tf_upload_feed(f, work, &tail_len, data0, data0_len,
                                delim, delim_len, &done))
                failed = true;
        }
        while (!done && !failed) {
            int n = httpd_req_recv(req, chunk, TF_CHUNK);
            if (n <= 0) {
                failed = true;
                break;
            }
            if (!tf_upload_feed(f, work, &tail_len, chunk, (size_t)n,
                                delim, delim_len, &done))
                failed = true;
        }
        if (f) fclose(f);
        if (failed) {
            if (target[0]) remove(target); /* drop the partial file */
            break;
        }
        if (filename[0]) uploaded++;
        ESP_LOGI(TAG, "upload ok: %s", target[0] ? target : "(skipped)");

        /* ---- What follows the delimiter? Make sure two bytes are
         * in hand, then "--" is the final boundary and "\r\n"
         * opens the next part. ---- */
        pend_len = tail_len;
        while (pend_len < 2 && !failed) {
            int n = httpd_req_recv(req, work + pend_len, TF_CHUNK);
            if (n <= 0) {
                failed = true;
                break;
            }
            pend_len += (size_t)n;
        }
        if (failed) break;
        if (work[0] == '-' && work[1] == '-') {
            final_boundary = true;
        } else if (work[0] != '\r' || work[1] != '\n') {
            failed = true;
        }
    }

    heap_caps_free(chunk);
    heap_caps_free(work);
    heap_caps_free(hdr);
    if (failed) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "upload failed");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "upload done: %d file(s)", uploaded);
    char loc[TF_MAX_DIR + 128];
    char enc_dir[TF_MAX_DIR + 64];
    tf_url_encode(enc_dir, sizeof(enc_dir), dir);
    snprintf(loc, sizeof(loc), "/?dir=%s", enc_dir);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", loc);
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t h_mkdir(httpd_req_t *req)
{
    char dir[TF_MAX_DIR] = "";
    char name[TF_MAX_NAME] = "";
    if (!tf_query_param(req, "dir", dir, sizeof(dir)) ||
        !tf_form_field(req, "name", name, sizeof(name)) ||
        !tf_path_is_safe(dir) || !tf_valid_name(name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad name");
        return ESP_FAIL;
    }
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such directory");
        return ESP_FAIL;
    }
    char path[TF_MAX_DIR];
    if (!tf_join_path(path, sizeof(path), dir, name) ||
        mkdir(path, 0755) != 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "mkdir failed");
        return ESP_FAIL;
    }
    tf_redirect_dir(req, dir);
    return ESP_OK;
}

static esp_err_t h_newfile(httpd_req_t *req)
{
    char dir[TF_MAX_DIR] = "";
    char name[TF_MAX_NAME] = "";
    if (!tf_query_param(req, "dir", dir, sizeof(dir)) ||
        !tf_form_field(req, "name", name, sizeof(name)) ||
        !tf_path_is_safe(dir) || !tf_valid_name(name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad name");
        return ESP_FAIL;
    }
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such directory");
        return ESP_FAIL;
    }
    char path[TF_MAX_DIR];
    if (!tf_join_path(path, sizeof(path), dir, name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "name too long");
        return ESP_FAIL;
    }
    if (stat(path, &st) == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "already exists");
        return ESP_FAIL;
    }
    FILE *f = fopen(path, "w");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "cannot create");
        return ESP_FAIL;
    }
    fclose(f);
    tf_redirect_dir(req, dir);
    return ESP_OK;
}

static esp_err_t h_delete(httpd_req_t *req)
{
    char path[TF_MAX_DIR] = "";
    if (!tf_query_param(req, "path", path, sizeof(path)) ||
        !tf_path_is_safe(path) || strcmp(path, "/sdcard") == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad path");
        return ESP_FAIL;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such file");
        return ESP_FAIL;
    }
    char buf[TF_MAX_DIR];
    size_t len = strlen(path);
    if (len >= sizeof(buf)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "path too long");
        return ESP_FAIL;
    }
    memcpy(buf, path, len + 1);
    bool ok = S_ISDIR(st.st_mode) ? tf_rm_recursive(buf, sizeof(buf), 32)
                                  : (remove(path) == 0);
    if (!ok) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "delete failed");
        return ESP_FAIL;
    }
    char parent[TF_MAX_DIR];
    tf_parent_dir(parent, sizeof(parent), path);
    tf_redirect_dir(req, parent);
    return ESP_OK;
}

static esp_err_t h_rename(httpd_req_t *req)
{
    char path[TF_MAX_DIR] = "";
    char name[TF_MAX_NAME] = "";
    if (!tf_query_param(req, "path", path, sizeof(path)) ||
        !tf_form_field(req, "name", name, sizeof(name)) ||
        !tf_path_is_safe(path) || !tf_valid_name(name) ||
        strcmp(path, "/sdcard") == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad name");
        return ESP_FAIL;
    }
    char parent[TF_MAX_DIR];
    tf_parent_dir(parent, sizeof(parent), path);
    char target[TF_MAX_DIR];
    if (!tf_join_path(target, sizeof(target), parent, name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "name too long");
        return ESP_FAIL;
    }
    struct stat st;
    if (stat(target, &st) == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "target exists");
        return ESP_FAIL;
    }
    if (rename(path, target) != 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "rename failed");
        return ESP_FAIL;
    }
    tf_redirect_dir(req, parent);
    return ESP_OK;
}

/* Text editor: GET /edit?path= shows the file in a textarea (files
 * up to TF_EDIT_MAX), POST /save?path= writes it back. Text files
 * only; a NUL byte in the file truncates the edited view. */
static esp_err_t h_edit(httpd_req_t *req)
{
    char path[TF_MAX_DIR] = "";
    if (!tf_query_param(req, "path", path, sizeof(path)) ||
        !tf_path_is_safe(path)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad path");
        return ESP_FAIL;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such file");
        return ESP_FAIL;
    }
    if (st.st_size > TF_EDIT_MAX) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "file too large for editing");
        return ESP_FAIL;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "cannot open");
        return ESP_FAIL;
    }
    char tmp[1536];
    char esc_path[TF_MAX_DIR * 2];
    char enc_path[TF_MAX_DIR + 128];
    tf_html_escape(esc_path, sizeof(esc_path), path);
    tf_url_encode(enc_path, sizeof(enc_path), path);
    char esc_title[TF_MAX_DIR * 2 + 16];
    snprintf(esc_title, sizeof(esc_title), "编辑 %s", esc_path);
    tf_send_head(req, esc_title, 0);
    snprintf(tmp, sizeof(tmp),
             "<h1>编辑 %s</h1><p class=\"muted\">仅用于文本文件，最大 128KB。</p>",
             esc_path);
    httpd_resp_sendstr_chunk(req, tmp);
    snprintf(tmp, sizeof(tmp),
             "<div class=\"card\"><form method=\"POST\" action=\"/save?path=%s\">"
             "<textarea name=\"content\" rows=\"20\">",
             enc_path);
    httpd_resp_sendstr_chunk(req, tmp);
    /* Stream the file out, HTML-escaped, in bounded PSRAM chunks:
     * each input byte becomes at most 6 output bytes. */
    char *in = heap_caps_malloc(TF_CHUNK,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *out = heap_caps_malloc(TF_CHUNK * 6 + 1,
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!in || !out) {
        heap_caps_free(in);
        heap_caps_free(out);
        fclose(f);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "out of memory");
        return ESP_FAIL;
    }
    size_t n;
    while ((n = fread(in, 1, TF_CHUNK, f)) > 0) {
        size_t oi = 0;
        for (size_t i = 0; i < n; i++) {
            switch (in[i]) {
                case '&': memcpy(out + oi, "&amp;", 5); oi += 5; break;
                case '<': memcpy(out + oi, "&lt;", 4); oi += 4; break;
                case '>': memcpy(out + oi, "&gt;", 4); oi += 4; break;
                case '"': memcpy(out + oi, "&quot;", 6); oi += 6; break;
                default: out[oi++] = in[i]; break;
            }
        }
        out[oi] = '\0';
        httpd_resp_sendstr_chunk(req, out);
    }
    heap_caps_free(in);
    heap_caps_free(out);
    fclose(f);
    char parent[TF_MAX_DIR];
    char enc_parent[TF_MAX_DIR + 64];
    tf_parent_dir(parent, sizeof(parent), path);
    tf_url_encode(enc_parent, sizeof(enc_parent), parent);
    snprintf(tmp, sizeof(tmp),
             "</textarea><br><input class=\"btn btn-primary\" type=\"submit\" value=\"保存\"> "
             "</form><p><a class=\"btn\" href=\"/?dir=%s\">返回</a></p></div>",
             enc_parent);
    httpd_resp_sendstr_chunk(req, tmp);
    httpd_resp_sendstr_chunk(req, TF_PAGE_FOOT);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t h_save(httpd_req_t *req)
{
    char path[TF_MAX_DIR] = "";
    if (!tf_query_param(req, "path", path, sizeof(path)) ||
        !tf_path_is_safe(path)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad path");
        return ESP_FAIL;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such file");
        return ESP_FAIL;
    }
    /* The urlencoded body runs up to ~3x the decoded text. */
    if (req->content_len <= 0 ||
        (size_t)req->content_len > (size_t)TF_EDIT_MAX * 3 + 16) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "text too large");
        return ESP_FAIL;
    }
    char *body = heap_caps_malloc((size_t)req->content_len + 1,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "out of memory");
        return ESP_FAIL;
    }
    size_t got = 0;
    bool failed = false;
    while (got < (size_t)req->content_len) {
        int n = httpd_req_recv(req, body + got,
                               (size_t)req->content_len - got);
        if (n <= 0) {
            failed = true;
            break;
        }
        got += (size_t)n;
    }
    if (!failed) {
        body[got] = '\0';
        if (strncmp(body, "content=", 8) != 0) failed = true;
    }
    size_t text_len = 0;
    if (!failed) {
        /* In-place decode: the write index never runs ahead of the
         * read index, so decoding over the raw body is safe. */
        tf_url_decode(body, got + 1, body + 8);
        text_len = strlen(body);
        uint64_t free_b = 0;
        if (lichuang_sd_space(&free_b, NULL) && (uint64_t)text_len > free_b)
            failed = true;
    }
    if (!failed) {
        FILE *f = fopen(path, "wb");
        if (!f) {
            failed = true;
        } else {
            if (text_len > 0 && fwrite(body, 1, text_len, f) != text_len)
                failed = true;
            fclose(f);
        }
    }
    heap_caps_free(body);
    if (failed) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "save failed");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "saved: %s (%u bytes)", path, (unsigned)text_len);
    char parent[TF_MAX_DIR];
    tf_parent_dir(parent, sizeof(parent), path);
    tf_redirect_dir(req, parent);
    return ESP_OK;
}

static esp_err_t h_format(httpd_req_t *req)
{
    (void)req;
    if (lichuang_sd_mounted()) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "card is mounted");
        return ESP_FAIL;
    }
    lichuang_sd_request_format();
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t tf_http_start(void)
{
    if (s_httpd) return ESP_OK;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = TF_HTTP_PORT;
    cfg.max_open_sockets = 4;
    cfg.lru_purge_enable = true;
    cfg.max_uri_handlers = 16;
    cfg.stack_size = 8192;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;
    esp_err_t err = httpd_start(&s_httpd, &cfg);
    if (err != ESP_OK) {
        s_httpd = NULL;
        ESP_LOGE(TAG, "httpd start: %s", esp_err_to_name(err));
        return err;
    }
    static const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = h_browse},
        {.uri = "/download", .method = HTTP_GET, .handler = h_download},
        {.uri = "/upload", .method = HTTP_POST, .handler = h_upload},
        {.uri = "/mkdir", .method = HTTP_POST, .handler = h_mkdir},
        {.uri = "/newfile", .method = HTTP_POST, .handler = h_newfile},
        {.uri = "/delete", .method = HTTP_POST, .handler = h_delete},
        {.uri = "/rename", .method = HTTP_POST, .handler = h_rename},
        {.uri = "/edit", .method = HTTP_GET, .handler = h_edit},
        {.uri = "/save", .method = HTTP_POST, .handler = h_save},
        {.uri = "/format", .method = HTTP_POST, .handler = h_format},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        err = httpd_register_uri_handler(s_httpd, &uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s: %s", uris[i].uri, esp_err_to_name(err));
            httpd_stop(s_httpd);
            s_httpd = NULL;
            return err;
        }
    }
    ESP_LOGI(TAG, "HTTP file server on :%d", TF_HTTP_PORT);
    return ESP_OK;
}

static void tf_http_stop(void)
{
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
        ESP_LOGI(TAG, "HTTP file server stopped");
    }
}

/* ------------------------------------------------------------------ */
/* LVGL page                                                         */
/* ------------------------------------------------------------------ */

static lv_obj_t *s_status_lbl;
static lv_obj_t *s_url_lbl;
static lv_obj_t *s_path_lbl;
static lv_obj_t *s_list;
static lv_obj_t *s_switch;
static lv_obj_t *s_fmt_btn;
static lv_obj_t *s_fmt_lbl;
static tf_entry_t *s_entries;
static int s_entry_count;
static bool s_truncated;
static char s_cur_dir[TF_MAX_DIR] = "/sdcard";
static time_t s_dir_mtime;
static bool s_was_mounted;
static bool s_active;
static bool s_fmt_armed;
static time_t s_fmt_arm_t;
static int s_last_shown = -1;

static void on_row_click(lv_event_t *e);

static bool tf_wifi_ip(char *buf, size_t len)
{
    esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!n) return false;
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(n, &ip) != ESP_OK) return false;
    if (ip.ip.addr == 0) return false;
    snprintf(buf, len, IPSTR, IP2STR(&ip.ip));
    return true;
}

static void tf_refresh_status(void)
{
    if (!s_status_lbl) return;
    char buf[96];
    lichuang_sd_state_t st = lichuang_sd_state();
    bool formatting = lichuang_sd_formatting();
    if (formatting) {
        snprintf(buf, sizeof(buf), "正在格式化...");
    } else if (st == LICHUANG_SD_MOUNTED) {
        uint64_t free_b = 0, total_b = 0;
        if (lichuang_sd_space(&free_b, &total_b)) {
            char fb[16], tb[16];
            tf_fmt_size(fb, sizeof(fb), free_b);
            tf_fmt_size(tb, sizeof(tb), total_b);
            snprintf(buf, sizeof(buf), "已挂载 | %s / %s 可用", fb, tb);
        } else {
            snprintf(buf, sizeof(buf), "已挂载");
        }
    } else if (st == LICHUANG_SD_UNREADABLE) {
        snprintf(buf, sizeof(buf), "卡无法识别");
    } else {
        snprintf(buf, sizeof(buf), "未插入卡");
    }
    lv_label_set_text(s_status_lbl, buf);
    /* The format button takes the URL line's place, and only while
     * a card is present but unreadable. */
    bool show_fmt = (st == LICHUANG_SD_UNREADABLE && !formatting);
    if (s_fmt_btn) {
        if (show_fmt) lv_obj_clear_flag(s_fmt_btn, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_fmt_btn, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_url_lbl) {
        if (show_fmt) lv_obj_add_flag(s_url_lbl, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(s_url_lbl, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_path_lbl) {
        if (show_fmt) lv_obj_add_flag(s_path_lbl, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(s_path_lbl, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_url_lbl && !show_fmt) {
        if (s_httpd) {
            char ip[16];
            if (tf_wifi_ip(ip, sizeof(ip))) {
                snprintf(buf, sizeof(buf), "http://%s:%d", ip, TF_HTTP_PORT);
            } else {
                snprintf(buf, sizeof(buf), "等待 Wi-Fi...");
            }
        } else {
            snprintf(buf, sizeof(buf), "打开开关后，局域网电脑可访问");
        }
        lv_label_set_text(s_url_lbl, buf);
    }
}

static void tf_refresh_list(void)
{
    if (!s_list) return;
    lv_obj_clean(s_list);
    if (!lichuang_sd_mounted()) {
        lv_obj_t *l = lv_label_create(s_list);
        lv_obj_set_style_text_font(l, tf_font(&lv_font_montserrat_14), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(COL_DIM), 0);
        if (lichuang_sd_formatting()) {
            lv_label_set_text(l, "正在格式化...");
        } else if (lichuang_sd_state() == LICHUANG_SD_UNREADABLE) {
            lv_label_set_text(l, "卡无法识别，可格式化");
        } else {
            lv_label_set_text(l, "未插入 TF 卡");
        }
        return;
    }
    if (strcmp(s_cur_dir, "/sdcard") != 0) {
        lv_obj_t *r = lv_button_create(s_list);
        lv_obj_remove_style_all(r);
        lv_obj_set_size(r, lv_pct(100), 26);
        lv_obj_set_style_radius(r, 6, 0);
        lv_obj_set_style_bg_color(r, lv_color_hex(COL_PANEL), 0);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
        lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_hor(r, 8, 0);
        lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *nm = lv_label_create(r);
        lv_obj_set_style_text_font(nm, tf_font(&lv_font_montserrat_14), 0);
        lv_obj_set_style_text_color(nm, lv_color_hex(COL_ACCENT), 0);
        lv_label_set_text(nm, "上一级");
        lv_obj_add_event_cb(r, on_row_click, LV_EVENT_CLICKED,
                            (void *)(intptr_t)(-1));
    }
    if (s_entry_count == 0) {
        lv_obj_t *l = lv_label_create(s_list);
        lv_obj_set_style_text_font(l, tf_font(&lv_font_montserrat_14), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(COL_DIM), 0);
        lv_label_set_text(l, "（空目录）");
        return;
    }
    for (int i = 0; i < s_entry_count; i++) {
        lv_obj_t *r = lv_button_create(s_list);
        lv_obj_remove_style_all(r);
        lv_obj_set_size(r, lv_pct(100), 26);
        lv_obj_set_style_radius(r, 6, 0);
        lv_obj_set_style_bg_color(r, lv_color_hex(COL_PANEL), 0);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
        lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_hor(r, 8, 0);
        lv_obj_set_style_pad_column(r, 6, 0);
        lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *ic = lv_label_create(r);
        lv_obj_set_style_text_font(ic, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(
            ic, lv_color_hex(s_entries[i].is_dir ? COL_ACCENT : COL_DIM), 0);
        lv_label_set_text(ic, s_entries[i].is_dir ? LV_SYMBOL_DIRECTORY
                                                   : LV_SYMBOL_FILE);
        lv_obj_t *nm = lv_label_create(r);
        lv_obj_set_style_text_font(nm, tf_font(&lv_font_montserrat_14), 0);
        lv_obj_set_style_text_color(nm, lv_color_hex(COL_TEXT), 0);
        char disp[TF_MAX_NAME];
        muse_tf_sanitize_name(disp, sizeof(disp), s_entries[i].name);
        lv_label_set_text(nm, disp);
        /* Width 0 + flex_grow: the flex row gives the name the leftover
         * space (bounded). Without the 0 width the label sizes to its
         * content, so a long name wrapped onto the next row instead of
         * scrolling. */
        lv_obj_set_width(nm, 0);
        lv_obj_set_flex_grow(nm, 1);
        lv_obj_add_flag(nm, LV_OBJ_FLAG_SCROLLABLE);
        lv_label_set_long_mode(nm, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
        if (!s_entries[i].is_dir) {
            char sz[32];
            tf_fmt_size(sz, sizeof(sz), s_entries[i].size);
            lv_obj_t *s = lv_label_create(r);
            lv_obj_set_style_text_font(s, &lv_font_montserrat_14, 0);
            lv_obj_set_style_text_color(s, lv_color_hex(COL_DIM), 0);
            lv_label_set_text(s, sz);
        }
        lv_obj_add_event_cb(r, on_row_click, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);
    }
    if (s_truncated) {
        lv_obj_t *l = lv_label_create(s_list);
        lv_obj_set_style_text_font(l, tf_font(&lv_font_montserrat_14), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(COL_DIM), 0);
        lv_label_set_text(l, "（仅显示前 128 项）");
    }
}

static void tf_scan_and_refresh(void)
{
    if (s_entries) {
        s_entry_count = tf_scan(s_cur_dir, s_entries, TF_MAX_ENTRIES,
                                &s_truncated);
    } else {
        s_entry_count = 0;
    }
    struct stat st;
    s_dir_mtime = (stat(s_cur_dir, &st) == 0) ? st.st_mtime : 0;
    if (s_path_lbl) {
        char disp[TF_MAX_DIR];
        muse_tf_sanitize_name(disp, sizeof(disp), s_cur_dir);
        lv_label_set_text(s_path_lbl, disp);
    }
    tf_refresh_list();
}

static void on_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx == -1) {
        char parent[TF_MAX_DIR];
        tf_parent_dir(parent, sizeof(parent), s_cur_dir);
        snprintf(s_cur_dir, sizeof(s_cur_dir), "%s", parent);
        tf_scan_and_refresh();
        return;
    }
    if (idx < 0 || idx >= s_entry_count) return;
    if (!s_entries[idx].is_dir) {
        /* Files: JPEGs open in the viewer, MP3s play; anything else
         * stays a no-op (the web UI handles it). */
        char full[TF_MAX_DIR];
        if (snprintf(full, sizeof(full), "%s/%s", s_cur_dir,
                     s_entries[idx].name) >= (int)sizeof(full))
            return; /* path too long */
        (void)muse_tf_media_open(full);
        return;
    }
    char next[TF_MAX_DIR];
    if (snprintf(next, sizeof(next), "%s/%s", s_cur_dir, s_entries[idx].name) >=
        (int)sizeof(next))
        return; /* path too long */
    snprintf(s_cur_dir, sizeof(s_cur_dir), "%s", next);
    tf_scan_and_refresh();
}

/* Format button: first tap arms it ("tap again to confirm"),
 * second tap within 5 s requests the format. */
static void on_fmt_click(lv_event_t *e)
{
    (void)e;
    if (lichuang_sd_state() != LICHUANG_SD_UNREADABLE) return;
    if (!s_fmt_armed) {
        s_fmt_armed = true;
        s_fmt_arm_t = time(NULL);
        if (s_fmt_lbl) lv_label_set_text(s_fmt_lbl, "再点一次确认格式化");
        return;
    }
    s_fmt_armed = false;
    if (s_fmt_lbl)
        lv_label_set_text(s_fmt_lbl, "格式化此卡（会清空所有文件）");
    lichuang_sd_request_format();
}

static void on_switch(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    if (on) {
        if (tf_http_start() != ESP_OK)
            lv_obj_clear_state(sw, LV_STATE_CHECKED);
    } else {
        tf_http_stop();
    }
    tf_refresh_status();
}

static void tf_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_active) return;
    tf_refresh_status();
    muse_tf_media_tick();
    /* Refresh the list when the unmounted state changes (no card /
     * unreadable / formatting), so its hint text follows. */
    int shown = (int)lichuang_sd_state() * 2 +
                (lichuang_sd_formatting() ? 1 : 0);
    if (shown != s_last_shown) {
        s_last_shown = shown;
        tf_scan_and_refresh();
    }
    /* Disarm a stale format confirmation. */
    if (s_fmt_armed && time(NULL) - s_fmt_arm_t > 5) {
        s_fmt_armed = false;
        if (s_fmt_lbl)
            lv_label_set_text(s_fmt_lbl, "格式化此卡（会清空所有文件）");
    }
    bool mounted = lichuang_sd_mounted();
    if (mounted != s_was_mounted) {
        s_was_mounted = mounted;
        tf_scan_and_refresh();
        return;
    }
    if (mounted) {
        struct stat st;
        if (stat(s_cur_dir, &st) == 0) {
            if (st.st_mtime != s_dir_mtime) {
                s_dir_mtime = st.st_mtime;
                tf_scan_and_refresh();
            }
        } else {
            snprintf(s_cur_dir, sizeof(s_cur_dir), "/sdcard");
            tf_scan_and_refresh();
        }
    }
}

void muse_tf_build(lv_obj_t *tile)
{
    lv_obj_set_style_bg_color(tile, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(tile, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *c = lv_obj_create(tile);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, 320, 240);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = mk_label(c, &lv_font_montserrat_16, COL_TEXT, 12, 6);
    lv_label_set_text(t, "TF 卡");
    s_status_lbl = mk_label(c, &lv_font_montserrat_14, COL_DIM, 100, 8);
    lv_obj_set_width(s_status_lbl, 208);
    lv_obj_set_style_text_align(s_status_lbl, LV_TEXT_ALIGN_RIGHT, 0);

    lv_obj_t *line = lv_obj_create(c);
    lv_obj_remove_style_all(line);
    lv_obj_set_pos(line, 12, 30);
    lv_obj_set_size(line, 296, 1);
    lv_obj_set_style_bg_color(line, lv_color_hex(COL_LINE), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
    lv_obj_remove_flag(line, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *h = mk_label(c, &lv_font_montserrat_14, COL_TEXT, 12, 36);
    lv_label_set_text(h, "局域网共享");
    s_switch = lv_switch_create(c);
    lv_obj_set_pos(s_switch, 256, 32);
    lv_obj_set_size(s_switch, 52, 28);
    lv_obj_set_style_bg_color(s_switch, lv_color_hex(0x3a3358), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_switch, lv_color_hex(COL_ACCENT),
                              LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_add_event_cb(s_switch, on_switch, LV_EVENT_VALUE_CHANGED, NULL);

    s_url_lbl = mk_label(c, &lv_font_montserrat_14, COL_DIM, 12, 62);
    lv_obj_set_width(s_url_lbl, 296);
    lv_label_set_long_mode(s_url_lbl, LV_LABEL_LONG_MODE_DOTS);

    /* Format button: hidden unless a card is present but unreadable.
     * It sits on the URL line, full width; the URL and path labels
     * hide while it shows. */
    s_fmt_btn = lv_button_create(c);
    lv_obj_set_pos(s_fmt_btn, 12, 62);
    lv_obj_set_size(s_fmt_btn, 296, 28);
    lv_obj_set_style_bg_color(s_fmt_btn, lv_color_hex(0x7a2e2e), 0);
    lv_obj_set_style_radius(s_fmt_btn, 6, 0);
    s_fmt_lbl = lv_label_create(s_fmt_btn);
    lv_obj_set_style_text_font(s_fmt_lbl, tf_font(&lv_font_montserrat_14), 0);
    lv_obj_set_style_text_color(s_fmt_lbl, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(s_fmt_lbl, "格式化此卡（会清空所有文件）");
    lv_obj_center(s_fmt_lbl);
    lv_obj_add_event_cb(s_fmt_btn, on_fmt_click, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_fmt_btn, LV_OBJ_FLAG_HIDDEN);

    s_path_lbl = mk_label(c, &lv_font_montserrat_14, COL_TEXT, 12, 82);
    lv_obj_set_width(s_path_lbl, 296);
    lv_label_set_long_mode(s_path_lbl, LV_LABEL_LONG_MODE_DOTS);

    s_list = lv_obj_create(c);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_pos(s_list, 8, 100);
    lv_obj_set_size(s_list, 304, 132);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(s_list, 4, 0);

    s_entries = heap_caps_malloc(sizeof(tf_entry_t) * TF_MAX_ENTRIES,
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_was_mounted = lichuang_sd_mounted();
    snprintf(s_cur_dir, sizeof(s_cur_dir), "/sdcard");
    muse_tf_media_init(tile, s_list);
    tf_scan_and_refresh();
    tf_refresh_status();
    lv_timer_create(tf_tick, 1000, NULL);
    lichuang_sd_start();
    ESP_LOGI(TAG, "TF page built");
}

void muse_tf_set_active(bool active)
{
    s_active = active;
    muse_tf_media_set_active(active);
    if (active) {
        tf_refresh_status();
        tf_scan_and_refresh();
    }
}
