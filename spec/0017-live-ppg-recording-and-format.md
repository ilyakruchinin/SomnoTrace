# 0017 — Live Dual-Channel PPG Recording & `.ppg.gz` Binary Format

- **Status:** Implemented
- **Author(s):** Ilya Kruchinin (@ilyakruchinin)
- **Created:** 2026-12-01
- **Last updated:** 2027-01-02
- **Related specs:** `0003-o2ring-ble-sync.md`, `0018-upload-projects.md`

## 1. Summary

When a **Project S** slot is paired and enabled (`projects_live_capture_wanted()`), SomnoTrace automatically selects **Live PPG Recording** (`OX_PROBE_LIVE_PPG`): the firmware holds a persistent BLE GATT connection while the oximeter ring is worn, captures lossless 150 Hz dual-wavelength optical PPG (IR + Red), 1 Hz vitals + live optical Perfusion Index (`PI%`), and — on Gen2 — 3-axis accelerometer samples into `/PPG/YYYYMMDD/raw_ppg_<id>.ppg.gz` (multi-member gzip containing `PPG1` and `ACC1` chunks) and `/PPG/YYYYMMDD/metrics_<id>.csv`. On confirmed sleep end, Live PPG finalizes **live-only** straight into canonical Format A `source.bin` (with summary stats in its 48-byte trailer) and 6-channel `SNTv4` `vitals.snt` (including `perfusion_index`), skipping post-session ring file downloads completely. When no Project S slot is paired and enabled, SomnoTrace automatically selects `OX_PROBE_PERSISTENT` (download after sleep, no `/PPG/` recording). Only Project S slots whose destination accepts raw PPG receive it; all other upload destinations receive standard 1 Hz oximetry files only.

## 2. Motivation / goals

- Capture full lossless ~18–22-bit dual-wavelength (IR + Red) optical waveforms (and 3-axis motion on Gen2) for beat-by-beat perfusion index (PI%), pulse wave amplitude (PWA) drops, RERA/arousal features, and ML sleep/arousal models without the amplitude scaling/clipping of the 8-bit display wave.
- Shrink overnight storage from ~160–230 MB CSV to **~10–14 MB `.ppg.gz`** (an ~16–19× reduction) with fast on-device compression inside PSRAM.
- Eliminate post-session ring memory dependence (`Gen1` 4 h cap / memoryless rings) by building `Format A source.bin` + 6-channel `SNTv4` (`vitals.snt` + `PI%`) directly from live streams when the ring is removed.
- Stay resilient to toilet breaks (off-finger / BLE disconnect + resume into the same file) and sudden power loss (each chunk is an independent RFC 1952 gzip member).
- Keep the binary layout simple enough to decode directly in browser JavaScript via `DecompressionStream('gzip')` or Python (`scripts/ppg_decoder.py`).

## 3. Non-goals

- In-browser waveform plotting UI or manual Recording Mode selection in `portal.html` (mode is derived automatically from Project S status).
- Adding high-rate ACC hardware support to Gen1 rings where firmware does not expose an accelerometer stream.
- Writing device settings (`0x16` / `SET_CONFIG` / `0x18` factory reset) during PPG capture.

## 4. BLE Protocols, ACC Findings & Optimal Polling

Live measurements against real hardware (`Oxyfit 0677` FW `1.4.0` and `SHQO2Pro 0897` FW `2D010003`) established that **both** rings sample dual-channel raw optical PPG (IR + Red) at **150 Hz**, while **only Gen2** exposes a 3-axis accelerometer stream.

### 4.1 Gen1 (`Oxy` legacy — `14839ac4-7d7e-415c-9a42-167340cf2339`)

