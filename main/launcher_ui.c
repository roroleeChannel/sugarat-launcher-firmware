/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 *
 * Smoothness rules this file follows:
 * - Icons are never scaled at draw time; every frame picks one of the pre-rendered play_icon sizes.
 * - Sheets are opaque full-screen objects, so LVGL draws nothing behind a sheet that is open.
 * - Rings are fast_ring objects: they paint only their own pixels and invalidate only the changed arc.
 * - One transparent touch layer on top of each screen receives every touch; this file hit-tests it,
 *   so a horizontal swipe can never also click a key or scroll a list.
 */
#include "launcher_ui.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "sdgoods_app_shell.h"
#include "sdgoods_cc.h"
#include "sdgoods_lvgl.h"
#include "sdgoods_power.h"
#include "sdkconfig.h"
#include "arc_titles.h"
#include "app_store.h"
#include "community.h"
#include "fast_ring.h"
#include "launch_history.h"
#include "launcher_clock.h"
#include "launcher_job.h"
#include "launcher_update.h"
#include "launcher_wifi.h"
#include "play_icon.h"

static const char *TAG = "ui";

#define SIZE   360
#define CX     180
#define CY     180

/* Cover: a touch above the bottom cap opens the apps; the cap itself opens the download code keypad. */
#define CLOCK_CY        146
#define COVER_CAP_Y     240     /* top edge of the cap; the round screen clips its sides and bottom */
#define COVER_CAP_SLOP  6       /* touch reach above the drawn edge */

#define C_BG     0x121110
#define C_CARD   0x2B2925
#define C_KEY    0x38352F
#define C_LINE   0x514B43
#define C_FAINT  0x6B645C
#define C_MUTED  0xAAA49B
#define C_TEXT   0xF3F0E8
#define C_ACCENT 0xC54B2C
#define C_BRAND  0xE17B57
#define C_BRAND_TEXT 0xF29A72
#define C_GREEN  0x5CC27A
#define C_RED    0xE5645A
#define C_WHITE  0xFFFDF8

/* Honeycomb geometry (see the launcher plan). */
#define HEX_PITCH      100.0f
#define LABEL_Y        226      /* Center of the market name line. */
#define OPEN_MS        440
#define CLOSE_MS       260      /* Icons drift halfway in and fade, then the cover returns. */
#define RING_STAGGER   40
#define CLOSE_STAGGER  30
#define CULL_R         240.0f   /* Items farther from the view center are never drawn. */
#define POOL           40       /* Image objects shared by the items on screen. */
#define WANT_DECODE    22       /* Icons kept decoded around the view; the rest of the want list is prefetched. */
#define FIRST_SCREEN_ICONS 7
#define RETURN_MS      3000     /* Idle time in the market before it returns to the clock. */
#define OPEN_LOAD_WAIT_MS 15000
#define SWIPE_ENGAGE   16
#define SWIPE_CLOSE_DX 96
#define TAP_SLOP       10

#define MAX_ITEMS (APP_STORE_MAX + COMMUNITY_MAX_PLAYS + 1)
#define KEY_SETTINGS 0xFFFFFFFFu

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static float ease_out(float t) { t = 1.0f - clampf(t, 0, 1); return 1.0f - t * t * t; }

/* ---------------------------------------------------------------- building blocks */

static lv_obj_t *plain(lv_obj_t *parent) {
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static lv_obj_t *box(lv_obj_t *parent, uint32_t color, lv_coord_t radius) {
    lv_obj_t *obj = plain(parent);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    return obj;
}

static lv_obj_t *text(lv_obj_t *parent, const char *s, const lv_font_t *font, uint32_t color) {
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_label_set_text(label, s);
    return label;
}

/* One centered line of `width`, cut with an ellipsis, centered on y = `cy`. */
static lv_obj_t *line(lv_obj_t *parent, const char *s, const lv_font_t *font, uint32_t color, lv_coord_t width, lv_coord_t cy) {
    lv_obj_t *label = text(parent, s, font, color);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_width(label, width);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, LV_ALIGN_CENTER, 0, cy - CY);
    return label;
}

static lv_obj_t *ring(lv_obj_t *parent, lv_coord_t diameter, lv_coord_t width) {
    return fast_ring_create(parent, diameter, width);
}

static void arc_colors(lv_obj_t *ring_obj, uint32_t track, lv_opa_t track_opa, uint32_t indicator) {
    fast_ring_colors(ring_obj, lv_color_hex(track), track_opa, lv_color_hex(indicator));
}

/* Pill button: returns the pill, `label_out` receives its label. */
static lv_obj_t *pill(lv_obj_t *parent, const char *s, lv_coord_t w, lv_coord_t h, lv_coord_t cy, lv_obj_t **label_out) {
    lv_obj_t *button = box(parent, C_ACCENT, LV_RADIUS_CIRCLE);
    lv_obj_set_size(button, w, h);
    lv_obj_align(button, LV_ALIGN_CENTER, 0, cy - CY);
    lv_obj_t *label = text(button, s, &lf_text_18, C_WHITE);
    lv_obj_center(label);
    if (label_out) *label_out = label;
    return button;
}

static bool in_rect(lv_point_t p, lv_obj_t *obj, lv_coord_t pad) {
    if (!obj || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return false;
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return p.x >= a.x1 - pad && p.x <= a.x2 + pad && p.y >= a.y1 - pad && p.y <= a.y2 + pad;
}

static void anim_run(void *var, lv_anim_exec_xcb_t exec, int32_t from, int32_t to, uint32_t ms,
                     lv_anim_path_cb_t path, lv_anim_ready_cb_t ready) {
    lv_anim_del(var, NULL);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, var);
    lv_anim_set_exec_cb(&a, exec);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_time(&a, ms);
    lv_anim_set_path_cb(&a, path ? path : lv_anim_path_linear);
    if (ready) lv_anim_set_ready_cb(&a, ready);
    lv_anim_start(&a);
    sdgoods_lvgl_fast_loop(true);
}

static void format_mb(char *out, size_t cap, uint32_t bytes) {
    snprintf(out, cap, "%.1f MB", bytes / 1048576.0);
}

static const char *network_error(community_status_t status) {
    switch (status) {
    case COMMUNITY_OK: return "";
    case COMMUNITY_NOT_FOUND: return "Code not found";
    case COMMUNITY_UNSUPPORTED: return "Not an app for this badge";
    case COMMUNITY_OFFLINE: return "No internet. Check Wi-Fi.";
    case COMMUNITY_CHANGED: return "The app just changed. Try again.";
    case COMMUNITY_CANCELLED: return "Cancelled";
    case COMMUNITY_SERVER:
    case COMMUNITY_FORMAT:
    case COMMUNITY_SINK: break;
    }
    return "Server problem. Try again.";
}

static const char *storage_error(app_problem_t problem) {
    switch (problem) {
    case APP_OK: return "";
    case APP_ERR_LAYOUT: return "Storage unavailable";
    case APP_ERR_SPACE: return "Not enough space";
    case APP_ERR_SLOTS: return "All 16 app slots are used";
    case APP_ERR_FLASH: return "Flash write failed";
    case APP_ERR_IMAGE: return "Not a valid app";
    case APP_ERR_HASH: return "Download damaged. Try again.";
    case APP_ERR_CONFLICT: return "Already installed";
    case APP_ERR_SIZE: return "Download incomplete. Try again.";
    case APP_ERR_NO_MEM: return "Out of memory";
    }
    return "Install failed";
}

/* ---------------------------------------------------------------- shared state */

typedef enum { LAYER_CODE, LAYER_DETAIL, LAYER_REPLACE, LAYER_SETTINGS } layer_kind_t;

typedef struct {
    uint32_t key;              /* product ID, KEY_SETTINGS, or 0x80000000 | slot for an unknown app */
    uint32_t id;               /* product ID, 0 when unknown */
    int slot;                  /* installed slot or -1 */
    int entry;                 /* catalog index or -1 */
    bool settings;
    char name[64];
    char project[33];
    const play_icon_t *icon;
    float wx, wy;              /* honeycomb position, center item at 0,0 */
    int ring;
    int stagger;               /* rings from the view center when the market opened or started closing */
    int shown;                 /* pre-rendered size index on screen, -1 when hidden, -2 to refresh */
    int16_t opa;               /* image opacity last applied, -1 to refresh */
    lv_obj_t *img;             /* pool object while on screen, else NULL */
    int64_t fade_at;           /* when the loaded icon started fading in, 0 when not fading */
} item_t;

static struct {
    lv_obj_t *screen, *catcher;
    /* cover */
    lv_obj_t *halo, *cover, *date, *hours, *colon, *minutes, *bars[3], *battery_fill, *battery_text;
    lv_obj_t *battery_shell, *battery_nub, *battery_bolt;
    lv_obj_t *code_cap;
    lv_obj_t *hint_dot, *hint;      /* "Touch for apps", replaced for a moment by a Wi-Fi notice */
    int64_t notice_until;
    int bars_state;                 /* last drawn bar pattern, to redraw only on change */
    lv_coord_t battery_inner, battery_level_w, battery_drawn_w;   /* fill width for the level, and as drawn */
    bool code_down, charging;
    int shown_minute, battery;
    int64_t battery_at, signal_at;
    /* market */
    lv_obj_t *market, *name, *sub, *countdown;
    bool market_on, closing, dragging, countdown_on;
    int64_t opening_load_until;
    float prog;                /* open/close timeline in ms */
    int max_ring;
    float ox, oy, drag_ox, drag_oy, snap_from_x, snap_from_y, snap_to_x, snap_to_y;
    int center;                /* item nearest the center */
    int labeled;               /* item the name line shows, -1 for none */
    item_t *items;             /* MAX_ITEMS, in PSRAM */
    int item_count;
    lv_obj_t *pool[POOL];
    int pool_owner[POOL];      /* item using each pool object, -1 when free */
    uint32_t icon_revision;
    bool loading;              /* a loading shimmer or icon fade is on screen */
    float max_radius, used;
    /* data */
    launcher_entry_t *entries;
    int entry_count;
    community_status_t catalog;
    app_info_t *apps;
    int app_count;
    app_space_t space;
    uint32_t revision;
    int64_t refreshed_at;
    bool refreshed_once;
    const play_icon_t *placeholder, *gear;
    /* sheets */
    struct { layer_kind_t kind; lv_obj_t *root; } layers[4];
    int depth;
    bool layer_moving;
    /* launch */
    bool launching;
    lv_obj_t *launch_dot;
    int launch_slot;
    char launch_project[33];
    lv_coord_t launch_from_y;
    /* frame-gap measurement for the current animation */
    int64_t frame_last;
    int frame_count, frame_worst;
} home;

static struct {
    bool down, swipe, moved, consumed, opener;   /* opener: this press opened the market */
    lv_point_t p0, last;
    int64_t t0, tl;
    float vx, vy;
} touch;

static int anim_tag_open, anim_tag_snap, anim_tag_count, anim_tag_launch, anim_tag_shake;

static void frame_mark(void) {
    int64_t t = now_ms();
    if (home.frame_last) {
        int gap = (int)(t - home.frame_last);
        if (gap > home.frame_worst) home.frame_worst = gap;
    }
    home.frame_last = t;
    home.frame_count++;
}

static void frame_report(const char *what) {
    ESP_LOGI(TAG, "%s: %d frames, worst gap %d ms", what, home.frame_count, home.frame_worst);
    home.frame_last = 0;
    home.frame_count = home.frame_worst = 0;
}

/* ---------------------------------------------------------------- forward declarations */

static void home_show(bool fade);
static void setup_show(void);
static void market_open(void);
static void market_close(void);
static void market_layout(void);
static void market_rebuild(bool keep_center);
static void countdown_start(void);
static void countdown_stop(void);
static void layer_close_top(bool animated);
static void layers_clear(void);
static void code_open(void);
static void detail_open_item(const item_t *item);
static void detail_open_play(const community_play_t *play);
static void detail_poll(void);
static void code_poll(void);
static bool install_active(void);
static void install_poll(void);
static void detail_lookup_poll(bool online);
static void replace_open(uint32_t size, int keep, const char *name, bool update);
static void settings_open(void);
static void launch(int slot, const char *project, lv_color_t color, lv_coord_t from_y);

/* ================================================================ Wi-Fi setup */

/* Device setup lists scanned networks and takes the password on a grouped keypad; phone setup opens
 * the Sugarat-XXXX hotspot. A right swipe returns one page: list → cover (only with a saved network),
 * password → list, failed join → password or list, phone setup → list.
 * The list never reacts to a press: a vertical drag scrolls it, and a row opens only on a release
 * within TAP_SLOP of the press while the list was resting. Rows move by position only while the list
 * moves; the wide focus row is drawn once the list settles. */

typedef enum { PG_LIST, PG_PASSWORD, PG_JOIN, PG_PHONE } setup_page_t;
typedef enum { KB_GROUPS, KB_LETTERS, KB_NUMBERS, KB_SYMBOLS } kb_mode_t;
typedef enum { K_CHAR, K_GROUP, K_NUM, K_SYM, K_ABC, K_NEXT } key_kind_t;

#define C_HERO       0x443027
#define C_SHADE      0x1D1D1B   /* behind a page dragged right */
#define C_OK_BG      0x1F3325
#define C_FAIL_BG    0x3A2220

#define NET_ROW_PITCH    86
#define NET_ROW_H        72
#define NET_ROW_W        240
#define NET_ROW_W_FOCUS  300
#define NET_ROW_POOL     5
#define LIST_TOP     46
#define LIST_BOTTOM  304
#define LIST_CAP_Y   306
#define PW_MAX       63
#define KB_KEYS      12
#define KB_LEFT      52
#define KB_TOP       104
#define KB_W         256
#define KB_KEY_H     54
#define KB_GAP       8
#define KEY_DEL      KB_KEYS
#define FIELD_ROOM   152
#define SCAN_EMPTY_RETRY_MS 5000
#define JOIN_QUEUE_MS 8000

static const char *const kb_groups[8] = { "abc", "def", "ghi", "jkl", "mno", "pqrs", "tuv", "wxyz" };
static const char kb_symbols[] = "!@#$%&*-_.+=?/()~:;,'\"^[]{}<>\\|` ";
#define KB_SYM_PER_PAGE 10
#define KB_SYM_PAGES ((int)((sizeof kb_symbols - 1 + KB_SYM_PER_PAGE - 1) / KB_SYM_PER_PAGE))

typedef struct { key_kind_t kind; char ch; } kb_key_t;

typedef struct {
    lv_obj_t *box, *icon_bg, *icon, *name, *sub, *lock_loop, *lock_body;
    int index;      /* row shown, -1 when hidden */
    bool focused;
} setup_row_t;

static struct {
    lv_obj_t *screen, *body, *chip_label;
    lv_timer_t *timer;
    setup_page_t page;
    bool leaving, cancelable, from_phone, phone_closing;
    /* touch */
    bool down, swiping, dragging, moved, consumed, stopped;
    lv_point_t p0, last;
    lv_coord_t drag_y0;
    int64_t tl;
    float vx, vy, scroll0;
    /* list */
    launcher_network_t nets[LAUNCHER_NETWORKS];
    int net_count, focus;
    uint32_t generation;
    bool scanning, scan_wanted, focus_on, settling;
    int64_t scan_at, polled_at, scanned_at;
    float scroll;
    /* password */
    launcher_network_t chosen;
    char pw[PW_MAX + 1];
    int pw_len, group, sym_page, pressed;
    kb_mode_t kb;
    int64_t press_at, accepted_at, blink_at;
    bool cleared, blink;
    /* join and phone */
    launcher_setup_t state;
    launcher_join_failure_t why;
    bool join_queued, join_refused;
    int64_t since, join_asked, retry_at;
    char hotspot[33];
    int anim_scroll, anim_focus;   /* lv_anim tags */
} setup;

/* Objects of the page on screen; cleared with the page. */
static struct {
    lv_obj_t *title, *list, *track, *thumb, *cap;
    setup_row_t rows[NET_ROW_POOL];
    lv_obj_t *head, *clip, *pw_label, *placeholder, *cursor, *del, *connect_label;
    lv_obj_t *keys[KB_KEYS];
    kb_key_t key_defs[KB_KEYS];
    int key_count;
    lv_obj_t *ring, *icon_bg, *icon, *net, *note, *tried, *tried_label, *pill, *pill_label;
    lv_obj_t *qr, *qr_box, *hotspot, *page_line;
} sp;

static void page_list(bool rescan);
static void page_password(bool fresh);
static void page_phone(bool start);

static void show(lv_obj_t *obj, bool visible) {
    if (!obj) return;
    if (visible) lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

static void at_cy(lv_obj_t *obj, lv_coord_t cy) { lv_obj_align(obj, LV_ALIGN_CENTER, 0, cy - CY); }

/* Leave setup for the cover. */
static void setup_leave(void) {
    if (setup.leaving) return;
    setup.leaving = true;
    lv_anim_del(&setup.anim_scroll, NULL);
    lv_anim_del(&setup.anim_focus, NULL);
    lv_timer_del(setup.timer);
    setup.timer = NULL;
    setup.screen = NULL;
    home_show(true);
}

/* Leave without a new network: the saved network is rejoined. */
static void setup_exit(void) {
    launcher_wifi_setup_cancel();
    setup_leave();
}

static void setup_tx_exec(void *obj, int32_t v) { lv_obj_set_style_translate_x(obj, v, 0); }

/* Bottom bar clipped by the round screen into a wide cap. */
static lv_obj_t *cap_bar(lv_coord_t y, lv_coord_t label_y, const char *s, uint32_t bg, lv_obj_t **label_out) {
    lv_obj_t *bar = box(setup.body, bg, 0);
    lv_obj_set_size(bar, SIZE, SIZE - y);
    lv_obj_set_pos(bar, 0, y);
    lv_obj_t *label = text(bar, s, bg == C_ACCENT ? &lf_text_18 : &lf_text_15, bg == C_ACCENT ? C_WHITE : C_TEXT);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, label_y);
    if (label_out) *label_out = label;
    return bar;
}

static void page_clear(setup_page_t page) {
    lv_anim_del(&setup.anim_scroll, NULL);
    lv_anim_del(&setup.anim_focus, NULL);
    lv_obj_clean(setup.body);
    memset(&sp, 0, sizeof sp);
    setup.page = page;
    setup.pressed = -1;
    setup.dragging = setup.settling = false;
}

/* ---------------------------------------------------------------- list */

static int list_rows(void) { return setup.net_count + 1; }   /* the last row scans again */
static float list_max(void) { return (float)(list_rows() - 1) * NET_ROW_PITCH; }

static const char *signal_word(int rssi) { return rssi >= -60 ? "Strong" : rssi >= -72 ? "Good" : "Weak"; }

static void row_width(setup_row_t *r, lv_coord_t w) {
    lv_obj_set_width(r->box, w);
    lv_obj_set_x(r->box, CX - w / 2);
    lv_coord_t icon = r->focused ? 46 : 36;
    bool lock = !lv_obj_has_flag(r->lock_body, LV_OBJ_FLAG_HIDDEN);
    lv_coord_t room = w - 14 - icon - 12 - (lock ? 42 : 18);
    lv_obj_set_width(r->name, room);
    lv_obj_set_width(r->sub, room);
}

