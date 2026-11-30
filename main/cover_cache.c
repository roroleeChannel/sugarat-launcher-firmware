/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 */
#include "cover_cache.h"
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "flash_layout.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "cover_cache";
#define SECTOR      0x1000u
#define MAGIC       0x31434753u   /* "SGC1" */
#define MIN_BYTES   (128 * 1024)  /* a smaller tail is not worth using */

typedef struct {
    uint32_t magic;
    uint16_t kind, aux;
    uint64_t key;
    uint32_t len, crc, seq, header_crc;
} header_t;
_Static_assert(sizeof(header_t) == 32, "header layout");

typedef struct {
    uint64_t key;
    uint32_t len, seq, used;
    uint16_t first, count, kind, aux;
    bool checked;                 /* data CRC already verified */
    bool bad;                     /* data failed its CRC; removed first when space is needed */
} entry_t;

static struct {
    SemaphoreHandle_t lock;
    const uint8_t *map;           /* mapped store, NULL when unavailable */
    uint32_t base;                /* absolute flash address of sector 0 */
    int sectors;
    uint8_t *busy;                /* per sector: owned by an entry or a put in progress */
    entry_t *entries;
    int count;
    uint32_t seq, clock;
} s;

static void lock(void) { xSemaphoreTake(s.lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s.lock); }

static uint32_t header_crc(const header_t *h) { return esp_rom_crc32_le(0, (const uint8_t *)h, offsetof(header_t, header_crc)); }

static int sectors_for(size_t len) { return (int)((sizeof(header_t) + len + SECTOR - 1) / SECTOR); }

uint64_t cover_cache_key(const char *text) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (; *text; text++) h = (h ^ (uint8_t)*text) * 0x100000001b3ull;
    return h;
}

static int find(uint64_t key) {
    for (int i = 0; i < s.count; i++) if (s.entries[i].key == key && !s.entries[i].bad) return i;
    return -1;
}

/* Clear the entry's magic word (a 1-to-0 write needs no erase) and forget it. Called under the lock. */
static void drop(int i) {
    entry_t e = s.entries[i];
    uint32_t zero = 0;
    if (flash_layout_write(s.base + e.first * SECTOR, &zero, sizeof zero) != ESP_OK)
        ESP_LOGW(TAG, "could not clear entry at sector %u", e.first);
    memset(s.busy + e.first, 0, e.count);
    s.entries[i] = s.entries[--s.count];
}

