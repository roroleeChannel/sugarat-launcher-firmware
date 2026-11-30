/* SPDX-License-Identifier: Apache-2.0 */
/** Preserve the legacy badge's FAT volume while converting its physical sectors to ESP-IDF wear levelling. */
#include "appdata_legacy.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdgoods_input.h"

enum {
    SECTOR = 4096,
    APPDATA_SIZE = 16 * 1024 * 1024,
    LEGACY_SECTORS = 3298,
    LEGACY_SIZE = LEGACY_SECTORS * SECTOR,
    JOURNAL = 0xf00000,
    WL_STATE_SIZE = 17 * SECTOR,
    WL_CONFIG = APPDATA_SIZE - SECTOR,
    WL_STATE_2 = WL_CONFIG - WL_STATE_SIZE,
    WL_STATE_1 = WL_STATE_2 - WL_STATE_SIZE,
    WL_DATA_PAGES = WL_STATE_1 / SECTOR,
    STOCK_WL_SIZE = 13 * 1024 * 1024,
    STOCK_WL_STATE_SIZE = 14 * SECTOR,
    STOCK_WL_CONFIG = STOCK_WL_SIZE - SECTOR,
    STOCK_WL_STATE_2 = STOCK_WL_CONFIG - STOCK_WL_STATE_SIZE,
    STOCK_WL_STATE_1 = STOCK_WL_STATE_2 - STOCK_WL_STATE_SIZE,
    WL_RECORD_WORDS = 4,
};

static const char *const TAG = "appdata_legacy";
/* A fully programmed header authorizes replay. The format and progress addresses are fixed for V1. */
static const uint8_t HEADER[16] = "SUGARAT_FAT1";
static const uint8_t STOCK_WL_HEADER[sizeof HEADER] = "SUGARAT_FAT2";
static const size_t PROGRESS = JOURNAL + sizeof HEADER;
static const size_t COMPLETE = JOURNAL + sizeof HEADER + LEGACY_SECTORS * sizeof(uint32_t);
_Static_assert(LEGACY_SIZE + SECTOR <= JOURNAL, "journal must follow relocated FAT volume");
_Static_assert(LEGACY_SIZE + SECTOR == STOCK_WL_STATE_1, "stock volume must end at its WL state");
_Static_assert(JOURNAL + sizeof HEADER + (LEGACY_SECTORS + 1) * sizeof(uint32_t) <= WL_STATE_1,
               "journal must precede wear-levelling records");

static bool filled(const uint8_t *data, size_t size, uint8_t value)
{
    for (size_t i = 0; i < size; ++i) {
        if (data[i] != value) return false;
    }
    return true;
}

static bool legacy_boot_sector(const uint8_t sector[SECTOR])
{
    /* BPB from the supported stock 4 KiB-sector FAT12 image. Volume serial numbers vary. */
    static const uint8_t layout[] = {
        0xeb, 0xfe, 0x90, 'M', 'S', 'D', 'O', 'S', '5', '.', '0',
        0x00, 0x10, 1, 1, 0, 2, 0, 2, LEGACY_SECTORS & 0xff, LEGACY_SECTORS >> 8,
        0xf8, 2, 0,
    };
    return memcmp(sector, layout, sizeof layout) == 0 &&
           memcmp(sector + 54, "FAT     ", 8) == 0 && sector[510] == 0x55 && sector[511] == 0xaa;
}

static esp_err_t require_erased(const esp_partition_t *part, size_t offset, size_t end, uint8_t *scratch)
{
    while (offset < end) {
        const size_t bytes = end - offset < SECTOR ? end - offset : SECTOR;
        ESP_RETURN_ON_ERROR(esp_partition_read(part, offset, scratch, bytes), TAG, "read reserved space");
        if (!filled(scratch, bytes, 0xff)) return ESP_ERR_NOT_SUPPORTED;
        offset += bytes;
    }
    return ESP_OK;
}

/* ESP-IDF 5.5 wear-levelling metadata. An empty tail or unused duplicate state maps logical
 * sector zero to physical sector one. A used or unrecognized tail cannot be migrated here. */
