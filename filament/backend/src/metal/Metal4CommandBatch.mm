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

#include "Metal4CommandBatch.h"

#include "MetalContext.h"
#include "MetalDriver.h"

#include <utils/Condition.h>
#include <utils/Logger.h>
#include <utils/Mutex.h>
#include <utils/Panic.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <set>
#include <vector>

#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
namespace filament::backend {

namespace {

NSString* const kMetal4TerminalErrorDomain = @"com.google.filament.metal4.terminal";

API_AVAILABLE(macos(26.0), ios(26.0))
int terminalPriority(Metal4TerminalState::Reason reason) noexcept {
    switch (reason) {
        case Metal4TerminalState::Reason::GPU_ERROR:
            return 3;
        case Metal4TerminalState::Reason::WORKLOAD_STALLED:
            return 2;
        case Metal4TerminalState::Reason::SHUTTING_DOWN:
            return 1;
        case Metal4TerminalState::Reason::NONE:
            return 0;
    }
    return 0;
}

class Metal4RetirementRegistry {
public:
    void retain(void* key, std::shared_ptr<void> owner) noexcept {
        utils::LockGuard const lock(mMutex);
        mOwners[key] = std::move(owner);
    }

    void release(void* key) noexcept {
        utils::LockGuard const lock(mMutex);
        mOwners.erase(key);
    }

private:
    utils::Mutex mMutex;
    std::map<void*, std::shared_ptr<void>> mOwners UTILS_GUARDED_BY(mMutex);
};

Metal4RetirementRegistry& retirementRegistry() noexcept {
    // Intentionally process-lifetime: a permanently missing GPU signal must not release Metal
    // objects during static destruction after the Metal runtime has already begun shutting down.
    static auto* registry = new Metal4RetirementRegistry;
    return *registry;
}

} // namespace

NSError* makeMetal4TerminalError(Metal4TerminalState::Reason reason) noexcept {
    NSInteger const code = static_cast<NSInteger>(reason);
    return [NSError errorWithDomain:kMetal4TerminalErrorDomain code:code userInfo:nil];
}

bool isMetal4TerminalError(NSError* error) noexcept {
    return error && [error.domain isEqualToString:kMetal4TerminalErrorDomain];
}

#if defined(FILAMENT_METAL4_TEST_SEAM)
static std::atomic<Metal4FeedbackTestHook> gFeedbackTestHook{nullptr};
static std::atomic<Metal4TimelineFeedbackTestHook> gTimelineFeedbackTestHook{nullptr};
static std::atomic<Metal4AdmissionTestHook> gAdmissionTestHook{nullptr};

void setMetal4FeedbackTestHook(Metal4FeedbackTestHook hook) noexcept {
    gFeedbackTestHook.store(hook, std::memory_order_release);
}

void setMetal4TimelineFeedbackTestHook(Metal4TimelineFeedbackTestHook hook) noexcept {
    gTimelineFeedbackTestHook.store(hook, std::memory_order_release);
}

void setMetal4AdmissionTestHook(Metal4AdmissionTestHook hook) noexcept {
    gAdmissionTestHook.store(hook, std::memory_order_release);
}
#endif

struct Metal4CommandBatch::State {
    id<MTL4CommandQueue> queue = nil;
    id<MTL4CommandBuffer> commandBuffer = nil;
    id<MTL4CommandAllocator> allocator = nil;
    id<MTLResidencySet> residency = nil;
    NSMutableArray<id<MTLAllocation>>* allocations = nil;
    NSMutableSet<id<MTLAllocation>>* externalAllocations = nil;
    NSMutableArray* objects = nil;
    std::vector<std::shared_ptr<void>> sharedObjects;
    bool submitted = false;
};

Metal4CommandBatch::Metal4CommandBatch(id<MTLDevice> device, id<MTL4CommandQueue> queue) {
    if (!device || !queue || queue.device != device) {
        return;
    }
    auto state = std::make_shared<State>();
    state->queue = queue;
    state->allocator = [device newCommandAllocator];
    state->commandBuffer = [device newCommandBuffer];
    state->residency = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new]
                                                     error:nil];
    state->allocations = [NSMutableArray new];
    state->externalAllocations = [NSMutableSet new];
    state->objects = [NSMutableArray new];
    if (!state->allocator || !state->commandBuffer || !state->residency || !state->allocations ||
            !state->externalAllocations || !state->objects) {
        return;
    }
    [state->commandBuffer beginCommandBufferWithAllocator:state->allocator];
    [state->commandBuffer useResidencySet:state->residency];
    mState = std::move(state);
}

