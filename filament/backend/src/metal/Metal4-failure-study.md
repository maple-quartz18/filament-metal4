# Metal 4 GPU failure and non-signalling wait study

Date: 2026-11-17. Scope: the experimental Filament macOS strict Metal 4 backend and its hybrid
bridge. This document records source inspection and the tests listed below. No real GPU fault,
device reset, permanent GPU hang, or recovery from such an event was induced.

## Conclusion

The current implementation has useful failure reporting and normal-case lifetime protection, but
does **not** provide bounded shutdown or proven GPU recovery. An event, a feedback handler, a
completion handler, and successful GPU execution are distinct facts. A timeout establishes only
that a particular wait did not finish in time; it does not establish GPU completion or authorize
reusing or destroying resources still potentially in use.

The safest near-term design is a failure-aware, bounded *diagnostic and shutdown* state machine:
stop accepting new work, report a distinct failure/timeout, unblock CPU waiters, and retain or
quarantine submitted objects until there is documented evidence that GPU access has ended. Rebuilding
a device/driver and restoring application resources is a separate, currently unimplemented feature.
Do not use a CPU-written event signal to pretend that GPU work finished.

## SDK facts checked on macOS 27.2 SDK

- `Metal/MTL4CommitFeedback.h:19-34`: a feedback handler receives feedback after a workload; its
  nullable `error` describes an issue encountered while the GPU runs committed command buffers.
- `Metal/MTL4CommandQueue.h:26-53`: the error domain distinguishes timeout, not permitted,
  out of memory, access revoked and internal errors. Device removal is marked unavailable on
  Apple Silicon in this SDK. The header does not promise that an application can recover a failed
  workload by resubmitting it.
- `Metal/MTL4CommandQueue.h:261-275`: `signalEvent:value:` is scheduled after previous GPU work;
  `waitForEvent:value:` schedules a wait before subsequent GPU work. These are queue operations,
  not a CPU-side acknowledgement that a workload succeeded.
- `Metal/MTLEvent.h:54-64`: `waitUntilSignaledValue:timeoutMS:` returns whether the requested value
  was signalled before the timeout. `notifyListener:atValue:block:` dispatches when that value is
  reached. Neither declaration makes a missing signal a success or establishes resource safety.

## Current state and concrete failure paths

### 1. Feedback and event waits can independently hang

`Metal4CommandBatch.mm:139-157` captures the batch state in the feedback handler. The timeline
submits a batch, schedules a queue event signal and registers an event listener retaining its
timeline state (`Metal4CommandBatch.mm:206-230`). Feedback completion has an ordered watermark;
the user completion block runs **before** the watermark is advanced (`:217-221`).

`MetalDriver.mm:697-734` drains the worker and, in strict mode, waits indefinitely for main
feedback, then the main GPU event, then async feedback and async event. `terminate()` calls
`finish()` before resetting the buffer pool (`:1531-1550`).

Consequences:

- A feedback callback that never arrives or never returns can block `finish()` before it reaches
  the event wait. An event that never advances can block after all feedback has returned.
- A failure recorded on the async timeline does not by itself notify a main-timeline feedback
  waiter or interrupt `MTLSharedEvent`'s synchronous wait. `DriverBase::setUnrecoverableError()`
  notifies the fence condition only (`DriverBase.h:438-445`).
- `waitUntilFeedback()` returns `false` both for timeout and for a reported workload error. It
  checks failures only after the timeline's own completion block has returned and invoked
  `completeFeedback`. An error observed outside that path is not a general cancellation signal.
- A missing feedback block may retain its batch state indefinitely. A missing event can also retain
  timeline state through the notification block. Exact Metal block-release behavior during a real
  GPU fault or device teardown has **not** been tested; this is a lifetime risk, not a demonstrated
  leak in normal operation.

The event signal and feedback can arrive in either order from the CPU's point of view. Waiting
solely for feedback is insufficient to prove that the separately queued signal executed; waiting
solely for an event does not report the feedback error.

### 2. Error delivery can claim asynchronous upload success

The strict async buffer and texture upload completion blocks ignore their `NSError*` and schedule
`AsyncCallStatus::COMPLETED` (`MetalDriver.mm:88-160`). The wrapper also reports the error and
sets an unrecoverable driver error (`Metal4CommandBatch.mm:403-432`), but a caller may already
chain work from the success callback.