static esp_err_t check_wl_tail(const esp_partition_t *part, uint8_t *scratch, bool *blank)
{
    ESP_RETURN_ON_ERROR(esp_partition_read(part, WL_CONFIG, scratch, SECTOR), TAG, "read WL configuration");
    *blank = filled(scratch, SECTOR, 0xff);
    if (*blank) return require_erased(part, WL_STATE_1, APPDATA_SIZE, scratch);

    uint32_t config[12];
    memcpy(config, scratch, sizeof config);
    if (config[0] != 0 || config[1] != APPDATA_SIZE || config[2] != SECTOR ||
        config[3] != SECTOR || config[4] != 16 || config[5] != 16 ||
        config[6] != 2 || config[7] != 32 ||
        config[8] != esp_rom_crc32_le(UINT32_MAX, scratch, 32) ||
        !filled(scratch + sizeof config, SECTOR - sizeof config, 0xff)) return ESP_ERR_NOT_SUPPORTED;

    uint32_t first[16], second[16];
    ESP_RETURN_ON_ERROR(esp_partition_read(part, WL_STATE_1, first, sizeof first), TAG, "read first WL state");
    ESP_RETURN_ON_ERROR(esp_partition_read(part, WL_STATE_2, second, sizeof second), TAG, "read second WL state");
    if (memcmp(first, second, sizeof first) != 0 ||
        first[0] != 0 || first[1] != WL_DATA_PAGES || first[2] != 0 || first[3] != 0 ||
        first[4] != 16 || first[5] != SECTOR || first[6] != 2 ||
        first[15] != esp_rom_crc32_le(UINT32_MAX, (const uint8_t *)first, 60)) return ESP_ERR_NOT_SUPPORTED;
    ESP_RETURN_ON_ERROR(require_erased(part, WL_STATE_1 + sizeof first, WL_STATE_2, scratch), TAG, "check first WL log");
    return require_erased(part, WL_STATE_2 + sizeof second, WL_CONFIG, scratch);
}

/* Stock 13 MiB WL positions are relative to the start of the same appdata partition.
 * A completed rotation changes the whole mapping and requires offline recovery. */
static esp_err_t stock_wl_position(const esp_partition_t *part, uint8_t *first, uint8_t *second, size_t *position)
{
    uint32_t config[12];
    ESP_RETURN_ON_ERROR(esp_partition_read(part, STOCK_WL_CONFIG, config, sizeof config), TAG, "read stock WL config");
    if (config[0] != 0 || config[1] != STOCK_WL_SIZE || config[2] != SECTOR || config[3] != SECTOR ||
        config[4] != 16 || config[5] != 16 || config[6] != 2 || config[7] != 32) return ESP_ERR_NOT_FOUND;
    if (config[8] != esp_rom_crc32_le(UINT32_MAX, (const uint8_t *)config, 32)) return ESP_ERR_INVALID_CRC;

    size_t records = 0;
    bool end = false;
    uint32_t device_id = 0;
    for (size_t offset = 0; offset < STOCK_WL_STATE_SIZE; offset += SECTOR) {
        ESP_RETURN_ON_ERROR(esp_partition_read(part, STOCK_WL_STATE_1 + offset, first, SECTOR), TAG, "read stock WL state");
        ESP_RETURN_ON_ERROR(esp_partition_read(part, STOCK_WL_STATE_2 + offset, second, SECTOR), TAG, "read stock WL backup");
        if (memcmp(first, second, SECTOR) != 0) return ESP_ERR_INVALID_CRC;
        uint32_t state[16];
        if (!offset) {
            memcpy(state, first, sizeof state);
            if (state[15] != esp_rom_crc32_le(UINT32_MAX, first, 60)) return ESP_ERR_INVALID_CRC;
            if (state[0] != 0 || state[1] != LEGACY_SECTORS + 1 || state[2] != 0 ||
                state[4] != 16 || state[5] != SECTOR || state[6] != 2) return ESP_ERR_NOT_SUPPORTED;
            device_id = state[7];
        }
        uint32_t actual[WL_RECORD_WORDS];
        for (size_t i = offset ? 0 : sizeof state; i < SECTOR; i += sizeof actual) {
            if (filled(first + i, sizeof actual, 0xff)) {
                end = true;
                if (!filled(first + i, SECTOR - i, 0xff)) return ESP_ERR_NOT_SUPPORTED;
                break;
            }
            if (end || records >= LEGACY_SECTORS) return ESP_ERR_NOT_SUPPORTED;
            memcpy(actual, first + i, sizeof actual);
            for (size_t word = 0; word < WL_RECORD_WORDS; ++word) {
                uint32_t value = device_id + records * WL_RECORD_WORDS + word;
                if (actual[word] != esp_rom_crc32_le(UINT32_MAX, (const uint8_t *)&value, sizeof value))
                    return ESP_ERR_INVALID_CRC;
            }
            ++records;
        }
    }
    *position = records;
    return ESP_OK;
}

