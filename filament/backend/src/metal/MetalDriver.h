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

#ifndef TNT_FILAMENT_DRIVER_METALDRIVER_H
#define TNT_FILAMENT_DRIVER_METALDRIVER_H

#include <backend/DriverEnums.h>
#include "private/backend/Driver.h"
#include "DriverBase.h"

#include "private/backend/HandleAllocator.h"
#include "JobQueue.h"

#include <backend/SamplerDescriptor.h>

#include <os/availability.h>

#include <utils/FixedCapacityVector.h>
#include <utils/Log.h>
#include <utils/compiler.h>
#include <utils/debug.h>

#include <functional>
#include <memory>
#include <mutex>
#include <vector>
#include <deque>

@protocol MTLTexture;

namespace filament {
namespace backend {

class PlatformMetal;

class MetalBuffer;
class MetalProgram;
class MetalTexture;
struct MetalUniformBuffer;
struct MetalContext;
struct BufferState;

#ifndef FILAMENT_METAL_HANDLE_ARENA_SIZE_IN_MB
#define FILAMENT_METAL_HANDLE_ARENA_SIZE_IN_MB 8
#endif

class MetalDriver final : public DriverBase {
    explicit MetalDriver(PlatformMetal* platform, const Platform::DriverConfig& driverConfig) noexcept;
    ~MetalDriver() noexcept override;
    Dispatcher getDispatcher() const noexcept final;

public:
    static Driver* create(PlatformMetal* platform, const Platform::DriverConfig& driverConfig);

    MetalContext* getContext() { return mContext; }
    API_AVAILABLE(macos(26.0), ios(26.0))
    bool isMetal4TemporalSupported() const noexcept override;
    API_AVAILABLE(macos(26.0), ios(26.0))
    void metal4Temporal(Metal4TemporalConfig config) noexcept override;
    API_AVAILABLE(macos(26.0), ios(26.0))
    bool isMetal4TemporalDenoisedSupported() const noexcept override;
    API_AVAILABLE(macos(26.0), ios(26.0))
    void metal4TemporalDenoised(Metal4TemporalDenoisedConfig config) noexcept override;

    JobQueue* getJobQueue() const noexcept { return mJobQueue.get(); }
    JobWorker* getJobWorker() const noexcept { return mJobWorker.get(); }

    using DriverBase::scheduleDestroy;

private:

    friend class MetalSwapChain;
    friend struct MetalDescriptorSet;

    PlatformMetal& mPlatform;
    MetalContext* mContext;

    ShaderModel getShaderModel() const noexcept final;
    utils::FixedCapacityVector<ShaderLanguage> getShaderLanguages(
            ShaderLanguage preferredLanguage) const noexcept final;

    // Overrides the default implementation by wrapping the call to fn in an @autoreleasepool block.
    void execute(std::function<void(void)> const& fn) final;

    /*
     * Tasks run regularly on the driver thread.
     * Not thread-safe; tasks are run from the driver thead and must be enqueued from the driver
     * thread.
     */
    void runAtNextTick(const std::function<void()>& fn) noexcept;
    void executeTickOps() noexcept;
    std::vector<std::function<void()>> mTickOps;

    // Tasks regularly executed on the driver thread after a command buffer has completed
    struct DeferredTask {
        DeferredTask(uint64_t commandBufferId, utils::Invocable<void()>&& fn) noexcept
            : commandBufferId(commandBufferId), fn(std::move(fn)) {}
        uint64_t commandBufferId;     // after this command buffer completes
        utils::Invocable<void()> fn;  // execute this task
    };
    void executeAfterCurrentCommandBufferCompletes(utils::Invocable<void()>&& fn) noexcept;
    void executeDeferredOps() noexcept;
    std::deque<DeferredTask> mDeferredTasks;

#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
    // Returns true only when all submitted Metal 4 GPU events retired. A false result quarantines
    // the timeline state; it never treats a timeout as proof that the GPU stopped.
    API_AVAILABLE(macos(26.0), ios(26.0))
    bool waitForMetal4Idle(uint64_t timeoutMs) noexcept;
    API_AVAILABLE(macos(26.0), ios(26.0))
    void quarantineMetal4Timelines() noexcept;
#endif

    /*
     * Driver interface
     */

    template<typename T>
    friend class ConcreteDispatcher;

#define DECL_DRIVER_API(methodName, paramsDecl, params) \
    UTILS_ALWAYS_INLINE inline void methodName(paramsDecl);

#define DECL_DRIVER_API_SYNCHRONOUS(RetType, methodName, paramsDecl, params) \
    RetType methodName(paramsDecl) override;

#define DECL_DRIVER_API_RETURN(RetType, methodName, paramsDecl, params) \
    RetType methodName##S() noexcept override; \
    UTILS_ALWAYS_INLINE inline void methodName##R(RetType, paramsDecl);

#include "private/backend/DriverAPI.inc"

    /*
     * Memory management
     */

    HandleAllocatorMTL mHandleAllocator;

    template<typename D>
    Handle<D> alloc_handle() {
        return mHandleAllocator.allocate<D>();
    }

    template<typename D, typename B, typename ... ARGS>
    Handle<B> alloc_and_construct_handle(ARGS&& ... args) {
        return mHandleAllocator.allocateAndConstruct<D>(std::forward<ARGS>(args)...);
    }

    template<typename D, typename B>
    D* handle_cast(Handle<B> handle) noexcept {
        return mHandleAllocator.handle_cast<D*>(handle);
    }

    template<typename D, typename B>
    const D* handle_const_cast(const Handle<B>& handle) noexcept {
        return mHandleAllocator.handle_cast<D*>(handle);
    }

    template<typename D, typename B, typename ... ARGS>
    D* construct_handle(Handle<B>& handle, ARGS&& ... args) noexcept {
        return mHandleAllocator.construct<D>(handle, std::forward<ARGS>(args)...);
    }

    template<typename D, typename B>
    void destruct_handle(Handle<B>& handle) noexcept {
        auto* p = mHandleAllocator.handle_cast<D*>(handle);
        mHandleAllocator.deallocate(handle, p);
    }

    inline void setRenderPrimitiveBuffer(Handle<HwRenderPrimitive> rph, PrimitiveType pt,
            Handle<HwVertexBuffer> vbh, Handle<HwIndexBuffer> ibh);

    void enumerateBoundBuffers(BufferObjectBinding bindingType,
            const std::function<void(const BufferState&, MetalBuffer*, uint32_t)>& f);

    void readTextureCommon(id<MTLTexture> srcTexture, uint8_t level, uint16_t layer, uint32_t x,
            uint32_t y, uint32_t width, uint32_t height, PixelBufferDescriptor&& data,
            std::shared_ptr<void> sourceLifetime = {});

    backend::StereoscopicType const mStereoscopicType;
    backend::AsynchronousMode const mAsynchronousMode;

    JobQueue::Ptr mJobQueue;
    JobWorker::Ptr mJobWorker;
};

} // namespace backend
} // namespace filament

#endif // TNT_FILAMENT_DRIVER_METALDRIVER_H
