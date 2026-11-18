/*
 * Native MSL material-source analyzer.
 *
 * This analyzer operates directly on Filament's material DSL source.
 */
#ifndef TNT_MSLMATERIALANALYZER_H
#define TNT_MSLMATERIALANALYZER_H

#include <filamat/MaterialBuilder.h>

#include <optional>
#include <string_view>

namespace filamat {

class MslMaterialAnalyzer {
public:
    struct FragmentInfo {
        bool userMaterialHasCustomDepth = false;
    };

    struct VertexInfo {
        bool userMaterialVertexHasCustomDepth = false;
    };

    static bool findProperties(filament::backend::ShaderStage stage, std::string_view source,
            MaterialBuilder::PropertyList& properties) noexcept;

    static std::optional<FragmentInfo> analyzeFragment(std::string_view source,
            MaterialBuilder::MaterialDomain domain, bool hasCustomSurfaceShading) noexcept;

    static std::optional<VertexInfo> analyzeVertex(std::string_view source,
            MaterialBuilder::MaterialDomain domain) noexcept;

    static bool analyzeCompute(std::string_view source) noexcept;
};

} // namespace filamat

#endif
