/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 */
#include "community.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "http_parser.h"
#include "sdkconfig.h"

static const char *TAG = "community";
#define LIST_LIMIT    (256 * 1024)
#define DETAIL_LIMIT  (96 * 1024)
#define SMALL_LIMIT   (16 * 1024)
#define COVER_LIMIT   (256 * 1024)
#define CHUNK_BYTES   (8 * 1024)
#define ATTEMPTS      4
#define TIMEOUT_MS    15000
#define COVER_TIMEOUT_MS 5000
#define COVER_PRECONNECT_STACK_BYTES (6 * 1024)
#define REQUEST_POLL_MS 100
#define COMMUNITY_CDN "https://dcts99982ui0s.cloudfront.net"
#define DOWNLOAD_URL_CAP 1024
#define LAUNCHER_KEY  "sugarat_launcher"

static void *psram_malloc(size_t size) { return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT); }

static void json_hooks(void) {
    static bool done;
    if (done) return;
    cJSON_Hooks hooks = { .malloc_fn = psram_malloc, .free_fn = free };
    cJSON_InitHooks(&hooks);
    done = true;
}

/* ---- persistent HTTPS connections: one to the API host, one to the cover host ---- */

typedef struct { char *data; size_t len, cap; int body_timeout; bool overflow; } body_t;
typedef struct { esp_http_client_handle_t client; } conn_t;
static conn_t s_api, s_cdn, s_update;

static esp_err_t on_event(esp_http_client_event_t *event) {
    body_t *body = event->user_data;
    if (!body) return ESP_OK;
    if (event->event_id == HTTP_EVENT_ON_CONNECTED && body->body_timeout)
        return esp_http_client_set_timeout_ms(event->client, REQUEST_POLL_MS);
    if (event->event_id == HTTP_EVENT_ON_HEADER && body->body_timeout)
        return esp_http_client_set_timeout_ms(event->client, body->body_timeout);
    if (event->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    if (body->len + event->data_len > body->cap) { body->overflow = true; return ESP_OK; }
    memcpy(body->data + body->len, event->data, event->data_len);
    body->len += event->data_len;
    return ESP_OK;
}

static esp_http_client_handle_t open_client(const char *url, bool keep_alive, int timeout_ms, bool async) {
    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = timeout_ms,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .keep_alive_enable = keep_alive,
        .is_async = async,
        .disable_auto_redirect = timeout_ms == COVER_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = keep_alive ? on_event : NULL,
    };
    return esp_http_client_init(&config);
}

static _Atomic(esp_http_client_handle_t) s_preconnected_cover;
static atomic_bool s_accept_preconnection;
static bool s_preconnect_started;

static esp_http_client_handle_t take_cover_preconnection(void) {
    atomic_store(&s_accept_preconnection, false);
    return atomic_exchange(&s_preconnected_cover, NULL);
}

static void preconnect_cover(void *unused) {
    (void)unused;
    esp_http_client_handle_t client = open_client(COMMUNITY_CDN "/", true, COVER_TIMEOUT_MS, false);
    /* The response status at the root is immaterial. HEAD leaves a validated connection without a body. */
    if (client && esp_http_client_set_method(client, HTTP_METHOD_HEAD) == ESP_OK &&
        esp_http_client_perform(client) == ESP_OK &&
        esp_http_client_set_method(client, HTTP_METHOD_GET) == ESP_OK) {
        atomic_store(&s_preconnected_cover, client);
        /* If the catalog finished first, the late connection is still ours to release. */
        client = atomic_load(&s_accept_preconnection) ? NULL : take_cover_preconnection();
    }
    if (client) esp_http_client_cleanup(client);
    vTaskDelete(NULL);
}

void community_preconnect_cover(void) {
    if (s_preconnect_started || s_cdn.client) return;
    s_preconnect_started = true;
    atomic_store(&s_accept_preconnection, true);
    if (xTaskCreate(preconnect_cover, "cover_preconnect", COVER_PRECONNECT_STACK_BYTES, NULL, 4, NULL) != pdPASS)
        atomic_store(&s_accept_preconnection, false);
}