static size_t source_offset(size_t sector, size_t move_sectors)
{
    return (sector + (sector >= move_sectors)) * SECTOR;
}

static esp_err_t program_checked(const esp_partition_t *part, size_t offset,
                                const void *data, size_t bytes, void *verify)
{
    ESP_RETURN_ON_ERROR(esp_partition_write(part, offset, data, bytes), TAG, "write migrated data");
    ESP_RETURN_ON_ERROR(esp_partition_read(part, offset, verify, bytes), TAG, "verify migrated data");
    return memcmp(data, verify, bytes) == 0 ? ESP_OK : ESP_ERR_INVALID_CRC;
}

static esp_err_t begin_migration(const esp_partition_t *part, uint8_t *source, uint8_t *destination,
                                 const uint8_t header[sizeof HEADER], size_t move_sectors)
{
    ESP_RETURN_ON_ERROR(esp_partition_read(part, source_offset(0, move_sectors), source, SECTOR), TAG, "read volume boot sector");
    if (!legacy_boot_sector(source)) return ESP_ERR_NOT_SUPPORTED;
    for (size_t i = 1; i <= 2; ++i) {
        ESP_RETURN_ON_ERROR(esp_partition_read(part, source_offset(i, move_sectors), source, SECTOR), TAG, "read primary FAT");
        ESP_RETURN_ON_ERROR(esp_partition_read(part, source_offset(i + 2, move_sectors), destination, SECTOR), TAG, "read second FAT");
        if (memcmp(source, destination, SECTOR) != 0) return ESP_ERR_INVALID_CRC;
    }
    if (header == HEADER)
        ESP_RETURN_ON_ERROR(require_erased(part, LEGACY_SIZE, LEGACY_SIZE + SECTOR, source), TAG, "check destination space");
    ESP_RETURN_ON_ERROR(require_erased(part, PROGRESS, COMPLETE + sizeof(uint32_t), source), TAG, "check migration log space");
    return program_checked(part, JOURNAL, header, sizeof HEADER, source);
}

static esp_err_t copy_migration(const esp_partition_t *part, uint8_t *source, uint8_t *destination, size_t move_sectors)
{
    const uint32_t written = 0;
    ESP_LOGI(TAG, "Migrating legacy badge storage");
    for (size_t i = LEGACY_SECTORS - move_sectors; i < LEGACY_SECTORS; ++i) {
        if (i % 16 == 0) sdgoods_touch_flash_window(SDGOODS_TOUCH_FLASH_WIN_MAX_MS);
        const size_t checkpoint = PROGRESS + i * sizeof written;
        uint32_t record;
        ESP_RETURN_ON_ERROR(esp_partition_read(part, checkpoint, &record, sizeof record), TAG, "read migration log");
        if (record == written) continue;

        /* Back-to-front copies leave this source readable until its verified destination is logged. */
        const size_t from = (LEGACY_SECTORS - i - 1) * SECTOR;
        const size_t to = from + SECTOR;
        ESP_RETURN_ON_ERROR(esp_partition_read(part, from, source, SECTOR), TAG, "read legacy sector");
        ESP_RETURN_ON_ERROR(esp_partition_read(part, to, destination, SECTOR), TAG, "read migration destination");
        if (memcmp(source, destination, SECTOR) != 0) {
            ESP_RETURN_ON_ERROR(esp_partition_erase_range(part, to, SECTOR), TAG, "erase migration destination");
            if (!filled(source, SECTOR, 0xff)) {
                ESP_RETURN_ON_ERROR(program_checked(part, to, source, SECTOR, destination), TAG, "copy legacy sector");
            } else {
                ESP_RETURN_ON_ERROR(require_erased(part, to, to + SECTOR, destination), TAG, "verify erased destination");
            }
        }
        ESP_RETURN_ON_ERROR(program_checked(part, checkpoint, &written, sizeof written, &record), TAG, "commit sector");
        if (i % 32 == 0) vTaskDelay(1);
    }

    /* The original boot sector is now durable at physical sector one. Sector zero is the WL dummy. */
    uint32_t verify;
    sdgoods_touch_flash_window(SDGOODS_TOUCH_FLASH_WIN_MAX_MS);
    ESP_RETURN_ON_ERROR(esp_partition_erase_range(part, 0, SECTOR), TAG, "erase WL dummy sector");
    ESP_RETURN_ON_ERROR(require_erased(part, 0, SECTOR, destination), TAG, "verify WL dummy sector");
    ESP_RETURN_ON_ERROR(program_checked(part, COMPLETE, &written, sizeof written, &verify), TAG, "finish migration");
    ESP_LOGI(TAG, "Legacy badge storage migrated");
    return ESP_OK;
}

