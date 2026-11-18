/*
 * Copyright (C) 2024 The Android Open Source Project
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

#include "../src/metal/Metal4CommandBatch.h"
#include "../src/metal/MetalContext.h"
#include "../src/metal/MetalExternalImage.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>

namespace test {

#if defined(__MAC_26_0)
#if defined(FILAMENT_METAL4_TEST_SEAM)
namespace {
std::atomic<int> injectedMode{0};
dispatch_semaphore_t injectedEntered;
dispatch_semaphore_t injectedRelease;
dispatch_semaphore_t heldFirstEntered;
void (^heldFirstFeedback)(NSError*);

API_AVAILABLE(macos(26.0), ios(26.0))
void injectedFeedback(id, void (^completion)(NSError*), NSError* error) {
    const int mode = injectedMode.load(std::memory_order_acquire);
    if (mode == 1 || mode == 3) {
        NSError* injected = [NSError errorWithDomain:MTL4CommandQueueErrorDomain
                code:MTL4CommandQueueErrorInternal userInfo:nil];
        completion(injected);
        if (mode == 3) {
            completion(injected);
        }
    } else if (mode == 2) {
        dispatch_semaphore_signal(injectedEntered);
        dispatch_semaphore_wait(injectedRelease, DISPATCH_TIME_FOREVER);
        completion(error);
    } else {
        completion(error);
    }
}

void holdFirstTimelineFeedback(id, uint64_t value, void (^completion)(NSError*), NSError* error) {
    if (value == 1) {
        heldFirstFeedback = [completion copy];
        dispatch_semaphore_signal(heldFirstEntered);
    } else {
        completion(error);
    }
}
}

TEST(Metal4FaultSeam, ErrorInterruptsSharedWaitersAndDuplicateIsIgnored) {
    if (@available(macOS 26.0, *)) {
        using namespace filament::backend;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) GTEST_SKIP();
        id<MTL4CommandQueue> a = [device newMTL4CommandQueue];
        id<MTL4CommandQueue> b = [device newMTL4CommandQueue];
        auto terminal = std::make_shared<Metal4TerminalState>();
        Metal4SubmissionTimeline first(device, a, terminal), second(device, b, terminal);
        Metal4CommandBatch batch(device, a);
        ASSERT_TRUE(first && second && batch);
        auto calls = std::make_shared<std::atomic<int>>(0);
        injectedMode.store(3, std::memory_order_release);
        setMetal4FeedbackTestHook(injectedFeedback);
        ASSERT_EQ(first.submit(batch, ^(NSError* error) {
            if (error) calls->fetch_add(1);
        }), 1u);
        EXPECT_EQ(first.waitForFeedback(1, 3000), Metal4SubmissionTimeline::WaitResult::GPU_ERROR);
        EXPECT_EQ(second.waitForEvent(0, 0), Metal4SubmissionTimeline::WaitResult::GPU_ERROR);
        Metal4CommandBatch rejected(device, b);
        EXPECT_EQ(second.submit(rejected, nil), 0u);
        EXPECT_TRUE(first.waitUntilCompleted(1, 3000));
        for (int i = 0; i < 300 && calls->load() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_EQ(calls->load(), 1);
        setMetal4FeedbackTestHook(nullptr);
    } else {
        GTEST_SKIP();
    }
}

TEST(Metal4FaultSeam, TimeoutAndShutdownDoNotClaimCompletion) {
    if (@available(macOS 26.0, *)) {
        using namespace filament::backend;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) GTEST_SKIP();
        id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
        auto terminal = std::make_shared<Metal4TerminalState>();
        Metal4SubmissionTimeline timeline(device, queue, terminal);
        Metal4CommandBatch batch(device, queue);
        ASSERT_TRUE(timeline && batch);
        injectedEntered = dispatch_semaphore_create(0);
        injectedRelease = dispatch_semaphore_create(0);
        injectedMode.store(2, std::memory_order_release);
        setMetal4FeedbackTestHook(injectedFeedback);
        const uint64_t submitted = timeline.submit(batch, nil);
        EXPECT_EQ(submitted, 1u);
        const bool entered = submitted == 1 && dispatch_semaphore_wait(injectedEntered,
                dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0;
        EXPECT_TRUE(entered);
        if (!entered) {
            dispatch_semaphore_signal(injectedRelease);
            setMetal4FeedbackTestHook(nullptr);
            return;
        }
        EXPECT_EQ(timeline.waitForFeedback(1, 20), Metal4SubmissionTimeline::WaitResult::TIMEOUT);
        terminal->report(Metal4TerminalState::Reason::SHUTTING_DOWN);
        EXPECT_EQ(timeline.waitForFeedback(1, 20),
                Metal4SubmissionTimeline::WaitResult::SHUTTING_DOWN);
        terminal->report(Metal4TerminalState::Reason::GPU_ERROR);
        EXPECT_EQ(timeline.waitForFeedback(1, 20),
                Metal4SubmissionTimeline::WaitResult::GPU_ERROR);
        dispatch_semaphore_signal(injectedRelease);
        EXPECT_TRUE(timeline.waitUntilFeedback(1, 3000));
        setMetal4FeedbackTestHook(nullptr);
    } else {
        GTEST_SKIP();
    }
}

TEST(Metal4FaultSeam, EventWaitTimesOutAndSharedErrorInterruptsIt) {
    if (@available(macOS 26.0, *)) {
        using namespace filament::backend;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) GTEST_SKIP();
        id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
        id<MTLSharedEvent> gate = [device newSharedEvent];
        auto terminal = std::make_shared<Metal4TerminalState>();
        Metal4SubmissionTimeline timeline(device, queue, terminal);
        Metal4CommandBatch batch(device, queue);
        ASSERT_TRUE(queue && gate && timeline && batch);
        [queue waitForEvent:gate value:1];
        const uint64_t submitted = timeline.submit(batch, nil);
        EXPECT_EQ(submitted, 1u);
        if (submitted != 1) {
            gate.signaledValue = 1;
            return;
        }
        EXPECT_EQ(timeline.waitForEvent(1, 20), Metal4SubmissionTimeline::WaitResult::TIMEOUT);
        std::atomic<Metal4SubmissionTimeline::WaitResult> result{
                Metal4SubmissionTimeline::WaitResult::INVALID};
        std::thread waiter([&] { result.store(timeline.waitForEvent(1, UINT64_MAX)); });
        terminal->report(Metal4TerminalState::Reason::GPU_ERROR);
        waiter.join();
        EXPECT_EQ(result.load(), Metal4SubmissionTimeline::WaitResult::GPU_ERROR);
        // Release a separate host-owned test gate; the timeline signal remains a real GPU signal.
        gate.signaledValue = 1;
        EXPECT_TRUE(timeline.waitUntilCompleted(1, 3000));
        EXPECT_TRUE(timeline.waitUntilFeedback(1, 3000));
    } else {
        GTEST_SKIP();
    }
}

TEST(Metal4FaultSeam, RejectedDependencyDoesNotLeaveQueueWait) {
    if (@available(macOS 26.0, *)) {
        using namespace filament::backend;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) GTEST_SKIP();
        id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
        id<MTLSharedEvent> gate = [device newSharedEvent];
        id<MTLSharedEvent> marker = [device newSharedEvent];
        auto terminal = std::make_shared<Metal4TerminalState>();
        Metal4SubmissionTimeline timeline(device, queue, terminal);
        Metal4CommandBatch batch(device, queue);
        ASSERT_TRUE(queue && gate && marker && timeline && batch);
        terminal->report(Metal4TerminalState::Reason::GPU_ERROR);
        auto const result = timeline.submitAfter(batch, gate, 1, nil);
        EXPECT_EQ(result.status, Metal4SubmissionTimeline::SubmitStatus::TERMINAL);
        EXPECT_EQ(result.value, 0u);
        EXPECT_EQ(timeline.lastSubmitted(), 0u);
        [queue signalEvent:marker value:1];
        const bool queueUsable = [marker waitUntilSignaledValue:1 timeoutMS:1000];
        // Also release the gate on failure, so the test never leaves an intentional wait stuck.
        gate.signaledValue = 1;
        EXPECT_TRUE(queueUsable);
        EXPECT_TRUE([marker waitUntilSignaledValue:1 timeoutMS:3000]);
    } else {
        GTEST_SKIP();
    }
}

TEST(Metal4FaultSeam, FeedbackWaitIncludesDeferredNotification) {
    if (@available(macOS 26.0, *)) {
        using namespace filament::backend;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) GTEST_SKIP();
        id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
        Metal4SubmissionTimeline timeline(device, queue);
        Metal4CommandBatch first(device, queue), second(device, queue);
        ASSERT_TRUE(queue && timeline && first && second);
        heldFirstEntered = dispatch_semaphore_create(0);
        heldFirstFeedback = nil;
        setMetal4TimelineFeedbackTestHook(holdFirstTimelineFeedback);
        const uint64_t firstValue = timeline.submit(first, nil);
        const uint64_t secondValue = timeline.submit(second, nil);
        EXPECT_EQ(firstValue, 1u);
        EXPECT_EQ(secondValue, 2u);
        const bool held = dispatch_semaphore_wait(heldFirstEntered,
                dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0;
        EXPECT_TRUE(held);
        if (!held) {
            setMetal4TimelineFeedbackTestHook(nullptr);
            return;
        }
        dispatch_semaphore_t notificationEntered = dispatch_semaphore_create(0);
        dispatch_semaphore_t notificationRelease = dispatch_semaphore_create(0);
        auto succeeded = std::make_shared<std::atomic<bool>>(false);
        timeline.afterFeedback(1, ^(bool success) {
            succeeded->store(success, std::memory_order_release);
            dispatch_semaphore_signal(notificationEntered);
            dispatch_semaphore_wait(notificationRelease,
                    dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
        });
        void (^deliver)(NSError*) = [heldFirstFeedback copy];
        std::thread callback([deliver] { deliver(nil); });
        const bool entered = dispatch_semaphore_wait(notificationEntered,
                dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0;
        EXPECT_TRUE(entered);
        EXPECT_FALSE(timeline.waitUntilFeedback(2, 20));
        EXPECT_EQ(timeline.waitForFeedback(2, 20), Metal4SubmissionTimeline::WaitResult::TIMEOUT);
        dispatch_semaphore_signal(notificationRelease);
        callback.join();
        EXPECT_TRUE(timeline.waitUntilFeedback(2, 3000));
        EXPECT_EQ(timeline.waitForFeedback(2, 3000), Metal4SubmissionTimeline::WaitResult::SUCCESS);
        EXPECT_TRUE(succeeded->load(std::memory_order_acquire));
        setMetal4TimelineFeedbackTestHook(nullptr);
        heldFirstFeedback = nil;
    } else {
        GTEST_SKIP();
    }
}
#endif

TEST(Metal4CommandSubmission, residencyAndAllocatorReuse) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) {
                GTEST_SKIP() << "Metal 4 is not supported by this device.";
            }

            id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
            id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
            id<MTL4CommandBuffer> commandBuffer = [device newCommandBuffer];
            id<MTLBuffer> buffer = [device newBufferWithLength:256
                                                     options:MTLResourceStorageModeShared];
            NSError* error = nil;
            MTLResidencySetDescriptor* descriptor = [MTLResidencySetDescriptor new];
            id<MTLResidencySet> residency =
                    [device newResidencySetWithDescriptor:descriptor error:&error];
            ASSERT_TRUE(queue && allocator && commandBuffer && buffer && residency)
                    << (error ? error.localizedDescription.UTF8String : "allocation failed");
            [residency addAllocation:buffer];
            [residency commit];
            [queue addResidencySet:residency];

            for (uint8_t value : { uint8_t(0x5a), uint8_t(0xa5) }) {
                [commandBuffer beginCommandBufferWithAllocator:allocator];
                id<MTL4ComputeCommandEncoder> encoder = [commandBuffer computeCommandEncoder];
                ASSERT_TRUE(encoder);
                [encoder fillBuffer:buffer range:NSMakeRange(0, 256) value:value];
                [encoder endEncoding];
                [commandBuffer endCommandBuffer];

                dispatch_semaphore_t completed = dispatch_semaphore_create(0);
                __block NSError* completionError = nil;
                MTL4CommitOptions* options = [MTL4CommitOptions new];
                [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
                    // Keep the allocator and resources alive even if the wait times out.
                    (void) allocator;
                    (void) buffer;
                    (void) residency;
                    completionError = feedback.error;
                    dispatch_semaphore_signal(completed);
                }];
                id<MTL4CommandBuffer> commands[] = { commandBuffer };
                [queue commit:commands count:1 options:options];
                ASSERT_EQ(dispatch_semaphore_wait(completed,
                                  dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)), 0)
                        << "Metal 4 command submission timed out.";
                ASSERT_FALSE(completionError)
                        << completionError.localizedDescription.UTF8String;
                const uint8_t* bytes = static_cast<const uint8_t*>(buffer.contents);
                for (size_t i = 0; i < 256; i++) {
                    ASSERT_EQ(bytes[i], value) << "Byte " << i;
                }
                [allocator reset];
            }
        }
    } else {
        GTEST_SKIP() << "Metal 4 requires macOS 26 or newer.";
    }
}

TEST(Metal4CommandSubmission, nativeTimelineOrdersBatches) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) {
                GTEST_SKIP() << "Metal 4 is not supported by this device.";
            }
            id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
            filament::backend::Metal4SubmissionTimeline timeline(device, queue);
            id<MTLBuffer> buffer = [device newBufferWithLength:256
                                                     options:MTLResourceStorageModeShared];
            ASSERT_TRUE(queue && timeline && buffer);
            EXPECT_EQ(timeline.lastSubmitted(), 0u);
            EXPECT_TRUE(timeline.waitUntilCompleted(0, 0));
            EXPECT_FALSE(timeline.waitUntilCompleted(1, 0));
            dispatch_group_t completions = dispatch_group_create();
            auto hadError = std::make_shared<std::atomic<bool>>(false);
            constexpr uint64_t count = 32;
            for (uint64_t i = 1; i <= count; i++) {
                filament::backend::Metal4CommandBatch batch(device, queue);
                ASSERT_TRUE(batch && batch.addAllocation(buffer));
                id<MTL4ComputeCommandEncoder> encoder = [batch.getCommandBuffer() computeCommandEncoder];
                ASSERT_TRUE(encoder);
                [encoder fillBuffer:buffer range:NSMakeRange(0, 256) value:uint8_t(i)];
                [encoder endEncoding];
                dispatch_group_enter(completions);
                uint64_t value = timeline.submit(batch, ^(NSError* error) {
                    if (error) {
                        hadError->store(true, std::memory_order_relaxed);
                    }
                    dispatch_group_leave(completions);
                });
                ASSERT_EQ(value, i);
            }
            ASSERT_TRUE(timeline.waitUntilCompleted(count, 30000));
            ASSERT_EQ(dispatch_group_wait(completions,
                              dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)), 0);
            EXPECT_TRUE(timeline.waitUntilFeedback(count, 30000));
            EXPECT_TRUE(timeline.waitUntilFeedback(count / 2, 0));
            EXPECT_FALSE(hadError->load(std::memory_order_relaxed));
            const uint8_t* bytes = static_cast<const uint8_t*>(buffer.contents);
            for (size_t i = 0; i < 256; i++) {
                EXPECT_EQ(bytes[i], count);
            }
        }
    } else {
        GTEST_SKIP() << "Metal 4 requires macOS 26 or newer.";
    }
}

TEST(Metal4CommandSubmission, nativeTimelineRetainsInflightState) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) {
                GTEST_SKIP() << "Metal 4 is not supported by this device.";
            }
            id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
            id<MTLSharedEvent> gate = [device newSharedEvent];
            id<MTLBuffer> buffer = [device newBufferWithLength:32
                                                     options:MTLResourceStorageModeShared];
            ASSERT_TRUE(queue && gate && buffer);
            dispatch_semaphore_t completed = dispatch_semaphore_create(0);
            __block NSError* completionError = nil;
            // Keep the GPU waiting until both the batch and its timeline owner are destroyed.
            [queue waitForEvent:gate value:1];
            {
                filament::backend::Metal4SubmissionTimeline timeline(device, queue);
                filament::backend::Metal4CommandBatch batch(device, queue);
                ASSERT_TRUE(timeline && batch && batch.addAllocation(buffer));
                id<MTL4ComputeCommandEncoder> encoder = [batch.getCommandBuffer() computeCommandEncoder];
                ASSERT_TRUE(encoder);
                [encoder fillBuffer:buffer range:NSMakeRange(0, 32) value:0x6b];
                [encoder endEncoding];
                ASSERT_EQ(timeline.submit(batch, ^(NSError* error) {
                    completionError = error;
                    dispatch_semaphore_signal(completed);
                }), 1u);
            }
            gate.signaledValue = 1;
            ASSERT_EQ(dispatch_semaphore_wait(completed,
                              dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)), 0);
            ASSERT_FALSE(completionError);
            const uint8_t* bytes = static_cast<const uint8_t*>(buffer.contents);
            for (size_t i = 0; i < 32; i++) {
                EXPECT_EQ(bytes[i], 0x6b);
            }
        }
    } else {
        GTEST_SKIP() << "Metal 4 requires macOS 26 or newer.";
    }
}

TEST(Metal4CommandSubmission, nativeTimelineSeparatesFeedbackFromGpuCompletion) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) {
                GTEST_SKIP() << "Metal 4 is not supported by this device.";
            }
            id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
            filament::backend::Metal4SubmissionTimeline timeline(device, queue);
            filament::backend::Metal4CommandBatch batch(device, queue);
            ASSERT_TRUE(queue && timeline && batch);
            EXPECT_TRUE(timeline.waitUntilFeedback(0, 0));
            EXPECT_FALSE(timeline.waitUntilFeedback(1, 0));

            dispatch_semaphore_t entered = dispatch_semaphore_create(0);
            dispatch_semaphore_t release = dispatch_semaphore_create(0);
            auto returned = std::make_shared<std::atomic<bool>>(false);
            ASSERT_EQ(timeline.submit(batch, ^(NSError*) {
                dispatch_semaphore_signal(entered);
                dispatch_semaphore_wait(release, DISPATCH_TIME_FOREVER);
                returned->store(true, std::memory_order_release);
            }), 1u);

            const bool enteredCallback = dispatch_semaphore_wait(entered,
                    dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) == 0;
            EXPECT_TRUE(enteredCallback);
            EXPECT_TRUE(timeline.waitUntilCompleted(1, 30000));
            if (enteredCallback) {
                EXPECT_FALSE(timeline.waitUntilFeedback(1, 0));
                EXPECT_FALSE(timeline.waitUntilFeedback(1, 20));
                EXPECT_FALSE(returned->load(std::memory_order_acquire));
            }
            EXPECT_FALSE(timeline.waitUntilFeedback(2, 0));
            // Always unblock the callback, including when an expectation above fails.
            dispatch_semaphore_signal(release);
            ASSERT_TRUE(timeline.waitUntilFeedback(1, 30000));
            EXPECT_TRUE(returned->load(std::memory_order_acquire));
        }
    } else {
        GTEST_SKIP() << "Metal 4 requires macOS 26 or newer.";
    }
}

TEST(Metal4CommandSubmission, batchesBufferUploadsInOrder) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            using namespace filament::backend;
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) {
                GTEST_SKIP() << "Metal 4 is not supported by this device.";
            }
            MetalContext context{};
            context.device = device;
            id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
            context.metal4Queue = queue;
            context.driverLifetimeTracker = std::make_shared<DriverLifetimeTracker>(nullptr);
            auto timeline = std::make_shared<Metal4SubmissionTimeline>(device, queue);
            context.metal4Timeline = timeline;
            id<MTLBuffer> output = [device newBufferWithLength:32
                                                      options:MTLResourceStorageModeShared];
            ASSERT_TRUE(queue && *timeline && output);

            // The prior GPU fill and the batched overwrites share the Metal 4 timeline.
            Metal4CommandBatch initialFill(device, queue);
            ASSERT_TRUE(initialFill && initialFill.addAllocation(output));
            id<MTL4ComputeCommandEncoder> fill = [initialFill.getCommandBuffer() computeCommandEncoder];
            ASSERT_TRUE(fill);
            [fill fillBuffer:output range:NSMakeRange(0, 32) value:0x11];
            [fill endEncoding];
            ASSERT_TRUE(submitMetal4Batch(context, initialFill, @"test fill"));
            uint8_t source[8];
            std::memset(source, 0x22, sizeof(source));
            EXPECT_FALSE(enqueueMetal4BufferUpload(context, output, source, sizeof(source), 28));
            EXPECT_FALSE(context.pendingMetal4BufferUploads);
            ASSERT_TRUE(enqueueMetal4BufferUpload(context, output, source, sizeof(source), 4));
            std::memset(source, 0x33, sizeof(source));
            ASSERT_TRUE(enqueueMetal4BufferUpload(context, output, source, sizeof(source), 8));
            std::memset(source, 0, sizeof(source));
            EXPECT_EQ(timeline->lastSubmitted(), 1u);
            submitPendingCommands(&context);
            EXPECT_EQ(timeline->lastSubmitted(), 2u);
            ASSERT_TRUE(timeline->waitUntilFeedback(2, 30000));
            const auto* bytes = static_cast<const uint8_t*>(output.contents);
            for (size_t i = 0; i < 32; i++) {
                const uint8_t expected = i < 4 || i >= 16 ? 0x11 : (i < 8 ? 0x22 : 0x33);
                EXPECT_EQ(bytes[i], expected) << "Byte " << i;
            }

            // The upload-count cap must split batches without changing write ordering.
            for (uint32_t i = 0; i < 130; i++) {
                uint8_t value[4];
                std::memset(value, int(i), sizeof(value));
                ASSERT_TRUE(enqueueMetal4BufferUpload(context, output, value, sizeof(value), 0));
            }
            EXPECT_EQ(timeline->lastSubmitted(), 3u);
            submitPendingCommands(&context);
            EXPECT_EQ(timeline->lastSubmitted(), 4u);
            ASSERT_TRUE(timeline->waitUntilFeedback(4, 30000));
            for (size_t i = 0; i < 4; i++) {
                EXPECT_EQ(bytes[i], 129);
            }
        }
    } else {
        GTEST_SKIP() << "Metal 4 requires macOS 26 or newer.";
    }
}

TEST(Metal4CommandSubmission, computeArgumentTable) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) {
                GTEST_SKIP() << "Metal 4 is not supported by this device.";
            }
            NSError* error = nil;
            NSString* source = @"#include <metal_stdlib>\n"
                    "using namespace metal;\n"
                    "kernel void add(device uint* output [[buffer(0)]], "
                    "constant uint& value [[buffer(1)]], uint i [[thread_position_in_grid]]) { "
                    "output[i] = value + i; }";
            id<MTL4Compiler> compiler = [device
                    newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
            ASSERT_TRUE(compiler);
            MTL4LibraryDescriptor* libraryDescriptor = [MTL4LibraryDescriptor new];
            libraryDescriptor.source = source;
            id<MTLLibrary> library = [compiler newLibraryWithDescriptor:libraryDescriptor error:&error];
            ASSERT_TRUE(library) << (error ? error.localizedDescription.UTF8String : "");
            MTL4LibraryFunctionDescriptor* function = [MTL4LibraryFunctionDescriptor new];
            function.library = library;
            function.name = @"add";
            MTL4ComputePipelineDescriptor* pipelineDescriptor = [MTL4ComputePipelineDescriptor new];
            pipelineDescriptor.computeFunctionDescriptor = function;
            id<MTLComputePipelineState> pipeline =
                    [compiler newComputePipelineStateWithDescriptor:pipelineDescriptor
                                                compilerTaskOptions:nil error:&error];
            ASSERT_TRUE(pipeline) << (error ? error.localizedDescription.UTF8String : "");

            id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
            filament::backend::Metal4CommandBatch batch(device, queue);
            id<MTL4CommandBuffer> commandBuffer = batch.getCommandBuffer();
            id<MTLBuffer> output = [device newBufferWithLength:64
                                                     options:MTLResourceStorageModeShared];
            filament::backend::Metal4TransientBuffer transient(device, 256);
            id<MTLBuffer> constants = transient.getBuffer();
            ASSERT_TRUE(queue && batch && commandBuffer && output && constants);
            const uint32_t unused = 0;
            const uint32_t constant = 37;
            NSUInteger unusedOffset = 0;
            NSUInteger constantOffset = 0;
            ASSERT_TRUE(transient.write(&unused, sizeof(unused), 16, unusedOffset));
            ASSERT_TRUE(transient.write(&constant, sizeof(constant), 16, constantOffset));
            ASSERT_EQ(constantOffset, 16u);
            NSUInteger failedOffset = 99;
            EXPECT_FALSE(transient.write(&constant, 256, 16, failedOffset));
            EXPECT_EQ(failedOffset, 99u);

            ASSERT_TRUE(batch.addAllocation(output));
            ASSERT_TRUE(batch.addAllocation(constants));

            MTL4ArgumentTableDescriptor* tableDescriptor = [MTL4ArgumentTableDescriptor new];
            tableDescriptor.maxBufferBindCount = filament::backend::MAX_DESCRIPTOR_SET_COUNT;
            id<MTL4ArgumentTable> table =
                    [device newArgumentTableWithDescriptor:tableDescriptor error:&error];
            ASSERT_TRUE(table) << (error ? error.localizedDescription.UTF8String : "");
            filament::backend::MetalBufferBindings<
                    filament::backend::MAX_DESCRIPTOR_SET_COUNT,
                    filament::backend::ShaderStage::COMPUTE> bindings;
            bindings.setBuffer(output, 0, 0);
            bindings.setBuffer(constants, constantOffset, 1);
            bindings.bindArgumentTable(table, 0);
            id<MTL4ComputeCommandEncoder> encoder = [commandBuffer computeCommandEncoder];
            ASSERT_TRUE(encoder);
            [encoder setComputePipelineState:pipeline];
            [encoder setArgumentTable:table];
            [encoder dispatchThreads:MTLSizeMake(16, 1, 1)
               threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [encoder endEncoding];
            dispatch_semaphore_t completed = dispatch_semaphore_create(0);
            __block NSError* completionError = nil;
            ASSERT_TRUE(batch.submit(^(NSError* error) {
                (void) table;
                (void) pipeline;
                completionError = error;
                dispatch_semaphore_signal(completed);
            }));
            EXPECT_FALSE(batch.submit(nil));
            EXPECT_FALSE(batch.addAllocation(output));
            EXPECT_FALSE(batch.getCommandBuffer());
            ASSERT_EQ(dispatch_semaphore_wait(completed,
                              dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)), 0);
            ASSERT_FALSE(completionError) << completionError.localizedDescription.UTF8String;
            const uint32_t* values = static_cast<const uint32_t*>(output.contents);
            for (uint32_t i = 0; i < 16; i++) {
                ASSERT_EQ(values[i], 37u + i);
            }
            transient.reset();
            ASSERT_TRUE(transient.write(&constant, sizeof(constant), 16, constantOffset));
            EXPECT_EQ(constantOffset, 0u);
        }
    } else {
        GTEST_SKIP() << "Metal 4 requires macOS 26 or newer.";
    }
}
TEST(Metal4ExternalImage, sharedCacheTexture) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) {
                GTEST_SKIP() << "Metal 4 is not supported by this device.";
            }
            CVMetalTextureCacheRef cache = nullptr;
            ASSERT_EQ(CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, device, nullptr,
                              &cache), kCVReturnSuccess);
            NSDictionary* attributes = @{
                (__bridge NSString*) kCVMetalTextureStorageMode : @(MTLStorageModeShared)
            };
            NSDictionary* options = @{
                (__bridge NSString*) kCVPixelBufferMetalCompatibilityKey : @YES
            };
            for (OSType format : { kCVPixelFormatType_32BGRA,
                                  kCVPixelFormatType_420YpCbCr8BiPlanarFullRange }) {
                CVPixelBufferRef image = nullptr;
                ASSERT_EQ(CVPixelBufferCreate(kCFAllocatorDefault, 16, 16, format,
                                  (__bridge CFDictionaryRef) options, &image), kCVReturnSuccess);
                const bool planar = CVPixelBufferGetPlaneCount(image) != 0;
                for (size_t plane = 0; plane < (planar ? 2u : 1u); plane++) {
                    const MTLPixelFormat pixelFormat = !planar ? MTLPixelFormatBGRA8Unorm :
                            (plane == 0 ? MTLPixelFormatR8Unorm : MTLPixelFormatRG8Unorm);
                    const size_t width = planar ? CVPixelBufferGetWidthOfPlane(image, plane) :
                            CVPixelBufferGetWidth(image);
                    const size_t height = planar ? CVPixelBufferGetHeightOfPlane(image, plane) :
                            CVPixelBufferGetHeight(image);
                    CVMetalTextureRef cvTexture = nullptr;
                    ASSERT_EQ(CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, cache,
                                      image, (__bridge CFDictionaryRef) attributes, pixelFormat,
                                      width, height, plane, &cvTexture), kCVReturnSuccess);
                    id<MTLTexture> texture = CVMetalTextureGetTexture(cvTexture);
                    ASSERT_TRUE(texture);
                    EXPECT_EQ(texture.storageMode, MTLStorageModeShared);
                    CVBufferRelease(cvTexture);
                }
                CVPixelBufferRelease(image);
            }
            CFRelease(cache);
        }
    } else {
        GTEST_SKIP() << "Metal 4 requires macOS 26 or newer.";
    }
}

TEST(Metal4ExternalImage, filamentMappingsAreShared) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) {
                GTEST_SKIP() << "Metal 4 is not supported by this device.";
            }
            filament::backend::MetalContext context{};
            context.device = device;
            ASSERT_EQ(CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, device, nullptr,
                              &context.textureCache), kCVReturnSuccess);
            NSDictionary* options = @{
                (__bridge NSString*) kCVPixelBufferMetalCompatibilityKey : @YES
            };
            CVPixelBufferRef bgra = nullptr;
            ASSERT_EQ(CVPixelBufferCreate(kCFAllocatorDefault, 16, 16,
                              kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef) options,
                              &bgra), kCVReturnSuccess);
            auto bgraImage = filament::backend::MetalExternalImage::createFromImage(context, bgra);
            CVPixelBufferRelease(bgra);
            ASSERT_TRUE(bgraImage.getMtlTexture());
            EXPECT_EQ(bgraImage.getMtlTexture().storageMode, MTLStorageModeShared);
            EXPECT_EQ(bgraImage.getMtlTexture().width, 16u);
            EXPECT_EQ(bgraImage.getMtlTexture().height, 16u);

            CVPixelBufferRef planar = nullptr;
            ASSERT_EQ(CVPixelBufferCreate(kCFAllocatorDefault, 16, 16,
                              kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                              (__bridge CFDictionaryRef) options, &planar), kCVReturnSuccess);
            auto y = filament::backend::MetalExternalImage::createFromImagePlane(context, planar, 0);
            auto cbcr = filament::backend::MetalExternalImage::createFromImagePlane(context, planar, 1);
            CVPixelBufferRelease(planar);
            ASSERT_TRUE(y.getMtlTexture() && cbcr.getMtlTexture());
            EXPECT_EQ(y.getMtlTexture().storageMode, MTLStorageModeShared);
            EXPECT_EQ(cbcr.getMtlTexture().storageMode, MTLStorageModeShared);
            EXPECT_EQ(y.getMtlTexture().width, 16u);
            EXPECT_EQ(cbcr.getMtlTexture().width, 8u);
            CFRelease(context.textureCache);
            context.textureCache = nullptr;
        }
    } else {
        GTEST_SKIP() << "Metal 4 requires macOS 26 or newer.";
    }
}

TEST(Metal4CommandSubmission, renderArgumentTables) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (!device || ![device supportsFamily:MTLGPUFamilyMetal4]) {
                GTEST_SKIP() << "Metal 4 is not supported by this device.";
            }
            NSError* error = nil;
            NSString* source = @"#include <metal_stdlib>\n"
                    "using namespace metal;\n"
                    "vertex float4 vs(uint i [[vertex_id]], "
                    "constant float2* p [[buffer(0)]]) { return float4(p[i],0,1); }\n"
                    "fragment float4 fs(constant float4& c [[buffer(0)]]) { return c; }\n";
            id<MTL4Compiler> compiler = [device
                    newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
            ASSERT_TRUE(compiler);
            MTL4LibraryDescriptor* libraryDescriptor = [MTL4LibraryDescriptor new];
            libraryDescriptor.source = source;
            id<MTLLibrary> library = [compiler newLibraryWithDescriptor:libraryDescriptor error:&error];
            ASSERT_TRUE(library) << (error ? error.localizedDescription.UTF8String : "");
            MTL4LibraryFunctionDescriptor* vertexFunction = [MTL4LibraryFunctionDescriptor new];
            MTL4LibraryFunctionDescriptor* fragmentFunction = [MTL4LibraryFunctionDescriptor new];
            vertexFunction.library = fragmentFunction.library = library;
            vertexFunction.name = @"vs";
            fragmentFunction.name = @"fs";
            MTL4RenderPipelineDescriptor* pipelineDescriptor = [MTL4RenderPipelineDescriptor new];
            pipelineDescriptor.vertexFunctionDescriptor = vertexFunction;
            pipelineDescriptor.fragmentFunctionDescriptor = fragmentFunction;
            pipelineDescriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            id<MTLRenderPipelineState> pipeline =
                    [compiler newRenderPipelineStateWithDescriptor:pipelineDescriptor
                                               compilerTaskOptions:nil error:&error];
            ASSERT_TRUE(pipeline) << (error ? error.localizedDescription.UTF8String : "");
            MTLTextureDescriptor* textureDescriptor =
                    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                       width:8 height:8 mipmapped:NO];
            textureDescriptor.storageMode = MTLStorageModeShared;
            textureDescriptor.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> texture = [device newTextureWithDescriptor:textureDescriptor];
            const float positions[] = { -1, -1, 3, -1, -1, 3 };
            const float color[] = { 1, 0, 0, 1 };
            id<MTLBuffer> vertex = [device newBufferWithBytes:positions length:sizeof(positions)
                                                     options:MTLResourceStorageModeShared];
            id<MTLBuffer> fragment = [device newBufferWithBytes:color length:sizeof(color)
                                                       options:MTLResourceStorageModeShared];
            id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
            filament::backend::Metal4CommandBatch batch(device, queue);
            ASSERT_TRUE(texture && vertex && fragment && batch);
            ASSERT_TRUE(batch.addAllocation(texture));
            ASSERT_TRUE(batch.addAllocation(vertex));
            ASSERT_TRUE(batch.addAllocation(fragment));
            MTL4ArgumentTableDescriptor* tableDescriptor = [MTL4ArgumentTableDescriptor new];
            tableDescriptor.maxBufferBindCount = filament::backend::MAX_DESCRIPTOR_SET_COUNT;
            id<MTL4ArgumentTable> vertexTable =
                    [device newArgumentTableWithDescriptor:tableDescriptor error:&error];
            id<MTL4ArgumentTable> fragmentTable =
                    [device newArgumentTableWithDescriptor:tableDescriptor error:&error];
            ASSERT_TRUE(vertexTable && fragmentTable);
            filament::backend::MetalBufferBindings<filament::backend::MAX_DESCRIPTOR_SET_COUNT,
                    filament::backend::ShaderStage::VERTEX> vertexBindings;
            filament::backend::MetalBufferBindings<filament::backend::MAX_DESCRIPTOR_SET_COUNT,
                    filament::backend::ShaderStage::FRAGMENT> fragmentBindings;
            vertexBindings.setBuffer(vertex, 0, 0);
            fragmentBindings.setBuffer(fragment, 0, 0);
            vertexBindings.bindArgumentTable(vertexTable, 0);
            fragmentBindings.bindArgumentTable(fragmentTable, 0);
            MTL4RenderPassDescriptor* pass = [MTL4RenderPassDescriptor new];
            pass.colorAttachments[0].texture = texture;
            pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTL4RenderCommandEncoder> encoder =
                    [batch.getCommandBuffer() renderCommandEncoderWithDescriptor:pass];
            ASSERT_TRUE(encoder);
            [encoder setRenderPipelineState:pipeline];
            [encoder setArgumentTable:vertexTable atStages:MTLRenderStageVertex];
            [encoder setArgumentTable:fragmentTable atStages:MTLRenderStageFragment];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
            dispatch_semaphore_t completed = dispatch_semaphore_create(0);
            __block NSError* completionError = nil;
            ASSERT_TRUE(batch.submit(^(NSError* err) {
                (void) pipeline;
                (void) vertexTable;
                (void) fragmentTable;
                completionError = err;
                dispatch_semaphore_signal(completed);
            }));
            ASSERT_EQ(dispatch_semaphore_wait(completed,
                              dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)), 0);
            ASSERT_FALSE(completionError) << completionError.localizedDescription.UTF8String;
            uint8_t pixel[4] = {};
            [texture getBytes:pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(4, 4, 1, 1)
                  mipmapLevel:0];
            EXPECT_EQ(pixel[0], 255);
            EXPECT_EQ(pixel[1], 0);
            EXPECT_EQ(pixel[2], 0);
            EXPECT_EQ(pixel[3], 255);
        }
    } else {
        GTEST_SKIP() << "Metal 4 requires macOS 26 or newer.";
    }
}
#endif

TEST(MetalDynamicOffsets, none) {
    filament::backend::MetalDynamicOffsets dynamicOffsets;
    const auto [count, offsets] = dynamicOffsets.getOffsets();
    EXPECT_EQ(count, 0u);
}

TEST(MetalDynamicOffsets, basic) {
    filament::backend::MetalDynamicOffsets dynamicOffsets;
    {
        const auto [count, offsets] = dynamicOffsets.getOffsets();
        EXPECT_EQ(count, 0u);
    }

    {
        uint32_t o[2] = { 1, 2 };
        dynamicOffsets.setOffsets(0, o, 2);
        const auto [count, offsets] = dynamicOffsets.getOffsets();
        EXPECT_EQ(count, 2);
        EXPECT_EQ(offsets[0], 1);
        EXPECT_EQ(offsets[1], 2);
    }

    {
        uint32_t o[3] = { 3, 4, 5 };
        dynamicOffsets.setOffsets(1, o, 3);
        const auto [count, offsets] = dynamicOffsets.getOffsets();
        EXPECT_EQ(count, 5);
        EXPECT_EQ(offsets[0], 1);
        EXPECT_EQ(offsets[1], 2);
        EXPECT_EQ(offsets[2], 3);
        EXPECT_EQ(offsets[3], 4);
        EXPECT_EQ(offsets[4], 5);
    }

    // skip descriptor set index 2

    {
        uint32_t o[1] = { 6 };
        dynamicOffsets.setOffsets(3, o, 1);
        const auto [count, offsets] = dynamicOffsets.getOffsets();
        EXPECT_EQ(count, 6);
        EXPECT_EQ(offsets[0], 1);
        EXPECT_EQ(offsets[1], 2);
        EXPECT_EQ(offsets[2], 3);
        EXPECT_EQ(offsets[3], 4);
        EXPECT_EQ(offsets[4], 5);
        EXPECT_EQ(offsets[5], 6);
    }
}

TEST(MetalDynamicOffsets, outOfOrder) {
    filament::backend::MetalDynamicOffsets dynamicOffsets;
    uint32_t o1[2] = { 2, 3 };
    dynamicOffsets.setOffsets(1, o1, 2);
    uint32_t o2[2] = { 0, 1 };
    dynamicOffsets.setOffsets(0, o2, 2);
    uint32_t o3[2] = { 4, 5 };
    dynamicOffsets.setOffsets(2, o3, 2);

    const auto [count, offsets] = dynamicOffsets.getOffsets();
    EXPECT_EQ(count, 6);
    EXPECT_EQ(offsets[0], 0);
    EXPECT_EQ(offsets[1], 1);
    EXPECT_EQ(offsets[2], 2);
    EXPECT_EQ(offsets[3], 3);
    EXPECT_EQ(offsets[4], 4);
    EXPECT_EQ(offsets[5], 5);
};

TEST(MetalDynamicOffsets, removal) {
    filament::backend::MetalDynamicOffsets dynamicOffsets;
    uint32_t o1[2] = { 2, 3 };
    dynamicOffsets.setOffsets(1, o1, 2);
    uint32_t o2[2] = { 0, 1 };
    dynamicOffsets.setOffsets(0, o2, 2);
    uint32_t o3[2] = { 4, 5 };
    dynamicOffsets.setOffsets(2, o3, 2);
    dynamicOffsets.setOffsets(1, nullptr, 0);

    const auto [count, offsets] = dynamicOffsets.getOffsets();
    EXPECT_EQ(count, 4);
    EXPECT_EQ(offsets[0], 0);
    EXPECT_EQ(offsets[1], 1);
    EXPECT_EQ(offsets[2], 4);
    EXPECT_EQ(offsets[3], 5);
};

TEST(MetalDynamicOffsets, resize) {
    filament::backend::MetalDynamicOffsets dynamicOffsets;
    uint32_t o1[2] = { 2, 3 };
    dynamicOffsets.setOffsets(1, o1, 2);
    uint32_t o2[2] = { 0, 1 };
    dynamicOffsets.setOffsets(0, o2, 2);
    uint32_t o3[2] = { 6, 7 };
    dynamicOffsets.setOffsets(2, o3, 2);
    uint32_t o4[4] = { 2, 3, 4, 5 };
    dynamicOffsets.setOffsets(1, o4, 4);

    const auto [count, offsets] = dynamicOffsets.getOffsets();
    EXPECT_EQ(count, 8);
    EXPECT_EQ(offsets[0], 0);
    EXPECT_EQ(offsets[1], 1);
    EXPECT_EQ(offsets[2], 2);
    EXPECT_EQ(offsets[3], 3);
    EXPECT_EQ(offsets[4], 4);
    EXPECT_EQ(offsets[5], 5);
    EXPECT_EQ(offsets[6], 6);
    EXPECT_EQ(offsets[7], 7);
};

TEST(MetalDynamicOffsets, dirty) {
    filament::backend::MetalDynamicOffsets dynamicOffsets;
    EXPECT_FALSE(dynamicOffsets.isDirty());

    uint32_t o1[2] = { 2, 3 };
    dynamicOffsets.setOffsets(1, o1, 2);
    EXPECT_TRUE(dynamicOffsets.isDirty());

    dynamicOffsets.setDirty(false);
    EXPECT_FALSE(dynamicOffsets.isDirty());

    // Setting the same offsets should not mark the offsets as dirty
    dynamicOffsets.setOffsets(1, o1, 2);
    EXPECT_FALSE(dynamicOffsets.isDirty());

    // Resizing the offsets should mark the offsets as dirty
    uint32_t o2[3] = { 4, 5, 6 };
    dynamicOffsets.setOffsets(1, o2, 3);
    EXPECT_TRUE(dynamicOffsets.isDirty());
};

};

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