The existing public backend enum has only:

- `COMPLETED`: operation ran to completion.
- `CANCELED`: operation **never ran**.

See `backend/DriverEnums.h:1815-1840`. Relabelling a submitted GPU failure as `CANCELED` would
violate the documented contract; adding a failure status requires a cross-backend and caller audit.
`AsyncCompletion` uses a non-atomic `mCallback` exchange and is safe for the current single-owner
pattern; adding timeout, feedback and teardown paths that race to complete it would require
synchronization and exactly-once tests (`DriverBase.h:251-304`).

### 3. Readbacks and frame callbacks need separate failure contracts

For texture readback, the Metal 4 marker logs and flags an error but still calls `completeReadback`,
which reads the texture and schedules the descriptor callback (`MetalDriver.mm:2586-2634`).
For buffer readback, the copy from staging occurs only on success, but the descriptor is still
released on failure (`:2676-2689`). Their existing callback interfaces do not convey GPU success.
This is source-level analysis; no GPU-error test was performed.

Frame-scheduled and frame-completed marker callbacks discard the error and invoke the callback
(`MetalHandles.mm:531-547`, `:614-621`). Whether that callback means "notification completed" or
"a frame was successfully rendered/presented" must be resolved from the public API contract
before changing it. No failed-present experiment was performed.

Deferred operations in strict mode are gated by the event only (`MetalDriver.mm:3482-3522`);
they can remain pending forever when it never signals. They must be classified individually:
some are ordinary host notifications, while resource destruction/reuse may require a stronger
GPU-completion guarantee.

### 4. A failure can strand other queues

The strict async queue can wait on the main timeline's event (`Metal4CommandBatch.mm:403-417`).
The hybrid bridge has Metal 3/Metal 4 event dependencies (`:446-480`). If a producer signal does
not happen, downstream queue work may remain pending. There is no verified cancellation mechanism
in this implementation. Treating a forced event signal as recovery could allow dependent GPU work
to read incomplete data or access resources whose ownership is uncertain.

## Tests actually run

On Apple M6, macOS 27.2, with `MTL_DEBUG_LAYER=1` and `MTL_SHADER_VALIDATION=1`:

1. `metal_utils_test`, filter:
   `Metal4CommandSubmission.nativeTimelineOrdersBatches`,
   `Metal4CommandSubmission.nativeTimelineRetainsInflightState`,
   `Metal4CommandSubmission.nativeTimelineSeparatesFeedbackFromGpuCompletion`:
   **3/3 passed**. The third deliberately holds a callback and verifies that event completion and
   feedback completion are distinct; it releases the callback before exit.
2. `FILAMENT_METAL4_PURE=1 backend_test_mac -a metal -k`, filter
   `BackendTest.FenceUnrecoverableErrorInterruption`: **1/1 passed**. This injects the driver's
   error flag and checks the generic CPU fence waiter; it does not cause a GPU failure or test
   `finish()` interruption.

These tests do not prove failure recovery, a permanently missing callback, out-of-order error
delivery, or correctness of any proposed timeout policy.

## Proposed implementation and test sequence

1. Define explicit outcomes such as `SUCCESS`, `GPU_ERROR`, `TIMEOUT`, and `SHUTTING_DOWN`,
   distinguishing queue submission, GPU completion, callback delivery, and application-visible
   completion. Decide whether the public API must gain a failure result; do not silently map
   `GPU_ERROR` to either existing async status.
2. Use one shared, lifetime-safe error/shutdown state for main and async timelines. Publish an
   error **before** invoking optional callbacks, wake all relevant CPU waiters, and make callback
   completion idempotent under feedback/timeout/teardown races. Do not call user code under locks.
3. Give diagnostic waits finite deadlines. A timeout must stop new submissions and report
   indeterminate GPU progress; it must not reset the buffer pool, reuse staging memory, synthesize
   a successful event, or mark a failed readback valid. Decide separately how a process should
   terminate when no documented resource-retirement proof ever arrives.
4. Audit ownership of queues, allocators, residency sets, drawables, callbacks and descriptors in
   all states, including late feedback after driver destruction. Bound retained state and define an
   explicit terminal policy; do not assume a timeout alone permits release.
