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

#if defined(__MAC_26_0) || defined(__IPHONE_26_0) || defined(__TVOS_26_0)
namespace filament::backend {

struct MetalContext;

// Transitional adapter for the subset of Metal 3 render-encoder calls used by MetalDriver.
// For drawable-backed passes the caller supplies the drawable and its layer-owned residency set.
API_AVAILABLE(macos(26.0), ios(26.0))
id<MTLRenderCommandEncoder> createMetal4HybridRenderEncoder(
        MetalContext& context, MTLRenderPassDescriptor* descriptor,
        id<CAMetalDrawable> drawable, id<MTLResidencySet> drawableResidency) noexcept;

// Encodes into an existing batch without submitting it; safe for a worker-owned batch.
API_AVAILABLE(macos(26.0), ios(26.0))
id<MTLRenderCommandEncoder> createMetal4BatchRenderEncoder(
        MetalContext& context, MTLRenderPassDescriptor* descriptor,
        Metal4CommandBatch& batch) noexcept;

// Returns the active batch only for our transitional adapter.
API_AVAILABLE(macos(26.0), ios(26.0))
Metal4CommandBatch* getMetal4RenderBatch(id<MTLRenderCommandEncoder> encoder) noexcept;

} // namespace filament::backend
#endif

#endif // TNT_METAL4RENDERADAPTER_H