void community_finish_cover_preconnect(bool has_covers) {
    esp_http_client_handle_t client = take_cover_preconnection();
    if (!client) return;
    if (has_covers && !s_cdn.client) s_cdn.client = client;
    else esp_http_client_cleanup(client);
}

/* GET `url` on `conn` into a PSRAM buffer of at most `limit` bytes (NUL-terminated, caller frees). */
static community_status_t get(conn_t *conn, const char *url, size_t limit, const char *accept, int *status, body_t *body,
                              const atomic_bool *cancel) {
    if (cancel && *cancel) return COMMUNITY_CANCELLED;
    int timeout = conn == &s_cdn ? COVER_TIMEOUT_MS : TIMEOUT_MS;
    bool async = conn == &s_update;
    *body = (body_t){ .data = psram_malloc(limit + 1), .cap = limit, .body_timeout = async ? timeout : 0 };
    if (!body->data) return COMMUNITY_OFFLINE;
    if (conn->client && esp_http_client_set_url(conn->client, url) != ESP_OK) {
        esp_http_client_cleanup(conn->client);
        conn->client = NULL;
    }
    if (!conn->client) conn->client = open_client(url, true, timeout, async);
    if (!conn->client) { free(body->data); body->data = NULL; return COMMUNITY_OFFLINE; }
    esp_http_client_set_timeout_ms(conn->client, timeout);
    esp_http_client_set_header(conn->client, "Accept", accept);
    esp_http_client_set_user_data(conn->client, body);
    int64_t deadline = esp_timer_get_time() + timeout * 1000LL;
    esp_err_t err;
    do {
        err = esp_http_client_perform(conn->client);
        if (!async || err != ESP_ERR_HTTP_EAGAIN || (cancel && *cancel)) break;
        vTaskDelay(1);
    } while ((!cancel || !*cancel) && esp_timer_get_time() < deadline);
    esp_http_client_set_user_data(conn->client, NULL);
    if (err != ESP_OK || !esp_http_client_is_complete_data_received(conn->client)) {
        bool cancelled = cancel && *cancel;
        if (!cancelled) ESP_LOGW(TAG, "%s response incomplete: %s", accept, esp_err_to_name(err));
        esp_http_client_cleanup(conn->client);
        conn->client = NULL;
        free(body->data);
        body->data = NULL;
        return cancelled ? COMMUNITY_CANCELLED : COMMUNITY_OFFLINE;
    }
    *status = esp_http_client_get_status_code(conn->client);
    body->data[body->len] = 0;
    if (body->overflow) {
        ESP_LOGW(TAG, "%s response exceeds %u bytes", accept, (unsigned)limit);
        free(body->data);
        body->data = NULL;
        return COMMUNITY_FORMAT;
    }
    return COMMUNITY_OK;
}

/* GET a firmware-center JSON response and return its `data` member inside `*root` (caller deletes).
 * `api_code` receives the response `code` of a parsed reply, or -1. */
static community_status_t get_data_code(conn_t *conn, const char *path, size_t limit, cJSON **root, const cJSON **data, int *api_code,
                                        const atomic_bool *cancel) {
    *api_code = -1;
    json_hooks();
    char url[256];
    snprintf(url, sizeof url, "%s%s", CONFIG_LAUNCHER_COMMUNITY_URL, path);
    int status = 0;
    body_t body;
    community_status_t result = get(conn, url, limit, "application/json", &status, &body, cancel);
    if (conn == &s_update && conn->client) {
        esp_http_client_cleanup(conn->client);
        conn->client = NULL;
    }
    if (result != COMMUNITY_OK) return result;
    *root = cJSON_ParseWithLength(body.data, body.len);
    free(body.data);
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(*root, "code");
    if (cJSON_IsNumber(code)) *api_code = (int)code->valuedouble;
    /* Some failures carry a JSON body with an application code and a non-200 status. */
    if (status != 200 && *api_code <= 0) { ESP_LOGW(TAG, "GET %s: HTTP %d", path, status); cJSON_Delete(*root); *root = NULL; return COMMUNITY_SERVER; }
    *data = *api_code == 0 ? cJSON_GetObjectItemCaseSensitive(*root, "data") : NULL;
    if (!*data) { ESP_LOGW(TAG, "GET %s: firmware-center code %d", path, *api_code); cJSON_Delete(*root); *root = NULL; }
    return *data ? COMMUNITY_OK : COMMUNITY_FORMAT;
}