- **Discovery note (`Oxyfit`):** Some Gen1 variants (e.g. `Oxyfit XXXX`) advertise manufacturer ID `0xF34E` without the legacy service UUID. Discovery rejects generic `0xF34E` Gen2 adverts unless the paired MAC matches or the device name matches a Gen1 pattern (`OXYFIT`, `OXYLINK`, `O2`, `CMRING`, `KIDSO2`, `CHECKME`, `SLEEPU`, excluding `S8-AW`, `SHQO2PRO`, `T8520`).
- **TX write property:** `Oxyfit 0677` advertises `8b00ace7-...` with **`write-without-response` only** (no `write-with-response` bit). `oximeter_legacy.c` captures TX characteristic properties during discovery and selects `ble_gattc_write_no_rsp_flat()` automatically when `WRITE` is absent and `WRITE_NO_RSP` is present, cutting command round-trip latency from ~45 ms to ~15 ms while keeping `WRITE_REQ` for older Viatom devices that support it.
- **Framing:** Client requests `0xAA | cmd | ~cmd | block(u16 LE) | len(u16 LE) | payload | crc8` (20 B write chunks); ring responses `0x55 | status | ~status | block(u16 LE) | len(u16 LE) | payload | crc8` (Poly `0x07`, init `0x00`).
- **`0x17` (`CMD_RT_PARAM`, empty payload):** Polled every `1000 ms` for 1 Hz `metrics_<id>.csv`. Returns `spo2` (`[0]`), `pr` (`u16 LE [1..2]`), `battery` (`[7]`), scalar `motion` (`[9]`), `pi_raw` (`[10]`, `×0.1%`), and `state_byte` (`[11]`, bit `0` = worn).
- **`0x1B` (`CMD_RT_WAVE`, payload `0x00`/`0x01`):** Filtered/mixed 8-bit PPG waveform (`u16 LE count` at `[10..11]`, sentinels `0x9C`/`0xF6` inline). Not recorded when full raw `0x1C` is active.
- **`0x1C` (`CMD_PPG_RT`, payload `0x00`):** Raw dual-sensor optical IR + Red PPG (`150 Hz`).
  - Response payload: `count (u16 LE)` at `[0..1]`, followed by `count × 9` bytes: `ir_raw (u32 LE)`, `red_raw (u32 LE)`, `motion_byte (u8)`.
  - Per-packet ceiling: **50 records** (`452 B` payload / `460 B` frame, ~23 notifications at ATT MTU 23).
  - Ring FIFO depth: **~256 samples (~1.7 s at 150 Hz)**; `0x1C` drains oldest unread samples without disturbing `0x1B`.
  - Older Gen1 firmware lacking `0x1C` returns `status != 0` (e.g. `0x01`); SomnoTrace stops polling `0x1C` cleanly and keeps recording `metrics_<id>.csv`.
- **Exhaustive Gen1 ACC investigation (no 3-axis accelerometer stream exists):**
  - Clean-room inspection of vendor AAR (`doad/ifgm`) confirms Gen1 `Oxy` command table has no accelerometer stream (`S3RtAcc` exists only for the encrypted `0xA5` `BBSM S3` protocol).
  - Live GATT discovery on `Oxyfit 0677` (`E7:9D:9A:62:6B:62`, FW `1.4.0`) exposed only Viatom service `14839ac4-...`, Nordic DFU `0000fe59-...`, GAP `1800`, GATT `1801`, and DIS `180A`.
  - Moving-hand tests confirmed `0x1C` byte `8` stays constant (`0xE0` = `224`) even while `0x17[9]` scalar `motion` rises (`28 → 44`).
  - Live opcode sweeps across `0x06..0x0F` and `0x25..0xF0` returned only existing documented commands — Gen1 hardware exposes motion solely as the 1 Hz scalar `0x17[9]`.
