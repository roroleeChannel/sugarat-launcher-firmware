/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 *
 * Launcher self-update. The running factory launcher downloads a newer launcher into a staged pool
 * slot and boots it (launcher_job_update()); the staged image then copies itself into factory,
 * verifies the copy, selects factory and restarts, and the factory launcher releases the staged slot
 * (app_store_init()). otadata keeps selecting the staged slot until factory holds a verified copy, so
 * a power cut during the copy repeats it on the next boot.
 *
 * Progress is shown in permille on one scale across both images: the download fills
 * 0..UPDATE_DOWNLOADED, verification and boot selection end at UPDATE_STAGED, and the copy fills
 * UPDATE_STAGED..UPDATE_DONE.
 */
#pragma once
#include "lvgl.h"

#define UPDATE_DOWNLOADED 700    /**< Permille when the download finished. */
#define UPDATE_STAGED     750    /**< Permille when the staged image verified and is selected for boot. */
#define UPDATE_DONE       1000

/** The full-screen update page: edge ring, percentage, stage and detail lines. */
typedef struct {
    lv_obj_t *root, *ring, *digits, *percent, *caption, *stage, *detail, *check;
} update_view_t;

/** Create the page as a full-screen child of `parent` (LVGL thread). */
void update_view_create(update_view_t *view, lv_obj_t *parent);

/** Show progress `permille` with a stage line ("Downloading 1.1.0") and an optional detail line. */
void update_view_progress(update_view_t *view, int permille, const char *stage, const char *detail);

/** Show the finished state: a full green ring, a check mark, "Updated to `version`" and "Restarting...". */
void update_view_done(update_view_t *view, const char *version);

/** Show a stopped update: `title`, a red `reason` line and a `next` line. */
void update_view_failed(update_view_t *view, const char *title, const char *reason, const char *next);

/** When this image runs from a staged slot, copy it into factory with the update page on screen and
 * restart; otherwise return at once. Call after the display and LVGL are initialized and before Wi-Fi,
 * touch and the job worker start. Never returns when staged. */
void launcher_update_finish_if_staged(void);
