/*
 * Copyright (C) 2021 The Android Open Source Project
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
#include "ImageExpectations.h"
#include "Lifetimes.h"
#include "Shader.h"
#include "SharedShaders.h"
#include "Skip.h"
#include "TrianglePrimitive.h"

#include <backend/CallbackHandler.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/platforms/PlatformMetal.h>

#include <CoreVideo/CoreVideo.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>

#include <stddef.h>
#include <stdint.h>

namespace test {

using namespace filament;
using namespace filament::backend;

Shader createShader(DriverApi& api, Cleanup& cleanup, Backend backend) {
    return SharedShaders::makeShader(api, cleanup, ShaderRequest{
            .mVertexType = VertexShaderType::Textured,
            .mFragmentType = FragmentShaderType::Textured,
            .mUniformType = ShaderUniformType::Sampler
    });
}

TEST_F(BackendTest, RenderExternalImage) {
    SKIP_IF(Backend::VULKAN, "b/453777319");
    SKIP_IF(Backend::WEBGPU, "External images aren't supported in WebGPU");
    SKIP_IF(Backend::OPENGL, "b//510158903");
    SKIP_IF(SkipEnvironment(OperatingSystem::CI, Backend::OPENGL), "b/453758594");
    auto& api = getDriverApi();

    TrianglePrimitive triangle(api);

    auto swapChain = addCleanup(createSwapChain());

    Shader shader = createShader(api, *mCleanup, sBackend);
    DescriptorSetHandle descriptorSet = shader.createDescriptorSet(api);

    backend::Handle<HwRenderTarget> defaultRenderTarget = addCleanup(
            api.createDefaultRenderTarget());

    // require users to create two Filament textures and have two material parameters
    // add a "plane" parameter to setExternalImage

    // Create a texture that will be backed by an external image.
    auto usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE;
    const NativeView& view = getNativeView();

    // Create an external image.
    CFStringRef keys[4];
    keys[0] = kCVPixelBufferCGBitmapContextCompatibilityKey;
    keys[1] = kCVPixelBufferCGImageCompatibilityKey;
    keys[2] = kCVPixelBufferOpenGLCompatibilityKey;
    keys[3] = kCVPixelBufferMetalCompatibilityKey;
    CFTypeRef values[4];
    int yes = 1;
    values[0] = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &yes);
    values[1] = values[0];
    values[2] = values[0];
    values[3] = values[0];
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault, (const void**)keys,
            (const void**)values, 4, nullptr, nullptr);
    CVPixelBufferRef pixBuffer = nullptr;
    CVReturn status =
            CVPixelBufferCreate(kCFAllocatorDefault, 1024, 1024, kCVPixelFormatType_32BGRA, options,
                    &pixBuffer);
    assert(status == kCVReturnSuccess);
    CFRelease(options);
    CFRelease(values[0]);

    // Fill image with checker-pattern.
    const size_t tileSize = 64;
    const uint32_t blue = 0xFF0000FF;   // BGRA format
    const uint32_t black = 0xFF000000;
    CVReturn lockStatus = CVPixelBufferLockBaseAddress(pixBuffer, 0);
    assert(lockStatus == kCVReturnSuccess);
    uint32_t* pix = (uint32_t*)CVPixelBufferGetBaseAddressOfPlane(pixBuffer, 0);
    assert(pix);
    for (size_t r = 0; r < 1024; r++) {
        for (size_t c = 0; c < 1024; c++) {
            size_t idx = r * 1024 + c;
            pix[idx] = (idx + tileSize * (r / tileSize % 2)) / tileSize % 2 == 0 ? blue : black;
        }
    }
    EXPECT_EQ(CVPixelBufferUnlockBaseAddress(pixBuffer, 0), kCVReturnSuccess);

    api.setupExternalImage(pixBuffer);
    backend::Handle<HwTexture> texture =
            addCleanup(api.createTextureExternalImage(SamplerType::SAMPLER_EXTERNAL,
                    TextureFormat::RGBA8, 1024, 1024, usage, pixBuffer));

    // We're now free to release the buffer.
    CVBufferRelease(pixBuffer);

    PipelineState state = getColorWritePipelineState();
    shader.addProgramToPipelineState(state);

    RenderPassParams params = getClearColorDepthRenderPass();
    params.viewport = getFullViewport();

    api.startCapture(0);
    api.makeCurrent(swapChain, swapChain);
    api.beginFrame(0, 0, 0);

    api.updateDescriptorSetTexture(descriptorSet, 0, texture, {});
    api.bindDescriptorSet(descriptorSet, 0, {});

    // Render a triangle.
    api.beginRenderPass(defaultRenderTarget, params);
    state.primitiveType = PrimitiveType::TRIANGLES;
    state.vertexBufferInfo = triangle.getVertexBufferInfo();
    api.bindPipeline(state);
    api.bindRenderPrimitive(triangle.getRenderPrimitive());
    api.draw2(0, 3, 1);
    api.endRenderPass();

    api.flush();
    EXPECT_IMAGE(defaultRenderTarget,
            ScreenshotParams(screenWidth(), screenHeight(), "RenderExternalImage", 1206264951));
    api.commit(swapChain);
    api.endFrame(0);

    api.stopCapture(0);
    api.finish();
    flushAndWait();

}

TEST_F(BackendTest, RenderExternalImage420FullRange) {
    SKIP_IF(Backend::VULKAN, "External CV images are not supported here");
    SKIP_IF(Backend::WEBGPU, "External CV images are not supported here");
    SKIP_IF(Backend::OPENGL, "External CV images are not supported here");
    auto& api = getDriverApi();
    constexpr uint32_t size = 64;

    CFDictionaryRef surfaceAttributes = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void* keys[] = { kCVPixelBufferMetalCompatibilityKey, kCVPixelBufferIOSurfacePropertiesKey };
    const void* values[] = { kCFBooleanTrue, surfaceAttributes };
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CVPixelBufferRef image = nullptr;
    CVReturn status = CVPixelBufferCreate(kCFAllocatorDefault, size, size,
            kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, options, &image);
    CFRelease(options);
    CFRelease(surfaceAttributes);
    ASSERT_EQ(status, kCVReturnSuccess);
    ASSERT_NE(image, nullptr);
    ASSERT_EQ(CVPixelBufferGetPlaneCount(image), 2u);
    ASSERT_EQ(CVPixelBufferLockBaseAddress(image, 0), kCVReturnSuccess);
    for (size_t plane = 0; plane < 2; plane++) {
        auto* base = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image, plane));
        ASSERT_NE(base, nullptr);
        const size_t rowBytes = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
        const size_t rows = CVPixelBufferGetHeightOfPlane(image, plane);
        const size_t columns = CVPixelBufferGetWidthOfPlane(image, plane);
        for (size_t row = 0; row < rows; row++) {
            if (plane == 0) {
                std::memset(base + row * rowBytes, 128, columns);
            } else {
                for (size_t col = 0; col < columns; col++) {
                    base[row * rowBytes + 2 * col] = 64;       // Cb
                    base[row * rowBytes + 2 * col + 1] = 192;  // Cr
                }
            }
        }
    }
    ASSERT_EQ(CVPixelBufferUnlockBaseAddress(image, 0), kCVReturnSuccess);

    TrianglePrimitive triangle(api);
    auto swapChain = addCleanup(api.createSwapChainHeadless(size, size, 0));
    auto renderTarget = addCleanup(api.createDefaultRenderTarget());
    Shader shader = createShader(api, *mCleanup, sBackend);
    DescriptorSetHandle descriptorSet = shader.createDescriptorSet(api);
    api.setupExternalImage(image);
    auto texture = addCleanup(api.createTextureExternalImage(SamplerType::SAMPLER_EXTERNAL,
            TextureFormat::RGBA8, size, size,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE, image));
    // The command stream and conversion must retain all CV objects after the caller releases them.
    CVPixelBufferRelease(image);
    api.makeCurrent(swapChain, swapChain);
    api.updateDescriptorSetTexture(descriptorSet, 0, texture, {});
    api.bindDescriptorSet(descriptorSet, 0, {});
    RenderPassParams params = getClearColorDepthRenderPass();
    params.viewport = { 0, 0, size, size };
    PipelineState state = getColorWritePipelineState();
    shader.addProgramToPipelineState(state);
    state.primitiveType = PrimitiveType::TRIANGLES;
    state.vertexBufferInfo = triangle.getVertexBufferInfo();
    api.beginFrame(0, 0, 0);
    api.beginRenderPass(renderTarget, params);
    api.bindPipeline(state);
    api.bindRenderPrimitive(triangle.getRenderPrimitive());
    api.draw2(0, 3, 1);
    api.endRenderPass();

    struct Result { bool completed = false; bool foundColor = false; } result;
    constexpr size_t bytes = size * size * 4;
    void* pixels = calloc(1, bytes);
    PixelBufferDescriptor readback(pixels, bytes, PixelDataFormat::RGBA, PixelDataType::UBYTE,
            1, 0, 0, size, [](void* buffer, size_t length, void* user) {
                auto& result = *static_cast<Result*>(user);
                auto* p = static_cast<uint8_t*>(buffer);
                for (size_t i = 0; i < length; i += 4) {
                    // Existing full-range conversion matrix: Y=128, Cb=64, Cr=192.
                    if (p[i] >= 213 && p[i] <= 224 && p[i + 1] >= 99 && p[i + 1] <= 109 &&
                            p[i + 2] >= 10 && p[i + 2] <= 22 && p[i + 3] == 255) {
                        result.foundColor = true;
                    }
                }
                result.completed = true;
                free(buffer);
            }, &result);
    api.readPixels(renderTarget, 0, 0, size, size, std::move(readback));
    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();
    EXPECT_TRUE(result.completed);
    EXPECT_TRUE(result.foundColor);
}

TEST_F(BackendTest, RenderToCVPixelBufferSwapChain) {
    SKIP_IF(Backend::VULKAN, "CVPixelBuffer swap chains are Metal-specific");
    SKIP_IF(Backend::WEBGPU, "CVPixelBuffer swap chains are Metal-specific");
    SKIP_IF(Backend::OPENGL, "CVPixelBuffer swap chains are Metal-specific");
    constexpr uint32_t size = 32;
    CFDictionaryRef surfaceAttributes = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void* keys[] = { kCVPixelBufferMetalCompatibilityKey, kCVPixelBufferIOSurfacePropertiesKey };
    const void* values[] = { kCFBooleanTrue, surfaceAttributes };
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CVPixelBufferRef image = nullptr;
    CVReturn status = CVPixelBufferCreate(kCFAllocatorDefault, size, size,
            kCVPixelFormatType_32BGRA, options, &image);
    CFRelease(options);
    CFRelease(surfaceAttributes);
    ASSERT_EQ(status, kCVReturnSuccess);
    ASSERT_NE(image, nullptr);

    auto& api = getDriverApi();
    api.setupExternalImage(image);
    auto swapChain = api.createSwapChain(image, SWAP_CHAIN_CONFIG_APPLE_CVPIXELBUFFER);
    auto target = addCleanup(api.createDefaultRenderTarget());
    api.makeCurrent(swapChain, swapChain);
    RenderPassParams params = getClearColorDepthRenderPass(math::double4(1, 0, 0, 1));
    params.viewport = { 0, 0, size, size };
    api.beginFrame(0, 0, 0);
    api.beginRenderPass(target, params);
    api.endRenderPass();
    api.commit(swapChain);
    api.endFrame(0);
    api.destroySwapChain(swapChain);
    flushAndWait();

    ASSERT_EQ(CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly), kCVReturnSuccess);
    auto* pixels = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(image));
    ASSERT_NE(pixels, nullptr);
    EXPECT_EQ(pixels[0], 0);
    EXPECT_EQ(pixels[1], 0);
    EXPECT_EQ(pixels[2], 255);
    EXPECT_EQ(pixels[3], 255);
    EXPECT_EQ(CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly), kCVReturnSuccess);
    CVPixelBufferRelease(image);
}

TEST_F(BackendTest, FenceSignalsAfterCVPixelBufferRender) {
    SKIP_IF(Backend::VULKAN, "CVPixelBuffer swap chains are Metal-specific");
    SKIP_IF(Backend::WEBGPU, "CVPixelBuffer swap chains are Metal-specific");
    SKIP_IF(Backend::OPENGL, "CVPixelBuffer swap chains are Metal-specific");
    constexpr uint32_t size = 32;
    CFDictionaryRef surfaceAttributes = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void* keys[] = { kCVPixelBufferMetalCompatibilityKey, kCVPixelBufferIOSurfacePropertiesKey };
    const void* values[] = { kCFBooleanTrue, surfaceAttributes };
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CVPixelBufferRef image = nullptr;
    const CVReturn status = CVPixelBufferCreate(kCFAllocatorDefault, size, size,
            kCVPixelFormatType_32BGRA, options, &image);
    CFRelease(options);
    CFRelease(surfaceAttributes);
    ASSERT_EQ(status, kCVReturnSuccess);
    ASSERT_NE(image, nullptr);

    auto& api = getDriverApi();
    api.setupExternalImage(image);
    auto swapChain = addCleanup(api.createSwapChain(image, SWAP_CHAIN_CONFIG_APPLE_CVPIXELBUFFER));
    auto target = addCleanup(api.createDefaultRenderTarget());
    api.makeCurrent(swapChain, swapChain);
    RenderPassParams params = getClearColorDepthRenderPass(math::double4(1, 0, 0, 1));
    params.viewport = { 0, 0, size, size };
    api.beginFrame(0, 0, 0);
    api.beginRenderPass(target, params);
    api.endRenderPass();
    // Destroy several fences before GPU completion; their queued event signals must stay valid.
    for (size_t i = 0; i < 8; i++) {
        auto transientFence = api.createFence();
        api.destroyFence(transientFence);
    }
    auto fence = api.createFence();
    api.flush();
    executeCommands();

    // No finish() here: the fence alone must order the GPU render before CPU access.
    const FenceStatus fenceStatus = api.fenceWait(fence, uint64_t(30) * 1000000000);
    EXPECT_EQ(fenceStatus, FenceStatus::CONDITION_SATISFIED);
    if (fenceStatus == FenceStatus::CONDITION_SATISFIED) {
        ASSERT_EQ(CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly),
                kCVReturnSuccess);
        auto* pixels = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(image));
        ASSERT_NE(pixels, nullptr);
        EXPECT_EQ(pixels[0], 0);
        EXPECT_EQ(pixels[1], 0);
        EXPECT_EQ(pixels[2], 255);
        EXPECT_EQ(pixels[3], 255);
        EXPECT_EQ(CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly),
                kCVReturnSuccess);
    }
    api.destroyFence(fence);
    api.commit(swapChain);
    api.endFrame(0);
    CVPixelBufferRelease(image);
    flushAndWait();
}

TEST_F(BackendTest, Metal4ReadbackCompletesWithoutTrailingMetal3Commit) {
    SKIP_IF(Backend::VULKAN, "External CV images are not supported here");
    SKIP_IF(Backend::WEBGPU, "External CV images are not supported here");
    SKIP_IF(Backend::OPENGL, "External CV images are not supported here");
    const char* enabled = std::getenv("FILAMENT_METAL4_HYBRID");
    const char* pure = std::getenv("FILAMENT_METAL4_PURE");
    if ((!enabled || std::strcmp(enabled, "1") != 0) &&
            (!pure || std::strcmp(pure, "1") != 0)) {
        GTEST_SKIP() << "Requires the experimental Metal 4 backend and a Metal 4-capable device.";
    }

    constexpr uint32_t size = 16;
    CFDictionaryRef surfaceAttributes = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void* keys[] = { kCVPixelBufferMetalCompatibilityKey, kCVPixelBufferIOSurfacePropertiesKey };
    const void* values[] = { kCFBooleanTrue, surfaceAttributes };
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CVPixelBufferRef image = nullptr;
    const CVReturn status = CVPixelBufferCreate(kCFAllocatorDefault, size, size,
            kCVPixelFormatType_32BGRA, options, &image);
    CFRelease(options);
    CFRelease(surfaceAttributes);
    ASSERT_EQ(status, kCVReturnSuccess);
    ASSERT_NE(image, nullptr);
    ASSERT_EQ(CVPixelBufferLockBaseAddress(image, 0), kCVReturnSuccess);
    auto* base = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(image));
    ASSERT_NE(base, nullptr);
    const size_t rowBytes = CVPixelBufferGetBytesPerRow(image);
    for (size_t row = 0; row < size; row++) {
        for (size_t col = 0; col < size; col++) {
            uint8_t* pixel = base + row * rowBytes + col * 4;
            pixel[0] = 255;
            pixel[1] = 0;
            pixel[2] = 0;
            pixel[3] = 255;
        }
    }
    ASSERT_EQ(CVPixelBufferUnlockBaseAddress(image, 0), kCVReturnSuccess);

    class InlineHandler final : public CallbackHandler {
    public:
        void post(void* user, Callback callback) override { callback(user); }
    };
    // A timed-out callback may still arrive during fixture teardown.
    static InlineHandler handler;
    auto result = std::make_shared<std::promise<bool>>();
    auto finished = result->get_future();
    auto* callbackResult = new std::shared_ptr<std::promise<bool>>(result);
    constexpr size_t bytes = size * size * 4;
    void* output = calloc(1, bytes);
    PixelBufferDescriptor readback(output, bytes, PixelDataFormat::RGBA, PixelDataType::UBYTE,
            1, 0, 0, size, &handler, [](void* buffer, size_t length, void* user) {
                std::unique_ptr<std::shared_ptr<std::promise<bool>>> result(
                        static_cast<std::shared_ptr<std::promise<bool>>*>(user));
                const auto* pixels = static_cast<const uint8_t*>(buffer);
                bool correct = true;
                for (size_t i = 0; i < length; i += 4) {
                    correct = correct && pixels[i] == 0 && pixels[i + 1] == 0 &&
                            pixels[i + 2] == 255 && pixels[i + 3] == 255;
                }
                free(buffer);
                (*result)->set_value(correct);
            }, callbackResult);

    auto& api = getDriverApi();
    api.setupExternalImage(image);
    auto texture = api.createTextureExternalImage(SamplerType::SAMPLER_EXTERNAL,
            TextureFormat::RGBA8, size, size, TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC,
            image);
    CVPixelBufferRelease(image);
    api.readTexture(texture, 0, 0, 0, 0, size, size, std::move(readback));
    api.destroyTexture(texture);

    // Only execute the CPU command stream. Do not flush the Metal driver's trailing Metal 3
    // command buffer until after checking the readback callback.
    executeCommands();
    const bool completedWithoutFlush =
            finished.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    EXPECT_TRUE(completedWithoutFlush);
    flushAndWait();
    ASSERT_EQ(finished.wait_for(std::chrono::seconds(30)), std::future_status::ready);
    EXPECT_TRUE(finished.get());
}

TEST_F(BackendTest, ReadExternal420PlanesAfterDestroy) {
    SKIP_IF(Backend::VULKAN, "External CV images are not supported here");
    SKIP_IF(Backend::WEBGPU, "External CV images are not supported here");
    SKIP_IF(Backend::OPENGL, "External CV images are not supported here");
    constexpr uint32_t width = 16;
    constexpr uint32_t height = 16;
    CFDictionaryRef surfaceAttributes = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void* keys[] = { kCVPixelBufferMetalCompatibilityKey, kCVPixelBufferIOSurfacePropertiesKey };
    const void* values[] = { kCFBooleanTrue, surfaceAttributes };
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CVPixelBufferRef image = nullptr;
    CVReturn status = CVPixelBufferCreate(kCFAllocatorDefault, width, height,
            kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, options, &image);
    CFRelease(options);
    CFRelease(surfaceAttributes);
    ASSERT_EQ(status, kCVReturnSuccess);
    ASSERT_NE(image, nullptr);
    auto& api = getDriverApi();
    TextureHandle textures[2];
    for (uint32_t plane = 0; plane < 2; plane++) {
        const uint32_t planeWidth = plane == 0 ? width : width / 2;
        const uint32_t planeHeight = plane == 0 ? height : height / 2;
        api.setupExternalImage(image);
        textures[plane] = api.createTextureExternalImagePlane(
                plane == 0 ? TextureFormat::R8 : TextureFormat::RG8, planeWidth, planeHeight,
                TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC, image, plane);
    }
    // Both CVMetalTexture mappings must already exist when the producer writes the planes.
    flushAndWait();
    ASSERT_EQ(CVPixelBufferLockBaseAddress(image, 0), kCVReturnSuccess);
    for (size_t plane = 0; plane < 2; plane++) {
        auto* base = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image, plane));
        ASSERT_NE(base, nullptr);
        const size_t rowBytes = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
        const size_t rows = CVPixelBufferGetHeightOfPlane(image, plane);
        const size_t columns = CVPixelBufferGetWidthOfPlane(image, plane);
        for (size_t row = 0; row < rows; row++) {
            for (size_t col = 0; col < columns; col++) {
                if (plane == 0) {
                    base[row * rowBytes + col] = 64;
                } else {
                    base[row * rowBytes + 2 * col] = 32;
                    base[row * rowBytes + 2 * col + 1] = 192;
                }
            }
        }
    }
    ASSERT_EQ(CVPixelBufferUnlockBaseAddress(image, 0), kCVReturnSuccess);
    CVPixelBufferRelease(image);

    struct Result { bool completed = false; bool correct = true; uint32_t plane = 0; } results[2];
    results[1].plane = 1;
    for (uint32_t plane = 0; plane < 2; plane++) {
        const uint32_t planeWidth = plane == 0 ? width : width / 2;
        const uint32_t planeHeight = plane == 0 ? height : height / 2;
        const size_t channels = plane == 0 ? 1 : 2;
        const size_t bytes = planeWidth * planeHeight * channels;
        void* output = calloc(1, bytes);
        PixelBufferDescriptor readback(output, bytes,
                plane == 0 ? PixelDataFormat::R : PixelDataFormat::RG, PixelDataType::UBYTE,
                1, 0, 0, planeWidth, [](void* buffer, size_t length, void* user) {
                    auto& result = *static_cast<Result*>(user);
                    auto* p = static_cast<uint8_t*>(buffer);
                    for (size_t i = 0; i < length; i++) {
                        const uint8_t expected = result.plane == 0 ? 64 :
                                (i % 2 == 0 ? 32 : 192);
                        result.correct = result.correct && p[i] == expected;
                    }
                    result.completed = true;
                    free(buffer);
                }, &results[plane]);
        api.readTexture(textures[plane], 0, 0, 0, 0, planeWidth, planeHeight, std::move(readback));
        // The backing CV objects must remain alive after handle destruction until the copy finishes.
        api.destroyTexture(textures[plane]);
    }
    flushAndWait();
    for (const auto& result : results) {
        EXPECT_TRUE(result.completed);
        EXPECT_TRUE(result.correct);
    }
}

TEST_F(BackendTest, ExternalBGRAReflectsLaterCPUUpdate) {
    SKIP_IF(Backend::VULKAN, "External CV images are not supported here");
    SKIP_IF(Backend::WEBGPU, "External CV images are not supported here");
    SKIP_IF(Backend::OPENGL, "External CV images are not supported here");
    constexpr uint32_t size = 16;
    CFDictionaryRef surfaceAttributes = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void* keys[] = { kCVPixelBufferMetalCompatibilityKey, kCVPixelBufferIOSurfacePropertiesKey };
    const void* values[] = { kCFBooleanTrue, surfaceAttributes };
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CVPixelBufferRef image = nullptr;
    CVReturn status = CVPixelBufferCreate(kCFAllocatorDefault, size, size,
            kCVPixelFormatType_32BGRA, options, &image);
    CFRelease(options);
    CFRelease(surfaceAttributes);
    ASSERT_EQ(status, kCVReturnSuccess);
    ASSERT_NE(image, nullptr);

    auto& api = getDriverApi();
    api.setupExternalImage(image);
    auto texture = addCleanup(api.createTextureExternalImage(SamplerType::SAMPLER_EXTERNAL,
            TextureFormat::RGBA8, size, size,
            TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC, image));
    // Ensure the CVMetalTexture mapping exists before the producer updates the image.
    flushAndWait();
    ASSERT_EQ(CVPixelBufferLockBaseAddress(image, 0), kCVReturnSuccess);
    auto* base = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(image));
    ASSERT_NE(base, nullptr);
    const size_t rowBytes = CVPixelBufferGetBytesPerRow(image);
    for (size_t row = 0; row < size; row++) {
        for (size_t col = 0; col < size; col++) {
            uint8_t* pixel = base + row * rowBytes + col * 4;
            pixel[0] = 255; // BGRA: blue
            pixel[1] = 0;
            pixel[2] = 0;
            pixel[3] = 255;
        }
    }
    ASSERT_EQ(CVPixelBufferUnlockBaseAddress(image, 0), kCVReturnSuccess);
    CVPixelBufferRelease(image);

    bool completed = false;
    constexpr size_t bytes = size * size * 4;
    void* pixels = calloc(1, bytes);
    PixelBufferDescriptor readback(pixels, bytes, PixelDataFormat::RGBA, PixelDataType::UBYTE,
            1, 0, 0, size, [](void* buffer, size_t length, void* user) {
                auto* p = static_cast<uint8_t*>(buffer);
                for (size_t i = 0; i < length; i += 4) {
                    EXPECT_EQ(p[i], 0);
                    EXPECT_EQ(p[i + 1], 0);
                    EXPECT_EQ(p[i + 2], 255);
                    EXPECT_EQ(p[i + 3], 255);
                }
                *static_cast<bool*>(user) = true;
                free(buffer);
            }, &completed);
    api.readTexture(texture, 0, 0, 0, 0, size, size, std::move(readback));
    flushAndWait();
    EXPECT_TRUE(completed);
}

TEST_F(BackendTest, ReadConverted420AfterDestroy) {
    SKIP_IF(Backend::VULKAN, "External CV images are not supported here");
    SKIP_IF(Backend::WEBGPU, "External CV images are not supported here");
    SKIP_IF(Backend::OPENGL, "External CV images are not supported here");
    // Not divisible by the 16x16 conversion threadgroup; exercise bounds and padded CV rows.
    constexpr uint32_t size = 18;
    constexpr size_t imageCount = 8;
    struct Result { bool completed = false; bool correct = true; uint8_t luminance = 0; };
    Result results[imageCount];

    CFDictionaryRef surfaceAttributes = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void* keys[] = { kCVPixelBufferMetalCompatibilityKey, kCVPixelBufferIOSurfacePropertiesKey };
    const void* values[] = { kCFBooleanTrue, surfaceAttributes };
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    auto& api = getDriverApi();
    for (size_t imageIndex = 0; imageIndex < imageCount; imageIndex++) {
        CVPixelBufferRef image = nullptr;
        ASSERT_EQ(CVPixelBufferCreate(kCFAllocatorDefault, size, size,
                          kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, options, &image),
                kCVReturnSuccess);
        ASSERT_NE(image, nullptr);
        ASSERT_EQ(CVPixelBufferLockBaseAddress(image, 0), kCVReturnSuccess);
        results[imageIndex].luminance = uint8_t(48 + imageIndex * 20);
        for (size_t plane = 0; plane < 2; plane++) {
            auto* base = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image, plane));
            ASSERT_NE(base, nullptr);
            const size_t rowBytes = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
            const size_t rows = CVPixelBufferGetHeightOfPlane(image, plane);
            for (size_t row = 0; row < rows; row++) {
                std::memset(base + row * rowBytes,
                        plane == 0 ? results[imageIndex].luminance : 128, rowBytes);
            }
        }
        ASSERT_EQ(CVPixelBufferUnlockBaseAddress(image, 0), kCVReturnSuccess);
        api.setupExternalImage(image);
        auto texture = api.createTextureExternalImage(SamplerType::SAMPLER_EXTERNAL,
                TextureFormat::RGBA8, size, size,
                TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC, image);
        CVPixelBufferRelease(image);

        constexpr size_t bytes = size * size * 4;
        void* output = calloc(1, bytes);
        PixelBufferDescriptor readback(output, bytes, PixelDataFormat::RGBA, PixelDataType::UBYTE,
                1, 0, 0, size, [](void* buffer, size_t length, void* user) {
                    auto& result = *static_cast<Result*>(user);
                    auto* p = static_cast<uint8_t*>(buffer);
                    for (size_t i = 0; i < length; i += 4) {
                        for (size_t c = 0; c < 3; c++) {
                            const int delta = int(p[i + c]) - int(result.luminance);
                            result.correct = result.correct && delta >= -2 && delta <= 2;
                        }
                        result.correct = result.correct && p[i + 3] == 255;
                    }
                    result.completed = true;
                    free(buffer);
                }, &results[imageIndex]);
        api.readTexture(texture, 0, 0, 0, 0, size, size, std::move(readback));
        // Drop the handle before GPU completion; the conversion batch owns its CV inputs.
        api.destroyTexture(texture);
    }
    CFRelease(options);
    CFRelease(surfaceAttributes);
    flushAndWait();
    for (const auto& result : results) {
        EXPECT_TRUE(result.completed);
        EXPECT_TRUE(result.correct);
    }
}

TEST_F(BackendTest, RenderExternalImageHandle) {
    SKIP_IF(Backend::VULKAN, "b/453777319");
    SKIP_IF(Backend::WEBGPU, "External images aren't supported in WebGPU");
    SKIP_IF(Backend::OPENGL, "b/510158903");
    SKIP_IF(SkipEnvironment(OperatingSystem::CI, Backend::OPENGL), "b/453758594");
    auto& api = getDriverApi();

    TrianglePrimitive triangle(api);

    auto swapChain = addCleanup(createSwapChain());

    Shader shader = createShader(api, *mCleanup, sBackend);
    DescriptorSetHandle descriptorSet = shader.createDescriptorSet(api);

    backend::Handle<HwRenderTarget> defaultRenderTarget = addCleanup(
            api.createDefaultRenderTarget());

    // require users to create two Filament textures and have two material parameters
    // add a "plane" parameter to setExternalImage

    // Create a texture that will be backed by an external image.
    auto usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE;
    const NativeView& view = getNativeView();

    // Create an external image.
    CFStringRef keys[4];
    keys[0] = kCVPixelBufferCGBitmapContextCompatibilityKey;
    keys[1] = kCVPixelBufferCGImageCompatibilityKey;
    keys[2] = kCVPixelBufferOpenGLCompatibilityKey;
    keys[3] = kCVPixelBufferMetalCompatibilityKey;
    CFTypeRef values[4];
    int yes = 1;
    values[0] = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &yes);
    values[1] = values[0];
    values[2] = values[0];
    values[3] = values[0];
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault, (const void**)keys,
            (const void**)values, 4, nullptr, nullptr);
    CVPixelBufferRef pixBuffer = nullptr;
    CVReturn status =
            CVPixelBufferCreate(kCFAllocatorDefault, 1024, 1024, kCVPixelFormatType_32BGRA, options,
                    &pixBuffer);
    assert(status == kCVReturnSuccess);
    CFRelease(options);
    CFRelease(values[0]);

    // Fill image with checker-pattern.
    const size_t tileSize = 64;
    const uint32_t blue = 0xFF0000FF;   // BGRA format
    const uint32_t black = 0xFF000000;
    CVReturn lockStatus = CVPixelBufferLockBaseAddress(pixBuffer, 0);
    assert(lockStatus == kCVReturnSuccess);
    uint32_t* pix = (uint32_t*)CVPixelBufferGetBaseAddressOfPlane(pixBuffer, 0);
    assert(pix);
    for (size_t r = 0; r < 1024; r++) {
        for (size_t c = 0; c < 1024; c++) {
            size_t idx = r * 1024 + c;
            pix[idx] = (idx + tileSize * (r / tileSize % 2)) / tileSize % 2 == 0 ? blue : black;
        }
    }
    CVPixelBufferUnlockBaseAddress(pixBuffer, 0);

    auto* const platform = static_cast<PlatformMetal*>(getPlatform());
    auto externalImage = platform->createExternalImage(pixBuffer);
    ASSERT_TRUE(externalImage);

    api.setupExternalImage2(externalImage);
    backend::Handle<HwTexture> texture =
            addCleanup(api.createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
                    TextureFormat::RGBA8, 1024, 1024, usage, externalImage));

    // The command stream owns its copy of the handle, and setupExternalImage2 synchronously
    // retained the pixel buffer for the backend thread.
    externalImage.clear();

    // We're now free to release the buffer.
    CVBufferRelease(pixBuffer);

    PipelineState state = getColorWritePipelineState();
    shader.addProgramToPipelineState(state);

    RenderPassParams params = getClearColorDepthRenderPass();
    params.viewport = getFullViewport();

    api.startCapture(0);
    api.makeCurrent(swapChain, swapChain);
    api.beginFrame(0, 0, 0);

    api.updateDescriptorSetTexture(descriptorSet, 0, texture, {});
    api.bindDescriptorSet(descriptorSet, 0, {});

    // Render a triangle.
    api.beginRenderPass(defaultRenderTarget, params);
    state.primitiveType = PrimitiveType::TRIANGLES;
    state.vertexBufferInfo = triangle.getVertexBufferInfo();
    api.bindPipeline(state);
    api.bindRenderPrimitive(triangle.getRenderPrimitive());
    api.draw2(0, 3, 1);
    api.endRenderPass();

    api.flush();
    EXPECT_IMAGE(defaultRenderTarget,
            ScreenshotParams(screenWidth(), screenHeight(), "RenderExternalImage", 1206264951));
    api.commit(swapChain);
    api.endFrame(0);

    api.stopCapture(0);
    api.finish();
    flushAndWait();

}

} // namespace test
