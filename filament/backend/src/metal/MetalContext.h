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

#ifndef TNT_METALCONTEXT_H
#define TNT_METALCONTEXT_H

#include "MetalErrorQueue.h"
#include "MetalShaderCompiler.h"
#include "MetalState.h"

#include <backend/DriverEnums.h>

#include <CoreVideo/CVMetalTextureCache.h>
#include <Metal/Metal.h>
#include <QuartzCore/QuartzCore.h>

#include <utils/compiler.h>
#include <utils/FixedCircularBuffer.h>
#include <utils/Mutex.h>

#include <array>
#include <atomic>
#include <memory>
#include <stack>

#if defined(FILAMENT_METAL_PROFILING)
#include <os/log.h>
#include <os/signpost.h>
#endif

#include <tsl/robin_set.h>

@class FilamentMetal4RenderEncoder;

namespace filament {
namespace backend {

class MetalDriver;

struct DriverLifetimeTracker {
    explicit DriverLifetimeTracker(MetalDriver* driver) noexcept : driver(driver) {}
    utils::Mutex mutex;
    MetalDriver* driver UTILS_GUARDED_BY(mutex) = nullptr;
};

class MetalBlitter;
class MetalRenderTarget;
class MetalSwapChain;
class MetalTexture;
class MetalTimerQueryImpl;
struct MetalUniformBuffer;
struct MetalIndexBuffer;
struct MetalVertexBuffer;
struct MetalDescriptorSet;

constexpr static uint8_t MAX_SAMPLE_COUNT = 8;  // Metal devices support at most 8 MSAA samples

class MetalPushConstantBuffer {
public:
    void setPushConstant(PushConstantVariant value, uint8_t index);
    bool isDirty() const { return mDirty; }
    void setBytes(FilamentMetal4RenderEncoder* encoder, ShaderStage stage);
    std::vector<uint32_t> getWords() const;
    void clear();

private:
    std::vector<PushConstantVariant> mPushConstants;
    bool mDirty = false;
};

class MetalDynamicOffsets {
public:
    void setOffsets(uint32_t set, const uint32_t* offsets, uint32_t count) {
        assert(set < MAX_DESCRIPTOR_SET_COUNT);

        auto getStartIndexForSet = [&](uint32_t s) {
            uint32_t startIndex = 0;
            for (uint32_t i = 0; i < s; i++) {
                startIndex += mCounts[i];
            }
            return startIndex;
        };

        const bool resizeNecessary = mCounts[set] != count;
        if (UTILS_UNLIKELY(resizeNecessary)) {
            int delta = count - mCounts[set];

            auto thisSetStart = mOffsets.begin() + getStartIndexForSet(set);
            if (delta > 0) {
                mOffsets.insert(thisSetStart, delta, 0);
            } else {
                mOffsets.erase(thisSetStart, thisSetStart - delta);
            }

            mCounts[set] = count;
        }

        if (resizeNecessary ||
                !std::equal(
                        offsets, offsets + count, mOffsets.begin() + getStartIndexForSet(set))) {
            std::copy(offsets, offsets + count, mOffsets.begin() + getStartIndexForSet(set));
            mDirty = true;
        }
    }
    bool isDirty() const { return mDirty; }
    void setDirty(bool dirty) { mDirty = dirty; }