Metal4CommandBatch::~Metal4CommandBatch() {
    if (mState && !mState->submitted) {
        [mState->commandBuffer endCommandBuffer];
    }
}

id<MTL4CommandBuffer> Metal4CommandBatch::getCommandBuffer() const noexcept {
    return mState && !mState->submitted ? mState->commandBuffer : nil;
}

id<MTL4CommandQueue> Metal4CommandBatch::getQueue() const noexcept {
    return mState && !mState->submitted ? mState->queue : nil;
}

bool Metal4CommandBatch::addAllocation(id<MTLAllocation> allocation) noexcept {
    if (!mState || mState->submitted || !allocation) {
        return false;
    }
    if ([mState->externalAllocations containsObject:allocation]) {
        return true;
    }
    if (![mState->residency containsAllocation:allocation]) {
        [mState->residency addAllocation:allocation];
        [mState->allocations addObject:allocation];
    }
    return true;
}

bool Metal4CommandBatch::retainObject(id object) noexcept {
    if (!mState || mState->submitted || !object) {
        return false;
    }
    [mState->objects addObject:object];
    return true;
}

bool Metal4CommandBatch::retainSharedObject(std::shared_ptr<void> object) noexcept {
    if (!mState || mState->submitted || !object) {
        return false;
    }
    mState->sharedObjects.push_back(std::move(object));
    return true;
}

bool Metal4CommandBatch::useResidencySet(id<MTLResidencySet> residencySet) noexcept {
    if (!mState || mState->submitted || !residencySet) {
        return false;
    }
    [mState->commandBuffer useResidencySet:residencySet];
    [mState->objects addObject:residencySet];
    return true;
}

bool Metal4CommandBatch::useExternalAllocation(
        id<MTLAllocation> allocation, id<MTLResidencySet> residencySet) noexcept {
    if (!mState || mState->submitted || !allocation || !residencySet) {
        return false;
    }
    if (![mState->externalAllocations containsObject:allocation]) {
        [mState->commandBuffer useResidencySet:residencySet];
        [mState->objects addObject:residencySet];
        [mState->externalAllocations addObject:allocation];
    }
    return true;
}

bool Metal4CommandBatch::isExternalAllocation(id<MTLAllocation> allocation) const noexcept {
    return mState && !mState->submitted && allocation &&
            [mState->externalAllocations containsObject:allocation];
}

bool Metal4CommandBatch::submit(void (^completion)(NSError*)) noexcept {
    if (!mState || mState->submitted) {
        return false;
    }
    auto state = mState;
    [state->commandBuffer endCommandBuffer];
    [state->residency commit];
    MTL4CommitOptions* options = [MTL4CommitOptions new];
    [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        // Metal 4 command buffers don't retain allocations or allocator backing memory.
        (void) state;
        if (completion) {
#if defined(FILAMENT_METAL4_TEST_SEAM)
            if (auto hook = gFeedbackTestHook.load(std::memory_order_acquire)) {
                hook(state->queue, completion, feedback.error);
                return;
            }
#endif
            completion(feedback.error);
        }
    }];
    state->submitted = true;
    id<MTL4CommandBuffer> commands[] = { state->commandBuffer };
    [state->queue commit:commands count:1 options:options];
    return true;
}

struct Metal4TerminalState::State {
    mutable utils::Mutex mutex;
    utils::Condition condition;
    Reason value UTILS_GUARDED_BY(mutex) = Reason::NONE;
};

Metal4TerminalState::Metal4TerminalState() : mState(std::make_shared<State>()) {}
Metal4TerminalState::~Metal4TerminalState() = default;

void Metal4TerminalState::report(Reason reason) noexcept {
    if (reason == Reason::NONE) {
        return;
    }
    utils::LockGuard const lock(mState->mutex);
    if (terminalPriority(reason) > terminalPriority(mState->value)) {
        mState->value = reason;
    }
    mState->condition.notify_all();
}

