/*
 * SomnoTrace - Machine facts for Project S uploads, read from the card
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 *
 * This file is part of SomnoTrace.
 *
 * SomnoTrace is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free
 * Software Foundation, either version 3 of the License, or (at your option)
 * any later version.
 *
 * SomnoTrace is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <https://www.gnu.org/licenses/>.
 *
 * ADDITIONAL TERM (GPLv3 Section 7(b)): Redistributions must preserve the
 * attribution "Based on SomnoTrace, originally created by Ilya Kruchinin
 * (https://github.com/ilyakruchinin)." See the NOTICE file for details.
 */

#include "upload_facts_sd.h"
#include "upload_facts.h"
#include "uploader_projects.h"
#include "edf_internal.h"
#include "edf_summary.h"
#include "sd_storage.h"
#include "settings_provenance.h"

#include <stdlib.h>
#include <string.h>

/* Declared next to each oximeter driver as well (oximeter_store.c). */
bool ox_store_load_paired(char *serial, size_t serial_sz,
                          char *firmware, size_t fw_sz,
                          char *name_prefix, size_t prefix_sz,
                          char *last_addr, size_t addr_sz,
                          char *driver, size_t driver_sz,
                          char *ble_name, size_t ble_name_sz);

/* A CPAP session: identity from its own records, settings from the scoped
 * resolver for its day.  Nothing is guessed: unknown stays empty. */
static bool cpap_facts(const char *day, const char *session_id, projects_facts_t *out)
{
    char product[48];
    int platform = SETTINGS_FAMILY_UNKNOWN;
    settings_provenance_session_identity(day, session_id, out->serial, sizeof(out->serial),
                                         &platform, product, sizeof(product));
    if (!out->serial[0]) return true;
    out->family = upload_facts_cpap_family(platform, product);

    int16_t *v = malloc(STR_DATA_COUNT * sizeof(int16_t));
    if (!v) {
        memset(out->serial, 0, sizeof(out->serial));
        return false;
    }
    bool have = false;
    esp_err_t e = edf_summary_day_settings(day, session_id, out->serial, platform, v, &have);
    out->has_settings = e == ESP_OK && have &&
                        upload_facts_settings_from_str(platform, v, &out->settings);
    free(v);
    if (e == ESP_ERR_NO_MEM) {
        memset(out->serial, 0, sizeof(out->serial));
        return false;
    }
    return true;
}

/* The family is known only for the ring this device paired with, matched by
 * the serial recorded with the recording. */
static const char *ring_family(const char *serial)
{
    char paired[PROJECTS_SERIAL_CAP] = "", name[40] = "";
    if (!serial || !serial[0] ||
        !ox_store_load_paired(paired, sizeof(paired), NULL, 0, NULL, 0, NULL, 0, NULL, 0,
                              name, sizeof(name)))
        return NULL;
    const char *family = strcmp(paired, serial) == 0 ? upload_facts_ring_family(name) : NULL;
    memset(paired, 0, sizeof(paired));
    return family;
}

static int machines(projects_machine_t *out, int max)
{
    int n = 0;
    cJSON *snap = edf_read_json_file(SD_DEVICE_METADATA_PATH);
    const cJSON *ident = cJSON_GetObjectItemCaseSensitive(snap, "ident");
    const cJSON *sn = cJSON_GetObjectItemCaseSensitive(ident, "SerialNumber");
    const cJSON *pn = cJSON_GetObjectItemCaseSensitive(ident, "ProductName");
    if (n < max && cJSON_IsString(sn) && sn->valuestring &&
        strlen(sn->valuestring) < sizeof(out[n].serial)) {
        projects_machine_t *m = &out[n++];
        m->kind = "cpap";
        strlcpy(m->serial, sn->valuestring, sizeof(m->serial));
        const char *label = upload_facts_family_label(
            upload_facts_cpap_family(settings_provenance_family(ident),
                                     cJSON_IsString(pn) ? pn->valuestring : NULL));
        strlcpy(m->model, label ? label : "CPAP", sizeof(m->model));
    }
    cJSON_Delete(snap);

    char serial[PROJECTS_SERIAL_CAP] = "", name[40] = "";
    if (n < max && ox_store_load_paired(serial, sizeof(serial), NULL, 0, NULL, 0, NULL, 0,
                                        NULL, 0, name, sizeof(name))) {
        projects_machine_t *m = &out[n++];
        m->kind = "ring";
        strlcpy(m->serial, serial, sizeof(m->serial));
        const char *label = upload_facts_family_label(upload_facts_ring_family(name));
        strlcpy(m->model, label ? label : "Oximeter", sizeof(m->model));
        memset(serial, 0, sizeof(serial));
    }
    return n;
}

void upload_facts_register(void)
{
    projects_set_facts_fns(cpap_facts, ring_family, machines);
}
