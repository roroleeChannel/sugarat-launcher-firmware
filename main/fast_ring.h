/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 *
 * Screen-edge ring drawn straight into the LVGL draw buffer: a full track plus one indicator arc
 * with rounded ends. It touches only the ring's own pixels (lv_arc in LVGL 8 mask-tests its whole
 * bounding box, about 120k pixels for a screen-sized ring) and invalidates only the part of the
 * ring an angle change affects, so it can animate every frame.
 * Angles are degrees clockwise from 12 o'clock; start == end draws no indicator, 0..360 a full one,
 * and end < start wraps through 12 o'clock. Every function runs on the LVGL thread.
 */
#pragma once
#include <stdint.h>
#include "lvgl.h"

/** Create a ring centered in `parent`.
 * @param diameter Outer diameter in px.
 * @param width Ring thickness in px.
 * @returns The ring object; it is not clickable. */
lv_obj_t *fast_ring_create(lv_obj_t *parent, lv_coord_t diameter, lv_coord_t width);

/** Set the track color and opacity (LV_OPA_TRANSP hides it) and the indicator color. */
void fast_ring_colors(lv_obj_t *ring, lv_color_t track, lv_opa_t track_opa, lv_color_t indicator);

/** Set only the track opacity. */
void fast_ring_track_opa(lv_obj_t *ring, lv_opa_t opa);

/** Set the indicator arc. */
void fast_ring_angles(lv_obj_t *ring, uint16_t start, uint16_t end);

/** @returns The indicator end angle. */
uint16_t fast_ring_end(lv_obj_t *ring);
