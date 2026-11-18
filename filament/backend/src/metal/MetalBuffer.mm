/*
 * Copyright (C) 2019 The Android Open Source Project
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

#include "MetalBuffer.h"

#include "Metal4CommandBatch.h"
#include "MetalContext.h"

#include <utils/Logger.h>
#include <utils/Mutex.h>
#include <utils/Panic.h>

#include <memory>

namespace filament {
namespace backend {

std::array<uint64_t, TrackedMetalBuffer::TypeCount> TrackedMetalBuffer::aliveBuffers = { 0 };
PlatformMetal* TrackedMetalBuffer::platform = nullptr;
PlatformMetal* ScopedAllocationTimer::platform = nullptr;

MetalBuffer::MetalBuffer(MetalContext& context, BufferObjectBinding bindingType, BufferUsage usage,
        size_t size, bool forceGpuBuffer)
    : mBufferSize(size), mContext(context) {
    const MTLResourceOptions options = any(usage & BufferUsage::SHARED_WRITE_BIT) ?
            MTLResourceStorageModeShared : MTLResourceStorageModePrivate;

    {
        ScopedAllocationTimer timer("generic");
        mBuffer = { [context.device newBufferWithLength:size options:options],
            TrackedMetalBuffer::Type::GENERIC };
    }

    // mBuffer might fail to be allocated. Clients can check for this by calling
    // wasAllocationSuccessful().
}

MetalBuffer::~MetalBuffer() = default;

void MetalBuffer::copyIntoBuffer(void* src, size_t size,
        size_t byteOffset, TagResolver&& getHandleTag) {
    if (size <= 0) {
        return;
    }

    FILAMENT_CHECK_PRECONDITION(src)
            << "copyIntoBuffer called with a null src, tag=" << getHandleTag();
    FILAMENT_CHECK_PRECONDITION(byteOffset <= mBufferSize && size <= mBufferSize - byteOffset)
            << "Attempting to copy " << size << " bytes into a buffer of size " << mBufferSize
            << " at offset " << byteOffset << ", tag=" << getHandleTag();
    // The copy blit requires that byteOffset be a multiple of 4.
    FILAMENT_CHECK_PRECONDITION(!(byteOffset & 0x3))
            << "byteOffset must be a multiple of 4, tag=" << getHandleTag();

    FILAMENT_CHECK_POSTCONDITION(
            enqueueMetal4BufferUpload(mContext, mBuffer.get(), src, size, byteOffset))
            << "Could not stage Metal 4 buffer upload, tag=" << getHandleTag();
}

void MetalBuffer::copyIntoBufferUnsynchronized(void* src,
        size_t size, size_t byteOffset, TagResolver&& getHandleTag) {
    // TODO: implement the unsynchronized version
    copyIntoBuffer(src, size, byteOffset, std::move(getHandleTag));
}

id<MTLBuffer> MetalBuffer::getGpuBufferForDraw() noexcept {
    assert_invariant(mBuffer);
    return mBuffer.get();
}

} // namespace backend
} // namespace filament
