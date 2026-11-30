/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 *
 * Launcher Wi-Fi, owned for the whole firmware lifetime through the kit's sugarat_wifi component.
 * Credentials live in NVS namespace "sugarat_wifi" of the shared NVS partition, so a network joined
 * here is reused by every app built with the same component (see sugarat_wifi_shared_get()).
 * Phone setup uses the Sugarat-XXXX hotspot and its browser portal.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    SETUP_WAITING,     /**< Starting the hotspot or waiting for a phone to join. */
    SETUP_PHONE,       /**< A phone joined the hotspot; the setup page is open on it. */
    SETUP_HOTSPOT_FAILED,
    SETUP_CONNECTING,  /**< Joining the network the phone chose. */
    SETUP_CONNECTED,   /**< Joined and saved; the hotspot is closed. */
    SETUP_FAILED,      /**< The last join failed (wrong password or network out of reach). */
} launcher_setup_t;

typedef struct {
    char hotspot[33], network[33];
} launcher_setup_info_t;

typedef enum {
    LINK_NONE,      /**< No network saved. */
    LINK_JOINING,   /**< Joining or rejoining the saved network. */
    LINK_ONLINE,    /**< Connected with an IP address. */
    LINK_FAILED,    /**< The saved network could not be joined; the Wi-Fi owner stopped retrying. */
} launcher_link_t;

/** Create the Wi-Fi owner and reconnect to saved credentials. NVS must be initialized. */
esp_err_t launcher_wifi_start(void);

/** @returns True when credentials are saved (the badge reconnects by itself). */
bool launcher_wifi_saved(void);

/** @returns The station link state for the cover's status row. While it is LINK_FAILED, each call after a minute
 * without a join asks the worker to rejoin the saved network. */
launcher_link_t launcher_wifi_link(void);

/** @returns True when the station has an IP address. */
bool launcher_wifi_connected(void);

/** @returns Signal strength in dBm while connected, otherwise 0. */
int launcher_wifi_rssi(void);

/** Copy the connected network name, or an empty string. */
void launcher_wifi_ssid(char *out, size_t cap);

/** Why the last join failed, from the station's disconnect reason. */
typedef enum {
    JOIN_FAILED_OTHER,     /**< Timeout or a reason that names neither the password nor the network. */
    JOIN_FAILED_PASSWORD,  /**< The access point rejected the password. */
    JOIN_FAILED_NOT_FOUND, /**< No access point with that name answered. */
} launcher_join_failure_t;

/** Cause of the last failed join; meaningful while setup reports SETUP_FAILED. */
launcher_join_failure_t launcher_wifi_failure(void);

/** Request the setup hotspot once any in-progress join finishes. */
void launcher_wifi_setup_begin(void);

/** Advance pending setup requests and copy display data. Call periodically from the UI.
 * @param info Receives the hotspot and network names when available.
 * @returns The current setup state. */
launcher_setup_t launcher_wifi_setup_poll(launcher_setup_info_t *info);

/** End setup without a new network: close the hotspot and rejoin the saved network. A busy Wi-Fi worker
 * delays both until a later launcher_wifi_link() call. */
void launcher_wifi_setup_cancel(void);

/** Close the phone setup hotspot and stay in device setup; the saved network is not rejoined.
 * @returns False while the Wi-Fi worker is busy; call again later. */
bool launcher_wifi_phone_close(void);

#define LAUNCHER_NETWORKS 16

/** One network from the last scan, as listed by on-device setup. */
typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secured;
    bool supported;  /**< False for enterprise and other networks the badge cannot join. */
    bool saved;      /**< The network the badge already keeps credentials for. */
} launcher_network_t;

/** Queue a scan for on-device setup.
 * @returns False while the Wi-Fi worker is busy (for example joining); call again later. */
bool launcher_wifi_scan(void);

/** Report the scan generation and whether a scan runs, without copying the networks.
 * @param generation Receives the scan generation; it changes when a scan finishes.
 * @returns True while a scan runs. */
bool launcher_wifi_scan_state(uint32_t *generation);

/** Copy the last scan, saved network first, then by signal strength.
 * @param out Receives up to LAUNCHER_NETWORKS networks.
 * @param generation Receives the scan generation of the copied networks.
 * @param scanning Receives true while a scan runs.
 * @returns The number of networks copied. */
int launcher_wifi_networks(launcher_network_t *out, uint32_t *generation, bool *scanning);

/** Join the selected SSID using its current scan id and unchanged security mode.
 * Credentials are saved only after the badge gets an address.
 * @param network Network chosen from launcher_wifi_networks(); scans may refresh before submission.
 * @param password Empty for an open network, else 8..63 characters.
 * @returns ESP_ERR_INVALID_STATE while scanning, busy, or a scan changes during submission (retry),
 *          ESP_ERR_INVALID_ARG if the network is absent, unsupported, has changed security mode,
 *          or the password has the wrong length. */
esp_err_t launcher_wifi_join(const launcher_network_t *network, const char *password);

/** Progress of the last launcher_wifi_join().
 * @param info Receives the network name.
 * @returns SETUP_CONNECTING, SETUP_CONNECTED or SETUP_FAILED. */
launcher_setup_t launcher_wifi_join_poll(launcher_setup_info_t *info);