static community_status_t get_data(const char *path, size_t limit, cJSON **root, const cJSON **data,
                                   const atomic_bool *cancel) {
    int api_code;
    return get_data_code(&s_api, path, limit, root, data, &api_code, cancel);
}

/* ---- JSON helpers ---- */

static const char *json_text(const cJSON *object, const char *name) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsString(item) ? item->valuestring : NULL;
}

static bool json_u32(const cJSON *object, const char *name, uint32_t *out) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsNumber(item) || !(item->valuedouble >= 0 && item->valuedouble <= UINT32_MAX)) return false;
    uint32_t value = (uint32_t)item->valuedouble;
    if (item->valuedouble != value) return false;
    *out = value;
    return true;
}

static bool json_true(const cJSON *object, const char *name) { return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(object, name)); }

static bool text_is(const cJSON *object, const char *name, const char *value) {
    const char *text = json_text(object, name);
    return text && !strcasecmp(text, value);
}

static void copy_utf8(char *dst, size_t cap, const char *src) {
    if (!src) src = "";
    size_t n = strnlen(src, cap - 1);
    while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static bool parse_sha256(const char *hex, uint8_t out[32]) {
    if (!hex || strlen(hex) != 64 || strspn(hex, "0123456789abcdefABCDEF") != 64) return false;
    for (int i = 0; i < 32; i++) {
        unsigned value;
        if (sscanf(hex + i * 2, "%2x", &value) != 1) return false;
        out[i] = (uint8_t)value;
    }
    return true;
}

static bool read_thumbnail(const cJSON *item, community_play_t *play) {
    const char *url = json_text(item, "thumbnail_url");
    if (!url || strncmp(url, "https://", 8) || strlen(url) >= sizeof play->icon_url) return false;
    struct http_parser_url parsed;
    http_parser_url_init(&parsed);
    if (http_parser_parse_url(url, strlen(url), 0, &parsed) || !(parsed.field_set & (1u << UF_HOST)) ||
        !parse_sha256(json_text(item, "thumbnail_sha256"), play->icon_sha256)) return false;
    strcpy(play->icon_url, url);
    play->icon_versioned = true;
    return true;
}

static void read_icon(const cJSON *item, community_play_t *play) {
    if (read_thumbnail(cJSON_GetObjectItemCaseSensitive(item, "extra_info"), play) || read_thumbnail(item, play)) return;
    const char *url = json_text(item, "icon_url");
    if (url && !strncmp(url, "https://", 8) && strlen(url) < sizeof play->icon_url) {
        strcpy(play->icon_url, url);
        play->icon_versioned = parse_sha256(json_text(item, "icon_sha256"), play->icon_sha256);
    }
}

/* ---- catalog ---- */

static int by_downloads(const void *a, const void *b) {
    const community_play_t *x = a, *y = b;
    return x->downloads < y->downloads ? 1 : x->downloads > y->downloads ? -1 : 0;
}

community_status_t community_list(community_play_t *out, int cap, int *count, const atomic_bool *cancel,
                                  void (*preview)(const community_play_t *, int)) {
    *count = 0;
    uint32_t total = UINT32_MAX, seen = 0;
    for (int page = 1; seen < total && *count < cap; page++) {
        if (*cancel) return COMMUNITY_CANCELLED;
        char path[128];
        snprintf(path, sizeof path, "/api/firmware/products?scope=all&hardware_id=%d&page=%d&page_size=%d",
                 CONFIG_LAUNCHER_HARDWARE_ID, page, COMMUNITY_PAGE_SIZE);
        cJSON *root;
        const cJSON *data;
        community_status_t result = get_data(path, LIST_LIMIT, &root, &data, cancel);
        if (result != COMMUNITY_OK) return result;
        if (*cancel) { cJSON_Delete(root); return COMMUNITY_CANCELLED; }
        if (!json_u32(data, "total", &total)) total = 0;
        int items = 0;
        const cJSON *item;
        cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(data, "items")) {
            items++;
            if (*count >= cap) continue;
            const cJSON *latest = cJSON_GetObjectItemCaseSensitive(item, "latest_firmware");
            const char *key = json_text(item, "product_key"), *name = json_text(item, "name");
            community_play_t *play = &out[*count];
            memset(play, 0, sizeof *play);
            if (!text_is(item, "hardware_name", CONFIG_LAUNCHER_HARDWARE_NAME) ||
                !text_is(item, "chip_type", CONFIG_LAUNCHER_CHIP) || !text_is(latest, "firmware_type", "ota") || !name ||
                (key && !strcasecmp(key, LAUNCHER_KEY)) || !strcasecmp(name, "Sugarat_Launcher") ||
                !json_u32(item, "id", &play->product_id) || !json_u32(latest, "id", &play->firmware_id)) continue;
            copy_utf8(play->name, sizeof play->name, name);
            copy_utf8(play->category, sizeof play->category, json_text(item, "category_name"));
            copy_utf8(play->version, sizeof play->version, json_text(latest, "version"));
            if (!json_u32(item, "public_download_count", &play->downloads)) json_u32(item, "download_count", &play->downloads);
            read_icon(item, play);
            (*count)++;
        }
        cJSON_Delete(root);
        seen += items;
        if (preview && *count && seen < total && *count < cap && !*cancel) {
            qsort(out, *count, sizeof *out, by_downloads);
            preview(out, *count);
            preview = NULL;
        }
        if (!items) break;
    }
    qsort(out, *count, sizeof *out, by_downloads);
    ESP_LOGI(TAG, "%d public plays", *count);
    return COMMUNITY_OK;
}