static void row_create(setup_row_t *r) {
    r->box = box(sp.list, C_CARD, 22);
    lv_obj_set_size(r->box, NET_ROW_W, NET_ROW_H);
    lv_obj_set_style_border_color(r->box, lv_color_hex(C_BRAND), 0);
    lv_obj_set_style_border_opa(r->box, LV_OPA_COVER, 0);
    r->icon_bg = box(r->box, C_KEY, LV_RADIUS_CIRCLE);
    r->icon = text(r->icon_bg, LV_SYMBOL_WIFI, &lv_font_montserrat_24, C_MUTED);
    lv_obj_center(r->icon);
    r->name = text(r->box, "", &lf_text_18, C_MUTED);
    lv_label_set_long_mode(r->name, LV_LABEL_LONG_DOT);
    r->sub = text(r->box, "", &lf_text_13, C_MUTED);
    lv_label_set_long_mode(r->sub, LV_LABEL_LONG_DOT);
    r->lock_loop = plain(r->box);
    lv_obj_set_size(r->lock_loop, 10, 12);
    lv_obj_set_style_radius(r->lock_loop, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(r->lock_loop, 2, 0);
    lv_obj_set_style_border_color(r->lock_loop, lv_color_hex(C_MUTED), 0);
    lv_obj_set_style_border_opa(r->lock_loop, LV_OPA_COVER, 0);
    lv_obj_align(r->lock_loop, LV_ALIGN_RIGHT_MID, -20, -6);
    r->lock_body = box(r->box, C_MUTED, 3);
    lv_obj_set_size(r->lock_body, 14, 11);
    lv_obj_align(r->lock_body, LV_ALIGN_RIGHT_MID, -18, 3);
    r->index = -1;
    show(r->box, false);
}

static void row_fill(setup_row_t *r, int index, bool focused) {
    r->index = index;
    r->focused = focused;
    const launcher_network_t *n = index < setup.net_count ? &setup.nets[index] : NULL;
    lv_coord_t icon = focused ? 46 : 36, name_x = 14 + icon + 12;
    lv_obj_set_size(r->icon_bg, icon, icon);
    lv_obj_align(r->icon_bg, LV_ALIGN_LEFT_MID, 14, 0);
    lv_obj_set_style_bg_color(r->icon_bg, lv_color_hex(focused ? C_BRAND : C_KEY), 0);
    bool faint = n && (!n->supported || n->rssi < -75);
    lv_label_set_text(r->icon, n ? LV_SYMBOL_WIFI : LV_SYMBOL_REFRESH);
    lv_obj_set_style_text_color(r->icon, lv_color_hex(focused ? C_BG : faint ? C_FAINT : C_MUTED), 0);
    lv_obj_set_style_border_width(r->box, focused ? 2 : 0, 0);
    lv_obj_set_style_text_font(r->name, focused ? &lf_text_22 : &lf_text_18, 0);
    lv_obj_set_style_text_color(r->name, lv_color_hex(focused ? C_TEXT : C_MUTED), 0);
    lv_label_set_text(r->name, n ? n->ssid : setup.scanning ? "Scanning..." : "Scan again");
    char sub[40] = "";
    if (n && !n->supported) strlcpy(sub, "Not supported", sizeof sub);
    else if (n) snprintf(sub, sizeof sub, "%s \xC2\xB7 %s", n->saved ? "Saved" : n->secured ? "Secured" : "Open", signal_word(n->rssi));
    lv_label_set_text(r->sub, sub);
    bool sub_on = focused && n;
    show(r->sub, sub_on);
    lv_obj_align(r->name, LV_ALIGN_LEFT_MID, name_x, sub_on ? -10 : 0);
    lv_obj_align(r->sub, LV_ALIGN_LEFT_MID, name_x, 15);
    show(r->lock_loop, n && n->secured);
    show(r->lock_body, n && n->secured);
    row_width(r, focused ? NET_ROW_W_FOCUS : NET_ROW_W);
}

static void list_indicator(void) {
    int rows = list_rows();
    bool on = rows > 3;
    show(sp.track, on);
    show(sp.thumb, on);
    if (!on) return;
    float span = 52.0f, len = clampf(span * 3.0f / rows, 10, span);
    float pos = clampf(setup.scroll / list_max(), 0, 1);
    int start = 64 + (int)lroundf((span - len) * pos);
    fast_ring_angles(sp.thumb, (uint16_t)start, (uint16_t)(start + (int)lroundf(len)));
}

/* Place the visible rows; row i keeps pool slot i % NET_ROW_POOL, so a row is refilled only when it
 * scrolls into view. */
static void list_layout(void) {
    if (!sp.list) return;
    float s = setup.scroll;
    int rows = list_rows();
    int first = (int)floorf((s - (CY - LIST_TOP - NET_ROW_H / 2)) / NET_ROW_PITCH);
    if (first < 0) first = 0;
    bool focus_drawn = setup.focus_on && !setup.dragging && !setup.settling;
    for (int k = 0; k < NET_ROW_POOL; k++) {
        setup_row_t *r = &sp.rows[k];
        int i = first + ((k - first % NET_ROW_POOL) + NET_ROW_POOL) % NET_ROW_POOL;
        float cy = CY + i * NET_ROW_PITCH - s;
        if (i >= rows || cy - NET_ROW_H / 2 >= LIST_BOTTOM || cy + NET_ROW_H / 2 <= LIST_TOP) {
            if (r->index != -1) { show(r->box, false); r->index = -1; }
            continue;
        }
        bool focused = focus_drawn && i == setup.focus;
        if (r->index != i || r->focused != focused) row_fill(r, i, focused);
        show(r->box, true);
        lv_obj_set_y(r->box, (lv_coord_t)lroundf(cy - NET_ROW_H / 2.0f) - LIST_TOP);
    }
    list_indicator();
}

static void list_refill(void) {
    for (int k = 0; k < NET_ROW_POOL; k++) sp.rows[k].index = -1;
    list_layout();
}

static void scroll_exec(void *var, int32_t v) {
    (void)var;
    setup.scroll = (float)v;
    list_layout();
}

static void focus_exec(void *var, int32_t v) {
    (void)var;
    for (int k = 0; k < NET_ROW_POOL; k++)
        if (sp.rows[k].index >= 0 && sp.rows[k].focused) row_width(&sp.rows[k], (lv_coord_t)v);
}

static void list_settled(lv_anim_t *a) {
    (void)a;
    setup.settling = false;
    setup.focus_on = true;
    list_layout();
    focus_exec(NULL, NET_ROW_W);
    anim_run(&setup.anim_focus, focus_exec, NET_ROW_W, NET_ROW_W_FOCUS, 140, lv_anim_path_ease_out, NULL);
}

/* Glide to `target` and rest on the nearest row. */
static void list_settle(float target) {
    target = clampf(roundf(target / NET_ROW_PITCH) * NET_ROW_PITCH, 0, list_max());
    setup.focus = (int)lroundf(target / NET_ROW_PITCH);
    setup.settling = true;
    list_layout();
    uint32_t ms = (uint32_t)clampf(fabsf(target - setup.scroll) * 1.8f, 160, 650);
    anim_run(&setup.anim_scroll, scroll_exec, (int32_t)lroundf(setup.scroll), (int32_t)target, ms, lv_anim_path_ease_out, list_settled);
}

static void list_title(void) {
    if (!sp.title) return;
    const char *s = setup.scanning && !setup.net_count ? "Scanning..." :
                    setup.generation && !setup.net_count ? "No Wi-Fi found" : "Choose Wi-Fi";
    if (strcmp(lv_label_get_text(sp.title), s)) lv_label_set_text(sp.title, s);
}

/* Take a finished scan unless the list is being touched or moving; it is retried on the next poll. */
static void list_adopt(int64_t t) {
    uint32_t generation;
    bool scanning = launcher_wifi_scan_state(&generation);
    if (scanning != setup.scanning) {
        setup.scanning = scanning;
        for (int k = 0; k < NET_ROW_POOL; k++) if (sp.rows[k].index == setup.net_count) sp.rows[k].index = -1;
        list_layout();
    }
    if (generation != setup.generation && !setup.down && !setup.settling) {
        char focused[33] = "";
        if (setup.focus < setup.net_count) strlcpy(focused, setup.nets[setup.focus].ssid, sizeof focused);
        setup.net_count = launcher_wifi_networks(setup.nets, &generation, &scanning);
        setup.generation = generation;
        setup.scanned_at = t;
        /* With three or more rows the second one rests in the middle, so a row shows above and below it. */
        setup.focus = list_rows() >= 3 ? 1 : 0;
        for (int i = 0; i < setup.net_count; i++) if (!strcmp(setup.nets[i].ssid, focused)) setup.focus = i;
        setup.scroll = (float)setup.focus * NET_ROW_PITCH;
        setup.focus_on = true;
        ESP_LOGI(TAG, "setup list: %d networks (scan %lu)", setup.net_count, (unsigned long)generation);
        list_refill();
    }
    list_title();
}

static void list_tick(int64_t t) {
    if (setup.scan_wanted && t >= setup.scan_at) {
        if (launcher_wifi_scan()) setup.scan_wanted = false;
        else setup.scan_at = t + 400;
    }
    if (t - setup.polled_at >= 150) { setup.polled_at = t; list_adopt(t); }
    if (!setup.scan_wanted && setup.generation && !setup.scanning && !setup.net_count && t - setup.scanned_at > SCAN_EMPTY_RETRY_MS) {
        setup.scanned_at = t;
        setup.scan_wanted = true;
        setup.scan_at = t;
    }
}

static void join_start(void);

static void list_open(int i) {
    if (i == setup.net_count) {
        if (!setup.scanning) { setup.scan_wanted = true; setup.scan_at = 0; }
        return;
    }
    const launcher_network_t *n = &setup.nets[i];
    if (!n->supported) { setup.focus_on = false; list_settle((float)i * NET_ROW_PITCH); return; }
    setup.chosen = *n;
    if (n->secured) { page_password(true); return; }
    setup.pw[0] = 0;
    setup.pw_len = 0;
    join_start();
}

static void list_tap(lv_point_t p) {
    if (p.y >= LIST_CAP_Y) { page_phone(true); return; }
    if (p.y < LIST_TOP || p.y >= LIST_BOTTOM) return;
    for (int k = 0; k < NET_ROW_POOL; k++)
        if (sp.rows[k].index >= 0 && in_rect(p, sp.rows[k].box, 4)) { list_open(sp.rows[k].index); return; }
}

static void page_list(bool rescan) {
    page_clear(PG_LIST);
    sp.title = line(setup.body, "Choose Wi-Fi", &lf_text_15, C_MUTED, 240, 29);
    sp.list = plain(setup.body);
    lv_obj_set_size(sp.list, SIZE, LIST_BOTTOM - LIST_TOP);
    lv_obj_set_pos(sp.list, 0, LIST_TOP);
    for (int k = 0; k < NET_ROW_POOL; k++) row_create(&sp.rows[k]);
    sp.track = ring(setup.body, 344, 5);
    arc_colors(sp.track, C_BG, LV_OPA_TRANSP, C_CARD);
    fast_ring_angles(sp.track, 64, 116);
    sp.thumb = ring(setup.body, 344, 5);
    arc_colors(sp.thumb, C_BG, LV_OPA_TRANSP, C_BRAND);
    sp.cap = cap_bar(LIST_CAP_Y, 12, "Set up with phone", C_CARD, NULL);
    setup.scroll = clampf(setup.scroll, 0, list_max());
    setup.focus_on = true;
    if (rescan) { setup.scan_wanted = true; setup.scan_at = 0; }
    list_refill();
    list_adopt(now_ms());
}

/* ---------------------------------------------------------------- password */

static bool pw_ready(void) { return !setup.chosen.secured || setup.pw_len >= 8; }

static void pw_update(void) {
    lv_label_set_text(sp.pw_label, setup.pw);
    show(sp.placeholder, setup.pw_len == 0);
    lv_point_t size;
    lv_txt_get_size(&size, setup.pw, &lf_text_22, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    /* A long password slides left so the last characters stay in view. */
    lv_coord_t x = size.x + 4 > FIELD_ROOM ? FIELD_ROOM - 4 - size.x : 0;
    lv_obj_align(sp.pw_label, LV_ALIGN_LEFT_MID, x, 0);
    lv_obj_align(sp.cursor, LV_ALIGN_LEFT_MID, x + size.x + 1, 0);
    setup.blink = true;
    setup.blink_at = now_ms();
    show(sp.cursor, true);
    bool ready = pw_ready();
    lv_obj_set_style_bg_color(sp.cap, lv_color_hex(ready ? C_ACCENT : C_CARD), 0);
    lv_obj_set_style_text_color(sp.connect_label, lv_color_hex(ready ? C_WHITE : C_FAINT), 0);
}

static void kb_add(int row, int col, int cols, int span, const char *label, const lv_font_t *font,
                   uint32_t color, key_kind_t kind, char ch) {
    int i = sp.key_count++;
    lv_coord_t unit = (KB_W - (cols - 1) * KB_GAP) / cols;
    lv_obj_t *key = box(setup.body, kind == K_CHAR && setup.kb == KB_LETTERS ? C_HERO : C_KEY, 16);
    lv_obj_set_size(key, unit * span + (span - 1) * KB_GAP, KB_KEY_H);
    lv_obj_set_pos(key, KB_LEFT + col * (unit + KB_GAP), KB_TOP + row * (KB_KEY_H + KB_GAP));
    if (kind == K_CHAR && setup.kb == KB_LETTERS) {
        lv_obj_set_style_border_width(key, 2, 0);
        lv_obj_set_style_border_color(key, lv_color_hex(C_BRAND), 0);
        lv_obj_set_style_border_opa(key, LV_OPA_COVER, 0);
    }
    lv_obj_center(text(key, label, font, color));
    sp.keys[i] = key;
    sp.key_defs[i] = (kb_key_t){ kind, ch };
}

static void kb_char(int row, int col, int cols, char ch) {
    char s[2] = { ch, 0 };
    if (ch == ' ') kb_add(row, col, cols, 1, "Space", &lf_text_15, C_TEXT, K_CHAR, ch);
    else kb_add(row, col, cols, 1, s, &lf_text_22, C_TEXT, K_CHAR, ch);
}

static void kb_build(void) {
    for (int i = 0; i < sp.key_count; i++) lv_obj_del(sp.keys[i]);
    sp.key_count = 0;
    switch (setup.kb) {
    case KB_GROUPS:
        for (int g = 0; g < 8; g++) {
            char upper[5] = "";
            for (int j = 0; kb_groups[g][j]; j++) upper[j] = (char)(kb_groups[g][j] - 'a' + 'A');
            kb_add(g / 3, g % 3, 3, 1, upper, &lf_text_18, C_TEXT, K_GROUP, (char)g);
        }
        kb_add(2, 2, 3, 1, "123", &lf_text_18, C_BRAND_TEXT, K_NUM, 0);
        break;
    case KB_LETTERS: {
        const char *g = kb_groups[setup.group];
        int n = (int)strlen(g);
        for (int j = 0; j < n; j++) {
            kb_char(0, j, n, g[j]);
            kb_char(1, j, n, (char)(g[j] - 'a' + 'A'));
        }
        kb_char(2, 0, 3, (char)('2' + setup.group));
        kb_add(2, 1, 3, 2, "Back", &lf_text_18, C_TEXT, K_ABC, 0);
        break;
    }
    case KB_NUMBERS:
        for (int i = 0; i < 10; i++) kb_char(i / 4, i % 4, 4, "1234567890"[i]);
        kb_add(2, 2, 4, 1, "#+=", &lf_text_18, C_BRAND_TEXT, K_SYM, 0);
        kb_add(2, 3, 4, 1, "ABC", &lf_text_18, C_BRAND_TEXT, K_ABC, 0);
        break;
    case KB_SYMBOLS: {
        int start = setup.sym_page * KB_SYM_PER_PAGE, total = (int)sizeof kb_symbols - 1;
        for (int j = 0; j < KB_SYM_PER_PAGE && start + j < total; j++) kb_char(j / 4, j % 4, 4, kb_symbols[start + j]);
        char page[16];
        snprintf(page, sizeof page, "%d/%d", setup.sym_page + 1, KB_SYM_PAGES);
        kb_add(2, 2, 4, 1, page, &lf_text_18, C_BRAND_TEXT, K_NEXT, 0);
        kb_add(2, 3, 4, 1, "ABC", &lf_text_18, C_BRAND_TEXT, K_ABC, 0);
        break;
    }
    }
}

static void kb_set(kb_mode_t mode) {
    setup.kb = mode;
    kb_build();
}

static lv_obj_t *kb_obj(int k) { return k == KEY_DEL ? sp.del : k >= 0 && k < sp.key_count ? sp.keys[k] : NULL; }

static void kb_paint(int k, bool pressed) {
    lv_obj_t *obj = kb_obj(k);
    if (!obj) return;
    uint32_t rest = k != KEY_DEL && setup.kb == KB_LETTERS && sp.key_defs[k].kind == K_CHAR ? C_HERO : C_KEY;
    lv_obj_set_style_bg_color(obj, lv_color_hex(pressed ? C_ACCENT : rest), 0);
}

static int kb_key_at(lv_point_t p) {
    for (int i = 0; i < sp.key_count; i++) if (in_rect(p, sp.keys[i], KB_GAP / 2)) return i;
    return in_rect(p, sp.del, 4) ? KEY_DEL : -1;
}

static void kb_press(lv_point_t p) {
    setup.pressed = kb_key_at(p);
    setup.press_at = now_ms();
    setup.cleared = false;
    kb_paint(setup.pressed, true);
}

static void kb_cancel(void) {
    kb_paint(setup.pressed, false);
    setup.pressed = -1;
}

static void kb_move(lv_point_t p) {
    /* Sliding off a key cancels it, so a brushed key never types. */
    if (setup.pressed >= 0 && !in_rect(p, kb_obj(setup.pressed), KB_GAP + 4)) kb_cancel();
}

static void kb_accept(int k) {
    if (k == KEY_DEL) {
        if (setup.pw_len) setup.pw[--setup.pw_len] = 0;
        pw_update();
        return;
    }
    kb_key_t key = sp.key_defs[k];
    switch (key.kind) {
    case K_CHAR:
        if (setup.pw_len < PW_MAX) { setup.pw[setup.pw_len++] = key.ch; setup.pw[setup.pw_len] = 0; }
        pw_update();
        if (setup.kb == KB_LETTERS) kb_set(KB_GROUPS);
        break;
    case K_GROUP: setup.group = key.ch; kb_set(KB_LETTERS); break;
    case K_NUM: kb_set(KB_NUMBERS); break;
    case K_SYM: setup.sym_page = 0; kb_set(KB_SYMBOLS); break;
    case K_NEXT: setup.sym_page = (setup.sym_page + 1) % KB_SYM_PAGES; kb_set(KB_SYMBOLS); break;
    case K_ABC: kb_set(KB_GROUPS); break;
    }
}

static void kb_release(void) {
    int k = setup.pressed;
    setup.pressed = -1;
    if (k < 0) return;
    kb_paint(k, false);
    int64_t t = now_ms();
    /* Touch controllers sometimes report a second contact a few ms after lifting; drop it. */
    if (!setup.cleared && t - setup.accepted_at > 60) { setup.accepted_at = t; kb_accept(k); }
}

static void pw_tick(int64_t t) {
    if (t - setup.blink_at >= 530) {
        setup.blink_at = t;
        setup.blink = !setup.blink;
        show(sp.cursor, setup.blink);
    }
    /* Holding delete clears the whole password. */
    if (setup.pressed == KEY_DEL && !setup.cleared && t - setup.press_at > 550) {
        setup.cleared = true;
        setup.pw[0] = 0;
        setup.pw_len = 0;
        pw_update();
    }
}

static void page_password(bool fresh) {
    page_clear(PG_PASSWORD);
    if (fresh) {
        memset(setup.pw, 0, sizeof setup.pw);
        setup.pw_len = (int)strlen(setup.pw);
    }
    setup.kb = KB_GROUPS;
    sp.head = line(setup.body, setup.chosen.ssid, &lf_text_15, C_MUTED, 220, 29);
    lv_obj_t *field = box(setup.body, C_CARD, 16);
    lv_obj_set_size(field, 220, 48);
    lv_obj_set_pos(field, 70, 46);
    sp.clip = plain(field);
    lv_obj_set_size(sp.clip, FIELD_ROOM + 4, 48);
    lv_obj_set_pos(sp.clip, 14, 0);
    sp.placeholder = text(sp.clip, "Password", &lf_text_18, C_FAINT);
    lv_obj_align(sp.placeholder, LV_ALIGN_LEFT_MID, 6, 0);
    sp.pw_label = text(sp.clip, "", &lf_text_22, C_TEXT);
    sp.cursor = box(sp.clip, C_BRAND, 1);
    lv_obj_set_size(sp.cursor, 2, 24);
    sp.del = box(field, C_KEY, 12);
    lv_obj_set_size(sp.del, 40, 40);
    lv_obj_align(sp.del, LV_ALIGN_RIGHT_MID, -4, 0);
    lv_obj_center(text(sp.del, LV_SYMBOL_BACKSPACE, &lv_font_montserrat_24, C_TEXT));
    sp.cap = cap_bar(296, 14, "Connect", C_ACCENT, &sp.connect_label);
    kb_build();
    pw_update();
}

/* ---------------------------------------------------------------- join */

static void join_show(launcher_setup_t state, const char *network) {
    setup.state = state;
    setup.since = now_ms();
    bool failed = state == SETUP_FAILED, connected = state == SETUP_CONNECTED;
    show(sp.tried, false);
    show(sp.pill, failed);
    show(sp.cap, failed);
    show(sp.net, true);
    lv_label_set_text(sp.net, network);
    lv_obj_set_style_bg_opa(sp.icon_bg, state == SETUP_CONNECTING ? LV_OPA_TRANSP : LV_OPA_COVER, 0);
    if (state == SETUP_CONNECTING) {
        arc_colors(sp.ring, C_CARD, LV_OPA_COVER, C_BRAND);
        lv_obj_set_style_text_font(sp.icon, &lv_font_montserrat_24, 0);
        lv_label_set_text(sp.icon, LV_SYMBOL_WIFI);
        lv_obj_set_style_text_color(sp.icon, lv_color_hex(C_BRAND), 0);
        at_cy(sp.icon_bg, 106);
        lv_label_set_text(sp.head, "Connecting");
        at_cy(sp.head, 151);
        at_cy(sp.net, 185);
        lv_label_set_text(sp.note, "This takes a few seconds");
        at_cy(sp.note, 211);
    } else if (connected) {
        arc_colors(sp.ring, C_CARD, LV_OPA_COVER, C_GREEN);
        fast_ring_angles(sp.ring, 0, 0);
        lv_obj_set_style_bg_color(sp.icon_bg, lv_color_hex(C_OK_BG), 0);
        lv_obj_set_style_text_font(sp.icon, &lv_font_montserrat_24, 0);
        lv_label_set_text(sp.icon, LV_SYMBOL_OK);
        lv_obj_set_style_text_color(sp.icon, lv_color_hex(C_GREEN), 0);
        at_cy(sp.icon_bg, 106);
        lv_label_set_text(sp.head, "Connected");
        at_cy(sp.head, 158);
        at_cy(sp.net, 192);
        lv_label_set_text(sp.note, "Returning to launcher");
        at_cy(sp.note, 220);
    } else {
        arc_colors(sp.ring, C_BG, LV_OPA_TRANSP, C_BG);
        fast_ring_angles(sp.ring, 0, 0);
        lv_obj_set_style_bg_color(sp.icon_bg, lv_color_hex(C_FAIL_BG), 0);
        lv_obj_set_style_text_font(sp.icon, &lf_text_22, 0);
        lv_label_set_text(sp.icon, "!");
        lv_obj_set_style_text_color(sp.icon, lv_color_hex(C_RED), 0);
        at_cy(sp.icon_bg, 72);
        lv_label_set_text(sp.head, setup.why == JOIN_FAILED_PASSWORD ? "Wrong password" :
                                   setup.why == JOIN_FAILED_NOT_FOUND ? "Couldn't find it" : "Couldn't join");
        at_cy(sp.head, 128);
        const char *action = "Try again";
        if (setup.from_phone) {
            at_cy(sp.net, 160);
            lv_label_set_text(sp.note, "Try again on your phone");
            at_cy(sp.note, 186);
            action = "Phone setup";
        } else if (setup.why == JOIN_FAILED_PASSWORD && setup.chosen.secured) {
            /* The password stays readable here so a mistyped character is easy to spot. */
            show(sp.net, false);
            lv_label_set_text(sp.note, "Password tried");
            at_cy(sp.note, 160);
            lv_label_set_text(sp.tried_label, setup.pw);
            show(sp.tried, true);
            action = "Edit password";
        } else {
            at_cy(sp.net, 160);
            lv_label_set_text(sp.note, setup.why == JOIN_FAILED_NOT_FOUND ? "Move closer, then try again" : "Try again in a moment");
            at_cy(sp.note, 186);
        }
        lv_label_set_text(sp.pill_label, action);
    }
}

static void page_join(void) {
    page_clear(PG_JOIN);
    sp.ring = ring(setup.body, 348, 6);
    sp.icon_bg = box(setup.body, C_BG, LV_RADIUS_CIRCLE);
    lv_obj_set_size(sp.icon_bg, 64, 64);
    sp.icon = text(sp.icon_bg, LV_SYMBOL_WIFI, &lv_font_montserrat_24, C_BRAND);
    lv_obj_center(sp.icon);
    sp.head = line(setup.body, "", &lf_text_22, C_TEXT, 280, 151);
    sp.net = line(setup.body, "", &lf_text_15, C_MUTED, 260, 185);
    sp.note = line(setup.body, "", &lf_text_13, C_MUTED, 260, 211);
    sp.tried = box(setup.body, C_CARD, 12);
    lv_obj_set_size(sp.tried, 200, 42);
    at_cy(sp.tried, 192);
    sp.tried_label = text(sp.tried, "", &lf_text_18, C_TEXT);
    lv_label_set_long_mode(sp.tried_label, LV_LABEL_LONG_DOT);
    lv_obj_set_width(sp.tried_label, 184);
    lv_obj_set_style_text_align(sp.tried_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(sp.tried_label);
    sp.pill = pill(setup.body, "Try again", 220, 56, 254, &sp.pill_label);
    sp.cap = cap_bar(300, 13, "Other network", C_CARD, NULL);
    join_show(SETUP_CONNECTING, setup.from_phone ? "" : setup.chosen.ssid);
}

static void join_start(void) {
    setup.from_phone = false;
    setup.join_queued = setup.join_refused = false;
    setup.join_asked = now_ms();
    setup.retry_at = 0;
    page_join();
}

static void join_tick(int64_t t) {
    launcher_setup_info_t info = { 0 };
    launcher_setup_t state;
    if (!setup.from_phone && setup.state == SETUP_FAILED) return;   /* stays until the user acts */
    if (setup.from_phone) {
        state = launcher_wifi_setup_poll(&info);
        if (state != SETUP_CONNECTING && state != SETUP_CONNECTED && state != SETUP_FAILED) { page_phone(false); return; }
    } else if (!setup.join_queued) {
        state = SETUP_CONNECTING;
        if (t >= setup.retry_at) {
            esp_err_t err = launcher_wifi_join(&setup.chosen, setup.pw);
            if (err == ESP_OK) setup.join_queued = true;
            else if (err == ESP_ERR_INVALID_STATE && t - setup.join_asked < JOIN_QUEUE_MS) setup.retry_at = t + 300;
            else {
                ESP_LOGW(TAG, "join request refused: %s", esp_err_to_name(err));
                setup.join_refused = true;
                state = SETUP_FAILED;
            }
        }
    } else {
        state = launcher_wifi_join_poll(&info);
    }
    if (state != setup.state) {
        setup.why = setup.join_refused ? JOIN_FAILED_OTHER : launcher_wifi_failure();
        join_show(state, setup.from_phone ? info.network : setup.chosen.ssid);
    } else if (setup.from_phone && info.network[0] && strcmp(lv_label_get_text(sp.net), info.network)) {
        lv_label_set_text(sp.net, info.network);
    }
    float e = (float)(t - setup.since);
    if (state == SETUP_CONNECTING) {
        int start = (int)fmodf(e * 360.0f / 800.0f, 360.0f);
        fast_ring_angles(sp.ring, (uint16_t)start, (uint16_t)((start + 120) % 360));
    } else if (state == SETUP_CONNECTED) {
        fast_ring_angles(sp.ring, 0, (uint16_t)(360 * ease_out(e / 700.0f)));
        if (e > 2300) setup_leave();
    }
}

static void join_tap(lv_point_t p) {
    if (setup.state != SETUP_FAILED) return;
    if (p.y >= 300) { page_list(true); return; }
    if (!in_rect(p, sp.pill, 6)) return;
    if (setup.from_phone) page_phone(false);
    else if (setup.why == JOIN_FAILED_PASSWORD && setup.chosen.secured) page_password(false);
    else join_start();
}

/* ---------------------------------------------------------------- phone setup */

static void phone_note(launcher_setup_t state) {
    const char *s = "Scan, or join this hotspot in phone Wi-Fi";
    uint32_t color = C_MUTED;
    switch (state) {
    case SETUP_PHONE: s = "Phone joined. Pick your Wi-Fi on the page"; color = C_TEXT; break;
    case SETUP_HOTSPOT_FAILED: s = "Couldn't start the hotspot. Tap to retry"; color = C_RED; break;
    case SETUP_FAILED:
        s = launcher_wifi_failure() == JOIN_FAILED_PASSWORD ? "Wrong password. Try again on your phone" : "Couldn't join. Try again on your phone";
        color = C_RED;
        break;
    default: break;
    }
    lv_label_set_text(sp.note, s);
    lv_obj_set_style_text_color(sp.note, lv_color_hex(color), 0);
}

static void phone_tick(int64_t t) {
    (void)t;
    launcher_setup_info_t info;
    launcher_setup_t state = launcher_wifi_setup_poll(&info);
    if (state == SETUP_CONNECTING || state == SETUP_CONNECTED) {
        setup.from_phone = true;
        page_join();
        return;
    }
    if (strcmp(info.hotspot, setup.hotspot)) {
        strlcpy(setup.hotspot, info.hotspot, sizeof setup.hotspot);
        lv_label_set_text(sp.hotspot, info.hotspot[0] ? info.hotspot : "Starting...");
        if (info.hotspot[0]) {
            char wifi[64];
            int n = snprintf(wifi, sizeof wifi, "WIFI:T:nopass;S:%s;;", info.hotspot);
            lv_qrcode_update(sp.qr, wifi, (uint32_t)n);
        }
        show(sp.qr, info.hotspot[0] != 0);
    }
    if (state != setup.state) {
        setup.state = state;
        phone_note(state);
    }
}

static void phone_tap(lv_point_t p) {
    if (p.y >= 294) { setup.phone_closing = !launcher_wifi_phone_close(); page_list(true); return; }
    if (setup.state == SETUP_HOTSPOT_FAILED) launcher_wifi_setup_begin();
}

static void page_phone(bool start) {
    page_clear(PG_PHONE);
    setup.from_phone = true;
    setup.state = (launcher_setup_t)-1;
    setup.hotspot[0] = 0;
    if (start) launcher_wifi_setup_begin();
    sp.head = line(setup.body, "Phone setup", &lf_text_15, C_MUTED, 220, 29);
    sp.qr_box = box(setup.body, C_WHITE, 14);
    lv_obj_set_size(sp.qr_box, 116, 116);
    lv_obj_set_pos(sp.qr_box, 122, 46);
    sp.qr = lv_qrcode_create(sp.qr_box, 96, lv_color_hex(C_BG), lv_color_hex(C_WHITE));
    lv_obj_clear_flag(sp.qr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(sp.qr);
    show(sp.qr, false);
    sp.hotspot = line(setup.body, "Starting...", &lf_text_22, C_TEXT, 280, 187);
    sp.note = line(setup.body, "", &lf_text_13, C_MUTED, 300, 217);
    sp.page_line = line(setup.body, "No page? Open 192.168.4.1", &lf_text_15, C_BRAND_TEXT, 280, 241);
    sp.cap = cap_bar(294, 15, "Device setup", C_CARD, NULL);
    phone_tick(now_ms());
}

/* ---------------------------------------------------------------- back and touch */

static bool setup_back_allowed(void) {
    if (setup.leaving) return false;
    switch (setup.page) {
    case PG_LIST: return setup.cancelable;
    case PG_PASSWORD:
    case PG_PHONE: return true;
    case PG_JOIN: return setup.state == SETUP_FAILED;
    }
    return false;
}

static const char *setup_back_label(void) {
    switch (setup.page) {
    case PG_LIST: return "Launcher";
    case PG_PASSWORD:
    case PG_PHONE: return "Wi-Fi list";
    case PG_JOIN: return setup.from_phone ? "Phone setup" : setup.chosen.secured ? "Password" : "Wi-Fi list";
    }
    return "";
}

static void setup_go_back(void) {
    switch (setup.page) {
    case PG_LIST: setup_exit(); return;
    case PG_PASSWORD: page_list(false); return;
    case PG_PHONE: setup.phone_closing = !launcher_wifi_phone_close(); page_list(true); return;
    case PG_JOIN:
        if (setup.from_phone) page_phone(false);
        else if (setup.chosen.secured) page_password(false);
        else page_list(true);
        return;
    }
}

static void setup_back_ready(lv_anim_t *a) {
    (void)a;
    if (setup.leaving) return;
    lv_obj_set_style_translate_x(setup.body, 0, 0);
    setup_go_back();
}

/* Slide the page off to the right from `from`, then show the page above it. */
static bool setup_back(int32_t from) {
    if (!setup_back_allowed()) return false;
    lv_label_set_text(setup.chip_label, setup_back_label());
    anim_run(setup.body, setup_tx_exec, from, SIZE, (uint32_t)clampf(220.0f * (SIZE - from) / SIZE, 90, 220),
             lv_anim_path_ease_in, setup_back_ready);
    return true;
}

static void setup_down(lv_point_t p, int64_t t) {
    setup.down = true;
    setup.p0 = setup.last = p;
    setup.tl = t;
    setup.vx = setup.vy = 0;
    setup.swiping = setup.dragging = setup.moved = setup.consumed = setup.stopped = false;
    if (lv_anim_get(setup.body, NULL)) { setup.consumed = true; return; }
    /* A press on a moving list only stops it. */
    if (setup.page == PG_LIST && setup.settling) {
        lv_anim_del(&setup.anim_scroll, NULL);
        setup.settling = false;
        setup.stopped = true;
    }
    if (setup.page == PG_PASSWORD) kb_press(p);
}

static void setup_drag(lv_point_t p, int64_t t) {
    int dx = p.x - setup.p0.x, dy = p.y - setup.p0.y;
    int64_t dt = t - setup.tl;
    if (dt > 0) {
        setup.vx = 0.6f * setup.vx + 0.4f * (float)(p.x - setup.last.x) / (float)dt;
        setup.vy = 0.6f * setup.vy + 0.4f * (float)(p.y - setup.last.y) / (float)dt;
    }
    setup.last = p;
    setup.tl = t;
    if (abs(dx) > TAP_SLOP || abs(dy) > TAP_SLOP) setup.moved = true;
    if (setup.consumed) return;
    if (!setup.swiping && !setup.dragging && dx > SWIPE_ENGAGE && dx > 2 * abs(dy)) {
        if (setup.page == PG_PASSWORD) kb_cancel();
        /* With letters, numbers or symbols open, the first right swipe returns to the letter groups. */
        if (setup.page == PG_PASSWORD && setup.kb != KB_GROUPS) { kb_set(KB_GROUPS); setup.consumed = true; return; }
        if (!setup_back_allowed()) { setup.consumed = true; return; }
        setup.swiping = true;
        lv_label_set_text(setup.chip_label, setup_back_label());
    }
    if (setup.swiping) {
        lv_obj_set_style_translate_x(setup.body, dx > SWIPE_ENGAGE ? dx - SWIPE_ENGAGE : 0, 0);
        return;
    }
    if (setup.page == PG_LIST) {
        if (!setup.dragging && abs(dy) > TAP_SLOP && abs(dy) > abs(dx) && setup.p0.y < LIST_CAP_Y) {
            setup.dragging = true;
            setup.drag_y0 = p.y;
            setup.scroll0 = setup.scroll;
            setup.focus_on = false;
            lv_anim_del(&setup.anim_focus, NULL);
        }
        if (setup.dragging) {
            float s = setup.scroll0 - (float)(p.y - setup.drag_y0), max = list_max();
            if (s < 0) s *= 0.3f;
            if (s > max) s = max + (s - max) * 0.3f;
            setup.scroll = s;
            list_layout();
        }
    } else if (setup.page == PG_PASSWORD) {
        kb_move(p);
    }
}

static void setup_up(lv_point_t p, int64_t t) {
    setup.down = false;
    if (t - setup.tl > 80) setup.vx = setup.vy = 0;   /* the finger rested before lifting */
    if (setup.swiping) {
        setup.swiping = false;
        int32_t x = lv_obj_get_style_translate_x(setup.body, 0);
        int dx = p.x - setup.p0.x;
        if (!((dx > SWIPE_CLOSE_DX || (setup.vx > 0.6f && dx > 48)) && setup_back(x)))
            anim_run(setup.body, setup_tx_exec, x, 0, 200, lv_anim_path_ease_out, NULL);
        return;
    }
    switch (setup.page) {
    case PG_LIST:
        if (setup.dragging) { setup.dragging = false; list_settle(setup.scroll - setup.vy * 220.0f); }
        else if (setup.stopped) list_settle(setup.scroll);
        else if (!setup.consumed && !setup.moved) list_tap(p);
        break;
    case PG_PASSWORD:
        if (setup.consumed) { kb_cancel(); break; }
        if (setup.pressed >= 0) { kb_release(); break; }
        if (!setup.moved && p.y >= 296 && pw_ready()) join_start();
        break;
    case PG_JOIN:
        if (!setup.consumed && !setup.moved) join_tap(p);
        break;
    case PG_PHONE:
        if (!setup.consumed && !setup.moved) phone_tap(p);
        break;
    }
}

/* The screen is the only clickable object; every page is hit-tested here. */
static void setup_touch(lv_event_t *e) {
    lv_event_code_t code_id = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev || !setup.body || setup.leaving) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    int64_t t = now_ms();
    if (code_id == LV_EVENT_PRESSED) setup_down(p, t);
    else if (code_id == LV_EVENT_PRESSING && setup.down) setup_drag(p, t);
    else if ((code_id == LV_EVENT_RELEASED || code_id == LV_EVENT_PRESS_LOST) && setup.down) setup_up(p, t);
}

static void setup_tick(lv_timer_t *timer) {
    (void)timer;
    int64_t t = now_ms();
    if (setup.phone_closing && launcher_wifi_phone_close()) setup.phone_closing = false;
    switch (setup.page) {
    case PG_LIST: list_tick(t); break;
    case PG_PASSWORD: pw_tick(t); break;
    case PG_JOIN: join_tick(t); break;
    case PG_PHONE: phone_tick(t); break;
    }
}

static void setup_show(void) {
    memset(&setup, 0, sizeof setup);
    memset(&sp, 0, sizeof sp);
    setup.pressed = -1;
    setup.screen = lv_obj_create(NULL);
    lv_obj_remove_style_all(setup.screen);
    lv_obj_clear_flag(setup.screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(setup.screen, lv_color_hex(C_SHADE), 0);
    lv_obj_set_style_bg_opa(setup.screen, LV_OPA_COVER, 0);
    /* Opened from Change Wi-Fi while a network is saved: the saved network stays usable. */
    setup.cancelable = launcher_wifi_saved();
    /* The back mark sits under the page and shows while the page is dragged right. */
    lv_obj_t *chip = box(setup.screen, C_BRAND, LV_RADIUS_CIRCLE);
    lv_obj_set_size(chip, 52, 52);
    lv_obj_set_pos(chip, 26, 150);
    lv_obj_center(text(chip, LV_SYMBOL_LEFT, &lv_font_montserrat_24, C_BG));
    setup.chip_label = text(setup.screen, "", &lf_text_13, C_MUTED);
    lv_obj_set_width(setup.chip_label, 84);
    lv_obj_set_style_text_align(setup.chip_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(setup.chip_label, 10, 208);
    setup.body = box(setup.screen, C_BG, 0);
    lv_obj_set_size(setup.body, SIZE, SIZE);
    lv_obj_add_flag(setup.screen, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(setup.screen, setup_touch, LV_EVENT_ALL, NULL);
    page_list(true);
    setup.timer = lv_timer_create(setup_tick, 16, NULL);
    lv_scr_load(setup.screen);
    sdgoods_lvgl_fast_loop(true);
}

/* ================================================================ data */

static void load_data(void) {
    home.revision = launcher_catalog_revision();
    home.entry_count = launcher_catalog_copy(home.entries, COMMUNITY_MAX_PLAYS, &home.catalog);
    memset(&home.space, 0, sizeof home.space);
    home.app_count = app_store_state() == APP_STORE_READY ? app_store_snapshot(home.apps, APP_STORE_MAX, &home.space) : 0;
    home.used = home.space.pool ? clampf((float)(home.space.pool - home.space.free) / home.space.pool, 0, 1) : 0;
}

static int entry_for_app(const app_info_t *app) {
    for (int i = 0; i < home.entry_count; i++) {
        const community_play_t *p = &home.entries[i].play;
        if ((app->play_id && p->product_id == app->play_id) || (p->project[0] && !strcmp(p->project, app->project))) return i;
    }
    return -1;
}

static int app_by_slot(int slot) {
    for (int i = 0; i < home.app_count; i++) if (home.apps[i].slot == slot) return i;
    return -1;
}

static const play_icon_t *icon_for(uint32_t id) {
    const play_icon_t *icon = launcher_icon_find(id);
    return icon ? icon : home.placeholder;
}

/* ================================================================ cover */

static void clock_place(lv_obj_t *label, uint32_t glyph) {
    const lv_font_t *font = &lf_clock_96;
    lv_font_glyph_dsc_t g;
    if (!lv_font_get_glyph_dsc(font, &g, glyph, 0)) return;
    lv_coord_t glyph_center = lv_font_get_line_height(font) - font->base_line - g.ofs_y - g.box_h / 2;
    lv_obj_set_y(label, CLOCK_CY - glyph_center);
}

static void cover_clock(bool force) {
    struct tm tm;
    bool known = launcher_clock_local(&tm);
    int minute = known ? tm.tm_hour * 60 + tm.tm_min : -1;
    if (!force && minute == home.shown_minute) return;
    home.shown_minute = minute;
    static const char *days[] = { "SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT" };
    static const char *months[] = { "JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC" };
    char hh[4] = "--", mm[4] = "--", date[24];
    if (known) {
        snprintf(hh, sizeof hh, "%02d", tm.tm_hour);
        snprintf(mm, sizeof mm, "%02d", tm.tm_min);
        snprintf(date, sizeof date, "%s %d %s", days[tm.tm_wday % 7], tm.tm_mday, months[tm.tm_mon % 12]);
    } else {
        strcpy(date, launcher_wifi_connected() ? "SETTING THE TIME" : "OFFLINE");
    }
    lv_label_set_text(home.hours, hh);
    lv_label_set_text(home.minutes, mm);
    lv_label_set_text(home.date, date);
    /* The colon stays at the screen center; the digits hang off it. */
    lv_point_t colon;
    lv_txt_get_size(&colon, ":", &lf_clock_96, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_obj_set_x(home.colon, CX - colon.x / 2);
    lv_point_t hours;
    lv_txt_get_size(&hours, hh, &lf_clock_96, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_obj_set_x(home.hours, CX - colon.x / 2 - hours.x + 2);
    lv_obj_set_x(home.minutes, CX + colon.x / 2 - 2);
}

/* Bars: signal level when online; filling one by one while rejoining; red when the network is out of reach. */
static void cover_bars(bool force) {
    int64_t t = now_ms();
    launcher_link_t link = launcher_wifi_link();
    int state;
    if (link == LINK_ONLINE) {
        if (!force && t - home.signal_at < 3000 && home.bars_state < 4) return;
        home.signal_at = t;
        int rssi = launcher_wifi_rssi();
        state = !rssi ? 0 : rssi >= -60 ? 3 : rssi >= -72 ? 2 : 1;
    } else {
        state = link == LINK_JOINING ? 4 + (int)(t / 300 % 4) : 8;
    }
    if (state == home.bars_state && !force) return;
    home.bars_state = state;
    for (int i = 0; i < 3; i++) {
        uint32_t color = state < 4 ? (i < state ? C_TEXT : C_LINE) : state < 8 ? (i < state - 4 ? C_BRAND : C_LINE) : C_RED;
        lv_obj_set_style_bg_color(home.bars[i], lv_color_hex(color), 0);
    }
}

/* Show `message` in place of "Touch for apps" for two seconds. */
static void cover_notice(const char *message) {
    lv_label_set_text(home.hint, message);
    lv_obj_set_style_text_color(home.hint, lv_color_hex(C_TEXT), 0);
    lv_obj_add_flag(home.hint_dot, LV_OBJ_FLAG_HIDDEN);
    home.notice_until = now_ms() + 2000;
}

static void cover_notice_expire(void) {
    if (!home.notice_until || now_ms() < home.notice_until) return;
    home.notice_until = 0;
    lv_label_set_text(home.hint, "Touch for apps");
    lv_obj_set_style_text_color(home.hint, lv_color_hex(C_BRAND_TEXT), 0);
    lv_obj_clear_flag(home.hint_dot, LV_OBJ_FLAG_HIDDEN);
}

/* While charging, the fill sweeps from the level to full over 1.2 s, holds 0.4 s and repeats. It is
 * stepped from the status poll rather than an lv_anim: a running animation keeps the loop at full rate
 * and holds back cover-cache writes for as long as the badge charges. */
static void cover_battery_fill(int64_t t) {
    lv_coord_t w = home.battery_level_w;
    if (home.charging && w < home.battery_inner) {
        int64_t phase = t % 1600;
        w = phase < 1200 ? w + (lv_coord_t)((home.battery_inner - w) * phase / 1200) : home.battery_inner;
    }
    if (w == home.battery_drawn_w) return;
    home.battery_drawn_w = w;
    lv_obj_set_width(home.battery_fill, w);
}

static void cover_status(bool force) {
    int64_t t = now_ms();
    cover_bars(force);
    cover_notice_expire();
    /* Plugging in or out redraws at once; the level itself is sampled every 30 s. */
    bool charging = sdgoods_cc_bat_charging();
    if (force || charging != home.charging || t - home.battery_at > 30000) {
        home.battery_at = t;
        int battery = sdgoods_cc_bat_read(NULL);
        if (battery != home.battery || charging != home.charging || force) {
            home.battery = battery;
            home.charging = charging;
            char s[16];
            if (battery < 0) strcpy(s, "--");
            else snprintf(s, sizeof s, "%d%%", battery);
            lv_label_set_text(home.battery_text, s);
            int w = battery < 0 ? 0 : (home.battery_inner * battery + 50) / 100;
            home.battery_level_w = w < 2 && battery > 0 ? 2 : w;
            uint32_t frame = charging ? C_GREEN : C_MUTED;
            lv_obj_set_style_border_color(home.battery_shell, lv_color_hex(frame), 0);
            lv_obj_set_style_bg_color(home.battery_nub, lv_color_hex(frame), 0);
            lv_obj_set_style_text_color(home.battery_text, lv_color_hex(frame), 0);
            lv_obj_set_style_bg_color(home.battery_fill, lv_color_hex(charging ? C_GREEN : battery >= 0 && battery <= 20 ? C_RED : C_TEXT), 0);
            if (charging) lv_obj_clear_flag(home.battery_bolt, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(home.battery_bolt, LV_OBJ_FLAG_HIDDEN);
        }
    }
    cover_battery_fill(t);
}

static void cover_build(void) {
    home.cover = plain(home.screen);
    lv_obj_set_size(home.cover, SIZE, SIZE);

    /* Status row: Wi-Fi bars, battery outline, percentage. */
    lv_obj_t *row = plain(home.cover);
    lv_obj_set_size(row, LV_SIZE_CONTENT, 16);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 6, 0);
    lv_obj_align(row, LV_ALIGN_TOP_MID, 0, 48);
    lv_obj_t *bars = plain(row);
    lv_obj_set_size(bars, 16, 12);
    for (int i = 0; i < 3; i++) {
        home.bars[i] = box(bars, C_LINE, 1);
        lv_obj_set_size(home.bars[i], 4, 4 + i * 4);
        lv_obj_align(home.bars[i], LV_ALIGN_BOTTOM_LEFT, i * 6, 0);
    }
    lv_obj_t *gap = plain(row);
    lv_obj_set_size(gap, 4, 1);
    lv_obj_t *battery = plain(row);
    lv_obj_set_size(battery, 25, 12);
    lv_obj_t *shell = home.battery_shell = plain(battery);
    lv_obj_set_size(shell, 22, 12);
    lv_obj_set_style_border_width(shell, 1, 0);
    lv_obj_set_style_border_color(shell, lv_color_hex(C_MUTED), 0);
    lv_obj_set_style_border_opa(shell, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(shell, 3, 0);
    lv_obj_t *nub = home.battery_nub = box(battery, C_MUTED, 1);
    lv_obj_set_size(nub, 2, 5);
    lv_obj_align(nub, LV_ALIGN_RIGHT_MID, 0, 0);
    home.battery_inner = 18;
    home.battery_fill = box(shell, C_TEXT, 1);
    lv_obj_set_size(home.battery_fill, 0, 8);
    lv_obj_align(home.battery_fill, LV_ALIGN_LEFT_MID, 1, 0);   /* 1 px clear of the border on every side */
    home.battery_bolt = text(shell, LV_SYMBOL_CHARGE, &lv_font_montserrat_8, C_WHITE);
    lv_obj_center(home.battery_bolt);
    lv_obj_add_flag(home.battery_bolt, LV_OBJ_FLAG_HIDDEN);
    home.battery_text = text(row, "--", &lf_text_13, C_MUTED);

    /* Clock: the digits' visual middle sits exactly on the screen center. */
    home.hours = text(home.cover, "--", &lf_clock_96, C_TEXT);
    home.colon = text(home.cover, ":", &lf_clock_96, C_TEXT);
    home.minutes = text(home.cover, "--", &lf_clock_96, C_TEXT);
    clock_place(home.hours, '0');
    clock_place(home.minutes, '0');
    clock_place(home.colon, ':');
    lv_font_glyph_dsc_t g;
    lv_font_get_glyph_dsc(&lf_clock_96, &g, '0', 0);
    lv_coord_t digit_top = CLOCK_CY - g.box_h / 2, digit_bottom = CLOCK_CY + g.box_h / 2;
    home.date = line(home.cover, "", &lf_text_15, C_MUTED, 240, digit_top - 24);
    lv_obj_set_style_text_letter_space(home.date, 2, 0);

    /* Hint between the clock and the cap; it never moves the clock. */
    lv_obj_t *hint = plain(home.cover);
    lv_obj_set_size(hint, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(hint, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hint, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(hint, 8, 0);
    home.hint_dot = box(hint, C_BRAND, LV_RADIUS_CIRCLE);
    lv_obj_set_size(home.hint_dot, 7, 7);
    home.hint = text(hint, "Touch for apps", &lf_text_15, C_BRAND_TEXT);
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, (digit_bottom + COVER_CAP_Y) / 2 - CY);

    /* The bottom cap: one wide target that the round screen clips into a segment. */
    home.code_cap = box(home.cover, C_CARD, 0);
    lv_obj_set_size(home.code_cap, SIZE, SIZE - COVER_CAP_Y);
    lv_obj_set_pos(home.code_cap, 0, COVER_CAP_Y);
    lv_obj_set_style_border_side(home.code_cap, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(home.code_cap, 2, 0);
    lv_obj_set_style_border_color(home.code_cap, lv_color_hex(C_LINE), 0);
    lv_obj_set_style_border_opa(home.code_cap, LV_OPA_COVER, 0);
    lv_obj_t *content = plain(home.code_cap);
    lv_obj_set_size(content, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(content, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(content, 10, 0);
    lv_obj_align(content, LV_ALIGN_TOP_MID, 0, 30);
    lv_obj_t *keypad = plain(content);   /* 3 x 3 dot keypad glyph */
    lv_obj_set_size(keypad, 16, 16);
    for (int i = 0; i < 9; i++) {
        lv_obj_t *d = box(keypad, C_BRAND, LV_RADIUS_CIRCLE);
        lv_obj_set_size(d, 4, 4);
        lv_obj_set_pos(d, (i % 3) * 6, (i / 3) * 6);
    }
    text(content, "Download code", &lf_text_18, C_TEXT);

    home.shown_minute = -2;
    home.battery = -2;
    cover_clock(true);
    cover_status(true);
}

/* @returns True when `p` lands on the bottom cap. */
static bool cover_on_cap(lv_point_t p) {
    return p.y >= COVER_CAP_Y - COVER_CAP_SLOP;
}

static void code_button_pressed(bool on) {
    home.code_down = on;
    lv_obj_set_style_bg_color(home.code_cap, lv_color_hex(on ? C_KEY : C_CARD), 0);
    lv_obj_set_style_border_color(home.code_cap, lv_color_hex(on ? C_BRAND : C_LINE), 0);
}

/* ================================================================ loading shimmer */

#define SHIMMER_PERIOD 2000     /* ms between sweeps */
#define SHIMMER_SWEEP  1500     /* ms the band takes to cross the screen */
#define SHIMMER_HALF   34.0f    /* half width of the band in px */
#define SHIMMER_PEAK   46       /* strongest highlight, of 255 */
#define FADE_MS        260

#define SHIMMER_OFF    -1e9f

static float shimmer_phase = SHIMMER_OFF;   /* band center on the x + y/2 axis; off screen between sweeps */

static bool detail_waiting(void);

/* `index` is a market item, or -1 for the detail cover; image objects carry it as user data. */
static bool waiting_disc(int index) {
    if (index < 0) return detail_waiting();
    return index < home.item_count && home.items[index].icon == home.placeholder && home.items[index].shown >= 0 &&
           launcher_icon_pending(home.items[index].id);
}

/* Invalidate the part of `obj` the band covers at phase `a` or `b` (either may be SHIMMER_OFF). */
static void shimmer_invalidate(lv_obj_t *obj, float a, float b) {
    lv_area_t box;
    lv_obj_get_coords(obj, &box);
    float lo = 1e9f, hi = -1e9f;
    if (a > SHIMMER_OFF) { lo = LV_MIN(lo, a); hi = LV_MAX(hi, a); }
    if (b > SHIMMER_OFF) { lo = LV_MIN(lo, b); hi = LV_MAX(hi, b); }
    if (lo > hi) return;
    lv_area_t band = { (lv_coord_t)(lo - box.y2 * 0.5f - SHIMMER_HALF - 1), box.y1,
                       (lv_coord_t)(hi - box.y1 * 0.5f + SHIMMER_HALF + 1), box.y2 };
    lv_area_t area;
    if (!_lv_area_intersect(&area, &band, &box)) return;
    /* lv_obj_invalidate_area takes screen coordinates in LVGL 8. */
    lv_obj_invalidate_area(obj, &area);
}

/* Light band drawn over a disc whose icon is still loading. The band is placed in screen space, so
 * every loading disc shows the same sweep. Only pixels inside the disc and the band are touched. */
static void shimmer_draw(lv_event_t *e) {
    lv_obj_t *obj = lv_event_get_target(e);
    int index = (int)(intptr_t)lv_obj_get_user_data(obj);
    if (!waiting_disc(index)) return;
    lv_draw_ctx_t *ctx = lv_event_get_draw_ctx(e);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    float r = lv_area_get_width(&a) / 2.0f, cx = a.x1 + r, cy = a.y1 + r, r2 = (r - 1) * (r - 1);
    lv_area_t clip;
    if (!_lv_area_intersect(&clip, &a, ctx->clip_area)) return;
    lv_coord_t stride = lv_area_get_width(ctx->buf_area);
    lv_color_t light = lv_color_hex(C_TEXT);
    for (lv_coord_t y = clip.y1; y <= clip.y2; y++) {
        float dy = y + 0.5f - cy;
        if (dy * dy > r2) continue;
        float half = sqrtf(r2 - dy * dy);
        /* Columns where the band crosses this row, limited to the disc. */
        float bx = shimmer_phase - y * 0.5f;
        lv_coord_t x1 = LV_MAX(clip.x1, (lv_coord_t)floorf(LV_MAX(cx - half, bx - SHIMMER_HALF)));
        lv_coord_t x2 = LV_MIN(clip.x2, (lv_coord_t)ceilf(LV_MIN(cx + half, bx + SHIMMER_HALF)));
        lv_color_t *row = (lv_color_t *)ctx->buf + (y - ctx->buf_area->y1) * stride - ctx->buf_area->x1;
        for (lv_coord_t x = x1; x <= x2; x++) {
            float s = (x + 0.5f - bx) / SHIMMER_HALF, k = 1.0f - s * s;
            if (k <= 0) continue;
            row[x] = lv_color_mix(light, row[x], (lv_opa_t)(SHIMMER_PEAK * k * k));
        }
    }
}

static lv_obj_t *detail_cover(void);
static float item_alpha(const item_t *it);

/* Set an on-screen item's opacity: its icon fade-in times the closing fade-out. */
static void item_apply_opa(item_t *it, int64_t t) {
    float a = item_alpha(it);
    if (it->fade_at) {
        float f = (float)(t - it->fade_at) / FADE_MS;
        if (f >= 1) it->fade_at = 0;
        else a *= clampf(f, 0, 1);
    }
    int16_t opa = (int16_t)(a * 255);
    if (opa != it->opa) {
        lv_obj_set_style_img_opa(it->img, (lv_opa_t)opa, 0);
        it->opa = opa;
    }
}

/* Advance the shimmer and icon fade-ins; redraws only the discs that change. */
static void loading_tick(lv_timer_t *timer) {
    (void)timer;
    if (!home.screen) return;
    int64_t t = now_ms();
    float p = (float)(t % SHIMMER_PERIOD);
    float next = p < SHIMMER_SWEEP ? -SHIMMER_HALF + (SIZE * 1.5f + 2 * SHIMMER_HALF) * p / SHIMMER_SWEEP : SHIMMER_OFF;
    float last = shimmer_phase;
    /* While the market moves, the band holds still; the motion redraws the discs anyway. */
    bool still = !touch.down && !lv_anim_get(&anim_tag_open, NULL) && !lv_anim_get(&anim_tag_snap, NULL);
    bool moving = still && (next > SHIMMER_OFF || last > SHIMMER_OFF), loading = false;
    if (still) shimmer_phase = next;
    if (home.market_on) {
        for (int k = 0; k < POOL; k++) {
            if (home.pool_owner[k] < 0) continue;
            item_t *it = &home.items[home.pool_owner[k]];
            if (it->fade_at) {
                loading = true;
                item_apply_opa(it, t);
            } else if (waiting_disc(home.pool_owner[k])) {
                loading = true;
                if (moving) shimmer_invalidate(it->img, last, next);
            }
        }
    }
    if (waiting_disc(-1)) {
        loading = true;
        if (moving) shimmer_invalidate(detail_cover(), last, next);
    }
    home.loading = loading;
}

/* ================================================================ market */

static const int8_t HEX_DIR[6][2] = { { 1, 0 }, { 1, -1 }, { 0, -1 }, { -1, 0 }, { -1, 1 }, { 0, 1 } };

/* Spiral order around the center: ring 0, then each ring walked side by side. */
static void hex_at(int index, int *q, int *r, int *ring_out) {
    *q = *r = 0;
    *ring_out = 0;
    if (index == 0) return;
    int k = 1, n = index - 1;
    while (n >= 6 * k) { n -= 6 * k; k++; }
    int cq = HEX_DIR[4][0] * k, cr = HEX_DIR[4][1] * k, side = n / k, step = n % k;
    for (int s = 0; s < side; s++) { cq += HEX_DIR[s][0] * k; cr += HEX_DIR[s][1] * k; }
    *q = cq + HEX_DIR[side][0] * step;
    *r = cr + HEX_DIR[side][1] * step;
    *ring_out = k;
}

typedef struct { int app; int64_t opened; } recent_t;
static int by_recent(const void *a, const void *b) {
    const recent_t *x = a, *y = b;
    return x->opened < y->opened ? 1 : x->opened > y->opened ? -1 : x->app - y->app;
}

static void item_release(item_t *it) {
    if (!it->img) return;
    for (int k = 0; k < POOL; k++) if (home.pool[k] == it->img) home.pool_owner[k] = -1;
    lv_obj_add_flag(it->img, LV_OBJ_FLAG_HIDDEN);
    lv_img_set_src(it->img, NULL);
    it->img = NULL;
}

/* Give item `i` a free pool object. @returns False when every object is on screen. */
static bool item_acquire(int i) {
    for (int k = 0; k < POOL; k++) {
        if (home.pool_owner[k] >= 0) continue;
        home.pool_owner[k] = i;
        home.items[i].img = home.pool[k];
        home.items[i].opa = -1;
        lv_obj_set_user_data(home.pool[k], (void *)(intptr_t)i);
        return true;
    }
    return false;
}

static void market_rebuild(bool keep_center) {
    static uint32_t waiting[MAX_ITEMS];
    static bool taken[COMMUNITY_MAX_PLAYS];
    uint32_t center_key = keep_center && home.item_count ? home.items[home.center].key : 0;
    int waiting_count = 0;
    for (int i = 0; i < home.item_count; i++) {
        if (home.items[i].icon == home.placeholder) waiting[waiting_count++] = home.items[i].key;
        item_release(&home.items[i]);
    }
    load_data();
    memset(taken, 0, sizeof taken);
    int n = 0;
    recent_t recent[APP_STORE_MAX];
    for (int i = 0; i < home.app_count; i++) recent[i] = (recent_t){ i, launch_history_get(home.apps[i].project) };
    qsort(recent, home.app_count, sizeof *recent, by_recent);
    for (int k = 0; k < home.app_count; k++) {
        const app_info_t *app = &home.apps[recent[k].app];
        item_t *it = &home.items[n++];
        memset(it, 0, sizeof *it);
        it->entry = entry_for_app(app);
        if (it->entry >= 0) taken[it->entry] = true;
        it->id = it->entry >= 0 ? home.entries[it->entry].play.product_id : app->play_id;
        it->key = it->id ? it->id : 0x80000000u | (uint32_t)app->slot;
        it->slot = app->slot;
        strlcpy(it->name, it->entry >= 0 ? home.entries[it->entry].play.name : app->title[0] ? app->title : app->project, sizeof it->name);
        strlcpy(it->project, app->project, sizeof it->project);
    }
    /* Settings follows the installed apps, so it stays near the center however many plays are listed. */
    item_t *settings = &home.items[n++];
    *settings = (item_t){ .key = KEY_SETTINGS, .slot = -1, .entry = -1, .settings = true };
    strcpy(settings->name, "Settings");
    for (int i = 0; i < home.entry_count && n < MAX_ITEMS; i++) {
        if (taken[i]) continue;
        item_t *it = &home.items[n++];
        memset(it, 0, sizeof *it);
        it->entry = i;
        it->id = it->key = home.entries[i].play.product_id;
        it->slot = -1;
        strlcpy(it->name, home.entries[i].play.name, sizeof it->name);
        strlcpy(it->project, home.entries[i].play.project, sizeof it->project);
    }

    home.max_radius = 0;
    int64_t t = now_ms();
    for (int i = 0; i < n; i++) {
        item_t *it = &home.items[i];
        int q, r;
        hex_at(i, &q, &r, &it->ring);
        it->wx = HEX_PITCH * (q + r * 0.5f);
        it->wy = HEX_PITCH * 0.8660254f * r;
        it->icon = it->settings ? home.gear : icon_for(it->id);
        float d = sqrtf(it->wx * it->wx + it->wy * it->wy);
        if (d > home.max_radius) home.max_radius = d;
        /* An icon that replaces a loading disc fades in. */
        if (it->icon != home.placeholder)
            for (int w = 0; w < waiting_count; w++)
                if (waiting[w] == it->key) it->fade_at = t;
        it->shown = -1;
    }
    home.item_count = n;
    home.center = 0;
    home.labeled = -1;
    for (int i = 0; i < n && center_key; i++)
        if (home.items[i].key == center_key) home.center = i;
    home.ox = -home.items[home.center].wx;
    home.oy = -home.items[home.center].wy;
    if (home.market_on) market_layout();
}

/* Close timeline of an item, 0 to 1; the outer rings leave first. */
static float close_t(const item_t *it) {
    return ease_out((home.prog - CLOSE_STAGGER * (home.max_ring - it->stagger)) / CLOSE_MS);
}

static float item_progress(const item_t *it) {
    if (!home.market_on) return 0;
    if (home.closing) return 1.0f - 0.5f * close_t(it);
    return ease_out((home.prog - RING_STAGGER * it->stagger) / OPEN_MS);
}

static float item_alpha(const item_t *it) { return home.closing ? 1.0f - close_t(it) : 1.0f; }

/* Number the rings around the current view for the open and close stagger. */
static void stagger_from_view(void) {
    home.max_ring = 0;
    for (int i = 0; i < home.item_count; i++) {
        item_t *it = &home.items[i];
        float r = hypotf(it->wx + home.ox, it->wy + home.oy);
        it->stagger = r < CULL_R ? (int)(r / HEX_PITCH + 0.5f) : 0;
        if (it->stagger > home.max_ring) home.max_ring = it->stagger;
    }
}

static void market_layout(void) {
    int nearest = -1;
    float nearest_d = 1e9f;
    int64_t t = now_ms();
    for (int i = 0; i < home.item_count; i++) {
        item_t *it = &home.items[i];
        float sx = it->wx + home.ox, sy = it->wy + home.oy;
        float r = sqrtf(sx * sx + sy * sy);
        if (r < nearest_d) { nearest_d = r; nearest = i; }
        bool visible = r < CULL_R;
        float dx = 0, dy = 0;
        int index = 0, d = 0;
        if (visible) {
            float g = item_progress(it);
            float size = 24.0f + 60.0f * expf(-0.9f * (r / 150.0f) * (r / 150.0f));
            float lens = 1.0f - 0.06f * powf(fminf(r / 172.0f, 1.4f), 2.0f);
            dx = sx * lens;
            dy = sy * lens;
            /* Rows at or above the center rise, rows below drop, leaving a band for the name. */
            float k = clampf((sy - 10.0f) / 60.0f, 0, 1);
            k = k * k * (3 - 2 * k);
            dy += -16.0f + 42.0f * k;
            dx *= g; dy *= g;
            size = PLAY_ICON_MIN + (size - PLAY_ICON_MIN) * g;
            index = (int)((size - PLAY_ICON_MIN) / PLAY_ICON_STEP + 0.5f);
            if (index < 0) index = 0;
            if (index >= PLAY_ICON_SIZES) index = PLAY_ICON_SIZES - 1;
            d = PLAY_ICON_MIN + index * PLAY_ICON_STEP;
            visible = g > 0.12f && sqrtf(dx * dx + dy * dy) < 180 + d / 2 - 6;
        }
        if (visible && !it->img && item_acquire(i)) it->shown = -2;
        if (!visible || !it->img) {
            item_release(it);
            it->shown = -1;
            continue;
        }
        if (it->shown < 0) lv_obj_clear_flag(it->img, LV_OBJ_FLAG_HIDDEN);
        if (it->shown != index) {
            lv_img_set_src(it->img, &it->icon->size[index]);
            it->shown = index;
        }
        item_apply_opa(it, t);
        lv_obj_set_pos(it->img, (lv_coord_t)lroundf(CX + dx - d / 2.0f), (lv_coord_t)lroundf(CY + dy - d / 2.0f));
    }
    if (nearest < 0) return;
    home.center = nearest;
    if (nearest != home.labeled) {
        home.labeled = nearest;
        const item_t *it = &home.items[nearest];
        lv_label_set_text(home.name, it->name);
        const char *sub = it->settings ? "Wi-Fi, apps and firmware" : it->slot >= 0 ? "Installed" :
                          it->entry >= 0 && home.entries[it->entry].play.category[0] ? home.entries[it->entry].play.category : "";
        lv_label_set_text(home.sub, sub);
        lv_obj_set_style_text_color(home.sub, lv_color_hex(it->slot >= 0 ? C_BRAND_TEXT : C_MUTED), 0);
    }
    const item_t *center = &home.items[nearest];
    float label = clampf((48.0f - nearest_d) / 18.0f, 0, 1) * item_progress(center) * item_alpha(center);
    lv_opa_t opa = (lv_opa_t)(label * 255) & 0xF0;
    if (lv_obj_get_style_opa(home.name, 0) != opa) {
        lv_obj_set_style_opa(home.name, opa, 0);
        lv_obj_set_style_opa(home.sub, opa, 0);
    }
}

static void market_build(void) {
    home.market = plain(home.screen);
    lv_obj_set_size(home.market, SIZE, SIZE);
    lv_obj_add_flag(home.market, LV_OBJ_FLAG_HIDDEN);
    home.name = line(home.market, "", &lf_text_18, C_TEXT, 230, LABEL_Y);
    home.sub = line(home.market, "", &lf_text_13, C_MUTED, 200, LABEL_Y + 22);
    lv_obj_set_style_opa(home.name, 0, 0);
    lv_obj_set_style_opa(home.sub, 0, 0);
    /* Created up front so that opening the market never creates objects. */
    for (int k = 0; k < POOL; k++) {
        home.pool[k] = lv_img_create(home.market);
        lv_obj_clear_flag(home.pool[k], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(home.pool[k], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(home.pool[k], shimmer_draw, LV_EVENT_DRAW_POST, NULL);
        home.pool_owner[k] = -1;
    }
    home.countdown = ring(home.screen, 334, 2);
    arc_colors(home.countdown, C_BG, LV_OPA_TRANSP, C_FAINT);
    lv_obj_add_flag(home.countdown, LV_OBJ_FLAG_HIDDEN);
}

/* Storage ring: on the cover a full brand ring; in the market the used share of the app pool. */
static void halo_set(float fill) {
    fast_ring_angles(home.halo, 0, (uint16_t)lroundf(360.0f * clampf(fill, 0, 1)));
}

static void open_exec(void *var, int32_t v) {
    (void)var;
    home.prog = (float)v;
    frame_mark();
    /* The clock swaps in a single frame; fading its large digits would redraw the whole screen every frame. */
    float m = ease_out(home.prog / (home.closing ? (float)CLOSE_MS : 500.0f));
    halo_set(home.closing ? home.used + (1 - home.used) * m : 1 + (home.used - 1) * m);
    market_layout();
}

static void open_ready(lv_anim_t *a) {
    (void)a;
    if (home.closing) {
        home.market_on = false;
        home.closing = false;
        for (int i = 0; i < home.item_count; i++) { item_release(&home.items[i]); home.items[i].shown = -1; }
        lv_obj_add_flag(home.market, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(home.cover, LV_OBJ_FLAG_HIDDEN);
        arc_colors(home.halo, C_BRAND, LV_OPA_COVER, C_BRAND);
        halo_set(1);
        frame_report("market close");
    } else {
        frame_report("market open");
        if (!touch.down) countdown_start();
    }
}

static void market_open(void) {
    if (home.market_on && !home.closing) return;
    launcher_job_yield_update_check();
    countdown_stop();
    if (!home.market_on) {
        /* Data was rebuilt while the cover showed; opening only recenters on the latest app. */
        if (!home.item_count) market_rebuild(false);
        home.ox = -home.items[0].wx;
        home.oy = -home.items[0].wy;
    }
    stagger_from_view();
    home.market_on = true;
    home.closing = false;
    home.opening_load_until = now_ms() + OPEN_LOAD_WAIT_MS;
    home.prog = 0;
    lv_obj_clear_flag(home.market, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(home.cover, LV_OBJ_FLAG_HIDDEN);
    /* The indicator starts covering the whole track, so switching the track color is invisible. */
    arc_colors(home.halo, C_CARD, LV_OPA_COVER, C_BRAND);
    halo_set(1);
    market_layout();
    /* Draw the first, largest change now so the animation clock starts after it. */
    lv_refr_now(NULL);
    anim_run(&anim_tag_open, open_exec, 0, OPEN_MS + RING_STAGGER * home.max_ring, OPEN_MS + RING_STAGGER * home.max_ring, NULL, open_ready);
}

static void market_close(void) {
    if (!home.market_on || home.closing) return;
    home.opening_load_until = 0;
    countdown_stop();
    lv_anim_del(&anim_tag_snap, NULL);
    stagger_from_view();
    home.closing = true;
    home.prog = 0;
    anim_run(&anim_tag_open, open_exec, 0, CLOSE_MS + CLOSE_STAGGER * home.max_ring, CLOSE_MS + CLOSE_STAGGER * home.max_ring, NULL, open_ready);
}

/* --- drag and snap --- */

static void offset_clamped(float x, float y) {
    float r = sqrtf(x * x + y * y), limit = home.max_radius;
    if (r > limit && r > 0) {
        float k = (limit + (r - limit) * 0.3f) / r;
        x *= k; y *= k;
    }
    home.ox = x;
    home.oy = y;
}

static void snap_exec(void *var, int32_t v) {
    (void)var;
    float t = v / 1024.0f;
    home.ox = home.snap_from_x + (home.snap_to_x - home.snap_from_x) * t;
    home.oy = home.snap_from_y + (home.snap_to_y - home.snap_from_y) * t;
    frame_mark();
    market_layout();
}

static void snap_ready(lv_anim_t *a) {
    (void)a;
    frame_report("market snap");
    if (!touch.down && !home.depth) countdown_start();
}

static void snap_to(int index) {
    home.snap_from_x = home.ox;
    home.snap_from_y = home.oy;
    home.snap_to_x = -home.items[index].wx;
    home.snap_to_y = -home.items[index].wy;
    float d = hypotf(home.snap_to_x - home.ox, home.snap_to_y - home.oy);
    anim_run(&anim_tag_snap, snap_exec, 0, 1024, (uint32_t)clampf(180 + d * 0.8f, 200, 420), lv_anim_path_ease_out, snap_ready);
}

static int nearest_to(float ox, float oy) {
    int best = 0;
    float best_d = 1e9f;
    for (int i = 0; i < home.item_count; i++) {
        float d = hypotf(home.items[i].wx + ox, home.items[i].wy + oy);
        if (d < best_d) { best_d = d; best = i; }
    }
    return best;
}

static int item_at(lv_point_t p) {
    int best = -1;
    float best_d = 1e9f;
    for (int i = 0; i < home.item_count; i++) {
        const item_t *it = &home.items[i];
        if (it->shown < 0) continue;
        lv_area_t a;
        lv_obj_get_coords(it->img, &a);
        float cx = (a.x1 + a.x2) / 2.0f, cy = (a.y1 + a.y2) / 2.0f, r = (a.x2 - a.x1) / 2.0f + 6;
        float d = hypotf(p.x - cx, p.y - cy);
        if (d <= r && d < best_d) { best_d = d; best = i; }
    }
    return best;
}

static bool item_has_update(const item_t *it) {
    int app = it->slot >= 0 ? app_by_slot(it->slot) : -1;
    return app >= 0 && it->entry >= 0 && home.entries[it->entry].play.firmware_id &&
           home.entries[it->entry].play.version[0] && strcmp(home.entries[it->entry].play.version, home.apps[app].version);
}

static void market_tap(lv_point_t p) {
    int i = item_at(p);
    if (i < 0) { countdown_start(); return; }
    const item_t *it = &home.items[i];
    bool centered = hypotf(it->wx + home.ox, it->wy + home.oy) < 20;
    if (!centered) { snap_to(i); return; }
    if (it->settings) settings_open();
    else if (it->slot >= 0 && !item_has_update(it) && !install_active()) launch(it->slot, it->project, it->icon->average, CY - 16);
    else detail_open_item(it);
}

/* --- return countdown --- */

static void count_exec(void *var, int32_t v) {
    (void)var;
    fast_ring_angles(home.countdown, 0, (uint16_t)v);
}

static void count_ready(lv_anim_t *a) {
    (void)a;
    home.countdown_on = false;
    lv_obj_add_flag(home.countdown, LV_OBJ_FLAG_HIDDEN);
    if (home.market_on && !home.depth && !touch.down) market_close();
}

static void countdown_start(void) {
    if (!home.market_on || home.closing || home.depth || home.opening_load_until) return;
    home.countdown_on = true;
    fast_ring_angles(home.countdown, 0, 360);
    lv_obj_clear_flag(home.countdown, LV_OBJ_FLAG_HIDDEN);
    anim_run(&anim_tag_count, count_exec, 360, 0, RETURN_MS, NULL, count_ready);
}

static void countdown_stop(void) {
    if (!home.countdown_on) return;
    home.countdown_on = false;
    lv_anim_del(&anim_tag_count, NULL);
    lv_obj_add_flag(home.countdown, LV_OBJ_FLAG_HIDDEN);
}

/* ================================================================ launch */

static void launch_exec(void *var, int32_t v) {
    (void)var;
    float t = v / 1024.0f;
    lv_coord_t d = (lv_coord_t)(84 + (540 - 84) * t);
    lv_coord_t cy = (lv_coord_t)(home.launch_from_y + (CY - home.launch_from_y) * t);
    lv_obj_set_size(home.launch_dot, d, d);
    lv_obj_set_pos(home.launch_dot, CX - d / 2, cy - d / 2);
    frame_mark();
}

static void launch_ready(lv_anim_t *a) {
    (void)a;
    frame_report("launch");
    lv_refr_now(NULL);
    launch_history_mark(home.launch_project);
    launcher_job_persist(250);
    sdgoods_cc_flush();
    app_problem_t problem = app_store_select_boot(home.launch_slot);
    if (problem == APP_OK) {
        ESP_LOGI(TAG, "starting slot %d (%s)", home.launch_slot, home.launch_project);
        esp_restart();
    }
    ESP_LOGE(TAG, "slot %d cannot boot: %d", home.launch_slot, problem);
    lv_obj_del(home.launch_dot);
    home.launch_dot = NULL;
    home.launching = false;
}

static void launch(int slot, const char *project, lv_color_t color, lv_coord_t from_y) {
    if (home.launching) return;
    if (install_active()) { cover_notice("An app is installing"); return; }
    home.launching = true;
    countdown_stop();
    home.launch_slot = slot;
    strlcpy(home.launch_project, project, sizeof home.launch_project);
    home.launch_from_y = from_y;
    home.launch_dot = plain(lv_layer_top());
    lv_obj_set_style_bg_color(home.launch_dot, color, 0);
    lv_obj_set_style_bg_opa(home.launch_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(home.launch_dot, LV_RADIUS_CIRCLE, 0);
    launch_exec(NULL, 0);
    anim_run(&anim_tag_launch, launch_exec, 0, 1024, 340, lv_anim_path_ease_in, launch_ready);
}

/* ================================================================ sheets (layers) */

static void tx_exec(void *obj, int32_t v) {
    lv_obj_set_style_translate_x(obj, v, 0);
    frame_mark();
}

static void layer_in_ready(lv_anim_t *a) {
    (void)a;
    home.layer_moving = false;
    frame_report("sheet in");
}

static void layer_slide_in(lv_timer_t *timer) {
    lv_obj_t *root = timer->user_data;
    if (!home.depth || home.layers[home.depth - 1].root != root) return;
    lv_refr_now(NULL);
    anim_run(root, tx_exec, SIZE, 0, 300, lv_anim_path_ease_out, layer_in_ready);
}

static lv_obj_t *layer_open(layer_kind_t kind) {
    if (home.depth >= 4) layer_close_top(false);
    countdown_stop();
    lv_obj_t *root = box(home.screen, C_BG, 0);
    lv_obj_set_size(root, SIZE, SIZE);
    /* A faint grip on the left edge hints that a swipe right closes the sheet. */
    lv_obj_t *grip = box(root, C_LINE, LV_RADIUS_CIRCLE);
    lv_obj_set_size(grip, 4, 36);
    lv_obj_align(grip, LV_ALIGN_LEFT_MID, 12, 0);
    home.layers[home.depth].kind = kind;
    home.layers[home.depth].root = root;
    home.depth++;
    lv_obj_move_foreground(home.catcher);
    home.layer_moving = true;
    lv_obj_set_style_translate_x(root, SIZE, 0);
    /* Slide once the caller has built the sheet, so building never eats into the first frame. */
    lv_timer_t *start = lv_timer_create(layer_slide_in, 1, root);
    lv_timer_set_repeat_count(start, 1);
    return root;
}

static void code_closed(void);
static void detail_closed(void);
static void replace_closed(void);
static void settings_closed(void);

static void layer_forget(layer_kind_t kind) {
    switch (kind) {
    case LAYER_CODE: code_closed(); break;
    case LAYER_DETAIL: detail_closed(); break;
    case LAYER_REPLACE: replace_closed(); break;
    case LAYER_SETTINGS: settings_closed(); break;
    }
}

static void layer_out_ready(lv_anim_t *a) {
    lv_obj_t *root = a->var;
    if (home.depth > 0 && home.layers[home.depth - 1].root == root) {
        home.depth--;
        layer_forget(home.layers[home.depth].kind);
    }
    lv_obj_del(root);
    home.layer_moving = false;
    frame_report("sheet out");
    if (!home.depth && home.market_on) countdown_start();
}

static void layer_close_top(bool animated) {
    if (!home.depth) return;
    lv_obj_t *root = home.layers[home.depth - 1].root;
    if (animated) {
        home.layer_moving = true;
        int32_t from = lv_obj_get_style_translate_x(root, 0);
        anim_run(root, tx_exec, from, SIZE, (uint32_t)clampf(260.0f * (SIZE - from) / SIZE, 120, 260), lv_anim_path_ease_out, layer_out_ready);
    } else {
        lv_anim_del(root, NULL);
        home.depth--;
        layer_forget(home.layers[home.depth].kind);
        lv_obj_del(root);
    }
}

static void layers_clear(void) {
    while (home.depth) layer_close_top(false);
    home.layer_moving = false;
}

static layer_kind_t top_kind(void) { return home.layers[home.depth - 1].kind; }

/* ================================================================ code keypad */

#define KEY_W 70
#define KEY_H 46
#define KEY_GAP 6
#define KEY_TOP 110
#define KEY_BLANK 9
#define KEY_ZERO 10
#define KEY_DELETE 11

static struct {
    lv_obj_t *root, *status, *slot_row, *slots[6], *digits[6], *keys[12];
    char code[7];
    int len, pressed;
    int64_t press_at, accepted_at;
    bool cleared, waiting, sent;
    uint32_t job;
    lv_timer_t *timer;
} code;

static void code_slots(uint32_t border_color) {
    for (int i = 0; i < 6; i++) {
        char s[2] = { i < code.len ? code.code[i] : 0, 0 };
        lv_label_set_text(code.digits[i], s);
        bool active = i == code.len && !code.waiting;
        lv_obj_set_style_border_color(code.slots[i], lv_color_hex(active ? C_BRAND : border_color), 0);
        lv_obj_set_style_border_width(code.slots[i], active || border_color != C_CARD ? 2 : 0, 0);
    }
}

static void code_message(const char *message, uint32_t color) {
    bool show = message && message[0];
    if (show) {
        lv_label_set_text(code.status, message);
        lv_obj_set_style_text_color(code.status, lv_color_hex(color), 0);
    }
    if (show) lv_obj_clear_flag(code.status, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(code.status, LV_OBJ_FLAG_HIDDEN);
}

static void key_paint(int k, bool pressed) {
    if (k < 0 || k == KEY_BLANK) return;
    lv_obj_set_style_bg_color(code.keys[k], lv_color_hex(pressed ? C_ACCENT : k == KEY_DELETE ? C_BG : C_CARD), 0);
}

static void shake_exec(void *var, int32_t v) {
    (void)var;
    float t = v / 1024.0f;
    lv_obj_set_style_translate_x(code.slot_row, (lv_coord_t)(9.0f * sinf(t * 6.2832f * 3) * (1 - t)), 0);
}

static void code_reset(void) {
    code.len = 0;
    code.code[0] = 0;
    code.waiting = code.sent = false;
    code_slots(C_CARD);
}

static void code_submit(lv_timer_t *timer) {
    (void)timer;
    code.timer = NULL;
    code.waiting = true;
    code.sent = false;
    code_message("Looking up...", C_MUTED);
    code_slots(C_CARD);
    code_poll();
}

static void code_poll(void) {
    if (!code.root || !code.waiting) return;
    if (!code.sent) {
        launcher_job_status_t st;
        launcher_job_status(&st);
        if (launcher_job_lookup(code.code)) { code.sent = true; code.job = st.sequence + 1; }
        return;
    }
    launcher_job_status_t st;
    if (!launcher_job_result(code.job, &st)) return;
    code.waiting = false;
    if (st.phase == JOB_SUCCEEDED) {
        code_message("", 0);
        code_reset();
        detail_open_play(&st.play);
    } else {
        code_message(network_error(st.network), C_RED);
        code_slots(C_RED);
        anim_run(&anim_tag_shake, shake_exec, 0, 1024, 420, NULL, NULL);
        code.len = 0;
        code.code[0] = 0;
    }
}

static int key_at(lv_point_t p) {
    for (int k = 0; k < 12; k++)
        if (k != KEY_BLANK && in_rect(p, code.keys[k], KEY_GAP / 2)) return k;
    return -1;
}

static void code_accept(int k) {
    if (code.waiting) return;
    if (k == KEY_DELETE) {
        if (code.len) code.code[--code.len] = 0;
    } else if (code.len < 6) {
        code.code[code.len++] = k == KEY_ZERO ? '0' : (char)('1' + k);
        code.code[code.len] = 0;
    }
    if (code.len < 6 && code.timer) { lv_timer_del(code.timer); code.timer = NULL; }
    code_message("", 0);
    code_slots(C_CARD);
    /* A short pause lets the sixth digit show before the lookup starts. */
    if (code.len == 6 && !code.timer) {
        code.timer = lv_timer_create(code_submit, 260, NULL);
        lv_timer_set_repeat_count(code.timer, 1);
    }
}

static void code_press(lv_point_t p) {
    code.pressed = code.waiting ? -1 : key_at(p);
    code.press_at = now_ms();
    code.cleared = false;
    key_paint(code.pressed, true);
}

static void code_move(lv_point_t p) {
    if (code.pressed < 0) return;
    /* Sliding off the key cancels it, so a brushed key never types. */
    if (!in_rect(p, code.keys[code.pressed], KEY_GAP + 4)) { key_paint(code.pressed, false); code.pressed = -1; return; }
    if (code.pressed == KEY_DELETE && !code.cleared && now_ms() - code.press_at > 550) {
        code.cleared = true;
        code_reset();
        code_message("", 0);
    }
}

static void code_release(void) {
    int k = code.pressed;
    code.pressed = -1;
    if (k < 0) return;
    key_paint(k, false);
    int64_t t = now_ms();
    /* Touch controllers sometimes report a second contact a few ms after lifting; drop it. */
    if (!code.cleared && t - code.accepted_at > 60) { code.accepted_at = t; code_accept(k); }
}

static void code_cancel_press(void) {
    key_paint(code.pressed, false);
    code.pressed = -1;
}

static void code_closed(void) {
    if (code.timer) lv_timer_del(code.timer);
    lv_anim_del(&anim_tag_shake, NULL);
    memset(&code, 0, sizeof code);
}

static void code_open(void) {
    launcher_job_yield_update_check();
    memset(&code, 0, sizeof code);
    code.pressed = -1;
    code.root = layer_open(LAYER_CODE);
    code.status = line(code.root, "", &lf_text_15, C_RED, 230, 46);
    lv_obj_add_flag(code.status, LV_OBJ_FLAG_HIDDEN);
    code.slot_row = plain(code.root);
    lv_obj_set_size(code.slot_row, 6 * 30 + 5 * 6, 40);
    lv_obj_align(code.slot_row, LV_ALIGN_TOP_MID, 0, 62);
    for (int i = 0; i < 6; i++) {
        code.slots[i] = box(code.slot_row, C_CARD, 10);
        lv_obj_set_size(code.slots[i], 30, 40);
        lv_obj_set_pos(code.slots[i], i * 36, 0);
        lv_obj_set_style_border_opa(code.slots[i], LV_OPA_COVER, 0);
        code.digits[i] = text(code.slots[i], "", &lf_text_22, C_TEXT);
        lv_obj_center(code.digits[i]);
    }
    for (int k = 0; k < 12; k++) {
        int col = k % 3, row = k / 3;
        if (k == KEY_BLANK) { code.keys[k] = NULL; continue; }
        lv_obj_t *key = box(code.root, k == KEY_DELETE ? C_BG : C_CARD, 23);
        lv_obj_set_size(key, KEY_W, KEY_H);
        lv_obj_set_pos(key, CX - KEY_W / 2 + (col - 1) * (KEY_W + KEY_GAP), KEY_TOP + row * (KEY_H + KEY_GAP));
        char s[2] = { k == KEY_ZERO ? '0' : (char)('1' + k), 0 };
        lv_obj_t *label = k == KEY_DELETE ? text(key, LV_SYMBOL_BACKSPACE, &lv_font_montserrat_24, C_MUTED)
                                          : text(key, s, &lf_text_22, C_TEXT);
        lv_obj_center(label);
        code.keys[k] = key;
    }
    code_slots(C_CARD);
}

/* ================================================================ detail sheet */

static struct {
    lv_obj_t *root, *cover, *title, *meta, *button, *button_label, *remove, *remove_label, *progress;
    lv_img_dsc_t *cover_dsc;   /* rendered detail cover, freed when the sheet closes */
    bool open, has_play, detailed, removing, confirm_remove, pending;
    community_play_t play;
    int slot;                     /* installed slot, -1 when not installed */
    char name[64], project[33], version[33];
    uint32_t id, job, lookup_job;
    community_status_t lookup_error;
    bool lookup_requested, lookup_online;
    const play_icon_t *icon;
} detail;

static struct {
    community_play_t play;
    int release[APP_STORE_MAX], release_count;
    uint32_t job;
    bool pending, running, detached;
    const char *error;
} install;

static bool install_active(void) { return install.pending || install.running; }

static bool detail_installing(void) { return install_active() && detail.id == install.play.product_id; }

static bool detail_waiting(void) { return detail.open && detail.icon == home.placeholder && launcher_icon_pending(detail.id); }

static lv_obj_t *detail_cover(void) { return detail.cover; }

typedef enum { ACTION_OPEN, ACTION_INSTALL, ACTION_UPDATE, ACTION_WAIT } detail_action_t;

static detail_action_t detail_action(void) {
    /* The catalog names the firmware; its size and SHA-256 arrive with the detail, and an install needs both. */
    bool known = detail.has_play && detail.play.firmware_id && detail.play.size;
    bool update = detail.slot >= 0 && known && strcmp(detail.play.version, detail.version);
    if (detail.slot >= 0 && !update) return ACTION_OPEN;
    if (!known) return ACTION_WAIT;
    return update ? ACTION_UPDATE : ACTION_INSTALL;
}

static void detail_meta_default(void) {
    char size[16] = "", meta[128];
    const char *version = detail.has_play && detail.play.version[0] ? detail.play.version : detail.version;
    if (detail.has_play && detail.play.size) format_mb(size, sizeof size, detail.play.size);
    const char *category = detail.has_play ? detail.play.category : "";
    snprintf(meta, sizeof meta, "%s%s%s%s%s%s", version[0] ? "v" : "", version, size[0] ? " \xC2\xB7 " : "", size,
             category[0] ? " \xC2\xB7 " : "", category);
    lv_label_set_text(detail.meta, meta);
    lv_obj_set_style_text_color(detail.meta, lv_color_hex(C_MUTED), 0);
}

static void detail_button(const char *label, bool enabled) {
    lv_label_set_text(detail.button_label, label);
    lv_obj_set_style_bg_color(detail.button, lv_color_hex(enabled ? C_ACCENT : C_KEY), 0);
    lv_obj_set_style_text_color(detail.button_label, lv_color_hex(enabled ? C_WHITE : C_MUTED), 0);
}

static void detail_refresh(void) {
    if (!detail.open || detail_installing() || detail.removing) return;
    detail_meta_default();
    detail_action_t action = detail_action();
    if (install_active()) detail_button("Installing another app", false);
    else switch (action) {
    case ACTION_OPEN: detail_button("Open", true); break;
    case ACTION_UPDATE: detail_button("Update", true); break;
    case ACTION_INSTALL: detail_button(install.error && detail.id == install.play.product_id ? "Try again" : "Install", true); break;
    case ACTION_WAIT: {
        bool online = launcher_wifi_connected();
        bool retry = !detail.detailed && detail.lookup_error != COMMUNITY_OK && online;
        detail_button(detail.detailed ? "Unavailable" : !online ? "Offline" : retry ? "Try again" : "Loading", retry);
        if (retry) {
            lv_label_set_text(detail.meta, network_error(detail.lookup_error));
            lv_obj_set_style_text_color(detail.meta, lv_color_hex(C_RED), 0);
        }
        break;
    }
    }
    if (install.error && detail.id == install.play.product_id) {
        lv_label_set_text(detail.meta, install.error);
        lv_obj_set_style_text_color(detail.meta, lv_color_hex(C_RED), 0);
    }
    if (detail.slot >= 0 && !install_active()) lv_obj_clear_flag(detail.remove, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(detail.remove, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(detail.remove_label, detail.confirm_remove ? "Confirm remove" : "Remove");
    lv_obj_set_style_bg_color(detail.remove, lv_color_hex(detail.confirm_remove ? C_RED : C_CARD), 0);
    lv_obj_set_style_border_color(detail.remove, lv_color_hex(detail.confirm_remove ? C_RED : C_LINE), 0);
    lv_obj_set_style_text_color(detail.remove_label, lv_color_hex(detail.confirm_remove ? C_BG : C_TEXT), 0);
}

/* Show the play's 112 px cover: rendered from the cover on the badge, a lettered icon's own, or the
 * largest honeycomb size scaled up when the cover is not on the badge. */
static void detail_set_cover(void) {
    int64_t t0 = esp_timer_get_time();
    lv_img_dsc_t *built = detail.icon != home.placeholder && !detail.icon->cover.data ? launcher_cover_build(detail.id) : NULL;
    const lv_img_dsc_t *src = built ? built : detail.icon->cover.data ? &detail.icon->cover : &detail.icon->size[PLAY_ICON_SIZES - 1];
    lv_img_set_src(detail.cover, src);
    lv_img_set_zoom(detail.cover, src->header.w == PLAY_ICON_COVER ? LV_IMG_ZOOM_NONE : 256 * PLAY_ICON_COVER / src->header.w);
    lv_obj_align(detail.cover, LV_ALIGN_TOP_MID, 0, 62 + (PLAY_ICON_COVER - src->header.w) / 2);
    play_icon_cover_free(detail.cover_dsc);
    detail.cover_dsc = built;
    if (built) ESP_LOGI(TAG, "detail cover rendered in %d ms", (int)((esp_timer_get_time() - t0) / 1000));
}

static void detail_build(void) {
    detail.root = layer_open(LAYER_DETAIL);
    detail.open = true;
    detail.progress = ring(detail.root, 348, 6);
    arc_colors(detail.progress, C_CARD, LV_OPA_COVER, C_BRAND);
    lv_obj_add_flag(detail.progress, LV_OBJ_FLAG_HIDDEN);
    detail.cover = lv_img_create(detail.root);
    lv_obj_set_user_data(detail.cover, (void *)(intptr_t)-1);
    lv_obj_add_event_cb(detail.cover, shimmer_draw, LV_EVENT_DRAW_POST, NULL);
    detail_set_cover();
    detail.title = line(detail.root, detail.name, &lf_text_22, C_TEXT, 260, 194);
    detail.meta = line(detail.root, "", &lf_text_13, C_MUTED, 250, 221);
    detail.button = pill(detail.root, "", 168, 44, 258, &detail.button_label);
    detail.remove = pill(detail.root, "Remove", 144, 44, 310, &detail.remove_label);
    lv_obj_set_style_border_width(detail.remove, 1, 0);
    lv_obj_set_style_border_opa(detail.remove, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(detail.remove_label, &lf_text_15, 0);
    detail_refresh();
    install_poll();
}

static void detail_closed(void);

static void detail_open_item(const item_t *it) {
    detail_closed();
    detail.slot = it->slot;
    detail.id = it->id;
    detail.icon = it->icon;
    strlcpy(detail.name, it->name, sizeof detail.name);
    strlcpy(detail.project, it->project, sizeof detail.project);
    int app = it->slot >= 0 ? app_by_slot(it->slot) : -1;
    if (app >= 0) strlcpy(detail.version, home.apps[app].version, sizeof detail.version);
    if (it->entry >= 0) {
        detail.play = home.entries[it->entry].play;
        detail.has_play = true;
        detail.detailed = home.entries[it->entry].detailed;
        detail.lookup_requested = !detail.detailed;
    }
    detail_build();
    detail_lookup_poll(launcher_wifi_connected());
}

static void detail_open_play(const community_play_t *play) {
    detail_closed();
    detail.play = *play;
    detail.has_play = true;
    detail.detailed = true;
    detail.slot = -1;
    detail.id = play->product_id;
    detail.icon = icon_for(play->product_id);
    strlcpy(detail.name, play->name, sizeof detail.name);
    strlcpy(detail.project, play->project, sizeof detail.project);
    for (int i = 0; i < home.app_count; i++) {
        const app_info_t *a = &home.apps[i];
        if ((a->play_id && a->play_id == play->product_id) || (play->project[0] && !strcmp(a->project, play->project))) {
            detail.slot = a->slot;
            strlcpy(detail.version, a->version, sizeof detail.version);
        }
    }
    detail_build();
}

static void detail_closed(void) {
    if (detail.open && detail_installing()) install.detached = true;
    /* The sheet's objects are deleted right after this, before anything draws again. */
    play_icon_cover_free(detail.cover_dsc);
    memset(&detail, 0, sizeof detail);
}

static void detail_start_install(const int *release, int count) {
    if (install_active()) return;
    install.play = detail.play;
    install.release_count = count;
    if (count) memcpy(install.release, release, count * sizeof *release);
    install.pending = true;
    install.detached = false;
    install.error = NULL;
    detail.confirm_remove = false;
    fast_ring_angles(detail.progress, 0, 0);
    install_poll();
}

/** Report the current app storage state when an action needs a ready store. */
static const char *store_unavailable_text(void) {
    switch (app_store_state()) {
    case APP_STORE_LOADING: return "Preparing storage...";
    case APP_STORE_MIGRATION_FAILED: return "Storage repair paused. Restart to retry.";
    default: return storage_error(APP_ERR_LAYOUT);
    }
}

static void detail_install(void) {
    if (app_store_state() != APP_STORE_READY) {
        lv_label_set_text(detail.meta, store_unavailable_text());
        lv_obj_set_style_text_color(detail.meta, lv_color_hex(C_RED), 0);
        return;
    }
    int release[1] = { detail.slot };
    int count = detail.slot >= 0 ? 1 : 0;   /* an update replaces the installed version, keeping its data */
    if (app_store_fits(detail.play.size, release, count)) detail_start_install(release, count);
    else replace_open(detail.play.size, detail.slot, detail.name, false);
}

static void detail_fail(const char *message) {
    detail.removing = false;
    lv_obj_add_flag(detail.progress, LV_OBJ_FLAG_HIDDEN);
    /* Replaced apps may already be gone. */
    market_rebuild(true);
    int app = -1;
    for (int i = 0; i < home.app_count; i++)
        if (home.apps[i].slot == detail.slot) app = i;
    if (app < 0) { detail.slot = -1; detail.version[0] = 0; }
    detail_refresh();
    lv_label_set_text(detail.meta, message);
    lv_obj_set_style_text_color(detail.meta, lv_color_hex(C_RED), 0);
}

static void detail_poll(void) {
    if (!detail.open || !detail.removing) return;
    launcher_job_status_t st;
    if (detail.pending) {
        launcher_job_status(&st);
        if (launcher_job_uninstall(&detail.slot, 1)) { detail.pending = false; detail.job = st.sequence + 1; }
        return;
    }
    if (!launcher_job_result(detail.job, &st)) return;
    detail.removing = false;
    if (st.phase == JOB_SUCCEEDED) { market_rebuild(true); layer_close_top(true); }
    else detail_fail(storage_error(st.problem));
}

static void detail_lookup_poll(bool online) {
    if (!detail.open || !detail.has_play || detail.play.code[0] || detail.removing || detail_installing()) return;
    if (detail.lookup_online != online) {
        detail.lookup_online = online;
        detail_refresh();
    }
    launcher_job_status_t st;
    if (detail.lookup_job && launcher_job_result(detail.lookup_job, &st)) {
        detail.lookup_job = 0;
        if (st.network == COMMUNITY_OK || st.network == COMMUNITY_NOT_FOUND) {
            if (st.play.product_id == detail.id) detail.play = st.play;
            detail.detailed = true;
        } else detail.lookup_error = st.network;
        detail_refresh();
    }
    if (online && detail.lookup_requested && !detail.lookup_job && !detail.detailed && !install_active()) {
        launcher_job_status(&st);
        if (launcher_job_detail(detail.id)) {
            detail.lookup_requested = false;
            detail.lookup_job = st.sequence + 1;
        }
    }
}

static void install_poll(void) {
    if (!install_active()) return;
    bool attached = detail.open && detail.id == install.play.product_id;
    if (attached && lv_obj_has_flag(detail.progress, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_add_flag(detail.remove, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(detail.progress, LV_OBJ_FLAG_HIDDEN);
        detail_button("Installing", false);
        lv_obj_set_style_text_color(detail.meta, lv_color_hex(C_MUTED), 0);
    }
    launcher_job_status_t st;
    if (install.pending) {
        launcher_job_status(&st);
        if (launcher_job_install(&install.play, install.release, install.release_count)) {
            install.pending = false;
            install.running = true;
            install.job = st.sequence + 1;
        }
        if (attached && strcmp(lv_label_get_text(detail.meta), "Starting...")) lv_label_set_text(detail.meta, "Starting...");
        return;
    }
    if (!launcher_job_result(install.job, &st)) {
        if (!attached) return;
        launcher_job_status(&st);
        if (st.sequence != install.job) return;
        char meta[64], got[16], total[16];
        switch (st.step) {
        case JOB_STEP_PREPARE: strcpy(meta, "Starting..."); break;
        case JOB_STEP_REMOVE: snprintf(meta, sizeof meta, "Removing %d app%s...", install.release_count, install.release_count == 1 ? "" : "s"); break;
        case JOB_STEP_DOWNLOAD:
            format_mb(got, sizeof got, st.received);
            format_mb(total, sizeof total, st.total);
            snprintf(meta, sizeof meta, "%d%%  \xC2\xB7  %s of %s", st.total ? (int)(100.0 * st.received / st.total) : 0, got, total);
            break;
        case JOB_STEP_VERIFY: strcpy(meta, "Checking..."); break;
        }
        if (strcmp(lv_label_get_text(detail.meta), meta)) lv_label_set_text(detail.meta, meta);
        uint16_t end = st.total ? (uint16_t)(360ULL * st.received / st.total) : 0;
        if (end != fast_ring_end(detail.progress)) fast_ring_angles(detail.progress, 0, end);
        return;
    }
    ESP_LOGI(TAG, "job %u finished: phase %d, network %d, storage %d", (unsigned)st.sequence, st.phase, st.network, st.problem);
    install.running = false;
    if (st.phase == JOB_FAILED) {
        install.error = st.problem != APP_OK ? storage_error(st.problem) : network_error(st.network);
        if (attached) detail_fail(install.error);
        else if (detail.open) detail_refresh();
        return;
    }
    if (attached) {
        detail.play = install.play;
        detail.has_play = detail.detailed = true;
        detail.lookup_requested = false;
        detail.slot = st.installed.slot;
        strlcpy(detail.project, st.installed.project, sizeof detail.project);
        strlcpy(detail.version, st.installed.version, sizeof detail.version);
        lv_obj_add_flag(detail.progress, LV_OBJ_FLAG_HIDDEN);
        detail_refresh();
        if (install.detached) lv_label_set_text(detail.meta, "Installed");
        if (!install.detached && home.depth && top_kind() == LAYER_DETAIL && !home.layer_moving && !touch.down)
            launch(st.installed.slot, st.installed.project, detail.icon->average, 62 + PLAY_ICON_COVER / 2);
    } else if (detail.open) detail_refresh();
}

static void detail_tap(lv_point_t p) {
    if (install_active() || detail.removing) return;
    if (in_rect(p, detail.button, 6)) {
        detail.confirm_remove = false;
        switch (detail_action()) {
        case ACTION_OPEN: launch(detail.slot, detail.project, detail.icon->average, 62 + PLAY_ICON_COVER / 2); break;
        case ACTION_INSTALL:
        case ACTION_UPDATE: detail_install(); break;
        case ACTION_WAIT:
            if (!detail.detailed && detail.lookup_error != COMMUNITY_OK && launcher_wifi_connected()) {
                detail.lookup_error = COMMUNITY_OK;
                detail.lookup_requested = true;
                detail_lookup_poll(true);
            }
            break;
        }
        detail_refresh();
    } else if (detail.slot >= 0 && in_rect(p, detail.remove, 0)) {
        if (!detail.confirm_remove) { detail.confirm_remove = true; detail_refresh(); return; }
        detail.confirm_remove = false;
        detail.removing = true;
        detail.pending = true;
        lv_obj_add_flag(detail.remove, LV_OBJ_FLAG_HIDDEN);
        detail_button("Removing", false);
        detail_poll();
    } else if (detail.confirm_remove) {
        detail.confirm_remove = false;
        detail_refresh();
    }
}

/* ================================================================ launcher update state */

/* Automatic checks, the update page over the home screen, and the check from settings. */
static struct {
    update_view_t view;
    bool active;                  /* the update page is shown; touches are ignored */
    lv_timer_t *timer;            /* eases the shown progress toward `target` */
    int shown, target;            /* permille */
    char stage[48], detail[48];
    uint32_t check_job, job;      /* sequences of the running check and update; 0 = none */
    bool manual, want_manual;     /* the settings button asked for the running or next check */
    bool ready;                   /* a newer launcher that fits waits for an idle cover */
    community_play_t latest;
    int64_t next_check, last_touch, restart_at, failed_at;
} upd;

static bool update_start(const int *release, int count);

/* ================================================================ replace panel */

#define ROW_H 56
#define LIST_X 50
#define LIST_Y 96
#define LIST_W 260
#define LIST_H 166

/* What the app list is for: room for a play, room for a launcher update, or removing apps from settings. */
typedef enum { REP_INSTALL, REP_UPDATE, REP_MANAGE } rep_mode_t;

static struct {
    lv_obj_t *root, *list, *inner, *checks[APP_STORE_MAX], *sub, *meter, *meter_fill, *button, *button_label;
    int order[APP_STORE_MAX], count;
    bool chosen[APP_STORE_MAX];
    float scroll, scroll0, max_scroll;
    bool dragging, fits, impossible;
    rep_mode_t mode;
    uint32_t size;                /* image bytes that must fit; 0 when managing */
    int keep;                     /* slot released with the chosen apps (the play's old version), or -1 */
    char name[64];
    /* Managing: the remove button asks once, then the chosen apps are removed in one job. */
    bool confirm, removing, pending;
    int release[APP_STORE_MAX], release_count;
    uint32_t job;
} rep;

static void settings_storage(const char *note, uint32_t color);

static void manage_update(int chosen, uint32_t freed);

static void replace_update(void) {
    int release[APP_STORE_MAX + 1], n = 0;
    uint32_t freed = 0;
    if (rep.keep >= 0) release[n++] = rep.keep;
    int chosen = 0;
    for (int i = 0; i < rep.count; i++) {
        if (!rep.chosen[i]) continue;
        const app_info_t *a = &home.apps[rep.order[i]];
        release[n++] = a->slot;
        freed += a->size;
        chosen++;
    }
    for (int i = 0; i < rep.count; i++) {
        lv_obj_t *c = rep.checks[i];
        lv_obj_set_style_bg_opa(c, rep.chosen[i] ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_color(c, lv_color_hex(rep.chosen[i] ? C_BRAND : C_LINE), 0);
    }
    if (rep.mode == REP_MANAGE) { manage_update(chosen, freed); return; }
    rep.fits = app_store_fits(rep.size, release, n);
    uint32_t need = app_store_slot_bytes(rep.size), have = home.space.largest + freed;
    float ratio = rep.fits ? 1 : clampf((float)have / need, 0, 0.97f);
    lv_obj_set_width(rep.meter_fill, (lv_coord_t)(180 * ratio));
    lv_obj_set_style_bg_color(rep.meter_fill, lv_color_hex(rep.fits ? C_GREEN : C_BRAND), 0);
    char sub[80], mb[16];
    if (rep.impossible) strcpy(sub, "Too large for this badge");
    else if (rep.fits) snprintf(sub, sizeof sub, "Room for %s", rep.name);
    else { format_mb(mb, sizeof mb, need > have ? need - have : 0); snprintf(sub, sizeof sub, "Choose apps to free %s", mb); }
    lv_label_set_text(rep.sub, sub);
    char label[32];
    if (rep.mode == REP_UPDATE) strcpy(label, chosen ? "Remove & update" : "Choose apps");
    else if (chosen == rep.count && chosen > 1) strcpy(label, "Replace all");
    else snprintf(label, sizeof label, chosen ? "Replace %d app%s" : "Choose apps", chosen, chosen == 1 ? "" : "s");
    lv_label_set_text(rep.button_label, label);
    bool enabled = rep.fits && chosen > 0;
    lv_obj_set_style_bg_color(rep.button, lv_color_hex(enabled ? C_ACCENT : C_KEY), 0);
    lv_obj_set_style_text_color(rep.button_label, lv_color_hex(enabled ? C_WHITE : C_MUTED), 0);
}

static int by_opened(const void *a, const void *b) {
    int64_t x = launch_history_get(home.apps[*(const int *)a].project), y = launch_history_get(home.apps[*(const int *)b].project);
    return x < y ? -1 : x > y ? 1 : 0;
}

static void opened_text(char *out, size_t cap, int64_t opened) {
    time_t now = time(NULL);
    if (!opened) { snprintf(out, cap, "never opened"); return; }
    if (opened == 1 || now < 1704067200) { snprintf(out, cap, "opened before"); return; }
    int64_t days = (now - opened) / 86400;
    if (days <= 0) snprintf(out, cap, "opened today");
    else if (days == 1) snprintf(out, cap, "opened yesterday");
    else snprintf(out, cap, "opened %d days ago", (int)days);
}

/* The sheet shared by every mode: title, status line, the apps opened longest ago first, meter and button. */
static void rep_build(const char *title) {
    for (int i = 0; i < home.app_count; i++)
        if (home.apps[i].slot != rep.keep) rep.order[rep.count++] = i;
    qsort(rep.order, rep.count, sizeof *rep.order, by_opened);
    rep.root = layer_open(LAYER_REPLACE);
    line(rep.root, title, &lf_text_18, C_TEXT, 220, 52);
    rep.sub = line(rep.root, "", &lf_text_13, C_MUTED, 240, 76);
    rep.list = plain(rep.root);
    lv_obj_set_pos(rep.list, LIST_X, LIST_Y);
    lv_obj_set_size(rep.list, LIST_W, LIST_H);
    rep.inner = plain(rep.list);
    lv_obj_set_size(rep.inner, LIST_W, rep.count * ROW_H);
    for (int i = 0; i < rep.count; i++) {
        const app_info_t *a = &home.apps[rep.order[i]];
        lv_obj_t *row = plain(rep.inner);
        lv_obj_set_size(row, LIST_W, ROW_H);
        lv_obj_set_pos(row, 0, i * ROW_H);
        lv_obj_t *check = plain(row);
        lv_obj_set_size(check, 20, 20);
        lv_obj_align(check, LV_ALIGN_LEFT_MID, 4, 0);
        lv_obj_set_style_radius(check, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(check, 2, 0);
        lv_obj_set_style_border_opa(check, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(check, lv_color_hex(C_BRAND), 0);
        rep.checks[i] = check;
        int entry = entry_for_app(a);
        uint32_t id = entry >= 0 ? home.entries[entry].play.product_id : a->play_id;
        const char *title = entry >= 0 ? home.entries[entry].play.name : a->title[0] ? a->title : a->project;
        lv_obj_t *icon = lv_img_create(row);
        lv_img_set_src(icon, play_icon_pick(icon_for(id), 40));
        lv_obj_align(icon, LV_ALIGN_LEFT_MID, 34, 0);
        lv_obj_t *name = text(row, title, &lf_text_15, C_TEXT);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_set_width(name, LIST_W - 86);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 84, -9);
        char mb[16], when[32], sub[56];
        format_mb(mb, sizeof mb, a->size);
        opened_text(when, sizeof when, launch_history_get(a->project));
        snprintf(sub, sizeof sub, "%s \xC2\xB7 %s", mb, when);
        lv_obj_t *s = text(row, sub, &lf_text_13, C_FAINT);
        lv_obj_align(s, LV_ALIGN_LEFT_MID, 84, 10);
    }
    rep.max_scroll = rep.count * ROW_H > LIST_H ? rep.count * ROW_H - LIST_H : 0;
    rep.meter = box(rep.root, C_CARD, 3);
    lv_obj_set_size(rep.meter, 180, 6);
    lv_obj_align(rep.meter, LV_ALIGN_CENTER, 0, 274 - CY);
    rep.meter_fill = box(rep.meter, C_BRAND, 3);
    lv_obj_set_size(rep.meter_fill, 0, 6);
    rep.button = pill(rep.root, "", 168, 44, 306, &rep.button_label);
}

static void replace_open(uint32_t size, int keep, const char *name, bool update) {
    memset(&rep, 0, sizeof rep);
    rep.size = size;
    rep.keep = keep;
    rep.mode = update ? REP_UPDATE : REP_INSTALL;
    strlcpy(rep.name, name, sizeof rep.name);
    rep_build(update ? "Free space" : "Badge is full");
    /* Suggest the apps opened longest ago until the new one fits. */
    int release[APP_STORE_MAX + 1], n = 0;
    if (rep.keep >= 0) release[n++] = rep.keep;
    for (int i = 0; i < rep.count; i++) release[n++] = home.apps[rep.order[i]].slot;
    rep.impossible = !app_store_fits(rep.size, release, n);
    n = rep.keep >= 0 ? 1 : 0;
    for (int i = 0; i < rep.count && !rep.impossible; i++) {
        if (app_store_fits(rep.size, release, n)) break;
        rep.chosen[i] = true;
        release[n++] = home.apps[rep.order[i]].slot;
    }
    replace_update();
}

/* Managing: the meter shows space in use, shrinking by what the chosen apps free. */
static void manage_update(int chosen, uint32_t freed) {
    uint32_t used = home.space.pool - home.space.free;
    used = freed < used ? used - freed : 0;
    lv_obj_set_width(rep.meter_fill, (lv_coord_t)(home.space.pool ? 180ULL * used / home.space.pool : 0));
    lv_obj_set_style_bg_color(rep.meter_fill, lv_color_hex(chosen ? C_GREEN : C_BRAND), 0);
    char sub[80], mb[16], label[32];
    if (!rep.count) strcpy(sub, "No apps installed");
    else if (rep.removing) snprintf(sub, sizeof sub, "Removing %d app%s...", rep.release_count, rep.release_count == 1 ? "" : "s");
    else if (chosen) { format_mb(mb, sizeof mb, freed); snprintf(sub, sizeof sub, "Frees %s", mb); }
    else { format_mb(mb, sizeof mb, home.space.free); snprintf(sub, sizeof sub, "%s free \xC2\xB7 choose apps to remove", mb); }
    lv_label_set_text(rep.sub, sub);
    lv_obj_set_style_text_color(rep.sub, lv_color_hex(C_MUTED), 0);
    uint32_t bg = C_KEY, fg = C_MUTED;
    if (rep.removing) strcpy(label, "Removing...");
    else if (!chosen) strcpy(label, "Choose apps");
    else if (rep.confirm) { strcpy(label, "Tap to confirm"); bg = C_RED; fg = C_WHITE; }
    else { snprintf(label, sizeof label, "Remove %d app%s", chosen, chosen == 1 ? "" : "s"); bg = C_ACCENT; fg = C_WHITE; }
    lv_label_set_text(rep.button_label, label);
    lv_obj_set_style_bg_color(rep.button, lv_color_hex(bg), 0);
    lv_obj_set_style_text_color(rep.button_label, lv_color_hex(fg), 0);
}

/* The app manager opened from settings; apps are removed with their data. */
static void manage_open(void) {
    memset(&rep, 0, sizeof rep);
    rep.mode = REP_MANAGE;
    rep.keep = -1;
    rep_build("Apps");
    if (!rep.count) {
        lv_obj_add_flag(rep.button, LV_OBJ_FLAG_HIDDEN);
        line(rep.root, "Install apps from the home screen", &lf_text_15, C_FAINT, 220, 180);
    }
    replace_update();
}

static void manage_tap_button(void) {
    if (rep.removing) return;
    int n = 0;
    for (int i = 0; i < rep.count; i++) if (rep.chosen[i]) rep.release[n++] = home.apps[rep.order[i]].slot;
    if (!n) return;
    if (!rep.confirm) { rep.confirm = true; replace_update(); return; }
    rep.confirm = false;
    rep.release_count = n;
    rep.removing = rep.pending = true;
    replace_update();
}

/* Start the removal once the worker is free, show progress, then close the sheet and report in settings. */
static void manage_poll(void) {
    if (!rep.root || rep.mode != REP_MANAGE || !rep.removing) return;
    launcher_job_status_t st;
    if (rep.pending) {
        launcher_job_status(&st);
        if (launcher_job_uninstall(rep.release, rep.release_count)) { rep.pending = false; rep.job = st.sequence + 1; }
        return;
    }
    if (!launcher_job_result(rep.job, &st)) {
        launcher_job_status(&st);
        if (st.sequence != rep.job) return;
        char sub[48];
        snprintf(sub, sizeof sub, "Removing %u of %d...", (unsigned)(st.received + 1 > (uint32_t)rep.release_count ? rep.release_count : st.received + 1),
                 rep.release_count);
        if (strcmp(lv_label_get_text(rep.sub), sub)) lv_label_set_text(rep.sub, sub);
        return;
    }
    ESP_LOGI(TAG, "removed %u of %d apps: storage %d", (unsigned)st.received, rep.release_count, st.problem);
    rep.removing = false;
    market_rebuild(true);
    char note[48];
    if (st.phase == JOB_SUCCEEDED) {
        snprintf(note, sizeof note, "Removed %d app%s", rep.release_count, rep.release_count == 1 ? "" : "s");
        settings_storage(note, C_GREEN);
    } else {
        settings_storage(storage_error(st.problem), C_RED);
    }
    layer_close_top(true);
}

static void replace_closed(void) {
    lv_anim_del(&rep.scroll0, NULL);
    memset(&rep, 0, sizeof rep);
}

static void replace_move(lv_point_t p) {
    float dy = (float)(p.y - touch.p0.y);
    if (!rep.dragging && fabsf(dy) > TAP_SLOP && fabsf(dy) > fabsf((float)(p.x - touch.p0.x)) && in_rect(touch.p0, rep.list, 0)) {
        rep.dragging = true;
        rep.scroll0 = rep.scroll;
    }
    if (!rep.dragging) return;
    float s = rep.scroll0 - dy;
    if (s < 0) s *= 0.3f;
    if (s > rep.max_scroll) s = rep.max_scroll + (s - rep.max_scroll) * 0.3f;
    rep.scroll = s;
    lv_obj_set_y(rep.inner, (lv_coord_t)-s);
}

static void list_exec(void *var, int32_t v) {
    (void)var;
    rep.scroll = (float)v;
    lv_obj_set_y(rep.inner, (lv_coord_t)-v);
}

static void replace_release(lv_point_t p) {
    if (rep.dragging) {
        rep.dragging = false;
        float target = clampf(rep.scroll - touch.vy * 160.0f, 0, rep.max_scroll);
        anim_run(&rep.scroll0, list_exec, (int32_t)rep.scroll, (int32_t)target, 320, lv_anim_path_ease_out, NULL);
        return;
    }
    if (touch.moved) return;
    if (rep.removing) return;
    if (in_rect(p, rep.list, 0)) {
        int i = (int)((p.y - LIST_Y + rep.scroll) / ROW_H);
        if (i >= 0 && i < rep.count) { rep.chosen[i] = !rep.chosen[i]; rep.confirm = false; replace_update(); }
        return;
    }
    if (rep.mode == REP_MANAGE) {
        if (in_rect(p, rep.button, 6)) manage_tap_button();
        else if (rep.confirm) { rep.confirm = false; replace_update(); }
        return;
    }
    if (in_rect(p, rep.button, 6)) {
        int release[APP_STORE_MAX + 1], n = 0, chosen = 0;
        if (rep.keep >= 0) release[n++] = rep.keep;
        for (int i = 0; i < rep.count; i++) if (rep.chosen[i]) { release[n++] = home.apps[rep.order[i]].slot; chosen++; }
        if (!rep.fits || !chosen) return;
        if (rep.mode == REP_UPDATE) { update_start(release, n); return; }
        layer_close_top(true);
        detail_start_install(release, n);
    }
}

/* ================================================================ settings */

typedef enum { UPDATE_POWER_OK, UPDATE_POWER_LOW, UPDATE_POWER_UNKNOWN } update_power_t;

/* Whether the battery can carry a download and install: always on USB power, otherwise a level read
 * now of at least CONFIG_LAUNCHER_UPDATE_MIN_BATTERY. An unreadable battery never passes. */
static update_power_t update_power(void) {
    if (sdgoods_cc_bat_charging()) return UPDATE_POWER_OK;
    int battery = sdgoods_cc_bat_read(NULL);
    if (battery < 0) return UPDATE_POWER_UNKNOWN;
    return battery >= CONFIG_LAUNCHER_UPDATE_MIN_BATTERY ? UPDATE_POWER_OK : UPDATE_POWER_LOW;
}

typedef enum { FW_IDLE, FW_CHECKING, FW_NOTE } fw_state_t;

static struct {
    lv_obj_t *root, *wifi_button, *fw_label, *fw_button, *fw_glyph, *fw_spin, *fw_hint, *apps_label, *apps_button;
    fw_state_t fw;
    bool fw_ok;                   /* the last note was a success ("Up to date") */
    update_power_t fw_power;      /* battery verdict behind the hint; anything but OK disables the button */
    int64_t fw_power_at;          /* when the verdict was last read */
    int64_t fw_until;             /* when a FW_NOTE returns to the version */
    int64_t apps_until;           /* when a storage note returns to the app count */
} settings;

static void spin_exec(void *var, int32_t v) { fast_ring_angles(var, (uint16_t)v, (uint16_t)((v + 110) % 360)); }

static void settings_fw_button(void);

/* The firmware row: the version, "Checking..." with a spinning button, or a three-second note. */
static void settings_fw(fw_state_t state, const char *note, uint32_t color, bool ok) {
    if (!settings.root) return;
    settings.fw = state;
    settings.fw_until = state == FW_NOTE ? now_ms() + 3000 : 0;
    char version[48];
    if (state == FW_IDLE) {
        snprintf(version, sizeof version, "Launcher %s", esp_app_get_description()->version);
        note = version;
        color = C_TEXT;
    }
    lv_label_set_text(settings.fw_label, note);
    lv_obj_set_style_text_color(settings.fw_label, lv_color_hex(color), 0);
    lv_anim_del(settings.fw_spin, spin_exec);
    bool spinning = state == FW_CHECKING;
    if (spinning) {
        lv_obj_add_flag(settings.fw_glyph, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(settings.fw_spin, LV_OBJ_FLAG_HIDDEN);
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, settings.fw_spin);
        lv_anim_set_exec_cb(&a, spin_exec);
        lv_anim_set_values(&a, 0, 359);
        lv_anim_set_time(&a, 900);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_start(&a);
    } else {
        lv_obj_add_flag(settings.fw_spin, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(settings.fw_glyph, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(settings.fw_glyph, ok ? LV_SYMBOL_OK : LV_SYMBOL_REFRESH);
    }
    settings.fw_ok = ok;
    settings_fw_button();
}

/* Button colors: brand while checking, green after "Up to date", grey and inert without enough battery. */
static void settings_fw_button(void) {
    bool spinning = settings.fw == FW_CHECKING, off = !spinning && settings.fw_power != UPDATE_POWER_OK;
    if (!spinning) lv_obj_set_style_text_color(settings.fw_glyph, lv_color_hex(off ? C_LINE : settings.fw_ok ? C_GREEN : C_BRAND), 0);
    lv_obj_set_style_border_color(settings.fw_button, lv_color_hex(spinning ? C_BRAND : off ? C_KEY : settings.fw_ok ? C_GREEN : C_LINE), 0);
}

/* The line under the firmware row: the battery rule while updates are allowed, the reason while not. */
static void settings_fw_power(void) {
    if (!settings.root) return;
    settings.fw_power_at = now_ms();
    update_power_t power = update_power();
    char s[64];
    uint32_t color = C_BRAND_TEXT;
    if (power == UPDATE_POWER_OK) {
        snprintf(s, sizeof s, "Updates need %d%% battery or USB power", CONFIG_LAUNCHER_UPDATE_MIN_BATTERY);
        color = C_FAINT;
    } else if (power == UPDATE_POWER_LOW) {
        snprintf(s, sizeof s, "Battery %d%% \xC2\xB7 charge to %d%% to update", sdgoods_cc_bat_read(NULL), CONFIG_LAUNCHER_UPDATE_MIN_BATTERY);
    } else {
        snprintf(s, sizeof s, "Battery unknown \xC2\xB7 plug in USB to update");
    }
    if (strcmp(lv_label_get_text(settings.fw_hint), s)) {
        lv_label_set_text(settings.fw_hint, s);
        lv_obj_set_style_text_color(settings.fw_hint, lv_color_hex(color), 0);
    }
    if (power != settings.fw_power) {
        settings.fw_power = power;
        settings_fw_button();
    }
}

/* A settings row: a value label beside a round 44 px button holding `glyph`. */
static void settings_row(lv_coord_t cy, lv_obj_t **label, lv_obj_t **button, const char *glyph, lv_obj_t **glyph_out) {
    lv_obj_t *row = plain(settings.root);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);
    lv_obj_align(row, LV_ALIGN_CENTER, 0, cy - CY);
    *label = text(row, "", &lf_text_18, C_TEXT);
    lv_obj_set_style_max_width(*label, 200, 0);
    lv_label_set_long_mode(*label, LV_LABEL_LONG_DOT);
    *button = box(row, C_CARD, LV_RADIUS_CIRCLE);
    lv_obj_set_size(*button, 44, 44);
    lv_obj_set_style_border_width(*button, 2, 0);
    lv_obj_set_style_border_opa(*button, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(*button, lv_color_hex(C_LINE), 0);
    lv_obj_t *g = text(*button, glyph, &lv_font_montserrat_24, C_BRAND);
    lv_obj_center(g);
    if (glyph_out) *glyph_out = g;
}

/* The storage row: installed apps and free space, or a three-second note after removing apps. */
static void settings_storage(const char *note, uint32_t color) {
    if (!settings.root) return;
    char s[64], mb[16];
    settings.apps_until = note ? now_ms() + 3000 : 0;
    if (!note) {
        color = C_TEXT;
        if (!home.space.pool) note = "Unavailable";
        else {
            format_mb(mb, sizeof mb, home.space.free);
            snprintf(s, sizeof s, "%d app%s \xC2\xB7 %s free", home.app_count, home.app_count == 1 ? "" : "s", mb);
            note = s;
        }
    }
    lv_label_set_text(settings.apps_label, note);
    lv_obj_set_style_text_color(settings.apps_label, lv_color_hex(color), 0);
}

static void settings_open(void) {
    settings.root = layer_open(LAYER_SETTINGS);
    line(settings.root, "Settings", &lf_text_18, C_TEXT, 200, 50);
    char ssid[33];
    launcher_wifi_ssid(ssid, sizeof ssid);
    line(settings.root, "WI-FI", &lf_text_13, C_FAINT, 200, 80);
    line(settings.root, ssid[0] ? ssid : "Not connected", &lf_text_18, C_TEXT, 240, 102);
    line(settings.root, "APPS", &lf_text_13, C_FAINT, 200, 130);
    settings_row(157, &settings.apps_label, &settings.apps_button, LV_SYMBOL_LIST, NULL);
    settings_storage(NULL, 0);
    line(settings.root, "FIRMWARE", &lf_text_13, C_FAINT, 200, 195);
    settings_row(222, &settings.fw_label, &settings.fw_button, LV_SYMBOL_REFRESH, &settings.fw_glyph);
    settings.fw_spin = ring(settings.fw_button, 30, 3);
    arc_colors(settings.fw_spin, C_KEY, LV_OPA_COVER, C_BRAND);
    settings.fw_hint = line(settings.root, "", &lf_text_13, C_FAINT, 280, 259);
    settings.fw_power = UPDATE_POWER_OK;
    settings_fw_power();
    settings.wifi_button = pill(settings.root, "Change Wi-Fi", 176, 46, 298, NULL);
    if (upd.check_job && upd.manual) settings_fw(FW_CHECKING, "Checking...", C_MUTED, false);
    else settings_fw(FW_IDLE, NULL, 0, false);
}

static void settings_closed(void) {
    if (settings.fw_spin) lv_anim_del(settings.fw_spin, spin_exec);
    memset(&settings, 0, sizeof settings);
    upd.want_manual = false;
    upd.manual = false;
}

static void update_check_start(bool manual) {
    if (upd.check_job) { upd.manual |= manual; return; }
    launcher_job_status_t st;
    launcher_job_status(&st);
    if (!launcher_job_update_check()) { upd.want_manual |= manual; return; }
    upd.check_job = st.sequence + 1;
    upd.manual = manual;
    upd.want_manual = false;
    upd.next_check = now_ms() + (int64_t)CONFIG_LAUNCHER_UPDATE_CHECK_MIN * 60000;
}

static void update_check_now(void) {
    if (settings.fw == FW_CHECKING) return;
    if (!launcher_wifi_connected()) { settings_fw(FW_NOTE, "Connect Wi-Fi first", C_BRAND_TEXT, false); return; }
    settings_fw(FW_CHECKING, "Checking...", C_MUTED, false);
    update_check_start(true);
}

/* Answer the settings button: update now, make room first, or say why not. */
static void update_manual_result(const launcher_job_status_t *st) {
    bool newer = st->phase == JOB_SUCCEEDED && st->update_newer;
    update_power_t power = update_power();
    if (st->phase != JOB_SUCCEEDED && st->network != COMMUNITY_NOT_FOUND) {
        settings_fw(FW_NOTE, st->network == COMMUNITY_OFFLINE ? "No internet. Try again." : "Couldn't check. Try again.", C_RED, false);
    } else if (!newer) {
        settings_fw(FW_NOTE, "Up to date", C_GREEN, true);
    } else if (power == UPDATE_POWER_UNKNOWN) {
        settings_fw(FW_NOTE, "Plug in USB to update", C_BRAND_TEXT, false);
    } else if (power == UPDATE_POWER_LOW) {
        char note[40];
        snprintf(note, sizeof note, "Charge to %d%% to update", CONFIG_LAUNCHER_UPDATE_MIN_BATTERY);
        settings_fw(FW_NOTE, note, C_BRAND_TEXT, false);
    } else if (st->update_fits) {
        if (!update_start(NULL, 0)) settings_fw(FW_NOTE, "Busy. Try again.", C_BRAND_TEXT, false);
    } else {
        char name[64];
        snprintf(name, sizeof name, "Launcher %s", st->play.version);
        settings_fw(FW_NOTE, "Needs more space", C_BRAND_TEXT, false);
        replace_open(st->play.size, -1, name, true);
    }
}

/* Leave home for Wi-Fi setup. This runs inside the home touch handler, so deletion is deferred. */
static void home_leave_for_setup(void) {
    layers_clear();
    lv_anim_del(&anim_tag_open, NULL);
    lv_anim_del(&anim_tag_snap, NULL);
    lv_anim_del(&anim_tag_count, NULL);
    lv_obj_t *old = home.screen;
    free(home.entries);
    free(home.apps);
    free(home.items);
    memset(&home, 0, sizeof home);
    setup_show();
    lv_obj_del_async(old);
}

static void settings_tap(lv_point_t p) {
    if (install_active()) { settings_storage("An app is installing", C_BRAND_TEXT); return; }
    if (in_rect(p, settings.fw_button, 10)) {
        if (settings.fw_power == UPDATE_POWER_OK) update_check_now();
        return;
    }
    if (in_rect(p, settings.apps_button, 10) || in_rect(p, settings.apps_label, 8)) {
        if (app_store_state() == APP_STORE_READY) manage_open();
        else settings_storage(store_unavailable_text(), C_RED);
        return;
    }
    if (!in_rect(p, settings.wifi_button, 6)) return;
    /* The saved network stays until a new one connects, so leaving setup keeps it. */
    home_leave_for_setup();
}

/* ================================================================ launcher update page */

#define UPDATE_RETRY_MS (30 * 60000)

static void update_tick(lv_timer_t *timer) {
    (void)timer;
    if (!upd.active || upd.failed_at || upd.shown == upd.target) return;
    int step = (upd.target - upd.shown) / 5;
    upd.shown += step ? step : upd.target > upd.shown ? 1 : -1;
    update_view_progress(&upd.view, upd.shown, upd.stage, upd.detail);
}

/* Start downloading `upd.latest` after removing the apps in `release`; the page covers the home screen.
 * @returns False while the worker is busy. */
static bool update_start(const int *release, int count) {
    launcher_job_status_t st;
    launcher_job_status(&st);
    if (!launcher_job_update(&upd.latest, release, count)) return false;
    upd.job = st.sequence + 1;
    upd.ready = false;
    launcher_ui_home();
    update_view_create(&upd.view, home.screen);
    upd.active = true;
    upd.shown = upd.target = 0;
    upd.failed_at = upd.restart_at = 0;
    snprintf(upd.stage, sizeof upd.stage, "Downloading %s", upd.latest.version);
    upd.detail[0] = 0;
    update_view_progress(&upd.view, 0, upd.stage, upd.detail);
    upd.timer = lv_timer_create(update_tick, 33, NULL);
    ESP_LOGI(TAG, "launcher update to %s started", upd.latest.version);
    return true;
}

static void update_page_close(void) {
    if (upd.timer) lv_timer_del(upd.timer);
    if (upd.view.root) lv_obj_del(upd.view.root);
    upd.timer = NULL;
    memset(&upd.view, 0, sizeof upd.view);
    upd.active = false;
    upd.failed_at = 0;
}

static void update_progress(int64_t t) {
    launcher_job_status_t st;
    if (upd.job && launcher_job_result(upd.job, &st)) {
        upd.job = 0;
        if (st.phase == JOB_SUCCEEDED) {
            upd.target = UPDATE_STAGED;
            strcpy(upd.stage, "Restarting to install");
            upd.detail[0] = 0;
            upd.restart_at = t + 900;
        } else {
            const char *reason = st.problem != APP_OK ? storage_error(st.problem)
                               : st.network == COMMUNITY_OFFLINE ? "Download interrupted" : network_error(st.network);
            ESP_LOGW(TAG, "launcher update stopped: network %d, storage %d", st.network, st.problem);
            update_view_failed(&upd.view, "Update paused", reason, "Trying again later");
            upd.failed_at = t;
            upd.next_check = t + UPDATE_RETRY_MS;
        }
    } else if (upd.job) {
        launcher_job_status(&st);
        if (st.sequence == upd.job) {
            switch (st.step) {
            case JOB_STEP_PREPARE: break;
            case JOB_STEP_REMOVE: upd.target = 10; strcpy(upd.stage, "Making room"); break;
            case JOB_STEP_DOWNLOAD:
                if (st.total) {
                    char got[16], total[16];
                    upd.target = 20 + (int)((int64_t)(UPDATE_DOWNLOADED - 20) * st.received / st.total);
                    format_mb(got, sizeof got, st.received);
                    format_mb(total, sizeof total, st.total);
                    snprintf(upd.detail, sizeof upd.detail, "%s of %s", got, total);
                }
                snprintf(upd.stage, sizeof upd.stage, "Downloading %s", upd.latest.version);
                break;
            case JOB_STEP_VERIFY: upd.target = UPDATE_DOWNLOADED + 20; strcpy(upd.stage, "Checking"); upd.detail[0] = 0; break;
            }
        }
    }
    if (upd.restart_at && t >= upd.restart_at && upd.shown >= UPDATE_STAGED) {
        launcher_job_persist(250);
        esp_restart();
    }
    if (upd.failed_at && t - upd.failed_at > 3000) update_page_close();
}

/* Checks while online, answers to the settings button, and the automatic start on an idle cover. */
static void update_poll(int64_t t, bool online, bool foreground, bool first_icons_pending) {
    if (upd.active) { update_progress(t); return; }
    launcher_job_status_t st;
    if (upd.check_job && launcher_job_result(upd.check_job, &st)) {
        bool manual = upd.manual;
        upd.check_job = 0;
        upd.manual = false;
        if (st.network == COMMUNITY_CANCELLED) {
            upd.next_check = t;
            upd.want_manual = manual && settings.root;
        } else {
            bool newer = st.phase == JOB_SUCCEEDED && st.update_newer;
            if (newer) upd.latest = st.play;
            upd.ready = newer && st.update_fits;
            if (st.phase != JOB_SUCCEEDED && st.network != COMMUNITY_NOT_FOUND) upd.next_check = t + UPDATE_RETRY_MS;
            if (manual && settings.root && !foreground) update_manual_result(&st);
        }
    }
    if (settings.fw == FW_NOTE && t >= settings.fw_until) settings_fw(FW_IDLE, NULL, 0, false);
    if (settings.root && t - settings.fw_power_at >= 2000) settings_fw_power();
    if (settings.apps_until && t >= settings.apps_until) settings_storage(NULL, 0);
    bool idle_cover = !home.market_on && !home.depth && !home.launching && !touch.down &&
                      t - upd.last_touch >= (int64_t)CONFIG_LAUNCHER_UPDATE_IDLE_S * 1000;
    bool manual = upd.want_manual && settings.root;
    bool background_ready = idle_cover && home.refreshed_once && !first_icons_pending;
    if (online && !foreground && !upd.check_job && app_store_state() == APP_STORE_READY &&
        (manual || (background_ready && t >= upd.next_check)) && !launcher_job_busy())
        update_check_start(manual);
    if (upd.ready && online && !foreground && background_ready && update_power() == UPDATE_POWER_OK &&
        !launcher_job_busy() && app_store_fits(upd.latest.size, NULL, 0))
        update_start(NULL, 0);
}

/* ================================================================ touch dispatch */

static bool swipe_allowed(void) {
    if (!home.depth || home.layer_moving) return false;
    if (top_kind() == LAYER_DETAIL && (detail.removing || detail_installing())) return false;
    if (top_kind() == LAYER_REPLACE && (rep.dragging || rep.removing)) return false;
    return true;
}

static void touch_down(lv_point_t p) {
    if (home.launching) return;
    countdown_stop();
    if (home.depth) {
        if (home.layer_moving) return;
        switch (top_kind()) {
        case LAYER_CODE: code_press(p); break;
        case LAYER_REPLACE: lv_anim_del(&rep.scroll0, NULL); break;
        case LAYER_DETAIL:
        case LAYER_SETTINGS: break;
        }
        return;
    }
    if (home.market_on && !home.closing) {
        lv_anim_del(&anim_tag_snap, NULL);
        home.drag_ox = home.ox;
        home.drag_oy = home.oy;
        home.dragging = false;
        return;
    }
    if (cover_on_cap(p)) {
        launcher_link_t link = launcher_wifi_link();
        if (link == LINK_ONLINE) code_button_pressed(true);
        else {
            touch.consumed = true;
            cover_notice(link == LINK_JOINING ? "Reconnecting to Wi-Fi..." : "Check Wi-Fi in Settings");
        }
        return;
    }
    market_open();
    touch.opener = true;
    home.drag_ox = home.ox;
    home.drag_oy = home.oy;
}

static void touch_move(lv_point_t p) {
    int dx = p.x - touch.p0.x, dy = p.y - touch.p0.y;
    if (home.launching) return;
    if (home.depth) {
        if (!touch.swipe && swipe_allowed() && dx > SWIPE_ENGAGE && dx > 2 * abs(dy)) {
            touch.swipe = true;
            if (top_kind() == LAYER_CODE) code_cancel_press();
        }
        if (touch.swipe) {
            lv_obj_set_style_translate_x(home.layers[home.depth - 1].root, dx > SWIPE_ENGAGE ? dx - SWIPE_ENGAGE : 0, 0);
            return;
        }
        switch (top_kind()) {
        case LAYER_CODE: code_move(p); break;
        case LAYER_REPLACE: replace_move(p); break;
        case LAYER_DETAIL:
        case LAYER_SETTINGS: break;
        }
        return;
    }
    if (home.code_down) {
        if (!cover_on_cap(p)) code_button_pressed(false);
        return;
    }
    if (!home.market_on || home.closing) return;
    if (!touch.moved && !touch.consumed && !touch.opener && now_ms() - touch.t0 / 1000 > 550 && !lv_anim_get(&anim_tag_open, NULL)) {
        /* Holding the centered app opens its sheet (version, remove) instead of launching it. */
        int i = item_at(touch.p0);
        if (i >= 0 && !home.items[i].settings && hypotf(home.items[i].wx + home.ox, home.items[i].wy + home.oy) < 20) {
            touch.consumed = true;
            detail_open_item(&home.items[i]);
        }
        return;
    }
    if (!home.dragging && touch.moved) home.dragging = true;
    if (home.dragging) {
        offset_clamped(home.drag_ox + dx, home.drag_oy + dy);
        if (!lv_anim_get(&anim_tag_open, NULL)) market_layout();
    }
}

static void touch_up(lv_point_t p) {
    int dx = p.x - touch.p0.x;
    if (home.launching || touch.consumed) return;
    if (home.depth) {
        if (touch.swipe) {
            lv_obj_t *root = home.layers[home.depth - 1].root;
            if (dx > SWIPE_CLOSE_DX || touch.vx > 0.5f) layer_close_top(true);
            else anim_run(root, tx_exec, lv_obj_get_style_translate_x(root, 0), 0, 200, lv_anim_path_ease_out, layer_in_ready);
            return;
        }
        if (home.layer_moving) return;
        switch (top_kind()) {
        case LAYER_CODE: code_release(); break;
        case LAYER_DETAIL: if (!touch.moved) detail_tap(p); break;
        case LAYER_REPLACE: replace_release(p); break;
        case LAYER_SETTINGS: if (!touch.moved) settings_tap(p); break;
        }
        return;
    }
    if (home.code_down) {
        code_button_pressed(false);
        if (cover_on_cap(p)) code_open();
        return;
    }
    if (!home.market_on || home.closing) return;
    if (home.dragging) {
        home.dragging = false;
        /* Project the fling a little so a quick flick lands one or two icons further. */
        snap_to(nearest_to(home.ox + touch.vx * 140.0f, home.oy + touch.vy * 140.0f));
    } else if (!lv_anim_get(&anim_tag_open, NULL)) {
        market_tap(p);
    } else {
        countdown_start();
    }
}

static void on_touch(lv_event_t *e) {
    lv_event_code_t code_id = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    int64_t t = esp_timer_get_time();
    if (code_id == LV_EVENT_PRESSED) upd.last_touch = now_ms();
    if (upd.active) { touch.down = false; return; }
    if (code_id == LV_EVENT_PRESSED) {
        launcher_job_ui_busy();
        launcher_job_ui_motion();
        touch = (typeof(touch)){ .down = true, .p0 = p, .last = p, .t0 = t, .tl = t };
        sdgoods_lvgl_fast_loop(true);
        touch_down(p);
    } else if (code_id == LV_EVENT_PRESSING && touch.down) {
        if (t > touch.tl) {
            float dt_ms = (float)(t - touch.tl) / 1000.0f;   /* velocity in px per ms */
            touch.vx = 0.6f * (p.x - touch.last.x) / dt_ms + 0.4f * touch.vx;
            touch.vy = 0.6f * (p.y - touch.last.y) / dt_ms + 0.4f * touch.vy;
        }
        touch.last = p;
        touch.tl = t;
        int dx = p.x - touch.p0.x, dy = p.y - touch.p0.y;
        if (dx * dx + dy * dy > TAP_SLOP * TAP_SLOP) touch.moved = true;
        touch_move(p);
    } else if ((code_id == LV_EVENT_RELEASED || code_id == LV_EVENT_PRESS_LOST) && touch.down) {
        /* A finger that rested before lifting carries no fling. */
        if (t - touch.tl > 80000) touch.vx = touch.vy = 0;
        touch.down = false;
        touch_up(p);
    }
}

/* ================================================================ home screen and polling */

typedef struct { float d; uint32_t id; } near_t;

static int by_near(const void *a, const void *b) {
    float x = ((const near_t *)a)->d, y = ((const near_t *)b)->d;
    return x < y ? -1 : x > y ? 1 : 0;
}

/* Ask the worker for the icons around the view (the opening view while the cover shows), nearest
 * first, and free decoded icons far from it. */
static bool icons_demand(void) {
    static near_t near[MAX_ITEMS];
    if (!home.item_count) return false;
    float ox = home.market_on ? home.ox : -home.items[0].wx, oy = home.market_on ? home.oy : -home.items[0].wy;
    int n = 0;
    for (int i = 0; i < home.item_count; i++) {
        const item_t *it = &home.items[i];
        if (!it->settings && it->id && (!detail.open || it->id != detail.id))
            near[n++] = (near_t){ hypotf(it->wx + ox, it->wy + oy), it->id };
    }
    qsort(near, n, sizeof *near, by_near);
    uint32_t want[LAUNCHER_WANT_MAX];
    int count = 0;
    if (detail.open && detail.id) want[count++] = detail.id;
    for (int i = 0; i < n && count < LAUNCHER_WANT_MAX; i++) want[count++] = near[i].id;
    int icon_budget = !home.market_on && !home.depth ? FIRST_SCREEN_ICONS : WANT_DECODE;
    int decode = count < icon_budget ? count : icon_budget;
    launcher_icons_want(want, count, decode);
    bool first_pending = false;
    for (int i = 0; i < count && i < FIRST_SCREEN_ICONS && !first_pending; i++) {
        for (int j = 0; j < home.entry_count; j++) {
            if (home.entries[j].play.product_id != want[i]) continue;
            first_pending = home.entries[j].play.icon_url[0] && launcher_icon_pending(want[i]);
            break;
        }
    }
    if (rep.root) return first_pending;
    uint32_t keep[WANT_DECODE + POOL + 1];
    int k = 0;
    for (int i = 0; i < decode; i++) keep[k++] = want[i];
    for (int p = 0; p < POOL; p++) if (home.pool_owner[p] >= 0) keep[k++] = home.items[home.pool_owner[p]].id;
    if (detail.open) keep[k++] = detail.id;
    if (!launcher_icon_trim(keep, k, home.icon_revision)) return first_pending;
    for (int i = 0; i < home.item_count; i++) {
        item_t *it = &home.items[i];
        if (it->settings || it->icon == home.placeholder || launcher_icon_find(it->id) == it->icon) continue;
        it->icon = home.placeholder;
        if (it->img) it->shown = -2;
    }
    return first_pending;
}

/* Swap newly decoded icons in for their loading discs; they fade in. */
static void icons_arrived(void) {
    uint32_t revision = launcher_icon_revision();
    if (revision == home.icon_revision) return;
    home.icon_revision = revision;
    int64_t t = now_ms();
    bool changed = false;
    for (int i = 0; i < home.item_count; i++) {
        item_t *it = &home.items[i];
        if (it->settings) continue;
        const play_icon_t *icon = icon_for(it->id);
        if (icon != it->icon) {
            it->icon = icon;
            it->fade_at = icon != home.placeholder ? t : 0;
            if (it->img) it->shown = -2;
            changed = true;
        } else if (icon == home.placeholder && it->img && !launcher_icon_pending(it->id)) {
            lv_obj_invalidate(it->img);   /* clears a shimmer band left on a disc that stopped loading */
        }
    }
    if (changed && home.market_on) market_layout();
    if (detail.open) {
        const play_icon_t *icon = icon_for(detail.id);
        if (icon != detail.icon) {
            detail.icon = icon;
            detail_set_cover();
        } else if (icon == home.placeholder && !launcher_icon_pending(detail.id)) {
            lv_obj_invalidate(detail.cover);
        }
    }
}

static void poll(lv_timer_t *timer) {
    (void)timer;
    sdgoods_lvgl_fast_loop(touch.down || lv_anim_count_running() > 0 || setup.timer);
    /* Cover cache writes stall the screen, so they wait for a still one. */
    if (touch.down || lv_anim_count_running() > 0 || setup.timer || home.loading || home.launching) launcher_job_ui_busy();
    /* Icon decoding competes with drawing for PSRAM, so it waits while the screen moves. */
    if (touch.down || lv_anim_get(&anim_tag_open, NULL) || lv_anim_get(&anim_tag_snap, NULL) || home.layer_moving || home.launching)
        launcher_job_ui_motion();
    if (!home.screen) return;
    if (!home.market_on) { cover_clock(false); cover_status(false); }
    int64_t t = now_ms();
    bool online = launcher_wifi_connected();
    install_poll();
    detail_poll();
    manage_poll();
    code_poll();
    icons_arrived();
    detail_lookup_poll(online);
    bool idle = !touch.down && !lv_anim_get(&anim_tag_open, NULL) && !lv_anim_get(&anim_tag_snap, NULL);
    if (launcher_catalog_revision() != home.revision && idle) {
        market_rebuild(home.market_on);
    }
    bool first_icons_pending = icons_demand();
    bool opening_ready = (home.entry_count || (launcher_catalog_complete() && home.revision == launcher_catalog_revision())) &&
                         !first_icons_pending;
    if (home.opening_load_until && (opening_ready || !online || t >= home.opening_load_until)) {
        home.opening_load_until = 0;
        if (idle && !home.launching) countdown_start();
    }
    bool foreground = install_active() || detail.open || code.waiting || rep.removing || home.launching;
    if (online && !foreground && !upd.active && !upd.want_manual && !launcher_job_busy()) {
        int64_t every = !launcher_catalog_complete() ? 0 : home.catalog != COMMUNITY_OK ? 20000
                      : (int64_t)CONFIG_LAUNCHER_CATALOG_REFRESH_MIN * 60000;
        if ((!home.refreshed_once || t - home.refreshed_at > every) && launcher_job_refresh()) {
            home.refreshed_once = true;
            home.refreshed_at = t;
        }
    }
    update_poll(t, online, foreground, first_icons_pending);
}

static const play_icon_t *s_placeholder, *s_gear;

static void home_build(void) {
    memset(&home, 0, sizeof home);
    home.entries = heap_caps_calloc(COMMUNITY_MAX_PLAYS, sizeof *home.entries, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    home.apps = heap_caps_calloc(APP_STORE_MAX, sizeof *home.apps, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    home.items = heap_caps_calloc(MAX_ITEMS, sizeof *home.items, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    home.placeholder = s_placeholder;
    home.gear = s_gear;
    home.screen = lv_obj_create(NULL);
    lv_obj_remove_style_all(home.screen);
    lv_obj_clear_flag(home.screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(home.screen, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(home.screen, LV_OPA_COVER, 0);
    cover_build();
    market_build();
    /* Above the market: the band from the storage ring to the screen edge hides icons passing under it. */
    lv_obj_t *edge = ring(home.screen, 368, 10);
    arc_colors(edge, C_BG, LV_OPA_COVER, C_BG);
    home.halo = ring(home.screen, 352, 4);
    arc_colors(home.halo, C_BRAND, LV_OPA_COVER, C_BRAND);
    halo_set(1);
    home.catcher = plain(home.screen);
    lv_obj_set_size(home.catcher, SIZE, SIZE);
    lv_obj_add_flag(home.catcher, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_clear_flag(home.catcher, LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_event_cb(home.catcher, on_touch, LV_EVENT_ALL, NULL);
    market_rebuild(false);
}

static void home_show(bool fade) {
    home_build();
    /* A cross-fade would draw both full screens every frame; the ring and layout carry the change. */
    lv_obj_t *old = lv_scr_act();
    lv_scr_load(home.screen);
    if (fade && old != home.screen) lv_obj_del_async(old);
}

void launcher_ui_start(void) {
    launcher_clock_init();
    /* Built once at boot: drawing them later would stall the first cover fade. */
    s_placeholder = play_icon_monogram("", &lf_text_22, lv_color_hex(C_KEY), lv_color_hex(C_TEXT));
    s_gear = play_icon_monogram(LV_SYMBOL_SETTINGS, &lv_font_montserrat_24, lv_color_hex(C_KEY), lv_color_hex(C_TEXT));
    lv_timer_create(poll, 100, NULL);
    lv_timer_create(loading_tick, 33, NULL);
    /* Show the cover immediately while a saved network reconnects. */
    if (launcher_wifi_saved()) home_show(true);
    else setup_show();
}

void launcher_ui_home(void) {
    if (!home.screen) return;
    layers_clear();
    if (home.market_on) {
        lv_anim_del(&anim_tag_open, NULL);
        lv_anim_del(&anim_tag_snap, NULL);
        countdown_stop();
        home.market_on = home.closing = false;
        for (int i = 0; i < home.item_count; i++) { item_release(&home.items[i]); home.items[i].shown = -1; }
        lv_obj_add_flag(home.market, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(home.cover, LV_OBJ_FLAG_HIDDEN);
        arc_colors(home.halo, C_BRAND, LV_OPA_COVER, C_BRAND);
        halo_set(1);
    }
}

bool launcher_ui_power_short(void) {
    if (upd.active) return true;
    if (setup.timer) return setup_back(0);
    if (!home.screen || home.launching) return false;
    if (home.depth && top_kind() == LAYER_DETAIL && detail.removing) return true;
    if (home.depth && top_kind() == LAYER_REPLACE && rep.removing) return true;
    if (home.depth) { layer_close_top(true); return true; }
    if (home.market_on && !home.closing) { market_close(); return true; }
    if (!home.market_on && !sdgoods_app_shell_menu_is_open()) {
        sdgoods_power_suspend_for(CONFIG_LAUNCHER_QUICK_WAKE_SECONDS * 1000);
        return true;
    }
    return false;
}

void launcher_ui_skip_setup(void *arg) {
    (void)arg;
    if (!setup.timer) return;
    setup_leave();
}

void launcher_ui_open_settings(void *arg) {
    (void)arg;
    if (!home.screen || home.launching || home.depth) return;
    settings_open();
}

static int redraw_ms(void) {
    lv_obj_invalidate(lv_scr_act());
    int64_t t0 = esp_timer_get_time();
    lv_refr_now(NULL);
    return (int)((esp_timer_get_time() - t0) / 1000);
}

void launcher_ui_measure(void *arg) {
    (void)arg;
    lv_obj_t *screen = lv_scr_act();
    uint32_t n = lv_obj_get_child_cnt(screen);
    ESP_LOGI(TAG, "full redraw: %d ms (market %d, sheets %d)", redraw_ms(), home.market_on, home.depth);
    bool hidden[48] = { 0 };
    for (uint32_t i = 0; i < n && i < 48; i++) {
        lv_obj_t *child = lv_obj_get_child(screen, i);
        hidden[i] = lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(child, LV_OBJ_FLAG_HIDDEN);
    }
    int base = redraw_ms();
    ESP_LOGI(TAG, "  background only: %d ms", base);
    for (uint32_t i = 0; i < n && i < 48; i++) {
        if (hidden[i]) continue;
        lv_obj_t *child = lv_obj_get_child(screen, i);
        lv_obj_clear_flag(child, LV_OBJ_FLAG_HIDDEN);
        ESP_LOGI(TAG, "  child %u (%s, %d children): +%d ms", (unsigned)i, child->class_p == &lv_label_class ? "label" :
                 child->class_p == &lv_img_class ? "img" : "obj", (int)lv_obj_get_child_cnt(child), redraw_ms() - base);
        lv_obj_add_flag(child, LV_OBJ_FLAG_HIDDEN);
    }
    for (uint32_t i = 0; i < n && i < 48; i++)
        if (!hidden[i]) lv_obj_clear_flag(lv_obj_get_child(screen, i), LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(screen);
}
