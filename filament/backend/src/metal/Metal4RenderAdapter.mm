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

#include "Metal4RenderAdapter.h"

#include "Metal4CommandBatch.h"
#include "MetalContext.h"
#include "MetalState.h"
#include "MetalUtils.h"

#include <utils/Panic.h>

#include <array>
#include <memory>

#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
using namespace filament::backend;

// This is deliberately not advertised as a complete MTLRenderCommandEncoder implementation.
// Only MetalDriver's known selector subset is bridged, while the underlying encoder is Metal 4.
API_AVAILABLE(macos(26.0), ios(26.0))
@interface FilamentMetal4HybridEncoder : NSObject
- (instancetype)initWithContext:(MetalContext*)context descriptor:(MTLRenderPassDescriptor*)descriptor
                        drawable:(id<CAMetalDrawable>)drawable
               drawableResidency:(id<MTLResidencySet>)drawableResidency
                   externalBatch:(Metal4CommandBatch*)externalBatch;
- (Metal4CommandBatch*)batch;
@end

@implementation FilamentMetal4HybridEncoder {
    MetalContext* _context;
    std::unique_ptr<Metal4CommandBatch> _ownedBatch;
    Metal4CommandBatch* _batch;
    std::unique_ptr<Metal4TransientBuffer> _transient;
    id<MTL4RenderCommandEncoder> _encoder;
    id<MTL4ArgumentTable> _vertexTable;
    id<MTL4ArgumentTable> _fragmentTable;
    id<MTLTexture> _drawableTexture;
    std::array<id<MTLBuffer>, 31> _vertexBuffers;
    std::array<id<MTLBuffer>, 31> _fragmentBuffers;
}

- (BOOL)addResource:(id<MTLResource>)resource {
    if (!resource) {
        return YES;
    }
    if (resource == _drawableTexture) {
        return YES;
    }
    if (_batch->isExternalAllocation(resource)) {
        return YES;
    }
    if (resource.storageMode == MTLStorageModeMemoryless) {
        return _batch->retainObject(resource);
    }
    if (resource.storageMode != MTLStorageModeShared &&
            resource.storageMode != MTLStorageModePrivate) {
        return NO;
    }
    return _batch->addAllocation(resource);
}

- (BOOL)addAttachment:(MTLRenderPassAttachmentDescriptor*)attachment {
    if ((attachment.texture && attachment.texture.framebufferOnly) ||
            (attachment.resolveTexture && attachment.resolveTexture.framebufferOnly)) {
        return NO;
    }
    return [self addResource:attachment.texture] && [self addResource:attachment.resolveTexture];
}

- (instancetype)initWithContext:(MetalContext*)context descriptor:(MTLRenderPassDescriptor*)descriptor
                        drawable:(id<CAMetalDrawable>)drawable
               drawableResidency:(id<MTLResidencySet>)drawableResidency
                   externalBatch:(Metal4CommandBatch*)externalBatch {
    self = [super init];
    if (!self) {
        return nil;
    }
    _context = context;
    if (externalBatch) {
        _batch = externalBatch;
    } else {
        id<MTL4CommandQueue> queue = context->hybridQueue;
        _ownedBatch = std::make_unique<Metal4CommandBatch>(context->device, queue);
        _batch = _ownedBatch.get();
    }
    if (!_batch || !*_batch) {
        return nil;
    }
    if (drawable) {
        if (!drawableResidency || !_batch->useResidencySet(drawableResidency) ||
                !_batch->retainObject(drawable)) {
            return nil;
        }
        _drawableTexture = drawable.texture;
    }
    MTL4RenderPassDescriptor* pass = [MTL4RenderPassDescriptor new];
    for (NSUInteger i = 0; i < MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT; i++) {
        MTLRenderPassColorAttachmentDescriptor* color = descriptor.colorAttachments[i];
        if (![self addAttachment:color]) {
            return nil;
        }
        pass.colorAttachments[i] = color;
    }
    if (![self addAttachment:descriptor.depthAttachment] ||
            ![self addAttachment:descriptor.stencilAttachment]) {
        return nil;
    }
    pass.depthAttachment = descriptor.depthAttachment;
    pass.stencilAttachment = descriptor.stencilAttachment;

    MTL4ArgumentTableDescriptor* tableDescriptor = [MTL4ArgumentTableDescriptor new];
    tableDescriptor.maxBufferBindCount = 31;
    // Filament material textures are in argument buffers; MetalBlitter uses direct slot 0.
    tableDescriptor.maxTextureBindCount = 1;
    tableDescriptor.maxSamplerStateBindCount = 1;
    tableDescriptor.initializeBindings = YES;
    NSError* error = nil;
    _vertexTable = [context->device newArgumentTableWithDescriptor:tableDescriptor error:&error];
    _fragmentTable = [context->device newArgumentTableWithDescriptor:tableDescriptor error:&error];
    if (!_vertexTable || !_fragmentTable) {
        return nil;
    }
    _batch->retainObject(_vertexTable);
    _batch->retainObject(_fragmentTable);
    // This is an allocation optimization, not a limit: overflow uses a dedicated buffer.
    _transient = std::make_unique<Metal4TransientBuffer>(context->device, 64 * 1024);
    _encoder = [_batch->getCommandBuffer() renderCommandEncoderWithDescriptor:pass];
    if (!_encoder) {
        return nil;
    }
    if (externalBatch) {
        [_encoder barrierAfterQueueStages:MTLStageAll
                             beforeStages:MTLStageVertex | MTLStageFragment
                        visibilityOptions:MTL4VisibilityOptionDevice];
    }
    [_encoder setArgumentTable:_vertexTable atStages:MTLRenderStageVertex];
    [_encoder setArgumentTable:_fragmentTable atStages:MTLRenderStageFragment];
    return self;
}