/* Public application firmware: published, public, official or approved, for this chip. */
static bool public_app(const cJSON *firmware) {
    return json_true(firmware, "is_published") && json_true(firmware, "is_public") &&
           (json_true(firmware, "is_official") || text_is(firmware, "review_status", "approved")) &&
           text_is(firmware, "firmware_type", "ota") && text_is(firmware, "chip_type", CONFIG_LAUNCHER_CHIP);
}

community_status_t community_detail(community_play_t *play, const atomic_bool *cancel) {
    char path[128];
    snprintf(path, sizeof path, "/api/firmware/list?product_id=%lu&page=1&page_size=20", (unsigned long)play->product_id);
    cJSON *root;
    const cJSON *data;
    int api_code;
    community_status_t result = get_data_code(cancel ? &s_update : &s_api, path, DETAIL_LIMIT, &root, &data, &api_code, cancel);
    if (result != COMMUNITY_OK) return result;
    const cJSON *item, *best = NULL;
    uint32_t best_code = 0;
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(data, "items")) {
        uint32_t code;
        if (public_app(item) && json_u32(item, "version_code", &code) && (!best || code > best_code)) { best = item; best_code = code; }
    }
    result = COMMUNITY_NOT_FOUND;
    if (best) {
        const cJSON *extra = cJSON_GetObjectItemCaseSensitive(best, "extra_info");
        uint32_t id, size;
        uint8_t sha256[32];
        if (json_u32(best, "id", &id) && json_u32(best, "file_size", &size) && size > 0 &&
            parse_sha256(json_text(extra, "sha256"), sha256)) {
            play->firmware_id = id;
            play->size = size;
            memcpy(play->sha256, sha256, 32);
            copy_utf8(play->version, sizeof play->version, json_text(best, "version"));
            copy_utf8(play->project, sizeof play->project, json_text(extra, "app_project"));
            result = COMMUNITY_OK;
        } else {
            ESP_LOGW(TAG, "play %lu: firmware lacks id, size or SHA-256", (unsigned long)play->product_id);
            result = COMMUNITY_FORMAT;
        }
    }
    cJSON_Delete(root);
    return result;
}