void cover_cache_init(void) {
    s.lock = xSemaphoreCreateMutex();
    const esp_partition_t *part = esp_ota_get_running_partition();
    esp_image_metadata_t meta;
    const esp_partition_pos_t pos = { .offset = part->address, .size = part->size };
    if (!s.lock || esp_image_get_metadata(&pos, &meta) != ESP_OK) { ESP_LOGW(TAG, "launcher image unreadable; no cache"); return; }
    uint32_t start = (meta.image_len + 0xFFFFu) & ~0xFFFFu;
    if (start >= part->size || part->size - start < MIN_BYTES) { ESP_LOGW(TAG, "no room after the launcher image; no cache"); return; }
    uint32_t bytes = part->size - start;
    const void *map;
    esp_partition_mmap_handle_t handle;
    if (esp_partition_mmap(part, start, bytes, ESP_PARTITION_MMAP_DATA, &map, &handle) != ESP_OK) { ESP_LOGW(TAG, "mmap failed; no cache"); return; }
    s.sectors = bytes / SECTOR;
    s.busy = heap_caps_calloc(s.sectors, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s.entries = heap_caps_calloc(s.sectors, sizeof *s.entries, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s.busy || !s.entries) { free(s.busy); free(s.entries); esp_partition_munmap(handle); return; }
    s.map = map;
    s.base = part->address + start;
    uint32_t used_bytes = 0;
    for (int at = 0; at < s.sectors;) {
        const header_t *h = (const header_t *)(s.map + at * SECTOR);
        int n = h->magic == MAGIC && h->header_crc == header_crc(h) ? sectors_for(h->len) : 0;
        if (!n || at + n > s.sectors) { at++; continue; }
        s.entries[s.count++] = (entry_t){ .key = h->key, .len = h->len, .seq = h->seq, .used = h->seq,
                                          .first = (uint16_t)at, .count = (uint16_t)n, .kind = h->kind, .aux = h->aux };
        memset(s.busy + at, 1, n);
        if (h->seq > s.seq) s.seq = h->seq;
        used_bytes += h->len;
        at += n;
    }
    /* A replacement whose old entry was not yet cleared leaves two entries with one key. */
    for (int i = 0; i < s.count; i++)
        for (int j = s.count - 1; j > i; j--)
            if (s.entries[j].key == s.entries[i].key) {
                if (s.entries[j].seq > s.entries[i].seq) { entry_t t = s.entries[i]; s.entries[i] = s.entries[j]; s.entries[j] = t; }
                drop(j);
            }
    s.clock = s.seq;
    ESP_LOGI(TAG, "%u KiB at 0x%lx: %d entries, %u KiB used", (unsigned)(bytes / 1024), (unsigned long)s.base, s.count,
             (unsigned)(used_bytes / 1024));
}

bool cover_cache_has(uint64_t key) {
    if (!s.map) return false;
    lock();
    bool found = find(key) >= 0;
    unlock();
    return found;
}

bool cover_cache_read(uint64_t key, void (*use)(const uint8_t *data, size_t len, uint16_t aux, void *context), void *context) {
    if (!s.map) return false;
    lock();
    int i = find(key);
    bool ok = false;
    if (i >= 0) {
        entry_t *e = &s.entries[i];
        const uint8_t *data = s.map + e->first * SECTOR + sizeof(header_t);
        const header_t *h = (const header_t *)(s.map + e->first * SECTOR);
        if (!e->checked) e->checked = esp_rom_crc32_le(0, data, e->len) == h->crc;
        if (e->checked) {
            if (e->kind == CACHE_PREFETCH) e->kind = CACHE_COVER;
            e->used = ++s.clock;
            use(data, e->len, e->aux, context);
            ok = true;
        } else {
            /* Readers may be on the LVGL thread, which never writes flash; the next put reclaims it. */
            ESP_LOGW(TAG, "entry at sector %u is damaged", e->first);
            e->bad = true;
            e->used = 0;
        }
    }
    unlock();
    return ok;
}

/* First run of `need` free sectors, or -1. */
static int free_run(int need) {
    for (int at = 0, run = 0; at < s.sectors; at++) {
        run = s.busy[at] ? 0 : run + 1;
        if (run == need) return at - need + 1;
    }
    return -1;
}

bool cover_cache_prefetch_fits(size_t len) {
    if (!s.map || !len || len > COVER_CACHE_COVER_MAX) return false;
    int need = sectors_for(len);
    lock();
    bool fits = need <= s.sectors / 2 && free_run(need) >= 0;
    unlock();
    return fits;
}

static int oldest_cover(void) {
    int best = -1;
    for (int i = 0; i < s.count; i++)
        if (s.entries[i].kind != CACHE_CATALOG &&
            (best < 0 || (s.entries[i].kind == CACHE_PREFETCH && s.entries[best].kind != CACHE_PREFETCH) ||
             (s.entries[i].kind == s.entries[best].kind && s.entries[i].used < s.entries[best].used))) best = i;
    return best;
}

static void release(int first, int need) {
    lock();
    memset(s.busy + first, 0, need);
    unlock();
}

cover_cache_put_t cover_cache_put(uint64_t key, cover_cache_kind_t kind, uint16_t aux, const void *data, size_t len,
                                  bool (*quiet)(void)) {
    if (!s.map || !len) return CACHE_REFUSED;
    int need = sectors_for(len);
    if ((kind != CACHE_CATALOG && len > COVER_CACHE_COVER_MAX) || need > s.sectors / 2) return CACHE_REFUSED;
    uint32_t crc = esp_rom_crc32_le(0, data, len);
    lock();
    int old = find(key);
    if (old >= 0) {
        const header_t *h = (const header_t *)(s.map + s.entries[old].first * SECTOR);
        if (s.entries[old].len == len && h->crc == crc && s.entries[old].aux == aux) {
            s.entries[old].used = ++s.clock;
            unlock();
            return CACHE_STORED;
        }
    }
    if (!quiet()) { unlock(); return CACHE_BUSY; }
    int first;
    while ((first = free_run(need)) < 0) {
        int victim = kind == CACHE_PREFETCH ? -1 : oldest_cover();
        if (victim < 0) { unlock(); return CACHE_REFUSED; }
        drop(victim);
    }
    memset(s.busy + first, 1, need);
    unlock();

    uint32_t at = s.base + first * SECTOR;
    for (int i = 0; i < need; i++) {
        if (!quiet()) { release(first, need); return CACHE_BUSY; }
        if (flash_layout_erase(at + i * SECTOR, SECTOR) != ESP_OK) { release(first, need); return CACHE_REFUSED; }
    }
    const uint8_t *bytes = data;
    for (size_t done = 0; done < len;) {
        /* Chunks end on sector boundaries so each write stalls the caches only briefly. */
        size_t offset = sizeof(header_t) + done, chunk = SECTOR - offset % SECTOR;
        if (chunk > len - done) chunk = len - done;
        if (!quiet()) { release(first, need); return CACHE_BUSY; }
        if (flash_layout_write(at + offset, bytes + done, chunk) != ESP_OK) { release(first, need); return CACHE_REFUSED; }
        done += chunk;
    }
    lock();
    header_t h = { .magic = MAGIC, .kind = kind, .aux = aux, .key = key, .len = (uint32_t)len, .crc = crc, .seq = ++s.seq };
    h.header_crc = header_crc(&h);
    esp_err_t err = flash_layout_write(at, &h, sizeof h);
    if (err == ESP_OK) {
        if ((old = find(key)) >= 0) drop(old);
        s.entries[s.count++] = (entry_t){ .key = key, .len = (uint32_t)len, .seq = h.seq, .used = ++s.clock,
                                          .first = (uint16_t)first, .count = (uint16_t)need, .kind = kind, .aux = aux, .checked = true };
    } else {
        memset(s.busy + first, 0, need);
    }
    unlock();
    return err == ESP_OK ? CACHE_STORED : CACHE_REFUSED;
}

void cover_cache_prune(bool (*keep)(uint64_t key, void *context), void *context) {
    if (!s.map) return;
    lock();
    for (int i = s.count - 1; i >= 0; i--)
        if (s.entries[i].kind != CACHE_CATALOG && !keep(s.entries[i].key, context)) drop(i);
    unlock();
}
