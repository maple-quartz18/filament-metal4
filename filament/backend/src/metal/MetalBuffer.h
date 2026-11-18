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

#ifndef TNT_FILAMENT_DRIVER_METALBUFFER_H
#define TNT_FILAMENT_DRIVER_METALBUFFER_H

#include "MetalContext.h"
#include "MetalFlags.h"
#include "MetalUtils.h"

#include <backend/DriverEnums.h>
#include <backend/platforms/PlatformMetal.h>

#include <utils/compiler.h>

#include <Metal/Metal.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <utility>

namespace filament::backend {

class ScopedAllocationTimer {
public:
    ScopedAllocationTimer(const char* name) : mBeginning(clock_t::now()), mName(name) {}
    ~ScopedAllocationTimer() {
        using namespace std::literals::chrono_literals;
        static constexpr std::chrono::seconds LONG_TIME_THRESHOLD = 10s;

        auto end = clock_t::now();
        std::chrono::duration<double, std::micro> allocationTimeMicroseconds = end - mBeginning;

        if (UTILS_UNLIKELY(allocationTimeMicroseconds > LONG_TIME_THRESHOLD)) {
            if (platform && platform->hasDebugUpdateStatFunc()) {
                char buffer[64];
                snprintf(buffer, sizeof(buffer), "filament.metal.long_buffer_allocation_time.%s",
                        mName);
                platform->debugUpdateStat(
                        buffer, static_cast<uint64_t>(allocationTimeMicroseconds.count()));
            }
        }
    }

    static void setPlatform(PlatformMetal* p) { platform = p; }

private:
    typedef std::chrono::steady_clock clock_t;

    static PlatformMetal* platform;

    std::chrono::time_point<clock_t> mBeginning;
    const char* mName;
};

class TrackedMetalBuffer {
public:

    static constexpr size_t EXCESS_BUFFER_COUNT = 30000;

    enum class Type {
        NONE = 0,
        GENERIC = 1,
        RING = 2,       // deprecated
        STAGING = 3,
        DESCRIPTOR_SET = 4,
    };
    static constexpr size_t TypeCount = 4;

    static constexpr auto toIndex(Type t) {
        assert_invariant(t != Type::NONE);
        switch (t) {
            case Type::NONE:
            case Type::GENERIC:
                return 0;
            case Type::RING:
                return 1;
            case Type::STAGING:
                return 2;
            case Type::DESCRIPTOR_SET:
                return 3;
        }
    }

    TrackedMetalBuffer() noexcept : mBuffer(nil) {}
    TrackedMetalBuffer(nullptr_t) noexcept : mBuffer(nil) {}
    TrackedMetalBuffer(id<MTLBuffer> buffer, Type type) : mBuffer(buffer), mType(type) {
        assert_invariant(type != Type::NONE);
        if (buffer) {
            aliveBuffers[toIndex(type)]++;
            mType = type;
            if (getAliveBuffers() >= EXCESS_BUFFER_COUNT) {
                if (platform && platform->hasDebugUpdateStatFunc()) {
                    platform->debugUpdateStat("filament.metal.excess_buffers_allocated",
                            TrackedMetalBuffer::getAliveBuffers());
                }
            }
        }
    }

    ~TrackedMetalBuffer() {
        if (mBuffer) {
            assert_invariant(mType != Type::NONE);
            aliveBuffers[toIndex(mType)]--;
        }
    }

    TrackedMetalBuffer(TrackedMetalBuffer&&) = delete;
    TrackedMetalBuffer(TrackedMetalBuffer const&) = delete;
    TrackedMetalBuffer& operator=(TrackedMetalBuffer const&) = delete;

    TrackedMetalBuffer& operator=(TrackedMetalBuffer&& rhs) noexcept {
        swap(rhs);
        return *this;
    }

    id<MTLBuffer> get() const noexcept { return mBuffer; }
    operator bool() const noexcept { return bool(mBuffer); }

    static uint64_t getAliveBuffers() {
        uint64_t sum = 0;
        for (const auto& v : aliveBuffers) {
            sum += v;
        }
        return sum;
    }

    static uint64_t getAliveBuffers(Type type) {
        assert_invariant(type != Type::NONE);
        return aliveBuffers[toIndex(type)];
    }
    static void setPlatform(PlatformMetal* p) { platform = p; }

private:
    void swap(TrackedMetalBuffer& other) noexcept {
        std::swap(mBuffer, other.mBuffer);
        std::swap(mType, other.mType);
    }

    id<MTLBuffer> mBuffer;
    Type mType = Type::NONE;

    static PlatformMetal* platform;
    static std::array<uint64_t, TypeCount> aliveBuffers;
};

class MetalBuffer {
public:

    MetalBuffer(MetalContext& context, BufferObjectBinding bindingType, BufferUsage usage,
         size_t size, bool forceGpuBuffer = false);
    ~MetalBuffer();

    [[nodiscard]] bool wasAllocationSuccessful() const noexcept { return mBuffer; }

    MetalBuffer(const MetalBuffer& rhs) = delete;
    MetalBuffer& operator=(const MetalBuffer& rhs) = delete;

    size_t getSize() const noexcept { return mBufferSize; }

    /**
     * Update the buffer with data inside src. Potentially allocates a new buffer allocation to hold
     * the bytes which will be released when the current frame is finished.
     */
    using TagResolver = utils::Invocable<const char*(void)>;
    void copyIntoBuffer(void* src, size_t size, size_t byteOffset,
            TagResolver&& getHandleTag);
    void copyIntoBufferUnsynchronized(void* src, size_t size,
            size_t byteOffset, TagResolver&& getHandleTag);

    /**
     * Denotes that this buffer is used for a draw call ensuring that its allocation remains valid
     * until the end of the current frame.
     *
     * @return The MTLBuffer representing the current state of the buffer to bind, it never returns
     * nil.
     */
    id<MTLBuffer> getGpuBufferForDraw() noexcept;

    void setLabel(const utils::ImmutableCString& label) {
#if FILAMENT_METAL_DEBUG_LABELS
        if (label.empty()) {
            return;
        }
        mBuffer.get().label = @(label.c_str_safe());
#endif
    }

private:
    TrackedMetalBuffer mBuffer;
    size_t mBufferSize = 0;
    MetalContext& mContext;
};

} // namespace filament::backend

#endif
