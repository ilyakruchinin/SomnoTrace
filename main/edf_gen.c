/*
 * SomnoTrace - EDF file generator for ResMed AirSense 11 sessions
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 *
 * This file is part of SomnoTrace.
 *
 * SomnoTrace is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 3 of the License, or (at your option) any later
 * version.
 *
 * SomnoTrace is distributed in the hope that it will be useful, but WITHOUT ANY
 * WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR
 * A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <https://www.gnu.org/licenses/>.
 *
 * ADDITIONAL TERM (GPLv3 Section 7(b)): Redistributions must preserve the
 * attribution "Based on SomnoTrace, originally created by Ilya Kruchinin
 * (https://github.com/ilyakruchinin)." See the NOTICE file for details.
 */

#include "edf_gen.h"
#include "settings_provenance.h"
#include "edf_internal.h"
#include "edf_header.h"
#include "edf_waveform.h"
#include "edf_annotations.h"
#include "edf_summary.h"
#include <strings.h>

static const char *TAG = "edf_gen";

static bool pld_sample_is_nonzero(int16_t stored, int16_t snt_missing,
                                  const edf_signal_def_t *sig)
{
    if (stored == snt_missing) return false;
    double phys = stored / 100.0;
    double pspan = sig->phys_max - sig->phys_min;
    double dspan = (double)sig->dig_max - (double)sig->dig_min;
    double k = (pspan != 0.0) ? (dspan / pspan) : 0.0;
    double dig = (double)sig->dig_min + (phys - sig->phys_min) * k;
    int idig = (int)(dig < 0 ? dig - 0.5 : dig + 0.5);
    idig = clamp_i16(idig, (int16_t)sig->dig_min, (int16_t)sig->dig_max);
    return idig > sig->dig_min;
}

static __attribute__((noinline)) void
pld_detect_optional_channels(const char *snt_path, int skip_samples,
                             int max_samples, bool *has_tgt,
                             bool *has_ie, bool *has_ti)
{
    *has_tgt = false;
    *has_ie = false;
    *has_ti = false;

    if (snt4_file_is_gzip(snt_path)) {
        static const char *const k_opt_names[3] = { "tgt_vent", "ie_ratio", "insp_time" };
        snt4_reader_t *r4 = snt4_reader_open(snt_path);
        if (!r4) return;
        uint32_t total = 0;
        uint32_t spr = 30;
        snt4_record_t rec;
        while (snt4_reader_next(r4, &rec) > 0) {
            if (rec.type == SNT4_REC_SCHEMA && rec.stream &&
                strcmp(rec.stream->stream_type, "cpap.pld") == 0 &&
                rec.stream->period_num_us > 0 && rec.stream->period_den > 0) {
                uint32_t hz_x10 = (uint32_t)((10000000LL * rec.stream->period_den) /
                                             rec.stream->period_num_us);
                if (hz_x10 > 0) spr = (hz_x10 * 60u) / 10u;
            } else if (rec.type == SNT4_REC_DATA_BLOCK && rec.stream &&
                       strcmp(rec.stream->stream_type, "cpap.pld") == 0) {
                total += rec.block.n_samples;
            }
        }
        snt4_reader_close(r4);

        uint32_t skip = (skip_samples > 0) ? (uint32_t)skip_samples : 0;
        if (skip > total) skip = total;
        uint32_t rem = total - skip;
        if (max_samples > 0 && (uint32_t)max_samples < rem) rem = (uint32_t)max_samples;
        uint32_t scan = (spr > 0) ? (rem / spr) * spr : 0;
        if (scan == 0) return;

        r4 = snt4_reader_open(snt_path);
        if (!r4) return;
        uint32_t cap = 256;
        int16_t *buf = heap_caps_malloc(3u * cap * sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        while (buf && scan > 0 && !(*has_tgt && *has_ie && *has_ti) &&
               snt4_reader_next(r4, &rec) > 0) {
            if (rec.type != SNT4_REC_DATA_BLOCK || !rec.stream ||
                strcmp(rec.stream->stream_type, "cpap.pld") != 0 ||
                rec.block.n_samples == 0)
                continue;
            uint32_t ns = rec.block.n_samples;
            if (skip >= ns) { skip -= ns; continue; }
            if (ns > cap) {
                int16_t *nb = heap_caps_realloc(buf, 3u * ns * sizeof(int16_t),
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (!nb) break;
                buf = nb;
                cap = ns;
            }
            int16_t *tg = buf;
            int16_t *ie = buf + cap;
            int16_t *ti = buf + cap * 2u;
            void *ptrs[3] = { tg, ie, ti };
            if (snt4_reader_decode_channels(&rec, k_opt_names, ptrs, 3) != 0) break;
            for (uint32_t i = skip; i < ns && scan > 0; i++, scan--) {
                if (!*has_tgt && pld_sample_is_nonzero(tg[i], SNT_MISSING, &g_pld_all_signals[7]))
                    *has_tgt = true;
                if (!*has_ie && pld_sample_is_nonzero(ie[i], SNT_MISSING, &g_pld_all_signals[8]))
                    *has_ie = true;
                if (!*has_ti && pld_sample_is_nonzero(ti[i], SNT_MISSING, &g_pld_all_signals[11]))
                    *has_ti = true;
                if (*has_tgt && *has_ie && *has_ti) break;
            }
            skip = 0;
        }
        free(buf);
        snt4_reader_close(r4);
        return;
    }

    FILE *f = fopen(snt_path, "rb");
    if (!f) return;

    snt_header_t hdr;
    if (snt_read_header(f, &hdr) != 0 || hdr.n_channels != EDF_PLD_RAW_CHANNELS) {
        fclose(f);
        return;
    }

    uint32_t avail = snt_available_samples(f, hdr.n_channels);
    uint32_t total = (avail < hdr.sample_count) ? avail : hdr.sample_count;
    uint32_t skip = (skip_samples > 0) ? (uint32_t)skip_samples : 0;
    if (skip > total) skip = total;
    uint32_t rem = total - skip;
    if (max_samples > 0 && (uint32_t)max_samples < rem) {
        rem = (uint32_t)max_samples;
    }
    uint32_t spr = (hdr.sample_hz_x10 > 0)
                 ? (uint32_t)((hdr.sample_hz_x10 * 60) / 10) : 30;
    uint32_t scan = (spr > 0) ? (rem / spr) * spr : 0;
    if (scan == 0) {
        fclose(f);
        return;
    }

    long skip_bytes = (long)skip * EDF_PLD_RAW_CHANNELS * (long)sizeof(int16_t);
    if (fseek(f, (long)sizeof(snt_header_t) + skip_bytes, SEEK_SET) != 0) {
        fclose(f);
        return;
    }

    int16_t snt_missing = snt_missing_for(hdr.version);
    int16_t chunk[EDF_PLD_RAW_CHANNELS * 32];
    while (scan > 0 && !(*has_tgt && *has_ie && *has_ti)) {
        uint32_t n = scan > 32 ? 32 : scan;
        size_t want = (size_t)n * EDF_PLD_RAW_CHANNELS;
        size_t got = fread(chunk, sizeof(int16_t), want, f);
        uint32_t frames = (uint32_t)(got / EDF_PLD_RAW_CHANNELS);
        if (frames == 0) break;
        for (uint32_t i = 0; i < frames; i++) {
            const int16_t *fr = &chunk[i * EDF_PLD_RAW_CHANNELS];
            if (!*has_tgt && pld_sample_is_nonzero(fr[7], snt_missing, &g_pld_all_signals[7]))
                *has_tgt = true;
            if (!*has_ie && pld_sample_is_nonzero(fr[8], snt_missing, &g_pld_all_signals[8]))
                *has_ie = true;
            if (!*has_ti && pld_sample_is_nonzero(fr[11], snt_missing, &g_pld_all_signals[11]))
                *has_ti = true;
            if (*has_tgt && *has_ie && *has_ti) break;
        }
        scan -= frames;
    }
    fclose(f);
}

static __attribute__((noinline)) esp_err_t
generate_pld_edf(const char *session_dir, const char *session_id,
                 const char *day_dir, const char *maskon_ts_prefix,
                 const char *patient_id, const char *maskon_recording_id,
                 const char *maskon_date, const char *maskon_time,
                 int skip_records, int max_records)
{
    char snt_path[300], edf_path[350];
    snprintf(snt_path, sizeof(snt_path), "%s/%s_overview.snt", session_dir, session_id);
    if (!snt4_file_is_gzip(snt_path)) {
        snprintf(snt_path, sizeof(snt_path), "%s/%s_pld.snt", session_dir, session_id);
    }
    snprintf(edf_path, sizeof(edf_path), "%s/%s_PLD.edf", day_dir, maskon_ts_prefix);

    bool has_tgt = false, has_ie = false, has_ti = false;
    pld_detect_optional_channels(snt_path, skip_records, max_records,
                                 &has_tgt, &has_ie, &has_ti);

    edf_signal_def_t pld_sigs[EDF_PLD_RAW_CHANNELS];
    int pld_ch_map[EDF_PLD_RAW_CHANNELS];
    int n_pld_sigs = 0;

    for (int ch = 0; ch < EDF_PLD_RAW_CHANNELS; ch++) {
        if (ch == 7 && !has_tgt) continue;
        if (ch == 8 && !has_ie) continue;
        if (ch == 11 && !has_ti) continue;
        pld_sigs[n_pld_sigs] = g_pld_all_signals[ch];
        pld_ch_map[n_pld_sigs] = ch;
        n_pld_sigs++;
    }

    return edf_convert_snt_to_edf(snt_path, edf_path, patient_id,
                                  maskon_recording_id, maskon_date, maskon_time,
                                  pld_sigs, n_pld_sigs, "60.00", pld_ch_map,
                                  skip_records, max_records, NULL);
}

static void format_recording_id_from_ident(char *out, size_t out_len,
                                           int64_t epoch_ms,
                                           const cJSON *ident)
{
    const char *srn = "";
    const char *mid = "";
    const char *vid = "";
    static char mid_buf[16], vid_buf[16];

    if (ident) {
        cJSON *j;
        j = cJSON_GetObjectItem(ident, "SerialNumber");
        if (j && cJSON_IsString(j)) srn = j->valuestring;
        j = cJSON_GetObjectItem(ident, "PlatformIdentifier");
        if (j) {
            if (cJSON_IsString(j)) mid = j->valuestring;
            else if (cJSON_IsNumber(j)) { snprintf(mid_buf, sizeof(mid_buf), "%d", j->valueint); mid = mid_buf; }
        }
        j = cJSON_GetObjectItem(ident, "VariantIdentifier");
        if (j) {
            if (cJSON_IsString(j)) vid = j->valuestring;
            else if (cJSON_IsNumber(j)) { snprintf(vid_buf, sizeof(vid_buf), "%d", j->valueint); vid = vid_buf; }
        }
    }
    as11_time_format_recording_id(out, out_len, epoch_ms, srn, mid, vid);
}

static bool ident_matches_native(const cJSON *ident)
{
    cJSON *native = edf_read_json_file(SD_SUMMARIES_DIR "/native.ident.json");
    const cJSON *marker = cJSON_GetObjectItemCaseSensitive(native, "_somnotrace_native_source");
    const cJSON *a = cJSON_GetObjectItemCaseSensitive(native, "SerialNumber");
    const cJSON *b = cJSON_GetObjectItemCaseSensitive(ident, "SerialNumber");
    int family = settings_provenance_family(native);
    bool match = cJSON_IsString(marker) && marker->valuestring &&
                 !strcmp(marker->valuestring, "native_str") &&
                 cJSON_IsString(a) && a->valuestring && a->valuestring[0] &&
                 cJSON_IsString(b) && b->valuestring &&
                 !strcmp(a->valuestring, b->valuestring) &&
                 family != SETTINGS_FAMILY_UNKNOWN &&
                 settings_provenance_family(ident) == family;
    cJSON_Delete(native);
    return match;
}

static bool exported_datalog_exists(void)
{
    DIR *root = opendir(SD_SDCARD_DATALOG);
    if (!root) return errno != ENOENT;
    bool found = false;
    struct dirent *day;
    while ((day = readdir(root)) != NULL && !found) {
        if (day->d_name[0] == '.') continue;
        char path[400];
        int n = snprintf(path, sizeof(path), "%s/%s", SD_SDCARD_DATALOG, day->d_name);
        if (n < 0 || (size_t)n >= sizeof(path)) { found = true; break; }
        DIR *d = opendir(path);
        if (!d) { found = true; break; }
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            size_t len = strlen(ent->d_name);
            if (len > 4 && !strcasecmp(ent->d_name + len - 4, ".edf")) {
                found = true;
                break;
            }
        }
        closedir(d);
    }
    closedir(root);
    return found;
}

static bool exported_identity_compatible(const cJSON *native)
{
    const char *path = SD_SDCARD_DIR "/Identification.json";
    struct stat st;
    if (stat(path, &st) != 0) {
        if (errno != ENOENT) return false;
        int str_stat = stat(SD_SDCARD_DIR "/STR.edf", &st);
        int str_errno = errno;
        if (str_stat != 0 && str_errno == ENOENT && !exported_datalog_exists())
            return true;
        /* Identification.json missing while STR/DATALOG exist is an
         * interrupted-export state, not a foreign tree: regenerate it from
         * native.ident.json and let the compare below verify the result.
         * The veto stays for a file that exists but cannot match, and for
         * a native identity too weak to publish from. */
        const cJSON *serial = cJSON_GetObjectItemCaseSensitive(native, "SerialNumber");
        if (!cJSON_IsString(serial) || !serial->valuestring ||
            !serial->valuestring[0] ||
            settings_provenance_family(native) == SETTINGS_FAMILY_UNKNOWN ||
            edf_generate_identification_files(SD_SDCARD_DIR,
                SD_SUMMARIES_DIR "/native.ident.json") != ESP_OK)
            return false;
        ESP_LOGI(TAG, "native STR: regenerated missing Identification.json");
    }
    cJSON *published = edf_read_json_file(path);
    const cJSON *fg = cJSON_GetObjectItemCaseSensitive(published, "FlowGenerator");
    const cJSON *profiles = cJSON_GetObjectItemCaseSensitive(fg, "IdentificationProfiles");
    const cJSON *product = cJSON_GetObjectItemCaseSensitive(profiles, "Product");
    const cJSON *software = cJSON_GetObjectItemCaseSensitive(profiles, "Software");
    const cJSON *existing = cJSON_GetObjectItemCaseSensitive(product, "SerialNumber");
    const cJSON *expected = cJSON_GetObjectItemCaseSensitive(native, "SerialNumber");
    int family = settings_provenance_family(native);
    bool match = cJSON_IsString(existing) && existing->valuestring &&
                 cJSON_IsString(expected) && expected->valuestring &&
                 !strcmp(existing->valuestring, expected->valuestring) &&
                 family != SETTINGS_FAMILY_UNKNOWN &&
                 settings_provenance_family(software) == family;
    cJSON_Delete(published);
    return match;
}

static esp_err_t ensure_identification_crc(void)
{
    const char *json_path = SD_SDCARD_DIR "/Identification.json";
    const char *crc_path = SD_SDCARD_DIR "/Identification.crc";
    FILE *f = fopen(json_path, "rb");
    if (!f || fseek(f, 0, SEEK_END) != 0) { if (f) fclose(f); return ESP_FAIL; }
    long size = ftell(f);
    if (size <= 0 || size > 65536 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return ESP_FAIL;
    }
    uint8_t *data = heap_caps_malloc((size_t)size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!data) { fclose(f); return ESP_ERR_NO_MEM; }
    bool read_ok = fread(data, 1, (size_t)size, f) == (size_t)size && !ferror(f);
    fclose(f);
    uint32_t crc = read_ok ? edf_crc32_ieee(data, (size_t)size) : 0;
    free(data);
    if (!read_ok) return ESP_FAIL;
    uint8_t expected[4] = {crc & 0xff, (crc >> 8) & 0xff,
                           (crc >> 16) & 0xff, (crc >> 24) & 0xff};
    uint8_t actual[5];
    f = fopen(crc_path, "rb");
    if (f) {
        size_t n = fread(actual, 1, sizeof(actual), f);
        bool ok = !ferror(f) && n == sizeof(expected) &&
                  !memcmp(actual, expected, sizeof(expected));
        fclose(f);
        if (ok) return ESP_OK;
        ESP_LOGE(TAG, "native STR: Identification.crc is invalid; preserving existing export");
        return ESP_FAIL;
    }
    if (errno != ENOENT) return ESP_FAIL;
    ESP_LOGW(TAG, "native STR: repairing missing Identification.crc");
    char tmp[380];
    f = edf_open_atomic_file(crc_path, tmp, sizeof(tmp));
    if (!f) return ESP_FAIL;
    if (!edf_write_all(f, expected, sizeof(expected))) {
        edf_discard_atomic_file(f, tmp);
        return ESP_FAIL;
    }
    return edf_finalize_atomic_file(f, tmp, crc_path);
}

static esp_err_t rebuild_native_from_latest_session(bool *has_session);

esp_err_t edf_gen_rebuild_native_str(void)
{
    if (!sd_storage_is_ready()) return ESP_ERR_INVALID_STATE;
    if (!sd_storage_lease_acquire(SD_LEASE_EXPORT, 120000)) return ESP_ERR_TIMEOUT;
    esp_err_t result = ESP_FAIL;
    const char *native_path = SD_SUMMARIES_DIR "/native.ident.json";
    cJSON *native = edf_read_json_file(native_path);
    const cJSON *marker = cJSON_GetObjectItemCaseSensitive(native, "_somnotrace_native_source");
    const cJSON *serial = cJSON_GetObjectItemCaseSensitive(native, "SerialNumber");
    int family = settings_provenance_family(native);
    if (!cJSON_IsString(marker) || !marker->valuestring ||
        strcmp(marker->valuestring, "native_str") ||
        !cJSON_IsString(serial) || !serial->valuestring || !serial->valuestring[0] ||
        family == SETTINGS_FAMILY_UNKNOWN) goto done;

    mkdir(SD_SDCARD_DIR, 0775);
    mkdir(SD_SDCARD_DATALOG, 0775);
    if (edf_recover_atomic_file(SD_SDCARD_DIR "/Identification.json") != ESP_OK ||
        edf_recover_atomic_file(SD_SDCARD_DIR "/Identification.crc") != ESP_OK ||
        edf_recover_atomic_file(SD_SDCARD_DIR "/STR.edf") != ESP_OK)
        goto done;
    if (!exported_identity_compatible(native)) {
        ESP_LOGE(TAG, "native STR: existing export identity differs or is unavailable");
        goto done;
    }
    struct stat st;
    if (stat(SD_SDCARD_DIR "/Identification.json", &st) != 0) {
        if (edf_generate_identification_files(SD_SDCARD_DIR, native_path) != ESP_OK)
            goto done;
    }
    if (ensure_identification_crc() != ESP_OK) goto done;
    bool has_session = false;
    result = rebuild_native_from_latest_session(&has_session);
    if (result != ESP_OK || has_session) goto done;
    char recording_id[128];
    format_recording_id_from_ident(recording_id, sizeof(recording_id), 0, native);
    result = edf_generate_str_edf(SD_SDCARD_DIR, "X X X X 0000 0000", recording_id,
                                  "", NULL, native, NULL, NULL, 0, 0, 0);
done:
    cJSON_Delete(native);
    sd_storage_lease_release(SD_LEASE_EXPORT);
    return result;
}

esp_err_t edf_gen_generate(const char *session_dir, const char *session_id,
                           int64_t start_epoch_ms, int64_t end_epoch_ms,
                           int64_t clock_drift_ms)
{
    return edf_gen_generate_ex(SD_SDCARD_DIR, session_dir, session_id,
                               start_epoch_ms, end_epoch_ms, clock_drift_ms,
                               EDF_GEN_ALL);
}

/* Find another session's metadata file (`suffix`) in the same day folder.
 *
 * Used only when the session being exported has none of its own, which in
 * practice means it was reconstructed by crash recovery.  Picks the newest
 * candidate: session ids are timestamps, so the lexicographically largest is
 * the most recent, and therefore the closest description of the device state.
 * Returns false when the day has no other session to borrow from. */
static bool day_metadata_fallback(const char *session_dir, const char *session_id,
                                  const char *suffix, char *out_path,
                                  size_t out_len)
{
    if (!session_dir || !suffix || !out_path) return false;

    DIR *d = opendir(session_dir);
    if (!d) return false;

    char best[64] = {0};
    size_t suffix_len = strlen(suffix);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        size_t len = strlen(ent->d_name);
        if (len <= suffix_len || len >= sizeof(best)) continue;
        if (strcmp(ent->d_name + len - suffix_len, suffix) != 0) continue;
        /* Skip the session's own (missing) file if it somehow appears. */
        if (session_id && strncmp(ent->d_name, session_id, strlen(session_id)) == 0)
            continue;
        if (best[0] && strcmp(ent->d_name, best) <= 0) continue;

        char cand_path[512];
        int n = snprintf(cand_path, sizeof(cand_path), "%s/%s", session_dir, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(cand_path)) continue;
        cJSON *doc = edf_read_json_file(cand_path);
        bool valid = cJSON_IsObject(doc);
        cJSON_Delete(doc);
        if (!valid) continue;

        strlcpy(best, ent->d_name, sizeof(best));
    }
    closedir(d);

    if (!best[0]) return false;
    int n = snprintf(out_path, out_len, "%s/%s", session_dir, best);
    return n >= 0 && (size_t)n < out_len;
}

