/*
 * SomnoTrace - Session upload system for SMB and SleepHQ backends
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

#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include "upload_scan.h"
#include "upload_ox.h"
#include "upload_stage.h"

/* ── Upload backend interface ──────────────────────────────────────────
 *
 * Each backend (SMB, SleepHQ, future additions) implements this interface.
 * Only one backend runs at a time, to avoid memory contention between TLS
 * (SleepHQ) and SMB socket buffers.
 *
 * The interface is split into a connection scope, a day scope and a per-group
 * transfer so that tracking can be per group while the *transport* stays
 * batched: one connect per backend per run, and for SleepHQ one import per
 * day.  Per-group tracking must never become per-group connecting — that
 * would be slower than the day-level uploader it replaces.
 *
 * Call order driven by the scheduler:
 *
 *   session_begin()
 *     day_begin(day)                      for each day with pending groups
 *       put_group(day, group)             pending (new/changed/failed)
 *                                         groups only — already-uploaded
 *                                         groups are not re-sent
 *       put_bundle(day, bundle, changed)  root files (see note below)
 *     day_end(day, any_uploaded)
 *   session_end()
 *
 * put_bundle() is offered once per day. The backend decides what to do with
 * it: SleepHQ must include the root files in every import for the sessions to
 * be interpretable, whereas SMB only needs to re-send them when `changed` is
 * true. Returning UPLOAD_OK for a deliberate skip is correct and expected. */

typedef enum {
    UPLOAD_OK = 0,          /* transferred, or deliberately skipped         */
    UPLOAD_NOT_CONFIGURED,  /* backend has no valid config — skipped        */
    UPLOAD_SKIPPED,         /* unit unsupported by this backend — mark skipped */
    UPLOAD_ERR_TRANSIENT,   /* timeout / unreachable / 5xx — retry later    */
    UPLOAD_ERR_PERMANENT,   /* auth rejected / account gate — retry, surface it */
    UPLOAD_ERR_UNIT_REJECTED, /* single unit permanently rejected — park unit */
} upload_result_t;

/* Kept as an alias so existing backend code reads naturally; any error maps
 * onto the transient ladder unless the backend is more specific. */
#define UPLOAD_FAILED  UPLOAD_ERR_TRANSIENT

/* Forward name: the backend vtable below takes a config by pointer, and the struct itself is
 * defined further down with the rest of the configuration surface. */
typedef struct uploader_config_s uploader_config_t;

