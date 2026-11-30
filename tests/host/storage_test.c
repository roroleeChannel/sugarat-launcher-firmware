/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "appdata_legacy.h"
#include "esp_check.h"
#include "esp_rom_crc.h"
#include "sdgoods_input.h"

enum { SECTOR = 4096, VOLUME = 3298 * SECTOR, SIZE = 0x1000000, JOURNAL = 0xf00000,
       STOCK_STATE_1 = 3299 * SECTOR, STOCK_STATE_2 = 3313 * SECTOR,
       STOCK_CONFIG = 3327 * SECTOR, LOST_POWER = -1 };
static const esp_partition_t PART = {.address = 0x1000000, .size = SIZE};
static uint8_t flash[SIZE], original[SIZE];
static size_t fail_at;
static bool fail_erase, fault_armed;
static unsigned mutations;
static size_t stock_wl_position;
static bool stock_wl;

esp_err_t esp_partition_read(const esp_partition_t *part, size_t at, void *data, size_t size)
{
    assert(part == &PART && at + size <= SIZE);
    memcpy(data, flash + at, size);
    return ESP_OK;
}

esp_err_t esp_partition_write(const esp_partition_t *part, size_t at, const void *data, size_t size)
{
    assert(part == &PART && at + size <= SIZE);
    bool interrupted = fault_armed && !fail_erase && at == fail_at;
    const uint8_t *bytes = data;
    for (size_t i = 0; i < (interrupted ? size / 2 : size); ++i) flash[at + i] &= bytes[i];
    ++mutations;
    if (!interrupted) return ESP_OK;
    fault_armed = false;
    return LOST_POWER;
}

esp_err_t esp_partition_erase_range(const esp_partition_t *part, size_t at, size_t size)
{
    assert(part == &PART && at + size <= SIZE && at % SECTOR == 0 && size == SECTOR);
    bool interrupted = fault_armed && fail_erase && at == fail_at;
    memset(flash + at, 0xff, interrupted ? size / 2 : size);
    ++mutations;
    if (!interrupted) return ESP_OK;
    fault_armed = false;
    return LOST_POWER;
}

uint32_t esp_rom_crc32_le(uint32_t seed, const uint8_t *data, size_t length)
{
    uint32_t crc = ~seed;
    while (length--) {
        crc ^= *data++;
        for (unsigned i = 0; i < 8; ++i) crc = (crc >> 1) ^ (crc & 1 ? 0xedb88320u : 0);
    }
    return ~crc;
}

void vTaskDelay(uint32_t ticks) { assert(ticks == 1); }
void sdgoods_touch_flash_window(int ms) { assert(ms == SDGOODS_TOUCH_FLASH_WIN_MAX_MS); }
void sdgoods_touch_flash_window_end(void) { }

static void legacy_fixture(void)
{
    memset(original, 0xff, sizeof original);
    static const uint8_t boot[] = {
        0xeb, 0xfe, 0x90, 'M', 'S', 'D', 'O', 'S', '5', '.', '0',
        0, 0x10, 1, 1, 0, 2, 0, 2, 0xe2, 0x0c, 0xf8, 2, 0,
    };
    memset(original, 0, SECTOR);
    memcpy(original, boot, sizeof boot);
    memcpy(original + 54, "FAT     ", 8);
    original[510] = 0x55;
    original[511] = 0xaa;
    memset(original + 1 * SECTOR, 1, SECTOR);
    memset(original + 3 * SECTOR, 1, SECTOR);
    memset(original + 5 * SECTOR, 2, SECTOR);
    memset(original + VOLUME - SECTOR, 3, SECTOR);
    memset(original + VOLUME + SECTOR, 4, SECTOR);
}

static void assert_migrated(void)
{
    for (size_t i = 0; i < SECTOR; ++i) assert(flash[i] == 0xff);
    const size_t copied = stock_wl ? stock_wl_position * SECTOR : VOLUME;
    assert(memcmp(flash + SECTOR, original, copied) == 0);
    assert(memcmp(flash + SECTOR + copied, original + SECTOR + copied, VOLUME - copied) == 0);
    const size_t log_end = JOURNAL + 16 + (3298 + 1) * sizeof(uint32_t);
    assert(memcmp(flash + VOLUME + SECTOR, original + VOLUME + SECTOR, JOURNAL - VOLUME - SECTOR) == 0);
    assert(memcmp(flash + log_end, original + log_end, SIZE - log_end) == 0);
    mutations = 0;
    assert(sdgoods_appdata_migrate_legacy(&PART) == ESP_OK && mutations == 0);
}