static const char *ident_get_serial(const cJSON *ident)
{
    const cJSON *j = ident ? cJSON_GetObjectItem(ident, "SerialNumber") : NULL;
    return (j && cJSON_IsString(j) && j->valuestring) ? j->valuestring : "";
}

static bool parse_8digit_day(const char *s, int *out_val)
{
    if (!s || strlen(s) != 8) return false;
    int v = 0;
    for (int i = 0; i < 8; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (s[i] - '0');
    }
    if (out_val) *out_val = v;
    return true;
}

/* Derive the parent streams directory, the grandparent sessions root, and the
 * day label from session_dir ("<sessions_root>/streams/<YYYYMMDD>").
 * Works both on the device (/somnotrace/.somnotrace/sessions/streams/YYYYMMDD)
 * and in host unit tests (<tmp>/streams/YYYYMMDD). */
static void resolve_session_roots(const char *session_dir,
                                  char *streams_root, size_t sr_len,
                                  char *sessions_root, size_t ssr_len,
                                  char *day_label, size_t dl_len)
{
    streams_root[0] = '\0';
    sessions_root[0] = '\0';
    day_label[0] = '\0';
    if (!session_dir) return;

    const char *last = strrchr(session_dir, '/');
    if (last && last > session_dir) {
        strlcpy(day_label, last + 1, dl_len);
        size_t plen = (size_t)(last - session_dir);
        if (plen >= sr_len) plen = sr_len - 1;
        memcpy(streams_root, session_dir, plen);
        streams_root[plen] = '\0';

        const char *prev = strrchr(streams_root, '/');
        if (prev && prev >= streams_root) {
            size_t gplen = (size_t)(prev - streams_root);
            if (gplen >= ssr_len) gplen = ssr_len - 1;
            memcpy(sessions_root, streams_root, gplen);
            sessions_root[gplen] = '\0';
        } else {
            strlcpy(sessions_root, SD_SESSIONS_DIR, ssr_len);
        }
    } else {
        strlcpy(streams_root, SD_STREAMS_DIR, sr_len);
        strlcpy(sessions_root, SD_SESSIONS_DIR, ssr_len);
    }
}

/* Search sibling day directories under streams_root for the chronologically
 * closest day that holds a metadata file ending with `suffix` ("_ident.json"
 * or "_settings.json").  When `want_serial` is non-empty and `suffix` is
 * "_settings.json", candidates whose sibling "_ident.json" names a different
 * SerialNumber are skipped so a machine swap never cross-pollinates settings. */
static bool cross_day_metadata_fallback(const char *streams_root,
                                        const char *current_day,
                                        const char *suffix,
                                        const char *want_serial,
                                        char *out_path, size_t out_len)
{
    if (!streams_root || !streams_root[0] || !suffix || !out_path) return false;

    DIR *d = opendir(streams_root);
    if (!d) return false;

    int cur_val = 0;
    bool have_cur = parse_8digit_day(current_day, &cur_val);
    int best_dist = INT_MAX;
    int best_day_val = -1;
    char best_path[420] = {0};

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        int cand_val = 0;
        if (!parse_8digit_day(ent->d_name, &cand_val)) continue;
        if (current_day && strcmp(ent->d_name, current_day) == 0) continue;

        int dist = have_cur ? abs(cand_val - cur_val) : 0;
        if (best_day_val >= 0 && (dist > best_dist ||
            (dist == best_dist && cand_val <= best_day_val))) {
            continue;
        }

        char cand_dir[360];
        int n = snprintf(cand_dir, sizeof(cand_dir), "%s/%s",
                         streams_root, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(cand_dir)) continue;

        char cand_file[420];
        if (!day_metadata_fallback(cand_dir, NULL, suffix,
                                   cand_file, sizeof(cand_file))) {
            continue;
        }

        if (want_serial && want_serial[0] &&
            strcmp(suffix, "_settings.json") == 0) {
            char cand_ident_path[420];
            if (day_metadata_fallback(cand_dir, NULL, "_ident.json",
                                      cand_ident_path, sizeof(cand_ident_path))) {
                cJSON *ci = edf_read_json_file(cand_ident_path);
                if (ci) {
                    const char *cs = ident_get_serial(ci);
                    bool mismatch = (cs[0] != '\0' && strcmp(cs, want_serial) != 0);
                    cJSON_Delete(ci);
                    if (mismatch) continue;
                }
            }
        }

        if (best_day_val < 0 || dist < best_dist ||
            (dist == best_dist && cand_val > best_day_val)) {
            best_dist = dist;
            best_day_val = cand_val;
            strlcpy(best_path, cand_file, sizeof(best_path));
        }
    }
    closedir(d);

    if (!best_path[0]) return false;
    strlcpy(out_path, best_path, out_len);
    return true;
}

