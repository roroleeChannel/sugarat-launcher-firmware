/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 *
 * Sugarat Launcher: the SDGOODS_LAUNCHER factory application. It lists the apps installed in the
 * launcher slot pool, downloads community apps by six-digit code into app-sized slots and boots them.
 * The project name must stay SDGOODS_LAUNCHER: installed apps recognise the launcher host by it
 * and return here through their control-center Exit button.
 */
#include "driver/gpio.h"
#include "esp_log.h"
#include "lvgl.h"
#include "nvs_flash.h"
#include "sdgoods_board.h"
#include "sdgoods_nvs.h"
#include "sdgoods_cc.h"
#include "sdgoods_console.h"
#include "sdgoods_screenshot.h"
#include "sdkconfig.h"
#include "sugarat_watch.h"
#include "launcher_job.h"
#include "launcher_ui.h"
#include "launcher_update.h"
#include "launcher_wifi.h"

static const char *TAG = "launcher";

void app_main(void) {
    ESP_LOGI(TAG, "Sugarat Launcher by Deotaland");
    gpio_config_t power = {
        .pin_bit_mask = 1ULL << BOARD_BAT_CONTROL_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&power));
    ESP_ERROR_CHECK(gpio_set_level(BOARD_BAT_CONTROL_GPIO, BOARD_BAT_CONTROL_LATCH_LEVEL));

    /* Shared NVS holds every app's settings; readable NVS is never erased here. A desktop install can put the
     * launcher over firmware whose NVS this build cannot open (full, or a newer format); without NVS the
     * badge could save no Wi-Fi network, so only that NVS is erased and initialized again. */
    esp_err_t nvs = nvs_flash_init();
    if (nvs == ESP_ERR_NVS_NO_FREE_PAGES || nvs == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS unreadable (%s); erasing it", esp_err_to_name(nvs));
        if (nvs_flash_erase() == ESP_OK) nvs = nvs_flash_init();
    }
    if (nvs != ESP_OK) ESP_LOGE(TAG, "NVS unavailable (%s); settings will not persist", esp_err_to_name(nvs));
    sdgoods_nvs_ensure();
    sdgoods_lcd_init_panel();
    sdgoods_lcd_apply_vendor_madctl();
    sdgoods_key_init();
    sdg_i18n_init();
    /* Reserve display/DMA memory before Wi-Fi allocates internal buffers. */
    sdgoods_lvgl_init();
    /* A launcher update booted from its staged slot installs itself into factory and restarts. */
    launcher_update_finish_if_staged();
    ESP_ERROR_CHECK(sdgoods_touch_init());
    ESP_ERROR_CHECK(sdgoods_hw_info_init());
    ESP_ERROR_CHECK(sdgoods_audio_init());
    esp_err_t wifi = launcher_wifi_start();
    if (wifi != ESP_OK) ESP_LOGE(TAG, "Wi-Fi unavailable (%s); downloads are disabled", esp_err_to_name(wifi));

    sw_init();
    static const sdgoods_nav_t nav = { .home_create_show = launcher_ui_home, .home_show = launcher_ui_home, .apps_show = launcher_ui_home };
    sdgoods_ui_set_nav(&nav);
    sdgoods_set_power_short_handler(launcher_ui_power_short);
    launcher_job_start();
    launcher_ui_start();
    lv_refr_now(NULL);
    sdgoods_lcd_set_backlight(60);
    sdgoods_cc_settings_restore();
#if CONFIG_LAUNCHER_SERIAL_TEST_INPUT
    sdgoods_console_init();
    sdgoods_screenshot_init();
#endif
    sdgoods_lvgl_loop();
}