    std::pair<uint32_t, const uint32_t*> getOffsets() const {
        return { mOffsets.size(), mOffsets.data() };
    }

private:
    std::array<uint32_t, MAX_DESCRIPTOR_SET_COUNT> mCounts = { 0 };
    std::vector<uint32_t> mOffsets;
    bool mDirty = false;
};

struct MetalContext {
    MetalDriver* driver;
    id<MTLDevice> device = nullptr;
    id<MTL4CommandQueue> metal4Queue = nil;
    // Type-erased to keep MetalContext available on pre-Metal-4 deployment targets.
    std::shared_ptr<void> metal4Timeline;
    // Shared terminal status for both strict Metal 4 timelines.
    std::shared_ptr<void> metal4TerminalState;
    // Once set, GPU retirement was not proven; deferred destruction and pool reuse are disabled.
    bool metal4Quarantined = false;
    id metal4TemporalScaler = nil;
    uintptr_t metal4TemporalHistoryId = 0;
    uint32_t metal4TemporalInputWidth = 0;
    uint32_t metal4TemporalInputHeight = 0;
    uint32_t metal4TemporalOutputWidth = 0;
    uint32_t metal4TemporalOutputHeight = 0;
    MTLPixelFormat metal4TemporalColorFormat = MTLPixelFormatInvalid;
    MTLPixelFormat metal4TemporalDepthFormat = MTLPixelFormatInvalid;
    MTLPixelFormat metal4TemporalMotionFormat = MTLPixelFormatInvalid;
    MTLPixelFormat metal4TemporalOutputFormat = MTLPixelFormatInvalid;
    id metal4TemporalFence = nil;
    bool metal4TemporalFailed = false;
    // Optional MetalFX temporal denoised scaler, cached by input/output dimensions and formats.
    id metal4TemporalDenoisedScaler = nil;
    uintptr_t metal4TemporalDenoisedHistoryId = 0;
    uint32_t metal4TemporalDenoisedInputWidth = 0;
    uint32_t metal4TemporalDenoisedInputHeight = 0;
    uint32_t metal4TemporalDenoisedOutputWidth = 0;
    uint32_t metal4TemporalDenoisedOutputHeight = 0;
    MTLPixelFormat metal4TemporalDenoisedColorFormat = MTLPixelFormatInvalid;
    MTLPixelFormat metal4TemporalDenoisedDepthFormat = MTLPixelFormatInvalid;
    MTLPixelFormat metal4TemporalDenoisedMotionFormat = MTLPixelFormatInvalid;
    MTLPixelFormat metal4TemporalDenoisedNormalFormat = MTLPixelFormatInvalid;
    MTLPixelFormat metal4TemporalDenoisedDiffuseAlbedoFormat = MTLPixelFormatInvalid;
    MTLPixelFormat metal4TemporalDenoisedSpecularAlbedoFormat = MTLPixelFormatInvalid;
    MTLPixelFormat metal4TemporalDenoisedRoughnessFormat = MTLPixelFormatInvalid;
    MTLPixelFormat metal4TemporalDenoisedReactiveMaskFormat = MTLPixelFormatInvalid;
    MTLPixelFormat metal4TemporalDenoisedTransparencyOverlayFormat = MTLPixelFormatInvalid;
    MTLPixelFormat metal4TemporalDenoisedOutputFormat = MTLPixelFormatInvalid;
    id metal4TemporalDenoisedFence = nil;
    bool metal4TemporalDenoisedLogged = false;
    bool metal4TemporalDenoisedFailed = false;
    // A separate queue/timeline is owned by the asynchronous worker in strict Metal 4 mode.
    id metal4AsyncQueue = nil;
    std::shared_ptr<void> metal4AsyncTimeline;
    id metal4Compiler = nil;
    // Driver-thread-only batch of consecutive synchronous buffer uploads.
    std::shared_ptr<void> pendingMetal4BufferUploads;
    // Native drawables acquired this frame, including swap chains that are no longer current.
    tsl::robin_set<MetalSwapChain*> metal4DrawableSwapChains;
    uint64_t metal4TimestampFrequency = 0;
    bool metal4MipmapLogged = false;
    bool metal4BufferUploadLogged = false;
    bool metal4TextureUploadLogged = false;
    bool metal4BlitLogged = false;
    bool metal4ReadbackCallbackLogged = false;
    bool metal4FenceLogged = false;
    bool metal4RenderLogged = false;
    bool metal4DrawableLogged = false;
    bool metal4ExternalTextureLogged = false;
    bool metal4ExternalConversionLogged = false;
    FilamentMetal4RenderEncoder* currentRenderPassEncoder = nil;
    uint32_t currentFrame = 0;
    MetalErrorQueue commandBufferErrors;

    std::atomic<bool> memorylessLimitsReached = false;