- **Link:** On entering `OX_PROBE_LIVE_PPG`, a connection interval above 20 ms is changed to 15–20 ms (`latency = 0`, `supervision_timeout = 4000 ms`) with `ble_gap_update_params()`, followed by a non-fatal ATT MTU exchange.
- **Request schedule (`main/legacy_ppg_schedule.c`):** one request at a time, on a fixed grid of one second that starts with the connection:

  | Time in the second | Request |
  |---|---|
  | 0 ms | `0x17` vitals |
  | 60, 300, 540, 780 ms | `0x1C` raw PPG, once each |

  - The ring measures 36 to 42 samples from one raw request to the next. A reply holds up to 50, so a backlog shrinks by up to 50 samples a second, and the ring's memory is never near full on a healthy link.
  - The times never move with the answers, so nothing drifts. Raw slots that have passed are joined into one request. Seconds that have passed without a vitals request are left out, not made up for.
  - A raw request starts only if at least 100 ms are left before the next vitals request. On a slow link, one raw request follows every vitals answer in any case, so neither starves the other.
  - While the finger is off or `0x1C` was refused, only vitals are requested.
- **Which answer belongs to which request (`main/legacy_reply.c`):** answers do not name their command, but the ring answers in order, and the lengths differ:

  | Request | Length of its answer |
  |---|---|
  | `0x1C` raw PPG | exactly `2 + 9 × count`, `count` from 0 to 50 |
  | `0x17` vitals | 12 or 13. No raw answer has these lengths |
  | `0x15` ping | 4. No raw answer and no vitals answer has this length |

  - Any other answer is put aside and never stored, and the right one is waited for until the 2 s limit. Damaged raw PPG never counts as vitals.
  - A raw answer that equals the one before it byte for byte is put aside, because it came twice. Only if all its samples are equal (no light change at all) or it has fewer than two, it counts.
  - After a request without an answer, a late answer would look like the answer to the next request of the same kind. So the next request waits until the ring has answered a ping. Everything older has come by then and is thrown away.
  - Every connection starts with a ping. If the ring has not answered any on this connection, 1 s of silence has to do instead. Only on such a ring, an answer more than 3 s late could still count for a newer request.
  - Three requests in a row without a usable answer, pings included, end the connection. The recording continues after the reconnect.
  - Outside live mode nothing but vitals is polled, and any answer of at least 12 bytes counts, as before.
- **When raw samples were measured (`main/legacy_ppg_time.c`):** an answer carries no time. Only one that is not full ends with the newest sample. After a full one up to 206 more were waiting in the ring, so its samples can be 1.4 s old.
  - Full answers are held back until one comes that is not full within 250 ms, at most 1500 samples (10 s at 150 Hz). Then all of them are written together and end at that answer. They follow the samples before without a break.
  - Samples can be missing after a raw request without an answer, after a longer pause of the requests, and when more than 256 should have been waiting. Then the samples are counted back from the last one at 150 Hz. A hole of more than 0.1 s stays open and is marked with `DISCONTINUITY`.
  - On a link that is too slow all the time every answer is full. Then the time is known to about 2 s only, and lost samples between the answers leave no mark, as before.
  - This needs the ring to answer with the oldest samples first and to measure 150 a second. A rate of 150 in `ring requests` on a good link, with nearly all answers `part`, shows both.

### 4.2 Gen2 (`OxyII` — `e8fb0001-a14b-98f9-831b-4e2941d01248`)

- **MTU:** ATT MTU exchange (`517`) is performed when entering Live PPG mode.
- **Auto-push streaming (`0x10` `AUTO_RT_SWITCH = 0x0D`):**
  - Bitmask `0x0D` (`0x01 | 0x04 | 0x08`) instructs the ring to push notifications autonomously without poll RTT:
    - **`0x11` (`AUTO_RT_PARAM`, `len = 20`):** ~1.65 Hz vitals (`duration` `u32 LE [0..3]` / `pkt_cnt [0..1]`, `runStatus [4]`, `sensorState [5]`, `spo2 [6]`, `pi_raw [7]`, `hr u16 LE [8..9]`, `flag [10]`, `motion [11]`, `battery [13]`). Deduplicated to integer-second Unix boundaries (`1.00 Hz`) when written to `metrics_<id>.csv` (with `flag [10]` logged in the 8th `motion_2` column).
    - **`0x13` (`AUTO_RT_PPG`, `len = 920`):** `150 Hz` raw optical IR + Red pushed ~1.5×/s (`102` samples per frame).
    - **`0x14` (`AUTO_RT_ACC`, `len = 32..122`):** `u16 LE count` at `[0..1]`, followed by `count × 6` bytes (`ax: i16 LE, ay: i16 LE, az: i16 LE`). Delivered at **10 Hz** (`5` samples every ~0.5 s) from a ~2 Hz unique MEMS register update (~8192 LSB ≈ `1g`), lossless-archived in interleaved `ACC1` chunks inside `.ppg.gz`.
  - Notifications reassemble cleanly in PSRAM (`handle_notify_rx` multi-frame loop + dedicated `s_rx_scratch`) and feed a lockless PSRAM SPSC queue (`16 × 1024 B` slots) before disk compression so SD writes never stall BLE callbacks.
