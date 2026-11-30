/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "esp_err.h"
#include "esp_log.h"

#define ESP_ERR_NO_MEM 257
#define ESP_ERR_NOT_FOUND 261
#define ESP_ERR_NOT_SUPPORTED 262
#define ESP_ERR_INVALID_CRC 265
#define ESP_RETURN_ON_ERROR(operation, tag, ...) do { \
    const esp_err_t result = (operation); \
    if (result != ESP_OK) { ESP_LOGE(tag, __VA_ARGS__); return result; } \
} while (0)