5. Add deterministic host-side fault injection around the submission/feedback abstraction:
   error feedback, deliberately delayed or withheld feedback, deliberately withheld event,
   out-of-order feedback, error during each wait, callback-after-timeout, concurrent shutdown and
   repeated completion. Tests that deliberately block GPU work must use an isolated process,
   finite watchdog and a guaranteed host-signalled gate; do not leave a GPU queue permanently
   blocked or alter system GPU settings.
6. Test buffer/texture readback and async uploads separately: no false success, no copying invalid
   data, exactly-once callback, and payload lifetime. Test `finish()` and `terminate()` separately,
   including worker drain and main/async dependencies. Retest Metal 3 and hybrid paths unchanged.
7. Only after the preceding tests define what recovery means at the application level: fail closed,
   destroy/recreate an engine and reload resources, or restart the process. Real GPU loss and OS
   recovery remain unverified until exercised on an appropriate isolated setup.

## Isolated deterministic injection: first matrix

On 2026-11-17, a standalone macOS process linked a **temporary copy** of
`Metal4CommandBatch.mm` against the existing debug backend. Only the copy was changed: a hook
intercepted the completion passed by the real Metal feedback handler, and one test omitted the
timeline's `signalEvent`. The GPU submitted a real, empty Metal 4 batch normally; errors and
missing/duplicate delivery were injected on the host side. No production source or runtime
switch was added. Each case ran in a fresh process with a 12-second external watchdog, with Metal
API and shader validation enabled.

| Case | Injected condition | Observed result |
| --- | --- | --- |
| Error feedback | Replace a successful completion's `NSError*` with `MTL4CommandQueueErrorInternal` | Event completed; feedback wait returned false; one callback saw the injected error. |
| Missing feedback | Hold the completion at a host semaphore | Event completed while finite feedback wait timed out; releasing the semaphore delivered one callback. This is delayed feedback, **not** an actually destroyed or permanently absent block. |
| Missing event | Omit the queue's `signalEvent` in the temporary copy | Feedback completed but the finite event wait timed out. No dependent GPU batch was submitted behind this missing signal. |
| Late feedback | Release held completion after the finite wait timed out | One callback arrived after timeout; the timeline subsequently reported feedback completion. |
| Owner shutdown | Destroy the timeline owner while its feedback completion was held, then release | A callback capturing independent shared test state arrived once. This does **not** test `MetalDriver::terminate()`, concurrent calls on a destroyed timeline object, or callback/user-resource teardown. |
| Out-of-order failure | Delay completion 1 on a separate host queue; inject error into completion 2 | Feedback wait through 2 failed while completion 1 was held; after release, wait through 1 succeeded and wait through 2 remained failed. This ordering was manufactured by the test hook. |
| Duplicate delivery | Invoke the same completion twice from the host hook | Two user completion invocations occurred. This is an adversarial injection, not a claim that Metal delivers the same feedback handler twice. |
| Error before callback return | Deliver an error to the completion, then hold its return | Event completed; finite feedback wait timed out while the error was already visible to the completion. After release, feedback wait returned false for the error. |

Each of the eight cases passed its **expected-observation assertions 10/10** (80 isolated process
runs). “Pass” here means the current behavior was observed as expected; it does not mean the
observed duplicate callback or lack of bounded shutdown is acceptable. `matrix.log` retains all
stdout/stderr and process results. No watchdog timed out. The loop's validation check recognizes
specific assertion/error strings and is not a complete classifier for all possible validation
messages.

The probe's `missing-feedback` and `late` cases share the same hold/release mechanism; they are not
independent implementations. The owner-shutdown case is a lifetime probe, not simultaneous
`submit`/`wait`/destructor access. No real GPU error, full driver error propagation, async upload
status, readback failure, `finish()`, or `terminate()` was injected.

### API and shutdown decision

- **Do not change the public `AsyncCallStatus` contract yet.** Add an explicit failure outcome only
  after auditing every backend and consumer; neither `COMPLETED` nor the existing “never ran”
  meaning of `CANCELED` describes a submitted GPU failure.
- A future internal wait API must distinguish **GPU failure**, **deadline expiry**, and
  **shutdown/cancellation**, rather than returning a single `bool`. Error publication must not
  depend on arbitrary user completion returning. Feedback, timeout and teardown need a shared,
  synchronized exactly-once state.
