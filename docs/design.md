# ESP32 Device-to-Cloud Audio Demo Design

> **Status:** v1 · Partially implemented
> **Date:** 2026-08-05
> **Role:** This document describes how the agreed demo contract in
> [spec.md](spec.md) is or will be implemented. It does not redefine that
> contract. Proposed changes are agreed first in [idea.md](idea.md), promoted
> into the spec, and only then reflected here.

This design is intentionally small. It describes one board, one audio format,
one upload protocol, one uploader worker, and one filesystem-backed receiver.
It is not a production-cloud design.

## Status vocabulary

| Label | Meaning |
| --- | --- |
| **Required design** | Behavior required by the agreed spec, whether or not the current code provides it. |
| **Implemented** | Present in the current source and covered by compilation, static inspection, or receiver tests. |
| **Partial** | Supporting code exists, but the complete required behavior is missing. |
| **Unverified** | Correctness depends on running the physical board and has no recorded acceptance evidence yet. |

`Implemented / Unverified` is a permitted handoff status for software-complete
work when every gate that was run passes and every unrun applicable gate is
named. Partial work remains `Partial / Unverified` as applicable. Neither is a
`Verified` or `Complete` claim.

## 1. Demo guardrails and principles

1. Audio capture between Start and Stop is the highest-priority behavior.
2. Only a closed WAV segment may cross the network boundary.
3. Upload failures are isolated from capture while local storage remains.
4. An acknowledged segment may be deleted; an unacknowledged closed segment
   may not be silently deleted or overwritten.
5. The simplest path that proves the contract wins. There is no WebSocket
   transport, codec, playback path, database, Redis, account system,
   dashboard, distributed queue, or production platform.
6. Build and unit-test success are software evidence, not physical-demo
   acceptance.

The only supported device is the ESP32-S3-Touch-AMOLED-1.75C. The fixed first
proof format is 16 kHz, 16-bit, two-channel PCM in WAV containers, divided into
nominal 10-second segments. Any future format, codec, DSP, or duration change
must first satisfy the gates in the spec.

## 2. End-to-end architecture

```mermaid
flowchart LR
    U["User: Start / Stop"] --> UI["Device UI state"]
    MIC["Board microphone + I2S"] --> CAP["High-priority capture task"]
    UI --> CAP
    CAP --> RING["Fixed 4 MiB PSRAM PCM ring"]
    RING --> WRITER["Priority-5 segment writer"]
    WRITER --> ACTIVE["Active WAV on wear-levelled FATFS"]
    ACTIVE -->|"close header + metadata"| CLOSED["Durable closed segment"]
    CLOSED --> Q["Sequential uploader"]
    Q -->|"HTTP POST over Wi-Fi"| API["Minimal FastAPI receiver"]
    API --> VAL["Token, checksum, WAV, metadata validation"]
    VAL --> STORE["Run directory on local filesystem"]
    STORE -->|"matching SEGMENT_ACK"| Q
    Q -->|"after ACK: delete WAV, then metadata"| CLOSED
```

While the uploader handles segment *N*, the writer drains PSRAM into segment
*N + 1* and the capture task continues publishing complete I2S blocks. The
active file is never put on the upload queue. The receiver returns a normal
JSON acknowledgment only after it has accepted the complete WAV and written
its artifacts.

### Required topology

| Boundary | Choice |
| --- | --- |
| Device | One ESP32-S3-Touch-AMOLED-1.75C |
| Network | Device joins one preconfigured Wi-Fi network in STA/client mode |
| Transport | Sequential HTTP POST of closed WAV files |
| Demo endpoint | `http://<host>:8000/v1/device/audio-segments` on the same LAN; `<host>` is operator-selected local configuration |
| Receiver | One FastAPI process for one demo device |
| Persistence | One wear-levelled FATFS volume on device; ordinary files on receiver |

## 3. Device UI state machine

### Required design

```mermaid
stateDiagram-v2
    [*] --> Connecting
    Connecting --> Ready: Wi-Fi connected
    Connecting --> Connecting: retry
    Ready --> Recording: Start
    Recording --> Recording: close and upload segment
    Recording --> RecordingLocal: Wi-Fi lost
    RecordingLocal --> Recording: Wi-Fi restored
    Recording --> StoppedUploading: Stop
    RecordingLocal --> StoppedUploading: Stop
    StoppedUploading --> StoppedFinalizing: pending ACKs reach zero while cleanup remains
    StoppedUploading --> Complete: pending ACKs zero and no artifacts or reservations
    StoppedFinalizing --> StoppedFinalizing: cleanup retry
    StoppedFinalizing --> Complete: cleanup complete and no artifacts or reservations
    Complete --> Recording: Start next session
    Recording --> StorageError: storage exhausted
    RecordingLocal --> StorageError: storage exhausted
```

The user-facing text is limited to:

- `Connecting to Wi-Fi`, `Ready`, and Wi-Fi `Connected` or `Offline` status;
- `Recording` or `Recording · uploading segment N`;
- `Wi-Fi lost · recording locally` without ending capture;
- `Stopped · uploading N` while one or more matching ACKs remain;
- `Stopped · finalizing` after all matching ACKs arrive but artifacts or
  upload/cleanup reservations remain; and
- `Complete · N segments uploaded` only after every matching acknowledgment,
  successful local cleanup, and clearance of every segment artifact and
  upload/cleanup reservation.

`Upload error` is an orthogonal, nonterminal indicator layered on the current
lifecycle state after a retryable upload or acknowledgment failure. It remains
visible for the affected segment until that segment receives its matching ACK;
it does not itself enter or leave Recording, stopped, or Complete states.

`RecordingLocal` is entered only after Wi-Fi connectivity is lost. An upload
delay while Wi-Fi remains connected leaves the lifecycle in `Recording` and is
represented by the current upload/pending counts; a retryable upload or
acknowledgment failure additionally raises the orthogonal `Upload error`
indicator under E9.

Start is enabled only when Wi-Fi is connected and no previous session has
pending artifacts or reservations. A zero pending count is only an upload
backlog observation; it is not Complete until the distinct cleanup event and
artifact/reservation checks pass. Stop is enabled only during capture. Display
sleep is a presentation-only transition: it must not change capture, upload,
session, or button state. During recording, a double-tap wakes the display
without issuing Start or Stop.

### Current implementation

**Implemented / Unverified.** The LVGL interface has only Start and Stop and
retains the 10-second display sleep plus double-tap wake behavior. An
independent Wi-Fi label shows `Connecting`, `Connected`, or `Offline`; the
existing 200 ms LVGL timer pulls the synchronized Wi-Fi status and one
recorder-owned lifecycle snapshot. Network, writer, uploader, and cleanup
contexts update synchronized non-LVGL facts only. The timer and button
callbacks perform no FATFS scan, filesystem finalization, Wi-Fi wait, or HTTP
work. Before recorder runtime initialization completes, snapshot reads return
an all-zero disabled state without touching recorder synchronization. The
runtime-ready flag is published under the initialization spinlock only after
the mutexes and writer task succeed, and those objects remain stable once it is
true.

The app state now distinguishes initial `Ready`, record-starting, `Recording`,
record-stopping, and stopped lifecycle state. Start is visually available only
when the recorder is initialized, Wi-Fi has an IP, recording is inactive, the
cached namespace state is known clear, and the lifecycle is either the initial
pre-session state or the prior session's cleanup-gated Complete state. Both the
click callback and priority-4 command task re-check those facts, and the
recorder's existing authoritative artifact/reservation scan and active-file
open remain the final defense. Stop is sent through the existing command queue,
so its writer drain and finalization run in `app_cmd`, not LVGL. The capture
task continues admitting PCM while that command is pending; the recorder mutex
inside Stop remains the exact F8 admission boundary.

The snapshot reports current-session finalized, matching-ACKed, and pending
counts; the exact current-session segment targeted by the sequential uploader;
stopped state; cached namespace/cleanup truth; and an identity-bound
upload-error latch. The screen shows `Stopped · uploading N` while matching
ACKs remain, `Stopped · finalizing` at zero pending while any
artifact/reservation remains, and `Complete · N segments uploaded` only after
the stopped-session and namespace gates both pass. Session-level Complete
permits a later Start when Wi-Fi is connected, but it is not the A2 overall
demo-completion claim.

The three user-facing numbers intentionally have different meanings:
`Recording · uploading segment N` uses the finalized current-session segment
index presently targeted by the sequential uploader, never the active WAV
index; `Stopped · uploading N` uses the count still awaiting matching ACK; and
`Complete · N segments uploaded` uses the equal matching-ACK/finalized total.
The uploader publishes that exact run/index only after its authoritative
reservation succeeds, retains it through retry delay, and clears it on that
segment's matching ACK before cleanup or when reservation validation abandons
the target. The separate count line always displays current-session `Uploaded`
matching ACKs and `Pending = finalized - matching ACKed`; pending excludes
cleanup-only work.

Recovery ACKs from an older run do not alter the displayed current-session
counts. Before any new session, a recovered or ambiguous namespace is shown
conservatively as `Stopped · finalizing` with current-session counts at zero;
Start remains disabled until the existing recovery owner makes the
authoritative namespace clear. This avoids inventing a global backlog count or
claiming initial Ready/Complete for artifacts whose run is not the current UI
session.

Once the selected/reserved segment's Wi-Fi wait succeeds, any retryable WAV
snapshot load/hash, HTTP-client initialization/open/write/status/read, or ACK
validation failure latches `Upload error` to its exact run ID and segment
index. A pure disconnected Wi-Fi wait does not raise it. Reconnect, retry
start, Stop, refresh, sleep/wake, and unrelated ACKs do not clear it; the same
run/index matching ACK clears it before cleanup, so cleanup failure remains
`Stopped · finalizing` without being represented as another POST.

The 200 ms renderer now reads each periodically refreshed label's current text
and mutates `wifi_label`, `segment_count_label`, `upload_error_label`, or
`status_label` only when its intended text differs. Event-driven status updates
use the same comparison. This introduces no second UI cache and preserves the
single synchronized recorder snapshot, exact upload-error identity, lifecycle
counts, button gates, display sleep, and double-tap wake. The label guard
remains **Implemented / Unverified** as a throughput remediation. It was loaded
in both `esp32s3-dev-498737775` and the later socket-diagnostic run
`esp32s3-dev-489208792`; neither run established an E8 or B5 correction.
Redundant LVGL invalidation is therefore not the current leading explanation,
although any smaller LVGL contribution remains unresolved. The later run did
physically populate the per-write aggregate fields; their bounded conclusions
and distribution limits are adjudicated in Section 5.

The lifecycle source paths compile. The pre-label run
`esp32s3-dev-430086770` ended automatically on storage exhaustion. The
post-label rerun `esp32s3-dev-498737775` exercised post-flash Connecting/Ready,
Recording, stopped-uploading with `Upload error`, and cleanup-gated Complete,
but its operator Stop was materially late under that run's explicit safety
instruction and no ACK preceded Stop. The requested primary lifecycle failed;
targeted E9/G5 persistence, G6 finalizing, G9 second-session, and K9 wake/count
transitions remain unverified.

## 4. Audio capture and segment lifecycle

### Required lifecycle

1. Start creates a unique run ID, resets the run's segment index to 1, and
   opens a WAV with a placeholder 44-byte header. Before Start is made
   available, firmware startup must have allocated the fixed PSRAM ring and
   created its writer; failure leaves the device in a visible startup error
   with no internal-RAM fallback.
2. The I2S task continuously drains the microphone. During the session, a
   buffer becomes admitted only when its recorder write acquires the
   recorder/session lock, finds admission open and a free ring slot, and
   publishes one complete 4,096-byte block. Outside the session, drained PCM is
   discarded.
3. The priority-5 writer consumes published ring slots in FIFO order. It
   selects only contiguous same-segment spans of at most 8 slots/32,768 bytes,
   performs the FATFS capacity check and one direct append without the
   recorder/session lock, then advances the tail only after the complete batch
   and any required rotation succeed.
4. At the fixed segment boundary, the writer rewrites the WAV header, flushes
   and closes the file, persists its upload metadata, makes it eligible for
   upload, and opens the next placeholder. Capture continues to publish while
   those operations run. Word boundaries do not affect segmentation.
5. Stop takes the same recorder/session lock. A buffer whose recorder write
   acquired it first may finish its PSRAM publication. Once Stop acquires the
   lock, no later buffer is admitted. Stop closes admission and captures its
   monotonic timestamp under that lock, then releases it, wakes the writer, and
   waits. The writer drains every successfully published block in FIFO order,
   finalizes a nonempty partial or removes the zero-data placeholder, and
   returns the latched result. A buffer already read from I2S but not admitted,
   and all later buffers, is discarded and is never persisted or transmitted.
   The I2S task may continue draining in this discard-only mode while uploads
   finish.

### Current implementation

The capture task reads 1,024 stereo PCM frames per I2S call at priority 7,
including while no recording session is active. Its acquisition of the
recorder/session mutex inside the recorder write is the exact PCM-admission
boundary; a Stop that acquires that mutex first makes the later write reject
the buffer without persistence. Its admitted work is limited to bounded
validation, that short mutex, one 4,096-byte copy into a fixed PSRAM slot,
head/count updates, and a direct task notification. It performs no capacity
query, allocation, filesystem operation, rotation, or per-buffer log.

The PSRAM ring is one contiguous 4,194,304-byte allocation with 1,024 fixed
slots, or 65.536 seconds at the current format. It is allocated with explicit
external-RAM capabilities and never falls back to internal RAM. A single
priority-5 writer selects a contiguous tail batch while every selected slot
remains counted, releases the recorder/session mutex for capacity checks and
all file/metadata I/O, and advances the tail and count only after the complete
batch and any required rotation/open succeed. A batch is bounded by 8 slots,
the ring wrap, and the current segment remainder. While admission is open, the
writer waits for that bounded batch or segment remainder; after Stop or another
admission closure it drains any smaller published span immediately. The
priority-7 capture task remains above the priority-6 display worker and every
other application-controlled task.

