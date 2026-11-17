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

#include "MetalBlitter.h"

#include "Metal4CommandBatch.h"
#include "Metal4RenderAdapter.h"
#include "MetalContext.h"
#include "MetalEnums.h"
#include "MetalUtils.h"

#include <utils/Logger.h>
#include <utils/Mutex.h>
#include <utils/Panic.h>

namespace filament::backend {

static const char* functionLibrary = R"(
#include <metal_stdlib>
#include <simd/simd.h>

#define CAT(a,b) a##b
#define FORMAT_4(x) CAT(x, 4)

using namespace metal;

struct VertexOut
{
    float4 position [[position]];
};

struct FragmentOut
{
    FORMAT_4(OUTPUT_FORMAT) color [[color(0)]];
};

vertex VertexOut
blitterVertex(uint vid [[vertex_id]],
              constant float2* vertices [[buffer(0)]])
{
    VertexOut out = {};
    out.position = float4(vertices[vid], 0.0, 1.0);
    return out;
}

struct FragmentArgs {
    uint8_t lod;
    uint32_t depthPlane;
    float2 scale;
    float2 dstOffset;
    float2 srcOffset;
};

fragment FragmentOut
blitterFrag(VertexOut in [[stage_in]],
            sampler sourceSampler [[sampler(0)]],

#ifdef MSAA_COLOR_SOURCE
            texture2d_ms<float, access::read> sourceColor [[texture(0)]],
#elif SOURCES_3D
            texture3d<float, access::sample> sourceColor [[texture(0)]],
#else
            texture2d<INPUT_FORMAT, access::sample> sourceColor [[texture(0)]],
#endif  // MSAA_COLOR_SOURCE

            constant FragmentArgs* args [[buffer(0)]])
{
    FragmentOut out = {};

    // These coordinates match the Vulkan vkCmdBlitImage spec:
    // https://www.khronos.org/registry/vulkan/specs/1.2-extensions/man/html/vkCmdBlitImage.html
    float2 uvbase = in.position.xy; // unnormalized coordinates at center of texel: (1.5, 2.5, etc)
    float2 uvoffset = uvbase - args->dstOffset;
    float2 uvscaled = uvoffset * args->scale;
    float2 uv = uvscaled + args->srcOffset;

#ifdef MSAA_COLOR_SOURCE
    out.color = float4(0.0);
    for (uint s = 0; s < sourceColor.get_num_samples(); s++) {
        out.color += sourceColor.read(static_cast<uint2>(uv), s);
    }
    out.color /= sourceColor.get_num_samples();
#elif SOURCES_3D
    float2 uvnorm = uv / float2(sourceColor.get_width(args->lod), sourceColor.get_height(args->lod));
    float3 coords = float3(uvnorm, (static_cast<float>(args->depthPlane) + 0.5) /
            sourceColor.get_depth(args->lod));
    out.color += sourceColor.sample(sourceSampler, coords, level(args->lod));
#else
    float2 uvnorm = uv / float2(sourceColor.get_width(args->lod), sourceColor.get_height(args->lod));
    out.color += sourceColor.sample(sourceSampler, uvnorm, level(args->lod));
#endif  // MSAA_COLOR_SOURCE

    return out;
}
)";


template<typename T>
inline bool MTLSizeEqual(T a, T b) noexcept {
    return (a.width == b.width && a.height == b.height && a.depth == b.depth);
}

MetalBlitter::MetalBlitter(MetalContext& context) noexcept : mContext(context) { }

