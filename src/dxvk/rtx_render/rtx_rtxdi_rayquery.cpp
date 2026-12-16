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
#include <algorithm>

#include "rtx_rtxdi_rayquery.h"
#include "dxvk_device.h"
#include "rtx_shader_manager.h"
#include "rtx_restir_gi_rayquery.h"

#include "rtx/pass/common_binding_indices.h"
#include "rtx/pass/raytrace_args.h"
#include "rtx/pass/rtxdi/rtxdi_reuse_binding_indices.h"
#include "rtx/pass/rtxdi/rtxdi_compute_gradients_bindings.h"
#include "rtx/pass/rtxdi/rtxdi_filter_gradients_bindings.h"
#include "rtx/pass/rtxdi/rtxdi_compute_confidence_bindings.h"
#include "rtx/pass/sparse_rendering/compact_active_pixels_binding_indices.h"
#include "rtxdi/RtxdiParameters.h"
#include "dxvk_scoped_annotation.h"
#include "dxvk_context.h"
#include "rtx_context.h"
#include "rtx_sparse_rendering.h"
#include "rtx_imgui.h"
#include "rtx_neural_radiance_cache.h"
#include "rtx_ray_reconstruction.h"

#include <rtx_shaders/rtxdi_initial_sampling.h>
#include <rtx_shaders/rtxdi_initial_sampling_no_portals.h>
#include <rtx_shaders/rtxdi_spatial_reuse.h>
#include <rtx_shaders/rtxdi_spatial_reuse_no_bsdf_detail.h>
#include <rtx_shaders/rtxdi_spatial_reuse_no_portals.h>
#include <rtx_shaders/rtxdi_spatial_reuse_no_portals_no_bsdf_detail.h>
#include <rtx_shaders/rtxdi_spatial_select.h>
#include <rtx_shaders/rtxdi_spatial_select_no_portals.h>
#include <rtx_shaders/rtxdi_temporal_reuse.h>
#include <rtx_shaders/rtxdi_temporal_reuse_no_portals.h>
#include <rtx_shaders/rtxdi_temporal_select.h>
#include <rtx_shaders/rtxdi_temporal_select_no_portals.h>
#include <rtx_shaders/rtxdi_compute_gradients.h>
#include <rtx_shaders/rtxdi_filter_gradients.h>
#include <rtx_shaders/rtxdi_compute_confidence.h>


namespace dxvk {

  // Defined within an unnamed namespace to ensure unique definition across binary
  namespace {
    constexpr uint32_t kMaxSparseSpatialSamples = RTXDI_MAX_ACTIVE_NEIGHBORS;

    bool useRtxdiPortalShaderVariants() {
      // Portal enablement is controlled by configuration, so this avoids switching RTXDI shader
      // variants when portals are merely absent from the current frame.
      return !RtxOptions::rayPortalModelTextureHashes().empty();
    }

    class RTXDIInitialSamplingShader : public ManagedShader {
      SHADER_SOURCE(RTXDIInitialSamplingShader, VK_SHADER_STAGE_COMPUTE_BIT, rtxdi_initial_sampling)

      BINDLESS_ENABLED()

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS

