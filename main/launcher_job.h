/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 *
 * The single worker that owns every slow or flash-mutating launcher operation: loading the app
 * store, refreshing the community catalog, reading one play's firmware details, resolving a download
 * code, installing a play (after removing the apps it replaces), uninstalling, and loading icons.
 * One job runs at a time. A user request during a catalog refresh or update check asks it to yield
 * and returns false; the caller retries shortly. The LVGL thread starts jobs and polls
 * launcher_job_status() and launcher_catalog_revision().
 *
 * Between jobs the worker loads the icons the UI asks for with launcher_icons_want(): first from an
 * installed app's reserve or the cover cache in flash, then from the network. Downloaded covers and
 * each listed catalog are written to the cover cache only while the UI reports no activity, because
 * flash erases stall the screen. The last catalog is read from the cache at boot.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "app_store.h"
#include "community.h"
#include "play_icon.h"

#define LAUNCHER_ICON_BUDGET 24   /**< Decoded icons kept after launcher_icon_trim(). */
#define LAUNCHER_ICON_CAP    36   /**< Decoded icons held at most between trims. */
#define LAUNCHER_WANT_MAX    48

typedef enum { JOB_NONE, JOB_REFRESH, JOB_DETAIL, JOB_LOOKUP, JOB_INSTALL, JOB_UNINSTALL, JOB_UPDATE_CHECK, JOB_UPDATE } launcher_job_kind_t;
typedef enum { JOB_RUNNING, JOB_SUCCEEDED, JOB_FAILED } launcher_job_phase_t;
typedef enum { JOB_STEP_PREPARE, JOB_STEP_REMOVE, JOB_STEP_DOWNLOAD, JOB_STEP_VERIFY } launcher_job_step_t;

typedef struct {
    launcher_job_kind_t kind;          /**< Most recent job; JOB_NONE before the first. */
    launcher_job_phase_t phase;
    launcher_job_step_t step;          /**< Install progress stage. */
    uint32_t sequence;                 /**< Increments when a job starts. */
    community_status_t network;        /**< Network outcome of refresh/install. */
    app_problem_t problem;             /**< Storage outcome of install/uninstall. */
    community_play_t play;             /**< The play being installed, the play a code resolved to, or the newest launcher. */
    bool update_newer;                 /**< Update check: `play` is a launcher build newer than this one. */
    bool update_fits;                  /**< Update check: a staging slot for `play` fits without removing apps. */
    uint32_t received, total;          /**< Install download progress in bytes. */
    app_info_t installed;              /**< Installed app after a successful install. */
} launcher_job_status_t;

/** One catalog play. `detailed` is set once its details were read; the play is installable only when
 * `play.firmware_id` is then non-zero (the firmware center publishes no usable firmware otherwise). */
typedef struct {
    community_play_t play;
    bool detailed;
} launcher_entry_t;

/** Start the worker; it loads the app store first. */
void launcher_job_start(void);

/** Reload the community catalog, one request per page, and store it in the cover cache. Details
 * read for an unchanged version are kept; cached covers no listed play uses are removed.
 * @returns False while another job runs. */
bool launcher_job_refresh(void);

/** Read the firmware size and SHA-256 of catalog play `product_id`; the entry becomes `detailed`.
 * @returns False while another job runs. */
bool launcher_job_detail(uint32_t product_id);

/** Resolve a six-digit download code; on success status.play holds the play without waiting for its icon.
 * @returns False while another job runs. */
bool launcher_job_lookup(const char *code);

/** Remove the apps in `release` (keeping their data), then download and install `play`.
 * @param release Installed slot numbers, copied before returning; `count` at most APP_STORE_MAX.
 * @returns False while another job runs or when `play` has no details. */
bool launcher_job_install(const community_play_t *play, const int *release, int count);

/** Uninstall the apps in `slots` with their data, in order; the first failure stops the rest. While it runs,
 * status.received counts the removed apps and status.total holds `count`.
 * @param slots Installed slot numbers, copied before returning; `count` 1..APP_STORE_MAX.
 * @returns False while another job runs or when `count` is out of range. */
