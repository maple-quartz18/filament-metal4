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

#include "ShaderGenerator.h"

#include "SibGenerator.h"
#include "UibGenerator.h"

#include <filamat/MaterialBuilder.h>

#include <private/filament/BufferInterfaceBlock.h>
#include <private/filament/DescriptorSets.h>
#include <private/filament/EngineEnums.h>
#include <private/filament/Variant.h>

#include <filament/MaterialEnums.h>

#include <backend/DriverEnums.h>

#include <utils/CString.h>
#include <utils/debug.h>
#include <utils/sstream.h>

#include <algorithm>
#include <cctype>
#include <iterator>
#include <string>
#include <string_view>

namespace filamat {

using namespace filament;
using namespace filament::backend;
using namespace utils;

namespace {

const char* getMslType(UniformType type) noexcept {
    switch (type) {
        case UniformType::BOOL:
            return "int";
        case UniformType::BOOL2:
            return "int2";
        case UniformType::BOOL3:
            return "int3";
        case UniformType::BOOL4:
            return "int4";
        case UniformType::FLOAT:
            return "float";
        case UniformType::FLOAT2:
            return "float2";
        case UniformType::FLOAT3:
            return "packed_float3";
        case UniformType::FLOAT4:
            return "float4";
        case UniformType::INT:
            return "int";
        case UniformType::INT2:
            return "int2";
        case UniformType::INT3:
            return "int3";
        case UniformType::INT4:
            return "int4";
        case UniformType::UINT:
            return "uint";
        case UniformType::UINT2:
            return "uint2";
        case UniformType::UINT3:
            return "uint3";
        case UniformType::UINT4:
            return "uint4";
        case UniformType::MAT3:
            return "float3x3";
        case UniformType::MAT4:
            return "float4x4";
        case UniformType::STRUCT:
            return "uint4";
    }
}

size_t getMslTypeSize(UniformType type) noexcept {
    switch (type) {
        case UniformType::BOOL:
        case UniformType::FLOAT:
        case UniformType::INT:
        case UniformType::UINT:
            return 4;
        case UniformType::BOOL2:
        case UniformType::FLOAT2:
        case UniformType::INT2:
        case UniformType::UINT2:
            return 8;
        case UniformType::BOOL3:
        case UniformType::FLOAT3:
        case UniformType::INT3:
        case UniformType::UINT3:
            return 12;
        case UniformType::BOOL4:
        case UniformType::FLOAT4:
        case UniformType::INT4:
        case UniformType::UINT4:
            return 16;
        case UniformType::MAT3:
            return 48;
        case UniformType::MAT4:
            return 64;
        case UniformType::STRUCT:
            return 16;
    }
}

void appendMslPadding(io::sstream& out, size_t& cursor, size_t target) {
    if (target <= cursor) {
        return;
    }
    out << "    uchar _padding" << cursor << "[" << (target - cursor) << "];\n";
    cursor = target;
}

void appendMslMaterialParams(io::sstream& out, BufferInterfaceBlock const& uib) {
    out << "struct MaterialParams {\n";
    size_t cursor = 0;
    for (auto const& field : uib.getFieldInfoList()) {
        const size_t offset = size_t(field.offset) * sizeof(uint32_t);
        appendMslPadding(out, cursor, offset);
        const char* type = getMslType(field.type);
        out << "    " << type << " " << field.name.c_str();
        if (field.isArray) {
            out << "[" << field.size << "]";
            cursor = offset + size_t(field.stride) * field.size * sizeof(uint32_t);
        } else {
            cursor = offset + getMslTypeSize(field.type);
        }
        out << ";\n";
    }
    out << "};\n\n";
}

void appendMslFrameUniforms(io::sstream& out) {
    auto const& uib = UibGenerator::getPerViewUib();
    auto const* clip = uib.getFieldInfo("clipFromWorldMatrix");
    auto const* clipTransform = uib.getFieldInfo("clipTransform");
    auto const* previous = uib.getFieldInfo("prevClipFromWorldMatrix");

    out << "struct FrameUniforms {\n";
    size_t cursor = 0;
    if (clip) {
        const size_t offset = size_t(clip->offset) * sizeof(uint32_t);
        appendMslPadding(out, cursor, offset);
        out << "    float4x4 clipFromWorldMatrix[" << clip->size << "];\n";
        cursor = offset + size_t(clip->stride) * clip->size * sizeof(uint32_t);
    }
    if (clipTransform) {
        const size_t offset = size_t(clipTransform->offset) * sizeof(uint32_t);
        appendMslPadding(out, cursor, offset);
        out << "    float4 clipTransform;\n";
        cursor = offset + sizeof(float) * 4;
    }
    if (previous) {
        const size_t offset = size_t(previous->offset) * sizeof(uint32_t);
        appendMslPadding(out, cursor, offset);
        out << "    float4x4 prevClipFromWorldMatrix;\n";
        cursor = offset + sizeof(float) * 16;
    }
    out << "};\n\n";
}

void appendMslObjectUniforms(io::sstream& out) {
    auto const& uib = UibGenerator::getPerRenderableUib();
    auto const* data = uib.getFieldInfo("data");
    const size_t count = data && data->size ? data->size : 1;

    out << "struct PerRenderableData {\n"
           "    float4x4 worldFromModelMatrix;\n"
           "    float3x3 worldFromModelNormalMatrix;\n"
           "    int morphTargetCount;\n"
           "    int flagsChannels;\n"
           "    int objectId;\n"
           "    float userData;\n"
           "    float4x4 prevWorldFromWorldMatrix;\n"
           "    float4 reserved[4];\n"
           "};\n"
           "struct ObjectUniforms {\n"
        << "    PerRenderableData data[" << count << "];\n"
        << "};\n\n";
}

const char* getMslTextureType(SamplerType type) noexcept {
    switch (type) {
        case SamplerType::SAMPLER_EXTERNAL:
        case SamplerType::SAMPLER_2D:
            return "texture2d";
        case SamplerType::SAMPLER_2D_ARRAY:
            return "texture2d_array";
        case SamplerType::SAMPLER_CUBEMAP:
            return "texturecube";
        case SamplerType::SAMPLER_CUBEMAP_ARRAY:
            return "texturecube_array";
        case SamplerType::SAMPLER_3D:
            return "texture3d";
    }
}

const char* getMslSamplerFormat(SamplerFormat format) noexcept {
    switch (format) {
        case SamplerFormat::INT:
            return "int";
        case SamplerFormat::UINT:
            return "uint";
        case SamplerFormat::FLOAT:
        case SamplerFormat::SHADOW:
            return "float";
    }
}

void appendMslSamplers(io::sstream& out, SamplerInterfaceBlock const& sib,
        ShaderStage stage) {
    for (auto const& sampler : sib.getSamplerInfoList()) {
        if (!hasShaderType(sampler.stages, stage)) {
            continue;
        }
        out << "    " << getMslTextureType(sampler.type)
            << (sampler.multisample ? "_ms" : "") << "<"
            << getMslSamplerFormat(sampler.format) << "> "
            << sampler.name.c_str() << " [[id(" << sampler.binding * 2 << ")]];\n"
            << "    sampler " << sampler.name.c_str() << "Smplr [[id("
            << sampler.binding * 2 + 1 << ")]];\n";
    }
}

bool isMaterialIdentifierChar(char const c) noexcept {
    return c == '_' || std::isalnum(static_cast<unsigned char>(c));
}

std::string_view nextMaterialToken(std::string_view& source) noexcept {
    while (!source.empty()) {
        if (std::isspace(static_cast<unsigned char>(source.front()))) {
            source.remove_prefix(1);
        } else if (source.starts_with("//")) {
            auto const end = source.find('\n', 2);
            source = end == std::string_view::npos ? std::string_view{} : source.substr(end + 1);
        } else if (source.starts_with("/*")) {
            auto const end = source.find("*/", 2);
            source = end == std::string_view::npos ? std::string_view{} : source.substr(end + 2);
        } else {
            size_t length = 1;
            if (isMaterialIdentifierChar(source.front())) {
                while (length < source.size() && isMaterialIdentifierChar(source[length])) {
                    ++length;
                }
            }
            auto const token = source.substr(0, length);
            source.remove_prefix(length);
            return token;
        }
    }
    return {};
}

std::string_view findMaterialAssignment(std::string_view source, std::string_view field) noexcept {
    for (auto token = nextMaterialToken(source); !token.empty(); token = nextMaterialToken(source)) {
        if (token != "material") {
            continue;
        }
        auto rhs = source;
        if (nextMaterialToken(rhs) != "." || nextMaterialToken(rhs) != field ||
                nextMaterialToken(rhs) != "=" || rhs.starts_with("=")) {
            continue;
        }
        auto const first = nextMaterialToken(rhs);
        if (first.empty() || first == ";") {
            continue;
        }
        for (auto part = nextMaterialToken(rhs); !part.empty(); part = nextMaterialToken(rhs)) {
            if (part == ";") {
                return { first.data(), size_t(part.data() - first.data()) };
            }
            if (part == "}") {
                break;
            }
        }
    }
    return {};
}

bool assignsModelPosition(std::string_view source, std::string_view name) noexcept {
    // This path lowers the direct getPosition() assignment, not arbitrary vertex DSL code.
    auto rhs = findMaterialAssignment(source, name);
    return nextMaterialToken(rhs) == "getPosition" && nextMaterialToken(rhs) == "(" &&
            nextMaterialToken(rhs) == ")" && nextMaterialToken(rhs).empty();
}

std::string findMslBaseColorExpression(std::string_view source, MaterialInfo const& material,
        MaterialBuilder::VariableList const& variables, uint32_t const positionVaryingMask) {
    auto const expression = findMaterialAssignment(source, "baseColor");
    auto remaining = expression;
    auto const first = nextMaterialToken(remaining);
    if (first == "materialParams" && nextMaterialToken(remaining) == ".") {
        auto const field = nextMaterialToken(remaining);
        if (material.uib.hasField(field)) {
            return "materialParams->" + std::string(field);
        }
        return {};
    }

    constexpr std::string_view variablePrefix = "variable_";
    if (first != "vec4" && first != "float4" && !first.starts_with(variablePrefix)) {
        return {};
    }

    // Copy punctuation and literals unchanged, and replace whole identifier tokens only.
    std::string result;
    remaining = expression;
    char const* cursor = expression.data();
    for (auto token = nextMaterialToken(remaining); !token.empty();
            token = nextMaterialToken(remaining)) {
        result.append(cursor, size_t(token.data() - cursor));
        cursor = token.data() + token.size();
        if (token == "vec2" || token == "vec3" || token == "vec4") {
            result += "float";
            result += token.back();
        } else if (token.starts_with(variablePrefix)) {
            auto const name = token.substr(variablePrefix.size());
            size_t slot = 0;
            for (; slot < MaterialBuilder::MATERIAL_VARIABLES_COUNT; ++slot) {
                if ((positionVaryingMask & (1u << slot)) && variables[slot].name == name) {
                    break;
                }
            }
            if (slot < MaterialBuilder::MATERIAL_VARIABLES_COUNT) {
                result += "in.vertex_custom" + std::to_string(slot);
            } else if (token.data() == first.data()) {
                // A bare varying without a lowered vertex assignment was not supported before.
                return {};
            } else {
                result += token;
            }
        } else {
            result += token;
        }
    }
    return result;
}

void appendMslVaryings(io::sstream& out, filament::Variant variant,
        MaterialInfo const& material, bool hasLighting, bool hasTbn, uint32_t positionVaryingMask) {
    // Custom varyings occupy locations 0-4. The builder disallows CUSTOM4 with COLOR.
    for (size_t i = 0; i < MaterialBuilder::MATERIAL_VARIABLES_COUNT; ++i) {
        if (positionVaryingMask & (1u << i)) {
            out << "    float4 vertex_custom" << i << " [[user(locn" << i << ")]];\n";
        }
    }
    if (material.requiredAttributes.test(COLOR)) {
        out << "    float4 vertex_color [[user(locn4)]];\n";
    }
    const bool hasUv0 = material.requiredAttributes.test(UV0);
    const bool hasUv1 = material.requiredAttributes.test(UV1);
    if (hasUv0 || hasUv1) {
        out << "    " << (hasUv1 ? "float4" : "float2")
            << " vertex_uv01 [[user(locn5)]];\n";
    }
    out << "    float4 vertex_worldPosition [[user(locn6)]];\n";
    if (material.requiredAttributes.test(TANGENTS)) {
        out << "    float3 vertex_worldNormal [[user(locn7)]];\n";
        if (hasTbn) {
            out << "    float4 vertex_worldTangent [[user(locn8)]];\n";
        }
    }
    out << "    float4 vertex_position [[user(locn9)]];\n";
    if (material.instanced) {
        out << "    int instance_index [[user(locn10)]];\n";
    }
    if (filament::Variant::isMotionVectorsVariant(variant)) {
        out << "    float4 vertex_motionCurrClip [[user(locn11)]];\n"
               "    float4 vertex_motionPrevClip [[user(locn12)]];\n";
    } else if (hasLighting && filament::Variant::isShadowReceiverVariant(variant)) {
        out << "    float4 vertex_lightSpacePosition [[user(locn11)]];\n";
    }
}

void appendMslVertexAttributes(io::sstream& out, AttributeBitset attributes) {
    auto const& database = MaterialBuilder::getAttributeDatabase();
    attributes.forEachSetBit([&](size_t index) {
        auto const& attribute = database[index];
        out << "    " << getMslType(attribute.type) << " "
            << attribute.getAttributeName() << " [[attribute(" << index << ")]];\n";
    });
}

void appendMslDescriptorSets(io::sstream& out, MaterialInfo const& material,
        ShaderStage stage) {
    appendMslFrameUniforms(out);
    appendMslObjectUniforms(out);
    if (!material.uib.isEmpty()) {
        appendMslMaterialParams(out, material.uib);
    }

    out << "struct spvDescriptorSetBuffer0 {\n"
           "    constant FrameUniforms* frameUniforms [[id(0)]];\n"
           "};\n"
           "struct spvDescriptorSetBuffer1 {\n"
           "    constant ObjectUniforms* objectUniforms [[id(0)]];\n"
           "};\n";
    if (!material.uib.isEmpty() || !material.sib.isEmpty()) {
        out << "struct spvDescriptorSetBuffer2 {\n"
               "    ";
        if (!material.uib.isEmpty()) {
            out << "constant MaterialParams* materialParams [[id(0)]];\n";
        }
        appendMslSamplers(out, material.sib, stage);
        out << "};\n";
    }
    out << "\n";
}

void appendMslFullscreenVaryings(io::sstream& out) {
    out << R"msl(
struct FullscreenVaryings {
    float4 position [[position]];
    float2 uv [[user(locn0)]];
};
)msl";
}

} // namespace

