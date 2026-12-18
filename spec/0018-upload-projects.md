# 0018 — Project S Cloud Upload Backend

- **Status:** Implemented
- **Author(s):** Ilya Kruchinin (@ilyakruchinin)
- **Created:** 2026-12-08
- **Last updated:** 2026-12-19
- **Related specs:** `0004-upload-smb.md`, `0005-upload-sleephq.md`, `0017-live-ppg-recording-and-format.md`

## 1. Summary

Project S is an upload backend with **two independent slots** (`projects_a`, `projects_b`). Each slot is
paired to one destination by typing its base domain and a short confirmation code, then uploads SNTv4 CPAP,
1 Hz oximetry (`ox.vitals`) and, where the destination accepts it, 150 Hz raw PPG (`ppg.raw` + optional
`imu.acc`) as **units** over the destination's upload v2 protocol: presigned PUTs with SHA-256 checksums,
then a seal, then receipts. The firmware names no service, ships no default destination and has no
discovery (`scripts/check_naming.sh`).

## 2. Motivation / goals

- Send recordings to a destination of the owner's choice (for example a test and a production
  environment) without a credential ever passing through a person, a browser or a QR code.
- Keep each destination's progress, permissions and credentials independent.
- Keep SomnoTrace's on-SD layout (`streams/`, `oximetry/recordings/<id>/generations/<gen>/data/vitals.snt`,
  `raw_ppg_<id>.snt`) unchanged.

## 3. Non-goals

- Migrating the old single-slot setup (`ps_key`/`ps_en` NVS keys). They are erased on the next uploader
  settings save; the slot is paired again.
- Uploading non-SNTv4 (SNT2/SNT3/raw `.ppg.gz`) files.
- A device-side revoke route: unpairing clears the slot on the device only.

## 4. Behaviour

### 4.1 Domain and pairing

1. The owner opens a slot in the portal and types a base domain. The field is empty and has no example
   service domain. `ps_domain_canon()` accepts lowercase DNS names only (labels of letters, digits and
   hyphens, at least two labels, total ≤ 200 characters); schemes, ports, paths, trailing dots, IP addresses
   and non-ASCII names are rejected. The device derives `https://upload.<base>` and shows it for
   confirmation. Nothing is sent before **Confirm**.
2. On **Confirm** the device makes a 32-byte random bearer `sc_dev_<base64url>`, stores it in the slot's
   NVS namespace as pending and shows the pairing request `psr1.<base64url(SHA-256(bearer))>.<base>`.
3. The owner registers the request in the destination's own app and receives an 8-symbol code
   (`XXXX-XXXX`, 10 minutes).
4. The owner types the code; the device calls `POST /v2/device/activate` with
   `{code, replaces, fw, slot_hint}`. `replaces` is the old installation ID only when the domain is unchanged.
5. On success the device stores `installation_id` and `destination_id`. Uploads stay **off** until the owner
   saves the slot with "Upload to this destination" on. Cancelled, expired and failed pairings leave uploads off.

Re-pairing to the same `destination_id` keeps the slot's salt, ledger, history choice and enable flag. A
different `destination_id` resets only that slot's ledger and history (new recordings only).

### 4.2 Units

| Unit `kind` | Files (slot → local SD path) |
|---|---|
| `cpap` | `overview` → `streams/<YYYYMMDD>/<session_id>_overview.snt`; `flow` → `..._flow.snt` |
| `ox` | `vitals` → `oximetry/recordings/<recording_id>/generations/<gen>/data/vitals.snt` |
| `ox` with raw PPG | `vitals` as above + `raw_ppg` → `raw_ppg_<recording_id>.snt`, only when the destination's status says `accept.ppg` and the recording ended after `ppg_min_end` |

- `unit_id` = base32(HMAC-SHA256(slot `unit_salt`, `"<path>|<start>"`))[:26]: opaque, stable across retries,
  no serial or file name. `revision` increases when a unit's content changes after an accepted upload (for
  example raw PPG accepted later).