/* Load "ident" or "settings" from <sessions_root>/device_metadata.json (falling
 * back to SD_DEVICE_METADATA_PATH).  When `want_serial` is non-empty, rejects a
 * snapshot whose "serial" belongs to a different machine. */
static cJSON *device_snapshot_fallback(const char *sessions_root,
                                       const char *field,
                                       const char *want_serial)
{
    char path[360];
    cJSON *snap = NULL;
    if (sessions_root && sessions_root[0]) {
        snprintf(path, sizeof(path), "%s/device_metadata.json", sessions_root);
        snap = edf_read_json_file(path);
    }
    if (!snap && (!sessions_root || strcmp(sessions_root, SD_SESSIONS_DIR) != 0)) {
        snap = edf_read_json_file(SD_DEVICE_METADATA_PATH);
    }
    if (!snap) return NULL;

    if (want_serial && want_serial[0]) {
        const cJSON *js = cJSON_GetObjectItem(snap, "serial");
        const char *snap_serial = (js && cJSON_IsString(js) && js->valuestring)
                                ? js->valuestring : "";
        if (!snap_serial[0]) {
            const cJSON *id_obj = cJSON_GetObjectItem(snap, "ident");
            snap_serial = ident_get_serial(id_obj);
        }
        if (snap_serial[0] && strcmp(snap_serial, want_serial) != 0) {
            cJSON_Delete(snap);
            return NULL;
        }
    }

    cJSON *child = cJSON_DetachItemFromObject(snap, field);
    cJSON_Delete(snap);
    if (child && !cJSON_IsObject(child)) {
        cJSON_Delete(child);
        return NULL;
    }
    return child;
}

/* Pre-gated (imported) session marker read from <id>_session.json.  Kept
 * out of line: its 656-byte path buffer would otherwise sit in
 * edf_gen_generate_ex's frame for the whole export — that function already
 * has the deepest frame on every export call chain (post-therapy worker,
 * httpd "rebuild day", importer worker). */
typedef struct {
    bool    pre_gated;
    int64_t wav_off;                    /* waveform_offset_ms, validated */
    bool    emit_brp, emit_sa2, emit_pld;
    bool    has_tz;                     /* AS11 UTC offset saved with the session */
    int32_t tz_offset_s;
} pre_gate_info_t;

static __attribute__((noinline)) void
read_pre_gate_info(const char *session_dir, const char *session_id,
                   pre_gate_info_t *out)
{
    out->pre_gated = false;
    out->wav_off = 0;
    out->emit_brp = out->emit_sa2 = out->emit_pld = true;
    out->has_tz = false;
    out->tz_offset_s = 0;

    char manifest_path[656];
    snprintf(manifest_path, sizeof(manifest_path), "%s/%s_session.json",
             session_dir, session_id);
    cJSON *mani = edf_read_json_file(manifest_path);
    cJSON *jtz = mani ? cJSON_GetObjectItem(mani, "device_tz_offset_s") : NULL;
    if (jtz && cJSON_IsNumber(jtz)) {
        out->has_tz = true;
        out->tz_offset_s = (int32_t)jtz->valuedouble;
    }
    cJSON *jpg = mani ? cJSON_GetObjectItem(mani, "pre_gated") : NULL;
    out->pre_gated = jpg && cJSON_IsTrue(jpg);
    if (out->pre_gated) {
        cJSON *jo = cJSON_GetObjectItem(mani, "waveform_offset_ms");
        if (jo && cJSON_IsNumber(jo)) out->wav_off = (int64_t)jo->valuedouble;
        if (out->wav_off < -2000 || out->wav_off > 120000) out->wav_off = 0;
        cJSON *c;
        if ((c = cJSON_GetObjectItem(mani, "brp_samples")) &&
            cJSON_IsNumber(c) && c->valuedouble <= 0) out->emit_brp = false;
        if ((c = cJSON_GetObjectItem(mani, "sa2_samples")) &&
            cJSON_IsNumber(c) && c->valuedouble <= 0) out->emit_sa2 = false;
        if ((c = cJSON_GetObjectItem(mani, "pld_samples")) &&
            cJSON_IsNumber(c) && c->valuedouble <= 0) out->emit_pld = false;
    }
    cJSON_Delete(mani);
}

/* Empty / standby sessions captured without _ZLE or MaskOn contain ~0.1 cmH2O
 * flat pressure.  Require at least 10 s (250 samples @ 25 Hz) at >= 2.00 cmH2O
 * before exporting an ungated capture so false triggers never reach SDCARD/. */
#define EDF_NO_THERAPY_PRESS_MIN      200
#define EDF_NO_THERAPY_PRESS_SAMPLES  250

