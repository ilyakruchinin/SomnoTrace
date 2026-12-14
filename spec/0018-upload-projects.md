# 0018 — Project S Cloud Upload Backend

- **Status:** Implemented
- **Author(s):** Ilya Kruchinin (@ilyakruchinin)
- **Created:** 2026-12-08
- **Last updated:** 2026-12-08
- **Related specs:** `0004-upload-smb.md`, `0005-upload-sleephq.md`, `0017-live-ppg-recording-and-format.md`

## 1. Summary

The Project S uploader backend streams SNTv4 CPAP, 1 Hz oximetry (`ox.vitals`), and 150 Hz live-PPG (`ppg.raw` + optional `imu.acc`) session units to cloud storage using presigned S3 PUT URLs. All uploaded files follow a uniform collision-free `<id>_<kind>.<ext>` naming convention so multiple CPAP and oximetry/PPG sessions within the same sleep day never overwrite one another and require zero server-side file renaming or merging.

## 2. Motivation / goals

- Allow multiple CPAP sessions and multiple oximetry/PPG recordings (for example, toilet-break restarts or split sleep blocks) on the same noon-to-noon sleep day to coexist cleanly in cloud storage.
- Eliminate server-side file renaming or concatenation so AWS Lambda compute stays minimal.
- Keep SomnoTrace's on-SD directory layout (`streams/`, `oximetry/recordings/<id>/generations/<gen>/data/vitals.snt`, and `raw_ppg_<id>.snt`) 100% unchanged so existing and new recordings continue to work identically in the local SomnoTrace UI.

## 3. Non-goals

- Altering SomnoTrace's on-SD filenames or migrating legacy local SD-card files.
- Uploading legacy non-SNTv4 (SNT2/SNT3/raw `.ppg.gz`) files to Project S.

## 4. Behaviour

### 4.1 Standardized Upload Filenames

On upload to Project S, SomnoTrace maps local SD-card files to standardized object names (keeping `<session_id>` and `<recording_id>` verbatim):

| Modality / Unit Type | Local SD Path | Uploaded Project S Filename | Notes |
|---|---|---|---|
| CPAP (`cpap`) | `streams/<YYYYMMDD>/<session_id>_overview.snt` | `<session_id>_overview.snt` | SNTv4 `cpap.flow_mm`, `cpap.pld`, `EVENT_BLOCK` |
| CPAP (`cpap`) | `streams/<YYYYMMDD>/<session_id>_flow.snt` | `<session_id>_flow.snt` | SNTv4 25 Hz `cpap.flow` |
| CPAP (`cpap`) | `streams/<YYYYMMDD>/<session_id>_session.json` | `<session_id>_session.json` | Session metadata |
| Oximetry / PPG (`ox`, `ppg`) | `oximetry/recordings/<recording_id>/generations/<gen>/data/vitals.snt` | `<recording_id>_vitals.snt` | SNTv4 `ox.vitals`; avoids `vitals.snt` collisions across sessions |
| Live PPG (`ppg`, optional) | `<sd_ppg_path>` (`raw_ppg_<recording_id>.snt`) | `<recording_id>_raw_ppg.snt` | SNTv4 `ppg.raw` + optional `imu.acc` (backend ML only) |

### 4.2 Unit Identifiers & Atomicity

- **CPAP (`unit_type = "cpap"`):** `unit_id = <session_id>`. Only finalized sessions (`state != "active"`) with a valid SNTv4 `_overview.snt` are uploaded in `ps_day_end`.
- **Oximetry (`unit_type = "ox"`):** `unit_id = <recording_id>`. Uploads `[<recording_id>_vitals.snt]`.
- **Oximetry + Raw PPG (`unit_type = "ppg"`):** `unit_id = <recording_id>_raw_ppg`. Uploads `[<recording_id>_vitals.snt, <recording_id>_raw_ppg.snt]` atomically in a single upload batch.
- **Canonical flash-vs-Live-PPG dedup:** Because the O2 Ring's onboard flash opens ~8–11 s later under a different `recording_id`, `oximetry_canonical.c` skips flash conversion when existing `live_ppg` recordings cover `>= 80%` of its window (or leave `< 30 s` uncovered), while still converting/uploading flash recordings that extend past an early mid-night BLE disconnect.
- Legacy non-SNTv4 recordings fail `is_snt4_file()` and return `UPLOAD_SKIPPED` so the scheduler records `UG_SKIPPED` (`"skipped"`) instead of falsely counting them as uploaded (`UG_OK`). The UI displays skipped legacy days separately (`(N legacy skipped)`), and any subsequent `EV_EXPORT` / EDF import re-opens `UG_SKIPPED` groups on that day.

### 4.3 Protocol Flow & Client Telemetry Headers

1. `GET /api/v1/me` (connection test), `POST /api/v1/uploads/init`, and `POST /api/v1/uploads/{batch_id}/complete` include:
   - `User-Agent: SomnoTrace/<fw_version> (ESP32-S3; id=st_<12hex>)`
   - `X-SomnoTrace-Client: fw=<fw_version>;id=st_<12hex>;snt=4;st=c<done>/<tot>/<skip>,o<done>/<tot>/<skip>,p<pend>`
   where `st_<12hex>` is the truncated SHA-256 of `"somnotrace-device:" || wifi_sta_mac` (GDPR-safe irreversible device hash; raw MAC never leaves the device).
2. `POST /api/v1/uploads/init` submits `{ unit_type, session_date, unit_id, files: [{ name, size, md5 }], device_meta? }` and receives presigned S3 PUT URLs + `batch_id`.
3. Firmware streams each file directly from SD to S3 over persistent TLS (`Connection: keep-alive`).
4. `POST /api/v1/uploads/{batch_id}/complete` verifies S3 object presence/sizes and triggers cloud packing & debounced ML analysis.

## 5. Acceptance criteria

- [x] Multiple CPAP sessions on one sleep day upload with distinct `<session_id>_*.snt` keys.
- [x] Multiple oximetry/PPG recordings on one sleep day upload as `<recording_id>_vitals.snt` and `<recording_id>_raw_ppg.snt` with zero S3 overwrites.
- [x] On-SD files remain `data/vitals.snt` and `raw_ppg_<id>.snt` for full backwards compatibility with SomnoTrace's local viewer and EDF export.
- [x] Truncated/oversized `<recording_id>` upload names are rejected before issuing API calls (`UPLOAD_ERR_UNIT_REJECTED`).

## 6. Security / privacy considerations

- Authenticated with write-only Project S bearer tokens decoded from the setup key (`ps1_...`).
- Transport uses TLS (`esp_tls`); S3 uploads use short-lived presigned PUT URLs bound to exact `Content-Length` and optional `Content-MD5`.

## 7. Changelog

- 2026-12-09: Documented canonical `live_ppg` vs. ring flash (`>= 80%` / `< 30 s`) duplicate suppression to avoid uploading ~8–11 s offset duplicate `*_vitals.snt` sessions.
- 2026-12-08: Documented standardized `<recording_id>_vitals.snt` and `<recording_id>_raw_ppg.snt` upload filenames while keeping SD-card paths unchanged.
