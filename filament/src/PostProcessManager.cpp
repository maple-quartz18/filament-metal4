/*
 * Copyright (C) 2016 The Android Open Source Project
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

#ifdef FILAMENT_TARGET_MOBILE
#   define DOF_DEFAULT_RING_COUNT 3
#   define DOF_DEFAULT_MAX_COC    24
#else
#   define DOF_DEFAULT_RING_COUNT 5
#   define DOF_DEFAULT_MAX_COC    32
#endif

#include "PostProcessManager.h"

#include "FrameHistory.h"
#include "RenderPass.h"
#include "ShadowMapManager.h"

#include "details/Camera.h"
#include "details/ColorGrading.h"
#include "details/Engine.h"
#include "details/Material.h"
#include "details/MaterialInstance.h"
#include "details/Texture.h"
#include "details/VertexBuffer.h"

#include "ds/DescriptorSet.h"
#include "ds/SsrPassDescriptorSet.h"
#include "ds/TypedUniformBuffer.h"

#include "fg/FrameGraph.h"
#include "fg/FrameGraphId.h"
#include "fg/FrameGraphResources.h"
#include "fg/FrameGraphTexture.h"

#include "generated/resources/materials.h"

#include "materials/bloom/bloom.h"
#include "materials/colorGrading/colorGrading.h"
#include "materials/dof/dof.h"
#include "materials/evsm/evsm.h"
#include "materials/flare/flare.h"
#include "materials/motionVectors/motionVectors.h"
#include "materials/ssao/ssao.h"

#include <private/filament/EngineEnums.h>
#include <private/filament/UibStructs.h>
#include <private/filament/Variant.h>

#include <filament/Material.h>
#include <filament/MaterialEnums.h>
#include <filament/Options.h>
#include <filament/Viewport.h>

#include <private/backend/BackendUtils.h>
#include <private/backend/CommandStream.h>
#include <private/backend/MetalFx.h>

#include <backend/DriverApiForward.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PipelineState.h>
#include <backend/PixelBufferDescriptor.h>

#include <utils/algorithm.h>
#include <utils/BitmaskEnum.h>
#include <utils/compiler.h>
#include <utils/debug.h>
#include <utils/FixedCapacityVector.h>

#include <math/half.h>
#include <math/mat2.h>
#include <math/mat3.h>
#include <math/mat4.h>
#include <math/scalar.h>
#include <math/vec2.h>
#include <math/vec3.h>
#include <math/vec4.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include <stddef.h>
#include <stdint.h>

namespace filament {

using namespace utils;
using namespace math;
using namespace backend;

static constexpr uint8_t kMaxBloomLevels = 12u;
static_assert(kMaxBloomLevels >= 3, "We require at least 3 bloom levels");

namespace {

constexpr float halton(unsigned int i, unsigned int const b) noexcept {
    // skipping a bunch of entries makes the average of the sequence closer to 0.5
    i += 409;
    float f = 1.0f;
    float r = 0.0f;
    while (i > 0u) {
        f /= float(b);
        r += f * float(i % b);
        i /= b;
    }
    return r;
}

} // anonymous

// ------------------------------------------------------------------------------------------------

PostProcessManager::PostProcessMaterial::PostProcessMaterial(StaticMaterialInfo const& info) noexcept
    : mConstants(info.constants.begin(), info.constants.size()) {
    mData = info.data; // aliased to mMaterial
    mSize = info.size;
}

PostProcessManager::PostProcessMaterial::PostProcessMaterial(
        PostProcessMaterial&& rhs) noexcept
        : mData(nullptr), mSize(0), mConstants(rhs.mConstants) {
    using namespace std;
    swap(mData, rhs.mData); // aliased to mMaterial
    swap(mSize, rhs.mSize);
}

PostProcessManager::PostProcessMaterial& PostProcessManager::PostProcessMaterial::operator=(
        PostProcessMaterial&& rhs) noexcept {
    if (this != &rhs) {
        using namespace std;
        swap(mData, rhs.mData); // aliased to mMaterial
        swap(mSize, rhs.mSize);
        swap(mConstants, rhs.mConstants);
    }
    return *this;
}

PostProcessManager::PostProcessMaterial::~PostProcessMaterial() noexcept {
    assert_invariant((!mSize && !mMaterial) || (mSize && mData));
}

void PostProcessManager::PostProcessMaterial::terminate(FEngine& engine) noexcept {
    if (!mSize) {
        engine.destroy(mMaterial);
        mMaterial = nullptr;
    }
}

UTILS_NOINLINE
void PostProcessManager::PostProcessMaterial::loadMaterial(FEngine& engine) const noexcept {
    // TODO: After all materials using this class have been converted to the post-process material
    //       domain, load both OPAQUE and TRANSPARENT variants here.
    auto builder = Material::Builder();
    builder.package(mData, mSize);
    // PostProcessMaterials are lazily loaded on first use during FrameGraph execution, after
    // UboManager::beginFrame() has already run in FRenderer::beginFrame(). Any SURFACE-domain
    // material here (e.g. clearDepth) must disable UBO batching so its default instance can
    // commit its descriptor set immediately without waiting for the next frame's UboManager slot
    // allocation.
    builder.uboBatching(Material::UboBatchingMode::DISABLED);
    for (auto const& constant: mConstants) {
        std::visit([&](auto&& arg) {
            builder.constant(constant.name.data(), constant.name.size(), arg);
        }, constant.value);
    }
    mMaterial = downcast(builder.build(engine));
    mSize = 0; // material loaded
}

UTILS_NOINLINE
FMaterial* PostProcessManager::PostProcessMaterial::getMaterial(FEngine& engine) const noexcept {
    if (UTILS_UNLIKELY(mSize)) {
        loadMaterial(engine);
    }
    return mMaterial;
}

// ------------------------------------------------------------------------------------------------

PostProcessManager::PostProcessManager(FEngine& engine) noexcept
        : mEngine(engine),
          mWorkaroundAllowReadOnlyAncillaryFeedbackLoop(false) {
    // don't use Engine here, it's not fully initialized yet
}

PostProcessManager::~PostProcessManager() noexcept = default;

void PostProcessManager::setFrameUniforms(DriverApi& driver,
        TypedUniformBuffer<PerViewUib>& uniforms) noexcept {
    mPostProcessDescriptorSet.setFrameUniforms(driver, uniforms);
    mSsrPassDescriptorSet.setFrameUniforms(mEngine, uniforms);
}

void PostProcessManager::bindPostProcessDescriptorSet(DriverApi& driver) const noexcept {
    mPostProcessDescriptorSet.bind(driver);
}

void PostProcessManager::bindPerRenderableDescriptorSet(DriverApi& driver) const noexcept {
    driver.bindDescriptorSet(mDummyPerRenderableDsh, +DescriptorSetBindingPoints::PER_RENDERABLE,
            { { 0, 0 }, driver });
}

FMaterialInstance* PostProcessManager::getMaterialInstance(backend::DriverApi& driver,
        FMaterial const* ma, Variant::type_t variant) const {
    FMaterialInstance* mi = mMaterialInstanceManager.getMaterialInstance(ma);
    // TODO: Update this part when we have spec consts which affect post processing effects.
    mi->prepareProgram(driver, Variant{ variant }, DynamicSpecConstKey{ 0 },
            backend::CompilerPriorityQueue::CRITICAL);
    return mi;
}

FMaterialInstance* PostProcessManager::getMaterialInstanceWithTag(backend::DriverApi& driver,
        FMaterial const* ma, uint32_t tag, Variant::type_t variant) const {
    FMaterialInstance* mi = mMaterialInstanceManager.getMaterialInstance(ma, tag);
    // TODO: Update this part when we have spec consts which affect post processing effects.
    mi->prepareProgram(driver, Variant{ variant }, DynamicSpecConstKey{ 0 },
            backend::CompilerPriorityQueue::CRITICAL);
    return mi;
}

UboManager* PostProcessManager::getUboManager() const noexcept {
    return mEngine.getUboManager();
}

UTILS_NOINLINE
void PostProcessManager::registerPostProcessMaterial(std::string_view const name,
        StaticMaterialInfo const& info) {
    mMaterialRegistry.try_emplace(name, info);
}

UTILS_NOINLINE

PostProcessManager::PostProcessMaterial const& PostProcessManager::getPostProcessMaterial(
        std::string_view const name) const noexcept {
    auto pos = mMaterialRegistry.find(name);
    assert_invariant(pos != mMaterialRegistry.end());
    return pos.value();
}

// StaticMaterialInfo::ConstantInfo destructor is called during shut-down, to avoid side effect
// we ensure it's trivially destructible
static_assert(std::is_trivially_destructible_v<PostProcessManager::StaticMaterialInfo::ConstantInfo>);

#define MATERIAL(p, n) p ## _ ## n ## _DATA, size_t(p ## _ ## n ## _SIZE)

static const PostProcessManager::StaticMaterialInfo sMaterialListFeatureLevel0[] = {
        { "blitLow",                    MATERIAL(MATERIALS, BLITLOW) },
};

static const PostProcessManager::StaticMaterialInfo sMaterialList[] = {
        { "blitArray",                  MATERIAL(MATERIALS, BLITARRAY) },
        { "blitDepth",                  MATERIAL(MATERIALS, BLITDEPTH) },
        { "clearDepth",                 MATERIAL(MATERIALS, CLEARDEPTH) },
        { "debugShadowCascades",        MATERIAL(MATERIALS, DEBUGSHADOWCASCADES) },
        { "resolveDepth",               MATERIAL(MATERIALS, RESOLVEDEPTH) },
        { "shadowmap",                  MATERIAL(MATERIALS, SHADOWMAP) },
};

void PostProcessManager::init() noexcept {
    auto& engine = mEngine;
    DriverApi& driver = engine.getDriverApi();

    mFullScreenQuadRph = engine.getFullScreenRenderPrimitive();
    mFullScreenQuadVbih = engine.getFullScreenVertexBuffer()->getVertexBufferInfoHandle();
    mPerRenderableDslh = engine.getPerRenderableDescriptorSetLayout().getHandle();

    mDummyPerRenderableDsh = driver.createDescriptorSet(mPerRenderableDslh, "mDummyPerRenderableDsh");

    driver.updateDescriptorSetBuffer(mDummyPerRenderableDsh,
            +PerRenderableBindingPoints::OBJECT_UNIFORMS, engine.getDummyUniformBuffer(), 0,
            sizeof(PerRenderableUib));

    driver.updateDescriptorSetBuffer(mDummyPerRenderableDsh,
            +PerRenderableBindingPoints::BONES_UNIFORMS, engine.getDummyUniformBuffer(), 0,
            sizeof(PerRenderableBoneUib));

    driver.updateDescriptorSetBuffer(mDummyPerRenderableDsh,
            +PerRenderableBindingPoints::MORPHING_UNIFORMS, engine.getDummyUniformBuffer(), 0,
            sizeof(PerRenderableMorphingUib));

    driver.updateDescriptorSetTexture(mDummyPerRenderableDsh,
            +PerRenderableBindingPoints::MORPH_TARGET_POSITIONS,
            engine.getDummyMorphTargetBuffer()->getPositionsHandle(), {});

    driver.updateDescriptorSetTexture(mDummyPerRenderableDsh,
            +PerRenderableBindingPoints::MORPH_TARGET_TANGENTS,
            engine.getDummyMorphTargetBuffer()->getTangentsHandle(), {});

    driver.updateDescriptorSetTexture(mDummyPerRenderableDsh,
            +PerRenderableBindingPoints::BONES_INDICES_AND_WEIGHTS, engine.getZeroTexture(),
            {});

    mSsrPassDescriptorSet.init(engine);
    mPostProcessDescriptorSet.init(engine);
    mStructureDescriptorSet.init(engine);
    mMotionVectorsDescriptorSet.init(engine);

    mWorkaroundAllowReadOnlyAncillaryFeedbackLoop =
            driver.isWorkaroundNeeded(Workaround::ALLOW_READ_ONLY_ANCILLARY_FEEDBACK_LOOP);

    mFeatureLevel = driver.getFeatureLevel();
    mDepthStencilResolveSupported = driver.isDepthStencilResolveSupported();
    mDepthStencilBlitSupported = driver.isDepthStencilBlitSupported(TextureFormat::DEPTH32F);

    UTILS_NOUNROLL
    for (auto const& info: sMaterialListFeatureLevel0) {
        registerPostProcessMaterial(info.name, info);
    }

    if (mEngine.getActiveFeatureLevel() >= FeatureLevel::FEATURE_LEVEL_1) {
        UTILS_NOUNROLL
        for (auto const& info: sMaterialList) {
            registerPostProcessMaterial(info.name, info);
        }
        for (auto const& info: getEvsmMaterialList()) {
            registerPostProcessMaterial(info.name, info);
        }
        for (auto const& info: getBloomMaterialList()) {
            registerPostProcessMaterial(info.name, info);
        }
        for (auto const& info: getFlareMaterialList()) {
            registerPostProcessMaterial(info.name, info);
        }
        for (auto const& info: getDofMaterialList()) {
            registerPostProcessMaterial(info.name, info);
        }
        for (auto const& info: getColorGradingMaterialList()) {
            registerPostProcessMaterial(info.name, info);
        }
        for (auto const& info: getSsaoMaterialList()) {
            registerPostProcessMaterial(info.name, info);
        }
        for (auto const& info: getMotionVectorsMaterialList()) {
            registerPostProcessMaterial(info.name, info);
        }
    }

    if (engine.hasFeatureLevel(FeatureLevel::FEATURE_LEVEL_1)) {
        mStarburstTexture = driver.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::R8, 1, 256, 1, 1, TextureUsage::DEFAULT);

        PixelBufferDescriptor dataStarburst(driver.allocate(256), 256,
                PixelDataFormat::R, PixelDataType::UBYTE);
        std::generate_n((uint8_t*)dataStarburst.buffer, 256,
                [&dist = mUniformDistribution, &gen = mEngine.getRandomEngine()]() {
                    float const r = 0.5f + 0.5f * dist(gen);
                    return uint8_t(r * 255.0f);
                });

        driver.update3DImage(mStarburstTexture,
                0, 0, 0, 0, 256, 1, 1,
                std::move(dataStarburst));
    }
}

void PostProcessManager::terminate(DriverApi& driver) noexcept {
    FEngine& engine = mEngine;
    driver.destroyTexture(mStarburstTexture);

    driver.destroyDescriptorSet(mDummyPerRenderableDsh);

    // Must destroy the instances before the materials
    mMaterialInstanceManager.terminate(engine);

    auto first = mMaterialRegistry.begin();
    auto const last = mMaterialRegistry.end();
    while (first != last) {
        first.value().terminate(engine);
        ++first;
    }

    mPostProcessDescriptorSet.terminate(engine.getDescriptorSetLayoutFactory(), driver);
    mSsrPassDescriptorSet.terminate(driver);
    mStructureDescriptorSet.terminate(driver);
    mMotionVectorsDescriptorSet.terminate(driver);
}

Handle<HwTexture> PostProcessManager::getOneTexture() const noexcept {
    return mEngine.getOneTexture();
}

Handle<HwTexture> PostProcessManager::getZeroTexture() const noexcept {
    return mEngine.getZeroTexture();
}

Handle<HwTexture> PostProcessManager::getOneTextureArray() const noexcept {
    return mEngine.getOneTextureArray();
}

Handle<HwTexture> PostProcessManager::getZeroTextureArray() const noexcept {
    return mEngine.getZeroTextureArray();
}

void PostProcessManager::resetForRender() noexcept {
    mMaterialInstanceManager.reset();
}

void PostProcessManager::unbindAllDescriptorSets(DriverApi& driver) noexcept {
    DescriptorSet::unbind(driver, DescriptorSetBindingPoints::PER_VIEW);
    DescriptorSet::unbind(driver, DescriptorSetBindingPoints::PER_RENDERABLE);
    DescriptorSet::unbind(driver, DescriptorSetBindingPoints::PER_MATERIAL);
}

UTILS_NOINLINE
PipelineState PostProcessManager::getPipelineState(
        FMaterialInstance const* const mi, Variant::type_t const variant) const noexcept {
    FMaterial const* const ma = mi->getMaterial();
    return {
            // TODO: Update this part when we have spec consts which affect post processing effects.
            .program = mi->getProgram(Variant{ variant }, DynamicSpecConstKey{0}),
            .vertexBufferInfo = mFullScreenQuadVbih,
            .pipelineLayout = {
                    .setLayout = {
                            ma->getPerViewDescriptorSetLayout().getHandle(),
                            mPerRenderableDslh,
                            ma->getDescriptorSetLayout().getHandle()
                    }},
            .rasterState = mi->getRasterState()
    };
}

UTILS_NOINLINE
void PostProcessManager::renderFullScreenQuad(
        FrameGraphResources::RenderPassInfo const& out,
        PipelineState const& pipeline,
        DriverApi& driver) const noexcept {
    assert_invariant(
            ((out.params.readOnlyDepthStencil & RenderPassParams::READONLY_DEPTH)
                    && !pipeline.rasterState.depthWrite)
            || !(out.params.readOnlyDepthStencil & RenderPassParams::READONLY_DEPTH));
    driver.beginRenderPass(out.target, out.params);
    driver.draw(pipeline, mFullScreenQuadRph, 0, 3, 1);
    driver.endRenderPass();
}

UTILS_NOINLINE
void PostProcessManager::renderFullScreenQuadWithScissor(
        FrameGraphResources::RenderPassInfo const& out,
        PipelineState const& pipeline,
        backend::Viewport const scissor,
        DriverApi& driver) const noexcept {
    assert_invariant(
            ((out.params.readOnlyDepthStencil & RenderPassParams::READONLY_DEPTH)
                    && !pipeline.rasterState.depthWrite)
            || !(out.params.readOnlyDepthStencil & RenderPassParams::READONLY_DEPTH));
    driver.beginRenderPass(out.target, out.params);
    driver.scissor(scissor);
    driver.draw(pipeline, mFullScreenQuadRph, 0, 3, 1);
    driver.endRenderPass();
}

UTILS_NOINLINE
void PostProcessManager::commitAndRenderFullScreenQuad(DriverApi& driver,
        FrameGraphResources::RenderPassInfo const& out, FMaterialInstance const* mi,
        PostProcessVariant const variant) const noexcept {
    mi->commit(driver, getUboManager());
    mi->use(driver);
    PipelineState const pipeline = getPipelineState(mi, variant);

    assert_invariant(
            ((out.params.readOnlyDepthStencil & RenderPassParams::READONLY_DEPTH)
             && !pipeline.rasterState.depthWrite)
            || !(out.params.readOnlyDepthStencil & RenderPassParams::READONLY_DEPTH));

    driver.beginRenderPass(out.target, out.params);
    driver.draw(pipeline, mFullScreenQuadRph, 0, 3, 1);
    driver.endRenderPass();
    DescriptorSet::unbind(driver, DescriptorSetBindingPoints::PER_MATERIAL);
}

// ------------------------------------------------------------------------------------------------

PostProcessManager::StructurePassOutput PostProcessManager::structure(FrameGraph& fg,
        RenderPassBuilder const& passBuilder, uint8_t const structureRenderFlags,
        uint32_t width, uint32_t height,
        StructurePassConfig const& config) noexcept {

    const float scale = config.scale;

    // structure pass -- automatically culled if not used, currently used by:
    //    - ssao
    //    - contact shadows
    // It consists of a mipmapped depth pass, tuned for SSAO
    struct StructurePassData {
        FrameGraphId<FrameGraphTexture> depth;
        FrameGraphId<FrameGraphTexture> picking;
    };

    // sanitize a bit the user provided scaling factor
    width  = std::max(32u, uint32_t(std::ceil(float(width) * scale)));
    height = std::max(32u, uint32_t(std::ceil(float(height) * scale)));

    // We limit the lowest lod size to 32 pixels (which is where the -5 comes from)
    const size_t levelCount = std::min(8, FTexture::maxLevelCount(width, height) - 5);
    assert_invariant(levelCount >= 1);

    // generate depth pass at the requested resolution
    auto const& structurePass = fg.addPass<StructurePassData>("Structure Pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                bool const isES2 = mFeatureLevel == FeatureLevel::FEATURE_LEVEL_0;
                data.depth = builder.createTexture("Structure Buffer", {
                        .width = width, .height = height,
                        .levels = uint8_t(levelCount),
                        .format = isES2 ? TextureFormat::DEPTH24 : TextureFormat::DEPTH32F });

                data.depth = builder.write(data.depth,
                        FrameGraphTexture::Usage::DEPTH_ATTACHMENT);

                if (config.picking) {
                    // FIXME: the DescriptorSetLayout must specify SAMPLER_FLOAT
                    data.picking = builder.createTexture("Picking Buffer", {
                            .width = width, .height = height,
                            .format = isES2 ? TextureFormat::RGBA8 : TextureFormat::RG32UI });

                    data.picking = builder.write(data.picking,
                            FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                }

                builder.declareRenderPass("Structure Target", {
                        .attachments = { .color = { data.picking }, .depth = data.depth },
                        .clearFlags = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH
                });
            },
            [=, this, passBuilder = passBuilder](FrameGraphResources const& resources,
                    auto const&, DriverApi& driver) mutable {
                Variant structureVariant(Variant::DEPTH_VARIANT);
                structureVariant.setPicking(config.picking);

                // bind the per-view descriptorSet that is used for the structure pass
                getStructureDescriptorSet().bind(driver);
                bindPerRenderableDescriptorSet(driver);

                passBuilder.renderFlags(structureRenderFlags);
                passBuilder.variant(structureVariant);
                passBuilder.commandTypeFlags(RenderPass::CommandTypeFlags::SSAO);

                RenderPass pass{ passBuilder.build(mEngine, driver) };
                pass.finalize(mEngine, driver);
                auto const out = resources.getRenderPassInfo();
                driver.beginRenderPass(out.target, out.params);
                pass.getExecutor().execute(mEngine, driver);
                driver.endRenderPass();
                unbindAllDescriptorSets(driver);
            });

    auto const depth = structurePass->depth;

    /*
     * create depth mipmap chain
    */

    struct StructureMipmapData {
        FrameGraphId<FrameGraphTexture> depth;
    };

    fg.addPass<StructureMipmapData>("StructureMipmap",
            [&](FrameGraph::Builder& builder, auto& data) {
                if (levelCount > 1) {
                    builder.reserveRenderTargets(levelCount - 1);
                }
                data.depth = builder.sample(depth);
                for (size_t i = 1; i < levelCount; i++) {
                    auto out = builder.createSubresource(data.depth, "Structure mip", {
                            .level = uint8_t(i)
                    });
                    out = builder.write(out, FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
                    builder.declareRenderPass("Structure mip target", {
                            .attachments = { .depth = out }
                    });
                }
            },
            [=, this](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                getStructureDescriptorSet().bind(driver);
                bindPerRenderableDescriptorSet(driver);

                auto in = resources.getTexture(data.depth);
                auto& material = getPostProcessMaterial("mipmapDepth");
                FMaterial const* const ma = material.getMaterial(mEngine);
                FMaterialInstance* const mi = getMaterialInstance(driver, ma);
                // Only the depth texture is changing in the material instance (no UBO updates),
                // we do not move getMaterialInstance() inside the loop.

                auto pipeline = getPipelineState(mi);

                // The first mip already exists, so we process n-1 lods
                for (size_t level = 0; level < levelCount - 1; level++) {
                    auto out = resources.getRenderPassInfo(level);
                    auto th = driver.createTextureView(in, level, 1);
                    mi->setParameter("depth", th, SamplerParams{
                        .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST });
                    mi->commit(driver, getUboManager());
                    mi->use(driver);
                    renderFullScreenQuad(out, pipeline, driver);
                    DescriptorSet::unbind(driver, DescriptorSetBindingPoints::PER_MATERIAL);
                    driver.destroyTexture(th);
                }
                unbindAllDescriptorSets(driver);
            });

    return { depth, structurePass->picking };
}

