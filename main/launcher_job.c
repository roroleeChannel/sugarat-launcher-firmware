/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 */
#include "launcher_job.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cover_cache.h"
#include "esp_app_desc.h"
#include "sdkconfig.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "launcher_wifi.h"
#include "slot_table.h"

static const char *TAG = "job";
/* Internal-RAM stack: flash writes run on this task, and a PSRAM stack is unreachable while the cache is off. */
#define STACK_BYTES   10240
#define FINISHED      4
#define FAILED_MAX    64
#define PENDING_MAX   24
#define PENDING_BYTES (1536 * 1024)
#define QUIET_US      (700 * 1000)    /* UI time without animation or touch before flash is written */
#define STILL_US      (150 * 1000)    /* UI time without motion before an icon is decoded */
#define STILL_WAIT_MS 3000            /* longest an icon decode waits for a still screen */
#define IDLE_WAIT_MS  150
#define CATALOG_KEY   0x5347434154414c31ull   /* "SGCATAL1" */
#define SOURCE_AUX    1                       /* cache entry holds a PLAY_ICON_SOURCE_BYTES icon source */

typedef struct { uint64_t key; uint32_t id, used; play_icon_t *icon; } icon_slot_t;

/* A downloaded cover or catalog waiting for a quiet moment to be written to the cover cache. */
typedef struct { uint64_t key; cover_cache_kind_t kind; uint16_t aux; uint8_t *data; size_t len; } pending_t;

static struct {
    SemaphoreHandle_t lock, pending_lock, flush_lock, wake;
    launcher_job_status_t status;
    atomic_bool busy, cancel, job_ready;
    volatile uint32_t received;
    int release[APP_STORE_MAX], release_count;
    uint32_t detail_id;
    char code[7];
    app_problem_t sink_problem;
    /* Catalog, published under `lock`. */
    launcher_entry_t *catalog;
    int catalog_count;
    community_status_t catalog_status;
    volatile bool complete;
    volatile uint32_t revision, icon_revision;
    community_play_t lookup;              /* play of the last resolved download code */
    /* Decoded icons and the UI's demand, under `lock`. */
    icon_slot_t icons[LAUNCHER_ICON_CAP];
    uint32_t clock;
    uint32_t failed[FAILED_MAX];          /* product IDs whose cover failed; cleared when the catalog is listed */
    int failed_next;
    uint32_t want[LAUNCHER_WANT_MAX];
    int want_count, want_decode;
    /* Covers not yet in flash; only the worker adds or removes, others read under `pending_lock`. */
    pending_t pending[PENDING_MAX];
    int pending_count;
    size_t pending_bytes;
    volatile int64_t ui_busy_at, ui_motion_at;
    launcher_job_status_t finished[FINISHED];   /* most recent finished jobs, by sequence */
    int finished_next;
} s = { .catalog_status = COMMUNITY_OFFLINE };

static void lock(void) { xSemaphoreTake(s.lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s.lock); }
static void touch(void) { s.revision++; }
static void *psram(size_t bytes) { return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }

static void set_step(launcher_job_step_t step) { lock(); s.status.step = step; unlock(); }

/* A non-NONE return records the mode that the network worker must restore. */
static wifi_ps_type_t suspend_modem_sleep(void) {
    wifi_ps_type_t saved;
    if (esp_wifi_get_ps(&saved) != ESP_OK || saved == WIFI_PS_NONE ||
        esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK) return WIFI_PS_NONE;
    return saved;
}

static void restore_modem_sleep(wifi_ps_type_t saved) {
    if (saved == WIFI_PS_NONE) return;
    esp_err_t err = esp_wifi_set_ps(saved);
    if (err != ESP_OK) ESP_LOGW(TAG, "Wi-Fi power save restore failed: %s", esp_err_to_name(err));
}

static bool ui_quiet(void) { return esp_timer_get_time() - s.ui_busy_at > QUIET_US; }

void launcher_job_ui_busy(void) { s.ui_busy_at = esp_timer_get_time(); }

void launcher_job_ui_motion(void) { s.ui_motion_at = esp_timer_get_time(); }

/* Decoding reads and writes PSRAM hard enough to slow the frame being drawn; let motion finish first. */
static void wait_still(void) {
    for (int waited = 0; !s.job_ready && esp_timer_get_time() - s.ui_motion_at < STILL_US && waited < STILL_WAIT_MS; waited += 20)
        vTaskDelay(pdMS_TO_TICKS(20));
}

/* ---- decoded icons ---- */

static const community_play_t *icon_play_locked(uint32_t id) {
    for (int i = 0; i < s.catalog_count; i++)
        if (s.catalog[i].play.product_id == id && s.catalog[i].play.icon_url[0]) return &s.catalog[i].play;
    return s.lookup.product_id == id && s.lookup.icon_url[0] ? &s.lookup : NULL;
}