/* ---- download codes ---- */

#define CODE_NOT_FOUND 1002201
#define CODE_URL_TTL_US (45LL * 60 * 1000000)

/* Signed link from the last code lookup; the lookup already counted the download. */
static struct { uint32_t firmware_id; int64_t at; char url[DOWNLOAD_URL_CAP]; } s_code_link;

bool community_code_valid(const char *code) {
    return code && strlen(code) == 6 && strspn(code, "0123456789") == 6;
}

community_status_t community_lookup_code(const char *code, community_play_t *play) {
    memset(play, 0, sizeof *play);
    if (!community_code_valid(code)) return COMMUNITY_FORMAT;
    char path[64];
    snprintf(path, sizeof path, "/api/firmware/code/%s/download-url", code);
    cJSON *root;
    const cJSON *data;
    int api_code;
    community_status_t result = get_data_code(&s_api, path, DETAIL_LIMIT, &root, &data, &api_code, NULL);
    if (result != COMMUNITY_OK) return api_code == CODE_NOT_FOUND ? COMMUNITY_NOT_FOUND : result;
    const cJSON *firmware = cJSON_GetObjectItemCaseSensitive(data, "firmware");
    const cJSON *product = cJSON_GetObjectItemCaseSensitive(data, "product");
    const cJSON *extra = cJSON_GetObjectItemCaseSensitive(firmware, "extra_info");
    const char *link = json_text(data, "download_url"), *name = json_text(product, "name");
    const char *key = json_text(product, "product_key");
    if (!text_is(firmware, "chip_type", CONFIG_LAUNCHER_CHIP) || !text_is(firmware, "firmware_type", "ota") ||
        (key && !strcasecmp(key, LAUNCHER_KEY))) {
        result = COMMUNITY_UNSUPPORTED;
    } else if (!name || !link || strncmp(link, "https://", 8) || strlen(link) >= sizeof s_code_link.url ||
               !json_u32(product, "id", &play->product_id) || !json_u32(firmware, "id", &play->firmware_id) ||
               !json_u32(firmware, "file_size", &play->size) || !play->size ||
               !parse_sha256(json_text(extra, "sha256"), play->sha256)) {
        ESP_LOGW(TAG, "code %s: response lacks name, link, size or SHA-256", code);
        result = COMMUNITY_FORMAT;
    } else {
        copy_utf8(play->name, sizeof play->name, name);
        copy_utf8(play->category, sizeof play->category, json_text(product, "category_name"));
        copy_utf8(play->version, sizeof play->version, json_text(firmware, "version"));
        copy_utf8(play->project, sizeof play->project, json_text(extra, "app_project"));
        if (!json_u32(product, "public_download_count", &play->downloads)) json_u32(product, "download_count", &play->downloads);
        read_icon(product, play);
        strcpy(play->code, code);
        s_code_link.firmware_id = play->firmware_id;
        s_code_link.at = esp_timer_get_time();
        strcpy(s_code_link.url, link);
    }
    if (result != COMMUNITY_OK) memset(play, 0, sizeof *play);
    cJSON_Delete(root);
    return result;
}

/* ---- download ---- */

static const char *cdn_request_url(const char *url, char *out, size_t cap);