The capacity query covers the complete selected batch and retains the existing
64 KiB free-space reserve. If that batch does not fit but one 4,096-byte slot
still satisfies the same reserve test, the writer appends that one slot instead
of rejecting PCM that the previous single-slot path could accept. A failed
capacity query never enters that fallback and instead follows the existing
fail-closed storage-error path. The selected full span or one-slot fallback is
counted in the segment timing even when its final capacity result rejects it.
The writer issues one `fwrite` directly from the selected contiguous PSRAM span
and uses no staging buffer or additional PCM copy.

The writer rotates after accumulated PCM reaches the configured threshold of
`CONFIG_AUDIO_SEGMENT_SECONDS * 64,000` bytes. Each admitted buffer is 1,024
stereo PCM frames, or 4,096 bytes and 64 ms. At the required 10.000-second
target, 156 buffers contain 638,976 bytes and 9.984 seconds, so rotation occurs
after buffer 157 at 643,072 PCM bytes and 10.048 seconds. The overshoot is less
than one buffer; no admitted buffer is intentionally split, repeated, or
discarded. Metadata preserves the actual byte-derived duration, while
`segment_start_ms` remains the nominal index-derived offset. The next segment
index is opened after the previous header and metadata are finalized. A writer
batch never crosses that 157-slot boundary.

The current local artifacts are:

```text
<FATFS mount>/segment_000001.wav
<FATFS mount>/segment_000001.meta.json
<FATFS mount>/segment_000001.meta.json.tmp  # only during an interrupted metadata commit
```

The active WAV is outside the durability promise and never upload-eligible.
Only after closing and syncing the WAV and successfully committing its complete
canonical metadata does the segment enter the durable closed set. The recorder
writes new metadata to the temporary path, flushes and syncs it, parses it
back, validates it against the
finalized WAV, and promotes it only when the canonical sidecar does not exist.
If Stop finds that no PCM buffer was admitted, the zero-data placeholder is
removed; it is not a finalized segment and does not increment finalized or
pending evidence counts.
Canonical metadata is a write-once snapshot: retry counters advance only in
RAM and the HTTP headers, so retries never truncate, delete, or replace the
sidecar. The metadata records run ID, index, nominal start time, byte count,
duration, gap/overflow counters, and its initial retry count.

A short-held storage mutex protects active-path and upload-path reservations.
No capacity check, PCM append, WAV/metadata sync or validation, file
open/close, hashing, Wi-Fi wait, or HTTP call runs while the recorder/session
mutex is held. The storage mutex is not held during PCM writes, WAV/metadata
syncing and validation, hashing, Wi-Fi waits, or HTTP. Start rejects with
`ESP_ERR_INVALID_STATE` while any segment WAV, canonical or temporary sidecar,
or upload reservation remains. Segment filenames are index-only and the index
resets for each accepted Start, but this gate prevents reuse while an earlier
session still owns the namespace.

For physical timing and queue evidence, current-run lifecycle records begin
with these stable fields:

```text
segment_event=finalized event_monotonic_ms=<n> run_id=<id> segment_index=<n> finalized_count=<n> acked_count=<n> pending_count=<n> duration_ms=<n> data_bytes=<n>
segment_event=acked event_monotonic_ms=<n> run_id=<id> segment_index=<n> finalized_count=<n> acked_count=<n> pending_count=<n> cleanup_complete=false
segment_event=segment_cleanup_complete event_monotonic_ms=<n> run_id=<id> segment_index=<n>
session_event=stop_boundary event_monotonic_ms=<n> run_id=<id> session_duration_ms=<n>
session_event=stopped stop_monotonic_ms=<n> run_id=<id> session_duration_ms=<n> ...
```

The explicit monotonic fields, captured from the same device clock, are the
normative event times; ESP-IDF log prefixes provide a corroborating trace. The
Stop-boundary timestamp is captured after Stop acquires the recorder/session
lock and before finalization; its record is emitted immediately after that
short lock is released and before the explicit writer wake. Structured counts
are emitted only for finalized and matching-ACK events from the current run,
with
`pending_count = finalized_count - acked_count`; recovery ACKs from an older
run do not mutate those counters. The cleanup record is emitted only after the
WAV and sidecars are gone and the upload reservation is released. Consequently
an ACK may make `pending_count` zero while `cleanup_complete=false`; that is not
a Complete transition. `session_duration_ms` measures from immediately after
the first WAV opens successfully through the instant Stop acquires the
recorder/session lock, before final-partial finalization.

The writer also emits one bounded aggregate diagnostic record after each
nonempty segment is finalized, or after a writer failure ends that segment:

```text
diagnostic_event=writer_segment_timing event_monotonic_ms=<n> run_id=<id> segment_index=<n> slot_count=<n> ring_high_water_slots=<n> storage_can_accept_total_us=<n> storage_can_accept_max_us=<n> fwrite_total_us=<n> fwrite_max_us=<n> header_us=<n> flush_us=<n> fsync_us=<n> close_us=<n> metadata_us=<n> next_segment_open_us=<n> result=<esp_err> next_open_result=<esp_err|not_run>
```

On a short `fwrite`, the writer also emits one failure-only record:

```text
Segment fwrite failed requested_bytes=<n> returned_bytes=<n> ferror=<n> errno=<saved errno>
```

It clears `errno` immediately before the append and saves both `errno` and
`ferror` immediately afterward. Successful batches add no per-batch log. A
short write remains terminal: the writer does not retry a remainder, release
the selected slots, rotate, finalize, or enqueue the unfinished WAV.

After each batch's I/O, the writer samples the ring high-water value while it
owns the recorder/session lock and immediately before a successful tail/count
decrement; across rotation the sample remains attributed to the completed
segment. The same post-I/O sample occurs before terminal error handling when
the batch is not released. `slot_count` still counts PCM slots, not append
calls. No counter or logging was added to the capture path. The capacity-query
and append metrics are only cumulative and maximum monotonic durations for the
segment, not per-batch records. The remaining fields time the segment's
existing finalization stages and, for a full rotation, the existing next-file
open.

The lifecycle is **implemented in source**, including the exact Stop boundary,
FIFO PSRAM publication/drain topology, final-partial closure, and evidence
records. Corrected physical run `esp32s3-dev-130129668` now supports its
whole-buffer cadence, end-to-end duration agreement, final-partial closure,
and run-scoped capture/writer health under concurrent normal-Wi-Fi uploads.
Exact lossless concatenation and operator listening across all 23 boundaries
passed K4 with no findings for B1, B3, B4, B6, or B7. Exact sample-level F8
evidence, filesystem/power-loss durability, and B5's combined loaded
live-task/K4 procedure remain open; this run is not a broader lifecycle- or
demo-complete claim.

## 5. Wi-Fi and sequential uploader

### Required design

- ESP-IDF initializes one STA/client interface and automatically joins the
  configured network.
- Recording has priority over networking. A transient disconnect leaves closed
  segments on the wear-levelled FATFS volume and does not end the session.
- One worker uploads one segment at a time. After every queue wake or timeout,
  it scans durable storage and selects the lowest pending segment index; the
  queue is only a wake hint and never authorizes a later identity to overtake
  that filesystem candidate. Normal Wi-Fi is the
  deterministic condition in which the configured fixed same-LAN receiver is
  continuously reachable, no impairment is intentionally induced, and the run
  begins with zero pending segment WAVs, sidecars, temporary sidecars, or
  upload/cleanup reservations. Under that condition, each full segment must
  receive its matching ACK less than 10 seconds after finalization.
- A failed request keeps the original WAV and metadata, waits briefly, and
  retries. The active segment is never considered by the worker.
- After reboot, the worker resumes closed segments described by durable
  metadata.

### Current implementation

`wifi_manager` uses `WIFI_MODE_STA` and ESP-IDF Wi-Fi/IP events. Its
synchronized UI status begins `Connecting`, becomes `Connected` only on
`IP_EVENT_STA_GOT_IP`, and becomes `Offline` after incomplete configuration,
startup/connect failure, or disconnection. Disconnects schedule reconnect
attempts with exponential delays from 1 to 30 seconds, while the public status
remains Offline until another IP event. The application still starts networking
in the existing deferred priority-3 task, but initial Ready presentation and
Start remain gated until Connected. Connectivity loss changes presentation and
Start availability without changing recorder admission or stopping capture.
Publication order is conservative for Start gating: GOT_IP sets the
authoritative connected event bit before exposing `Connected`, while disconnect
exposes `Offline` before clearing that bit. The UI-facing state therefore never
claims Connected before IP acquisition and fails Start closed as disconnect is
published.

The uploader is one priority-3 task with an eight-entry in-memory queue used
only as a wake hint. It waits up to 15 seconds for Wi-Fi, uses a 30-second HTTP
timeout, and waits 5 seconds after a failed attempt. After either a queue
receive or a one-second timeout, the worker scans the union of WAV, canonical
metadata, and temporary-metadata names and selects the lowest pending index.
Queue overflow is nonfatal because the durable filesystem scan remains
authoritative; a later queued identity never bypasses an earlier durable one.

Before hashing or transport, the filesystem-selected candidate path reserves
the WAV name, rejects an active-path conflict, requires parseable canonical
metadata, and verifies a finalized PCM header, block-aligned data length, and
exact `44 + data_bytes` file size. A valid temporary sidecar is promoted only
when canonical metadata is absent and the WAV passes the same validation.
Invalid or ambiguous combinations are retained and reported rather than
deleted. The scan continues to select that lowest problematic index, blocking
higher indexes as well as a new Start until the problem is resolved.

The uploader now also publishes only bounded lifecycle facts under the
recorder mutex. Current-run finalized and matching-ACK counts retain their
existing semantics, so `pending = finalized - matching ACKed` and excludes
cleanup-only work. After reservation succeeds, the current-run uploader target
identity remains published across retries and is never inferred from or set to
the active WAV. Once the Wi-Fi wait succeeds, any retryable SHA, file,
HTTP-client, request/response, or ACK-validation failure latches that exact
run/index for the UI; a Wi-Fi wait that expires while disconnected does not.
Matching-ACK handling clears only that same error and uploader-target identity,
then cleanup retains the existing reservation until WAV/sidecar removal and an
authoritative namespace inspection succeed. The namespace result is cached for
the UI; no display context scans storage. Authoritative namespace scans and
cleanup mutation are serialized under the storage mutex through their short
recorder-cache publication, so an older Stop scan cannot overwrite a newer
final-cleanup result.

Each selected uploader attempt now emits one bounded aggregate diagnostic
record:

```text
diagnostic_event=uploader_attempt_timing event_monotonic_ms=<n> run_id=<id> segment_index=<n> retry_number=<n> filesystem_scan_performed=<true|false> filesystem_scan_us=<n> reservation_validation_us=<n> sha256_us=<n> http_open_header_us=<n> wav_fread_total_us=<n> socket_write_total_us=<n> response_ack_read_us=<n> ack_cleanup_total_us=<n> ack_cleanup_attempts=<n> uploader_task_min_free_stack_bytes=<n> total_attempt_us=<n> result=<esp_err> socket_write_call_count=<n> socket_write_completed_bytes=<n> socket_write_max_us=<n> socket_write_over_1s_count=<n> socket_write_failed_call_ordinal=<n> socket_write_last_return=<signed n> socket_write_errno=<signed n>
```

The first attempt selected after a filesystem scan reports that scan; a retry
reports `filesystem_scan_performed=false` and zero scan time because the
existing worker retries its reserved identity without rescanning.
`retry_number` is zero for the first attempt at that selected segment and
increments after each failed uploader attempt. Snapshot-load WAV reads and
socket writes are cumulative monotonic durations only, with no per-chunk
records. `sha256_us` includes the single full-WAV load, hash updates, and copy
into the PSRAM snapshot. `wav_fread_total_us` retains its established meaning
as request-body FATFS reread time and is therefore zero with the snapshot
design. The HTTP field covers client open and header setup, the response field
covers response headers and matching-ACK validation, and acknowledgment cleanup
includes all cleanup calls made without another POST. Total attempt time also
captures time in unchanged stages such as the Wi-Fi wait and resource cleanup.
These records do not change task priorities, Wi-Fi policy, HTTP buffers,
chunks, timeouts or connection behavior, segment/PCM settings, uploader
count/order, retry behavior, durability, acknowledgment cleanup, or
storage-capacity semantics.
`uploader_task_min_free_stack_bytes` is ESP-IDF's byte-valued task-lifetime
minimum free stack, sampled after selection/reservation, SHA, HTTP open, body
send, ACK parsing, and cleanup or failure release as those stages are reached.
Every attempt, including a pre-POST failure, reports the minimum from its
reached boundaries; there is no per-chunk stack log.

The appended socket-write fields are a **measurement-only E8 diagnostic**.
`socket_write_call_count` counts every existing
`esp_http_client_write()` invocation, while
`socket_write_completed_bytes` advances only after the existing exact-write
success check. `socket_write_max_us` is the per-attempt maximum single-call
duration, and `socket_write_over_1s_count` counts calls strictly longer than
the fixed, reporting-only `1,000,000 us` threshold. These aggregates can prove
that no call exceeded the threshold and can bound the minimum number of calls
that contributed to an attempt's total; they cannot establish uniform or broad
delay distribution across all calls. A zero
`socket_write_failed_call_ordinal` means no write caused the attempt's existing
negative-or-short failure branch; otherwise it is that one-based call number.
`socket_write_last_return` preserves the signed result from the last attempted
call, and `socket_write_errno` captures `errno` immediately after a negative
return and is zero for a nonnegative return. The aggregates reuse the one
elapsed-time sample already taken around each call and add no allocation,
task, queue, cache, persistent state, or per-write log. They do not control a
branch, write size, timeout, retry, connection, ordering, cleanup, UI, or
lifecycle decision. The fields are implemented and were physically populated
for all eight successful retry-zero attempts in `esp32s3-dev-489208792`.
Because no attempt exercised a negative return, negative-return `errno`
preservation is **Not Exercised**. The diagnostic run does not verify the new
snapshot correction; that implementation still requires a fresh exact-HEAD
build and separately authorized physical run with matching provenance.

