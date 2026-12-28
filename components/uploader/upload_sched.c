/*
 * SomnoTrace - Upload scheduler (triggers, per-backend state machine)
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

#include "upload_sched.h"
#include "upload_index.h"
#include "upload_scan.h"
#include "upload_ox.h"
#include "upload_stage.h"
#include "upload_park.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "cJSON.h"

static const char *TAG = "up_sched";

/* ── Tunables ─────────────────────────────────────────────────────── */

#define SCAN_INTERVAL_MS      600000   /* 10 min self-healing scan          */
#define FIRST_SCAN_DELAY_MS    60000   /* let Wi-Fi/NTP settle after boot   */
#define FAILS_BEFORE_SWITCH        2   /* then move to the next backend     */
#define LEASE_WAIT_MS           5000

/* Group parking (UPLOAD_MAX_GROUP_ATTEMPTS, UPLOAD_PARK_REVIVE_S) lives in
 * upload_park.h so the host test links the real decision. */

/* Per-backend cooldown ladder, minutes. Reset on any success. */
static const int COOLDOWN_MIN[] = { 1, 5, 15, 30, 60 };
#define N_COOLDOWN (int)(sizeof(COOLDOWN_MIN) / sizeof(COOLDOWN_MIN[0]))

/* The backends run on this task. 12288 proved marginal in the field: a unit
 * rode at 264 bytes of headroom for hours and then panicked mid-upload when a
 * pass tipped it over — the overflow jumped the 64-byte end-of-stack watchpoint
 * region, corrupted adjacent PSRAM heap and left the panic handler unable to
 * even write the core dump. mbedTLS handshakes alone need several KB on top of
 * the backends' own frames, so give the chain real margin. PSRAM is cheap;
 * discovering the limit in the field is not. */
#define SCHED_TASK_STACK     20480
#define SCHED_QUEUE_LEN          8

/* ── Backend runtime ──────────────────────────────────────────────── */

typedef enum {
    SB_DISABLED = 0,   /* not configured                                   */
    SB_IDLE,           /* configured, nothing to do                        */
    SB_UPLOADING,
    SB_COOLDOWN,       /* waiting out a failure                            */
} sb_state_t;

typedef struct {
    const upload_backend_t *be;
    int      slot;
    sb_state_t state;
    int      cooldown_idx;
    int64_t  retry_at_us;      /* monotonic                                */
    uint32_t last_ok_s;        /* epoch seconds of last successful unit     */
    bool     last_err_permanent;
    char     err[72];
    /* live progress, valid while SB_UPLOADING */
    char     cur_day[12];
    char     cur_kind[12];       /* "cpap" | "oximetry" | "stages" */
    int      cur_unit;
    int      n_units;
} backend_rt_t;

static EXT_RAM_BSS_ATTR backend_rt_t s_rt[UPLOAD_MAX_BACKENDS];
static int s_n_rt = 0;

/* ── Module state ─────────────────────────────────────────────────── */

typedef enum { EV_EXPORT = 0, EV_INVALIDATE, EV_SCAN, EV_RESET, EV_PASS,
               EV_RESET_BACKEND } ev_type_t;

typedef struct {
    uint8_t  type;
    uint32_t day;
} sched_ev_t;

static QueueHandle_t s_queue;
static TaskHandle_t  s_task;
static SemaphoreHandle_t s_lock;      /* guards s_rt + s_status for the API */

static upload_sched_busy_fn_t s_busy_fn;

/* While this returns true the scheduler defers whole upload passes: a live
 * therapy session owns the 2.4 GHz front-end, and a Wi-Fi burst shares it
 * with the BLE links carrying the data.  The hook is a capture hold, not a
 * snapshot of recording state — the implementation in net_provision.c also
 * holds through a bounded grace after a timed-out session, so fragments of
 * a therapy interrupted by a BLE dropout still leave in one import.
 * Unlike s_busy_fn (which only skips the SD-scan half of the tick) this
 * covers event-driven uploads too — pending groups simply accumulate in the
 * index and the first unheld pass sends them complete.  Reconciliation
 * scans still run: they only read the card, so a group finalized mid-
 * therapy is already indexed when its turn comes. */
static upload_sched_busy_fn_t s_therapy_fn;

/* "Test connection" probe claim (#214.1), guarded by s_lock like s_rt.  The
 * timestamp is not decoration: it is what stops a probe that never released
 * the claim -- a crash inside a backend's test(), a task deleted mid-probe --
 * from silently stopping every upload until the next reboot.  A lock that can
 * wedge the uploader forever would be a worse defect than the race it closes. */
static bool    s_probe_active;
static int64_t s_probe_since_us;
static bool    s_pass_deferred;

static int64_t s_next_scan_us;
static bool    s_scanning;
static char    s_status[64] = "Starting up";

/* ── Helpers ──────────────────────────────────────────────────────── */

static int64_t now_us(void) { return esp_timer_get_time(); }
static uint32_t now_s(void) { return (uint32_t)time(NULL); }

/* See upload_park_active() in upload_park.h. */
static bool group_parked(const upload_unit_t *u)
{
    return upload_park_active(u->status == UG_FAILED, u->attempts,
                              u->last_try_s, now_s());
}

static void set_status(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    vsnprintf(s_status, sizeof(s_status), fmt, ap);
    xSemaphoreGive(s_lock);
    va_end(ap);
}

/* Single choke point for backend state changes so the UI can be pushed an
 * update the moment anything transitions, rather than up to one poll period
 * later.  Only real transitions notify — re-assigning the same state is
 * common in the scan loop and must not generate traffic. */
static void set_be_state(backend_rt_t *r, sb_state_t st)
{
    if (r->state == st) return;
    r->state = st;
    uploader_notify_progress_changed();
}

static backend_rt_t *rt_for(const upload_backend_t *be)
{
    for (int i = 0; i < s_n_rt; i++) {
        if (s_rt[i].be == be) return &s_rt[i];
    }
    if (s_n_rt >= UPLOAD_MAX_BACKENDS) return NULL;
    backend_rt_t *r = &s_rt[s_n_rt++];
    memset(r, 0, sizeof(*r));
    r->be = be;
    r->slot = upload_index_backend_slot(be->id);
    if (r->slot >= 0) {
        upload_stage_set_backend_fmt(r->slot, be->stage_fmt);
        upload_ox_set_backend_ppg_only(r->slot, be->ox_ppg_only);
    }
    r->state = SB_IDLE;
    return r;
}

static void cooldown_enter(backend_rt_t *r, const char *why, bool permanent)
{
    int mins = COOLDOWN_MIN[r->cooldown_idx];
    if (r->cooldown_idx < N_COOLDOWN - 1) r->cooldown_idx++;
    r->retry_at_us = now_us() + (int64_t)mins * 60 * 1000000LL;
    r->last_err_permanent = permanent;
    if (why) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(r->err, why, sizeof(r->err));
        xSemaphoreGive(s_lock);
    }
    set_be_state(r, SB_COOLDOWN);
    ESP_LOGW(TAG, "%s: cooldown %d min (%s)", r->be->id, mins,
             why ? why : "error");
}

