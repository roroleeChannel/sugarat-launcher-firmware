#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "community.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define HASH "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
#define API "https://community.test"
#define CDN "https://dcts99982ui0s.cloudfront.net"
#define LIST API "/api/firmware/products?scope=all&hardware_id=2&page="
#define PRODUCT "\"hardware_name\":\"Sugarat\",\"chip_type\":\"esp32-s3\",\"name\":\"App\",\"latest_firmware\":{\"id\":201,\"firmware_type\":\"ota\"},"

typedef struct { const char *url, *body; int status, fail_after; } response_t;
struct mock_http {
    const char *url;
    void *user_data;
    esp_err_t (*handler)(esp_http_client_event_t *);
    esp_http_client_method_t method;
    response_t response;
    int position;
};
static response_t queue[24];
static int queued, opened, clients, closed, preview_count;
static char range[40], delivered[4];
static size_t delivered_len;
static atomic_bool *cancel_on_yield;
static void (*queued_task)(void *);
static void *queued_task_argument;

static void expect(const char *url, const char *body, int status, int fail_after) {
    assert(queued < (int)(sizeof queue / sizeof *queue));
    queue[queued++] = (response_t){ url, body, status, fail_after };
}

static void open_response(esp_http_client_handle_t client) {
    assert(opened < queued && !strcmp(client->url, queue[opened].url));
    assert(client->method == (!strcmp(client->url, CDN "/") ? HTTP_METHOD_HEAD : HTTP_METHOD_GET));
    client->response = queue[opened++];
    client->position = 0;
}

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *config) {
    esp_http_client_handle_t client = calloc(1, sizeof *client);
    assert(client);
    client->url = config->url;
    client->handler = config->event_handler;
    clients++;
    return client;
}
int esp_http_client_cleanup(esp_http_client_handle_t client) { closed++; free(client); return ESP_OK; }
int esp_crt_bundle_attach(void *config) { (void)config; return ESP_OK; }
const char *esp_err_to_name(esp_err_t error) { (void)error; return "mock error"; }
int64_t esp_timer_get_time(void) { static int64_t now; return ++now; }
void vTaskDelay(uint32_t ticks) { assert(ticks == 1); if (cancel_on_yield) *cancel_on_yield = true; }
int xTaskCreate(void (*task)(void *), const char *name, uint32_t stack, void *argument, int priority, void *handle) {
    (void)name; (void)stack; (void)priority; (void)handle;
    assert(!queued_task);
    queued_task = task;
    queued_task_argument = argument;
    return pdPASS;
}
void vTaskDelete(void *handle) { assert(!handle); }
static void run_queued_task(void) {
    assert(queued_task);
    void (*task)(void *) = queued_task;
    queued_task = NULL;
    task(queued_task_argument);
}
int esp_http_client_set_url(esp_http_client_handle_t client, const char *url) { client->url = url; return ESP_OK; }
esp_err_t esp_http_client_set_method(esp_http_client_handle_t client, esp_http_client_method_t method) {
    client->method = method;
    return ESP_OK;
}
int esp_http_client_set_user_data(esp_http_client_handle_t client, void *data) { client->user_data = data; return ESP_OK; }
int esp_http_client_set_timeout_ms(esp_http_client_handle_t client, int timeout_ms) {
    assert(client && (timeout_ms == 100 || timeout_ms == 5000 || timeout_ms == 15000));
    return ESP_OK;
}
int esp_http_client_set_header(esp_http_client_handle_t client, const char *name, const char *value) {
    (void)client;
    if (!strcmp(name, "Range")) snprintf(range, sizeof range, "%s", value);
    return ESP_OK;
}
int esp_http_client_open(esp_http_client_handle_t client, int size) { assert(size == 0); open_response(client); return ESP_OK; }
int esp_http_client_fetch_headers(esp_http_client_handle_t client) { return (int)strlen(client->response.body); }
int esp_http_client_get_status_code(esp_http_client_handle_t client) { return client->response.status; }
int esp_http_client_read(esp_http_client_handle_t client, char *out, int cap) {
    int limit = client->response.fail_after;
    if (limit >= 0 && client->position >= limit) return -1;
    int remaining = (int)strlen(client->response.body) - client->position;
    if (limit >= 0 && remaining > limit - client->position) remaining = limit - client->position;
    int length = remaining < cap ? remaining : cap;
    memcpy(out, client->response.body + client->position, length);
    client->position += length;
    return length;
}
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t client) {
    return client->position == (int)strlen(client->response.body);
}
esp_err_t esp_http_client_perform(esp_http_client_handle_t client) {
    open_response(client);
    if (client->response.fail_after == 0) return -1;
    if (client->response.fail_after == -2) return ESP_ERR_HTTP_EAGAIN;
    client->position = (int)strlen(client->response.body);
    esp_http_client_event_t header = { .user_data = client->user_data, .event_id = HTTP_EVENT_ON_HEADER, .client = client };
    assert(client->handler(&header) == ESP_OK);
    esp_http_client_event_t event = { client->user_data, (void *)client->response.body, HTTP_EVENT_ON_DATA, client->position, client };
    return client->handler(&event);
}