Metal4TerminalState::Reason Metal4TerminalState::reason() const noexcept {
    utils::LockGuard const lock(mState->mutex);
    return mState->value;
}

struct Metal4SubmissionTimeline::State {
    id<MTL4CommandQueue> queue = nil;
    id<MTLSharedEvent> event = nil;
    MTLSharedEventListener* listener = nil;
    std::shared_ptr<Metal4TerminalState> terminal;
    uint64_t lastSubmitted = 0; // submission thread only

    utils::Mutex feedbackMutex;
    utils::Condition feedbackCondition;
    uint64_t feedbackCompleted UTILS_GUARDED_BY(feedbackMutex) = 0;
    uint64_t firstFeedbackFailure UTILS_GUARDED_BY(feedbackMutex) = 0;
    std::set<uint64_t> outOfOrderFeedback UTILS_GUARDED_BY(feedbackMutex);
    struct FeedbackWaiter {
        uint64_t value;
        void (^completion)(bool);
    };
    std::vector<FeedbackWaiter> feedbackWaiters UTILS_GUARDED_BY(feedbackMutex);
    std::multiset<uint64_t> activeNotifications UTILS_GUARDED_BY(feedbackMutex);
    std::map<uint64_t, void (^)(NSError*)> pendingFeedback UTILS_GUARDED_BY(feedbackMutex);

    utils::Mutex inFlightMutex;
    std::map<uint64_t, std::shared_ptr<void>> inFlightBatches UTILS_GUARDED_BY(inFlightMutex);

    bool hasRetirementWork() noexcept {
        {
            utils::LockGuard const lock(inFlightMutex);
            if (!inFlightBatches.empty()) {
                return true;
            }
        }
        utils::LockGuard const lock(feedbackMutex);
        return !pendingFeedback.empty();
    }

    void maybeReleaseQuarantine() noexcept {
        if (!hasRetirementWork()) {
            retirementRegistry().release(this);
        }
    }

    void retireThrough(uint64_t value) noexcept {
        {
            utils::LockGuard const lock(inFlightMutex);
            for (auto it = inFlightBatches.begin();
                    it != inFlightBatches.end() && it->first <= value;) {
                it = inFlightBatches.erase(it);
            }
        }
        maybeReleaseQuarantine();
    }

    void removeInFlight(uint64_t value) noexcept {
        {
            utils::LockGuard const lock(inFlightMutex);
            inFlightBatches.erase(value);
        }
        maybeReleaseQuarantine();
    }

    void removePendingFeedback(uint64_t value) noexcept {
        {
            utils::LockGuard const lock(feedbackMutex);
            pendingFeedback.erase(value);
        }
        maybeReleaseQuarantine();
    }

    bool feedbackSettled(uint64_t value) const noexcept UTILS_REQUIRES(feedbackMutex) {
        return feedbackCompleted >= value &&
                (activeNotifications.empty() || *activeNotifications.begin() > value);
    }

    void completeFeedback(uint64_t value, bool failed) noexcept {
        struct Ready {
            FeedbackWaiter waiter;
            bool success;
        };
        std::vector<Ready> ready;
        {
            utils::LockGuard const lock(feedbackMutex);
            if (failed && (!firstFeedbackFailure || value < firstFeedbackFailure)) {
                firstFeedbackFailure = value;
            }
            if (value == feedbackCompleted + 1) {
                feedbackCompleted = value;
                while (feedbackCompleted != UINT64_MAX &&
                        outOfOrderFeedback.erase(feedbackCompleted + 1)) {
                    ++feedbackCompleted;
                }
            } else {
                outOfOrderFeedback.insert(value);
            }
            for (auto it = feedbackWaiters.begin(); it != feedbackWaiters.end();) {
                bool const failure = firstFeedbackFailure && firstFeedbackFailure <= it->value;
                if (failure || feedbackCompleted >= it->value) {
                    ready.push_back({ *it, !failure });
                    activeNotifications.insert(it->value);
                    it = feedbackWaiters.erase(it);
                } else {
                    ++it;
                }
            }
        }
        // Never invoke client code under the feedback lock. Waiters through the notification's
        // value remain unsettled until it returns, so finish cannot race a queued readback release.
        for (auto const& item : ready) {
            item.waiter.completion(item.success);
            utils::LockGuard const lock(feedbackMutex);
            activeNotifications.erase(activeNotifications.find(item.waiter.value));
        }
        feedbackCondition.notify_all();
    }
};