typedef struct {
    const char *id;         /* "smb" | "sleephq" | "aerivue" — stable key   */
    const char *label;      /* "NAS (SMB)" — shown in the UI                */

    /* May this backend be contacted when the ONLY thing that changed is the
     * root bundle, with no new session groups to send?
     *
     * True for a plain file tree like SMB: copying five files over is
     * harmless. False for SleepHQ, where every visit creates an import, and
     * an import holding root files but no session data is just clutter in the
     * user's history. A false here means the bundle waits and rides along
     * with the next session upload instead — at worst a day of staleness,
     * since a genuinely changed STR.edf with no new sessions only happens
     * when the AS11 revises an earlier day's summary. */
    bool bundle_only_ok;

    /* Does this backend accept oximetry recordings? Backends that do not
     * (or whose account tier does not, e.g. a service that gates oximetry
     * behind a subscription) must leave this false so the scheduler skips
     * ox units for them instead of repeatedly failing put_oximetry.
     * IMPORTANT: declared after bundle_only_ok, and every existing backend
     * sets it explicitly — a zero-initialised false would silently disable
     * oximetry on SMB/SleepHQ/Aerivue. */
    bool supports_ox;

    /* When true, only oximetry recordings that have an accompanying Live PPG
     * `.ppg.gz` file are queued and counted toward this backend's progress. */
    bool ox_ppg_only;

    /* Does this backend accept SomnoStage sleep stage units?  The unit
     * carries both the Zeo-compatible CSV (what SMB copies for OSCAR's
     * "Import ZEO Data") and the source .sst path, so a backend can
     * choose either representation via `stage_fmt`.  False means stage units
     * stay pending — never attempted, never failed — and are omitted from
     * this backend's progress counts; flipping it true backfills existing
     * stage files on the next pass. */
    bool supports_stage;
    upload_stage_fmt_t stage_fmt;

    /* Check if this backend has valid configuration (config keys in NVS). */
    bool (*is_configured)(void);

    /* Open the connection: TCP/SMB session or TLS + auth. */
    upload_result_t (*session_begin)(void);

    /* Enter a day: create the remote folder (SMB) or open an import (SHQ). */
    upload_result_t (*day_begin)(const char *day);

    /* Transfer every file of one group. All-or-nothing: return an error
     * unless every file in the group was accepted. */
    upload_result_t (*put_group)(const char *day, const upload_group_ref_t *g);

    /* Oximetry transport scope. If omitted, the normal day callbacks are
     * reused (SMB); SleepHQ uses a distinct O2 import scope. */
    upload_result_t (*ox_day_begin)(const char *day);
    upload_result_t (*put_oximetry)(const upload_ox_ref_t *ref);
    upload_result_t (*ox_day_end)(const char *day, bool any_uploaded);

    /* Sleep stage transport scope, same pattern as oximetry.  If the
     * day_begin/day_end hooks are omitted the normal day callbacks are
     * reused; put_stage must exist for any unit to be attempted. */
    upload_result_t (*stage_day_begin)(const char *day);
    upload_result_t (*put_stage)(const upload_stage_ref_t *ref);
    upload_result_t (*stage_day_end)(const char *day, bool any_uploaded);

    /* Offer the root bundle for this day (see note above). */
    upload_result_t (*put_bundle)(const char *day,
                                  const upload_bundle_ref_t *b, bool changed);

    /* Leave a day: finalise the import (SHQ) or nothing (SMB).
     * any_uploaded is false when the day had no pending groups left. */
    upload_result_t (*day_end)(const char *day, bool any_uploaded);

    /* Close the connection. Always called if session_begin() succeeded. */
    void (*session_end)(void);

    /* Optional "Test connection" probe for the web UI: connect and
     * authenticate with the saved configuration, then disconnect, without
     * transferring anything.  Writes a one-line outcome for the user into
     * msg and returns true when the backend is usable.  Must use its own
     * connection object, never the one session_begin() owns — it runs on
     * the httpd task, not the scheduler.
     *
     * PROBES THE CONFIG IT IS GIVEN, never NVS (#214.2).  A backend that read its own settings
     * could only ever test what was already saved, which is why testing used to require saving
     * and rebooting before you could find out a password was wrong.  `cfg` is never NULL. */
    bool (*test)(const uploader_config_t *cfg, char *msg, size_t msg_len);
} upload_backend_t;

/* ── Configuration ──────────────────────────────────────────────────── */

struct uploader_config_s {
    /* SMB server */
    bool smb_enabled;        /* toggle: include SMB in upload cycle         */
    char smb_host[64];       /* server IP or hostname                      */
    char smb_share[64];      /* share name (e.g. "cpap")                   */
    char smb_user[64];       /* username (empty = guest)                   */
    char smb_pass[64];       /* password (empty = guest)                   */
    char smb_path[128];      /* remote path within share (e.g. "/SomnoTrace") */

    /* SleepHQ */
    bool shq_enabled;        /* toggle: include SleepHQ in upload cycle     */
    char shq_client_id[128];      /* API key (Client UID)                */
    char shq_client_secret[128];  /* Client Secret                       */

    /* Aerivue */
    bool aer_enabled;        /* toggle: include Aerivue in upload cycle     */
    char aer_key[64];        /* upload key ("avu_…"), scoped + revocable    */

    /* BreathingRoom */
    bool br_enabled;         /* toggle: include BreathingRoom in the cycle  */
    char br_key[80];         /* personal access token ("slp_" + 64 chars)   */

    /* Project S */
    bool ps_enabled;         /* toggle: include Project S in the cycle      */
    char ps_key[256];        /* opaque setup key ("ps1_...")                */