static community_status_t download_url(const community_play_t *play, char *url, size_t cap) {
    if (play->code[0] && s_code_link.firmware_id == play->firmware_id &&
        esp_timer_get_time() - s_code_link.at < CODE_URL_TTL_US && strlen(s_code_link.url) < cap) {
        strcpy(url, s_code_link.url);
        return COMMUNITY_OK;
    }
    char path[96];
    snprintf(path, sizeof path, "/api/firmware/%lu/download-url", (unsigned long)play->firmware_id);
    cJSON *root;
    const cJSON *data;
    community_status_t result = get_data(path, SMALL_LIMIT, &root, &data, NULL);
    if (result != COMMUNITY_OK) return result;
    const char *link = json_text(data, "download_url");
    uint32_t size;
    uint8_t sha256[32];
    bool ok = link && !strncmp(link, "https://", 8) && strlen(link) < cap && json_u32(data, "file_size", &size) &&
              parse_sha256(json_text(cJSON_GetObjectItemCaseSensitive(data, "extra_info"), "sha256"), sha256);
    bool same = ok && size == play->size && !memcmp(sha256, play->sha256, 32);
    if (same) strcpy(url, link);
    cJSON_Delete(root);
    return same ? COMMUNITY_OK : ok ? COMMUNITY_CHANGED : COMMUNITY_FORMAT;
}

/* One transfer attempt from *received to the end. */
static community_status_t stream(const char *url, const community_play_t *play, community_sink_t sink, void *context,
                                 const atomic_bool *cancel, volatile uint32_t *received, uint8_t *chunk,
                                 community_download_timing_t *timing, int *http_status) {
    int64_t opened_at = esp_timer_get_time();
    *http_status = 0;
    timing->attempts++;
    esp_http_client_handle_t client = open_client(url, false, TIMEOUT_MS, false);
    if (!client) return COMMUNITY_OFFLINE;
    char range[40];
    uint32_t skip = 0;
    if (*received) {
        snprintf(range, sizeof range, "bytes=%lu-", (unsigned long)*received);
        esp_http_client_set_header(client, "Range", range);
    }
    community_status_t result = COMMUNITY_OFFLINE;
    if (esp_http_client_open(client, 0) == ESP_OK && esp_http_client_fetch_headers(client) >= 0) {
        int status = esp_http_client_get_status_code(client);
        *http_status = status;
        if (status == 200) skip = *received;          /* server ignored Range: discard what was already written */
        if (status != 200 && status != 206) { ESP_LOGW(TAG, "download: HTTP %d", status); result = COMMUNITY_SERVER; }
        else {
            result = COMMUNITY_OK;
            while (*received < play->size) {
                if (*cancel) { result = COMMUNITY_CANCELLED; break; }
                int64_t read_at = esp_timer_get_time();
                int n = esp_http_client_read(client, (char *)chunk, CHUNK_BYTES);
                int64_t now = esp_timer_get_time();
                if (n > 0 && timing->first_byte_us < 0) timing->first_byte_us = now - opened_at;
                else timing->read_us += now - read_at;
                if (n <= 0) { result = COMMUNITY_OFFLINE; break; }
                uint32_t len = (uint32_t)n, start = 0;
                if (skip) { start = len < skip ? len : skip; skip -= start; }
                timing->repeated_bytes += start;
                if (len - start > play->size - *received) { result = COMMUNITY_FORMAT; break; }
                if (len > start && !sink(chunk + start, len - start, context)) { result = COMMUNITY_SINK; break; }
                *received += len - start;
            }
        }
    }
    esp_http_client_cleanup(client);
    return result;
}

community_status_t community_download(const community_play_t *play, community_sink_t sink, void *context,
                                      const atomic_bool *cancel, volatile uint32_t *received,
                                      community_download_timing_t *timing) {
    *received = 0;
    *timing = (community_download_timing_t){ .first_byte_us = -1 };
    if (!play->firmware_id || !play->size) return COMMUNITY_FORMAT;
    uint8_t *chunk = psram_malloc(CHUNK_BYTES);
    size_t cdn_cap = DOWNLOAD_URL_CAP + sizeof COMMUNITY_CDN;
    char *url = psram_malloc(DOWNLOAD_URL_CAP + cdn_cap);
    if (!chunk || !url) { free(chunk); free(url); return COMMUNITY_OFFLINE; }
    int64_t started = esp_timer_get_time();
    community_status_t result = download_url(play, url, DOWNLOAD_URL_CAP);
    timing->link_us = esp_timer_get_time() - started;
    const char *request_url = result == COMMUNITY_OK ? cdn_request_url(url, url + DOWNLOAD_URL_CAP, cdn_cap) : url;
    for (int attempt = 0; result == COMMUNITY_OK && attempt < ATTEMPTS; attempt++) {
        if (*cancel) { result = COMMUNITY_CANCELLED; break; }
        int http_status;
        result = stream(request_url, play, sink, context, cancel, received, chunk, timing, &http_status);
        if (result == COMMUNITY_SERVER && request_url != url && *received == 0 &&
            (http_status == 403 || http_status == 404) && attempt + 1 < ATTEMPTS) {
            ESP_LOGW(TAG, "download CDN returned HTTP %d; trying the original host", http_status);
            request_url = url;
            result = COMMUNITY_OK;
            continue;
        }
        if (result != COMMUNITY_OFFLINE) break;
        ESP_LOGW(TAG, "download interrupted at %lu/%lu, retrying", (unsigned long)*received, (unsigned long)play->size);
        if (attempt + 1 < ATTEMPTS) result = COMMUNITY_OK;
    }
    free(chunk);
    free(url);
    return result;
}

