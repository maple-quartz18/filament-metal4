/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef TNT_METAL4COMMANDBATCH_H
#define TNT_METAL4COMMANDBATCH_H

#import <Metal/Metal.h>

#include <memory>

#include <stddef.h>
#include <stdint.h>

#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
namespace filament::backend {

struct MetalContext;

// Shared by the main and worker timelines. A reported error is terminal for the driver; timeout
// alone is not GPU completion and does not permit resource retirement.
class API_AVAILABLE(macos(26.0), ios(26.0)) Metal4TerminalState {
public:
    // WORKLOAD_STALLED is a host-side deadline state. It does not assert that the GPU stopped
    // touching resources.
    enum class Reason : uint8_t { NONE, SHUTTING_DOWN, WORKLOAD_STALLED, GPU_ERROR };
    Metal4TerminalState();
    ~Metal4TerminalState();
    Metal4TerminalState(const Metal4TerminalState&) = delete;
    Metal4TerminalState& operator=(const Metal4TerminalState&) = delete;
    // GPU_ERROR dominates SHUTTING_DOWN if both are observed.
    void report(Reason reason) noexcept;
    Reason reason() const noexcept;

private:
    struct State;
    std::shared_ptr<State> mState;
    friend class Metal4SubmissionTimeline;
};

#if defined(FILAMENT_METAL4_TEST_SEAM)
// Test builds only. The hook must deliver or retain the block and must not outlive its test.
using Metal4FeedbackTestHook = void (*)(id, void (^)(NSError*), NSError*);
void setMetal4FeedbackTestHook(Metal4FeedbackTestHook hook) noexcept;
using Metal4TimelineFeedbackTestHook = void (*)(id, uint64_t, void (^)(NSError*), NSError*);
void setMetal4TimelineFeedbackTestHook(Metal4TimelineFeedbackTestHook hook) noexcept;
enum class Metal4AdmissionTestStage : uint8_t { BEFORE_CHECK, ADMITTED };
using Metal4AdmissionTestHook = void (*)(id, Metal4AdmissionTestStage);
void setMetal4AdmissionTestHook(Metal4AdmissionTestHook hook) noexcept;
#endif

API_AVAILABLE(macos(26.0), ios(26.0))
NSError* makeMetal4TerminalError(Metal4TerminalState::Reason reason) noexcept;

API_AVAILABLE(macos(26.0), ios(26.0))
bool isMetal4TerminalError(NSError* error) noexcept;

// Single-threaded encoding. Each batch owns its allocator and residency set until GPU completion.
// Callers must also keep non-allocation objects (such as pipeline states) alive until completion.
class API_AVAILABLE(macos(26.0), ios(26.0)) Metal4CommandBatch {
public:
    Metal4CommandBatch(id<MTLDevice> device, id<MTL4CommandQueue> queue);
    ~Metal4CommandBatch();
    Metal4CommandBatch(const Metal4CommandBatch&) = delete;
    Metal4CommandBatch& operator=(const Metal4CommandBatch&) = delete;

    explicit operator bool() const noexcept { return bool(mState); }
    id<MTL4CommandBuffer> getCommandBuffer() const noexcept;
    id<MTL4CommandQueue> getQueue() const noexcept;
    // Memoryless attachments and drawable-owned residency must be handled separately.
    bool addAllocation(id<MTLAllocation> allocation) noexcept;
    // Attach an externally managed set, such as CAMetalLayer's drawable residency set.
    bool useResidencySet(id<MTLResidencySet> residencySet) noexcept;
    // Mark an allocation resident through an externally managed set, without adding it to ours.
    bool useExternalAllocation(id<MTLAllocation> allocation,
            id<MTLResidencySet> residencySet) noexcept;
    bool isExternalAllocation(id<MTLAllocation> allocation) const noexcept;
    // Retain non-allocation objects (e.g. pipeline states and argument tables) through completion.
    bool retainObject(id object) noexcept;
    bool retainSharedObject(std::shared_ptr<void> object) noexcept;
    bool submit(void (^completion)(NSError*)) noexcept;

private:
    struct State;
    std::shared_ptr<State> mState;
    friend class Metal4SubmissionTimeline;
};

// A single submission-thread timeline backed entirely by a Metal 4 queue and a shared event.
// Each submission waits on its predecessor; this conservatively serializes GPU batches.
// Feedback handlers can run independently of the GPU event signal and in an unspecified order.
class API_AVAILABLE(macos(26.0), ios(26.0)) Metal4SubmissionTimeline {
public:
    Metal4SubmissionTimeline(id<MTLDevice> device, id<MTL4CommandQueue> queue,
            std::shared_ptr<Metal4TerminalState> terminal = {});
    ~Metal4SubmissionTimeline();
    Metal4SubmissionTimeline(const Metal4SubmissionTimeline&) = delete;
    Metal4SubmissionTimeline& operator=(const Metal4SubmissionTimeline&) = delete;

