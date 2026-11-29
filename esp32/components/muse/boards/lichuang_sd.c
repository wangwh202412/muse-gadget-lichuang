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

/* Lichuang TF card mount. Pins and 1-bit mode follow the vendor
 * firmware (xiaozhi-esp32's szpi-esp32s3 periph_storage.c: CLK 47,
 * CMD 48, D0 21, internal pull-up); the Muse firmware never mounted
 * the card before, so this file is the first mount on this board.
 *
 * The board has no card-detect pin, so a background task retries the
 * mount every 5 s while no card is mounted, and while one is mounted
 * it stats the mount point every 2 s: a pulled card makes the stat
 * fail, and the task unmounts and goes back to retrying. The task
 * runs on a PSRAM stack; internal RAM is too tight for another task.
 *
 * FATFS passes a caller's buffer straight to the SDMMC DMA when a
 * write is sector-aligned and at least one sector, so anything
 * written to the card must already live in DMA-capable memory
 * (internal RAM or PSRAM) -- never a pointer into flash. The HTTP
 * upload path honours this by receiving into a PSRAM buffer. */

#include "lichuang_sd.h"

#include "driver/sdmmc_host.h"
#include "driver/sdmmc_types.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <sys/stat.h>
#include <sys/statvfs.h>

static const char *TAG = "lichuang_sd";

#define SD_PIN_CLK GPIO_NUM_47
#define SD_PIN_CMD GPIO_NUM_48
#define SD_PIN_D0 GPIO_NUM_21

static sdmmc_card_t *s_card;
static bool s_started;
static lichuang_sd_state_t s_state = LICHUANG_SD_NONE;
static volatile bool s_format_once;
static volatile bool s_formatting;

static esp_err_t lichuang_sd_mount_fmt(bool fmt)
{
    if (s_card) return ESP_OK;

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1; /* 1-bit SD mode */
    slot.clk = SD_PIN_CLK;
    slot.cmd = SD_PIN_CMD;
    slot.d0 = SD_PIN_D0;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    const esp_vfs_fat_sdmmc_mount_config_t cfg = {
        /* One-shot only: set by lichuang_sd_request_format() for the
         * next attempt. It formats only when the card answers SD
         * init but has no FAT filesystem; a missing card fails at
         * init first, so nothing is ever formatted blindly. */
        .format_if_mount_failed = fmt,
        .max_files = 5,
        .allocation_unit_size = 4096,
    };

    esp_err_t err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &cfg,
                                            &s_card);
    if (err != ESP_OK) {
        s_card = NULL;
        return err;
    }
    ESP_LOGI(TAG, "TF card mounted at /sdcard (%llu MB)",
             (unsigned long long)(s_card->csd.capacity / (1024 * 1024)));
    return ESP_OK;
}

esp_err_t lichuang_sd_mount(void)
{
    return lichuang_sd_mount_fmt(false);
}

lichuang_sd_state_t lichuang_sd_state(void)
{
    if (s_card) return LICHUANG_SD_MOUNTED;
    return s_state;
}

bool lichuang_sd_formatting(void)
{
    return s_formatting;
}

void lichuang_sd_request_format(void)
{
    if (s_card) return; /* nothing to format while mounted */
    s_format_once = true;
    s_formatting = true;
}

bool lichuang_sd_mounted(void)
{
    return s_card != NULL;
}

bool lichuang_sd_space(uint64_t *free_bytes, uint64_t *total_bytes)
{
    if (!s_card) return false;
    struct statvfs s;
    if (statvfs("/sdcard", &s) != 0) return false;
    if (free_bytes) *free_bytes = (uint64_t)s.f_bfree * s.f_bsize;
    if (total_bytes) *total_bytes = (uint64_t)s.f_blocks * s.f_bsize;
    return true;
}

static void sd_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!s_card) {
            /* Consume a one-shot format request on this attempt only. */
            bool fmt = s_format_once;
            s_format_once = false;
            esp_err_t err = lichuang_sd_mount_fmt(fmt);
            s_formatting = false;
            if (err != ESP_OK) {
                /* No card: SD init times out. A card that answers
                 * init but has no FAT filesystem fails later, with
                 * ESP_FAIL -- that is the formattable case. */
                s_state = (err == ESP_ERR_TIMEOUT) ? LICHUANG_SD_NONE
                                                   : LICHUANG_SD_UNREADABLE;
                ESP_LOGD(TAG, "TF mount: %s", esp_err_to_name(err));
                vTaskDelay(pdMS_TO_TICKS(5000));
                continue;
            }
            s_state = LICHUANG_SD_MOUNTED;
        }
        /* Mounted: a pulled card makes the stat fail, so unmount and
         * go back to retrying. A present card answers the stat at
         * once, so this costs nothing while idle. */
        vTaskDelay(pdMS_TO_TICKS(2000));
        struct stat st;
        if (s_card && stat("/sdcard", &st) != 0) {
            ESP_LOGW(TAG, "TF card gone, unmounting");
            esp_vfs_fat_sdcard_unmount("/sdcard", s_card);
            s_card = NULL;
            s_state = LICHUANG_SD_NONE;
        }
    }
}

void lichuang_sd_start(void)
{
    if (s_started) return;
    s_started = true;
    if (xTaskCreateWithCaps(sd_task, "lichuang_sd", 8192, NULL, 2, NULL,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGW(TAG, "TF mount monitor unavailable");
        s_started = false;
    }
}