Metal4SubmissionTimeline::Metal4SubmissionTimeline(
        id<MTLDevice> device, id<MTL4CommandQueue> queue,
        std::shared_ptr<Metal4TerminalState> terminal) {
    if (!device || !queue || queue.device != device) {
        return;
    }
    auto state = std::make_shared<State>();
    state->queue = queue;
    state->terminal = terminal ? std::move(terminal) : std::make_shared<Metal4TerminalState>();
    state->event = [device newSharedEvent];
    state->listener = [MTLSharedEventListener sharedListener];
    if (state->event && state->listener) {
        mState = std::move(state);
    }
}

Metal4SubmissionTimeline::~Metal4SubmissionTimeline() = default;

uint64_t Metal4SubmissionTimeline::submit(
        Metal4CommandBatch& batch, void (^completion)(NSError*)) noexcept {
    return submitAfter(batch, nil, 0, completion).value;
}

Metal4SubmissionTimeline::SubmitResult Metal4SubmissionTimeline::submitAfter(
        Metal4CommandBatch& batch, id<MTLEvent> dependency, uint64_t dependencyValue,
        void (^completion)(NSError*)) noexcept {
    if (!mState || !batch || batch.getQueue() != mState->queue ||
            mState->lastSubmitted == UINT64_MAX || (dependencyValue && !dependency)) {
        return { SubmitStatus::INVALID, 0 };
    }
    auto state = mState;
#if defined(FILAMENT_METAL4_TEST_SEAM)
    if (auto hook = gAdmissionTestHook.load(std::memory_order_acquire)) {
        hook(state->queue, Metal4AdmissionTestStage::BEFORE_CHECK);
    }
#endif
    if (state->terminal->reason() != Metal4TerminalState::Reason::NONE) {
        return { SubmitStatus::TERMINAL, 0 };
    }
#if defined(FILAMENT_METAL4_TEST_SEAM)
    if (auto hook = gAdmissionTestHook.load(std::memory_order_acquire)) {
        hook(state->queue, Metal4AdmissionTestStage::ADMITTED);
    }
#endif
    const uint64_t value = state->lastSubmitted + 1;
    if (dependencyValue) {
        [state->queue waitForEvent:dependency value:dependencyValue];
    }
    if (state->lastSubmitted) {
        [state->queue waitForEvent:state->event value:state->lastSubmitted];
    }
    auto delivered = std::make_shared<std::atomic<bool>>(false);
    std::weak_ptr<State> weakState = state;
    void (^deliver)(NSError*) = ^(NSError* error) {
        if (delivered->exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        auto current = weakState.lock();
        if (!current) {
            return;
        }
        current->removePendingFeedback(value);
        if (error && !isMetal4TerminalError(error)) {
            current->terminal->report(Metal4TerminalState::Reason::GPU_ERROR);
        }
        if (completion) {
            completion(error);
        }
        current->completeFeedback(value, error != nil);
        {
            utils::LockGuard const lock(current->terminal->mState->mutex);
            current->terminal->mState->condition.notify_all();
        }
    };
    {
        utils::LockGuard const lock(state->feedbackMutex);
        state->pendingFeedback[value] = deliver;
    }
    {
        utils::LockGuard const lock(state->inFlightMutex);
        state->inFlightBatches[value] = batch.mState;
    }
    const bool submitted = batch.submit(^(NSError* error) {
#if defined(FILAMENT_METAL4_TEST_SEAM)
        if (auto hook = gTimelineFeedbackTestHook.load(std::memory_order_acquire)) {
            hook(state->queue, value, deliver, error);
            return;
        }
#endif
        deliver(error);
    });
    if (!submitted) {
        state->removePendingFeedback(value);
        state->removeInFlight(value);
    }
    FILAMENT_CHECK_POSTCONDITION(submitted) << "Could not submit Metal 4 timeline batch.";
    state->lastSubmitted = value;
    [state->queue signalEvent:state->event value:value];
    // Retain the queue and event until the queued signal itself executes, which may be later than
    // the commit feedback handler. This also keeps them alive if the timeline owner is destroyed.
    [state->event notifyListener:state->listener atValue:value
                           block:^(id<MTLSharedEvent>, uint64_t signaledValue) {
                               state->retireThrough(signaledValue);
                           }];
    return { SubmitStatus::SUBMITTED, value };
}

Metal4SubmissionTimeline::WaitResult Metal4SubmissionTimeline::waitForFeedback(
        uint64_t value, uint64_t timeoutMs) const noexcept {
    if (!mState || value > mState->lastSubmitted) {
        return WaitResult::INVALID;
    }
    auto state = mState;
    auto terminal = state->terminal->mState;
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const auto maxMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::time_point::max() - now).count();
    const auto until = timeoutMs >= uint64_t(maxMs) ? Clock::time_point::max() :
            now + std::chrono::milliseconds(timeoutMs);
    utils::UniqueLock lock(terminal->mutex);
    for (;;) {
        if (terminal->value == Metal4TerminalState::Reason::GPU_ERROR) {
            return WaitResult::GPU_ERROR;
        }
        if (terminal->value == Metal4TerminalState::Reason::SHUTTING_DOWN) {
            return WaitResult::SHUTTING_DOWN;
        }
        if (terminal->value == Metal4TerminalState::Reason::WORKLOAD_STALLED) {
            return WaitResult::WORKLOAD_STALLED;
        }
        {
            utils::LockGuard const feedbackLock(state->feedbackMutex);
            if (state->feedbackSettled(value)) {
                return WaitResult::SUCCESS;
            }
        }
        if (timeoutMs == UINT64_MAX) {
            terminal->condition.wait(lock);
        } else if (terminal->condition.wait_until(lock, until) == std::cv_status::timeout) {
            if (terminal->value == Metal4TerminalState::Reason::GPU_ERROR) {
                return WaitResult::GPU_ERROR;
            }
            if (terminal->value == Metal4TerminalState::Reason::SHUTTING_DOWN) {
                return WaitResult::SHUTTING_DOWN;
            }
            if (terminal->value == Metal4TerminalState::Reason::WORKLOAD_STALLED) {
                return WaitResult::WORKLOAD_STALLED;
            }
            utils::LockGuard const feedbackLock(state->feedbackMutex);
            return state->feedbackSettled(value) ? WaitResult::SUCCESS : WaitResult::TIMEOUT;
        }
    }
}