static __attribute__((noinline)) bool
snt_has_therapy_pressure(const char *session_dir, const char *session_id)
{
    char path[300];
    int stride = 1;
    int offset = 0;

    snprintf(path, sizeof(path), "%s/%s_press.snt", session_dir, session_id);
    if (snt4_file_is_gzip(path)) {
        static const char *const k_p[1] = { "press" };
        snt4_reader_t *r4 = snt4_reader_open(path);
        if (!r4) return true;
        uint32_t high = 0, cap = 512;
        int16_t *buf = heap_caps_malloc(cap * sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        snt4_record_t rec;
        bool ok = false;
        while (buf && !ok && snt4_reader_next(r4, &rec) > 0) {
            if (rec.type != SNT4_REC_DATA_BLOCK || !rec.stream ||
                strcmp(rec.stream->stream_type, "cpap.press") != 0 ||
                rec.block.n_samples == 0)
                continue;
            if (rec.block.n_samples > cap) {
                int16_t *nb = heap_caps_realloc(buf, rec.block.n_samples * sizeof(int16_t),
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (!nb) break;
                buf = nb;
                cap = rec.block.n_samples;
            }
            void *ptrs[1] = { buf };
            if (snt4_reader_decode_channels(&rec, k_p, ptrs, 1) != 0) break;
            for (uint32_t i = 0; i < rec.block.n_samples; i++) {
                if (buf[i] >= EDF_NO_THERAPY_PRESS_MIN) {
                    if (++high >= EDF_NO_THERAPY_PRESS_SAMPLES) { ok = true; break; }
                }
            }
        }
        free(buf);
        snt4_reader_close(r4);
        return ok;
    }

    FILE *pf = fopen(path, "rb");
    if (!pf) {
        snprintf(path, sizeof(path), "%s/%s_brp.snt", session_dir, session_id);
        pf = fopen(path, "rb");
        if (!pf) return true;
        stride = 2;
        offset = 1;
    }

    snt_header_t hdr;
    if (snt_read_header(pf, &hdr) != 0) {
        fclose(pf);
        return true;
    }

    int16_t buf[512];
    uint32_t high = 0;
    for (;;) {
        size_t n = fread(buf, sizeof(int16_t), 512, pf);
        if (n == 0) break;
        for (size_t i = (size_t)offset; i < n; i += (size_t)stride) {
            if (buf[i] >= EDF_NO_THERAPY_PRESS_MIN) {
                high++;
                if (high >= EDF_NO_THERAPY_PRESS_SAMPLES) {
                    fclose(pf);
                    return true;
                }
            }
        }
    }
    fclose(pf);
    return false;
}

typedef struct {
    char root_datalog[200], root_settings[200];
    char day_folder[16], day_dir[240], ts_prefix[32];
    char streams_root[300], sessions_root[300], dir_day_label[16];
    char self_ident_path[330], ident_path[420];
    char self_settings_path[330], settings_path[420], events_snt_path[330];
} edf_gen_paths_t;

/* These aliases are scoped to this function. Each invocation owns its paths,
 * keeping export scratch off nested worker stacks without global state. */
#define root_datalog       (paths->root_datalog)
#define root_settings      (paths->root_settings)
#define day_folder         (paths->day_folder)
#define day_dir            (paths->day_dir)
#define ts_prefix          (paths->ts_prefix)
#define streams_root       (paths->streams_root)
#define sessions_root      (paths->sessions_root)
#define dir_day_label      (paths->dir_day_label)
#define self_ident_path    (paths->self_ident_path)
#define ident_path         (paths->ident_path)
#define self_settings_path (paths->self_settings_path)
#define settings_path      (paths->settings_path)
#define events_snt_path    (paths->events_snt_path)

esp_err_t edf_gen_generate_ex(const char *out_root,
                              const char *session_dir, const char *session_id,
                              int64_t start_epoch_ms, int64_t end_epoch_ms,
                              int64_t clock_drift_ms, uint32_t flags)
{
    if (!session_dir || !session_id || !out_root) return ESP_ERR_INVALID_ARG;
    if (!sd_storage_is_ready()) {
        ESP_LOGW(TAG, "SD not ready, skipping EDF generation");
        return ESP_ERR_INVALID_STATE;
    }

    /* Serialise against other exports, day rebuilds and destructive actions.
     * Recursive, so a rebuild that already holds the lease can call in here. */
    bool have_lease = sd_storage_lease_acquire(SD_LEASE_EXPORT, 120000);
    if (!have_lease) {
        ESP_LOGW(TAG, "export lease unavailable, skipping EDF generation");
        return ESP_ERR_TIMEOUT;
    }
    /* Reject sessions with invalid timestamps — these result from crash
     * recovery on 0-byte .snt files and would produce bogus 19691231 folders. */
    if (start_epoch_ms < 946684800000LL) {  /* < 2000-01-01T00:00:00Z */
        ESP_LOGW(TAG, "invalid start_epoch_ms=%lld, skipping EDF generation for %s",
                 (long long)start_epoch_ms, session_id);
        sd_storage_lease_release(SD_LEASE_EXPORT);
        return ESP_ERR_INVALID_ARG;
    }

    edf_gen_paths_t *paths = heap_caps_calloc(1, sizeof(*paths),
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!paths) {
        sd_storage_lease_release(SD_LEASE_EXPORT);
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "=== EDF GENERATION START ===");
    ESP_LOGI(TAG, "session=%s id=%s drift=%lldms",
             session_dir, session_id, (long long)clock_drift_ms);
    ESP_LOGI(TAG, "start_epoch_ms=%lld end_epoch_ms=%lld",
             (long long)start_epoch_ms, (long long)end_epoch_ms);

    /* ── Create SDCARD export directory structure ──
     * EDF files go to /somnotrace/SDCARD/DATALOG/YYYYMMDD/
     * STR.edf goes to /somnotrace/SDCARD/STR.edf (root level)
     * Identification.json goes to /somnotrace/SDCARD/
     * This is the ResMed-compatible SD card image, fully derived from .somnotrace/sessions/ */
    /* Output paths are derived from out_root so a day rebuild can generate
     * into a staging tree and publish only on success. */
    snprintf(root_datalog, sizeof(root_datalog), "%s/DATALOG", out_root);
    snprintf(root_settings, sizeof(root_settings), "%s/SETTINGS", out_root);

    mkdir(out_root, 0775);
    mkdir(root_datalog, 0775);
    mkdir(root_settings, 0775);

    /* The SDCARD export uses NTP-corrected time throughout: DATALOG days,
     * filenames, EDF headers, STR session boundaries, and annotations must
     * agree so importers group sessions correctly and graphs show real time. */

    /* Create date subdirectory inside DATALOG (noon-based day using AS11 offset).
     * Layout: DATALOG/YYYYMMDD/YYYYMMDD_HHMMSS_TYPE.edf */
    as11_time_noon_day(start_epoch_ms - clock_drift_ms, day_folder, sizeof(day_folder));

    snprintf(day_dir, sizeof(day_dir), "%s/%s", root_datalog, day_folder);
    mkdir(day_dir, 0775);

    /* Session timestamp prefix for EVE/CSL EDF filenames (NTP TherapyStart). */
    as11_time_format_session_prefix(start_epoch_ms, ts_prefix, sizeof(ts_prefix));

    /* ── Load post-therapy data from .somnotrace/sessions/streams/YYYYMMDD/ ──
     * Files use prefix-based naming: <session_id>_ident.json, etc. */

    /* Read identification.json for EDF header fields.
     *
     * Fallback hierarchy when <session_id>_ident.json is missing (e.g. a
     * crash-recovered session or a stop-time BLE timeout):
     *   1. Another session's _ident.json in the same day folder
     *   2. The closest day's _ident.json in streams/
     *   3. The pre-stream device_metadata.json snapshot
     * When a fallback succeeds, <session_id>_ident.json is backfilled so
     * edf_generate_identification_files() and future rebuilds find it in place. */
    resolve_session_roots(session_dir, streams_root, sizeof(streams_root),
                          sessions_root, sizeof(sessions_root),
                          dir_day_label, sizeof(dir_day_label));
    const char *lookup_day = dir_day_label[0] ? dir_day_label : day_folder;

    snprintf(self_ident_path, sizeof(self_ident_path), "%s/%s_ident.json",
             session_dir, session_id);
    strlcpy(ident_path, self_ident_path, sizeof(ident_path));

    cJSON *ident = edf_read_json_file(ident_path);
    if (!ident && day_metadata_fallback(session_dir, session_id, "_ident.json",
                                        ident_path, sizeof(ident_path))) {
        ident = edf_read_json_file(ident_path);
        if (ident) {
            ESP_LOGW(TAG, "session %s has no ident.json — using %s from the same day",
                     session_id, ident_path);
        }
    }
    if (!ident && cross_day_metadata_fallback(streams_root, lookup_day, "_ident.json",
                                              NULL, ident_path, sizeof(ident_path))) {
        ident = edf_read_json_file(ident_path);
        if (ident) {
            ESP_LOGW(TAG, "session %s has no ident.json — using %s from another day",
                     session_id, ident_path);
            if (!(flags & EDF_GEN_REQUIRE_NATIVE_ID)) {
                if (edf_write_json_file(self_ident_path, ident) == ESP_OK)
                    strlcpy(ident_path, self_ident_path, sizeof(ident_path));
            }
        }
    }
    if (!ident) {
        ident = device_snapshot_fallback(sessions_root, "ident", NULL);
        if (ident) {
            ESP_LOGW(TAG, "session %s has no ident.json — using device_metadata.json snapshot",
                     session_id);
            if (!(flags & EDF_GEN_REQUIRE_NATIVE_ID)) {
                if (edf_write_json_file(self_ident_path, ident) == ESP_OK)
                    strlcpy(ident_path, self_ident_path, sizeof(ident_path));
            }
        }
    }

    if ((flags & EDF_GEN_REQUIRE_NATIVE_ID) && !ident_matches_native(ident)) {
        ESP_LOGE(TAG, "session %s identity does not match native STR", session_id);
        cJSON_Delete(ident);
        free(paths);
        sd_storage_lease_release(SD_LEASE_EXPORT);
        return ESP_ERR_INVALID_STATE;
    }
    const char *ident_serial = ident_get_serial(ident);

    /* Read settings.json for CurrentSettings.json. STR history independently
     * checks the provenance and machine identity of each daily snapshot.
     *
     * Fallback hierarchy when <session_id>_settings.json is missing:
     *   1. Another session's _settings.json in the same day folder
     *   2. summaries/<day>.settings.json
     *   3. The closest day's _settings.json in streams/ (same SerialNumber)
     *   4. The pre-stream device_metadata.json snapshot (same SerialNumber) */
    snprintf(self_settings_path, sizeof(self_settings_path), "%s/%s_settings.json",
             session_dir, session_id);
    bool settings_historical = false;
    snprintf(settings_path, sizeof(settings_path), "%s/%s.live.settings.json",
             session_dir, session_id);
    cJSON *settings = edf_read_json_file(settings_path);
    if (!settings) {
        snprintf(settings_path, sizeof(settings_path), "%s/%s.cached.settings.json",
                 session_dir, session_id);
        settings = edf_read_json_file(settings_path);
        settings_historical = settings != NULL;
    }
    if (!settings) {
        strlcpy(settings_path, self_settings_path, sizeof(settings_path));
        settings = edf_read_json_file(settings_path);
    }
    if (!settings && day_metadata_fallback(session_dir, session_id, "_settings.json",
                                           settings_path, sizeof(settings_path))) {
        settings = edf_read_json_file(settings_path);
        settings_historical = settings != NULL;
        if (settings) {
            ESP_LOGW(TAG, "session %s has no settings.json — using %s from the same day",
                     session_id, settings_path);
        }
    }
    if (!settings && sessions_root[0]) {
        snprintf(settings_path, sizeof(settings_path), "%s/summaries/%s.settings.json",
                 sessions_root, lookup_day);
        settings = edf_read_json_file(settings_path);
        settings_historical = settings != NULL;
        if (settings) {
            ESP_LOGW(TAG, "session %s has no settings.json — using %s",
                     session_id, settings_path);
        }
    }
    if (!settings && sessions_root[0] && ident) {
        /* Bridge-imported sessions have no live snapshot; the native STR
         * daily snapshot is their settings source.  Require the same
         * serial/family and current-session coverage before using it. */
        snprintf(settings_path, sizeof(settings_path),
                 "%s/summaries/%s.imported.settings.json",
                 sessions_root, lookup_day);
        cJSON *imported = edf_read_json_file(settings_path);
        int family = settings_provenance_family(ident);
        const char *imported_serial = settings_provenance_serial(imported);
        if (imported &&
            settings_provenance_is(imported, SETTINGS_SOURCE_IMPORTED_STR,
                                   lookup_day, NULL) &&
            imported_serial && ident_serial &&
            !strcmp(imported_serial, ident_serial) &&
            family != SETTINGS_FAMILY_UNKNOWN &&
            settings_provenance_is_family(imported, family) &&
            settings_provenance_covers_sessions(imported, lookup_day)) {
            settings = imported;
            settings_historical = true;
            ESP_LOGW(TAG, "session %s has no settings.json — using imported "
                     "STR settings %s", session_id, settings_path);
        } else {
            cJSON_Delete(imported);
        }
    }
    if (!settings && cross_day_metadata_fallback(streams_root, lookup_day, "_settings.json",
                                                 ident_serial, settings_path,
                                                 sizeof(settings_path))) {
        settings = edf_read_json_file(settings_path);
        settings_historical = settings != NULL;
        if (settings) {
            ESP_LOGW(TAG, "session %s has no settings.json — using %s from another day",
                     session_id, settings_path);
        }
    }
    if (!settings) {
        settings = device_snapshot_fallback(sessions_root, "settings", ident_serial);
        settings_historical = settings != NULL;
        if (settings) {
            ESP_LOGW(TAG, "session %s has no settings.json — using device_metadata.json snapshot",
                     session_id);
        }
    }
    ESP_LOGI(TAG, "settings.json: path=%s %s", settings_path,
             settings ? "loaded OK" : "FAILED to load");

    /* Refuse to write headerless EDFs (with blank SRN=/MID=/VID=) when no
     * identification source exists anywhere on the card.  Because upload_scan
     * treats per-session EDFs as immutable once written, publishing headerless
     * files into DATALOG/ would lock them into the upload index and break
     * downstream importers (Aerivue, SleepHQ, OSCAR). */
    if (!ident) {
        ESP_LOGW(TAG, "session %s has no device identification available — "
                 "aborting EDF generation to avoid headerless export",
                 session_id);
        rmdir(day_dir);
        if (settings) cJSON_Delete(settings);
        free(paths);
        sd_storage_lease_release(SD_LEASE_EXPORT);
        return ESP_FAIL;
    }

    /* Path to events source (_overview.snt for SNTv4, fallback _events.snt) */
    snprintf(events_snt_path, sizeof(events_snt_path), "%s/%s_overview.snt", session_dir, session_id);
    if (!snt4_file_is_gzip(events_snt_path)) {
        snprintf(events_snt_path, sizeof(events_snt_path), "%s/%s_events.snt", session_dir, session_id);
    }

    /* ── Build EDF header timestamps ──
     *
     * AS11 uses two different start timestamps:
     *   - EVE/CSL: TherapyStart (session start event)
     *   - BRP/PLD/SA2: _ZLE (Zero Leak Estimate) gating signal, falling
     *     back to MaskOn if _ZLE is unavailable.  _ZLE is the AS11's
     *     actual data gating signal; MaskOn is ~7s after TherapyStart.
     * The .snt files capture from TherapyStart, so BRP/PLD/SA2 need
     * skip_samples to discard pre-_ZLE/pre-MaskOn data.
     *
     * SDCARD EDF headers and filenames use NTP time.  The STR generator
     * applies the same correction to its AS11-derived MaskOn/MaskOff values. */

    /* TherapyStart timestamp (for EVE/CSL, NTP clock domain). */
    int64_t edf_start_ms = start_epoch_ms;
    char start_date[16], start_time[16];
    as11_time_format_edf_datetime(edf_start_ms, start_date, sizeof(start_date),
                        start_time, sizeof(start_time));

    /* BRP/PLD/SA2 gating windows (NTP clock domain).
     * Prefer _ZLE (Zero Leak Estimate) ValueChange — the AS11's actual
     * data gating signal — over MaskOn.  Fall back to MaskOn if _ZLE
     * is not available (e.g. older sessions or subscription not accepted).
     * Rationale: https://github.com/ilyakruchinin/SomnoTrace/issues/20#issuecomment-4975037843
     *
     * When a user removes the mask mid-session without stopping therapy,
     * the AS11 toggles _ZLE 1→0→1 and emits one BRP/PLD/SA2 triplet per
     * (_ZLE=1 → _ZLE=0) window while keeping a single EVE/CSL pair. */
    typedef struct {
        int64_t  start_ms;
        uint32_t brp_skip, sa2_skip, pld_skip;
        uint32_t brp_max,  sa2_max,  pld_max;
    } edf_wave_win_t;
    edf_wave_win_t wave_wins[EDF_MAX_ZLE_WINDOWS];
    int n_wave_wins = 0;
    /* True once a real data-gating signal (_ZLE rising or MaskOn) was found.
     * When false the AS11 never began delivering gated flow data. */
    bool therapy_gated = false;
    /* Per-file wave emission: a pre_gated (imported) session emits a wave
     * EDF only when its stream actually holds samples — annotation-only
     * sessions export EVE/CSL alone, matching what the AS11 writes for
     * mask-less sessions (no 0-record BRP/PLD/SA2). */
    bool emit_brp = true, emit_sa2 = true, emit_pld = true;
    {
        /* Imported sessions (edf_import) carry pre-gated waveforms: the
         * .snt streams already start at MaskOn and end at MaskOff —
         * waveform_offset_ms after the session's TherapyStart anchor — so
         * neither _ZLE/MaskOn leading-sample skip nor MaskOff tail
         * truncation applies. */
        pre_gate_info_t pg;
        read_pre_gate_info(session_dir, session_id, &pg);
        bool pre_gated = pg.pre_gated;
        if (pre_gated) {
            int64_t ws = start_epoch_ms + pg.wav_off;
            if (ws >= end_epoch_ms)
                ws = start_epoch_ms;
            memset(&wave_wins[0], 0, sizeof(wave_wins[0]));
            wave_wins[0].start_ms = ws;
            n_wave_wins = 1;
            therapy_gated = true;
            emit_brp = pg.emit_brp;
            emit_sa2 = pg.emit_sa2;
            emit_pld = pg.emit_pld;
            ESP_LOGI(TAG, "pre_gated: maskon_start=%lld (offset %lld ms, "
                          "streams already gated — no skip)",
                     (long long)ws, (long long)pg.wav_off);
        }

        if (!pre_gated) {
            edf_zle_window_t zle_wins[EDF_MAX_ZLE_WINDOWS];
            int nz = edf_find_zle_windows(events_snt_path, clock_drift_ms,
                                          zle_wins, EDF_MAX_ZLE_WINDOWS);
            /* Drop edges outside the recording first: joined to a good window,
             * they would take it with them. */
            int n_found = nz;
            nz = 0;
            for (int i = 0; i < n_found; i++) {
                int64_t ws = zle_wins[i].start_ms;
                if (ws >= start_epoch_ms && ws < end_epoch_ms) {
                    zle_wins[nz++] = zle_wins[i];
                } else {
                    ESP_LOGW(TAG, "_ZLE[%d] NTP time %lld out of session range "
                                 "[%lld, %lld), skipping",
                             i, (long long)ws,
                             (long long)start_epoch_ms,
                             (long long)end_epoch_ms);
                }
            }
            if (pg.has_tz)
                nz = edf_join_noon_restarts(zle_wins, nz, clock_drift_ms, pg.tz_offset_s);
            int64_t win_durs[EDF_MAX_ZLE_WINDOWS];
            int64_t maskoff_ntp_cached = -1;
            bool maskoff_checked = false;

            for (int i = 0; i < nz; i++) {
                int64_t ws = zle_wins[i].start_ms;
                int64_t we = zle_wins[i].end_ms;
                const char *end_src = "_ZLE-falling";
                if (we == 0) {
                    if (!maskoff_checked) {
                        int64_t moff_as11 = edf_find_mask_off_time(events_snt_path);
                        if (moff_as11 > 0)
                            maskoff_ntp_cached = moff_as11 + clock_drift_ms;
                        maskoff_checked = true;
                    }
                    if (maskoff_ntp_cached > zle_wins[i].last_on_ms &&
                        maskoff_ntp_cached <= end_epoch_ms) {
                        we = maskoff_ntp_cached;
                        end_src = "MaskOff";
                    }
                }
                (void)end_src;

                edf_wave_win_t w;
                memset(&w, 0, sizeof(w));
                w.start_ms = ws;
                int64_t skip_ms = ws - start_epoch_ms;
                w.brp_skip = edf_ms_to_samples_25hz(skip_ms);
                w.sa2_skip = edf_ms_to_samples_1hz(skip_ms);
                w.pld_skip = edf_ms_to_samples_pld(skip_ms);
                ESP_LOGI(TAG, "_ZLE[%d]: ntp=%lld skip_ms=%lld "
                             "brp_skip=%u sa2_skip=%u pld_skip=%u",
                         i, (long long)ws, (long long)skip_ms,
                         (unsigned)w.brp_skip, (unsigned)w.sa2_skip,
                         (unsigned)w.pld_skip);

                int64_t eff_end = end_epoch_ms;
                if (we > 0) {
                    if (we > ws && we <= end_epoch_ms) {
                        int64_t dur_ms = we - ws;
                        eff_end = we;
                        w.brp_max = edf_ms_to_samples_25hz(dur_ms);
                        w.sa2_max = edf_ms_to_samples_1hz(dur_ms);
                        w.pld_max = edf_ms_to_samples_pld(dur_ms);
                        ESP_LOGI(TAG, "end[%d] (%s): ntp=%lld dur_ms=%lld "
                                     "brp_max=%u sa2_max=%u pld_max=%u",
                                 i, end_src, (long long)we, (long long)dur_ms,
                                 (unsigned)w.brp_max, (unsigned)w.sa2_max,
                                 (unsigned)w.pld_max);
                    } else {
                        ESP_LOGW(TAG, "end[%d] (%s) NTP time %lld out of range "
                                     "(%lld, %lld], no end truncation",
                                 i, end_src, (long long)we,
                                 (long long)ws, (long long)end_epoch_ms);
                    }
                } else {
                    ESP_LOGI(TAG, "_ZLE[%d]: open at EOF, no end truncation", i);
                }

                win_durs[n_wave_wins] = eff_end - ws;
                wave_wins[n_wave_wins++] = w;
            }

            if (n_wave_wins > 0) {
                therapy_gated = true;
                if (n_wave_wins > 1) {
                    int kept = 0;
                    for (int i = 0; i < n_wave_wins; i++) {
                        if (win_durs[i] >= 60000)
                            wave_wins[kept++] = wave_wins[i];
                    }
                    if (kept > 0)
                        n_wave_wins = kept;
                    else
                        n_wave_wins = 1;
                }
            } else {
                if (n_found == 0)
                    ESP_LOGI(TAG, "_ZLE not found in events.snt, using MaskOn");
                /* Fall back to MaskOn / MaskOff */
                edf_wave_win_t w;
                memset(&w, 0, sizeof(w));
                w.start_ms = start_epoch_ms;

                int64_t maskon_as11 = edf_find_mask_on_time(events_snt_path);
                if (maskon_as11 > 0) {
                    int64_t maskon_ntp = maskon_as11 + clock_drift_ms;
                    if (maskon_ntp > start_epoch_ms && maskon_ntp < end_epoch_ms) {
                        w.start_ms = maskon_ntp;
                        therapy_gated = true;
                        int64_t skip_ms = maskon_ntp - start_epoch_ms;
                        w.brp_skip = edf_ms_to_samples_25hz(skip_ms);
                        w.sa2_skip = edf_ms_to_samples_1hz(skip_ms);
                        w.pld_skip = edf_ms_to_samples_pld(skip_ms);
                        ESP_LOGI(TAG, "MaskOn: as11=%lld ntp=%lld skip_ms=%lld "
                                     "brp_skip=%u sa2_skip=%u pld_skip=%u",
                                 (long long)maskon_as11, (long long)maskon_ntp,
                                 (long long)skip_ms,
                                 (unsigned)w.brp_skip, (unsigned)w.sa2_skip,
                                 (unsigned)w.pld_skip);
                    } else {
                        ESP_LOGW(TAG, "MaskOn NTP time %lld out of session range "
                                     "[%lld, %lld], using TherapyStart",
                                 (long long)maskon_ntp,
                                 (long long)start_epoch_ms,
                                 (long long)end_epoch_ms);
                    }
                } else {
                    ESP_LOGI(TAG, "MaskOn not found in events.snt, using TherapyStart "
                                 "for BRP/PLD/SA2");
                }

                int64_t maskoff_as11 = edf_find_mask_off_time(events_snt_path);
                if (maskoff_as11 > 0) {
                    int64_t end_ntp = maskoff_as11 + clock_drift_ms;
                    if (end_ntp > w.start_ms && end_ntp <= end_epoch_ms) {
                        int64_t dur_ms = end_ntp - w.start_ms;
                        w.brp_max = edf_ms_to_samples_25hz(dur_ms);
                        w.sa2_max = edf_ms_to_samples_1hz(dur_ms);
                        w.pld_max = edf_ms_to_samples_pld(dur_ms);
                        ESP_LOGI(TAG, "end (MaskOff): ntp=%lld dur_ms=%lld "
                                     "brp_max=%u sa2_max=%u pld_max=%u",
                                 (long long)end_ntp, (long long)dur_ms,
                                 (unsigned)w.brp_max, (unsigned)w.sa2_max,
                                 (unsigned)w.pld_max);
                    } else {
                        ESP_LOGW(TAG, "end (MaskOff) NTP time %lld out of range "
                                     "(%lld, %lld], no end truncation",
                                 (long long)end_ntp,
                                 (long long)w.start_ms,
                                 (long long)end_epoch_ms);
                    }
                } else {
                    ESP_LOGI(TAG, "no _ZLE falling edge or MaskOff in events.snt, "
                                  "no end truncation");
                }
                wave_wins[0] = w;
                n_wave_wins = 1;
            }
        }   /* !pre_gated */
    }
    /* ── Aborted session with no therapy: emit no per-session files ──
     * The AS11 writes no DATALOG files at all for a session where the mask was
     * never detected as on and no gated flow data was produced (e.g. therapy
     * started then SmartStop fired seconds later).  Previously we still emitted
     * header-only 0-record BRP/PLD/SA2 files while skipping EVE/CSL — breaking
     * an invariant the AS11 holds without exception (all 31 zero-record
     * sessions in a reference export carry a matching EVE+CSL pair) and adding
     * a spurious session to the day.
     *
     * Both conditions are required.  A session with no gating signal but a
     * meaningful amount of data (e.g. an older recording, or one where the
     * _ZLE/MaskOn subscription was not accepted) is still exported, since the
     * AS11 would have written files for it and discarding it would lose real
     * data.  "Meaningful" = at least one full 60 s data record of BRP samples. */
    bool no_therapy = false;
    if (!therapy_gated) {
        char brp_snt[300];
        snprintf(brp_snt, sizeof(brp_snt), "%s/%s_flow.snt", session_dir, session_id);
        uint32_t brp_samples = 0;
        if (snt4_file_is_gzip(brp_snt)) {
            snt4_reader_t *r4 = snt4_reader_open(brp_snt);
            if (r4) {
                snt4_record_t rec;
                while (snt4_reader_next(r4, &rec) > 0) {
                    if (rec.type == SNT4_REC_DATA_BLOCK && rec.stream &&
                        strcmp(rec.stream->stream_type, "cpap.flow") == 0)
                        brp_samples += rec.block.n_samples;
                }
                snt4_reader_close(r4);
            }
        } else {
            FILE *bf = fopen(brp_snt, "rb");
            if (!bf) {
                snprintf(brp_snt, sizeof(brp_snt), "%s/%s_brp.snt", session_dir, session_id);
                bf = fopen(brp_snt, "rb");
            }
            if (bf) {
                snt_header_t bhdr;
                if (snt_read_header(bf, &bhdr) == ESP_OK)
                    brp_samples = bhdr.sample_count;
                fclose(bf);
            }
        }
        if (brp_samples < 1500 || !snt_has_therapy_pressure(session_dir, session_id)) {
            no_therapy = true;
            ESP_LOGI(TAG, "session %s: no _ZLE/MaskOn and no therapeutic flow/pressure "
                          "(samples=%u) — skipping all per-session EDF files",
                     session_id, (unsigned)brp_samples);

            /* The day folder was created before we knew there would be nothing
             * to put in it.  Leaving it behind makes the card look as though a
             * day exists, which skews anything that enumerates DATALOG — the
             * uploader's day window included.  rmdir() only succeeds on an
             * empty directory, so a day that already holds real sessions is
             * untouched. */
            if (rmdir(day_dir) == 0) {
                ESP_LOGI(TAG, "removed empty day folder %s", day_dir);
            }
        }
    }

    /* Recording ID: TherapyStart for EVE/CSL, MaskOn/_ZLE for BRP/PLD/SA2. */
    char recording_id[128];       /* TherapyStart-based (EVE/CSL) */
    format_recording_id_from_ident(recording_id, sizeof(recording_id),
                        edf_start_ms, ident);

    /* Patient ID has CRC filled in by edf_write_header.
     * Initial value is the "X X X X" prefix with placeholder zeros. */
    char patient_id[81] = "X X X X 0000 0000";

    int errors = 0;
    bool allocation_failed = false;

    for (int wi = 0; wi < n_wave_wins && (flags & EDF_GEN_PER_SESSION) && !no_therapy; wi++) {
        const edf_wave_win_t *w = &wave_wins[wi];
        char maskon_date[16], maskon_time[16];
        as11_time_format_edf_datetime(w->start_ms, maskon_date, sizeof(maskon_date),
                            maskon_time, sizeof(maskon_time));
        char maskon_ts_prefix[32];
        as11_time_format_session_prefix(w->start_ms, maskon_ts_prefix,
                          sizeof(maskon_ts_prefix));
        char maskon_recording_id[128]; /* MaskOn-based (BRP/PLD/SA2) */
        format_recording_id_from_ident(maskon_recording_id, sizeof(maskon_recording_id),
                            w->start_ms, ident);

        /* ── Generate BRP.edf (25 Hz breath waveform) ──
         * v2 format: flow.snt + press.snt (separate 1-ch files).
         * v1 (backwards compat): brp.snt (single 2-ch interleaved file).
         * Try v2 first; if flow.snt doesn't exist, fall back to v1 brp.snt. */
        if (emit_brp) {
            char snt_path[300], edf_path[350], press_path[300];
            snprintf(snt_path, sizeof(snt_path), "%s/%s_flow.snt", session_dir, session_id);
            snprintf(press_path, sizeof(press_path), "%s/%s_press.snt", session_dir, session_id);
            snprintf(edf_path, sizeof(edf_path), "%s/%s_BRP.edf", day_dir, maskon_ts_prefix);

            static const edf_signal_def_t brp_sigs[] = {
                { .label = "Flow.40ms", .transducer = "",
                  .unit = "L/s", .phys_min = -2.0, .phys_max = 3.0,
                  .dig_min = -1000, .dig_max = 1500,
                  .prefilter = "", .samples_per_record = 1500 },
                { .label = "Press.40ms", .transducer = "",
                  .unit = "cmH2O", .phys_min = 0.0, .phys_max = 40.0,
                  .dig_min = 0, .dig_max = 2000,
                  .prefilter = "", .samples_per_record = 1500 },
            };

            /* Check if v2 flow.snt exists; if not, fall back to v1 brp.snt */
            struct stat st_test;
            const char *press_arg = press_path;
            if (stat(snt_path, &st_test) != 0) {
                /* v1 fallback: use brp.snt (2-ch interleaved, no second file) */
                snprintf(snt_path, sizeof(snt_path), "%s/%s_brp.snt", session_dir, session_id);
                press_arg = NULL;
            }
            esp_err_t err = edf_convert_snt_to_edf(snt_path, edf_path, patient_id, maskon_recording_id,
                                                   maskon_date, maskon_time, brp_sigs, 2, "60.00",
                                                   NULL, w->brp_skip, w->brp_max, press_arg);
            if (err != ESP_OK) {
                allocation_failed |= err == ESP_ERR_NO_MEM;
                errors++;
            }
        }

        /* ── Generate SA2.edf (1 Hz SpO2/pulse) ── */
        if (emit_sa2) {
            char snt_path[300], edf_path[350];
            snprintf(snt_path, sizeof(snt_path), "%s/%s_overview.snt", session_dir, session_id);
            if (!snt4_file_is_gzip(snt_path)) {
                snprintf(snt_path, sizeof(snt_path), "%s/%s_sa2.snt", session_dir, session_id);
            }
            snprintf(edf_path, sizeof(edf_path), "%s/%s_SA2.edf", day_dir, maskon_ts_prefix);

            static const edf_signal_def_t sa2_sigs[] = {
                { .label = "Pulse.1s", .transducer = "",
                  .unit = "bpm", .phys_min = 0.0, .phys_max = 300.0,
                  .dig_min = 0, .dig_max = 300,
                  .prefilter = "", .samples_per_record = 60,
                  .invalid_passthrough = true },
                { .label = "SpO2.1s", .transducer = "",
                  .unit = "%", .phys_min = 0.0, .phys_max = 100.0,
                  .dig_min = 0, .dig_max = 100,
                  .prefilter = "", .samples_per_record = 60,
                  .invalid_passthrough = true },
            };
            esp_err_t err = edf_convert_snt_to_edf(snt_path, edf_path, patient_id, maskon_recording_id,
                                                   maskon_date, maskon_time, sa2_sigs, 2, "60.00",
                                                   NULL, w->sa2_skip, w->sa2_max, NULL);
            if (err != ESP_OK) {
                allocation_failed |= err == ESP_ERR_NO_MEM;
                errors++;
            }
        }

        /* ── Generate PLD.edf (0.5 Hz per-breath stats) ──
         *
         * BLE quantisation note (2026-07-05 reverse-engineering):
         * The AS11 sends PLD values via BLE at phys×100 (integer physical
         * units).  Some channels have coarser BLE resolution than the AS11's
         * internal SD-card EDF:
         *   - RespRate: BLE sends integer bpm; AS11 internal EDF has 0.2 bpm
         *     resolution (dig_max=450, phys_max=90).  ~20 % of samples differ
         *     by ±0.2–1.0 bpm.
         *   - MinVent: BLE sends 0.01 L/min; AS11 internal EDF has 0.125 L/min
         *     resolution.  ~24 % of samples differ by ±0.02–0.12.
         *   - MaskPress: during pressure ramp-up (first ~20 s) BLE and SD sample
         *     at slightly different moments within the 2 s window, causing
         *     ±0.02–0.16 cmH2O differences.  Converges to ≤0.04 once stable.
         * Other channels (Press, EprPress, Leak, TidVol, Snore, FlowLim) match
         * ≥94 % at offset=0.  These differences are a fundamental BLE data-path
         * limitation and cannot be fixed by firmware changes.
         * See spec/archive/edf-as11-comparison-20260629.md §3.6. */
        if (emit_pld) {
            esp_err_t err = generate_pld_edf(session_dir, session_id,
                                             day_dir, maskon_ts_prefix,
                                             patient_id, maskon_recording_id,
                                             maskon_date, maskon_time,
                                             w->pld_skip, w->pld_max);
            if (err != ESP_OK) {
                allocation_failed |= err == ESP_ERR_NO_MEM;
                errors++;
            }
        }
    }

    /* ── Generate STR.edf from per-day summary spool files ──
     * STR.edf goes in the SDCARD root (not inside DATALOG/) — it is a
     * multi-day cumulative file with one record per day. */
    if (flags & (EDF_GEN_SHARED | EDF_GEN_SHARED_HISTORICAL)) {
        esp_err_t err = edf_generate_str_edf(out_root, patient_id, recording_id,
                                              "", settings, ident, session_dir, session_id,
                                              start_epoch_ms, end_epoch_ms, clock_drift_ms);
        if (err != ESP_OK) {
            allocation_failed |= err == ESP_ERR_NO_MEM;
            errors++;
        }
    }

    /* ── Check if session is long enough for EVE/CSL ──
     * AS11 does not write EVE.edf or CSL.edf for sessions shorter than
     * one data record (60 seconds).  Match this behaviour by checking
     * the BRP .snt sample count — if it's less than one record's worth
     * (1500 samples at 25 Hz), skip EVE/CSL generation. */
    /* ── Generate EVE.edf from events.snt ──
     * Both event onsets and the EDF header use NTP-corrected time.
     *
     * These are written for every exported session, including very short ones.
     * EVE/CSL are EDF+D annotation files whose records are event-driven rather
     * than fixed-duration, so a sub-60 s session still gets its "Recording
     * starts" record — which is exactly what the AS11 does (verified: all 31
     * zero-record sessions in a reference export have EVE+CSL, none omit them).
     * The previous "session too short" skip was based on the opposite, and
     * incorrect, assumption.  Sessions with no therapy at all are excluded
     * earlier via no_therapy, which drops the whole session. */
    if ((flags & EDF_GEN_PER_SESSION) && !no_therapy) {
        char eve_path[350];
        snprintf(eve_path, sizeof(eve_path), "%s/%s_EVE.edf", day_dir, ts_prefix);
        esp_err_t err = edf_generate_eve_edf(eve_path, events_snt_path,
                                              start_epoch_ms, clock_drift_ms,
                                              patient_id, recording_id, start_date, start_time);
        if (err != ESP_OK) {
            allocation_failed |= err == ESP_ERR_NO_MEM;
            errors++;
        }

        /* ── Generate CSL.edf (CSR event log) from events.snt ──
         * CSL.edf contains only CSR (Cheyne-Stokes Respiration) events.
         * For sessions with no CSR events, CSL.edf contains only the
         * "Recording starts" marker record. */
        char csl_path[350];
        snprintf(csl_path, sizeof(csl_path), "%s/%s_CSL.edf", day_dir, ts_prefix);
        err = edf_generate_csl_edf(csl_path, events_snt_path,
                                   start_epoch_ms, clock_drift_ms,
                                   patient_id, recording_id, start_date, start_time);
        if (err != ESP_OK) {
            allocation_failed |= err == ESP_ERR_NO_MEM;
            errors++;
        }
    }

    /* ── Generate Identification.json + .crc ── */
    if ((flags & EDF_GEN_SHARED) &&
        edf_generate_identification_files(out_root, ident_path) != ESP_OK) {
        errors++;
    }

    /* ── Copy settings to SDCARD/SETTINGS/CurrentSettings.json ──
     * The device returns {"SettingProfiles":{...}} but AS11 nests this under
     * a "FlowGenerator" wrapper: {"FlowGenerator":{"SettingProfiles":{...}}}.
     * Strip internal provenance before publishing the device-compatible JSON.
     * Only a current raw card capture or this session's live capture may
     * replace CurrentSettings; imported/legacy/borrowed daily evidence is
     * historical and must not be advertised as the device's current state. */
    bool publish_current = settings && !settings_historical;
    if (publish_current) {
        const cJSON *meta = cJSON_GetObjectItem(settings, SETTINGS_PROVENANCE_KEY);
        if (cJSON_IsObject(meta)) {
            char current_day[16];
            as11_time_noon_day(start_epoch_ms - clock_drift_ms, current_day,
                               sizeof(current_day));
            publish_current = settings_provenance_is(settings, SETTINGS_SOURCE_LIVE,
                                                     current_day, session_id);
        }
    }
    if ((flags & EDF_GEN_SHARED) && settings && !publish_current)
        ESP_LOGW(TAG, "not publishing borrowed/historical settings as CurrentSettings.json");
    if ((flags & EDF_GEN_SHARED) && settings && publish_current) {
        cJSON *cs_root = cJSON_CreateObject();
        cJSON *cs_settings = cJSON_Duplicate(settings, true);
        if (!cs_root || !cs_settings) {
            cJSON_Delete(cs_root);
            cJSON_Delete(cs_settings);
            allocation_failed = true;
            errors++;
            goto after_current_settings;
        }
        cJSON_DeleteItemFromObjectCaseSensitive(cs_settings, SETTINGS_PROVENANCE_KEY);
        if (!cJSON_AddItemToObject(cs_root, "FlowGenerator", cs_settings)) {
            cJSON_Delete(cs_settings);
            cJSON_Delete(cs_root);
            allocation_failed = true;
            errors++;
            goto after_current_settings;
        }
        char *settings_str = cJSON_PrintUnformatted(cs_root);
        cJSON_Delete(cs_root);
        if (settings_str) {
            /* cJSON drops ".0" for integer-valued doubles (e.g. 7.0 → 7),
             * but AS11 preserves it for pressure/temperature fields.
             * Post-process the string to add ".0" back for known float
             * fields so the output matches AS11 byte-for-byte. */
            static const char *const float_fields[] = {
                "StartPressure", "MaxPressure", "MinPressure",
                "SetPressure", "HeatedTubeTemperature", NULL
            };
            for (int fi = 0; float_fields[fi]; fi++) {
                char pattern[64];
                snprintf(pattern, sizeof(pattern), "\"%s\":", float_fields[fi]);
                size_t plen = strlen(pattern);
                char *p = settings_str;
                while ((p = strstr(p, pattern)) != NULL) {
                    char *val_start = p + plen;
                    /* Skip optional minus sign */
                    char *v = val_start;
                    if (*v == '-') v++;
                    /* Check if value is purely integer (all digits, no '.') */
                    char *scan = v;
                    while (*scan >= '0' && *scan <= '9') scan++;
                    if (scan > v && *scan != '.') {
                        /* Integer value — insert ".0" before the terminator */
                        size_t insert_pos = scan - settings_str;
                        size_t tail_len = strlen(scan) + 1; /* includes NUL */
                        /* Realloc to make room for 2 extra bytes */
                        size_t old_len = strlen(settings_str);
                        char *tmp = realloc(settings_str, old_len + 3);
                        if (!tmp) {
                            free(settings_str);
                            allocation_failed = true;
                            errors++;
                            goto after_current_settings;
                        }
                        settings_str = tmp;
                        memmove(settings_str + insert_pos + 2,
                                settings_str + insert_pos, tail_len);
                        settings_str[insert_pos] = '.';
                        settings_str[insert_pos + 1] = '0';
                        p = settings_str + insert_pos + 2;
                    } else {
                        p = scan;
                    }
                }
            }
            size_t slen = strlen(settings_str);
            char cs_path[300];
            char cs_crc_path[300];
            char cs_tmp[380];
            snprintf(cs_path, sizeof(cs_path), "%s/CurrentSettings.json", root_settings);
            snprintf(cs_crc_path, sizeof(cs_crc_path), "%s/CurrentSettings.crc", root_settings);

            bool cs_json_ok = false;
            FILE *csf = edf_open_atomic_file(cs_path, cs_tmp, sizeof(cs_tmp));
            if (csf) {
                if (!edf_write_all(csf, settings_str, slen)) {
                    ESP_LOGE(TAG, "cannot write %s: %s", cs_path, strerror(errno));
                    edf_discard_atomic_file(csf, cs_tmp);
                } else if (edf_finalize_atomic_file(csf, cs_tmp, cs_path) != ESP_OK) {
                    ESP_LOGE(TAG, "cannot finalize %s: %s", cs_path, strerror(errno));
                } else {
                    ESP_LOGI(TAG, "wrote %s", cs_path);
                    cs_json_ok = true;
                }
            } else {
                ESP_LOGE(TAG, "cannot create %s: %s", cs_path, strerror(errno));
            }

            /* Write CurrentSettings.crc (CRC-32 LE, same format as Identification.crc) */
            if (cs_json_ok) {
                csf = edf_open_atomic_file(cs_crc_path, cs_tmp, sizeof(cs_tmp));
                if (csf) {
                    uint32_t cs_crc = edf_crc32_ieee((const uint8_t *)settings_str, slen);
                    uint8_t crc_bytes[4] = {
                        (uint8_t)(cs_crc & 0xFF),
                        (uint8_t)((cs_crc >> 8) & 0xFF),
                        (uint8_t)((cs_crc >> 16) & 0xFF),
                        (uint8_t)((cs_crc >> 24) & 0xFF),
                    };
                    if (!edf_write_all(csf, crc_bytes, 4)) {
                        ESP_LOGE(TAG, "cannot write %s: %s", cs_crc_path, strerror(errno));
                        edf_discard_atomic_file(csf, cs_tmp);
                        unlink(cs_crc_path);
                        errors++;
                    } else if (edf_finalize_atomic_file(csf, cs_tmp, cs_crc_path) != ESP_OK) {
                        ESP_LOGE(TAG, "cannot finalize %s: %s", cs_crc_path, strerror(errno));
                        unlink(cs_crc_path);
                        errors++;
                    } else {
                        ESP_LOGI(TAG, "wrote %s (crc32=0x%08X)", cs_crc_path, (unsigned)cs_crc);
                    }
                } else {
                    ESP_LOGE(TAG, "cannot create %s: %s", cs_crc_path, strerror(errno));
                    unlink(cs_crc_path);
                    errors++;
                }
            } else {
                ESP_LOGW(TAG, "CurrentSettings.json write failed — retaining previous files");
                errors++;
            }
            free(settings_str);
        } else {
            allocation_failed = true;
            errors++;
        }
    }
after_current_settings:

    /* ── Cleanup ── */
    if (ident) cJSON_Delete(ident);
    if (settings) cJSON_Delete(settings);
    /* events_data no longer used */

    ESP_LOGI(TAG, "=== EDF GENERATION DONE (%d errors) ===", errors);

    free(paths);
    sd_storage_lease_release(SD_LEASE_EXPORT);
    return allocation_failed ? ESP_ERR_NO_MEM : errors > 0 ? ESP_FAIL : ESP_OK;
}

#undef root_datalog
#undef root_settings
#undef day_folder
#undef day_dir
#undef ts_prefix
#undef streams_root
#undef sessions_root
#undef dir_day_label
#undef self_ident_path
#undef ident_path
#undef self_settings_path
#undef settings_path
#undef events_snt_path

/* ════════════════════════════════════════════════════════════════════
 *  Section 12: Transactional single-day rebuild
 *
 *  Rebuilding a day is not "call the generator once per session".  Each
 *  call also rewrites the shared root artifacts, and STR.edf synthesises
 *  its current-day record from whichever single session it was given — so
 *  a naive loop leaves STR describing only the last session.  Nor is
 *  per-file atomicity enough: finalize_atomic_file() unlinks the target
 *  before renaming, so a mid-rebuild failure would leave the day's export
 *  partially destroyed.
 *
 *  This builds the whole day into a staging tree, publishes it with a
 *  directory swap only when every session succeeded, and then runs the
 *  shared pass exactly once.
 * ════════════════════════════════════════════════════════════════════ */

#define REBUILD_MAX_SESSIONS  64
#define REBUILD_STAGING_DIR   SD_MOUNT_POINT "/SDCARD/.rebuild"

/* Publish sentinel.
 *
 * Staging is failure-safe, but publication is not atomic: the live day is
 * deleted and the staged files are moved in one by one, and the shared
 * STR/Identification pass runs after that swap.  A reset in that window
 * leaves a day that looks published but is incomplete.
 *
 * The sentinel names the day currently being published and is removed only
 * after the whole rebuild succeeds.  A sentinel found at boot therefore means
 * "this day's export was interrupted", and the day is re-queued for an
 * automatic rebuild.  It is written outside the day folder because the day
 * folder itself is deleted during publication. */
#define REBUILD_SENTINEL      SD_SDCARD_DIR "/.rebuilding"

static esp_err_t rebuild_write_sentinel(const char *day)
{
    FILE *existing = fopen(REBUILD_SENTINEL, "r");
    if (existing) {
        char saved[16] = "";
        bool same = fgets(saved, sizeof(saved), existing) &&
                    !strncmp(saved, day, 8) &&
                    (saved[8] == '\n' || saved[8] == '\0');
        fclose(existing);
        if (!same) {
            ESP_LOGE(TAG, "rebuild: another interrupted day is pending recovery");
            return ESP_ERR_INVALID_STATE;
        }
        return ESP_OK;
    }
    if (errno != ENOENT) return ESP_FAIL;
    char tmp[380], text[16];
    int len = snprintf(text, sizeof(text), "%s\n", day);
    FILE *f = edf_open_atomic_file(REBUILD_SENTINEL, tmp, sizeof(tmp));
    if (!f) return ESP_FAIL;
    if (len < 0 || (size_t)len >= sizeof(text) || !edf_write_all(f, text, (size_t)len)) {
        edf_discard_atomic_file(f, tmp);
        return ESP_FAIL;
    }
    return edf_finalize_atomic_file(f, tmp, REBUILD_SENTINEL);
}

typedef struct {
    char    session_id[40];
    int64_t start_epoch_ms;
    int64_t end_epoch_ms;
    int64_t clock_drift_ms;
    bool    interrupted;    /* reconstructed by crash recovery */
} rebuild_session_t;

/* Recursively delete a directory tree (staging cleanup / old day removal). */
static void rebuild_rmtree(const char *path)
{
    DIR *d = opendir(path);
    if (!d) { unlink(path); return; }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        char child[400];
        snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (ent->d_type == DT_DIR) rebuild_rmtree(child);
        else unlink(child);
    }
    closedir(d);
    rmdir(path);
}

/* Move every regular file from src into dst (same volume).  Used as the
 * publish step: rename() of a directory is not reliable across all FATFS
 * builds, so the contents are moved individually and verified. */
static esp_err_t rebuild_move_dir(const char *src, const char *dst)
{
    DIR *d = opendir(src);
    if (!d) return ESP_FAIL;
    mkdir(dst, 0775);

    esp_err_t ret = ESP_OK;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_type != DT_REG) continue;
        char from[656], to[656];
        snprintf(from, sizeof(from), "%s/%s", src, ent->d_name);
        snprintf(to, sizeof(to), "%s/%s", dst, ent->d_name);
        unlink(to);
        if (rename(from, to) != 0) {
            ESP_LOGE(TAG, "rebuild: publish failed for %s: %s",
                     ent->d_name, strerror(errno));
            ret = ESP_FAIL;
            break;
        }
    }
    closedir(d);
    return ret;
}

