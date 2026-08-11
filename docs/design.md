# ESP32 Device-to-Cloud Audio Demo Design

> **Status:** v1 · Partially implemented
> **Date:** 2026-08-06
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
counts; the exact active-session segment targeted by the sequential uploader;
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
counts, button gates, display sleep, and double-tap wake. The label guard is
implemented and was loaded in failed runs `esp32s3-dev-498737775` and
`esp32s3-dev-489208792` and in the successful prior exact-`466c826` primary run
`esp32s3-dev-273453801`. That prior run also contained the change-sensitive
LVGL labels, but it does not isolate them as causal. Redundant invalidation is
therefore not established as the reason for the improvement, and any smaller
LVGL contribution remains unresolved. The socket diagnostic and that prior run's
bounded per-write conclusions are adjudicated in Section 5.

The lifecycle source paths compile. Historical pre-label run
`esp32s3-dev-430086770` ended automatically on storage exhaustion, and
post-label rerun `esp32s3-dev-498737775` preserved its original failed-primary
adjudication: Stop was materially late under that run's safety instruction and
no ACK preceded Stop. The prior exact-`466c826` primary then physically passed
E3, G4, G7 run-scoped, G8/K9, and K1-K7 while exercising post-flash Connecting/Ready,
Recording with correct counts, sleep/double-tap wake, stopped drain, and
cleanup-gated Complete. A distinct second Start after Complete reset the
current-session counts and passed G9 run-scoped. Controlled Offline presentation
(G3), the E9/G5 injected-failure and persistence matrix, and the G6
`Stopped · finalizing` visual transition remain Not Established. Session
Complete still is not the A2 overall demo-completion claim.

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
On reboot, the recovery scanner applies the same classification narrowly to a
bare exact-name WAV: only when neither metadata form exists, `stat()` succeeds,
and the length is exactly zero does it remove the interrupted active
placeholder. It preserves every nonzero or size-ambiguous bare WAV. The
recorder then performs the normal startup namespace scan; this cleanup
neither uploads the entry nor increments finalized, pending, ACK, or cleanup
evidence counts.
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
are emitted only for finalized and matching-ACK events from the active run,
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
records. Historical corrected run `esp32s3-dev-130129668` retains its
whole-buffer cadence, end-to-end duration, final-partial, and K4 evidence. The
prior exact-`466c826` primary `esp32s3-dev-273453801` adds fourteen full
10.048-second segments plus one nonempty 512 ms partial, exact ordered indexes `1..15`, a
4 ms device/receiver duration difference, ring high-water `22/1,024`, zero
terminal gaps or storage overflows, and K4 operator result `No findings` across
all 14 boundaries. This passes that prior run's B1/B3/B4/B6/B7 listening and
continuity observations and strengthens D1-D3/D5-D6/D8 and F8 support. Exact
sample-level F8 admission-boundary proof, filesystem/power-loss durability,
and B5's complete loaded live-task/`swdraw` procedure were open at that
checkpoint; the later exact-`0b080e55` run establishes B5. The prior run is not
a broader lifecycle- or demo-complete claim.

## 5. Wi-Fi and sequential uploader

### Wi-Fi power-save A/B — Completed / Rejected

The August 7 exact-current physical runs showed long HTTP-body write stalls
while association remained up. The approved J5 diagnostic therefore compared
ESP-IDF 6.0.2's default `WIFI_PS_MIN_MODEM` with explicit `WIFI_PS_NONE` as the
sole firmware variable. Both August 10 arms used USB power with the same board,
access point, receiver endpoint, placement, and target duration. No IP, SSID,
access-point, router, host-network, storage, segment, uploader, retry, timeout,
or task-priority setting changed. Boot evidence confirmed power-management type
1 for the baseline and type 0 plus the explicit experimental log for the
candidate.

| Physical result | Default `MIN_MODEM` | Experimental `NONE` |
| --- | ---: | ---: |
| Session duration | `1,830.646 s` | `1,842.811 s` |
| Full segments / final partial | `182 / 1.920 s` | `183 / 4.032 s` |
| E8 full segments passing | `160/182` | `173/183` |
| E8 failures | `22` | `10` |
| Finalize-to-ACK median / p95 / maximum | `3.648 / 24.266 / 37.756 s` | `3.674 / 11.646 / 27.012 s` |
| Maximum single socket write | `32.368 s` | `22.294 s` |
| Derived pending peak | `4` | `3` |
| Terminal pending zero after Stop | `3.692 s` | `1.695 s` |
| Final-partial ACK after Stop | `3.692 s` | `1.695 s` |

Both arms retained exact indexes and all receiver artifacts, ended with zero
retry, local-gap, storage-overflow, I2S-error, or recording-period disconnect
events, and kept the receiver reachable in every one-second in-session host
probe. Those probes establish host-to-receiver availability, not board-path
reachability. Both final partials passed K7. Both arms failed E8 and K6; the
candidate still contained a `22.294 s` synchronous socket write and never
exercised the existing failure retry path because every slow request eventually
returned `ESP_OK`.

`WIFI_PS_NONE` reduced the observed severe tail in this one sequential
comparison, but its median finalize-to-ACK time was flat, its socket-total p95
worsened from `3.306 s` to `3.866 s`, and socket writes over one second rose
from 21 to 35. One arm per mode cannot establish causality, and the candidate
did not satisfy its adoption gate. Explicit `WIFI_PS_NONE` is therefore **not
adopted**. The accepted firmware makes no `esp_wifi_set_ps()` call and retains
ESP-IDF's default `WIFI_PS_MIN_MODEM`; E8 and K6 remain open for a deterministic
bounded slow-operation/retry correction.

### Bounded transport no-progress retry — Fault path verified / normal E8/K6 rejected

The approved correction keeps the existing synchronous HTTP client and single
priority-3 uploader. `esp_http_client_config_t.timeout_ms` changes from
`30,000` to `5,000`. In ESP-IDF 6.0.2 this value is applied separately to
connect and each transport poll/read/write operation. It therefore bounds one
operation that makes no progress; it does not impose a five-second whole-POST
deadline, and repeated partial writes can still make a request last longer.

A zero-length body-write result, a negative body-write result with a socket
timeout errno, a response-header no-data timeout, or an ACK-body no-data
timeout becomes `ESP_ERR_TIMEOUT`. For each selected segment, its first such
explicitly detected HTTP transport timeout uses a `1,000 ms` delay only when
`wifi_manager_is_connected()` still reports true. The uploader records that
policy in the existing one-per-attempt warning, closes and cleans up the failed
HTTP client, releases and reacquires the same path reservation, and retries the
same segment. A second timeout, any non-timeout failure, or a disconnected
state uses the existing `5,000 ms` delay. The fast path is bounded to once per
selected segment and never changes FIFO selection.

An incomplete, oversized, embedded-NUL, trailing-garbage, or non-integral-index
ACK body is rejected before identity matching, so a valid JSON prefix cannot
authorize cleanup. The retry reloads and hashes the immutable durable WAV
rather than treating the PSRAM snapshot as authoritative across attempts. The
WAV and canonical sidecar
remain untouched, retry/failure counters advance once, and the same-run/index
`Upload error` latch remains until a matching checksum-bound ACK. Cleanup and
deletion remain unreachable from the timeout path.

The exact-candidate auxiliary run `esp32s3-dev-994774787` physically verified
the body-timeout recovery path. Attempt `11.0` sent `147,456/643,116` bytes and
returned `ESP_ERR_TIMEOUT`; the warning selected
`retry_policy=connected_timeout_fast retry_delay_ms=1000`, and attempt `11.1`
began about `1,004 ms` later with the same identity. It ACKed and cleaned once
before the FIFO advanced. Capture continued, all exact indexes `1..20` and
receiver checksums passed, the retry count was one, gap/overflow counts were
zero, and the `2.304 s` final partial ACKed `14.289 s` after Stop. K3 differed
by `54 ms`. This establishes fault-path retention, retry, FIFO ordering, and
terminal drain; visual `Upload error`, repeated/offline timeout policy, K4,
K8, and the clean normal-network gate remain unverified.

It does **not** establish a strict five-second public-call bound or solve
E8/K6. The controlled run observed successful or timed-out public write calls
lasting `8.231-10.285 s`. After receiver reachability recovered, segment 15
still took `25.137 s` while 102 consecutive host probes returned HTTP 200.
Only `9/19` full segments met E8 in this intentionally impaired run, and
pending peaked at five. The correction is therefore fault-path verified but
provisional until a clean 30-minute normal-Wi-Fi run passes E8 and K6.

The subsequent non-impaired normal-Wi-Fi run `esp32s3-dev-261994791`
conclusively rejected that provisional latency claim before the planned
30-minute duration. The operator began at Ready / Connected / Uploaded 0 /
Pending 0 and stopped after `791.926 s`, once E8 and K6 had already failed. The
run produced 78 full 10.048-second segments plus one nonempty 8.192-second
partial. Its full-segment finalize-to-ACK distribution was `2.548 s` minimum,
`4.340 s` median, `17.818 s` p90, `24.187 s` p95, and `27.526 s` maximum.
Segments 57 through 65 failed E8, leaving `69/78` passes, and derived pending
peaked at three.

The sole failed attempt was segment 57 retry zero. It returned
`ESP_ERR_TIMEOUT` after `13.106 s`; its one public body-write call returned
zero bytes after `10.602 s`. Retry one began after the implemented one-second
fast delay and retained the same run/index, but its successful request still
contained a `10.435 s` public write and completed only after `14.479 s`.
Segment 57 ACKed `27.526 s` after finalization, and the FIFO backlog caused the
following eight full segments to fail E8. There was no recording-period Wi-Fi
disconnect, reset, panic, I2S, writer, finalization, gap, or overflow evidence;
all 795 in-run host-to-receiver probes were HTTP 200. This isolates the
observed result as associated upload-path latency rather than receiver outage
or capture loss.