void MetalBlitter::blit(id<MTLCommandBuffer> cmdBuffer, const BlitArgs& args, const char* label) {
    FILAMENT_CHECK_PRECONDITION(args.source.region.size.depth == args.destination.region.size.depth)
            << "Blitting requires the source and destination regions to have the same depth.";

    // Determine if the blit for color or depth are eligible to use a MTLBlitCommandEncoder.
    // blitFastPath returns true upon success.
    // blitFastPath fails if either the format or sampleCount don't match (i.e. resolve)
    if (blitFastPath(cmdBuffer, args, label)) {
        return;
    }

    FILAMENT_CHECK_PRECONDITION(!isMetalFormatDepth(args.source.texture.pixelFormat) &&
                                !isMetalFormatDepth(args.destination.texture.pixelFormat))
            << "MetalBlitter slow path does not support depth formats. Fast path failed due to "
               "mismatch: "
            << "sampleCount (src=" << args.source.texture.sampleCount
            << ", dst=" << args.destination.texture.sampleCount << "), "
            << "pixelFormat (src=" << (uint32_t) args.source.texture.pixelFormat
            << ", dst=" << (uint32_t) args.destination.texture.pixelFormat << "), "
            << "region size (src=" << args.source.region.size.width << "x"
            << args.source.region.size.height << "x" << args.source.region.size.depth
            << ", dst=" << args.destination.region.size.width << "x"
            << args.destination.region.size.height << "x" << args.destination.region.size.depth
            << ").";

    // If we end-up here, it means that either:
    // - we're resolving a color texture
    // - src/dest formats didn't match, or we're scaling -- this can only happen with the legacy
    //   blit() path and implies that the format is not depth.
    // note: in the future we will support a fast-path resolve

    UTILS_UNUSED_IN_RELEASE
    const bool destinationIsMultisample =
            args.destination.texture.textureType == MTLTextureType2DMultisample;

    assert_invariant(!destinationIsMultisample);
    assert_invariant((args.destination.texture.usage & MTLTextureUsageRenderTarget));
    blitSlowPath(cmdBuffer, args, label);
}

bool MetalBlitter::blitFastPath(id<MTLCommandBuffer> cmdBuffer,
        const BlitArgs& args, const char* label) {

    if (args.source.texture.sampleCount == args.destination.texture.sampleCount &&
        args.source.texture.pixelFormat == args.destination.texture.pixelFormat &&
        MTLSizeEqual(args.source.region.size, args.destination.region.size)) {

#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
        // nil is reserved for the driver-thread call. Worker and drawable paths keep their
        // original command buffer and cannot be moved across queues here.
        if (!cmdBuffer && mContext.hybridBlits && mContext.hybridQueue) {
            if (@available(macOS 26.0, iOS 26.0, tvOS 26.0, *)) {
                id<MTLTexture> source = args.source.texture;
                id<MTLTexture> destination = args.destination.texture;
                if ((args.source.drawable || source.storageMode == MTLStorageModeShared ||
                            source.storageMode == MTLStorageModePrivate) &&
                        (args.destination.drawable ||
                            destination.storageMode == MTLStorageModeShared ||
                            destination.storageMode == MTLStorageModePrivate) &&
                        !source.framebufferOnly && !destination.framebufferOnly) {
                    id<MTL4CommandQueue> queue = mContext.hybridQueue;
                    Metal4CommandBatch batch(mContext.device, queue);
                    auto addAttachment = [&](const BlitArgs::Attachment& attachment) {
                        if (attachment.drawable) {
                            return attachment.drawableResidency &&
                                    batch.useExternalAllocation(attachment.texture,
                                            attachment.drawableResidency) &&
                                    batch.retainObject(attachment.drawable);
                        }
                        return batch.addAllocation(attachment.texture);
                    };
                    if (batch && addAttachment(args.source) && addAttachment(args.destination) &&
                            (!args.source.lifetime || batch.retainSharedObject(args.source.lifetime)) &&
                            (!args.destination.lifetime ||
                                    batch.retainSharedObject(args.destination.lifetime))) {
                        id<MTL4ComputeCommandEncoder> encoder =
                                [batch.getCommandBuffer() computeCommandEncoder];
                        if (encoder) {
                            [encoder copyFromTexture:source
                                         sourceSlice:args.source.slice
                                         sourceLevel:args.source.level
                                        sourceOrigin:args.source.region.origin
                                          sourceSize:args.source.region.size
                                           toTexture:destination
                                    destinationSlice:args.destination.slice
                                    destinationLevel:args.destination.level
                                   destinationOrigin:args.destination.region.origin];
                            [encoder endEncoding];
                            if (submitMetal4HybridBatch(mContext, batch, @"texture blit")) {
                                if (!mContext.hybridBlitLogged) {
                                    LOG(INFO) << "Metal: submitted first Metal 4 texture blit.";
                                    mContext.hybridBlitLogged = true;
                                }
                                return true;
                            }
                        }
                    }
                }
            }
        }
#endif
        if (!cmdBuffer) {
            cmdBuffer = getPendingCommandBuffer(&mContext);
        }
#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
        logHybridMetal3Fallback(&mContext, HYBRID_FALLBACK_BLIT, "texture blit");
#endif
        if (args.source.lifetime || args.destination.lifetime) {
            auto sourceLifetime = args.source.lifetime;
            auto destinationLifetime = args.destination.lifetime;
            [cmdBuffer addCompletedHandler:^(id<MTLCommandBuffer>) {
                (void) sourceLifetime;
                (void) destinationLifetime;
            }];
        }
        id<MTLBlitCommandEncoder> const blitEncoder = [cmdBuffer blitCommandEncoder];
        blitEncoder.label = @(label);
        [blitEncoder copyFromTexture:args.source.texture
                         sourceSlice:args.source.slice
                         sourceLevel:args.source.level
                        sourceOrigin:args.source.region.origin
                          sourceSize:args.source.region.size
                           toTexture:args.destination.texture
                    destinationSlice:args.destination.slice
                    destinationLevel:args.destination.level
                   destinationOrigin:args.destination.region.origin];
        [blitEncoder endEncoding];

        return true;
    }
    return false;
}

