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

#include "MetalExternalImage.h"

#include "Metal4CommandBatch.h"
#include "MetalContext.h"
#include "MetalEnums.h"
#include "MetalUtils.h"

#include <utils/Logger.h>
#include <utils/Panic.h>
#include <utils/trap.h>

#include <memory>

#define NSERROR_CHECK(message)                                                                     \
    if (error) {                                                                                   \
        auto description = [error.localizedDescription cStringUsingEncoding:NSUTF8StringEncoding]; \
        LOG(ERROR) << description;                                                                 \
    }                                                                                              \
    FILAMENT_CHECK_POSTCONDITION(error == nil) << message;

namespace filament {
namespace backend {

static const char* kernel = R"(
#include <metal_stdlib>
#include <simd/simd.h>

using namespace metal;

kernel void
ycbcrToRgb(texture2d<half, access::read>  inYTexture    [[texture(0)]],
           texture2d<half, access::read>  inCbCrTexture [[texture(1)]],
           texture2d<half, access::write> outTexture    [[texture(2)]],
           uint2                           gid          [[thread_position_in_grid]])
{
    if (gid.x >= outTexture.get_width() || gid.y >= outTexture.get_height()) {
        return;
    }

    half luminance = inYTexture.read(gid).r;
    // The color plane is half the size of the luminance plane.
    half2 color = inCbCrTexture.read(gid / 2).rg;

    half4 ycbcr = half4(luminance, color, 1.0);

    const half4x4 ycbcrToRGBTransform = half4x4(
        half4(+1.0000f, +1.0000f, +1.0000f, +0.0000f),
        half4(+0.0000f, -0.3441f, +1.7720f, +0.0000f),
        half4(+1.4020f, -0.7141f, +0.0000f, +0.0000f),
        half4(-0.7010f, +0.5291f, -0.8860f, +1.0000f)
    );

    outTexture.write(ycbcrToRGBTransform * ycbcr, gid);
}
)";

#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
// CVMetalTexture must remain retained until all GPU work using its image is complete.
struct Metal4CVPlaneLifetime {
    Metal4CVPlaneLifetime() = default;
    Metal4CVPlaneLifetime(const Metal4CVPlaneLifetime&) = delete;
    Metal4CVPlaneLifetime& operator=(const Metal4CVPlaneLifetime&) = delete;

    CVPixelBufferRef image = nullptr;
    CVMetalTextureRef y = nullptr;
    CVMetalTextureRef cbcr = nullptr;