static void cooldown_reset(backend_rt_t *r)
{
    r->cooldown_idx = 0;
    r->retry_at_us = 0;
    r->err[0] = '\0';
    r->last_err_permanent = false;
}

static void ox_mark_day_failed(const upload_ox_ref_t *refs, int n_refs, int slot,
                               const char *day)
{
    for (int i = 0; i < n_refs; i++) {
        if (strcmp(refs[i].day, day) != 0) continue;
        if (upload_ox_status(&refs[i], slot) == UG_OK)
            upload_ox_mark(&refs[i], slot, UG_FAILED, NULL);
    }
}

static void st_mark_day_failed(const upload_stage_ref_t *refs, int n_refs, int slot,
                               const char *day)
{
    for (int i = 0; i < n_refs; i++) {
        if (strcmp(refs[i].day, day) != 0) continue;
        if (upload_stage_status(&refs[i], slot) == UG_OK)
            upload_stage_mark(&refs[i], slot, UG_FAILED, NULL);
    }
}

/* ── One backend pass ─────────────────────────────────────────────────
 * Returns true if the backend did any work (so the caller can log/report). */

static bool run_backend(backend_rt_t *r, int max_days,
                        const upload_ox_ref_t *ox_refs, int n_ox,
                        const upload_stage_ref_t *st_refs, int n_st)
{
    const upload_backend_t *be = r->be;

    /* Which days still have pending groups for this backend? Newest first,
     * which is the order the index already keeps. */
    /* static: only the scheduler task ever runs this, and 366 entries have no
     * business on the stack alongside the backends' own buffers. */
    static EXT_RAM_BSS_ATTR uint32_t days[UPLOAD_MAX_DAYS_CAP];
    int n_days = 0;
    int n_units = 0;
    int n_index = upload_index_day_count();
    for (int i = 0; i < n_index && i < max_days; i++) {
        upload_day_t *d = upload_index_day_at(i);
        if (!d) continue;
        int pend = 0;
        for (int g = 0; g < d->n_groups; g++) {
            const upload_unit_t *u = &d->groups[g].be[r->slot];
            if (group_parked(u)) continue;   /* see UPLOAD_MAX_GROUP_ATTEMPTS */
            if (u->status != UG_OK && u->status != UG_SKIPPED) pend++;
        }
        if (pend > 0) {
            days[n_days++] = d->day;
            n_units += pend;
        }
    }

    /* Bundle changes on every export (STR.edf is cumulative), so a changed
     * bundle alone is reason enough to connect for SMB. */
    upload_bundle_ref_t bundle;
    bool have_bundle = upload_scan_bundle(&bundle);
    bool bundle_changed = have_bundle &&
                          (upload_index_bundle_ok_fp(r->slot) != bundle.fp);

    /* Capability-gated pending: a backend that cannot consume a modality
     * leaves those units pending forever — they must neither be attempted
     * nor counted toward this backend's work for the run. */
    int ox_pending = (be->supports_ox && be->put_oximetry)
                   ? upload_ox_pending(ox_refs, n_ox, r->slot) : 0;
    int st_pending = (be->supports_stage && be->put_stage)
                   ? upload_stage_pending(st_refs, n_st, r->slot) : 0;

    if (n_days == 0 && !bundle_changed && ox_pending == 0 && st_pending == 0) {
        cooldown_reset(r);
        set_be_state(r, SB_IDLE);
        r->cur_day[0] = '\0';
        r->cur_kind[0] = '\0';
        return false;
    }
    if (!have_bundle && (n_days > 0 || bundle_changed)) {
        /* CPAP session uploads still require their root bundle. Oximetry
         * packages and stage CSVs are self-contained and may upload before
         * any EDF exists. */
        set_be_state(r, SB_IDLE);
        return false;
    }

    /* Nothing but the bundle changed.  Backends that can take it cheaply get
     * it now; the rest wait for the next session upload to carry it, so a
     * short session that produced no EDFs does not cause a pointless visit. */
    bool bundle_only_run = false;
    if (n_days == 0 && ox_pending == 0 && st_pending == 0) {
        if (!be->bundle_only_ok) {
            ESP_LOGI(TAG, "%s: only root files changed — deferring to the "
                     "next session upload", be->id);
            set_be_state(r, SB_IDLE);
            return false;
        }

        /* The attachment day must come from the INDEX, not from the card.
         * Taking the newest DATALOG folder picked up day folders that hold no
         * groups (an aborted short session used to leave one behind), and the
         * loop below then found nothing to do — so the run connected, sent
         * nothing, and never recorded the bundle as uploaded, which made it
         * repeat on every trigger.  The index only ever contains days that
         * really have groups. */
        uint32_t attach = 0;
        int n_idx = upload_index_day_count();
        for (int i = 0; i < n_idx && i < max_days; i++) {   /* newest first */
            upload_day_t *d = upload_index_day_at(i);
            if (d && d->n_groups > 0) { attach = d->day; break; }
        }
        if (attach == 0) {
            ESP_LOGI(TAG, "%s: root files changed but no exported day to attach "
                     "them to — nothing to do", be->id);
            set_be_state(r, SB_IDLE);
            return false;
        }
        days[n_days++] = attach;
        bundle_only_run = true;
    }

    set_be_state(r, SB_UPLOADING);
    r->n_units = n_units + ox_pending + st_pending;
    r->cur_unit = 0;

    /* Say plainly which of the two kinds of run this is.  The old message
     * reported "1 day(s), 0 unit(s) pending" for a root-files-only run, which
     * read like a contradiction. */
    if (bundle_only_run) {
        ESP_LOGI(TAG, "%s: root files changed, attaching to day %08u",
                 be->id, (unsigned)days[0]);
    } else {
        /* unit(s) counted EDF groups only; an oximetry-only run used to log
         * "0 day(s), 0 unit(s) pending" and then upload anyway. */
        char ox_note[40] = "";
        if (ox_pending > 0)
            snprintf(ox_note, sizeof(ox_note), ", %d oximetry", ox_pending);
        char st_note[40] = "";
        if (st_pending > 0)
            snprintf(st_note, sizeof(st_note), ", %d stages", st_pending);
        ESP_LOGI(TAG, "%s: %d day(s), %d unit(s) pending%s%s%s", be->id, n_days,
                 n_units, ox_note, st_note,
                 bundle_changed ? ", root files changed too" : "");
    }

    upload_result_t res = be->session_begin ? be->session_begin() : UPLOAD_OK;
    if (res != UPLOAD_OK) {
        cooldown_enter(r, res == UPLOAD_ERR_PERMANENT ? "auth/config rejected"
                                                      : "cannot connect",
                       res == UPLOAD_ERR_PERMANENT);
        if (be->session_end) be->session_end();
        return true;
    }

    int fails = 0;
    bool any_ok = false;
    bool any_parked = false;
    bool deferred_busy = false;
    /* Recorded here rather than inside the day loop: a `continue` in that loop
     * used to skip the fingerprint update, leaving the bundle permanently
     * "changed" and the backend reconnecting forever. */
    bool bundle_committed = false;

    upload_group_ref_t *refs = heap_caps_calloc(UPLOAD_MAX_GROUPS_PER_DAY, sizeof(*refs), MALLOC_CAP_SPIRAM);
    if (!refs) refs = calloc(UPLOAD_MAX_GROUPS_PER_DAY, sizeof(*refs));
    if (!refs) {
        if (be->session_end) be->session_end();
        set_be_state(r, SB_IDLE);
        return false;
    }

    for (int di = 0; di < n_days && fails < FAILS_BEFORE_SWITCH; di++) {
        char daystr[12];
        snprintf(daystr, sizeof(daystr), "%08u", (unsigned)days[di]);
        /* Read by the progress endpoint on the httpd task. */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(r->cur_day, daystr, sizeof(r->cur_day));
        strlcpy(r->cur_kind, "cpap", sizeof(r->cur_kind));
        xSemaphoreGive(s_lock);

        upload_day_t *d = upload_index_day(days[di], false);
        if (!d) {
            /* days[] is built from the index, so this means the day vanished
             * between building the list and getting here. */
            ESP_LOGW(TAG, "%s: day %s no longer tracked, skipping", be->id, daystr);
            continue;
        }

        /* Storage lease is scoped to reading the day's EDF files on the SD card.
         * Taking it per-day avoids blocking exports during long multi-day backlog runs. */
        if (!uploader_lease_take(LEASE_WAIT_MS)) {
            ESP_LOGI(TAG, "%s: storage busy, deferring day %s", be->id, daystr);
            deferred_busy = true;
            continue;
        }

        int n_refs = upload_scan_day_groups(daystr, refs, UPLOAD_MAX_GROUPS_PER_DAY);
        if (n_refs == 0) {
            /* Files disappeared since the last scan; the next scan will drop
             * the day from the index. */
            ESP_LOGW(TAG, "%s: day %s has no EDF files on the card, skipping",
                     be->id, daystr);
            uploader_lease_give();
            continue;
        }

        res = be->day_begin ? be->day_begin(daystr) : UPLOAD_OK;
        if (res != UPLOAD_OK) {
            cooldown_enter(r, "cannot open remote day", res == UPLOAD_ERR_PERMANENT);
            fails = FAILS_BEFORE_SWITCH;
            uploader_lease_give();
            break;
        }

        bool day_any = false;
        bool newly_ok[UPLOAD_MAX_GROUPS_PER_DAY] = {0};
        for (int gi = 0; gi < n_refs && fails < FAILS_BEFORE_SWITCH; gi++) {
            upload_group_t *g = upload_index_group(d, refs[gi].prefix_sec, false);
            if (!g) continue;
            upload_unit_t *u = &g->be[r->slot];
            if (group_parked(u)) continue;   /* see UPLOAD_MAX_GROUP_ATTEMPTS */
            /* Incremental only, verified on live SleepHQ: a later import
             * reconciles an earlier lone fragment — sessions stay visible
             * and usage sums exactly.  Resending UG_OK groups only burns
             * bandwidth; re-uploaded boundary changes double-count. */
            if (u->status == UG_OK || u->status == UG_SKIPPED) continue;

            res = be->put_group(daystr, &refs[gi]);
            if (u->attempts < UINT8_MAX) u->attempts++;
            u->last_try_s = now_s();

            if (res == UPLOAD_OK) {
                /* Only now is the unit durable-good: every file landed. */
                u->status = UG_OK;
                int g_idx = (int)(g - d->groups);
                if (g_idx >= 0 && g_idx < UPLOAD_MAX_GROUPS_PER_DAY)
                    newly_ok[g_idx] = true;
                day_any = true;
                any_ok = true;
                r->cur_unit++;
                r->last_ok_s = now_s();
            } else if (res == UPLOAD_SKIPPED) {
                u->status = UG_SKIPPED;
                u->attempts = 0;
            } else {
                u->status = UG_FAILED;
                fails++;
                ESP_LOGW(TAG, "%s: group %s failed (%d/%d)", be->id,
                         refs[gi].prefix, fails, FAILS_BEFORE_SWITCH);
                if (res == UPLOAD_ERR_PERMANENT) {
                    cooldown_enter(r, "rejected by server", true);
                    fails = FAILS_BEFORE_SWITCH;
                }
            }
            d->dirty = true;
        }

        /* Offer the bundle whenever this day sent something (SleepHQ needs it
         * inside the import) or when it changed (SMB). */
        bool bundle_ok = true;
        bool bundle_pushed = false;
        if (day_any || bundle_changed) {
            res = be->put_bundle ? be->put_bundle(daystr, &bundle, bundle_changed)
                                 : UPLOAD_OK;
            bundle_pushed = true;
            if (res != UPLOAD_OK) {
                bundle_ok = false;
                fails++;
                ESP_LOGW(TAG, "%s: bundle failed for %s", be->id, daystr);
                strlcpy(r->err, "root files failed", sizeof(r->err));
            }
        }

        /* All EDF files on SD card for this day have been read and sent.
         * Release the storage lease before day_end, so network polling
         * (shq_wait_import can take up to 60s) does not block session exports. */
        uploader_lease_give();

        res = be->day_end ? be->day_end(daystr, day_any) : UPLOAD_OK;
        if (res == UPLOAD_SKIPPED) {
            /* Backend deliberately skipped the day (e.g. legacy non-SNTv4
             * recordings on Project S): convert newly staged UG_OK groups to
             * UG_SKIPPED so the UI never fakes them as uploaded. */
            bool any_newly_ok = false;
            for (int g = 0; g < d->n_groups && g < UPLOAD_MAX_GROUPS_PER_DAY; g++) {
                if (newly_ok[g]) { any_newly_ok = true; break; }
            }
            for (int g = 0; g < d->n_groups && g < UPLOAD_MAX_GROUPS_PER_DAY; g++) {
                if (newly_ok[g] ||
                    (!any_newly_ok && d->groups[g].be[r->slot].status == UG_PENDING)) {
                    d->groups[g].be[r->slot].status = UG_SKIPPED;
                    d->groups[g].be[r->slot].attempts = 0;
                    d->dirty = true;
                }
            }
        } else if (res != UPLOAD_OK) {
            /* Finalisation failed (e.g. SleepHQ process_files): the files may
             * be there but the import is not processed, so do not claim the
             * day. Roll the day's units back to pending. */
            ESP_LOGW(TAG, "%s: finalise failed for %s — day stays pending",
                     be->id, daystr);
            for (int g = 0; g < d->n_groups; g++) {
                if (d->groups[g].be[r->slot].status == UG_OK)
                    d->groups[g].be[r->slot].status = UG_PENDING;
            }
            bundle_ok = false;
            fails++;
            strlcpy(r->err, "remote finalise failed", sizeof(r->err));
        }

        upload_index_save_day(d);

        /* The bundle counts as delivered only once a day that carried it also
         * finalised cleanly (for SleepHQ that means its import was processed). */
        if (bundle_ok && bundle_pushed) bundle_committed = true;
    }

    /* Oximetry packages are self-contained and are tracked independently from
     * EDF groups. A backend connection is reused, but each noon-day gets its
     * own transport scope so SleepHQ can create one O2 import per day.
     * Backends that do not support oximetry at all leave supports_ox=false so
     * their units stay pending instead of being marked failed (or worse,
     * fake-uploaded) on every pass. */
    if (ox_pending > 0 && be->put_oximetry && be->supports_ox) {
        char ox_day[12] = {0};
        bool ox_day_any = false;
        for (int oi = 0; oi < n_ox && fails < FAILS_BEFORE_SWITCH; oi++) {
            if (be->ox_ppg_only && !ox_refs[oi].has_ppg) continue;
            uint8_t ox_st = upload_ox_status(&ox_refs[oi], r->slot);
            if (ox_st == UG_OK || ox_st == UG_SKIPPED) continue;
            if (upload_ox_parked(&ox_refs[oi], r->slot)) continue;   /* see UPLOAD_MAX_GROUP_ATTEMPTS */
            if (strcmp(ox_day, ox_refs[oi].day) != 0) {
                if (ox_day_any && (be->ox_day_end || be->day_end)) {
                    res = be->ox_day_end ? be->ox_day_end(ox_day, true) :
                          be->day_end(ox_day, true);
                    if (res != UPLOAD_OK) {
                        ox_mark_day_failed(ox_refs, n_ox, r->slot, ox_day);
                        fails++;
                        strlcpy(r->err, "oximetry finalise failed", sizeof(r->err));
                    }
                }
                strlcpy(ox_day, ox_refs[oi].day, sizeof(ox_day));
                ox_day_any = false;
                res = be->ox_day_begin ? be->ox_day_begin(ox_day) :
                      (be->day_begin ? be->day_begin(ox_day) : UPLOAD_OK);
                if (res != UPLOAD_OK) {
                    fails++;
                    strlcpy(r->err, "cannot open oximetry day", sizeof(r->err));
                    break;
                }
            }
            xSemaphoreTake(s_lock, portMAX_DELAY);
            strlcpy(r->cur_day, ox_refs[oi].day, sizeof(r->cur_day));
            strlcpy(r->cur_kind, be->ox_ppg_only ? "ppg" : "oximetry",
                    sizeof(r->cur_kind));
            xSemaphoreGive(s_lock);

            bool ox_leased = uploader_lease_take(LEASE_WAIT_MS);
            if (!ox_leased) {
                ESP_LOGI(TAG, "%s: storage busy, deferring oximetry %s",
                         be->id, ox_refs[oi].recording_id);
                deferred_busy = true;
                continue;
            }
            res = be->put_oximetry(&ox_refs[oi]);
            uploader_lease_give();
            if (res == UPLOAD_OK) {
                upload_ox_mark(&ox_refs[oi], r->slot, UG_OK, NULL);
                ox_day_any = true;
                any_ok = true;
                r->cur_unit++;
                r->last_ok_s = now_s();
            } else if (res == UPLOAD_SKIPPED) {
                upload_ox_mark(&ox_refs[oi], r->slot, UG_SKIPPED, NULL);
            } else if (res == UPLOAD_ERR_UNIT_REJECTED) {
                upload_ox_park(&ox_refs[oi], r->slot);
                any_parked = true;
                ESP_LOGW(TAG, "%s: oximetry %s rejected — parked", be->id,
                         ox_refs[oi].recording_id);
            } else {
                upload_ox_mark(&ox_refs[oi], r->slot, UG_FAILED, NULL);
                fails++;
                ESP_LOGW(TAG, "%s: oximetry %s failed", be->id,
                         ox_refs[oi].recording_id);
            }
        }
        if (ox_day_any && ox_day[0] && (be->ox_day_end || be->day_end)) {
            res = be->ox_day_end ? be->ox_day_end(ox_day, true) :
                  be->day_end(ox_day, true);
            if (res != UPLOAD_OK) {
                ox_mark_day_failed(ox_refs, n_ox, r->slot, ox_day);
                fails++;
                strlcpy(r->err, "oximetry finalise failed", sizeof(r->err));
            }
        }
    }

    /* SomnoStage CSVs, tracked independently (upload_stage).  Same transport
     * scope pattern as oximetry; a backend without supports_stage leaves its
     * stage units pending so a future release that adds support backfills
     * them automatically. */
    if (st_pending > 0 && be->put_stage && be->supports_stage) {
        char st_day[12] = {0};
        bool st_day_any = false;
        for (int i = 0; i < n_st && fails < FAILS_BEFORE_SWITCH; i++) {
            if (!upload_stage_ref_has_fmt(&st_refs[i], be->stage_fmt)) continue;
            if (upload_stage_status(&st_refs[i], r->slot) == UG_OK) continue;
            if (upload_stage_parked(&st_refs[i], r->slot)) continue;   /* see UPLOAD_MAX_GROUP_ATTEMPTS */
            if (strcmp(st_day, st_refs[i].day) != 0) {
                if (st_day_any && be->stage_day_end) {
                    res = be->stage_day_end(st_day, true);
                    if (res != UPLOAD_OK) {
                        st_mark_day_failed(st_refs, n_st, r->slot, st_day);
                        fails++;
                        strlcpy(r->err, "stage finalise failed", sizeof(r->err));
                    }
                }
                strlcpy(st_day, st_refs[i].day, sizeof(st_day));
                st_day_any = false;
                res = be->stage_day_begin ? be->stage_day_begin(st_day)
                                          : UPLOAD_OK;
                if (res != UPLOAD_OK) {
                    fails++;
                    strlcpy(r->err, "cannot open stage day", sizeof(r->err));
                    break;
                }
            }
            xSemaphoreTake(s_lock, portMAX_DELAY);
            strlcpy(r->cur_day, st_refs[i].day, sizeof(r->cur_day));
            strlcpy(r->cur_kind, "stages", sizeof(r->cur_kind));
            xSemaphoreGive(s_lock);

            bool st_leased = uploader_lease_take(LEASE_WAIT_MS);
            if (!st_leased) {
                ESP_LOGI(TAG, "%s: storage busy, deferring stage %s",
                         be->id, st_refs[i].unit_id);
                deferred_busy = true;
                continue;
            }
            res = be->put_stage(&st_refs[i]);
            uploader_lease_give();
            if (res == UPLOAD_OK) {
                upload_stage_mark(&st_refs[i], r->slot, UG_OK, NULL);
                st_day_any = true;
                any_ok = true;
                r->cur_unit++;
                r->last_ok_s = now_s();
            } else if (res == UPLOAD_ERR_UNIT_REJECTED) {
                upload_stage_park(&st_refs[i], r->slot);
                any_parked = true;
                ESP_LOGW(TAG, "%s: stage %s rejected — parked", be->id,
                         st_refs[i].unit_id);
            } else {
                upload_stage_mark(&st_refs[i], r->slot, UG_FAILED, NULL);
                fails++;
                ESP_LOGW(TAG, "%s: stage %s failed", be->id,
                         st_refs[i].unit_id);
            }
        }
        if (st_day_any && st_day[0] && be->stage_day_end) {
            res = be->stage_day_end(st_day, true);
            if (res != UPLOAD_OK) {
                st_mark_day_failed(st_refs, n_st, r->slot, st_day);
                fails++;
                strlcpy(r->err, "stage finalise failed", sizeof(r->err));
            }
        }
    }

    free(refs);
    if (be->session_end) be->session_end();

    if (bundle_committed) {
        upload_index_set_bundle_ok(r->slot, bundle.fp);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    r->cur_day[0] = '\0';
    xSemaphoreGive(s_lock);

    if (fails > 0) {
        if (r->state != SB_COOLDOWN)
            cooldown_enter(r, r->err[0] ? r->err : "upload failed", false);
    } else if (!any_ok && !bundle_committed) {
        if (deferred_busy) {
            ESP_LOGI(TAG, "%s: storage busy during upload, deferring without cooldown", be->id);
            set_be_state(r, SB_IDLE);
        } else if (any_parked) {
            ESP_LOGI(TAG, "%s: rejected unit(s) parked", be->id);
            set_be_state(r, SB_IDLE);
        } else {
            /* We connected and transferred nothing.  That is not success — it means
             * the work list and the card disagreed — and if it were reported as
             * success the backend would reconnect on every trigger forever.  Back
             * off and say so; the next scan reconciles the disagreement. */
            ESP_LOGW(TAG, "%s: connected but transferred nothing", be->id);
            cooldown_enter(r, "nothing to send (state out of sync)", false);
        }
    } else {
        cooldown_reset(r);
        set_be_state(r, SB_IDLE);
        ESP_LOGI(TAG, "%s: up to date%s%s", be->id,
                 deferred_busy ? " (some work deferred)" : "",
                 bundle_committed && !any_ok ? " (root files)" : "");
    }
    return true;
}

/* ── Scheduling pass over all backends ────────────────────────────── */

/* True while a connection test holds the transport claim.  Also the expiry
 * point: a claim older than UPLOAD_PROBE_MAX_MS is dropped and reported, so the
 * failure mode of a leaked claim is one warning line and a late upload rather
 * than an uploader that is permanently and silently idle. */
static bool probe_in_flight(void)
{
    bool held;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_probe_active &&
        now_us() - s_probe_since_us > (int64_t)UPLOAD_PROBE_MAX_MS * 1000) {
        ESP_LOGW(TAG, "connection-test claim held for over %d s -- releasing it; "
                 "an upload pass was deferred until now", UPLOAD_PROBE_MAX_MS / 1000);
        s_probe_active = false;
    }
    held = s_probe_active;
    xSemaphoreGive(s_lock);
    return held;
}

