/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#define ESP_OK 0
int esp_flash_read(void *chip, void *out, uint32_t offset, size_t length);