Retention and terminal behavior passed. Exact receiver indexes `1..79`, all
WAV sizes/headers/metadata/SHA-256 values, and the ordered PCM concatenation
validated. Receiver audio was `791.936 s`, a `10 ms` difference from the device
session. Pending was zero before Stop; the 8.192-second partial ACKed `2.698 s`
after Stop and cleaned once at `2.991 s`. K7 passed, while E8 and K6 failed.
Receiver `proof_pass=true` is artifact-integrity evidence only. The run ended
after 13 minutes because the failure was irreversible, so it rejects this
candidate but does not establish a completed 30-minute soak.

The current five-second build is retained as a safe same-identity retry and
presentation fallback, not as an accepted E8/K6 correction or a Wi-Fi fix. A
two-second value is not implied by this result: retry one's `10.435 s`
successful write could instead become a second timeout followed by the slower
standard delay. Testing that value would require a new idea/spec/design
experimental decision. A strict aggregate deadline would require wider
transport ownership than the current synchronous client and is deferred beyond
the presentation.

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
only as a wake hint. It waits up to 15 seconds for Wi-Fi and uses the
implemented 5-second per-operation HTTP no-progress timeout. The first detected
timeout for one selected segment waits 1 second when Wi-Fi still reports
Connected; repeated timeouts, other failures, and offline states wait 5
seconds. After either a queue receive or a one-second timeout, the worker scans
the union of WAV, canonical metadata, and temporary-metadata names and selects
the lowest pending index. Queue overflow is nonfatal because the durable
filesystem scan remains authoritative; a later queued identity never bypasses
an earlier durable one.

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

Each failed-attempt warning also records `retry_delay_ms` and `retry_policy`.
`connected_timeout_fast` means the one permitted 1-second connected-timeout
retry for that selected segment; `standard` means 5 seconds. The preceding
aggregate record uses `result=ESP_ERR_TIMEOUT`; a body timeout also has a
nonzero failed-call ordinal and `socket_write_last_return=0`. Response-header
and ACK-body timeout warnings identify their stage without per-write logging.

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
lifecycle decision. The fields were physically populated for all eight
successful retry-zero attempts in diagnostic run `esp32s3-dev-489208792` and
all 22 successful retry-zero attempts across the prior exact-`466c826` primary
and secondary runs `esp32s3-dev-273453801` and `esp32s3-dev-520476772`. The
prior exact-`466c826` primary
physically passed the successful snapshot transfer path, including full and
partial request sizing, write/completed-byte accounting, and zero request-body
FATFS reread. No attempt exercised a negative return, so negative-return
`errno` preservation remains **Not Exercised**; retry reload, failure ordinals,
and other induced failure behavior also remain unexercised.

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
allocation, second task, queue, protocol, or fallback path is added. The
correction is implemented and physically passed E8, K6, and J5 for this
bounded, measurement-authorized snapshot change in the prior exact-`466c826`
primary run `esp32s3-dev-273453801`. Both the 16,384-byte scratch and
643,116-byte snapshot
allocations succeeded after the capture-critical 4 MiB ring existed. The
successful retry-zero transfer path passed physically; retry reload,
negative-return `errno` capture, failure ordinal behavior, allocation failure,
oversized-file blocking, and induced failure paths were not exercised. That
prior run did not establish B5 because it lacked complete live-task topology,
including live `swdraw` evidence. The later exact-`0b080e55` loaded regression
recorded in Section 9 supplies that census and establishes B5 for that exact
checkpoint without changing these failure-path qualifications.

Measured after uploader startup, internal free/largest heap was
`113,499 / 63,488` bytes and PSRAM free/largest was
`2,070,544 / 2,064,384` bytes; after primary Recording began those values were
`104,031 / 63,488` and `2,070,544 / 2,064,384` bytes. These measurements show
successful scratch/snapshot allocation with remaining headroom for this run.
They are not an arbitrary heap threshold or a broad memory-safety guarantee.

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
B5 was not established by this historical run because the required live
task-list inspection and combined loaded live-task/K4 procedure were not
recorded as its final B5 check.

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

### Prior exact-`466c826` PSRAM snapshot physical verification

The authoritative evidence for the prior firmware checkpoint is the package
`device-audio-segments/evidence/psram-snapshot-primary-20260806T015329Z`.
It covers an exact physical build of commit
`466c826e1d8d39e4c085639d2ac7eae9602b036a` for ESP-IDF 6.0.2 and ESP32-S3.
The ELF SHA-256 is
`9e99c809750762a0d56ef80dffadfc307c9184c19d3707dd3db1aaf390c18998`,
and the application BIN SHA-256 is
`1684c6af2c42cb115d846b11ad950729cb22f0bb947168ec7ca2066d0e85a579`.
One captured ordinary flash wrote only offsets `0x0`, `0x8000`, and `0x10000`;
no logged write occurred at storage offset `0x810000`. The no-second-flash
statement rests on sanitized provenance/operator attestation together with
that single captured flash action, rather than on the expanded flash log alone.
The sanitized manifest contains 79 entries, verifies fully, and has SHA-256
`cb12e765c1f3237a3a67c49cf861ea2c412389baf9879a8e29a00364f412583a`.

#### Prior exact-`466c826` primary normal-Wi-Fi run

The prior exact-`466c826` primary run `esp32s3-dev-273453801` recorded for
`141,180 ms`. Receiver PCM
duration was `141,184 ms`, a `4 ms` difference. It produced fourteen full
10.048-second segments and one nonempty 512 ms partial. Device finalize,
matching-ACK, cleanup, receiver WAV, per-segment receiver-summary, and terminal
receiver-summary indexes were independently exactly `1..15`, with zero missing,
duplicate, reordered, or checksum-invalid artifacts.

All fourteen full segments passed E8. Finalize-to-matching-ACK latency had
`2,808 / 4,079.786 / 7,495 ms` minimum/mean/maximum. Derived pending count
matched every structured transition, peaked at 2, reached zero `8,845 ms`
after Stop, and reached final cleanup `9,116 ms` after Stop. The nonempty final
partial received its matching ACK at that same `8,845 ms` Stop-relative point.
Uploader minimum free stack was `4,188` bytes, ring high-water was
`22/1,024`, and terminal local-gap and storage-overflow counts were both zero.

No recording-through-cleanup Wi-Fi disconnect, panic, reset/reboot, retry,
capture failure, writer failure, or allocation failure was observed. All 5,417
sampled receiver-reachability probes across the evidence capture passed; this
is strong sampled reachability evidence, not a claim of literal continuous
reachability at every instant. Closed-segment ACKs overlapped continued capture,
and exact FIFO order was retained. The operator listened across all 14 ordered
boundaries and reported exactly `No findings`. K1-K7 and K9 passed for the
primary run.

The display passed the controlled sleep/wake procedure: while Recording it
slept, one double-tap woke it without a Start or Stop action, and the refreshed
Recording screen showed the structured Uploaded/Pending counts `7/0`. The
primary later reached cleanup-gated Complete `15/0` with Start enabled and no
error. This passes G4, G7 run-scoped, and G8/K9; controlled Offline presentation
for the incomplete G3 requirement and the intermediate G6
`Stopped · finalizing` presentation were not exercised.

#### Snapshot transfer boundary and causal comparison

Every full WAV and request body was exactly `643,116` bytes. Every full request
used 40 top-level writes, completed exactly `643,116` bytes, and reported
request-body `wav_fread_total_us=0`. The `32,812`-byte final partial used three
writes and completed exactly `32,812` bytes, also with zero request-body FATFS
reread. Both the task-lifetime scratch and snapshot allocations succeeded with
the measured headroom recorded above. Across primary and secondary runs, all
22 POST attempts succeeded on retry 0.

The successful retry-zero snapshot transfer path passed physically. Retry
reload, negative-return `errno` capture, failure ordinal behavior, allocation
failure, oversized-file blocking, and induced failure paths were not exercised.
This is not a verified software guarantee for those unexercised paths and is
not a broad claim that the implementation is memory safe or meets every
operational requirement.

The direct before/after comparison is:

| Measurement | Diagnostic `esp32s3-dev-489208792` | Prior exact-`466c826` primary full segments |
| --- | ---: | ---: |
| E8 samples passing | `1/7` | `14/14` |
| Mean finalize-to-ACK latency | `18.120571 s` | `4.079786 s` |
| Mean sole load/hash/PSRAM-copy stage | Not applicable; the older path reread the body | `1.750184 s` |
| Mean request-body FATFS reread | `3.248594 s` | `0 s` |
| Mean socket-write time | `1.979499 s` | `2.174765 s` |
| Mean total attempt | `10.111888 s` | `5.015996 s` |
| Pending peak | `4` | `2` |

Eliminating the second FATFS request-body pass was a material proximate
correction for the observed normal-Wi-Fi backlog. The comparison does not
isolate a deeper FATFS-lock, scheduler, RF, TCP-window, receiver-backpressure,
LVGL, or network-stack root cause. Socket work remained material: primary
indexes 5 and 6 each contained one top-level write over one second,
approximately `1.523 s` and `1.502 s`. The run therefore was not free of socket
stalls, and the complete improvement cannot be attributed to one proven
low-level cause. The successful firmware also contained the change-sensitive
LVGL labels, but this run does not isolate them as causal.

Twenty-two device-serial
`HTTP_HEADER: Buffer length is small to fit all the headers` error-severity
messages occurred, one per successful POST. They were device/ESP-IDF
header-generation log noise, not receiver parsing, and no delivery impact was
observed; broader significance is not established. The evidence monitor's
`SAFETY_STOP` classification was a tooling false positive caused by matching
`storage_overflow_count=0` after Stop. It was not a device Stop or recording
interruption. Both artifacts remain in the sealed evidence.

#### Prior exact-`466c826` secondary session and remaining gate boundaries

The prior exact-`466c826` secondary run `esp32s3-dev-520476772` began only
after the primary reached Complete. It used a distinct run ID, reset the
current-session counts, and
produced exact indexes `1..7` without collision, corruption, loss, or
reordering. Its six full segments passed E8 at `3.212-3.590 s`, with a
`3.450 s` mean. It drained and reached Complete `7/0`.

