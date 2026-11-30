/* SPDX-License-Identifier: Apache-2.0
 * Exercise the launcher adapter with scans and worker notifications supplied by a fake radio. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../main/launcher_wifi.c"

static sugarat_wifi_snapshot_t radio;
static sugarat_wifi_config_t config;
static bool refresh_during_submit, busy;
static unsigned calls, selected_id;
static uint32_t selected_generation;
static char selected_password[64];

sugarat_wifi_config_t sugarat_wifi_default_config(void) { return (sugarat_wifi_config_t){0}; }
esp_err_t sugarat_wifi_create(const sugarat_wifi_config_t *value, sugarat_wifi_t **out) {
    config = *value;
    *out = (sugarat_wifi_t *)&radio;
    return ESP_OK;
}
void sugarat_wifi_snapshot(sugarat_wifi_t *wifi, sugarat_wifi_snapshot_t *out) { (void)wifi; *out = radio; }
esp_err_t sugarat_wifi_shared_get(sugarat_wifi_credentials_t *out) { (void)out; return ESP_ERR_NOT_FOUND; }
esp_err_t sugarat_wifi_scan(sugarat_wifi_t *wifi) { (void)wifi; return ESP_OK; }
esp_err_t sugarat_wifi_portal(sugarat_wifi_t *wifi, bool open) { (void)wifi; (void)open; return ESP_OK; }
esp_err_t sugarat_wifi_portal_leave(sugarat_wifi_t *wifi) { (void)wifi; return ESP_OK; }
esp_err_t sugarat_wifi_connect(sugarat_wifi_t *wifi, uint32_t generation, unsigned id, const char *password) {
    (void)wifi;
    ++calls;
    if (refresh_during_submit) { refresh_during_submit = false; ++radio.generation; return ESP_ERR_INVALID_ARG; }
    if (busy) return ESP_ERR_INVALID_STATE;
    assert(generation == radio.generation);
    assert(id < radio.count);
    if (strlen(password) < 8) return ESP_ERR_INVALID_ARG;
    selected_generation = generation;
    selected_id = id;
    strcpy(selected_password, password);
    sugarat_wifi_event_t event = { .id = SUGARAT_WIFI_EVENT_CONNECTING };
    config.on_event(s_wifi, &event, NULL);
    return ESP_OK;
}
esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id, esp_event_handler_t handler, void *arg) {
    (void)base; (void)id; (void)handler; (void)arg; return ESP_OK;
}
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap) { ap->rssi = -40; return ESP_OK; }
int64_t esp_timer_get_time(void) { return 0; }
void launcher_clock_online(void) {}
const char *esp_err_to_name(esp_err_t error) { (void)error; return "fake error"; }

int main(void) {
    assert(launcher_wifi_start() == ESP_OK);
    radio.phase = SW_CONNECTED;
    radio.generation = 1;
    radio.completed_attempt = 1;
    radio.count = 1;
    radio.networks[0] = (sugarat_wifi_network_t){ .ssid = "Saved", .secured = true, .supported = true };
    launcher_network_t networks[LAUNCHER_NETWORKS];
    uint32_t generation;
    bool scanning;
    assert(launcher_wifi_networks(networks, &generation, &scanning) == 1);
    launcher_network_t chosen = networks[0];
    radio.generation = 2;
    radio.count = 2;
    radio.networks[1] = radio.networks[0];
    radio.networks[0] = (sugarat_wifi_network_t){ .ssid = "Other", .secured = true, .supported = true };
    assert(launcher_wifi_join(&chosen, "new-password") == ESP_OK);
    assert(selected_generation == 2 && selected_id == 1);
    assert(!strcmp(selected_password, "new-password"));
    launcher_setup_info_t info;
    assert(launcher_wifi_join_poll(&info) == SETUP_CONNECTING);
    radio.completed_attempt = 2;
    radio.last_connected.id = SUGARAT_WIFI_EVENT_CONNECTED;
    config.on_event(s_wifi, &radio.last_connected, NULL);
    assert(launcher_wifi_join_poll(&info) == SETUP_CONNECTED);

    unsigned before = calls;
    radio.phase = SW_SCANNING;
    assert(launcher_wifi_join(&chosen, "new-password") == ESP_ERR_INVALID_STATE);
    assert(calls == before);
    radio.phase = SW_CONNECTED;
    refresh_during_submit = true;
    assert(launcher_wifi_join(&chosen, "new-password") == ESP_ERR_INVALID_STATE);
    assert(launcher_wifi_join_poll(&info) == SETUP_CONNECTED);
    assert(launcher_wifi_join(&chosen, "new-password") == ESP_OK);
    assert(selected_generation == 3 && selected_id == 1);
    busy = true;
    assert(launcher_wifi_join(&chosen, "new-password") == ESP_ERR_INVALID_STATE);
    busy = false;
    assert(launcher_wifi_join(&chosen, "short") == ESP_ERR_INVALID_ARG);
    before = calls;
    radio.networks[1].secured = false;
    assert(launcher_wifi_join(&chosen, "new-password") == ESP_ERR_INVALID_ARG);
    radio.networks[1].secured = true;
    radio.networks[1].supported = false;
    assert(launcher_wifi_join(&chosen, "new-password") == ESP_ERR_INVALID_ARG);
    radio.count = 1;
    assert(launcher_wifi_join(&chosen, "new-password") == ESP_ERR_INVALID_ARG);
    assert(calls == before);
    puts("Wi-Fi selection survives refreshed scans; unavailable or changed networks are refused.");
    return 0;
}
