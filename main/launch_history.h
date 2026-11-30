/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 *
 * When each installed app was last opened from the launcher, kept in NVS namespace "launcher" so
 * the replace panel can suggest the apps opened longest ago. Keyed by project name.
 */
#pragma once
#include <stdint.h>

/** Record that `project` is being opened now. Times before the clock is set are stored as 1. */
void launch_history_mark(const char *project);

/** @returns Unix time `project` was last opened, 1 when opened before the clock was set, 0 when never. */
int64_t launch_history_get(const char *project);