### E8 strong-RF diagnostic baseline

The 2026-07-31 controlled run `esp32s3-dev-112042554` used the reviewed
pre-instrumentation firmware unchanged and observed `-65 dBm` RSSI. It began
with an empty SPIFFS segment namespace and produced ten full segments plus one
final partial. All ten full segments exceeded the E8 latency threshold:
finalize-to-matching-ACK latency ranged from `91.547 s` to `188.144 s`, with a
`144.717 s` mean.
Consecutive full-segment finalizations ranged from `23.604 s` to `26.557 s`,
with a `24.525 s` mean, rather than remaining near `10.048 s`. Pending count
reached 9, segment 8 required one HTTP retry, and all 11 segments eventually
received matching ACK and cleanup events with zero reported local gaps or
storage overflows. No Wi-Fi disconnect event appeared.

The receiver process remained alive and listening, but one concurrent LAN
probe failed immediately during the segment-8 timeout; later loopback and LAN
probes returned HTTP 200 in under `0.003 s`. Continuous receiver reachability
is therefore not independently proven for every instant, so this trial does
not isolate the cause to firmware, Wi-Fi, or receiver behavior. The observed
run exceeded the latency threshold and did not maintain regular writer
finalization, but the missing continuous-reachability precondition prevents it
from conclusively adjudicating E8. E8 remains **Partial / Unverified**.

The subsequent authoritative pre-batching run `esp32s3-dev-49267550` held
`−65 dBm` RSSI and passed all 908 of 908 reachability probes. All seven full
segments exceeded E8, and their average finalization interval was `24.468 s`.
`fwrite` consumed 92.37% of measured writer time. All eight artifacts,
including the final partial, received matching acknowledgments and completed
cleanup with zero device-reported gaps, storage overflows, or upload retries.
With continuous receiver reachability proven, that pre-batching firmware
conclusively failed E8.

The superseded 16-slot batching run `esp32s3-dev-23043921` held `−62 dBm`
RSSI and passed all 1,762 of 1,762 reachability probes. Its first
16-slot/65,536-byte append took `1.082373 s` and returned `ESP_FAIL`; the
session stopped after `2.087 s` with `finalized=0`, `uploaded=0`,
`local_gap_count=1`, and `storage_overflow_count=0`. The unfinished WAV was
not uploaded. The failure occurred before E8 could produce a
finalize-to-matching-ACK sample, so K5, K6, and K7 were not established; their
timing thresholds were not measured by this run.

The saved preflight SPIFFS image proved deleted-page GC exhaustion: it
contained 26,814 deleted pages, zero allocated pages, 66 free lookup entries,
and only four wholly free blocks. `esp_spiffs_info()` reported `used=0`
because it counted allocated rather than deleted pages. The SPIFFS free-page
formula yielded 36 initially usable pages. A 65,536-byte append plus one
251-byte SPIFFS data page required 263 pages, while
`CONFIG_SPIFFS_GC_MAX_RUNS=10` could reclaim at most another 150, for about
186 total. The 16-slot batching implementation therefore failed physical
verification.

The authoritative eight-slot SPIFFS run `esp32s3-dev-194311676` recorded for
`184.566 s` at `−76 dBm` RSSI while all 6,647 of 6,647 receiver-reachability
probes passed. It produced 18 full segments and one nonempty final partial,
with zero device-reported gaps, storage overflows, or upload retries and zero
receiver checksum corruption, missing indexes, or duplicates. The objective
K1-K3 measurements passed, K5 passed because matching acknowledgments arrived
while Recording remained active, and K4 was not established because the
ordered boundaries were not listened to.

Eight-slot batching completed that sustained run without a writer failure, but
the superseded SPIFFS implementation still failed its normal-Wi-Fi timing
requirements. Thirteen of 18 full segments exceeded E8, with a maximum
finalize-to-matching-ACK latency of `193.471 s`. Early full-segment cadence was
approximately `10.042 s`, then pressure-phase cadence degraded to approximately
`22.750 s`; ring high-water reached 732 of 1,024 slots. K6 failed with a peak
pending count of 10 and pending zero only `157.068 s` after Stop. K7 failed
because the final partial ACK arrived `157.068 s` after Stop and cleanup
completed `157.918 s` after Stop. The final read-only SPIFFS image contained
26,811 deleted entries, 69 free entries, and four wholly free blocks.

The first physical FATFS run `esp32s3-dev-225302680` began on a freshly
provisioned empty volume reporting total/free
`7,237,632 / 7,237,632` bytes. Start was admitted and segment 1 finalized
correctly after `10.048 s` with `643,072` PCM data bytes. About `414 ms` after
that finalization, or `10.978 s` after Start, the priority-3 `seg_upload` task
overflowed its fixed 8,192-byte stack before any request reached the receiver.
All 4,071 of 4,071 authoritative reachability probes passed. The panic reboot
then mounted the same FATFS volume as total/free `7,237,632 / 0`. Finalized
segment 1 remained discoverable, but its full-file SHA failed on each of 31
retries and none reached HTTP; segment 2 remained unfinished.

ELF/DWARF inspection proves an uploader stack deficit: the compiled
`upload_task` and `upload_segment_file` fixed frames nested to 6,464 bytes
before deeper FATFS, hashing, HTTP, logging, and RTOS calls. Corruption of the
primary FAT after the panic is a high-confidence inference from the impossible
zero-free-cluster result and bounded pre-crash allocation. Whether the panic
interrupted a primary-FAT erase/write or prior stack memory corruption damaged
filesystem state is not proven without a post-crash partition image. The run
failed E8 and K5; K6 and K7 were not established because there was no Stop
boundary or matching ACK. It also did not establish F1/F3/F5 reboot
durability: segment 1 was retained by name but was not fully readable after
reboot.

The checkpoint's direct stack correction reused one 2,048-byte automatic
uploader scratch buffer sequentially for SHA reads, unchanged 2,048-byte HTTP
body chunks, and the ACK body. That correction removed the separate SHA and
ACK/body stack lifetimes without changing the uploader's fixed 8,192-byte
stack, priority, protocol, ordering, retries, reservations, or cleanup. In the
rebuilt optimized ELF, `upload_segment_file` is fully inlined into
`upload_task`; the enclosing fixed frame is 3,808 bytes, a 2,656-byte reduction
from the failed build's 6,464-byte nested footprint.
The physical run below exercised SHA, POST, matching ACK, and cleanup and
reported a minimum `uploader_task_min_free_stack_bytes` of `2,264`, passing the
2,048-byte stack gate. It verified the stack correction but also isolated the
next E8 failure to uploader throughput.

The subsequent authoritative FATFS/uploader-stack run
`esp32s3-dev-1831098661`, preserved under ignored evidence root
`device-audio-segments/evidence/fatfs-e8-stackfix-20260803T034539Z`, recorded
for `202.272 s`. The preceding association record reported `-67 dBm` RSSI, and
no disconnect followed through final cleanup. The flashed ESP-IDF 6.0.2 image
self-reported app version `a3a2ed8-dirty` and ELF SHA-256 prefix `aebb50bf2`;
that dirty source state was subsequently checkpointed as `1aaac9d`. FATFS
mounted with `7,237,632 / 7,237,632` total/free bytes. All 2,023 reachability
probe rows from Start through Stop returned HTTP 200, as did all 2,260 rows from
Start through final cleanup; the latter rows span 2,259 consecutive probe
intervals. The run
produced 20 full segments plus one `1.280 s` final partial. Receiver evidence
contains all 21 indexes exactly once and in order, with valid checksums and
`202.240 s` of audio. Every local artifact was acknowledgment-cleaned. Device
and receiver evidence between Start and final cleanup report zero gaps, storage
overflows, upload retries, terminal failures, panics, reboots, missing indexes,
duplicates, or checksum mismatches. Twenty-one recurring HTTP-header-buffer
messages were nonfatal: every uploader attempt completed with `ESP_OK`. The
`32 ms` duration difference and exact index set pass the objective K1-K3
checks; K4 listening and K9 display evidence were not recorded.

The average interval between consecutive full-segment finalizations was
`10.0766 s`, establishing that the FATFS writer kept pace with capture. K5
passed because 14 matching ACKs preceded Stop and the operator observed the UI
remain Recording. E8 conclusively failed: none of the 20 full segments received
its matching ACK in less than 10 seconds after finalization. Full-segment
finalize-to-ACK latency had a `14.946 s` minimum, `29.651 s` mean, and `57.907 s`
maximum. Pending count peaked at 7 and returned to zero `23.429 s` after Stop,
so K6 failed. The final partial also received its ACK `23.429 s` after Stop and
completed cleanup `23.738 s` after Stop, so K7 failed.

For the 20 full segments, the mean uploader attempt was:

| Existing stage | Mean time |
| --- | ---: |
| Filesystem scan | `0.677 s` |
| Reservation validation | `0.176 s` |
| Full-file SHA-256 pass | `0.828 s` |
| HTTP open and headers | `0.207 s` |
| FATFS WAV reads for the request body | `3.987 s` |
| Socket writes | `4.048 s` |
| Matching-ACK read and validation | `0.097 s` |
| ACK-driven local cleanup | `0.546 s` |
| **Total attempt** | **`10.726 s`** |

The maximum full-segment attempt took `21.695 s`. FATFS request-body reads and
socket writes consumed `8.035 s` of the average attempt, so the next correction
must narrowly reduce uploader file-I/O and transport call overhead. The writer,
capture continuity, FATFS mount, and uploader stack are not the measured
bottleneck in this run.

The historical narrow 16 KiB-buffer correction replaced the 2,048-byte
automatic scratch buffer with one task-lifetime 16,384-byte internal-DRAM
allocation made before `seg_upload` starts. A 643,116-byte full WAV, including
its 44-byte header, then required 40 application-level `fread()` calls in each
of the SHA and request-body passes and 40 top-level
`esp_http_client_write()` calls, instead of 315 of each with the 2,048-byte
buffer. The same internal allocation remained bounded to a 2,048-byte ACK and
was explicitly NUL-terminated after receipt. In that optimized ESP-IDF 6.0.2
ELF, `upload_segment_file` remained inlined into `upload_task`; the enclosing
fixed frame was 2,064 bytes, 1,744 bytes smaller than the checkpoint frame of
3,808 bytes. The historical correction and the single E8-pass run below remain
valid evidence for that earlier firmware, without implying repeatability.

The current correction retains that 16,384-byte internal scratch and adds one
task-lifetime PSRAM snapshot whose capacity is derived from configuration with
wide compile-time arithmetic:

```text
target PCM = CONFIG_AUDIO_SEGMENT_SECONDS * 64,000
maximum normal PCM = ceil(target PCM / 4,096) * 4,096
snapshot capacity = 44 + maximum normal PCM
```

For the agreed 10-second configuration, those values are 640,000 bytes,
643,072 bytes, and 643,116 bytes. Compile-time assertions require the target,
WAV uint32 fields, `size_t`, and the HTTP client's signed `int` content length
to fit. A finalized file whose metadata or actual length exceeds the bound is
retained unchanged as the lowest-index namespace blocker; it is never
truncated, deleted, skipped, partially uploaded, or sent through the former
streaming path.

After reservation validation, every POST attempt opens the finalized WAV for
one bounded full-file pass. Each at-most-16,384-byte read updates SHA-256 and
copies the same bytes into the correct PSRAM offset. The file must provide
exactly `44 + data_bytes` bytes without stream or close error and is closed
before HTTP initialization. The immutable snapshot is then copied a bounded
slice at a time into the internal scratch for the unchanged
`esp_http_client_write()` call. A current full WAV therefore remains one POST
with content length 643,116 bytes, 40 top-level writes, and 643,116 completed
bytes on exact success, but it has no request-body FATFS reread. Every failed
POST or released/reacquired reservation reloads and re-hashes the file; stale
snapshot contents are never trusted across attempts. ACK parsing continues to
use only the internal scratch.

The Start capacity probe retains its preceding 2,048-byte requirement under a
separate constant. HTTP settings, receiver and metadata contract, FIFO
selection, active-WAV exclusion, reservation validation, retry identity,
matching-ACK validation, and ACK-driven cleanup are unchanged. The task-lifetime
snapshot is allocated only with 8-bit PSRAM capability, without DMA or an
internal/default-memory fallback, after the existing 4 MiB capture ring and
capture-critical objects exist. Scratch, snapshot, or task-creation failure
frees every allocation from that startup attempt, clears the context, leaves
the uploader unstarted, and does not touch pending artifacts. No per-attempt
allocation, second task, queue, protocol, or fallback path is added. This
E8/J5 correction is **Implemented / Unverified** and does not establish B5,
J5, E8, or K6 without a separately authorized physical run.

Prior diagnostics reported approximately 2,726,348 bytes of free PSRAM and a
2,686,976-byte largest block. The 643,116-byte snapshot is about 23.6% of that
prior free amount. This is feasibility evidence only: allocation success,
fragmentation behavior, and remaining capture/uploader headroom require
physical verification on the new build.

The closed-file and retry paths and the 8-slot/32,768-byte writer bound remain
**implemented in source**. With no ring wrap and successful full-batch capacity
checks, a normal full segment uses nineteen 8-slot direct PSRAM appends and one
5-slot boundary remainder. The separate 65,536-byte storage reserve is
unchanged. Replacing SPIFFS with one wear-levelled FATFS volume was the
preceding storage correction. The current snapshot change alters neither that
batching state machine nor the writer.