static uint64_t source_key(const community_play_t *play) {
    if (!play || !play->icon_url[0]) return 0;
    if (!play->icon_versioned) return cover_cache_key(play->icon_url) ^ 0x534f555243453131ull;
    char identity[sizeof "icon-v1:4294967295:" + 64];
    int prefix = snprintf(identity, sizeof identity, "icon-v1:%lu:", (unsigned long)play->product_id);
    const char *hex = "0123456789abcdef";
    for (size_t i = 0; i < sizeof play->icon_sha256; i++) {
        identity[prefix + 2 * i] = hex[play->icon_sha256[i] >> 4];
        identity[prefix + 2 * i + 1] = hex[play->icon_sha256[i] & 15];
    }
    identity[prefix + 2 * sizeof play->icon_sha256] = 0;
    return cover_cache_key(identity);
}

static int icon_index(uint32_t id) {
    uint64_t key = 0;
    bool resolved = false;
    for (int i = 0; i < LAUNCHER_ICON_CAP; i++)
        if (s.icons[i].id == id && s.icons[i].icon) {
            if (!resolved) { key = source_key(icon_play_locked(id)); resolved = true; }
            if (s.icons[i].key == key) return i;
        }
    return -1;
}

const play_icon_t *launcher_icon_find(uint32_t id) {
    if (!s.lock || !id) return NULL;
    lock();
    int i = icon_index(id);
    const play_icon_t *icon = i >= 0 ? s.icons[i].icon : NULL;
    unlock();
    return icon;
}

static bool is_failed(uint32_t id) {
    for (int i = 0; i < FAILED_MAX; i++) if (s.failed[i] == id) return true;
    return false;
}

bool launcher_icon_pending(uint32_t id) {
    if (!s.lock || !id) return false;
    lock();
    bool pending = icon_index(id) < 0 && !is_failed(id);
    unlock();
    return pending;
}

uint32_t launcher_icon_revision(void) { return s.icon_revision; }

static void icon_failed(uint32_t id) {
    lock();
    if (!is_failed(id)) s.failed[s.failed_next++ % FAILED_MAX] = id;
    s.icon_revision++;
    unlock();
}

/* @returns False when every icon slot is taken; the caller keeps ownership of `icon`. */
static bool keep_icon(uint32_t id, play_icon_t *icon) {
    bool kept = false;
    lock();
    for (int i = 0; i < LAUNCHER_ICON_CAP && !kept; i++)
        if (!s.icons[i].icon) {
            s.icons[i] = (icon_slot_t){ .key = source_key(icon_play_locked(id)), .id = id, .used = ++s.clock, .icon = icon };
            kept = true;
        }
    if (kept) s.icon_revision++;
    unlock();
    return kept;
}

static int icon_count(void) {
    int n = 0;
    for (int i = 0; i < LAUNCHER_ICON_CAP; i++) n += s.icons[i].icon != NULL;
    return n;
}

int launcher_icon_trim(const uint32_t *keep, int count, uint32_t observed_revision) {
    play_icon_t *victims[LAUNCHER_ICON_CAP];
    int freed = 0;
    lock();
    if (observed_revision == s.icon_revision) {
        for (int i = 0; i < LAUNCHER_ICON_CAP; i++) {
            if (!s.icons[i].icon || s.icons[i].key == source_key(icon_play_locked(s.icons[i].id))) continue;
            victims[freed++] = s.icons[i].icon;
            s.icons[i] = (icon_slot_t){ 0 };
        }
    }
    for (int over = icon_count() - LAUNCHER_ICON_BUDGET; over > 0; over--) {
        int best = -1;
        for (int i = 0; i < LAUNCHER_ICON_CAP; i++) {
            if (!s.icons[i].icon) continue;
            bool kept = false;
            for (int k = 0; k < count && !kept; k++) kept = keep[k] == s.icons[i].id;
            if (!kept && (best < 0 || s.icons[i].used < s.icons[best].used)) best = i;
        }
        if (best < 0) break;
        victims[freed++] = s.icons[best].icon;
        s.icons[best] = (icon_slot_t){ 0 };
    }
    unlock();
    for (int i = 0; i < freed; i++) play_icon_free(victims[i]);
    return freed;
}

void launcher_icons_want(const uint32_t *ids, int count, int decode) {
    if (!s.lock) return;
    if (count > LAUNCHER_WANT_MAX) count = LAUNCHER_WANT_MAX;
    if (decode > count) decode = count;
    lock();
    memcpy(s.want, ids, count * sizeof *ids);
    s.want_count = count;
    s.want_decode = decode;
    /* Wanted icons are the most recently used, nearest first. */
    for (int k = decode - 1; k >= 0; k--) {
        int i = icon_index(ids[k]);
        if (i >= 0) s.icons[i].used = ++s.clock;
    }
    unlock();
}

/* ---- cover sources: an installed app's reserve, covers waiting for flash, the cover cache, the network ---- */

typedef void (*use_fn)(const uint8_t *data, size_t len, uint16_t aux, void *context);

/* @returns True when an installed app of play `id` has room for a cover in its slot reserve. */
static bool has_slot_cover(uint32_t id) {
    app_info_t *apps = heap_caps_calloc(APP_STORE_MAX, sizeof *apps, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!apps) return false;
    int count = app_store_state() == APP_STORE_READY ? app_store_snapshot(apps, APP_STORE_MAX, NULL) : 0;
    bool found = false;
    for (int i = 0; i < count && !found; i++) found = apps[i].play_id == id && apps[i].size > LT_SLOT_RESERVE;
    free(apps);
    return found;
}

