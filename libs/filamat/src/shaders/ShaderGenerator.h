/*
 * Copyright (C) 2017 The Android Open Source Project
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

#ifndef TNT_FILAMENT_DETAILS_SHADERGENERATOR_H
#define TNT_FILAMENT_DETAILS_SHADERGENERATOR_H


#include "MaterialInfo.h"

#include <filamat/MaterialBuilder.h>

#include <private/filament/EngineEnums.h>
#include <private/filament/Variant.h>

#include <filament/MaterialEnums.h>

#include <backend/DriverEnums.h>

#include <utils/CString.h>
#include <utils/sstream.h>

#include <string>

namespace filamat {

class ShaderGenerator {
public:
    ShaderGenerator(
            MaterialBuilder::PropertyList const& properties,
            MaterialBuilder::VariableList const& variables,
            MaterialBuilder::OutputList const& outputs,
            MaterialBuilder::PreprocessorDefineList const& defines,
            MaterialBuilder::ConstantList const& constants,
            MaterialBuilder::PushConstantList const& pushConstants,
            utils::CString const& materialCode,
            size_t lineOffset,
            utils::CString const& materialVertexCode,
            size_t vertexLineOffset,
            MaterialBuilder::MaterialDomain materialDomain) noexcept;

    // Direct Metal source generation emits native-MSL stage interfaces, descriptor bindings,
    // motion-vector transforms, and the initial unlit material parameter path.
    std::string createSurfaceVertexMslProgram(
            filament::Variant variant, filament::backend::FeatureLevel featureLevel,
            MaterialInfo const& material, uint32_t apiLevel) const noexcept;

    std::string createSurfaceFragmentMslProgram(
            filament::Variant variant, filament::backend::FeatureLevel featureLevel,
            MaterialInfo const& material, uint32_t apiLevel) const noexcept;

    static std::string createFullscreenVertexMslProgram(
            MaterialInfo const& material, bool applyViewport);
    static std::string createColorGradingFragmentMslProgram(
            MaterialInfo const& material, bool subpass, bool translucent);
    static std::string createBlitFragmentMslProgram(MaterialInfo const& material);
    static std::string createDebugMotionVectorsFragmentMslProgram(MaterialInfo const& material);

private:
    static bool hasSkinningOrMorphing(
            filament::Variant variant,
            MaterialBuilder::FeatureLevel featureLevel) noexcept;

    static bool hasStereo(
            filament::Variant variant,
            MaterialBuilder::FeatureLevel featureLevel) noexcept;

    static bool hasLighting(MaterialInfo const& material, filament::Variant variant) noexcept;

    MaterialBuilder::PropertyList mProperties;
    MaterialBuilder::VariableList mVariables;
    uint32_t mPositionVaryingMask = 0;
    MaterialBuilder::OutputList mOutputs;
    MaterialBuilder::MaterialDomain mMaterialDomain;
    MaterialBuilder::PreprocessorDefineList mDefines;
    MaterialBuilder::ConstantList mConstants;
    MaterialBuilder::PushConstantList mPushConstants;
    utils::CString mMaterialFragmentCode;   // fragment or compute code
    utils::CString mMaterialVertexCode;
    size_t mMaterialLineOffset;
    size_t mMaterialVertexLineOffset;
    bool mIsMaterialVertexShaderEmpty;
};

} // namespace filament

#endif // TNT_FILAMENT_DETAILS_SHADERGENERATOR_H