Metal4SubmissionTimeline::WaitResult Metal4SubmissionTimeline::waitForEvent(
        uint64_t value, uint64_t timeoutMs) const noexcept {
    if (!mState || value > mState->lastSubmitted) {
        return WaitResult::INVALID;
    }
    auto state = mState;
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const auto maxMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::time_point::max() - now).count();
    const auto until = timeoutMs >= uint64_t(maxMs) ? Clock::time_point::max() :
            now + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        const auto reason = state->terminal->reason();
        if (reason == Metal4TerminalState::Reason::GPU_ERROR) return WaitResult::GPU_ERROR;
        if (reason == Metal4TerminalState::Reason::SHUTTING_DOWN) return WaitResult::SHUTTING_DOWN;
        if (reason == Metal4TerminalState::Reason::WORKLOAD_STALLED) {
            return WaitResult::WORKLOAD_STALLED;
        }
        if (!value || [state->event waitUntilSignaledValue:value timeoutMS:0]) {
            if (value) {
                state->retireThrough(value);
            }
            return WaitResult::SUCCESS;
        }
        const auto current = Clock::now();
        if (current >= until) return WaitResult::TIMEOUT;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(until - current);
        const uint64_t slice = uint64_t(std::max<int64_t>(1, std::min<int64_t>(10, remaining.count())));
        if ([state->event waitUntilSignaledValue:value timeoutMS:slice]) {
            state->retireThrough(value);
            const auto after = state->terminal->reason();
            return after == Metal4TerminalState::Reason::GPU_ERROR ? WaitResult::GPU_ERROR :
                    after == Metal4TerminalState::Reason::SHUTTING_DOWN ? WaitResult::SHUTTING_DOWN :
                    after == Metal4TerminalState::Reason::WORKLOAD_STALLED ? WaitResult::WORKLOAD_STALLED :
                    WaitResult::SUCCESS;
        }
    }
}

