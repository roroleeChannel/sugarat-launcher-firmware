/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 *
 * Persistent store for community covers and the last catalog, kept in the unused tail of the running
 * launcher partition: from the end of the launcher image, rounded up to 64 KiB, to the partition end.
 * Flashing a larger launcher overwrites part of the tail; entries there fail their checks and are dropped.
 *
 * Each entry starts on a 4 KiB sector with a header (magic, key, length, CRC-32 of the data, sequence,
 * header CRC) that is written last, so an entry cut short by power loss is never found. Removing an
 * entry clears its magic word without an erase. Unused prefetches are removed before demand-loaded
 * covers; the catalog is never removed to make room for a cover.
 *
 * Reads go through a memory mapping and never stop the CPU caches. Erasing and writing do (each
 * 4 KiB erase stalls both cores for tens of milliseconds), so cover_cache_put() checks `quiet`
 * before every sector and gives up while the UI is animating. All functions are thread-safe.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define COVER_CACHE_COVER_MAX (96 * 1024)    /**< Larger covers are not stored. */

typedef enum { CACHE_COVER = 1, CACHE_CATALOG = 2, CACHE_PREFETCH = 3 } cover_cache_kind_t;

typedef enum {
    CACHE_STORED,    /**< Written, or an identical entry already existed. */
    CACHE_BUSY,      /**< `quiet` returned false; nothing changed, try again later. */
    CACHE_REFUSED,   /**< Too large, no room, or the store is unavailable. */
} cover_cache_put_t;

/** Map the store and index its entries. Without a usable tail the store stays empty and every put
 * is refused. Call once before any other function. */
void cover_cache_init(void);

/** @returns A 64-bit FNV-1a hash of `text`, used as the key of a cover URL. */
uint64_t cover_cache_key(const char *text);

/** @returns True when an entry with `key` exists. */
bool cover_cache_has(uint64_t key);

/** @returns Whether a prefetched cover of `len` bytes fits without evicting any entries. */
bool cover_cache_prefetch_fits(size_t len);

/** Pass the data of entry `key` to `use` while the entry is guaranteed to stay in place. An entry
 * whose data fails its CRC is treated as missing and reclaimed by a later put. `aux` receives the value given to cover_cache_put().
 * @returns False when there is no valid entry; `use` is then not called. */
bool cover_cache_read(uint64_t key, void (*use)(const uint8_t *data, size_t len, uint16_t aux, void *context), void *context);

/** Store `data` under `key`, replacing an older entry with the same key. Cover entries removed to
 * make room are unread prefetches first, then the least recently read or stored.
 * Prefetched covers never evict another entry.
 * @param aux Caller value returned by cover_cache_read(), such as a record size.
 * @param quiet Polled before each erase and write; returning false abandons the put. */
cover_cache_put_t cover_cache_put(uint64_t key, cover_cache_kind_t kind, uint16_t aux, const void *data, size_t len,
                                  bool (*quiet)(void));

/** Remove every cover entry whose key `keep` rejects. */
void cover_cache_prune(bool (*keep)(uint64_t key, void *context), void *context);