G9 passes run-scoped through the observed second Start after Complete plus the
existing static Start gate. No operator attempt to Start before Complete was
made. The requested few-second/index-1-only procedure failed because
interaction latency allowed indexes `1..7`; index-1-only is neither a G9 nor a
spec requirement and does not require a rerun. Sealed `gate-results.json`
omits G9 while `final-report.sanitized.md` and
`second-session-results.sanitized.json` record it. This is a sealed-package
reporting inconsistency; evidence was not edited. The stronger pre-Complete
rejection and Wi-Fi-lost-after-Complete procedures were not physically
exercised.

For the prior exact-`466c826` physical checkpoint, E3, E5, E7, and E8 pass;
J5 passes for this bounded, measurement-authorized correction; J4 passes with
qualification; G4 passes;
G7 passes run-scoped; G8/K9 pass; G9 passes run-scoped; and K1-K7 plus K9 pass.
At that checkpoint B5 was Not Established because the physical run lacked
complete live-task topology, including live `swdraw` evidence. K8 remains Not
Established and explicitly deferred.
E9 and the G5 retry/error path remain Not Established;
the G5 count presentation has support, but the complete requirement does not.
G6 remains Not Established, and G3 remains incomplete because controlled
Offline presentation was not exercised.

F1 and F5 remain globally **Partial / Unverified**, with stronger qualified
run-scoped retention/no-loss support. F2 is implemented and physically passed
through exact ACK-driven cleanup. F3 remains **Partial / Unverified**; F4 is an
intentional contract limitation. F6 remains **Implemented / Unverified** with
historical qualified storage-exhaustion support and was not exercised here.
F7 remains **Partial / Unverified**: its capacity precondition passed, but K8
is unrun. F8 remains **Implemented / Unverified**: prior exact-`466c826`
Stop/final-partial evidence exists, while exact sample-level admission-boundary proof is
incomplete. H2 remains Partial because distinct same-boot run IDs do not prove
uniqueness across reboot. These bounded results do not establish power-loss
durability, every A1-J5 requirement, K8, or overall demo completion; the overall
status remains **Partial / Unverified**. They are not physical evidence exact
to the census-enabled firmware content at `039d42e`, which adds the
B5 census and changes FreeRTOS trace/timer configuration. The later
exact-`0b080e55` checkpoint recorded in Section 9 supplies that loaded
B5/E8/J5/K4/K5/K9 regression while preserving the prior checkpoint as the
recorded K1-K7/K9 pass.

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
- the current device's canonical 44-byte PCM WAV header, with exact
  RIFF/data/request-body length agreement and internally consistent PCM byte
  rate, block alignment, and frame alignment;
- a complete, readable, non-empty frame payload whose byte count equals both
  the data declaration and `frame_count * channels * sample_width`; and
- equality between WAV and header sample rate, channel count, and bit depth.

Checksum equality covers only the bytes that arrived; it cannot establish that
the request contains every byte declared by its WAV header. The H4 correction
therefore validates the canonical header before artifact creation, reads the
declared frames to detect an unexpected end of file, and rejects trailing or
inconsistently declared data. The prior getter-only `wave` validation trusted
the declared frame count and could acknowledge a checksum-matching truncated
request. This correction is approved in `idea.md` and `spec.md`; implementation
is complete on the isolated receiver-fix branch, and the full receiver gate
passes 39 tests. This is receiver software evidence only; it does not change
the frozen physical-demo build or establish any board/Wi-Fi acceptance gate.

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
exact metadata identity, and empty/overlength rejection. The H4 correction
additionally covers checksum-matching truncated payloads, including the exact
half-body reproducer, contradictory RIFF/data/body lengths, inconsistent PCM
layout fields, and valid-upload regression. Every tested rejected request
leaves the receiver root empty. This receiver-side validation does not resolve
the firmware's reboot-unsafe H2 run identity.

The receiver does not concatenate, play, transcribe, analyze, retain by policy,
or expose a dashboard. Manual inspection and deletion are sufficient for this
demo.

## 8. Failure, retry, reboot, and storage behavior

| Event | Required behavior | Current status |
| --- | --- | --- |
| Brief Wi-Fi loss | Keep recording; retain and later drain closed segments. | Retry and Offline/local-recording presentation implemented; physical E4/K8 behavior remains unverified and K8 is deferred. |
| Connected upload-work or ACK failure | Preserve WAV/metadata and retry sequentially; latch the identity-bound nonterminal UI error until its matching ACK. | Implemented from SHA/file/client/HTTP/ACK work after the Wi-Fi gate. One first connected no-progress timeout uses a 1-second delay; repeated timeouts, other failures, and offline states use 5 seconds. Canonical metadata is not rewritten, pure offline waits do not latch the UI error, and physical G5/E9 failure testing is unverified. |
| Upload queue full | Preserve closed data for the authoritative lowest-index filesystem scan. | Implemented; the queue is only a wake hint, the overflow counter is incremented, and the overflow event is logged. Run `esp32s3-dev-430086770` emitted three queue-full warnings; the value 2 was an intermediate recorder-error snapshot, not the terminal count. |
| Finalized segment awaiting ACK/cleanup | Retain its WAV and complete metadata until a matching ACK; then retry acknowledgment-driven cleanup until every artifact and reservation is gone. | **Partial / Unverified (F1).** Source retention and cleanup gating exist. The prior exact-`466c826` primary `esp32s3-dev-273453801` retained, ACKed, and cleaned exact indexes `1..15`, and its secondary did the same for `1..7`, strengthening qualified run-scoped support. Historical failed-run retention remains recorded. Wider reboot, power-loss, and filesystem durability remain unresolved. |
| Matching ACK | Delete the acknowledged WAV and sidecars to release storage, then release the reservation. | **Implemented (F2).** WAV-first cleanup retries without another POST if any deletion fails; F2 physically passed through prior exact-`466c826` primary cleanup indexes `1..15` and secondary indexes `1..7`. Cleanup-failure retry without reposting remains unexercised. |
| Reboot with closed segments | Resume from persisted metadata after Wi-Fi returns. | **Partial / Unverified.** Canonical recovery and valid temporary-sidecar promotion exist, but the panic reboot in `esp32s3-dev-225302680` left FATFS reporting zero free space and segment 1 failing full-file SHA. Filesystem-wide power-loss corruption recovery is unresolved. |
| Power loss with active segment | Recovery is not required for this demo. | The active WAV is outside closed-segment durability and is never uploaded as-is. Recovery removes only a proven zero-byte exact-name placeholder with neither sidecar; every nonzero or ambiguous active artifact remains preserved for explicit local recovery. The exact August 10 zero-byte case passed an app-only-flash boot and before/after partition parse. |
| Storage reserve or PSRAM ring exhausted | Stop capture and show a visible error; never reduce quality, overwrite buffered PCM, or delete older audio. | **Implemented / Unverified (F6).** Run `esp32s3-dev-430086770` gives run-scoped physical support: FATFS reserve exhaustion halted capture visibly and all finalized audio survived through ACK cleanup. It was not clean or gap-free because B5 failed, and broader fault coverage remains unverified. |
| Stop with pending files | End session recording at the F8 lock boundary; continue discard-only I2S draining and pending uploads; show stopped until the G7 cleanup gate passes. | Recorder boundary/upload continuation and uploading/finalizing/Complete UI progression are implemented. Prior exact-`466c826` primary ACK/cleanup indexes `1..15`, pending zero, final cleanup, and observed Complete `15/0` pass G7 run-scoped. G6 remains Not Established because `Stopped · finalizing` was not visually observed. Exact sample-level F8 admission-boundary proof remains incomplete. |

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
persistence service. The prior exact-`466c826` secondary run
`esp32s3-dev-520476772` physically started
after primary Complete with a distinct run ID and reset counts, then produced,
ACKed, and cleaned exact indexes `1..7` before Complete `7/0`; G9 therefore
passes run-scoped. The operator did not attempt Start before Complete, so the
stronger pre-Complete rejection procedure remains unexercised. The requested
index-1-only stop was missed because of interaction latency, but that is not a
G9 or spec requirement. Wi-Fi-lost-after-Complete behavior also remains
unexercised.

The firmware run ID combines the configured device ID with boot-relative timer
time. It distinguishes normal Starts within one boot, but it does not guarantee
uniqueness across reboots. H2 therefore remains partial until the demo uses a
reboot-safe unique value.

An unfinished active WAV after sudden power loss is intentionally outside
audio recovery scope. The sole automatic local cleanup is an exact-name bare
WAV whose size is successfully proven to be zero; it contains no persisted PCM
and is removed without upload. A canonical sidecar with no WAV, a nonzero or
size-ambiguous WAV with no recoverable sidecar, canonical and temporary
sidecars together, or malformed metadata is ambiguous. The worker preserves
and reports such combinations rather than guessing, and Start remains blocked
for manual recovery. Startup mounts wear-levelled FATFS with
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
| Software rasterization | `swdraw` (two configured workers) | 3/3 at exact `0b080e55` | The exact-`0b080e55` physical census established two live, identity-distinct LVGL software-draw workers at current/base priority 3/3. |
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
creation attempts; static source alone cannot prove task-creation success or
live-worker existence. The exact-`0b080e55` physical census established both
live `swdraw` workers and the effective runtime topology for that checkpoint
only. A recorder mutex protects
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

On the prior exact-`466c826` physical build, both allocations and the uploader
task started successfully. After uploader startup, measured internal
free/largest heap was
`113,499 / 63,488` bytes and PSRAM free/largest was
`2,070,544 / 2,064,384` bytes; that prior primary retained the PSRAM headroom
after Recording began. All 22 primary/secondary POST attempts succeeded at
retry zero, and no allocation or capture failure was observed. This passes J5
for the bounded correction without creating a new heap threshold; it does not
verify the unexercised allocation-failure path.

### One-shot B5 firmware task census

**Established / Pass for exact `0b080e55`.** Tracked defaults enable only
`CONFIG_FREERTOS_USE_TRACE_FACILITY=y` for this measurement and explicitly
disable FreeRTOS software timers. Runtime statistics and stats-formatting
functions remain disabled; the firmware does not call `vTaskList()` or any
formatted runtime-statistics API. The existing priority-3 `defer_net` task
makes exactly one raw `uxTaskGetSystemState()` call after pending-uploader
startup and before it deletes itself. No census work occurs in capture, UI,
uploader, or a periodic path.

