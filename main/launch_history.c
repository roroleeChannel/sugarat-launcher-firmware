/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 Deotaland
 */
#include "launch_history.h"
#include <string.h>
#include <time.h>
#include "nvs.h"

#define ENTRIES 16
#define VALID_EPOCH 1704067200

typedef struct { char project[33]; int64_t opened; } entry_t;

static bool load(entry_t out[ENTRIES]) {
    memset(out, 0, sizeof(entry_t) * ENTRIES);
    nvs_handle_t nvs;
    if (nvs_open("launcher", NVS_READONLY, &nvs) != ESP_OK) return false;
    size_t bytes = sizeof(entry_t) * ENTRIES;
    bool ok = nvs_get_blob(nvs, "opened", out, &bytes) == ESP_OK && bytes == sizeof(entry_t) * ENTRIES;
    nvs_close(nvs);
    if (!ok) memset(out, 0, sizeof(entry_t) * ENTRIES);
    return ok;
}

void launch_history_mark(const char *project) {
    if (!project || !project[0]) return;
    entry_t entries[ENTRIES];
    load(entries);
    time_t now = time(NULL);
    int slot = -1;
    for (int i = 0; i < ENTRIES && slot < 0; i++) if (!strncmp(entries[i].project, project, 32)) slot = i;
    for (int i = 0; i < ENTRIES && slot < 0; i++) if (!entries[i].project[0]) slot = i;
    if (slot < 0) {   /* Full: replace the entry opened longest ago. */
        slot = 0;
        for (int i = 1; i < ENTRIES; i++) if (entries[i].opened < entries[slot].opened) slot = i;
    }
    strlcpy(entries[slot].project, project, sizeof entries[slot].project);
    entries[slot].opened = now >= VALID_EPOCH ? now : 1;
    nvs_handle_t nvs;
    if (nvs_open("launcher", NVS_READWRITE, &nvs) != ESP_OK) return;
    if (nvs_set_blob(nvs, "opened", entries, sizeof entries) == ESP_OK) nvs_commit(nvs);
    nvs_close(nvs);
}

int64_t launch_history_get(const char *project) {
    entry_t entries[ENTRIES];
    if (!project || !project[0] || !load(entries)) return 0;
    for (int i = 0; i < ENTRIES; i++) if (!strncmp(entries[i].project, project, 32)) return entries[i].opened;
    return 0;
}