- **Polled fallback (`0x04` `OP_LIVE_B` + `0x05` `OP_RT_PPG`):**
  - If auto-push produces no `0x11`/`0x13` frames within `3 s` of enabling (or stalls `> 5 s`), SomnoTrace automatically falls back to `1000 ms` `0x04` + burst-drained `0x05` (`cnt < 102`, up to 8 calls/s).
  - The fallback records no ACC. It lasts until the ring connects again, so such a recording can have few or no ACC samples. The log line `live PPG paused/saved` gives the PPG and ACC sample counts and the number of dropped frames.
  - Live hex inspection of `0x05` (`6600 4a2a0300 0b430000 00 ...`, `len = 922`) confirmed **`[0..1]` is `u16 LE count`** and records start at **`offset 2`** with `(ir_raw: u32 LE, red_raw: u32 LE, motion: u8)` — identical to `0x13` (`len = 920`) and Gen1 `0x1C` (the `motion` byte inside `0x05`/`0x13` stays `0`, while `0x14` carries 3-axis ACC).

### 4.3 Lifecycle, Toilet Breaks & Live-Only Finalization

**Only vitals rows open, continue or end a recording.** This holds for auto-push, polled mode and Gen1. It keeps raw PPG and ACC inside the time of the vitals, as the unit contract requires (`0018-upload-projects.md` §4.2).

- A row with valid vitals (SpO₂ or pulse) from a worn ring opens a recording. PPG and ACC before that row are drained and dropped.
- After that, a row is a **sign of life** if its vitals are valid or PPG arrived since the previous row.
- After **90 s** without a sign of life, while connected, the recording ends. The time is checked without waiting for a row, and before queued PPG or ACC is written.
- PPG and ACC on their own never open, continue or extend a recording.

| Input | Before a recording is open | With an open recording |
|---|---|---|
| Worn, valid vitals | open | continue |
| Worn, no valid vitals, PPG arrives (cold finger) | stay closed | continue, vitals written as missing |
| Worn, no valid vitals, no PPG | standby after 15 s | end after 90 s |
| Connected, no vitals rows, with or without PPG | stay closed | end after 90 s |
| Off-finger or charger | stay closed | end after 12 s |
| Connection lost | stay closed | pause; continue in the same recording within 30 min of the last row, otherwise end |

Shared examples: `spec/test-vectors/ring-unit-v1.json`, run by `scripts/oximetry_live_guard_test.c`.