- Only finalized CPAP sessions with a valid SNTv4 overview are sent. Non-SNTv4 recordings are recorded as
  skipped.
- Canonical flash-vs-Live-PPG dedup: `oximetry_canonical.c` skips ring-flash conversion when `live_ppg`
  recordings cover ≥ 80% of its window (or leave < 30 s uncovered).

### 4.3 Protocol

All requests go to `https://upload.<base>` with TLS certificate and hostname verification, no redirects,
`Authorization: Bearer <bearer>`, `User-Agent: SomnoTrace/<fw>` and, once active, `X-Installation:
<installation_id>`. No MAC-derived identifier is sent.

1. `GET /v2/device/status`: state, `accept` rules, `ppg_min_end` and per-role size limits.
2. `POST /v2/uploads` `{idempotency_key, unit: {kind, unit_id, revision, night, start, end, time_source,
   time_corrected}, files: [{slot, size, sha256}]}` → presigned PUTs. Each PUT sends exactly the signed headers (`Content-Type`,
   `Content-Length`, `x-amz-checksum-sha256`, `If-None-Match`). A file whose size changed aborts the unit
   without a seal; it is re-hashed on the next pass. Expired URLs are re-minted with `POST
   /v2/uploads/{batch_id}/urls`.
3. `POST /v2/uploads/{batch_id}/seal` → `receipt_id`; `GET /v2/receipts/{receipt_id}` is polled at the start
   of a pass (up to 24) and from "Check now"; after 7 days a receipt is marked stale.
4. Dispositions: at most 3 attempts per unit in a pass, only while the wait is ≤ 120 s; a longer
   `Retry-After` ends the pass and holds the slot. A 403 pause holds the slot for at least 6 h. A 401 or a
   non-active status stops the slot ("Pair again"). Rejected, invalid, too-large and revision-conflict units
   are recorded as skipped and not retried until their files change.

Passes run one slot at a time; a failure in one slot never changes the other.

### 4.4 Time source

Oximetry times from the ring's own header are sent as `ntp` (SomnoTrace sets the ring clock when pairing);
times recovered from file names as `rtc`. CPAP sessions are `ntp` when `_session.json` has a usable drift
estimate, otherwise `rtc`.

## 5. Acceptance criteria

- [x] Two slots, each with its own domain, credential, installation ID, destination ID, salt, ledger,
      history choice, cooldowns and TLS state (`scripts/projects_core_test.c`, `scripts/projects_proto_test.c`).
- [x] Domain canonicalisation and the 200-character maximum are tested on the host.
- [x] Cancelled, expired and failed pairings leave uploads off.
- [x] Interruption after init, mid-PUT, after PUT before seal, after seal before the response and while a
      receipt is pending resumes without duplicates (host protocol tests).
- [x] No service name or preset destination in tracked files or the built binary (`scripts/check_naming.sh`).

## 6. Security / privacy considerations

- The bearer is generated on the device and stored only in the slot's NVS namespace (encrypted when NVS
  encryption is enabled in the build). It never appears in the SD-card ledger, a portal response, logs or
  exported settings; the portal shows only the slot's state.
- A newly typed domain never receives an existing credential, recording or identifier; its first request
  is activation with a new credential.
- Codes, pairing requests, bearers and digests are not logged.
- Uploads use short-lived presigned PUT URLs bound to the exact size and SHA-256 checksum.

## 7. Changelog

- 2026-12-19: Rewritten for upload v2: two slots, domain field, pairing codes, SHA-256 checksums, seal and receipts. The `ps1_` setup key and the `/api/v1/uploads` protocol are removed.

- 2026-12-09: Documented canonical `live_ppg` vs. ring flash (`>= 80%` / `< 30 s`) duplicate suppression to avoid uploading ~8–11 s offset duplicate `*_vitals.snt` sessions.
- 2026-12-08: Documented standardized `<recording_id>_vitals.snt` and `<recording_id>_raw_ppg.snt` upload filenames while keeping SD-card paths unchanged.