static bool s3_virtual_host(const char *host, size_t len) {
    const char suffix[] = ".amazonaws.com";
    size_t suffix_len = sizeof suffix - 1;
    if (len <= suffix_len + 3 || strncasecmp(host + len - suffix_len, suffix, suffix_len)) return false;
    const char *end = host + len - suffix_len;
    for (const char *label = host + 1; label <= end - 3; label++) {
        if (strncasecmp(label, ".s3", 3)) continue;
        const char *region = label + 3;
        if (region == end) return true;
        if (*region != '.' && *region != '-') continue;
        if (++region == end) continue;
        while (region < end && ((*region >= 'a' && *region <= 'z') || (*region >= 'A' && *region <= 'Z') ||
                                (*region >= '0' && *region <= '9') || *region == '-')) region++;
        if (region == end) return true;
    }
    return false;
}

static const char *cdn_request_url(const char *url, char *out, size_t cap) {
    struct http_parser_url parsed;
    http_parser_url_init(&parsed);
    if (strncmp(url, "https://", 8) || http_parser_parse_url(url, strlen(url), 0, &parsed) ||
        !(parsed.field_set & (1u << UF_HOST))) return url;
    const char *host = url + parsed.field_data[UF_HOST].off;
    size_t host_len = parsed.field_data[UF_HOST].len;
    if (!s3_virtual_host(host, host_len)) return url;
    const char *tail = host + host_len;
    tail += strcspn(tail, "/?#");
    size_t tail_len = strcspn(tail, "#");
    int written = snprintf(out, cap, "%s%s%.*s", COMMUNITY_CDN, *tail == '/' ? "" : "/", (int)tail_len, tail);
    return written >= 0 && (size_t)written < cap ? out : url;
}

community_status_t community_fetch_cover(const char *url, uint8_t **data, size_t *len, const atomic_bool *cancel) {
    *data = NULL;
    *len = 0;
    if (!url[0]) return COMMUNITY_FORMAT;
    if (*cancel) return COMMUNITY_CANCELLED;
    char cdn_url[sizeof ((community_play_t *)0)->icon_url + sizeof COMMUNITY_CDN];
    const char *request_url = cdn_request_url(url, cdn_url, sizeof cdn_url);
    bool reused = s_cdn.client != NULL;
    int status;
    body_t body;
    community_status_t result = get(&s_cdn, request_url, COVER_LIMIT, "image/jpeg", &status, &body, cancel);
    if (result == COMMUNITY_OFFLINE && reused && !*cancel)
        result = get(&s_cdn, request_url, COVER_LIMIT, "image/jpeg", &status, &body, cancel);
    if (result != COMMUNITY_OK) return *cancel ? COMMUNITY_CANCELLED : result;
    if (status != 200 || !body.len) {
        free(body.data);
        return status == 200 ? COMMUNITY_FORMAT : COMMUNITY_SERVER;
    }
    *data = (uint8_t *)body.data;
    *len = body.len;
    return COMMUNITY_OK;
}