ShaderGenerator::ShaderGenerator(
        MaterialBuilder::PropertyList const& properties,
        MaterialBuilder::VariableList const& variables,
        MaterialBuilder::OutputList const& outputs,
        MaterialBuilder::PreprocessorDefineList const& defines,
        MaterialBuilder::ConstantList const& constants,
        MaterialBuilder::PushConstantList const& pushConstants,
        CString const& materialCode, size_t const lineOffset,
        CString const& materialVertexCode, size_t const vertexLineOffset,
        MaterialBuilder::MaterialDomain const materialDomain) noexcept {

    if (materialDomain == MaterialBuilder::MaterialDomain::COMPUTE) {
        // we shouldn't have a vertex shader in a compute material
        assert_invariant(materialVertexCode.empty());
    }

    // TODO: can be replaced with std::ranges once client fully supports c++20
    std::copy(std::begin(properties), std::end(properties), std::begin(mProperties));
    std::copy(std::begin(variables), std::end(variables), std::begin(mVariables));
    std::copy(std::begin(outputs), std::end(outputs), std::back_inserter(mOutputs));

    mMaterialFragmentCode = materialCode;
    mMaterialVertexCode = materialVertexCode;
    mIsMaterialVertexShaderEmpty = materialVertexCode.empty();
    mMaterialLineOffset = lineOffset;
    mMaterialVertexLineOffset = vertexLineOffset;
    mMaterialDomain = materialDomain;
    mDefines = defines;
    mConstants = constants;
    mPushConstants = pushConstants;

    if (mMaterialDomain == MaterialBuilder::MaterialDomain::SURFACE) {
        for (size_t i = 0; i < MaterialBuilder::MATERIAL_VARIABLES_COUNT; ++i) {
            if (!mVariables[i].name.empty() &&
                    assignsModelPosition(mMaterialVertexCode, mVariables[i].name)) {
                mPositionVaryingMask |= 1u << i;
            }
        }
    }

    if (mMaterialFragmentCode.empty()) {
        if (mMaterialDomain == MaterialBuilder::MaterialDomain::SURFACE) {
            mMaterialFragmentCode =
                    CString("void material(inout MaterialInputs m) {\n    prepareMaterial(m);\n}\n");
        } else if (mMaterialDomain == MaterialBuilder::MaterialDomain::POST_PROCESS) {
            mMaterialFragmentCode =
                    CString("void postProcess(inout PostProcessInputs p) {\n}\n");
        } else if (mMaterialDomain == MaterialBuilder::MaterialDomain::COMPUTE) {
            mMaterialFragmentCode =
                    CString("void compute() {\n}\n");
        }
    }
    if (mMaterialVertexCode.empty()) {
        if (mMaterialDomain == MaterialBuilder::MaterialDomain::SURFACE) {
            mMaterialVertexCode =
                    CString("void materialVertex(inout MaterialVertexInputs m) {\n}\n");
        } else if (mMaterialDomain == MaterialBuilder::MaterialDomain::POST_PROCESS) {
            mMaterialVertexCode =
                    CString("void postProcessVertex(inout PostProcessVertexInputs m) {\n}\n");
        }
    }
}

