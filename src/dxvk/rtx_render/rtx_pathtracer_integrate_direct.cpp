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
#include "rtx_pathtracer_integrate_direct.h"
#include "dxvk_device.h"
#include "rtx_shader_manager.h"

#include "rtx/pass/common_binding_indices.h"
#include "rtx/pass/integrate/integrate_direct_binding_indices.h"

#include <rtx_shaders/integrate_direct_rayquery.h>
#include <rtx_shaders/integrate_direct_rayquery_raygen.h>

#include "dxvk_scoped_annotation.h"
#include "rtx_context.h"
#include "rtx_options.h"
#include "rtx_sparse_rendering.h"
#include "rtx_opacity_micromap_manager.h"

namespace dxvk {

  // Defined within an unnamed namespace to ensure unique definition across binary
  namespace {
    class IntegrateDirectRayGenShader : public ManagedShader {
    public:
      BINDLESS_ENABLED()

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS

        SAMPLERCUBE(INTEGRATE_DIRECT_BINDING_SKYPROBE)

        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SHARED_INTEGRATION_SURFACE_PDF_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SHARED_MATERIAL_DATA0_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SHARED_MATERIAL_DATA1_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SHARED_TEXTURE_COORD_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SHARED_TEXTURE_COORD_BOUNDS_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SHARED_SURFACE_INDEX_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SHARED_SUBSURFACE_DATA_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SHARED_SUBSURFACE_DIFFUSION_PROFILE_DATA_INPUT)
        STRUCTURED_BUFFER(INTEGRATE_DIRECT_BINDING_ACTIVE_PIXEL_COORDS_INPUT)
        STRUCTURED_BUFFER(INTEGRATE_DIRECT_BINDING_ACTIVE_PIXEL_COUNT_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_COMPACTED_PIXEL_INDICES_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_TILE_ACTIVE_COUNTS_INPUT)