### E8 16 KiB uploader-buffer physical verification

The authoritative corrected run is `esp32s3-dev-130129668`, preserved under
ignored evidence root
`device-audio-segments/evidence/fatfs-e8-bufferfix-20260803T071319Z`. The
app-only image self-reported ESP-IDF 6.0.2, app version `cee933c-dirty`, and ELF
SHA-256 prefix `ab94f2f93`; the evidence identity records full ELF SHA-256
`ab94f2f93351c92a5e1ad0024ae1806c199d310707d2d6312463b0d160b7e134`.
The app-only flash did not write the storage partition. The run began with an
empty FATFS segment namespace reporting `7,237,632 / 7,237,632` total/free
bytes. The association record reported approximately `-74 dBm` RSSI, no
disconnect followed through final cleanup, and all 2,422 of 2,422 run-window
receiver-reachability probes returned HTTP 200.

The session lasted `239.569 s` and produced 23 full 10.048-second segments plus
one nonempty final partial. Every full segment passed E8: same-run/index
finalize-to-matching-ACK latency had a `4.821 s` minimum, `7.099696 s` mean,
and `8.123 s` maximum. The maximum leaves only `1.877 s` below the strict
10-second threshold, so this single normal-Wi-Fi run verifies the correction
for E8 but does not establish repeatability under other RF, receiver, storage,
or network conditions.

For the 23 full segments, the corrected uploader timings were:

| Existing stage | Mean time |
| --- | ---: |
| Filesystem scan | `0.000298 s` |
| Reservation validation | `0.002584 s` |
| Full-file SHA-256 pass | `1.823700 s` |
| HTTP open and headers | `0.012080 s` |
| FATFS WAV reads for the request body | `3.733133 s` |
| Socket writes | `1.305727 s` |
| Matching-ACK read and validation | `0.036829 s` |
| ACK-driven local cleanup | `0.841260 s` |
| **Total attempt** | **`7.941675 s`** |

Full-segment attempt time had a `5.633078 s` minimum, `7.941675 s` mean, and
`8.977948 s` maximum. Relative to the preceding checkpoint, mean request-body
FATFS reads plus socket writes fell from `8.035 s` (`3.987 s` + `4.048 s`) to
`5.038860 s`, mean total attempt fell from `10.726 s` to `7.941675 s`, and mean
E8 finalize-to-ACK latency fell from `29.651 s` to `7.099696 s`. The runs used
different observed RF conditions, so these comparisons describe the measured
end-to-end change; they do not isolate a universal buffer-only speedup.

Uploader allocation and every SHA, POST, ACK, and cleanup path completed. All
24 attempts returned `ESP_OK` with `retry_number=0`, one attempt per index, and
the task-lifetime minimum free stack was `4,188` bytes, above the required
2,048-byte gate. Internal-free-heap diagnostics recorded `133,299` bytes after
Wi-Fi start, `108,331` bytes after uploader start, and `104,751` bytes after
recording began. These are diagnostics only; no new heap threshold is inferred.
The run emitted 24 `HTTP_HEADER: Buffer length is small to fit all the headers`
messages. They are retained as a nonblocking observation because all 24
attempts still received matching ACKs, cleaned up, and completed without retry.

Writer finalization cadence had a `9.767 s` minimum, `10.048227 s` mean, and
`10.230 s` maximum; ring high-water was 22 of 1,024 slots. The same-run writer
and uploader diagnostics reported no failed result, and the run window had no
panic, reboot, disconnect, or I2S, capture, recorder, writer, storage, or ring
failure pattern. Terminal `local_gap_count`, `storage_overflow_count`, and
upload retries were all zero. This is strong run-scoped B5 support, but complete
B5 remains open because the required live task-list inspection and combined
loaded live-task/K4 procedure were not recorded as the final B5 check.

Receiver evidence contains 24 WAVs, 24 per-segment summaries, and `summary.json`.
Indexes are exactly 1 through 24 with no missing or duplicate index; every
checksum matches; every WAV is uncompressed 16 kHz, 16-bit, two-channel PCM;
and receiver `proof_pass` is true. Receiver PCM totals `239.552 s`, only `17 ms`
from the device session duration. K1-K3 therefore pass for this run. K5 passes
because ACKs for indexes 1 through 23 preceded Stop while later segments kept
finalizing, and the operator explicitly confirmed that the awake display showed
`Recording` immediately before the Stop tap and changed to `Stopped` only after
that tap. K6 passes with derived pending count matching every event, peaking at
1, and returning to zero `2.370 s` after Stop. K7 passes: final partial index 24
contains `8.448 s` / `540,672` PCM bytes, finalized `1.090 s` after Stop,
received its matching ACK `2.370 s` after Stop, and completed cleanup `2.633 s`
after Stop.

For K4, the derived `k4-lossless-concatenation.wav` is uncompressed 16 kHz,
16-bit, two-channel PCM with `3,832,832` frames, `15,331,328` decoded PCM
bytes, and a `239.552 s` duration. Its decoded PCM SHA-256
`ce0f3c0adb600e0fb16bb26656e331520f99055b1ddac6dad55b0fbb41eaf4de`
exactly matches the ordered decoded PCM from source indexes 1 through 24. The
operator listened across every one of the 23 boundaries and reported `No
findings`: no obvious gap, corruption, or repetition, and no findings for B1,
B3, B4, B6, or B7. The derived WAV container SHA-256 is
`126d9921dd47145b604bcbdc6dcb42e36a22edbc152cdd92afc1d03372c0f05b`.
It remains excluded from the evidence manifest because it is a derived
listening artifact; the sanitized validation and observation record is sealed
instead, while the original receiver WAVs remain sealed.

The evidence was initially sealed with a passing manifest. During a later
operator listening workflow the receiver artifacts were moved out and the
evidence root temporarily disappeared. After the non-receiver evidence was
restored, each of the 49 surviving receiver files matched its original manifest
hash before being copied back; the untouched original 58-entry manifest then
passed before the K5 operator observation was added, and the final 59-entry
manifest passed. The K4 operator observation and validation record then became
the sixtieth sealed entry, and the final 60-entry manifest passes. This content
integrity is sufficient for engineering
acceptance of the run, but the temporary movement means custody is not an
uninterrupted forensic chain. The operator-created joined MP3 and derived
lossless joined WAV are excluded from the evidence bundle.

This evidence step traces primarily to E8 and passes that requirement for the
corrected run. It supplies supporting physical evidence for E5, J4, and J5 and
run-scoped support for B5, but does not independently close those wider
requirements. K8 outage/catch-up, K9 sleep/double-tap/count
verification, F1/F3/F5 durability, the remaining normative gaps, and the
overall demo-completion gate remain open. Historical failed-run evidence
remains preserved in ignored evidence directories, and the lowest-index
selection rule remains implemented in source.

### Pre-label UI-lifecycle run and corrective status

The pre-correction clean-HEAD run `esp32s3-dev-430086770`, preserved under
ignored evidence root
`device-audio-segments/evidence/ui-lifecycle-20260805T014855Z`, used an
ESP-IDF 6.0.2 build of commit `7c683ae`. Ordinary flash excluded the storage
partition, and the run began with an empty FATFS namespace reporting
`7,237,632 / 7,237,632` total/free bytes. The session stopped automatically
after `121.487 s` and produced twelve full 10.048-second segments plus one
64 ms partial. Finalize, matching-ACK, cleanup, receiver, and checksum evidence
contains exactly indexes 1 through 13, with no missing or duplicate artifact.

This run failed B5 and E8. None of its twelve full segments met E8, pending
count peaked at 12, and the automatic Stop boundary did not reach pending zero
until `219.695 s` later, so K6 failed. Terminal `local_gap_count=1` and
`storage_overflow_count=1`. Three separate queue-full warnings occurred; the
value 2 was only the recorder-error snapshot logged before segment 13
finalized, not the terminal queue-overflow count. K1, K2, K3, and K5 passed for
this run. K4 and K9 were not established, K8 remains explicitly deferred, and
the requested primary lifecycle failed.

K7 is **Not Established** for this run because the required operator Stop did
not occur. The final partial's matching ACK and pending-zero transition
`219.695 s` after the automatic boundary is adverse diagnostic evidence, not a
formal K7 sample.

The observed failure chain begins before FIFO backlog can explain the
regression: segment 1's first attempt took `77.997 s`, including `68.082 s` in
socket writes, versus the historical corrected-run full-segment mean of
`1.306 s` in socket writes. Backlog then accumulated until the FATFS reserve
check rejected a write with `ESP_ERR_NO_MEM`. The PSRAM ring did not fill
(`24 / 1,024` slots high-water), and writer cadence remained approximately
`10.052 s`. Small reachability probes establish endpoint liveness only; they
do not exclude bulk TCP loss or retransmission, receiver-window stalls, or
slow receiver body consumption. The underlying cause of the socket-write
delay remains unresolved.

The automatic storage-exhaustion path gives run-scoped physical support for
F6: capture halted visibly, and every finalized segment was preserved through
matching ACK and cleanup. This was not a clean or gap-free Stop because B5
failed. F1 remains partial, F2 passed for this run, and F5 gains run-scoped
no-loss support while remaining incomplete for wider power-loss and filesystem
durability.

Historical run `esp32s3-dev-130129668` remains valid E8 evidence for its
earlier firmware, but it does not verify commit `7c683ae` or the new
change-sensitive label update. The label guard remains **Implemented /
Unverified** as a throughput remediation and was physically loaded in
`esp32s3-dev-498737775`. That run passed 0 of 9 full segments for E8, B5
remained Not Established, and the run established neither an E8 improvement
nor a B5/E8 correction. Redundant LVGL invalidation is not the current leading
explanation, although any smaller LVGL contribution remains unresolved. The
later socket-diagnostic run physically populated the per-write aggregates;
their limited distribution conclusions are recorded below.

### Post-label UI-lifecycle rerun

The post-label rerun `esp32s3-dev-498737775` is a valid failed diagnostic run,
preserved under ignored evidence root
`device-audio-segments/evidence/ui-label-rerun-20260805T055239Z`. It used clean
firmware identity `5d8b2df`, ESP-IDF 6.0.2, and the ESP32-S3 target. Evidence
identifies the ELF as SHA-256
`61d73dd4f9516634dcff16310ee93e49edd46f4e6ba628e956db49da3a69f60a`
with an exact embedded-hash match, and the application BIN as SHA-256
`432e67dee98a53c4c5244c923d3b893b2403d48711e45964ccbcca94ec0370cc`;
the embedded image checksum and validation hash are valid. Sanitized provenance
attests that exactly one top-level `idf.py flash` invocation occurred.
Separately, the captured expanded flash log directly shows writes only at
`0x0`, `0x8000`, and `0x10000`, and contains no write to the storage offset
`0x810000`; that log does not independently prove the top-level invocation
count.

The sanitized serial capture includes a `USB_UART_CHIP_RESET` while the old
firmware was still loaded before the candidate flash. The defensible reset
claim is therefore zero reset or reboot from the candidate Start through final
cleanup, not zero reset across the entire evidence capture. The 51-entry
public manifest verifies with digest
`cd44b4215544433995d6093885ba16faa4c465fd5e01c84fa8672a14ddc6d90f`.
Its secret scan processed the 50 public inputs that existed before sealing;
the generated scan output became the fifty-first manifest entry, and the
manifest plus post-seal verification necessarily followed. This sequence does
not establish secret exposure and the sealed evidence remains unchanged.

The operator Stop boundary was `99.462 s`, with pending count 9. Finalizing the
nonempty partial then raised pending to 10. That Stop occurred `78.508 s` after
the first E8 deadline and `68.494 s` after pending first reached 3, so it was
materially late relative to this run's explicit safety instruction and is not
an unqualified prompt-compliant safety Stop. The requested primary lifecycle
failed. The session produced full indexes 1 through 9 at `10.048 s` each and a
`9.024 s` final partial at index 10. Finalize, ACK, cleanup, receiver, and
checksum evidence contains exact FIFO indexes 1 through 10 with zero missing,
duplicate, reordered, or checksum-invalid artifact. Receiver PCM totals
`99.456 s`, a `6 ms` difference from the device duration. Terminal
`local_gap_count/storage_overflow_count` is `0/0`; mean full-segment writer
cadence is `10.042250 s`; ring high-water is `21/1,024`; the uploader minimum
free stack is `4,116` bytes; and K4 listening found no issue at any of the nine
boundaries.

No ACK preceded Stop. Pending peaked at 10, reached zero `120.266 s` after
Stop, and final cleanup completed `120.587 s` after Stop. The final partial's
matching ACK was also `120.266 s` after Stop. Every one of the nine full
finalize-to-ACK samples failed E8, with `125.544 / 159.068444 / 192.588 s`
minimum/mean/maximum. Rapid service after reassociation is attempt-time
evidence only; it does not convert any actual finalize-to-ACK sample into an
E8 pass.

Segment 1 establishes the sequential head-of-line mechanism. Retry 0 spent
`70.629252 s` in socket writes and `74.440199 s` total before `ESP_FAIL`;
retry 1 spent `66.653468 s` and `81.496604 s`; retry 2 spent `19.939584 s` and
`20.068772 s`. A natural Wi-Fi disconnect occurred during retry 2. Retry 3,
after reassociation to another BSSID and channel, spent `1.387340 s` in socket
writes and `1.840008 s` total before `ESP_OK`; later indexes completed rapidly
once dispatched. The established proximate mechanism is sequential
head-of-line blocking behind segment 1's failed or stalled socket-write
attempts.