- While worn (`metrics_rows > 0`), transient off-finger readings are debounced time-based (**12 s** continuous off-finger) before finalizing (safe across both 1.65 Hz `0x11` auto-push and 1 Hz polled ticks).
- On BLE disconnect or SD pause while worn, `.ppg.gz` (`PPG1` + `ACC1`) and `metrics_*.csv` (11 columns including ring-reported 1 Hz `pi_raw` in `×0.1%` units) are flushed, `fsync()`ed, and kept resumable for **30 minutes** (`5 s` scan cadence). On reconnect within the window, `metrics_*.csv` appends (`"a"`) and `.ppg.gz` appends (`"ab"`) new gzip members marked with `PPG_FLAG_DISCONTINUITY`.
- **Live-only sleep end (`OX_PROBE_LIVE_PPG`):** When off-finger is confirmed:
  1. SomnoTrace stops `0x10(0x00)` (if streaming), flushes/closes `.ppg.gz` & `metrics_*.csv`, and **disconnects immediately without downloading ring memory files** (`Format A` or `VLD3`).
  2. `oximetry_canonical_convert_live_metrics()` converts `metrics_*.csv` into canonical Format A `source.bin` + **6-channel `SNTv4` `vitals.snt`** (`spo2`, `pulse_rate`, `motion`, `sample_status`, `source_status`, `pi_pct` scale `0.01`, unit `%`, populated directly from `pi_raw * 10`), sets `source_kind: "live_ppg"` in `recording.json`, and queues `somno_ml` + SleepHQ/SMB/Project S uploads. *(On SD card, files remain `data/vitals.snt` and `raw_ppg_<id>.snt` for local backwards compatibility; Project S upload renames them in transit to `<recording_id>_vitals.snt` and `<recording_id>_raw_ppg.snt` per `0018-upload-projects.md`.)*
  3. An active marker (`.active.json` / `.active_legacy.json`) recovers orphaned sessions into 6-channel `SNTv4` after an unexpected reboot.
- Standard `OX_PROBE_PERSISTENT` mode remains 100% unchanged (downloading stored ring files into canonical `vitals.snt`).

### 4.4 Counters for lost and late data

The log tells how complete a live recording is (`main/ox_link_stats.c`, both generations). The counters change nothing else: not what is asked of the ring, nor when, nor any recorded file. After each part of a recording, next to `live PPG paused/saved`, there are four lines with the sums of the recording so far. When the recording ends, one more line has the sums since start-up. After a restart the counters begin at zero.

**`link lost`: certain.** These data did not reach the recording.

| Field | Meaning |
|---|---|
| `no_mem` | Notifications that could not be copied because memory was short |
| `overflow` | The reassembly buffer was full and was emptied |
| `bad_frames` | A frame was damaged or incomplete. One loss can count more than once |
| `decrypt` | Frames that could not be decrypted (Gen2) |
| `queue_full (ppg)` | Pushed frames dropped because 16 were waiting, and the PPG samples in them (Gen2) |
| `left` | Pushed frames still waiting when the stream was stopped or lost. A few at the end are normal |
| `cut_ppg` | PPG samples that a frame announced but that were not taken from it |

**`link signs`: possible loss, or only a delay.**

| Field | Meaning |
|---|---|
| `ppg`, `rate` | Samples written, and samples per second of the board's clock. The ring has a clock of its own, so compare the rate with that of an undisturbed recording of the same ring. A lower rate means missing samples |
| `gaps>1s`, `gaps>2.5s`, `longest` | Time between two PPG packets. Up to 2.5 s the file joins them without a mark |
| `late_drain` | Polled later than the ring's memory lasts at 150 Hz (600 samples on Gen2, 256 on Gen1), so the oldest samples were probably overwritten |

**`link frame numbers`** (Gen2, pushed stream). Every frame has a number byte. It is not documented whether the ring counts its frames with it. The line shows how often the number was one higher than in the frame before, the same, or anything else, for PPG frames and for all pushed frames. Only if nearly all of one kind are `next` do its `jump` and `missed` prove lost frames. Otherwise they mean nothing. 256 lost frames in a row, or a multiple of that, cannot be seen.

**`link use`:** parts of the recording and the time between them, requests sent, without an answer within the limit, failed, and answers that came too late or belong to another request (`stray`), how often a silent stream was asked for again, and changes to polling.

**`ring requests`** (Gen1): once a minute, and for the whole recording when it pauses or ends. It shows how the schedule in §4.1 works out.