- A bounded wait is diagnostic, not proof of resource retirement. On timeout, stop new work and
  keep potentially in-flight allocations, allocator backing and callbacks alive until a documented
  retirement condition exists. If it never arrives, a process-level terminal policy is required;
  neither clearing the pool nor setting an event from the CPU is a demonstrated safe recovery.
- Before production changes, build a proper injectable seam and test real driver `finish()` /
  `terminate()`, main/worker cross-queue dependencies, actual callback ownership, and upload /
  readback status. The isolated probe supports these design choices but does not validate them.

Temporary reproducer:
`/private/var/folders/pj/pmvfnh412s70xx88r_ynh0dm0000gn/T/opencode/metal4-fault-injection/`
contains `Metal4CommandBatchFault.mm`, `fault_probe.mm`, `fault_probe`, `run_matrix.py` and
`matrix.log`. The directory is temporary and may be cleaned by the OS.

## Isolated real-driver injection: second matrix

The next experiment creates an actual `PlatformMetal`, `MetalDriver`, command stream, main
timeline and asynchronous worker timeline in a fresh process. It links the existing debug backend
against a separately compiled temporary copy of `Metal4CommandBatch.mm`; the injected copy
intercepts the feedback completion or suppresses the main timeline's signal. The actual
`MetalDriver::finish()` and `MetalDriver::terminate()` code remains unchanged. No test hooks were
added to the production library.

| Scenario | Deterministic injection | Observation |
| --- | --- | --- |
| Main feedback held | Hold the main batch's completion on a host semaphore | Actual `finish()` remained blocked during the 300 ms observation, then returned after release. |
| Main event missing | Suppress the main timeline's queue signal after a real empty batch | Actual `finish()` remained blocked. The test waits for successful feedback from that empty batch, then sets the isolated event **only to release the test process**; `finish()` returns. This is not a production recovery method. |
| `terminate()` while feedback held | Call actual `terminate()` on a driver thread while the injected completion is held | It remained blocked during observation and returned after the host gate was released. No other API call races with termination. |
| Async buffer error | Deliver a synthetic `MTL4CommandQueueErrorInternal` to the async buffer upload completion | The actual driver set its unrecoverable flag and the user callback fired once with `COMPLETED` (`0`). The disposable process exits without normal teardown after the injected fatal error. |
| Async late feedback | Hold the actual async buffer upload completion while `finish()` executes | `finish()` remained blocked; after release it returned and the user callback fired once. |
| Main → async dependency | A test-owned shared event temporarily gates a real empty main batch; the async upload waits on its timeline | Before releasing the gate, async event and feedback both timed out; after release, both completed and one callback fired. The timeline signal itself is normal in this case. |

Each scenario passed its expected-observation assertions **10/10**, for **60 separate process
runs**. Every process logged both Metal API and GPU validation enabled; the captured log contained
no matched assertion or validation-error strings, and no external watchdog timeout. A test “pass”
means the current behavior was reproduced, not that reporting an error as `COMPLETED` or blocking
indefinitely is correct.

### Corrections and limitations of the harness

- An early probe incorrectly enqueued `api.finish()` from a non-owner thread and hit the
  `CommandStream` thread-affinity assertion. The final harness enqueues on its owner thread and
  dispatches the recorded command on the test driver thread. The failed pilot is not included in
  the 60-run matrix.
- An early cross-queue pilot suppressed **both** main and async event signals; its async feedback
  arrived but its async event did not, and the watchdog terminated that disposable process. The
  final test gates a separate host-owned event and leaves both actual timeline signals intact.
  This correction prevents falsely attributing the missing async signal to the driver dependency.
- The event test's host signal is safe only under its narrow controlled premise: the actual empty
  producer batch has already returned successful feedback and there is no dependent GPU work.
  It must not be copied into production as a way to recover unknown work.
- The 300 ms observation shows blocking in a controlled finite window; it cannot prove behavior
  after an actual permanent GPU fault. The async-error test injects into feedback rather than
  causing a GPU failure, and it intentionally does not claim clean teardown.
- `terminate()` was tested while feedback was in flight, not against an indefinitely missing
  callback, simultaneous API use, late callback after full driver destruction, or failed worker
  drain. Texture upload, buffer/texture readback, frame presentation and actual GPU loss remain
  untested.

