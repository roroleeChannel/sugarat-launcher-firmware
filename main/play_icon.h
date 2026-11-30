/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 *
 * Round app icons for the launcher market. Each icon is pre-rendered once into PSRAM at every
 * diameter the honeycomb uses (28 to 84 px in 4 px steps) as anti-aliased circles with alpha, so the
 * grid never scales images while it animates (about 151 KiB per icon). The 112 px detail cover is
 * rendered separately, only while a detail sheet shows it; lettered icons carry one built in.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lvgl.h"

#define PLAY_ICON_MIN    28
#define PLAY_ICON_MAX    84
#define PLAY_ICON_STEP   4
#define PLAY_ICON_SIZES  ((PLAY_ICON_MAX - PLAY_ICON_MIN) / PLAY_ICON_STEP + 1)
#define PLAY_ICON_COVER  112
#define PLAY_ICON_SOURCE_SIDE  PLAY_ICON_COVER   /**< Every size is averaged from a square of this side. */
#define PLAY_ICON_SOURCE_BYTES (PLAY_ICON_SOURCE_SIDE * PLAY_ICON_SOURCE_SIDE * 2)

typedef struct {
    lv_img_dsc_t size[PLAY_ICON_SIZES];  /**< size[i] is PLAY_ICON_MIN + i * PLAY_ICON_STEP px across. */
    lv_img_dsc_t cover;                  /**< PLAY_ICON_COVER px for lettered icons; `data` is NULL for covers. */
    lv_color_t average;                  /**< Mean color, used to fill the screen when the play launches. */
} play_icon_t;

/** Decode a baseline JPEG cover, cropped to its center square, into a PLAY_ICON_SOURCE_SIDE px
 * RGB565 source (any task). The source is what the cover cache stores.
 * @returns The PSRAM source of PLAY_ICON_SOURCE_BYTES, freed by the caller, or NULL when the data
 *          is not a baseline JPEG or memory is short. */
uint16_t *play_icon_source_from_jpeg(const uint8_t *jpeg, size_t len);

/** Render the honeycomb sizes from a source (any task).
 * @returns The new icon, or NULL when memory is short. */
play_icon_t *play_icon_from_source(const uint16_t *source);

/** Render one PLAY_ICON_COVER px disc from a source (any task).
 * @returns The image, freed with play_icon_cover_free(), or NULL. */
lv_img_dsc_t *play_icon_cover_from_source(const uint16_t *source);

/** Free a detail cover once no image object shows it (LVGL thread). */
void play_icon_cover_free(lv_img_dsc_t *cover);

/** Free an icon from play_icon_from_source() once no image object shows it (LVGL thread). */
void play_icon_free(play_icon_t *icon);

/** Draw a lettered icon: `text` centred in `font` on a `background` disc (LVGL thread only).
 * @returns The new icon, or NULL when memory is short. */
play_icon_t *play_icon_monogram(const char *text, const lv_font_t *font, lv_color_t background, lv_color_t foreground);

/** @returns The pre-rendered image closest to `diameter` px. */
const lv_img_dsc_t *play_icon_pick(const play_icon_t *icon, int diameter);