/* Read one session manifest into a rebuild descriptor. */
static esp_err_t rebuild_read_manifest(const char *day_path, const char *fname,
                                       rebuild_session_t *out)
{
    const char *suffix = "_session.json";
    size_t slen = strlen(suffix), flen = strlen(fname);
    if (flen <= slen || strcmp(fname + flen - slen, suffix) != 0) return ESP_ERR_NOT_FOUND;

    size_t prefix_len = flen - slen;
    if (prefix_len == 0 || prefix_len >= sizeof(out->session_id)) return ESP_ERR_INVALID_ARG;

    char json_path[656];
    snprintf(json_path, sizeof(json_path), "%s/%s", day_path, fname);
    FILE *f = fopen(json_path, "r");
    if (!f) return ESP_FAIL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return ESP_FAIL; }
    long size = ftell(f);
    if (size <= 0 || size > 16384 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return ESP_FAIL;
    }
    char *buf = heap_caps_malloc((size_t)size + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) { fclose(f); return ESP_ERR_NO_MEM; }
    size_t rd = fread(buf, 1, size, f);
    fclose(f);
    if (rd != (size_t)size) { free(buf); return ESP_FAIL; }
    buf[rd] = '\0';

    errno = 0;
    cJSON *j = cJSON_Parse(buf);
    int parse_errno = errno;
    free(buf);
    if (!j) {
        ESP_LOGW(TAG, "rebuild: %s could not be parsed", fname);
        return parse_errno == ENOMEM ? ESP_ERR_NO_MEM : ESP_FAIL;
    }

    bool ok = false;
    cJSON *js = cJSON_GetObjectItem(j, "start_epoch_ms");
    if (js && cJSON_IsNumber(js)) {
        int64_t start = (int64_t)js->valuedouble;
        if (start >= 946684800000LL) {          /* >= 2000-01-01 */
            memcpy(out->session_id, fname, prefix_len);
            out->session_id[prefix_len] = '\0';
            out->start_epoch_ms = start;
            cJSON *je = cJSON_GetObjectItem(j, "end_epoch_ms");
            cJSON *jd = cJSON_GetObjectItem(j, "clock_drift_ms");
            out->end_epoch_ms = (je && cJSON_IsNumber(je)) ? (int64_t)je->valuedouble : 0;
            out->clock_drift_ms = (jd && cJSON_IsNumber(jd)) ? (int64_t)jd->valuedouble : 0;

            /* An unusable drift estimate is still better than 0 (which would
             * put every spool-sourced timestamp ~7-8 min out), but say so. */
            /* Sessions rebuilt from a crash have partially damaged raw data by
             * definition; the day rebuild treats their failures differently. */
            cJSON *jst = cJSON_GetObjectItem(j, "state");
            if (cJSON_IsString(jst) &&
                (strncmp(jst->valuestring, "aborted_", 8) == 0 ||
                 strcmp(jst->valuestring, "storage_failed") == 0)) {
                ESP_LOGI(TAG, "rebuild: skipping %s (state=%s)",
                         out->session_id, jst->valuestring);
                cJSON_Delete(j);
                return ESP_ERR_NOT_FOUND;
            }
            out->interrupted = (jst && cJSON_IsString(jst) &&
                                strcmp(jst->valuestring, "interrupted") == 0);

            cJSON *ju = cJSON_GetObjectItem(j, "clock_drift_usable");
            cJSON *jv = cJSON_GetObjectItem(j, "clock_drift_valid");
            bool measured = jv && cJSON_IsTrue(jv);
            bool usable = ju ? cJSON_IsTrue(ju) : measured;
            (void)usable;   /* host ESP_LOG* are no-ops — value is log-only */
            if (!measured) {
                /* Bridge-imported sessions with no usable drift evidence
                 * keep the warning; everywhere else (NTP-timed captures
                 * where drift 0 is the expected value, or imports carrying
                 * a usable estimate) it is informational, not a defect. */
                cJSON *jsrc = cJSON_GetObjectItem(j, "clock_drift_source");
                bool imported = cJSON_IsString(jsrc) && jsrc->valuestring &&
                                !strncmp(jsrc->valuestring, "somnobridge", 11);
                if (imported && !usable) {
                    ESP_LOGW(TAG, "rebuild: %s drift is an estimate (usable=%d)",
                             out->session_id, (int)usable);
                } else {
                    ESP_LOGI(TAG, "rebuild: %s drift is an estimate (usable=%d)",
                             out->session_id, (int)usable);
                }
            }
            ok = true;
        } else {
            ESP_LOGW(TAG, "rebuild: skipping %s (invalid start_epoch_ms=%lld)",
                     fname, (long long)start);
        }
    }
    cJSON_Delete(j);
    return ok ? ESP_OK : ESP_ERR_INVALID_ARG;
}