    /* Built-in FTP server */
    bool ftp_enabled;        /* toggle: start FTP server at boot            */
    bool ftp_anonymous;      /* true = anonymous, false = user/pass auth    */
    char ftp_user[32];       /* FTP username (when not anonymous)           */
    char ftp_pass[32];       /* FTP password (when not anonymous)           */

    /* Upload window in days (newest first).  Bounds the periodic scan, the
     * progress denominators, and above all a manual "reset upload state" so
     * one click cannot start re-uploading a year of history.
     * Default UPLOAD_DEFAULT_MAX_DAYS (30), hard cap UPLOAD_MAX_DAYS_CAP. */
    int  max_days;
};

/* ── Public API ─────────────────────────────────────────────────────── */

/* Initialise the uploader subsystem.
 * - Mounts LittleFS on the "storage" partition
 * - Loads upload state and config from NVS
 * - Starts the persistent upload task
 * Call once at boot after nvs_flash_init() and sd_storage_init(). */
esp_err_t uploader_init(void);

/* ── Event triggers ───────────────────────────────────────────────────
 * All are safe to call from any task; they only post to the scheduler. */

/* An export finished for this noon-day.  The day is rescanned and the
 * groups that are new (or previously failed) become pending, and the next
 * pass sends just those plus the root bundle.  While a therapy session is
 * capturing, the scheduler holds passes entirely (see
 * upload_sched_set_therapy_fn), so fragments of an interrupted night leave
 * together in one import instead of needing whole-day resends. */
void uploader_on_export_complete(const char *day_folder);

/* This day's exported files were replaced (rebuild-day / recreate-edfs), so
 * whatever a backend holds for it is stale.  Drops the day's tracking state
 * so every group in it is uploaded again. */
void uploader_on_day_invalidated(const char *day_folder);

/* Ask for an immediate reconciliation of the card against the tracking state
 * (the periodic scan otherwise runs every 10 minutes). */
void uploader_request_scan(void);

/* Register a backend. Called during uploader_init() for built-in backends. */
void uploader_register_backend(const upload_backend_t *backend);

/* Load / save upload configuration from / to NVS. */
esp_err_t uploader_load_config(uploader_config_t *cfg);
esp_err_t uploader_save_config(const uploader_config_t *cfg);

/* Optional NVS-write executor injection.
 *
 * uploader_save_config() is reached from the httpd worker, which runs on a
 * PSRAM stack — a task with a PSRAM stack cannot itself perform a flash write.
 * The app injects an executor (its internal-stack nvs_writer) here; when set,
 * uploader_save_config() runs its NVS write on that task instead of inline.
 * If never set, the write runs inline (safe when the caller has an internal
 * stack). The uploader component does not depend on the app, hence injection. */
typedef esp_err_t (*uploader_nvs_task_fn_t)(void *arg);
typedef esp_err_t (*uploader_nvs_exec_fn_t)(uploader_nvs_task_fn_t fn, void *arg);
void uploader_set_nvs_executor(uploader_nvs_exec_fn_t exec);

/* Storage-lease hooks (injected for the same reason as the NVS executor:
 * this component does not depend on the app).
 *
 * The uploader reads a day folder that a rebuild may be replacing, so it
 * takes a lease for the duration of each day it uploads.  acquire() returns
 * false if the lease is unavailable, in which case the day is left pending
 * and retried later rather than read mid-replacement. */
typedef bool (*uploader_lease_acquire_fn_t)(uint32_t timeout_ms);
typedef void (*uploader_lease_release_fn_t)(void);
void uploader_set_lease_fns(uploader_lease_acquire_fn_t acquire,
                            uploader_lease_release_fn_t release);

/* Optional "upload progress changed" hook (injected for the same reason as
 * the lease and NVS hooks: this component does not depend on the app).
 *
 * Invoked on every backend state transition (idle/uploading/cooldown/
 * disabled) so the web UI can be pushed an update immediately instead of
 * waiting for the next periodic poll.  It is called from the scheduler
 * task, so the implementation must be cheap and non-blocking — set a flag
 * and let another task do the work. */
typedef void (*uploader_progress_notify_fn_t)(void);
void uploader_set_progress_notify_fn(uploader_progress_notify_fn_t fn);