        TEXTURE2D(INTEGRATE_DIRECT_BINDING_PRIMARY_WORLD_SHADING_NORMAL_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_PRIMARY_PERCEPTUAL_ROUGHNESS_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_PRIMARY_ALBEDO_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_PRIMARY_VIEW_DIRECTION_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_PRIMARY_CONE_RADIUS_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_PRIMARY_WORLD_POSITION_WORLD_TRIANGLE_NORMAL_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_PRIMARY_POSITION_ERROR_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_PRIMARY_ATTENUATION_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SPARSE_LAYER_TRANSMITTANCE_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SHARED_SHADOW_TERMINATOR_FIX_INPUT)
        RW_STRUCTURED_BUFFER(INTEGRATE_DIRECT_BINDING_PRIMARY_RTXDI_RESERVOIR)

        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SECONDARY_WORLD_SHADING_NORMAL_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SECONDARY_PERCEPTUAL_ROUGHNESS_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SECONDARY_ALBEDO_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SECONDARY_VIEW_DIRECTION_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SECONDARY_CONE_RADIUS_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SECONDARY_WORLD_POSITION_WORLD_TRIANGLE_NORMAL_INPUT)
        TEXTURE2D(INTEGRATE_DIRECT_BINDING_SECONDARY_POSITION_ERROR_INPUT)

        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_SHARED_FLAGS_INPUT_OUTPUT)
        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_SHARED_MEDIUM_MATERIAL_INDEX_INPUT_OUTPUT)
        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_PRIMARY_BASE_REFLECTIVITY_INPUT_OUTPUT)
        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_SECONDARY_BASE_REFLECTIVITY_INPUT_OUTPUT)

        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_PRIMARY_DIRECT_DIFFUSE_LOBE_RADIANCE_OUTPUT)
        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_PRIMARY_DIRECT_SPECULAR_LOBE_RADIANCE_OUTPUT)
        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_SECONDARY_COMBINED_DIFFUSE_LOBE_RADIANCE_OUTPUT)
        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_SECONDARY_COMBINED_SPECULAR_LOBE_RADIANCE_OUTPUT)
        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_PRIMARY_RTXDI_ILLUMINANCE_OUTPUT)
        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_SPARSE_DIRECT_REFLECTED_LUMINANCE_OUTPUT)

        STRUCTURED_BUFFER(INTEGRATE_DIRECT_BINDING_NEE_CACHE)
        STRUCTURED_BUFFER(INTEGRATE_DIRECT_BINDING_NEE_CACHE_SAMPLE)
        RW_STRUCTURED_BUFFER(INTEGRATE_DIRECT_BINDING_NEE_CACHE_TASK)
        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_NEE_CACHE_THREAD_TASK)

        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_INDIRECT_RAY_ORIGIN_DIRECTION_OUTPUT)
        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_INDIRECT_THROUGHPUT_CONE_RADIUS_OUTPUT)
        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_INDIRECT_FIRST_HIT_PERCEPTUAL_ROUGHNESS_OUTPUT)
        RW_TEXTURE2D(INTEGRATE_DIRECT_BINDING_INDIRECT_FIRST_SAMPLED_LOBE_DATA_OUTPUT)
      END_PARAMETER()
    };
  }

  DxvkPathtracerIntegrateDirect::DxvkPathtracerIntegrateDirect(DxvkDevice* device) : CommonDeviceObject(device) {
  }

  void DxvkPathtracerIntegrateDirect::prewarmShaders(DxvkPipelineManager& pipelineManager) const {
    ScopedCpuProfileZoneN("Direct Integrate Shader Prewarming");

    const bool isOpacityMicromapSupported = OpacityMicromapManager::checkIsOpacityMicromapSupported(*m_device);

    if (RtxOptions::Shader::prewarmAllVariants()) {
      for (int32_t ommEnabled = isOpacityMicromapSupported; ommEnabled >= 0; ommEnabled--) {
        pipelineManager.registerRaytracingShaders(getPipelineShaders(true, ommEnabled));
      }

      getComputeShader();
    } else {
      // Note: The getter for OMM enabled also checks if OMMs are supported, so we do not need to check for that manually.
      const bool ommEnabled = RtxOptions::getEnableOpacityMicromap();

      switch (RtxOptions::renderPassIntegrateDirectRaytraceMode()) {
      case RaytraceMode::RayQuery:
        getComputeShader();
        break;
      case RaytraceMode::RayQueryRayGen:
        pipelineManager.registerRaytracingShaders(getPipelineShaders(true, ommEnabled));
        break;
      default:
        assert(false && "Invalid renderPassIntegrateDirectRaytraceMode in DxvkPathtracerIntegrateDirect::prewarmShaders");
        break;
      }
    }
  }

  void DxvkPathtracerIntegrateDirect::dispatch(
    RtxContext* ctx, 
    const Resources::RaytracingOutput& rtOutput) {
    ScopedGpuProfileZone(ctx, "Integrate Direct Raytracing");
    ctx->setFramePassStage(RtxFramePassStage::DirectIntegration);

    // Bind resources

    ctx->bindCommonRayTracingResources(rtOutput);

    Rc<DxvkSampler> linearSampler = ctx->getResourceManager().getSampler(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);

    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SKYPROBE, ctx->getResourceManager().getSkyProbe(ctx).view, nullptr);
    ctx->bindResourceSampler(INTEGRATE_DIRECT_BINDING_SKYPROBE, linearSampler);

    // Inputs 

    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SHARED_INTEGRATION_SURFACE_PDF_INPUT, rtOutput.m_downscaled.sharedIntegrationSurfacePdf.view(Resources::AccessType::Read), nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SHARED_SHADOW_TERMINATOR_FIX_INPUT, rtOutput.getCurrentSharedTerminatorFix().view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SHARED_MATERIAL_DATA0_INPUT, rtOutput.m_downscaled.sharedMaterialData0.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SHARED_MATERIAL_DATA1_INPUT, rtOutput.m_downscaled.sharedMaterialData1.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SHARED_TEXTURE_COORD_INPUT, rtOutput.m_downscaled.sharedTextureCoord.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SHARED_TEXTURE_COORD_BOUNDS_INPUT,
      MaterialOptions::enableUvBoundsLooping()
        ? rtOutput.m_downscaled.sharedTextureCoordBounds.view
        : nullptr,
      nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SHARED_SURFACE_INDEX_INPUT, rtOutput.m_downscaled.sharedSurfaceIndex.view(Resources::AccessType::Read), nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SHARED_SUBSURFACE_DATA_INPUT, rtOutput.m_downscaled.sharedSubsurfaceData.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SHARED_SUBSURFACE_DIFFUSION_PROFILE_DATA_INPUT, rtOutput.m_downscaled.sharedSubsurfaceDiffusionProfileData.view, nullptr);
    ctx->bindResourceBuffer(INTEGRATE_DIRECT_BINDING_ACTIVE_PIXEL_COORDS_INPUT, optionalBufferSlice(rtOutput.m_sparseRenderingActivePixelCoords));
    ctx->bindResourceBuffer(INTEGRATE_DIRECT_BINDING_ACTIVE_PIXEL_COUNT_INPUT, optionalBufferSlice(rtOutput.m_sparseRenderingActivePixelCount));
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_COMPACTED_PIXEL_INDICES_INPUT, rtOutput.m_sparseRenderingCompactedPixelIndices.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_TILE_ACTIVE_COUNTS_INPUT, rtOutput.m_sparseRenderingTileActiveCounts.view, nullptr);

    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_PRIMARY_WORLD_SHADING_NORMAL_INPUT, rtOutput.m_downscaled.primaryWorldShadingNormal.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_PRIMARY_PERCEPTUAL_ROUGHNESS_INPUT, rtOutput.m_downscaled.primaryPerceptualRoughness.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_PRIMARY_ALBEDO_INPUT, rtOutput.m_downscaled.primaryAlbedo.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_PRIMARY_VIEW_DIRECTION_INPUT, rtOutput.m_downscaled.primaryViewDirection.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_PRIMARY_CONE_RADIUS_INPUT, rtOutput.m_downscaled.primaryConeRadius.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_PRIMARY_WORLD_POSITION_WORLD_TRIANGLE_NORMAL_INPUT, rtOutput.getCompactedPrimaryWorldPositionWorldTriangleNormal().view(Resources::AccessType::Read), nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_PRIMARY_POSITION_ERROR_INPUT, rtOutput.m_downscaled.primaryPositionError.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_PRIMARY_ATTENUATION_INPUT, rtOutput.m_downscaled.primaryAttenuation.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SPARSE_LAYER_TRANSMITTANCE_INPUT, rtOutput.m_sparseRenderingLayerTransmittance.view, nullptr);
    ctx->bindResourceBuffer(INTEGRATE_DIRECT_BINDING_PRIMARY_RTXDI_RESERVOIR, rtOutput.m_downscaled.rtxdiReservoirBuffer.slice(Resources::AccessType::ReadWrite, RtxOptions::useRTXDI()));

    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SECONDARY_WORLD_SHADING_NORMAL_INPUT, rtOutput.m_downscaled.secondaryWorldShadingNormal.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SECONDARY_PERCEPTUAL_ROUGHNESS_INPUT, rtOutput.m_downscaled.secondaryPerceptualRoughness.view(Resources::AccessType::Read), nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SECONDARY_ALBEDO_INPUT, rtOutput.m_downscaled.secondaryAlbedo.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SECONDARY_VIEW_DIRECTION_INPUT, rtOutput.m_downscaled.secondaryViewDirection.view(Resources::AccessType::Read), nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SECONDARY_CONE_RADIUS_INPUT, rtOutput.m_downscaled.secondaryConeRadius.view(Resources::AccessType::Read), nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SECONDARY_WORLD_POSITION_WORLD_TRIANGLE_NORMAL_INPUT, rtOutput.m_downscaled.secondaryWorldPositionWorldTriangleNormal.view(Resources::AccessType::Read), nullptr);

    // Inputs / Outputs

    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SHARED_FLAGS_INPUT_OUTPUT, rtOutput.m_downscaled.sharedFlags.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SHARED_MEDIUM_MATERIAL_INDEX_INPUT_OUTPUT, rtOutput.m_downscaled.sharedMediumMaterialIndex.view, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_PRIMARY_BASE_REFLECTIVITY_INPUT_OUTPUT, rtOutput.m_downscaled.primaryBaseReflectivity.view(Resources::AccessType::ReadWrite), nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SECONDARY_BASE_REFLECTIVITY_INPUT_OUTPUT, rtOutput.m_downscaled.secondaryBaseReflectivity.view(Resources::AccessType::ReadWrite), nullptr);

    // Outputs

    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_PRIMARY_DIRECT_DIFFUSE_LOBE_RADIANCE_OUTPUT, rtOutput.m_downscaled.primaryDirectDiffuseRadiance.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_PRIMARY_DIRECT_SPECULAR_LOBE_RADIANCE_OUTPUT, rtOutput.m_downscaled.primaryDirectSpecularRadiance.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SECONDARY_COMBINED_DIFFUSE_LOBE_RADIANCE_OUTPUT, rtOutput.m_downscaled.secondaryCombinedDiffuseRadiance.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SECONDARY_COMBINED_SPECULAR_LOBE_RADIANCE_OUTPUT, rtOutput.m_downscaled.secondaryCombinedSpecularRadiance.view(Resources::AccessType::Write), nullptr);
    const bool rtxdiIlluminanceAllocated = ctx->getResourceManager().areRtxdiIlluminanceResourcesAllocated();
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_PRIMARY_RTXDI_ILLUMINANCE_OUTPUT,
      rtxdiIlluminanceAllocated
      ? rtOutput.getCurrentRtxdiIlluminance().view(Resources::AccessType::Write)
      : nullptr, nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SPARSE_DIRECT_REFLECTED_LUMINANCE_OUTPUT,
      rtOutput.m_sparseRenderingDirectReflectedLuminance.view, nullptr);
    ctx->bindResourceBuffer(INTEGRATE_DIRECT_BINDING_NEE_CACHE, DxvkBufferSlice(rtOutput.m_downscaled.neeCache, 0, rtOutput.m_downscaled.neeCache->info().size));
    ctx->bindResourceBuffer(INTEGRATE_DIRECT_BINDING_NEE_CACHE_SAMPLE, DxvkBufferSlice(rtOutput.m_downscaled.neeCacheSample, 0, rtOutput.m_downscaled.neeCacheSample->info().size));
    ctx->bindResourceBuffer(INTEGRATE_DIRECT_BINDING_NEE_CACHE_TASK, DxvkBufferSlice(rtOutput.m_downscaled.neeCacheTask, 0, rtOutput.m_downscaled.neeCacheTask->info().size));
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_NEE_CACHE_THREAD_TASK, rtOutput.m_downscaled.neeCacheThreadTask.view, nullptr);

    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_INDIRECT_RAY_ORIGIN_DIRECTION_OUTPUT, rtOutput.m_downscaled.indirectRayOriginDirection.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_INDIRECT_THROUGHPUT_CONE_RADIUS_OUTPUT, rtOutput.m_downscaled.indirectThroughputConeRadius.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_INDIRECT_FIRST_HIT_PERCEPTUAL_ROUGHNESS_OUTPUT, rtOutput.m_downscaled.indirectFirstHitPerceptualRoughness.view(Resources::AccessType::Write), nullptr);

    // Aliased resources
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_SECONDARY_POSITION_ERROR_INPUT, rtOutput.m_downscaled.secondaryPositionError.view(Resources::AccessType::Read), nullptr);
    ctx->bindResourceView(INTEGRATE_DIRECT_BINDING_INDIRECT_FIRST_SAMPLED_LOBE_DATA_OUTPUT, rtOutput.m_downscaled.indirectFirstSampledLobeData.view(Resources::AccessType::Write), nullptr);

    const VkExtent3D& rayDims = rtOutput.m_downscaled.compositeOutputExtent;

    const bool ommEnabled = RtxOptions::getEnableOpacityMicromap();

    const VkExtent3D workgroups = util::computeBlockCount(rayDims, VkExtent3D { INTEGRATE_DIRECT_THREADS_DISPATCH_WIDTH, INTEGRATE_DIRECT_THREADS_DISPATCH_HEIGHT, 1 });

    // Under sparse rendering the launch covers the global active-pixel list instead of the screen grid.
    const bool compactedLaunch = rtOutput.m_raytraceArgs.sparseRenderingArgs.mode != SparseRenderingMode::Off;

    switch (RtxOptions::renderPassIntegrateDirectRaytraceMode()) {
    case RaytraceMode::RayQuery:
      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, getComputeShader());
      SparseRendering::dispatchCompactedConsumer(*ctx, rtOutput, workgroups);
      break;
    case RaytraceMode::RayQueryRayGen:
      ctx->bindRaytracingPipelineShaders(getPipelineShaders(true, ommEnabled));
      if (compactedLaunch) {
        ctx->traceRaysIndirect(rtOutput.m_sparseRenderingTraceRaysIndirectArgs, 0);
      } else {
        ctx->traceRays(rayDims.width, rayDims.height, rayDims.depth);
      }
      break;
    default:
      assert(!"Unsupported RaytraceMode");
      break;
    }
  }

  DxvkRaytracingPipelineShaders DxvkPathtracerIntegrateDirect::getPipelineShaders(
    const bool useRayQuery,
    const bool ommEnabled) {

    static ShaderVariantNameCache s_names;

    DxvkRaytracingPipelineShaders shaders;
    if (useRayQuery) {
      shaders.debugName = s_names.get("Integrate Direct RayQuery (RGS)", {{"omm", ommEnabled}});
      shaders.addGeneralShader(GET_SHADER_VARIANT(VK_SHADER_STAGE_RAYGEN_BIT_KHR, IntegrateDirectRayGenShader, integrate_direct_rayquery_raygen));
    } else {
      assert(!"TraceRay versions of the Integrate Direct pass are not implemented.");
    }

    if (ommEnabled) {
      shaders.pipelineFlags |= VK_PIPELINE_CREATE_RAY_TRACING_OPACITY_MICROMAP_BIT_EXT;
    }

    return shaders;
  }

  Rc<DxvkShader> DxvkPathtracerIntegrateDirect::getComputeShader() const {
    return GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, IntegrateDirectRayGenShader, integrate_direct_rayquery);
  }

  const char* DxvkPathtracerIntegrateDirect::raytraceModeToString(RaytraceMode raytraceMode) {
    switch (raytraceMode) {
    case RaytraceMode::RayQuery:
      return "Ray Query [CS]";
    case RaytraceMode::RayQueryRayGen:
      return "Ray Query [RGS]";
    default:
      return "Unknown";
    }
  }
}
