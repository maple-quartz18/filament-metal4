#include "MslMaterialAnalyzer.h"

#include <filament/MaterialEnums.h>

#include <algorithm>
#include <cctype>
#include <string>

namespace filamat {
namespace {

bool contains(std::string_view source, std::string_view token) noexcept {
    return source.find(token) != std::string_view::npos;
}

bool hasAssignmentTo(std::string_view source, std::string_view name) noexcept {
    size_t pos = 0;
    while ((pos = source.find(name, pos)) != std::string_view::npos) {
        size_t end = std::min(source.size(), pos + name.size() + 48);
        if (source.substr(pos + name.size(), end - (pos + name.size())).find('=') !=
                std::string_view::npos) {
            return true;
        }
        pos += name.size();
    }
    return false;
}

struct PropertyName {
    const char* name;
    MaterialBuilder::Property property;
};

constexpr PropertyName PROPERTIES[] = {
        { "baseColor", MaterialBuilder::Property::BASE_COLOR },
        { "roughness", MaterialBuilder::Property::ROUGHNESS },
        { "metallic", MaterialBuilder::Property::METALLIC },
        { "reflectance", MaterialBuilder::Property::REFLECTANCE },
        { "ambientOcclusion", MaterialBuilder::Property::AMBIENT_OCCLUSION },
        { "clearCoat", MaterialBuilder::Property::CLEAR_COAT },
        { "clearCoatRoughness", MaterialBuilder::Property::CLEAR_COAT_ROUGHNESS },
        { "clearCoatNormal", MaterialBuilder::Property::CLEAR_COAT_NORMAL },
        { "anisotropy", MaterialBuilder::Property::ANISOTROPY },
        { "anisotropyDirection", MaterialBuilder::Property::ANISOTROPY_DIRECTION },
        { "thickness", MaterialBuilder::Property::THICKNESS },
        { "subsurfacePower", MaterialBuilder::Property::SUBSURFACE_POWER },
        { "subsurfaceColor", MaterialBuilder::Property::SUBSURFACE_COLOR },
        { "sheenColor", MaterialBuilder::Property::SHEEN_COLOR },
        { "sheenRoughness", MaterialBuilder::Property::SHEEN_ROUGHNESS },
        { "specularColor", MaterialBuilder::Property::SPECULAR_COLOR },
        { "glossiness", MaterialBuilder::Property::GLOSSINESS },
        { "emissive", MaterialBuilder::Property::EMISSIVE },
        { "normal", MaterialBuilder::Property::NORMAL },
        { "postLightingColor", MaterialBuilder::Property::POST_LIGHTING_COLOR },
        { "postLightingMixFactor", MaterialBuilder::Property::POST_LIGHTING_MIX_FACTOR },
        { "clipSpaceTransform", MaterialBuilder::Property::CLIP_SPACE_TRANSFORM },
        { "absorption", MaterialBuilder::Property::ABSORPTION },
        { "transmission", MaterialBuilder::Property::TRANSMISSION },
        { "ior", MaterialBuilder::Property::IOR },
        { "dispersion", MaterialBuilder::Property::DISPERSION },
        { "microThickness", MaterialBuilder::Property::MICRO_THICKNESS },
        { "bentNormal", MaterialBuilder::Property::BENT_NORMAL },
        { "specularFactor", MaterialBuilder::Property::SPECULAR_FACTOR },
        { "specularColorFactor", MaterialBuilder::Property::SPECULAR_COLOR_FACTOR },
        { "shadowStrength", MaterialBuilder::Property::SHADOW_STRENGTH },
        { "clipSpacePosition", MaterialBuilder::Property::CLIP_SPACE_POSITION },
        { "secondRoughness", MaterialBuilder::Property::SECOND_ROUGHNESS },
        { "secondRoughnessWeight", MaterialBuilder::Property::SECOND_ROUGHNESS_WEIGHT },
        { "iridescence", MaterialBuilder::Property::IRIDESCENCE },
        { "iridescenceIor", MaterialBuilder::Property::IRIDESCENCE_IOR },
        { "iridescenceThickness", MaterialBuilder::Property::IRIDESCENCE_THICKNESS },
        { "retroreflection", MaterialBuilder::Property::RETROREFLECTION },
        { "diffuseTransmission", MaterialBuilder::Property::DIFFUSE_TRANSMISSION },
        { "diffuseTransmissionColor", MaterialBuilder::Property::DIFFUSE_TRANSMISSION_COLOR },
};

} // namespace

bool MslMaterialAnalyzer::findProperties(filament::backend::ShaderStage stage, std::string_view source,
        MaterialBuilder::PropertyList& properties) noexcept {
    const std::string_view receiver =
            stage == filament::backend::ShaderStage::VERTEX ? "material." : "material.";
    for (const auto& item : PROPERTIES) {
        std::string needle = std::string(receiver) + item.name;
        if (source.find(needle) != std::string_view::npos) {
            properties[static_cast<size_t>(item.property)] = true;
        }
    }
    return true;
}

std::optional<MslMaterialAnalyzer::FragmentInfo> MslMaterialAnalyzer::analyzeFragment(
        std::string_view source, MaterialBuilder::MaterialDomain domain,
        bool hasCustomSurfaceShading) noexcept {
    if (source.empty()) {
        return FragmentInfo{};
    }
    const char* entry = domain == MaterialBuilder::MaterialDomain::POST_PROCESS
            ? "postProcess(" : "material(";
    if (!contains(source, entry)) {
        return std::nullopt;
    }
    if (domain == MaterialBuilder::MaterialDomain::SURFACE &&
            !contains(source, "prepareMaterial(")) {
        return std::nullopt;
    }
    if (hasCustomSurfaceShading && !contains(source, "surfaceShading(")) {
        return std::nullopt;
    }
    return FragmentInfo {
        .userMaterialHasCustomDepth = contains(source, "discard") ||
                contains(source, "gl_FragDepth")
    };
}

std::optional<MslMaterialAnalyzer::VertexInfo> MslMaterialAnalyzer::analyzeVertex(
        std::string_view source, MaterialBuilder::MaterialDomain domain) noexcept {
    if (domain == MaterialBuilder::MaterialDomain::POST_PROCESS) {
        return VertexInfo{};
    }
    if (source.empty()) {
        return VertexInfo{};
    }
    if (!contains(source, "materialVertex(")) {
        return std::nullopt;
    }
    return VertexInfo {
        .userMaterialVertexHasCustomDepth =
                hasAssignmentTo(source, "material.worldPosition") ||
                hasAssignmentTo(source, "material.clipSpacePosition") ||
                hasAssignmentTo(source, "material.clipSpaceTransform")
    };
}

bool MslMaterialAnalyzer::analyzeCompute(std::string_view source) noexcept {
    return contains(source, "compute(");
}

} // namespace filamat