### Decision after the real-driver probe

The false `COMPLETED` status is now reproduced through the real strict async buffer upload path,
not merely inferred from source. A new failure outcome is necessary for a truthful asynchronous
API, but this experiment alone does not justify changing the public enum without auditing callers
and other backends. Likewise, a timeout path must not call the existing `terminate()` cleanup as
though `finish()` succeeded: `bufferPool->reset()` explicitly assumes no buffers remain in flight.

Next implementation step: design a test-only injectable submission seam and a shared terminal
state, then audit public status consumers and resource ownership. Validate exactly-once completion,
late callback after driver teardown, and bounded behavior under missing feedback/event **before**
switching the production strict path. Keep default Metal 3 and the existing hybrid mode unchanged.

Temporary reproducer:
`/private/var/folders/pj/pmvfnh412s70xx88r_ynh0dm0000gn/T/opencode/metal4-driver-fault/`
contains `Metal4CommandBatchFault.mm`, `driver_probe.mm`, `driver_probe`,
`run_driver_matrix.py`, and `driver-matrix.log`. The directory is temporary and may be removed by
the OS.

## Shared terminal state and explicit async failure: first implementation (historical)

The preceding observations describe the **pre-change** backend. The following changes were made
after those experiments:

- `AsyncCallStatus::FAILED` now means an operation ran or was submitted but did not complete
  successfully. Strict Metal 4 async buffer and texture upload feedback propagates this status.
  `CANCELED` retains its “never ran” meaning. Creation state treats any non-`COMPLETED` result as
  unusable, and the countdown aggregate gives `FAILED` precedence over `CANCELED`.
- `AsyncCompletion` uses an atomic exchange for competing schedule/abandon calls. This guarantees
  one winner only while callers separately guarantee the completion object and driver outlive all
  calls; it does not make a destroyed driver safe to access.
- Strict-mode main and worker timelines share `Metal4TerminalState`. A GPU error is published
  before the per-batch completion block and wakes the new typed waits. `GPU_ERROR` takes precedence
  over `SHUTTING_DOWN`. Timeline submission rejects a terminal state already observed; a submission
  racing the report can still be admitted.
- New `waitForFeedback` / `waitForEvent` distinguish `SUCCESS`, `GPU_ERROR`, `TIMEOUT`,
  `SHUTTING_DOWN`, and `INVALID` in this first version. Event waits use bounded 10 ms slices so
  they can notice shared terminal state. The later bounded-finish implementation adds
  `WORKLOAD_STALLED`, quarantine, and production shutdown handling.
- `FILAMENT_METAL4_TEST_SEAM` is OFF by default and requires a single-config macOS Debug test
  build. It intercepts feedback after a real Metal batch, allowing error, delay and duplicate
  delivery tests. The ordinary debug backend archive contains no `setMetal4FeedbackTestHook`
  symbol (`nm` checked).

### Verification

- Dedicated seam build, Metal API and shader validation: 3 fault-seam tests and 3 normal timeline
  tests passed. They cover injected error, duplicate delivery, finite feedback/event timeouts,
  shared error, shutdown state, rejection after terminal state, and releasing a separate
  host-owned test gate. They do not prove a real GPU hang is recoverable.
- Actual strict driver async buffer error: 10 isolated processes reported
  `FAULT_TEST_RESULT=PASS calls=1 status=2 injections=1 terminal=1`. The injected completion is
  delivered twice, but the user callback is delivered once with `FAILED`. The test deliberately
  exits the disposable process without pretending that fatal-error teardown is safe.
- Separate real-driver probes: worker error interrupts a held main feedback wait and injected
  shutdown interrupts `finish()`; each 10/10 isolated processes. These tests intentionally do not
  perform normal driver teardown after terminal failure.
- Normal debug backend with API and shader validation: strict Metal 4 202 passed / 14 skipped;
  default Metal 3 195 passed / 21 skipped; hybrid 197 passed / 19 skipped. `test_utils`: 369
  passed. Failure aggregation and failed creation tests: 2 passed.
- Android Java enum declarations were updated to match the new value; Web source searches found no
  `AsyncCallStatus` binding. Neither Android nor Web was built or run in this macOS-only task.

### Limitations at this stage (superseded by the bounded-wait implementation below)

