/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 */
#include "play_icon.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "esp32s3/rom/tjpgd.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "play_icon";
#define DECODE_POOL 4096    /* TJpgDec work area; ChaN's minimum for baseline images is 3100 bytes. */
#define DECODE_MAX  360     /* Largest square RGB888 the JPEG is decoded to before reduction. */
#define SIDE        PLAY_ICON_SOURCE_SIDE

static void *psram(size_t bytes) { return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }

static float coverage(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

static uint16_t pack565(uint32_t r, uint32_t g, uint32_t b) { return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)); }

/* Area-average the source into a `d` px disc with an anti-aliased edge, as LV_IMG_CF_RGB565A8: a plane of
 * d*d lv_color_t followed by a plane of d*d alpha bytes. LVGL blends this format with the alpha plane as its
 * mask in one pass; interleaved TRUE_COLOR_ALPHA is unpacked pixel by pixel on every draw. */
static void render_disc(const uint16_t *src, int d, uint8_t *out) {
    lv_color_t *colors = (lv_color_t *)out;
    uint8_t *alpha = out + d * d * sizeof(lv_color_t);
    uint8_t x0[SIDE], x1[SIDE];
    for (int x = 0; x < d; x++) {
        x0[x] = (uint8_t)(x * SIDE / d);
        int e = (x + 1) * SIDE / d;
        x1[x] = (uint8_t)(e > x0[x] ? e : x0[x] + 1);
    }
    const float radius = d / 2.0f, inner = (radius - 0.5f) * (radius - 0.5f), outer = (radius + 0.5f) * (radius + 0.5f);
    for (int y = 0; y < d; y++) {
        int y0 = y * SIDE / d, y1 = (y + 1) * SIDE / d;
        if (y1 <= y0) y1 = y0 + 1;
        float dy = y + 0.5f - radius;
        for (int x = 0; x < d; x++) {
            int i = y * d + x;
            float dx = x + 0.5f - radius, d2 = dx * dx + dy * dy;
            if (d2 >= outer) { colors[i].full = 0; alpha[i] = 0; continue; }
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int sy = y0; sy < y1; sy++) {
                const uint16_t *row = src + sy * SIDE;
                for (int sx = x0[x]; sx < x1[x]; sx++) {
                    uint16_t c = row[sx];
                    r += c >> 11; g += (c >> 5) & 0x3F; b += c & 0x1F;
                    n++;
                }
            }
            /* 5- and 6-bit channel sums to 8 bits. */
            colors[i] = lv_color_make(r * 255 / (31 * n), g * 255 / (63 * n), b * 255 / (31 * n));
            alpha[i] = d2 <= inner ? 255 : (uint8_t)(coverage(radius - sqrtf(d2) + 0.5f) * 255);
        }
    }
}

static void describe(lv_img_dsc_t *dsc, int d, const uint8_t *data) {
    memset(dsc, 0, sizeof *dsc);
    dsc->header.cf = LV_IMG_CF_RGB565A8;
    dsc->header.w = d;
    dsc->header.h = d;
    dsc->data_size = d * d * LV_IMG_PX_SIZE_ALPHA_BYTE;
    dsc->data = data;
}

/* Render the honeycomb sizes, and the detail cover when `with_cover`, in one PSRAM block. */
static play_icon_t *build(const uint16_t *src, bool with_cover) {
    size_t bytes = with_cover ? PLAY_ICON_COVER * PLAY_ICON_COVER : 0;
    for (int i = 0; i < PLAY_ICON_SIZES; i++) {
        int d = PLAY_ICON_MIN + i * PLAY_ICON_STEP;
        bytes += d * d;
    }
    play_icon_t *icon = psram(sizeof *icon);
    uint8_t *pixels = psram(bytes * LV_IMG_PX_SIZE_ALPHA_BYTE);
    if (!icon || !pixels) { free(icon); free(pixels); return NULL; }
    memset(icon, 0, sizeof *icon);
    uint8_t *at = pixels;
    for (int i = 0; i < PLAY_ICON_SIZES; i++) {
        int d = PLAY_ICON_MIN + i * PLAY_ICON_STEP;
        render_disc(src, d, at);
        describe(&icon->size[i], d, at);
        at += d * d * LV_IMG_PX_SIZE_ALPHA_BYTE;
    }
    if (with_cover) {
        render_disc(src, PLAY_ICON_COVER, at);
        describe(&icon->cover, PLAY_ICON_COVER, at);
    }
    uint32_t r = 0, g = 0, b = 0, n = SIDE * SIDE;
    for (uint32_t i = 0; i < n; i++) { r += src[i] >> 11; g += (src[i] >> 5) & 0x3F; b += src[i] & 0x1F; }
    icon->average = lv_color_make(r * 255 / (31 * n), g * 255 / (63 * n), b * 255 / (31 * n));
    return icon;
}

typedef struct {
    const uint8_t *data;
    size_t len, pos;
    uint8_t *rgb;
    int side, ox, oy;
} decode_t;

static UINT jpeg_input(JDEC *jd, BYTE *buf, UINT n) {
    decode_t *d = jd->device;
    size_t left = d->len - d->pos;
    if (n > left) n = (UINT)left;
    if (buf) memcpy(buf, d->data + d->pos, n);
    d->pos += n;
    return n;
}

/* Copy decoded blocks into the square source, cropping a non-square cover to its centre. */
static UINT jpeg_output(JDEC *jd, void *bitmap, JRECT *rect) {
    decode_t *d = jd->device;
    const uint8_t *rgb = bitmap;
    for (int y = rect->top; y <= rect->bottom; y++)
        for (int x = rect->left; x <= rect->right; x++, rgb += 3) {
            int px = x - d->ox, py = y - d->oy;
            if (px >= 0 && px < d->side && py >= 0 && py < d->side) memcpy(d->rgb + (py * d->side + px) * 3, rgb, 3);
        }
    return 1;
}

