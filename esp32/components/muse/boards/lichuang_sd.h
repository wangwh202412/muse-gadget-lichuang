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

/* Lichuang TF card: SDMMC 1-bit (CLK 47 / CMD 48 / D0 21) mounted at
 * /sdcard. The board has no card-detect pin, so a background task retries
 * the mount and notices a pulled card by stat() failing on the mount
 * point. */

#pragma once

#include "esp_err.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mount state, for the TF page and the web UI. NONE: no card answered
 * SD init (or none tried yet). UNREADABLE: a card answered init but
 * its filesystem is not FAT -- the case a format fixes. The NONE /
 * UNREADABLE split is by mount error (SD init timeout vs FAT
 * failure); it only drives button visibility, and a format request
 * with no card present is a harmless no-op. */
typedef enum {
    LICHUANG_SD_NONE = 0,
    LICHUANG_SD_UNREADABLE,
    LICHUANG_SD_MOUNTED,
} lichuang_sd_state_t;

/* Current mount state. */
lichuang_sd_state_t lichuang_sd_state(void);

/* True from a format request until the mount attempt it triggers
 * finishes (success or fail). */
bool lichuang_sd_formatting(void);

/* One-shot: the mount monitor formats the card (FAT) on its next
 * mount attempt instead of just failing. Only takes effect when a
 * card answers SD init but has no FAT filesystem; with no card, or
 * a healthy FAT card, it does nothing. Safe to call any time. */
void lichuang_sd_request_format(void);

/* Start the mount monitor task (PSRAM stack). Safe to call once at boot;
 * the task mounts the card when one is present and retries after a
 * failed mount or a removal. */
void lichuang_sd_start(void);

/* Try to mount now; ESP_OK when already mounted. */
esp_err_t lichuang_sd_mount(void);

/* True while a card is mounted at /sdcard. */
bool lichuang_sd_mounted(void);

/* Free and total bytes on the card; false when no card is mounted. */
bool lichuang_sd_space(uint64_t *free_bytes, uint64_t *total_bytes);

#ifdef __cplusplus
}
#endif
