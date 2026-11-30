/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 */
#include "fast_ring.h"
#include <math.h>
#include <stdlib.h>
#include "esp_heap_caps.h"

#define DEG (3.14159265f / 180.0f)

/* One anti-aliased ring pixel: x offset in the object, angle in tenths of a degree, coverage. */
typedef struct __attribute__((packed)) {
    uint16_t x, angle;
    uint8_t cover;
} px_t;

/* Pixels of a ring size, computed once and shared by every ring of that size; never freed. */
typedef struct geometry {
    struct geometry *next;
    lv_coord_t diameter, width, side;
    float mid, cap;
    uint32_t *rows;      /* rows[y] .. rows[y + 1] index `px` for object row y */
    px_t *px;
} geometry_t;

typedef struct {
    const geometry_t *g;
    lv_color_t track, indicator;
    lv_opa_t track_opa;
    uint16_t start, end;
} ring_t;

static geometry_t *s_geometries;

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

static const geometry_t *geometry(lv_coord_t diameter, lv_coord_t width) {
    for (geometry_t *g = s_geometries; g; g = g->next)
        if (g->diameter == diameter && g->width == width) return g;
    geometry_t *g = calloc(1, sizeof *g);
    if (!g) abort();
    lv_coord_t side = diameter + 2;
    float c = side / 2.0f, outer = diameter / 2.0f, inner = outer - width;
    size_t cap = (size_t)(6.2832f * (outer + 1) * (width + 2)) + side * 4;
    g->rows = heap_caps_malloc((side + 1) * sizeof *g->rows, MALLOC_CAP_SPIRAM);
    g->px = heap_caps_malloc(cap * sizeof *g->px, MALLOC_CAP_SPIRAM);
    if (!g->rows || !g->px) abort();
    size_t n = 0;
    for (lv_coord_t y = 0; y < side; y++) {
        g->rows[y] = n;
        for (lv_coord_t x = 0; x < side && n < cap; x++) {
            float dx = x + 0.5f - c, dy = y + 0.5f - c, d = sqrtf(dx * dx + dy * dy);
            float cover = clamp01(outer + 0.5f - d) * clamp01(d - inner + 0.5f);
            if (cover <= 0) continue;
            float a = atan2f(dx, -dy) / DEG;
            if (a < 0) a += 360;
            g->px[n++] = (px_t){ (uint16_t)x, (uint16_t)(a * 10), (uint8_t)(cover * 255) };
        }
    }
    g->rows[side] = n;
    g->diameter = diameter;
    g->width = width;
    g->side = side;
    g->mid = outer - width / 2.0f;
    g->cap = width / 2.0f;
    g->next = s_geometries;
    s_geometries = g;
    return g;
}

static ring_t *ring_of(lv_obj_t *obj) { return lv_obj_get_user_data(obj); }

static bool full(const ring_t *r) { return r->start == 0 && r->end >= 360; }

static void draw(lv_event_t *e) {
    lv_obj_t *obj = lv_event_get_target(e);
    const ring_t *r = ring_of(obj);
    const geometry_t *g = r->g;
    bool has_arc = r->start != r->end, partial = has_arc && !full(r);
    if (!r->track_opa && !has_arc) return;
    lv_draw_ctx_t *ctx = lv_event_get_draw_ctx(e);
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    const lv_area_t *clip = ctx->clip_area;
    lv_coord_t stride = lv_area_get_width(ctx->buf_area);
    lv_color_t *buf = ctx->buf;
    uint16_t s10 = r->start * 10, e10 = (r->end % 360) * 10;
    bool wraps = s10 > e10;
    /* Rounded ends: centers relative to the object, and how far in angle a cap reaches. */
    float c = g->side / 2.0f;
    float sx = c + g->mid * sinf(r->start * DEG), sy = c - g->mid * cosf(r->start * DEG);
    float ex = c + g->mid * sinf((r->end % 360) * DEG), ey = c - g->mid * cosf((r->end % 360) * DEG);
    uint16_t reach = (uint16_t)((g->cap + 1.5f) / g->mid / DEG * 10) + 1;
    lv_color_t track = r->track, indicator = r->indicator;
    lv_opa_t track_opa = r->track_opa;

    lv_coord_t y1 = LV_MAX(clip->y1, coords.y1), y2 = LV_MIN(clip->y2, coords.y1 + g->side - 1);
    lv_coord_t x1 = clip->x1 - coords.x1, x2 = clip->x2 - coords.x1;
    for (lv_coord_t y = y1; y <= y2; y++) {
        lv_coord_t ry = y - coords.y1;
        lv_color_t *row = buf + (y - ctx->buf_area->y1) * stride + (coords.x1 - ctx->buf_area->x1);
        for (uint32_t i = g->rows[ry], end = g->rows[ry + 1]; i < end; i++) {
            const px_t *p = &g->px[i];
            if (p->x < x1) continue;
            if (p->x > x2) break;
            lv_color_t *dst = &row[p->x];
            if (track_opa) *dst = lv_color_mix(track, *dst, (lv_opa_t)((p->cover * track_opa) >> 8));
            if (!has_arc) continue;
            uint8_t ind = p->cover;
            if (partial && !(wraps ? p->angle >= s10 || p->angle <= e10 : p->angle >= s10 && p->angle <= e10)) {
                /* Outside the arc: only pixels near an end can belong to its rounded cap. */
                int ds = abs((int)p->angle - s10), de = abs((int)p->angle - e10);
                if (ds > 1800) ds = 3600 - ds;
                if (de > 1800) de = 3600 - de;
                if (ds > reach && de > reach) continue;
                float px = p->x + 0.5f, py = ry + 0.5f;
                float d = ds < de ? hypotf(px - sx, py - sy) : hypotf(px - ex, py - ey);
                ind = (uint8_t)(clamp01(g->cap + 0.5f - d) * p->cover);
                if (!ind) continue;
            }
            *dst = lv_color_mix(indicator, *dst, ind);
        }
    }
}

