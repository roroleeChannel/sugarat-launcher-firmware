/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 *
 * Wall clock for the cover: SNTP time in the timezone of the badge's public IP address. The last
 * known UTC offset is kept in NVS so the cover shows local time right after a restart.
 */
#pragma once
#include <stdbool.h>
#include <time.h>

/** Restore the last known UTC offset; call once after NVS is initialized. */
void launcher_clock_init(void);

/** Start SNTP and the IP timezone lookup; safe to call repeatedly, from any task, once online. */
void launcher_clock_online(void);

/** @param out Receives local time.
 * @returns False until some source has set the time. */
bool launcher_clock_local(struct tm *out);