std::string ShaderGenerator::createSurfaceVertexMslProgram(
        filament::Variant const variant, MaterialBuilder::FeatureLevel const featureLevel,
        MaterialInfo const& material, uint32_t const apiLevel) const noexcept {
    (void) featureLevel;
    (void) apiLevel;

    AttributeBitset attributes = material.requiredAttributes;
    if (hasSkinningOrMorphing(variant, featureLevel)) {
        attributes.set(BONE_INDICES);
        attributes.set(BONE_WEIGHTS);
        if (material.useLegacyMorphing) {
            attributes.set(MORPH_POSITION_0);
            attributes.set(MORPH_POSITION_1);
            attributes.set(MORPH_POSITION_2);
            attributes.set(MORPH_POSITION_3);
            attributes.set(MORPH_TANGENTS_0);
            attributes.set(MORPH_TANGENTS_1);
            attributes.set(MORPH_TANGENTS_2);
            attributes.set(MORPH_TANGENTS_3);
        }
    }

    const bool hasTbn =
            mProperties[static_cast<int>(MaterialBuilder::Property::ANISOTROPY)] ||
            mProperties[static_cast<int>(MaterialBuilder::Property::NORMAL)] ||
            mProperties[static_cast<int>(MaterialBuilder::Property::BENT_NORMAL)] ||
            mProperties[static_cast<int>(MaterialBuilder::Property::CLEAR_COAT_NORMAL)];
    const bool lighting = hasLighting(material, variant);
    const bool hasOffset = material.uib.hasField("offset");
    const bool deviceDomain = material.vertexDomain == VertexDomain::DEVICE;

    io::sstream vs;
    vs << "#include <metal_stdlib>\n"
          "#include <simd/simd.h>\n"
          "using namespace metal;\n\n";
    appendMslDescriptorSets(vs, material, ShaderStage::VERTEX);
    vs << "struct FilamentDirectMslVertexIn {\n";
    appendMslVertexAttributes(vs, attributes);
    vs << "};\n\n"
          "struct FilamentDirectMslVertexOut {\n";
    appendMslVaryings(vs, variant, material, lighting, hasTbn, mPositionVaryingMask);
    vs << "    float4 position [[position]];\n"
          "};\n\n";

    vs << "vertex FilamentDirectMslVertexOut main0("
          "FilamentDirectMslVertexIn in [[stage_in]],\n"
          "        constant spvDescriptorSetBuffer0& spvDescriptorSet0 [[buffer(21)]],\n"
          "        constant spvDescriptorSetBuffer1& spvDescriptorSet1 [[buffer(22)]],\n";
    if (!material.uib.isEmpty() || !material.sib.isEmpty()) {
        vs << "        constant spvDescriptorSetBuffer2& spvDescriptorSet2 [[buffer(23)]],\n";
    }
    vs << "        constant uint* spvDynamicOffsets [[buffer(25)]],\n"
          "        uint gl_InstanceIndex [[instance_id]]) {\n"
          "    FilamentDirectMslVertexOut out = {};\n"
          "    uint instanceIndex = gl_InstanceIndex;\n"
          "    constant ObjectUniforms* objectUniforms =\n"
          "            (constant ObjectUniforms*)((constant char*)spvDescriptorSet1.objectUniforms +\n"
           "                    spvDynamicOffsets[0]);\n";
    if (!material.uib.isEmpty()) {
        vs << "    constant MaterialParams* materialParams =\n"
              "            (constant MaterialParams*)((constant char*)spvDescriptorSet2.materialParams +\n"
              "                    spvDynamicOffsets[2]);\n";
    }
    vs << "    float4 worldPosition = objectUniforms->data[instanceIndex].worldFromModelMatrix * "
           "in.mesh_position;\n";
    if (hasOffset) {
        vs << "    worldPosition.xyz += materialParams->offset;\n";
    }
    if (deviceDomain) {
        vs << "    float4 clipPosition = in.mesh_position;\n";
        if (material.vertexDomainDeviceJittered) {
            vs << "    float4 clipTransform = spvDescriptorSet0.frameUniforms->clipTransform;\n"
                  "    clipPosition.xy = clipPosition.xy * clipTransform.xy +\n"
                  "            clipPosition.w * clipTransform.zw;\n";
        }
        // Device-domain inputs are already in clip space, with unreversed depth in [-1, 1].
        vs << "    clipPosition.z = 0.5 * (clipPosition.w - clipPosition.z);\n";
    } else {
        vs << "    float4 clipPosition = spvDescriptorSet0.frameUniforms->clipFromWorldMatrix[0] * "
              "worldPosition;\n";
    }
    vs << "    out.vertex_worldPosition = worldPosition;\n"
           "    out.vertex_position = clipPosition;\n"
           "    out.position = clipPosition;\n";
    for (size_t i = 0; i < MaterialBuilder::MATERIAL_VARIABLES_COUNT; ++i) {
        if (mPositionVaryingMask & (1u << i)) {
            vs << "    out.vertex_custom" << i << " = in.mesh_position;\n";
        }
    }
    if (material.instanced) {
        vs << "    out.instance_index = int(instanceIndex);\n";
    }
    if (material.requiredAttributes.test(COLOR)) {
        vs << "    out.vertex_color = in.mesh_color;\n";
    }
    if (material.requiredAttributes.test(UV0) || material.requiredAttributes.test(UV1)) {
        if (material.requiredAttributes.test(UV1)) {
            vs << "    out.vertex_uv01 = float4(in.mesh_uv0, in.mesh_uv1);\n";
        } else {
            vs << "    out.vertex_uv01 = in.mesh_uv0;\n";
        }
    }
    if (material.requiredAttributes.test(TANGENTS)) {
        vs << "    out.vertex_worldNormal = float3(0.0, 0.0, 1.0);\n";
        if (hasTbn) {
            vs << "    out.vertex_worldTangent = float4(1.0, 0.0, 0.0, 1.0);\n";
        }
    }
    if (filament::Variant::isMotionVectorsVariant(variant)) {
        if (deviceDomain) {
            vs << "    out.vertex_motionCurrClip = out.vertex_motionPrevClip = "
                  "float4(0.0, 0.0, 0.0, 1.0);\n";
        } else {
            // Project both positions through the previous camera to isolate object motion.
            vs << "    float4 previousWorldPosition =\n"
                  "            objectUniforms->data[instanceIndex].prevWorldFromWorldMatrix * worldPosition;\n"
                  "    out.vertex_motionCurrClip =\n"
                  "            spvDescriptorSet0.frameUniforms->prevClipFromWorldMatrix * worldPosition;\n"
                  "    out.vertex_motionPrevClip =\n"
                  "            spvDescriptorSet0.frameUniforms->prevClipFromWorldMatrix * previousWorldPosition;\n";
        }
    } else if (lighting && filament::Variant::isShadowReceiverVariant(variant)) {
        vs << "    out.vertex_lightSpacePosition = float4(0.0);\n";
    }
    vs << "    return out;\n"
          "}\n";
    return vs.c_str();
}