Recovery immediately after disconnect and reassociation strongly correlates
link/connection state with recovery, but BSSID, channel, TCP connection,
elapsed interference, and network-stack state changed together. The earlier
`7c683ae` run also stalled at `-67 dBm` and later recovered without a
disconnect. Small receiver-host probes establish receiver-process liveness
only; they do not exercise the ESP32 association or a 643 KiB POST. A lingering
request that ended with a shutdown-time HTTP 500 is consistent with an
incomplete body but does not identify why delivery stopped. There are no
packet, TCP-window, or body-arrival measurements. RF packet loss, MAC
retransmissions, a specific channel, receiver backpressure, and LVGL contention
therefore remain hypotheses rather than established root causes. The label
guard was physically loaded, but it established neither an E8 improvement nor
a throughput fix; whether it made a smaller causal contribution is neither
proven nor disproven.

The adjudicated run results are:

| Result | Requirements or gates |
| --- | --- |
| **Pass** | E3, E7, F2, G4, G7, K2, K3, K4, uploader stack gate |
| **Pass with qualification** | E5 only because active socket-write work overlapped continued recording; F1/F5 only as run-scoped retention/no-loss support |
| **Fail** | E8, K1, K5, K6, K7, requested primary lifecycle |
| **Not Established** | B5, E9, F6, G3, G5, G6, G9, K8, K9, conditional second session |

E5 and K5 are intentionally different: active socket-write work overlapped
continued recording and finalization, supporting E5, but no matching ACK
arrived before Stop, so K5 failed. G7 has run-scoped support from exact ACK and
cleanup-complete events plus the firmware's authoritative Complete gate and
the observed Complete screen; it is not a separate filesystem namespace
inspection. `Upload error` was visually reported after Stop and absent after
the final drain, but continuous visual persistence through the exact matching
ACK was not observed, so E9 and G5 remain Not Established. The conditional
second session was not run because this run's explicit authorization
conditions failed; this is not a general AGENTS/spec requirement that a
primary run must be clean.

### Socket-write diagnostic run and snapshot motivation

The authoritative sanitized diagnostic is
`device-audio-segments/evidence/socket-write-diagnostic-20260805T084432Z` for
run `esp32s3-dev-489208792`. Its sealed 42-entry manifest verifies completely
with SHA-256
`57409f6a8eeef250b165b5e5fb8837d200a3148c8d22e44d98c933a14d56186f`.
This preserved bundle is the provenance source for the adjudication below; it
was not modified or regenerated by the snapshot implementation step.

The session delivered seven full segments and one nonempty 4.288-second final
partial. Device lifecycle, receiver, and cleanup records contain exact FIFO
indexes 1 through 8. All eight attempts succeeded at retry zero and every
segment received a matching ACK and cleanup event. The uploader task-lifetime
minimum free stack was 3,892 bytes. Device records report zero local gaps and
zero storage overflows, and there was no Wi-Fi disconnect, panic, or reset from
Start through final cleanup. K4 listening was reported by the operator with no
findings. Eight nonfatal error-level `HTTP_HEADER` small-buffer messages were
observed even though every attempt returned `ESP_OK` and received its matching
ACK.

E8 nevertheless failed: only one of seven full segments received its matching
ACK in less than 10 seconds. The seven full finalize-to-ACK intervals were
10.476, 15.801, 21.296, 25.751, 25.675, 17.859, and 9.986 seconds. Across all
seven full segments, the current means were:

| Existing stage | Mean time |
| --- | ---: |
| Filesystem scan | `1.586676 s` |
| Reservation validation | `1.086702 s` |
| SHA/full-file read | `1.056010 s` |
| FATFS request-body reread | `3.248594 s` |
| Socket writes | `1.979499 s` |
| ACK-driven local cleanup | `0.652623 s` |
| **Total attempt** | **`10.111888 s`** |

The recording-correlated contrast is stronger than the seven-segment mean. For
recording indexes 1 through 4, filesystem scan, reservation, SHA/read, and
request-body reread averaged `2.005473 s`, `1.766399 s`, `1.203408 s`, and
`5.374164 s`, respectively: `10.349445 s` combined. Socket writes averaged
`2.270672 s`, pre-ACK service averaged `13.303 s`, and total including cleanup
averaged `14.227071 s`. For full indexes 6 and 7, whose complete service was
after Stop, the combined filesystem-oriented mean was `0.132064 s`, socket
writes averaged `1.676162 s`, pre-ACK service averaged `2.040 s`, and total
including cleanup averaged `2.340073 s`.

This establishes recording-correlated wall-clock inflation in uploader
filesystem stages, but it does not distinguish FATFS/internal-flash
serialization from preemption by the priority-5 writer and therefore does not
prove a low-level root cause. Conditionally subtracting only the measured
second request-body read from the recording indexes 1 through 4 projects
pre-ACK service near `7.929 s` and total service near `8.853 s`. That is only
arithmetic motivation for the snapshot experiment: it excludes the new memory
copy, run-to-run timing variation, allocation behavior, and physical
confirmation.

The socket aggregates prove that no top-level write call exceeded one second
and provide a per-attempt maximum; they do not prove a uniform or broadly
distributed delay across all calls. For slow attempts 1 through 4, the maximum
individual call ranged from 195.4 to 713.7 ms, while the lower-bound numbers of
calls contributing to each total were 8, 8, 4, and 10. Because every attempt
succeeded at retry zero, negative-return `errno` preservation was **Not
Exercised**.

Pending count reached 3 and had already failed K6 23.599 seconds before Stop.
The late Stop allowed the peak to rise to 4; it did not cause the initial K6
failure. All eight segments nevertheless drained and cleaned safely after
Stop: pending reached zero after 7.745 seconds and final cleanup completed after
8.063 seconds. The final partial therefore passed K7 while the peak condition
made K6 fail.

The run-level adjudication is:

| Result | Requirements or gates |
| --- | --- |
| **Pass** | E5, E7, F2, K2, K3, K4, K5, K7, uploader stack gate, and applicable socket-field population/invariants |
| **Pass with qualification** | F1 and F5 only as run-scoped retention/no-loss support |
| **Fail** | E8, K6, and the safe bounded-backlog objective |
| **Not Established / out of scope** | B5, K1, K8, K9, recovery/fault injection, second session, and overall demo completion |

This run motivates the bounded snapshot correction but does not physically
verify it and does not establish B5, J5, E8, K6, or overall completion.

## 6. HTTP request and acknowledgment contract

The device sends one request for each fully closed segment:

```http
POST /v1/device/audio-segments HTTP/1.1
Content-Type: audio/wav
X-Device-Id: <configured device id>
X-Run-Id: <run id>
X-Segment-Index: <positive decimal index>
X-Segment-Start-Ms: <device uint64 start offset in decimal milliseconds>
X-Sample-Rate: 16000
X-Channels: 2
X-Bits-Per-Sample: 16
X-Content-Sha256: <lowercase SHA-256 of complete WAV body>
X-Device-Local-Gap-Count: <non-negative decimal count>
X-Device-Storage-Overflow-Count: <non-negative decimal count>
X-Upload-Retry-Count: <non-negative decimal count>
X-Collection-Token: <locally configured demo token>

<complete WAV bytes>
```

All listed headers are part of the device demo contract. The receiver parser
allows the three device counters to be absent for diagnostic compatibility,
but a run with missing proof counters does not pass its summary. The collection
token is operationally required.

The receiver accepts the request only after it verifies:

- the collection token;
- a nonempty run ID whose UTF-8 encoding is at most 95 bytes;
- a positive segment index and non-negative supplied counters;
- SHA-256 equality;
- a readable, non-empty PCM WAV; and
- equality between WAV and header sample rate, channel count, and bit depth.

Device requests always send a non-negative start offset because the firmware
stores it as `uint64_t`. The receiver currently parses that header as a Python
integer but does not separately reject a negative value from another client;
that validation edge remains a small receiver gap.

A successful or same-checksum duplicate request returns HTTP 2xx with a JSON
object containing at least:

```json
{
  "type": "SEGMENT_ACK",
  "run_id": "<same run id>",
  "segment_index": 1,
  "sha256": "<same WAV SHA-256>"
}
```

The device treats the response as an acknowledgment only when all four fields
match the upload. It deletes the WAV first and then its sidecars. If local
cleanup fails, the upload reservation remains and cleanup retries without
another POST; another Start stays blocked until cleanup finishes. A non-2xx
response, missing body, malformed JSON, or mismatch is a retryable failure and
leaves the original WAV and canonical metadata intact.

The receiver returns 401 for a missing request token, 503 when its own
`CLOUD_COLLECTION_TOKEN` is absent or blank, 403 for a configured-token
mismatch, 400 for invalid checksum/WAV/metadata consistency, 409 when the same
run/index already exists with different audio, and validation errors for
invalid headers. Empty or overlength run IDs also return 400. Token and
request-validation failures create no receiver artifacts. A
different-checksum conflict does update `.summary_state.json` and `summary.json`
diagnostics before returning 409, but it neither replaces the accepted WAV nor
creates a duplicate WAV or per-segment summary. A retry with the same run,
index, and checksum is idempotent.

## 7. Minimal FastAPI receiver

The FastAPI application contains one relevant route and writes ordinary files.
With the default output directory, a run is laid out as:

```text
device-audio-segments/
└── <run-directory>/
    ├── segment_000001.wav
    ├── segment_000001.summary.json
    ├── segment_000002.wav
    ├── segment_000002.summary.json
    ├── summary.json
    └── .summary_state.json  (created only after a checksum conflict)
```

`CLOUD_AUDIO_SEGMENT_DIR` changes the root. Directory mapping is injective and
safe for traversal and case-insensitive filesystems:

- a lowercase canonical ID matching `[a-z0-9][a-z0-9_.-]{0,94}` is preserved
  verbatim;
- every other accepted ID maps to `~` followed by the lowercase hexadecimal
  form of its exact UTF-8 bytes, so `a/b` becomes `~612f62`, `a?b` becomes
  `~613f62`, and `..` becomes `~2e2e`.

The canonical and encoded namespaces are disjoint because `~` is not a
canonical first character. The exact original run ID remains in ACKs and JSON
metadata. Per-segment summaries preserve identity, format, index, nominal
start, duration, checksum, sizes, and device counters. `summary.json` derives
received indexes, missing/duplicate/checksum counts, total received duration,
counter maxima, and proof-failure reasons. When a conflicting duplicate is
seen, `.summary_state.json` is created as the small internal checksum-conflict
counter; it is absent from an ordinary successful run.

Legacy directories created by the earlier lossy mapping are left untouched;
new acceptance runs use a clean receiver root. No migration layer is added
within the I8 manual-retention scope. Receiver tests cover canonical
compatibility, alias separation, `.`/`..` containment, case-distinct IDs,
exact metadata identity, and empty/overlength rejection. This receiver-side
namespace fix does not resolve the firmware's reboot-unsafe H2 run identity.

The receiver does not concatenate, play, transcribe, analyze, retain by policy,
or expose a dashboard. Manual inspection and deletion are sufficient for this
demo.

## 8. Failure, retry, reboot, and storage behavior

| Event | Required behavior | Current status |
| --- | --- | --- |
| Brief Wi-Fi loss | Keep recording; retain and later drain closed segments. | Retry and Offline/local-recording presentation implemented; physical E4/K8 behavior remains unverified and K8 is deferred. |
| Connected upload-work or ACK failure | Preserve WAV/metadata and retry sequentially; latch the identity-bound nonterminal UI error until its matching ACK. | Implemented from SHA/file/client/HTTP/ACK work after the Wi-Fi gate, with a 5-second retry delay; canonical metadata is not rewritten, pure offline waits do not latch the UI error, and physical G5/E9 failure testing is unverified. |
| Upload queue full | Preserve closed data for the authoritative lowest-index filesystem scan. | Implemented; the queue is only a wake hint, the overflow counter is incremented, and the overflow event is logged. Run `esp32s3-dev-430086770` emitted three queue-full warnings; the value 2 was an intermediate recorder-error snapshot, not the terminal count. |
| Finalized segment awaiting ACK/cleanup | Retain its WAV and complete metadata until a matching ACK; then retry acknowledgment-driven cleanup until every artifact and reservation is gone. | **Partial / Unverified (F1).** Source retention and cleanup gating exist. Latest post-label run `esp32s3-dev-498737775` retained, ACKed, and cleaned exact indexes `1..10` through the failed attempts. Historical pre-label run `esp32s3-dev-430086770` retained, ACKed, and cleaned exact indexes `1..13` despite storage exhaustion. Wider reboot, power-loss, and filesystem durability remain unresolved. |
| Matching ACK | Delete the acknowledged WAV and sidecars to release storage, then release the reservation. | **Implemented (F2).** WAV-first cleanup retries without another POST if any deletion fails; F2 passed in the post-label run, which cleaned exact indexes `1..10`. |
| Reboot with closed segments | Resume from persisted metadata after Wi-Fi returns. | **Partial / Unverified.** Canonical recovery and valid temporary-sidecar promotion exist, but the panic reboot in `esp32s3-dev-225302680` left FATFS reporting zero free space and segment 1 failing full-file SHA. Filesystem-wide power-loss corruption recovery is unresolved. |
| Power loss with active segment | Recovery is not required for this demo. | The active WAV is outside closed-segment durability, has no finalized metadata, and is never uploaded as-is. |
| Storage reserve or PSRAM ring exhausted | Stop capture and show a visible error; never reduce quality, overwrite buffered PCM, or delete older audio. | **Implemented / Unverified (F6).** Run `esp32s3-dev-430086770` gives run-scoped physical support: FATFS reserve exhaustion halted capture visibly and all finalized audio survived through ACK cleanup. It was not clean or gap-free because B5 failed, and broader fault coverage remains unverified. |
| Stop with pending files | End session recording at the F8 lock boundary; continue discard-only I2S draining and pending uploads; show stopped until the G7 cleanup gate passes. | Recorder boundary/upload continuation and uploading/finalizing/Complete UI progression are implemented. The post-label run gives run-scoped G7 support from stopped-uploading, exact ACK/cleanup events, and the observed cleanup-gated Complete screen; this was not an independent post-run filesystem namespace inspection. G6 remains Not Established because `Stopped · finalizing` was not visually observed. |

