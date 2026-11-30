/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "esp_err.h"
#include "esp_partition.h"

/** Convert a supported stock badge volume to the 16 MiB wear-levelling layout before mounting appdata.
 * The caller serializes partition access. A failed copy retains its checkpoint for the next startup.
 * @param part Live appdata partition descriptor.
 * @returns ESP_OK when regular mounting can proceed, or an error when migration could not finish.
 */
esp_err_t sdgoods_appdata_migrate_legacy(const esp_partition_t *part);