std::string ShaderGenerator::createSurfaceFragmentMslProgram(
        filament::Variant const variant, MaterialBuilder::FeatureLevel const featureLevel,
        MaterialInfo const& material, uint32_t const apiLevel) const noexcept {
    (void) featureLevel;
    (void) apiLevel;

    const bool lighting = hasLighting(material, variant);
    const bool hasTbn =
            mProperties[static_cast<int>(MaterialBuilder::Property::ANISOTROPY)] ||
            mProperties[static_cast<int>(MaterialBuilder::Property::NORMAL)] ||
            mProperties[static_cast<int>(MaterialBuilder::Property::BENT_NORMAL)] ||
            mProperties[static_cast<int>(MaterialBuilder::Property::CLEAR_COAT_NORMAL)];

    io::sstream fs;
    fs << "#include <metal_stdlib>\n"
          "using namespace metal;\n\n";
    const bool motionVectors = filament::Variant::isMotionVectorsVariant(variant);
    const bool masked = material.blendingMode == BlendingMode::MASKED;
    const bool evaluateColor = !motionVectors || masked;
    const bool bindMaterialParams = evaluateColor && !material.uib.isEmpty();
    const bool bindMaterialSet = bindMaterialParams || (evaluateColor && !material.sib.isEmpty());
    if (bindMaterialSet) {
        appendMslDescriptorSets(fs, material, ShaderStage::FRAGMENT);
    }
    fs << "struct FilamentDirectMslFragmentIn {\n";
    appendMslVaryings(fs, variant, material, lighting, hasTbn, mPositionVaryingMask);
    fs << "};\n\n";
    const bool gbuffer = filament::Variant::isGBufferVariant(variant);
    const bool gbufferOverlay = filament::Variant::isGBufferOverlayVariant(variant);
    if (motionVectors) {
        fs << "fragment float2 main0(FilamentDirectMslFragmentIn in [[stage_in]]";
    } else if (gbuffer) {
        fs << "struct FilamentDirectMslFragmentOut {\n";
        if (gbufferOverlay) {
            fs << "    float reactiveMask [[color(0)]];\n"
                  "    float4 transparencyOverlay [[color(1)]];\n";
        } else {
            fs << "    float4 normal [[color(0)]];\n"
                  "    float4 diffuseAlbedo [[color(1)]];\n"
                  "    float4 specularAlbedo [[color(2)]];\n"
                  "    float roughness [[color(3)]];\n"
                  "    float reactiveMask [[color(4)]];\n"
                  "    float4 transparencyOverlay [[color(5)]];\n";
        }
        fs << "};\n\n"
              "fragment FilamentDirectMslFragmentOut main0(FilamentDirectMslFragmentIn in [[stage_in]]";
    } else {
        fs << "fragment float4 main0(FilamentDirectMslFragmentIn in [[stage_in]]";
    }
    if (bindMaterialSet) {
        fs << ",\n        constant spvDescriptorSetBuffer2& spvDescriptorSet2 [[buffer(23)]]";
    }
    if (bindMaterialParams) {
        fs << ",\n        constant uint* spvDynamicOffsets [[buffer(25)]]";
    }
    fs << ") {\n";
    if (gbuffer) {
        fs << "    FilamentDirectMslFragmentOut out = {};\n";
    }
    if (bindMaterialParams) {
        fs << "    constant MaterialParams* materialParams =\n"
              "            (constant MaterialParams*)((constant char*)spvDescriptorSet2.materialParams +\n"
              "                    spvDynamicOffsets[2]);\n";
    }
    if (evaluateColor) {
        fs << "    float4 color = float4(1.0);\n";
        auto const materialColor = findMslBaseColorExpression(
                mMaterialFragmentCode, material, mVariables, mPositionVaryingMask);
        if (!materialColor.empty()) {
            fs << "    color = " << materialColor << ";\n";
        } else if (material.sib.hasSampler("albedo") &&
                std::string_view(mMaterialFragmentCode.c_str_safe()).find("getColor()") !=
                        std::string_view::npos &&
                std::string_view(mMaterialFragmentCode.c_str_safe()).find(
                        "texture(materialParams_albedo") != std::string_view::npos) {
            fs << "    float2 uiBlitUv = in.vertex_uv01;\n"
                  "    uiBlitUv.y = 1.0f - uiBlitUv.y;\n"
                  "    color = in.vertex_color * spvDescriptorSet2.albedo.sample(\n"
                  "            spvDescriptorSet2.albedoSmplr, uiBlitUv);\n"
                  "    color.rgb *= color.a;\n";
        } else if (material.uib.hasField("color")) {
            fs << "    color = materialParams->color;\n";
        } else if (material.uib.hasField("baseColor")) {
            fs << "    color = materialParams->baseColor;\n";
        }
        if (masked) {
            fs << "    if (color.a < materialParams->_maskThreshold) {\n"
                  "        discard_fragment();\n"
                  "    }\n";
        }
    }
    if (motionVectors) {
        fs << "    float4 currentClip = in.vertex_motionCurrClip;\n"
              "    float4 previousClip = in.vertex_motionPrevClip;\n"
              "    if (all(currentClip == previousClip)) {\n"
              "        return float2(0.0);\n"
              "    }\n"
              "    if (min(currentClip.w, previousClip.w) <= 1.0e-6) {\n"
              "        return float2(2.0);\n"
              "    }\n"
              "    float2 currentUv = currentClip.xy * (0.5 / currentClip.w) + 0.5;\n"
              "    float2 previousUv = previousClip.xy * (0.5 / previousClip.w) + 0.5;\n"
              "    currentUv.y = 1.0 - currentUv.y;\n"
              "    previousUv.y = 1.0 - previousUv.y;\n"
              "    return clamp(currentUv - previousUv,\n"
              "            float2(-2.0), float2(2.0));\n";
    } else if (gbufferOverlay) {
        fs << "    out.reactiveMask = color.a;\n"
              "    out.transparencyOverlay = color;\n"
              "    return out;\n";
    } else if (gbuffer) {
        fs << "    out.normal = float4(0.0, 0.0, 1.0, 1.0);\n"
              "    out.diffuseAlbedo = float4(color.rgb, 1.0);\n"
              "    out.specularAlbedo = float4(0.0);\n"
              "    out.roughness = 1.0;\n"
              "    out.reactiveMask = 0.0;\n"
              "    out.transparencyOverlay = float4(0.0);\n"
              "    return out;\n";
    } else {
        fs << "    return color;\n";
    }
    fs << "}\n";
    return fs.c_str();
}

