/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 */
#include "launcher_wifi.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "esp_event.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "sugarat_wifi.h"
#include "launcher_clock.h"

static const char *TAG = "launcher_wifi";

static sugarat_wifi_t *s_wifi;
static atomic_int s_phones;            /* Stations on the setup hotspot. */
typedef enum { JOIN_IDLE, JOIN_PENDING, JOIN_SUCCEEDED, JOIN_FAILED } join_state_t;
static _Atomic join_state_t s_join;
static enum { REQUEST_IDLE, REQUEST_PENDING, REQUEST_FAILED } s_request;
static uint32_t s_setup_after_attempt;
static _Atomic launcher_join_failure_t s_failure;
static bool s_leave;                   /* Setup was cancelled; the hotspot close and rejoin wait for the worker. */
static _Atomic int64_t s_failed_at;    /* When the last join gave up; the cover rejoins the saved network a minute later. */
#define REJOIN_MS 60000

static launcher_join_failure_t failure_of(int reason) {
    switch (reason) {
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return JOIN_FAILED_PASSWORD;
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return JOIN_FAILED_NOT_FOUND;
    default:
        return JOIN_FAILED_OTHER;
    }
}

/* Network worker publishes join outcomes for the UI. */
static void on_event(sugarat_wifi_t *wifi, const sugarat_wifi_event_t *event, void *user_data) {
    (void)wifi; (void)user_data;
    switch (event->id) {
    case SUGARAT_WIFI_EVENT_CONNECTING:
        s_join = JOIN_PENDING;
        break;
    case SUGARAT_WIFI_EVENT_CONNECTED:
        s_join = JOIN_SUCCEEDED;
        launcher_clock_online();
        break;
    case SUGARAT_WIFI_EVENT_FAILED:
    case SUGARAT_WIFI_EVENT_STORAGE_FAILED:
        s_failure = failure_of(event->disconnect_reason);
        s_failed_at = esp_timer_get_time() / 1000;
        s_join = JOIN_FAILED;
        ESP_LOGI(TAG, "join failed: reason %d, error %d", event->disconnect_reason, event->error);
        break;
    default:
        break;
    }
}

static void on_hotspot(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg; (void)base; (void)data;
    if (id == WIFI_EVENT_AP_STOP) s_phones = 0;
    else if (id == WIFI_EVENT_AP_STACONNECTED) s_phones++;
    else if (id == WIFI_EVENT_AP_STADISCONNECTED && s_phones > 0) s_phones--;
}

launcher_join_failure_t launcher_wifi_failure(void) { return s_failure; }

esp_err_t launcher_wifi_start(void) {
    if (s_wifi) return ESP_OK;
    sugarat_wifi_config_t config = sugarat_wifi_default_config();
    config.ap_prefix = "Sugarat";
    config.on_event = on_event;
    esp_err_t err = sugarat_wifi_create(&config, &s_wifi);
    if (err == ESP_OK) {
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STOP, on_hotspot, NULL);
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, on_hotspot, NULL);
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, on_hotspot, NULL);
    }
    return err;
}

static void snapshot(sugarat_wifi_snapshot_t *state) {
    memset(state, 0, sizeof *state);
    if (s_wifi) sugarat_wifi_snapshot(s_wifi, state);
}

bool launcher_wifi_saved(void) {
    sugarat_wifi_credentials_t saved;
    bool ok = sugarat_wifi_shared_get(&saved) == ESP_OK;
    memset(&saved, 0, sizeof saved);
    return ok;
}

bool launcher_wifi_connected(void) {
    sugarat_wifi_snapshot_t state;
    snapshot(&state);
    return state.phase == SW_CONNECTED && state.ip[0];
}

