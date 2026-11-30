/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_DEFAULT 2
#define MALLOC_CAP_8BIT 4
#define heap_caps_malloc_prefer(size, count, ...) malloc(size)
#define heap_caps_malloc(size, caps) malloc(size)
#define heap_caps_calloc(count, size, caps) calloc(count, size)
#define heap_caps_get_free_size(caps) ((size_t)0)