    explicit operator bool() const noexcept { return bool(mState); }
    // Returns zero on failure or after a terminal state is observed; valid values begin at one.
    // A submission already racing a terminal report may still be admitted.
    uint64_t submit(Metal4CommandBatch& batch, void (^completion)(NSError*)) noexcept;
    enum class SubmitStatus : uint8_t { SUBMITTED, TERMINAL, INVALID };
    struct SubmitResult {
        SubmitStatus status;
        uint64_t value;
    };
    // The dependency wait is enqueued only after admission, immediately before this batch.
    // An admitted submission may proceed even if terminal state is reported concurrently.
    SubmitResult submitAfter(Metal4CommandBatch& batch, id<MTLEvent> dependency,
            uint64_t dependencyValue, void (^completion)(NSError*)) noexcept;
    uint64_t lastSubmitted() const noexcept;
    // Keep the returned event alive while another queue is waiting on a submitted value.
    id<MTLSharedEvent> getEvent() const noexcept;
    // GPU event only: neither feedback delivery nor successful execution is guaranteed.
    bool waitUntilCompleted(uint64_t value, uint64_t timeoutMs) const noexcept;
    // Waits until all feedback callbacks up to value have returned, including error reporting.
    // Returns false on timeout or if any workload through value reported a GPU error.
    // This does not wait for the separate GPU event. UINT64_MAX means no timeout.
    // Must not be called from a callback belonging to this timeline.
    bool waitUntilFeedback(uint64_t value, uint64_t timeoutMs) const noexcept;
    // Invoke without blocking once every feedback through this submitted value has returned, or
    // once an error through that value is known. The callback can run on a feedback thread. The
    // value must have been obtained from this timeline's submission thread before registration.
    void afterFeedback(uint64_t value, void (^completion)(bool)) const noexcept;
    enum class WaitResult : uint8_t {
        SUCCESS, GPU_ERROR, TIMEOUT, SHUTTING_DOWN, WORKLOAD_STALLED, INVALID
    };
    // These waits may return on terminal error even if the corresponding GPU work or callback
    // has not retired. A non-success result is never permission to release in-flight resources.
    WaitResult waitForFeedback(uint64_t value, uint64_t timeoutMs) const noexcept;
    WaitResult waitForEvent(uint64_t value, uint64_t timeoutMs) const noexcept;
    // Synthetic failure delivery does not retire GPU resources. In-flight batch state remains
    // retained until the corresponding GPU event is observed.
    void abortPendingFeedback(uint64_t value, NSError* error) noexcept;
    // Keep this timeline state alive independently of MetalDriver if retirement is uncertain.
    void quarantine() const noexcept;

private:
    struct State;
    std::shared_ptr<State> mState;
};

// Driver thread only. Copies the source bytes immediately and batches consecutive uploads.
// A pending batch must be flushed before subsequent GPU operations or a driver flush.
API_AVAILABLE(macos(26.0), ios(26.0))
bool enqueueMetal4BufferUpload(MetalContext& context, id<MTLBuffer> destination,
        const void* source, size_t size, size_t destinationOffset) noexcept;

API_AVAILABLE(macos(26.0), ios(26.0))
void flushMetal4BufferUploads(MetalContext& context) noexcept;

// Worker-thread helpers. The async queue has a separate single-worker timeline; an optional
// event/value orders it after work submitted on the driver thread before the job was queued.
API_AVAILABLE(macos(26.0), ios(26.0))
bool encodeMetal4BufferCopy(Metal4CommandBatch& batch, id<MTLDevice> device,
        id<MTLBuffer> destination, const void* source, size_t size, size_t offset) noexcept;

API_AVAILABLE(macos(26.0), ios(26.0))
Metal4SubmissionTimeline::SubmitStatus submitMetal4AsyncBatch(
        MetalContext& context, Metal4CommandBatch& batch,
        id<MTLSharedEvent> dependency, uint64_t value, NSString* operation,
        void (^completion)(NSError*)) noexcept;

// Driver thread only. In hybrid mode, bridge pending and subsequent Metal 3 work. In strict
// Metal 4 mode, submit directly to the native timeline. Returns false if unavailable.
API_AVAILABLE(macos(26.0), ios(26.0))
bool submitMetal4HybridBatch(MetalContext& context, Metal4CommandBatch& batch,
        NSString* operation, void (^completion)(NSError*) = nil) noexcept;

} // namespace filament::backend
#endif

#endif // TNT_METAL4COMMANDBATCH_H