Ring-full and asynchronous writer failures use the same coordinated terminal
path as Stop rather than the old destructive abort. Ring full never overwrites
the tail: it closes admission, increments `local_gap_count` and
`storage_overflow_count`, drains all already-published blocks, finalizes valid
PCM, and returns the latched failure. A writer I/O failure closes admission at
the first error. If the active prefix is still valid, the writer attempts to
finalize that prefix; if a write or finalization made the active WAV
untrustworthy, it closes the file without metadata or enqueue. The failed tail
and later published slots remain counted and are not reused during that boot.
Earlier finalized segments remain under the existing acknowledgment-driven
durability rules. The capture loop observes the latched result on its next
Recording iteration and enters the visible error path even though admission is
already closed.

### F7 outage storage budget

F7 requires capacity for at least 60 seconds of new audio while upload is
unavailable, without treating the raw partition label as proof of usable
space. The conservative budget is:

| Component | Bytes | Basis |
| --- | ---: | --- |
| Buffer-rounded 60-second outage | 3,842,048 | 938 capture buffers × 4,096 bytes; `ceil(60 / 0.064)` |
| One active full segment | 643,072 | 157 capture buffers |
| One conservative catch-up window | 643,072 | One additional full segment while backlog drains |
| Eight WAV headers | 352 | 8 × 44 bytes |
| Eight bounded metadata sidecars | 16,384 | 8 × the 2,048-byte validation bound |
| Free-space reserve | 65,536 | Existing 64 KiB capture reserve |
| **Required usable free space** | **5,210,464** | Approximately 5.21 MB |

The configured raw storage partition is 7 MiB, or 7,340,032 bytes, leaving
2,129,568 raw bytes above this estimate. FAT tables, wear-levelling metadata,
allocation rounding, and prior artifacts mean that raw size alone is not
proof. Before K8, the boot record must report `free >= 5,210,464` from
`esp_vfs_fat_info()`, with zero pre-existing segment artifacts or reservations.
The authoritative FATFS checkpoint reported `7,237,632` usable free bytes from
an empty segment namespace, so that precondition passed. K8 remains the deciding
live capacity/catch-up test, and F7 is therefore **Partial / Unverified** until
the hardware outage run passes.

### Session and storage safety

Local filenames use only the segment index and reset to 1 for every run. The UI
now keeps Start unavailable after Stop until the recorder snapshot reports the
stopped session Complete, and the callback plus command task re-check that
lifecycle, Wi-Fi, and cached namespace state. The recorder still performs its
authoritative directory/reservation check and rejects Start while any
recognized WAV, canonical or temporary metadata, or upload/cleanup reservation
remains. Once matching-ACK cleanup has removed every artifact, a later Start
may reuse index 1 and receives fresh current-session counters. This provides
the required second-session namespace gate in source without another
persistence service. Its physical behavior, including rejection during
transport and local cleanup followed by a successful later Start, remains
unverified for G9.

The current run ID combines the configured device ID with boot-relative timer
time. It distinguishes normal Starts within one boot, but it does not guarantee
uniqueness across reboots. H2 therefore remains partial until the demo uses a
reboot-safe unique value.

An unfinished active WAV after sudden power loss is intentionally outside
recovery scope and may require manual demo reset. A canonical sidecar with no
WAV, a WAV with no recoverable sidecar, canonical and temporary sidecars
together, or malformed metadata is ambiguous. The worker preserves and reports
such combinations rather than guessing, and Start remains blocked for manual
recovery. Startup mounts wear-levelled FATFS with
`format_if_mount_failed = false`; a mount failure preserves the partition,
halts recording startup, and is surfaced as a visible startup error. The
current implementation uses one read/write FATFS
volume over ESP-IDF wear levelling, retains its wear-levelling handle for the
mounted lifetime, disables automatic formatting, and uses two FAT copies.
Filesystem-wide corruption after power loss is not otherwise recovered. These
residual risks and missing physical recovery evidence keep F3 and F5 partial,
and prevent a complete F1 durability claim until filesystem and board evidence
proves pre-ACK retention and the required cleanup gate. F2's
acknowledgment-driven deletion path is implemented independently of those
remaining durability claims.

The build defines an explicit `idf.py storage-flash` target that generates and
writes an empty wear-levelled FATFS image with two FAT copies. It intentionally
omits `FLASH_IN_PROJECT`, so ordinary `idf.py flash` does not touch the storage
partition. `storage-flash` is a destructive, operator-only first-provision or
deliberate-reset action and is permitted only when no pending audio must
survive. Converting a board from the superseded SPIFFS format requires this
separately authorized destructive action after review. Because it can destroy
finalized audio, it is behavioral work traced to F1/F3/F5 and must be recorded
in the verification evidence; it is not exempt as tooling-only work.

## 9. Task priorities and concurrency

| Work | Current task | Priority | Role |
| --- | --- | ---: | --- |
| I2S read and PSRAM publication | `audio_capture` | 7 | Highest application-controlled priority; drains I2S and publishes one complete block through the short admission boundary. |
| LVGL timers, touch, and render dispatch | `lvgl` | 6 | ESP LVGL adapter worker. |
| FATFS append, rotation, and in-session finalization | `audio_writer` | 5 | Sole PSRAM-ring consumer and active-WAV writer. |
| Start/Stop commands and recorder initialization/finalization | `app_cmd` | 4 | Keeps namespace scans, storage setup, writer drain, and finalization out of LVGL callbacks. |
| Software rasterization | `swdraw` (two configured creation attempts) | 3 requested | LVGL software-draw workers requested by the configured two draw units; successful live workers remain unverified. |
| Sequential upload | `seg_upload` | 3 | Hashes and sends closed WAVs only. |
| Application network orchestration | `defer_net`, `wifi_retry` | 3 | Starts Wi-Fi/recovery and schedules reconnect attempts. |

These are application-created or application-configured tasks; the ordering
does not describe or constrain ESP-IDF's internal Wi-Fi, TCP/IP, or system-task
priorities. The tracked `CONFIG_LV_DRAW_SW_DRAW_UNIT_CNT=2` configures bundled
LVGL's `lv_draw_sw_init()` to make exactly two calls that attempt to create
workers named `swdraw`. `CONFIG_LV_DRAW_THREAD_PRIO=3` is passed through the
FreeRTOS backend as `tskIDLE_PRIORITY + 3`, requesting priority 3. That backend
uses `xTaskCreate`, rather than a pinned-task API, so the worker requests are
unpinned. This static source establishes the configured topology and two
creation attempts; it does not prove that both creations succeeded or that two
workers were live during the physical run. Successful live-worker existence
and the effective runtime topology remain subject to the B5 live-task
inspection. A recorder mutex protects
the short admission state, ring indexes/count, latched writer result, and
statistics. The writer uses that mutex only for short state/statistics work,
including selecting or releasing a ring slot; the selected tail remains
counted during its I/O. A storage mutex protects only namespace checks and
active/upload path reservations. The uploader reserves and revalidates a
candidate before it reads the WAV, so an active path cannot become
upload-eligible during hashing or transport. Neither the recorder mutex nor
storage mutex is held during PCM writes, filesystem syncing/validation,
hashing, Wi-Fi waits, or HTTP.

When namespace truth must be published, storage is the outer lock and the
recorder mutex is acquired only after FATFS scanning or deletion finishes. The
short cache update completes before releasing storage, then releases the
recorder mutex first. No path acquires storage while already holding the
recorder mutex. This serializes Stop, initialization, zero-data finalization,
and matching-ACK cleanup cache publications without holding the recorder mutex
during FATFS work or cleanup retry delay.

The 200 ms LVGL refresh takes one internally consistent recorder snapshot under
the recorder mutex after taking and releasing the independent app-state mutex;
it never holds those locks together. Before the monotonic runtime-ready flag is
observed under the initialization spinlock, that API returns a zeroed snapshot
without reading, taking, or giving a recorder mutex that may still be under
construction or failure cleanup. Wi-Fi status is a separate short critical
snapshot whose connect/disconnect publication order is conservative for Start
gating. Filesystem contexts cache namespace truth only after their authoritative
artifact/reservation work, and LVGL consumes that cache without acquiring the
storage mutex. Error clear and current-session ACK-count update occur in the
same recorder critical section, so an unrelated ACK cannot clear the latched
run/index. Button callbacks use only short snapshots plus a nonblocking queue
send; `app_cmd` repeats eligibility checks before Start and the recorder repeats
the authoritative namespace gate.

Storage and the audio codec/I2S path initialize first. Firmware then allocates
the exact 4 MiB ring from PSRAM and creates `audio_writer` before the Start
button becomes available, before `audio_capture`, and before the deferred
network task can start Wi-Fi or pending uploads. Allocation or writer-task
failure produces a visible startup error and creates no internal-RAM fallback.
Within the recorder, its mutexes, Stop semaphore, ring, writer notification,
and unchanged upload wake queue exist before the uploader task. These startup
dependencies and the task table make B5's application-controlled priority and
resource order mechanically inspectable. The fixed allocation is the targeted
J5 correction for the measured storage-stall defect, not a general memory or
power optimization.

When upload startup is requested after those recorder resources exist, firmware
allocates exactly 16,384 bytes from 8-bit internal DRAM and the derived
643,116-byte snapshot from 8-bit PSRAM before creating `seg_upload`. A small
task-lifetime context provides both buffers to that single worker. Neither
allocation requests DMA capability or permits fallback to default/internal
memory. If either allocation or task creation fails, every allocation from that
startup attempt is freed, the context and task handle remain clear, the task is
not marked started, and `ESP_ERR_NO_MEM` is returned without touching a pending
artifact. The eternal uploader reuses both buffers and retains its fixed
8,192-byte stack; no shutdown/free-while-running path is added. This bounded
E8/J5 change addresses the measured recording-correlated uploader filesystem
cost and introduces no per-attempt allocation, fallback, or second worker.

B5 remains **Implemented / Unverified** at the complete-requirement level. The
source-backed table establishes the configured/requested ordering: priority-7
capture is above the adapter's priority-6 `lvgl` task, the two priority-3
`swdraw` creation attempts, and every other listed application-controlled
task. Static source does not establish that both `swdraw` creations succeeded
or that two workers were live; the required B5 live-task inspection remains
the authority for successful live-worker existence and effective runtime
topology. Historical run `esp32s3-dev-130129668`
physically exercised the 16,384-byte uploader buffer with concurrent capture,
FATFS rotation, upload, display activity, and cleanup. It reported no I2S,
recorder, writer, publication, or allocation failure and zero terminal gap and
overflow counters, but its required live-task inspection and combined loaded
live-task/K4 final procedure were not recorded.

The later UI-lifecycle run `esp32s3-dev-430086770` failed B5 with terminal
`local_gap_count=1` and `storage_overflow_count=1` after uploader backlog
exhausted the FATFS reserve. Post-label rerun `esp32s3-dev-498737775` reported
zero terminal gaps and storage overflows, a 21/1,024 ring high-water, no
capture/writer failure, and a passing K4 result under active socket-write load.
It did not prove both `swdraw` workers live, and K5 failed because no ACK
preceded Stop. B5 therefore remains Not Established. The change-sensitive
label update does not alter task priority or affinity, and its loaded presence
does not establish a B5 or E8 fix. Heap diagnostics remain context, not an
additional arbitrary threshold.

## 10. Configuration and secret boundaries

Device values come from ESP-IDF **Project Runtime Configuration** and are kept
in local, Git-ignored `sdkconfig`:

| Kconfig symbol | Purpose |
| --- | --- |
| `CONFIG_WIFI_MANAGER_SSID` | One station SSID |
| `CONFIG_WIFI_MANAGER_PASSWORD` | Station password |
| `CONFIG_RUNTIME_CONFIG_CLOUD_AUDIO_SEGMENT_URL` | Segment POST URL |
| `CONFIG_RUNTIME_CONFIG_DEVICE_ID` | Non-secret device identity |
| `CONFIG_RUNTIME_CONFIG_COLLECTION_TOKEN` | Shared demo collection token |
| `CONFIG_AUDIO_SEGMENT_SECONDS` | Fixed nominal whole-buffer-aligned segment target; agreed default 10 seconds |
| `CONFIG_STORAGE_MOUNT_POINT` | Single wear-levelled FATFS VFS mount point |
| `CONFIG_STORAGE_PARTITION_LABEL` | Internal-flash FATFS partition label |
| `CONFIG_STORAGE_MAX_FILES` | Eight-file VFS limit for concurrent writer, uploader, scan, and metadata work |

Tracked `sdkconfig.defaults` enables heap-backed FATFS long filenames with a
64-character component limit, selects 4,096-byte FATFS and wear-levelling
sectors, and the mount uses `CONFIG_WL_SECTOR_SIZE` as its allocation unit.
This supports `segment_000001.meta.json` and its temporary form without placing
credentials in tracked configuration. The mount uses two FAT copies and allows
eight open files, covering the active writer, uploader, directory scan, and
metadata operations that may overlap. FATFS hot-I/O buffers use internal RAM
to prioritize storage throughput for E8.

The uploader owns one fixed 16,384-byte internal-DRAM I/O buffer and one derived
643,116-byte PSRAM snapshot for its lifetime. Each full 16,384-byte load chunk
corresponds to four configured 4,096-byte FATFS sectors, updates SHA, and is
copied into the snapshot during the single full-WAV pass. Body slices return
through the internal buffer for the unchanged network call path; the separately
bounded ACK uses only the first 2,048 bytes of that internal allocation. The
snapshot capacity remains derived from `CONFIG_AUDIO_SEGMENT_SECONDS` and the
whole-slot rotation rule rather than a rounded KiB limit.