At the time of this entry, `finish()` still waited indefinitely when neither an error nor shutdown
was reported. The next section supersedes this statement for the strict Metal 4 path.

## Admission races and texture readback failures

The immediately preceding limitation statement is historical. This follow-up covers strict async
upload admission and deterministic host-side readback feedback injection:

- The old async helper enqueued the external wait before the timeline's second terminal check.
  [INFERENCE] A terminal report between those steps could leave an orphan wait. `submitAfter` now
  performs one admission check before enqueueing either an external dependency wait or its batch.
  If a terminal state is observed, no queue wait is enqueued. Work that passes the
  check can still be submitted if a terminal report races it; this is deliberate, not evidence that
  the GPU has stopped. The hybrid Metal 3 bridge's external queue wait also uses this path.
- Strict queued buffer and texture jobs that have started but observe a terminal state before
  encoding or during submission report `FAILED`; `AsyncBufferRelease` schedules their original CPU
  descriptors exactly once. Already-admitted work retains its GPU resources as before and waits
  for actual feedback; if terminal state is observed at that point, its callback reports `FAILED`
  even when that batch's own feedback is successful. `CANCELED` still covers a job never run.
- A Metal 4 readback marker error no longer calls `getBytes:`. The host seam deliberately delivers
  a successful marker before the copy's feedback; natural Metal feedback reordering was not
  established by that test. The CPU read is now deferred until every feedback through the copy has
  returned successfully. Deferred notifications run outside the timeline lock; feedback waits
  do not declare success while an applicable notification is still running. An observed prior copy
  failure leaves the output untouched. If the marker is rejected due to terminal state, it also
  leaves the output untouched instead of falling back to a Metal 3 readback.
- The existing readback descriptor release callback has **no status argument**. It still runs to
  return ownership even when output was not filled, so callers must not infer valid pixels from
  that callback after a driver error. This change does not introduce a new public readback error API.

### Verification and limits

- The dedicated macOS Debug seam build passed 5 fault-seam tests and 3 normal timeline tests with
  Metal API and shader validation. These include an unsignaled dependency on a rejected batch,
  followed by a successful independent queue signal; its host-owned test gate is released even on
  failure. A separate test verifies feedback waits do not succeed during a held notification;
  the hybrid buffer-upload bridge test also passed.
- Eleven individual real-driver test scenarios were each run in 10 disposable processes under an
  external 20-second watchdog. They cover queued buffer + texture rejection, each upload type
  immediately before and after admission, duplicate buffer/texture error feedback, and four
  readback cases (marker feedback delivered before copy feedback, copy error, marker error, and
  rejection between the copy and marker).
  The new upload cases checked `FAILED`, one callback and one CPU descriptor release; the original
  buffer-feedback case checked one `FAILED` callback but did not count its descriptor release.
  Readback checked unchanged sentinel bytes on errors, correct bytes on reordered success, and one
  descriptor release despite adversarial duplicate delivery. Tests intercept delivery after real
  Metal feedback; they do **not** inject an actual GPU fault.
- The strict Metal 4 macOS backend regression passed 202 / skipped 14; default Metal 3 passed 195 /
  skipped 21; the separately selected Metal 3 / Metal 4 hybrid passed 197 / skipped 19.
  `test_utils` passed 369 and the two creation / aggregation tests passed. A desktop Debug build
  succeeded with one linker warning about a duplicate `libs/utils/libutils.a`; a later incremental
  Debug build logged no warnings. Android, Web and iOS were not built or run.
- The temporary runner and raw evidence are
  `/private/var/folders/pj/pmvfnh412s70xx88r_ynh0dm0000gn/T/opencode/metal4-driver-fault/run_admission_matrix.py`
  and `admission-matrix.log` in that directory. Normal mode has no feedback, admission, or
  timeline-feedback test-hook symbols (`nm` checked).
- These tests use releasable host gates and exit the faulted driver without normal teardown. They
  do not prove safe destruction after missing feedback, a permanently unsignaled event, real GPU
  failure, or a late callback after driver destruction. Production shutdown still does not publish
  `SHUTTING_DOWN`; `finish()` can still wait indefinitely without a terminal signal. The timeout
  result is not permission to recycle GPU resources. A pending readback may also remain pending if
  the required feedback never arrives. Cross-binding failure delivery remains unverified.

