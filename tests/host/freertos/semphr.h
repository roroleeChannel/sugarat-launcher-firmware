/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdint.h>
typedef void *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
SemaphoreHandle_t xSemaphoreCreateBinary(void);
int xSemaphoreTake(SemaphoreHandle_t semaphore, uint32_t timeout);
int xSemaphoreGive(SemaphoreHandle_t semaphore);