uint64_t Metal4SubmissionTimeline::lastSubmitted() const noexcept {
    return mState ? mState->lastSubmitted : 0;
}

id<MTLSharedEvent> Metal4SubmissionTimeline::getEvent() const noexcept {
    return mState ? mState->event : nil;
}

bool Metal4SubmissionTimeline::waitUntilCompleted(uint64_t value, uint64_t timeoutMs) const noexcept {
    if (!mState || value > mState->lastSubmitted) {
        return false;
    }
    if (!value) {
        return true;
    }
    bool const completed = [mState->event waitUntilSignaledValue:value timeoutMS:timeoutMs];
    if (completed) {
        mState->retireThrough(value);
    }
    return completed;
}

bool Metal4SubmissionTimeline::waitUntilFeedback(uint64_t value, uint64_t timeoutMs) const noexcept {
    if (!mState || value > mState->lastSubmitted) {
        return false;
    }
    auto state = mState;
    utils::UniqueLock lock(state->feedbackMutex);
    if (timeoutMs == UINT64_MAX) {
        while (!state->feedbackSettled(value)) {
            if (state->firstFeedbackFailure && state->firstFeedbackFailure <= value) {
                return false;
            }
            state->feedbackCondition.wait(lock);
        }
        return !state->firstFeedbackFailure || state->firstFeedbackFailure > value;
    }
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const auto maxMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::time_point::max() - now).count();
    const auto until = timeoutMs >= uint64_t(maxMs) ? Clock::time_point::max() :
            now + std::chrono::milliseconds(timeoutMs);
    while (!state->feedbackSettled(value)) {
        if (state->firstFeedbackFailure && state->firstFeedbackFailure <= value) {
            return false;
        }
        if (state->feedbackCondition.wait_until(lock, until) == std::cv_status::timeout) {
            return state->feedbackSettled(value) &&
                    (!state->firstFeedbackFailure || state->firstFeedbackFailure > value);
        }
    }
    return !state->firstFeedbackFailure || state->firstFeedbackFailure > value;
}

void Metal4SubmissionTimeline::afterFeedback(
        uint64_t value, void (^completion)(bool)) const noexcept {
    if (!completion) {
        return;
    }
    if (!mState) {
        completion(false);
        return;
    }
    auto state = mState;
    bool success = false;
    {
        utils::LockGuard const lock(state->feedbackMutex);
        bool const failure = state->firstFeedbackFailure && state->firstFeedbackFailure <= value;
        if (!failure && state->feedbackCompleted < value) {
            state->feedbackWaiters.push_back({ value, completion });
            return;
        }
        success = !failure;
    }
    completion(success);
}

void Metal4SubmissionTimeline::abortPendingFeedback(uint64_t value, NSError* error) noexcept {
    if (!mState) {
        return;
    }
    auto state = mState;
    std::vector<void (^)(NSError*)> pending;
    {
        utils::LockGuard const lock(state->feedbackMutex);
        for (auto it = state->pendingFeedback.begin();
                it != state->pendingFeedback.end() && it->first <= value;) {
            pending.push_back(it->second);
            it = state->pendingFeedback.erase(it);
        }
    }
    for (auto const& deliver : pending) {
        deliver(error);
    }
    state->maybeReleaseQuarantine();
}

void Metal4SubmissionTimeline::quarantine() const noexcept {
    if (!mState || !mState->hasRetirementWork()) {
        return;
    }
    retirementRegistry().retain(mState.get(), mState);
}

namespace {

// Keep pending staging memory bounded even if a command stream contains only uploads.
constexpr size_t MAX_PENDING_BUFFER_UPLOADS = 128;
constexpr size_t MAX_PENDING_BUFFER_UPLOAD_BYTES = 16 * 1024 * 1024;

struct API_AVAILABLE(macos(26.0), ios(26.0)) Metal4PendingBufferUploads {
    Metal4PendingBufferUploads(id<MTLDevice> device, id<MTL4CommandQueue> queue)
            : batch(device, queue) {
        if (batch) {
            encoder = [batch.getCommandBuffer() computeCommandEncoder];
        }
    }