static esp_err_t run_migration(const esp_partition_t *part, uint8_t *source, uint8_t *destination,
                               const uint8_t header[sizeof HEADER], size_t move_sectors, bool resume)
{
    sdgoods_touch_flash_window(SDGOODS_TOUCH_FLASH_WIN_MAX_MS);
    esp_err_t result = resume ? ESP_OK : begin_migration(part, source, destination, header, move_sectors);
    if (result == ESP_OK) result = copy_migration(part, source, destination, move_sectors);
    sdgoods_touch_flash_window_end();
    return result;
}

static esp_err_t migrate(const esp_partition_t *part, uint8_t *source, uint8_t *destination)
{
    uint8_t header[sizeof HEADER];
    ESP_RETURN_ON_ERROR(esp_partition_read(part, JOURNAL, header, sizeof header), TAG, "read migration header");
    const bool resume_raw = memcmp(header, HEADER, sizeof header) == 0;
    const bool resume_stock_wl = memcmp(header, STOCK_WL_HEADER, sizeof header) == 0;
    bool blank;
    if (resume_raw || resume_stock_wl) {
        uint32_t complete;
        ESP_RETURN_ON_ERROR(esp_partition_read(part, COMPLETE, &complete, sizeof complete), TAG, "read migration result");
        if (complete == 0) return ESP_OK;
        ESP_RETURN_ON_ERROR(check_wl_tail(part, source, &blank), TAG, "check interrupted migration's wear levelling");
        if (resume_raw) return run_migration(part, source, destination, HEADER, LEGACY_SECTORS, true);
        if (!blank) return ESP_ERR_NOT_SUPPORTED;
        size_t position;
        ESP_RETURN_ON_ERROR(stock_wl_position(part, source, destination, &position), TAG, "recover stock WL position");
        return run_migration(part, source, destination, STOCK_WL_HEADER, position, true);
    }

    const esp_err_t tail = check_wl_tail(part, source, &blank);
    if (tail == ESP_ERR_NOT_SUPPORTED) return ESP_OK;
    ESP_RETURN_ON_ERROR(tail, TAG, "read wear-levelling layout");
    size_t move_sectors;
    const esp_err_t stock = blank ? stock_wl_position(part, source, destination, &move_sectors) : ESP_ERR_NOT_FOUND;
    const uint8_t *expected = STOCK_WL_HEADER;
    if (stock == ESP_ERR_NOT_FOUND) {
        expected = HEADER;
        move_sectors = LEGACY_SECTORS;
    } else {
        ESP_RETURN_ON_ERROR(stock, TAG, "read stock WL position");
    }

    /* A torn header write is safe to complete only while the rest of the log is erased. */
    for (size_t i = 0; i < sizeof header; ++i) {
        if ((header[i] & expected[i]) != expected[i]) return ESP_OK;
    }
    if (expected == STOCK_WL_HEADER)
        return run_migration(part, source, destination, expected, move_sectors, false);

    ESP_RETURN_ON_ERROR(esp_partition_read(part, 0, source, SECTOR), TAG, "read legacy boot sector");
    if (!legacy_boot_sector(source)) return ESP_OK;
    ESP_RETURN_ON_ERROR(esp_partition_read(part, SECTOR, destination, SECTOR), TAG, "read WL boot sector");
    if (destination[510] == 0x55 && destination[511] == 0xaa) return ESP_OK;

    return run_migration(part, source, destination, expected, move_sectors, false);
}

esp_err_t sdgoods_appdata_migrate_legacy(const esp_partition_t *part)
{
    if (part->address != 0x1000000 || part->size != APPDATA_SIZE || part->encrypted || part->readonly) return ESP_OK;
    uint8_t *buffers = heap_caps_malloc(2 * SECTOR, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buffers) return ESP_ERR_NO_MEM;
    const esp_err_t result = migrate(part, buffers, buffers + SECTOR);
    free(buffers);
    return result;
}
