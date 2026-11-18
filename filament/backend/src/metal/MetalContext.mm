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

#include "MetalContext.h"

#include "Metal4CommandBatch.h"
#include "Metal4RenderAdapter.h"
#include "MetalHandles.h"

#include <utils/debug.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Logger.h>
#include <utils/Mutex.h>
#include <utils/Panic.h>

#include <cstring>
#include <memory>
#include <utility>

namespace filament {
namespace backend {

void initializeSupportedGpuFamilies(MetalContext* context) {
    auto& highestSupportedFamily = context->highestSupportedGpuFamily;

    assert_invariant(context->device);
    id<MTLDevice> device = context->device;

    highestSupportedFamily.common = 0u;
    highestSupportedFamily.apple = 0u;
    highestSupportedFamily.mac = 0u;

    if (@available(macOS 26.0, *)) {
        context->supportsMetal4 = [device supportsFamily:MTLGPUFamilyMetal4];
    }

    if ([device supportsFamily:MTLGPUFamilyApple7]) {
        highestSupportedFamily.apple = 7;
    } else if ([device supportsFamily:MTLGPUFamilyApple6]) {
        highestSupportedFamily.apple = 6;
    } else if ([device supportsFamily:MTLGPUFamilyApple5]) {
        highestSupportedFamily.apple = 5;
    } else if ([device supportsFamily:MTLGPUFamilyApple4]) {
        highestSupportedFamily.apple = 4;
    } else if ([device supportsFamily:MTLGPUFamilyApple3]) {
        highestSupportedFamily.apple = 3;
    } else if ([device supportsFamily:MTLGPUFamilyApple2]) {
        highestSupportedFamily.apple = 2;
    } else if ([device supportsFamily:MTLGPUFamilyApple1]) {
        highestSupportedFamily.apple = 1;
    }

    if ([device supportsFamily:MTLGPUFamilyCommon3]) {
        highestSupportedFamily.common = 3;
    } else if ([device supportsFamily:MTLGPUFamilyCommon2]) {
        highestSupportedFamily.common = 2;
    } else if ([device supportsFamily:MTLGPUFamilyCommon1]) {
        highestSupportedFamily.common = 1;
    }

    if ([device supportsFamily:MTLGPUFamilyMac2]) {
        highestSupportedFamily.mac = 2;
    }
}

void logMTLCommandBufferError(MTLCommandBufferError error) {
#define MTL_COMMAND_ERROR_CASE(ERR)                                                                \
    if (error == (ERR)) {                                                                          \
        LOG(ERROR) << "Filament Metal error: " #ERR ".";                                           \
        return;                                                                                    \
    }

    MTL_COMMAND_ERROR_CASE(MTLCommandBufferErrorDeviceRemoved)
    MTL_COMMAND_ERROR_CASE(MTLCommandBufferErrorNone)
    MTL_COMMAND_ERROR_CASE(MTLCommandBufferErrorInternal)
    MTL_COMMAND_ERROR_CASE(MTLCommandBufferErrorTimeout)
    MTL_COMMAND_ERROR_CASE(MTLCommandBufferErrorPageFault)
    MTL_COMMAND_ERROR_CASE(MTLCommandBufferErrorAccessRevoked)
    MTL_COMMAND_ERROR_CASE(MTLCommandBufferErrorNotPermitted)
    MTL_COMMAND_ERROR_CASE(MTLCommandBufferErrorOutOfMemory)
    MTL_COMMAND_ERROR_CASE(MTLCommandBufferErrorInvalidResource)

    MTL_COMMAND_ERROR_CASE(MTLCommandBufferErrorMemoryless)

    if (@available(macOS 12.0, *)) {
        MTL_COMMAND_ERROR_CASE(MTLCommandBufferErrorStackOverflow)
    }

    LOG(ERROR) << "Filament Metal unknown error.";

#undef MTL_COMMAND_ERROR_CASE
}

void submitPendingCommands(MetalContext* context) {
    if (context->pendingMetal4BufferUploads) {
        flushMetal4BufferUploads(*context);
    }
}

id<MTLTexture> getOrCreateEmptyTexture(MetalContext* context) {
    if (context->emptyTexture) {
        return context->emptyTexture;
    }

    MTLTextureDescriptor* textureDescriptor = [MTLTextureDescriptor new];
    textureDescriptor.pixelFormat = MTLPixelFormatBGRA8Unorm;
    textureDescriptor.width = 1;
    textureDescriptor.height = 1;
    // Metal 4 cannot use managed storage; this placeholder can be bound inside argument buffers.
    textureDescriptor.storageMode = MTLStorageModeShared;
    id<MTLTexture> texture = [context->device newTextureWithDescriptor:textureDescriptor];

    MTLRegion region = {
        { 0, 0, 0 },    // MTLOrigin
        { 1, 1, 1 }     // MTLSize
    };
    uint8_t imageData[4] = {0, 0, 0, 0};
    [texture replaceRegion:region mipmapLevel:0 withBytes:imageData bytesPerRow:4];

    context->emptyTexture = texture;

    return context->emptyTexture;
}

bool isInRenderPass(MetalContext* context) {
    return context->currentRenderPassEncoder != nil;
}

void MetalPushConstantBuffer::setPushConstant(PushConstantVariant value, uint8_t index) {
    if (mPushConstants.size() <= index) {
        mPushConstants.resize(index + 1);
        mDirty = true;
    }
    if (UTILS_LIKELY(mPushConstants[index] != value)) {
        mDirty = true;
        mPushConstants[index] = value;
    }
}

void MetalPushConstantBuffer::setBytes(FilamentMetal4RenderEncoder* encoder, ShaderStage stage) {
    constexpr size_t PUSH_CONSTANT_SIZE_BYTES = 4;

    static char buffer[MAX_PUSH_CONSTANT_COUNT * PUSH_CONSTANT_SIZE_BYTES];
    assert_invariant(mPushConstants.size() <= MAX_PUSH_CONSTANT_COUNT);

    size_t bufferSize = PUSH_CONSTANT_SIZE_BYTES * mPushConstants.size();
    for (size_t i = 0; i < mPushConstants.size(); i++) {
        const auto& constant = mPushConstants[i];
        std::visit(
                [i](auto arg) {
                    if constexpr (std::is_same_v<decltype(arg), bool>) {
                        // bool push constants are converted to uints in MSL.
                        // We must ensure we write all the bytes for boolean values to work
                        // correctly.
                        uint32_t boolAsUint = arg ? 0x00000001 : 0x00000000;
                        *(reinterpret_cast<uint32_t*>(buffer + PUSH_CONSTANT_SIZE_BYTES * i)) =
                                boolAsUint;
                    } else {
                        *(decltype(arg)*)(buffer + PUSH_CONSTANT_SIZE_BYTES * i) = arg;
                    }
                },
                constant);
    }

    switch (stage) {
        case ShaderStage::VERTEX:
            [encoder setVertexBytes:buffer
                                                          length:bufferSize
                                                         atIndex:PUSH_CONSTANT_BUFFER_INDEX];
            break;
        case ShaderStage::FRAGMENT:
            [encoder setFragmentBytes:buffer
                                                            length:bufferSize
                                                           atIndex:PUSH_CONSTANT_BUFFER_INDEX];
            break;
        case ShaderStage::COMPUTE:
            return;
    }

    mDirty = false;
}

std::vector<uint32_t> MetalPushConstantBuffer::getWords() const {
    std::vector<uint32_t> words(mPushConstants.size());
    for (size_t i = 0; i < mPushConstants.size(); ++i) {
        std::visit([&](auto value) {
            if constexpr (std::is_same_v<decltype(value), bool>) {
                words[i] = value ? 1u : 0u;
            } else {
                static_assert(sizeof(value) == sizeof(uint32_t));
                std::memcpy(&words[i], &value, sizeof(value));
            }
        }, mPushConstants[i]);
    }
    return words;
}

void MetalPushConstantBuffer::clear() {
    mPushConstants.clear();
    mDirty = false;
}

} // namespace backend
} // namespace filament
