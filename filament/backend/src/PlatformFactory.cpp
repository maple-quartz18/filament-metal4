/*
 * Copyright (C) 2018 The Android Open Source Project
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

#include <private/backend/PlatformFactory.h>

#include <private/utils/Tracing.h>

#include <utils/debug.h>

#if defined (FILAMENT_SUPPORTS_METAL)
namespace filament::backend {
filament::backend::Platform* createDefaultMetalPlatform();
}
#endif // FILAMENT_SUPPORTS_METAL

#include "noop/PlatformNoop.h"

namespace filament::backend {

// Creates the platform-specific Platform object. The caller takes ownership and is
// responsible for destroying it. Initialization of the backend API is deferred until
// createDriver(). The passed-in backend hint is replaced with the resolved backend.
Platform* PlatformFactory::create(Backend* backend) noexcept {
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);
    assert_invariant(backend);

    if (*backend == Backend::DEFAULT) {
#if defined(FILAMENT_SUPPORTS_METAL)
        *backend = Backend::METAL;
#else
        *backend = Backend::NOOP;
#endif
    }
    if (*backend == Backend::NOOP) {
        return new PlatformNoop();
    }
    if (*backend == Backend::METAL) {
#if defined(FILAMENT_SUPPORTS_METAL)
        return createDefaultMetalPlatform();
#else
        return nullptr;
#endif
    }
    return nullptr;
}

// destroys a Platform created by create()
void PlatformFactory::destroy(Platform** platform) noexcept {
    delete *platform;
    *platform = nullptr;
}

} // namespace filament::backend