| Field | Meaning |
|---|---|
| `rate` | Samples received per second. About 150 is complete |
| `full/part/empty` | Raw answers with 50, 1 to 49 and 0 samples. On a healthy link nearly all are `part`. Many `full` ones mean a backlog |
| `streak` | Most `full` answers in a row |
| `raw ms`, `vitals … ms` | Time from request to complete answer: half, 95% and 99% of them were faster (steps of 25 ms, `575` means 575 or more) |
| `first ms` | Time from request to the first part of a raw answer: mean and longest |
| `parts` | Notifications per raw answer |
| `gap` | Longest time in ms from one request to the next of its kind |
| `failed` | Raw and vitals requests without a usable answer |
| `itvl`, `stack`, `heap` | Once a minute only: connection interval now, and the least stack and internal memory (bytes) that were ever left |

Without usable frame numbers the protocol gives no proof that the ring sent everything it measured. Neither ring reports how many samples it took.

## 5. `.ppg.gz` Binary Format Specification (`PPG1` & `ACC1`)

### 5.1 Container (Multi-Member RFC 1952 Gzip)

`/PPG/YYYYMMDD/raw_ppg_<YYYYMMDDHHMMSS>.ppg.gz` is a sequence of **independent RFC 1952 gzip members** concatenated end-to-end:

`[Gzip Member #1][Gzip Member #2]...[Gzip Member #K]`

In SNTv4 streaming mode (`/PPG/YYYYMMDD/raw_ppg_<YYYYMMDDHHMMSS>.snt`, wrapped as `raw_ppg_<id>.snt`), `snt4_writer_write_block()` batches `ppg.raw` blocks (`750` samples) and `imu.acc` blocks (`100` samples, Gen2 only) up to `SNT4_FLUSH_TARGET_BYTES` (`24,576 B`, ~25–30 s per member), flushing each complete RFC 1952 gzip member (10-byte header, fast raw DEFLATE payload, 8-byte trailer) with `fflush()` + `fsync()`, and flushing immediately on pause/close.

### 5.2 Uncompressed `PPG1` Chunk Layout (Little-Endian)

Each decompressed `PPG1` member is one self-contained optical PPG chunk:

| Offset | Size | Type | Field | Description |
|---|---|---|---|---|
| `0` | `4` | `char[4]` | `magic` | `"PPG1"` (`0x50 0x50 0x47 0x31`) |
| `4` | `1` | `uint8` | `version` | `1` |
| `5` | `1` | `uint8` | `codec` | `1` = planar `delta1` + ZigZag-varint; `2` = planar `delta2` + ZigZag-varint (default) |
| `6` | `2` | `uint16 LE` | `flags` | Bit `0`: `DISCONTINUITY`; Bit `1`: `FIFO_OVERFLOW`; Bit `2`: `GEN1_OXY`; Bit `3`: `CLOCK_UNSYNCED` |
| `8` | `8` | `int64 LE` | `start_epoch_us` | UTC Unix timestamp of sample `0` (microseconds) |
| `16` | `4` | `uint32 LE` | `duration_us` | Elapsed chunk span (`ts[k] = start_epoch_us + floor(duration_us * k / sample_count)`) |
| `20` | `2` | `uint16 LE` | `sample_count` | `N` (`1 .. 750`) |
| `22` | `2` | `uint16 LE` | `nominal_hz_x10` | Nominal rate × 10 (`1500` = `150.0 Hz`) |
| `24` | `var` | binary | `ch1_plane` | IR channel encoded sequence (`N` samples) |
| `...` | `var` | binary | `ch2_plane` | Red channel encoded sequence (`N` samples) |
| `...` | `N` | `uint8[N]` | `sample_flags` | Per-sample byte (`0x05`/`0x13` `motion` on Gen2, `0x1C` byte `8` on Gen1) |

### 5.3 PPG Channel Encoding (Lossless 32-Bit Modular Arithmetic)

Each PPG channel plane starts with `seed = sample[0]` stored verbatim as `uint32 LE` (4 bytes), followed by `N - 1` unsigned LEB128 varints (1–5 bytes each):

