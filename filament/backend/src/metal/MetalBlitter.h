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

#ifndef TNT_METALBLITTER_H
#define TNT_METALBLITTER_H

#include <backend/DriverEnums.h>

#include <utils/Hash.h>
#include <utils/Mutex.h>

#include <Metal/Metal.h>
#include <tsl/robin_map.h>

#include <memory>

namespace filament::backend {

struct MetalContext;
#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
class API_AVAILABLE(macos(26.0), ios(26.0)) Metal4CommandBatch;
#endif

/**
 * MetalBlitter provides GPU blitting operations for texture copying and format conversions.
 *
 * Thread-safety:
 * MetalBlitter can be called concurrently from the driver thread and worker threads.
 */
class MetalBlitter {

public:

    explicit MetalBlitter(MetalContext& context) noexcept;

    struct BlitArgs {
        struct Attachment {
            id<MTLTexture> texture = nil;
            MTLRegion region = {};
            uint8_t level = 0;
            uint32_t slice = 0;      // must be 0 on source attachment
            std::shared_ptr<void> lifetime; // optional backing object, e.g. CVMetalTexture
            id drawable = nil;          // optional CAMetalDrawable
            id drawableResidency = nil; // layer-owned residency set for drawable
        };

        // Valid source formats:       2D, 2DArray, 2DMultisample, 3D
        // Valid destination formats:  2D, 2DArray, 3D, Cube
        Attachment source;
        Attachment destination;
        SamplerMagFilter filter;

        bool destinationIsFullAttachment() const {
            return destination.texture.width == destination.region.size.width &&
                   destination.texture.height == destination.region.size.height;
        }
    };

    /**
     * Executes a blit operation into the provided command buffer. A nil buffer is allowed only on
     * the driver thread and permits optional hybrid submission. Non-nil calls are thread-safe.
     */
    void blit(id<MTLCommandBuffer> cmdBuffer, const BlitArgs& args, const char* label);

#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
    // Encode a format-converting render blit into a worker-owned Metal 4 batch.
    API_AVAILABLE(macos(26.0), ios(26.0))
    bool encodeMetal4Blit(Metal4CommandBatch& batch, const BlitArgs& args, const char* label);
#endif

    /**
     * Free resources. Should be called at least once per process when no further calls to blit will
     * occur. Thread-safe.
     */
    void shutdown() noexcept;

private:

    static void setupAttachment(MTLRenderPassAttachmentDescriptor* descriptor,
            const BlitArgs& args, uint32_t depthPlane);

    struct BlitFunctionKey {
        enum DataFormat : uint8_t {
            FLOAT,
            UINT,
            INT
        };
        bool msaaColorSource{};
        bool sources3D{};
        DataFormat inputFormat{};
        DataFormat outputFormat{};

        bool isValid() const noexcept {
            // MSAA 3D textures do not exist.
            bool const hasMsaa = msaaColorSource;
            return !(hasMsaa && sources3D);
        }

        bool operator==(const BlitFunctionKey& rhs) const noexcept {
            return msaaColorSource == rhs.msaaColorSource && sources3D == rhs.sources3D &&
                   inputFormat == rhs.inputFormat && outputFormat == rhs.outputFormat;
        }
    };

    bool blitFastPath(id<MTLCommandBuffer> cmdBuffer,
            const BlitArgs& args, const char* label);

    void blitSlowPath(id<MTLCommandBuffer> cmdBuffer,
            const BlitArgs& args, const char* label);

    void blitDepthPlane(id <MTLCommandBuffer> cmdBuffer, const BlitArgs& args,
            uint32_t depthPlaneSource, uint32_t depthPlaneDest, const char* label,
            void* externalBatch = nullptr);

    struct BlitShader {
        id<MTLFunction> function = nil;
        id metal4Descriptor = nil;
    };

    BlitShader compileFragmentFunction(BlitFunctionKey key) const;

    /**
     * Returns the cached blit vertex shader function, compiling it if necessary. Thread-safe.
     */
    BlitShader getBlitVertexFunction();

    /**
     * Returns the cached blit fragment shader function for the specified key, compiling it if
     * necessary. Thread-safe.
     */
    BlitShader getBlitFragmentFunction(BlitFunctionKey key);

    MetalContext& mContext;

    mutable utils::Mutex mLock;

    using HashFn = utils::hash::MurmurHashFn<BlitFunctionKey>;
    tsl::robin_map<BlitFunctionKey, BlitShader, HashFn> mBlitFunctions UTILS_GUARDED_BY(mLock);

    BlitShader mVertexFunction UTILS_GUARDED_BY(mLock);
};

} // namespace filament::backend


#endif //TNT_METALBLITTER_H
