/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stddef.h>
#include <stdint.h>
uint32_t esp_rom_crc32_le(uint32_t seed, const uint8_t *data, size_t length);
