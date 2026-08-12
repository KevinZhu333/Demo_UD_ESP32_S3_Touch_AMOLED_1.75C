# ESP32 Device-to-Cloud Audio Demo

## Demo definition

> The ESP32 demo proves that a user can start a recording session, the device can continuously capture audio while closing and uploading short segments over Wi‑Fi, and the process continues until the user presses Stop.

For this demo, “always-on” means **continuous between Start and Stop**. The product mockup describes a future device with no manual start, but that is outside this hardware proof.

## One chosen approach

Use **short WAV segments uploaded over HTTP**, not live WebSocket streaming.

Why:

- Easier to demonstrate and debug.
- A transient upload failure does not stop recording; recording stops with a visible error only if pending audio eventually exhausts local storage under F6.
- The active segment is never uploaded prematurely.
- The previous segment uploads while the next segment records.
- The cloud receives normal, playable WAV files.
- Much of this already exists in the repository.

The agreed full-segment target is **nominally 10 seconds**. Whole admitted
capture buffers are never split: rotation occurs after the first whole buffer
that reaches or exceeds the target. With the current 1,024-frame buffers, a
full segment is 10.048 seconds and 643,072 PCM bytes—small enough for fast
feedback and several locally queued segments.

The approved device-storage backend is one read/write FATFS volume over
ESP-IDF wear levelling on the existing internal-flash `storage` partition. It
replaces SPIFFS rather than adding a second backend. Existing WAV and metadata
sidecar names, ordering, checksums, retries, retention, acknowledgment-driven
deletion, reboot recovery, and Start gating remain unchanged. A mount failure
must stop startup visibly without automatic formatting. Creating or resetting
the filesystem remains a separately authorized, destructive operator action;
ordinary `idf.py flash` must never overwrite the storage partition.

A segment becomes part of the durable upload set only after its WAV and
metadata are finalized. An unfinished active WAV is outside the durability
promise: after sudden power loss it is not recovered for this demo and is
never uploaded as-is.

The loop is:

```text
Boot
  → connect to Wi‑Fi
  → Ready
  → press Start
  → record segment 1
  → close segment 1 and begin uploading it
  → immediately record segment 2
  → close/upload segment 2 while recording segment 3
  → repeat
  → press Stop
  → close and upload the final partial segment
  → Complete after matching acknowledgments and local cleanup
```

