# 0018 — Project S Cloud Upload Backend

- **Status:** Implemented
- **Author(s):** Ilya Kruchinin (@ilyakruchinin)
- **Created:** 2026-12-08
- **Last updated:** 2026-12-29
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
| `cpap` | `overview` → `streams/<YYYYMMDD>/<session_id>_overview.snt`; `flow` → `..._flow.snt`; optional `settings` → `upload_state/ps_settings/<YYYYMMDD>_<session_id>.json` (built by the uploader, §4.5) |
| `ox` | `vitals` → `oximetry/recordings/<recording_id>/generations/<gen>/data/vitals.snt` |
| `ox` with raw PPG | `vitals` as above + `raw_ppg` → `raw_ppg_<recording_id>.snt`, only when the destination's status says `accept.ppg` and the recording ended after `ppg_min_end` |

- **What a unit is.** One recording by one device on one clock. `start` is the beginning of the first row and
  `end` the end of the last row of its main stream: `cpap.flow` for CPAP, `ox.vitals` for a ring. All other
  sampled streams lie inside this interval, apart from the length of a packet or a short stall (120 s at
  most). SomnoTrace guarantees this before upload; the destination's wider margin of 1 h is only a safety
  net. The full contract is §36 of the destination's `MCP-API-SHARING-ARCHITECTURE-v1.2.md`. How a ring
  recording meets it: `0017-live-ppg-recording-and-format.md` §4.3.
- `unit_id` = base32(HMAC-SHA256(slot `unit_salt`, `"<path>|<start>"`))[:26]: opaque, stable across retries,
  no serial or file name. `revision` increases when a unit's content changes after an accepted upload (for
  example raw PPG accepted later).