static bool sink(const uint8_t *bytes, size_t len, void *context) {
    (void)context;
    assert(delivered_len + len <= sizeof delivered);
    memcpy(delivered + delivered_len, bytes, len);
    delivered_len += len;
    return true;
}

static void preview(const community_play_t *plays, int count) {
    assert(opened == 1 && count == 1 && plays[0].product_id == 31);
    preview_count++;
}

static void late_preconnection(void) {
    atomic_bool cancel = false;
    expect(CDN "/", "", 403, -1);
    expect(CDN "/late.jpg", "jpeg", 200, -1);
    community_preconnect_cover();
    community_finish_cover_preconnect(true);
    run_queued_task();
    assert(clients == 1 && closed == 1);

    uint8_t *image;
    size_t len;
    assert(community_fetch_cover("https://bucket.s3.amazonaws.com/late.jpg", &image, &len, &cancel) == COMMUNITY_OK);
    free(image);
    assert(clients == 2 && opened == queued && len == 4);
    puts("A CDN connection that finishes after the catalog is released and covers load normally.");
}

int main(int argc, char *argv[]) {
    if (argc == 2) {
        assert(!strcmp(argv[1], "--late-preconnection"));
        late_preconnection();
        return 0;
    }
    atomic_bool cancel = false;
    community_play_t plays[5];
    int count;
    expect(LIST "1&page_size=32", "{\"code\":0,\"data\":{\"total\":5,\"items\":[{" PRODUCT
           "\"id\":31,\"icon_url\":\"https://cdn.test/original\",\"thumbnail_url\":\"https://cdn.test/legacy\","
           "\"thumbnail_sha256\":\"" HASH "\",\"extra_info\":{"
           "\"thumbnail_url\":\"https://draft-user.s3.us-east-2.amazonaws.com/cover31.jpg?v=2\","
           "\"thumbnail_sha256\":\"" HASH "\"}},{\"id\":90,\"hardware_name\":\"Other\"}]}}", 200, -1);
    expect(LIST "2&page_size=32", "{\"code\":0,\"data\":{\"total\":5,\"items\":[{" PRODUCT
           "\"id\":102,\"public_download_count\":8,\"icon_url\":\"https://cdn.test/original\","
           "\"thumbnail_url\":\"https://cdn.test/thumb\",\"extra_info\":{\"thumbnail_sha256\":\"" HASH "\"}},{" PRODUCT
           "\"id\":103,\"thumbnail_url\":\"https://cdn.test/legacy\",\"thumbnail_sha256\":\"" HASH "\","
           "\"extra_info\":{\"thumbnail_url\":\"https:///missing-host\",\"thumbnail_sha256\":\"" HASH "\"}},{" PRODUCT
           "\"id\":104}]}}", 200, -1);
    assert(community_list(plays, 5, &count, &cancel, preview) == COMMUNITY_OK);
    assert(preview_count == 1 && count == 4 && plays[0].product_id == 102 && clients == 1);
    assert(!plays[0].icon_versioned && !strcmp(plays[0].icon_url, "https://cdn.test/original"));
    for (int index = 1; index < count; index++) {
        const community_play_t *play = &plays[index];
        if (play->product_id == 31) assert(play->icon_versioned && !strcmp(play->icon_url, "https://draft-user.s3.us-east-2.amazonaws.com/cover31.jpg?v=2"));
        else if (play->product_id == 103) assert(play->icon_versioned && !strcmp(play->icon_url, "https://cdn.test/legacy"));
        else assert(play->product_id == 104 && !play->icon_versioned && !play->icon_url[0]);
    }
    puts("The filtered catalog publishes its first usable page and validates thumbnail metadata.");

    expect(CDN "/", "", 403, -1);
    community_preconnect_cover();
    run_queued_task();
    community_finish_cover_preconnect(true);
    assert(clients == 2 && !closed);
    expect(CDN "/cover31.jpg?v=2", "jpeg1", 200, -1);
    expect("https://cdn.test/original", "", 200, 0);
    expect("https://cdn.test/original", "jpeg2", 200, -1);
    uint8_t *image;
    size_t len;
    const char *cover31 = NULL;
    for (int index = 1; index < count; index++) if (plays[index].product_id == 31) cover31 = plays[index].icon_url;
    assert(cover31 && community_fetch_cover(cover31, &image, &len, &cancel) == COMMUNITY_OK && len == 5);
    free(image);
    assert(clients == 2);
    assert(community_fetch_cover(plays[0].icon_url, &image, &len, &cancel) == COMMUNITY_OK && len == 5);
    free(image);
    assert(clients == 3 && opened == queued);
    puts("A cover reuses the CDN connection opened with HEAD and reconnects after a stale connection.");

    const struct { const char *published, *requested; } covers[] = {
        { "https://draft-user.s3.us-east-2.amazonaws.com/resource/a%2Fb.jpg?size=112&v=3#local",
          CDN "/resource/a%2Fb.jpg?size=112&v=3" },
        { "https://bucket.s3.amazonaws.com/cover.jpg", CDN "/cover.jpg" },
        { "https://bucket.S3-us-east-2.AMAZONAWS.COM:443?size=112", CDN "/?size=112" },
        { "https://pub-example.r2.dev/bot/cover.jpg?size=112", "https://pub-example.r2.dev/bot/cover.jpg?size=112" },
        { "https://bucket.s3.us-east-2.amazonaws.com.example/cover.jpg",
          "https://bucket.s3.us-east-2.amazonaws.com.example/cover.jpg" },
        { "https://s3.us-east-2.amazonaws.com/bucket/cover.jpg", "https://s3.us-east-2.amazonaws.com/bucket/cover.jpg" },
    };
    for (size_t index = 0; index < sizeof covers / sizeof covers[0]; index++) {
        expect(covers[index].requested, "jpeg", 200, -1);
        assert(community_fetch_cover(covers[index].published, &image, &len, &cancel) == COMMUNITY_OK && len == 4);
        free(image);
    }
    assert(clients == 3 && opened == queued);
    puts("Virtual-hosted S3 covers use CloudFront without changing paths or queries; R2 and other hosts are unchanged.");

    assert(community_lookup_code("02009", &plays[0]) == COMMUNITY_FORMAT);
    expect(API "/api/firmware/code/002009/download-url", "{\"code\":0,\"data\":{\"download_url\":\"https://bucket.s3.amazonaws.com/fw%2Ftest.bin?versionId=3&name=a%2Bb\","
           "\"product\":{\"id\":31,\"name\":\"App\",\"extra_info\":{\"thumbnail_url\":\"https://draft-user.s3.us-east-2.amazonaws.com/cover31.jpg?v=2\","
           "\"thumbnail_sha256\":\"" HASH "\"}},\"firmware\":{\"id\":201,\"file_size\":4,\"firmware_type\":\"ota\","
           "\"chip_type\":\"esp32-s3\",\"extra_info\":{\"sha256\":\"" HASH "\"}}}}", 200, -1);
    assert(community_lookup_code("002009", &plays[0]) == COMMUNITY_OK && !strcmp(plays[0].code, "002009"));
    assert(plays[0].product_id == 31 && plays[0].icon_versioned && !strcmp(plays[0].icon_url, cover31));
    expect(CDN "/fw%2Ftest.bin?versionId=3&name=a%2Bb", "ABCD", 200, 2);
    expect(CDN "/fw%2Ftest.bin?versionId=3&name=a%2Bb", "ABCD", 200, -1);
    community_download_timing_t timing;
    uint32_t received;
    assert(community_download(&plays[0], sink, NULL, &cancel, &received, &timing) == COMMUNITY_OK);
    assert(received == 4 && delivered_len == 4 && !memcmp(delivered, "ABCD", 4));
    assert(!strcmp(range, "bytes=2-") && timing.attempts == 2 && timing.repeated_bytes == 2);
    assert(timing.first_byte_us > 0 && timing.link_us > 0 && timing.read_us > 0 && opened == queued);
    puts("Download codes preserve leading zeroes; timing records retries and bytes replayed by the server.");

    plays[0].code[0] = 0;
    delivered_len = 0;
    expect(API "/api/firmware/201/download-url", "{\"code\":0,\"data\":{\"download_url\":"
           "\"https://pub-example.r2.dev/fw.bin?token=a%2Bb\",\"file_size\":4,\"extra_info\":{\"sha256\":\"" HASH "\"}}}", 200, -1);
    expect("https://pub-example.r2.dev/fw.bin?token=a%2Bb", "ABCD", 200, -1);
    assert(community_download(&plays[0], sink, NULL, &cancel, &received, &timing) == COMMUNITY_OK);
    assert(received == 4 && delivered_len == 4 && timing.attempts == 1 && opened == queued);

    delivered_len = 0;
    expect(API "/api/firmware/201/download-url", "{\"code\":0,\"data\":{\"download_url\":"
           "\"https://bucket.s3.us-east-2.amazonaws.com/fw.bin?X-Amz-Signature=mock\",\"file_size\":4,"
           "\"extra_info\":{\"sha256\":\"" HASH "\"}}}", 200, -1);
    expect(CDN "/fw.bin?X-Amz-Signature=mock", "Access denied", 403, -1);
    expect("https://bucket.s3.us-east-2.amazonaws.com/fw.bin?X-Amz-Signature=mock", "ABCD", 200, -1);
    assert(community_download(&plays[0], sink, NULL, &cancel, &received, &timing) == COMMUNITY_OK);
    assert(received == 4 && delivered_len == 4 && !memcmp(delivered, "ABCD", 4) && timing.attempts == 2 && opened == queued);
    puts("Firmware downloads preserve R2 URLs and retry the original S3 URL if CloudFront rejects the initial request.");

    community_play_t launcher = { .product_id = 25 };
    expect(API "/api/firmware/list?product_id=25&page=1&page_size=20", "", 200, -2);
    cancel_on_yield = &cancel;
    assert(community_detail(&launcher, &cancel) == COMMUNITY_CANCELLED && opened == queued);
    cancel_on_yield = NULL;
    expect(API "/api/firmware/list?product_id=31&page=1&page_size=20", "{\"code\":0,\"data\":{\"items\":[]}}", 200, -1);
    assert(community_detail(&plays[0], NULL) == COMMUNITY_NOT_FOUND && opened == queued);
    puts("A waiting update check cancels before its response and the next detail request starts separately.");
    return 0;
}
