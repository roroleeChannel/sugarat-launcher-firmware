/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    uint32_t address;
    uint32_t size;
    bool encrypted;
    bool readonly;
} esp_partition_t;

esp_err_t esp_partition_read(const esp_partition_t *part, size_t at, void *data, size_t size);
esp_err_t esp_partition_write(const esp_partition_t *part, size_t at, const void *data, size_t size);
esp_err_t esp_partition_erase_range(const esp_partition_t *part, size_t at, size_t size);