/* Cover the desktop app stored in a slot's reserve (SGAPP001 header, JSON, JPEG). */
static bool with_slot_cover(uint32_t id, use_fn use, void *context) {
    app_info_t *apps = heap_caps_calloc(APP_STORE_MAX, sizeof *apps, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!apps) return false;
    int count = app_store_state() == APP_STORE_READY ? app_store_snapshot(apps, APP_STORE_MAX, NULL) : 0;
    bool ok = false;
    for (int i = 0; i < count && !ok; i++) {
        if (apps[i].play_id != id || apps[i].size <= LT_SLOT_RESERVE) continue;
        uint8_t header[24];
        uint32_t at = apps[i].offset + apps[i].size - LT_SLOT_RESERVE;
        if (esp_flash_read(NULL, header, at, sizeof header) != ESP_OK || memcmp(header, "SGAPP001", 8)) continue;
        uint32_t meta, jpeg, crc;
        memcpy(&meta, header + 8, 4); memcpy(&jpeg, header + 12, 4); memcpy(&crc, header + 16, 4);
        if (!meta || meta > 4096 || !jpeg || jpeg > 48 * 1024 || meta + jpeg > LT_SLOT_RESERVE - sizeof header) continue;
        uint8_t *data = psram(meta + jpeg);
        if (data && esp_flash_read(NULL, data, at + sizeof header, meta + jpeg) == ESP_OK &&
            esp_rom_crc32_le(0, data, meta + jpeg) == crc) {
            use(data + meta, jpeg, 0, context);
            ok = true;
        }
        free(data);
    }
    free(apps);
    return ok;
}

static bool cover_play(uint32_t id, community_play_t *out) {
    lock();
    const community_play_t *play = icon_play_locked(id);
    if (play) *out = *play;
    unlock();
    return play != NULL;
}

static int pending_index(uint64_t key) {
    for (int i = 0; i < s.pending_count; i++) if (s.pending[i].key == key) return i;
    return -1;
}

/* Called on the worker or, under `pending_lock`, on other tasks. */
static bool with_local_cover(uint32_t id, use_fn use, void *context) {
    community_play_t play;
    bool remote = cover_play(id, &play);
    if (!remote) return with_slot_cover(id, use, context);
    uint64_t key = source_key(&play);
    xSemaphoreTake(s.pending_lock, portMAX_DELAY);
    int p = pending_index(key);
    if (p >= 0) {
        if (s.pending[p].kind == CACHE_PREFETCH) s.pending[p].kind = CACHE_COVER;
        use(s.pending[p].data, s.pending[p].len, s.pending[p].aux, context);
    }
    xSemaphoreGive(s.pending_lock);
    if (p >= 0) { ESP_LOGI(TAG, "icon %lu: pending hit", (unsigned long)id); return true; }
    if (cover_cache_read(key, use, context)) { ESP_LOGI(TAG, "icon %lu: flash hit", (unsigned long)id); return true; }
    return !play.icon_versioned && with_slot_cover(id, use, context);
}

static void pending_add(uint64_t key, cover_cache_kind_t kind, uint16_t aux, uint8_t *data, size_t len) {
    xSemaphoreTake(s.flush_lock, portMAX_DELAY);
    xSemaphoreTake(s.pending_lock, portMAX_DELAY);
    int old = pending_index(key);
    if (old >= 0) {
        s.pending_bytes -= s.pending[old].len;
        free(s.pending[old].data);
        s.pending[old] = s.pending[--s.pending_count];
    }
    bool room = s.pending_count < PENDING_MAX && s.pending_bytes + len <= PENDING_BYTES;
    if (room) {
        s.pending[s.pending_count++] = (pending_t){ key, kind, aux, data, len };
        s.pending_bytes += len;
    }
    xSemaphoreGive(s.pending_lock);
    xSemaphoreGive(s.flush_lock);
    if (!room) { ESP_LOGW(TAG, "icon cache: pending queue full"); free(data); }
}

static bool always(void) { return true; }

/* Write the highest-priority pending entry to the cover cache; `quiet` as for cover_cache_put().
 * @returns True when an entry was written or dropped. Callers hold `flush_lock`. */
static bool flush_one(bool (*quiet)(void)) {
    xSemaphoreTake(s.pending_lock, portMAX_DELAY);
    int next = -1;
    for (int i = 0; i < s.pending_count; i++)
        if (next < 0 || s.pending[i].kind == CACHE_CATALOG ||
            (s.pending[i].kind == CACHE_COVER && s.pending[next].kind == CACHE_PREFETCH)) next = i;
    if (next < 0) { xSemaphoreGive(s.pending_lock); return false; }
    pending_t p = s.pending[next];
    xSemaphoreGive(s.pending_lock);
    cover_cache_put_t result = cover_cache_put(p.key, p.kind, p.aux, p.data, p.len, quiet);
    if (result == CACHE_BUSY) return false;
    if (result == CACHE_REFUSED) ESP_LOGW(TAG, "icon cache: write refused for kind %d", p.kind);
    xSemaphoreTake(s.pending_lock, portMAX_DELAY);
    s.pending_count--;
    memmove(&s.pending[next], &s.pending[next + 1], (s.pending_count - next) * sizeof *s.pending);
    s.pending_bytes -= p.len;
    xSemaphoreGive(s.pending_lock);
    free(p.data);
    return true;
}