bool launcher_job_uninstall(const int *slots, int count);

/** Read the newest published launcher (CONFIG_LAUNCHER_UPDATE_PRODUCT_ID) with its size and SHA-256.
 * COMMUNITY_NOT_FOUND means no launcher is published.
 * @returns False while another job runs. */
bool launcher_job_update_check(void);

/** Ask the running version check to stop. Does not cancel an install or a launcher update. */
void launcher_job_yield_update_check(void);

/** Remove the apps in `release` (keeping their data), download launcher `play` into a staging slot,
 * verify it and select it for the next boot. After success the caller restarts the badge; the staged
 * launcher then copies itself into factory (launcher_update.h).
 * @returns False while another job runs or when `play` has no details. */
bool launcher_job_update(const community_play_t *play, const int *release, int count);

/** @returns `version` ("MAJOR.MINOR.PATCH", optional suffix) as MAJOR*10000 + MINOR*100 + PATCH, the
 *          firmware center's version_code, or 0 when it does not parse. */
uint32_t launcher_version_code(const char *version);

/** Copy the current status. */
void launcher_job_status(launcher_job_status_t *out);

/** Copy the final status of job `sequence` once it has finished. The last few finished jobs are kept,
 * so a job started right afterwards does not hide the outcome.
 * @returns False while that job runs or when it is too old to be kept. */
bool launcher_job_result(uint32_t sequence, launcher_job_status_t *out);

/** @returns True while a job runs. */
bool launcher_job_busy(void);

/** @returns A counter that changes whenever the catalog or the installed apps change. */
uint32_t launcher_catalog_revision(void);

/** Copy the catalog.
 * @param status Receives the outcome of the last catalog load; COMMUNITY_OFFLINE before the first.
 * @returns Number of entries written to `out`. */
int launcher_catalog_copy(launcher_entry_t *out, int cap, community_status_t *status);

/** @returns False after a refresh that a user request stopped, until the next refresh finishes. */
bool launcher_catalog_complete(void);

/** @returns True while the icon of `product_id` may still arrive: it is not decoded and its last
 * download or decode did not fail. Safe on any task. */
bool launcher_icon_pending(uint32_t product_id);

/** @returns The decoded icon of a catalog play or an installed app, or NULL. The pointer stays valid
 * until launcher_icon_trim() frees it. Safe on any task. */
const play_icon_t *launcher_icon_find(uint32_t product_id);

/** @returns A counter that changes when icons are decoded, fail, or their catalog identities change. */
uint32_t launcher_icon_revision(void);

/** Name the icons the UI needs, most urgent first. The first `decode` are decoded; the rest are only
 * downloaded into the cover cache so they decode quickly later. Replaces the previous list. */
void launcher_icons_want(const uint32_t *ids, int count, int decode);

/** Release stale icons already detached by LVGL at `observed_revision` and trim excess off-screen icons.
 * `keep` protects the currently referenced non-stale icons and the nearest icons.
 * @returns Number of icons freed. */
int launcher_icon_trim(const uint32_t *keep, int count, uint32_t observed_revision);

/** Render the 112 px detail cover of `product_id` from a cover already on the badge (LVGL thread;
 * takes tens of milliseconds).
 * @returns The cover, freed with play_icon_cover_free(), or NULL when no cover is on the badge. */
lv_img_dsc_t *launcher_cover_build(uint32_t product_id);

/** Write covers still waiting for the cover cache, for at most about `budget_ms`, before a restart
 * (LVGL thread; the screen may stall meanwhile). */
void launcher_job_persist(int budget_ms);

/** Report UI activity (touch, animation, loading shimmer); flash writes wait until it has been quiet
 * for a moment. */
void launcher_job_ui_busy(void);

/** Report screen motion (touch, market or sheet movement); icon decoding waits until it stops,
 * for at most a few seconds. */
void launcher_job_ui_motion(void);