    ~Metal4PendingBufferUploads() {
        if (encoder) {
            [encoder endEncoding];
        }
    }

    Metal4CommandBatch batch;
    id<MTL4ComputeCommandEncoder> encoder = nil;
    size_t count = 0;
    size_t bytes = 0;
};

} // anonymous namespace

bool enqueueMetal4BufferUpload(MetalContext& context, id<MTLBuffer> destination,
        const void* source, size_t size, size_t destinationOffset) noexcept {
    if (!context.hybridQueue || !context.hybridEvent || !context.metal4Timeline ||
            context.hybridEventValue > UINT64_MAX - 2 || !destination || !source || !size ||
            destinationOffset > destination.length || size > destination.length - destinationOffset ||
            (destination.storageMode != MTLStorageModeShared &&
                    destination.storageMode != MTLStorageModePrivate)) {
        return false;
    }
    auto pending = std::static_pointer_cast<Metal4PendingBufferUploads>(
            context.pendingMetal4BufferUploads);
    if (pending && pending->count && size > MAX_PENDING_BUFFER_UPLOAD_BYTES - pending->bytes) {
        flushMetal4BufferUploads(context);
        pending.reset();
    }

    id<MTLBuffer> staging = [context.device newBufferWithBytes:source
                                                       length:size
                                                      options:MTLResourceStorageModeShared];
    if (!staging) {
        return false;
    }
    if (!pending) {
        id<MTL4CommandQueue> queue = context.hybridQueue;
        pending = std::make_shared<Metal4PendingBufferUploads>(context.device, queue);
        if (!pending->batch || !pending->encoder) {
            return false;
        }
        context.pendingMetal4BufferUploads = pending;
    }
    if (!pending->batch.addAllocation(staging) || !pending->batch.addAllocation(destination)) {
        return false;
    }
    if (pending->count) {
        // Multiple updates may overlap the same destination; preserve write-after-write order.
        [pending->encoder barrierAfterEncoderStages:MTLStageBlit
                               beforeEncoderStages:MTLStageBlit
                                 visibilityOptions:MTL4VisibilityOptionDevice];
    }
    [pending->encoder copyFromBuffer:staging sourceOffset:0
                            toBuffer:destination destinationOffset:destinationOffset size:size];
    ++pending->count;
    pending->bytes += size;
    if (!context.hybridBufferUploadLogged) {
        LOG(INFO) << "Metal: encoded first Metal 4 buffer upload.";
        context.hybridBufferUploadLogged = true;
    }
    if (pending->count >= MAX_PENDING_BUFFER_UPLOADS ||
            pending->bytes >= MAX_PENDING_BUFFER_UPLOAD_BYTES) {
        flushMetal4BufferUploads(context);
    }
    return true;
}

void flushMetal4BufferUploads(MetalContext& context) noexcept {
    auto pending = std::static_pointer_cast<Metal4PendingBufferUploads>(
            context.pendingMetal4BufferUploads);
    if (!pending) {
        return;
    }
    // Detach before submission: the hybrid bridge itself requests a Metal 3 command buffer.
    context.pendingMetal4BufferUploads.reset();
    [pending->encoder endEncoding];
    pending->encoder = nil;
    FILAMENT_CHECK_POSTCONDITION(submitMetal4HybridBatch(context, pending->batch, @"buffer upload"))
            << "Could not submit pending Metal 4 buffer uploads.";
}

bool encodeMetal4BufferCopy(Metal4CommandBatch& batch, id<MTLDevice> device,
        id<MTLBuffer> destination, const void* source, size_t size, size_t offset) noexcept {
    if (!batch || !device || !destination || !source || offset > destination.length ||
            size > destination.length - offset || (offset & 3) ||
            (destination.storageMode != MTLStorageModeShared &&
                    destination.storageMode != MTLStorageModePrivate)) {
        return false;
    }
    if (!size) {
        return true;
    }
    id<MTLBuffer> staging = [device newBufferWithBytes:source length:size
                                               options:MTLResourceStorageModeShared];
    if (!staging || !batch.addAllocation(staging) || !batch.addAllocation(destination)) {
        return false;
    }
    id<MTL4ComputeCommandEncoder> encoder = [batch.getCommandBuffer() computeCommandEncoder];
    if (!encoder) {
        return false;
    }
    [encoder copyFromBuffer:staging sourceOffset:0
                    toBuffer:destination destinationOffset:offset size:size];
    [encoder endEncoding];
    return true;
}