/* @returns True when an entry was written while the UI is quiet. */
static bool pending_flush(void) {
    if (!s.pending_count || !ui_quiet()) return false;
    xSemaphoreTake(s.flush_lock, portMAX_DELAY);
    bool done = flush_one(ui_quiet);
    xSemaphoreGive(s.flush_lock);
    return done;
}

void launcher_job_persist(int budget_ms) {
    if (!s.lock) return;
    int64_t until = esp_timer_get_time() + budget_ms * 1000LL;
    xSemaphoreTake(s.flush_lock, portMAX_DELAY);
    while (s.pending_count && esp_timer_get_time() < until && flush_one(always)) {}
    int left = s.pending_count;
    xSemaphoreGive(s.flush_lock);
    if (left) ESP_LOGI(TAG, "%d covers not cached before restart", left);
}

typedef struct { play_icon_t *icon; bool tried; } decoded_t;

static void *render_icon(const uint16_t *source) { return play_icon_from_source(source); }

static void *render_cover(const uint16_t *source) { return play_icon_cover_from_source(source); }

/* Run `render` on the icon source in `data`: a cached source as is, or a JPEG (an app's reserve)
 * decoded first. */
static void *from_cover(const uint8_t *data, size_t len, uint16_t aux, void *(*render)(const uint16_t *source)) {
    if (aux == SOURCE_AUX) return len == PLAY_ICON_SOURCE_BYTES ? render((const uint16_t *)data) : NULL;
    uint16_t *source = play_icon_source_from_jpeg(data, len);
    void *out = source ? render(source) : NULL;
    free(source);
    return out;
}

static void decode_into(const uint8_t *data, size_t len, uint16_t aux, void *context) {
    decoded_t *d = context;
    d->tried = true;
    d->icon = from_cover(data, len, aux, render_icon);
}

static void publish(uint32_t id, decoded_t *d) {
    if (!d->icon) { icon_failed(id); return; }
    /* Every slot taken: the UI trims within 100 ms, and the icon is decoded again then. The icon was
     * never shown, so it is freed without touching the LVGL image cache. */
    if (!keep_icon(id, d->icon)) {
        free((void *)d->icon->size[0].data);
        free(d->icon);
    }
}

/* Download the cover of `id`, keep it for the cover cache and, when `decode`, publish its icon.
 * @returns False when the cover could not be downloaded. */
static bool fetch_cover(uint32_t id, bool decode) {
    community_play_t play;
    if (!cover_play(id, &play)) return false;
    uint8_t *jpeg;
    size_t len;
    int64_t started = esp_timer_get_time();
    wifi_ps_type_t saved_ps = decode ? suspend_modem_sleep() : WIFI_PS_NONE;
    community_status_t got = community_fetch_cover(play.icon_url, &jpeg, &len, &s.job_ready);
    restore_modem_sleep(saved_ps);
    /* A queued job stopped the download; the cover is fetched again after it. */
    if (got == COMMUNITY_CANCELLED) return true;
    if (got != COMMUNITY_OK) { icon_failed(id); return false; }
    ESP_LOGI(TAG, "icon %lu: HTTPS %u bytes in %lld ms%s", (unsigned long)id, (unsigned)len,
             (esp_timer_get_time() - started) / 1000, decode ? "" : " (prefetch)");
    if (play.icon_versioned) {
        uint8_t digest[32];
        if (mbedtls_sha256(jpeg, len, digest, 0) != 0 || memcmp(digest, play.icon_sha256, sizeof digest)) {
            ESP_LOGW(TAG, "icon %lu: image digest mismatch", (unsigned long)id);
            free(jpeg);
            icon_failed(id);
            return true;
        }
    }
    wait_still();
    uint16_t *source = play_icon_source_from_jpeg(jpeg, len);
    free(jpeg);
    if (!source) { icon_failed(id); return true; }
    if (decode) {
        decoded_t d = { .icon = play_icon_from_source(source), .tried = true };
        publish(id, &d);
    }
    pending_add(source_key(&play), decode ? CACHE_COVER : CACHE_PREFETCH, SOURCE_AUX, (uint8_t *)source, PLAY_ICON_SOURCE_BYTES);
    return true;
}

static bool has_cover_locally(uint32_t id) {
    community_play_t play;
    if (!cover_play(id, &play)) return false;
    uint64_t key = source_key(&play);
    xSemaphoreTake(s.pending_lock, portMAX_DELAY);
    bool found = pending_index(key) >= 0;
    xSemaphoreGive(s.pending_lock);
    return found || cover_cache_has(key);
}

/* Decode one wanted icon whose cover is already on the badge.
 * @returns True when an icon was decoded or failed. */