/* The newest streams day is the one whose rebuild may refresh the current
 * root artifacts.  If it cannot be determined, fail closed: generate only
 * the cumulative STR and never overwrite current identity/settings from an
 * older day. */
static bool newest_streams_day(char out[9])
{
    DIR *d = opendir(SD_STREAMS_DIR);
    if (!d) return false;
    char best[9] = "";
    struct dirent *ent;
    bool failed = false;
    for (;;) {
        errno = 0;
        ent = readdir(d);
        if (!ent) { failed = errno != 0; break; }
        const char *n = ent->d_name;
        if (strlen(n) != 8) continue;
        bool digits = true;
        for (int i = 0; i < 8; i++)
            if (n[i] < '0' || n[i] > '9') { digits = false; break; }
        if (!digits) continue;
        if (!best[0] || strcmp(n, best) > 0) memcpy(best, n, 9);
    }
    closedir(d);
    if (failed || !best[0]) return false;
    memcpy(out, best, 9);
    return true;
}

/* Ignore empty streams directories when finding the latest real session.
 * A present but unreadable manifest is not silently treated as no session. */
static esp_err_t newest_manifest_day(char out[9])
{
    out[0] = '\0';
    DIR *root = opendir(SD_STREAMS_DIR);
    if (!root) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    struct dirent *ent;
    bool failed = false;
    for (;;) {
        errno = 0;
        ent = readdir(root);
        if (!ent) { failed = errno != 0; break; }
        const char *name = ent->d_name;
        if (strlen(name) != 8 || strcmp(name, out) <= 0) continue;
        bool digits = true;
        for (int i = 0; i < 8; i++)
            if (name[i] < '0' || name[i] > '9') digits = false;
        if (!digits) continue;
        char path[300];
        snprintf(path, sizeof(path), "%s/%.8s", SD_STREAMS_DIR, name);
        DIR *day = opendir(path);
        if (!day) { failed = true; break; }
        struct dirent *item;
        bool have_manifest = false, day_failed = false;
        for (;;) {
            errno = 0;
            item = readdir(day);
            if (!item) { day_failed = errno != 0; break; }
            size_t n = strlen(item->d_name);
            const char suffix[] = "_session.json";
            if (n > sizeof(suffix) - 1 &&
                !strcmp(item->d_name + n - (sizeof(suffix) - 1), suffix)) {
                have_manifest = true;
                break;
            }
        }
        closedir(day);
        if (day_failed) { failed = true; break; }
        if (have_manifest) memcpy(out, name, 9);
    }
    closedir(root);
    if (failed) return ESP_FAIL;
    return out[0] ? ESP_OK : ESP_ERR_NOT_FOUND;
}

