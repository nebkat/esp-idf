/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_attr.h"
#include "esp_clk_internal.h"
#include "esp_app_format.h"
#include "esp_bootloader_desc.h"
#include "esp_flash_partitions.h"
#include "esp_rom_spiflash.h"
#include "hal/cache_hal.h"
#include "hal/cache_ll.h"
#include "soc/soc_caps.h"
#if SOC_RECOVERY_BOOTLOADER_SUPPORTED
#include "esp_rom_sys.h"
#endif

typedef struct {
    esp_image_header_t header;
    esp_image_segment_header_t segment;
    esp_bootloader_desc_t desc;
} __attribute__((packed)) bootloader_image_start_t;

/* Reads through the ROM with the cache off, as the flash driver is not initialised this early */
static IRAM_ATTR NOINLINE_ATTR bool read_bootloader_image_start(uint32_t words[])
{
#if SOC_RECOVERY_BOOTLOADER_SUPPORTED
    const uint32_t bootloader_offset = esp_rom_get_bootloader_offset();
#else
    const uint32_t bootloader_offset = ESP_PRIMARY_BOOTLOADER_OFFSET;
#endif
    cache_hal_disable(CACHE_LL_LEVEL_EXT_MEM, CACHE_TYPE_ALL);
    const esp_rom_spiflash_result_t result = esp_rom_spiflash_read(bootloader_offset, words, sizeof(bootloader_image_start_t));
    cache_hal_enable(CACHE_LL_LEVEL_EXT_MEM, CACHE_TYPE_ALL);
    return result == ESP_ROM_SPIFLASH_RESULT_OK;
}

static bool parse_number(const char **cursor, unsigned *out)
{
    const char *start = *cursor;
    unsigned value = 0;
    while (**cursor >= '0' && **cursor <= '9') {
        value = value * 10 + (unsigned)(**cursor - '0');
        (*cursor)++;
    }
    *out = value;
    return *cursor != start;
}

/*
 * The fix (fix(bbpll): fix bbpll calibration may stop early bug) reached v5.2 after v5.2-beta2, so a v5.2
 * prerelease counts as unfixed. Bootloaders before v5.2 have no description, so they count as unfixed too.
 */
static bool idf_version_calibrates_bbpll(const char *idf_ver)
{
    const char *cursor = idf_ver;
    unsigned major, minor;
    if (*cursor++ != 'v' || !parse_number(&cursor, &major) || *cursor++ != '.' || !parse_number(&cursor, &minor)) {
        return false;
    }
    if (major != 5) {
        return major > 5;
    }
    if (minor != 2) {
        return minor > 2;
    }
    return strncmp(cursor, "-dev", 4) != 0 && strncmp(cursor, "-beta", 5) != 0;
}

bool esp_clk_bootloader_calibrates_bbpll(void)
{
    uint32_t words[(sizeof(bootloader_image_start_t) + sizeof(uint32_t) - 1) / sizeof(uint32_t)];
    if (!read_bootloader_image_start(words)) {
        return false;
    }

    bootloader_image_start_t image;
    memcpy(&image, words, sizeof(image));
    if (image.header.magic != ESP_IMAGE_HEADER_MAGIC || image.desc.magic_byte != ESP_BOOTLOADER_DESC_MAGIC_BYTE) {
        return false;
    }

    char idf_ver[sizeof(image.desc.idf_ver) + 1] = { 0 };
    memcpy(idf_ver, image.desc.idf_ver, sizeof(image.desc.idf_ver));
    return idf_version_calibrates_bbpll(idf_ver);
}