1. Let `d1[i] = (sample[i] - sample[i-1]) mod 2^32` for `i >= 1`.
2. **Codec `1` (`delta1`):** Encode `ZigZag32(d1[i])` for `i = 1 .. N-1`.
3. **Codec `2` (`delta2`):** Encode `ZigZag32(d1[1])` if `N >= 2`, then `ZigZag32((d1[i] - d1[i-1]) mod 2^32)` for `i = 2 .. N-1`.
4. **ZigZag32:** `encode(x) = ((x << 1) ^ (0xFFFFFFFF if (x & 0x80000000) else 0)) & 0xFFFFFFFF`; `decode(z) = ((z >> 1) ^ (0 - (z & 1))) & 0xFFFFFFFF`.

Because every operation uses exact 32-bit modular arithmetic and each chunk stores an explicit 32-bit `seed`, reconstruction is bit-for-bit lossless across `[0, 2^32 - 1]` (including AFE baseline jumps or 32-bit signed-underflow transients).

### 5.4 Uncompressed `ACC1` Chunk Layout (Gen2 3-Axis Accelerometer)

When Gen2 `0x14` notifications are active, accelerometer batches are buffered separately and emitted as independent `"ACC1"` gzip members inside the same `.ppg.gz` file:

| Offset | Size | Type | Field | Description |
|---|---|---|---|---|
| `0` | `4` | `char[4]` | `magic` | `"ACC1"` (`0x41 0x43 0x43 0x31`) |
| `4` | `1` | `uint8` | `version` | `1` |
| `5` | `1` | `uint8` | `codec` | `1` (planar signed 16-bit `delta1` + ZigZag32-varint) |
| `6` | `2` | `uint16 LE` | `flags` | Same `PPG_FLAG_*` bitmask (`DISCONTINUITY`, etc.) |
| `8` | `8` | `int64 LE` | `start_epoch_us` | UTC Unix timestamp of sample `0` (microseconds) |
| `16` | `4` | `uint32 LE` | `duration_us` | Elapsed chunk span |
| `20` | `2` | `uint16 LE` | `sample_count` | `N` (`1 .. 100`) |
| `22` | `2` | `uint16 LE` | `nominal_hz_x10` | `100` (`10.0 Hz` delivered rate) |
| `24` | `var` | binary | `ax_plane` | `int16 LE` seed (`2 B`) + `N - 1` `ZigZag32(d1)` varints |
| `...` | `var` | binary | `ay_plane` | `int16 LE` seed (`2 B`) + `N - 1` `ZigZag32(d1)` varints |
| `...` | `var` | binary | `az_plane` | `int16 LE` seed (`2 B`) + `N - 1` `ZigZag32(d1)` varints |

In each `ACC1` plane, `d1[i] = (int32)sample[i] - (int32)sample[i-1]` is ZigZag32-encoded (sign-extended back to `int32` on decode and bounds-checked against `[-32768, 32767]`).

### 5.5 Browser JavaScript Decoding Outline

```js
const raw = new Uint8Array(await new Response(
  resp.body.pipeThrough(new DecompressionStream('gzip'))
).arrayBuffer());
// Multi-member gzip decompresses to concatenated PPG1 and ACC1 chunks in raw:
// inspect magic ('PPG1' vs 'ACC1') at offset 0..3 and walk chunks sequentially.
```

## 6. Acceptance Criteria