/* Use the same newest-session fallback drift as a normal day rebuild, but
 * refresh only the cumulative STR; native settings do not change DATALOG. */
static esp_err_t rebuild_native_from_latest_session(bool *has_session)
{
    *has_session = false;
    char day[9], day_path[300];
    esp_err_t found_day = newest_manifest_day(day);
    if (found_day == ESP_ERR_NOT_FOUND) return ESP_OK;
    if (found_day != ESP_OK) return found_day;
    *has_session = true;
    snprintf(day_path, sizeof(day_path), "%s/%s", SD_STREAMS_DIR, day);
    DIR *dir = opendir(day_path);
    if (!dir) return ESP_FAIL;
    rebuild_session_t newest = {0}, candidate;
    bool found = false, read_error = false;
    esp_err_t manifest_error = ESP_OK;
    struct dirent *ent;
    for (;;) {
        errno = 0;
        ent = readdir(dir);
        if (!ent) { read_error = errno != 0; break; }
        esp_err_t r = rebuild_read_manifest(day_path, ent->d_name, &candidate);
        if (r != ESP_OK && r != ESP_ERR_NOT_FOUND) { manifest_error = r; break; }
        if (r == ESP_OK &&
            (!found || candidate.start_epoch_ms > newest.start_epoch_ms)) {
            newest = candidate;
            found = true;
        }
    }
    closedir(dir);
    if (manifest_error != ESP_OK) return manifest_error;
    if (read_error || !found) {
        ESP_LOGW(TAG, "native STR: newest streams day has no readable session");
        return ESP_FAIL;
    }
    return edf_gen_generate_ex(SD_SDCARD_DIR, day_path, newest.session_id,
                               newest.start_epoch_ms, newest.end_epoch_ms,
                               newest.clock_drift_ms,
                               EDF_GEN_SHARED_HISTORICAL | EDF_GEN_REQUIRE_NATIVE_ID);
}