std::string ShaderGenerator::createFullscreenVertexMslProgram(
        MaterialInfo const& material, bool const applyViewport) {
    io::sstream vs;
    vs << "#include <metal_stdlib>\nusing namespace metal;\n";
    appendMslFullscreenVaryings(vs);
    if (applyViewport) {
        appendMslMaterialParams(vs, material.uib);
        vs << R"msl(
struct FullscreenVertexMaterialSet {
    constant MaterialParams* materialParams [[id(0)]];
};
)msl";
    }
    vs << R"msl(
struct FullscreenVertexIn {
    float4 position [[attribute(0)]];
};

vertex FullscreenVaryings main0(FullscreenVertexIn in [[stage_in]])msl";
    if (applyViewport) {
        vs << R"msl(,
        constant FullscreenVertexMaterialSet& materialSet [[buffer(23)]],
        constant uint* spvDynamicOffsets [[buffer(25)]])msl";
    }
    vs << R"msl() {
    FullscreenVaryings out;
    out.position = in.position;
    out.position.z = 0.5f - in.position.z * 0.5f;
    out.uv = in.position.xy * 0.5f + 0.5f;
)msl";
    if (applyViewport) {
        vs << R"msl(
    constant auto& params = *reinterpret_cast<constant MaterialParams*>(
            reinterpret_cast<constant char*>(materialSet.materialParams) + spvDynamicOffsets[2]);
    out.uv = params.viewport.xy + out.uv * params.viewport.zw;
    out.uv.y = 1.0f - out.uv.y;
)msl";
    }
    vs << "    return out;\n}\n";
    return vs.c_str();
}