Upload is enabled only when SSID, password, endpoint, and token are all present.
The current same-LAN URL is configuration, not a second protocol. Public
Internet use would require HTTPS and is outside this same-LAN acceptance setup.
The `<host>` shown in tracked documentation is a placeholder; ignored
`sdkconfig` must contain the actual operator-selected receiver host. Test work
does not assign or change host, device, access-point, or router network
settings. If that configured endpoint is unreachable, testing pauses for
operator direction.

The receiver requires a nonblank `CLOUD_COLLECTION_TOKEN` matching the device
token and reads the optional `CLOUD_AUDIO_SEGMENT_DIR` environment variable.
It fails closed with HTTP 503 before artifact creation when its token setting
is absent or blank. No real password or token value belongs in source, tracked
defaults, documentation, test output, responses, or logs. Logs may contain
non-secret device/run IDs, segment indexes, counters, and artifact paths.

Receiver token enforcement for I4 is implemented and covered by tests.
**Remaining I3 gap:** `wifi_manager` logs the configured SSID after station
startup. Because the spec treats Wi-Fi credentials as non-loggable, that value
must be removed or redacted before I3 is complete.

## 11. Verification strategy

### Software gates

| Scope | Gate | What it establishes |
| --- | --- | --- |
| Documentation | Relative links/Markdown inspection and `git diff --check` | Document integrity only. |
| Receiver | `python -m pytest -q cloud/tests` | Valid upload, ACK, artifacts, idempotence, gaps, counters, validation/token rejection without artifacts, different-checksum 409 diagnostics, and injective/path-safe run-ID mapping with exact identity preservation and length rejection. |
| Firmware | `idf.py build` in an activated ESP-IDF environment | Source/configuration compile; no hardware behavior. |

### Physical proof

The quick smoke run records about 65 seconds and should produce six nominal
full segments plus one partial. It is a setup check, not the entire proof. The
primary normal-Wi-Fi run covers K1-K7 plus K9. A separate secondary outage run
covers K8, and targeted checks supply any A1-J5 evidence not established by
those runs. K8 is explicitly deferred for the current UI implementation step;
it was not run and has not passed. Neither run alone completes the demo.

Evidence should include the run ID, receiver `summary.json`, ordered WAV files,
timestamped device lifecycle records, observed UI counts and states, timing,
and the listening result. Store evidence outside tracked source or in an
ignored local location, and sanitize credentials before sharing it. In
particular, logs containing the currently exposed SSID cannot serve as final
I3-compliant evidence until that gap is fixed.

Normal-Wi-Fi checks use the configured fixed same-LAN receiver while it remains
continuously reachable, with no intentionally induced impairment and zero
pending segment WAVs, sidecars, temporary sidecars, or upload/cleanup
reservations at run start. Use these reproducible procedures:

| Check | Procedure and pass condition |
| --- | --- |
| B5 | Inspect the live task list and startup log: capture is priority 7, the PSRAM writer is priority 5, capture remains strictly above every application-controlled display, command, network-orchestration, and upload task, and I2S plus the exact 4 MiB PSRAM ring, recorder synchronization, writer, and capture task initialize before uploader/network startup. During concurrent display, rotation, and upload load, observe no I2S read, ring allocation/publication, writer, recorder, or capture-task failure. The terminal same-run metadata/summary must report `local_gap_count == 0` and `storage_overflow_count == 0`; repeat the K4 and K5 checks under that load. |
| E8 | For each nominal full segment in the normal-Wi-Fi run, pair the same-run/index `segment_event=finalized` and `segment_event=acked` records. Subtract their `event_monotonic_ms` values; every finalize-to-matching-ACK interval is less than 10 seconds. Preserve the matching writer-segment and uploader-attempt aggregate records to identify which existing stages consumed the interval; those records diagnose but do not replace the pass condition. For each uploader attempt, retain the bounded socket-write call count, exact-success completed bytes, single-call maximum, reporting-only over-1-second count, failure ordinal, last signed return, and negative-return `errno`; compare their internal consistency without treating them as a timeout or behavior gate, and do not infer call-delay distribution beyond the recorded maxima and defensible lower bounds. With the 16,384-byte internal scratch and derived 643,116-byte PSRAM snapshot, record both allocation successes plus internal/PSRAM free and largest-block diagnostics; require a current full WAV to use one 643,116-byte POST, 40 writes, 643,116 completed bytes, and zero request-body `wav_fread_total_us`. Exercise load/hash, POST, matching ACK, cleanup, and retry reload behavior; require every emitted task-lifetime `uploader_task_min_free_stack_bytes` minimum to remain at least 2,048 bytes and repeat the B5 loaded capture/listening gates without imposing a new arbitrary heap threshold. |
| G5 / E9 | While Wi-Fi remains connected and capture continues, inject representative retryable failures after the Wi-Fi gate: SHA/WAV access, HTTP-client initialization/open/write/status/read, and mismatched ACK. For each, the WAV and canonical sidecar remain, the pending count stays nonzero, and `Upload error` appears without leaving the current lifecycle state. Record the bound run/index; reconnect, retry start, Stop, refresh, sleep/wake, and an unrelated ACK must not clear it. The same run/index matching ACK must clear it before cleanup, and a pure disconnected Wi-Fi wait must not raise it. The source path is implemented; this fault-injection procedure remains physically unverified. |
| F7 | Before K8, use the boot `esp_vfs_fat_info()` record to verify usable free space is at least 5,210,464 bytes and inspect that no segment artifacts or reservations pre-exist. Raw partition size is not a pass condition; K8 is the deciding live capacity test. |
| K1 | In the primary run, the same-run `session_event=stop_boundary` reports `session_duration_ms >= 120000`, with no intervening session stop or restart. |
| K2 | Read terminal `finalized=T` from the same-run `session_event=stopped` record and require `T >= 1`. Same-run `segment_event=finalized` records must contain each index `1..T` exactly once. Receiver WAVs, per-segment summaries, and `summary.json` must independently describe exactly `1..T`, with matching received count, first/last indexes, and zero missing or duplicate indexes. |
| K3 | Read `session_duration_ms` from the same-run `session_event=stop_boundary` record. Sum each receiver WAV's PCM duration as `frame_count / sample_rate * 1000`; the absolute difference from the device monotonic duration must be at most 1,000 ms. The device interval starts immediately after the first WAV opens successfully and ends when Stop acquires the recorder/session lock. |
| K4 | Play receiver WAVs in index order without crossfade, inserted silence, or overlap. Listen across every adjacent boundary and record the listener, run ID, boundary pair, and result; every boundary must have no obvious gap, corruption, or repeated audio. |
| K5 | Before the Stop boundary, require at least one same-run matching `segment_event=acked` while recorder and UI evidence both remain Recording, with no stop or error transition. Repeat while display and upload work are concurrent for B5. |
| K6 | Filter current-run finalize/ACK records and verify each structured `pending_count` equals `finalized_count - acked_count`. It never exceeds 2, and the ACK event that returns it to zero has `event_monotonic_ms` no more than 15,000 ms after the same-run `session_event=stop_boundary` value. Receiver summary update times and the post-finalization `session_event=stopped` log prefix are not the event-time source. |
| K7 | On normal Wi-Fi, press Stop after at least one buffer has entered a new segment and before its full boundary. For that nonempty final partial, subtract the same-run Stop-boundary `event_monotonic_ms` from the matching ACK event value; the result is no more than 15,000 ms. |
| K8 | Before the secondary Start, inspect the device and confirm no pending WAV, canonical or temporary sidecar, or upload/cleanup reservation remains. While recording, wait for the same-run event counts to show `pending_count == 0`, disconnect Wi-Fi for 60 continuous seconds, and verify recording continues. After reconnection, the same formula must reach zero within 60 seconds while capture is still active. Record disconnect/reconnect times, every pending transition, drain time, ordered receiver artifacts, and the boundary-continuity result. |
| K9 | During the primary run, let the screen sleep, double-tap once, and verify no Start or Stop action occurs. After the 200 ms UI refresh, the awake screen must still show Recording and counts equal the latest same-run structured uploaded/pending counts. |

At 64 KB/s of real-time PCM production, K8 requires roughly **128 KB/s before
protocol overhead**, about **2× real time**, to clear a 60-second backlog while
another 60 seconds is recorded. This catch-up test is intentionally stronger
than E8's unimpeded per-segment close-to-ACK limit.

Targeted storage-safety evidence must also show that an active WAV is never
posted; Start is rejected while upload or ACK cleanup owns the namespace and
succeeds after cleanup; HTTP failure preserves the WAV and canonical sidecar;
a reboot resumes a closed segment; and a valid temporary sidecar is promoted.
After review and separate authorization on a board whose pending audio may be
destroyed, explicitly run `idf.py storage-flash` once to convert/provision the
empty wear-levelled FATFS volume and confirm it mounts. Then create a pending
finalized segment, run ordinary `idf.py flash`, reboot, and verify that storage
survives and recovery uploads it. Separately inject a mount failure without
running the destructive target; require the visible startup error and compare
the storage partition before and after to prove it was unchanged.

With the priority-7 capture/priority-5 writer topology, inspect the live
application task priorities and repeat K4, K5, and K9 under concurrent display,
rotation, and upload load.
For G7/G9, physically Stop with work pending and require `Stopped · uploading
N` while ACKs remain. When an ACK reduces `pending_count` to zero but artifacts
or a reservation remain, require `Stopped · finalizing`, not Complete. Only
after the matching `segment_event=segment_cleanup_complete` and an empty
artifact/reservation inspection may `Complete · N segments uploaded` and Start
become available. Repeat once with Wi-Fi lost after Complete and require the
lifecycle to remain Complete while Start stays disabled. Reconnect, start the
next session successfully, and require fresh zeroed current-session counts with
no stale upload-error latch. The source progression is implemented; this board
procedure remains unverified.

K1-K9 are necessary but are not sufficient by themselves. No software-only
result can mark the demo Complete: every A1-J5 requirement needs its applicable
evidence and every K1-K9 condition needs physical-board evidence.

## 12. Current implementation status and known gaps

The overall demo remains **Partial / Unverified**. The bounded uploader
snapshot correction is **Implemented / Unverified**. The preceding diagnostic
run supports the experiment but does not physically verify the changed code or
provide a new E8, K6, B5, or J5 pass.

| Area | Status | Evidence or gap |
| --- | --- | --- |
| Board, display, microphone/I2S, wear-levelled FATFS initialization | **Implemented / Unverified** | Socket-diagnostic run `esp32s3-dev-489208792` had no Wi-Fi disconnect, panic, or reset from Start through final cleanup and reported zero gaps/overflows, but it predates the snapshot correction and did not establish B5 or K9. |
| PSRAM ring and writer startup | **Implemented / Unverified** | The post-label run exercised the 4 MiB ring and priority-5 writer across ten segments; ring high-water was 21/1,024 and mean full cadence was 10.042250 seconds. Complete live-task evidence remains unavailable. |
| PCM WAV creation, Stop boundary, and nominal 10-second rotation | **Implemented / Unverified** | The post-label run produced nine 10.048-second full segments plus one 9.024-second operator-Stop partial, exact receiver indexes 1 through 10, a 6 ms device/receiver duration difference, and passing K4 listening. The Stop was materially late under the run-specific instruction; exact sample-level F8 behavior remains unverified. |
| STA Wi-Fi, status, and Start gate | **Implemented / Unverified** | Event-driven connection/reconnect and both Start command layers remain implemented. E3 passed through observed post-flash Connecting-disabled then Connected/Ready-enabled states; G3 remains Not Established because the controlled Offline presentation was not observed. |
| Capture priority / B5 | **Implemented / Unverified** | Static configured/requested ordering remains correct. Socket-diagnostic run `esp32s3-dev-489208792` passed K4 and K5 with zero terminal gap/overflow counters while uploads overlapped recording, but it did not include the required live-task proof and predates the added PSRAM allocation. B5 remains Not Established and is a mandatory snapshot-regression gate. |
| Storage/ring failure / F6 | **Implemented / Unverified** | Source behavior and historical storage-exhaustion support remain, but the post-label run stopped before storage exhaustion and does not establish F6. Wider board fault coverage remains unverified. |
| Sequential upload and closed-file isolation | **Implemented / Unverified** | One worker delivered and cleaned exact retry-zero FIFO indexes 1 through 8 in `esp32s3-dev-489208792`; E7 passed. The snapshot path retains lowest-index selection and active-WAV exclusion, but oversized-file retention and retry reload still need physical fault testing. |
| E8 uploader diagnostics and snapshot | **Implemented / Unverified** | Historical run `esp32s3-dev-130129668` remains a valid earlier-firmware E8 pass. Socket-diagnostic run `esp32s3-dev-489208792` populated every aggregate and passed only 1 of 7 full E8 samples; no call exceeded one second, but the fields do not establish broad distribution. The derived snapshot removes only the request-body FATFS reread and is not physically tested. |
| Uploader PSRAM allocation | **Implemented / Unverified** | Source allocates one derived 643,116-byte snapshot after the 4 MiB ring plus one retained 16,384-byte internal scratch, with fail-closed startup cleanup. Prior free/largest PSRAM measurements support feasibility only; allocation success, fragmentation, and remaining headroom are unverified. |
| Finalized retention / F1 | **Partial / Unverified** | Socket-diagnostic run `esp32s3-dev-489208792` gives qualified run-scoped support: every finalized index 1 through 8 remained until matching ACK and cleanup. The prior panic-reboot result still leaves pre-ACK reboot readability and filesystem/power-loss durability incomplete. |
| ACK-driven deletion / F2 | **Implemented** | Matching ACK invokes WAV-first sidecar cleanup; the socket-diagnostic run emitted exact cleanup-complete indexes 1 through 8 and F2 passed. Cleanup-failure retry without reposting remains statically implemented but physically untested. |
| Retry metadata and interrupted commit recovery | **Implemented / Unverified** | Canonical metadata is write-once, retries update RAM/headers, and a valid temporary sidecar can be promoted; failure/reboot behavior needs physical proof. |
| Reboot/no-discard durability / F3/F5 | **Partial / Unverified** | The socket-diagnostic run gives qualified run-scoped F5 no-loss support through exact indexes 1 through 8. Scanning/recovery and non-formatting mount failure exist, but recovery/fault injection was out of scope and wider power-loss/filesystem durability plus F3 remain unresolved. |
| Sixty-second outage capacity / F7 | **Partial / Unverified** | The checkpoint's empty FATFS reported `7,237,632` usable free bytes, passing the `5,210,464`-byte K8 precondition. The 60-second outage/catch-up run is explicitly deferred and was not performed. |
| Lifecycle evidence | **Implemented / Unverified** | Socket-diagnostic run `esp32s3-dev-489208792` passed E5, E7, F2, K2-K5, K7, uploader stack, and socket invariants; F1/F5 passed only with run-scoped qualification. It failed E8, K6, and safe bounded backlog. B5, K1, K8, K9, recovery/fault injection, second session, and overall completion remain Not Established or out of scope. |
| Minimal receiver | **Implemented** | Route, fail-closed token validation, idempotence, artifacts, summaries, conflict handling, and the injective/path-safe run-directory mapping with exact identity and length checks are receiver-tested. |
| Start/Stop-only interface | **Implemented** | No Play or local playback path remains. |
| Wi-Fi status and upload counts | **Implemented / Unverified** | E3 and G4 passed in the post-label run. Connecting/Connected, Recording, stopped-uploading counts, and final 10/0 counts were observed; controlled Offline was not, and G3/G5 remain Not Established. |
| Upload error status | **Implemented / Unverified** | `Upload error` was observed after Stop and absent after final drain, while exact-identity source behavior remains implemented. Continuous visual persistence through the matching ACK was not observed and the fault matrix was unrun, so E9/G5 remain Not Established. |
| Post-Stop progression / G6/G7 | **Implemented / Unverified** | `Stopped · uploading 10` and later Complete 10/0 were observed. Exact ACK/cleanup events plus the firmware's authoritative Complete gate give run-scoped G7 support, not an independent namespace inspection. `Stopped · finalizing` was not observed, so G6 remains Not Established. |
| Second-session storage safety / G9 | **Implemented / Unverified** | Source gates remain implemented. The second session was not run because the post-label run's explicit authorization conditions failed, not because of a general clean-primary rule; G9 remains Not Established. |
| Firmware run identity / H2 | **Partial** | The boot-relative run ID distinguishes Starts within one boot but is not guaranteed unique across reboot. |
| Receiver run namespace / H3 | **Implemented** | Canonical lowercase IDs remain compatible; every other accepted exact UTF-8 ID has a disjoint hex directory, with alias/path/case tests. |
| Completion UI | **Implemented / Unverified** | The post-label run observed Complete only after exact ACK and cleanup events, providing run-scoped G7 support without treating session Complete as A2 demo completion. G6/G9 transitions remain incomplete. |
| Configuration and secret handling | **Partial** | Receiver token enforcement fails closed and local `sdkconfig` is ignored, but the configured SSID is currently logged. |
| Display sleep and double-tap wake | **Implemented / Unverified** | Code preserves session state, but the controlled K9 double-tap/count procedure was not performed in the post-label run and K9 remains Not Established. |
| A1-J5 plus K1-K9 completion gate | **Partial / Unverified** | Normative gaps remain and no complete physical-board K evidence set is recorded; the demo must not be declared complete. |

