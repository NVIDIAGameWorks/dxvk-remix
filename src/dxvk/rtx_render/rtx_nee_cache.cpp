/*
* Copyright (c) 2023-2026, NVIDIA CORPORATION. All rights reserved.
*
* Permission is hereby granted, free of charge, to any person obtaining a
* copy of this software and associated documentation files (the "Software"),
* to deal in the Software without restriction, including without limitation
* the rights to use, copy, modify, merge, publish, distribute, sublicense,
* and/or sell copies of the Software, and to permit persons to whom the
* Software is furnished to do so, subject to the following conditions:
*
* The above copyright notice and this permission notice shall be included in
* all copies or substantial portions of the Software.
*
* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
* IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
* THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
* LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
* FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
* DEALINGS IN THE SOFTWARE.
*/
#include "rtx_nee_cache.h"
#include "dxvk_device.h"
#include "rtx.h"
#include "rtx/pass/common_binding_indices.h"
#include "rtx/pass/demodulate/demodulate_binding_indices.h"
#include "rtx/pass/nee_cache/update_nee_cache_binding_indices.h"
#include "rtx_render/rtx_shader_manager.h"
#include "dxvk_scoped_annotation.h"
#include "dxvk_context.h"
#include "rtx_context.h"
#include "rtx_imgui.h"
#include "rtx/pass/raytrace_args.h"

#include <rtx_shaders/demodulate.h>
#include <rtx_shaders/update_nee_cache.h>

namespace dxvk {

  RemixGui::ComboWithKey<NeeEnableMode> enableModeAfterFirstBounceCombo {
    "Enable Mode After First Bounce",
    RemixGui::ComboWithKey<NeeEnableMode>::ComboEntries { {
        {NeeEnableMode::None, "None"},
        {NeeEnableMode::SpecularOnly, "Specular Only"},
        {NeeEnableMode::All, "All"},
    } }
  };

  // Defined within an unnamed namespace to ensure unique definition across binary
  namespace {
    class UpdateNEECacheShader : public ManagedShader {
      SHADER_SOURCE(UpdateNEECacheShader, VK_SHADER_STAGE_COMPUTE_BIT, update_nee_cache)

      BINDLESS_ENABLED()

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS
        RW_STRUCTURED_BUFFER(UPDATE_NEE_CACHE_BINDING_NEE_CACHE)
        RW_STRUCTURED_BUFFER(UPDATE_NEE_CACHE_BINDING_NEE_CACHE_TASK)
        RW_STRUCTURED_BUFFER(UPDATE_NEE_CACHE_BINDING_NEE_CACHE_SAMPLE)
        STRUCTURED_BUFFER(UPDATE_NEE_CACHE_BINDING_PRIMITIVE_ID_PREFIX_SUM)
        STRUCTURED_BUFFER(UPDATE_NEE_CACHE_BINDING_LAST_PRIMITIVE_ID_PREFIX_SUM)
      END_PARAMETER()
    };

    PREWARM_SHADER_PIPELINE(UpdateNEECacheShader);
  }

  NeeCachePass::NeeCachePass(dxvk::DxvkDevice* device)
    : RtxPass(device)
    , m_vkd(device->vkd()) {
  }

  NeeCachePass::~NeeCachePass() { }