static bool local_step(void) {
    uint32_t want[LAUNCHER_WANT_MAX];
    lock();
    int decode = s.want_decode;
    memcpy(want, s.want, decode * sizeof *want);
    bool room = icon_count() < LAUNCHER_ICON_CAP;
    unlock();
    for (int i = 0; i < decode && room; i++) {
        if (s.job_ready && s.cancel) return false;
        if (!launcher_icon_pending(want[i]) || !(has_cover_locally(want[i]) || has_slot_cover(want[i]))) continue;
        /* Outside every lock: the LVGL thread may need the cover cache meanwhile. */
        wait_still();
        decoded_t d = { 0 };
        int64_t t0 = esp_timer_get_time();
        if (!with_local_cover(want[i], decode_into, &d)) continue;
        publish(want[i], &d);
        ESP_LOGD(TAG, "icon %lu from flash in %d ms", (unsigned long)want[i], (int)((esp_timer_get_time() - t0) / 1000));
        return true;
    }
    return false;
}

/* One unit of icon work, most urgent first.
 * @returns True when there may be more work right away. */
static bool icon_step(void) {
    uint32_t want[LAUNCHER_WANT_MAX];
    lock();
    int count = s.want_count, decode = s.want_decode;
    memcpy(want, s.want, count * sizeof *want);
    bool room = icon_count() < LAUNCHER_ICON_CAP;
    bool listed = s.catalog_status == COMMUNITY_OK;
    unlock();
    /* 1. Icons on screen and next to it, from flash. */
    if (local_step()) return true;
    if (s.pending_count == PENDING_MAX) return pending_flush();
    bool online = launcher_wifi_connected();
    for (int i = 0; i < decode && room && online; i++) {
        if (!launcher_icon_pending(want[i])) continue;
        if (fetch_cover(want[i], true)) return true;
        /* No URL: only final once the catalog has been listed. */
        if (listed) icon_failed(want[i]);
    }
    if (pending_flush()) return true;
    if (!online || s.pending_count || !cover_cache_prefetch_fits(PLAY_ICON_SOURCE_BYTES)) return false;
    for (int i = decode; i < count; i++) {
        lock();
        bool skip = is_failed(want[i]);
        unlock();
        if (skip || launcher_icon_find(want[i]) || has_cover_locally(want[i])) continue;
        if (fetch_cover(want[i], false)) return true;
    }
    return false;
}

static void cover_into(const uint8_t *data, size_t len, uint16_t aux, void *context) {
    *(lv_img_dsc_t **)context = from_cover(data, len, aux, render_cover);
}

lv_img_dsc_t *launcher_cover_build(uint32_t id) {
    lv_img_dsc_t *cover = NULL;
    if (s.lock && id) with_local_cover(id, cover_into, &cover);
    return cover;
}

/* ---- catalog ---- */

uint32_t launcher_catalog_revision(void) { return s.revision; }

bool launcher_catalog_complete(void) { return s.complete; }

int launcher_catalog_copy(launcher_entry_t *out, int cap, community_status_t *status) {
    if (!s.lock) { if (status) *status = COMMUNITY_OFFLINE; return 0; }
    lock();
    int n = s.catalog_count < cap ? s.catalog_count : cap;
    memcpy(out, s.catalog, n * sizeof *out);
    if (status) *status = s.catalog_status;
    unlock();
    return n;
}

static void load_catalog(const uint8_t *data, size_t len, uint16_t aux, void *context) {
    (void)context;
    if (aux != sizeof(launcher_entry_t) || len % sizeof(launcher_entry_t)) return;
    int n = (int)(len / sizeof(launcher_entry_t));
    if (n > COMMUNITY_MAX_PLAYS) n = COMMUNITY_MAX_PLAYS;
    lock();
    memcpy(s.catalog, data, n * sizeof(launcher_entry_t));
    s.catalog_count = n;
    unlock();
}

typedef struct { uint64_t *keys; int count; } keep_set_t;

static bool keep_cover(uint64_t key, void *context) {
    const keep_set_t *k = context;
    for (int i = 0; i < k->count; i++) if (k->keys[i] == key) return true;
    return false;
}

/* Remove cached covers that no listed play or the last download code uses. */
static void prune_covers(const community_play_t *plays, int count) {
    keep_set_t keep = { psram((count + 1) * sizeof(uint64_t)), 0 };
    if (!keep.keys) return;
    for (int i = 0; i < count; i++) if (plays[i].icon_url[0]) keep.keys[keep.count++] = source_key(&plays[i]);
    if (s.lookup.icon_url[0]) keep.keys[keep.count++] = source_key(&s.lookup);
    cover_cache_prune(keep_cover, &keep);
    free(keep.keys);
}

static void catalog_preview(const community_play_t *plays, int count) {
    lock();
    if (s.catalog_count == 0) {
        for (int i = 0; i < count; i++) s.catalog[i] = (launcher_entry_t){ .play = plays[i] };
        s.catalog_count = count;
        touch();
        s.icon_revision++;
        ESP_LOGI(TAG, "catalog first page: %d plays", count);
    }
    unlock();
}