std::string ShaderGenerator::createColorGradingFragmentMslProgram(
        MaterialInfo const& material, bool const subpass, bool const translucent) {
    io::sstream fs;
    fs << "#include <metal_stdlib>\nusing namespace metal;\n";
    appendMslFullscreenVaryings(fs);
    appendMslMaterialParams(fs, material.uib);
    fs << "struct ColorGradingFrameUniforms {\n";
    size_t cursor = 0;
    auto const& frameUib = UibGenerator::getPerViewUib();
    if (!subpass) {
        auto const* view = frameUib.getFieldInfo("viewFromWorldMatrix");
        const size_t offset = size_t(view->offset) * sizeof(uint32_t);
        appendMslPadding(fs, cursor, offset);
        fs << "    float4x4 viewFromWorldMatrix;\n";
        cursor = offset + sizeof(float) * 16;
    }
    auto const* resolution = frameUib.getFieldInfo("resolution");
    appendMslPadding(fs, cursor, size_t(resolution->offset) * sizeof(uint32_t));
    fs << R"msl(    float4 resolution;
};
struct ColorGradingFrameSet {
    constant ColorGradingFrameUniforms* frameUniforms [[id(0)]];
};
struct ColorGradingMaterialSet {
    constant MaterialParams* materialParams [[id(0)]];
)msl";
    appendMslSamplers(fs, material.sib, ShaderStage::FRAGMENT);
    fs << "};\n"
          "constant bool isOneDimensional [[function_constant("
       << CONFIG_MAX_INTERNAL_SPEC_CONSTANTS << ")]];\n"
          "constant bool isLDR [[function_constant("
       << CONFIG_MAX_INTERNAL_SPEC_CONSTANTS + 1 << ")]];\n";

    fs << R"msl(