void MetalBlitter::blitSlowPath(id<MTLCommandBuffer> cmdBuffer,
        const BlitArgs& args, const char* label) {
    // scaling in any dimension is not allowed
    assert_invariant(args.source.region.size.depth == args.destination.region.size.depth);
    // we're always blitting a single plane
    uint32_t depthPlaneSource = args.source.region.origin.z;
    uint32_t depthPlaneDest = args.destination.region.origin.z;
    for (NSUInteger d = 0; d < args.source.region.size.depth; d++) {
        blitDepthPlane(cmdBuffer, args,
                depthPlaneSource++, depthPlaneDest++, label);
    }
}

#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
bool MetalBlitter::encodeMetal4Blit(
        Metal4CommandBatch& batch, const BlitArgs& args, const char* label) {
    if (!batch || !args.source.texture || !args.destination.texture ||
            args.source.region.size.depth != args.destination.region.size.depth ||
            isMetalFormatDepth(args.source.texture.pixelFormat) ||
            isMetalFormatDepth(args.destination.texture.pixelFormat) ||
            args.destination.texture.textureType == MTLTextureType2DMultisample ||
            !(args.destination.texture.usage & MTLTextureUsageRenderTarget)) {
        return false;
    }
    uint32_t sourceDepth = args.source.region.origin.z;
    uint32_t destinationDepth = args.destination.region.origin.z;
    for (NSUInteger i = 0; i < args.source.region.size.depth; ++i) {
        blitDepthPlane(nil, args, sourceDepth++, destinationDepth++, label, &batch);
    }
    return true;
}
#endif