launcher_link_t launcher_wifi_link(void) {
    if (s_leave && s_wifi && sugarat_wifi_portal_leave(s_wifi) == ESP_OK) s_leave = false;
    if (launcher_wifi_connected()) return LINK_ONLINE;
    if (s_join == JOIN_FAILED) {
        int64_t now = esp_timer_get_time() / 1000;
        if (s_wifi && now - s_failed_at >= REJOIN_MS && launcher_wifi_saved() && sugarat_wifi_portal_leave(s_wifi) == ESP_OK) {
            ESP_LOGI(TAG, "rejoining the saved network");
            s_failed_at = now;
        }
        return LINK_FAILED;
    }
    return launcher_wifi_saved() ? LINK_JOINING : LINK_NONE;
}

int launcher_wifi_rssi(void) {
    wifi_ap_record_t ap;
    if (!launcher_wifi_connected() || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return 0;
    return ap.rssi;
}

void launcher_wifi_ssid(char *out, size_t cap) {
    out[0] = 0;
    sugarat_wifi_snapshot_t state;
    snapshot(&state);
    if (state.phase == SW_CONNECTED && state.ip[0]) strlcpy(out, state.ssid, cap);
}

void launcher_wifi_setup_begin(void) {
    sugarat_wifi_snapshot_t state;
    snapshot(&state);
    s_setup_after_attempt = state.completed_attempt;
    s_leave = false;
    s_request = REQUEST_PENDING;
    join_state_t join = s_join;
    if (join != JOIN_PENDING) atomic_compare_exchange_strong(&s_join, &join, JOIN_IDLE);
}

launcher_setup_t launcher_wifi_setup_poll(launcher_setup_info_t *info) {
    join_state_t join = s_join;
    sugarat_wifi_snapshot_t state;
    snapshot(&state);
    memset(info, 0, sizeof(*info));
    strlcpy(info->network, state.ssid, sizeof(info->network));
    /* A retry of the previous network retains its attempt number. */
    if (join == JOIN_SUCCEEDED && state.completed_attempt != s_setup_after_attempt)
        return state.last_connected.id == SUGARAT_WIFI_EVENT_CONNECTED ? SETUP_CONNECTED : SETUP_CONNECTING;
    if (join == JOIN_PENDING) return SETUP_CONNECTING;
    if (!s_wifi || s_request == REQUEST_FAILED) return SETUP_HOTSPOT_FAILED;
    if (s_request == REQUEST_PENDING) {
        esp_err_t err = sugarat_wifi_portal(s_wifi, true);
        if (err == ESP_OK) s_request = REQUEST_IDLE;
        else if (err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "couldn't start phone setup: %s", esp_err_to_name(err));
            s_request = REQUEST_FAILED;
            return SETUP_HOTSPOT_FAILED;
        }
        return join == JOIN_FAILED ? SETUP_FAILED : SETUP_WAITING;
    }
    if (state.portal) strlcpy(info->hotspot, state.ap_ssid, sizeof(info->hotspot));
    else if (state.last_event.id == SUGARAT_WIFI_EVENT_PORTAL_FAILED) return SETUP_HOTSPOT_FAILED;
    else if (state.last_event.id == SUGARAT_WIFI_EVENT_PORTAL_CLOSED) s_request = REQUEST_PENDING;
    if (join == JOIN_FAILED) return SETUP_FAILED;
    return s_phones > 0 && state.portal ? SETUP_PHONE : SETUP_WAITING;
}

void launcher_wifi_setup_cancel(void) {
    s_request = REQUEST_IDLE;
    join_state_t failed = JOIN_FAILED;
    atomic_compare_exchange_strong(&s_join, &failed, JOIN_IDLE);
    /* A busy worker refuses the command; launcher_wifi_link() repeats it from the UI poll. */
    s_leave = !s_wifi || sugarat_wifi_portal_leave(s_wifi) != ESP_OK;
}

bool launcher_wifi_phone_close(void) {
    s_request = REQUEST_IDLE;
    return s_wifi && sugarat_wifi_portal(s_wifi, false) == ESP_OK;
}

