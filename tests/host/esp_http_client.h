/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#define ESP_OK 0
#define ESP_ERR_HTTP_EAGAIN 7
typedef int esp_err_t;
const char *esp_err_to_name(esp_err_t error);
typedef struct mock_http *esp_http_client_handle_t;
typedef enum { HTTP_METHOD_GET, HTTP_METHOD_HEAD } esp_http_client_method_t;
enum { HTTP_EVENT_ON_DATA, HTTP_EVENT_ON_HEADER, HTTP_EVENT_ON_CONNECTED };
typedef struct {
    void *user_data, *data;
    int event_id, data_len;
    esp_http_client_handle_t client;
} esp_http_client_event_t;
typedef struct {
    const char *url;
    int timeout_ms, buffer_size, buffer_size_tx;
    bool keep_alive_enable, disable_auto_redirect, is_async;
    esp_err_t (*crt_bundle_attach)(void *);
    esp_err_t (*event_handler)(esp_http_client_event_t *);
} esp_http_client_config_t;
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *config);
esp_err_t esp_http_client_set_url(esp_http_client_handle_t client, const char *url);
esp_err_t esp_http_client_set_method(esp_http_client_handle_t client, esp_http_client_method_t method);
esp_err_t esp_http_client_set_user_data(esp_http_client_handle_t client, void *data);
esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t client, int timeout_ms);
esp_err_t esp_http_client_perform(esp_http_client_handle_t client);
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t client);
int esp_http_client_set_header(esp_http_client_handle_t client, const char *name, const char *value);
int esp_http_client_open(esp_http_client_handle_t client, int size);
int esp_http_client_fetch_headers(esp_http_client_handle_t client);
int esp_http_client_get_status_code(esp_http_client_handle_t client);
int esp_http_client_read(esp_http_client_handle_t client, char *out, int capacity);
int esp_http_client_cleanup(esp_http_client_handle_t client);