/* Why an upload pass cannot start right now, or NULL.  One predicate shared
 * by run_pass (which enforces the deferral) and sched_task (which must not
 * busy-wait on a deadline the pass cannot consume). */
static const char *pass_block_reason(void)
{
    if (probe_in_flight()) return "a connection test is in flight";
    if (s_therapy_fn && s_therapy_fn()) return "therapy in progress";
    return NULL;
}

static void run_pass(void)
{
    /* ONE choke point, deliberately. Every route into a run -- the periodic
     * tick, EV_EXPORT, EV_SCAN, a manual request -- arrives through run_pass(),
     * so guarding here defers all of them.  Guarding only the periodic scan
     * (as the s_busy_fn hook above does) would leave the event-driven paths
     * free to open a second transport beside the probe, which is the exact
     * contention this is meant to prevent.  The index keeps accumulating
     * pending groups; nothing is lost.  Deliberately no status write — the
     * accurate badge stays "N parts pending". */
    static const char *s_deferred_why;
    const char *blocked = pass_block_reason();
    if (blocked) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_pass_deferred = true;
        xSemaphoreGive(s_lock);
        if (s_deferred_why != blocked) {
            s_deferred_why = blocked;
            ESP_LOGI(TAG, "upload pass deferred: %s", blocked);
        }
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_pass_deferred = false;
    xSemaphoreGive(s_lock);
    if (s_deferred_why) {
        s_deferred_why = NULL;
        ESP_LOGD(TAG, "upload pass resumed");
    }

    const upload_backend_t *bes[UPLOAD_MAX_BACKENDS];
    int n = uploader_enabled_backends(bes, UPLOAD_MAX_BACKENDS);
    int max_days = uploader_max_days();

    if (n == 0) {
        set_status("No upload backend configured");
        return;
    }

    /* Reconcile oximetry and stage exports once for the whole pass (under the
     * storage lease if available) and share the ref slices across all backends
     * instead of re-walking and re-CRCing the SD card per backend + summary.
     * If either PSRAM allocation fails, CPAP and the surviving stream still
     * run rather than aborting the whole pass. */
    upload_ox_ref_t *ox_refs = heap_caps_malloc(sizeof(upload_ox_ref_t) * UPLOAD_OX_MAX_UNITS, MALLOC_CAP_SPIRAM);
    upload_stage_ref_t *st_refs = heap_caps_malloc(sizeof(upload_stage_ref_t) * UPLOAD_STAGE_MAX_UNITS, MALLOC_CAP_SPIRAM);
    if (!ox_refs || !st_refs)
        ESP_LOGW(TAG, "PSRAM low — skipping %s reconcile this pass",
                 (!ox_refs && !st_refs) ? "oximetry/stage" : (!ox_refs ? "oximetry" : "stage"));
    bool rec_leased = (ox_refs || st_refs) ? uploader_lease_take(LEASE_WAIT_MS) : false;
    int n_ox = (rec_leased && ox_refs) ? upload_ox_reconcile(ox_refs, UPLOAD_OX_MAX_UNITS, max_days) : 0;
    int n_st = (rec_leased && st_refs) ? upload_stage_reconcile(st_refs, UPLOAD_STAGE_MAX_UNITS, max_days) : 0;
    if (rec_leased) uploader_lease_give();

    for (int i = 0; i < n; i++) {
        backend_rt_t *r = rt_for(bes[i]);
        if (!r || r->slot < 0) continue;

        if (!bes[i]->is_configured || !bes[i]->is_configured()) {
            cooldown_reset(r);
            set_be_state(r, SB_DISABLED);
            continue;
        }
        if (r->state == SB_COOLDOWN && now_us() < r->retry_at_us) continue;

        set_status("Uploading to %s", bes[i]->label ? bes[i]->label : bes[i]->id);
        run_backend(r, max_days, ox_refs, n_ox, st_refs, n_st);
    }

    free(ox_refs);
    free(st_refs);

    /* Summarise for the UI.  Per-stream counts are capability-gated: a
     * backend that cannot consume oximetry or stages does not report those
     * units as pending work. */
    int pending = 0;
    bool cooling = false;
    for (int i = 0; i < s_n_rt; i++) {
        if (s_rt[i].state == SB_DISABLED) continue;
        pending += upload_index_backend_pending(s_rt[i].slot, max_days);
        if (s_rt[i].be->supports_ox && s_rt[i].be->put_oximetry)
            pending += upload_ox_cached_pending(s_rt[i].slot);
        if (s_rt[i].be->supports_stage && s_rt[i].be->put_stage)
            pending += upload_stage_cached_pending(s_rt[i].slot);
        if (s_rt[i].state == SB_COOLDOWN) cooling = true;
    }
    if (pending == 0) set_status("All uploaded");
    else if (cooling)  set_status("%d parts pending — waiting to retry", pending);
    else               set_status("%d parts pending", pending);
}

