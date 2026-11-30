/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdint.h>
int xTaskCreate(void (*task)(void *), const char *name, uint32_t stack, void *argument, int priority, void *handle);
void vTaskDelete(void *handle);
void vTaskDelay(uint32_t ticks);