- (void)setLabel:(NSString*)label { _encoder.label = label; }
- (Metal4CommandBatch*)batch { return _batch; }
- (void)setViewport:(MTLViewport)viewport { [_encoder setViewport:viewport]; }
- (void)setScissorRect:(MTLScissorRect)rect { [_encoder setScissorRect:rect]; }
- (void)setCullMode:(MTLCullMode)mode { [_encoder setCullMode:mode]; }
- (void)setFrontFacingWinding:(MTLWinding)winding { [_encoder setFrontFacingWinding:winding]; }
- (void)setDepthClipMode:(MTLDepthClipMode)mode { [_encoder setDepthClipMode:mode]; }
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp {
    [_encoder setDepthBias:bias slopeScale:slope clamp:clamp];
}
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back {
    [_encoder setStencilFrontReferenceValue:front backReferenceValue:back];
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline {
    FILAMENT_CHECK_POSTCONDITION(_batch->retainObject(pipeline));
    [_encoder setRenderPipelineState:pipeline];
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state {
    if (state) {
        FILAMENT_CHECK_POSTCONDITION(_batch->retainObject(state));
    }
    [_encoder setDepthStencilState:state];
}

- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    FILAMENT_CHECK_PRECONDITION(index < _vertexBuffers.size());
    FILAMENT_CHECK_PRECONDITION(!buffer || offset <= buffer.length);
    FILAMENT_CHECK_POSTCONDITION([self addResource:buffer]);
    _vertexBuffers[index] = buffer;
    [_vertexTable setAddress:buffer ? buffer.gpuAddress + offset : 0 atIndex:index];
}
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    FILAMENT_CHECK_PRECONDITION(index < _fragmentBuffers.size());
    FILAMENT_CHECK_PRECONDITION(!buffer || offset <= buffer.length);
    FILAMENT_CHECK_POSTCONDITION([self addResource:buffer]);
    _fragmentBuffers[index] = buffer;
    [_fragmentTable setAddress:buffer ? buffer.gpuAddress + offset : 0 atIndex:index];
}
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    FILAMENT_CHECK_PRECONDITION(index < _vertexBuffers.size());
    [self setVertexBuffer:_vertexBuffers[index] offset:offset atIndex:index];
}
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    FILAMENT_CHECK_PRECONDITION(index < _fragmentBuffers.size());
    [self setFragmentBuffer:_fragmentBuffers[index] offset:offset atIndex:index];
}
- (void)setVertexBuffers:(const id<MTLBuffer>*)buffers offsets:(const NSUInteger*)offsets
              withRange:(NSRange)range {
    FILAMENT_CHECK_PRECONDITION(range.location <= _vertexBuffers.size() &&
            range.length <= _vertexBuffers.size() - range.location);
    for (NSUInteger i = 0; i < range.length; i++) {
        [self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}
- (void)setFragmentBuffers:(const id<MTLBuffer>*)buffers offsets:(const NSUInteger*)offsets
                withRange:(NSRange)range {
    FILAMENT_CHECK_PRECONDITION(range.location <= _fragmentBuffers.size() &&
            range.length <= _fragmentBuffers.size() - range.location);
    for (NSUInteger i = 0; i < range.length; i++) {
        [self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}
- (void)setBytes:(const void*)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
          vertex:(BOOL)vertex {
    NSUInteger offset = 0;
    id<MTLBuffer> buffer = nil;
    if (length && _transient->write(bytes, length, getUniformBufferOffsetAlignment(), offset)) {
        buffer = _transient->getBuffer();
    } else if (length) {
        buffer = [_context->device newBufferWithBytes:bytes length:length
                                              options:MTLResourceStorageModeShared];
        FILAMENT_CHECK_POSTCONDITION(buffer);
    }
    if (vertex) {
        [self setVertexBuffer:buffer offset:offset atIndex:index];
    } else {
        [self setFragmentBuffer:buffer offset:offset atIndex:index];
    }
}
- (void)setVertexBytes:(const void*)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    [self setBytes:bytes length:length atIndex:index vertex:YES];
}
- (void)setFragmentBytes:(const void*)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    [self setBytes:bytes length:length atIndex:index vertex:NO];
}
- (void)setFragmentTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    FILAMENT_CHECK_PRECONDITION(index == 0);
    FILAMENT_CHECK_POSTCONDITION([self addResource:texture]);
    [_fragmentTable setTexture:texture ? texture.gpuResourceID : MTLResourceID{} atIndex:index];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    FILAMENT_CHECK_PRECONDITION(index == 0);
    if (sampler) {
        FILAMENT_CHECK_POSTCONDITION(_batch->retainObject(sampler));
    }
    [_fragmentTable setSamplerState:sampler ? sampler.gpuResourceID : MTLResourceID{} atIndex:index];
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    FILAMENT_CHECK_POSTCONDITION([self addResource:resource])
            << "Metal 4 render cannot make resource resident; storage mode "
            << (resource ? (unsigned) resource.storageMode : 0);
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage
             stages:(MTLRenderStages)stages {
    [self useResource:resource usage:usage];
}
- (void)useResources:(const id<MTLResource>*)resources count:(NSUInteger)count
               usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; i++) {
        [self useResource:resources[i] usage:usage];
    }
}
- (void)useResources:(const id<MTLResource>*)resources count:(NSUInteger)count
               usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    [self useResources:resources count:count usage:usage];
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances {
    [_encoder drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instances];
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count {
    [_encoder drawPrimitives:type vertexStart:start vertexCount:count];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)buffer
            indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances {
    FILAMENT_CHECK_PRECONDITION(buffer && offset <= buffer.length);
    FILAMENT_CHECK_POSTCONDITION([self addResource:buffer]);
    [_encoder drawIndexedPrimitives:type indexCount:count indexType:indexType
                       indexBuffer:buffer.gpuAddress + offset
                 indexBufferLength:buffer.length - offset instanceCount:instances];
}
- (void)endEncoding {
    [_encoder endEncoding];
    if (_ownedBatch) {
        FILAMENT_CHECK_POSTCONDITION(submitMetal4HybridBatch(*_context, *_batch, @"offscreen render"));
    }
}
@end

namespace filament::backend {

id<MTLRenderCommandEncoder> createMetal4HybridRenderEncoder(
        MetalContext& context, MTLRenderPassDescriptor* descriptor,
        id<CAMetalDrawable> drawable, id<MTLResidencySet> drawableResidency) noexcept {
    if (!context.hybridQueue || !context.hybridEvent || context.hybridEventValue > UINT64_MAX - 2) {
        return nil;
    }
    FilamentMetal4HybridEncoder* adapter =
            [[FilamentMetal4HybridEncoder alloc] initWithContext:&context descriptor:descriptor
                                                            drawable:drawable
                                                   drawableResidency:drawableResidency
                                                       externalBatch:nullptr];
    return (id<MTLRenderCommandEncoder>) adapter;
}

id<MTLRenderCommandEncoder> createMetal4BatchRenderEncoder(
        MetalContext& context, MTLRenderPassDescriptor* descriptor,
        Metal4CommandBatch& batch) noexcept {
    FilamentMetal4HybridEncoder* adapter =
            [[FilamentMetal4HybridEncoder alloc] initWithContext:&context descriptor:descriptor
                                                            drawable:nil
                                                   drawableResidency:nil
                                                       externalBatch:&batch];
    return (id<MTLRenderCommandEncoder>) adapter;
}

Metal4CommandBatch* getMetal4RenderBatch(id<MTLRenderCommandEncoder> encoder) noexcept {
    if ([(id) encoder isKindOfClass:[FilamentMetal4HybridEncoder class]]) {
        return [(FilamentMetal4HybridEncoder*) (id) encoder batch];
    }
    return nullptr;
}

} // namespace filament::backend
#endif