/* ── Task ─────────────────────────────────────────────────────────── */

/* Reconcile one day's exported files against the index.  Holds the storage
 * lease: the reconcile walks the card with opendir()/readdir(), and without
 * the lease it can run while sd_storage_format() is calling f_mkfs on the same
 * volume, which corrupts the SDMMC driver and panics this task. */
/* If a day previously held only unsupported legacy recordings (marked
 * UG_SKIPPED) and later receives a fresh export / EDF->SNTv4 import, re-open
 * its skipped groups so backends like Project S re-evaluate the day. */
static void reset_skipped_for_day(uint32_t day)
{
    upload_day_t *d = upload_index_day(day, false);
    if (!d) return;
    int nb = upload_index_backend_count();
    for (int g = 0; g < d->n_groups; g++) {
        for (int b = 0; b < nb && b < UPLOAD_MAX_BACKENDS; b++) {
            if (d->groups[g].be[b].status == UG_SKIPPED) {
                d->groups[g].be[b].status = UG_PENDING;
                d->groups[g].be[b].attempts = 0;
                d->dirty = true;
            }
        }
    }
    if (d->dirty) upload_index_save_day(d);
}

static void reconcile_day_leased(uint32_t day)
{
    if (!uploader_lease_take(LEASE_WAIT_MS)) {
        ESP_LOGD(TAG, "reconcile deferred: storage busy");
        return;
    }
    upload_scan_reconcile_day(day);
    uploader_lease_give();
}