static void interrupted_migration(size_t at, bool erase)
{
    memcpy(flash, original, SIZE);
    fail_at = at;
    fail_erase = erase;
    fault_armed = true;
    const esp_err_t result = sdgoods_appdata_migrate_legacy(&PART);
    if (result != LOST_POWER) fprintf(stderr, "Expected interrupted %s at %#zx, got %d\n",
                                      erase ? "erase" : "write", at, result);
    assert(result == LOST_POWER);
    assert(!fault_armed);
    assert(sdgoods_appdata_migrate_legacy(&PART) == ESP_OK);
    assert_migrated();
}

static void stock_wl_fixture(size_t position)
{
    legacy_fixture();
    stock_wl = true;
    stock_wl_position = position;
    const size_t split = position * SECTOR;
    memmove(original + split + SECTOR, original + split, VOLUME - split);
    memset(original + split, 0x5a, SECTOR);
    memset(original + STOCK_STATE_1, 0xff, STOCK_CONFIG + SECTOR - STOCK_STATE_1);
    uint32_t config[12] = {0, 13 * 1024 * 1024, SECTOR, SECTOR, 16, 16, 2, 32};
    config[8] = esp_rom_crc32_le(UINT32_MAX, (const uint8_t *)config, 32);
    memcpy(original + STOCK_CONFIG, config, sizeof config);
    uint32_t state[16] = {0, 3299, 0, 0, 16, SECTOR, 2, 1961670196};
    state[15] = esp_rom_crc32_le(UINT32_MAX, (const uint8_t *)state, 60);
    memcpy(original + STOCK_STATE_1, state, sizeof state);
    for (size_t i = 0; i < position; ++i) {
        uint32_t record[4];
        for (size_t word = 0; word < 4; ++word) {
            uint32_t value = state[7] + i * 4 + word;
            record[word] = esp_rom_crc32_le(UINT32_MAX, (const uint8_t *)&value, sizeof value);
        }
        memcpy(original + STOCK_STATE_1 + sizeof state + i * sizeof record, record, sizeof record);
    }
    memcpy(original + STOCK_STATE_2, original + STOCK_STATE_1, STOCK_STATE_2 - STOCK_STATE_1);
}

int main(int argc, char *argv[])
{
    if (argc == 2 || argc == 3) {
        stock_wl = argc == 3;
        if (stock_wl) {
            stock_wl_position = strtoul(argv[2], NULL, 10);
            assert(stock_wl_position <= 3298);
        }
        FILE *raw = fopen(argv[1], "rb");
        assert(raw && fread(original, 1, SIZE, raw) == SIZE && fgetc(raw) == EOF);
        assert(fclose(raw) == 0);
        memcpy(flash, original, SIZE);
        assert(sdgoods_appdata_migrate_legacy(&PART) == ESP_OK);
        assert_migrated();
        puts("Captured logical volume retained byte for byte");
        return 0;
    }
    legacy_fixture();
    interrupted_migration(JOURNAL, false);
    interrupted_migration(VOLUME, false);
    interrupted_migration(VOLUME - SECTOR, true);
    interrupted_migration(JOURNAL + 16 + 4, false);
    interrupted_migration(SECTOR, false);
    interrupted_migration(0, true);
    interrupted_migration(JOURNAL + 16 + 3298 * 4, false);

    memcpy(flash, original, SIZE);
    flash[3 * SECTOR] = 0;
    mutations = 0;
    assert(sdgoods_appdata_migrate_legacy(&PART) == ESP_ERR_INVALID_CRC && mutations == 0);
    memcpy(flash, original, SIZE);
    flash[JOURNAL + 4096] = 0;
    assert(sdgoods_appdata_migrate_legacy(&PART) == ESP_ERR_NOT_SUPPORTED && mutations == 0);
    memset(flash, 0xff, SIZE);
    memcpy(flash + SECTOR, original, VOLUME);
    assert(sdgoods_appdata_migrate_legacy(&PART) == ESP_OK && mutations == 0);

    stock_wl_fixture(0);
    interrupted_migration(0, true);
    stock_wl_fixture(3);
    interrupted_migration(JOURNAL, false);
    interrupted_migration(3 * SECTOR, true);
    interrupted_migration(2 * SECTOR, false);
    interrupted_migration(JOURNAL + 16 + (3298 - 3) * 4, false);
    interrupted_migration(0, true);
    interrupted_migration(JOURNAL + 16 + 3298 * 4, false);
    memcpy(flash, original, SIZE);
    flash[STOCK_STATE_2 + 64] ^= 1;
    mutations = 0;
    assert(sdgoods_appdata_migrate_legacy(&PART) == ESP_ERR_INVALID_CRC && mutations == 0);
    memcpy(flash, original, SIZE);
    flash[4 * SECTOR] ^= 1;
    assert(sdgoods_appdata_migrate_legacy(&PART) == ESP_ERR_INVALID_CRC && mutations == 0);
    puts("Legacy FAT and stock wear levelling migration preserve logical sectors across interrupted writes");
    return 0;
}
