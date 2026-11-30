/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
static size_t mock_strlcpy(char *dst, const char *src, size_t cap) {
    size_t length = strlen(src);
    if (cap) {
        size_t copied = length < cap ? length : cap - 1;
        memcpy(dst, src, copied);
        dst[copied] = 0;
    }
    return length;
}
#define strlcpy mock_strlcpy
#include "../../main/launcher_job.c"

static int begins, writes, ends, aborts, transfer_mode;
static app_problem_t begin_problem, write_problem;
static char code_seen[7];
static int cover_fetches;

SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (void *)1; }
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return (void *)1; }
int xSemaphoreTake(SemaphoreHandle_t semaphore, uint32_t timeout) { (void)semaphore; (void)timeout; return pdPASS; }
int xSemaphoreGive(SemaphoreHandle_t semaphore) { (void)semaphore; return pdPASS; }
void vTaskDelay(uint32_t ticks) { (void)ticks; }
int64_t esp_timer_get_time(void) { static int64_t now = 4000000; return ++now; }
const esp_app_desc_t *esp_app_get_description(void) { static esp_app_desc_t app = { "1.0.0" }; return &app; }
esp_err_t esp_wifi_get_ps(wifi_ps_type_t *mode) { *mode = WIFI_PS_MIN_MODEM; return ESP_OK; }
esp_err_t esp_wifi_set_ps(wifi_ps_type_t mode) { (void)mode; return ESP_OK; }
int mbedtls_sha256(const unsigned char *input, size_t length, unsigned char output[32], int is224) {
    (void)input; (void)length; (void)output; (void)is224; assert(false); return -1;
}
int xTaskCreate(void (*task)(void *), const char *name, uint32_t stack, void *argument, int priority, void *handle) {
    (void)task; (void)name; (void)stack; (void)argument; (void)priority; (void)handle;
    return pdPASS;
}
int esp_flash_read(void *chip, void *out, uint32_t offset, size_t length) {
    (void)chip; (void)out; (void)offset; (void)length;
    assert(false); return -1;
}
uint32_t esp_rom_crc32_le(uint32_t seed, const uint8_t *data, size_t length) {
    (void)seed; (void)data; (void)length; assert(false); return 0;
}
app_problem_t app_store_init(void) { return APP_OK; }
app_store_state_t app_store_state(void) { return APP_STORE_READY; }
int app_store_snapshot(app_info_t *out, int cap, app_space_t *space) { (void)out; (void)cap; (void)space; return 0; }
app_problem_t app_store_uninstall(int slot, bool keep_data) { (void)slot; (void)keep_data; assert(false); return APP_OK; }
app_problem_t app_store_install_begin(const app_install_t *request) {
    assert(request->play_id == 101 && !request->release_first && request->replaces_slot == -1);
    begins++; return begin_problem;
}
app_problem_t app_store_install_write(const uint8_t *data, size_t length, app_install_flash_timing_t *timing) {
    (void)timing;
    assert(begins == 1 && data && length == 2); writes++; return write_problem;
}
app_problem_t app_store_install_end(app_info_t *installed) { assert(writes == 2); installed->slot = 2; ends++; return APP_OK; }
void app_store_install_abort(void) { aborts++; }
app_problem_t app_store_boot_stage(void) { assert(false); return APP_OK; }
bool app_store_fits(uint32_t size, const int *release, int count) { (void)size; (void)release; (void)count; return true; }
bool launcher_wifi_connected(void) { return true; }
void cover_cache_init(void) {}
uint64_t cover_cache_key(const char *text) {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (; *text; text++) hash = (hash ^ (uint8_t)*text) * 0x100000001b3ull;
    return hash;
}
bool cover_cache_has(uint64_t key) { (void)key; return false; }
bool cover_cache_read(uint64_t key, void (*use)(const uint8_t *, size_t, uint16_t, void *), void *context) {
    (void)key; (void)use; (void)context; return false;
}
bool cover_cache_prefetch_fits(size_t len) { (void)len; return false; }
cover_cache_put_t cover_cache_put(uint64_t key, cover_cache_kind_t kind, uint16_t aux, const void *data, size_t len,
                                  bool (*quiet)(void)) {
    (void)key; (void)kind; (void)aux; (void)data; (void)len; (void)quiet; return CACHE_STORED;
}
void cover_cache_prune(bool (*keep)(uint64_t, void *), void *context) { (void)keep; (void)context; }
uint16_t *play_icon_source_from_jpeg(const uint8_t *jpeg, size_t len) { (void)jpeg; (void)len; assert(false); return NULL; }
play_icon_t *play_icon_from_source(const uint16_t *source) { assert(source[0] == 0x1234); return calloc(1, sizeof(play_icon_t)); }
lv_img_dsc_t *play_icon_cover_from_source(const uint16_t *source) { (void)source; return NULL; }
void play_icon_free(play_icon_t *icon) { free(icon); }
bool community_code_valid(const char *code) { return strlen(code) == 6 && strspn(code, "0123456789") == 6; }
void community_preconnect_cover(void) {}
void community_finish_cover_preconnect(bool has_covers) { (void)has_covers; }
const char *esp_err_to_name(esp_err_t error) { (void)error; return "mock error"; }
community_status_t community_lookup_code(const char *code, community_play_t *out) {
    strcpy(code_seen, code);
    *out = (community_play_t){ .product_id = 101, .icon_url = "https://cdn.test/cover", .icon_versioned = true };
    return COMMUNITY_OK;
}
community_status_t community_list(community_play_t *out, int cap, int *count, const atomic_bool *cancel,
                                  void (*preview)(const community_play_t *, int)) {
    (void)out; (void)cap; (void)count; (void)cancel; (void)preview; return COMMUNITY_OFFLINE;
}
community_status_t community_detail(community_play_t *play, const atomic_bool *cancel) {
    (void)play;
    return cancel && *cancel ? COMMUNITY_CANCELLED : COMMUNITY_NOT_FOUND;
}
community_status_t community_fetch_cover(const char *url, uint8_t **jpeg, size_t *length, const atomic_bool *cancel) {
    (void)url; (void)jpeg; (void)length; (void)cancel; cover_fetches++; return COMMUNITY_FORMAT;
}
community_status_t community_download(const community_play_t *play, community_sink_t sink, void *context,
                                      const atomic_bool *cancel, volatile uint32_t *received,
                                      community_download_timing_t *timing) {
    (void)play; (void)cancel; (void)received;
    *timing = (community_download_timing_t){0};
    assert(begins == 0);
    if (transfer_mode == 0) return COMMUNITY_CHANGED;
    if (transfer_mode == 1) return COMMUNITY_CANCELLED;
    if (!sink((const uint8_t *)"AB", 2, context)) return COMMUNITY_SINK;
    if (transfer_mode == 3) return COMMUNITY_OFFLINE;
    if (!sink((const uint8_t *)"CD", 2, context)) return COMMUNITY_SINK;
    return COMMUNITY_OK;
}