static void do_scan(void)
{
    int max_days = uploader_max_days();
    const upload_backend_t *bes[UPLOAD_MAX_BACKENDS];
    /* uploader_enabled_backends() fills `bes` through the out-parameter and returns how
     * many it wrote; only bes[i] for i < n is read below. cppcheck 2.19 does not follow
     * the callee's writes and reports the array as uninitialised — its message lists
     * struct FIELDS (bes.id, bes.label), which shows it lost the array-of-pointers type.
     * Not reported by 2.13; suppressed by name for the versions that do. The directive is
     * its own comment because cppcheck only reads one that STARTS the comment, and it
     * sits at the READ below rather than at the call: cppcheck reports uninitvar where
     * the value is used, so a directive at the call line is simply never matched. */
    int n = uploader_enabled_backends(bes, UPLOAD_MAX_BACKENDS);

    int slots[UPLOAD_MAX_BACKENDS];
    int n_slots = 0;
    for (int i = 0; i < n; i++) {
        /* cppcheck-suppress uninitvar */
        if (!bes[i]->is_configured || !bes[i]->is_configured()) continue;
        backend_rt_t *r = rt_for(bes[i]);
        if (r && r->slot >= 0) slots[n_slots++] = r->slot;
    }
    if (n_slots == 0) {
        s_next_scan_us = now_us() + (int64_t)SCAN_INTERVAL_MS * 1000;
        return;
    }

    /* Same lease the upload pass takes — see reconcile_day_leased(). */
    if (!uploader_lease_take(LEASE_WAIT_MS)) {
        ESP_LOGD(TAG, "scan deferred: storage busy");
        s_next_scan_us = now_us() + (int64_t)SCAN_INTERVAL_MS * 1000;
        return;
    }

    s_scanning = true;
    set_status("Scanning for new data");
    upload_scan_reconcile_all(max_days, slots, n_slots);
    /* If run_pass() will be deferred by a gate right after this scan, update
     * oximetry/stage window membership here; otherwise run_pass() reconciles
     * both once at the top of the pass. */
    if (pass_block_reason()) {
        upload_ox_ref_t *ox_refs = heap_caps_malloc(sizeof(upload_ox_ref_t) * UPLOAD_OX_MAX_UNITS, MALLOC_CAP_SPIRAM);
        if (ox_refs) {
            upload_ox_reconcile(ox_refs, UPLOAD_OX_MAX_UNITS, max_days);
            free(ox_refs);
        }
        upload_stage_ref_t *st_refs = heap_caps_malloc(sizeof(upload_stage_ref_t) * UPLOAD_STAGE_MAX_UNITS, MALLOC_CAP_SPIRAM);
        if (st_refs) {
            upload_stage_reconcile(st_refs, UPLOAD_STAGE_MAX_UNITS, max_days);
            free(st_refs);
        }
    }
    s_scanning = false;
    uploader_lease_give();
    s_next_scan_us = now_us() + (int64_t)SCAN_INTERVAL_MS * 1000;
}

