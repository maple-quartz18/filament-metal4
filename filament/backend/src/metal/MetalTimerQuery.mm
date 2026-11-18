/*
 * Copyright (C) 2020 The Android Open Source Project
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

#include "MetalTimerQuery.h"

#include "Metal4CommandBatch.h"
#include "MetalContext.h"
#include "MetalHandles.h"

#include <utils/Panic.h>

#include <cstring>

namespace filament {
namespace backend {

void MetalTimerQueryImpl::beginTimeElapsedQuery(MetalTimerQuery* query) {
    FILAMENT_CHECK_PRECONDITION(mContext.metal4TimestampFrequency != 0)
            << "Metal 4 GPU timestamp frequency is unavailable.";
    auto status = std::make_shared<MetalTimerQuery::Status>();
    std::atomic_store(&query->status, status);
    MTL4CounterHeapDescriptor* descriptor = [MTL4CounterHeapDescriptor new];
    descriptor.type = MTL4CounterHeapTypeTimestamp;
    descriptor.count = 2;
    NSError* error = nil;
    id<MTL4CounterHeap> heap =
            [mContext.device newCounterHeapWithDescriptor:descriptor error:&error];
    FILAMENT_CHECK_POSTCONDITION(heap)
            << "Could not create Metal 4 timestamp heap: "
            << (error ? error.localizedDescription.UTF8String : "unknown error");
    query->nativeTimestampHeap = heap;
    id<MTL4CommandQueue> queue = mContext.metal4Queue;
    Metal4CommandBatch batch(mContext.device, queue);
    FILAMENT_CHECK_POSTCONDITION(batch && batch.retainObject(heap));
    [batch.getCommandBuffer() writeTimestampIntoHeap:heap atIndex:0];
    FILAMENT_CHECK_POSTCONDITION(
            submitMetal4Batch(mContext, batch, @"begin timestamp"));
}

void MetalTimerQueryImpl::endTimeElapsedQuery(MetalTimerQuery* query) {
    id<MTL4CounterHeap> heap = query->nativeTimestampHeap;
    if (!heap) {
        return;
    }
    query->nativeTimestampHeap = nil;
    std::weak_ptr<MetalTimerQuery::Status> status = std::atomic_load(&query->status);
    const uint64_t frequency = mContext.metal4TimestampFrequency;
    id<MTL4CommandQueue> queue = mContext.metal4Queue;
    Metal4CommandBatch batch(mContext.device, queue);
    FILAMENT_CHECK_POSTCONDITION(batch && batch.retainObject(heap));
    [batch.getCommandBuffer() writeTimestampIntoHeap:heap atIndex:1];
    FILAMENT_CHECK_POSTCONDITION(submitMetal4Batch(
            mContext, batch, @"end timestamp", ^(NSError* error) {
                auto result = status.lock();
                if (!result) {
                    return;
                }
                uint64_t elapsedNs = 0;
                bool failed = error != nil;
                if (!error) {
                    NSData* data = [heap resolveCounterRange:NSMakeRange(0, 2)];
                    if (data.length >= 2 * sizeof(MTL4TimestampHeapEntry)) {
                        MTL4TimestampHeapEntry entries[2];
                        std::memcpy(entries, data.bytes, sizeof(entries));
                        if (entries[0].timestamp && entries[1].timestamp >= entries[0].timestamp) {
                            const __uint128_t scaled =
                                    (__uint128_t)(entries[1].timestamp - entries[0].timestamp) *
                                    1000000000u / frequency;
                            elapsedNs = scaled > UINT64_MAX ? UINT64_MAX : (uint64_t)scaled;
                        } else {
                            failed = true;
                        }
                    } else {
                        failed = true;
                    }
                }
                result->elapsedNs.store(elapsedNs);
                result->failed.store(failed);
                result->available.store(true);
            }));
}

TimerQueryResult MetalTimerQueryImpl::getQueryResult(
        MetalTimerQuery* query, uint64_t* outElapsedTime) {
    auto status = std::atomic_load(&query->status);
    if (!status->available.load()) {
        return TimerQueryResult::NOT_READY;
    }
    if (status->failed.load()) {
        return TimerQueryResult::ERROR;
    }
    if (outElapsedTime) {
        *outElapsedTime = status->elapsedNs;
    }
    return TimerQueryResult::AVAILABLE;
}

} // namespace backend
} // namespace filament