/* Area-average a `side` px square RGB888 image into a SIDE px RGB565 source. */
static void reduce(const uint8_t *rgb, int side, uint16_t *out) {
    for (int y = 0; y < SIDE; y++) {
        int y0 = y * side / SIDE, y1 = (y + 1) * side / SIDE;
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < SIDE; x++) {
            int x0 = x * side / SIDE, x1 = (x + 1) * side / SIDE;
            if (x1 <= x0) x1 = x0 + 1;
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int sy = y0; sy < y1; sy++)
                for (int sx = x0; sx < x1; sx++) {
                    const uint8_t *p = rgb + (sy * side + sx) * 3;
                    r += p[0]; g += p[1]; b += p[2]; n++;
                }
            out[y * SIDE + x] = pack565(r / n, g / n, b / n);
        }
    }
}

uint16_t *play_icon_source_from_jpeg(const uint8_t *jpeg, size_t len) {
    if (len < 4 || jpeg[0] != 0xFF || jpeg[1] != 0xD8) return NULL;
    void *pool = psram(DECODE_POOL);
    if (!pool) return NULL;
    decode_t d = { .data = jpeg, .len = len };
    JDEC jd;
    JRESULT result = jd_prepare(&jd, jpeg_input, pool, DECODE_POOL, &d);
    if (result == JDR_OK) {
        /* Smallest ROM scale that still leaves at least SIDE px on the short edge. */
        uint8_t scale = 0;
        while (scale < 3 && ((jd.width < jd.height ? jd.width : jd.height) >> (scale + 1)) >= SIDE) scale++;
        int w = jd.width >> scale, h = jd.height >> scale;
        d.side = w < h ? w : h;
        if (d.side > DECODE_MAX) d.side = DECODE_MAX;
        d.ox = (w - d.side) / 2;
        d.oy = (h - d.side) / 2;
        d.rgb = psram(d.side * d.side * 3);
        result = d.rgb ? jd_decomp(&jd, jpeg_output, scale) : JDR_MEM1;
    }
    free(pool);
    uint16_t *source = result == JDR_OK ? psram(PLAY_ICON_SOURCE_BYTES) : NULL;
    if (source) reduce(d.rgb, d.side, source);
    else ESP_LOGW(TAG, "cover is not a readable baseline JPEG (TJpgDec %d)", result);
    free(d.rgb);
    return source;
}

play_icon_t *play_icon_from_source(const uint16_t *source) { return build(source, false); }

lv_img_dsc_t *play_icon_cover_from_source(const uint16_t *source) {
    size_t bytes = PLAY_ICON_COVER * PLAY_ICON_COVER * LV_IMG_PX_SIZE_ALPHA_BYTE;
    lv_img_dsc_t *cover = psram(sizeof *cover + bytes);
    if (cover) {
        uint8_t *pixels = (uint8_t *)(cover + 1);
        render_disc(source, PLAY_ICON_COVER, pixels);
        describe(cover, PLAY_ICON_COVER, pixels);
    }
    return cover;
}

void play_icon_cover_free(lv_img_dsc_t *cover) {
    if (!cover) return;
    lv_img_cache_invalidate_src(cover);
    free(cover);
}

void play_icon_free(play_icon_t *icon) {
    if (!icon) return;
    for (int i = 0; i < PLAY_ICON_SIZES; i++) lv_img_cache_invalidate_src(&icon->size[i]);
    lv_img_cache_invalidate_src(&icon->cover);
    free((void *)icon->size[0].data);
    free(icon);
}

play_icon_t *play_icon_monogram(const char *text, const lv_font_t *font, lv_color_t background, lv_color_t foreground) {
    lv_color_t *canvas_buf = psram(LV_CANVAS_BUF_SIZE_TRUE_COLOR(SIDE, SIDE));
    uint16_t *source = psram(PLAY_ICON_SOURCE_BYTES);
    play_icon_t *icon = NULL;
    if (canvas_buf && source) {
        lv_obj_t *canvas = lv_canvas_create(lv_layer_sys());
        lv_obj_add_flag(canvas, LV_OBJ_FLAG_HIDDEN);
        lv_canvas_set_buffer(canvas, canvas_buf, SIDE, SIDE, LV_IMG_CF_TRUE_COLOR);
        lv_canvas_fill_bg(canvas, background, LV_OPA_COVER);
        lv_draw_label_dsc_t label;
        lv_draw_label_dsc_init(&label);
        label.font = font;
        label.color = foreground;
        label.align = LV_TEXT_ALIGN_CENTER;
        lv_coord_t h = lv_font_get_line_height(font);
        lv_canvas_draw_text(canvas, 0, (SIDE - h) / 2, SIDE, &label, text);
        for (int i = 0; i < SIDE * SIDE; i++) {
            lv_color32_t c = { .full = lv_color_to32(canvas_buf[i]) };
            source[i] = pack565(c.ch.red, c.ch.green, c.ch.blue);
        }
        lv_obj_del(canvas);
        icon = build(source, true);
    }
    free(canvas_buf);
    free(source);
    return icon;
}

const lv_img_dsc_t *play_icon_pick(const play_icon_t *icon, int diameter) {
    int i = (diameter - PLAY_ICON_MIN + PLAY_ICON_STEP / 2) / PLAY_ICON_STEP;
    if (i < 0) i = 0;
    if (i >= PLAY_ICON_SIZES) i = PLAY_ICON_SIZES - 1;
    return &icon->size[i];
}