FrameGraphId<FrameGraphTexture> PostProcessManager::transparentPicking(FrameGraph& fg,
        RenderPassBuilder const& passBuilder, uint8_t const structureRenderFlags,
        uint32_t width, uint32_t height, float const scale) noexcept {

            struct PickingRenderPassData {
                FrameGraphId<FrameGraphTexture> depth;
                FrameGraphId<FrameGraphTexture> picking;
            };
            auto const& pickingRenderPass = fg.addPass<PickingRenderPassData>("Picking Render Pass",
                [&](FrameGraph::Builder& builder, auto& data) {
                    bool const isFL0 = mFeatureLevel ==
                        FeatureLevel::FEATURE_LEVEL_0;

                    // TODO: Specify the precision for picking pass
                     width  = std::max(32u, uint32_t(std::ceil(float(width) * scale)));
                     height = std::max(32u, uint32_t(std::ceil(float(height) * scale)));
                    data.depth = builder.createTexture("Depth Buffer", {
                            .width = width, .height = height,
                            .format = isFL0 ? TextureFormat::DEPTH24 : TextureFormat::DEPTH32F });

                    data.depth = builder.write(data.depth,
                        FrameGraphTexture::Usage::DEPTH_ATTACHMENT);

                    data.picking = builder.createTexture("Picking Buffer", {
                            .width = width, .height = height,
                            .format = isFL0 ? TextureFormat::RGBA8 : TextureFormat::RG32UI });

                    data.picking = builder.write(data.picking,
                        FrameGraphTexture::Usage::COLOR_ATTACHMENT);

                    builder.declareRenderPass("Picking Render Target", {
                            .attachments = {.color = { data.picking }, .depth = data.depth },
                            .clearFlags = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH
                        });
                },
                [=, this, passBuilder = passBuilder](FrameGraphResources const& resources,
                    auto const&, DriverApi& driver) mutable {
                        Variant pickingVariant(Variant::DEPTH_VARIANT);
                        pickingVariant.setPicking(true);

                        // bind the per-view descriptorSet that is used for the structure pass
                        getStructureDescriptorSet().bind(driver);
                        bindPerRenderableDescriptorSet(driver);

                        auto [target, params] = resources.getRenderPassInfo();
                        passBuilder.renderFlags(structureRenderFlags);
                        passBuilder.variant(pickingVariant);
                        passBuilder.commandTypeFlags(RenderPass::CommandTypeFlags::DEPTH);

                        RenderPass pass{ passBuilder.build(mEngine, driver) };
                        pass.finalize(mEngine, driver);
                        driver.beginRenderPass(target, params);
                        pass.getExecutor().execute(mEngine, driver);
                        driver.endRenderPass();
                        unbindAllDescriptorSets(driver);
                });

    return pickingRenderPass->picking;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::motionVectors(FrameGraph& fg,
        RenderPassBuilder const& passBuilder, uint8_t const renderFlags,
        FrameGraphId<FrameGraphTexture> const depth,
        filament::Viewport const& svp, filament::Viewport const& xvp) noexcept {

    // A depth pass over the visible renderables, with the color pass's camera (jittered),
    // resolution and coverage, in which the renderables that moved also write their motion
    // vectors (MOT variant). When `depth` is provided (the color pass's depth buffer), it's
    // attached read-only and only the renderables that moved are drawn; otherwise (e.g. with
    // MSAA), a transient depth buffer is allocated and static renderables are drawn as occluders.
    struct MotionVectorsPassData {
        FrameGraphId<FrameGraphTexture> motionVectors;
        FrameGraphId<FrameGraphTexture> depth;
    };

    auto const& motionVectorsPass = fg.addPass<MotionVectorsPassData>(
            "Object Motion Vectors Pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.motionVectors = builder.createTexture("Object Motion Vectors", {
                        .width = svp.width, .height = svp.height,
                        .format = TextureFormat::RG16F });

                data.motionVectors = builder.write(data.motionVectors,
                        FrameGraphTexture::Usage::COLOR_ATTACHMENT);

                TargetBufferFlags clearFlags = TargetBufferFlags::COLOR0;
                if (depth) {
                    data.depth = builder.read(depth,
                            FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
                } else {
                    // Same format as the structure pass. This depth buffer is never read, so it's
                    // discarded at the start and the end of the pass.
                    data.depth = builder.createTexture("Object Motion Vectors Depth", {
                            .width = svp.width, .height = svp.height,
                            .format = TextureFormat::DEPTH32F });
                    data.depth = builder.write(data.depth,
                            FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
                    clearFlags |= TargetBufferFlags::DEPTH;
                }

                builder.declareRenderPass("Object Motion Vectors Target", {
                        .attachments = { .color = { data.motionVectors }, .depth = data.depth },
                        .clearFlags = clearFlags
                });
            },
            [=, this, passBuilder = passBuilder](FrameGraphResources const& resources,
                    auto const&, DriverApi& driver) mutable {
                // bind the per-view descriptorSet that is used for the motion vectors pass
                getMotionVectorsDescriptorSet().bind(driver);
                bindPerRenderableDescriptorSet(driver);

                passBuilder.renderFlags(renderFlags);
                passBuilder.variant(Variant{ Variant::DEPTH_VARIANT });
                auto commandTypeFlags = passBuilder.getCommandTypeFlags() |
                        RenderPass::CommandTypeFlags::OBJECT_MOTION_VECTORS;
                if (depth) {
                    assert_invariant(!any(commandTypeFlags &
                            RenderPass::CommandTypeFlags::MOTION_VECTORS_CHANNEL_DEPTH_CLEAR));
                    commandTypeFlags |= RenderPass::CommandTypeFlags::MOTION_VECTORS_REUSE_DEPTH;
                }
                passBuilder.commandTypeFlags(commandTypeFlags);

                RenderPass pass{ passBuilder.build(mEngine, driver) };
                // same scissor as the color pass, which always renders into an intermediate
                // buffer when motion vectors are active
                pass.setScissorViewport(xvp);
                pass.finalize(mEngine, driver);
                auto const out = resources.getRenderPassInfo();
                driver.beginRenderPass(out.target, out.params);
                pass.getExecutor().execute(mEngine, driver);
                driver.endRenderPass();
                unbindAllDescriptorSets(driver);
            });

    return motionVectorsPass->motionVectors;
}