float3 applyVignette(float3 color, float2 uv, float4 params, float3 tint) {
    float2 distance = abs(uv - 0.5f) * params.x;
    distance.x *= params.z;
    distance = pow(saturate(distance), float2(params.y));
    const float amount = pow(saturate(1.0f - dot(distance, distance)), params.w * 5.0f);
    return color * mix(tint, float3(1.0f), amount);
}

float triangleNoise(float2 uv) {
    uv = fract(uv * float2(5.3987f, 5.4421f));
    uv += dot(uv.yx, uv + float2(21.5351f, 14.3137f));
    const float xy = uv.x * uv.y;
    return fract(xy * 95.4307f) + fract(xy * 75.04961f) - 1.0f;
}

float3 sampleGradingLut(texture3d<float> lut, sampler lutSampler, float3 color, float2 size) {
    if (!isLDR) {
        // Encode scene-linear color in the Alexa LogC EI 1000 domain used by the HDR LUT.
        color = (0.244161f / log2(10.0f)) * log2(5.555556f * color + 0.047996f) + 0.386036f;
    }
    color = size.x + color * size.y;
    if (isOneDimensional) {
        return float3(lut.sample(lutSampler, float3(color.r, 0.5f, 0.5f), level(0.0f)).r,
                      lut.sample(lutSampler, float3(color.g, 0.5f, 0.5f), level(0.0f)).r,
                      lut.sample(lutSampler, float3(color.b, 0.5f, 0.5f), level(0.0f)).r);
    }
    return lut.sample(lutSampler, color, level(0.0f)).rgb;
}
)msl";
    if (subpass) {
        fs << R"msl(
struct ColorGradingOutput {
    float4 tonemappedColor [[color(1)]];
};
fragment ColorGradingOutput main0(FullscreenVaryings in [[stage_in]],
)msl";
    } else {
        fs << "\nfragment float4 main0(FullscreenVaryings in [[stage_in]],\n";
    }
    fs << R"msl(        constant ColorGradingFrameSet& frameSet [[buffer(21)]],
        constant ColorGradingMaterialSet& materialSet [[buffer(23)]],
        constant uint* spvDynamicOffsets [[buffer(25)]])msl";
    if (subpass) {
        fs << ", float4 hdrColor [[color(0)]]";
    }
    fs << R"msl() {
    constant auto& params = *reinterpret_cast<constant MaterialParams*>(
            reinterpret_cast<constant char*>(materialSet.materialParams) + spvDynamicOffsets[2]);
    constant auto& frame = *frameSet.frameUniforms;
)msl";
    if (subpass) {
        fs << "    float4 color = hdrColor;\n";
    } else {
        fs << R"msl(    float4 color = materialSet.colorBuffer.sample(
            materialSet.colorBufferSmplr, in.uv, level(0.0f));
)msl";
    }
    if (translucent) {
        fs << "    const float alphaWithEpsilon = color.a + 1e-5f;\n"
              "    color.rgb /= alphaWithEpsilon;\n";
    }
    if (!subpass) {
        fs << R"msl(
    if (params.bloom.x > 0.0f) {
        float3 bloom = materialSet.bloomBuffer.sample(
                materialSet.bloomBufferSmplr, in.uv, level(0.0f)).rgb * params.bloom.x;
        if (params.bloom.w > 0.0f) {
            const float3 forward = frame.viewFromWorldMatrix[2].xyz;
            const float offset = forward.x + forward.y + forward.z;
            const float2 center = in.uv - 0.5001f;
            const float d = length(center);
            const float x = clamp(center.x / max(d, 1e-5f), -1.0f, 1.0f);
            const float radial = (-0.1565827f * x + 1.570796f) * sqrt(1.0f - x);
            const float a = materialSet.starburstBuffer.sample(materialSet.starburstBufferSmplr,
                    fract(float2(radial + offset, 0.0f)), level(0.0f)).r;
            const float b = materialSet.starburstBuffer.sample(materialSet.starburstBufferSmplr,
                    fract(float2(radial - offset * 0.5f, 0.0f)), level(0.0f)).r;
            const float mask = saturate(a * b + 1.0f - smoothstep(0.0f, 0.3f, d));
            bloom += materialSet.flareBuffer.sample(
                    materialSet.flareBufferSmplr, in.uv, level(0.0f)).rgb * (params.bloom.w * mask);
        }
        if (params.bloom.z > 0.0f) {
            bloom *= materialSet.dirtBuffer.sample(
                    materialSet.dirtBufferSmplr, in.uv, level(0.0f)).rgb * params.bloom.z;
        }
        color.rgb = bloom + color.rgb * params.bloom.y;
    }
)msl";
    }
    fs << R"msl(
    if (params.vignette.x < 65504.0f) { // A half-float max midpoint disables the vignette.
        color.rgb = applyVignette(color.rgb, in.uv, params.vignette, params.vignetteColor.rgb);
    }
    color.rgb = sampleGradingLut(materialSet.lut, materialSet.lutSmplr, color.rgb, params.lutSize);
)msl";
    if (translucent) {
        fs << "    color.rgb *= alphaWithEpsilon;\n";
    }
    fs << R"msl(
    if (params.dithering > 0) {
        const float2 uv = in.position.xy * frame.resolution.zw + 0.07f * params.temporalNoise;
        color += triangleNoise(uv) / 255.0f;
    }
)msl";
    if (!translucent) {
        fs << R"msl(    color.a = params.outputLuminance > 0
            ? dot(color.rgb, float3(0.2126f, 0.7152f, 0.0722f)) : 1.0f;
)msl";
    }
    fs << (subpass ? "    return ColorGradingOutput{color};\n" : "    return color;\n") << "}\n";
    return fs.c_str();
}