int main(void) {
    launcher_job_start();
    char code[] = "002009";
    assert(!launcher_job_lookup("2009"));
    assert(launcher_job_lookup(code));
    code[0] = '9';
    launcher_job_status_t done = {0};
    run_lookup(&done);
    assert(!strcmp(code_seen, "002009") && done.network == COMMUNITY_OK && cover_fetches == 0);
    puts("A successful download-code lookup returns without fetching the cover.");

    uint64_t key = source_key(&s.lookup);
    strcpy(s.lookup.icon_url, "https://other.test/cover?signature=changed");
    assert(source_key(&s.lookup) == key);
    uint16_t *source = calloc(1, PLAY_ICON_SOURCE_BYTES);
    assert(source);
    source[0] = 0x1234;
    pending_add(key, CACHE_PREFETCH, SOURCE_AUX, (uint8_t *)source, PLAY_ICON_SOURCE_BYTES);
    decoded_t decoded = {0};
    assert(with_local_cover(101, decode_into, &decoded) && decoded.icon && s.pending[0].kind == CACHE_COVER);
    publish(101, &decoded);
    assert(launcher_icon_find(101) == decoded.icon);
    s.lookup.icon_sha256[0] = 1;
    assert(source_key(&s.lookup) != key && launcher_icon_find(101) == NULL && launcher_icon_pending(101));
    assert(!with_local_cover(101, decode_into, &decoded));
    assert(launcher_icon_trim(NULL, 0, launcher_icon_revision()) == 1 && flush_one(always));
    puts("A pending RGB565 cover is rendered without JPEG decoding; URL changes preserve hits and content changes miss.");

    for (transfer_mode = 0; transfer_mode <= 5; transfer_mode++) {
        begins = writes = ends = aborts = 0;
        begin_problem = transfer_mode == 4 ? APP_ERR_SPACE : APP_OK;
        write_problem = transfer_mode == 5 ? APP_ERR_FLASH : APP_OK;
        done = (launcher_job_status_t){ .play = { .product_id = 101, .size = 4 } };
        run_install(&done, false);
        if (transfer_mode < 2) assert(begins == 0 && writes == 0 && ends == 0 && aborts == 0);
        if (transfer_mode == 2) assert(begins == 1 && writes == 2 && ends == 1 && aborts == 0);
        if (transfer_mode == 3) assert(begins == 1 && writes == 1 && ends == 0 && aborts == 1);
        if (transfer_mode == 4) assert(begins == 1 && writes == 0 && ends == 0 && aborts == 0 && done.problem == APP_ERR_SPACE);
        if (transfer_mode == 5) assert(begins == 1 && writes == 1 && ends == 0 && aborts == 1 && done.problem == APP_ERR_FLASH);
    }
    puts("Rejected links and pre-download cancellation preserve slots; begun failures abort once.");

    s.busy = s.job_ready = false;
    assert(launcher_job_update_check());
    uint32_t sequence = s.status.sequence;
    community_play_t play = { .product_id = 101, .firmware_id = 201, .size = 4 };
    assert(!launcher_job_install(&play, NULL, 0) && s.cancel);
    s.job_ready = false;
    run_job();
    assert(launcher_job_result(sequence, &done) && done.network == COMMUNITY_CANCELLED);
    assert(launcher_job_install(&play, NULL, 0) && !s.cancel);
    launcher_job_yield_update_check();
    assert(!s.cancel && s.status.kind == JOB_INSTALL && s.status.sequence == sequence + 1);
    puts("An install preempts an update check, but yielding a check cannot cancel an install.");
    assert(!launcher_job_install(&play, NULL, 0) && !s.cancel);
    launcher_job_status(&done);
    assert(done.sequence == sequence + 1 && done.play.product_id == 101 && done.total == 4);
    begins = writes = ends = aborts = 0;
    transfer_mode = 2;
    begin_problem = write_problem = APP_OK;
    s.job_ready = false;
    run_job();
    assert(launcher_job_result(sequence + 1, &done) && done.phase == JOB_SUCCEEDED && done.installed.slot == 2);
    assert(begins == 1 && writes == 2 && ends == 1);
    puts("The running play install exposes a single sequence and retains its result after completion.");
    return 0;
}