void PostProcessManager::readbackMotionVectors(FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> const input, bool const hasData,
        filament::Viewport const& xvp, Handle<HwTexture> const output,
        uint2 const outputSize) noexcept {

    struct ReadbackPassData {
        FrameGraphId<FrameGraphTexture> input;
        FrameGraphId<FrameGraphTexture> output;
    };

    FrameGraphId<FrameGraphTexture> target = fg.import("Motion Vectors Readback", {
            .width = outputSize.x, .height = outputSize.y, .format = TextureFormat::RG16F },
            FrameGraphTexture::Usage::COLOR_ATTACHMENT | FrameGraphTexture::Usage::BLIT_DST,
            FrameGraphTexture{ .handle = output });

    if (hasData) {
        // Blit origins are bottom-left on all backends, like viewports.
        uint2 const origin{ uint32_t(xvp.left), uint32_t(xvp.bottom) };
        uint2 const size = min(uint2{ xvp.width, xvp.height }, outputSize);
        auto const& readbackPass = fg.addPass<ReadbackPassData>("Motion Vectors Readback",
                [&](FrameGraph::Builder& builder, auto& data) {
                    data.input = builder.read(input, FrameGraphTexture::Usage::BLIT_SRC);
                    data.output = builder.write(target, FrameGraphTexture::Usage::BLIT_DST);
                },
                [=](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                    driver.blit(resources.getTexture(data.output), 0, 0, { 0, 0 },
                            resources.getTexture(data.input), 0, 0, origin, size);
                });
        target = readbackPass->output;
    } else {
        // The zero-texture substitute can't be blitted (format, size and usage differ), and
        // the motion vectors it stands for are all zero.
        auto const& readbackPass = fg.addPass<ReadbackPassData>("Motion Vectors Readback (Clear)",
                [&](FrameGraph::Builder& builder, auto& data) {
                    data.output = builder.write(target,
                            FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                    builder.declareRenderPass("Motion Vectors Readback Target", {
                            .attachments = { .color = { data.output } },
                            .clearFlags = TargetBufferFlags::COLOR0 });
                },
                [](FrameGraphResources const& resources, auto const&, DriverApi& driver) {
                    auto const out = resources.getRenderPassInfo();
                    driver.beginRenderPass(out.target, out.params);
                    driver.endRenderPass();
                });
        target = readbackPass->output;
    }

    // The texture is read outside the FrameGraph. This keeps the pass (and the motion vectors
    // pass it reads from) from being culled, and its output from being discarded.
    fg.present(target);
}

// ------------------------------------------------------------------------------------------------

FrameGraphId<FrameGraphTexture> PostProcessManager::ssr(FrameGraph& fg,
        RenderPassBuilder const& passBuilder,
        FrameHistory const& frameHistory,
        FrameGraphId<FrameGraphTexture> const structure,
        FrameGraphTexture::Descriptor const& desc) noexcept {

    struct SSRPassData {
        // our output, the reflection map
        FrameGraphId<FrameGraphTexture> reflections;
        // we need a depth buffer for culling
        FrameGraphId<FrameGraphTexture> depth;
        // we also need the structure buffer for ray-marching
        FrameGraphId<FrameGraphTexture> structure;
        // and the history buffer for fetching the reflections
        FrameGraphId<FrameGraphTexture> history;
    };

    auto const& previous = frameHistory.getPrevious().ssr;
    if (!previous.color.handle) {
        return {};
    }

    FrameGraphId<FrameGraphTexture> const history = fg.import("SSR history", previous.desc,
            FrameGraphTexture::Usage::SAMPLEABLE, previous.color);

    auto const& ssrPass = fg.addPass<SSRPassData>("SSR Pass",
            [&](FrameGraph::Builder& builder, auto& data) {

                // Create our reflection buffer. We need an alpha channel, so we have to use RGBA16F
                data.reflections = builder.createTexture("Reflections Texture", {
                        .width = desc.width, .height = desc.height,
                        .format = TextureFormat::RGBA16F });

                // create our depth buffer, the depth buffer is never written to memory
                data.depth = builder.createTexture("Reflections Texture Depth", {
                        .width = desc.width, .height = desc.height,
                        .format = TextureFormat::DEPTH32F });

                // we're writing to both these buffers
                data.reflections = builder.write(data.reflections,
                        FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                data.depth = builder.write(data.depth,
                        FrameGraphTexture::Usage::DEPTH_ATTACHMENT);

                // finally declare our render target
                builder.declareRenderPass("Reflections Target", {
                        .attachments = { .color = { data.reflections }, .depth = data.depth },
                        .clearFlags = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH });

                // get the structure buffer
                assert_invariant(structure);
                data.structure = builder.sample(structure);

                if (history) {
                    data.history = builder.sample(history);
                }
            },
            [this, passBuilder = passBuilder](FrameGraphResources const& resources,
                    auto const& data, DriverApi& driver) mutable {
                // set structure sampler
                mSsrPassDescriptorSet.prepareStructure(mEngine, data.structure ?
                        resources.getTexture(data.structure) : getOneTexture());

                // the history sampler is a regular texture2D
                TextureHandle const history = data.history ?
                        resources.getTexture(data.history) : getZeroTexture();
                mSsrPassDescriptorSet.prepareHistorySSR(mEngine, history);

                mSsrPassDescriptorSet.commit(mEngine);

                mSsrPassDescriptorSet.bind(driver);

                bindPerRenderableDescriptorSet(driver);

                auto const out = resources.getRenderPassInfo();

                // Remove the HAS_SHADOWING RenderFlags, since it's irrelevant when rendering reflections
                passBuilder.renderFlags(RenderPass::HAS_SHADOWING, 0);

                // use our special SSR variant, it can only be applied to object that have
                // the SCREEN_SPACE ReflectionMode.
                passBuilder.variant(Variant{ Variant::SPECIAL_SSR_VARIANT });

                // generate all our drawing commands, except blended objects.
                passBuilder.commandTypeFlags(RenderPass::CommandTypeFlags::SCREEN_SPACE_REFLECTIONS);

                RenderPass pass{ passBuilder.build(mEngine, driver) };
                pass.finalize(mEngine, driver);
                driver.beginRenderPass(out.target, out.params);
                pass.getExecutor().execute(mEngine, driver);
                driver.endRenderPass();
                unbindAllDescriptorSets(driver);
            });

    return ssrPass->reflections;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::screenSpaceAmbientOcclusion(FrameGraph& fg,
        filament::Viewport const&, const CameraInfo& cameraInfo,
        FrameGraphId<FrameGraphTexture> const depth,
        AmbientOcclusionOptions const& options) noexcept {
    assert_invariant(depth);

    const size_t levelCount = fg.getDescriptor(depth).levels;

    // With q the standard deviation,
    // A gaussian filter requires 6q-1 values to keep its gaussian nature
    // (see en.wikipedia.org/wiki/Gaussian_filter)
    // More intuitively, 2q is the width of the filter in pixels.
    BilateralPassConfig config = {
            .bentNormals = options.bentNormals,
            .bilateralThreshold = options.bilateralThreshold,
    };

    float sampleCount{};
    float spiralTurns{};
    float standardDeviation{};
    switch (options.quality) {
        default:
        case QualityLevel::LOW:
            sampleCount = 7.0f;
            spiralTurns = 3.0f;
            standardDeviation = 8.0;
            break;
        case QualityLevel::MEDIUM:
            sampleCount = 11.0f;
            spiralTurns = 6.0f;
            standardDeviation = 8.0;
            break;
        case QualityLevel::HIGH:
            sampleCount = 16.0f;
            spiralTurns = 7.0f;
            standardDeviation = 6.0;
            break;
        case QualityLevel::ULTRA:
            sampleCount = 32.0f;
            spiralTurns = 14.0f;
            standardDeviation = 4.0;
            break;
    }

    switch (options.lowPassFilter) {
        default:
        case QualityLevel::LOW:
            // no filtering, values don't matter
            config.kernelSize = 1;
            config.standardDeviation = 1.0f;
            config.scale = 1.0f;
            break;
        case QualityLevel::MEDIUM:
            config.kernelSize = 11;
            config.standardDeviation = standardDeviation * 0.5f;
            config.scale = 2.0f;
            break;
        case QualityLevel::HIGH:
        case QualityLevel::ULTRA:
            config.kernelSize = 23;
            config.standardDeviation = standardDeviation;
            config.scale = 1.0f;
            break;
    }

    // for debugging
    //config.kernelSize = engine.debug.ssao.kernelSize;
    //config.standardDeviation = engine.debug.ssao.stddev;
    //sampleCount = engine.debug.ssao.sampleCount;
    //spiralTurns = engine.debug.ssao.spiralTurns;

    /*
     * Our main SSAO pass
     */

    struct SSAOPassData {
        FrameGraphId<FrameGraphTexture> depth;
        FrameGraphId<FrameGraphTexture> ssao;
        FrameGraphId<FrameGraphTexture> ao;
        FrameGraphId<FrameGraphTexture> bn;
    };

    const bool computeBentNormals = options.bentNormals;

    const bool highQualityUpsampling =
            options.upsampling >= QualityLevel::HIGH && options.resolution < 1.0f;

    const bool lowPassFilterEnabled = options.lowPassFilter != QualityLevel::LOW;

    /*
     * GLES considers there is a feedback loop when a buffer is used as both a texture and
     * attachment, even if writes are not enabled. This restriction is lifted on desktop GL and
     * Vulkan. The Metal situation is unclear.
     * In this case, we need to duplicate the depth texture to use it as an attachment.
     *
     * This is also needed in Vulkan for a similar reason.
     */
    FrameGraphId<FrameGraphTexture> duplicateDepthOutput = {};
    if (!mWorkaroundAllowReadOnlyAncillaryFeedbackLoop) {
        duplicateDepthOutput = blitDepth(fg, depth);
    }

    auto const& SSAOPass = fg.addPass<SSAOPassData>(
            "SSAO Pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                auto const& desc = builder.getDescriptor(depth);

                data.depth = builder.sample(depth);
                data.ssao = builder.createTexture("SSAO Buffer", {
                        .width = desc.width,
                        .height = desc.height,
                        .depth = computeBentNormals ? 2u : 1u,
                        .type = Texture::Sampler::SAMPLER_2D_ARRAY,
                        .format = (lowPassFilterEnabled || highQualityUpsampling || computeBentNormals) ?
                                TextureFormat::RGB8 : TextureFormat::R8
                });

                if (computeBentNormals) {
                    data.ao = builder.createSubresource(data.ssao, "SSAO attachment", { .layer = 0 });
                    data.bn = builder.createSubresource(data.ssao, "Bent Normals attachment", { .layer = 1 });
                    data.ao = builder.write(data.ao, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                    data.bn = builder.write(data.bn, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                } else {
                    data.ao = data.ssao;
                    data.ao = builder.write(data.ao, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                }

                // Here we use the depth test to skip pixels at infinity (i.e. the skybox)
                // Note that we have to clear the SAO buffer because blended objects will end-up
                // reading into it even though they were not written in the depth buffer.
                // The bilateral filter in the blur pass will ignore pixels at infinity.

                auto depthAttachment = duplicateDepthOutput ? duplicateDepthOutput : data.depth;

                depthAttachment = builder.read(depthAttachment,
                        FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
                builder.declareRenderPass("SSAO Target", {
                        .attachments = { .color = { data.ao, data.bn }, .depth = depthAttachment },
                        .clearColor = ClearColorValue{ 1.0f, 1.0f, 1.0f, 1.0f },
                        .clearFlags = TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1
                });
            },
            [=, this](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                // bind the per-view descriptorSet that is used for the structure pass
                getStructureDescriptorSet().bind(driver);
                bindPerRenderableDescriptorSet(driver);

                auto depth = resources.getTexture(data.depth);
                auto ssao = resources.getRenderPassInfo();
                auto const& desc = resources.getDescriptor(data.depth);

                // Estimate of the size in pixel units of a 1m tall/wide object viewed from 1m away (i.e. at z=-1)
                const float projectionScale = std::min(
                        0.5f * cameraInfo.projection[0].x * desc.width,
                        0.5f * cameraInfo.projection[1].y * desc.height);

                const auto invProjection = inverse(cameraInfo.projection);
                const float inc = (1.0f / (sampleCount - 0.5f)) * spiralTurns * f::TAU;

                const mat4 screenFromClipMatrix{ mat4::row_major_init{
                        0.5 * desc.width, 0.0, 0.0, 0.5 * desc.width,
                        0.0, 0.5 * desc.height, 0.0, 0.5 * desc.height,
                        0.0, 0.0, 0.5, 0.5,
                        0.0, 0.0, 0.0, 1.0
                }};

                std::string_view materialName;
                auto aoType = options.aoType;
#ifdef FILAMENT_DISABLE_GTAO
                materialName = computeBentNormals ? "saoBentNormals" : "sao";
                aoType = AmbientOcclusionOptions::AmbientOcclusionType::SAO;
#else
                if (aoType ==
                        AmbientOcclusionOptions::AmbientOcclusionType::GTAO) {
                    materialName = computeBentNormals ? "gtaoBentNormals" : "gtao";
                } else {
                    materialName = computeBentNormals ? "saoBentNormals" : "sao";
                }
#endif
                auto& material = getPostProcessMaterial(materialName);

                FMaterial* ma = material.getMaterial(mEngine);
                ma->getPrograms().setConstants({
                    { "useVisibilityBitmasks", options.gtao.useVisibilityBitmasks },
                    { "linearThickness", options.gtao.linearThickness },
                });

                FMaterialInstance* const mi = getMaterialInstance(driver, ma);

                // Set AO type specific material parameters
                switch (aoType) {
                    case AmbientOcclusionOptions::AmbientOcclusionType::SAO: {
                        // Where the falloff function peaks
                        const float peak = 0.1f * options.radius;
                        const float intensity = (f::TAU * peak) * options.intensity;

                        // always square AO result, as it looks much better
                        const float power = options.power * 2.0f;

                        mi->setParameter("minHorizonAngleSineSquared",
                                std::pow(std::sin(options.minHorizonAngleRad), 2.0f));
                        mi->setParameter("intensity", intensity / sampleCount);
                        mi->setParameter("power", power);
                        mi->setParameter("peak2", peak * peak);
                        mi->setParameter("bias", options.bias);
                        mi->setParameter("sampleCount",
                                float2{ sampleCount, 1.0f / (sampleCount - 0.5f) });
                        mi->setParameter("spiralTurns", spiralTurns);
                        mi->setParameter("angleIncCosSin", float2{ std::cos(inc), std::sin(inc) });
                        break;
                    }
                    case AmbientOcclusionOptions::AmbientOcclusionType::GTAO: {
                        const auto sliceCount = static_cast<float>(options.gtao.sampleSliceCount);
                        mi->setParameter("stepsPerSlice",
                                static_cast<float>(options.gtao.sampleStepsPerSlice));
                        mi->setParameter("sliceCount",
                                float2{ sliceCount, 1.0f / sliceCount });
                        mi->setParameter("power", options.power);
                        mi->setParameter("radius", options.radius);
                        mi->setParameter("intensity", options.intensity);
                        mi->setParameter("thicknessHeuristic", options.gtao.thicknessHeuristic);
                        mi->setParameter("constThickness", options.gtao.constThickness);

                        break;
                    }
                }

                // Set common material parameters
                mi->setParameter("invRadiusSquared", 1.0f / (options.radius * options.radius));
                mi->setParameter("depth", depth, SamplerParams{
                        .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST });
                mi->setParameter("screenFromViewMatrix",
                        mat4f(screenFromClipMatrix * cameraInfo.projection));
                mi->setParameter("resolution",
                        float4{ desc.width, desc.height, 1.0f / desc.width, 1.0f / desc.height });
                mi->setParameter("projectionScale", projectionScale);
                mi->setParameter("projectionScaleRadius", projectionScale * options.radius);
                mi->setParameter("positionParams",
                        float2{ invProjection[0][0], invProjection[1][1] } * 2.0f);
                mi->setParameter("maxLevel", uint32_t(levelCount - 1));
                mi->setParameter("invFarPlane", 1.0f / -cameraInfo.zf);
                mi->setParameter("ssctShadowDistance", options.ssct.shadowDistance);
                mi->setParameter("ssctConeAngleTangeant",
                        std::tan(options.ssct.lightConeRad * 0.5f));
                mi->setParameter("ssctContactDistanceMaxInv",
                        1.0f / options.ssct.contactDistanceMax);
                // light direction in view space
                const mat4f view{ cameraInfo.getUserViewMatrix() };
                const float3 l = normalize(
                        mat3f::getTransformForNormals(view.upperLeft())
                                * options.ssct.lightDirection);
                mi->setParameter("ssctIntensity",
                        options.ssct.enabled ? options.ssct.intensity : 0.0f);
                mi->setParameter("ssctVsLightDirection", -l);
                mi->setParameter("ssctDepthBias",
                        float2{ options.ssct.depthBias, options.ssct.depthSlopeBias });
                mi->setParameter("ssctSampleCount", uint32_t(options.ssct.sampleCount));
                mi->setParameter("ssctRayCount",
                        float2{ options.ssct.rayCount, 1.0f / float(options.ssct.rayCount) });

                mi->commit(driver, getUboManager());
                mi->use(driver);

                auto pipeline = getPipelineState(mi);
                pipeline.rasterState.depthFunc = RasterState::DepthFunc::L;
                assert_invariant(ssao.params.readOnlyDepthStencil & RenderPassParams::READONLY_DEPTH);
                renderFullScreenQuad(ssao, pipeline, driver);
                unbindAllDescriptorSets(driver);
            });

    FrameGraphId<FrameGraphTexture> ssao = SSAOPass->ssao;

    /*
     * Final separable bilateral blur pass
     */

    if (lowPassFilterEnabled) {
        ssao = bilateralBlurPass(fg, ssao, depth, { config.scale, 0 },
                cameraInfo.zf,
                TextureFormat::RGB8,
                config);

        ssao = bilateralBlurPass(fg, ssao, depth, { 0, config.scale },
                cameraInfo.zf,
                (highQualityUpsampling || computeBentNormals) ? TextureFormat::RGB8
                                                              : TextureFormat::R8,
                config);
    }

    return ssao;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::bilateralBlurPass(FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> const input,
        FrameGraphId<FrameGraphTexture> depth,
        int2 const axis, float const zf, TextureFormat const format,
        BilateralPassConfig const& config) noexcept {
    assert_invariant(depth);

    struct BlurPassData {
        FrameGraphId<FrameGraphTexture> input;
        FrameGraphId<FrameGraphTexture> blurred;
        FrameGraphId<FrameGraphTexture> ao;
        FrameGraphId<FrameGraphTexture> bn;
    };

    auto const& blurPass = fg.addPass<BlurPassData>("Separable Blur Pass",
            [&](FrameGraph::Builder& builder, auto& data) {

                auto const& desc = builder.getDescriptor(input);

                data.input = builder.sample(input);

                data.blurred = builder.createTexture("Blurred output", {
                        .width = desc.width,
                        .height = desc.height,
                        .depth = desc.depth,
                        .type = desc.type,
                        .format = format });

                depth = builder.read(depth, FrameGraphTexture::Usage::DEPTH_ATTACHMENT);

                if (config.bentNormals) {
                    data.ao = builder.createSubresource(data.blurred, "SSAO attachment", { .layer = 0 });
                    data.bn = builder.createSubresource(data.blurred, "Bent Normals attachment", { .layer = 1 });
                    data.ao = builder.write(data.ao, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                    data.bn = builder.write(data.bn, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                } else {
                    data.ao = data.blurred;
                    data.ao = builder.write(data.ao, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                }

                // Here we use the depth test to skip pixels at infinity (i.e. the skybox)
                // We need to clear the buffers because we are skipping pixels at infinity (skybox)
                data.blurred = builder.write(data.blurred, FrameGraphTexture::Usage::COLOR_ATTACHMENT);

                builder.declareRenderPass("Blurred target", {
                        .attachments = { .color = { data.ao, data.bn }, .depth = depth },
                        .clearColor = ClearColorValue{ 1.0f, 1.0f, 1.0f, 1.0f },
                        .clearFlags = TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1
                });
            },
            [=, this](FrameGraphResources const& resources,
                    auto const& data, DriverApi& driver) {
                // TODO: the structure descriptor set might not be the best fit.
                getStructureDescriptorSet().bind(driver);
                bindPerRenderableDescriptorSet(driver);

                auto ssao = resources.getTexture(data.input);
                auto blurred = resources.getRenderPassInfo();
                auto const& desc = resources.getDescriptor(data.blurred);

                // unnormalized gaussian half-kernel of a given standard deviation
                // returns number of samples stored in the array (max 16)
                constexpr size_t kernelArraySize = 16; // limited by bilateralBlur.mat
                auto gaussianKernel =
                        [kernelArraySize](float* outKernel, size_t const gaussianWidth, float const stdDev) -> uint32_t {
                    const size_t gaussianSampleCount = std::min(kernelArraySize, (gaussianWidth + 1u) / 2u);
                    for (size_t i = 0; i < gaussianSampleCount; i++) {
                        float const x = float(i);
                        float const g = std::exp(-(x * x) / (2.0f * stdDev * stdDev));
                        outKernel[i] = g;
                    }
                    return uint32_t(gaussianSampleCount);
                };

                float kGaussianSamples[kernelArraySize];
                uint32_t const kGaussianCount = gaussianKernel(kGaussianSamples,
                        config.kernelSize, config.standardDeviation);

                auto& material = config.bentNormals ?
                        getPostProcessMaterial("bilateralBlurBentNormals") :
                        getPostProcessMaterial("bilateralBlur");
                FMaterial const* const ma = material.getMaterial(mEngine);
                FMaterialInstance* const mi = getMaterialInstance(driver, ma);
                mi->setParameter("ssao", ssao, { /* only reads level 0 */ });
                mi->setParameter("axis", axis / float2{desc.width, desc.height});
                mi->setParameter("kernel", kGaussianSamples, kGaussianCount);
                mi->setParameter("sampleCount", kGaussianCount);
                mi->setParameter("farPlaneOverEdgeDistance", -zf / config.bilateralThreshold);

                mi->commit(driver, getUboManager());
                mi->use(driver);

                auto pipeline = getPipelineState(mi);
                pipeline.rasterState.depthFunc = RasterState::DepthFunc::L;
                renderFullScreenQuad(blurred, pipeline, driver);
                unbindAllDescriptorSets(driver);
            });

    return blurPass->blurred;
}

PostProcessManager::ScreenSpaceRefConfig PostProcessManager::prepareMipmapSSR(FrameGraph& fg,
        uint32_t const width, uint32_t const height, TextureFormat const format,
        float const verticalFieldOfView, float2 const scale) noexcept {

    // A 2:1 linear downsample averages two source texels per axis, with a
    // standard deviation of half a texel. Convert that scale to world units.
    const float texelSizeAtOneMeter = std::tan(verticalFieldOfView) / float(height);
    const float refractionLodOffset = -std::log2(f::SQRT2 * 0.5f * texelSizeAtOneMeter);

    // LOD count, we don't go lower than 16 texel in one dimension
    uint8_t roughnessLodCount = FTexture::maxLevelCount(width, height);
    roughnessLodCount = std::max(std::min(4, +roughnessLodCount), +roughnessLodCount - 4);

    // Make sure we keep the original buffer aspect ratio (this is because dynamic-resolution is
    // not necessarily homogenous).
    uint32_t w = width;
    uint32_t h = height;
    if (scale.x != scale.y) {
        // dynamic resolution wasn't homogenous, which would affect the blur, so make sure to
        // keep an intermediary buffer that has the same aspect-ratio as the original.
        const float homogenousScale = std::sqrt(scale.x * scale.y);
        w = uint32_t((homogenousScale / scale.x) * float(width));
        h = uint32_t((homogenousScale / scale.y) * float(height));
    }

    const FrameGraphTexture::Descriptor outDesc{
            .width = w, .height = h, .depth = 2,
            .levels = roughnessLodCount,
            .type = SamplerType::SAMPLER_2D_ARRAY,
            .format = format,
    };

    struct PrepareMipmapSSRPassData {
        FrameGraphId<FrameGraphTexture> ssr;
        FrameGraphId<FrameGraphTexture> refraction;
        FrameGraphId<FrameGraphTexture> reflection;
    };
    auto const& pass = fg.addPass<PrepareMipmapSSRPassData>("Prepare MipmapSSR Pass",
            [&](FrameGraph::Builder& builder, auto& data){
                // create the SSR 2D array
                data.ssr = builder.createTexture("ssr", outDesc);
                // create the refraction subresource at layer 0
                data.refraction = builder.createSubresource(data.ssr, "refraction", {.layer = 0 });
                // create the reflection subresource at layer 1
                data.reflection = builder.createSubresource(data.ssr, "reflection", {.layer = 1 });
            });

    return {
            .ssr = pass->ssr,
            .refraction = pass->refraction,
            .reflection = pass->reflection,
            .lodOffset = refractionLodOffset,
            .roughnessLodCount = roughnessLodCount
    };
}

FrameGraphId<FrameGraphTexture> PostProcessManager::generateMipmapSSR(
        PostProcessManager& ppm, FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> input,
        FrameGraphId<FrameGraphTexture> output,
        bool const needInputDuplication, ScreenSpaceRefConfig const& config) noexcept {

    // Descriptor of our actual input image (e.g. reflection buffer or refraction framebuffer)
    auto const& desc = fg.getDescriptor(input);

    // Descriptor of the destination. `output` is a subresource (i.e. a layer of a 2D array)
    auto const& outDesc = fg.getDescriptor(output);

    /*
     * Resolve if needed + copy the image into first LOD
     */

    // needInputDuplication:
    // In some situations it's not possible to use the FrameGraph's forwardResource(),
    // as an optimization because the SSR buffer must be distinct from the color buffer
    // (input here), because we can't read and write into the same buffer (e.g. for refraction).

    if (needInputDuplication || outDesc.width != desc.width || outDesc.height != desc.height) {
        if (desc.samples > 1 &&
                outDesc.width == desc.width && outDesc.height == desc.height &&
                desc.format == outDesc.format) {
            // Resolve directly into the destination. This guarantees a blit/resolve will be
            // performed (i.e.: the source is copied) and we also guarantee that format/scaling
            // is the same after the forwardResource call below.
            input = ppm.resolve(fg, "ssr", input, outDesc);
        } else {
            // First resolve (if needed), may be a no-op. Guarantees that format/size is unchanged
            // by construction.
            input = ppm.resolve(fg, "ssr", input, { .levels = 1 });
            // Then blit into an appropriate texture, this handles scaling and format conversion.
            // The input/output sizes may differ when non-homogenous DSR is enabled.
            input = ppm.blit(fg, false, input, { 0, 0, desc.width, desc.height }, outDesc,
                    SamplerMagFilter::LINEAR, SamplerMinFilter::LINEAR);
        }
    }

    // A lot of magic happens right here. This forward call replaces 'input' (which is either
    // the actual input we received when entering this function, or, a resolved version of it) by
    // our output. Effectively, forcing the methods *above* to render into our output.
    output = fg.forwardResource(output, input);

    /*
     * Generate mipmap chain
     */

    struct MipTargets {
        FixedCapacityVector<FrameGraphId<FrameGraphTexture>> levels;
    };
    auto const layer = fg.getSubResourceDescriptor(output).layer;
    auto const& targets = fg.addPass<MipTargets>("Create SSR mip targets",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.levels.reserve(config.roughnessLodCount - 1);
                for (uint8_t level = 1; level < config.roughnessLodCount; ++level) {
                    data.levels.push_back(builder.createSubresource(config.ssr, "SSR mip",
                            { .level = level, .layer = layer }));
                }
            });
    auto previous = output;
    for (auto const mip : targets->levels) {
        auto const source = fg.getDescriptor(previous);
        auto const mipDesc = fg.getDescriptor(mip);
        auto scratchDesc = mipDesc;
        scratchDesc.type = SamplerType::SAMPLER_2D;
        scratchDesc.depth = 1;
        // Don't sample the SSR array while rendering to one of its subresources.
        previous = ppm.blit(fg, false, previous, { 0, 0, source.width, source.height },
                scratchDesc, SamplerMagFilter::LINEAR, SamplerMinFilter::LINEAR);
        ppm.blit(fg, false, previous, { 0, 0, mipDesc.width, mipDesc.height }, mipDesc,
                SamplerMagFilter::NEAREST, SamplerMinFilter::NEAREST, mip);
    }
    return output;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::dof(FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> const input,
        FrameGraphId<FrameGraphTexture> const depth,
        const CameraInfo& cameraInfo,
        bool const translucent,
        float2 bokehScale,
        const DepthOfFieldOptions& dofOptions) noexcept {

    assert_invariant(depth);

    PostProcessVariant const variant =
            translucent ? PostProcessVariant::TRANSLUCENT : PostProcessVariant::OPAQUE;

    const TextureFormat format = translucent ? TextureFormat::RGBA16F
                                             : TextureFormat::R11F_G11F_B10F;

    // Rotate the bokeh based on the aperture diameter (i.e. angle of the blades)
    float bokehAngle = f::PI / 6.0f;
    if (dofOptions.maxApertureDiameter > 0.0f) {
        bokehAngle += f::PI_2 * saturate(cameraInfo.A / dofOptions.maxApertureDiameter);
    }

    /*
     * Circle-of-confusion
     * -------------------
     *
     * (see https://en.wikipedia.org/wiki/Circle_of_confusion)
     *
     * Ap: aperture [m]
     * f: focal length [m]
     * S: focus distance [m]
     * d: distance to the focal plane [m]
     *
     *            f      f     |      S  |
     * coc(d) =  --- . ----- . | 1 - --- |      in meters (m)
     *           Ap    S - f   |      d  |
     *
     *  This can be rewritten as:
     *
     *  coc(z) = Kc . Ks . (1 - S / d)          in pixels [px]
     *
     *                A.f
     *          Kc = -----          with: A = f / Ap
     *               S - f
     *
     *          Ks = height [px] / SensorSize [m]        pixel conversion
     *
     *
     *  We also introduce a "cocScale" factor for artistic reasons (see code below).
     *
     *
     *  Object distance computation (d)
     *  -------------------------------
     *
     *  1/d is computed from the depth buffer value as:
     *  (note: our Z clip space is 1 to 0 (inverted DirectX NDC))
     *
     *          screen-space -> clip-space -> view-space -> distance (*-1)
     *
     *   v_s = { x, y, z, 1 }                     // screen space (reversed-z)
     *   v_c = v_s                                // clip space (matches screen space)
     *   v   = inverse(projection) * v_c          // view space
     *   d   = -v.z / v.w                         // view space distance to camera
     *   1/d = -v.w / v.z
     *
     * Assuming a generic projection matrix of the form:
     *
     *    a 0 x 0
     *    0 b y 0
     *    0 0 A B
     *    0 0 C 0
     *
     * It comes that:
     *
     *           C          A
     *    1/d = --- . z  - ---
     *           B          B
     *
     * note: Here the result doesn't depend on {x, y}. This wouldn't be the case with a
     *       tilt-shift lens.
     *
     * Mathematica code:
     *      p = {{a, 0, b, 0}, {0, c, d, 0}, {0, 0, m22, m32}, {0, 0, m23, 0}};
     *      v = {x, y, z, 1};
     *      f = Inverse[p].v;
     *      Simplify[f[[4]]/f[[3]]]
     *
     * Plugging this back into the expression of: coc(z) = Kc . Ks . (1 - S / d)
     * We get that:  coc(z) = C0 * z + C1
     * With: C0 = - Kc * Ks * S * -C / B
     *       C1 =   Kc * Ks * (1 + S * A / B)
     *
     * It's just a madd!
     */
    const float focusDistance = cameraInfo.d;
    auto const& desc = fg.getDescriptor<FrameGraphTexture>(input);
    const float Kc = (cameraInfo.A * cameraInfo.f) / (focusDistance - cameraInfo.f);
    const float Ks = float(desc.height) / FCamera::SENSOR_SIZE;
    const float K  = dofOptions.cocScale * Ks * Kc;

    auto const& p = cameraInfo.projection;
    const float2 cocParams = {
              K * focusDistance * p[2][3] / p[3][2],
              K * (1.0 + focusDistance * p[2][2] / p[3][2])
    };

    /*
     * dofResolution is used to chose between full- or quarter-resolution
     * for the DoF calculations. Set to [1] for full resolution or [2] for quarter-resolution.
     */
    const uint32_t dofResolution = dofOptions.nativeResolution ? 1u : 2u;

    auto const& colorDesc = fg.getDescriptor(input);
    const uint32_t width  = colorDesc.width  / dofResolution;
    const uint32_t height = colorDesc.height / dofResolution;

    // at full resolution, 4 "safe" levels are guaranteed
    constexpr uint32_t maxMipLevels = 4u;

    // compute numbers of "safe" levels (should be 4, but can be 3 at half res)
    const uint8_t mipmapCount = std::min(maxMipLevels, ctz(width | height));
    assert_invariant(mipmapCount == maxMipLevels || mipmapCount == maxMipLevels-1);

    /*
     * Setup:
     *      - Downsample of color buffer
     *      - Separate near & far field
     *      - Generate Circle Of Confusion buffer
     */

    struct PostProcessDofDownsample {
        FrameGraphId<FrameGraphTexture> color;
        FrameGraphId<FrameGraphTexture> depth;
        FrameGraphId<FrameGraphTexture> outColor;
        FrameGraphId<FrameGraphTexture> outCoc;
    };

    auto const& ppDoFDownsample = fg.addPass<PostProcessDofDownsample>("DoF Downsample",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.color = builder.sample(input);
                data.depth = builder.sample(depth);

                data.outColor = builder.createTexture("dof downsample output", {
                        .width  = width, .height = height, .levels = mipmapCount, .format = format
                });
                data.outCoc = builder.createTexture("dof CoC output", {
                        .width  = width, .height = height, .levels = mipmapCount,
                        .format = TextureFormat::R16F,
                        .swizzle = {
                                // the next stage expects min/max CoC in the red/green channel
                                .r = TextureSwizzle::CHANNEL_0,
                                .g = TextureSwizzle::CHANNEL_0 },
                });
                data.outColor = builder.write(data.outColor, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                data.outCoc   = builder.write(data.outCoc,   FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                builder.declareRenderPass("DoF Target", { .attachments = {
                                .color = { data.outColor, data.outCoc }
                        }
                });
            },
            [=, this](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);

                auto const& out = resources.getRenderPassInfo();
                auto color = resources.getTexture(data.color);
                auto depth = resources.getTexture(data.depth);
                auto const& material = (dofResolution == 1) ?
                        getPostProcessMaterial("dofCoc") :
                        getPostProcessMaterial("dofDownsample");
                FMaterialInstance* const mi = getMaterialInstance(mEngine, driver, material);

                mi->setParameter("color", color, SamplerParams{
                        .filterMin = SamplerMinFilter::NEAREST });
                mi->setParameter("depth", depth, SamplerParams{
                        .filterMin = SamplerMinFilter::NEAREST });
                mi->setParameter("cocParams", cocParams);
                mi->setParameter("cocClamp", float2{
                    -(dofOptions.maxForegroundCOC ? dofOptions.maxForegroundCOC : DOF_DEFAULT_MAX_COC),
                      dofOptions.maxBackgroundCOC ? dofOptions.maxBackgroundCOC : DOF_DEFAULT_MAX_COC});
                mi->setParameter("texelSize", float2{
                        1.0f / float(colorDesc.width),
                        1.0f / float(colorDesc.height) });
                commitAndRenderFullScreenQuad(driver, out, mi);
                unbindAllDescriptorSets(driver);
            });

    /*
     * Setup (Continued)
     *      - Generate mipmaps
     */

    struct PostProcessDofMipmap {
        FrameGraphId<FrameGraphTexture> inOutColor;
        FrameGraphId<FrameGraphTexture> inOutCoc;
        uint32_t rp[maxMipLevels];
    };

    assert_invariant(mipmapCount - 1 <= sizeof(PostProcessDofMipmap::rp) / sizeof(uint32_t));

    auto const& ppDoFMipmap = fg.addPass<PostProcessDofMipmap>("DoF Mipmap",
            [&](FrameGraph::Builder& builder, auto& data) {
                builder.reserveRenderTargets(mipmapCount - 1u);
                data.inOutColor = builder.sample(ppDoFDownsample->outColor);
                data.inOutCoc   = builder.sample(ppDoFDownsample->outCoc);
                for (size_t i = 0; i < mipmapCount - 1u; i++) {
                    // make sure inputs are always multiple of two (should be true by construction)
                    // (this is so that we can compute clean mip levels)
                    assert_invariant((FTexture::valueForLevel(uint8_t(i), fg.getDescriptor(data.inOutColor).width ) & 0x1u) == 0);
                    assert_invariant((FTexture::valueForLevel(uint8_t(i), fg.getDescriptor(data.inOutColor).height) & 0x1u) == 0);

                    auto inOutColor = builder.createSubresource(data.inOutColor, "Color mip", { .level = uint8_t(i + 1) });
                    auto inOutCoc   = builder.createSubresource(data.inOutCoc, "Coc mip", { .level = uint8_t(i + 1) });

                    inOutColor = builder.write(inOutColor, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                    inOutCoc   = builder.write(inOutCoc,   FrameGraphTexture::Usage::COLOR_ATTACHMENT);

                    data.rp[i] = builder.declareRenderPass("DoF Target", { .attachments = {
                                .color = { inOutColor, inOutCoc  }
                        }
                    });
                }
            },
            [=, this](FrameGraphResources const& resources,
                    auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);

                auto desc       = resources.getDescriptor(data.inOutColor);
                auto inOutColor = resources.getTexture(data.inOutColor);
                auto inOutCoc   = resources.getTexture(data.inOutCoc);

                auto const& material = getPostProcessMaterial("dofMipmap");
                FMaterial const* const ma = material.getMaterial(mEngine);
                FMaterialInstance* const mi = getMaterialInstance(driver, ma, variant);

                auto const pipeline = getPipelineState(mi, variant);

                for (size_t level = 0 ; level < mipmapCount - 1u ; level++) {
                    const float w = FTexture::valueForLevel(level, desc.width);
                    const float h = FTexture::valueForLevel(level, desc.height);
                    auto const& out = resources.getRenderPassInfo(data.rp[level]);
                    auto inColor = driver.createTextureView(inOutColor, level, 1);
                    auto inCoc = driver.createTextureView(inOutCoc, level, 1);
                    // FIXME: is this necessary?
                    FMaterialInstance* const mi = getMaterialInstance(driver, ma, variant);

                    mi->setParameter("color", inColor, SamplerParams{
                            .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST });
                    mi->setParameter("coc",   inCoc,   SamplerParams{
                            .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST });
                    mi->setParameter("weightScale", 0.5f / float(1u << level));   // FIXME: halfres?
                    mi->setParameter("texelSize", float2{ 1.0f / w, 1.0f / h });
                    mi->commit(driver, getUboManager());
                    mi->use(driver);

                    renderFullScreenQuad(out, pipeline, driver);
                    DescriptorSet::unbind(driver, DescriptorSetBindingPoints::PER_MATERIAL);

                    driver.destroyTexture(inColor);
                    driver.destroyTexture(inCoc);
                }
                unbindAllDescriptorSets(driver);
            });

    /*
     * Setup (Continued)
     *      - Generate min/max tiles for far/near fields (continued)
     */

    auto inTilesCocMinMax = ppDoFDownsample->outCoc;

    // TODO: Should the tile size be in real pixels? i.e. always 16px instead of being dependant on
    //       the DoF effect resolution?
    // Size of a tile in full-resolution pixels -- must match TILE_SIZE in dofDilate.mat
    constexpr size_t tileSize = 16;

    // we assume the width/height is already multiple of 16
    assert_invariant(!(colorDesc.width  & 0xF) && !(colorDesc.height & 0xF));
    const uint32_t tileBufferWidth  = width;
    const uint32_t tileBufferHeight = height;
    const size_t tileReductionCount = ctz(tileSize / dofResolution);

    struct PostProcessDofTiling1 {
        FrameGraphId<FrameGraphTexture> inCocMinMax;
        FrameGraphId<FrameGraphTexture> outTilesCocMinMax;
    };

    const bool textureSwizzleSupported = Texture::isTextureSwizzleSupported(mEngine);
    for (size_t i = 0; i < tileReductionCount; i++) {
        auto const& ppDoFTiling = fg.addPass<PostProcessDofTiling1>("DoF Tiling",
                [&](FrameGraph::Builder& builder, auto& data) {

                    // this must be true by construction
                    assert_invariant(((tileBufferWidth  >> i) & 1u) == 0);
                    assert_invariant(((tileBufferHeight >> i) & 1u) == 0);

                    data.inCocMinMax = builder.sample(inTilesCocMinMax);
                    data.outTilesCocMinMax = builder.createTexture("dof tiles output", {
                            .width  = tileBufferWidth  >> (i + 1u),
                            .height = tileBufferHeight >> (i + 1u),
                            .format = TextureFormat::RG16F
                    });
                    data.outTilesCocMinMax = builder.declareRenderPass(data.outTilesCocMinMax);
                },
                [=, this](FrameGraphResources const& resources,
                        auto const& data, DriverApi& driver) {
                    bindPostProcessDescriptorSet(driver);
                    bindPerRenderableDescriptorSet(driver);
                    auto const& inputDesc = resources.getDescriptor(data.inCocMinMax);
                    auto const& out = resources.getRenderPassInfo();
                    auto inCocMinMax = resources.getTexture(data.inCocMinMax);
                    auto const& material = (!textureSwizzleSupported && (i == 0)) ?
                            getPostProcessMaterial("dofTilesSwizzle") :
                            getPostProcessMaterial("dofTiles");
                    FMaterialInstance* const mi = getMaterialInstance(mEngine, driver, material);
                    mi->setParameter("cocMinMax", inCocMinMax, SamplerParams{
                            .filterMin = SamplerMinFilter::NEAREST });
                    mi->setParameter("texelSize", float2{ 1.0f / inputDesc.width, 1.0f / inputDesc.height });
                    commitAndRenderFullScreenQuad(driver, out, mi);
                    unbindAllDescriptorSets(driver);
                });
        inTilesCocMinMax = ppDoFTiling->outTilesCocMinMax;
    }

    /*
     * Dilate tiles
     */

    // This is a small helper that does one round of dilate
    auto dilate = [&](FrameGraphId<FrameGraphTexture> const input) -> FrameGraphId<FrameGraphTexture> {

        struct PostProcessDofDilate {
            FrameGraphId<FrameGraphTexture> inTilesCocMinMax;
            FrameGraphId<FrameGraphTexture> outTilesCocMinMax;
        };

        auto const& ppDoFDilate = fg.addPass<PostProcessDofDilate>("DoF Dilate",
                [&](FrameGraph::Builder& builder, auto& data) {
                    auto const& inputDesc = fg.getDescriptor(input);
                    data.inTilesCocMinMax = builder.sample(input);
                    data.outTilesCocMinMax = builder.createTexture("dof dilated tiles output", inputDesc);
                    data.outTilesCocMinMax = builder.declareRenderPass(data.outTilesCocMinMax );
                },
                [=, this](FrameGraphResources const& resources,
                        auto const& data, DriverApi& driver) {
                    bindPostProcessDescriptorSet(driver);
                    bindPerRenderableDescriptorSet(driver);

                    auto const& out = resources.getRenderPassInfo();
                    auto inTilesCocMinMax = resources.getTexture(data.inTilesCocMinMax);
                    auto const& material = getPostProcessMaterial("dofDilate");
                    FMaterialInstance* const mi = getMaterialInstance(mEngine, driver, material);
                    mi->setParameter("tiles", inTilesCocMinMax, SamplerParams{
                            .filterMin = SamplerMinFilter::NEAREST });
                    commitAndRenderFullScreenQuad(driver, out, mi);
                    unbindAllDescriptorSets(driver);
                });
        return ppDoFDilate->outTilesCocMinMax;
    };

    // Tiles of 16 full-resolution pixels requires two dilate rounds to accommodate our max Coc of 32 pixels
    // (note: when running at half-res, the tiles are 8 half-resolution pixels, and still need two
    //  dilate rounds to accommodate the mac CoC pf 16 half-resolution pixels)
    auto dilated = dilate(inTilesCocMinMax);
    dilated = dilate(dilated);

    /*
     * DoF blur pass
     */

    struct PostProcessDof {
        FrameGraphId<FrameGraphTexture> color;
        FrameGraphId<FrameGraphTexture> coc;
        FrameGraphId<FrameGraphTexture> tilesCocMinMax;
        FrameGraphId<FrameGraphTexture> outColor;
        FrameGraphId<FrameGraphTexture> outAlpha;
    };

    auto const& ppDoF = fg.addPass<PostProcessDof>("DoF",
            [&](FrameGraph::Builder& builder, auto& data) {

                data.color          = builder.sample(ppDoFMipmap->inOutColor);
                data.coc            = builder.sample(ppDoFMipmap->inOutCoc);
                data.tilesCocMinMax = builder.sample(dilated);

                data.outColor = builder.createTexture("dof color output", {
                        .width  = colorDesc.width  / dofResolution,
                        .height = colorDesc.height / dofResolution,
                        .format = fg.getDescriptor(data.color).format
                });
                data.outAlpha = builder.createTexture("dof alpha output", {
                        .width  = colorDesc.width  / dofResolution,
                        .height = colorDesc.height / dofResolution,
                        .format = TextureFormat::R8
                });
                data.outColor  = builder.write(data.outColor, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                data.outAlpha  = builder.write(data.outAlpha, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                builder.declareRenderPass("DoF Target", {
                        .attachments = { .color = { data.outColor, data.outAlpha }}
                });
            },
            [=, this](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);

                auto const& out = resources.getRenderPassInfo();

                auto color          = resources.getTexture(data.color);
                auto coc            = resources.getTexture(data.coc);
                auto tilesCocMinMax = resources.getTexture(data.tilesCocMinMax);

                auto const& inputDesc = resources.getDescriptor(data.coc);

                auto const& material = getPostProcessMaterial("dof");
                FMaterialInstance* const mi = getMaterialInstance(mEngine, driver, material);
                // it's not safe to use bilinear filtering in the general case (causes artifacts around edges)
                mi->setParameter("color", color, SamplerParams{
                        .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST });
                mi->setParameter("colorLinear", color, SamplerParams{
                        .filterMin = SamplerMinFilter::LINEAR_MIPMAP_NEAREST });
                mi->setParameter("coc", coc, SamplerParams{
                        .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST });
                mi->setParameter("tiles", tilesCocMinMax, SamplerParams{
                        .filterMin = SamplerMinFilter::NEAREST });
                mi->setParameter("cocToTexelScale", float2{
                        bokehScale.x / (inputDesc.width * dofResolution),
                        bokehScale.y / (inputDesc.height * dofResolution)
                });
                mi->setParameter("cocToPixelScale", (1.0f / float(dofResolution)));
                mi->setParameter("ringCounts", float4{
                    dofOptions.foregroundRingCount ? dofOptions.foregroundRingCount : DOF_DEFAULT_RING_COUNT,
                    dofOptions.backgroundRingCount ? dofOptions.backgroundRingCount : DOF_DEFAULT_RING_COUNT,
                    dofOptions.fastGatherRingCount ? dofOptions.fastGatherRingCount : DOF_DEFAULT_RING_COUNT,
                    0.0 // unused for now
                });
                mi->setParameter("bokehAngle",  bokehAngle);
                commitAndRenderFullScreenQuad(driver, out, mi);
                unbindAllDescriptorSets(driver);
            });

    /*
     * DoF median
     */

    struct PostProcessDofMedian {
        FrameGraphId<FrameGraphTexture> inColor;
        FrameGraphId<FrameGraphTexture> inAlpha;
        FrameGraphId<FrameGraphTexture> tilesCocMinMax;
        FrameGraphId<FrameGraphTexture> outColor;
        FrameGraphId<FrameGraphTexture> outAlpha;
    };

    auto const& ppDoFMedian = fg.addPass<PostProcessDofMedian>("DoF Median",
            [&](FrameGraph::Builder& builder, auto& data) {

                data.inColor        = builder.sample(ppDoF->outColor);
                data.inAlpha        = builder.sample(ppDoF->outAlpha);
                data.tilesCocMinMax = builder.sample(dilated);

                data.outColor = builder.createTexture("dof color output", fg.getDescriptor(data.inColor));
                data.outAlpha = builder.createTexture("dof alpha output", fg.getDescriptor(data.inAlpha));
                data.outColor = builder.write(data.outColor, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                data.outAlpha = builder.write(data.outAlpha, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                builder.declareRenderPass("DoF Target", {
                        .attachments = { .color = { data.outColor, data.outAlpha }}
                });
            },
            [=, this](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);

                auto const& out = resources.getRenderPassInfo();

                auto inColor        = resources.getTexture(data.inColor);
                auto inAlpha        = resources.getTexture(data.inAlpha);
                auto tilesCocMinMax = resources.getTexture(data.tilesCocMinMax);

                auto const& material = getPostProcessMaterial("dofMedian");
                FMaterialInstance* const mi = getMaterialInstance(mEngine, driver, material);
                mi->setParameter("dof",   inColor,        SamplerParams{
                        .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST });
                mi->setParameter("alpha", inAlpha,        SamplerParams{
                        .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST });
                mi->setParameter("tiles", tilesCocMinMax, SamplerParams{
                        .filterMin = SamplerMinFilter::NEAREST });
                commitAndRenderFullScreenQuad(driver, out, mi);
                unbindAllDescriptorSets(driver);
            });


    /*
     * DoF recombine
     */

    auto outColor = ppDoFMedian->outColor;
    auto outAlpha = ppDoFMedian->outAlpha;
    if (dofOptions.filter == DepthOfFieldOptions::Filter::NONE) {
        outColor = ppDoF->outColor;
        outAlpha = ppDoF->outAlpha;
    }

    struct PostProcessDofCombine {
        FrameGraphId<FrameGraphTexture> color;
        FrameGraphId<FrameGraphTexture> dof;
        FrameGraphId<FrameGraphTexture> alpha;
        FrameGraphId<FrameGraphTexture> tilesCocMinMax;
        FrameGraphId<FrameGraphTexture> output;
    };

    auto const& ppDoFCombine = fg.addPass<PostProcessDofCombine>("DoF combine",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.color      = builder.sample(input);
                data.dof        = builder.sample(outColor);
                data.alpha      = builder.sample(outAlpha);
                data.tilesCocMinMax = builder.sample(dilated);
                auto const& inputDesc = fg.getDescriptor(data.color);
                data.output = builder.createTexture("DoF output", inputDesc);
                data.output = builder.declareRenderPass(data.output);
            },
            [=, this](FrameGraphResources const& resources,
                    auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);

                auto const& out = resources.getRenderPassInfo();

                auto color      = resources.getTexture(data.color);
                auto dof        = resources.getTexture(data.dof);
                auto alpha      = resources.getTexture(data.alpha);
                auto tilesCocMinMax = resources.getTexture(data.tilesCocMinMax);

                auto const& material = getPostProcessMaterial("dofCombine");
                FMaterialInstance* const mi = getMaterialInstance(mEngine, driver, material);
                mi->setParameter("color", color, SamplerParams{
                        .filterMin = SamplerMinFilter::NEAREST });
                mi->setParameter("dof",   dof,   SamplerParams{
                        .filterMag = SamplerMagFilter::NEAREST });
                mi->setParameter("alpha", alpha, SamplerParams{
                        .filterMag = SamplerMagFilter::NEAREST });
                mi->setParameter("tiles", tilesCocMinMax, SamplerParams{
                        .filterMin = SamplerMinFilter::NEAREST });
                commitAndRenderFullScreenQuad(driver, out, mi);
                unbindAllDescriptorSets(driver);
            });

    return ppDoFCombine->output;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::downscalePass(FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> const input,
        FrameGraphTexture::Descriptor const& outDesc,
        bool const threshold, float const highlight, bool const fireflies) noexcept {
    struct DownsampleData {
        FrameGraphId<FrameGraphTexture> input;
        FrameGraphId<FrameGraphTexture> output;
    };
    auto const& downsamplePass = fg.addPass<DownsampleData>("Downsample",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.input = builder.sample(input);
                data.output = builder.createTexture("Downsample-output", outDesc);
                builder.declareRenderPass(data.output);
            },
            [=, this](FrameGraphResources const& resources,
                    auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);

                auto const& out = resources.getRenderPassInfo();
                auto const& material = getPostProcessMaterial("bloomDownsample2x");
                FMaterialInstance* const mi = getMaterialInstance(mEngine, driver, material);
                mi->setParameter("source", resources.getTexture(data.input), SamplerParams{
                        .filterMag = SamplerMagFilter::LINEAR,
                        .filterMin = SamplerMinFilter::LINEAR
                });
                mi->setParameter("level", 0);
                mi->setParameter("threshold", threshold ? 1.0f : 0.0f);
                mi->setParameter("fireflies", fireflies ? 1.0f : 0.0f);
                mi->setParameter("invHighlight", std::isinf(highlight) ? 0.0f : 1.0f / highlight);
                commitAndRenderFullScreenQuad(driver, out, mi);
                unbindAllDescriptorSets(driver);
            });
    return downsamplePass->output;
}

PostProcessManager::BloomPassOutput PostProcessManager::bloom(FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> input, TextureFormat const outFormat,
        BloomOptions& inoutBloomOptions, float2 const scale) noexcept {

    // Figure out a good size for the bloom buffer. We must use a fixed bloom buffer size so
    // that the size/strength of the bloom doesn't vary much with the resolution, otherwise
    // dynamic resolution would affect the bloom effect too much.
    auto desc = fg.getDescriptor(input);

    // width and height after dynamic resolution upscaling
    const float aspect = (float(desc.width) * scale.y) / (float(desc.height) * scale.x);

    // FIXME: don't allow inoutBloomOptions.resolution to be larger than input's resolution
    //        (avoid upscale) but how does this affect dynamic resolution
    // FIXME: check what happens on WebGL and intel's processors

    // compute the desired bloom buffer size
    float bloomHeight = float(inoutBloomOptions.resolution);
    float bloomWidth  = bloomHeight * aspect;

    // With extreme aspect ratios the major axis can exceed the GPU's maximum
    // texture dimension. Scale both axes down proportionally so that the larger
    // one stays within the hardware limit.
    const float maxDimension = float(
            FTexture::getMaxTextureSize(mEngine, SamplerType::SAMPLER_2D));
    const float bloomMajor = std::max(bloomWidth, bloomHeight);
    if (bloomMajor > maxDimension) {
        const float clampScale = maxDimension / bloomMajor;
        bloomWidth  *= clampScale;
        bloomHeight *= clampScale;
    }

    // we might need to adjust the max # of levels
    const uint32_t major = uint32_t(std::max(bloomWidth,  bloomHeight));
    const uint8_t maxLevels = FTexture::maxLevelCount(major);
    inoutBloomOptions.levels = std::min(inoutBloomOptions.levels, maxLevels);
    inoutBloomOptions.levels = std::min(inoutBloomOptions.levels, kMaxBloomLevels);

    if (inoutBloomOptions.quality == QualityLevel::LOW) {
        // In low quality mode, we adjust the bloom buffer size so that both dimensions
        // have enough exact mip levels. This can slightly affect the aspect ratio causing
        // some artifacts:
        // - add some anamorphism (experimentally not visible)
        // - visible bloom size changes with dynamic resolution in non-homogenous mode
        // This allows us to use the 9 sample downsampling filter (instead of 13)
        // for at least 4 levels.
        uint32_t width  = std::max(16u, uint32_t(std::floor(bloomWidth)));
        uint32_t height = std::max(16u, uint32_t(std::floor(bloomHeight)));
        width  &= ~((1 << 4) - 1);  // at least 4 levels
        height &= ~((1 << 4) - 1);
        bloomWidth  = float(width);
        bloomHeight = float(height);
    }

    bool threshold = inoutBloomOptions.threshold;

    bool fireflies = threshold;

    assert_invariant(bloomWidth && bloomHeight);

    while (2 * bloomWidth < float(desc.width) || 2 * bloomHeight < float(desc.height)) {
        if (inoutBloomOptions.quality == QualityLevel::LOW ||
            inoutBloomOptions.quality == QualityLevel::MEDIUM) {
            input = downscalePass(fg, input, {
                            .width  = (desc.width  = std::max(1u, desc.width  / 2)),
                            .height = (desc.height = std::max(1u, desc.height / 2)),
                            .format = outFormat
                    },
                    threshold, inoutBloomOptions.highlight, fireflies);
            threshold = false; // we do the thresholding only once during down sampling
            fireflies = false; // we do the fireflies reduction only once during down sampling
        } else if (inoutBloomOptions.quality == QualityLevel::HIGH ||
                   inoutBloomOptions.quality == QualityLevel::ULTRA) {
            // In high quality mode, we increase the size of the bloom buffer such that the
            // first scaling is less than 2x, and we increase the number of levels accordingly.
            if (bloomWidth * 2.0f > 2048.0f || bloomHeight * 2.0f > 2048.0f) {
                // but we can't scale above the h/w guaranteed minspec
                break;
            }
            bloomWidth  *= 2.0f;
            bloomHeight *= 2.0f;
            inoutBloomOptions.levels++;
        }
    }

    // convert back to integer width/height
    uint32_t const width  = std::max(1u, uint32_t(std::floor(bloomWidth)));
    uint32_t const height = std::max(1u, uint32_t(std::floor(bloomHeight)));

    input = downscalePass(fg, input,
            { .width = width, .height = height, .format = outFormat },
            threshold, inoutBloomOptions.highlight, fireflies);

    struct BloomPassData {
        FrameGraphId<FrameGraphTexture> out;
        uint32_t outRT[kMaxBloomLevels];
    };

    // Creating a mip-chain poses a "feedback" loop problem on some GPU. We will disable
    // Bloom on these.
    // See: https://github.com/google/filament/issues/2338

    auto const& bloomDownsamplePass = fg.addPass<BloomPassData>("Bloom Downsample",
            [&](FrameGraph::Builder& builder, auto& data) {
                builder.reserveRenderTargets(inoutBloomOptions.levels);
                data.out = builder.createTexture("Bloom Out Texture", {
                        .width = width,
                        .height = height,
                        .levels = inoutBloomOptions.levels,
                        .format = outFormat
                });
                data.out = builder.sample(data.out);

                for (size_t i = 0; i < inoutBloomOptions.levels; i++) {
                    auto out = builder.createSubresource(data.out, "Bloom Out Texture mip",
                            { .level = uint8_t(i) });
                    if (i == 0) {
                        // this causes the last blit above to render into this mip
                       fg.forwardResource(out, input);
                    }
                    builder.declareRenderPass(out, &data.outRT[i]);
                }
            },
            [=, this](FrameGraphResources const& resources,
                    auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);

                // TODO: if downsampling is not exactly a multiple of two, use the 13 samples
                //       filter. This is generally the accepted solution, however, the 13 samples
                //       filter is not correct either when we don't sample at integer coordinates,
                //       but it seems ot create less artifacts.
                //       A better solution might be to use the filter described in
                //       Castaño, 2013, "Shadow Mapping Summary Part 1", which is 5x5 filter with
                //       9 samples, but works at all coordinates.

                auto hwOut = resources.getTexture(data.out);

                auto const& material9 = getPostProcessMaterial("bloomDownsample9");
                auto* mi9 = getMaterialInstance(mEngine, driver, material9);

                auto const& material13 = getPostProcessMaterial("bloomDownsample");
                auto* mi13 = getMaterialInstance(mEngine, driver, material13);
                // These material instances have no UBO updates in the loop, so we do not move
                // getMaterialInstance() inside the loop.

                for (size_t i = 1; i < inoutBloomOptions.levels; i++) {
                    auto hwDstRT = resources.getRenderPassInfo(data.outRT[i]);
                    hwDstRT.params.flags.discardStart = TargetBufferFlags::COLOR;
                    hwDstRT.params.flags.discardEnd = TargetBufferFlags::NONE;

                    // if downsampling is a multiple of 2 in each dimension we can use the
                    // 9 samples filter.
                    auto vp = resources.getRenderPassInfo(data.outRT[i-1]).params.viewport;
                    auto* const mi = (vp.width & 1 || vp.height & 1) ? mi13 : mi9;
                    auto hwOutView = driver.createTextureView(hwOut, i - 1, 1);
                    mi->setParameter("source", hwOutView, SamplerParams{
                            .filterMag = SamplerMagFilter::LINEAR,
                            .filterMin = SamplerMinFilter::LINEAR_MIPMAP_NEAREST });
                    commitAndRenderFullScreenQuad(driver, hwDstRT, mi);
                    driver.destroyTexture(hwOutView);
                }
                unbindAllDescriptorSets(driver);
            });

    // output of bloom downsample pass becomes input of next (flare) pass
    input = bloomDownsamplePass->out;

    // flare pass
    auto const flare = flarePass(fg, input, width, height, outFormat, inoutBloomOptions);

    auto const& bloomUpsamplePass = fg.addPass<BloomPassData>("Bloom Upsample",
            [&](FrameGraph::Builder& builder, auto& data) {
                builder.reserveRenderTargets(inoutBloomOptions.levels);
                data.out = builder.sample(input);
                for (size_t i = 0; i < inoutBloomOptions.levels; i++) {
                    auto out = builder.createSubresource(data.out, "Bloom Out Texture mip",
                            { .level = uint8_t(i) });
                    builder.declareRenderPass(out, &data.outRT[i]);
                }
            },
            [=, this](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);
                auto hwOut = resources.getTexture(data.out);
                auto const& outDesc = resources.getDescriptor(data.out);

                auto const& material = getPostProcessMaterial("bloomUpsample");
                FMaterial const* const ma = material.getMaterial(mEngine);

                auto pipeline = getPipelineState(getMaterialInstance(driver, ma));
                pipeline.rasterState.blendFunctionSrcRGB = BlendFunction::ONE;
                pipeline.rasterState.blendFunctionDstRGB = BlendFunction::ONE;

                for (size_t j = inoutBloomOptions.levels, i = j - 1; i >= 1; i--, j++) {
                    // Note that we wouldn't want to use the same instance for each pass since that
                    // would imply using the same UBOs, which implies synchronization across the
                    // passes.
                    FMaterialInstance* mi = getMaterialInstance(driver, ma);
                    auto hwDstRT = resources.getRenderPassInfo(data.outRT[i - 1]);
                    hwDstRT.params.flags.discardStart = TargetBufferFlags::NONE; // b/c we'll blend
                    hwDstRT.params.flags.discardEnd = TargetBufferFlags::NONE;
                    auto w = FTexture::valueForLevel(i - 1, outDesc.width);
                    auto h = FTexture::valueForLevel(i - 1, outDesc.height);
                    auto hwOutView = driver.createTextureView(hwOut, i, 1);
                    mi->setParameter("resolution", float4{ w, h, 1.0f / w, 1.0f / h });
                    mi->setParameter("source", hwOutView, SamplerParams{
                            .filterMag = SamplerMagFilter::LINEAR,
                            .filterMin = SamplerMinFilter::LINEAR_MIPMAP_NEAREST});
                    mi->commit(driver, getUboManager());
                    mi->use(driver);
                    renderFullScreenQuad(hwDstRT, pipeline, driver);
                    DescriptorSet::unbind(driver, DescriptorSetBindingPoints::PER_MATERIAL);
                    driver.destroyTexture(hwOutView);
                }
                unbindAllDescriptorSets(driver);
            });

    return { bloomUpsamplePass->out, flare };
}

UTILS_NOINLINE
FrameGraphId<FrameGraphTexture> PostProcessManager::flarePass(FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> const input,
        uint32_t const width, uint32_t const height,
        TextureFormat const outFormat,
        BloomOptions const& bloomOptions) noexcept {

    struct FlarePassData {
        FrameGraphId<FrameGraphTexture> in;
        FrameGraphId<FrameGraphTexture> out;
    };
    auto const& flarePass = fg.addPass<FlarePassData>("Flare",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.in = builder.sample(input);
                data.out = builder.createTexture("Flare Texture", {
                        .width  = std::max(1u, width  / 2),
                        .height = std::max(1u, height / 2),
                        .format = outFormat
                });
                data.out = builder.declareRenderPass(data.out);
            },
            [=, this](FrameGraphResources const& resources,
                    auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);
                auto in = resources.getTexture(data.in);
                auto const out = resources.getRenderPassInfo(0);
                const float aspectRatio = float(width) / float(height);

                auto const& material = getPostProcessMaterial("flare");
                FMaterialInstance* const mi =
                        getMaterialInstance(mEngine, driver, material);

                mi->setParameter("color", in, SamplerParams{
                        .filterMag = SamplerMagFilter::LINEAR,
                        .filterMin = SamplerMinFilter::LINEAR_MIPMAP_NEAREST
                });

                mi->setParameter("level", 0.0f);    // adjust with resolution
                mi->setParameter("aspectRatio", float2{ aspectRatio, 1.0f / aspectRatio });
                mi->setParameter("threshold",
                        float2{ bloomOptions.ghostThreshold, bloomOptions.haloThreshold });
                mi->setParameter("chromaticAberration", bloomOptions.chromaticAberration);
                mi->setParameter("ghostCount", float(bloomOptions.ghostCount));
                mi->setParameter("ghostSpacing", bloomOptions.ghostSpacing);
                mi->setParameter("haloRadius", bloomOptions.haloRadius);
                mi->setParameter("haloThickness", bloomOptions.haloThickness);

                commitAndRenderFullScreenQuad(driver, out, mi);
                unbindAllDescriptorSets(driver);
            });

    return flarePass->out;
}

UTILS_NOINLINE
static float4 getVignetteParameters(VignetteOptions const& options,
        uint32_t const width, uint32_t const height) noexcept {
    if (options.enabled) {
        // Vignette params
        // From 0.0 to 0.5 the vignette is a rounded rect that turns into an oval
        // From 0.5 to 1.0 the vignette turns from oval to circle
        float const oval = min(options.roundness, 0.5f) * 2.0f;
        float const circle = (max(options.roundness, 0.5f) - 0.5f) * 2.0f;
        float const roundness = (1.0f - oval) * 6.0f + oval;

        // Mid point varies during the oval/rounded section of roundness
        // We also modify it to emphasize feathering
        float const midPoint = (1.0f - options.midPoint) * mix(2.2f, 3.0f, oval)
                         * (1.0f - 0.1f * options.feather);

        // Radius of the rounded corners as a param to pow()
        float const radius = roundness *
                mix(1.0f + 4.0f * (1.0f - options.feather), 1.0f, std::sqrt(oval));

        // Factor to transform oval into circle
        float const aspect = mix(1.0f, float(width) / float(height), circle);

        return float4{ midPoint, radius, aspect, options.feather };
    }

    // Set half-max to show disabled
    return float4{ std::numeric_limits<half>::max() };
}

void PostProcessManager::colorGradingPrepareSubpass(DriverApi& driver,
        FColorGrading const* colorGrading,
        ColorGradingConfig const& colorGradingConfig,
        VignetteOptions const& vignetteOptions,
        uint32_t const width, uint32_t const height) noexcept {
    auto& material = getPostProcessMaterial("colorGradingAsSubpass");
    FMaterialInstance const* const mi =
            configureColorGradingMaterial(driver, material, colorGrading, colorGradingConfig,
                    vignetteOptions, width, height);
    mi->commit(driver, getUboManager());
}

void PostProcessManager::colorGradingSubpass(DriverApi& driver,
        ColorGradingConfig const& colorGradingConfig) noexcept {

    bindPostProcessDescriptorSet(driver);
    bindPerRenderableDescriptorSet(driver);

    PostProcessVariant const variant = colorGradingConfig.translucent ?
            PostProcessVariant::TRANSLUCENT : PostProcessVariant::OPAQUE;

    auto const& material = getPostProcessMaterial("colorGradingAsSubpass");
    FMaterial const* const ma = material.getMaterial(mEngine);
    // the UBO has been set and committed in colorGradingPrepareSubpass()
    FMaterialInstance const* mi =
            getMaterialInstanceWithTag(driver, ma, colorGradingConfig.translucent, variant);
    mi->use(driver);
    auto const pipeline = getPipelineState(mi, variant);
    driver.nextSubpass();
    driver.scissor(mi->getScissor());
    driver.draw(pipeline, mFullScreenQuadRph, 0, 3, 1);
}

void PostProcessManager::customResolvePrepareSubpass(DriverApi& driver, CustomResolveOp const op) noexcept {
    auto const& material = getPostProcessMaterial("customResolveAsSubpass");
    auto const ma = material.getMaterial(mEngine);
    auto* const mi = getMaterialInstanceWithTag(driver, ma, 0, 0);
    mi->setParameter("direction", op == CustomResolveOp::COMPRESS ? 1.0f : -1.0f),
    mi->commit(driver, getUboManager());
}

void PostProcessManager::customResolveSubpass(DriverApi& driver) noexcept {
    bindPostProcessDescriptorSet(driver);
    bindPerRenderableDescriptorSet(driver);

    auto const& material = getPostProcessMaterial("customResolveAsSubpass");
    FMaterial const* const ma = material.getMaterial(mEngine);
    // the UBO has been set and committed in customResolvePrepareSubpass()
    FMaterialInstance const* mi = getMaterialInstanceWithTag(driver, ma, 0, 0);
    mi->use(driver);

    auto const pipeline = getPipelineState(mi);
    driver.nextSubpass();
    driver.scissor(mi->getScissor());
    driver.draw(pipeline, mFullScreenQuadRph, 0, 3, 1);
}

FrameGraphId<FrameGraphTexture> PostProcessManager::customResolveUncompressPass(FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> const inout) noexcept {
    struct UncompressData {
        FrameGraphId<FrameGraphTexture> inout;
    };
    auto const& detonemapPass = fg.addPass<UncompressData>("Uncompress Pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.inout = builder.read(inout, FrameGraphTexture::Usage::SUBPASS_INPUT);
                data.inout = builder.write(data.inout, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                builder.declareRenderPass("Uncompress target", {
                        .attachments = { .color = { data.inout }}
                });
            },
            [=, this](FrameGraphResources const& resources, auto const&, DriverApi& driver) {
                customResolvePrepareSubpass(driver, CustomResolveOp::UNCOMPRESS);
                auto out = resources.getRenderPassInfo();
                out.params.subpassMask = 1;
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);
                driver.beginRenderPass(out.target, out.params);
                customResolveSubpass(driver);
                driver.endRenderPass();
            });
    return detonemapPass->inout;
}


void PostProcessManager::clearAncillaryBuffersPrepare(DriverApi& driver,
        Variant::type_t variant) noexcept {
    auto const& material = getPostProcessMaterial("clearDepth");
    auto const ma = material.getMaterial(mEngine);
    auto const mi = getMaterialInstanceWithTag(driver, ma, 0, variant);
    mi->commit(driver, getUboManager());
}

void PostProcessManager::clearAncillaryBuffers(DriverApi& driver,
        TargetBufferFlags attachments, Variant::type_t variant) const noexcept {
    // in the future we might allow STENCIL as well
    attachments &= TargetBufferFlags::DEPTH;
    if (none(attachments & TargetBufferFlags::DEPTH)) {
        return;
    }

    bindPerRenderableDescriptorSet(driver);

    auto const& material = getPostProcessMaterial("clearDepth");
    FMaterial const* const ma = material.getMaterial(mEngine);

    // the UBO has been set and committed in clearAncillaryBuffersPrepare()
    FMaterialInstance const* const mi = getMaterialInstanceWithTag(driver, ma, 0, variant);
    mi->use(driver);

    auto pipeline = getPipelineState(mi, variant);
    pipeline.rasterState.depthFunc = RasterState::DepthFunc::A;

    driver.scissor(mi->getScissor());
    driver.draw(pipeline, mFullScreenQuadRph, 0, 3, 1);
}

FrameGraphId<FrameGraphTexture> PostProcessManager::colorGrading(FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> const input, filament::Viewport const& vp,
        FrameGraphId<FrameGraphTexture> const bloom,
        FrameGraphId<FrameGraphTexture> const flare,
        FColorGrading const* colorGrading,
        ColorGradingConfig const& colorGradingConfig,
        BloomOptions const& bloomOptions,
        VignetteOptions const& vignetteOptions) noexcept
{
    FrameGraphId<FrameGraphTexture> bloomDirt;
    FrameGraphId<FrameGraphTexture> starburst;

    float bloomStrength = 0.0f;
    if (bloomOptions.enabled) {
        bloomStrength = clamp(bloomOptions.strength, 0.0f, 1.0f);
        if (bloomOptions.dirt) {
            FTexture const* fdirt = downcast(bloomOptions.dirt);
            FrameGraphTexture const frameGraphTexture{ .handle = fdirt->getHwHandleForSampling() };
            bloomDirt = fg.import("dirt", {
                    .width = (uint32_t)fdirt->getWidth(0u),
                    .height = (uint32_t)fdirt->getHeight(0u),
                    .format = fdirt->getFormat()
            }, FrameGraphTexture::Usage::SAMPLEABLE, frameGraphTexture);
        }

        if (bloomOptions.lensFlare && bloomOptions.starburst) {
            starburst = fg.import("starburst", {
                    .width = 256, .height = 1, .format = TextureFormat::R8
            }, FrameGraphTexture::Usage::SAMPLEABLE,
                    FrameGraphTexture{ .handle = mStarburstTexture });
        }
    }

    struct PostProcessColorGrading {
        FrameGraphId<FrameGraphTexture> input;
        FrameGraphId<FrameGraphTexture> output;
        FrameGraphId<FrameGraphTexture> bloom;
        FrameGraphId<FrameGraphTexture> flare;
        FrameGraphId<FrameGraphTexture> dirt;
        FrameGraphId<FrameGraphTexture> starburst;
    };

    auto const& ppColorGrading = fg.addPass<PostProcessColorGrading>("colorGrading",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.input = builder.sample(input);
                data.output = builder.createTexture("colorGrading output", {
                        .width = vp.width,
                        .height = vp.height,
                        .format = colorGradingConfig.ldrFormat
                });
                data.output = builder.declareRenderPass(data.output);

                if (bloom) {
                    data.bloom = builder.sample(bloom);
                }
                if (bloomDirt) {
                    data.dirt = builder.sample(bloomDirt);
                }
                if (bloomOptions.lensFlare && flare) {
                    data.flare = builder.sample(flare);
                    if (starburst) {
                        data.starburst = builder.sample(starburst);
                    }
                }
            },
            [=, this](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);
                auto colorTexture = resources.getTexture(data.input);

                auto bloomTexture =
                        data.bloom ? resources.getTexture(data.bloom) : getZeroTexture();

                auto flareTexture =
                        data.flare ? resources.getTexture(data.flare) : getZeroTexture();

                auto dirtTexture =
                        data.dirt ? resources.getTexture(data.dirt) : getOneTexture();

                auto starburstTexture =
                        data.starburst ? resources.getTexture(data.starburst) : getOneTexture();

                auto const& out = resources.getRenderPassInfo();

                auto const& input = resources.getDescriptor(data.input);
                auto const& output = resources.getDescriptor(data.output);

                auto& material = getPostProcessMaterial("colorGrading");
                FMaterialInstance* const mi =
                        configureColorGradingMaterial(driver, material, colorGrading, colorGradingConfig,
                                vignetteOptions, output.width, output.height);

                mi->setParameter("colorBuffer", colorTexture, { /* shader uses texelFetch */ });
                mi->setParameter("bloomBuffer", bloomTexture, SamplerParams{
                        .filterMag = SamplerMagFilter::LINEAR,
                        .filterMin = SamplerMinFilter::LINEAR /* always read base level in shader */
                });
                mi->setParameter("flareBuffer", flareTexture, SamplerParams{
                        .filterMag = SamplerMagFilter::LINEAR,
                        .filterMin = SamplerMinFilter::LINEAR
                });
                mi->setParameter("dirtBuffer", dirtTexture, SamplerParams{
                        .filterMag = SamplerMagFilter::LINEAR,
                        .filterMin = SamplerMinFilter::LINEAR
                });
                mi->setParameter("starburstBuffer", starburstTexture, SamplerParams{
                        .filterMag = SamplerMagFilter::LINEAR,
                        .filterMin = SamplerMinFilter::LINEAR,
                        .wrapS = SamplerWrapMode::REPEAT,
                        .wrapT = SamplerWrapMode::REPEAT
                });

                // Bloom params
                float4 bloomParameters{
                    bloomStrength / float(bloomOptions.levels),
                    1.0f,
                    (bloomOptions.enabled && bloomOptions.dirt) ? bloomOptions.dirtStrength : 0.0f,
                    bloomOptions.lensFlare ? bloomStrength : 0.0f
                };
                if (bloomOptions.blendMode == BloomOptions::BlendMode::INTERPOLATE) {
                    bloomParameters.y = 1.0f - bloomParameters.x;
                }

                mi->setParameter("bloom", bloomParameters);
                mi->setParameter("viewport", float4{
                        float(vp.left)   / input.width,
                        float(vp.bottom) / input.height,
                        float(vp.width)  / input.width,
                        float(vp.height) / input.height
                });

                commitAndRenderFullScreenQuad(driver, out, mi,
                        colorGradingConfig.translucent
                        ? PostProcessVariant::TRANSLUCENT : PostProcessVariant::OPAQUE);

                unbindAllDescriptorSets(driver);
            }
    );

    return ppColorGrading->output;
}

float2 PostProcessManager::prepareMetalFxJitter(filament::Viewport const& viewport,
        uint32_t const frameIndex, CameraInfo& cameraInfo) noexcept {
    constexpr uint32_t phaseCount = 16;
    const uint32_t phase = frameIndex % phaseCount;
    const float2 jitter = float2{ halton(phase, 2), halton(phase, 3) } - 0.5f;
    const float2 clipJitter = float2{ jitter.x, -jitter.y } *
            (2.0f / float2{ viewport.width, viewport.height });

    // Device-domain materials also need the clip transform because they skip projection.
    cameraInfo.projection[2].xy -= clipJitter;
    cameraInfo.clipTransform.zw -= clipJitter;
    return jitter;
}

FMaterialInstance* PostProcessManager::configureColorGradingMaterial(backend::DriverApi& driver,
        PostProcessMaterial const& material, FColorGrading const* colorGrading,
        ColorGradingConfig const& colorGradingConfig, VignetteOptions const& vignetteOptions,
        uint32_t const width, uint32_t const height) noexcept {
    FMaterial* ma = material.getMaterial(mEngine);
    ma->getPrograms().setConstants({
        { "isOneDimensional", colorGrading->isOneDimensional() },
        { "isLDR", colorGrading->isLDR() },
    });

    PostProcessVariant const variant = colorGradingConfig.translucent
                                               ? PostProcessVariant::TRANSLUCENT
                                               : PostProcessVariant::OPAQUE;
    ma = material.getMaterial(mEngine);
    FMaterialInstance* mi =
            getMaterialInstanceWithTag(driver, ma, colorGradingConfig.translucent, variant);

    const SamplerParams params = SamplerParams{
            .filterMag = SamplerMagFilter::LINEAR,
            .filterMin = SamplerMinFilter::LINEAR,
            .wrapS = SamplerWrapMode::CLAMP_TO_EDGE,
            .wrapT = SamplerWrapMode::CLAMP_TO_EDGE,
            .wrapR = SamplerWrapMode::CLAMP_TO_EDGE,
            .anisotropyLog2 = 0
    };

    mi->setParameter("lut", colorGrading->getHwHandle(), params);

    const float lutDimension = float(colorGrading->getDimension());
    mi->setParameter("lutSize", float2{
        0.5f / lutDimension, (lutDimension - 1.0f) / lutDimension,
    });

    const float temporalNoise = mUniformDistribution(mEngine.getRandomEngine());

    float4 const vignetteParameters = getVignetteParameters(vignetteOptions, width, height);
    mi->setParameter("vignette", vignetteParameters);
    mi->setParameter("vignetteColor", vignetteOptions.color);
    mi->setParameter("dithering", colorGradingConfig.dithering);
    mi->setParameter("outputLuminance", 0);
    mi->setParameter("temporalNoise", temporalNoise);

    return mi;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::metal4Temporal(
        FrameGraph& fg, FrameGraphId<FrameGraphTexture> input,
        FrameGraphId<FrameGraphTexture> depth, FrameGraphId<FrameGraphTexture> motion,
        filament::Viewport const& vp, CameraInfo const& cameraInfo,
        float2 const jitter, FrameHistory const& frameHistory) noexcept {
    struct MetalFxData {
        FrameGraphId<FrameGraphTexture> color;
        FrameGraphId<FrameGraphTexture> depth;
        FrameGraphId<FrameGraphTexture> motion;
        FrameGraphId<FrameGraphTexture> output;
    };
    auto const historyId = reinterpret_cast<uintptr_t>(&frameHistory);
    bool const resetHistory = frameHistory.getPrevious().metalFx.mode !=
            frameHistory.getCurrent().metalFx.mode;
    auto const& inputDesc = fg.getDescriptor(input);
    auto const& pass = fg.addPass<MetalFxData>("MetalFX Temporal",
            [&](FrameGraph::Builder& builder, MetalFxData& data) {
                data.color = builder.sample(input);
                data.depth = builder.sample(depth);
                data.motion = builder.sample(motion);
                data.output = builder.createTexture("MetalFX Temporal Output", {
                        .width = vp.width,
                        .height = vp.height,
                        .samples = 1,
                        .format = inputDesc.format
                });
                data.output = builder.write(data.output,
                        TextureUsage::SAMPLEABLE | TextureUsage::BLIT_DST);
            },
            [=, &cameraInfo](FrameGraphResources const& resources,
                    MetalFxData const& data, DriverApi& driver) {
                Metal4TemporalConfig config;
                config.color = resources.getTexture(data.color);
                config.depth = resources.getTexture(data.depth);
                config.motion = resources.getTexture(data.motion);
                config.output = resources.getTexture(data.output);
                config.inputWidth = resources.getDescriptor(data.color).width;
                config.inputHeight = resources.getDescriptor(data.color).height;
                config.outputWidth = resources.getDescriptor(data.output).width;
                config.outputHeight = resources.getDescriptor(data.output).height;
                config.worldToView = mat4f{ cameraInfo.getUserViewMatrix() };
                config.viewToClip = cameraInfo.projection;
                config.jitterOffsetX = jitter.x;
                config.jitterOffsetY = jitter.y;
                config.motionVectorScaleX = -float(config.inputWidth);
                config.motionVectorScaleY = -float(config.inputHeight);
                config.depthReversed = true;
                config.historyId = historyId;
                config.shouldResetHistory = resetHistory;
                driver.metal4Temporal(std::move(config));
            });
    return pass->output;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::metal4TemporalDenoised(
        FrameGraph& fg, RenderPassBuilder const& materialPassBuilder,
        uint8_t const renderFlags, bool const stereo,
        FrameGraphId<FrameGraphTexture> input,
        FrameGraphId<FrameGraphTexture> depth, FrameGraphId<FrameGraphTexture> motion,
        filament::Viewport const& xvp, filament::Viewport const& vp,
        CameraInfo const& cameraInfo, float2 const jitter,
        FrameHistory const& frameHistory) noexcept {
    auto const historyId = reinterpret_cast<uintptr_t>(&frameHistory);
    bool const resetHistory = frameHistory.getPrevious().metalFx.mode !=
            frameHistory.getCurrent().metalFx.mode;
    auto const& inputDesc = fg.getDescriptor(input);

    struct ClearData {
        FrameGraphId<FrameGraphTexture> texture;
    };
    auto addClearPass = [&fg](utils::StaticString passName, utils::StaticString textureName,
            FrameGraphTexture::Descriptor const descriptor, ClearColorValue const clearColor) {
        auto const& pass = fg.addPass<ClearData>(passName.c_str(),
                [=](FrameGraph::Builder& builder, ClearData& data) {
                    data.texture = builder.createTexture(textureName, descriptor);
                    data.texture = builder.write(data.texture, TextureUsage::COLOR_ATTACHMENT);
                    builder.declareRenderPass(passName, {
                            .attachments = { .color = { data.texture } },
                            .clearColor = clearColor,
                            .clearFlags = TargetBufferFlags::COLOR0
                    });
                },
                [](FrameGraphResources const& resources, ClearData const&, DriverApi& driver) {
                    auto const renderPass = resources.getRenderPassInfo();
                    driver.beginRenderPass(renderPass.target, renderPass.params);
                    driver.endRenderPass();
                });
        return pass->texture;
    };

    auto const normalClear = addClearPass("MetalFX Normal Clear", "MetalFX Normal", {
            .width = inputDesc.width, .height = inputDesc.height, .format = TextureFormat::RGBA16F
    }, { 0.5f, 0.5f, 1.0f, 1.0f });
    auto const diffuseClear = addClearPass("MetalFX Diffuse Albedo Clear",
            "MetalFX Diffuse Albedo", {
                    .width = inputDesc.width, .height = inputDesc.height,
                    .format = TextureFormat::RGBA16F
            }, { 1.0f, 1.0f, 1.0f, 1.0f });
    auto const specularClear = addClearPass("MetalFX Specular Albedo Clear",
            "MetalFX Specular Albedo", {
                    .width = inputDesc.width, .height = inputDesc.height,
                    .format = TextureFormat::RGBA16F
            }, { 0.04f, 0.04f, 0.04f, 1.0f });
    auto const roughnessClear = addClearPass("MetalFX Roughness Clear", "MetalFX Roughness", {
            .width = inputDesc.width, .height = inputDesc.height, .format = TextureFormat::R16F
    }, { 1.0f, 1.0f, 1.0f, 1.0f });
    auto const reactiveClear = addClearPass("MetalFX Reactive Mask Clear",
            "MetalFX Reactive Mask", {
                    .width = inputDesc.width, .height = inputDesc.height,
                    .format = TextureFormat::R16F
            }, { 0.0f, 0.0f, 0.0f, 0.0f });
    auto const overlayClear = addClearPass("MetalFX Transparency Overlay Clear",
            "MetalFX Transparency Overlay", {
                    .width = inputDesc.width, .height = inputDesc.height,
                    .format = TextureFormat::RGBA16F
            }, { 0.0f, 0.0f, 0.0f, 0.0f });

    struct DepthClearData {
        FrameGraphId<FrameGraphTexture> depth;
    };
    auto const& depthClearPass = fg.addPass<DepthClearData>("MetalFX Semantic Depth Clear",
            [&](FrameGraph::Builder& builder, DepthClearData& data) {
                data.depth = builder.createTexture("MetalFX Semantic Depth", {
                        .width = inputDesc.width, .height = inputDesc.height,
                        .format = TextureFormat::DEPTH32F
                });
                data.depth = builder.write(data.depth, TextureUsage::DEPTH_ATTACHMENT);
                builder.declareRenderPass("MetalFX Semantic Depth Target", {
                        .attachments = { .depth = data.depth },
                        .clearFlags = TargetBufferFlags::DEPTH
                });
            },
            [](FrameGraphResources const& resources, DepthClearData const&, DriverApi& driver) {
                auto const renderPass = resources.getRenderPassInfo();
                driver.beginRenderPass(renderPass.target, renderPass.params);
                driver.endRenderPass();
            });

    struct SemanticData {
        FrameGraphId<FrameGraphTexture> normal;
        FrameGraphId<FrameGraphTexture> diffuseAlbedo;
        FrameGraphId<FrameGraphTexture> specularAlbedo;
        FrameGraphId<FrameGraphTexture> roughness;
        FrameGraphId<FrameGraphTexture> reactiveMask;
        FrameGraphId<FrameGraphTexture> transparencyOverlay;
        FrameGraphId<FrameGraphTexture> depth;
    };
    auto const& semanticPass = fg.addPass<SemanticData>("MetalFX Material Semantic G-buffer",
            [&](FrameGraph::Builder& builder, SemanticData& data) {
                data.normal = builder.write(builder.read(normalClear, TextureUsage::COLOR_ATTACHMENT),
                        TextureUsage::COLOR_ATTACHMENT);
                data.diffuseAlbedo = builder.write(
                        builder.read(diffuseClear, TextureUsage::COLOR_ATTACHMENT),
                        TextureUsage::COLOR_ATTACHMENT);
                data.specularAlbedo = builder.write(
                        builder.read(specularClear, TextureUsage::COLOR_ATTACHMENT),
                        TextureUsage::COLOR_ATTACHMENT);
                data.roughness = builder.write(
                        builder.read(roughnessClear, TextureUsage::COLOR_ATTACHMENT),
                        TextureUsage::COLOR_ATTACHMENT);
                data.reactiveMask = builder.write(
                        builder.read(reactiveClear, TextureUsage::COLOR_ATTACHMENT),
                        TextureUsage::COLOR_ATTACHMENT);
                data.transparencyOverlay = builder.write(
                        builder.read(overlayClear, TextureUsage::COLOR_ATTACHMENT),
                        TextureUsage::COLOR_ATTACHMENT);
                data.depth = builder.write(
                        builder.read(depthClearPass->depth, TextureUsage::DEPTH_ATTACHMENT),
                        TextureUsage::DEPTH_ATTACHMENT);
                builder.declareRenderPass("MetalFX Material Semantic Target", {
                        .attachments = { .color = { data.normal, data.diffuseAlbedo,
                                data.specularAlbedo, data.roughness, data.reactiveMask,
                                data.transparencyOverlay }, .depth = data.depth }
                });
            },
            [=, this, passBuilder = materialPassBuilder](FrameGraphResources const& resources,
                    SemanticData const&, DriverApi& driver) mutable {
                auto builder = passBuilder;
                builder.renderFlags(renderFlags);
                Variant variant{ Variant::GBUF };
                variant.setStereo(stereo);
                builder.variant(variant).dynamicSpecConstKey({});
                builder.commandTypeFlags(RenderPass::CommandTypeFlags::COLOR |
                        RenderPass::CommandTypeFlags::FILTER_TRANSLUCENT_OBJECTS |
                        RenderPass::CommandTypeFlags::FILTER_UNSUPPORTED_GBUFFER);
                RenderPass pass{ builder.build(mEngine, driver) };
                pass.setScissorViewport(xvp);
                pass.finalize(mEngine, driver);
                auto const out = resources.getRenderPassInfo();
                driver.beginRenderPass(out.target, out.params);
                pass.getExecutor().execute(mEngine, driver);
                driver.endRenderPass();
            });

    struct OverlayData {
        FrameGraphId<FrameGraphTexture> reactiveMask;
        FrameGraphId<FrameGraphTexture> transparencyOverlay;
        FrameGraphId<FrameGraphTexture> depth;
    };
    auto const& overlayPass = fg.addPass<OverlayData>("MetalFX Transparency Overlay",
            [&](FrameGraph::Builder& builder, OverlayData& data) {
                data.reactiveMask = builder.write(
                        builder.read(semanticPass->reactiveMask, TextureUsage::COLOR_ATTACHMENT),
                        TextureUsage::COLOR_ATTACHMENT);
                data.transparencyOverlay = builder.write(builder.read(
                        semanticPass->transparencyOverlay, TextureUsage::COLOR_ATTACHMENT),
                        TextureUsage::COLOR_ATTACHMENT);
                data.depth = builder.read(semanticPass->depth, TextureUsage::DEPTH_ATTACHMENT);
                builder.declareRenderPass("MetalFX Transparency Overlay Target", {
                        .attachments = { .color = { data.reactiveMask, data.transparencyOverlay },
                                .depth = data.depth }
                });
            },
            [=, this, passBuilder = materialPassBuilder](FrameGraphResources const& resources,
                    OverlayData const&, DriverApi& driver) mutable {
                auto builder = passBuilder;
                builder.renderFlags(renderFlags);
                Variant variant{ Variant::GBUF | Variant::S2D };
                variant.setStereo(stereo);
                builder.variant(variant).dynamicSpecConstKey({});
                builder.commandTypeFlags(RenderPass::CommandTypeFlags::COLOR |
                        RenderPass::CommandTypeFlags::FILTER_OPAQUE_OBJECTS |
                        RenderPass::CommandTypeFlags::FILTER_UNSUPPORTED_GBUFFER);
                RenderPass pass{ builder.build(mEngine, driver) };
                pass.setScissorViewport(xvp);
                pass.finalize(mEngine, driver);
                auto const out = resources.getRenderPassInfo();
                driver.beginRenderPass(out.target, out.params);
                pass.getExecutor().execute(mEngine, driver);
                driver.endRenderPass();
            });

    struct MetalFxData {
        FrameGraphId<FrameGraphTexture> color;
        FrameGraphId<FrameGraphTexture> depth;
        FrameGraphId<FrameGraphTexture> motion;
        FrameGraphId<FrameGraphTexture> normal;
        FrameGraphId<FrameGraphTexture> diffuseAlbedo;
        FrameGraphId<FrameGraphTexture> specularAlbedo;
        FrameGraphId<FrameGraphTexture> roughness;
        FrameGraphId<FrameGraphTexture> reactiveMask;
        FrameGraphId<FrameGraphTexture> transparencyOverlay;
        FrameGraphId<FrameGraphTexture> output;
    };

    auto const& pass = fg.addPass<MetalFxData>("MetalFX Temporal Denoised",
            [&](FrameGraph::Builder& builder, MetalFxData& data) {
                data.color = builder.sample(input);
                data.depth = builder.sample(depth);
                data.motion = builder.sample(motion);
                data.normal = builder.sample(semanticPass->normal);
                data.diffuseAlbedo = builder.sample(semanticPass->diffuseAlbedo);
                data.specularAlbedo = builder.sample(semanticPass->specularAlbedo);
                data.roughness = builder.sample(semanticPass->roughness);
                data.reactiveMask = builder.sample(overlayPass->reactiveMask);
                data.transparencyOverlay = builder.sample(overlayPass->transparencyOverlay);
                data.output = builder.createTexture("MetalFX Temporal Denoised Output", {
                        .width = vp.width,
                        .height = vp.height,
                        .samples = 1,
                        .format = inputDesc.format
                });
                // BLIT_DST is mapped to RenderTarget by existing backends. Strict Metal 4 adds
                // ShaderWrite for this usage while the opt-in MetalFX path is enabled.
                data.output = builder.write(data.output,
                        TextureUsage::SAMPLEABLE | TextureUsage::BLIT_DST);
            },
            [=, &cameraInfo](FrameGraphResources const& resources,
                    MetalFxData const& data, DriverApi& driver) {
                Metal4TemporalDenoisedConfig config;
                config.color = resources.getTexture(data.color);
                config.depth = resources.getTexture(data.depth);
                config.motion = resources.getTexture(data.motion);
                config.normal = resources.getTexture(data.normal);
                config.diffuseAlbedo = resources.getTexture(data.diffuseAlbedo);
                config.specularAlbedo = resources.getTexture(data.specularAlbedo);
                config.roughness = resources.getTexture(data.roughness);
                config.reactiveMask = resources.getTexture(data.reactiveMask);
                config.transparencyOverlay = resources.getTexture(data.transparencyOverlay);
                config.output = resources.getTexture(data.output);
                config.inputWidth = resources.getDescriptor(data.color).width;
                config.inputHeight = resources.getDescriptor(data.color).height;
                config.outputWidth = resources.getDescriptor(data.output).width;
                config.outputHeight = resources.getDescriptor(data.output).height;
                config.worldToView = mat4f{ cameraInfo.getUserViewMatrix() };
                config.viewToClip = cameraInfo.projection;
                config.jitterOffsetX = jitter.x;
                config.jitterOffsetY = jitter.y;
                // Filament's object vectors are uvCurr - uvPrev; MetalFX expects a vector pointing
                // to the previous pixel. The Y sign is validated by the dedicated motion tests.
                config.motionVectorScaleX = -float(config.inputWidth);
                config.motionVectorScaleY = -float(config.inputHeight);
                config.depthReversed = true;
                config.historyId = historyId;
                config.shouldResetHistory = resetHistory;
                driver.metal4TemporalDenoised(std::move(config));
            });
    return pass->output;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::blit(FrameGraph& fg, bool const translucent,
        FrameGraphId<FrameGraphTexture> const input,
        filament::Viewport const& vp, FrameGraphTexture::Descriptor const& outDesc,
        SamplerMagFilter filterMag,
        SamplerMinFilter filterMin, FrameGraphId<FrameGraphTexture> const output) noexcept {

    uint32_t const layer = fg.getSubResourceDescriptor(input).layer;
    float const levelOfDetail = fg.getSubResourceDescriptor(input).level;
    bool const isArray = fg.getDescriptor(input).type == SamplerType::SAMPLER_2D_ARRAY;

    struct QuadBlitData {
        FrameGraphId<FrameGraphTexture> input;
        FrameGraphId<FrameGraphTexture> output;
    };

    auto const& ppQuadBlit = fg.addPass<QuadBlitData>("blitting",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.input = builder.sample(input);
                data.output = output ? output : builder.createTexture("blit output", outDesc);
                data.output = builder.write(data.output,
                        FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                builder.declareRenderPass(builder.getName(data.output), {
                        .attachments = { .color = { data.output }},
                        .clearFlags = TargetBufferFlags::DEPTH });
            },
            [=, this](FrameGraphResources const& resources,
                    auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);
                auto color = resources.getTexture(data.input);
                auto const& inputDesc = resources.getDescriptor(data.input);
                auto out = resources.getRenderPassInfo();

                // --------------------------------------------------------------------------------
                // set uniforms

                PostProcessMaterial const& material =
                        getPostProcessMaterial(isArray ? "blitArray" : "blitLow");
                FMaterial const* const ma = material.getMaterial(mEngine);
                auto* mi = getMaterialInstance(driver, ma);
                mi->setParameter("color", color, SamplerParams{
                        .filterMag = filterMag,
                        .filterMin = filterMin
                });
                mi->setParameter("viewport", float4{
                        float(vp.left)   / inputDesc.width,
                        float(vp.bottom) / inputDesc.height,
                        float(vp.width)  / inputDesc.width,
                        float(vp.height) / inputDesc.height
                });
                mi->setParameter("levelOfDetail", levelOfDetail);
                if (isArray) {
                    mi->setParameter("layerIndex", layer);
                }
                mi->commit(driver, getUboManager());
                mi->use(driver);

                auto pipeline = getPipelineState(mi);
                if (translucent) {
                    pipeline.rasterState.blendFunctionSrcRGB = BlendFunction::ONE;
                    pipeline.rasterState.blendFunctionSrcAlpha = BlendFunction::ONE;
                    pipeline.rasterState.blendFunctionDstRGB = BlendFunction::ONE_MINUS_SRC_ALPHA;
                    pipeline.rasterState.blendFunctionDstAlpha = BlendFunction::ONE_MINUS_SRC_ALPHA;
                }
                renderFullScreenQuad(out, pipeline, driver);
                unbindAllDescriptorSets(driver);
            });

    return ppQuadBlit->output;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::blitDepth(FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> const input) noexcept {
    auto const& inputDesc = fg.getDescriptor(input);
    filament::Viewport const vp = {0, 0, inputDesc.width, inputDesc.height};
    bool const hardwareBlitSupported = mDepthStencilBlitSupported;

    struct BlitData {
        FrameGraphId<FrameGraphTexture> input;
        FrameGraphId<FrameGraphTexture> output;
    };

    if (hardwareBlitSupported) {
        auto const& depthPass = fg.addPass<BlitData>(
                "Depth Blit",
                [&](FrameGraph::Builder& builder, auto& data) {
                    data.input = builder.read(input, FrameGraphTexture::Usage::BLIT_SRC);

                    auto desc = builder.getDescriptor(data.input);
                    desc.levels = 1;// only copy the base level

                    // create a new buffer for the copy
                    data.output = builder.createTexture("depth blit output", desc);

                    // output is an attachment
                    data.output = builder.write(data.output, FrameGraphTexture::Usage::BLIT_DST);
                },
                [=](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                    auto const& src = resources.getTexture(data.input);
                    auto const& dst = resources.getTexture(data.output);
                    auto const& srcSubDesc = resources.getSubResourceDescriptor(data.input);
                    auto const& dstSubDesc = resources.getSubResourceDescriptor(data.output);
                    auto const& desc = resources.getDescriptor(data.output);
                    assert_invariant(desc.samples == resources.getDescriptor(data.input).samples);
                    // here we can guarantee that src and dst format and size match, by
                    // construction.
                    driver.blit(
                            dst, dstSubDesc.level, dstSubDesc.layer, { 0, 0 },
                            src, srcSubDesc.level, srcSubDesc.layer, { 0, 0 },
                            { desc.width, desc.height });
                });
        return depthPass->output;
    }
    // Otherwise, we would do a shader-based blit.

    auto const& ppQuadBlit = fg.addPass<BlitData>(
            "Depth Blit (Shader)",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.input = builder.sample(input);
                // Note that this is a same size/format blit.
                auto const& outputDesc = inputDesc;
                data.output = builder.createTexture("depth blit output", outputDesc);
                data.output =
                        builder.write(data.output, FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
                builder.declareRenderPass(builder.getName(data.output),
                        {.attachments = {.depth = {data.output}}});
            },
            [=, this](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                getStructureDescriptorSet().bind(driver);
                bindPerRenderableDescriptorSet(driver);
                auto depth = resources.getTexture(data.input);
                auto const& inputDesc = resources.getDescriptor(data.input);
                auto const out = resources.getRenderPassInfo();

                // --------------------------------------------------------------------------------
                // set uniforms
                PostProcessMaterial const& material = getPostProcessMaterial("blitDepth");
                FMaterialInstance* const mi =
                        getMaterialInstance(mEngine, driver, material);
                mi->setParameter("depth", depth, SamplerParams {
                            .filterMag = SamplerMagFilter::NEAREST,
                            .filterMin = SamplerMinFilter::NEAREST,
                        });
                mi->setParameter("viewport",
                        float4{float(vp.left) / inputDesc.width,
                            float(vp.bottom) / inputDesc.height, float(vp.width) / inputDesc.width,
                            float(vp.height) / inputDesc.height});
                commitAndRenderFullScreenQuad(driver, out, mi);
                unbindAllDescriptorSets(driver);
            });

    return ppQuadBlit->output;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::resolve(FrameGraph& fg,
        utils::StaticString outputBufferName, FrameGraphId<FrameGraphTexture> const input,
        FrameGraphTexture::Descriptor outDesc, utils::CString customPassName) noexcept {

    // Don't do anything if we're not a MSAA buffer
    auto const& inDesc = fg.getDescriptor(input);
    if (inDesc.samples <= 1) {
        return input;
    }

    // The Metal / Vulkan backends currently don't support depth/stencil resolve.
    // TODO: Stencil resolve is actually *not* supported. Trying to resolve a stencil texture will
    //     trigger an assert on debug builds. We need to investigate how this can be accomplished
    //     through shaders or some other manipulation.
    if ((isDepthFormat(inDesc.format) || isStencilFormat(inDesc.format)) &&
            (!mDepthStencilResolveSupported)) {
        return resolveDepthWithShader(fg, outputBufferName, input, outDesc,
                std::move(customPassName));
    }

    outDesc.width = inDesc.width;
    outDesc.height = inDesc.height;
    outDesc.format = inDesc.format;
    outDesc.samples = 0;

    struct ResolveData {
        FrameGraphId<FrameGraphTexture> input;
        FrameGraphId<FrameGraphTexture> output;
    };

    auto const& ppResolve = fg.addPass<ResolveData>(
            customPassName.empty() ? "resolve" : customPassName.c_str(),
            [&](FrameGraph::Builder& builder, auto& data) {
                data.input = builder.read(input, FrameGraphTexture::Usage::BLIT_SRC);
                data.output = builder.createTexture(outputBufferName, outDesc);
                data.output = builder.write(data.output, FrameGraphTexture::Usage::BLIT_DST);
            },
            [](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                auto const& src = resources.getTexture(data.input);
                auto const& dst = resources.getTexture(data.output);
                auto const& srcSubDesc = resources.getSubResourceDescriptor(data.input);
                auto const& dstSubDesc = resources.getSubResourceDescriptor(data.output);
                UTILS_UNUSED_IN_RELEASE auto const& srcDesc = resources.getDescriptor(data.input);
                UTILS_UNUSED_IN_RELEASE auto const& dstDesc = resources.getDescriptor(data.output);
                assert_invariant(src);
                assert_invariant(dst);
                assert_invariant(srcDesc.format == dstDesc.format);
                assert_invariant(srcDesc.width == dstDesc.width && srcDesc.height == dstDesc.height);
                assert_invariant(srcDesc.samples > 1 && dstDesc.samples <= 1);
                driver.resolve(
                        dst, dstSubDesc.level, dstSubDesc.layer,
                        src, srcSubDesc.level, srcSubDesc.layer);
            });

    return ppResolve->output;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::resolveDepthWithShader(FrameGraph& fg,
        utils::StaticString outputBufferName, FrameGraphId<FrameGraphTexture> const input,
        FrameGraphTexture::Descriptor outDesc, utils::CString customPassName) noexcept {

    // Don't do anything if we're not a MSAA buffer
    auto const& inDesc = fg.getDescriptor(input);
    if (inDesc.samples <= 1) {
        return input;
    }

    UTILS_UNUSED_IN_RELEASE auto const& inSubDesc = fg.getSubResourceDescriptor(input);
    assert_invariant(isDepthFormat(inDesc.format));
    assert_invariant(inSubDesc.layer == 0);
    assert_invariant(inSubDesc.level == 0);

    outDesc.width = inDesc.width;
    outDesc.height = inDesc.height;
    outDesc.format = inDesc.format;
    outDesc.samples = 0;

    struct ResolveData {
        FrameGraphId<FrameGraphTexture> input;
        FrameGraphId<FrameGraphTexture> output;
    };

    auto const& ppResolve = fg.addPass<ResolveData>(
            customPassName.empty() ? "resolveDepthWithShader" : customPassName.c_str(),
            [&](FrameGraph::Builder& builder, auto& data) {
                data.input = builder.sample(input);
                data.output = builder.createTexture(outputBufferName, outDesc);
                data.output = builder.write(data.output, FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
                builder.declareRenderPass(builder.getName(data.output), {
                        .attachments = { .depth = { data.output }},
                        .clearFlags = TargetBufferFlags::DEPTH });
            },
            [=, this](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                // we currently don't support stencil resolve
                assert_invariant(!isStencilFormat(inDesc.format));

                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);
                auto const& input = resources.getTexture(data.input);
                auto const& material = getPostProcessMaterial("resolveDepth");
                FMaterialInstance* const mi =
                        getMaterialInstance(mEngine, driver, material);
                mi->setParameter("depth", input, SamplerParams{}); // NEAREST
                commitAndRenderFullScreenQuad(driver, resources.getRenderPassInfo(), mi);
                unbindAllDescriptorSets(driver);
            });

    return ppResolve->output;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::debugShadowCascades(FrameGraph& fg,
        ShadowMapManager const& smm,
        FrameGraphId<FrameGraphTexture> const input,
        FrameGraphId<FrameGraphTexture> const depth) noexcept {

    // new pass for showing the cascades
    struct DebugShadowCascadesData {
        FrameGraphId<FrameGraphTexture> color;
        FrameGraphId<FrameGraphTexture> depth;
        FrameGraphId<FrameGraphTexture> output;
    };
    auto const& debugShadowCascadePass = fg.addPass<DebugShadowCascadesData>("ShadowCascades",
            [&](FrameGraph::Builder& builder, auto& data) {
                auto const desc = builder.getDescriptor(input);
                data.color = builder.sample(input);
                data.depth = builder.sample(depth);
                data.output = builder.createTexture("Shadow Cascade Debug", desc);
                builder.declareRenderPass(data.output);
            },
            [=, &smm, this](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);
                auto color = resources.getTexture(data.color);
                auto depth = resources.getTexture(data.depth);
                auto const out = resources.getRenderPassInfo();

                auto const& smu = smm.getShadowMappingUniforms();
                mat4f lightFromWorldMatrix[4] = {};
                float4 scissorNormalized[4] = {};
                for (size_t i = 0, c = std::max(4u, (smu.cascades & 0xF)) ; i < c; i++) {
                    auto const& csp = smm.getCascadeShaderParameters(i);
                    lightFromWorldMatrix[i] = csp.lightSpace;
                    scissorNormalized[i] = csp.scissorNormalized;
                }

                auto const& material = getPostProcessMaterial("debugShadowCascades");
                FMaterialInstance* const mi = getMaterialInstance(mEngine, driver, material);
                mi->setParameter("color",  color, SamplerParams{});  // nearest
                mi->setParameter("depth",  depth, SamplerParams{});  // nearest
                mi->setParameter("cascadeSplits",  smu.cascadeSplits);
                mi->setParameter("cascadeCount",  smu.cascades & 0xF);
                mi->setParameter("shadowAtlasResolution",  smu.atlasResolution);
                mi->setParameter("lightFromWorldMatrix",  lightFromWorldMatrix, 4);
                mi->setParameter("scissorNormalized",  scissorNormalized, 4);
                commitAndRenderFullScreenQuad(driver, out, mi);
                unbindAllDescriptorSets(driver);
            });

    return debugShadowCascadePass->output;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::debugCombineArrayTexture(FrameGraph& fg,
    bool const translucent, FrameGraphId<FrameGraphTexture> const input,
    filament::Viewport const& vp, FrameGraphTexture::Descriptor const& outDesc,
    SamplerMagFilter filterMag,
    SamplerMinFilter filterMin) noexcept {

    auto& inputTextureDesc = fg.getDescriptor(input);
    assert_invariant(inputTextureDesc.depth > 1);
    assert_invariant(inputTextureDesc.type == SamplerType::SAMPLER_2D_ARRAY);

    // TODO: add support for sub-resources
    assert_invariant(fg.getSubResourceDescriptor(input).layer == 0);
    assert_invariant(fg.getSubResourceDescriptor(input).level == 0);

    struct QuadBlitData {
        FrameGraphId<FrameGraphTexture> input;
        FrameGraphId<FrameGraphTexture> output;
    };

    auto const& ppQuadBlit = fg.addPass<QuadBlitData>("combining array tex",
        [&](FrameGraph::Builder& builder, auto& data) {
            data.input = builder.sample(input);
            data.output = builder.createTexture("upscaled output", outDesc);
            data.output = builder.write(data.output,
                FrameGraphTexture::Usage::COLOR_ATTACHMENT);
            builder.declareRenderPass(builder.getName(data.output), {
                    .attachments = {.color = { data.output }},
                    .clearFlags = TargetBufferFlags::DEPTH });
        },
        [=, this](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);
                auto color = resources.getTexture(data.input);
                auto const& inputDesc = resources.getDescriptor(data.input);
                auto out = resources.getRenderPassInfo();

                // --------------------------------------------------------------------------------
                // set uniforms

                PostProcessMaterial const& material = getPostProcessMaterial("blitArray");
                FMaterial const* const ma = material.getMaterial(mEngine);
                // It should be ok to not move this getMaterialInstance to inside the loop, since
                // this is a pass meant for debug.
                auto* mi = getMaterialInstance(driver, ma);
                mi->setParameter("color", color, SamplerParams{
                        .filterMag = filterMag,
                        .filterMin = filterMin
                    });
                mi->setParameter("viewport", float4{
                        float(vp.left) / inputDesc.width,
                        float(vp.bottom) / inputDesc.height,
                        float(vp.width) / inputDesc.width,
                        float(vp.height) / inputDesc.height
                    });
                mi->commit(driver, getUboManager());
                mi->use(driver);

                auto pipeline = getPipelineState(mi);
                if (translucent) {
                    pipeline.rasterState.blendFunctionSrcRGB = BlendFunction::ONE;
                    pipeline.rasterState.blendFunctionSrcAlpha = BlendFunction::ONE;
                    pipeline.rasterState.blendFunctionDstRGB = BlendFunction::ONE_MINUS_SRC_ALPHA;
                    pipeline.rasterState.blendFunctionDstAlpha = BlendFunction::ONE_MINUS_SRC_ALPHA;
                }

                // The width of each view takes up 1/depth of the screen width.
                out.params.viewport.width /= inputTextureDesc.depth;

                // Render all layers of the texture to the screen side-by-side.
                for (uint32_t i = 0; i < inputTextureDesc.depth; ++i) {
                    mi->setParameter("layerIndex", i);
                    mi->commit(driver, getUboManager());
                    renderFullScreenQuad(out, pipeline, driver);
                    DescriptorSet::unbind(driver, DescriptorSetBindingPoints::PER_MATERIAL);
                    // From the second draw, don't clear the targetbuffer.
                    out.params.flags.clear = TargetBufferFlags::NONE;
                    out.params.flags.discardStart = TargetBufferFlags::NONE;
                    out.params.viewport.left += out.params.viewport.width;
                }
                unbindAllDescriptorSets(driver);
        });

    return ppQuadBlit->output;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::debugDisplayShadowTexture(
        FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> input,
        FrameGraphId<FrameGraphTexture> const shadowmap, float const scale,
        uint8_t const layer, uint8_t const level, uint8_t const channel, float const power) noexcept {
    if (shadowmap) {
        struct ShadowMapData {
            FrameGraphId<FrameGraphTexture> color;
            FrameGraphId<FrameGraphTexture> depth;
        };

        auto const& desc = fg.getDescriptor(input);
        float const ratio = float(desc.height) / float(desc.width);
        float const screenScale = float(fg.getDescriptor(shadowmap).height) / float(desc.height);
        float2 const s = { screenScale * scale * ratio, screenScale * scale };

        auto const& shadomapDebugPass = fg.addPass<ShadowMapData>("shadowmap debug pass",
                [&](FrameGraph::Builder& builder, auto& data) {
                    data.color = builder.read(input,
                            FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                    data.color = builder.write(data.color,
                            FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                    data.depth = builder.sample(shadowmap);
                    builder.declareRenderPass("color target", {
                            .attachments = { .color = { data.color }}
                    });
                },
                [=, this](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                    bindPostProcessDescriptorSet(driver);
                    bindPerRenderableDescriptorSet(driver);
                    auto const out = resources.getRenderPassInfo();
                    auto in = resources.getTexture(data.depth);
                    auto const& material = getPostProcessMaterial("shadowmap");
                    FMaterialInstance* const mi = getMaterialInstance(mEngine, driver, material);
                    mi->setParameter("shadowmap", in, SamplerParams{
                        .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST });
                    mi->setParameter("scale", s);
                    mi->setParameter("layer", (uint32_t)layer);
                    mi->setParameter("level", (uint32_t)level);
                    mi->setParameter("channel", (uint32_t)channel);
                    mi->setParameter("power", power);
                    commitAndRenderFullScreenQuad(driver, out, mi);
                    unbindAllDescriptorSets(driver);
                });
        input = shadomapDebugPass->color;
    }
    return input;
}

FrameGraphId<FrameGraphTexture> PostProcessManager::debugDisplayMotionVectors(FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> const input,
        FrameGraphId<FrameGraphTexture> const depth,
        FrameGraphId<FrameGraphTexture> const objectMotionVectors,
        filament::Viewport const& svp, filament::Viewport const& xvp,
        FrameHistory const& frameHistory, bool const objectOnly,
        float const scale) noexcept {
    if (!objectMotionVectors) {
        return input;
    }

    auto const& previous = frameHistory.getPrevious().motionVectors;
    auto const& current = frameHistory.getCurrent().motionVectors;
    assert_invariant(current.valid);

    // Without a previous render, the motion vectors are all zero (objectMotionVectors is the
    // imported zero texture).
    bool const cameraMotion = !objectOnly && previous.valid;

    mat4f reprojection;
    float2 const k = previous.valid ? current.clipTransform.xy / previous.clipTransform.xy
                                    : float2{ 1.0f };
    if (cameraMotion) {
        // The padding and guard band transform of a render (ts, see FRenderer::renderJob()), as a
        // clip-space matrix.
        auto const clipSpaceTransform = [](float4 const& clipTransform) {
            mat4 ts = mat4::scaling(double3{ clipTransform.x, clipTransform.y, 1.0 });
            ts[3].x = clipTransform.z;
            ts[3].y = clipTransform.w;
            return ts;
        };

        // R re-expresses the previous position with this render's padding. It's the identity
        // unless the dynamic resolution changed ts. The object motion vectors are UV differences,
        // so only the scale of R, k, applies to them.
        mat4 const R = clipSpaceTransform(current.clipTransform) *
                inverse(clipSpaceTransform(previous.clipTransform));

        // Reproject a static pixel's normalized render-target UV and depth into previous clip space.
        constexpr mat4f normalizedToClip{ mat4f::row_major_init{
                2, 0, 0, -1,
                0, 2, 0, -1,
                0, 0, 1,  0,
                0, 0, 0,  1
        }};
        reprojection = mat4f{ R * previous.projection * inverse(current.projection) } *
                normalizedToClip;
    }

    // `input` covers the viewport, which is the xvp region of the depth and motion vectors
    // buffers. This maps one to the other in normalized coordinates with a bottom-left origin.
    float4 const viewport{
            float(xvp.left) / float(svp.width), float(xvp.bottom) / float(svp.height),
            float(xvp.width) / float(svp.width), float(xvp.height) / float(svp.height) };

    struct DebugMotionVectorsData {
        FrameGraphId<FrameGraphTexture> color;
        FrameGraphId<FrameGraphTexture> depth;
        FrameGraphId<FrameGraphTexture> objectMotionVectors;
        FrameGraphId<FrameGraphTexture> output;
    };

    auto const& debugPass = fg.addPass<DebugMotionVectorsData>("Motion Vectors Debug",
            [&](FrameGraph::Builder& builder, auto& data) {
                auto const desc = builder.getDescriptor(input);
                data.color = builder.sample(input);
                if (cameraMotion) {
                    data.depth = builder.sample(depth);
                }
                data.objectMotionVectors = builder.sample(objectMotionVectors);
                data.output = builder.createTexture("Motion Vectors Debug", {
                        .width = desc.width, .height = desc.height, .format = desc.format });
                data.output = builder.declareRenderPass(data.output);
            },
            [=, this](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                bindPostProcessDescriptorSet(driver);
                bindPerRenderableDescriptorSet(driver);
                auto const depthTexture = data.depth ?
                        resources.getTexture(data.depth) : getZeroTexture();
                auto const& material = getPostProcessMaterial("debugMotionVectors");
                FMaterialInstance* const mi = getMaterialInstance(mEngine, driver, material);
                mi->setParameter("color", resources.getTexture(data.color),
                        SamplerParams{});   // nearest
                mi->setParameter("depth", depthTexture,
                        SamplerParams{});   // nearest
                mi->setParameter("objectMotionVectors",
                        resources.getTexture(data.objectMotionVectors),
                        SamplerParams{});   // nearest
                mi->setParameter("reprojection", reprojection);
                mi->setParameter("objectMotionScale", k);
                mi->setParameter("motionVectorsViewport", viewport);
                mi->setParameter("scale", scale);
                mi->setParameter("cameraMotion", cameraMotion);
                commitAndRenderFullScreenQuad(driver, resources.getRenderPassInfo(), mi);
                unbindAllDescriptorSets(driver);
            });

    return debugPass->output;
}

} // namespace filament