static esp_err_t rebuild_day(const char *day_folder, bool require_native)
{
    if (!day_folder || strlen(day_folder) != 8) return ESP_ERR_INVALID_ARG;
    for (int i = 0; i < 8; i++)
        if (day_folder[i] < '0' || day_folder[i] > '9') return ESP_ERR_INVALID_ARG;
    if (!sd_storage_is_ready()) return ESP_ERR_INVALID_STATE;

    /* Hold the lease for the entire transaction: no other export, no upload
     * of this day, and no destructive action may interleave. */
    if (!sd_storage_lease_acquire(SD_LEASE_EXPORT, 120000)) {
        ESP_LOGE(TAG, "rebuild %s: storage busy", day_folder);
        return ESP_ERR_TIMEOUT;
    }

    if (require_native) {
        cJSON *native = edf_read_json_file(SD_SUMMARIES_DIR "/native.ident.json");
        bool compatible = ident_matches_native(native) && exported_identity_compatible(native);
        cJSON_Delete(native);
        if (!compatible) {
            ESP_LOGE(TAG, "rebuild %s: export identity differs from native STR", day_folder);
            sd_storage_lease_release(SD_LEASE_EXPORT);
            return ESP_ERR_INVALID_STATE;
        }
    }

    ESP_LOGI(TAG, "=== REBUILD DAY %s ===", day_folder);

    char day_path[300];
    snprintf(day_path, sizeof(day_path), "%s/%s", SD_STREAMS_DIR, day_folder);

    rebuild_session_t *sessions = heap_caps_calloc(REBUILD_MAX_SESSIONS,
                                                    sizeof(rebuild_session_t),
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!sessions) {
        sd_storage_lease_release(SD_LEASE_EXPORT);
        return ESP_ERR_NO_MEM;
    }

    int n = 0;
    bool truncated = false;
    esp_err_t manifest_error = ESP_OK;
    DIR *d = opendir(day_path);
    if (d) {
        struct dirent *ent;
        for (;;) {
            errno = 0;
            ent = readdir(d);
            if (!ent) {
                if (errno != 0) manifest_error = ESP_FAIL;
                break;
            }
            if (ent->d_type != DT_REG) continue;
            size_t len = strlen(ent->d_name);
            const char suffix[] = "_session.json";
            if (len <= sizeof(suffix) - 1 ||
                strcmp(ent->d_name + len - (sizeof(suffix) - 1), suffix) != 0)
                continue;
            if (n >= REBUILD_MAX_SESSIONS) { truncated = true; break; }
            esp_err_t r = rebuild_read_manifest(day_path, ent->d_name, &sessions[n]);
            if (r == ESP_OK) n++;
            else if (r != ESP_ERR_NOT_FOUND) {
                manifest_error = r;
                break;
            }
        }
        closedir(d);
    } else if (errno != ENOENT) {
        manifest_error = ESP_FAIL;
    }

    if (manifest_error != ESP_OK) {
        free(sessions);
        sd_storage_lease_release(SD_LEASE_EXPORT);
        return manifest_error;
    }

    if (truncated) {
        /* Silently dropping sessions would produce a day that looks complete
         * but is not, so this is a hard error. */
        ESP_LOGE(TAG, "rebuild %s: more than %d sessions — refusing to "
                 "publish a partial day", day_folder, REBUILD_MAX_SESSIONS);
        free(sessions);
        sd_storage_lease_release(SD_LEASE_EXPORT);
        return ESP_ERR_INVALID_SIZE;
    }
    if (n == 0) {
        ESP_LOGW(TAG, "rebuild %s: no usable sessions found", day_folder);
        free(sessions);
        sd_storage_lease_release(SD_LEASE_EXPORT);
        return ESP_ERR_NOT_FOUND;
    }

    /* Chronological order (insertion sort — n is small). */
    for (int i = 1; i < n; i++) {
        rebuild_session_t tmp = sessions[i];
        int j = i - 1;
        while (j >= 0 && sessions[j].start_epoch_ms > tmp.start_epoch_ms) {
            sessions[j + 1] = sessions[j];
            j--;
        }
        sessions[j + 1] = tmp;
    }

    ESP_LOGI(TAG, "rebuild %s: %d session(s)", day_folder, n);

    /* ── Pass 1: per-session artifacts into staging ── */
    rebuild_rmtree(REBUILD_STAGING_DIR);
    mkdir(REBUILD_STAGING_DIR, 0775);

    esp_err_t ret = ESP_OK;
    int degraded = 0;
    for (int i = 0; i < n; i++) {
        ESP_LOGI(TAG, "rebuild %s: session %d/%d: %s",
                 day_folder, i + 1, n, sessions[i].session_id);
        esp_err_t r = edf_gen_generate_ex(REBUILD_STAGING_DIR, day_path,
                                         sessions[i].session_id,
                                         sessions[i].start_epoch_ms,
                                         sessions[i].end_epoch_ms,
                                         sessions[i].clock_drift_ms,
                                         EDF_GEN_PER_SESSION |
                                         (require_native ? EDF_GEN_REQUIRE_NATIVE_ID : 0));
        if (r != ESP_OK) {
            if (sessions[i].interrupted && r != ESP_ERR_NO_MEM && r != ESP_ERR_TIMEOUT) {
                /* A crash-recovered fragment can be damaged in ways no amount
                 * of retrying will fix.  Letting it veto the rebuild would
                 * lose the whole night — every healthy session included — which
                 * is a far worse outcome than exporting the night without this
                 * one fragment.  Loud, not silent: the skipped session is named
                 * here and counted in the completion line. */
                ESP_LOGE(TAG, "rebuild %s: interrupted session %s could not be "
                         "exported (%s) — SKIPPING it and continuing with the "
                         "rest of the day", day_folder,
                         sessions[i].session_id, esp_err_to_name(r));
                degraded++;
                continue;
            }
            ESP_LOGE(TAG, "rebuild %s: session %s failed (%s) — aborting, "
                     "existing export left untouched", day_folder,
                     sessions[i].session_id, esp_err_to_name(r));
            ret = r;
            break;
        }
    }

    if (ret != ESP_OK) {
        rebuild_rmtree(REBUILD_STAGING_DIR);
        free(sessions);
        sd_storage_lease_release(SD_LEASE_EXPORT);
        return ret;
    }

    /* ── Publish: swap the staged day into place ──
     * Only now is the previous export replaced.  Up to this point a failure
     * costs nothing. */
    char staged_day[400], live_day[400];
    snprintf(staged_day, sizeof(staged_day), "%s/DATALOG/%s",
             REBUILD_STAGING_DIR, day_folder);
    snprintf(live_day, sizeof(live_day), "%s/%s", SD_SDCARD_DATALOG, day_folder);

    struct stat st;
    if (stat(staged_day, &st) != 0) {
        ESP_LOGE(TAG, "rebuild %s: staging produced no day folder", day_folder);
        rebuild_rmtree(REBUILD_STAGING_DIR);
        free(sessions);
        sd_storage_lease_release(SD_LEASE_EXPORT);
        return ESP_FAIL;
    }

    mkdir(SD_SDCARD_DIR, 0775);
    mkdir(SD_SDCARD_DATALOG, 0775);

    /* Never start the non-atomic day swap without a durable recovery marker. */
    if (rebuild_write_sentinel(day_folder) != ESP_OK) {
        ESP_LOGE(TAG, "rebuild %s: cannot create recovery marker; preserving day", day_folder);
        rebuild_rmtree(REBUILD_STAGING_DIR);
        free(sessions);
        sd_storage_lease_release(SD_LEASE_EXPORT);
        return ESP_FAIL;
    }

    rebuild_rmtree(live_day);
    ret = rebuild_move_dir(staged_day, live_day);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "rebuild %s: publish failed — day may be incomplete, "
                 "re-run the rebuild", day_folder);
        rebuild_rmtree(REBUILD_STAGING_DIR);
        free(sessions);
        sd_storage_lease_release(SD_LEASE_EXPORT);
        return ret;
    }
    rebuild_rmtree(REBUILD_STAGING_DIR);

    /* ── Pass 2: shared artifacts, exactly once ──
     * STR.edf is multi-day and cumulative, and its current-day record is
     * synthesised from the session given here — so it must be the newest
     * session of the day, not an arbitrary one.  Identification and
     * CurrentSettings likewise come from the newest session's captured data,
     * but only when this is the newest day: rebuilding an older day must not
     * replace the card's current identity/settings. */
    const rebuild_session_t *newest = &sessions[n - 1];
    char newest_day[9] = "";
    bool is_newest = newest_streams_day(newest_day) &&
                     strcmp(newest_day, day_folder) == 0;
    if (!is_newest)
        ESP_LOGI(TAG, "rebuild %s: historical day — preserving current "
                 "identity/settings", day_folder);
    uint32_t shared_flags = is_newest ? EDF_GEN_SHARED
                                      : EDF_GEN_SHARED_HISTORICAL;
    if (require_native) shared_flags |= EDF_GEN_REQUIRE_NATIVE_ID;
    esp_err_t shared = edf_gen_generate_ex(SD_SDCARD_DIR, day_path,
                                          newest->session_id,
                                          newest->start_epoch_ms,
                                          newest->end_epoch_ms,
                                          newest->clock_drift_ms,
                                          shared_flags);
    if (shared != ESP_OK) {
        /* The day's per-session files are published and correct; only the
         * cumulative/shared files are stale.  Report it without claiming the
         * rebuild succeeded. */
        ESP_LOGE(TAG, "rebuild %s: shared pass (STR/Identification) failed",
                 day_folder);
        free(sessions);
        sd_storage_lease_release(SD_LEASE_EXPORT);
        return shared;
    }

    /* Fully published, including the shared pass: the day is consistent, so
     * retire the sentinel.  Every failure path above deliberately leaves it in
     * place so the day is rebuilt again. */
    unlink(REBUILD_SENTINEL);

    if (degraded > 0) {
        ESP_LOGW(TAG, "=== REBUILD DAY %s COMPLETE (%d sessions, %d skipped as "
                 "unexportable) ===", day_folder, n - degraded, degraded);
    } else {
        ESP_LOGI(TAG, "=== REBUILD DAY %s COMPLETE (%d sessions) ===",
                 day_folder, n);
    }
    free(sessions);
    sd_storage_lease_release(SD_LEASE_EXPORT);
    return ESP_OK;
}

esp_err_t edf_gen_rebuild_day(const char *day_folder)
{
    return rebuild_day(day_folder, false);
}

esp_err_t edf_gen_rebuild_day_for_native(const char *day_folder)
{
    return rebuild_day(day_folder, true);
}

bool edf_gen_take_interrupted_rebuild(char *out_day, size_t out_len)
{
    if (!out_day || out_len < 9) return false;

    FILE *f = fopen(REBUILD_SENTINEL, "r");
    if (!f) return false;

    char buf[32] = {0};
    size_t rd = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[rd] = '\0';

    /* Trim whitespace/newline. */
    for (char *p = buf; *p; p++) {
        if (*p == '\r' || *p == '\n' || *p == ' ') { *p = '\0'; break; }
    }

    bool valid = (strlen(buf) == 8);
    for (int i = 0; valid && i < 8; i++) {
        if (buf[i] < '0' || buf[i] > '9') valid = false;
    }

    if (!valid) {
        /* A malformed sentinel cannot identify a day to retry. */
        unlink(REBUILD_SENTINEL);
        ESP_LOGW(TAG, "discarding malformed publish sentinel");
        return false;
    }

    /* Keep the marker until a successful rebuild, including if power fails
     * before the caller has durably queued the retry. */
    strlcpy(out_day, buf, out_len);
    return true;
}

void edf_gen_release_interrupted_rebuild(const char *day_folder)
{
    if (!day_folder || strlen(day_folder) != 8) return;

    FILE *f = fopen(REBUILD_SENTINEL, "r");
    if (!f) return;
    char buf[16] = "";
    bool match = fgets(buf, sizeof(buf), f) &&
                 !strncmp(buf, day_folder, 8) &&
                 (buf[8] == '\n' || buf[8] == '\0');
    fclose(f);
    if (!match) return;

    if (unlink(REBUILD_SENTINEL) == 0)
        ESP_LOGW(TAG, "rebuild: released publish sentinel for abandoned day "
                 "%.8s", day_folder);
    else
        ESP_LOGE(TAG, "rebuild: cannot release publish sentinel for day "
                 "%.8s", day_folder);
}
