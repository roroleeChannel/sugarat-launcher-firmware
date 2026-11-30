/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
static inline void discard_esp_log(const char *tag, const char *format, ...) { (void)tag; (void)format; }
#define ESP_LOGW discard_esp_log
#define ESP_LOGE discard_esp_log
#define ESP_LOGI discard_esp_log
#define ESP_LOGD discard_esp_log