This diagnostic is intentionally coupled to the private ESP-IDF 6.0.2 legacy
non-SMP, two-core Xtensa implementation. Compile-time version, architecture,
SMP, core-count, `TaskStatus_t`-buffer-size, expectation-table-size, and scalar
record-size guards prevent silent reuse under a different implementation. The
diagnostic reads its start timestamp, calls private `prvTakeKernelLock()`, and
makes the single `uxTaskGetSystemState()` call. While the outer kernel lock is
still held, it examines at most the fixed 24 returned entries, maps relevant
TCB-backed names to stable expectation indexes, copies only handle identity,
task number, state, current/base priority, and the live-state result into a
bounded scalar array, and clears every original `pcTaskName`. It then releases
the outer lock and reads the end timestamp. The reported duration therefore
covers the complete outer-lock acquisition, snapshot, name canonicalization,
scalar copy, and release window, not only the raw API call.

The nested lock is valid only for this pinned implementation: the legacy
dual-core Xtensa critical section is recursive, so the internal kernel-lock
acquisitions in `uxTaskGetSystemState()` and `vTaskGetInfo()` can nest while
the outer hold prevents TCB deletion. The bounded locked window contains no
logging, heap allocation, blocking call, timer read, network, filesystem, UI,
or other I/O. After release, all classification, comparison, and logging uses
only the copied scalar records and stable expectation strings; the original
TCB-backed names are never dereferenced.

Only `eRunning`, `eReady`, `eBlocked`, and `eSuspended` are live for this
measurement. A relevant `eDeleted` or `eInvalid` record may be logged after
release as excluded, but it cannot increment a count, satisfy a priority,
contribute to capture-above-all, establish either `swdraw` identity, or
contribute to PASS. Its absence from the live count therefore produces the
ordinary measurement-only FAIL result.

The fixed storage is one 24-entry `TaskStatus_t` buffer at 36 bytes per entry,
or 864 bytes of `.bss`; one 24-entry scalar canonicalization array at 24 bytes
per entry, or 576 bytes of `.bss`; and the 128-byte expectation table in
`.flash.rodata`. Trace support adds `uxTCBNumber` and `uxTaskNumber`, two
32-bit words or 8 bytes, to every created TCB. That is per-TCB overhead, not a
fixed `.bss` allocation; no runtime-statistics counter is present.

The corrected fresh ESP-IDF 6.0.2 map reports 146,429 bytes of DIRAM, including
25,584 bytes of `.bss`, 22,646 bytes of `.data`, 97,171 bytes of `.text`, and
1,028 vector bytes. The application BIN is `0x16cd00` / 1,494,272 bytes, and
the size tool reports a 1,494,161-byte total image before BIN padding. The
identity-verifiable clean-parent `6619215` BIN is `0x16c280` / 1,491,584 bytes,
so the corrected BIN is 2,688 bytes larger. That is the only parent size
comparison claimed: the sanitized parent artifacts identity-verify the BIN,
but no matching parent map/section artifact is used here. The net difference
must not be attributed solely to the census because the corrected build also
changes the timer-service configuration and compiler/linker reachability.
These are build measurements, not physical memory-safety or J5-regression
evidence.

Rejected commit `5d5a1ef` was built as an exact clean app image but was never
flashed. Its map pulled the strong FreeRTOS `timers.c` implementation through
`event_groups.c`, and its ELF contained `prvTimerTask`, `xTimerQueue`, and a
strong `xTimerCreateTimerTask`; this accidental observer task invalidated it as
a bounded B5 census checkpoint. The corrected configuration disables software
timers canonically. The corrected map contains no `timers.c` service
implementation, and `Tmr Svc`, `xTimerQueue`, `prvTimerTask`, and
`xTimerCreateTimerTask` are absent from the ELF/map.

