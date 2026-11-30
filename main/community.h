/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 *
 * Sugarat play community client for the public firmware center (CONFIG_LAUNCHER_COMMUNITY_URL),
 * filtered the way the desktop app filters it: products of the CONFIG_LAUNCHER_HARDWARE_NAME
 * hardware for CONFIG_LAUNCHER_CHIP, without the launcher product, whose latest firmware is an
 * application (ota) image. The catalog is the product list, read in pages of COMMUNITY_PAGE_SIZE; size
 * and SHA-256 come from a per-play request made only when that play is about to be shown in detail or
 * installed. Requests are anonymous HTTPS. Run them on the launcher worker.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

#define COMMUNITY_MAX_PLAYS 256
#define COMMUNITY_PAGE_SIZE 32

typedef enum {
    COMMUNITY_OK = 0,
    COMMUNITY_NOT_FOUND,   /**< The hardware or play has no public application firmware. */
    COMMUNITY_CHANGED,     /**< The published firmware changed since its details were read. */
    COMMUNITY_OFFLINE,     /**< Connection, TLS, DNS or timeout failure. */
    COMMUNITY_SERVER,      /**< Unexpected HTTP status or an error response. */
    COMMUNITY_FORMAT,      /**< Response missing fields, or the file is not what was announced. */
    COMMUNITY_CANCELLED,
    COMMUNITY_SINK,        /**< The data sink refused a chunk; the sink holds the reason. */
    COMMUNITY_UNSUPPORTED, /**< The firmware exists but is not an app for this badge (other chip or a full image). */
} community_status_t;

/** A public play. `firmware_id` comes from the product list; the fields after it are zero until
 * community_detail() succeeds. */
typedef struct {
    uint32_t product_id;     /**< Play identity, recorded with installed apps. */
    char name[64];
    char category[24];
    char version[33];        /**< Latest published version from the product list. */
    uint32_t downloads;
    char icon_url[200];      /**< Absolute cover URL, or empty. */
    uint8_t icon_sha256[32];  /**< Digest of the selected image, when published. */
    bool icon_versioned;
    uint32_t firmware_id;
    uint32_t size;
    uint8_t sha256[32];
    char project[33];        /**< esp_app_desc_t.project_name announced with the firmware, may be empty. */
    char code[7];            /**< Download code the play was found by; empty for catalog plays. */
} community_play_t;

/** Receives consecutive firmware bytes; return false to stop the download. */
typedef bool (*community_sink_t)(const uint8_t *data, size_t len, void *context);

/** List the public plays, most downloaded first, one request per page.
 * @param count Receives the number of plays written to `out`.
 * @param cancel Checked between requests; a set flag returns COMMUNITY_CANCELLED.
 * @param preview Optional callback for the first non-empty page of compatible plays. */
community_status_t community_list(community_play_t *out, int cap, int *count, const atomic_bool *cancel,
                                  void (*preview)(const community_play_t *, int));

typedef struct {
    int64_t link_us, first_byte_us, read_us;
    unsigned attempts;
    uint32_t repeated_bytes;
} community_download_timing_t;

/** Fill the firmware fields of `play` from its newest public application firmware.
 * @param cancel Optional flag that stops a pending request with COMMUNITY_CANCELLED. */
community_status_t community_detail(community_play_t *play, const atomic_bool *cancel);

/** @returns True for exactly six decimal digits. */
bool community_code_valid(const char *code);

/** Resolve a download code to its play with full details. The firmware center counts this as a download,
 * so the signed link is kept for community_download() of the same play within 45 minutes.
 * @returns COMMUNITY_NOT_FOUND for an unknown or unpublished code, COMMUNITY_UNSUPPORTED for firmware
 *          that is not an app for this badge. */
community_status_t community_lookup_code(const char *code, community_play_t *play);

/** Request a download URL for `play->firmware_id` and stream exactly `play->size` bytes into `sink`.
 * The URL must announce the same size and SHA-256 as the details. Interrupted transfers resume with
 * HTTP Range up to three times. Virtual-hosted S3 downloads use CloudFront, with an original-host
 * retry if CloudFront returns HTTP 403 or 404 before any bytes reach the sink.
 * @param received Updated as bytes are delivered; readable from other tasks for progress.
 * @param cancel Polled between chunks.
 * @param timing Receives link, first byte and subsequent read times, excluding sink time. */
community_status_t community_download(const community_play_t *play, community_sink_t sink, void *context,
                                      const atomic_bool *cancel, volatile uint32_t *received,
                                      community_download_timing_t *timing);

/** Start the boot's optional CDN connection while the uncached catalog loads. Called by the network worker. */
void community_preconnect_cover(void);

/** Close the offer and adopt a completed CDN connection if the catalog has covers.
 * @param has_covers True when a successful catalog includes at least one cover URL. */
void community_finish_cover_preconnect(bool has_covers);

/** Download a cover of at most 256 KiB into a PSRAM buffer that the caller frees.
 * @param url Published HTTPS cover URL. Virtual-hosted S3 covers use CloudFront for transport only.
 * @param cancel A set flag prevents starting or retrying a transfer. A successful response is kept. */
community_status_t community_fetch_cover(const char *url, uint8_t **data, size_t *len, const atomic_bool *cancel);