- Send the native flow and overview, including their missing markers and
  transport-gap flags ([0001 §4.3.1](0001-airsense11-ble-sync.md#431-live-recording-and-short-transport-gaps)).
  EDF compatibility filling is confined to the export path.
- Only finalized SNTv4 CPAP sessions with writer provenance are sent. `unit.session` is required for
  CPAP and absent for oximetry. Example: `{"start_reason":"event","stop_reason":"standby","recovered":false}`.
  Starts are `event` (TherapyStart) or `heuristic` (signal detection). Stops are `event` (TherapyStop),
  `standby` (standby/cooldown), `timeout` (watchdog) or `interrupted` (split, rotation, shutdown or repair).
  Only boot repair sets `recovered:true`; it preserves the observed start and always ends `interrupted`.
  Neither a file repair nor a BLE gap proves continuity. This writer does not assert `resumed` or send
  a predecessor ID. Both slots include these facts in change detection and revision identity.
  Skip recordings lacking these observations, including old manifests and EDF-only imports. Never infer
  a session from STR summaries. The session object contains no timestamps, identifiers or free text.
- Canonical flash-vs-Live-PPG dedup: `oximetry_canonical.c` skips ring-flash conversion when `live_ppg`
  recordings cover ≥ 80% of its window (or leave < 30 s uncovered).

- The per-day settings files (`<day>.settings.json`, `<day>.native.settings.json`, `*.live.settings.json`),
  `_session.json`, `_ident.json` and `device_metadata.json` are never uploaded: some of them record the
  machine serial (`_somnotrace_provenance`).

### 4.3 Protocol

All requests go to `https://upload.<base>` with TLS certificate and hostname verification, no redirects,
`Authorization: Bearer <bearer>`, `User-Agent: SomnoTrace/<fw>` and, once active, `X-Installation:
<installation_id>`. No MAC-derived identifier is sent.

1. `GET /v2/device/status`: state, `accept` rules, `ppg_min_end`, per-role size limits (`settings` ≤ 16 KiB)
   and, for an active credential, `hw_key`/`hw_key_v` (§4.6).
2. `POST /v2/uploads` `{idempotency_key, unit: {kind, unit_id, revision, night, start, end, time_source,
   time_corrected, family?, source?}, files: [{slot, size, sha256}]}` → presigned PUTs. `family` and
   `source` are left out when unknown (§4.5, §4.6). Each PUT sends exactly the signed headers (`Content-Type`,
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

### 4.5 Settings (`settings/2`) and family

For each CPAP session the uploader asks `upload_facts_sd.c` for the session's facts:

- **Identity**: `settings_provenance_session_identity()` takes the serial and platform (AS10/AS11) from the
  session's own records only: `<session>_ident.json` with `live_ident` provenance for a live session, or the
  verified import manifest (`source_identity_verified`, `source_serial`, `source_device_family`) for an
  imported one. If `_ident.json` or `<session>.live.settings.json` names another serial, the identity is
  unknown. The machine paired now is never used.
- **Family** (`unit.family`): `airsense11`, `aircurve11`, `airsense10` or `aircurve10`, only when the platform
  and the identification's product name agree (`upload_facts_cpap_family()`). Never derived from the therapy
  mode.
- **Settings** (Series 11 only; imported nights, and with them every Series 10 night, are not uploaded, §4.2):
  `edf_summary_session_settings()` returns one session's settings as STR settings values.
  1. If any session of the day has a live capture (`<session>.live.settings.json`), each session uses only its
     own, verified for that day, session and machine. A session without one has no settings.
  2. Otherwise every session uses the day's verified imported or native record, through the same resolver and
     gates as STR.edf.

  The two sources are never mixed within a day, so a difference between two sessions is a real change of
  settings. STR.edf keeps its own rule for days with a change (`docs/settings-history.md`).
- **File**: `upload_facts_settings_from_str()` maps the values and `ps_settings_json()` writes them:

  ```json
  {"schema":"settings/2","mode":"apap","pressure_min":7.0,"pressure_max":12.0,"epr":2,"epr_type":"full_time","response":"standard","ramp_min":15,"ramp_pressure":4.0,"humidity":4,"climate":"auto","tube_temp_mode":"on","tube_temp":26.7,"mask":"nasal","smart_start":"on","ab_filter":"no","patient_view":"advanced"}
  ```

  Compact, keys in the order below, unknown keys left out. A value outside its bounds is left out, never
  clamped. `mode`: `cpap`, `apap`, `apap_her`, `s`, `st`, `t`, `vauto`, `asv`, `asvauto`, `ivaps`, `pac`; any
  other mode means no file.

  | Key | Values | Modes |
  |---|---|---|
  | `pressure` | 0–30 cmH₂O | cpap |
  | `pressure_min`, `pressure_max` | 0–30 | apap, apap_her |
  | `ipap` | 0–30 | s, st, t |
  | `epap` | 0–30 | s, st, t, asv |
  | `ipap_max` | 0–30 | vauto |
  | `epap_min` | 0–30 | vauto, asvauto |
  | `epap_max` | 0–30 | asvauto |
  | `ps` | 0–30 | vauto |
  | `ps_min`, `ps_max` | 0–30 | asv, asvauto |
  | `resp_rate` | 0–50 /min, one decimal | st, t |
  | `ti_min`, `ti_max` | 0–4 s | s, st, vauto |
  | `ti` | 0–4 s | t |
  | `rise_ms` | 0–2000 ms, 0 = off or minimum | s, st, t |
  | `trigger`, `cycle` | `very_low`, `low`, `medium`, `high`, `very_high` | s, st, vauto |
  | `easy_breathe` | `off`, `on` | s |
  | `epr` | 0–3, 0 = off | cpap, apap, apap_her |
  | `epr_type` | `full_time`, `ramp_only` | cpap, apap, apap_her |
  | `response` | `standard`, `soft` | apap |
  | `ramp_min` | 0–60 min, 0 = off, or `"auto"` | all |
  | `ramp_pressure` | 0–30 cmH₂O | all except ivaps, pac |
  | `humidity` | 0–8, 0 = off | all |
  | `climate` | `auto`, `manual` | all |
  | `tube_temp_mode` | `off`, `on`, `auto` | all |
  | `tube_temp` | 15.0–31.0 °C, one decimal | all |
  | `mask` | `full_face`, `nasal`, `pillows` | all |
  | `smart_start` | `off`, `on` | all |
  | `ab_filter` | `no`, `yes` | all |
  | `patient_view` | `advanced`, `simple` | all |

  Pressures and times in seconds have at most two decimals and at least one.

  The machine keeps old values behind a switched-off feature, so off is written as off: `humidity`, `rise_ms`,
  `epr` and `ramp_min` become 0, `epr_type` and `ramp_pressure` are left out, and `tube_temp` is sent only when
  `tube_temp_mode` is `on`. EPR is off when either of the machine's two EPR switches is off. A feature that is
  on with an unusable level (rise time under 100 ms, for example) is left out, not written as off. Pediatric
  and unknown masks are left out. iVAPS and PAC send comfort and equipment settings only.
- **Shared examples**: `spec/test-vectors/settings-v2.json` holds one or more files per mode, byte for byte.
  The destination's server tests accept the same files. Change both copies together.
- When a session has no trustworthy settings, the slot is left out.
- The file is written only when its content changes, so the ledger's change detector sees a new or changed
  file like any other slot file: settings that appear (or change) after a session was accepted send the unit
  again as `revision + 1` with all its slots. There is no settings-only upload. A new session re-checks its
  whole night; an STR import that writes day settings calls `projects_settings_changed()`, which re-opens
  every enabled slot's uploaded nights (unchanged units cost a `stat`, no request). Files of nights outside
  the upload window are removed at the start of a pass.

Oximetry units carry `family = "o2ring"` only when the recording's serial (below) is the ring this device
paired with and that ring's advertised name is a Wellue/Viatom ring model (`O2Ring`, `S8-AW`, `SHQO2Pro`,
`Oxyfit`, `CMRing`); otherwise no family. `ppg_ring` is not sent.

### 4.6 Machine and ring identity (`source`)

- **Key.** `hw_key` (32 bytes, base64url) and `hw_key_v` come from the activation response and from every
  status response. They are stored per slot in that slot's NVS namespace (`hwk`, `hwv`). A response with a
  different version replaces both. Starting a new pairing clears them (it may be another account);
  **Remove** erases them with the credential.
- **Serial.** CPAP: the session identity above. Ring: `device.device_key` in the recording's generation
  manifest, which must equal `device_key` in its `recording.json`; the ring paired now is never used.
- **Coded ID.** Normalise the serial (ASCII uppercase, remove space, `-`, `_`, `.`; must be 6–48 characters
  of `A–Z0–9`, otherwise no `source`). `hw` = lowercase base32 (no padding) of HMAC-SHA256(`hw_key`,
  `"hw-v<v>"` ‖ 0x00 ‖ kind ‖ 0x00 ‖ serial), first 26 characters; kind `cpap` or `ring`. The init request
  carries `source: {"hw": hw, "v": hw_key_v}`; without a key or a usable serial, `source` is left out.
- **Vectors.** `spec/test-vectors/hw-v1.json` (shared with the destination's server and CLI tests) is run by
  `scripts/upload_facts_test.c`: normalisation, rejected serials, two accounts and re-pairing.
- **Portal.** For an active slot the destination card lists the CPAP machine in `device_metadata.json` and
  the paired ring: model, "serial ending NNNN" (last 4 characters) and the display code that slot's account
  will see (first 4 characters of `hw`, uppercase). The full serial never leaves the device; it is never
  logged or uploaded.
- Changing `family` or `source` alone does not resend an accepted unit.

## 5. Acceptance criteria

- [x] Two slots, each with its own domain, credential, installation ID, destination ID, salt, ledger,
      history choice, cooldowns and TLS state (`scripts/projects_core_test.c`, `scripts/projects_proto_test.c`).
- [x] Domain canonicalisation and the 200-character maximum are tested on the host.
- [x] Cancelled, expired and failed pairings leave uploads off.
- [x] Interruption after init, mid-PUT, after PUT before seal, after seal before the response and while a
      receipt is pending resumes without duplicates (host protocol tests).
- [x] No service name or preset destination in tracked files or the built binary (`scripts/check_naming.sh`).
- [x] Coded machine IDs match `spec/test-vectors/hw-v1.json`, including rejected serials, two accounts and
      re-pairing (`scripts/upload_facts_test.c`).
- [x] `settings/2` matches `spec/test-vectors/settings-v2.json` byte for byte; every mode, option and bound,
      unknown versus off, old values behind a switched-off feature and the largest file of each mode are tested
      (`scripts/upload_facts_test.c`).
- [x] Sessions with different settings each send their own, and captures are never mixed with a daily record
      (`scripts/edf_gen_test.c`).
- [x] `family`, `source` and the `settings` slot are sent only when known (`scripts/projects_proto_test.c`).

## 6. Security / privacy considerations

- The bearer is generated on the device and stored only in the slot's NVS namespace (encrypted when NVS
  encryption is enabled in the build). It never appears in the SD-card ledger, a portal response, logs or
  exported settings; the portal shows only the slot's state.
- A newly typed domain never receives an existing credential, recording or identifier; its first request
  is activation with a new credential.
- Codes, pairing requests, bearers and digests are not logged.
- Uploads use short-lived presigned PUT URLs bound to the exact size and SHA-256 checksum.
- Machine and ring serials stay on the device. Only the per-account coded ID is sent; `hw_key` is kept in
  the slot's NVS namespace, never logged or shown. `settings/2` has a fixed key set with
  fixed options and bounded numbers, so it cannot carry a serial.

## 7. Changelog

- 2026-12-29: §4.2 states what a unit is and links to the contract. No change in behaviour.

- 2026-12-23: `settings/2` replaces `settings/1`: every therapy mode with its own settings, comfort and equipment settings, one file per session from that session's own capture, and `aircurve11`. Series 11 only.

- 2026-12-19: `settings/1` slot, `unit.family` and `unit.source` (coded machine IDs from a per-slot `hw_key`); the portal lists machines with serial ending and code.

- 2026-12-19: Rewritten for upload v2: two slots, domain field, pairing codes, SHA-256 checksums, seal and receipts. The `ps1_` setup key and the `/api/v1/uploads` protocol are removed.

- 2026-12-09: Documented canonical `live_ppg` vs. ring flash (`>= 80%` / `< 30 s`) duplicate suppression to avoid uploading ~8–11 s offset duplicate `*_vitals.snt` sessions.
- 2026-12-08: Documented standardized `<recording_id>_vitals.snt` and `<recording_id>_raw_ppg.snt` upload filenames while keeping SD-card paths unchanged.