std::string ShaderGenerator::createBlitFragmentMslProgram(MaterialInfo const& material) {
    io::sstream fs;
    fs << "#include <metal_stdlib>\nusing namespace metal;\n";
    appendMslFullscreenVaryings(fs);
    appendMslDescriptorSets(fs, material, ShaderStage::FRAGMENT);
    fs << R"msl(
fragment float4 main0(FullscreenVaryings in [[stage_in]],
        constant spvDescriptorSetBuffer2& materialSet [[buffer(23)]],
        constant uint* spvDynamicOffsets [[buffer(25)]]) {
    constant auto& params = *reinterpret_cast<constant MaterialParams*>(
            reinterpret_cast<constant char*>(materialSet.materialParams) + spvDynamicOffsets[2]);
    return materialSet.color.sample(materialSet.colorSmplr, in.uv, level(params.levelOfDetail));
}
)msl";
    return fs.c_str();
}

std::string ShaderGenerator::createDebugMotionVectorsFragmentMslProgram(
        MaterialInfo const& material) {
    io::sstream fs;
    fs << "#include <metal_stdlib>\nusing namespace metal;\n";
    appendMslFullscreenVaryings(fs);
    appendMslDescriptorSets(fs, material, ShaderStage::FRAGMENT);
    fs << R"msl(
float2 toRenderTargetUv(float2 uv) {
    return float2(uv.x, 1.0f - uv.y);
}

float3 hueToRgb(float hue) {
    return saturate(abs(fmod(hue * 6.0f + float3(0.0f, 4.0f, 2.0f), 6.0f) - 3.0f) - 1.0f);
}

fragment float4 main0(FullscreenVaryings in [[stage_in]],
        constant spvDescriptorSetBuffer2& materialSet [[buffer(23)]],
        constant uint* spvDynamicOffsets [[buffer(25)]]) {
    constant auto& params = *reinterpret_cast<constant MaterialParams*>(
            reinterpret_cast<constant char*>(materialSet.materialParams) + spvDynamicOffsets[2]);
    const float4 color = materialSet.color.sample(
            materialSet.colorSmplr, toRenderTargetUv(in.uv), level(0.0f));
    const float2 mvUv = toRenderTargetUv(
            params.motionVectorsViewport.xy + in.uv * params.motionVectorsViewport.zw);
    float2 motion = materialSet.objectMotionVectors.sample(
            materialSet.objectMotionVectorsSmplr, mvUv, level(0.0f)).rg;
    bool invalid = any(abs(motion) >= 1.0f);
    if (!invalid) {
        motion *= params.objectMotionScale;
    }

    if (params.cameraMotion != 0 && !invalid) {
        const float depth = materialSet.depth.sample(materialSet.depthSmplr, mvUv, level(0.0f)).r;
        const float4 previousClip =
                params.reprojection * float4(toRenderTargetUv(mvUv), depth, 1.0f);
        if (previousClip.w > 1.0e-6f) {
            const float2 previousUv =
                    toRenderTargetUv(previousClip.xy * (0.5f / previousClip.w) + 0.5f);
            motion += mvUv - previousUv;
        } else {
            invalid = true;
        }
    }

    if (invalid) {
        const float2 size = float2(materialSet.color.get_width(), materialSet.color.get_height());
        const float2 cell = floor(in.uv * size * 0.125f);
        return float4(float3(fmod(cell.x + cell.y, 2.0f)), color.a);
    }

    const float2 v = motion * float2(1.0f, -1.0f) / params.motionVectorsViewport.zw;
    const float brightness = saturate(length(v) * params.scale);
    float3 tint = float3(0.0f);
    if (brightness > 0.0f) {
        const float hue = fract(atan2(v.y, v.x) * 0.1591549431f + 1.0f);
        tint = hueToRgb(hue) * brightness;
    }
    const float luminance = dot(color.rgb, float3(0.2126f, 0.7152f, 0.0722f));
    return float4(float3(0.5f * luminance) * (1.0f - brightness) + tint, color.a);
}
)msl";
    return fs.c_str();
}

bool ShaderGenerator::hasSkinningOrMorphing(filament::Variant const variant,
        MaterialBuilder::FeatureLevel const featureLevel) noexcept {
    return variant.hasSkinningOrMorphing()
            // HACK(exv): Ignore skinning/morphing variant when targeting ESSL 1.0. We should
            // either properly support skinning on FL0 or build a system in matc which allows
            // the set of included variants to differ per-feature level.
            && featureLevel > MaterialBuilder::FeatureLevel::FEATURE_LEVEL_0;
}

bool ShaderGenerator::hasStereo(filament::Variant const variant,
        MaterialBuilder::FeatureLevel const featureLevel) noexcept {
    return variant.hasStereo()
            // HACK(exv): Ignore stereo variant when targeting ESSL 1.0. We should properly build a
            // system in matc which allows the set of included variants to differ per-feature level.
            && featureLevel > MaterialBuilder::FeatureLevel::FEATURE_LEVEL_0;
}

bool ShaderGenerator::hasLighting(MaterialInfo const& material,
        filament::Variant const variant) noexcept {
    return (material.isLit || material.hasShadowMultiplier) &&
           !filament::Variant::isSSRVariant(variant) &&
           !filament::Variant::isGBufferVariant(variant);
}

} // namespace filament