  void NeeCachePass::showImguiSettings() {
    RemixGui::Checkbox("Enable NEE Cache", &enableObject());
    if (ImGui::Button("Reset NEE Cache")) {
      requestCacheReset();
    }
    RemixGui::SetTooltipToLastWidgetOnHover("Clears cached NEE candidates and samples on the next NEE cache update.");
    RemixGui::Checkbox("Enable Importance Sampling", &enableImportanceSamplingObject());
    RemixGui::Checkbox("Enable MIS", &enableMISObject());
    RemixGui::Checkbox("Enable Update", &enableUpdateObject());
    RemixGui::Checkbox("Enable On First Bounce", &enableOnFirstBounceObject());
    enableModeAfterFirstBounceCombo.getKey(&enableModeAfterFirstBounceObject());
    RemixGui::Checkbox("Enable Analytical Light", &enableAnalyticalLightObject());
    RemixGui::DragFloat("Specular Factor", &specularFactorObject(), 0.01f, 0.f, 20.f, "%.3f");
    RemixGui::DragFloat("Learning Rate", &learningRateObject(), 0.01f, 0.f, 1.f, "%.3f");
    RemixGui::DragFloat("Uniform Sampling Probability", &uniformSamplingProbabilityObject(), 0.01f, 0.f, 1.f, "%.3f");
    RemixGui::DragFloat("Culling Threshold", &cullingThresholdObject(), 0.001f, 0.f, 1.f, "%.3f");
    RemixGui::DragFloat("Emissive Texture Sample Footprint Scale", &emissiveTextureSampleFootprintScaleObject(), 0.001f, 0.f, 20.f, "%.3f");
    RemixGui::DragFloat("Age Culling Speed", &ageCullingSpeedObject(), 0.001f, 0.0f, 0.99f, "%.3f");
    RemixGui::DragFloat("Cell Resolution", &resolutionObject(), 0.01f, 0.01f, 100.0f, "%.3f");
    RemixGui::DragFloat("Min Range", &minRangeObject(), 1.f, 0.1f, 10000.0f, "%.3f");
    RemixGui::Checkbox("Approximate Particle Lighting", &approximateParticleLightingObject());
    RemixGui::Checkbox("Enable Triangle Exploration", &enableTriangleExplorationObject());
    RemixGui::DragFloat("Triangle Exploration Probability", &triangleExplorationProbabilityObject(), 1.f, 0.0f, 1.0f, "%.3f");
    RemixGui::DragFloat("Triangle Exploration Range Ratio", &triangleExplorationRangeRatioObject(), 1.f, 0.0f, 1.0f, "%.3f");
    RemixGui::DragFloat("Triangle Exploration Accept Range Ratio", &triangleExplorationAcceptRangeRatioObject(), 1.f, 0.0f, 1.0f, "%.3f");
    RemixGui::DragInt("Triangle Exploration Max Range", &triangleExplorationMaxRangeObject(), 0.1f, 1, 1000, "%d", ImGuiSliderFlags_AlwaysClamp);
    RemixGui::Checkbox("Enable Spatial Reuse", &enableSpatialReuseObject());
    RemixGui::Checkbox("Enable Reshuffle Resilience", &enableReshuffleResilienceObject());
    RemixGui::DragInt("Reshuffle Max Age", &reshuffleMaxAgeObject(), 0.1f, 0, 15, "%d", ImGuiSliderFlags_AlwaysClamp);
  }

  bool NeeCachePass::isEnabled() const {
    return enable();
  }

  bool NeeCachePass::onActivation(Rc<DxvkContext>&) {
    requestCacheReset();
    return true;
  }

  void NeeCachePass::onDeactivation() {
  }

  void NeeCachePass::createDownscaledResource(Rc<DxvkContext>& ctx, const VkExtent3D& downscaledExtent) {
    // Resources recreates the cache buffers along with the other render resolution resources, without clearing them,
    // and the cache only clears itself on its own when the camera resolution changes.
    requestCacheReset();
  }

  void NeeCachePass::requestCacheReset() const {
    m_resetCacheRequested = true;
  }