    // Supported features.
    bool supportsTextureSwizzling = false;
    bool supportsAutoDepthResolve = false;
    bool supportsMemorylessRenderTargets = false;
    bool supportsDepthClamp = false;
    bool supportsMetal4 = false;
    uint8_t maxColorRenderTargets = 4;
    struct {
        uint8_t common;
        uint8_t apple;
        uint8_t mac;
    } highestSupportedGpuFamily;

    struct {
        bool staticTextureTargetError;
    } bugs;

    // sampleCountLookup[requestedSamples] gives a <= sample count supported by the device.
    std::array<uint8_t, MAX_SAMPLE_COUNT + 1> sampleCountLookup;

    RenderPassFlags currentRenderPassFlags;
    MetalRenderTarget* currentRenderTarget = nullptr;
    bool validPipelineBound = false;
    bool currentRenderPassAbandoned = false;

    // State trackers.
    PipelineStateTracker pipelineState;
    DepthStencilStateTracker depthStencilState;
    CullModeStateTracker cullModeState;
    WindingStateTracker windingState;
    DepthClampStateTracker depthClampState;
    ScissorRectStateTracker scissorRectState;
    Handle<HwRenderPrimitive> currentRenderPrimitive;

    // State caches.
    DepthStencilStateCache depthStencilStateCache;
    PipelineStateCache pipelineStateCache;
    SamplerStateCache samplerStateCache;
    ArgumentEncoderCache argumentEncoderCache;

    PolygonOffset currentPolygonOffset = {0.0f, 0.0f};

    std::array<MetalPushConstantBuffer, Program::SHADER_TYPE_COUNT> currentPushConstants;

    // Keeps track of descriptor sets we've finalized for the current render pass.
    tsl::robin_set<MetalDescriptorSet*> finalizedDescriptorSets;
    std::array<MetalDescriptorSet*, MAX_DESCRIPTOR_SET_COUNT> currentDescriptorSets = {};
    MetalBufferBindings<MAX_DESCRIPTOR_SET_COUNT, ShaderStage::VERTEX> vertexDescriptorBindings;
    MetalBufferBindings<MAX_DESCRIPTOR_SET_COUNT, ShaderStage::FRAGMENT> fragmentDescriptorBindings;
    MetalDynamicOffsets dynamicOffsets;

    // Keeps track of all alive textures.
    tsl::robin_set<MetalTexture*> textures;


    MetalSwapChain* currentDrawSwapChain = nil;
    MetalSwapChain* currentReadSwapChain = nil;

    // External textures.
    CVMetalTextureCacheRef textureCache = nullptr;
    id<MTLComputePipelineState> externalImageMetal4ComputePipelineState = nil;

    // Empty texture used to prevent GPU errors when a sampler has been bound without a texture.
    id<MTLTexture> emptyTexture = nil;
    id<MTLBuffer> emptyBuffer = nil;

    MetalBlitter* blitter = nullptr;

    // Fences are supported on the macOS deployment target.
    API_AVAILABLE(macos(10.14), ios(12.0))
    MTLSharedEventListener* eventListener = nil;
    std::shared_ptr<DriverLifetimeTracker> driverLifetimeTracker;
    // signalId is incremented in the MetalFence constructor, which is called on
    // both the driver (MetalFence::encode) and main
    // threads (in createFenceS), so an atomic is necessary.
    std::atomic<uint64_t> signalId = 1;

    MetalTimerQueryImpl* timerQueryImpl;

    std::stack<const char*> groupMarkers;

    MTLViewport currentViewport;

    MetalShaderCompiler* shaderCompiler = nullptr;

#if defined(FILAMENT_METAL_PROFILING)
    // Logging and profiling.
    os_log_t log;
    os_signpost_id_t signpostId;
#endif
};

void initializeSupportedGpuFamilies(MetalContext* context);

void submitPendingCommands(MetalContext* context);

id<MTLTexture> getOrCreateEmptyTexture(MetalContext* context);

bool isInRenderPass(MetalContext* context);

} // namespace backend
} // namespace filament

#endif //TNT_METALCONTEXT_H