/* Device time-zone name provider (IANA, e.g. "Australia/Melbourne"), injected
 * for the same reason as the other hooks: this component does not depend on
 * the app.  Backends whose API wants an explicit zone next to a UTC-only file
 * (BreathingRoom sleep stages) ask for it; "" means unknown and the field is
 * omitted — an unknown zone name is a hard 400 on that API. */
typedef void (*uploader_tz_name_fn_t)(char *out, size_t n);
void uploader_set_tz_name_fn(uploader_tz_name_fn_t fn);
void uploader_tz_name(char *out, size_t n);

/* Device time-zone name provider (IANA, e.g. "Australia/Melbourne"), injected
 * for the same reason as the other hooks: this component does not depend on
 * the app.  Backends whose API wants an explicit zone next to a UTC-only file
 * (BreathingRoom sleep stages) ask for it; "" means unknown and the field is
 * omitted — an unknown zone name is a hard 400 on that API. */
typedef void (*uploader_tz_name_fn_t)(char *out, size_t n);
void uploader_set_tz_name_fn(uploader_tz_name_fn_t fn);
void uploader_tz_name(char *out, size_t n);

/* Check if specific backends are configured and enabled. */
bool uploader_is_smb_configured(void);
bool uploader_is_sleephq_configured(void);
bool uploader_is_aerivue_configured(void);
bool uploader_is_breathingroom_configured(void);
bool uploader_is_projects_configured(void);
bool uploader_is_smb_enabled(void);
bool uploader_is_sleephq_enabled(void);
bool uploader_is_aerivue_enabled(void);
bool uploader_is_breathingroom_enabled(void);
bool uploader_is_projects_enabled(void);

/* Check if FTP server is enabled in config. */
bool uploader_is_ftp_enabled(void);

/* Compact upload progress for the web UI: one entry per backend with its
 * state, days done/total and, while uploading, the current day and unit.
 * Bounded in size regardless of how much history exists.
 * Returns ESP_ERR_INVALID_STATE before uploader_init() has completed.
 * Caller must free() the returned string. */
esp_err_t uploader_get_progress_json(char **out_json);

/* One-line summary for /api/status (header badge): how many units are still
 * outstanding across configured backends, and the worst backend state
 * ("idle" | "uploading" | "cooldown"). */
void uploader_get_summary(int *out_pending, const char **out_worst);

/* Debug: the parsed tracking state for one day ("YYYYMMDD").
 * Caller must free() the returned string. */
esp_err_t uploader_get_day_state_json(const char *day, char **out_json);

/* Get upload config as a JSON string (for web UI).
 * Passwords/secrets are masked. Caller must free() the returned string. */
esp_err_t uploader_get_config_json(char **out_json);

/* Save upload config from a JSON string (from web UI POST body).
 * Parses the JSON and stores values in NVS. */
esp_err_t uploader_save_config_json(const char *json_str);

/* Clear all upload tracking state, then rescan and re-upload — bounded by
 * config.max_days, so this cannot start an unbounded re-upload.
 * Asynchronous: the work happens on the scheduler task. */
esp_err_t uploader_reset_state(void);

/* "Test connection" for the web UI: probe one backend ("smb" | "sleephq")
 * with the configuration currently saved in NVS, without uploading anything.
 * msg receives a one-line outcome for the user in every case.
 *   ESP_OK                 the probe ran; *out_ok says whether it passed
 *   ESP_ERR_INVALID_STATE  an upload is in progress (one transport at a time,
 *                          see the backend interface note) or the uploader
 *                          has not finished initialising
 *   ESP_ERR_NOT_FOUND      unknown backend id
 * Blocks the caller for up to the backend's probe timeout (about 10 s).
 *
 * `cfg` is the configuration to probe with, or NULL to use what is saved in NVS. A caller that
 * passes settings from an unsaved form (#214.2) merges them over the stored ones itself, so this
 * function never has to know where they came from and nothing is written to NVS by a test. */
esp_err_t uploader_test_connection(const char *backend_id, const uploader_config_t *cfg,
                                   bool *out_ok, char *msg, size_t msg_len);