The post-release snapshot logs its returned count, 24-entry capacity, complete
window duration, and only relevant application records with stable name,
handle value, task number, copied state, current priority, and base priority.
Core is intentionally omitted because it is not needed for the B5 priority
verdict; stats formatting is not enabled to obtain `TaskStatus_t.xCoreID`.
The verdict requires exactly one each of `audio_capture` at 7, `lvgl` at 6,
`audio_writer` at 5, `app_cmd` at 4, `seg_upload` at 3, and `defer_net` at 3;
exactly two live identity-distinct `swdraw` tasks at 3; and zero or one live
`wifi_retry` at 3. The retained `wifi_retry` creation site is
`schedule_reconnect()` in `main/wifi_manager.c`, which already guards its
single task handle. Current and base priority must both match, and capture must
be strictly above every listed non-capture task. A zero return (including
FreeRTOS's insufficient-capacity result), any missing/extra live relevant task,
duplicate live `swdraw` identity, or priority mismatch produces only a logged
`FAIL`; it does not alter UI, Start availability, recording, network, uploader,
or task lifecycle behavior.

The first stopped B5 procedure is preserved under the ignored evidence root
containing a sanitized-manifest subset at
`device-audio-segments/evidence/b5-task-topology-20260806T043619Z`. OpenOCD and
GDB were invoked. OpenOCD detected memory protection and automatically
soft-reset the target, invalidating the live-topology procedure. The expected
application task names and two distinct `swdraw` identifiers were observed
only after that reset. Exact TCB current/base-priority mapping and the loaded
recording run were not obtained, so the invalidated debugger attempt cannot
establish B5. Cache-error and StoreProhibited records followed in a
debugger-correlated sequence, but their exact cause is not established.

The second stopped B5 procedure is preserved under the ignored evidence root
containing a sanitized-manifest subset at
`device-audio-segments/evidence/b5-task-topology-retry-20260806T061241Z`.
Opening serial capture was followed by `USB_UART_CHIP_RESET`; OpenOCD and GDB
invocation counts were both zero, no task census occurred, and this was not a
second external-debugger attempt. During the resulting device boot, `phy_init`
logged that it was saving new calibration data because of a checksum failure
or outdated calibration data. That is device-initiated PHY/NVS activity,
distinct from a host flash or storage-partition write; the log alone does not
prove that persistence succeeded. The serial-open reset procedure establishes
no task presence or absence. The later exact-`0b080e55` run used the
firmware-census replacement measurement path successfully.

Both ignored evidence roots contain sanitized-manifest subsets and private
files, including `serial.raw.log` and `PRIVATE-SHA256SUMS.local`; they must be
treated as private ignored evidence roots rather than wholly sanitized
material. Raw serial and LAN/credential metadata must remain private.

Future sanitized census evidence must alias or hash raw task-handle addresses
while preserving proof that the two `swdraw` identities are distinct. Raw
serial and LAN/credential metadata are not part of the shareable bundle.

The source-backed table establishes the configured/requested ordering, but
neither source nor the two stopped B5 procedures—one invalidated debugger
attempt and one serial-open reset procedure—established both live `swdraw`
workers or the effective runtime topology. Historical run
`esp32s3-dev-130129668`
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
preceded Stop, so that run did not establish B5. The change-sensitive label
update does not alter task priority or affinity, and its loaded presence does
not establish a B5 or E8 fix for that failed run. The prior exact-`466c826`
primary `esp32s3-dev-273453801` then passed K4/K5 under concurrent display,
capture, FATFS rotation, snapshot allocation, upload, and cleanup; ring
high-water was `22/1,024`, terminal gaps/overflows were zero, and no I2S,
recorder, writer, capture-resource, or allocation failure was observed. That
was strong loaded run-scoped support but did not itself supply the complete
live-task/`swdraw` proof.

### Exact-`0b080e55` loaded B5/E8/J5 regression

The authoritative evidence root is
`device-audio-segments/evidence/b5-e8-j5-quick-regression-20260806T084240Z`.
Its 13-entry `SHA256SUMS.sanitized` manifest defines the sanitized public
subset, verifies fully, and has SHA-256
`b0b19a580a1de530b0ecb0c7326e831122bc35cc5c1a07f63117c5605173a996`.
The checkpoint is exact commit
`0b080e55bf039d49db7b5c9baf3944a6e19e6f18`, app version `0b080e5`, and run
`esp32s3-dev-520251847`, with a `94,119 ms` session duration.

B5 is **Established / Pass for exact `0b080e55`**. The complete one-shot census
returned 16 tasks within capacity 24 in `1,648 us`. Current/base priorities
were `audio_capture` 7/7, `lvgl` 6/6, `audio_writer` 5/5, and `app_cmd` 4/4;
two live identity-distinct `swdraw` tasks were each 3/3; and `seg_upload` and
`defer_net` were each 3/3. `wifi_retry` count 0 passed its permitted 0..1
expectation. The verdict reported a complete snapshot, capture above every
listed live non-capture task, and distinct `swdraw` identities. Required
startup ordering passed: I2S, recorder synchronization, the exact 4 MiB PSRAM
ring, writer, and capture task preceded network/uploader work, and the ring
preceded uploader scratch/snapshot allocation. The loaded capture, display,
rotation, and upload checks passed; ring, scratch, snapshot, and uploader-task
creation succeeded; no capture-path failure was observed; and terminal
`local_gap_count=0` and `storage_overflow_count=0`. K4, K5, and K9 also passed
under that load.

E8 passed for all `9/9` full segments. Finalize-to-matching-ACK latency was
`3.156 / 3.495333 / 4.040 s` minimum/mean/maximum. Every full WAV was exactly
643,116 bytes, used 40 writes, completed exactly 643,116 request-body bytes,
reported zero request-body FATFS reread, used retry 0, and had no failed write.
Receiver indexes were exactly `1..10`, with no missing, duplicate, reordered,
or checksum-invalid artifacts. Pending peaked at 1, returned to zero
`1,970 ms` after Stop, and final cleanup completed `2,242 ms` after Stop.

J5 passed for this bounded regression: the 4 MiB ring, 16,384-byte internal
scratch, 643,116-byte PSRAM snapshot, and uploader task were created
successfully, and uploader task-lifetime minimum free stack was 4,184 bytes.
This does not create a heap threshold or establish broad memory safety,
allocation-failure behavior, retry reload, or other induced failure/recovery
paths.

K4's operator result was exactly `No findings` across boundaries 1→2 through
9→10. The sanitized manifest subset excludes receiver audio, so this remains
operator-attributed, private-backed evidence rather than publicly replayable
audio evidence. For K5, segment 4's matching ACK arrived `49,119 ms` before
Stop while capture and the visible UI both remained Recording. For K9, one
double-tap woke the sleeping display without emitting a Start or Stop command;
after refresh, visible Uploaded/Pending `4/0` matched structured counts while
the UI remained Recording.

The approximately 65-second quick-run target overran because the single
operator Stop arrived later; that does not invalidate the B5, E8, J5, K4, K5,
or K9 results. This run lasted only `94.119 s`, so it does not establish K1;
that is a run-scoped result and does not demote the prior exact-`466c826`
primary recorded as the K1-K7/K9 pass. K8 remains deferred and unrun. Ten
`HTTP_HEADER` buffer diagnostics occurred, one per successful POST, so the
result is zero capture-path failures, not zero errors. Nine Wi-Fi disconnect
notices occurred more than 11 minutes after successful cleanup during idle
observation; zero occurred from Start through cleanup. E9/G5, G6, controlled
G3 Offline presentation, retry/failure and recovery paths, durability, and the
other documented normative gaps remain open. The overall demo remains
**Partial / Unverified**.

### Exact-`c7a0bfa` I3 normal-path and 80-minute run

The August 11 privacy checkpoint is retained in the ignored private evidence
roots
`device-audio-segments/evidence/i3-log-privacy-20260811T034809Z` and
`device-audio-segments/evidence/i3-ssid-log-privacy-20260811T034850Z`. The
flashed application was built from exact commit
`c7a0bfaf960aaf32b45be48de0c099d1c20d6e07`; the boot reported app version
`c7a0bfa`. The private build verification passed `14/14` checks and identifies
the 1,497,344-byte application BIN by SHA-256
`e19e611e7f27bb23f1b0bbca2ea9294d226ecc4b8cee08c3e8977df730532c5d`
and the application ELF by SHA-256
`10140bcc32a467bc13f425c7306f62a6ca886a7316bdd30e0a869e9e4d215e83`.
Those generated build artifacts and both evidence roots remain private and
ignored.

The single-open, DTR/RTS-disabled serial capture spanned boot, initial
connection, and run `esp32s3-dev-476478792`. The operator observed connected
Ready with Uploaded/Pending `0/0`, then physically started recording at
`2026-08-11T04:20:58.017378+00:00` (`12:20:58.017378` CST). The device session
remained recording until the operator physically pressed Stop at
`2026-08-11T05:41:14.491863+00:00` (`13:41:14.491863` CST). The device Stop
boundary reported `session_duration_ms=4,816,645`, or `80 min 16.645 s`, with
no intervening stop or restart. No mid-run visual Recording/count observation
was recorded.

The device finalized exact indexes `1..480`: indexes `1..479` were each
`10,048 ms`, and final partial index 480 was `3,648 ms`, 233,472 PCM bytes, and
58,368 frames. The terminal stopped record reported
started/finalized/enqueued `480/480/480`, uploaded 479 at that instant, and
retry/local-gap/storage-overflow counts `0/0/0`. Index 479 ACKed 796 ms after
Stop. Final index 480 finalized 1,067 ms, ACKed 1,996 ms, and completed cleanup
2,282 ms after Stop; pending then remained zero. The operator subsequently
reported `Complete`, Uploaded 480, Pending 0. These UI facts are
operator-attributed rather than screenshot evidence, and the intermediate G6
`Stopped · finalizing` presentation was not observed.

The receiver run namespace contains 480 WAVs, 480 per-segment summaries, and
one run summary. Independent verification found exact indexes `1..480`, zero
missing, duplicate, checksum, format, or metadata mismatches, and
`proof_pass=true`. Receiver PCM totals `4,816.640 s`, 5 ms below the device
monotonic duration. The private lossless ordered concatenation is decoded-PCM
byte-identical to the ordered sources; its container SHA-256 is
`9a47254a56ae5ff1fdb49c8392cd58715b3d34df612c3d3b42cf88161fe82e3c`
and its ordered PCM SHA-256 is
`04ac53f41a60b5466e30b3d66af4679d3d4e396cd14e817b429a72615c515912`.
No listening result was recorded, so this integrity result does not establish
K4.

This run passes K1, K2, K3, K6, and K7. There were 478 matching ACKs before
Stop, which provides device-side recording/upload concurrency support, but the
missing mid-run visual Recording/count observation leaves K5 Not Established
for this run. Structured pending counts matched
`finalized_count - acked_count`, peaked at 2, and reached the terminal zero
1,996 ms after Stop. The nonempty final partial also ACKed 1,996 ms after Stop.
K4 listening, K8 outage/catch-up, and K9 sleep/double-tap were not performed
for this run.

The same run **fails E8**. Of 479 nominal full segments, only `467/479` had a
finalize-to-matching-ACK interval below 10,000 ms. Latency was
`2,014 / 3,823.864 / 6,036 / 17,815 ms` minimum/mean/p95/maximum; indexes
112-114, 125-131, and 180-181 were the twelve failures. No impairment was
intentionally induced, device records contain no Wi-Fi disconnect or upload
retry, and a bounded receiver-health sample was `423/423` HTTP 200 responses
with zero sample errors from `12:24:31.112` through `13:34:57.321` CST. That
health window does not cover the first or final minutes of the run and is not
claimed as full-window reachability proof. The long run therefore strengthens
run-scoped K evidence but does not establish reliable E8 behavior.

For the normal path actually observed, the private exact-value scan found zero
configured SSID, password, and token occurrences in both the private capture
and sanitized log. It also found zero exact-tag ESP-IDF `wifi` records, zero
legacy SSID-bearing application station-start records, one network-neutral
station-start record, and one application connection record. No application
disconnect, reconnect-scheduled, or second connection record occurred because
the required disconnection/reconnection procedure was not performed. The
overall verifier therefore correctly reports `FAIL`, and I3 remains
**Implemented / Unverified** rather than passed.

The following SHA-256 values identify the non-payload evidence reports without
reproducing private serial/audio content, credentials, the token, or the LAN
endpoint:

| Evidence report | SHA-256 |
| --- | --- |
| `serial.sanitized.log` | `d79385dd812bc99b0f8b17a36518a72c60aac7738810f94ec81981c9d454dfbc` |
| `serial-capture-ready.sanitized.json` | `bd03fe34b87dc6be31e3f8e1f87d797d9d6be44c516933787b468767f4a1e029` |
| `serial-capture-end.sanitized.json` | `c88bbbdccf83e1e29e82ca5cd45fd3596c2ffb50bc3907e7d5b79cd51b8ec46f` |
| `i3-verification.sanitized.json` | `b82674eaae2db23dd4556f5cb7f9e91699810e3d69aeecbad86a25dbf3de1c80` |
| `rotation-build-verification.json` | `ec3ba86e7badc8e9220a4313e13234c7df9f96b65f1b6318e0f63138cfaef54d` |
| `receiver-health-summary-1335.json` | `b11018dc89b5a1da5f60a6f7bf1aced321b730ceb4acbb0a39c0bea08cd007f6` |
| `receiver-terminal-verification-index480.json` | `91c25e619d274ffe1296b1c61fb7755bb6b03840690009349609496d2101e57b` |
| `esp32s3-dev-476478792-lossless-ordered.validation.json` | `0f5d0fdb9bac5d95278151a2ebe7b43c733dc4aac979b1824dc32aaeb9c69a88` |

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

For the bounded B5 census, tracked defaults enable the FreeRTOS trace facility
and canonically disable `CONFIG_FREERTOS_USE_TIMERS`. Runtime statistics,
stats-formatting functions, `vTaskList()`, and core-ID table formatting remain
disabled. The ignored local `sdkconfig` carries the same non-secret build
options alongside operator-owned credentials; it remains untracked. This
suppression removes the FreeRTOS timer-service observer task; it does not alter
LVGL's own internal `lv_timer` mechanism.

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
**Implemented / Unverified (I3).** I3 covers the complete captured firmware
log, not only application-owned records. A redacted audit of all 19 existing
raw serial logs found 60 configured-SSID value occurrences from exactly two
paths: 26 old `wifi_manager` station-start records and 34 ESP-IDF `wifi` INFO
association records. It found no configured-password or configured-token value
occurrence and no third exercised SSID-value path in those captures. The
`runtime_config` warnings such as `Wi-Fi SSID is empty` report only absence and
do not render a configured value.

`wifi_manager` now emits a network-neutral station-start record. Before
`esp_wifi_init()`, it sets the exact `wifi` tag to `ESP_LOG_NONE`. ESP-IDF 6.0.2
installs the driver's default tag level in an earlier application-startup
constructor specifically so an application may override it before
`esp_wifi_init()`; that constructor also creates the tag entry that this call
updates. Reconnect does not reset the tag.

A linked archive, relocation, map, and ELF audit found 29 linked SSID-value
format sections in the binary Wi-Fi driver: 2 error, 2 warning, 1 info, 11
debug, and 13 verbose. All 29 caller paths resolve exclusively to `wifi_log`,
whose literal tag is `wifi` and whose OS adapter target is `esp_log_writev`.
No SSID-rendering caller resolves to an early, DRAM, ROM-print, direct-print,
mixed, or unresolved path. The current ESP-IDF log version 1 implementation
applies the dynamic exact-tag filter for `esp_log_writev` in every context. The
current build enables dynamic tag control with the cache-and-linked-list
implementation, and a compile-time guard rejects log version 2 or a
configuration that disables dynamic or per-tag control. `ESP_LOG_NONE`
therefore blocks every discovered SSID-rendering binary-driver path; warning or
error would not.

All diagnostics from the exact ESP-IDF `wifi` tag are now unavailable.
Application-owned `wifi_manager` connection, reconnect, and error records and
every other tag remain at their configured levels. `wifi_manager` still copies
the configured SSID and password into `wifi_config.sta`, passes it to ESP-IDF,
and retains the existing station mode, connection, reconnect, upload, UI, and
network flow. Source inspection, the linked-image audit, and an ESP-IDF 6.0.2
build establish the software implementation. The exact-`c7a0bfa` physical
capture above now establishes boot, initial-connect, and recording-session
privacy on the observed normal path. It did not include a disconnection and
reconnection, so the complete I3 physical procedure remains unverified.

## 11. Verification strategy

### Software gates

| Scope | Gate | What it establishes |
| --- | --- | --- |
| Documentation | Relative links/Markdown inspection and `git diff --check` | Document integrity only. |
| Receiver | `python -m pytest -q cloud/tests` | Valid upload, ACK, artifacts, idempotence, gaps, counters, canonical WAV completeness/consistency rejection without artifacts, validation/token rejection without artifacts, different-checksum 409 diagnostics, and injective/path-safe run-ID mapping with exact identity preservation and length rejection. |
| Firmware | `idf.py build` in an activated ESP-IDF environment | Source/configuration compile; no hardware behavior. |

### Physical proof

The quick smoke run records about 65 seconds and should produce six nominal
full segments plus one partial. It is a setup check, not the entire proof. The
primary normal-Wi-Fi run covers K1-K7 plus K9. A separate secondary outage run
covers K8, and targeted checks supply any A1-J5 evidence not established by
those runs. The prior exact-`466c826` primary `esp32s3-dev-273453801`
physically passed K1-K7 and K9. K8 is explicitly deferred; it was not run and
has not passed. Neither that prior primary nor the successful positive-path
second-session check alone completes the demo. The later exact-`0b080e55`
physical checkpoint `esp32s3-dev-520251847` establishes B5 and repeats
E8/J5/K4/K5/K9 successfully under the census-enabled loaded topology. Its
`94,119 ms` duration does not establish K1, so the prior exact-`466c826`
primary remains the recorded K1-K7/K9 pass; evidence is not combined into a
same-build K1-K9 claim.

Evidence should include the run ID, receiver `summary.json`, ordered WAV files,
timestamped device lifecycle records, observed UI counts and states, timing,
and the listening result. Store evidence outside tracked source or in an
ignored local location, and sanitize credentials before sharing it. The
exact-`c7a0bfa` normal-path capture passed the exact-value scan, but the
remaining I3 disconnection/reconnection capture must repeat that scan and the
exact-tag/application-lifecycle checks before I3 can pass.

Normal-Wi-Fi checks use the configured fixed same-LAN receiver while it remains
continuously reachable, with no intentionally induced impairment and zero
pending segment WAVs, sidecars, temporary sidecars, or upload/cleanup
reservations at run start. Use these reproducible procedures:

| Check | Procedure and pass condition |
| --- | --- |
| I3 | Capture sanitized serial output from boot through initial connection, at least one disconnection and reconnection, and a recording/upload session. Search the unredacted local capture for the exact configured SSID, password, and token values without copying those values into shared output. Require zero matches in application and ESP-IDF records, confirm the network-neutral application station-start record remains, confirm no exact-tag `wifi` driver record appears, and confirm application-owned connection/reconnect/session behavior still occurs. Retain only redacted evidence. This checkpoint remains Implemented / Unverified until that observation passes. |
| B5 | Capture the one-shot `task_census_snapshot`, relevant `task_census_entry` and `task_census_check` records, and final `task_census_verdict` before `defer_net` deletes itself. Require a nonzero complete snapshot within capacity; exactly one live `audio_capture` at current/base 7, one live `lvgl` at 6, one live `audio_writer` at 5, one live `app_cmd` at 4, two live identity-distinct `swdraw` tasks at 3, one live `seg_upload` at 3, one live `defer_net` at 3, and zero or one live `wifi_retry` at 3; and capture strictly above every listed live non-capture task. Treat only Running, Ready, Blocked, or Suspended as live; Deleted or Invalid entries are excluded and cannot contribute to PASS. In sanitized evidence, alias or hash handle addresses while preserving distinct-identity proof. Also inspect startup order: I2S plus the exact 4 MiB PSRAM ring, recorder synchronization, writer, and capture task initialize before uploader/network startup. During concurrent display, rotation, and upload load, observe no I2S read, ring allocation/publication, writer, recorder, or capture-task failure. The terminal same-run metadata/summary must report `local_gap_count == 0` and `storage_overflow_count == 0`; repeat K4, K5, and K9 under that load. A census PASS without the loaded physical checks does not establish B5. |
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
no stale upload-error latch. The prior exact-`466c826` primary established the
cleanup-gated Complete result, and its secondary `esp32s3-dev-520476772`
established the positive
second-Start-after-Complete path with a distinct run ID and reset counts, so G7
and G9 pass run-scoped. The intermediate G6 `Stopped · finalizing` observation,
an operator attempt to Start before Complete, and Wi-Fi-lost-after-Complete
subprocedures remain unverified. Interaction latency produced secondary
indexes `1..7`; index-1-only was an extra procedure, not a G9/spec condition.

K1-K9 are necessary but are not sufficient by themselves. No software-only
result can mark the demo Complete: every A1-J5 requirement needs its applicable
evidence and every K1-K9 condition needs physical-board evidence.

## 12. Current implementation status and known gaps

The overall demo remains **Partial / Unverified**. The bounded uploader
snapshot correction physically passed E8 and J5 for the prior exact-`466c826`
physical checkpoint. The later exact-`0b080e55` checkpoint establishes B5 and
repeats E8, J5, K4, K5, and K9 successfully under the census-enabled loaded
topology. Those short checkpoints do not establish repeatability: the August
10 exact-current 30-minute default-power-save run failed E8 for `22/182` full
segments and failed K6 with pending peak 4. The sole-variable `WIFI_PS_NONE`
comparison also failed E8 and K6, so it was rejected. E8/K6 reliability, K8,
wider retry/failure and recovery paths, all A1-J5 requirements, and overall
completion remain open. The subsequent 5-second per-operation no-progress
timeout and one fast connected retry build successfully and physically retain,
retry, and drain one body-timeout segment. The clean exact-candidate run
`esp32s3-dev-261994791` then preserved all exact indexes `1..79` and passed K7,
but failed E8 for segments 57 through 65 and failed K6 with pending peak 3.
The safe retry correction is therefore retained without claiming a normal-link
latency fix. The later exact-`c7a0bfa` 80-minute run passed K1, K2, K3, K6,
and K7 for exact indexes `1..480`, but failed E8 at `467/479` with a 17,815 ms
maximum. Its normal-path privacy scan was clean; absent disconnect/reconnect
evidence keeps I3 Implemented / Unverified. K4, K5, K8, and K9 were not
established for that run, so it is not a same-build K1-K9 result and does not
complete the demo.

| Area | Status | Evidence or gap |
| --- | --- | --- |
| Board, display, microphone/I2S, wear-levelled FATFS initialization | **Implemented; prior exact-`466c826` run-scoped physical support** | The prior exact-`466c826` primary `esp32s3-dev-273453801` exercised the target board, FATFS, display, microphone/I2S, Wi-Fi, snapshot uploader, and receiver concurrently with no disconnect, panic, reset, capture/writer/allocation failure, gap, or overflow. J4 passes with qualification; wider acceptance remains open. |
| PSRAM ring and writer startup | **Implemented; physical support at exact `466c826` and `0b080e55` checkpoints** | The fixed 4 MiB ring and priority-5 writer initialized before upload work in both checkpoints. The exact-`0b080e55` startup-order and loaded checks passed, and its complete one-shot census returned 16 tasks within capacity 24 in `1,648 us`. |
| PCM WAV creation, Stop boundary, and nominal 10-second rotation | **Implemented / Unverified** | The prior exact-`466c826` primary produced fourteen 10.048-second full segments plus one 512 ms Stop partial, exact indexes `1..15`, a 4 ms duration difference, and K4 `No findings`. D1-D3/D5-D6/D8 and I5/I6 retain that prior run-scoped support; exact sample-level F8 admission-boundary proof remains incomplete. |
| STA Wi-Fi, status, and Start gate | **Implemented / Unverified** | E3 passed in the prior exact-`466c826` primary through observed Connecting/Start-disabled then Connected/Ready/Start-enabled states. G4 passed; controlled Offline presentation was not exercised, so G3 remains incomplete. |
| Capture priority / B5 | **Established / Pass for exact `0b080e55`** | The complete census passed with `audio_capture` 7/7 above `lvgl` 6/6, `audio_writer` 5/5, `app_cmd` 4/4, two distinct `swdraw` tasks at 3/3, `seg_upload` 3/3, `defer_net` 3/3, and permitted `wifi_retry` count 0. Startup order and the loaded capture/display/rotation/upload checks passed with zero capture-path failures and terminal gap/overflow counts zero; K4/K5/K9 also passed. The two earlier stopped procedures remain preserved as failed history. |
| Storage/ring failure / F6 | **Implemented / Unverified** | Source behavior and historical `esp32s3-dev-430086770` storage-exhaustion support remain. F6 was not exercised in the prior exact-`466c826` run, and wider fault coverage remains unverified. |
| Sequential upload and closed-file isolation | **Implemented; E7 Pass** | In the prior exact-`466c826` checkpoint, one worker delivered and cleaned exact retry-zero FIFO indexes `1..15` and then `1..7`. Lowest-index selection and active-WAV exclusion remain implemented; oversized-file blocking and retry reload still require physical fault testing. |
| E8 uploader diagnostics, snapshot, and no-progress timeout | **Fault path verified; normal E8 reliability open** | The prior primary passed `14/14` and exact `0b080e55` passed `9/9`, but the August 10 exact-current 30-minute default arm passed only `160/182` and the rejected `WIFI_PS_NONE` arm passed `173/183`. Auxiliary run `esp32s3-dev-994774787` retained and retried a timed-out segment safely. Clean candidate `esp32s3-dev-261994791` passed only `69/78`. The later exact-`c7a0bfa` 80-minute run passed K6 with pending peak 2, but still failed E8: `467/479` full segments passed and the maximum was `17,815 ms`. These runs do not establish reliable normal-link E8 behavior. |
| Uploader scratch/snapshot allocation | **Physically passed for bounded correction and exact-`0b080e55` regression** | Exact `0b080e55` repeated successful ring, 16,384-byte scratch, 643,116-byte snapshot, and uploader-task creation with a 4,184-byte minimum free stack. No heap threshold, broad memory-safety conclusion, or verified allocation/retry failure behavior is inferred. |
| Finalized retention / F1 | **Partial / Unverified** | Prior exact-`466c826` primary indexes `1..15` and secondary indexes `1..7` remained through matching ACK and cleanup, strengthening qualified run-scoped support. The prior panic-reboot result still leaves pre-ACK reboot readability and filesystem/power-loss durability incomplete. |
| ACK-driven deletion / F2 | **Implemented; physically passed** | In the prior exact-`466c826` checkpoint, matching ACK drove exact WAV/sidecar cleanup for primary `1..15` and secondary `1..7`. Cleanup-failure retry without reposting remains statically implemented but physically untested. |
| Retry metadata and interrupted commit recovery | **Implemented / Unverified** | Canonical metadata is write-once, retries update RAM/headers, and a valid temporary sidecar can be promoted; failure/reboot behavior needs physical proof. |
| Interrupted empty active-WAV cleanup | **Implemented / physically passed for the exact zero-byte case** | A complete read-only August 10 pre-image parsed to the sole artifact `segment_000005.wav` at zero bytes with no sidecar. App-only flash SHA-256 `588bcac2e60f18a4031ce6fba974d69d1ce21dcd39b4cf70d08326168669b586` emitted one recovery event at `1,609 ms`, made no HTTP attempt for index 5, and a second complete partition image parsed empty. Nonzero, sidecar-bearing, and size-ambiguous negative cases remain source-preserved but physically untested. |
| Reboot/no-discard durability / F3/F5 | **Partial / Unverified** | Prior exact-`466c826` ordered delivery and cleanup strengthen run-scoped F5 no-loss support. Scanning/recovery and non-formatting mount failure exist, but recovery/fault injection was out of scope and wider power-loss/filesystem durability plus F3 remain unresolved. |
| Sixty-second outage capacity / F7 | **Partial / Unverified** | The prior exact-`466c826` checkpoint's empty FATFS reported `7,237,632` usable free bytes, passing the `5,210,464`-byte K8 precondition. The 60-second outage/catch-up run is explicitly deferred and was not performed. |
| Lifecycle and primary acceptance evidence | **Partial / Unverified overall** | The prior exact-`466c826` primary remains the recorded K1-K7/K9 pass. Exact `0b080e55` establishes B5 and repeats short-run K4/K5/K9 evidence. Exact `c7a0bfa` adds an 80-minute K1/K2/K3/K6/K7 pass for `1..480`, but fails E8; absent mid-run UI evidence leaves K5 Not Established, and K4/K8/K9 were not exercised. Reliable E8, K8, wider retry/failure behavior, durability, and overall completion remain open. |
| Minimal receiver | **Implemented / receiver-tested** | Route, fail-closed token validation, canonical complete-payload validation before artifact creation or acknowledgment, idempotence, artifacts, summaries, conflict handling, and the injective/path-safe run-directory mapping are covered by the 39-test receiver gate. This does not establish physical-board or demo-wide verification. |
| Start/Stop-only interface | **Implemented** | No Play or local playback path remains. |
| Wi-Fi status and upload counts | **Implemented / Unverified** | E3 and G4 passed in the prior exact-`466c826` primary; its Recording counts matched structured `7/0`, and Complete reached `15/0`. Exact `c7a0bfa` began from operator-observed connected Ready `0/0` and ended at Complete `480/0`, matching terminal ACK/cleanup state. Count presentation is strengthened, but the new evidence is operator-attributed without a screenshot and controlled Offline plus complete G3/G5 behavior remain incomplete. |
| Upload error status | **Implemented / Unverified** | `Upload error` was observed after Stop and absent after final drain, while exact-identity source behavior remains implemented. Continuous visual persistence through the matching ACK was not observed and the fault matrix was unrun, so E9/G5 remain Not Established. |
| Post-Stop progression / G6/G7 | **G7 Pass, run-scoped; G6 Not Established** | Prior exact-`466c826` ACK/cleanup events and observed Complete `15/0` pass the cleanup-gated G7 result run-scoped. Exact `c7a0bfa` repeated terminal ACK/cleanup through index 480 and operator-observed Complete `480/0`. `Stopped · finalizing` was not observed, so G6 remains Not Established. |
| Second-session storage safety / G9 | **Pass, run-scoped** | The prior exact-`466c826` secondary `esp32s3-dev-520476772` started after primary Complete with a distinct ID and reset counts, then drained exact indexes `1..7` to Complete `7/0`. No Start-before-Complete attempt or Wi-Fi-lost-after-Complete procedure occurred; index-1-only was an extra missed procedure, not a G9 requirement. |
| Firmware run identity / H2 | **Partial** | The boot-relative run ID distinguishes Starts within one boot but is not guaranteed unique across reboot. |
| Receiver run namespace / H3 | **Implemented** | Canonical lowercase IDs remain compatible; every other accepted exact UTF-8 ID has a disjoint hex directory, with alias/path/case tests. |
| Completion UI | **Implemented; run-scoped physical pass** | The prior exact-`466c826` primary and secondary support G7/G9 through Complete after exact ACK/cleanup and a second session. Exact `c7a0bfa` repeated the G7 Complete result at operator-observed `480/0` after final ACK/cleanup, but did not run a second session and adds no G9 evidence. Session Complete is not A2 demo completion; G6 remains open. |
| Configuration and secret handling | **Implemented / Unverified** | Receiver token enforcement fails closed and local `sdkconfig` is ignored. Exact `c7a0bfa` physically passed the boot/initial-connect/session normal-path scan: configured SSID/password/token exact-value counts were zero in private and sanitized captures, the network-neutral application station-start record remained, and the exact ESP-IDF `wifi` tag count was zero. No disconnect/reconnect occurred, so full I3 application reconnect-flow evidence remains unrun and I3 does not pass. |
| Display sleep and double-tap wake | **G8/K9 Pass; repeated on the clean candidate** | The prior exact-`466c826` primary passed at counts `7/0`, exact `0b080e55` repeated at `4/0`, and clean candidate `esp32s3-dev-261994791` again woke during Recording with operator-observed `37/0` matching structured counts and no command. |
| Prior exact-`466c826` K acceptance set | **K1-K7 and K9 Pass; K8 Not Established / deferred** | Primary duration, exact artifacts, duration agreement, K4 listening, upload overlap, bounded backlog, final-partial timing, and sleep/wake/count checks passed. No outage/catch-up test was run. |
| Exact-`c7a0bfa` acceptance subset | **K1/K2/K3/K6/K7 Pass; E8 Fail; K4/K5/K8/K9 Not Established for this run** | The 4,816,645 ms run delivered exact indexes `1..480`, receiver audio differed by 5 ms, pending peaked at 2 and returned to zero 1,996 ms after Stop, and the 3,648 ms final partial ACKed at the same 1,996 ms boundary. Although 478 ACKs preceded Stop, no mid-run visual Recording/count observation was recorded, so K5 is not established. E8 passed only `467/479` full segments with a `17,815 ms` maximum. No K4 listening, K8 outage, or K9 sleep/wake procedure was performed. |
| A1-J5 plus K1-K9 completion gate | **Partial / Unverified** | K8, E9/G5, G6, controlled G3 Offline presentation, durability/recovery, and other normative gaps remain; the demo must not be declared complete. |

## 13. Key tradeoffs

| Choice | Demo benefit | Accepted cost |
| --- | --- | --- |
| HTTP files instead of WebSockets | Playable artifacts, simple retries and debugging | Roughly one request every 10 seconds, not sample-level live latency |
| Uncompressed WAV/PCM | No codec risk and universal cloud readability | About 640 KB per nominal segment |
| Nominal 10-second whole-buffer segments | Frequent feedback without splitting admitted buffers | Current full segments are 10.048 seconds; may cut through words |
| Fixed 4 MiB PSRAM ring with one bounded-batch writer | Removes filesystem latency from priority-7 capture, reduces append overhead, and absorbs ordinary uploader contention | Reserves 4 MiB for the demo and may wait for up to 8 published slots during recording |
| One sequential uploader with advisory wake queue | Authoritative lowest-index ordering and simple ownership | No parallel upload acceleration |
| One bounded task-lifetime uploader snapshot | Removes the measured request-body FATFS reread while preserving the internal-buffer socket path; the prior exact-`466c826` physical build passed E8 `14/14` with measured allocation headroom | Reserves 643,116 bytes of PSRAM at the current configuration; retry reload, allocation failure, oversized-file blocking, and induced failures remain unexercised |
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
| A4 | Sections 1, 2, 11 | The supported board completed the prior exact-`466c826` FATFS capture/upload run; remaining acceptance evidence is incomplete |
| B1, B3, B4 | Sections 4, 11 | Historical evidence remains preserved; the prior exact-`466c826` primary `esp32s3-dev-273453801` kept the stereo PCM path and passed K4 across all 14 boundaries with operator result exactly `No findings` |
| B2 | Sections 1, 4, 6 | Implemented 16 kHz, PCM16, two-channel path |
| B5 | Sections 4, 5, 9, 11, 12 | Established / Pass for exact `0b080e55`: the complete 16-of-24 task census passed in `1,648 us` with capture 7/7 above every listed live non-capture task, two distinct `swdraw` tasks at 3/3, permitted `wifi_retry` count 0, required startup ordering, loaded capture/display/rotation/upload checks, zero capture-path failures, terminal gaps/overflows zero, and repeated K4/K5/K9 passes. The two stopped procedures remain preserved as failed history |
| B6, B7 | Sections 4, 9, 11 | The prior exact-`466c826` primary delivered exact ordered indexes `1..15` with no loss/reorder/checksum failure and K4 `No findings`; exact sample-level F8 proof remains open |
| B8 | Sections 1, 13 | Implemented by absence of DSP |
| C1, C5 | Sections 1, 4, 13 | Implemented uncompressed first proof |
| C2, C3, C4 | Sections 1, 13 | Future gates only; no codec is present |
| D1, D8 | Sections 4, 10 | Nominal fixed whole-buffer target remains implemented; the prior exact-`466c826` primary produced fourteen full 10.048-second/643,072-byte segments at 10.049692-second mean cadence |
| D2, D3, D5, D7 | Sections 4, 11 | FIFO lifecycle and unchanged duration decision are implemented; the prior exact-`466c826` primary retained exact order with no duplicate/reorder and passed K4 boundary listening |
| D4 | Sections 4, 5, 9 | Closed-only durability, strict validation, and reservations implemented; physical active/unfinished-WAV exclusion unverified |
| D6 | Sections 4, 6, 8 | The prior exact-`466c826` primary Stop produced and delivered nonempty 512 ms/32,768-byte PCM partial index 15; exact sample-level admission-boundary behavior remains incomplete under F8 |
| E1, E2 | Sections 5, 10 | Implemented STA auto-connect configuration |
| E3 | Sections 3, 5, 12 | Passed through the prior exact-`466c826` post-flash Connecting/Start-disabled followed by Connected/Ready/Start-enabled evidence |
| E4, E5, E7 | Sections 4, 5, 8, 9 | The prior exact-`466c826` primary passed E5/E7 with ACKs during continued recording and exact FIFO indexes `1..15`; E4 outage behavior remains unverified and K8 is unrun |
| E9 | Sections 3, 4, 5, 8, 11 | Exact-identity retry/error source paths and the bounded connected-timeout retry policy are implemented. Exact-candidate auxiliary run `esp32s3-dev-994774787` physically retained, retried, ACKed, and cleaned the same timed-out identity without FIFO overtaking; visual error-latch persistence, repeated/offline policies, and the wider fault matrix remain unverified, so E9 is not fully established |
| E6 | Sections 2, 6 | Implemented HTTP POST only |
| E8 | Sections 4, 5, 9, 11, 12 | Prior short checkpoints passed `14/14` and `9/9`, but the August 10 exact-current 30-minute default arm passed only `160/182`; its sole-variable `WIFI_PS_NONE` comparison passed `173/183` and was rejected. Clean candidate `esp32s3-dev-261994791` passed only `69/78`. Exact `c7a0bfa` then passed `467/479`, with twelve failures and a `17,815 ms` maximum. K6 passed in that run with pending peak 2, but E8 still failed and reliable normal-link E8 behavior remains open |
| E10 | Sections 2, 10 | Same-LAN HTTP implemented; public use requires HTTPS |
| F1 | Sections 4, 6, 8, 12 | Partial/unverified; the prior exact-`466c826` primary `1..15` and secondary `1..7` strengthen qualified run-scoped retention-through-ACK/cleanup support, while wider power-loss durability remains incomplete |
| F2 | Sections 6, 8, 12 | Implemented and physically passed in the prior exact-`466c826` checkpoint through exact ACK-driven cleanup for primary `1..15` and secondary `1..7`; cleanup-failure retry remains physically untested |
| F3 | Sections 5, 8, 12 | Partial/unverified; canonical/tmp recovery and non-formatting FATFS mount failure exist, but the observed post-panic zero-free-space state and failed SHA leave filesystem-wide corruption recovery unresolved |
| F4 | Section 8 | Intentional demo limitation |
| F5 | Sections 4, 5, 8, 12 | Partial/unverified; the prior exact-`466c826` primary/secondary sets strengthen qualified run-scoped no-loss support, while observed post-panic FATFS corruption leaves wider power-loss/filesystem preservation incomplete |
| F6 | Sections 8, 12 | Implemented/unverified with preserved historical `esp32s3-dev-430086770` storage-exhaustion support; the prior exact-`466c826` run did not exercise exhaustion |
| F7 | Sections 8, 11, 12 | Partial/unverified; the prior exact-`466c826` FATFS boot usable-space precondition passed at 7,237,632 bytes, but K8's 60-second outage/catch-up run is deferred and remains unrun |
| F8 | Sections 3, 4, 8 | Exact mutex-protected PSRAM publication boundary, writer drain, discard-only I2S, and non-LVGL Stop command path are implemented; prior exact-`466c826` Stop/final-partial timing has physical support, while exact sample evidence remains incomplete |
| G1, G2 | Sections 3, 12 | Implemented Start/Stop only; playback absent |
| G3 | Sections 3, 5, 11, 12 | Connecting and Connected passed prior exact-`466c826` observation, but controlled Offline presentation was not exercised; G3 remains incomplete |
| G5 | Sections 3, 5, 11, 12 | Prior exact-`466c826` structured/display count agreement supports the count presentation, but retry/error persistence and induced failure behavior remain unrun; complete G5 remains Not Established |
| G6, G7 | Sections 3, 5, 11, 12 | Prior exact-`466c826` ACK/cleanup and Complete `15/0` pass G7 run-scoped; exact `c7a0bfa` repeated ACK/cleanup through index 480 and operator-observed Complete `480/0`. Unobserved `Stopped · finalizing` leaves G6 Not Established |
| G4, G8 | Sections 3, 12 | In the prior exact-`466c826` primary, G4 passed through observed Recording and G8/K9 passed the controlled sleep, one-double-tap, no-command, Recording/count-match procedure |
| G9 | Sections 3, 8, 11, 12 | Passed run-scoped: the prior exact-`466c826` secondary `esp32s3-dev-520476772` started after primary Complete with reset counts and drained exact `1..7`. Pre-Complete rejection and Wi-Fi-lost-after-Complete were not exercised; index-1-only is not a requirement |
| H1, H7, H8, H9 | Sections 1, 7 | Implemented minimal one-device receiver scope |
| H2 | Sections 4, 8, 12 | Partial; the prior exact-`466c826` primary and secondary IDs were distinct within one boot, but boot-relative identity is not guaranteed unique across reboot |
| H3 | Sections 6, 7, 11, 12 | The prior exact-`466c826` sessions each reset to index 1 and produced exact ordered sets; receiver namespaces remain implemented/tested, while H2's cross-reboot gap is separate |
| H4 | Sections 6, 7, 11, 12 | Implemented and receiver-tested: checksum-matching truncated or structurally inconsistent canonical PCM WAV bodies are rejected before artifact creation or acknowledgment; the full receiver gate passes 39 tests, without implying physical-board or demo-wide verification |
| H5, H6 | Sections 6, 7, 11 | Implemented and receiver-tested, including exact original run identity, alias/path containment, preserved metadata, and diagnostic-only checksum conflicts without duplicate/replaced audio |
| I1, I2 | Section 10 | Implemented local ESP-IDF configuration; no provisioning UI |
| I3 | Sections 9, 10, 11, 12 | Implemented / Unverified; exact `c7a0bfa` physically passed the normal-path boot/initial-connect/session scan with zero exact configured SSID/password/token occurrences, zero exact-tag ESP-IDF `wifi` records, and the network-neutral station-start record present. No disconnect/reconnect occurred, so the required reconnect lifecycle and repeated privacy scan remain unrun and I3 does not pass |
| I4 | Sections 6, 10, 11 | Implemented demo-token boundary with fail-closed receiver tests |
| I5, I6 | Sections 3, 4, 8 | Prior exact-`466c826` physical evidence shows explicit Start, awake Recording, one Stop, and nonempty final-partial delivery; exact F8 sample-admission proof and Offline/local-recording presentation remain incomplete |
| I7, I8 | Sections 7, 10 | Implemented raw-audio/manual-retention demo boundary |
| J1, J2, J3, J5 | Sections 1, 5, 9, 13 | J1-J3 remain fixed scope constraints. The prior bounded memory correction and exact-`0b080e55` regression retain J5 support. The August 10 power-save diagnostic was evidence-driven but explicit `WIFI_PS_NONE` failed E8/K6 and was not adopted. No heap threshold, broad memory-safety claim, or allocation/retry failure proof is inferred |
| J4 | Sections 5, 9, 11 | Pass with qualification: the exact-`0b080e55` loaded regression repeated target-board capture, display, FATFS rotation, Wi-Fi, sequential snapshot upload, and receiver operation with zero capture-path failures. Wider demo acceptance remains open |
| K1, K2, K3, K4 | Sections 9, 11 | The prior exact-`466c826` primary remains the recorded K1-K4 pass. Exact `c7a0bfa` independently repeats K1-K3 with `4,816,645 ms`, exact device/receiver indexes `1..480`, and a 5 ms duration difference. Its lossless ordered PCM integrity check is not listening evidence, so K4 was not established for that run |
| K5, K6, K7 | Sections 5, 8, 9, 11 | The prior exact-`466c826` primary remains a recorded K5-K7 pass, and exact `0b080e55` repeated K5. Exact `c7a0bfa` repeats K6/K7: pending peaked at 2 and reached terminal zero 1,996 ms after Stop, and the 3,648 ms final partial ACKed in 1,996 ms. Its 478 pre-Stop ACKs are device-side concurrency support only; absent mid-run visible Recording/count evidence, K5 is Not Established for that run. This K6 pass does not erase the documented E8 reliability failures |
| K8 | Sections 5, 8, 11, 12 | The prior exact-`466c826` usable-space precondition passed at 7,237,632 bytes; exact `c7a0bfa` did not disconnect Wi-Fi. The separate 60-second outage/catch-up run is explicitly deferred, unrun, and unverified |
| K9 | Sections 3, 9, 11, 12 | Passed in the prior exact-`466c826` primary, repeated at exact `0b080e55`, and repeated again in clean candidate `esp32s3-dev-261994791`. Exact `c7a0bfa` did not perform the sleep/double-tap procedure, so it adds no K9 evidence |