bool launcher_wifi_scan(void) {
    return s_wifi && sugarat_wifi_scan(s_wifi) == ESP_OK;
}

bool launcher_wifi_scan_state(uint32_t *generation) {
    sugarat_wifi_snapshot_t state;
    snapshot(&state);
    *generation = state.generation;
    return state.phase == SW_SCANNING;
}

static int by_listing(const void *a, const void *b) {
    const launcher_network_t *x = a, *y = b;
    if (x->saved != y->saved) return x->saved ? -1 : 1;
    if (x->supported != y->supported) return x->supported ? -1 : 1;
    return y->rssi - x->rssi;
}

int launcher_wifi_networks(launcher_network_t *out, uint32_t *generation, bool *scanning) {
    sugarat_wifi_snapshot_t state;
    snapshot(&state);
    sugarat_wifi_credentials_t saved;
    if (sugarat_wifi_shared_get(&saved) != ESP_OK) saved.ssid[0] = 0;
    memset(saved.password, 0, sizeof saved.password);
    int n = 0;
    for (unsigned i = 0; i < state.count && n < LAUNCHER_NETWORKS; i++) {
        launcher_network_t *net = &out[n++];
        strlcpy(net->ssid, state.networks[i].ssid, sizeof net->ssid);
        net->rssi = state.networks[i].rssi;
        net->secured = state.networks[i].secured;
        net->supported = state.networks[i].supported;
        net->saved = saved.ssid[0] && !strcmp(saved.ssid, net->ssid);
    }
    qsort(out, n, sizeof *out, by_listing);
    *generation = state.generation;
    *scanning = state.phase == SW_SCANNING;
    return n;
}

esp_err_t launcher_wifi_join(const launcher_network_t *network, const char *password) {
    if (!s_wifi) return ESP_ERR_INVALID_STATE;
    sugarat_wifi_snapshot_t state;
    snapshot(&state);
    if (state.phase == SW_SCANNING) return ESP_ERR_INVALID_STATE;
    unsigned id;
    for (id = 0; id < state.count; ++id) {
        if (!strcmp(state.networks[id].ssid, network->ssid)
            && state.networks[id].secured == network->secured && state.networks[id].supported) break;
    }
    if (id == state.count) return ESP_ERR_INVALID_ARG;
    join_state_t was = s_join;
    uint32_t previous_attempt = s_setup_after_attempt;
    /* Pending before the request: the worker may report the outcome before connect returns. */
    s_join = JOIN_PENDING;
    s_setup_after_attempt = state.completed_attempt;
    esp_err_t err = sugarat_wifi_connect(s_wifi, state.generation, id, password);
    if (err != ESP_OK) {
        join_state_t pending = JOIN_PENDING;
        atomic_compare_exchange_strong(&s_join, &pending, was);
        s_setup_after_attempt = previous_attempt;
        if (err == ESP_ERR_INVALID_ARG) {
            sugarat_wifi_snapshot_t latest;
            snapshot(&latest);
            if (latest.generation != state.generation) return ESP_ERR_INVALID_STATE;
        }
        return err;
    }
    s_leave = false;
    s_request = REQUEST_IDLE;
    return ESP_OK;
}

launcher_setup_t launcher_wifi_join_poll(launcher_setup_info_t *info) {
    join_state_t join = s_join;
    sugarat_wifi_snapshot_t state;
    snapshot(&state);
    memset(info, 0, sizeof(*info));
    strlcpy(info->network, state.ssid, sizeof(info->network));
    if (join == JOIN_SUCCEEDED && state.completed_attempt != s_setup_after_attempt)
        return state.last_connected.id == SUGARAT_WIFI_EVENT_CONNECTED ? SETUP_CONNECTED : SETUP_CONNECTING;
    if (join == JOIN_FAILED) return SETUP_FAILED;
    return SETUP_CONNECTING;
}
