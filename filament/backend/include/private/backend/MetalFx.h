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

#ifndef TNT_FILAMENT_BACKEND_PRIVATE_METALFX_H
#define TNT_FILAMENT_BACKEND_PRIVATE_METALFX_H

#include <backend/Handle.h>

#include <math/mat4.h>

#include <stdint.h>

namespace filament::backend {

/**
 * Per-frame inputs for the optional Metal 4 temporal denoised scaler.
 *
 * The denoiser semantic textures are deliberately handles rather than native Metal objects.
 * MetalDriver resolves them and registers every allocation with Metal4CommandBatch. The current
 * producer supplies normal, diffuseAlbedo, specularAlbedo, roughness, reactiveMask, and
 * transparencyOverlay; optional handles remain valid for fallback callers.
 */
struct Metal4TemporalConfig {
    TextureHandle color;
    TextureHandle depth;
    TextureHandle motion;
    TextureHandle output;

    math::mat4f worldToView;
    math::mat4f viewToClip;

    uint32_t inputWidth = 0;
    uint32_t inputHeight = 0;
    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;
    uintptr_t historyId = 0; // Opaque identity of the View's history; never dereferenced.

    float jitterOffsetX = 0.0f;
    float jitterOffsetY = 0.0f;
    float motionVectorScaleX = 0.0f;
    float motionVectorScaleY = 0.0f;
    float preExposure = 1.0f;
    bool depthReversed = true;
    bool shouldResetHistory = false;
};

struct Metal4TemporalDenoisedConfig : Metal4TemporalConfig {
    TextureHandle diffuseAlbedo;
    TextureHandle specularAlbedo;
    TextureHandle normal;
    TextureHandle roughness;
    TextureHandle reactiveMask;
    TextureHandle transparencyOverlay;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_PRIVATE_METALFX_H