    ~Metal4CVPlaneLifetime() {
        CVBufferRelease(y);
        CVBufferRelease(cbcr);
        CVPixelBufferRelease(image);
    }
};

API_AVAILABLE(macos(26.0), ios(26.0))
static id<MTLComputePipelineState> getMetal4ExternalImagePipeline(MetalContext& context) {
    if (context.externalImageMetal4ComputePipelineState) {
        return context.externalImageMetal4ComputePipelineState;
    }
    NSError* error = nil;
    MTL4CompilerDescriptor* compilerDescriptor = [MTL4CompilerDescriptor new];
    id<MTL4Compiler> compiler =
            [context.device newCompilerWithDescriptor:compilerDescriptor error:&error];
    if (!compiler) {
        LOG(ERROR) << "Metal 4 CV compiler creation failed: "
                   << (error ? error.localizedDescription.UTF8String : "unknown error");
        return nil;
    }
    MTL4LibraryDescriptor* libraryDescriptor = [MTL4LibraryDescriptor new];
    libraryDescriptor.source = [NSString stringWithCString:kernel encoding:NSUTF8StringEncoding];
    id<MTLLibrary> library = [compiler newLibraryWithDescriptor:libraryDescriptor error:&error];
    if (!library) {
        LOG(ERROR) << "Metal 4 CV shader compilation failed: "
                   << (error ? error.localizedDescription.UTF8String : "unknown error");
        return nil;
    }
    MTL4LibraryFunctionDescriptor* functionDescriptor = [MTL4LibraryFunctionDescriptor new];
    functionDescriptor.library = library;
    functionDescriptor.name = @"ycbcrToRgb";
    MTL4ComputePipelineDescriptor* pipelineDescriptor = [MTL4ComputePipelineDescriptor new];
    pipelineDescriptor.computeFunctionDescriptor = functionDescriptor;
    id<MTLComputePipelineState> pipeline =
            [compiler newComputePipelineStateWithDescriptor:pipelineDescriptor
                                         compilerTaskOptions:nil
                                                       error:&error];
    if (!pipeline) {
        LOG(ERROR) << "Metal 4 CV pipeline creation failed: "
                   << (error ? error.localizedDescription.UTF8String : "unknown error");
        return nil;
    }
    context.externalImageMetal4ComputePipelineState = pipeline;
    return pipeline;
}

API_AVAILABLE(macos(26.0), ios(26.0))
static bool encodeMetal4ColorConversion(MetalContext& context,
        const std::shared_ptr<Metal4CVPlaneLifetime>& lifetime, id<MTLTexture> output) {
    id<MTLTexture> y = CVMetalTextureGetTexture(lifetime->y);
    id<MTLTexture> cbcr = CVMetalTextureGetTexture(lifetime->cbcr);
    id<MTLComputePipelineState> pipeline = getMetal4ExternalImagePipeline(context);
    if (!y || !cbcr || !output || !pipeline || !context.hybridQueue) {
        return false;
    }
    id<MTL4CommandQueue> queue = context.hybridQueue;
    Metal4CommandBatch batch(context.device, queue);
    MTL4ArgumentTableDescriptor* descriptor = [MTL4ArgumentTableDescriptor new];
    descriptor.maxTextureBindCount = 3;
    NSError* error = nil;
    id<MTL4ArgumentTable> table =
            [context.device newArgumentTableWithDescriptor:descriptor error:&error];
    if (!batch || !table || !batch.addAllocation(y) || !batch.addAllocation(cbcr) ||
            !batch.addAllocation(output) || !batch.retainObject(table) ||
            !batch.retainObject(pipeline) || !batch.retainSharedObject(lifetime)) {
        if (error) {
            LOG(ERROR) << "Metal 4 CV argument table creation failed: "
                       << error.localizedDescription.UTF8String;
        }
        return false;
    }
    [table setTexture:y.gpuResourceID atIndex:0];
    [table setTexture:cbcr.gpuResourceID atIndex:1];
    [table setTexture:output.gpuResourceID atIndex:2];
    id<MTL4ComputeCommandEncoder> encoder = [batch.getCommandBuffer() computeCommandEncoder];
    if (!encoder) {
        return false;
    }
    [encoder setComputePipelineState:pipeline];
    [encoder setArgumentTable:table];
    MTLSize tgSize = MTLSizeMake(16, 16, 1);
    MTLSize tgCount = MTLSizeMake((output.width + tgSize.width - 1) / tgSize.width,
            (output.height + tgSize.height - 1) / tgSize.height, 1);
    [encoder dispatchThreadgroups:tgCount threadsPerThreadgroup:tgSize];
    [encoder endEncoding];
    if (!submitMetal4HybridBatch(context, batch, @"CV YCbCr conversion")) {
        return false;
    }
    if (!context.hybridExternalConversionLogged) {
        LOG(INFO) << "Metal: submitted first Metal 4 CV YCbCr conversion.";
        context.hybridExternalConversionLogged = true;
    }
    return true;
}
#endif

NSUInteger MetalExternalImage::getWidth() const noexcept {
    if (mImage) {
        return CVPixelBufferGetWidth(mImage);
    }
    if (mRgbTexture) {
        return mRgbTexture.width;
    }
    return 0;
}

NSUInteger MetalExternalImage::getHeight() const noexcept {
    if (mImage) {
        return CVPixelBufferGetHeight(mImage);
    }
    if (mRgbTexture) {
        return mRgbTexture.height;
    }
    return 0;
}

MetalExternalImage MetalExternalImage::createFromImage(
        MetalContext& context, CVPixelBufferRef image) {
    if (!image) {
        return {};
    }

    OSType formatType = CVPixelBufferGetPixelFormatType(image);
    FILAMENT_CHECK_POSTCONDITION(formatType == kCVPixelFormatType_32BGRA ||
            formatType == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
            << "Metal external images must be in either 32BGRA or 420f format.";

    size_t planeCount = CVPixelBufferGetPlaneCount(image);
    FILAMENT_CHECK_POSTCONDITION(
            (formatType == kCVPixelFormatType_32BGRA && planeCount == 0) ||
            (formatType == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange && planeCount == 2))
            << "CVPixelBuffer format and plane count are inconsistent, planeCount=" << planeCount
            << ".";

    if (planeCount == 0) {
        CVMetalTextureRef texture =
                createTextureFromImage(context, image, MTLPixelFormatBGRA8Unorm, 0);
        return { CVPixelBufferRetain(image), texture };
    }

    if (planeCount == 2) {
#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
        if (context.hybridExternalImages) {
            if (@available(macOS 26.0, iOS 26.0, tvOS 26.0, *)) {
                auto lifetime = std::make_shared<Metal4CVPlaneLifetime>();
                lifetime->image = CVPixelBufferRetain(image);
                lifetime->y = createTextureFromImage(context, image, MTLPixelFormatR8Unorm, Y_PLANE);
                lifetime->cbcr =
                        createTextureFromImage(context, image, MTLPixelFormatRG8Unorm, CBCR_PLANE);
                const NSUInteger width = CVPixelBufferGetWidthOfPlane(image, Y_PLANE);
                const NSUInteger height = CVPixelBufferGetHeightOfPlane(image, Y_PLANE);
                id<MTLTexture> rgbTexture = createRgbTexture(context.device, width, height, true);
                FILAMENT_CHECK_POSTCONDITION(
                        encodeMetal4ColorConversion(context, lifetime, rgbTexture))
                        << "Could not submit Metal 4 CV YCbCr conversion.";
                return MetalExternalImage { rgbTexture };
            }
        }
#endif
        CVPixelBufferRetain(image);

        CVMetalTextureRef yPlane =
                createTextureFromImage(context, image, MTLPixelFormatR8Unorm, Y_PLANE);
        CVMetalTextureRef cbcrPlane =
                createTextureFromImage(context, image, MTLPixelFormatRG8Unorm, CBCR_PLANE);

        // Get the size of luminance plane.
        NSUInteger width = CVPixelBufferGetWidthOfPlane(image, Y_PLANE);
        NSUInteger height = CVPixelBufferGetHeightOfPlane(image, Y_PLANE);

        id<MTLTexture> rgbTexture = createRgbTexture(context.device, width, height, false);
        id<MTLCommandBuffer> commandBuffer = encodeColorConversionPass(context,
                CVMetalTextureGetTexture(yPlane),
                CVMetalTextureGetTexture(cbcrPlane),
                rgbTexture);

        [commandBuffer addCompletedHandler:^(id <MTLCommandBuffer> o) {
            CVBufferRelease(yPlane);
            CVBufferRelease(cbcrPlane);
            CVPixelBufferRelease(image);
        }];

        [commandBuffer commit];
        return MetalExternalImage { rgbTexture };
    }

    return {};
}

MetalExternalImage MetalExternalImage::createFromImagePlane(
        MetalContext& context, CVPixelBufferRef image, uint32_t plane) {
    if (!image) {
        return {};
    }

    const OSType formatType = CVPixelBufferGetPixelFormatType(image);
    FILAMENT_CHECK_POSTCONDITION(formatType == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
            << "Metal planar external images must be in the 420f format.";
    FILAMENT_CHECK_POSTCONDITION(plane == 0 || plane == 1)
            << "Metal planar external images must be created from planes 0 or 1.";
    FILAMENT_CHECK_POSTCONDITION(CVPixelBufferGetPlaneCount(image) == 2)
            << "Metal planar external images require two planes.";

    auto getPlaneFormat = [](size_t plane) {
        // Right now Metal only supports kCVPixelFormatType_420YpCbCr8BiPlanarFullRange planar
        // external images, so we can make the following assumptions about the format of each plane.
        if (plane == 0) {
            return MTLPixelFormatR8Unorm;  // luminance
        }
        if (plane == 1) {
            return MTLPixelFormatRG8Unorm;  // CbCr
        }
        return MTLPixelFormatInvalid;
    };

    const MTLPixelFormat format = getPlaneFormat(plane);
    assert_invariant(format != MTLPixelFormatInvalid);
    CVMetalTextureRef mTexture = createTextureFromImage(context, image, format, plane);
    return { CVPixelBufferRetain(image), mTexture };
}

MetalExternalImage::MetalExternalImage(MetalExternalImage&& rhs) {
    std::swap(mImage, rhs.mImage);
    std::swap(mTexture, rhs.mTexture);
    std::swap(mRgbTexture, rhs.mRgbTexture);
}

MetalExternalImage& MetalExternalImage::operator=(MetalExternalImage&& rhs) {
    CVPixelBufferRelease(mImage);
    CVBufferRelease(mTexture);
    mImage = nullptr;
    mTexture = nullptr;
    mRgbTexture = nullptr;
    std::swap(mImage, rhs.mImage);
    std::swap(mTexture, rhs.mTexture);
    std::swap(mRgbTexture, rhs.mRgbTexture);
    return *this;
}

MetalExternalImage::~MetalExternalImage() noexcept {
    CVPixelBufferRelease(mImage);
    CVBufferRelease(mTexture);
}

id<MTLTexture> MetalExternalImage::getMtlTexture() const noexcept {
    if (mRgbTexture) {
        return mRgbTexture;
    }
    if (mTexture) {
        return CVMetalTextureGetTexture(mTexture);
    }
    return nil;
}

CVMetalTextureRef MetalExternalImage::createTextureFromImage(MetalContext& context,
        CVPixelBufferRef image, MTLPixelFormat format, size_t plane) {
    const bool planar = CVPixelBufferGetPlaneCount(image) != 0;
    const size_t width = planar ? CVPixelBufferGetWidthOfPlane(image, plane) :
            CVPixelBufferGetWidth(image);
    const size_t height = planar ? CVPixelBufferGetHeightOfPlane(image, plane) :
            CVPixelBufferGetHeight(image);
    FILAMENT_CHECK_POSTCONDITION(width > 0 && height > 0)
            << "Cannot create a CVMetalTexture with an empty image plane.";

    NSDictionary* attributes = nil;
#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
    if (context.hybridExternalImages) {
        if (@available(macOS 26.0, iOS 26.0, tvOS 26.0, *)) {
            attributes = @{
                (__bridge NSString*) kCVMetalTextureStorageMode : @(MTLStorageModeShared)
            };
        }
    }
#endif

    CVMetalTextureRef texture = nullptr;
    CVReturn result = CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault,
            context.textureCache, image, (__bridge CFDictionaryRef) attributes,
            format, width, height, plane, &texture);
    if (result != kCVReturnSuccess || !texture) {
        CVBufferRelease(texture);
        FILAMENT_CHECK_POSTCONDITION(false)
                << "Could not create a CVMetalTexture from CVPixelBuffer, CVReturn=" << result << ".";
    }

#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
    if (context.hybridExternalImages) {
        id<MTLTexture> mapped = CVMetalTextureGetTexture(texture);
        if (!mapped || mapped.storageMode != MTLStorageModeShared) {
            CVBufferRelease(texture);
            FILAMENT_CHECK_POSTCONDITION(false)
                    << "CoreVideo did not produce a shared Metal 4 CV texture.";
        }
        if (!context.hybridExternalTextureLogged) {
            LOG(INFO) << "Metal: created first shared Metal 4-compatible CV texture.";
            context.hybridExternalTextureLogged = true;
        }
    }
#endif

    return texture;
}

void MetalExternalImage::shutdown(MetalContext& context) noexcept {
    context.externalImageComputePipelineState = nil;
    context.externalImageMetal4ComputePipelineState = nil;
}

id<MTLTexture> MetalExternalImage::createRgbTexture(
        id<MTLDevice> device, size_t width, size_t height, bool forMetal4) {
    MTLTextureDescriptor *descriptor =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:width
                                                              height:height
                                                           mipmapped:NO];
    descriptor.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
    if (forMetal4) {
        descriptor.storageMode = MTLStorageModePrivate;
    }
    return [device newTextureWithDescriptor:descriptor];
}

void MetalExternalImage::ensureComputePipelineState(MetalContext& context) {
    if (context.externalImageComputePipelineState != nil) {
        return;
    }

    NSError* error = nil;

    NSString* objcSource = [NSString stringWithCString:kernel
                                              encoding:NSUTF8StringEncoding];
    FILAMENT_CHECK_POSTCONDITION(objcSource != nil)
            << "Unable to create NSString from kernel source.";
    id<MTLLibrary> library = [context.device newLibraryWithSource:objcSource
                                                          options:nil
                                                            error:&error];
    NSERROR_CHECK("Unable to compile Metal shading library.");

    id<MTLFunction> kernelFunction = [library newFunctionWithName:@"ycbcrToRgb"];
    FILAMENT_CHECK_POSTCONDITION(kernelFunction != nil)
            << "Unable to create Metal function 'ycbcrToRgb'.";

    context.externalImageComputePipelineState =
            [context.device newComputePipelineStateWithFunction:kernelFunction error:&error];
    NSERROR_CHECK("Unable to create Metal compute pipeline state.");
}

id<MTLCommandBuffer> MetalExternalImage::encodeColorConversionPass(MetalContext& context,
        id<MTLTexture> inYPlane, id<MTLTexture> inCbCrTexture, id<MTLTexture> outTexture) {
    ensureComputePipelineState(context);

    id<MTLCommandBuffer> commandBuffer = [context.commandQueue commandBuffer];
    commandBuffer.label = @"YCbCr to RGB conversion";

    id<MTLComputeCommandEncoder> computeEncoder = [commandBuffer computeCommandEncoder];

    FILAMENT_CHECK_POSTCONDITION(context.externalImageComputePipelineState != nil)
            << "Metal compute pipeline state is nil.";
    [computeEncoder setComputePipelineState:context.externalImageComputePipelineState];
    [computeEncoder setTexture:inYPlane atIndex:0];
    [computeEncoder setTexture:inCbCrTexture atIndex:1];
    [computeEncoder setTexture:outTexture atIndex:2];

    MTLSize tgSize = MTLSizeMake(16, 16, 1);
    MTLSize tgCount;
    tgCount.width = (outTexture.width  + tgSize.width -  1) / tgSize.width;
    tgCount.height = (outTexture.height + tgSize.height - 1) / tgSize.height;
    tgCount.depth = 1;

    [computeEncoder dispatchThreadgroups:tgCount threadsPerThreadgroup:tgSize];

    [computeEncoder endEncoding];

    return commandBuffer;
}

void MetalExternalImage::assertWritableImage(CVPixelBufferRef image) {
    OSType formatType = CVPixelBufferGetPixelFormatType(image);
    FILAMENT_CHECK_PRECONDITION(formatType == kCVPixelFormatType_32BGRA)
            << "Metal SwapChain images must be in the 32BGRA format.";
}

} // namespace backend
} // namespace filament