## 13. Key tradeoffs

| Choice | Demo benefit | Accepted cost |
| --- | --- | --- |
| HTTP files instead of WebSockets | Playable artifacts, simple retries and debugging | Roughly one request every 10 seconds, not sample-level live latency |
| Uncompressed WAV/PCM | No codec risk and universal cloud readability | About 640 KB per nominal segment |
| Nominal 10-second whole-buffer segments | Frequent feedback without splitting admitted buffers | Current full segments are 10.048 seconds; may cut through words |
| Fixed 4 MiB PSRAM ring with one bounded-batch writer | Removes filesystem latency from priority-7 capture, reduces append overhead, and absorbs ordinary uploader contention | Reserves 4 MiB for the demo and may wait for up to 8 published slots during recording |
| One sequential uploader with advisory wake queue | Authoritative lowest-index ordering and simple ownership | No parallel upload acceleration |
| One bounded task-lifetime uploader snapshot | Removes the measured request-body FATFS reread while preserving the internal-buffer socket path | Reserves 643,116 bytes of PSRAM at the current configuration; allocation/headroom and throughput need physical verification |
| Wear-levelled FATFS plus metadata sidecars | Reboot-visible queue, two FAT copies, and a bounded 60-second budget without another service | Conversion is destructive; usable-space boot proof, power-loss evidence, and K8 remain |
| Filesystem FastAPI receiver | Easy inspection and playback | One-device demo only; no production retention or scaling |
| Shared demo token | Minimal access boundary | Not user authentication or production security |

## Appendix A. Spec-to-design traceability

The spec owns the requirement text. This appendix maps every agreed ID to its
primary design section and current evidence; it does not create new
requirements.

| IDs | Primary design location | Current status |
| --- | --- | --- |
| A1, A2 | Sections 2, 3, 11 | Explicit Start/Stop and session-level lifecycle are implemented; session Complete is not overall demo completion, and end-to-end proof remains incomplete |
| A3, A5 | Sections 1, 13 | Implemented as scope guardrails |
| A4 | Sections 1, 2, 11 | Supported board completed the corrected FATFS capture/upload run; remaining acceptance evidence is incomplete |
| B1, B3, B4 | Sections 4, 11 | Historical corrected-run listening remains preserved; socket-diagnostic run `esp32s3-dev-489208792` also passed K4 with no operator findings, and the stereo PCM path remains |
| B2 | Sections 1, 4, 6 | Implemented 16 kHz, PCM16, two-channel path |
| B5 | Sections 4, 5, 9, 11, 12 | Configured/requested source ordering remains implemented. Socket-diagnostic run `esp32s3-dev-489208792` had zero terminal gap/overflow counts and passed K4/K5 under upload load, but it lacks live-task proof and predates the snapshot allocation; B5 remains a mandatory Not Established regression gate |
| B6, B7 | Sections 4, 9, 11 | Historical evidence remains preserved, and socket-diagnostic K4 listening reported no findings across the exact ordered run; exact sample-level F8 proof remains open |
| B8 | Sections 1, 13 | Implemented by absence of DSP |
| C1, C5 | Sections 1, 4, 13 | Implemented uncompressed first proof |
| C2, C3, C4 | Sections 1, 13 | Future gates only; no codec is present |
| D1, D8 | Sections 4, 10 | Nominal whole-buffer target remains implemented; the post-label run produced nine full 10.048-second/643,072-byte segments at 10.042250-second mean cadence |
| D2, D3, D5, D7 | Sections 4, 11 | FIFO writer lifecycle and unchanged duration decision are implemented; the post-label run retained exact order and passed K4 boundary listening |
| D4 | Sections 4, 5, 9 | Closed-only durability, strict validation, and reservations implemented; physical active/unfinished-WAV exclusion unverified |
| D6 | Sections 4, 6, 8 | The post-label operator Stop produced and delivered nonempty 9.024-second/577,536-byte final partial index 10; its late procedural timing does not establish exact sample-level admission-boundary behavior |
| E1, E2 | Sections 5, 10 | Implemented STA auto-connect configuration |
| E3 | Sections 3, 5, 12 | Implemented/unverified overall; post-label observation passed E3 with Connecting/Start-disabled followed by Connected/Ready/Start-enabled |
| E4, E5, E7 | Sections 4, 5, 8, 9 | Socket-diagnostic run `esp32s3-dev-489208792` passed E5 and E7 with ACKs during continued recording and exact FIFO indexes 1..8. E4 outage behavior remains unverified and K8 is unrun |
| E9 | Sections 3, 4, 5, 8, 11 | Exact-identity retry/error source paths remain implemented. The post-label run visually showed `Upload error` after Stop and no error after drain, but persistence through the exact ACK was not continuously observed and the fault matrix was unrun; E9 remains Not Established |
| E6 | Sections 2, 6 | Implemented HTTP POST only |
| E8 | Sections 4, 5, 11, 12 | Historical run `esp32s3-dev-130129668` passed for earlier firmware. Socket-diagnostic run `esp32s3-dev-489208792` populated every bounded per-call aggregate but passed only 1 of 7 full segments; the snapshot correction is Implemented / Unverified and is not an E8 pass claim |
| E10 | Sections 2, 10 | Same-LAN HTTP implemented; public use requires HTTPS |
| F1 | Sections 4, 6, 8, 12 | Partial/unverified; the socket-diagnostic run provides only qualified run-scoped retention support for exact indexes 1..8 through ACK and cleanup, while wider power-loss durability remains incomplete |
| F2 | Sections 6, 8, 12 | Implemented WAV-first acknowledgment-driven cleanup; socket-diagnostic exact cleanup indexes 1..8 pass F2, while cleanup-failure retry remains physically untested |
| F3 | Sections 5, 8, 12 | Partial/unverified; canonical/tmp recovery and non-formatting FATFS mount failure exist, but the observed post-panic zero-free-space state and failed SHA leave filesystem-wide corruption recovery unresolved |
| F4 | Section 8 | Intentional demo limitation |
| F5 | Sections 4, 5, 8, 12 | Partial/unverified; the socket-diagnostic run provides only qualified run-scoped no-loss support for indexes 1..8, while observed post-panic FATFS corruption leaves wider power-loss/filesystem preservation incomplete |
| F6 | Sections 8, 12 | Implemented/unverified; historical `esp32s3-dev-430086770` provides qualified storage-exhaustion support, but the post-label run did not exercise exhaustion and F6 is Not Established there |
| F7 | Sections 8, 11, 12 | Partial/unverified; the FATFS boot usable-space precondition passed at 7,237,632 bytes, but K8's 60-second outage/catch-up run is deferred and remains unrun |
| F8 | Sections 3, 4, 8 | Exact mutex-protected PSRAM publication boundary, writer drain, discard-only I2S, and non-LVGL Stop command path are implemented; Stop/final-partial timing has physical support, while exact sample evidence remains incomplete |
| G1, G2 | Sections 3, 12 | Implemented Start/Stop only; playback absent |
| G3 | Sections 3, 5, 11, 12 | Connecting and Connected were observed post-label, but controlled Offline presentation was not; G3 remains Not Established |
| G5 | Sections 3, 5, 11, 12 | Counts and a natural `Upload error` were observed, but continuous persistence through the matching ACK was not; G5 remains Not Established |
| G6, G7 | Sections 3, 5, 11, 12 | Stopped-uploading and later Complete were observed. Exact ACK/cleanup events plus the firmware's authoritative Complete gate give run-scoped G7 support, not an independent namespace inspection; unobserved `Stopped · finalizing` leaves G6 Not Established |
| G4, G8 | Sections 3, 12 | G4 passed through observed Recording. The controlled sleep/double-tap/count procedure was not run, so G8's source remains unverified and K9 is Not Established |
| G9 | Sections 3, 8, 11, 12 | Source gates remain implemented/unverified. The conditional second session was unrun because its run-specific authorization conditions failed; no general clean-primary rule is inferred |
| H1, H7, H8, H9 | Sections 1, 7 | Implemented minimal one-device receiver scope |
| H2 | Sections 4, 8, 12 | Partial; boot-relative firmware identity is unique only within one boot |
| H3 | Sections 6, 7, 11, 12 | Segment indexing and injective path-safe receiver run namespaces are implemented/tested; H2's firmware identity gap is separate |
| H4, H5, H6 | Sections 6, 7, 11 | Implemented and receiver-tested, including exact original run identity, alias/path containment, and diagnostic-only checksum conflicts without duplicate/replaced audio |
| I1, I2 | Section 10 | Implemented local ESP-IDF configuration; no provisioning UI |
| I3 | Sections 10, 12 | Partial; tokens are fail-closed and not logged, but the configured SSID is logged |
| I4 | Sections 6, 10, 11 | Implemented demo-token boundary with fail-closed receiver tests |
| I5, I6 | Sections 3, 4, 8 | Explicit Start/Stop plus awake Recording/local-recording presentation are implemented; corrected-run Stop/final-partial delivery has physical support, while exact publication-boundary and new-UI evidence remain incomplete |
| I7, I8 | Sections 7, 10 | Implemented raw-audio/manual-retention demo boundary |
| J1, J2, J3, J5 | Sections 1, 5, 9, 13 | Fixed scope constraints; measured recording-correlated uploader cost authorizes the bounded snapshot experiment under J5. Its single derived allocation adds no task, protocol, queue, or broader memory/power architecture, but J5 remains unverified pending physical allocation/headroom and B5 regression evidence |
| J4 | Sections 5, 11 | Socket-diagnostic run `esp32s3-dev-489208792` supplies physical microphone, Wi-Fi, and concurrent ACK/upload evidence, but B5 remained Not Established and E8/K6 failed; wider hardware acceptance remains incomplete |
| K1, K2, K3, K4 | Section 11 | Socket-diagnostic run `esp32s3-dev-489208792` did not establish K1; it passed K2 and K3 with exact indexes 1..8 and passed K4 with no operator findings |
| K5, K6, K7 | Sections 5, 8, 11 | Socket-diagnostic K5 and K7 passed. K6 failed because pending reached 3 before the late Stop and peaked at 4, although it returned to zero 7.745 seconds after Stop and cleanup completed at 8.063 seconds |
| K8 | Sections 5, 8, 11, 12 | The usable-space precondition passed at 7,237,632 bytes; the separate 60-second outage/catch-up run is explicitly deferred, unrun, and unverified |
| K9 | Sections 3, 11, 12 | Wake path and synchronized change-sensitive state/count refresh are implemented, but the controlled post-label procedure was not performed; K9 remains Not Established |
