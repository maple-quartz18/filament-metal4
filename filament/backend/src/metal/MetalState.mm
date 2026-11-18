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

#include "MetalState.h"

#include "Metal4RenderAdapter.h"
#include "MetalEnums.h"

#include <utils/Logger.h>
#include <utils/Panic.h>

#include <cstring>

namespace filament {
namespace backend {

API_AVAILABLE(macos(26.0), ios(26.0))
static id<MTLRenderPipelineState> createMetal4RenderPipeline(const MetalPipelineState& state) {
    MTL4RenderPipelineDescriptor* descriptor = [MTL4RenderPipelineDescriptor new];
    descriptor.vertexFunctionDescriptor = state.metal4VertexFunction;
    descriptor.fragmentFunctionDescriptor = state.metal4FragmentFunction;
    FILAMENT_CHECK_POSTCONDITION(descriptor.vertexFunctionDescriptor &&
            descriptor.fragmentFunctionDescriptor);

    MTLVertexDescriptor* vertex = [MTLVertexDescriptor vertexDescriptor];
    for (uint32_t i = 0; i < MAX_VERTEX_ATTRIBUTE_COUNT; ++i) {
        const auto& attribute = state.vertexDescription.attributes[i];
        if (attribute.format > MTLVertexFormatInvalid) {
            vertex.attributes[i].format = attribute.format;
            vertex.attributes[i].bufferIndex = attribute.buffer;
            vertex.attributes[i].offset = attribute.offset;
        }
    }
    for (uint32_t i = 0; i < LOGICAL_VERTEX_BUFFER_COUNT; ++i) {
        const auto& layout = state.vertexDescription.layouts[i];
        if (layout.stride > 0) {
            vertex.layouts[i].stride = layout.stride;
            vertex.layouts[i].stepFunction = layout.step;
            if (layout.step == MTLVertexStepFunctionConstant) {
                vertex.layouts[i].stepRate = 0;
            }
        }
    }
    descriptor.vertexDescriptor = vertex;
    for (size_t i = 0; i < MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT; ++i) {
        if (state.colorAttachmentPixelFormat[i] == MTLPixelFormatInvalid) {
            continue;
        }
        auto* color = descriptor.colorAttachments[i];
        color.pixelFormat = state.colorAttachmentPixelFormat[i];
        color.writeMask = state.colorWrite ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
        const auto& bs = state.blendState;
        color.blendingState = bs.blendingEnabled ? MTL4BlendStateEnabled : MTL4BlendStateDisabled;
        color.alphaBlendOperation = bs.alphaBlendOperation;
        color.rgbBlendOperation = bs.rgbBlendOperation;
        color.destinationAlphaBlendFactor = bs.destinationAlphaBlendFactor;
        color.destinationRGBBlendFactor = bs.destinationRGBBlendFactor;
        color.sourceAlphaBlendFactor = bs.sourceAlphaBlendFactor;
        color.sourceRGBBlendFactor = bs.sourceRGBBlendFactor;
    }
    descriptor.rasterSampleCount = state.sampleCount;
    descriptor.alphaToCoverageState = state.alphaToCoverage ?
            MTL4AlphaToCoverageStateEnabled : MTL4AlphaToCoverageStateDisabled;
    NSError* error = nil;
    id<MTL4Compiler> compiler = state.metal4Compiler;
    id<MTLRenderPipelineState> pipeline =
            [compiler newRenderPipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error];
    FILAMENT_CHECK_POSTCONDITION(pipeline)
            << "Could not create Metal 4 render pipeline: "
            << (error ? error.localizedDescription.UTF8String : "unknown error");
    return pipeline;
}

id<MTLRenderPipelineState> PipelineStateCreator::operator()(id<MTLDevice> device,
        const MetalPipelineState& state) noexcept {
    FILAMENT_CHECK_POSTCONDITION(state.metal4Compiler);
    return createMetal4RenderPipeline(state);
}

id<MTLDepthStencilState> DepthStateCreator::operator()(id<MTLDevice> device,
        const DepthStencilState& state) noexcept {
    MTLDepthStencilDescriptor* depthStencilDescriptor = [MTLDepthStencilDescriptor new];
    depthStencilDescriptor.depthCompareFunction = state.depthCompare;
    depthStencilDescriptor.depthWriteEnabled = BOOL(state.depthWriteEnabled);

    // Front-facing stencil.
    MTLStencilDescriptor* frontStencilDescriptor = [MTLStencilDescriptor new];
    frontStencilDescriptor.stencilCompareFunction = state.front.stencilCompare;
    frontStencilDescriptor.stencilFailureOperation = state.front.stencilOperationStencilFail;
    frontStencilDescriptor.depthFailureOperation = state.front.stencilOperationDepthFail;
    frontStencilDescriptor.depthStencilPassOperation = state.front.stencilOperationDepthStencilPass;
    frontStencilDescriptor.readMask = state.front.readMask;
    frontStencilDescriptor.writeMask = state.stencilWriteEnabled ? state.front.writeMask : 0x0;
    depthStencilDescriptor.frontFaceStencil = frontStencilDescriptor;

    // Back-facing stencil.
    MTLStencilDescriptor* backStencilDescriptor = [MTLStencilDescriptor new];
    backStencilDescriptor.stencilCompareFunction = state.back.stencilCompare;
    backStencilDescriptor.stencilFailureOperation = state.back.stencilOperationStencilFail;
    backStencilDescriptor.depthFailureOperation = state.back.stencilOperationDepthFail;
    backStencilDescriptor.depthStencilPassOperation = state.back.stencilOperationDepthStencilPass;
    backStencilDescriptor.readMask = state.back.readMask;
    backStencilDescriptor.writeMask = state.stencilWriteEnabled ? state.back.writeMask : 0x0;
    depthStencilDescriptor.backFaceStencil = backStencilDescriptor;

    return [device newDepthStencilStateWithDescriptor:depthStencilDescriptor];
}

id<MTLSamplerState> SamplerStateCreator::operator()(id<MTLDevice> device,
        const SamplerState& state) noexcept {
    SamplerParams params = state.samplerParams;
    MTLSamplerDescriptor* samplerDescriptor = [MTLSamplerDescriptor new];
    samplerDescriptor.minFilter = getFilter(params.filterMin);
    samplerDescriptor.magFilter = getFilter(params.filterMag);
    samplerDescriptor.mipFilter = getMipFilter(params.filterMin);
    samplerDescriptor.sAddressMode = getAddressMode(params.wrapS);
    samplerDescriptor.tAddressMode = getAddressMode(params.wrapT);
    samplerDescriptor.rAddressMode = getAddressMode(params.wrapR);
    samplerDescriptor.maxAnisotropy = 1u << params.anisotropyLog2;
    samplerDescriptor.compareFunction =
            params.compareMode == SamplerCompareMode::NONE ?
                MTLCompareFunctionNever : getCompareFunction(params.compareFunc);
    samplerDescriptor.supportArgumentBuffers = YES;

    return [device newSamplerStateWithDescriptor:samplerDescriptor];
}

id<MTLArgumentEncoder> ArgumentEncoderCreator::operator()(id<MTLDevice> device,
        const ArgumentEncoderState &state) noexcept {
    const auto& textureTypes = state.textureTypes;
    const auto& textureCount = textureTypes.size();
    const auto& bufferCount = state.bufferCount;
    assert_invariant(textureCount > 0);

    // Metal has separate data types for textures versus samplers, so the argument buffer layout
    // alternates between texture and sampler, i.e.:
    // buffer0
    // buffer1
    // textureA
    // samplerA
    // textureB
    // samplerB
    // etc
    NSMutableArray<MTLArgumentDescriptor*>* arguments =
            [NSMutableArray arrayWithCapacity:(bufferCount + textureCount * 2)];
    size_t i = 0;
    for (size_t j = 0; j < bufferCount; j++) {
        MTLArgumentDescriptor* bufferArgument = [MTLArgumentDescriptor argumentDescriptor];
        bufferArgument.index = i++;
        bufferArgument.dataType = MTLDataTypePointer;
        bufferArgument.access = MTLBindingAccessReadOnly;
        [arguments addObject:bufferArgument];
    }

    for (size_t j = 0; j < textureCount; j++) {
        MTLArgumentDescriptor* textureArgument = [MTLArgumentDescriptor argumentDescriptor];
        textureArgument.index = i++;
        textureArgument.dataType = MTLDataTypeTexture;
        textureArgument.textureType = textureTypes[j];
        textureArgument.access = MTLBindingAccessReadOnly;
        [arguments addObject:textureArgument];

        MTLArgumentDescriptor* samplerArgument = [MTLArgumentDescriptor argumentDescriptor];
        samplerArgument.index = i++;
        samplerArgument.dataType = MTLDataTypeSampler;
        samplerArgument.access = MTLBindingAccessReadOnly;
        [arguments addObject:samplerArgument];
    }

    return [device newArgumentEncoderWithArguments:arguments];
}

Metal4TransientBuffer::Metal4TransientBuffer(id<MTLDevice> device, NSUInteger capacity)
        : mCapacity(capacity) {
    if (device && capacity) {
        mBuffer = [device newBufferWithLength:capacity options:MTLResourceStorageModeShared];
    }
}

bool Metal4TransientBuffer::write(const void* bytes, NSUInteger size, NSUInteger alignment,
        NSUInteger& offset) noexcept {
    if (!mBuffer || !bytes || !size || !alignment || (alignment & (alignment - 1))) {
        return false;
    }
    const NSUInteger padding = (alignment - (mOffset & (alignment - 1))) & (alignment - 1);
    if (padding > mCapacity - mOffset || size > mCapacity - mOffset - padding) {
        return false;
    }
    const NSUInteger alignedOffset = mOffset + padding;
    std::memcpy(static_cast<uint8_t*>(mBuffer.contents) + alignedOffset, bytes, size);
    mOffset = alignedOffset + size;
    offset = alignedOffset;
    return true;
}

template <NSUInteger N, ShaderStage stage>
void MetalBufferBindings<N, stage>::setBuffer(const id<MTLBuffer> buffer, NSUInteger offset, NSUInteger index) {
    assert_invariant(index < N);

    if (mBuffers[index] != buffer) {
        mBuffers[index] = buffer;
        mDirtyBuffers.set(index);
    }

    if (mOffsets[index] != offset) {
        mOffsets[index] = offset;
        mDirtyOffsets.set(index);
    }
}

template <NSUInteger N, ShaderStage stage>
void MetalBufferBindings<N, stage>::bindBuffers(
        FilamentMetal4RenderEncoder* encoder, NSUInteger startIndex) {
    if (mDirtyBuffers.none() && mDirtyOffsets.none()) {
        return;
    }

    utils::bitset8 onlyOffsetDirty = mDirtyOffsets & ~mDirtyBuffers;
    onlyOffsetDirty.forEachSetBit([&](size_t i) {
        if constexpr (stage == ShaderStage::VERTEX) {
            [encoder setVertexBufferOffset:mOffsets[i]
                                                                atIndex:i + startIndex];
        } else if constexpr (stage == ShaderStage::FRAGMENT) {
            [encoder setFragmentBufferOffset:mOffsets[i]
                                                                  atIndex:i + startIndex];
        }
    });
    mDirtyOffsets.reset();

    mDirtyBuffers.forEachSetBit([&](size_t i) {
        if constexpr (stage == ShaderStage::VERTEX) {
            [encoder setVertexBuffer:mBuffers[i]
                                                           offset:mOffsets[i]
                                                          atIndex:i + startIndex];
        } else if constexpr (stage == ShaderStage::FRAGMENT) {
            [encoder setFragmentBuffer:mBuffers[i]
                                                             offset:mOffsets[i]
                                                            atIndex:i + startIndex];
        }
    });
    mDirtyBuffers.reset();
}

template <NSUInteger N, ShaderStage stage>
void MetalBufferBindings<N, stage>::bindArgumentTable(
        id<MTL4ArgumentTable> table, NSUInteger startIndex) {
    // Tables can differ across encoders, so initialize every slot.
    for (NSUInteger i = 0; i < N; ++i) {
        id<MTLBuffer> buffer = mBuffers[i];
        [table setAddress:buffer ? buffer.gpuAddress + mOffsets[i] : 0 atIndex:startIndex + i];
    }
}

template class MetalBufferBindings<MAX_DESCRIPTOR_SET_COUNT, ShaderStage::VERTEX>;
template class MetalBufferBindings<MAX_DESCRIPTOR_SET_COUNT, ShaderStage::FRAGMENT>;
template class MetalBufferBindings<MAX_DESCRIPTOR_SET_COUNT, ShaderStage::COMPUTE>;

} // namespace backend
} // namespace filament
