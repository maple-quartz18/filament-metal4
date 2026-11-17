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

#include "BackendTest.h"
#include "Lifetimes.h"
#include "Skip.h"

#include <Foundation/Foundation.h>

#if defined(FILAMENT_METAL4_TEST_SEAM)
#include "../src/metal/Metal4CommandBatch.h"
#include "../src/metal/MetalContext.h"
#include "../src/metal/MetalDriver.h"
#include "../src/metal/MetalExternalImage.h"
#include "../src/metal/MetalBlitter.h"

#include <dispatch/dispatch.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#endif

namespace test {

using namespace filament;
using namespace filament::backend;

#if defined(FILAMENT_METAL4_TEST_SEAM) && defined(__MAC_26_0)
namespace {
std::atomic<int> injectedAsyncCalls{0};

API_AVAILABLE(macos(26.0))
void injectAsyncFailure(id, void (^completion)(NSError*), NSError*) {
    injectedAsyncCalls.fetch_add(1, std::memory_order_relaxed);
    NSError* error = [NSError errorWithDomain:MTL4CommandQueueErrorDomain
            code:MTL4CommandQueueErrorInternal userInfo:nil];
    completion(error);
    completion(error);
}

struct FaultResult {
    std::atomic<int> calls{0};
    std::atomic<int> releases{0};
    std::atomic<AsyncCallStatus> status{AsyncCallStatus::COMPLETED};
};

void faultCallback(void* user, AsyncCallStatus status) {
    auto* result = static_cast<FaultResult*>(user);
    result->status.store(status, std::memory_order_relaxed);
    result->calls.fetch_add(1, std::memory_order_release);
}

void faultRelease(void*, size_t, void* user) {
    static_cast<FaultResult*>(user)->releases.fetch_add(1, std::memory_order_release);
}

id admissionQueue;
dispatch_semaphore_t admissionEntered;
dispatch_semaphore_t admissionRelease;
std::atomic<Metal4AdmissionTestStage> admissionStage{Metal4AdmissionTestStage::BEFORE_CHECK};
std::atomic<int> admissionHits{0};
std::atomic<bool> admissionTimedOut{false};

void holdAdmission(id queue, Metal4AdmissionTestStage stage) {
    if (queue != admissionQueue || stage != admissionStage.load(std::memory_order_acquire)) {
        return;
    }
    admissionHits.fetch_add(1, std::memory_order_relaxed);
    dispatch_semaphore_signal(admissionEntered);
    if (dispatch_semaphore_wait(admissionRelease,
            dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) != 0) {
        admissionTimedOut.store(true, std::memory_order_release);
    }
}

id readbackQueue;
uint64_t readbackCopyValue;
uint64_t readbackMarkerValue;
dispatch_semaphore_t readbackCopyEntered;
dispatch_semaphore_t readbackMarkerEntered;
void (^heldCopyFeedback)(NSError*);
void (^heldMarkerFeedback)(NSError*);
NSError* heldCopyError;
NSError* heldMarkerError;
API_AVAILABLE(macos(26.0))
std::shared_ptr<Metal4TerminalState> readbackTerminal;
std::atomic<int> readbackAdmissions{0};

void holdReadbackFeedback(id queue, uint64_t value, void (^completion)(NSError*), NSError* error) {
    if (queue == readbackQueue && value == readbackCopyValue) {
        heldCopyFeedback = [completion copy];
        heldCopyError = error;
        dispatch_semaphore_signal(readbackCopyEntered);
    } else if (queue == readbackQueue && value == readbackMarkerValue) {
        heldMarkerFeedback = [completion copy];
        heldMarkerError = error;
        dispatch_semaphore_signal(readbackMarkerEntered);
    } else {
        completion(error);
    }
}

API_AVAILABLE(macos(26.0))
void rejectReadbackMarker(id queue, Metal4AdmissionTestStage stage) {
    if (queue == readbackQueue && stage == Metal4AdmissionTestStage::BEFORE_CHECK &&
            readbackAdmissions.fetch_add(1, std::memory_order_relaxed) == 1) {
        readbackTerminal->report(Metal4TerminalState::Reason::GPU_ERROR);
    }
}
}

TEST_F(BackendTest, Metal4AsyncBufferFeedbackFailureIsReportedOnce) {
    SKIP_IF_NOT(Backend::METAL, "requires Metal");
    const char* isolated = std::getenv("FILAMENT_METAL4_ISOLATED_FAULT_TEST");
    if (!isolated || std::strcmp(isolated, "1") != 0) {
        GTEST_SKIP() << "Requires an explicitly isolated process.";
    }
    const char* pure = std::getenv("FILAMENT_METAL4_PURE");
    if (!pure || std::strcmp(pure, "1") != 0) GTEST_SKIP();
    if (@available(macOS 26.0, *)) {
        auto& api = getDriverApi();
        auto* metal = static_cast<MetalDriver*>(&getDriver());
        auto* ctx = metal->getContext();
        auto terminal = std::static_pointer_cast<Metal4TerminalState>(ctx->metal4TerminalState);
        auto handle = addCleanup(api.createBufferObject(16, BufferObjectBinding::VERTEX,
                BufferUsage::STATIC));
        executeCommands();
        uint32_t data[4] = {1, 2, 3, 4};
        FaultResult result;
        injectedAsyncCalls.store(0);
        setMetal4FeedbackTestHook(injectAsyncFailure);
        api.updateBufferObjectAsync(handle, BufferDescriptor(data, sizeof(data)), 0,
                nullptr, faultCallback, &result);
        executeCommands();
        for (int i = 0; i < 500 && result.calls.load(std::memory_order_acquire) == 0; ++i) {
            getDriver().purge();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_EQ(result.calls.load(), 1);
        EXPECT_EQ(result.status.load(), AsyncCallStatus::FAILED);
        EXPECT_EQ(injectedAsyncCalls.load(), 1);
        EXPECT_EQ(terminal->reason(), Metal4TerminalState::Reason::GPU_ERROR);
        setMetal4FeedbackTestHook(nullptr);
        // The injected terminal error deliberately makes BackendTest's normal finish/teardown
        // fail closed. This test is run only in a disposable process by the external runner.
        std::printf("FAULT_TEST_RESULT=%s calls=%d status=%d injections=%d terminal=%d\n",
                ::testing::Test::HasFailure() ? "FAIL" : "PASS", result.calls.load(),
                int(result.status.load()), injectedAsyncCalls.load(), int(terminal->reason()));
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
    } else {
        GTEST_SKIP();
    }
}

class Metal4AsyncFaultTest : public BackendTest {
protected:
    enum class Scenario { QUEUED, BEFORE_ADMISSION, AFTER_ADMISSION, FEEDBACK };

    void runFault(Scenario scenario, bool texture) {
        SKIP_IF_NOT(Backend::METAL, "requires Metal");
        const char* isolated = std::getenv("FILAMENT_METAL4_ISOLATED_FAULT_TEST");
        const char* pure = std::getenv("FILAMENT_METAL4_PURE");
        if (!isolated || std::strcmp(isolated, "1") != 0 ||
                !pure || std::strcmp(pure, "1") != 0) {
            GTEST_SKIP() << "Requires an explicitly isolated strict Metal 4 process.";
        }
        if (@available(macOS 26.0, *)) {
            auto& api = getDriverApi();
            auto* ctx = static_cast<MetalDriver*>(&getDriver())->getContext();
            auto terminal = std::static_pointer_cast<Metal4TerminalState>(ctx->metal4TerminalState);
            auto mainTimeline = std::static_pointer_cast<Metal4SubmissionTimeline>(ctx->metal4Timeline);
            auto asyncTimeline =
                    std::static_pointer_cast<Metal4SubmissionTimeline>(ctx->metal4AsyncTimeline);
            ASSERT_TRUE(ctx->pureMetal4 && terminal && mainTimeline && asyncTimeline);

            auto buffer = addCleanup(api.createBufferObject(16, BufferObjectBinding::VERTEX,
                    BufferUsage::STATIC));
            auto image = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                    TextureFormat::RGBA8, 1, 2, 2, 1, TextureUsage::DEFAULT));
            executeCommands();

            // Give uploads a real, already completed dependency on the main timeline.
            Metal4CommandBatch mainBatch(ctx->device, ctx->hybridQueue);
            ASSERT_TRUE(mainBatch && submitMetal4HybridBatch(*ctx, mainBatch, @"fault setup"));
            uint64_t const dependencyValue = mainTimeline->lastSubmitted();
            ASSERT_GT(dependencyValue, 0u);
            ASSERT_TRUE(mainTimeline->waitUntilFeedback(dependencyValue, 3000));
            ASSERT_TRUE(mainTimeline->waitUntilCompleted(dependencyValue, 3000));

            uint32_t data[4] = { 1, 2, 3, 4 };
            FaultResult bufferResult;
            FaultResult textureResult;
            std::atomic<bool> workerDrained{false};
            dispatch_semaphore_t workerEntered = dispatch_semaphore_create(0);
            dispatch_semaphore_t workerRelease = dispatch_semaphore_create(0);
            std::atomic<bool> workerTimedOut{false};
            if (scenario == Scenario::QUEUED) {
                api.queueCommandAsync([workerEntered, workerRelease, &workerTimedOut] {
                    dispatch_semaphore_signal(workerEntered);
                    if (dispatch_semaphore_wait(workerRelease,
                            dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) != 0) {
                        workerTimedOut.store(true, std::memory_order_release);
                    }
                }, nullptr, nullptr, nullptr);
            }
            if (scenario == Scenario::BEFORE_ADMISSION || scenario == Scenario::AFTER_ADMISSION) {
                admissionQueue = ctx->metal4AsyncQueue;
                admissionEntered = dispatch_semaphore_create(0);
                admissionRelease = dispatch_semaphore_create(0);
                admissionHits.store(0);
                admissionTimedOut.store(false);
                admissionStage.store(scenario == Scenario::BEFORE_ADMISSION
                        ? Metal4AdmissionTestStage::BEFORE_CHECK
                        : Metal4AdmissionTestStage::ADMITTED);
                setMetal4AdmissionTestHook(holdAdmission);
            }
            if (scenario == Scenario::FEEDBACK) {
                injectedAsyncCalls.store(0);
                setMetal4FeedbackTestHook(injectAsyncFailure);
            }
            if (!texture || scenario == Scenario::QUEUED) {
                api.updateBufferObjectAsync(buffer,
                        BufferDescriptor(data, sizeof(data), faultRelease, &bufferResult), 0,
                        nullptr, faultCallback, &bufferResult);
            }
            if (texture || scenario == Scenario::QUEUED) {
                api.update3DImageAsync(image, 0, 0, 0, 0, 2, 2, 1,
                        PixelBufferDescriptor(data, sizeof(data), PixelDataFormat::RGBA,
                                PixelDataType::UBYTE, faultRelease, &textureResult),
                        nullptr, faultCallback, &textureResult);
            }
            api.queueCommandAsync([&workerDrained] {
                workerDrained.store(true, std::memory_order_release);
            }, nullptr, nullptr, nullptr);
            executeCommands();

            if (scenario == Scenario::QUEUED) {
                const bool entered = dispatch_semaphore_wait(workerEntered,
                        dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0;
                EXPECT_TRUE(entered);
                EXPECT_EQ(bufferResult.calls.load(), 0);
                EXPECT_EQ(textureResult.calls.load(), 0);
                EXPECT_EQ(bufferResult.releases.load(), 0);
                EXPECT_EQ(textureResult.releases.load(), 0);
                terminal->report(Metal4TerminalState::Reason::GPU_ERROR);
                dispatch_semaphore_signal(workerRelease);
            } else if (scenario == Scenario::BEFORE_ADMISSION ||
                    scenario == Scenario::AFTER_ADMISSION) {
                const bool entered = dispatch_semaphore_wait(admissionEntered,
                        dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0;
                EXPECT_TRUE(entered);
                FaultResult& pending = texture ? textureResult : bufferResult;
                EXPECT_EQ(pending.calls.load(), 0);
                EXPECT_EQ(pending.releases.load(), 0);
                terminal->report(Metal4TerminalState::Reason::GPU_ERROR);
                dispatch_semaphore_signal(admissionRelease);
            }

            for (int i = 0; i < 500; ++i) {
                getDriver().purge();
                const bool bufferDone = (texture && scenario != Scenario::QUEUED) ||
                        (bufferResult.calls.load(std::memory_order_acquire) &&
                                bufferResult.releases.load(std::memory_order_acquire));
                const bool textureDone = (!texture && scenario != Scenario::QUEUED) ||
                        (textureResult.calls.load(std::memory_order_acquire) &&
                                textureResult.releases.load(std::memory_order_acquire));
                if (bufferDone && textureDone && workerDrained.load(std::memory_order_acquire)) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            getDriver().purge();
            if (!texture || scenario == Scenario::QUEUED) {
                EXPECT_EQ(bufferResult.calls.load(), 1);
                EXPECT_EQ(bufferResult.releases.load(), 1);
                EXPECT_EQ(bufferResult.status.load(), AsyncCallStatus::FAILED);
            }
            if (texture || scenario == Scenario::QUEUED) {
                EXPECT_EQ(textureResult.calls.load(), 1);
                EXPECT_EQ(textureResult.releases.load(), 1);
                EXPECT_EQ(textureResult.status.load(), AsyncCallStatus::FAILED);
            }
            EXPECT_TRUE(workerDrained.load());
            EXPECT_FALSE(workerTimedOut.load());
            EXPECT_EQ(terminal->reason(), Metal4TerminalState::Reason::GPU_ERROR);
            if (scenario == Scenario::BEFORE_ADMISSION || scenario == Scenario::AFTER_ADMISSION) {
                EXPECT_EQ(admissionHits.load(), 1);
                EXPECT_FALSE(admissionTimedOut.load());
            }
            if (scenario == Scenario::FEEDBACK) {
                EXPECT_EQ(injectedAsyncCalls.load(), 1);
            }
            if (workerDrained.load()) {
                const uint64_t expected =
                        scenario == Scenario::AFTER_ADMISSION || scenario == Scenario::FEEDBACK
                        ? 1u : 0u;
                EXPECT_EQ(asyncTimeline->lastSubmitted(), expected);
            }
            setMetal4AdmissionTestHook(nullptr);
            setMetal4FeedbackTestHook(nullptr);
            // No normal teardown is claimed after a deliberately published terminal error.
            std::printf("FAULT_TEST_RESULT=%s buffer=%d/%d texture=%d/%d admissions=%d\n",
                    ::testing::Test::HasFailure() ? "FAIL" : "PASS",
                    bufferResult.calls.load(), bufferResult.releases.load(),
                    textureResult.calls.load(), textureResult.releases.load(),
                    admissionHits.load());
            std::fflush(stdout);
            std::fflush(stderr);
            std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
        }
        GTEST_SKIP() << "Requires macOS 26.";
    }
};

TEST_F(Metal4AsyncFaultTest, QueuedUploadsFailAndReleaseOnce) {
    runFault(Scenario::QUEUED, false);
}
TEST_F(Metal4AsyncFaultTest, BufferRejectedDuringAdmission) {
    runFault(Scenario::BEFORE_ADMISSION, false);
}
TEST_F(Metal4AsyncFaultTest, TextureRejectedDuringAdmission) {
    runFault(Scenario::BEFORE_ADMISSION, true);
}
TEST_F(Metal4AsyncFaultTest, BufferAlreadyAdmittedFailsAfterTerminal) {
    runFault(Scenario::AFTER_ADMISSION, false);
}
TEST_F(Metal4AsyncFaultTest, TextureAlreadyAdmittedFailsAfterTerminal) {
    runFault(Scenario::AFTER_ADMISSION, true);
}
TEST_F(Metal4AsyncFaultTest, TextureFeedbackErrorFailsAndReleasesOnce) {
    runFault(Scenario::FEEDBACK, true);
}

class Metal4ReadbackFaultTest : public BackendTest {
protected:
    enum class Scenario { REORDERED_SUCCESS, COPY_ERROR, MARKER_ERROR, MARKER_REJECTED };

    void runReadback(Scenario scenario) {
        SKIP_IF_NOT(Backend::METAL, "requires Metal");
        const char* isolated = std::getenv("FILAMENT_METAL4_ISOLATED_FAULT_TEST");
        const char* pure = std::getenv("FILAMENT_METAL4_PURE");
        if (!isolated || std::strcmp(isolated, "1") != 0 ||
                !pure || std::strcmp(pure, "1") != 0) {
            GTEST_SKIP() << "Requires an explicitly isolated strict Metal 4 process.";
        }
        if (@available(macOS 26.0, *)) {
            auto& api = getDriverApi();
            auto* ctx = static_cast<MetalDriver*>(&getDriver())->getContext();
            auto timeline =
                    std::static_pointer_cast<Metal4SubmissionTimeline>(ctx->metal4Timeline);
            ASSERT_TRUE(ctx->pureMetal4 && timeline);
            auto image = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                    TextureFormat::RGBA8, 1, 2, 2, 1,
                    TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::BLIT_SRC));
            uint8_t input[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
            api.update3DImage(image, 0, 0, 0, 0, 2, 2, 1,
                    PixelBufferDescriptor(input, sizeof(input), PixelDataFormat::RGBA,
                            PixelDataType::UBYTE));
            api.finish();
            executeCommands();
            getDriver().purge();

            uint8_t output[16];
            std::memset(output, 0xa5, sizeof(output));
            uint8_t untouched[16];
            std::memset(untouched, 0xa5, sizeof(untouched));
            FaultResult result;
            readbackQueue = ctx->hybridQueue;
            readbackCopyValue = timeline->lastSubmitted() + 1;
            readbackMarkerValue = readbackCopyValue + 1;
            readbackCopyEntered = dispatch_semaphore_create(0);
            readbackMarkerEntered = dispatch_semaphore_create(0);
            heldCopyFeedback = nil;
            heldMarkerFeedback = nil;
            heldCopyError = nil;
            heldMarkerError = nil;
            if (scenario == Scenario::MARKER_REJECTED) {
                readbackTerminal =
                        std::static_pointer_cast<Metal4TerminalState>(ctx->metal4TerminalState);
                ASSERT_TRUE(readbackTerminal);
                readbackAdmissions.store(0);
                setMetal4AdmissionTestHook(rejectReadbackMarker);
            } else {
                setMetal4TimelineFeedbackTestHook(holdReadbackFeedback);
            }
            api.readTexture(image, 0, 0, 0, 0, 2, 2,
                    PixelBufferDescriptor(output, sizeof(output), PixelDataFormat::RGBA,
                            PixelDataType::UBYTE, faultRelease, &result));
            executeCommands();
            if (scenario == Scenario::MARKER_REJECTED) {
                setMetal4AdmissionTestHook(nullptr);
                getDriver().purge();
                EXPECT_EQ(readbackAdmissions.load(), 2);
                EXPECT_EQ(timeline->lastSubmitted(), readbackCopyValue);
                EXPECT_EQ(readbackTerminal->reason(), Metal4TerminalState::Reason::GPU_ERROR);
                EXPECT_EQ(result.releases.load(), 1);
                EXPECT_EQ(std::memcmp(output, untouched, sizeof(output)), 0);
                EXPECT_TRUE(timeline->waitUntilCompleted(readbackCopyValue, 3000));
                EXPECT_TRUE(timeline->waitUntilFeedback(readbackCopyValue, 3000));
                getDriver().purge();
                EXPECT_EQ(result.releases.load(), 1);
                std::printf("READBACK_REJECT_RESULT=%s released=%d admissions=%d\n",
                        ::testing::Test::HasFailure() ? "FAIL" : "PASS",
                        result.releases.load(), readbackAdmissions.load());
                std::fflush(stdout);
                std::fflush(stderr);
                std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
            }
            EXPECT_EQ(timeline->lastSubmitted(), readbackMarkerValue);
            const bool copyEntered = dispatch_semaphore_wait(readbackCopyEntered,
                    dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0;
            const bool markerEntered = dispatch_semaphore_wait(readbackMarkerEntered,
                    dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0;
            EXPECT_TRUE(copyEntered);
            EXPECT_TRUE(markerEntered);
            EXPECT_FALSE(heldCopyError);
            EXPECT_FALSE(heldMarkerError);
            if (copyEntered && markerEntered) {
                NSError* injected = [NSError errorWithDomain:MTL4CommandQueueErrorDomain
                        code:MTL4CommandQueueErrorInternal userInfo:nil];
                NSError* markerError = scenario == Scenario::MARKER_ERROR ? injected : nil;
                heldMarkerFeedback(markerError);
                heldMarkerFeedback(markerError); // adversarial duplicate must not release twice
                getDriver().purge();
                EXPECT_EQ(std::memcmp(output, untouched, sizeof(output)), 0);
                EXPECT_EQ(result.releases.load(), scenario == Scenario::MARKER_ERROR ? 1 : 0);

                NSError* copyError = scenario == Scenario::COPY_ERROR ? injected : nil;
                heldCopyFeedback(copyError);
                heldCopyFeedback(copyError);
                getDriver().purge();
                EXPECT_EQ(result.releases.load(), 1);
                EXPECT_EQ(std::memcmp(output,
                        scenario == Scenario::REORDERED_SUCCESS ? input : untouched,
                        sizeof(output)), 0);
            } else {
                // Release either host-held callback even when the other one never arrives.
                if (markerEntered) heldMarkerFeedback(heldMarkerError);
                if (copyEntered) heldCopyFeedback(heldCopyError);
                getDriver().purge();
            }
            setMetal4TimelineFeedbackTestHook(nullptr);
            // Both artificial callbacks are explicitly delivered when observed; no real GPU fault
            // or safe driver teardown is claimed by this disposable-process test.
            std::printf("READBACK_FAULT_RESULT=%s released=%d copy=%d marker=%d\n",
                    ::testing::Test::HasFailure() ? "FAIL" : "PASS", result.releases.load(),
                    copyEntered, markerEntered);
            std::fflush(stdout);
            std::fflush(stderr);
            std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
        }
        GTEST_SKIP() << "Requires macOS 26.";
    }
};

TEST_F(Metal4ReadbackFaultTest, ReorderedFeedbackWaitsForCopy) {
    runReadback(Scenario::REORDERED_SUCCESS);
}
TEST_F(Metal4ReadbackFaultTest, CopyErrorLeavesOutputUntouched) {
    runReadback(Scenario::COPY_ERROR);
}
TEST_F(Metal4ReadbackFaultTest, MarkerErrorLeavesOutputUntouched) {
    runReadback(Scenario::MARKER_ERROR);
}
TEST_F(Metal4ReadbackFaultTest, MarkerRejectedLeavesOutputUntouched) {
    runReadback(Scenario::MARKER_REJECTED);
}

TEST_F(BackendTest, Metal4FinishTimeoutQuarantinesUnretiredBatch) {
    SKIP_IF_NOT(Backend::METAL, "requires Metal");
    const char* isolated = std::getenv("FILAMENT_METAL4_ISOLATED_FAULT_TEST");
    const char* pure = std::getenv("FILAMENT_METAL4_PURE");
    if (!isolated || std::strcmp(isolated, "1") != 0 ||
            !pure || std::strcmp(pure, "1") != 0) {
        GTEST_SKIP() << "Requires an explicitly isolated strict Metal 4 process.";
    }
    if (@available(macOS 26.0, *)) {
        auto& api = getDriverApi();
        auto* ctx = static_cast<MetalDriver*>(&getDriver())->getContext();
        auto terminal = std::static_pointer_cast<Metal4TerminalState>(ctx->metal4TerminalState);
        auto timeline =
                std::static_pointer_cast<Metal4SubmissionTimeline>(ctx->metal4Timeline);
        ASSERT_TRUE(ctx->pureMetal4 && terminal && timeline);

        id<MTLSharedEvent> gate = [ctx->device newSharedEvent];
        ASSERT_TRUE(gate);
        [ctx->hybridQueue waitForEvent:gate value:1];
        Metal4CommandBatch batch(ctx->device, ctx->hybridQueue);
        ASSERT_TRUE(batch);
        auto completions = std::make_shared<std::atomic<int>>(0);
        auto failures = std::make_shared<std::atomic<int>>(0);
        ASSERT_TRUE(submitMetal4HybridBatch(*ctx, batch, @"finish timeout",
                ^(NSError* error) {
                    completions->fetch_add(1, std::memory_order_relaxed);
                    failures->fetch_add(error ? 1 : 0, std::memory_order_relaxed);
                }));
        uint64_t const value = timeline->lastSubmitted();
        ASSERT_GT(value, 0u);

        setenv("FILAMENT_METAL4_FINISH_TIMEOUT_MS", "20", 1);
        auto const start = std::chrono::steady_clock::now();
        api.finish();
        executeCommands();
        getDriver().purge();
        auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();
        EXPECT_LT(elapsed, 1000);
        EXPECT_EQ(terminal->reason(), Metal4TerminalState::Reason::WORKLOAD_STALLED);
        EXPECT_TRUE(ctx->metal4Quarantined);
        EXPECT_EQ(completions->load(), 1);
        EXPECT_EQ(failures->load(), 1);

        // The host gate is always released. This proves the test did not leave an intentional
        // queue wait behind, while the earlier timeout still remains a non-retirement proof.
        gate.signaledValue = 1;
        EXPECT_TRUE(timeline->waitUntilCompleted(value, 3000));
        std::printf("FINISH_TIMEOUT_RESULT=%s elapsed_ms=%lld quarantined=%d callbacks=%d failures=%d\n",
                ::testing::Test::HasFailure() ? "FAIL" : "PASS",
                static_cast<long long>(elapsed), ctx->metal4Quarantined,
                completions->load(), failures->load());
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
    }
    GTEST_SKIP() << "Requires macOS 26.";
}

TEST_F(BackendTest, Metal4TerminatePublishesShutdownBeforeQuarantine) {
    SKIP_IF_NOT(Backend::METAL, "requires Metal");
    const char* isolated = std::getenv("FILAMENT_METAL4_ISOLATED_FAULT_TEST");
    const char* pure = std::getenv("FILAMENT_METAL4_PURE");
    if (!isolated || std::strcmp(isolated, "1") != 0 ||
            !pure || std::strcmp(pure, "1") != 0) {
        GTEST_SKIP() << "Requires an explicitly isolated strict Metal 4 process.";
    }
    if (@available(macOS 26.0, *)) {
        auto* driver = static_cast<MetalDriver*>(&getDriver());
        auto* ctx = driver->getContext();
        auto terminal = std::static_pointer_cast<Metal4TerminalState>(ctx->metal4TerminalState);
        auto timeline =
                std::static_pointer_cast<Metal4SubmissionTimeline>(ctx->metal4Timeline);
        ASSERT_TRUE(ctx->pureMetal4 && terminal && timeline);
        id<MTLSharedEvent> gate = [ctx->device newSharedEvent];
        ASSERT_TRUE(gate);
        [ctx->hybridQueue waitForEvent:gate value:1];
        Metal4CommandBatch batch(ctx->device, ctx->hybridQueue);
        ASSERT_TRUE(batch);
        auto callbacks = std::make_shared<std::atomic<int>>(0);
        ASSERT_TRUE(submitMetal4HybridBatch(*ctx, batch, @"terminate timeout",
                ^(NSError*) { callbacks->fetch_add(1, std::memory_order_relaxed); }));
        uint64_t const value = timeline->lastSubmitted();
        ASSERT_GT(value, 0u);
        setenv("FILAMENT_METAL4_FINISH_TIMEOUT_MS", "20", 1);
        auto const start = std::chrono::steady_clock::now();
        getDriver().terminate();
        auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();
        EXPECT_LT(elapsed, 1000);
        EXPECT_EQ(terminal->reason(), Metal4TerminalState::Reason::WORKLOAD_STALLED);
        EXPECT_TRUE(ctx->metal4Quarantined);
        EXPECT_EQ(callbacks->load(), 1);
        gate.signaledValue = 1;
        EXPECT_TRUE(timeline->waitUntilCompleted(value, 3000));
        std::printf("TERMINATE_SHUTDOWN_RESULT=%s elapsed_ms=%lld quarantined=%d callbacks=%d\n",
                ::testing::Test::HasFailure() ? "FAIL" : "PASS",
                static_cast<long long>(elapsed), ctx->metal4Quarantined,
                callbacks->load());
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
    }
    GTEST_SKIP() << "Requires macOS 26.";
}

TEST_F(BackendTest, Metal4LateFeedbackAfterDriverDestroyIsIgnored) {
    SKIP_IF_NOT(Backend::METAL, "requires Metal");
    const char* isolated = std::getenv("FILAMENT_METAL4_ISOLATED_FAULT_TEST");
    const char* pure = std::getenv("FILAMENT_METAL4_PURE");
    if (!isolated || std::strcmp(isolated, "1") != 0 ||
            !pure || std::strcmp(pure, "1") != 0) {
        GTEST_SKIP() << "Requires an explicitly isolated strict Metal 4 process.";
    }
    if (@available(macOS 26.0, *)) {
        auto* metal = static_cast<MetalDriver*>(&getDriver());
        auto* ctx = metal->getContext();
        auto timeline =
                std::static_pointer_cast<Metal4SubmissionTimeline>(ctx->metal4Timeline);
        ASSERT_TRUE(ctx->pureMetal4 && timeline);

        readbackQueue = ctx->hybridQueue;
        readbackCopyValue = timeline->lastSubmitted() + 1;
        readbackCopyEntered = dispatch_semaphore_create(0);
        heldCopyFeedback = nil;
        heldCopyError = nil;
        setMetal4TimelineFeedbackTestHook(holdReadbackFeedback);
        auto completionCalls = std::make_shared<std::atomic<int>>(0);
        Metal4CommandBatch batch(ctx->device, ctx->hybridQueue);
        ASSERT_TRUE(batch);
        ASSERT_TRUE(submitMetal4HybridBatch(*ctx, batch, @"late feedback",
                ^(NSError*) {
                    completionCalls->fetch_add(1, std::memory_order_relaxed);
                }));
        const bool held = dispatch_semaphore_wait(readbackCopyEntered,
                dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0;
        EXPECT_TRUE(held);
        setMetal4TimelineFeedbackTestHook(nullptr);
        if (!held || !heldCopyFeedback) {
            std::printf("LATE_FEEDBACK_RESULT=FAIL held=%d\n", held);
            std::fflush(stdout);
            std::_Exit(1);
        }

        // Stop the worker without invoking MetalDriver::terminate(), so the feedback block remains
        // pending. The destructor clears DriverLifetimeTracker before context storage is freed.
        if (metal->getJobWorker()) {
            metal->getJobWorker()->terminate();
        }
        MetalExternalImage::shutdown(*ctx);
        ctx->blitter->shutdown();
        ctx->shaderCompiler->terminate();
        delete static_cast<Driver*>(&getDriver());

        NSError* injected = [NSError errorWithDomain:MTL4CommandQueueErrorDomain
                code:MTL4CommandQueueErrorInternal userInfo:nil];
        heldCopyFeedback(injected);
        std::printf("LATE_FEEDBACK_RESULT=%s held=%d completion_calls=%d\n",
                ::testing::Test::HasFailure() ? "FAIL" : "PASS", held,
                completionCalls->load());
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
    }
    GTEST_SKIP() << "Requires macOS 26.";
}
#endif

TEST_F(BackendTest, MetalAsyncJobDrainsAutoreleasePool) {
    SKIP_IF_NOT(Backend::METAL, "the autorelease pool is specific to the Metal backend");

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    // BackendTest asks for THREAD_PREFERRED, so the job runs on the ThreadWorker thread, which has
    // no autorelease pool unless the driver gives it one.
    __weak NSObject* weakObject = nil;
    api.queueCommandAsync(
            [&weakObject]() {
                NSObject* object = [NSObject new];
                weakObject = object;
                // The pool ends up with the only reference, like objects Metal returns
                // autoreleased.
                CFAutorelease((__bridge_retained CFTypeRef) object);
            },
            nullptr, nullptr, nullptr);

    // finish() waits for the worker to reach a later job, so the pool of this one is drained.
    api.finish();
    executeCommands();

    EXPECT_EQ(nil, weakObject) << "an object autoreleased by an async job outlived the job";
}

} // namespace test