static void sched_task(void *arg)
{
    (void)arg;
    /* Init here, not in upload_sched_init: oximetry state load + legacy
     * migration walk the SD and print JSON — too much stack for app_main's
     * main task.  Everything else lazy-inits through scan/status paths. */
    upload_ox_init();
    upload_stage_init();
    ESP_LOGI(TAG, "upload scheduler started on core %d", xPortGetCoreID());

    s_next_scan_us = now_us() + (int64_t)FIRST_SCAN_DELAY_MS * 1000;
    set_status("Waiting for first scan");

    while (1) {
        /* Sleep until the next scan or (when passes are not gated) the
         * earliest cooldown expiry.  While a pass is gated (probe or therapy
         * hold), cooldown deadlines cannot be consumed by run_pass() — folding
         * an already-expired retry_at_us into wake_us would pin wait=0 and
         * spin this task at 100% CPU, starving IDLE0 until the task watchdog
         * fires.  Normal hold releases wake the task via EV_EXPORT/EV_SCAN/
         * EV_PASS; a leaked probe claim is bounded by UPLOAD_PROBE_MAX_MS. */
        int64_t now = now_us();
        int64_t wake_us = s_next_scan_us;
        if (!pass_block_reason()) {
            for (int i = 0; i < s_n_rt; i++) {
                if (s_rt[i].state == SB_COOLDOWN && s_rt[i].retry_at_us > 0 &&
                    s_rt[i].retry_at_us < wake_us) {
                    wake_us = s_rt[i].retry_at_us;
                }
            }
        } else {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_probe_active) {
                int64_t probe_exp = s_probe_since_us +
                                    (int64_t)UPLOAD_PROBE_MAX_MS * 1000;
                if (probe_exp < wake_us) wake_us = probe_exp;
            }
            xSemaphoreGive(s_lock);
        }
        int64_t delay_us = wake_us - now;
        /* Round positive delays UP + 1 tick: at CONFIG_FREERTOS_HZ=100 (10 ms
         * per tick), truncating delay_us/1000 plus a partial first tick wakes
         * xQueueReceive a few ms before wake_us, causing now_us() >= wake_us
         * checks below to miss and spin until the tick boundary passes. */
        TickType_t wait = (delay_us > 0)
                        ? (pdMS_TO_TICKS((delay_us + 999) / 1000) + 1)
                        : 0;

        sched_ev_t ev;
        bool got = (xQueueReceive(s_queue, &ev, wait) == pdTRUE);

        if (got) {
            switch (ev.type) {
            case EV_EXPORT:
                ESP_LOGI(TAG, "export complete for %08u", (unsigned)ev.day);
                reset_skipped_for_day(ev.day);
                reconcile_day_leased(ev.day);
                run_pass();
                break;

            case EV_INVALIDATE:
                ESP_LOGI(TAG, "day %08u invalidated — will re-upload",
                         (unsigned)ev.day);
                upload_index_forget_day(ev.day);
                reconcile_day_leased(ev.day);
                run_pass();
                break;

            case EV_RESET:
                ESP_LOGW(TAG, "upload state reset — re-uploading newest %d day(s)",
                         uploader_max_days());
                /* #317: the index clear alone used to silently fail on the
                 * ox/ subdirectory and never touched the in-memory lists, so
                 * old oximetry stayed marked uploaded.  Clear all three
                 * trackers — disk and RAM — before rescanning. */
                upload_index_clear();
                upload_ox_clear();
                upload_stage_clear();
                for (int i = 0; i < s_n_rt; i++) {
                    cooldown_reset(&s_rt[i]);
                    set_be_state(&s_rt[i], SB_IDLE);
                    s_rt[i].last_ok_s = 0;
                }
                do_scan();
                run_pass();
                break;

            case EV_RESET_BACKEND:
                /* One destination starts over (new pairing, changed history
                 * choice): only its statuses go back to pending. */
                upload_index_reset_backend((int)ev.day);
                upload_ox_reset_backend((int)ev.day);
                for (int i = 0; i < s_n_rt; i++) {
                    if (s_rt[i].slot != (int)ev.day) continue;
                    cooldown_reset(&s_rt[i]);
                    set_be_state(&s_rt[i], SB_IDLE);
                    s_rt[i].last_ok_s = 0;
                }
                run_pass();
                break;

            case EV_PASS:
                run_pass();
                break;

            case EV_SCAN:
            default:
                do_scan();
                run_pass();
                break;
            }
            continue;
        }

        /* Timed out: either a scan is due or a cooldown expired. */
        if (now_us() >= s_next_scan_us) {
            if (s_busy_fn && s_busy_fn()) {
                /* A therapy recording has priority over a housekeeping scan;
                 * try again on the next tick rather than competing for the
                 * card. Event-driven uploads are unaffected. */
                ESP_LOGD(TAG, "scan deferred: storage busy");
                s_next_scan_us = now_us() + (int64_t)SCAN_INTERVAL_MS * 1000;
            } else {
                do_scan();
            }
        }
        run_pass();
    }
}