void MetalBlitter::blitDepthPlane(id<MTLCommandBuffer> cmdBuffer, const BlitArgs& args,
        uint32_t depthPlaneSource, uint32_t depthPlaneDest, const char* label,
        void* externalBatch) {

    MTLRenderPassDescriptor* const descriptor = [MTLRenderPassDescriptor renderPassDescriptor];

    setupAttachment(descriptor.colorAttachments[0], args, depthPlaneDest);

    id<MTLRenderCommandEncoder> encoder = nil;
#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
    if (externalBatch) {
        if (@available(macOS 26.0, iOS 26.0, tvOS 26.0, *)) {
            encoder = createMetal4BatchRenderEncoder(
                    mContext, descriptor, *static_cast<Metal4CommandBatch*>(externalBatch));
            FILAMENT_CHECK_POSTCONDITION(encoder) << "Could not encode Metal 4 batch blit.";
        }
    }
    if (!encoder && !cmdBuffer && mContext.hybridBlits && mContext.hybridQueue) {
        if (@available(macOS 26.0, iOS 26.0, tvOS 26.0, *)) {
            id<MTLTexture> source = args.source.texture;
            if ((args.source.drawable || source.storageMode == MTLStorageModeShared ||
                         source.storageMode == MTLStorageModePrivate) && !source.framebufferOnly) {
                encoder = createMetal4HybridRenderEncoder(mContext, descriptor,
                        args.destination.drawable, args.destination.drawableResidency);
                if (encoder && !mContext.hybridBlitLogged) {
                    LOG(INFO) << "Metal: encoding first Metal 4 render blit.";
                    mContext.hybridBlitLogged = true;
                }
            }
        }
    }
#else
    (void) externalBatch;
#endif
    if (!encoder) {
        FILAMENT_CHECK_PRECONDITION(!mContext.pureMetal4)
                << "Strict Metal 4 could not create the render blit encoder for " << label << ".";
        if (!cmdBuffer) {
            cmdBuffer = getPendingCommandBuffer(&mContext);
        }
        encoder = [cmdBuffer renderCommandEncoderWithDescriptor:descriptor];
    }
    bool retainedByMetal4 = false;
#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
    if (@available(macOS 26.0, iOS 26.0, tvOS 26.0, *)) {
        if (Metal4CommandBatch* batch = getMetal4RenderBatch(encoder)) {
            if (args.source.drawable) {
                FILAMENT_CHECK_POSTCONDITION(args.source.drawableResidency &&
                        batch->useExternalAllocation(args.source.texture,
                                args.source.drawableResidency) &&
                        batch->retainObject(args.source.drawable));
            }
            if (args.source.lifetime) {
                FILAMENT_CHECK_POSTCONDITION(batch->retainSharedObject(args.source.lifetime));
            }
            if (args.destination.lifetime) {
                FILAMENT_CHECK_POSTCONDITION(batch->retainSharedObject(args.destination.lifetime));
            }
            retainedByMetal4 = true;
        }
    }
#endif
    if (!retainedByMetal4 && (args.source.lifetime || args.destination.lifetime)) {
        auto sourceLifetime = args.source.lifetime;
        auto destinationLifetime = args.destination.lifetime;
        [cmdBuffer addCompletedHandler:^(id<MTLCommandBuffer>) {
            (void) sourceLifetime;
            (void) destinationLifetime;
        }];
    }
    encoder.label = @(label);


    auto getDataFormat = [](MTLPixelFormat format) {
        if (isMetalFormatUnsignedInteger(format)) {
            return BlitFunctionKey::DataFormat::UINT;
        } else if (isMetalFormatSignedInteger(format)) {
            return BlitFunctionKey::DataFormat::INT;
        }
        return BlitFunctionKey::DataFormat::FLOAT;
    };
    BlitFunctionKey key{};
    key.msaaColorSource = args.source.texture.textureType == MTLTextureType2DMultisample;
    key.sources3D       = args.source.texture.textureType == MTLTextureType3D;
    key.inputFormat     = getDataFormat(args.source.texture.pixelFormat);
    key.outputFormat    = getDataFormat(args.destination.texture.pixelFormat);
    const BlitShader fragment = getBlitFragmentFunction(key);
    const BlitShader vertex = getBlitVertexFunction();
    id metal4Compiler = nil;
#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
    metal4Compiler = mContext.metal4Compiler;
#endif

    MetalPipelineState const pipelineState {
        .vertexFunction = vertex.function,
        .fragmentFunction = fragment.function,
        .metal4Compiler = metal4Compiler,
        .metal4VertexFunction = vertex.metal4Descriptor,
        .metal4FragmentFunction = fragment.metal4Descriptor,
        .vertexDescription = {},
        .colorAttachmentPixelFormat = {
            args.destination.texture.pixelFormat,
            MTLPixelFormatInvalid,
            MTLPixelFormatInvalid,
            MTLPixelFormatInvalid,
            MTLPixelFormatInvalid,
            MTLPixelFormatInvalid,
            MTLPixelFormatInvalid,
            MTLPixelFormatInvalid
        },
        .depthAttachmentPixelFormat = MTLPixelFormatInvalid,
        .sampleCount = 1,
        .blendState = {}
    };
    id<MTLRenderPipelineState> const pipeline =
            mContext.pipelineStateCache.getOrCreateState(pipelineState);
    [encoder setRenderPipelineState:pipeline];

    // For texture arrays, create a view of the texture at the given slice (layer).

    id<MTLTexture> srcTextureColor = args.source.texture;
    if (srcTextureColor && srcTextureColor.textureType == MTLTextureType2DArray) {
        srcTextureColor = createTextureViewWithSingleSlice(srcTextureColor, args.source.slice);
    }
    [encoder setFragmentTexture:srcTextureColor atIndex:0];

    SamplerMinFilter filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST;
    if (args.filter == SamplerMagFilter::NEAREST) {
        filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST;
    } else if (args.filter == SamplerMagFilter::LINEAR) {
        filterMin = SamplerMinFilter::LINEAR_MIPMAP_NEAREST;
    }

    SamplerState const s {
        .samplerParams = {
            .filterMag = args.filter,
            .filterMin = filterMin
        }
    };
    id<MTLSamplerState> const sampler = mContext.samplerStateCache.getOrCreateState(s);
    [encoder setFragmentSamplerState:sampler atIndex:0];

    MTLViewport viewport;
    viewport.originX = args.destination.region.origin.x;
    viewport.originY = args.destination.region.origin.y;
    viewport.height = args.destination.region.size.height;
    viewport.width = args.destination.region.size.width;
    viewport.znear = 0.0;
    viewport.zfar = 1.0;
    [encoder setViewport:viewport];

    DepthStencilState const depthStencilState {
        .depthCompare = MTLCompareFunctionAlways,
        .depthWriteEnabled = false
    };
    id<MTLDepthStencilState> const depthStencil =
            mContext.depthStencilStateCache.getOrCreateState(depthStencilState);
    [encoder setDepthStencilState:depthStencil];

    // We blit by rendering a single triangle that covers the entire viewport.
    const math::float2 vertices[3] = {
        { -1.0f, -1.0f },
        { -1.0f,  3.0f },
        {  3.0f, -1.0f },
    };

    struct FragmentArgs {
        uint8_t lod;
        uint32_t depthPlane;
        math::float2 scale;
        math::float2 dstOffset;
        math::float2 srcOffset;
    };

    const auto& sourceRegion = args.source.region;
    const auto& destinationRegion = args.destination.region;
    FragmentArgs fargs = {
            .lod = args.source.level,
            .depthPlane = static_cast<uint32_t>(depthPlaneSource),
            .scale = { static_cast<float>(sourceRegion.size.width) / args.destination.region.size.width,
                       static_cast<float>(sourceRegion.size.height) / args.destination.region.size.height },
            .dstOffset = { destinationRegion.origin.x, destinationRegion.origin.y },
            .srcOffset = { sourceRegion.origin.x, sourceRegion.origin.y }
    };

    [encoder setVertexBytes:vertices length:(sizeof(math::float2) * 3) atIndex:0];
    [encoder setFragmentBytes:&fargs length:sizeof(FragmentArgs) atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
}

void MetalBlitter::shutdown() noexcept {
    utils::LockGuard const lock(mLock);
    mBlitFunctions.clear();
    mVertexFunction = {};
}

void MetalBlitter::setupAttachment(MTLRenderPassAttachmentDescriptor* descriptor,
        const BlitArgs& args, uint32_t depthPlane) {
    descriptor.texture = args.destination.texture;
    descriptor.level = args.destination.level;
    descriptor.slice = args.destination.slice;
    descriptor.depthPlane = depthPlane;
    descriptor.loadAction = MTLLoadActionLoad;
    // We don't need to load the contents of the attachment if we're blitting over all of it.
    if (args.destinationIsFullAttachment()) {
        descriptor.loadAction = MTLLoadActionDontCare;
    }
    descriptor.storeAction = MTLStoreActionStore;
}

MetalBlitter::BlitShader MetalBlitter::compileFragmentFunction(BlitFunctionKey key) const {
    MTLCompileOptions* const options = [MTLCompileOptions new];
    NSMutableDictionary* const macros = [NSMutableDictionary dictionary];
    if (key.msaaColorSource) {
        macros[@"MSAA_COLOR_SOURCE"] = @"1";
    }
    if (key.sources3D) {
        macros[@"SOURCES_3D"] = @"1";
    }
    auto getDataFormatString = [](BlitFunctionKey::DataFormat f) {
        switch (f) {
            case BlitFunctionKey::DataFormat::FLOAT:
                return @"float";
            case BlitFunctionKey::DataFormat::UINT:
                return @"uint";
            case BlitFunctionKey::DataFormat::INT:
                return @"int";
        }
    };
    macros[@"INPUT_FORMAT"] = getDataFormatString(key.inputFormat);
    macros[@"OUTPUT_FORMAT"] = getDataFormatString(key.outputFormat);
    options.preprocessorMacros = macros;
    NSString* const objcSource = [NSString stringWithCString:functionLibrary
                                                    encoding:NSUTF8StringEncoding];
    FILAMENT_CHECK_POSTCONDITION(objcSource != nil)
            << "Unable to create NSString from functionLibrary source.";
    NSError* error = nil;
    id<MTLLibrary> library = nil;
#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
    if (mContext.metal4Compiler) {
        if (@available(macOS 26.0, iOS 26.0, tvOS 26.0, *)) {
            id<MTL4Compiler> compiler = mContext.metal4Compiler;
            MTL4LibraryDescriptor* descriptor = [MTL4LibraryDescriptor new];
            descriptor.source = objcSource;
            descriptor.options = options;
            library = [compiler newLibraryWithDescriptor:descriptor error:&error];
        }
    } else
#endif
    {
        library = [mContext.device newLibraryWithSource:objcSource options:options error:&error];
    }
    id <MTLFunction> const function = [library newFunctionWithName:@"blitterFrag"];

    if (!library || !function) {
        if (error) {
            auto description = [error.localizedDescription cStringUsingEncoding:NSUTF8StringEncoding];
            LOG(ERROR) << description;
        }
    }
    FILAMENT_CHECK_POSTCONDITION(library && function)
            << "Unable to compile fragment shader for MetalBlitter.";

    BlitShader result { .function = function };
#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
    if (mContext.metal4Compiler) {
        if (@available(macOS 26.0, iOS 26.0, tvOS 26.0, *)) {
            MTL4LibraryFunctionDescriptor* descriptor = [MTL4LibraryFunctionDescriptor new];
            descriptor.library = library;
            descriptor.name = @"blitterFrag";
            result.metal4Descriptor = descriptor;
        }
    }
#endif
    return result;
}

MetalBlitter::BlitShader MetalBlitter::getBlitVertexFunction() {
    {
        utils::LockGuard const lock(mLock);
        if (mVertexFunction.function != nil) {
            return mVertexFunction;
        }
    }

    MTLCompileOptions* const options = [MTLCompileOptions new];
    NSMutableDictionary* const macros = [NSMutableDictionary dictionary];
    // these can be anything for the vertex shader
    macros[@"INPUT_FORMAT"] = @"float";
    macros[@"OUTPUT_FORMAT"] = @"float";
    options.preprocessorMacros = macros;
    NSString* const objcSource = [NSString stringWithCString:functionLibrary
                                                    encoding:NSUTF8StringEncoding];
    FILAMENT_CHECK_POSTCONDITION(objcSource != nil)
            << "Unable to create NSString from functionLibrary source.";
    NSError* error = nil;
    id<MTLLibrary> library = nil;
#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
    if (mContext.metal4Compiler) {
        if (@available(macOS 26.0, iOS 26.0, tvOS 26.0, *)) {
            id<MTL4Compiler> compiler = mContext.metal4Compiler;
            MTL4LibraryDescriptor* descriptor = [MTL4LibraryDescriptor new];
            descriptor.source = objcSource;
            descriptor.options = options;
            library = [compiler newLibraryWithDescriptor:descriptor error:&error];
        }
    } else
#endif
    {
        library = [mContext.device newLibraryWithSource:objcSource options:options error:&error];
    }

    id<MTLFunction> const function = [library newFunctionWithName:@"blitterVertex"];

    if (!library || !function) {
        if (error) {
            auto description = [error.localizedDescription cStringUsingEncoding:NSUTF8StringEncoding];
            LOG(ERROR) << description;
        }
    }
    FILAMENT_CHECK_POSTCONDITION(library && function)
            << "Unable to compile vertex shader for MetalBlitter.";

    BlitShader result { .function = function };
#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
    if (mContext.metal4Compiler) {
        if (@available(macOS 26.0, iOS 26.0, tvOS 26.0, *)) {
            MTL4LibraryFunctionDescriptor* descriptor = [MTL4LibraryFunctionDescriptor new];
            descriptor.library = library;
            descriptor.name = @"blitterVertex";
            result.metal4Descriptor = descriptor;
        }
    }
#endif
    utils::LockGuard const lock(mLock);
    if (mVertexFunction.function == nil) {
        mVertexFunction = result;
    }

    return mVertexFunction;
}

MetalBlitter::BlitShader MetalBlitter::getBlitFragmentFunction(BlitFunctionKey key) {
    assert_invariant(key.isValid());
    {
        utils::LockGuard const lock(mLock);
        auto iter = mBlitFunctions.find(key);
        if (iter != mBlitFunctions.end()) {
            return iter.value();
        }
    }

    auto function = compileFragmentFunction(key);

    utils::LockGuard const lock(mLock);
    auto [iter, inserted] = mBlitFunctions.emplace(key, function);

    return iter.value();
}

} // namespace filament::backend