  void NeeCachePass::setRaytraceArgs(RaytraceArgs& constants, bool resetHistory) const {
    const bool neeCacheActive = isActive();

    constants.neeCacheArgs.enable = neeCacheActive;
    constants.neeCacheArgs.enableImportanceSampling = enableImportanceSampling();
    constants.neeCacheArgs.enableMIS = enableMIS();
    constants.neeCacheArgs.enableOnFirstBounce = enableOnFirstBounce();
    constants.neeCacheArgs.enableAnalyticalLight = enableAnalyticalLight();
    constants.neeCacheArgs.specularFactor = specularFactor();
    constants.neeCacheArgs.uniformSamplingProbability = uniformSamplingProbability();
    constants.neeCacheArgs.enableModeAfterFirstBounce = enableModeAfterFirstBounce();
    constants.neeCacheArgs.emissiveTextureSampleFootprintScale = emissiveTextureSampleFootprintScale();
    constants.neeCacheArgs.ageCullingSpeed = ageCullingSpeed();
    constants.neeCacheArgs.cullingThreshold = cullingThreshold();
    constants.neeCacheArgs.learningRate = learningRate();
    constants.neeCacheArgs.resolution = resolution();
    constants.neeCacheArgs.minRange = minRange() * RtxOptions::sceneScale();
    constants.neeCacheArgs.approximateParticleLighting = approximateParticleLighting();
    constants.neeCacheArgs.triangleExplorationRangeRatio = triangleExplorationRangeRatio();
    constants.neeCacheArgs.triangleExplorationAcceptRangeRatio = triangleExplorationAcceptRangeRatio();
    constants.neeCacheArgs.triangleExplorationMaxRange = triangleExplorationMaxRange();
    constants.neeCacheArgs.triangleExplorationProbability = enableTriangleExploration() ? triangleExplorationProbability() : 0.0f;
    constants.neeCacheArgs.enableSpatialReuse = enableSpatialReuse();
    constants.neeCacheArgs.enableReshuffleResilience = enableReshuffleResilience();
    constants.neeCacheArgs.reshuffleMaxAge = reshuffleMaxAge();

    static uvec2 oldResolution {0, 0};
    const bool canClearCache = neeCacheActive && enableUpdate();
    const bool resetRequested = m_resetCacheRequested;
    if (canClearCache) {
      m_resetCacheRequested = false;
    }
    constants.neeCacheArgs.clearCache = resetHistory || resetRequested || oldResolution.x != constants.camera.resolution.x || oldResolution.y != constants.camera.resolution.y;
    oldResolution = constants.camera.resolution;
  }

  void NeeCachePass::dispatch(RtxContext* ctx, const Resources::RaytracingOutput& rtOutput) {
    if (!isActive() || !enableUpdate()) {
      return;
    }

    const VkExtent3D& numRaysExtent = rtOutput.m_downscaled.compositeOutputExtent;
    VkExtent3D workgroups = util::computeBlockCount(numRaysExtent, VkExtent3D{ 16, 8, 1 });
    Rc<DxvkBuffer> primitiveIDPrefixSumBuffer = ctx->getSceneManager().getCurrentFramePrimitiveIDPrefixSumBuffer();
    Rc<DxvkBuffer> lastPrimitiveIDPrefixSumBuffer = ctx->getSceneManager().getLastFramePrimitiveIDPrefixSumBuffer();

    ScopedGpuProfileZone(ctx, "NEE Cache");
    ctx->setFramePassStage(RtxFramePassStage::NEE_Cache);

    // Bind resources
    {
      ScopedGpuProfileZone(ctx, "UpdateNEECacheShader");
      ctx->bindCommonRayTracingResources(rtOutput);
      ctx->bindResourceBuffer(UPDATE_NEE_CACHE_BINDING_NEE_CACHE, DxvkBufferSlice(rtOutput.m_downscaled.neeCache, 0, rtOutput.m_downscaled.neeCache->info().size));
      ctx->bindResourceBuffer(UPDATE_NEE_CACHE_BINDING_NEE_CACHE_TASK, DxvkBufferSlice(rtOutput.m_downscaled.neeCacheTask, 0, rtOutput.m_downscaled.neeCacheTask->info().size));
      ctx->bindResourceBuffer(UPDATE_NEE_CACHE_BINDING_NEE_CACHE_SAMPLE, DxvkBufferSlice(rtOutput.m_downscaled.neeCacheSample, 0, rtOutput.m_downscaled.neeCacheSample->info().size));
      ctx->bindResourceBuffer(UPDATE_NEE_CACHE_BINDING_PRIMITIVE_ID_PREFIX_SUM, DxvkBufferSlice(primitiveIDPrefixSumBuffer, 0, primitiveIDPrefixSumBuffer->info().size));
      ctx->bindResourceBuffer(UPDATE_NEE_CACHE_BINDING_LAST_PRIMITIVE_ID_PREFIX_SUM, DxvkBufferSlice(lastPrimitiveIDPrefixSumBuffer, 0, lastPrimitiveIDPrefixSumBuffer->info().size));

      // NEE Cache update updates the nee cache based on last frame's record.
      // The cache is a world space hash grid storing short light and emissive triangle lists.
      // Each frame the integrator generates some records to update the cache in the next frame
      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, UpdateNEECacheShader::getShader());
      ctx->dispatch(NEE_CACHE_PROBE_RESOLUTION, NEE_CACHE_PROBE_RESOLUTION/8, NEE_CACHE_PROBE_RESOLUTION);
    }
  }
  
} // namespace dxvk