/* ── Public API ───────────────────────────────────────────────────── */

esp_err_t upload_sched_init(void)
{
    if (s_task) return ESP_OK;

    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(SCHED_QUEUE_LEN, sizeof(sched_ev_t));
    if (!s_lock || !s_queue) return ESP_ERR_NO_MEM;

    /* Pre-create runtime slots so the progress API can report a backend
     * before its first run. */
    const upload_backend_t *bes[UPLOAD_MAX_BACKENDS];
    int n = uploader_enabled_backends(bes, UPLOAD_MAX_BACKENDS);
    for (int i = 0; i < n; i++) rt_for(bes[i]);

    StackType_t *stack = heap_caps_malloc(SCHED_TASK_STACK, MALLOC_CAP_SPIRAM);
    StaticTask_t *tcb  = heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL);
    if (stack && tcb) {
        s_task = xTaskCreateStaticPinnedToCore(sched_task, "up_sched",
                                               SCHED_TASK_STACK, NULL, 4,
                                               stack, tcb, 0);
    }
    if (!s_task) {
        ESP_LOGE(TAG, "failed to create scheduler task");
        free(stack);
        free(tcb);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void post(uint8_t type, uint32_t day)
{
    if (!s_queue) return;
    sched_ev_t ev = { .type = type, .day = day };
    xQueueSend(s_queue, &ev, 0);
}

void upload_sched_notify_export(uint32_t day)     { post(EV_EXPORT, day); }
void upload_sched_notify_invalidate(uint32_t day) { post(EV_INVALIDATE, day); }
void upload_sched_request_scan(void)              { post(EV_SCAN, 0); }
void upload_sched_request_reset(void)             { post(EV_RESET, 0); }

void upload_sched_request_backend_reset(const char *backend_id)
{
    int slot = upload_index_backend_slot(backend_id);
    if (slot >= 0) post(EV_RESET_BACKEND, (uint32_t)slot);
}

void upload_sched_request_pass(void)              { post(EV_PASS, 0); }

void upload_sched_set_busy_fn(upload_sched_busy_fn_t fn) { s_busy_fn = fn; }
void upload_sched_set_therapy_fn(upload_sched_busy_fn_t fn) { s_therapy_fn = fn; }

bool upload_sched_uploading(void)
{
    for (int i = 0; i < s_n_rt; i++) {
        if (s_rt[i].be && s_rt[i].state == SB_UPLOADING) return true;
    }
    return false;
}

bool upload_sched_probe_begin(void)
{
    bool claimed = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = false;
    for (int i = 0; i < s_n_rt; i++) {
        if (s_rt[i].be && s_rt[i].state == SB_UPLOADING) { busy = true; break; }
    }
    /* Tested and set under ONE hold of the mutex.  Reusing the public
     * upload_sched_uploading() here would take no lock and reintroduce the gap
     * this function exists to close. */
    if (!busy && !s_probe_active) {
        s_probe_active = true;
        s_probe_since_us = now_us();
        claimed = true;
    }
    xSemaphoreGive(s_lock);
    return claimed;
}

void upload_sched_probe_end(void)
{
    bool wake = false;
    int64_t now = now_us();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_probe_active = false;
    if (s_pass_deferred) {
        wake = true;
    } else {
        for (int i = 0; i < s_n_rt; i++) {
            if (s_rt[i].state == SB_COOLDOWN && s_rt[i].retry_at_us > 0 &&
                s_rt[i].retry_at_us <= now) {
                wake = true;
                break;
            }
        }
    }
    xSemaphoreGive(s_lock);
    if (wake) post(EV_PASS, 0);
}

/* ── Progress reporting ───────────────────────────────────────────── */

static const char *state_name(sb_state_t s)
{
    switch (s) {
    case SB_UPLOADING: return "uploading";
    case SB_COOLDOWN:  return "cooldown";
    case SB_DISABLED:  return "disabled";
    default:           return "idle";
    }
}

esp_err_t upload_sched_progress_json(char **out_json)
{
    if (!out_json) return ESP_ERR_INVALID_ARG;

    /* s_task is this module's "fully constructed" sentinel: it is assigned
     * last, after the mutex, the queue and the runtime slots.  Guarding on
     * s_lock instead would still expose s_rt/s_n_rt while rt_for() is
     * populating them. */
    if (!s_task) return ESP_ERR_INVALID_STATE;

    int max_days = uploader_max_days();
    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON_AddStringToObject(root, "status", s_status);
    xSemaphoreGive(s_lock);

    cJSON_AddBoolToObject(root, "scanning", s_scanning);
    int64_t until = s_next_scan_us - now_us();
    cJSON_AddNumberToObject(root, "next_scan_s", until > 0 ? until / 1000000 : 0);
    cJSON_AddNumberToObject(root, "max_days", max_days);

    cJSON *arr = cJSON_AddArrayToObject(root, "backends");
    for (int i = 0; i < s_n_rt; i++) {
        backend_rt_t *r = &s_rt[i];
        if (!r->be) continue;

        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", r->be->id);
        cJSON_AddStringToObject(o, "label", r->be->label ? r->be->label : r->be->id);

        bool conf = r->be->is_configured && r->be->is_configured();
        cJSON_AddBoolToObject(o, "configured", conf);
        cJSON_AddStringToObject(o, "state",
                                conf ? state_name(r->state) : "disabled");

        int cpap_done = 0, cpap_total = 0;
        upload_index_backend_progress(r->slot, max_days, &cpap_done, &cpap_total);
        int cpap_skipped = upload_index_backend_skipped(r->slot, max_days);

        bool sup_ox = r->be->supports_ox && r->be->put_oximetry != NULL;
        int ox_done = 0, ox_total = 0;
        if (sup_ox)
            upload_ox_backend_progress(r->slot, max_days, &ox_done, &ox_total);
        int ox_skipped = sup_ox ? upload_ox_backend_skipped(r->slot, max_days) : 0;

        bool sup_st = r->be->supports_stage && r->be->put_stage != NULL;
        int st_done = 0, st_total = 0;
        if (sup_st)
            upload_stage_backend_progress(r->slot, max_days, &st_done, &st_total);

        int units_done  = cpap_done + ox_done + st_done;
        int units_total = cpap_total + ox_total + st_total;
        int pending = upload_index_backend_pending(r->slot, max_days);
        if (sup_ox) pending += upload_ox_cached_pending(r->slot);
        if (sup_st) pending += upload_stage_cached_pending(r->slot);

        cJSON_AddNumberToObject(o, "days_done", cpap_done);
        cJSON_AddNumberToObject(o, "days_total", cpap_total);
        cJSON_AddNumberToObject(o, "days_skipped", cpap_skipped);
        cJSON_AddBoolToObject(o, "supports_ox", sup_ox);
        cJSON_AddBoolToObject(o, "ox_ppg_only", r->be->ox_ppg_only);
        cJSON_AddNumberToObject(o, "ox_done", ox_done);
        cJSON_AddNumberToObject(o, "ox_total", ox_total);
        cJSON_AddNumberToObject(o, "ox_skipped", ox_skipped);
        cJSON_AddBoolToObject(o, "supports_stage", sup_st);
        cJSON_AddNumberToObject(o, "stage_done", st_done);
        cJSON_AddNumberToObject(o, "stage_total", st_total);
        cJSON_AddNumberToObject(o, "units_done", units_done);
        cJSON_AddNumberToObject(o, "units_total", units_total);
        cJSON_AddNumberToObject(o, "pending", pending);

        if (r->last_ok_s) cJSON_AddNumberToObject(o, "last_ok_s", r->last_ok_s);

        char cur_day[12], cur_kind[12], err[72];
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(cur_day, r->cur_day, sizeof(cur_day));
        strlcpy(cur_kind, r->cur_kind, sizeof(cur_kind));
        strlcpy(err, r->err, sizeof(err));
        xSemaphoreGive(s_lock);

        if (r->state == SB_UPLOADING && cur_day[0]) {
            cJSON *cur = cJSON_AddObjectToObject(o, "cur");
            cJSON_AddStringToObject(cur, "day", cur_day);
            if (cur_kind[0]) cJSON_AddStringToObject(cur, "kind", cur_kind);
            cJSON_AddNumberToObject(cur, "unit", r->cur_unit);
            cJSON_AddNumberToObject(cur, "units", r->n_units);
        }
        if (r->state == SB_COOLDOWN) {
            int64_t left = r->retry_at_us - now_us();
            cJSON_AddNumberToObject(o, "retry_in_s", left > 0 ? left / 1000000 : 0);
            if (err[0]) cJSON_AddStringToObject(o, "err", err);
            cJSON_AddBoolToObject(o, "err_permanent", r->last_err_permanent);
        }
        cJSON_AddItemToArray(arr, o);
    }

    *out_json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return *out_json ? ESP_OK : ESP_ERR_NO_MEM;
}

void upload_sched_summary(int *out_pending, const char **out_worst)
{
    int max_days = uploader_max_days();
    int pending = 0;
    const char *worst = "idle";

    for (int i = 0; i < s_n_rt; i++) {
        backend_rt_t *r = &s_rt[i];
        if (!r->be || !r->be->is_configured || !r->be->is_configured()) continue;
        pending += upload_index_backend_pending(r->slot, max_days);
        if (r->be->supports_ox && r->be->put_oximetry)
            pending += upload_ox_cached_pending(r->slot);
        if (r->be->supports_stage && r->be->put_stage)
            pending += upload_stage_cached_pending(r->slot);
        if (r->state == SB_COOLDOWN) worst = "cooldown";
        else if (r->state == SB_UPLOADING && strcmp(worst, "cooldown") != 0)
            worst = "uploading";
    }
    if (out_pending) *out_pending = pending;
    if (out_worst) *out_worst = worst;
}
