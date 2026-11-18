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

#ifndef TNT_METAL4RENDERADAPTER_H
#define TNT_METAL4RENDERADAPTER_H

#include "Metal4CommandBatch.h"

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

// Owns a native render encoder and its argument tables, transient data, and residency.
@interface FilamentMetal4RenderEncoder : NSObject
@property (nonatomic, copy) NSString* label;
- (filament::backend::Metal4CommandBatch*)batch;
- (void)setViewport:(MTLViewport)viewport;
- (void)setScissorRect:(MTLScissorRect)rect;
- (void)setCullMode:(MTLCullMode)mode;
- (void)setFrontFacingWinding:(MTLWinding)winding;
- (void)setDepthClipMode:(MTLDepthClipMode)mode;
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp;
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back;
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline;
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state;
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setVertexBytes:(const void*)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setFragmentBytes:(const void*)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setFragmentTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index;
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index;
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances;
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)buffer
            indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances;
- (void)endEncoding;
@end

namespace filament::backend {

struct MetalContext;

// For drawable-backed passes the caller supplies the drawable and its layer-owned residency set.
FilamentMetal4RenderEncoder* createMetal4RenderEncoder(
        MetalContext& context, MTL4RenderPassDescriptor* descriptor,
        id<CAMetalDrawable> drawable, id<MTLResidencySet> drawableResidency) noexcept;

// Encodes into an existing batch without submitting it; safe for a worker-owned batch.
FilamentMetal4RenderEncoder* createMetal4BatchRenderEncoder(
        MetalContext& context, MTL4RenderPassDescriptor* descriptor,
        Metal4CommandBatch& batch) noexcept;

} // namespace filament::backend

#endif // TNT_METAL4RENDERADAPTER_H