        // Inputs
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PERCEPTUAL_ROUGHNESS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_HIT_DISTANCE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_ALBEDO_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_BASE_REFLECTIVITY_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_POSITION_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PREV_WORLD_POSITION_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_VIEW_DIRECTION_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_CONE_RADIUS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WS_MVEC_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SS_MVEC_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_POSITION_ERROR_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_SURFACE_INDEX_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SUBSURFACE_DATA_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SUBSURFACE_DIFFUSION_PROFILE_DATA_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_FLAGS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_BEST_LIGHTS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_COMPACTED_PIXEL_INDICES_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_TILE_ACTIVE_COUNTS_INPUT)
        STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COORDS_INPUT)
        STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COUNT_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_POSITION_DENSE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_FLAGS_DENSE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_LINEAR_VIEW_Z_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_DENSE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_ALBEDO_DENSE_INPUT)

        // Inputs / Outputs
        RW_STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_RTXDI_RESERVOIR_INPUT_OUTPUT)
        RW_STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_SELECTION_GUIDE_INPUT_OUTPUT)
        // GBufferLast stays undeclared, since a declared write would order temporal selection after this pass.

        // Outputs
        RW_TEXTURE2D(RTXDI_REUSE_BINDING_REPROJECTION_CONFIDENCE_OUTPUT)
        RW_TEXTURE2D(RTXDI_REUSE_BINDING_BSDF_FACTOR_OUTPUT)
        RW_TEXTURE2D(RTXDI_REUSE_BINDING_TEMPORAL_POSITION_OUTPUT)
      END_PARAMETER()
    };

    PREWARM_SHADER_PIPELINE(RTXDIInitialSamplingShader);

    class RTXDITemporalReuseShader : public ManagedShader {
      SHADER_SOURCE(RTXDITemporalReuseShader, VK_SHADER_STAGE_COMPUTE_BIT, rtxdi_temporal_reuse)

      BINDLESS_ENABLED()

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS

        // Inputs
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PERCEPTUAL_ROUGHNESS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_HIT_DISTANCE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_ALBEDO_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_BASE_REFLECTIVITY_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_POSITION_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PREV_WORLD_POSITION_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_VIEW_DIRECTION_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_CONE_RADIUS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WS_MVEC_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SS_MVEC_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_POSITION_ERROR_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_SURFACE_INDEX_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SUBSURFACE_DATA_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SUBSURFACE_DIFFUSION_PROFILE_DATA_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_TERMINATOR_FIX_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_TERMINATOR_FIX_PREVIOUS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_FLAGS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_BEST_LIGHTS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_COMPACTED_PIXEL_INDICES_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_TILE_ACTIVE_COUNTS_INPUT)
        STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COORDS_INPUT)
        STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COUNT_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PREVIOUS_TILE_ACTIVE_COUNTS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PREVIOUS_COMPACTED_PIXEL_INDICES_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_POSITION_DENSE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_FLAGS_DENSE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_LINEAR_VIEW_Z_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_DENSE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_ALBEDO_DENSE_INPUT)
        
        // Inputs / Outputs
        RW_STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_RTXDI_RESERVOIR_INPUT_OUTPUT)        
        RW_TEXTURE2D(RTXDI_REUSE_BINDING_LAST_GBUFFER_INPUT_OUTPUT)
        RW_STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_NEIGHBOR_CACHE_INPUT_OUTPUT)

        // Outputs
        RW_TEXTURE2D(RTXDI_REUSE_BINDING_REPROJECTION_CONFIDENCE_OUTPUT)
        RW_TEXTURE2D(RTXDI_REUSE_BINDING_BSDF_FACTOR_OUTPUT)
        RW_TEXTURE2D(RTXDI_REUSE_BINDING_TEMPORAL_POSITION_OUTPUT)
      END_PARAMETER()
    };

    PREWARM_SHADER_PIPELINE(RTXDITemporalReuseShader);

    class RTXDISpatialReuseShader : public ManagedShader {
      SHADER_SOURCE(RTXDISpatialReuseShader, VK_SHADER_STAGE_COMPUTE_BIT, rtxdi_spatial_reuse)

      BINDLESS_ENABLED()

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS
        
        // Inputs
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PERCEPTUAL_ROUGHNESS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_HIT_DISTANCE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_ALBEDO_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_BASE_REFLECTIVITY_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_POSITION_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PREV_WORLD_POSITION_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_VIEW_DIRECTION_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_CONE_RADIUS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WS_MVEC_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SS_MVEC_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_POSITION_ERROR_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_SURFACE_INDEX_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SUBSURFACE_DATA_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SUBSURFACE_DIFFUSION_PROFILE_DATA_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_TERMINATOR_FIX_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_TERMINATOR_FIX_PREVIOUS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_FLAGS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_BEST_LIGHTS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_COMPACTED_PIXEL_INDICES_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_TILE_ACTIVE_COUNTS_INPUT)
        STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COORDS_INPUT)
        STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COUNT_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PREVIOUS_TILE_ACTIVE_COUNTS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PREVIOUS_COMPACTED_PIXEL_INDICES_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_POSITION_DENSE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_FLAGS_DENSE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_LINEAR_VIEW_Z_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_DENSE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_ALBEDO_DENSE_INPUT)

        // Inputs / Outputs
        RW_STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_RTXDI_RESERVOIR_INPUT_OUTPUT)
        RW_TEXTURE2D(RTXDI_REUSE_BINDING_LAST_GBUFFER_INPUT_OUTPUT)
        RW_STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_NEIGHBOR_CACHE_INPUT_OUTPUT)

        // Outputs
        RW_TEXTURE2D(RTXDI_REUSE_BINDING_REPROJECTION_CONFIDENCE_OUTPUT)
        RW_TEXTURE2D(RTXDI_REUSE_BINDING_BSDF_FACTOR_OUTPUT)
        RW_TEXTURE2D(RTXDI_REUSE_BINDING_TEMPORAL_POSITION_OUTPUT)
        
      END_PARAMETER()
    };

    PREWARM_SHADER_PIPELINE(RTXDISpatialReuseShader);

    // Selection reads only these and writes only its own cache, so it can overlap the initial sampling dispatch before it.
    class RTXDITemporalSelectionShader : public ManagedShader {
      SHADER_SOURCE(RTXDITemporalSelectionShader, VK_SHADER_STAGE_COMPUTE_BIT, rtxdi_temporal_select)

      BEGIN_PARAMETER()
        STRUCTURED_BUFFER(BINDING_LIGHT_MAPPING)
        CONSTANT_BUFFER(BINDING_CONSTANTS)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_HIT_DISTANCE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_POSITION_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PREV_WORLD_POSITION_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_VIEW_DIRECTION_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_CONE_RADIUS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WS_MVEC_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SS_MVEC_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_FLAGS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_BEST_LIGHTS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_COMPACTED_PIXEL_INDICES_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_TILE_ACTIVE_COUNTS_INPUT)
        STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COORDS_INPUT)
        STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COUNT_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PREVIOUS_TILE_ACTIVE_COUNTS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PREVIOUS_COMPACTED_PIXEL_INDICES_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_BLOCK_RANK_OFFSETS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PREVIOUS_BLOCK_RANK_OFFSETS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_POSITION_DENSE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_FLAGS_DENSE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_LINEAR_VIEW_Z_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_DENSE_INPUT)
        RW_TEXTURE2D_READONLY(RTXDI_REUSE_BINDING_LAST_GBUFFER_INPUT_OUTPUT)
        RW_STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_NEIGHBOR_CACHE_INPUT_OUTPUT)
      END_PARAMETER()
    };

    // Selection reads only these and writes only its own cache, so it can overlap the temporal reuse dispatch before it.
    class RTXDISpatialSelectionShader : public ManagedShader {
      SHADER_SOURCE(RTXDISpatialSelectionShader, VK_SHADER_STAGE_COMPUTE_BIT, rtxdi_spatial_select)

      BEGIN_PARAMETER()
        CONSTANT_BUFFER(BINDING_CONSTANTS)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_HIT_DISTANCE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_POSITION_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_FLAGS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_COMPACTED_PIXEL_INDICES_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_TILE_ACTIVE_COUNTS_INPUT)
        STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COORDS_INPUT)
        STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COUNT_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_BLOCK_RANK_OFFSETS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_PREVIOUS_BLOCK_RANK_OFFSETS_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_POSITION_DENSE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_SHARED_FLAGS_DENSE_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_LINEAR_VIEW_Z_INPUT)
        TEXTURE2D(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_DENSE_INPUT)
        STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_SELECTION_GUIDE_INPUT_OUTPUT)
        RW_STRUCTURED_BUFFER(RTXDI_REUSE_BINDING_NEIGHBOR_CACHE_INPUT_OUTPUT)
        // Unequal spatial and disocclusion sample counts read the confidence that temporal reuse writes.
        RW_TEXTURE2D_READONLY(RTXDI_REUSE_BINDING_REPROJECTION_CONFIDENCE_OUTPUT)
      END_PARAMETER()
    };

    class RTXDIComputeGradientsShader : public ManagedShader {
      SHADER_SOURCE(RTXDIComputeGradientsShader, VK_SHADER_STAGE_COMPUTE_BIT, rtxdi_compute_gradients)

      BINDLESS_ENABLED()

      PUSH_CONSTANTS(ComputeGradientsArgs)

      BEGIN_PARAMETER()
      RTXDI_COMPUTE_GRADIENTS_BINDINGS
      END_PARAMETER()
    };

    PREWARM_SHADER_PIPELINE(RTXDIComputeGradientsShader);

    class RTXDIFilterGradientsShader : public ManagedShader {
      SHADER_SOURCE(RTXDIFilterGradientsShader, VK_SHADER_STAGE_COMPUTE_BIT, rtxdi_filter_gradients)

      PUSH_CONSTANTS(FilterGradientsArgs)

      BEGIN_PARAMETER()
      RTXDI_FILTER_GRADIENTS_BINDINGS
      END_PARAMETER()
    };

    PREWARM_SHADER_PIPELINE(RTXDIFilterGradientsShader);

    class RTXDIComputeConfidenceShader : public ManagedShader {
      SHADER_SOURCE(RTXDIComputeConfidenceShader, VK_SHADER_STAGE_COMPUTE_BIT, rtxdi_compute_confidence)

      PUSH_CONSTANTS(ComputeConfidenceArgs)

      BEGIN_PARAMETER()
      RTXDI_COMPUTE_CONFIDENCE_BINDINGS
      END_PARAMETER()
    };

    PREWARM_SHADER_PIPELINE(RTXDIComputeConfidenceShader);

    Rc<DxvkShader> getRtxdiInitialSamplingShader(bool usePortalShaderVariants) {
      if (usePortalShaderVariants) {
        return RTXDIInitialSamplingShader::getShader();
      }

      return GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, RTXDIInitialSamplingShader, rtxdi_initial_sampling_no_portals);
    }

    Rc<DxvkShader> getRtxdiTemporalReuseShader(bool usePortalShaderVariants) {
      if (usePortalShaderVariants) {
        return RTXDITemporalReuseShader::getShader();
      }

      return GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, RTXDITemporalReuseShader, rtxdi_temporal_reuse_no_portals);
    }

    bool useRtxdiSpatialBsdfDetailShaderVariant(const Resources::RaytracingOutput& rtOutput) {
      return rtOutput.m_raytraceArgs.enableEnhanceBSDFDetail &&
             rtOutput.m_raytraceArgs.enhanceBSDFDirectLightPower > 0.f;
    }

    Rc<DxvkShader> getRtxdiSpatialReuseShader(bool usePortalShaderVariants, bool useBsdfDetailShaderVariant) {
      if (usePortalShaderVariants) {
        return useBsdfDetailShaderVariant
          ? RTXDISpatialReuseShader::getShader()
          : GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, RTXDISpatialReuseShader, rtxdi_spatial_reuse_no_bsdf_detail);
      }

      return useBsdfDetailShaderVariant
        ? GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, RTXDISpatialReuseShader, rtxdi_spatial_reuse_no_portals)
        : GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, RTXDISpatialReuseShader, rtxdi_spatial_reuse_no_portals_no_bsdf_detail);
    }

    Rc<DxvkShader> getRtxdiTemporalSelectionShader(bool usePortalShaderVariants) {
      if (usePortalShaderVariants) {
        return RTXDITemporalSelectionShader::getShader();
      }

      return GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, RTXDITemporalSelectionShader, rtxdi_temporal_select_no_portals);
    }

    Rc<DxvkShader> getRtxdiSpatialSelectionShader(bool usePortalShaderVariants) {
      if (usePortalShaderVariants) {
        return RTXDISpatialSelectionShader::getShader();
      }

      return GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, RTXDISpatialSelectionShader, rtxdi_spatial_select_no_portals);
    }

    struct RTXDIReuseShaderVariantPrewarmer {
      RTXDIReuseShaderVariantPrewarmer() {
        AutoShaderPipelinePrewarmer::registerComputeShaderForPrewarm([] {
          return getRtxdiInitialSamplingShader(false);
        });

        AutoShaderPipelinePrewarmer::registerComputeShaderForPrewarm([] {
          return getRtxdiTemporalReuseShader(false);
        });

        AutoShaderPipelinePrewarmer::registerComputeShaderForPrewarm([] {
          return getRtxdiSpatialReuseShader(false, true);
        });

        AutoShaderPipelinePrewarmer::registerComputeShaderForPrewarm([] {
          return getRtxdiSpatialReuseShader(true, false);
        });

        AutoShaderPipelinePrewarmer::registerComputeShaderForPrewarm([] {
          return getRtxdiSpatialReuseShader(false, false);
        });

        // Selection passes only run with sparse rendering.
        AutoShaderPipelinePrewarmer::registerComputeShaderForPrewarm([] {
          for (const bool portals : { true, false }) {
            if (RtxOptions::Shader::prewarmAllVariants() || (SparseRendering::isEnabledByOptions() && portals == useRtxdiPortalShaderVariants())) {
              getRtxdiTemporalSelectionShader(portals);
              getRtxdiSpatialSelectionShader(portals);
            }
          }

          // The prewarmer needs a shader to return, and the lambdas above already prewarm this one.
          return getRtxdiTemporalReuseShader(false);
        });
      }
    };

    RTXDIReuseShaderVariantPrewarmer s_rtxdiReuseShaderVariantPrewarmer;
  }

  DxvkRtxdiRayQuery::DxvkRtxdiRayQuery(DxvkDevice* device) {
  }

  uint32_t DxvkRtxdiRayQuery::getSparseTemporalNeighborCandidateCount() {
    const uint32_t count = sparseTemporalNeighborCandidateCount();
    return count ? count : sparseNeighborCandidateCount();
  }

  uint32_t DxvkRtxdiRayQuery::getSparseSpatialNeighborCandidateCount() {
    const uint32_t count = sparseSpatialNeighborCandidateCount();
    return count ? count : sparseNeighborCandidateCount();
  }

  void DxvkRtxdiRayQuery::showImguiSettings() {
    RemixGui::SliderInt("Initial Sample Count", &initialSampleCountObject(), 1, 64);
    RemixGui::Checkbox("Sample Best Lights", &enableBestLightSamplingObject());
    if (enableBestLightSampling()) {
      RemixGui::Checkbox("Jitter Best Light Lookup", &enableBestLightJitterObject());
    }
    RemixGui::Checkbox("Initial Visibility", &enableInitialVisibilityObject());
    RemixGui::Separator();
    RemixGui::Checkbox("Temporal Reuse", &enableTemporalReuseObject());
    if (enableTemporalReuse()) {
      RemixGui::SliderInt("Max History Length", &maxHistoryLengthObject(), 1, 32);
      RemixGui::SliderInt("Permutation Sampling on Nth Frame", &permutationSamplingNthFrameObject(), 0, 8);
      RemixGui::Checkbox("Temporal Bias Correction", &enableTemporalBiasCorrectionObject());
      RemixGui::Checkbox("Discard Enlarged Pixels", &enableDiscardEnlargedPixelsObject());
    }
    RemixGui::Separator();
    RemixGui::Checkbox("Spatial Reuse", &enableSpatialReuseObject());
    if (SparseRendering::isEnabledByOptions()) {
      RemixGui::SliderInt("Shared Neighbor Candidates", &sparseNeighborCandidateCountObject(), 1, 128);
      RemixGui::SliderInt("Temporal Candidates (0: Shared)", &sparseTemporalNeighborCandidateCountObject(), 0, 128);
      RemixGui::SliderInt("Spatial Candidates (0: Shared)", &sparseSpatialNeighborCandidateCountObject(), 0, 128);
      RemixGui::SliderFloat("Spatial Neighbor Search Radius", &sparseSpatialNeighborSearchRadiusObject(), 1.f, 128.f);
      RemixGui::SliderFloat("Temporal Neighbor Search Radius", &sparseTemporalNeighborSearchRadiusObject(), 1.f, 128.f);
    }
    if (enableSpatialReuse()) {
      RemixGui::SliderInt("Spatial Sample Count", &spatialSamplesObject(), 1, 16);
      RemixGui::SliderInt("Disocclusion Sample Count", &disocclusionSamplesObject(), 1, 16);
      RemixGui::SliderInt("Disocclusion Frames", &disocclusionFramesObject(), 0, 16);
    }
    RemixGui::Checkbox("Ray Traced Bias Correction", &enableRayTracedBiasCorrectionObject());
    RemixGui::Separator();
    RemixGui::Checkbox("Discard Invisible Samples", &enableDiscardInvisibleSamplesObject());
    RemixGui::Checkbox("Indirect Sample Stealing", &enableSampleStealingObject());
    RemixGui::Checkbox("Steal Boundary Samples When Outside Of Screen", &stealBoundaryPixelSamplesWhenOutsideOfScreenObject());
    RemixGui::Checkbox("Cross Portal Light", &enableCrossPortalLightObject());
    RemixGui::Checkbox("Compute Denoiser Gradient", &enableDenoiserGradientObject());
    RemixGui::Checkbox("Compute Denoiser Confidence", &enableDenoiserConfidenceObject());

    if (enableDenoiserConfidence() && RemixGui::CollapsingHeader("Confidence Settings"))
    {
      ImGui::Indent();
      RemixGui::SliderFloat("History Length", &confidenceHistoryLengthObject(), 0.f, 16.f);
      RemixGui::SliderFloat("Gradient Power", &confidenceGradientPowerObject(), 1.f, 16.f);
      RemixGui::SliderFloat("Gradient Scale", &confidenceGradientScaleObject(), 0.f, 16.f);
      RemixGui::SliderInt("Gradient Filter Passes", &gradientFilterPassesObject(), 0, 6);
      RemixGui::SliderFloat("Filter HitDist Sensitivity", &gradientHitDistanceSensitivityObject(), 0.f, 50.f);
      RemixGui::SliderFloat("Minimum Confidence", &minimumConfidenceObject(), 0.f, 1.f);
      RemixGui::SliderFloat("Confidence HitDist Sensitivity", &confidenceHitDistanceSensitivityObject(), 0.f, 10000.f);
      ImGui::Unindent();
    }
  }

  void DxvkRtxdiRayQuery::setRaytraceArgs(Resources::RaytracingOutput& rtOutput) const {
    // ToDo should pass the rayTrace args directly like in the other cases...
    // ToDo add a struct for RTXDI within raytraceArgs and retain same names for options & refs in code. These diffs make it much more hard to look for ref in code...
    rtOutput.m_raytraceArgs.enableRtxdiCrossPortalLight = enableCrossPortalLight() && useRtxdiPortalShaderVariants();
    rtOutput.m_raytraceArgs.enableRtxdiInitialVisibility = enableInitialVisibility();
    rtOutput.m_raytraceArgs.enableRtxdiPermutationSampling = permutationSamplingNthFrame() > 0 && (rtOutput.m_raytraceArgs.frameIdx % permutationSamplingNthFrame()) == 0;
    rtOutput.m_raytraceArgs.enableRtxdiRayTracedBiasCorrection = enableRayTracedBiasCorrection();
    rtOutput.m_raytraceArgs.enableRtxdiSampleStealing = enableSampleStealing();
    rtOutput.m_raytraceArgs.enableRtxdiStealBoundaryPixelSamplesWhenOutsideOfScreen = stealBoundaryPixelSamplesWhenOutsideOfScreen();
    rtOutput.m_raytraceArgs.enableRtxdiSpatialReuse = enableSpatialReuse();
    rtOutput.m_raytraceArgs.enableRtxdiTemporalBiasCorrection = enableTemporalBiasCorrection();
    rtOutput.m_raytraceArgs.enableRtxdiTemporalReuse = enableTemporalReuse();
    rtOutput.m_raytraceArgs.enableRtxdiDiscardInvisibleSamples = enableDiscardInvisibleSamples();
    rtOutput.m_raytraceArgs.enableRtxdiDiscardEnlargedPixels= enableDiscardEnlargedPixels();
    rtOutput.m_raytraceArgs.rtxdiDisocclusionSamples = disocclusionSamples();
    rtOutput.m_raytraceArgs.rtxdiDisocclusionFrames = float(disocclusionFrames());
    rtOutput.m_raytraceArgs.rtxdiSpatialSamples = spatialSamples();
    rtOutput.m_raytraceArgs.rtxdiMaxHistoryLength = maxHistoryLength();

    // The sparse spatial selection cache holds at most four neighbors per active pixel.
    if (rtOutput.m_raytraceArgs.sparseRenderingArgs.mode != SparseRenderingMode::Off) {
      rtOutput.m_raytraceArgs.rtxdiSpatialSamples = std::min(spatialSamples(), kMaxSparseSpatialSamples);
      rtOutput.m_raytraceArgs.rtxdiDisocclusionSamples = std::min(disocclusionSamples(), kMaxSparseSpatialSamples);
    }

    // Note: best light sampling uses data written into the RtxdiBestLights texture by the confidence pass on the previous frame.
    // We need to make sure that the data is there and valid: light indices from more than one frame ago are not mappable to the current frame.
    const bool isRtxdiBestLightsValid = rtOutput.m_downscaled.rtxdiBestLights.matchesWriteFrameIdx(rtOutput.m_raytraceArgs.frameIdx - 1);

    rtOutput.m_raytraceArgs.enableRtxdiBestLightSampling = enableBestLightSampling() && isRtxdiBestLightsValid;
    rtOutput.m_raytraceArgs.enableRtxdiBestLightJitter = enableBestLightJitter();
    // Note: initialSamples is not written here, it's used in LightManager::setRaytraceArgs
    // to derive the per-light-type sample counts
  }

  bool DxvkRtxdiRayQuery::getEnableDenoiserGradient(RtxContext& ctx) const {
    if (!enableDenoiserGradient()) {
      return false;
    }

    DxvkRayReconstruction& rayReconstruction = ctx.getCommonObjects()->metaRayReconstruction();
    DxvkReSTIRGIRayQuery& restirGI = ctx.getCommonObjects()->metaReSTIRGIRayQuery();

    const bool isNrdAPrimaryDenoiser = RtxOptions::useDenoiser()
      && !rayReconstruction.useRayReconstruction()
      && !RtxOptions::useDenoiserReferenceMode();

    // Gradients are only used when NRD is a primary denoiser and/or ReSTIR GI is using it
    if (!isNrdAPrimaryDenoiser && !(restirGI.isActive() && restirGI.validateLightingChange())) {
      return false;
    }

    // Gradient calculation is not supported with sparse rendering enabled, so override the enablement to false
    SparseRendering& sparseRendering = ctx.getCommonObjects()->metaSparseRendering();
    if (sparseRendering.isActive()) {
      ONCE(Logger::warn("[RTX] Denoiser Gradient is not supported with Sparse Rendering enabled. Disabling Denoiser Gradient."));
      return false;
    }

    // Without the gradient resources the reservoir buffer keeps a single history page, leaving no previous frame
    // to compare against. They follow the consumers' options, see Resources::needsRtxdiGradientResources.
    if (!ctx.getResourceManager().areRtxdiGradientResourcesAllocated()) {
      return false;
    }

    return true;
  }

  bool DxvkRtxdiRayQuery::getEnableDenoiserConfidence(RtxContext& ctx) const {

    DxvkRayReconstruction& rayReconstruction = ctx.getCommonObjects()->metaRayReconstruction();
    DxvkReSTIRGIRayQuery& restirGI = ctx.getCommonObjects()->metaReSTIRGIRayQuery();

    const bool isNrdAPrimaryDenoiser = RtxOptions::useDenoiser()
      && !rayReconstruction.useRayReconstruction()
      && !RtxOptions::useDenoiserReferenceMode();

    // Confidence is only used when NRD is a primary denoiser and in ReSTIR GI
    return (isNrdAPrimaryDenoiser || restirGI.isActive())
        && enableTemporalReuse() && getEnableDenoiserGradient(ctx) && enableDenoiserConfidence();
  }

  void DxvkRtxdiRayQuery::dispatch(RtxContext* ctx, const Resources::RaytracingOutput& rtOutput) {
    ScopedGpuProfileZone(ctx, "RTXDI");

    if (!RtxOptions::useRTXDI()) {
      m_neighborCache = nullptr;
      m_spatialNeighborCache = nullptr;
      m_neighborGuide = nullptr;
      return;
    }

    const uint32_t frameIdx = ctx->getDevice()->getCurrentFrameId();

    const auto& numRaysExtent = rtOutput.m_downscaled.compositeOutputExtent;
    VkExtent3D workgroups = util::computeBlockCount(numRaysExtent,
      VkExtent3D{ COMPACT_ACTIVE_PIXELS_CONSUMER_GROUP_SIZE_X, COMPACT_ACTIVE_PIXELS_CONSUMER_GROUP_SIZE_Y, 1 });
    const bool usePortalShaderVariants = useRtxdiPortalShaderVariants();

    const uint32_t cacheCapacity = ctx->getCommonObjects()->getResources().getCompactedStorageCapacity();
    const VkDeviceSize cacheSize = VkDeviceSize(std::max(1u, cacheCapacity)) * kMaxSparseSpatialSamples * sizeof(uint32_t);
    const VkDeviceSize guideSize = VkDeviceSize(std::max(1u, cacheCapacity)) * 4 * sizeof(uint32_t);
    const bool useSelectionPrepass = rtOutput.m_raytraceArgs.enableRtxdiSpatialReuse &&
      rtOutput.m_raytraceArgs.sparseRenderingArgs.mode != SparseRenderingMode::Off;
    const bool useTemporalSelectionPrepass = rtOutput.m_raytraceArgs.enableRtxdiTemporalReuse &&
      rtOutput.m_raytraceArgs.rtxdiMaxHistoryLength > 0 &&
      rtOutput.m_raytraceArgs.sparseRenderingArgs.mode != SparseRenderingMode::Off;
    const auto updateSelectionBuffer = [&](Rc<DxvkBuffer>& buffer, bool enable, VkDeviceSize size, const char* name) {
      if (!enable) {
        buffer = nullptr;
      } else if (buffer == nullptr || buffer->info().size != size) {
        DxvkBufferCreateInfo info = {};
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        info.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        info.access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        info.size = size;
        buffer = ctx->getDevice()->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, name);
      }
    };
    updateSelectionBuffer(m_neighborCache, useTemporalSelectionPrepass, cacheSize, "RTXDI Neighbor Cache");
    updateSelectionBuffer(m_spatialNeighborCache, useSelectionPrepass, cacheSize, "RTXDI Spatial Neighbor Cache");
    updateSelectionBuffer(m_neighborGuide, useSelectionPrepass, guideSize, "RTXDI Neighbor Selection Guide");

    ctx->bindCommonRayTracingResources(rtOutput);
    
    {
      ctx->setFramePassStage(RtxFramePassStage::RTXDI_InitialTemporalReuse);

      // Inputs
     
      // Note: Primary buffers bound as these exhibit coherency for RTXDI and denoising.
     ctx->bindResourceView(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_INPUT, rtOutput.m_downscaled.primaryWorldShadingNormal.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_PERCEPTUAL_ROUGHNESS_INPUT, rtOutput.m_downscaled.primaryPerceptualRoughness.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_HIT_DISTANCE_INPUT, rtOutput.m_downscaled.primaryHitDistance.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_ALBEDO_INPUT, rtOutput.m_downscaled.primaryAlbedo.view, nullptr);
      // Note: Texture contains Base Reflectivity here (due to being before the demodulate pass)
      ctx->bindResourceView(RTXDI_REUSE_BINDING_BASE_REFLECTIVITY_INPUT, rtOutput.m_downscaled.primaryBaseReflectivity.view(Resources::AccessType::Read), nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_WORLD_POSITION_INPUT, rtOutput.getCompactedPrimaryWorldPositionWorldTriangleNormal().view(Resources::AccessType::Read), nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_PREV_WORLD_POSITION_INPUT, rtOutput.getPreviousPrimaryWorldPositionWorldTriangleNormal().view(Resources::AccessType::Read, rtOutput.getPreviousPrimaryWorldPositionWorldTriangleNormal().matchesWriteFrameIdx(frameIdx - 1)), nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_WS_MVEC_INPUT, rtOutput.m_downscaled.primaryVirtualMotionVector.view(Resources::AccessType::Read), nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SS_MVEC_INPUT, rtOutput.m_downscaled.primaryScreenSpaceMotionVector.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_VIEW_DIRECTION_INPUT, rtOutput.m_downscaled.primaryViewDirection.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_CONE_RADIUS_INPUT, rtOutput.m_downscaled.primaryConeRadius.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_POSITION_ERROR_INPUT, rtOutput.m_downscaled.primaryPositionError.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SHARED_SURFACE_INDEX_INPUT, rtOutput.m_downscaled.sharedSurfaceIndex.view(Resources::AccessType::Read), nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SUBSURFACE_DATA_INPUT, rtOutput.m_downscaled.sharedSubsurfaceData.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SUBSURFACE_DIFFUSION_PROFILE_DATA_INPUT, rtOutput.m_downscaled.sharedSubsurfaceDiffusionProfileData.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SHARED_TERMINATOR_FIX_INPUT, rtOutput.getCurrentSharedTerminatorFix().view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SHARED_TERMINATOR_FIX_PREVIOUS_INPUT, rtOutput.getPreviousSharedTerminatorFix().view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SHARED_FLAGS_INPUT, rtOutput.m_downscaled.sharedFlags.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_BEST_LIGHTS_INPUT, rtOutput.m_downscaled.rtxdiBestLights.view(Resources::AccessType::Read, rtOutput.m_raytraceArgs.enableRtxdiBestLightSampling) , nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_COMPACTED_PIXEL_INDICES_INPUT, rtOutput.m_sparseRenderingCompactedPixelIndices.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_TILE_ACTIVE_COUNTS_INPUT, rtOutput.m_sparseRenderingTileActiveCounts.view, nullptr);
      ctx->bindResourceBuffer(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COORDS_INPUT, optionalBufferSlice(rtOutput.m_sparseRenderingActivePixelCoords));
      ctx->bindResourceBuffer(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COUNT_INPUT, optionalBufferSlice(rtOutput.m_sparseRenderingActivePixelCount));
      ctx->bindResourceView(RTXDI_REUSE_BINDING_PREVIOUS_TILE_ACTIVE_COUNTS_INPUT, rtOutput.m_sparseRenderingPreviousTileActiveCounts.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_PREVIOUS_COMPACTED_PIXEL_INDICES_INPUT, rtOutput.m_sparseRenderingPreviousCompactedPixelIndices.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_BLOCK_RANK_OFFSETS_INPUT, rtOutput.m_sparseRenderingBlockRankOffsets.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_PREVIOUS_BLOCK_RANK_OFFSETS_INPUT, rtOutput.m_sparseRenderingPreviousBlockRankOffsets.view, nullptr);

      // Spatial reuse rebuilds inactive neighbors from these. See RAB_GetInactiveGBufferSurface.
      const bool compactedGBuffer = rtOutput.m_raytraceArgs.sparseRenderingArgs.mode != SparseRenderingMode::Off;
      ctx->bindResourceView(RTXDI_REUSE_BINDING_WORLD_POSITION_DENSE_INPUT, rtOutput.getCurrentPrimaryWorldPositionWorldTriangleNormal().view(Resources::AccessType::Read), nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SHARED_FLAGS_DENSE_INPUT,
        compactedGBuffer
          ? rtOutput.m_downscaled.sharedFlagsDense.view(Resources::AccessType::Read)
          : nullptr, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_LINEAR_VIEW_Z_INPUT, rtOutput.m_downscaled.primaryLinearViewZ.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_DENSE_INPUT,
        compactedGBuffer
          ? rtOutput.m_downscaled.primaryWorldShadingNormalDense.view
          : nullptr, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_ALBEDO_DENSE_INPUT,
        compactedGBuffer
          ? rtOutput.m_downscaled.primaryAlbedoDLSSRR.view
          : nullptr, nullptr);

      // Inputs / Outputs

      // Initial sampling writes the scratch page before temporal reuse reads the history, so this takes the buffer back.
      ctx->bindResourceBuffer(RTXDI_REUSE_BINDING_RTXDI_RESERVOIR_INPUT_OUTPUT, rtOutput.m_downscaled.rtxdiReservoirBuffer.slice(Resources::AccessType::Write));
      ctx->bindResourceView(RTXDI_REUSE_BINDING_LAST_GBUFFER_INPUT_OUTPUT, rtOutput.m_downscaled.gbufferLast.view, nullptr);

      // Outputs

      ctx->bindResourceView(RTXDI_REUSE_BINDING_REPROJECTION_CONFIDENCE_OUTPUT, rtOutput.m_downscaled.reprojectionConfidence.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_BSDF_FACTOR_OUTPUT, rtOutput.m_downscaled.bsdfFactor.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_TEMPORAL_POSITION_OUTPUT,
        rtOutput.m_downscaled.primaryRtxdiTemporalPosition.empty()
          ? nullptr
          : rtOutput.m_downscaled.primaryRtxdiTemporalPosition.view(Resources::AccessType::Write), nullptr);

      {
        ScopedGpuProfileZone(ctx, "RTXDI Initial Sampling");
        ctx->bindResourceBuffer(RTXDI_REUSE_BINDING_SELECTION_GUIDE_INPUT_OUTPUT, optionalBufferSlice(m_neighborGuide));
        ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, getRtxdiInitialSamplingShader(usePortalShaderVariants));
        SparseRendering::dispatchCompactedConsumer(*ctx, rtOutput, workgroups);
      }

      {
        ScopedGpuProfileZone(ctx, "RTXDI Temporal Reuse");
        ctx->bindResourceBuffer(RTXDI_REUSE_BINDING_NEIGHBOR_CACHE_INPUT_OUTPUT,
          optionalBufferSlice(m_neighborCache));
        if (useTemporalSelectionPrepass) {
          ScopedGpuProfileZone(ctx, "RTXDI Temporal Neighbor Selection");
          ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, getRtxdiTemporalSelectionShader(usePortalShaderVariants));
          SparseRendering::dispatchCompactedConsumer(*ctx, rtOutput, workgroups);
        }
        ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, getRtxdiTemporalReuseShader(usePortalShaderVariants));
        SparseRendering::dispatchCompactedConsumer(*ctx, rtOutput, workgroups);
      }
    }

    {
      ScopedGpuProfileZone(ctx, "RTXDI Spatial Reuse");
      ctx->setFramePassStage(RtxFramePassStage::RTXDI_SpatialReuse);

      // Inputs

      // Note: Primary buffers bound as these exhibit coherency for RTXDI and denoising.
      ctx->bindResourceView(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_INPUT, rtOutput.m_downscaled.primaryWorldShadingNormal.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_PERCEPTUAL_ROUGHNESS_INPUT, rtOutput.m_downscaled.primaryPerceptualRoughness.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_HIT_DISTANCE_INPUT, rtOutput.m_downscaled.primaryHitDistance.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_ALBEDO_INPUT, rtOutput.m_downscaled.primaryAlbedo.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_BASE_REFLECTIVITY_INPUT, rtOutput.m_downscaled.primaryBaseReflectivity.view(Resources::AccessType::Read), nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_WORLD_POSITION_INPUT, rtOutput.getCompactedPrimaryWorldPositionWorldTriangleNormal().view(Resources::AccessType::Read), nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_PREV_WORLD_POSITION_INPUT, rtOutput.getPreviousPrimaryWorldPositionWorldTriangleNormal().view(Resources::AccessType::Read, rtOutput.getPreviousPrimaryWorldPositionWorldTriangleNormal().matchesWriteFrameIdx(frameIdx - 1)), nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_WS_MVEC_INPUT, rtOutput.m_downscaled.primaryVirtualMotionVector.view(Resources::AccessType::Read), nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SS_MVEC_INPUT, rtOutput.m_downscaled.primaryScreenSpaceMotionVector.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_VIEW_DIRECTION_INPUT, rtOutput.m_downscaled.primaryViewDirection.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_CONE_RADIUS_INPUT, rtOutput.m_downscaled.primaryConeRadius.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_POSITION_ERROR_INPUT, rtOutput.m_downscaled.primaryPositionError.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SHARED_SURFACE_INDEX_INPUT, rtOutput.m_downscaled.sharedSurfaceIndex.view(Resources::AccessType::Read), nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SUBSURFACE_DATA_INPUT, rtOutput.m_downscaled.sharedSubsurfaceData.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SUBSURFACE_DIFFUSION_PROFILE_DATA_INPUT, rtOutput.m_downscaled.sharedSubsurfaceDiffusionProfileData.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SHARED_TERMINATOR_FIX_INPUT, rtOutput.getCurrentSharedTerminatorFix().view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SHARED_TERMINATOR_FIX_PREVIOUS_INPUT, rtOutput.getPreviousSharedTerminatorFix().view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SHARED_FLAGS_INPUT, rtOutput.m_downscaled.sharedFlags.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_COMPACTED_PIXEL_INDICES_INPUT, rtOutput.m_sparseRenderingCompactedPixelIndices.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_TILE_ACTIVE_COUNTS_INPUT, rtOutput.m_sparseRenderingTileActiveCounts.view, nullptr);
      ctx->bindResourceBuffer(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COORDS_INPUT, optionalBufferSlice(rtOutput.m_sparseRenderingActivePixelCoords));
      ctx->bindResourceBuffer(RTXDI_REUSE_BINDING_ACTIVE_PIXEL_COUNT_INPUT, optionalBufferSlice(rtOutput.m_sparseRenderingActivePixelCount));
      ctx->bindResourceView(RTXDI_REUSE_BINDING_PREVIOUS_TILE_ACTIVE_COUNTS_INPUT, rtOutput.m_sparseRenderingPreviousTileActiveCounts.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_PREVIOUS_COMPACTED_PIXEL_INDICES_INPUT, rtOutput.m_sparseRenderingPreviousCompactedPixelIndices.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_BLOCK_RANK_OFFSETS_INPUT, rtOutput.m_sparseRenderingBlockRankOffsets.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_PREVIOUS_BLOCK_RANK_OFFSETS_INPUT, rtOutput.m_sparseRenderingPreviousBlockRankOffsets.view, nullptr);

      // Spatial reuse rebuilds inactive neighbors from these. See RAB_GetInactiveGBufferSurface.
      const bool compactedGBuffer = rtOutput.m_raytraceArgs.sparseRenderingArgs.mode != SparseRenderingMode::Off;
      ctx->bindResourceView(RTXDI_REUSE_BINDING_WORLD_POSITION_DENSE_INPUT, rtOutput.getCurrentPrimaryWorldPositionWorldTriangleNormal().view(Resources::AccessType::Read), nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_SHARED_FLAGS_DENSE_INPUT,
        compactedGBuffer
          ? rtOutput.m_downscaled.sharedFlagsDense.view(Resources::AccessType::Read)
          : nullptr, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_LINEAR_VIEW_Z_INPUT, rtOutput.m_downscaled.primaryLinearViewZ.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_WORLD_SHADING_NORMAL_DENSE_INPUT,
        compactedGBuffer
          ? rtOutput.m_downscaled.primaryWorldShadingNormalDense.view
          : nullptr, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_ALBEDO_DENSE_INPUT,
        compactedGBuffer
          ? rtOutput.m_downscaled.primaryAlbedoDLSSRR.view
          : nullptr, nullptr);

      // Inputs / Outputs

      ctx->bindResourceBuffer(RTXDI_REUSE_BINDING_RTXDI_RESERVOIR_INPUT_OUTPUT, rtOutput.m_downscaled.rtxdiReservoirBuffer.slice(Resources::AccessType::ReadWrite));
      ctx->bindResourceView(RTXDI_REUSE_BINDING_LAST_GBUFFER_INPUT_OUTPUT, rtOutput.m_downscaled.gbufferLast.view, nullptr);

      // Outputs

      ctx->bindResourceView(RTXDI_REUSE_BINDING_REPROJECTION_CONFIDENCE_OUTPUT, rtOutput.m_downscaled.reprojectionConfidence.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_BSDF_FACTOR_OUTPUT, rtOutput.m_downscaled.bsdfFactor.view, nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_TEMPORAL_POSITION_OUTPUT,
        rtOutput.m_downscaled.primaryRtxdiTemporalPosition.empty()
          ? nullptr
          : rtOutput.m_downscaled.primaryRtxdiTemporalPosition.view(Resources::AccessType::Write), nullptr);
      ctx->bindResourceView(RTXDI_REUSE_BINDING_BEST_LIGHTS_INPUT, rtOutput.m_downscaled.rtxdiBestLights.view(Resources::AccessType::Read, rtOutput.m_raytraceArgs.enableRtxdiBestLightSampling), nullptr);

      ctx->bindResourceBuffer(RTXDI_REUSE_BINDING_SELECTION_GUIDE_INPUT_OUTPUT, optionalBufferSlice(m_neighborGuide));
      // Its own cache keeps spatial selection from waiting for temporal reuse, which reads the temporal cache.
      ctx->bindResourceBuffer(RTXDI_REUSE_BINDING_NEIGHBOR_CACHE_INPUT_OUTPUT,
        optionalBufferSlice(m_spatialNeighborCache));
      if (useSelectionPrepass) {
        ScopedGpuProfileZone(ctx, "RTXDI Spatial Neighbor Selection");
        // Equal sample counts skip the confidence read, so the confidence that temporal reuse writes stays unbound.
        const bool readsConfidence = rtOutput.m_raytraceArgs.rtxdiSpatialSamples != rtOutput.m_raytraceArgs.rtxdiDisocclusionSamples;
        ctx->bindResourceView(RTXDI_REUSE_BINDING_REPROJECTION_CONFIDENCE_OUTPUT,
          readsConfidence ? rtOutput.m_downscaled.reprojectionConfidence.view : nullptr, nullptr);
        ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, getRtxdiSpatialSelectionShader(usePortalShaderVariants));
        SparseRendering::dispatchCompactedConsumer(*ctx, rtOutput, workgroups);
        ctx->bindResourceView(RTXDI_REUSE_BINDING_REPROJECTION_CONFIDENCE_OUTPUT, rtOutput.m_downscaled.reprojectionConfidence.view, nullptr);
      }
      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, getRtxdiSpatialReuseShader(
        usePortalShaderVariants,
        useRtxdiSpatialBsdfDetailShaderVariant(rtOutput)));
      SparseRendering::dispatchCompactedConsumer(*ctx, rtOutput, workgroups);
    }
  }

  void DxvkRtxdiRayQuery::dispatchGradient(RtxContext* ctx, const Resources::RaytracingOutput& rtOutput) {

    if (!RtxOptions::useRTXDI()) {
      return;
    }

    // The pass produces two outputs: gradients (for denoiser confidence) and best-lights (for initial sampling /
    // temporal reuse). Skip the dispatch entirely if neither consumer is active.
    if (!getEnableDenoiserGradient(*ctx) && !enableBestLightSampling()) {
      return;
    }

    const uint32_t frameIdx = ctx->getDevice()->getCurrentFrameId(); 
    VkExtent3D numThreads = rtOutput.m_downscaled.compositeOutputExtent;
    VkExtent3D workgroups = util::computeBlockCount(numThreads, VkExtent3D { 16 * RTXDI_GRAD_FACTOR, 8 * RTXDI_GRAD_FACTOR, 1 });

    ctx->bindCommonRayTracingResources(rtOutput);

    ctx->setPushConstantBank(DxvkPushConstantBank::RTX);

    {
      ScopedGpuProfileZone(ctx, "Compute Gradients");
      ctx->setFramePassStage(RtxFramePassStage::RTXDI_ComputeGradients);
      
      // Inputs

      ctx->bindResourceBuffer(RTXDI_COMPUTE_GRADIENTS_BINDING_RTXDI_RESERVOIR, rtOutput.m_downscaled.rtxdiReservoirBuffer.slice(Resources::AccessType::Read));
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_COMPACTED_PIXEL_INDICES_INPUT, rtOutput.m_sparseRenderingCompactedPixelIndices.view, nullptr);
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_TILE_ACTIVE_COUNTS_INPUT, rtOutput.m_sparseRenderingTileActiveCounts.view, nullptr);
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_PREVIOUS_COMPACTED_PIXEL_INDICES_INPUT, rtOutput.m_sparseRenderingPreviousCompactedPixelIndices.view, nullptr);
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_PREVIOUS_TILE_ACTIVE_COUNTS_INPUT, rtOutput.m_sparseRenderingPreviousTileActiveCounts.view, nullptr);
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_CURRENT_WORLD_POSITION_INPUT, rtOutput.getCurrentPrimaryWorldPositionWorldTriangleNormal().view(Resources::AccessType::Read), nullptr);
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_PREVIOUS_WORLD_POSITION_INPUT, rtOutput.getPreviousPrimaryWorldPositionWorldTriangleNormal().view(Resources::AccessType::Read, rtOutput.getPreviousPrimaryWorldPositionWorldTriangleNormal().matchesWriteFrameIdx(frameIdx - 1)), nullptr);
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_CONE_RADIUS_INPUT, rtOutput.m_downscaled.primaryConeRadius.view, nullptr);
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_MVEC_INPUT, rtOutput.m_downscaled.primaryVirtualMotionVector.view(Resources::AccessType::Read), nullptr);
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_POSITION_ERROR_INPUT, rtOutput.m_downscaled.primaryPositionError.view, nullptr);
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_TEMPORAL_POSITION_INPUT,
        rtOutput.m_downscaled.primaryRtxdiTemporalPosition.empty()
          ? nullptr
          : rtOutput.m_downscaled.primaryRtxdiTemporalPosition.view(Resources::AccessType::Read), nullptr);
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_CURRENT_ILLUMINANCE_INPUT, rtOutput.getCurrentRtxdiIlluminance().view(Resources::AccessType::Read), nullptr);

      const bool isPreviousIlluminanceValid = rtOutput.getPreviousRtxdiIlluminance().matchesWriteFrameIdx(frameIdx - 1);
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_PREVIOUS_ILLUMINANCE_INPUT, rtOutput.getPreviousRtxdiIlluminance().view(Resources::AccessType::Read, isPreviousIlluminanceValid), nullptr);

      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_HIT_DISTANCE_INPUT, rtOutput.m_downscaled.primaryHitDistance.view, nullptr);
      // This pass reads flags at arbitrary pixels, which the compacted SharedFlags cannot serve.
      const bool compactedGBuffer = rtOutput.m_raytraceArgs.sparseRenderingArgs.mode != SparseRenderingMode::Off;
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_SHARED_FLAGS_INPUT,
        compactedGBuffer
          ? rtOutput.m_downscaled.sharedFlagsDense.view(Resources::AccessType::Read)
          : rtOutput.m_downscaled.sharedFlags.view, nullptr);

      // Outputs

      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_GRADIENTS_OUTPUT, rtOutput.m_downscaled.rtxdiGradients.view, nullptr);
      ctx->bindResourceView(RTXDI_COMPUTE_GRADIENTS_BINDING_BEST_LIGHTS_OUTPUT, rtOutput.m_downscaled.rtxdiBestLights.view(Resources::AccessType::Write), nullptr);
      
      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, RTXDIComputeGradientsShader::getShader());

      ComputeGradientsArgs args {};
      args.darknessBias = 1e-4f;
      args.usePreviousIlluminance = isPreviousIlluminanceValid;

      // Check if the gradients are actually used by the runtime.
      // Otherwise only rtxdiBestLights needs to be filled out in the pass
      args.computeGradients = getEnableDenoiserGradient(*ctx);

      ctx->pushConstants(0, sizeof(args), &args);

      ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
    }
  }

  void DxvkRtxdiRayQuery::dispatchConfidence(RtxContext* ctx, const Resources::RaytracingOutput& rtOutput) {
    
    if (!RtxOptions::useRTXDI() ||
        !getEnableDenoiserConfidence(*ctx)) {
      return;
    }

    ScopedGpuProfileZone(ctx, "RTXDI Confidence");

    const uint32_t frameIdx = ctx->getDevice()->getCurrentFrameId(); 
    VkExtent3D numThreads = rtOutput.m_downscaled.compositeOutputExtent;
    VkExtent3D workgroups = util::computeBlockCount(numThreads, VkExtent3D { 16 * RTXDI_GRAD_FACTOR, 8 * RTXDI_GRAD_FACTOR, 1 });

    ctx->bindCommonRayTracingResources(rtOutput);

    ctx->setPushConstantBank(DxvkPushConstantBank::RTX);

    {
      ScopedGpuProfileZone(ctx, "Filter Gradients");
      ctx->setFramePassStage(RtxFramePassStage::RTXDI_FilterGradients);

      ctx->bindResourceView(RTXDI_FILTER_GRADIENTS_BINDING_GRADIENTS_INPUT_OUTPUT, rtOutput.m_downscaled.rtxdiGradients.view, nullptr);

      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, RTXDIFilterGradientsShader::getShader());

      FilterGradientsArgs args {};
      args.gradientImageSize.x = rtOutput.m_downscaled.rtxdiGradients.image->info().extent.width;
      args.gradientImageSize.y = rtOutput.m_downscaled.rtxdiGradients.image->info().extent.height;
      args.hitDistanceSensitivity = gradientHitDistanceSensitivity();

      for (uint32_t passIndex = 0; passIndex < gradientFilterPasses(); ++passIndex) {
        args.passIndex = passIndex;
        ctx->pushConstants(0, sizeof(args), &args);

        ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
      }
    }

    workgroups = util::computeBlockCount(numThreads, VkExtent3D { 16, 8, 1 });

    {
      ScopedGpuProfileZone(ctx, "Compute Confidence");
      ctx->setFramePassStage(RtxFramePassStage::RTXDI_ComputeConfidence);
      
      // Inputs

      ctx->bindResourceView(RTXDI_COMPUTE_CONFIDENCE_BINDING_GRADIENTS_INPUT, rtOutput.m_downscaled.rtxdiGradients.view, nullptr);
      ctx->bindResourceView(RTXDI_COMPUTE_CONFIDENCE_BINDING_MVEC_INPUT, rtOutput.m_downscaled.primaryScreenSpaceMotionVector.view, nullptr);
      ctx->bindResourceView(RTXDI_COMPUTE_CONFIDENCE_BINDING_HIT_DISTANCE_INPUT, rtOutput.m_downscaled.primaryHitDistance.view, nullptr);

      const bool isPreviousConfidenceValid = rtOutput.getPreviousRtxdiConfidence().matchesWriteFrameIdx(frameIdx - 1);
      ctx->bindResourceView(RTXDI_COMPUTE_CONFIDENCE_BINDING_PREVIOUS_CONFIDENCE_INPUT, rtOutput.getPreviousRtxdiConfidence().view(Resources::AccessType::Read, isPreviousConfidenceValid), nullptr);
      
      // Outputs

      ctx->bindResourceView(RTXDI_COMPUTE_CONFIDENCE_BINDING_CURRENT_CONFIDENCE_OUTPUT, rtOutput.getCurrentRtxdiConfidence().view(Resources::AccessType::Write), nullptr);

      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, RTXDIComputeConfidenceShader::getShader());

      ComputeConfidenceArgs args {};
      args.resolution.x = numThreads.width;
      args.resolution.y = numThreads.height;
      args.blendFactor = isPreviousConfidenceValid ? 1.f / (1.f + confidenceHistoryLength()) : 1.f;
      args.gradientPower = confidenceGradientPower();
      args.gradientScale = confidenceGradientScale();
      args.minimumConfidence = minimumConfidence();
      args.inputBufferIndex = gradientFilterPasses() & 1;
      args.hitDistanceSensitivity = gradientHitDistanceSensitivity();
      args.confidenceHitDistanceSensitivity = confidenceHitDistanceSensitivity();
      ctx->pushConstants(0, sizeof(args), &args);
      
      ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
    }
  }

}
