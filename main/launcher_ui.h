/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 *
 * Launcher screens, all in English:
 * - Wi-Fi setup: the badge lists scanned networks and takes the password (shown in plain text) on a
 *   grouped keypad; "Set up with phone" opens the Sugarat-XXXX hotspot instead. A right swipe returns
 *   one page.
 * - Cover: centered clock with date, Wi-Fi signal and battery (green fill on USB power); touch opens the market, the
 *   "Download code" pill opens the code keypad.
 * - Market: a honeycomb of installed apps and community plays with a storage ring around the edge.
 * - Sheets over the market (play detail, replace apps, settings, code keypad) close with a swipe right.
 * Every function runs on the LVGL thread.
 */
#pragma once
#include <stdbool.h>

/** Show Wi-Fi setup when no network is saved, otherwise the cover. Called once after LVGL, Wi-Fi
 * and the job worker start. */
void launcher_ui_start(void);

/** Close every sheet and the market and show the cover. */
void launcher_ui_home(void);

/** Power-key short press: close the top sheet, then the market.
 * @returns False on the cover and on Wi-Fi setup so the board turns the screen off. */
bool launcher_ui_power_short(void);

/** Serial test input only: leave Wi-Fi setup for the cover without a network.
 * @param arg Unused; matches sdgoods_lvgl_post(). */
void launcher_ui_skip_setup(void *arg);

/** Serial test input only: redraw the whole screen once and log the time it took.
 * @param arg Unused; matches sdgoods_lvgl_post(). */
void launcher_ui_measure(void *arg);

/** Serial test input only: open the settings sheet from the cover or the market.
 * @param arg Unused; matches sdgoods_lvgl_post(). */
void launcher_ui_open_settings(void *arg);