- [x] `OX_PROBE_LIVE_PPG` is automatically selected whenever a Project S slot is paired and enabled (`projects_live_capture_wanted()`), and `OX_PROBE_PERSISTENT` (download after sleep) is automatically selected otherwise; the manual Recording Mode selector and `/api/ox/probe-mode` endpoint have been removed.
- [x] Gen2 enables `0x10(0x0D)` auto-push (`0x11` vitals + `0x13` 150 Hz PPG + `0x14` 3-axis ACC) with automatic fallback to `0x04` + burst-drained `0x05`; Gen1 uses `write-without-response` when advertised and requests `0x1C(0x00)` four times a second on a fixed grid.
- [x] `OX_PROBE_LIVE_PPG` skips post-session ring file downloads, disconnects immediately on confirmed off-finger, and emits 6-channel `SNTv4` (`vitals.snt` + `perfusion_index`).
- [x] Duplicate flash downloads already covered `>= 80%` (or `< 30 s` uncovered) by a ready `live_ppg` recording are skipped in `oximetry_canonical.c`, while longer flash downloads following an early Live PPG BLE disconnect are preserved.
- [x] Torn-tail `.ppg.gz` truncation preserves all prior `PPG1`/`ACC1` gzip members, and pause/resume appends cleanly with `PPG_FLAG_DISCONTINUITY`.
- [x] Sample Python decoder (`scripts/ppg_decoder.py`) and host tests (`ppg_writer_test.c`, `ppg_contract_test.py`) pass for both `PPG1` and `ACC1`.
- [x] Raw PPG or ACC alone never opens, continues or extends a live recording, in auto-push, polled mode and Gen1; `spec/test-vectors/ring-unit-v1.json` passes.

## 7. Security / privacy considerations

`.ppg.gz` recordings contain optical pulse waveforms, accelerometer samples, and timing metadata on SD under `/PPG/` (accessible only via configured user interfaces/FTP/SMB shares matching existing `.csv` behavior). Unit tests and contract fixtures use strictly synthetic mathematical waveforms — zero real patient data.

## 8. Changelog

- 2027-01-03: Raw PPG of Gen1 gets its time from the next answer that is not full (§4.1). After a missing answer it was up to 1.8 s off for up to 10 s, and the hole was closed without a mark.
- 2027-01-02: Gen1 answers are checked more strictly, and a ping after a missing answer keeps late ones apart (§4.1). The rate in `link signs` no longer loses the part of a millisecond of every packet, which showed up to 0.3% too much (§4.4).
- 2027-01-02: Gen1 live mode asks for vitals and raw PPG on a fixed grid (§4.1) in place of draining the ring and then sleeping. Answers are matched to their request by length. New log line `ring requests` (§4.4).
- 2027-01-02: Counters for lost and late data in the log (§4.4). `drops=` in `live PPG paused/saved` was always 0 when a stream had been stopped before, and is now the sum of the recording.
- 2026-12-29: Only vitals rows open, continue or end a live recording (§4.3). Raw PPG before the first valid vitals is dropped, and a recording ends after 90 s without a sign of life even if raw PPG continues.
- 2026-12-14: Batched SNTv4 `ppg_writer` blocks up to `SNT4_FLUSH_TARGET_BYTES` (24 KB, ~25–30 s per gzip member) to cut member count and SD `fsync()` frequency ~10× while keeping immediate flush on pause/close.
- 2026-12-14: Removed the manual O2 Ring Recording Mode selector from `portal.html`; mode is now derived automatically from Project S configuration (`OX_PROBE_LIVE_PPG` when `projects_live_capture_wanted()`, otherwise `OX_PROBE_PERSISTENT`).
- 2026-12-09: Documented canonical duplicate-flash suppression when ready `live_ppg` recordings cover `>= 80%` (or leave `< 30 s` uncovered), preserving flash downloads after early mid-night Live PPG disconnects.
- 2026-12-01: Added Gen2 `0x10(0x0D)`/`0x14` 3-axis ACC (`ACC1` chunks), fixed `0x05`/`0x13` offset-2 header layout, added Gen1 `write-no-rsp` + exhaustive ACC absence documentation, and switched `OX_PROBE_LIVE_PPG` to live-only 6-channel `SNTv3` (+ optical IR `PI%`) finalization.
- 2026-12-01: Initial implementation covering Gen1 (`0x17`/`0x1C`), Gen2 (`0x04`/`0x05` burst-drain), and `PPG1` `.ppg.gz` binary format.