static community_status_t run_refresh(void) {
    community_play_t *plays = heap_caps_calloc(COMMUNITY_MAX_PLAYS, sizeof *plays, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!plays) return COMMUNITY_OFFLINE;
    int count = 0;
    bool cold = !s.catalog_count;
    wifi_ps_type_t saved_ps = suspend_modem_sleep();
    if (cold) community_preconnect_cover();
    community_status_t result = community_list(plays, COMMUNITY_MAX_PLAYS, &count, &s.cancel, catalog_preview);
    restore_modem_sleep(saved_ps);
    bool has_covers = false;
    if (result == COMMUNITY_OK) {
        size_t bytes = count * sizeof *s.catalog;
        launcher_entry_t *snapshot = count ? psram(bytes) : NULL;
        lock();
        memset(s.failed, 0, sizeof s.failed);
        for (int i = 0; i < count; i++) {
            launcher_entry_t next = { .play = plays[i] };
            has_covers |= plays[i].icon_url[0] != 0;
            for (int j = 0; snapshot && j < s.catalog_count; j++) {
                const launcher_entry_t *previous = &s.catalog[j];
                if (previous->play.product_id != next.play.product_id || !previous->detailed || !previous->play.size ||
                    previous->play.firmware_id != next.play.firmware_id || strcmp(previous->play.version, next.play.version)) continue;
                next.detailed = true;
                next.play.size = previous->play.size;
                memcpy(next.play.sha256, previous->play.sha256, sizeof next.play.sha256);
                strcpy(next.play.project, previous->play.project);
                break;
            }
            if (snapshot) snapshot[i] = next;
            else s.catalog[i] = next;
        }
        if (snapshot) memcpy(s.catalog, snapshot, bytes);
        s.catalog_count = count;
        s.catalog_status = COMMUNITY_OK;
        touch();
        s.icon_revision++;
        unlock();
        if (snapshot) pending_add(CATALOG_KEY, CACHE_CATALOG, sizeof(launcher_entry_t), (uint8_t *)snapshot, bytes);
        prune_covers(plays, count);
    } else if (result != COMMUNITY_CANCELLED) {
        lock();
        s.catalog_status = result;
        unlock();
        touch();
    }
    if (cold) community_finish_cover_preconnect(has_covers);
    s.complete = result != COMMUNITY_CANCELLED;
    free(plays);
    ESP_LOGI(TAG, "catalog refresh: %d plays (status %d), free PSRAM %u KiB", count, result,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    return result;
}

/* ---- install / uninstall ---- */

typedef struct {
    app_install_t request;
    bool begun;
    int64_t slot_us, sink_us;
    app_install_flash_timing_t flash;
} install_sink_t;

static bool write_chunk(const uint8_t *data, size_t len, void *context) {
    install_sink_t *sink = context;
    /* A rejected download URL must not change the partition table. */
    if (!sink->begun) {
        int64_t started = esp_timer_get_time();
        s.sink_problem = app_store_install_begin(&sink->request);
        sink->slot_us = esp_timer_get_time() - started;
        if (s.sink_problem != APP_OK) return false;
        sink->begun = true;
    }
    int64_t started = esp_timer_get_time();
    s.sink_problem = app_store_install_write(data, len, &sink->flash);
    sink->sink_us += esp_timer_get_time() - started;
    return s.sink_problem == APP_OK;
}

static void run_install(launcher_job_status_t *done, bool launcher_stage) {
    const community_play_t *play = &done->play;
    if (s.release_count) {
        set_step(JOB_STEP_REMOVE);
        for (int i = 0; i < s.release_count && done->problem == APP_OK; i++) done->problem = app_store_uninstall(s.release[i], true);
        touch();
        if (done->problem != APP_OK) return;
    }
    app_install_t request = { .play_id = play->product_id, .image_bytes = play->size, .replaces_slot = -1,
                              .launcher_stage = launcher_stage };
    strlcpy(request.title, play->name, sizeof request.title);
    strlcpy(request.category, play->category, sizeof request.category);
    memcpy(request.sha256, play->sha256, 32);
    install_sink_t sink = { .request = request };
    set_step(JOB_STEP_DOWNLOAD);
    s.sink_problem = APP_OK;
    /* Modem sleep delays TCP acknowledgements by up to a beacon interval; the radio stays awake for the download. */
    wifi_ps_type_t saved_ps = suspend_modem_sleep();
    int64_t started = esp_timer_get_time();
    community_download_timing_t timing;
    done->network = community_download(play, write_chunk, &sink, &s.cancel, &s.received, &timing);
    restore_modem_sleep(saved_ps);
    int64_t elapsed_ms = (esp_timer_get_time() - started) / 1000;
    ESP_LOGI(TAG, "download of %lu bytes: %lld ms, %lu KB/s", (unsigned long)s.received, elapsed_ms,
             (unsigned long)(elapsed_ms ? s.received / elapsed_ms : 0));
    ESP_LOGI(TAG, "install timings ms: link=%lld first_byte=%lld read=%lld slot=%lld sink=%lld erase=%lld write=%lld attempts=%u repeated_bytes=%lu",
             timing.link_us / 1000, timing.first_byte_us < 0 ? -1LL : timing.first_byte_us / 1000,
             timing.read_us / 1000, sink.slot_us / 1000, sink.sink_us / 1000, sink.flash.erase_us / 1000,
             sink.flash.write_us / 1000, timing.attempts,
             (unsigned long)timing.repeated_bytes);
    if (done->network != COMMUNITY_OK) {
        if (done->network == COMMUNITY_SINK) done->problem = s.sink_problem;
        if (sink.begun) app_store_install_abort();
        return;
    }
    set_step(JOB_STEP_VERIFY);
    int64_t verify_at = esp_timer_get_time();
    done->problem = app_store_install_end(&done->installed);
    ESP_LOGI(TAG, "install finalize=%lld ms", (esp_timer_get_time() - verify_at) / 1000);
    if (launcher_stage && done->problem == APP_OK) done->problem = app_store_boot_stage();
    touch();
}

uint32_t launcher_version_code(const char *version) {
    unsigned major, minor, patch;
    char after;
    int n = version ? sscanf(version, "%u.%u.%u%c", &major, &minor, &patch, &after) : 0;
    if (n < 3 || (n == 4 && after != '-' && after != '+') || major > 9999 || minor > 99 || patch > 99) return 0;
    return major * 10000 + minor * 100 + patch;
}

static void run_update_check(launcher_job_status_t *done) {
    community_play_t play = { .product_id = CONFIG_LAUNCHER_UPDATE_PRODUCT_ID };
    done->network = community_detail(&play, &s.cancel);
    if (s.cancel) done->network = COMMUNITY_CANCELLED;
    if (done->network != COMMUNITY_OK) return;
    done->play = play;
    uint32_t mine = launcher_version_code(esp_app_get_description()->version), latest = launcher_version_code(play.version);
    done->update_newer = latest > mine && !strcmp(play.project, APP_STORE_LAUNCHER_PROJECT);
    done->update_fits = done->update_newer && app_store_fits(play.size, NULL, 0);
    ESP_LOGI(TAG, "launcher %s published, running %s%s", play.version, esp_app_get_description()->version,
             done->update_newer ? (done->update_fits ? ": update available" : ": update needs space") : "");
}

static void run_detail(launcher_job_status_t *done) {
    lock();
    launcher_entry_t entry = {0};
    for (int i = 0; i < s.catalog_count; i++) {
        if (s.catalog[i].play.product_id != s.detail_id) continue;
        entry = s.catalog[i];
        break;
    }
    unlock();
    community_play_t play = entry.play;
    if (!play.product_id) { done->network = COMMUNITY_NOT_FOUND; return; }
    if (entry.detailed) {
        done->play = play;
        done->network = play.size && play.firmware_id ? COMMUNITY_OK : COMMUNITY_NOT_FOUND;
        return;
    }
    done->network = community_detail(&play, NULL);
    if (done->network != COMMUNITY_OK && done->network != COMMUNITY_NOT_FOUND) return;
    if (done->network != COMMUNITY_OK) play.firmware_id = 0;
    done->play = play;
    lock();
    for (int i = 0; i < s.catalog_count; i++)
        if (s.catalog[i].play.product_id == play.product_id) { s.catalog[i].play = play; s.catalog[i].detailed = true; }
    unlock();
    touch();
}

static void run_lookup(launcher_job_status_t *done) {
    done->network = community_lookup_code(s.code, &done->play);
    if (done->network != COMMUNITY_OK) return;
    lock();
    s.lookup = done->play;
    for (int i = 0; i < FAILED_MAX; i++) if (s.failed[i] == s.lookup.product_id) s.failed[i] = 0;
    s.icon_revision++;
    unlock();
}

static void run_uninstall(launcher_job_status_t *done) {
    set_step(JOB_STEP_REMOVE);
    for (int i = 0; i < s.release_count && done->problem == APP_OK; i++) {
        done->problem = app_store_uninstall(s.release[i], false);
        if (done->problem == APP_OK) s.received = (uint32_t)i + 1;
    }
    touch();
}

static void run_job(void) {
    lock();
    launcher_job_status_t done = s.status;
    unlock();
    done.network = COMMUNITY_OK;
    done.problem = APP_OK;
    switch (done.kind) {
    case JOB_REFRESH: done.network = run_refresh(); break;
    case JOB_DETAIL: run_detail(&done); break;
    case JOB_LOOKUP: run_lookup(&done); break;
    case JOB_INSTALL: run_install(&done, false); break;
    case JOB_UNINSTALL: run_uninstall(&done); break;
    case JOB_UPDATE_CHECK: run_update_check(&done); break;
    case JOB_UPDATE: run_install(&done, true); break;
    case JOB_NONE: break;
    }
    ESP_LOGI(TAG, "job %d finished: network %d, storage %d", done.kind, done.network, done.problem);
    lock();
    s.status.network = done.network;
    s.status.problem = done.problem;
    s.status.installed = done.installed;
    if (done.kind == JOB_LOOKUP || done.kind == JOB_DETAIL || done.kind == JOB_UPDATE_CHECK) s.status.play = done.play;
    s.status.update_newer = done.update_newer;
    s.status.update_fits = done.update_fits;
    s.status.phase = done.network == COMMUNITY_OK && done.problem == APP_OK ? JOB_SUCCEEDED : JOB_FAILED;
    s.status.received = s.received;
    s.finished[s.finished_next++ % FINISHED] = s.status;
    s.busy = false;
    unlock();
}

static void worker(void *arg) {
    (void)arg;
    cover_cache_init();
    /* The last catalog shows at once; the first refresh replaces it. */
    cover_cache_read(CATALOG_KEY, load_catalog, NULL);
    app_store_init();
    ESP_LOGI(TAG, "%d cached plays", s.catalog_count);
    touch();
    bool more = false;
    for (;;) {
        xSemaphoreTake(s.wake, more ? 0 : pdMS_TO_TICKS(IDLE_WAIT_MS));
        /* Icons already on the badge decode before a background refresh starts. */
        if (s.job_ready && s.status.kind == JOB_REFRESH && local_step()) { more = true; continue; }
        if (s.job_ready) {
            s.job_ready = false;
            run_job();
            more = true;
            continue;
        }
        more = icon_step();
    }
}

void launcher_job_start(void) {
    s.lock = xSemaphoreCreateMutex();
    s.pending_lock = xSemaphoreCreateMutex();
    s.flush_lock = xSemaphoreCreateMutex();
    s.wake = xSemaphoreCreateBinary();
    s.catalog = heap_caps_calloc(COMMUNITY_MAX_PLAYS, sizeof *s.catalog, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s.lock || !s.pending_lock || !s.flush_lock || !s.wake || !s.catalog ||
        xTaskCreate(worker, "launcher_job", STACK_BYTES, NULL, 4, NULL) != pdPASS)
        ESP_LOGE(TAG, "worker could not start; downloads and app changes are unavailable");
}

static bool start(launcher_job_kind_t kind, const community_play_t *play) {
    if (!s.lock) return false;
    lock();
    if (s.busy) {
        if (kind != JOB_REFRESH && kind != JOB_UPDATE_CHECK &&
            (s.status.kind == JOB_REFRESH || s.status.kind == JOB_UPDATE_CHECK)) s.cancel = true;
        unlock();
        return false;
    }
    s.busy = true;
    s.cancel = false;
    s.received = 0;
    uint32_t sequence = s.status.sequence + 1;
    memset(&s.status, 0, sizeof s.status);
    s.status.sequence = sequence;
    s.status.kind = kind;
    s.status.phase = JOB_RUNNING;
    if (play) { s.status.play = *play; s.status.total = play->size; }
    unlock();
    s.job_ready = true;
    xSemaphoreGive(s.wake);
    return true;
}

bool launcher_job_refresh(void) { return start(JOB_REFRESH, NULL); }

bool launcher_job_detail(uint32_t product_id) {
    if (s.busy) return start(JOB_DETAIL, NULL);
    s.detail_id = product_id;
    return start(JOB_DETAIL, NULL);
}

bool launcher_job_lookup(const char *code) {
    if (!community_code_valid(code)) return false;
    if (s.busy) return start(JOB_LOOKUP, NULL);
    strlcpy(s.code, code, sizeof s.code);
    return start(JOB_LOOKUP, NULL);
}

bool launcher_job_install(const community_play_t *play, const int *release, int count) {
    if (!play->firmware_id || !play->size || count < 0 || count > APP_STORE_MAX) return false;
    if (s.busy) return start(JOB_INSTALL, NULL);
    if (count) memcpy(s.release, release, count * sizeof *release);
    s.release_count = count;
    return start(JOB_INSTALL, play);
}

bool launcher_job_uninstall(const int *slots, int count) {
    if (count < 1 || count > APP_STORE_MAX) return false;
    if (s.busy) return start(JOB_UNINSTALL, NULL);
    memcpy(s.release, slots, count * sizeof *slots);
    s.release_count = count;
    if (!start(JOB_UNINSTALL, NULL)) return false;
    lock();
    s.status.total = (uint32_t)count;
    unlock();
    return true;
}

bool launcher_job_update_check(void) { return start(JOB_UPDATE_CHECK, NULL); }

void launcher_job_yield_update_check(void) {
    if (!s.lock) return;
    lock();
    if (s.busy && s.status.kind == JOB_UPDATE_CHECK) s.cancel = true;
    unlock();
}

bool launcher_job_update(const community_play_t *play, const int *release, int count) {
    if (!play->firmware_id || !play->size || count < 0 || count > APP_STORE_MAX) return false;
    if (s.busy) return start(JOB_UPDATE, NULL);
    memcpy(s.release, release, count * sizeof *release);
    s.release_count = count;
    return start(JOB_UPDATE, play);
}

bool launcher_job_busy(void) { return s.busy; }

void launcher_job_status(launcher_job_status_t *out) {
    if (!s.lock) { memset(out, 0, sizeof *out); return; }
    lock();
    *out = s.status;
    unlock();
    out->received = s.received;
}

bool launcher_job_result(uint32_t sequence, launcher_job_status_t *out) {
    if (!s.lock || !sequence) return false;
    bool found = false;
    lock();
    for (int i = 0; i < FINISHED && !found; i++)
        if (s.finished[i].sequence == sequence && s.finished[i].phase != JOB_RUNNING) { *out = s.finished[i]; found = true; }
    unlock();
    return found;
}
