/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 */
#include "launcher_clock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#define TAG "launcher_clock"
#define NVS_NS "launcher_clock"
#define NVS_KEY "utc_off"
/* Returns the UTC offset in seconds, including daylight saving, for the caller's public address. */
#define TZ_URL "http://ip-api.com/json/?fields=status,offset"
#define TZ_RETRY_MS (60 * 1000)
#define TZ_REFRESH_MS (6 * 60 * 60 * 1000)
/* Any time before 2024 means no source has set the clock yet. */
#define VALID_EPOCH 1704067200

static volatile bool s_synced;
static bool s_started;

static void apply_offset(int seconds)
{
    /* POSIX TZ counts west of UTC as positive, so the sign flips. */
    const int west = -seconds;
    const int a = abs(west);
    char tz[24];
    snprintf(tz, sizeof(tz), "UTC%c%d:%02d", west < 0 ? '-' : '+', a / 3600, (a % 3600) / 60);
    setenv("TZ", tz, 1);
    tzset();
}

static void store_offset(int seconds)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return;
    nvs_set_i32(nvs, NVS_KEY, seconds);
    nvs_commit(nvs);
    nvs_close(nvs);
}

void launcher_clock_init(void)
{
    nvs_handle_t nvs;
    int32_t seconds = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        if (nvs_get_i32(nvs, NVS_KEY, &seconds) == ESP_OK) apply_offset(seconds);
        nvs_close(nvs);
    }
}

static bool lookup_offset(int *seconds)
{
    char body[96] = { 0 };
    esp_http_client_config_t config = { .url = TZ_URL, .timeout_ms = 8000 };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return false;
    bool ok = false;
    if (esp_http_client_open(client, 0) == ESP_OK && esp_http_client_fetch_headers(client) >= 0
        && esp_http_client_get_status_code(client) == 200) {
        const int read = esp_http_client_read_response(client, body, sizeof(body) - 1);
        cJSON *json = read > 0 ? cJSON_Parse(body) : NULL;
        const cJSON *status = cJSON_GetObjectItemCaseSensitive(json, "status");
        const cJSON *offset = cJSON_GetObjectItemCaseSensitive(json, "offset");
        if (cJSON_IsString(status) && !strcmp(status->valuestring, "success") && cJSON_IsNumber(offset)
            && offset->valueint >= -14 * 3600 && offset->valueint <= 14 * 3600) {
            *seconds = offset->valueint;
            ok = true;
        }
        cJSON_Delete(json);
    }
    esp_http_client_cleanup(client);
    return ok;
}

static void timezone_task(void *arg)
{
    (void)arg;
    for (;;) {
        int seconds;
        if (lookup_offset(&seconds)) {
            ESP_LOGI(TAG, "IP timezone offset %d s", seconds);
            apply_offset(seconds);
            store_offset(seconds);
            vTaskDelay(pdMS_TO_TICKS(TZ_REFRESH_MS));
        } else {
            ESP_LOGW(TAG, "IP timezone lookup failed; retrying");
            vTaskDelay(pdMS_TO_TICKS(TZ_RETRY_MS));
        }
    }
}

static void on_sync(struct timeval *tv)
{
    (void)tv;
    s_synced = true;
}

void launcher_clock_online(void)
{
    if (s_started) return;
    s_started = true;
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(3,
        ESP_SNTP_SERVER_LIST("ntp.aliyun.com", "cn.pool.ntp.org", "pool.ntp.org"));
    config.sync_cb = on_sync;
    esp_netif_sntp_init(&config);
    xTaskCreate(timezone_task, "launcher_tz", 4096, NULL, 2, NULL);
}


bool launcher_clock_local(struct tm *out)
{
    const time_t now = time(NULL);
    if (now < VALID_EPOCH) return false;
    localtime_r(&now, out);
    return true;
}