## Bounded finish, production shutdown, quarantine, and late callbacks

The strict Metal 4 path now has a conservative host-side deadline and a separate retirement policy:

- `FILAMENT_METAL4_FINISH_TIMEOUT_MS` controls the strict Metal 4 `finish()` / `terminate()` wait;
  the default is 5000 ms, and `0` is accepted for deterministic tests. The deadline is not a GPU
  completion signal. `Metal4TerminalState::Reason::WORKLOAD_STALLED` records that the host-side
  completion or retirement contract exceeded its deadline; it is distinct from `GPU_ERROR` and
  `SHUTTING_DOWN`.
- `waitForMetal4Idle` waits for the shared GPU event before treating resources as retired. It then
  gives feedback a finite wait as well. If the event deadline expires, pending feedback receives a
  synthetic `WORKLOAD_STALLED` error, the main and async timeline states enter a process-lifetime
  retirement registry, deferred destruction and buffer-pool reset are skipped, and the driver is
  marked unrecoverable. No event is fabricated and no allocator/residency state is reset.
- If the event has retired but feedback has not, GPU resource retirement is proven, but pending
  feedback is failed and the driver remains fail-closed. This avoids waiting forever without
  claiming that a timeout means the GPU stopped using resources.
- Production `MetalDriver::terminate()` submits already encoded work, publishes
  `SHUTTING_DOWN` before stopping the async worker, drains queued jobs, and waits for actual event
  retirement independently of the terminal state. New submissions are rejected after publication.
  A shutdown timeout follows the same quarantine policy.
- `Metal4CommandBatch` state is registered until its event retires, not merely until feedback
  returns. The process-lifetime registry intentionally leaks uncertain state if the GPU event never
  arrives; this is the safe side of the ownership contract. A later event callback removes it.
- Destruction clears `DriverLifetimeTracker::driver` before context storage is freed. Late feedback
  therefore either finds no live driver or reaches a retained timeline state; it does not
  dereference the destroyed `MetalContext` or `MetalDriver`.

### Verification

- The dedicated seam timeline run passed 8 tests with API and shader validation, including
  terminal-state priority, finite waits, rejected dependencies, deferred feedback notifications,
  and normal timeline ordering.
- An isolated real-driver finish test held a real Metal 4 queue gate with no feedback and no
  terminal signal. With `FILAMENT_METAL4_FINISH_TIMEOUT_MS=20`, `finish()` returned in 20--22 ms,
  reported `WORKLOAD_STALLED`, delivered one failed completion, and set
  `metal4Quarantined=1`. The gate was then released; no test-side signal was used to claim the
  earlier timeout was safe.
- An isolated real-driver shutdown test published `SHUTTING_DOWN`, held a real queue gate, returned
  in 22 ms, quarantined the batch, and skipped buffer-pool reset. A separate isolated real-driver
  destruction test held a feedback block, stopped the worker without
  calling the normal terminate path, destroyed the driver, and delivered an injected late error.
  It reported `LATE_FEEDBACK_RESULT=PASS held=1 completion_calls=1` under API and shader validation.
  The test exits the disposable process after the assertion.
- The 11 prior upload/readback scenarios remained 10/10 each after this change. macOS regressions
  remained strict Metal 4 202 passed / 14 skipped, default Metal 3 195 passed / 21 skipped,
  independent hybrid 197 passed / 19 skipped, and `test_utils` 369 passed. Android, Web, and iOS
  were not built or run.

### Remaining limits

The quarantine is intentionally conservative and process-lifetime: a permanently missing event
does not prove a recoverable driver, and it may retain Metal objects until process exit. Actual GPU
device loss, OS-level reset behavior, and a production process that continues after an unrecoverable
driver error remain unverified. The public readback callback still has no error field, and no new
public readback failure API was added. A host timeout must never be used as permission to reuse
resources.

## MetalFX Temporal / Temporal Denoised first-pass mapping

The current Filament integration follows
`/Volumes/LexarSSD/Bottles/wined3dmetal/d3d11-demo/bridge/metalfx-reference.md` through the
existing FrameGraph and `Metal4CommandBatch` abstraction:

- The two opt-ins are `FILAMENT_METAL4_PURE=1 FILAMENT_METAL4_TEMPORAL=1` for
  `MTL4FXTemporalScaler`, and `FILAMENT_METAL4_PURE=1 FILAMENT_METAL4_TEMPORAL_DENOISED=1` for
  `MTL4FXTemporalDenoisedScaler`. Denoised takes precedence if both are enabled. The default Metal
  3 path and the independent `FILAMENT_METAL4_HYBRID=1` path do not create a scaler. If both opt-ins
  are absent, no temporal reconstruction is applied.
- Both modes use a shared object motion-vector pass and a MetalFX-specific jitter sequence.
  The scaler owns the history, which is reset when switching modes or Views. Both passes receive
  color/depth/motion/jitter; the denoised pass additionally
  receives the current unjittered world-to-view and view-to-clip matrices plus normal, diffuse-albedo,
  specular-albedo and roughness targets. Motion scale is inverted because Filament stores
  `uvCurr - uvPrev` while the SDK expects a vector toward the previous pixel.
- The backend caches each scaler by input/output dimensions and native formats, uses the matching
  `newTemporalScalerWithDevice:compiler:` or `newTemporalDenoisedScalerWithDevice:compiler:`,
  queries `supportsMetal4FX:`, assigns the scaler fence, registers color/depth/motion/semantic/output allocations in
  `Metal4CommandBatch`, encodes an `id<MTL4CommandBuffer>`, and submits through
  `submitMetal4HybridBatch`. It does not bypass the existing Metal 4 residency/timeline path.
- The denoised path now adds a material semantic MRT producer using two internal surface variants:
  `GBUF` writes world-space normal (encoded to `[0,1]`), diffuse/specular albedo, perceptual
  roughness, reactive mask, and a cleared overlay; `GBUF_OVERLAY` writes reactive mask plus the
  linear transparency overlay for alpha-blended materials. The pass reuses the scene's material
  code, skinning/instancing, color-pass descriptor set, and a separate semantic depth buffer.
  The normal encoding and perceptual-roughness choice are integration conventions (`[INFERENCE]`);
  the SDK header does not define their material-space encoding.
- Older or custom `.filamat` packages that do not contain these optional variants are skipped by
  the semantic pass and retain the neutral clear value for those pixels. This is an explicit
  compatibility fallback, not a claim that those pixels have material-correct semantics. A
  `TRANSLUCENT` view still uses the existing fallback; blended materials inside an otherwise
  opaque view use the overlay pass.
- The backend now enables and binds `reactiveMaskTexture` and `transparencyOverlayTexture` on
  `MTL4FXTemporalDenoisedScaler`, includes their formats in the scaler cache key, and registers
  both allocations in `Metal4CommandBatch`.
- When the opt-in is active, the initial scene configuration forces `MSAA=0x` (`enabled=false`,
  `sampleCount=0`) and disables
  buffer padding so MetalFX input and output sizes do not trigger unsupported downscaling.
  Output textures receive `ShaderWrite` usage through the existing `BLIT_DST` mapping only while
  this opt-in is enabled.

### Runtime verification

On Apple M6/macOS 27.2 with Metal API and shader validation, the actual
`kdr_scene.glb` was run headless through `samples/gltf_viewer`:

- current semantic producer: DENOISED 2 frames, exit 0, non-black `584x640` screenshot;
- current ordinary Temporal path: 5 frames, exit 0, non-black `584x640` screenshot;
- static orbit: 60 frames, exit 0, non-black `584x640` screenshot;
- orbit motion: 120 frames at fixed `0.016` s timestep, exit 0;
- fast flight: 240 frames at fixed `0.004` s timestep, exit 0;
- the scene contains 5 `MASK` materials; these use the opaque/alpha-mask semantic producer. A
  separate true `BLEND` quality scene is still required to validate overlay accumulation;
- opt-in off in pure Metal 4 and opt-in on with Metal 3 both produced no MetalFX encode and exited
  without validation errors, preserving fallback behavior.

This proves scaler creation, encoder/residency wiring, FrameHistory/motion-vector plumbing,
material-pass execution, optional mask/overlay binding, and fallback stability. It does not yet
prove image-quality parity with Cinema 4D, true transparent overlay quality, or the SDK's exact
normal/roughness semantic convention. The next required step is static/camera/object/alpha-blend
reference-image comparison plus a material package containing the new variants.
