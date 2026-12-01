# 0017 — Live Dual-Channel PPG Recording & `.ppg.gz` Binary Format

- **Status:** Implemented
- **Author(s):** Ilya Kruchinin (@ilyakruchinin)
- **Created:** 2026-12-01
- **Last updated:** 2026-12-01
- **Related specs:** `0003-o2ring-ble-sync.md`

## 1. Summary

When **Live PPG Recording** (`OX_PROBE_LIVE_PPG`) is selected in the SomnoTrace Web UI, the firmware holds a persistent BLE GATT connection while the oximeter ring is worn, burst-drains lossless 150 Hz dual-wavelength optical PPG (IR + Red) alongside 1 Hz vitals, and writes `/PPG/YYYYMMDD/raw_ppg_<id>.ppg.gz` (compressed chunked `PPG1` multi-member gzip) and `/PPG/YYYYMMDD/metrics_<id>.csv`. Both **Gen1 (`Oxy` / `wellue_legacy`, e.g. Oxyfit)** and **Gen2 (`OxyII`, e.g. O2 Ring S / SHQO2Pro)** rings are supported and share the same `.ppg.gz` file format.

## 2. Motivation / goals

- Capture full lossless ~18–22-bit dual-wavelength (IR + Red) optical waveforms for beat-by-beat perfusion index (PI%), pulse wave amplitude (PWA) drops, RERA/arousal features, and offline SpO₂ research without the amplitude scaling/clipping of the 8-bit display wave.
- Shrink overnight storage from ~160–230 MB CSV to **~10–14 MB `.ppg.gz`** (an ~16–19× reduction) with fast on-device compression inside PSRAM.
- Eliminate the ~32% sample drop on Gen2 where a single 1 Hz `0x05` poll capped at 102 samples could not drain a 150 Hz stream.
- Stay resilient to toilet breaks (off-finger / BLE disconnect + resume into the same file) and sudden power loss (each ~5 s chunk is an independent RFC 1952 gzip member).
- Keep the binary layout simple enough to decode directly in browser JavaScript via `DecompressionStream('gzip')` or Python (`scripts/ppg_decoder.py`).

## 3. Non-goals

- In-browser waveform plotting UI (`portal.html` only exposes the Recording Mode toggle).
- Changing the canonical `SNTv3` 1 Hz vitals format (`spec/0003-o2ring-ble-sync.md`).
- Writing device settings (`0x16` / `SET_CONFIG` / `0x18` factory reset) during PPG capture.

## 4. BLE Protocols & Optimal Polling

Live measurements against real hardware (`Oxyfit 0677` FW `1.4.0` and `SHQO2Pro 0897` FW `2D010003`) established that **both** rings sample dual-channel raw optical PPG at **150 Hz**, while operating strictly request-response (no push notifications for raw PPG).

### 4.1 Gen1 (`Oxy` legacy — `14839ac4-7d7e-415c-9a42-167340cf2339`)

- **Discovery note (`Oxyfit`):** Some Gen1 variants (e.g. `Oxyfit XXXX`) advertise manufacturer ID `0xF34E` without the legacy service UUID. Discovery rejects generic `0xF34E` Gen2 adverts unless the paired MAC matches or the device name matches a Gen1 pattern (`OXYFIT`, `OXYLINK`, `O2`, `CMRING`, `KIDSO2`, `CHECKME`, `SLEEPU`, excluding `S8-AW`, `SHQO2PRO`, `T8520`).
- **Framing:** Client requests `0xAA | cmd | ~cmd | block(u16 LE) | len(u16 LE) | payload | crc8` (20 B write chunks); ring responses `0x55 | status | ~status | block(u16 LE) | len(u16 LE) | payload | crc8` (Poly `0x07`, init `0x00`).
- **`0x17` (`CMD_RT_PARAM`, empty payload):** Polled every `1000 ms` for 1 Hz `metrics_<id>.csv`. Returns `spo2` (`[0]`), `pr` (`u16 LE [1..2]`), `battery` (`[7]`), `motion` (`[9]`), `pi_raw` (`[10]`, `×0.1%`), and `state_byte` (`[11]`, bit `0` = worn).
- **`0x1B` (`CMD_RT_WAVE`, payload `0x00`/`0x01`):** Filtered/mixed 8-bit PPG waveform (`u16 LE count` at `[10..11]`, sentinels `0x9C`/`0xF6` inline). Not recorded when full raw `0x1C` is active.
- **`0x1C` (`CMD_PPG_RT`, payload `0x00`):** Raw dual-sensor optical IR + Red PPG (`150 Hz`).
  - Response payload: `count (u16 LE)` at `[0..1]`, followed by `count × 9` bytes: `ir_raw (u32 LE)`, `red_raw (u32 LE)`, `motion (u8)`.
  - Per-packet ceiling: **50 records** (`452 B` payload / `460 B` frame, ~23 notifications at ATT MTU 23).
  - Ring FIFO depth: **~256 samples (~1.7 s at 150 Hz)**; `0x1C` drains oldest unread samples without disturbing `0x1B`.
  - Older Gen1 firmware lacking `0x1C` returns `status != 0` (e.g. `0x01`); SomnoTrace stops polling `0x1C` cleanly and keeps recording `metrics_<id>.csv`.