The Waveshare tutorial’s event-driven initialization model applies, but its worked example creates a SoftAP. Our device should use **STA/client mode** to join an existing Wi‑Fi network, which the current `wifi_manager` already does. [Waveshare Wi‑Fi tutorial](https://docs.waveshare.com/ESP32-ESP-IDF-Tutorials/Wi-Fi)

## Device UI

Keep only the states the user needs:

- `Connecting to Wi‑Fi`
- `Ready`
- `Recording`
- `Recording · uploading segment N`
- `Stopped · uploading N`
- `Stopped · finalizing`
- `Complete · N segments uploaded`
- `Wi‑Fi lost · recording locally`
- `Upload error`

`Upload error` is a nonterminal indicator layered on the current recording or
stopped state. It remains visible for the affected pending segment until that
same run and index receives its matching acknowledgment; it does not stop
capture or change Start/Complete gating.

`Complete` means that every finalized segment has received its matching
receiver acknowledgment, acknowledgment-driven local cleanup has succeeded,
and no segment WAV, metadata sidecar, temporary sidecar, or upload/cleanup
reservation remains. Start remains unavailable until that state is reached.

Keep only:

- Start button
- Stop button
- Wi‑Fi status
- Recording indicator
- Uploaded/pending segment count

The Play button and local playback are not part of this proof.

## Keep

- ESP32 board/audio/display support
- Wi‑Fi station connection
- Continuous audio capture
- Short WAV segmentation
- Background HTTP uploader
- Minimal FastAPI receiver
- Delete-after-successful-upload behavior
- Simple retry after brief Wi‑Fi loss

## Remove or disable

- WebSocket live-audio transport
- Legacy `audio_streamer`
- Legacy `offline_buffer`
- Legacy WebSocket stream metrics and tests; retain WAV validation, checksum, ordering, and segment receiver tests
- Local playback/mirror path
- Endurance-test promises
- Multiple competing cloud protocols

## Explicitly not now

The broader product-mockup ideas listed below remain product context, not this implementation:

- Voiceprint detection
- Speech-to-text
- To-do extraction
- Notion/task integration
- Idle detection
- Bluetooth earphones
- Wi‑Fi provisioning screens
- OTA updates
- Production authentication
- Multi-hour offline recording
- Full cloud platform

## Demo acceptance test

The 65-second run is the quick smoke test:

1. Boot the device and connect to Wi‑Fi.
2. Press Start.
3. Record for about 65 seconds.
4. Observe that recording never leaves the Recording state during uploads.
5. Press Stop.
6. Confirm six nominal full WAV files and one final partial WAV arrive at the receiver.
7. Play them in order and confirm they contain the continuous session.
8. Confirm the device reports zero pending uploads.

Final acceptance receiver: `http://<host>:8000/v1/device/audio-segments` on the
same LAN. `<host>` is a documentation placeholder for the operator-selected
receiver host configured locally in ignored `sdkconfig`; test work does not
assign or change host, device, access-point, or router network settings. If the
configured endpoint is unreachable, the test pauses for operator direction.

Final acceptance uses a primary normal-Wi-Fi run for K1-K7 and K9, a separate
secondary outage run for K8, and any additional targeted evidence required by
the A-J conditions. Neither run alone declares the demo complete. No additional
architecture should be added unless it directly makes this loop work.

---

## Decision contract

The following conditions are agreed and binding for this demo. A change to one
of them must be recorded on this whiteboard before implementation changes.

### A. Demo boundary

| ID | Condition | Decision |
| --- | --- | :---: |
| A1 | “Always-on” means continuously recording from Start until Stop—not automatically from boot. | Yes |
| A2 | The receiver-side scope ends when complete, ordered, playable audio segments arrive at the receiver; receipt alone does not declare the demo complete. Completion still requires applicable evidence for every A-J requirement and physical-board passage of K1-K9. | Yes |
| A3 | Voiceprint, transcription, extraction, Notion, idle detection, and product intelligence are outside this demo. | Yes |
| A4 | We support only this exact ESP32-S3-Touch-AMOLED-1.75C board. | Yes |
| A5 | We simplify the existing implementation instead of creating another architecture. | Yes |

### B. Audio quality

| ID | Condition | Decision |
| --- | --- | :---: |
| B1 | “Best quality” means clear speech without clipping, corruption, dropouts, or boundary gaps—not music-grade hi-fi. | Yes |
| B2 | Start with the current 16 kHz, 16-bit, two-channel PCM capture format. | Yes |
| B3 | We test an actual recording from the board before permanently accepting that format. | Yes |
| B4 | If one microphone channel contains no useful additional audio, we may use mono after testing. | Yes |
| B5 | The application capture task has strictly higher scheduler priority than application-controlled display, command, network-orchestration, and upload tasks. Capture-critical I²S, recorder, buffer, and task allocation completes before upload work begins; under concurrent load, there are no I²S read, recorder write, or capture-resource allocation failures, and terminal `local_gap_count` and `storage_overflow_count` are zero. | Yes |
| B6 | Wi‑Fi activity must not produce audible recording gaps. | Yes |
| B7 | Segment transitions must not discard, repeat, or reorder audio samples. | Yes |
| B8 | We do not add AGC, denoising, filtering, or other DSP unless the raw recording test shows it is necessary. | Yes |

### C. Compression

| ID | Condition | Decision |
| --- | --- | :---: |
| C1 | The first working proof uses uncompressed WAV/PCM. | Yes |
| C2 | Lossless compression is allowed later if it does not interrupt capture and the cloud can decode it. | Yes |
| C3 | Lossy compression is allowed only after listening tests and cloud-processing tests show no meaningful quality loss. | Yes |
| C4 | Compression must happen without delaying or dropping incoming microphone samples. | Yes |
| C5 | We will not add a codec merely to reduce storage before the uncompressed path works. | Yes |

### D. Segmentation

| ID | Condition | Decision |
| --- | --- | :---: |
| D1 | The default full-segment target is nominally 10.000 seconds. Rotation occurs after the first whole admitted capture buffer that reaches or exceeds the target; actual duration is at least 10.000 seconds and less than one capture-buffer duration beyond it, and metadata records the actual duration. | Yes |
| D2 | A segment may end in the middle of a word, provided no audio samples are lost and the cloud can join segments in order. | Yes |
| D3 | Segments contain no intentional overlap or duplicate audio. | Yes |
| D4 | Only finalized WAV files with complete metadata may be uploaded. Durability begins at finalization; an active or otherwise unfinished WAV is never upload-eligible. | Yes |
| D5 | Closing one segment and opening the next must not stop I²S microphone capture. | Yes |
| D6 | Pressing Stop finalizes and queues the final partial segment when it contains admitted PCM, even if shorter than 10 seconds; it contains only buffers admitted under the exact F8 Stop boundary. A zero-data placeholder is not a segment and is removed without entering finalized or pending counts. | Yes |
| D7 | We change to 20 or 30 seconds only if hardware testing proves 10 seconds causes capture gaps, excessive request overhead, or an uploader backlog on normal Wi‑Fi. | Yes |
| D8 | Segment duration remains fixed during a recording session rather than changing dynamically. | Yes |

### E. Wi‑Fi and uploading

For E8 and the normal-network acceptance checks, **normal Wi‑Fi** is a
deterministic condition: the configured fixed same-LAN receiver is continuously reachable,
no network impairment is intentionally induced, and the run starts with zero
pending segment artifacts or reservations.

| ID | Condition | Decision |
| --- | --- | :---: |
| E1 | The ESP32 uses STA/client mode to join an existing Wi‑Fi network. The Waveshare page’s worked example is SoftAP, but its event-driven model also covers STA operation. [Waveshare Wi‑Fi tutorial](https://docs.waveshare.com/ESP32-ESP-IDF-Tutorials/Wi-Fi) | Yes |
| E2 | The device connects automatically to one preconfigured network at boot. | Yes |
| E3 | Start is enabled only after Wi‑Fi has connected successfully. | Yes |
| E4 | Once recording begins, a brief Wi‑Fi interruption does not stop capture. Closed segments wait locally. | Yes |
| E5 | Uploading one closed segment occurs while the next segment records. | Yes |
| E6 | Use HTTP POST uploads, not live WebSocket streaming. | Yes |
| E7 | Uploads run sequentially in segment order, with one uploader worker. | Yes |
| E8 | On normal Wi‑Fi, every full nominal 10-second segment must receive its matching acknowledgment less than 10 seconds after the segment is finalized. | Yes |
| E9 | Failed uploads or acknowledgment attempts retry with a short delay; the original file remains untouched, the affected segment remains pending, and a visible nonterminal `Upload error` indicator remains until its matching acknowledgment arrives. | Yes |
| E10 | Local HTTP is acceptable during development; a public Internet endpoint must use HTTPS. | Yes |

At the current format, the device creates approximately **640 KB every 10 seconds**, so sustained upload throughput must remain above roughly **64 KB/s**, excluding protocol overhead.

### F. Storage and failures

| ID | Condition | Decision |
| --- | --- | :---: |
| F1 | Durability begins only when a segment is finalized. Each finalized segment remains on the device until the receiver returns its matching acknowledgment; deletion occurs only as acknowledgment-driven cleanup, and Complete waits for that cleanup to succeed. | Yes |
| F2 | Acknowledged local segments are deleted to free storage. | Yes |
| F3 | Pending finalized segments survive a reboot and resume uploading after reconnection. | Yes |
| F4 | An unfinished active WAV after sudden power loss is outside the recovery and durability contract. It is never uploaded as-is and may require explicit local cleanup before another session. | Yes |
| F5 | The device never silently overwrites or discards a finalized unuploaded segment. | Yes |
| F6 | If local storage fills, recording stops with a visible error rather than lowering quality or deleting audio. | Yes |
| F7 | The device must buffer at least 60 continuous seconds of Wi‑Fi outage while recording; this is a short-outage promise, not hours of offline recording. | Yes |
| F8 | Stop defines an exact PCM-admission boundary: a buffer already admitted to an in-progress recorder write may finish. Once Stop acquires the recorder/session lock, no later buffer is admitted; a buffer already read from I²S but not yet admitted, and every later buffer, is discarded. Low-level I²S may continue to drain outside the stopped session, but discarded PCM is never persisted or transmitted. Pending finalized uploads may continue afterward. | Yes |

### G. Device interface

| ID | Condition | Decision |
| --- | --- | :---: |
| G1 | The interface has only Start and Stop controls. | Yes |
| G2 | The existing Play button and device-local playback are removed from this proof. | Yes |
| G3 | The screen clearly shows Wi‑Fi state: Connecting, Connected, or Offline. | Yes |
| G4 | While active, the screen clearly shows Recording. | Yes |
| G5 | The screen shows uploaded and pending segment counts. A retryable upload or acknowledgment failure raises the E9 `Upload error` indicator without ending capture or changing Start/Complete gating. | Yes |
| G6 | After Stop, the screen shows `Stopped · uploading N` while any finalized segment awaits a matching acknowledgment. When the pending acknowledgment count is zero but cleanup artifacts or reservations remain, it shows `Stopped · finalizing`; it advances to G7 Complete only after cleanup succeeds. | Yes |
| G7 | It shows Complete only after every finalized segment has received its matching acknowledgment, acknowledgment-driven cleanup has succeeded, and no segment WAV, metadata sidecar, temporary sidecar, or upload/cleanup reservation remains. | Yes |
| G8 | During recording, the display may sleep after the current timeout. Recording and uploading continue uninterrupted. Double-tap wakes the display without starting, stopping, or changing the recording session. | Yes |
| G9 | Start is unavailable until the prior session reaches the G7 Complete state; after that, a second recording session can start. | Yes |

### H. Cloud receiver

| ID | Condition | Decision |
| --- | --- | :---: |
| H1 | The repository includes only a minimal receiver needed to prove device uploads. | Yes |
| H2 | Each Start creates a unique recording/run ID. | Yes |
| H3 | Segments are numbered from 1 and stored under their recording ID. | Yes |
| H4 | The receiver validates the WAV structure and checksum before acknowledging it. | Yes |
| H5 | Duplicate upload attempts must not create duplicate audio artifacts. | Yes |
| H6 | The receiver preserves enough metadata for later processing: format, index, run ID, duration, and checksum. | Yes |
| H7 | The receiver does not need to transcribe, analyze, or concatenate audio during this demo. | Yes |
| H8 | A cloud dashboard, accounts, database, Redis, and production infrastructure are not required. | Yes |
| H9 | The proof supports one device at a time; multi-device scaling is outside scope. | Yes |

#### Approved H4 complete-WAV-payload validation correction

The receiver audit found that Python's WAV reader reports the frame count from
the header without proving that all declared PCM bytes are present. A valid
WAV whose 44-byte header declared a 64,044-byte file and 64,000-byte PCM
payload was therefore still accepted after its request body was truncated to
32,022 bytes, provided its checksum header matched those truncated bytes. Such
an acceptance could return `SEGMENT_ACK` and authorize device cleanup even
though half of the declared audio was absent.

The approved H4 correction keeps the existing checksum, format, route, and
artifact design, but requires the receiver to read the complete declared PCM
payload before acknowledgment. Because the agreed device is the receiver's one
WAV producer, acceptance is bounded to its canonical 44-byte PCM layout: the
RIFF and data declarations must exactly match the request-body length, the
format-derived byte rate and block alignment must be internally consistent,
and the readable payload length must equal
`frame_count * channels * sample_width`. An unexpected end of file, short frame
read, trailing undeclared bytes, or inconsistent size/format declaration is
invalid WAV structure. The receiver returns HTTP 400 and creates no run
directory, WAV, per-segment summary, run summary, or acknowledgment for that
request. Tests must reproduce the previously accepted truncated-body case with
a checksum that matches the truncated bytes, prove structural-size rejection
without artifacts, and retain the valid-upload and idempotence behavior. This
is a bounded H4 correctness fix, not a new receiver, protocol, format, or
persistence path.

### I. Configuration, privacy, and security

| ID | Condition | Decision |
| --- | --- | :---: |
| I1 | Wi‑Fi credentials and the upload endpoint are configured locally through ESP-IDF settings. | Yes |
| I2 | On-device Wi‑Fi selection or provisioning is not required. | Yes |
| I3 | Credentials and tokens must remain ignored by Git and must not appear in logs. | Yes |
| I4 | A simple demo collection token is sufficient; user accounts and production authentication are outside scope. | Yes |
| I5 | Pressing Start is explicit consent to record; pressing Stop ends session recording completely at the exact PCM-admission boundary in F8. Any low-level I²S drain outside that session is discarded and is not recording. | Yes |
| I6 | “Recording” must be clearly visible whenever the display is awake. No new always-on indicator is required while the display sleeps. | Yes |
| I7 | Uploading raw audio to the selected receiver is allowed for this proof. | Yes |
| I8 | Cloud audio retention and deletion can be handled manually during the demo. | Yes |

#### Approved I3 configured-SSID log privacy correction

I3 applies to the complete captured firmware log, including application-owned
records and ESP-IDF component records. The configured station SSID remains
local ESP-IDF configuration and is still copied into the station configuration
passed to ESP-IDF, but its value must not appear in either source of log output.
The application station-start record may report startup without identifying the
network. Static inspection of the linked ESP-IDF Wi-Fi archives found
SSID-rendering records at every driver log severity, including error and
warning. The binary driver offers no selective format redaction, so before
`esp_wifi_init()` firmware disables the exact ESP-IDF `wifi` tag with
`ESP_LOG_NONE`. The firmware build must retain log version 1 plus dynamic
per-tag log-level control for this exact-tag rule.

This deliberately removes every diagnostic from the exact ESP-IDF `wifi` tag.
Application-owned `wifi_manager` connection, reconnect, and error records and
every other ESP-IDF tag remain at their configured levels. It does not change
the SSID, password, token, endpoint, station mode, connection, reconnect,
upload, UI, or network behavior. I3 remains physically unverified until
sanitized serial evidence covering boot, initial connection, disconnection,
reconnection, and a recording/upload session confirms that no configured SSID,
password, or token value appears.

### J. Hardware and power

| ID | Condition | Decision |
| --- | --- | :---: |
| J1 | The device may remain USB-powered during the demonstration. | Yes |
| J2 | Battery-life optimization is outside this proof. | Yes |
| J3 | Bluetooth headphones and speaker playback are outside this proof. | Yes |
| J4 | We test microphone capture, Wi‑Fi, and concurrent uploading on the physical board—not only with unit tests. | Yes |
| J5 | We do not optimize memory or power unless measurements show they prevent the core loop from working. | Yes |

#### Approved J5 Wi-Fi power-save experiment

The August 7 exact-current measurements show repeated E8/K6/K7-impacting
upload stalls while the station remains associated. On August 10, the operator
approved one controlled, sole-variable A/B between ESP-IDF's default
`WIFI_PS_MIN_MODEM` and explicit `WIFI_PS_NONE`. Both arms use USB power and
hold the board, access point, receiver, endpoint, placement, and target duration
fixed. This approval does not authorize an IP, SSID, access-point, router, or
host-network configuration change or a storage erase. `WIFI_PS_NONE` remains
experimental and is not adopted unless the physical comparison supports it.

#### August 10 experiment outcome — `WIFI_PS_NONE` not adopted

The matched USB-powered comparison did not meet that adoption condition. The
default `WIFI_PS_MIN_MODEM` arm passed E8 for `160/182` full segments and
peaked at four pending segments; the explicit `WIFI_PS_NONE` arm improved those
figures to `173/183` and three, but still failed E8 ten times and still failed
K6. Its worst finalize-to-ACK interval was `27.012 s`, including a synchronous
socket write lasting `22.294 s`, while the station remained associated and the
receiver remained available. Both arms preserved every ordered artifact and
ended with zero retry, local-gap, and storage-overflow counters.

One sequential arm per mode cannot establish that power save caused even the
partial tail improvement, and the candidate did not remove the original
unbounded slow-success behavior. The experiment is complete; explicit
`WIFI_PS_NONE` is rejected as the demo's Wi-Fi correction, and the firmware
returns to ESP-IDF's default power-save behavior. The partial result may inform
future diagnostics but is not accepted behavior or proof that E8/K6 pass.

#### Approved bounded transport no-progress retry correction

The same August 10 runs show why the existing retry never helps the observed
failure: a single synchronous HTTP body write can occupy the only uploader for
`22-32 s`, yet the request eventually returns `ESP_OK`. On August 10, the
operator approved the next E8/E9 step: reduce the ESP-IDF HTTP network-operation
timeout from 30 seconds to 5 seconds. This is a bound on one connect,
transport-poll, read, or write operation that makes no progress; it is not a
five-second deadline for the whole POST, because partial progress may allow a
request to continue longer.

The first detected transport no-progress timeout for a selected segment gets a
one-second retry delay when Wi-Fi still reports Connected. A repeated timeout,
a different failure, or an offline state keeps the existing five-second delay.
Every retry closes the failed client, revalidates and reloads the same durable
lowest-index WAV, preserves its run/index/checksum identity and metadata, and
cannot delete it without a matching acknowledgment. Retry/failure counters and
the identity-bound `Upload error` latch advance exactly as for existing
failures. This step does not adopt `WIFI_PS_NONE`, change network settings, add
a second uploader, or claim E8/K6 success before physical evidence.

#### August 10 bounded-retry fault outcome — recovery verified, latency not fixed

The exact candidate's controlled receiver-pause run
`esp32s3-dev-994774787` physically exercised the new connected-timeout path.
Segment 11's first attempt sent `147,456/643,116` bytes, returned
`ESP_ERR_TIMEOUT`, selected the `1,000 ms` retry policy, and retried the same
run/index about `1,004 ms` later. Segments 12 and 13 remained behind it. The
retry ACKed and cleaned segment 11 exactly once; all 20 ordered receiver WAVs
and checksums passed, audio/session duration differed by `54 ms`, capture gaps
and storage overflows remained zero, and the final partial reached pending zero
`14.289 s` after Stop.

This is recovery and retention evidence, not proof that the upload tail is
fixed. Public `esp_http_client_write()` calls still lasted `8.231-10.285 s`
because ESP-IDF may repeat partial transport writes inside one call. After the
receiver recovered, segment 15 still took `25.137 s` while 102 consecutive
host-to-receiver probes returned HTTP 200. The candidate therefore remains
provisional pending a clean 30-minute normal-Wi-Fi E8/K6 run, and it must not be
presented as a strict five-second write or whole-request deadline.

#### August 10 normal-Wi-Fi candidate outcome — E8/K6 correction rejected

The exact candidate then ran on ordinary, non-impaired Wi-Fi as
`esp32s3-dev-261994791`. The run began at Ready / Connected / Uploaded 0 /
Pending 0 and recorded for `791.926 s` before the operator stopped early after
the acceptance result was already irreversible. It produced 78 full
10.048-second segments and one nonempty 8.192-second final partial. Exact
indexes `1..79`, every WAV/header/metadata checksum, and the ordered PCM
concatenation passed; device and receiver durations differed by `10 ms`.

The retry protected the audio but did not bound the latency. Segment 57's
first attempt returned `ESP_ERR_TIMEOUT` after a `10.602 s` zero-byte public
socket-write call. The approved one-second connected-timeout policy retried
the same identity, but that successful retry itself contained a `10.435 s`
public write. Segment 57 therefore ACKed `27.526 s` after finalization. Exact
segments 57 through 65 exceeded E8, so only `69/78` full segments passed; the
backlog peaked at three pending segments and failed K6. The station did not
disconnect, capture/writer/finalization errors were absent, gap and overflow
counters remained zero, and all 795 in-run host probes returned HTTP 200.

The terminal behavior remained safe. Pending was zero before Stop, the final
partial ACKed `2.698 s` after the Stop boundary and cleaned once at `2.991 s`,
and every artifact reached the receiver in order. K7 therefore passed while
E8 and K6 failed. Receiver `proof_pass=true` describes artifact integrity only
and must not be cited as a clean-network or Wi-Fi-latency pass. Because the
candidate had already failed, stopping at 13 minutes was sufficient to reject
it but does not establish the planned 30-minute soak.

The five-second build remains the safe fallback for the Thursday
demonstration because it adds verified same-identity retention and recovery;
it is not accepted as the E8/K6 correction and must not be described as fixing
Wi-Fi. A two-second timeout would be a new, disposable experiment rather than
an accepted change: the current specification still requires five seconds,
and the successful 10.435-second retry shows that a smaller value may instead
cause a second timeout and the slower standard delay. Any such experiment
requires a new idea/spec/design decision before implementation. A strict
aggregate transport deadline requires substantially wider transport work and
is deferred beyond the presentation rather than rushed into this proof.

#### Approved zero-byte interrupted-active-WAV cleanup

During the attempted clean normal-Wi-Fi rerun, reopening the native USB serial
device reset the board while a recording was active. After reboot, four fully
finalized segments recovered and uploaded, but the next active filename remained
without either metadata form and blocked Start as `Stopped · finalizing`. A
read-only copy of the complete storage partition was taken before any cleanup.
ESP-IDF's wear-levelling-aware FAT parser found that the sole remaining artifact,
`segment_000005.wav`, was exactly zero bytes and had no canonical or temporary
sidecar. The four prior WAV and sidecar allocations account exactly for all
allocated storage, independently confirming that the fifth entry contains no
persisted PCM.

On August 10, the operator approved one narrow F4 recovery rule: when the
recovery scanner finds an exact segment WAV name with neither metadata form, it
may remove that WAV only if `stat()` succeeds and its size is exactly zero. A
zero-byte entry is an interrupted active placeholder, not a finalized segment,
and its removal does not count as acknowledgment-driven cleanup. Any nonzero
bare WAV, failed or ambiguous size check, metadata-bearing artifact, or other
ambiguous combination remains preserved and continues to block Start. This
decision does not relax F1, F3, or F5 and does not authorize formatting or
erasing the storage partition.

The exact implementation then passed the approved recovery case. An app-only
flash boot emitted one `interrupted_zero_data_placeholder_removed` recovery
event for index 5, made no HTTP attempt for it, and did not repeat the prior
structural warning. A second complete read-only storage snapshot parsed as an
empty filesystem. The pre-cleanup partition image remains preserved, so this
run establishes only correct cleanup of a proven zero-byte/no-sidecar active
placeholder; nonzero and otherwise ambiguous recovery cases remain preserved
by source behavior and are not physically established.

### K. Acceptance conditions

The K-series contains measurable end-to-end demo checks; it does not replace
the binding A-J conditions. Multi-hour and all-day endurance testing is not
required before accepting this proof. The proof is complete and implementation
stops only after every A-J condition is satisfied with its applicable evidence
and K1-K9 pass with the required physical-board evidence.

| ID | Condition | Decision |
| --- | --- | :---: |
| K1 | The primary proof records for at least two continuous minutes. | Yes |
| K2 | With nominal 10-second segments, let `T` be the terminal `finalized` value in the same-run `session_event=stopped` record and require `T >= 1`. Same-run finalized events and receiver artifacts plus `summary.json` must each contain exactly the indexes `1..T`, with no missing or duplicate index. | Yes |
| K3 | The absolute difference between the summed receiver WAV PCM duration and `session_duration_ms` is at most 1,000 ms. The device measures that monotonic duration from immediately after the first active WAV opens successfully through the Stop timestamp captured immediately after Stop acquires the recorder/session lock and before finalization begins. | Yes |
| K4 | Listening across every segment boundary reveals no obvious gap, corruption, or repeated audio. | Yes |
| K5 | Recording remains active while uploads occur. | Yes |
| K6 | During the normal-Wi‑Fi run, derive the same-run `pending_count` from timestamped finalize and matching-ACK events as `finalized_count - matching_acked_count`; it never exceeds 2 and reaches zero within 15 seconds after Stop. | Yes |
| K7 | On normal Wi-Fi, exercise final-partial timing by pressing Stop after at least one buffer has entered the new segment and before its full boundary. That nonempty final partial segment must receive its matching acknowledgment within 15 seconds after the Stop boundary. | Yes |
| K8 | A secondary run starts with zero pending segment artifacts or reservations. While recording and with the same-run `pending_count` at zero, disconnect Wi‑Fi for 60 continuous seconds and confirm recording continues. After reconnection, `pending_count` must reach zero within 60 seconds while capture continues. | Yes |
| K9 | Let the screen sleep during recording, wake it with a double-tap, and confirm it still shows Recording with the correct upload counts. | Yes |

At the initial format, K8 requires roughly **128 KB/s before protocol
overhead**, about twice the real-time PCM production rate: the uploader must
clear the 60-second backlog while another 60 seconds of audio is finalized.
This catch-up check is intentionally stronger than E8's normal-Wi‑Fi
close-to-acknowledgment requirement.

---

## Implementation invariants

1. Audio capture has priority over display, Wi-Fi, and uploading.
2. Closing a segment must not intentionally stop microphone capture.
3. An active/open or otherwise unfinished WAV file is never uploaded as-is;
   durability begins only when the segment is finalized.
4. A finalized segment is never deleted before a matching cloud acknowledgment,
   and Complete waits for successful acknowledgment-driven cleanup.
5. Unacknowledged finalized audio is never silently overwritten or discarded.
6. Segment indexes remain ordered and unique within one recording session.
7. Stop finalizes the current partial segment after any already-admitted write
   finishes; PCM not admitted before Stop acquires the recorder/session lock is
   discarded and never persisted or transmitted.
8. Display sleep and wake must not alter the recording session.
9. Every implementation change must map to an agreed decision ID.

## Working agreement

1. Only one implementation step is active at a time.
2. Each code change must cite the decision IDs it implements.
3. A scope change is written here and agreed before code changes.
4. We prefer simplifying or deleting an unused path over introducing another abstraction.
5. Software-complete work may be handed off as `Implemented / Unverified` after
   every check that was run passes and every unrun applicable gate is named;
   partial work remains `Partial / Unverified` as applicable. It may be called
   verified complete only after every applicable software and physical check
   passes.
6. Implementation stops only after every A-J condition is satisfied and K1-K9 pass with the required evidence.