Metal4SubmissionTimeline::SubmitStatus submitMetal4AsyncBatch(
        MetalContext& context, Metal4CommandBatch& batch,
        id<MTLSharedEvent> dependency, uint64_t value, NSString* operation,
        void (^completion)(NSError*)) noexcept {
    if (!batch || !context.metal4AsyncQueue || !context.metal4AsyncTimeline ||
            batch.getQueue() != context.metal4AsyncQueue || (value && !dependency)) {
        return Metal4SubmissionTimeline::SubmitStatus::INVALID;
    }
    MetalContext* contextPtr = &context;
    std::weak_ptr<DriverLifetimeTracker> weakDriverLifetime = context.driverLifetimeTracker;
    auto timeline = std::static_pointer_cast<Metal4SubmissionTimeline>(context.metal4AsyncTimeline);
    return timeline->submitAfter(batch, dependency, value, ^(NSError* error) {
        if (error && !isMetal4TerminalError(error)) {
            if (auto tracker = weakDriverLifetime.lock()) {
                utils::LockGuard const lock(tracker->mutex);
                if (tracker->driver) {
                    LOG(ERROR) << "Metal 4 async " << operation.UTF8String << " failed: "
                               << error.localizedDescription.UTF8String;
                    contextPtr->commandBufferErrors.push(error);
                    tracker->driver->setUnrecoverableError();
                }
            }
        }
        if (completion) {
            completion(error);
        }
    }).status;
}

bool submitMetal4HybridBatch(MetalContext& context, Metal4CommandBatch& batch,
        NSString* operation, void (^completion)(NSError*)) noexcept {
    if (context.pendingMetal4BufferUploads) {
        flushMetal4BufferUploads(context);
    }
    if (!batch || !context.hybridQueue || !context.metal4Timeline ||
            batch.getQueue() != context.hybridQueue ||
            !context.hybridEvent ||
            (!context.pureMetal4 && context.hybridEventValue > UINT64_MAX - 2)) {
        return false;
    }
    auto terminal = std::static_pointer_cast<Metal4TerminalState>(context.metal4TerminalState);
    if (context.pureMetal4 && terminal &&
            terminal->reason() != Metal4TerminalState::Reason::NONE) {
        return false;
    }
    id<MTL4CommandQueue> queue = context.hybridQueue;
    id<MTLEvent> event = context.hybridEvent;
    uint64_t before = 0;
    uint64_t after = 0;
    if (!context.pureMetal4) {
        before = ++context.hybridEventValue;
        after = ++context.hybridEventValue;
        [getPendingCommandBuffer(&context) encodeSignalEvent:event value:before];
        submitPendingCommands(&context);
    }

    MetalContext* contextPtr = &context;
    std::weak_ptr<DriverLifetimeTracker> weakDriverLifetime = context.driverLifetimeTracker;
    auto timeline = std::static_pointer_cast<Metal4SubmissionTimeline>(context.metal4Timeline);
    uint64_t submitted = timeline->submitAfter(batch, event, before, ^(NSError* error) {
        if (error && !isMetal4TerminalError(error)) {
            if (auto tracker = weakDriverLifetime.lock()) {
                utils::LockGuard const lock(tracker->mutex);
                if (tracker->driver) {
                    LOG(ERROR) << "Metal 4 " << operation.UTF8String << " failed: "
                               << error.localizedDescription.UTF8String;
                    contextPtr->commandBufferErrors.push(error);
                    tracker->driver->setUnrecoverableError();
                }
            }
        }
        if (completion) {
            completion(error);
        }
    }).value;
    FILAMENT_CHECK_POSTCONDITION(submitted != 0) << "Could not submit Metal 4 hybrid commands.";
    if (!context.pureMetal4) {
        [queue signalEvent:event value:after];
        [getPendingCommandBuffer(&context) encodeWaitForEvent:event value:after];
    }
    return true;
}

} // namespace filament::backend
#endif