- **Optimal Gen1 link & drain loop:** On entering `OX_PROBE_LIVE_PPG`, request faster connection interval (`7.5–20 ms`) via `ble_gap_update_params()` and non-fatal ATT MTU exchange. Poll `0x17` at `1000 ms`, burst-drain `0x1C(0x00)` back-to-back until `cnt < 50` (up to 12 calls), then sleep adaptively (`450 ms` or time until next `1000 ms` metrics tick) once drained cleanly.

### 4.2 Gen2 (`OxyII` — `e8fb0001-a14b-98f9-831b-4e2941d01248`)

- **MTU:** ATT MTU exchange (`517`) is performed when entering Live PPG mode.
- **`0x04` (`OP_LIVE_B`, empty payload):** Polled every `1000 ms` (`metrics_<id>.csv` + worn check `payload[5] == 0x00`).
- **`0x05` (`OP_RT_PPG`, empty payload):** Raw dual-channel optical PPG (`150 Hz`).
  - Response payload: `count (u8)` at `[0]`, followed by `count × 9` bytes: `flag (u8)`, `ch1_raw (u32 LE)`, `ch2_raw (u32 LE)`.
  - Per-packet ceiling: **102 records** (`922 B` payload); internal FIFO depth: **~600 samples (~4.0 s)**.
- **Optimal Gen2 drain loop:** Every `1000 ms`, after `0x04`, burst-drain `0x05` back-to-back until `cnt < 102` (typically 2 calls: `102 + 48 = 150` samples in ~170 ms, up to 8 calls max), eliminating the previous ~32% drop caused by a single `0x05` request per second.

### 4.3 Lifecycle, Toilet Breaks & Finalization

- While worn (`metrics_rows > 0`), transient off-finger readings are debounced for **12 s** (`12` consecutive `1 Hz` off-finger ticks) before finalizing.
- On BLE disconnect or SD pause while worn, `.ppg.gz` and `metrics_*.csv` are flushed, `fsync()`ed, and kept resumable for **30 minutes** (`5 s` scan cadence). On reconnect within the window, `metrics_*.csv` appends (`"a"`) and `.ppg.gz` appends (`"ab"`) new gzip members marked with `PPG_FLAG_DISCONTINUITY`.
- On confirmed sleep end: stored ring files (`Format A` on Gen2, `VLD3` on Gen1) are pulled as usual; if none are pulled and `metrics_rows >= 10`, `oximetry_canonical_convert_live_metrics()` synthesizes canonical `SNTv3` vitals so UI plots and SleepHQ/SMB uploads still succeed. An active marker (`.active.json` / `.active_legacy.json`) recovers orphaned sessions after unexpected reboot.

## 5. `.ppg.gz` Binary Format Specification (`PPG1`)

### 5.1 Container (Multi-Member RFC 1952 Gzip)

`/PPG/YYYYMMDD/raw_ppg_<YYYYMMDDHHMMSS>.ppg.gz` is a sequence of **independent RFC 1952 gzip members** concatenated end-to-end:

`[Gzip Member #1][Gzip Member #2]...[Gzip Member #K]`

Each member holds up to **`750` samples** (~5 s at 150 Hz), uses standard RFC 1952 10-byte header (`1F 8B 08 00 00 00 00 00 04 FF`), fast raw DEFLATE payload, and standard 8-byte trailer (`CRC-32 LE`, `ISIZE LE`), followed by `fflush()` (and `fsync()` every 2 chunks and on pause/close).

### 5.2 Uncompressed Chunk Layout (Little-Endian)

Each decompressed member is one self-contained `PPG1` chunk:

| Offset | Size | Type | Field | Description |
|---|---|---|---|---|
| `0` | `4` | `char[4]` | `magic` | `"PPG1"` (`0x50 0x50 0x47 0x31`) |
| `4` | `1` | `uint8` | `version` | `1` |
| `5` | `1` | `uint8` | `codec` | `1` = planar `delta1` + ZigZag-varint; `2` = planar `delta2` + ZigZag-varint (default) |
| `6` | `2` | `uint16 LE` | `flags` | Bit `0`: `DISCONTINUITY`; Bit `1`: `FIFO_OVERFLOW`; Bit `2`: `GEN1_OXY`; Bit `3`: `CLOCK_UNSYNCED` |
| `8` | `8` | `int64 LE` | `start_epoch_us` | UTC Unix timestamp of sample `0` (microseconds) |
| `16` | `4` | `uint32 LE` | `duration_us` | Elapsed chunk span (`ts[k] = start_epoch_us + floor(duration_us * k / sample_count)`) |
| `20` | `2` | `uint16 LE` | `sample_count` | `N` (`1 .. 750`) |
| `22` | `2` | `uint16 LE` | `nominal_hz_x10` | Nominal rate × 10 (e.g. `1500` = `150.0 Hz`) |
| `24` | `var` | binary | `ch1_plane` | Channel 1 encoded sequence (`N` samples) |
| `...` | `var` | binary | `ch2_plane` | Channel 2 encoded sequence (`N` samples) |
| `...` | `N` | `uint8[N]` | `sample_flags` | Per-sample flag/motion byte (`0x05[0]` on Gen2, `0x1C` byte `8` on Gen1) |

### 5.3 Channel Encoding (Lossless 32-Bit Modular Arithmetic)

Each channel plane starts with `seed = sample[0]` stored verbatim as `uint32 LE` (4 bytes), followed by `N - 1` unsigned LEB128 varints (1–5 bytes each):

1. Let `d1[i] = (sample[i] - sample[i-1]) mod 2^32` for `i >= 1`.
2. **Codec `1` (`delta1`):** Encode `ZigZag32(d1[i])` for `i = 1 .. N-1`.
3. **Codec `2` (`delta2`):** Encode `ZigZag32(d1[1])` if `N >= 2`, then `ZigZag32((d1[i] - d1[i-1]) mod 2^32)` for `i = 2 .. N-1`.
4. **ZigZag32:** `encode(x) = ((x << 1) ^ (0xFFFFFFFF if (x & 0x80000000) else 0)) & 0xFFFFFFFF`; `decode(z) = ((z >> 1) ^ (0 - (z & 1))) & 0xFFFFFFFF`.

Because every operation uses exact 32-bit modular arithmetic and each chunk stores an explicit 32-bit `seed`, reconstruction is bit-for-bit lossless across `[0, 2^32 - 1]` (including AFE baseline jumps or 32-bit signed-underflow transients).

### 5.4 Browser JavaScript Decoding Outline

```js
const raw = new Uint8Array(await new Response(
  resp.body.pipeThrough(new DecompressionStream('gzip'))
).arrayBuffer());
// Multi-member gzip decompresses to concatenated PPG1 chunks in raw:
// walk offset while offset + 24 <= raw.length, decode header + 2 channels + flags.
```

## 6. Acceptance Criteria

- [x] `OX_PROBE_LIVE_PPG` is selectable in the Web UI and `/api/ox/pair` / `/api/ox/probe-mode` for both Gen1 and Gen2 rings.
- [x] Gen2 burst-drains `0x05` until `cnt < 102` and Gen1 burst-drains `0x1C(0x00)` until `cnt < 50`, writing `/PPG/YYYYMMDD/raw_ppg_<id>.ppg.gz` cleanly.
- [x] Torn-tail `.ppg.gz` truncation preserves all prior gzip members, and pause/resume appends cleanly with `PPG_FLAG_DISCONTINUITY`.
- [x] Sample Python decoder (`scripts/ppg_decoder.py`) and host tests (`ppg_writer_test.c`, `ppg_contract_test.py`) pass.

## 7. Security / privacy considerations

`.ppg.gz` recordings contain optical pulse waveforms and timing metadata on SD under `/PPG/` (accessible only via configured user interfaces/FTP/SMB shares matching existing `.csv` behavior). Unit tests and contract fixtures use strictly synthetic mathematical waveforms — zero real patient data.

## 8. Changelog

- 2026-12-01: Initial implementation covering Gen1 (`0x17`/`0x1C`), Gen2 (`0x04`/`0x05` burst-drain), and `PPG1` `.ppg.gz` binary format.