static void on_delete(lv_event_t *e) { free(ring_of(lv_event_get_target(e))); }

lv_obj_t *fast_ring_create(lv_obj_t *parent, lv_coord_t diameter, lv_coord_t width) {
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(obj, diameter + 2, diameter + 2);
    lv_obj_center(obj);
    ring_t *r = calloc(1, sizeof *r);
    if (!r) abort();
    r->g = geometry(diameter, width);
    r->track = r->indicator = lv_color_white();
    r->track_opa = LV_OPA_COVER;
    lv_obj_set_user_data(obj, r);
    lv_obj_add_event_cb(obj, draw, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_add_event_cb(obj, on_delete, LV_EVENT_DELETE, NULL);
    return obj;
}

void fast_ring_colors(lv_obj_t *obj, lv_color_t track, lv_opa_t track_opa, lv_color_t indicator) {
    ring_t *r = ring_of(obj);
    if (r->track.full == track.full && r->track_opa == track_opa && r->indicator.full == indicator.full) return;
    r->track = track;
    r->track_opa = track_opa;
    r->indicator = indicator;
    lv_obj_invalidate(obj);
}

void fast_ring_track_opa(lv_obj_t *obj, lv_opa_t opa) {
    ring_t *r = ring_of(obj);
    if (r->track_opa == opa) return;
    r->track_opa = opa;
    lv_obj_invalidate(obj);
}

/* Invalidate the ring between angles `from` and `to` along the shorter way, plus the end caps. */
static void invalidate_sector(lv_obj_t *obj, const ring_t *r, float from, float to) {
    float span = fmodf(to - from + 720.0f, 360.0f);
    if (span > 180) { float t = from; from = to; to = t; span = 360 - span; }
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    float c = r->g->side / 2.0f, cx = coords.x1 + c, cy = coords.y1 + c, outer = r->g->diameter / 2.0f + 1;
    float inner = outer - r->g->width - 2, minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
    int steps = (int)(span / 6) + 1;
    for (int i = 0; i <= steps; i++) {
        float a = (from + span * i / steps) * DEG, s = sinf(a), k = cosf(a);
        float pts[2][2] = { { cx + outer * s, cy - outer * k }, { cx + inner * s, cy - inner * k } };
        for (int j = 0; j < 2; j++) {
            if (pts[j][0] < minx) minx = pts[j][0];
            if (pts[j][0] > maxx) maxx = pts[j][0];
            if (pts[j][1] < miny) miny = pts[j][1];
            if (pts[j][1] > maxy) maxy = pts[j][1];
        }
    }
    lv_coord_t pad = r->g->width + 3;
    lv_area_t area = { (lv_coord_t)minx - pad, (lv_coord_t)miny - pad, (lv_coord_t)maxx + pad, (lv_coord_t)maxy + pad };
    lv_obj_invalidate_area(obj, &area);
}

void fast_ring_angles(lv_obj_t *obj, uint16_t start, uint16_t end) {
    ring_t *r = ring_of(obj);
    if (start >= 360) start %= 360;
    if (end > 360) end %= 360;
    if (r->start == start && r->end == end) return;
    bool was_empty = r->start == r->end, now_empty = start == end;
    uint16_t old_start = r->start, old_end = r->end;
    r->start = start;
    r->end = end;
    /* Appearing, vanishing or jumping arcs change too much to track piecewise. */
    if (was_empty || now_empty || abs((int)old_end - (int)end) > 170 || abs((int)old_start - (int)start) > 170) {
        lv_obj_invalidate(obj);
        return;
    }
    if (old_start != start) invalidate_sector(obj, r, old_start, start);
    if (old_end != end) invalidate_sector(obj, r, old_end % 360, end % 360);
}

uint16_t fast_ring_end(lv_obj_t *obj) { return ring_of(obj)->end; }
