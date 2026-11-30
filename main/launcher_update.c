/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 */
#include "launcher_update.h"
#include <stdio.h>
#include <string.h>
#include "arc_titles.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "fast_ring.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "launcher_job.h"
#include "sdgoods_board.h"

static const char *TAG = "update";

/* The launcher palette (launcher_ui.c). */
#define SIZE         360
#define CX           180
#define C_BG         0x121110
#define C_CARD       0x2B2925
#define C_FAINT      0x6B645C
#define C_MUTED      0xAAA49B
#define C_TEXT       0xF3F0E8
#define C_BRAND      0xE17B57
#define C_BRAND_TEXT 0xF29A72
#define C_GREEN      0x5CC27A
#define C_RED        0xE5645A
#define DIGITS_CY    172      /* visual middle of the percentage digits */
#define COPY_BLOCK   0x10000
#define COPY_CHUNK   4096

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, lv_coord_t width, lv_coord_t cy) {
    lv_obj_t *obj = lv_label_create(parent);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(obj, LV_LABEL_LONG_DOT);
    lv_obj_set_width(obj, width);
    lv_label_set_text(obj, "");
    lv_obj_align(obj, LV_ALIGN_CENTER, 0, cy - SIZE / 2);
    return obj;
}

/* Lay the digits and the smaller "%" out as one centered group sharing a baseline. */
static void place_percentage(update_view_t *view, const char *digits) {
    lv_label_set_text(view->digits, digits);
    lv_point_t d, p;
    lv_txt_get_size(&d, digits, &lf_clock_96, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_txt_get_size(&p, "%", &lf_text_22, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_coord_t left = CX - (d.x + 4 + p.x) / 2;
    lv_font_glyph_dsc_t g;
    lv_font_get_glyph_dsc(&lf_clock_96, &g, '0', 0);
    lv_coord_t line = lv_font_get_line_height(&lf_clock_96);
    lv_coord_t top = DIGITS_CY - (line - lf_clock_96.base_line - g.ofs_y - g.box_h / 2);
    lv_coord_t baseline = top + line - lf_clock_96.base_line;
    lv_obj_set_pos(view->digits, left, top);
    lv_obj_set_pos(view->percent, left + d.x + 4, baseline - (lv_font_get_line_height(&lf_text_22) - lf_text_22.base_line));
}

void update_view_create(update_view_t *view, lv_obj_t *parent) {
    memset(view, 0, sizeof *view);
    view->root = lv_obj_create(parent);
    lv_obj_remove_style_all(view->root);
    lv_obj_clear_flag(view->root, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(view->root, SIZE, SIZE);
    lv_obj_set_style_bg_color(view->root, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(view->root, LV_OPA_COVER, 0);
    view->ring = fast_ring_create(view->root, 348, 8);
    fast_ring_colors(view->ring, lv_color_hex(C_CARD), LV_OPA_COVER, lv_color_hex(C_BRAND));
    fast_ring_angles(view->ring, 0, 0);
    view->caption = label(view->root, &lf_text_13, C_MUTED, 200, 104);
    lv_obj_set_style_text_letter_space(view->caption, 2, 0);
    lv_label_set_text(view->caption, "UPDATING");
    view->digits = lv_label_create(view->root);
    lv_obj_set_style_text_font(view->digits, &lf_clock_96, 0);
    lv_obj_set_style_text_color(view->digits, lv_color_hex(C_TEXT), 0);
    view->percent = lv_label_create(view->root);
    lv_obj_set_style_text_font(view->percent, &lf_text_22, 0);
    lv_obj_set_style_text_color(view->percent, lv_color_hex(C_TEXT), 0);
    lv_label_set_text(view->percent, "%");
    view->stage = label(view->root, &lf_text_15, C_BRAND_TEXT, 260, 246);
    view->detail = label(view->root, &lf_text_13, C_FAINT, 240, 272);
    static const lv_point_t tick[] = { { 0, 22 }, { 22, 44 }, { 64, 0 } };
    view->check = lv_line_create(view->root);
    lv_line_set_points(view->check, tick, 3);
    lv_obj_set_style_line_width(view->check, 10, 0);
    lv_obj_set_style_line_rounded(view->check, true, 0);
    lv_obj_set_style_line_color(view->check, lv_color_hex(C_GREEN), 0);
    lv_obj_align(view->check, LV_ALIGN_CENTER, 0, -14);
    lv_obj_add_flag(view->check, LV_OBJ_FLAG_HIDDEN);
    place_percentage(view, "0");
}

void update_view_progress(update_view_t *view, int permille, const char *stage, const char *detail) {
    if (permille < 0) permille = 0;
    if (permille > UPDATE_DONE) permille = UPDATE_DONE;
    fast_ring_angles(view->ring, 0, (uint16_t)(permille * 360 / UPDATE_DONE));
    char digits[8];
    snprintf(digits, sizeof digits, "%d", permille / 10);
    if (strcmp(lv_label_get_text(view->digits), digits)) place_percentage(view, digits);
    if (strcmp(lv_label_get_text(view->stage), stage)) lv_label_set_text(view->stage, stage);
    if (strcmp(lv_label_get_text(view->detail), detail ? detail : "")) lv_label_set_text(view->detail, detail ? detail : "");
}

void update_view_done(update_view_t *view, const char *version) {
    fast_ring_colors(view->ring, lv_color_hex(C_GREEN), LV_OPA_COVER, lv_color_hex(C_GREEN));
    fast_ring_angles(view->ring, 0, 360);
    lv_obj_add_flag(view->caption, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(view->digits, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(view->percent, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(view->check, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text_fmt(view->stage, "Updated to %s", version);
    lv_obj_set_style_text_color(view->stage, lv_color_hex(C_TEXT), 0);
    lv_label_set_text(view->detail, "Restarting...");
    lv_obj_set_style_text_color(view->detail, lv_color_hex(C_MUTED), 0);
}

void update_view_failed(update_view_t *view, const char *title, const char *reason, const char *next) {
    fast_ring_angles(view->ring, 0, 0);
    lv_obj_add_flag(view->digits, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(view->percent, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(view->check, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(view->caption, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_text_font(view->stage, &lf_text_22, 0);
    lv_obj_set_style_text_color(view->stage, lv_color_hex(C_TEXT), 0);
    lv_obj_align(view->stage, LV_ALIGN_CENTER, 0, -26);
    lv_label_set_text(view->stage, title);
    lv_obj_set_style_text_color(view->detail, lv_color_hex(C_RED), 0);
    lv_obj_align(view->detail, LV_ALIGN_CENTER, 0, 10);
    lv_label_set_text(view->detail, reason);
    lv_obj_t *after = label(view->root, &lf_text_13, C_MUTED, 240, 214);
    lv_label_set_text(after, next);
}

/* ---- installer: runs in the staged image, on the main task, before the LVGL loop ---- */

static void draw(void) {
    lv_timer_handler();
    lv_refr_now(NULL);
}

typedef enum { COPY_DONE, COPY_UNTOUCHED, COPY_PARTIAL } copy_t;

/* Factory already holds this launcher or a newer one: a USB flash after the update was staged, or a
 * power cut between the verified copy and the boot selection. Copying would then downgrade it. */
static bool factory_current(const esp_partition_t *factory, const esp_app_desc_t *mine) {
    esp_app_desc_t there;
    esp_image_metadata_t meta = { 0 };
    const esp_partition_pos_t pos = { .offset = factory->address, .size = factory->size };
    return esp_ota_get_partition_description(factory, &there) == ESP_OK && !strcmp(there.project_name, mine->project_name) &&
           launcher_version_code(there.version) >= launcher_version_code(mine->version) &&
           esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta) == ESP_OK;
}

static copy_t copy_into(const esp_partition_t *running, const esp_partition_t *factory, update_view_t *view, const char *stage) {
    esp_image_metadata_t meta = { 0 };
    const esp_partition_pos_t pos = { .offset = running->address, .size = running->size };
    if (esp_image_get_metadata(&pos, &meta) != ESP_OK || meta.image_len > factory->size) {
        ESP_LOGE(TAG, "staged image unreadable or larger than factory");
        return COPY_UNTOUCHED;
    }
    uint8_t *chunk = heap_caps_malloc(COPY_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!chunk) return COPY_UNTOUCHED;
    uint32_t len = meta.image_len, span = UPDATE_DONE - UPDATE_STAGED - 20;
    copy_t result = COPY_DONE;
    for (uint32_t block = 0; block < len && result == COPY_DONE; block += COPY_BLOCK) {
        if (esp_partition_erase_range(factory, block, COPY_BLOCK) != ESP_OK) { result = COPY_PARTIAL; break; }
        for (uint32_t at = block; at < block + COPY_BLOCK && at < len; at += COPY_CHUNK) {
            size_t n = len - at < COPY_CHUNK ? len - at : COPY_CHUNK;
            if (esp_partition_read(running, at, chunk, n) != ESP_OK || esp_partition_write(factory, at, chunk, n) != ESP_OK) {
                result = COPY_PARTIAL;
                break;
            }
        }
        uint32_t copied = block + COPY_BLOCK < len ? block + COPY_BLOCK : len;
        update_view_progress(view, UPDATE_STAGED + (int)((uint64_t)span * copied / len), stage, "Keep the badge on");
        draw();
    }
    free(chunk);
    if (result != COPY_DONE) { ESP_LOGE(TAG, "factory write failed"); return result; }
    update_view_progress(view, UPDATE_DONE - 20, "Checking", "Keep the badge on");
    draw();
    uint8_t want[32], got[32];
    esp_image_metadata_t copied = { 0 };
    const esp_partition_pos_t factory_pos = { .offset = factory->address, .size = factory->size };
    if (esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &factory_pos, &copied) != ESP_OK || esp_partition_get_sha256(running, want) != ESP_OK ||
        esp_partition_get_sha256(factory, got) != ESP_OK || memcmp(want, got, sizeof want)) {
        ESP_LOGE(TAG, "factory copy does not verify");
        return COPY_PARTIAL;
    }
    return COPY_DONE;
}

void launcher_update_finish_if_staged(void) {
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running || running->subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY) return;
    const esp_partition_t *factory = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    const esp_app_desc_t *mine = esp_app_get_description();
    ESP_LOGI(TAG, "launcher %s running from %s", mine->version, running->label);

    lv_obj_t *screen = lv_obj_create(NULL);
    lv_obj_remove_style_all(screen);
    lv_obj_set_style_bg_color(screen, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    update_view_t view;
    update_view_create(&view, screen);
    lv_scr_load(screen);
    char stage[48];
    snprintf(stage, sizeof stage, "Installing %s", mine->version);
    update_view_progress(&view, UPDATE_STAGED, stage, "Keep the badge on");
    draw();
    sdgoods_lcd_set_backlight(60);

    copy_t result = COPY_UNTOUCHED;
    if (!factory) ESP_LOGE(TAG, "no factory partition");
    else if (factory_current(factory, mine)) { ESP_LOGW(TAG, "factory already holds launcher %s or newer; not copying", mine->version); result = COPY_DONE; }
    else result = copy_into(running, factory, &view, stage);

    /* A copy that never touched factory or finished leaves a bootable factory; a partial one boots
     * this image again to repeat the copy. */
    if (result != COPY_PARTIAL && factory) {
        esp_err_t err = esp_ota_set_boot_partition(factory);
        if (err != ESP_OK) { ESP_LOGE(TAG, "select factory: %s", esp_err_to_name(err)); result = COPY_PARTIAL; }
    }
    if (result == COPY_DONE) {
        ESP_LOGI(TAG, "launcher %s installed into factory", mine->version);
        update_view_progress(&view, UPDATE_DONE, stage, NULL);
        draw();
        update_view_done(&view, mine->version);
    } else {
        update_view_failed(&view, "Update paused", result == COPY_PARTIAL ? "Install interrupted" : "Update could not install",
                           result == COPY_PARTIAL ? "Trying again..." : "Restarting...");
    }
    draw();
    vTaskDelay(pdMS_TO_TICKS(result == COPY_DONE ? 1200 : 3000));
    esp_restart();
}
