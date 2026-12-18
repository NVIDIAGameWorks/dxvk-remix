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
#include "rtx_pathtracer_gbuffer.h"
#include "dxvk_device.h"
#include "rtx_shader_manager.h"
#include "rtx_options.h"
#include "rtx_neural_radiance_cache.h"
#include "rtx_spatially_hashed_radiance_cache.h"

#include "rtx/pass/common_binding_indices.h"
#include "rtx/pass/gbuffer/gbuffer_binding_indices.h"
#include "rtx/concept/surface_material/surface_material_hitgroup.h"
#include "rtx/utility/debug_view_indices.h"

#include <rtx_shaders/gbuffer_variants.h>
#include <rtx_shaders/gbuffer_rayquery_variants.h>
#include <rtx_shaders/gbuffer_psr_prepare.h>
#include <rtx_shaders/gbuffer_decal_prepare_variants.h>
#include <rtx_shaders/gbuffer_lean_variants.h>

#include <rtx_shaders/gbuffer_miss.h>
#include <rtx_shaders/gbuffer_nrc_miss.h>
#include <rtx_shaders/gbuffer_sharc_miss.h>
#include <rtx_shaders/gbuffer_psr_miss.h>
#include <rtx_shaders/gbuffer_psr_nrc_miss.h>
#include <rtx_shaders/gbuffer_psr_sharc_miss.h>

#include <rtx_shaders/gbuffer_material_opaque_translucent_closesthit.h>
#include <rtx_shaders/gbuffer_material_rayPortal_closesthit.h>
#include <rtx_shaders/gbuffer_nrc_material_opaque_translucent_closesthit.h>
#include <rtx_shaders/gbuffer_nrc_material_rayPortal_closesthit.h>
#include <rtx_shaders/gbuffer_sharc_material_opaque_translucent_closesthit.h>
#include <rtx_shaders/gbuffer_sharc_material_rayPortal_closesthit.h>
#include <rtx_shaders/gbuffer_psr_material_opaque_translucent_closesthit.h>
#include <rtx_shaders/gbuffer_psr_material_rayPortal_closesthit.h>
#include <rtx_shaders/gbuffer_psr_nrc_material_opaque_translucent_closesthit.h>
#include <rtx_shaders/gbuffer_psr_nrc_material_rayPortal_closesthit.h>
#include <rtx_shaders/gbuffer_psr_sharc_material_opaque_translucent_closesthit.h>
#include <rtx_shaders/gbuffer_psr_sharc_material_rayPortal_closesthit.h>

#include <rtx_shaders/gbuffer_miss_wboit.h>
#include <rtx_shaders/gbuffer_nrc_miss_wboit.h>
#include <rtx_shaders/gbuffer_sharc_miss_wboit.h>
#include <rtx_shaders/gbuffer_psr_miss_wboit.h>
#include <rtx_shaders/gbuffer_psr_nrc_miss_wboit.h>
#include <rtx_shaders/gbuffer_psr_sharc_miss_wboit.h>

#include <rtx_shaders/gbuffer_material_opaque_translucent_closesthit_wboit.h>
#include <rtx_shaders/gbuffer_material_rayPortal_closesthit_wboit.h>
#include <rtx_shaders/gbuffer_nrc_material_opaque_translucent_closesthit_wboit.h>
#include <rtx_shaders/gbuffer_nrc_material_rayPortal_closesthit_wboit.h>
#include <rtx_shaders/gbuffer_sharc_material_opaque_translucent_closesthit_wboit.h>
#include <rtx_shaders/gbuffer_sharc_material_rayPortal_closesthit_wboit.h>
#include <rtx_shaders/gbuffer_psr_material_opaque_translucent_closesthit_wboit.h>
#include <rtx_shaders/gbuffer_psr_material_rayPortal_closesthit_wboit.h>
#include <rtx_shaders/gbuffer_psr_nrc_material_opaque_translucent_closesthit_wboit.h>
#include <rtx_shaders/gbuffer_psr_nrc_material_rayPortal_closesthit_wboit.h>
#include <rtx_shaders/gbuffer_psr_sharc_material_opaque_translucent_closesthit_wboit.h>
#include <rtx_shaders/gbuffer_psr_sharc_material_rayPortal_closesthit_wboit.h>

#include "dxvk_scoped_annotation.h"
#include "rtx_context.h"
#include "rtx_opacity_micromap_manager.h"
#include "rtx_sparse_rendering.h"

namespace dxvk {

  // Defined within an unnamed namespace to ensure unique definition across binary
  namespace {
    class GbufferRayGenShader : public ManagedShader {
    public:
      BINDLESS_ENABLED()

      PUSH_CONSTANTS(GbufferPushConstants)

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS

        SAMPLER(GBUFFER_BINDING_LINEAR_WRAP_SAMPLER)

        SAMPLER3D(GBUFFER_BINDING_VOLUME_FILTERED_RADIANCE_Y_INPUT)
        SAMPLER3D(GBUFFER_BINDING_VOLUME_FILTERED_RADIANCE_CO_CG_INPUT)

        RW_STRUCTURED_BUFFER(GBUFFER_BINDING_BINDING_SHARC_HASH_ENTRIES_INPUT_OUTPUT)
        RW_STRUCTURED_BUFFER(GBUFFER_BINDING_BINDING_SHARC_ACCUMULATION_INPUT_OUTPUT)
        RW_STRUCTURED_BUFFER(GBUFFER_BINDING_BINDING_SHARC_RESOLVED_INPUT_OUTPUT)
        TEXTURE2D(GBUFFER_BINDING_COMPACTED_PIXEL_INDICES_INPUT)
        TEXTURE2D(GBUFFER_BINDING_RADIANCE_CACHE_UPDATE_QUERY_RESERVOIR_INPUT)
        TEXTURE2D(GBUFFER_BINDING_TILE_ACTIVE_COUNTS_INPUT)
        TEXTURE2D(GBUFFER_BINDING_SPARSE_PREVIOUS_LINEAR_VIEW_Z_INPUT)

        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_FLAGS_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_RADIANCE_RG_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_RADIANCE_B_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_SKY_ATTENUATION_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_FOREGROUND_RADIANCE_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_FOREGROUND_ATTENUATION_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_INTEGRATION_SURFACE_PDF_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_MATERIAL_DATA0_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_MATERIAL_DATA1_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_MEDIUM_MATERIAL_INDEX_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_TEXTURE_COORD_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_TEXTURE_COORD_BOUNDS_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_SURFACE_INDEX_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_SUBSURFACE_DATA_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_SUBSURFACE_DIFFUSION_PROFILE_DATA_OUTPUT)

        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_ATTENUATION_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_WORLD_SHADING_NORMAL_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_PERCEPTUAL_ROUGHNESS_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_LINEAR_VIEW_Z_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_ALBEDO_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_BASE_REFLECTIVITY_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_VIRTUAL_MVEC_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_SCREEN_SPACE_MOTION_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_VIRTUAL_WORLD_SHADING_NORMAL_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_VIRTUAL_WORLD_SHADING_NORMAL_DENOISING_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_HIT_DISTANCE_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_VIEW_DIRECTION_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_CONE_RADIUS_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_POSITION_ERROR_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_SHADOW_TERMINATOR_FIX_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_OBJECT_PICKING_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_FIRST_HIT_SURFACE_INDEX_OUTPUT)

        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_WORLD_POSITION_RAW_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_TEXCOORDS_RAW_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_NORMAL_F32_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_COVERAGE_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_DLFG_SCREEN_SPACE_MOTION_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_DLFG_DEPTH_OUTPUT)

        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_ATTENUATION_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_WORLD_SHADING_NORMAL_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_PERCEPTUAL_ROUGHNESS_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_LINEAR_VIEW_Z_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_ALBEDO_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_BASE_REFLECTIVITY_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_VIRTUAL_MVEC_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_VIRTUAL_WORLD_SHADING_NORMAL_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_VIRTUAL_WORLD_SHADING_NORMAL_DENOISING_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_HIT_DISTANCE_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_VIEW_DIRECTION_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_CONE_RADIUS_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_WORLD_POSITION_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SECONDARY_POSITION_ERROR_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_SURFACE_FLAGS_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_DISOCCLUSION_THRESHOLD_MIX_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_DEPTH_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_BIAS_CURRENT_COLOR_MASK_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_ALPHA_BLEND_GBUFFER_OUTPUT)
        SAMPLER2D(GBUFFER_BINDING_SKYMATTE)
        SAMPLER2D(GBUFFER_BINDING_WATER_SIM_HEIGHT)
        SAMPLERCUBE(GBUFFER_BINDING_SKYPROBE)

        RW_TEXTURE2D(GBUFFER_BINDING_REFLECTION_PSR_DATA_STORAGE_0)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_WORLD_POSITION_OUTPUT)

        RW_TEXTURE2D(GBUFFER_BINDING_REFLECTION_PSR_DATA_STORAGE_1)

        RW_TEXTURE2D(GBUFFER_BINDING_REFLECTION_PSR_DATA_STORAGE_2)
        RW_STRUCTURED_BUFFER(GBUFFER_BINDING_TRANSMISSION_PSR_DATA_STORAGE)

        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_DEPTH_DLSSRR_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_NORMAL_DLSSRR_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_SCREEN_SPACE_MOTION_DLSSRR_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_DLSS_NR_CONTROL_MASK_OUTPUT)

        RW_TEXTURE2D(GBUFFER_BINDING_SHARED_FLAGS_DENSE_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_ALBEDO_DLSSRR_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_SPECULAR_ALBEDO_DLSSRR_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_WORLD_POSITION_COMPACTED_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_PRIMARY_WORLD_SHADING_NORMAL_DENSE_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SPARSE_DISOCCLUSION_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SPARSE_GUIDE_LINEAR_VIEW_Z_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SPARSE_LAYER_TRANSMITTANCE_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_SPARSE_PSR_TRANSMITTANCE_OUTPUT)

        RW_STRUCTURED_BUFFER(GBUFFER_BINDING_NRC_QUERY_PATH_INFO_OUTPUT)
        RW_STRUCTURED_BUFFER(GBUFFER_BINDING_NRC_TRAINING_PATH_INFO_OUTPUT)
        RW_STRUCTURED_BUFFER(GBUFFER_BINDING_NRC_TRAINING_PATH_VERTICES_OUTPUT)
        RW_STRUCTURED_BUFFER(GBUFFER_BINDING_NRC_QUERY_RADIANCE_PARAMS_OUTPUT)
        RW_STRUCTURED_BUFFER(GBUFFER_BINDING_NRC_COUNTERS_OUTPUT)

        RW_TEXTURE2D(GBUFFER_BINDING_NRC_QUERY_PATH_DATA0_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_NRC_QUERY_PATH_DATA1_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_NRC_TRAINING_PATH_DATA1_OUTPUT)

        RW_TEXTURE2D(GBUFFER_BINDING_RADIANCE_CACHE_UPDATE_GBUFFER_SURFACE_RADIANCE_RG_OUTPUT)
        RW_TEXTURE2D(GBUFFER_BINDING_RADIANCE_CACHE_UPDATE_GBUFFER_SURFACE_RADIANCE_B_OUTPUT)

      END_PARAMETER()
    };

    class GbufferClosestHitShader : public ManagedShader {

      BEGIN_PARAMETER()
      END_PARAMETER()
    };

    class GbufferMissShader : public ManagedShader {
      
      BEGIN_PARAMETER()
      END_PARAMETER()
    };

    constexpr uint32_t kGbufferVariantPSR = 1u << 0;
    constexpr uint32_t kGbufferVariantWBOIT = 1u << 1;
    constexpr uint32_t kGbufferVariantSER = 1u << 2;
    constexpr uint32_t kGbufferVariantPortals = 1u << 3;
    constexpr uint32_t kGbufferVariantLeanPSRFeatures = 1u << 4;
    constexpr uint32_t kGbufferVariantLeanNoPSRFeatures = 1u << 5;
    constexpr uint32_t kGbufferVariantDebugFeatures = 1u << 6;
    constexpr uint32_t kGbufferVariantNRC = 1u << 7;
    constexpr uint32_t kGbufferVariantSHARC = 1u << 8;

    constexpr uint32_t kGbufferDecalPrepareVariantDebug = 1u << 0;

    constexpr uint32_t kGbufferRayQueryFeatureRaytracedRenderTarget = 1u << 0;
    constexpr uint32_t kGbufferRayQueryFeatureStochasticAlpha = 1u << 1;
    constexpr uint32_t kGbufferRayQueryFeatureVariantPass = 1u << 8;
    constexpr uint32_t kGbufferRayQueryFeatureVariantWBOIT = 1u << 9;
    constexpr uint32_t kGbufferRayQueryFeatureVariantNRC = 1u << 10;
    constexpr uint32_t kGbufferRayQueryFeatureVariantSHARC = 1u << 11;
    constexpr uint32_t kGbufferRayQueryFeatureVariantCount =
      RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_FEATURES_DEBUG + 1u;

    static_assert(RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_FEATURES_NO_PSR == 0u);
    static_assert(RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_FEATURES_PSR_INLINE == 4u);
    static_assert(RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_FEATURES_PSR_PREPARE == 8u);
    static_assert(RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_FEATURES_DEBUG == 10u);

    constexpr uint32_t getGbufferFeatureVariantKey(
      const uint32_t features) {
      switch (features) {
      case RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_DEBUG:
        return kGbufferVariantDebugFeatures;
      case RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_LEAN_PSR:
        return kGbufferVariantLeanPSRFeatures;
      case RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_LEAN_NO_PSR:
        return kGbufferVariantLeanNoPSRFeatures;
      default:
        return 0u;
      }
    }

    constexpr uint32_t getGbufferMatrixVariantKey(
      const uint32_t features,
      const uint32_t psr,
      const uint32_t radianceCache,
      const uint32_t wboit) {
      return
        getGbufferFeatureVariantKey(features) |
        (psr == RTX_SHADER_VARIANT_MATRIX_GBUFFER_PSR_PSR ? kGbufferVariantPSR : 0u) |
        (radianceCache == RTX_SHADER_VARIANT_MATRIX_GBUFFER_RADIANCE_CACHE_NRC ? kGbufferVariantNRC : 0u) |
        (radianceCache == RTX_SHADER_VARIANT_MATRIX_GBUFFER_RADIANCE_CACHE_SHARC ? kGbufferVariantSHARC : 0u) |
        (wboit == RTX_SHADER_VARIANT_MATRIX_GBUFFER_WBOIT_WBOIT ? kGbufferVariantWBOIT : 0u);
    }

    constexpr uint32_t getGbufferVariantKey(
      const uint32_t features,
      const bool isPSRPass,
      const bool nrcEnabled,
      const bool sharcEnabled,
      const bool wboitEnabled) {
      assert(!(nrcEnabled && sharcEnabled));
      return
        getGbufferFeatureVariantKey(features) |
        (isPSRPass ? kGbufferVariantPSR : 0u) |
        (nrcEnabled ? kGbufferVariantNRC : 0u) |
        (sharcEnabled ? kGbufferVariantSHARC : 0u) |
        (wboitEnabled ? kGbufferVariantWBOIT : 0u);
    }

    constexpr uint32_t getGbufferPassVariantKey(
      const bool isPSRPass,
      const bool nrcEnabled,
      const bool sharcEnabled,
      const bool wboitEnabled) {
      return getGbufferVariantKey(
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_NONE,
        isPSRPass,
        nrcEnabled,
        sharcEnabled,
        wboitEnabled);
    }

    constexpr uint32_t selectGbufferFeatureVariant(
      const bool debugViewEnabled,
      const bool objectPickingEnabled,
      const bool psrEnabled,
      const bool useDefaultFeatureVariant) {
      if (debugViewEnabled || objectPickingEnabled) {
        return RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_DEBUG;
      }

      if (useDefaultFeatureVariant) {
        return RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_NONE;
      }

      return psrEnabled
        ? RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_LEAN_PSR
        : RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_LEAN_NO_PSR;
    }

    constexpr uint32_t getGbufferRayQueryFeatureMask(
      const bool raytracedRenderTargetEnabled,
      const bool stochasticAlphaEnabled) {
      return
        (raytracedRenderTargetEnabled ? kGbufferRayQueryFeatureRaytracedRenderTarget : 0u) |
        (stochasticAlphaEnabled ? kGbufferRayQueryFeatureStochasticAlpha : 0u);
    }

    constexpr uint32_t getGbufferRayQueryPSRPrepareFeatureMask(
      const uint32_t featureMask) {
      return (featureMask & kGbufferRayQueryFeatureStochasticAlpha) >> 1u;
    }

    constexpr uint32_t selectGbufferRayQueryFeatureVariant(
      const bool debugViewEnabled,
      const bool objectPickingEnabled,
      const bool psrEnabled,
      const bool usePSRPrepare,
      const bool raytracedRenderTargetEnabled,
      const bool stochasticAlphaEnabled) {
      if (debugViewEnabled || objectPickingEnabled) {
        return RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_FEATURES_DEBUG;
      }

      const uint32_t featureMask = getGbufferRayQueryFeatureMask(
        raytracedRenderTargetEnabled,
        stochasticAlphaEnabled);

      if (!psrEnabled) {
        return RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_FEATURES_NO_PSR + featureMask;
      }

      if (usePSRPrepare) {
        return RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_FEATURES_PSR_PREPARE +
          getGbufferRayQueryPSRPrepareFeatureMask(featureMask);
      }

      return RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_FEATURES_PSR_INLINE + featureMask;
    }

    constexpr uint32_t getGbufferTraceRayGenVariantKey(
      const uint32_t features,
      const uint32_t psr,
      const uint32_t pipeline,
      const uint32_t radianceCache,
      const uint32_t wboit) {
      return getGbufferMatrixVariantKey(features, psr, radianceCache, wboit) |
        (pipeline == RTX_SHADER_VARIANT_MATRIX_GBUFFER_PIPELINE_RAYGEN_SER ? kGbufferVariantSER : 0u);
    }

    constexpr uint32_t getGbufferRayQueryMatrixVariantKey(
      const uint32_t features,
      const uint32_t pass,
      const uint32_t radianceCache,
      const uint32_t wboit) {
      return
        features |
        (pass == RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_PASS_PSR ? kGbufferRayQueryFeatureVariantPass : 0u) |
        (radianceCache == RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_RADIANCE_CACHE_NRC ? kGbufferRayQueryFeatureVariantNRC : 0u) |
        (radianceCache == RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_RADIANCE_CACHE_SHARC ? kGbufferRayQueryFeatureVariantSHARC : 0u) |
        (wboit == RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_WBOIT_WBOIT ? kGbufferRayQueryFeatureVariantWBOIT : 0u);
    }

    constexpr uint32_t getGbufferRayQueryVariantKey(
      const uint32_t features,
      const bool isPSRPass,
      const bool nrcEnabled,
      const bool sharcEnabled,
      const bool wboitEnabled) {
      assert(!(nrcEnabled && sharcEnabled));
      return
        features |
        (isPSRPass ? kGbufferRayQueryFeatureVariantPass : 0u) |
        (nrcEnabled ? kGbufferRayQueryFeatureVariantNRC : 0u) |
        (sharcEnabled ? kGbufferRayQueryFeatureVariantSHARC : 0u) |
        (wboitEnabled ? kGbufferRayQueryFeatureVariantWBOIT : 0u);
    }

    constexpr uint32_t getGbufferDecalPrepareMatrixVariantKey(
      const uint32_t debug) {
      return
        (debug == RTX_SHADER_VARIANT_MATRIX_GBUFFER_DECAL_PREPARE_DEBUG_DEBUG ? kGbufferDecalPrepareVariantDebug : 0u);
    }

    constexpr uint32_t getGbufferDecalPrepareVariantKey(
      const bool debugViewEnabled,
      const bool objectPickingEnabled) {
      return
        (debugViewEnabled || objectPickingEnabled ? kGbufferDecalPrepareVariantDebug : 0u);
    }

    Rc<DxvkShader> getGbufferRayQueryRayGenShader(const uint32_t key) {
      switch (key) {
#define GBUFFER_RAYQUERY_RAYGEN_CASE(features, psr, pipeline, radianceCache, wboit, code) \
        case getGbufferMatrixVariantKey(features, psr, radianceCache, wboit): \
          return GET_SHADER_VARIANT(VK_SHADER_STAGE_RAYGEN_BIT_KHR, GbufferRayGenShader, code);
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_PIPELINE_RAYQUERY_RAYGEN_RGEN(GBUFFER_RAYQUERY_RAYGEN_CASE)
#undef GBUFFER_RAYQUERY_RAYGEN_CASE
        default:
          assert(false && "Invalid GBuffer RayQuery raygen shader variant");
          return nullptr;
      }
    }

    Rc<DxvkShader> getGbufferTraceRayGenShader(const uint32_t key) {
      switch (key) {
#define GBUFFER_TRACE_RAYGEN_CASE(features, psr, pipeline, radianceCache, wboit, code) \
        case getGbufferTraceRayGenVariantKey(features, psr, pipeline, radianceCache, wboit): \
          return GET_SHADER_VARIANT(VK_SHADER_STAGE_RAYGEN_BIT_KHR, GbufferRayGenShader, code);
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_PIPELINE_RAYGEN_RGEN(GBUFFER_TRACE_RAYGEN_CASE)
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_PIPELINE_RAYGEN_SER_RGEN(GBUFFER_TRACE_RAYGEN_CASE)
#undef GBUFFER_TRACE_RAYGEN_CASE
        default:
          assert(false && "Invalid GBuffer TraceRay raygen shader variant");
          return nullptr;
      }
    }

    Rc<DxvkShader> getGbufferRayQueryComputeShader(const uint32_t key) {
      switch (key) {
#define GBUFFER_RAYQUERY_COMPUTE_CASE(features, pass, radianceCache, wboit, code) \
        case getGbufferRayQueryMatrixVariantKey(features, pass, radianceCache, wboit): \
          return GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, GbufferRayGenShader, code);
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_PASS_NONE_COMP(GBUFFER_RAYQUERY_COMPUTE_CASE)
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_RAYQUERY_PASS_PSR_COMP(GBUFFER_RAYQUERY_COMPUTE_CASE)
#undef GBUFFER_RAYQUERY_COMPUTE_CASE
        default:
          assert(false && "Invalid GBuffer RayQuery compute shader variant");
          return nullptr;
      }
    }

    Rc<DxvkShader> getGbufferPSRPrepareComputeShader() {
      return GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, GbufferRayGenShader, gbuffer_psr_prepare);
    }

    // Sparse rendering's lean pass shares the GBuffer parameter list because it runs the same resolver.
    // Its variants differ only in portal crossing rather than in gbuffer_rayquery's feature axes,
    // as the comment at the top of gbuffer_lean.comp.slang explains.
    // Returns 1 for the variant that crosses ray portals.
    constexpr uint32_t getGbufferLeanMatrixVariantKey(const uint32_t lean) {
      return lean != RTX_SHADER_VARIANT_MATRIX_GBUFFER_LEAN_LEAN_NOPORTAL;
    }

    // Returns the variant that crosses ray portals when includePortals is set.
    // Returns the variant without portal crossing otherwise, which needs fewer registers.
    Rc<DxvkShader> getGbufferLeanComputeShader(const bool includePortals) {
      switch (static_cast<uint32_t>(includePortals)) {
#define GBUFFER_LEAN_CASE(lean, code) \
        case getGbufferLeanMatrixVariantKey(lean): \
          return GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, GbufferRayGenShader, code);
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_LEAN_LEAN_NONE_COMP(GBUFFER_LEAN_CASE)
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_LEAN_LEAN_NOPORTAL_COMP(GBUFFER_LEAN_CASE)
#undef GBUFFER_LEAN_CASE
        default:
          assert(false && "Invalid GBuffer lean shader variant");
          return nullptr;
      }
    }

    Rc<DxvkShader> getGbufferDecalPrepareComputeShader(const uint32_t key) {
      switch (key) {
#define GBUFFER_DECAL_PREPARE_CASE(debug, code) \
        case getGbufferDecalPrepareMatrixVariantKey(debug): \
          return GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, GbufferRayGenShader, code);
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_DECAL_PREPARE_DEBUG_NONE_COMP(GBUFFER_DECAL_PREPARE_CASE)
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_DECAL_PREPARE_DEBUG_DEBUG_COMP(GBUFFER_DECAL_PREPARE_CASE)
#undef GBUFFER_DECAL_PREPARE_CASE
        default:
          assert(false && "Invalid GBuffer decal prepare shader variant");
          return nullptr;
      }
    }

    void prewarmGbufferDecalPrepareComputeShaders() {
      for (uint32_t key = 0; key < (1u << 1); key++) {
        getGbufferDecalPrepareComputeShader(key);
      }
    }

    void prewarmGbufferRayQueryComputeShaders(
      const bool allVariants,
      const bool nrcEnabled,
      const bool sharcEnabled,
      const bool wboitEnabled) {
      if (allVariants) {
        for (uint32_t featureVariant = 0; featureVariant < kGbufferRayQueryFeatureVariantCount; featureVariant++) {
          for (int32_t isPSRPass = 1; isPSRPass >= 0; isPSRPass--) {
            const int32_t radianceCacheVariantCount = nrcEnabled ? 3 : 2;
            for (int32_t radianceCacheVariant = 0; radianceCacheVariant < radianceCacheVariantCount; radianceCacheVariant++) {
              const bool useNRC = radianceCacheVariant == 2;
              const bool useSHARC = radianceCacheVariant == 1;
              if (useSHARC && !sharcEnabled) {
                continue;
              }
              for (int32_t useWBOIT = 1; useWBOIT >= 0; useWBOIT--) {
                getGbufferRayQueryComputeShader(getGbufferRayQueryVariantKey(featureVariant, isPSRPass, useNRC, useSHARC, useWBOIT));
              }
            }
          }
        }

        return;
      }

      // Scene content changes the raytraced render target and stochastic alpha bits, so any variant can be selected.
      for (uint32_t featureVariant = 0; featureVariant < kGbufferRayQueryFeatureVariantCount; featureVariant++) {
        for (int32_t isPSRPass = 1; isPSRPass >= 0; isPSRPass--) {
          getGbufferRayQueryComputeShader(getGbufferRayQueryVariantKey(featureVariant, isPSRPass, false, false, wboitEnabled));
          if (nrcEnabled || sharcEnabled) {
            getGbufferRayQueryComputeShader(getGbufferRayQueryVariantKey(featureVariant, isPSRPass, nrcEnabled, sharcEnabled, wboitEnabled));
          }
        }
      }
    }

    Rc<DxvkShader> getGbufferMissShader(const uint32_t key) {
      switch (key) {
      case 0:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_MISS_BIT_KHR, GbufferMissShader, gbuffer_miss);
      case kGbufferVariantPSR:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_MISS_BIT_KHR, GbufferMissShader, gbuffer_psr_miss);
      case kGbufferVariantNRC:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_MISS_BIT_KHR, GbufferMissShader, gbuffer_nrc_miss);
      case kGbufferVariantPSR | kGbufferVariantNRC:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_MISS_BIT_KHR, GbufferMissShader, gbuffer_psr_nrc_miss);
      case kGbufferVariantSHARC:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_MISS_BIT_KHR, GbufferMissShader, gbuffer_sharc_miss);
      case kGbufferVariantPSR | kGbufferVariantSHARC:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_MISS_BIT_KHR, GbufferMissShader, gbuffer_psr_sharc_miss);
      case kGbufferVariantWBOIT:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_MISS_BIT_KHR, GbufferMissShader, gbuffer_miss_wboit);
      case kGbufferVariantPSR | kGbufferVariantWBOIT:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_MISS_BIT_KHR, GbufferMissShader, gbuffer_psr_miss_wboit);
      case kGbufferVariantNRC | kGbufferVariantWBOIT:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_MISS_BIT_KHR, GbufferMissShader, gbuffer_nrc_miss_wboit);
      case kGbufferVariantPSR | kGbufferVariantNRC | kGbufferVariantWBOIT:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_MISS_BIT_KHR, GbufferMissShader, gbuffer_psr_nrc_miss_wboit);
      case kGbufferVariantSHARC | kGbufferVariantWBOIT:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_MISS_BIT_KHR, GbufferMissShader, gbuffer_sharc_miss_wboit);
      case kGbufferVariantPSR | kGbufferVariantSHARC | kGbufferVariantWBOIT:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_MISS_BIT_KHR, GbufferMissShader, gbuffer_psr_sharc_miss_wboit);
      default:
        assert(false && "Invalid GBuffer miss shader variant");
        return nullptr;
      }
    }

    Rc<DxvkShader> getGbufferClosestHitShader(const uint32_t key) {
      switch (key) {
      case 0:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_material_opaque_translucent_closestHit);
      case kGbufferVariantPortals:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_material_rayportal_closestHit);
      case kGbufferVariantNRC:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_nrc_material_opaque_translucent_closestHit);
      case kGbufferVariantNRC | kGbufferVariantPortals:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_nrc_material_rayportal_closestHit);
      case kGbufferVariantSHARC:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_sharc_material_opaque_translucent_closestHit);
      case kGbufferVariantSHARC | kGbufferVariantPortals:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_sharc_material_rayportal_closestHit);
      case kGbufferVariantPSR:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_psr_material_opaque_translucent_closestHit);
      case kGbufferVariantPSR | kGbufferVariantPortals:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_psr_material_rayportal_closestHit);
      case kGbufferVariantPSR | kGbufferVariantNRC:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_psr_nrc_material_opaque_translucent_closestHit);
      case kGbufferVariantPSR | kGbufferVariantNRC | kGbufferVariantPortals:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_psr_nrc_material_rayportal_closestHit);
      case kGbufferVariantPSR | kGbufferVariantSHARC:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_psr_sharc_material_opaque_translucent_closestHit);
      case kGbufferVariantPSR | kGbufferVariantSHARC | kGbufferVariantPortals:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_psr_sharc_material_rayportal_closestHit);
      case kGbufferVariantWBOIT:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_material_opaque_translucent_closestHit_wboit);
      case kGbufferVariantWBOIT | kGbufferVariantPortals:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_material_rayportal_closestHit_wboit);
      case kGbufferVariantNRC | kGbufferVariantWBOIT:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_nrc_material_opaque_translucent_closestHit_wboit);
      case kGbufferVariantNRC | kGbufferVariantWBOIT | kGbufferVariantPortals:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_nrc_material_rayportal_closestHit_wboit);
      case kGbufferVariantSHARC | kGbufferVariantWBOIT:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_sharc_material_opaque_translucent_closestHit_wboit);
      case kGbufferVariantSHARC | kGbufferVariantWBOIT | kGbufferVariantPortals:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_sharc_material_rayportal_closestHit_wboit);
      case kGbufferVariantPSR | kGbufferVariantWBOIT:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_psr_material_opaque_translucent_closestHit_wboit);
      case kGbufferVariantPSR | kGbufferVariantWBOIT | kGbufferVariantPortals:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_psr_material_rayportal_closestHit_wboit);
      case kGbufferVariantPSR | kGbufferVariantNRC | kGbufferVariantWBOIT:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_psr_nrc_material_opaque_translucent_closestHit_wboit);
      case kGbufferVariantPSR | kGbufferVariantNRC | kGbufferVariantWBOIT | kGbufferVariantPortals:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_psr_nrc_material_rayportal_closestHit_wboit);
      case kGbufferVariantPSR | kGbufferVariantSHARC | kGbufferVariantWBOIT:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_psr_sharc_material_opaque_translucent_closestHit_wboit);
      case kGbufferVariantPSR | kGbufferVariantSHARC | kGbufferVariantWBOIT | kGbufferVariantPortals:
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, GbufferClosestHitShader, gbuffer_psr_sharc_material_rayportal_closestHit_wboit);
      default:
        assert(false && "Invalid GBuffer closest hit shader variant");
        return nullptr;
      }
    }
  }

  DxvkPathtracerGbuffer::DxvkPathtracerGbuffer(DxvkDevice* device) : CommonDeviceObject(device) {
  }

  void DxvkPathtracerGbuffer::prewarmShaders(DxvkPipelineManager& pipelineManager) const {
    ScopedCpuProfileZoneN("Gbuffer Shader Prewarming");

    const bool isNrcSupported = NeuralRadianceCache::checkIsSupported(device());
    const bool isSharcSupported = SpatiallyHashedRadianceCache::checkIsSupported(device());
    const bool isOpacityMicromapSupported = OpacityMicromapManager::checkIsOpacityMicromapSupported(*m_device);
    const bool isShaderExecutionReorderingSupported = 
      RtxContext::checkIsShaderExecutionReorderingSupported(*m_device) && 
      RtxOptions::isShaderExecutionReorderingInPathtracerGbufferEnabled();
    const bool portalsEnabled = RtxOptions::rayPortalModelTextureHashes().size() > 0;

    if (RtxOptions::Shader::prewarmAllVariants()) {
      const uint32_t featureVariants[] = {
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_NONE,
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_DEBUG,
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_LEAN_PSR,
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_LEAN_NO_PSR,
      };

      for (const uint32_t featureVariant : featureVariants) {
        for (int32_t isPSRPass = 1; isPSRPass >= 0; isPSRPass--) {
          for (int32_t nrcEnabled = isNrcSupported; nrcEnabled >= 0; nrcEnabled--) {
            for (int32_t wboitEnabled = 1; wboitEnabled >= 0; wboitEnabled--) {
              for (int32_t includePortals = portalsEnabled; includePortals >= 0; includePortals--) {
                for (int32_t useRayQuery = 1; useRayQuery >= 0; useRayQuery--) {
                  for (int32_t serEnabled = isShaderExecutionReorderingSupported; serEnabled >= 0; serEnabled--) {
                    for (int32_t ommEnabled = isOpacityMicromapSupported; ommEnabled >= 0; ommEnabled--) {
                      pipelineManager.registerRaytracingShaders(getPipelineShaders(featureVariant, isPSRPass, useRayQuery, serEnabled, ommEnabled, includePortals, nrcEnabled, false, wboitEnabled));
                      if (!nrcEnabled && isSharcSupported) {
                        pipelineManager.registerRaytracingShaders(getPipelineShaders(featureVariant, isPSRPass, useRayQuery, serEnabled, ommEnabled, includePortals, false, true, wboitEnabled));
                      }
                    }
                  }
                }
              }
            }
          }
        }
      }

      prewarmGbufferRayQueryComputeShaders(true, isNrcSupported, isSharcSupported, false);
      getGbufferPSRPrepareComputeShader();
      prewarmGbufferDecalPrepareComputeShaders();
    } else {
      // Note: The getters for these SER/OMM enabled flags also check if SER/OMMs are supported, so we do not need to check for that manually.
      const bool serEnabled = RtxOptions::isShaderExecutionReorderingInPathtracerGbufferEnabled();
      const bool ommEnabled = RtxOptions::getEnableOpacityMicromap();
      const bool nrcEnabled = RtxOptions::integrateIndirectMode() == IntegrateIndirectMode::NeuralRadianceCache;
      const bool sharcEnabled = isSharcSupported && RtxOptions::integrateIndirectMode() == IntegrateIndirectMode::SHaRC;
      const bool wboitEnabled = RtxOptions::wboitEnabled();

      const uint32_t featureVariants[] = {
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_NONE,
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_DEBUG,
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_LEAN_PSR,
        RTX_SHADER_VARIANT_MATRIX_GBUFFER_FEATURES_LEAN_NO_PSR,
      };

      switch (RtxOptions::renderPassGBufferRaytraceMode()) {
      case RaytraceMode::RayQuery:
        prewarmGbufferRayQueryComputeShaders(false, nrcEnabled, sharcEnabled, wboitEnabled);
        break;
      case RaytraceMode::RayQueryRayGen:
      case RaytraceMode::TraceRay:
        // Need both PSR and non-PSR passes.
        for (const uint32_t featureVariant : featureVariants) {
          for (int32_t isPSRPass = 1; isPSRPass >= 0; isPSRPass--) {
            for (int32_t includePortals = portalsEnabled; includePortals >= 0; includePortals--) {
              pipelineManager.registerRaytracingShaders(getPipelineShaders(
                featureVariant,
                isPSRPass,
                RtxOptions::renderPassGBufferRaytraceMode() == RaytraceMode::RayQueryRayGen,
                serEnabled,
                ommEnabled,
                includePortals,
                nrcEnabled,
                sharcEnabled,
                wboitEnabled));
            }
          }
        }
        break;
      case RaytraceMode::Count:
        assert(false && "Invalid RaytraceMode in DxvkPathtracerGbuffer::prewarmShaders");
        break;
      }

      if (!portalsEnabled) {
        getGbufferPSRPrepareComputeShader();
      }

      prewarmGbufferDecalPrepareComputeShaders();
    }

    // Only sparse rendering's Importance mode runs the lean pass, whose shaders lie outside the raytrace mode's own set.
    if (SparseRendering::isEnabledByOptions() && SparseRendering::Options::mode() == SparseRenderingMode::Importance) {
      getGbufferLeanComputeShader(portalsEnabled);
      if (RtxOptions::Shader::prewarmAllVariants() && portalsEnabled) {
        getGbufferLeanComputeShader(false);
      }
    }
  }

  void DxvkPathtracerGbuffer::bindResources(
    RtxContext* ctx,
    const Resources::RaytracingOutput& rtOutput) {
    // With sparse rendering, inactive pixels have no compacted slot,
    // so the PSR payload and the outputs that inactive pixels write in place of a GBuffer are dense.
    const bool compactedGBuffer = rtOutput.m_raytraceArgs.sparseRenderingArgs.mode != SparseRenderingMode::Off;

    ctx->bindCommonRayTracingResources(rtOutput);

    // Note: Clamp to edge used to avoid interpolation to black on the edges of the view.
    Rc<DxvkSampler> linearClampSampler = ctx->getResourceManager().getSampler(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    Rc<DxvkSampler> linearWrapSampler = ctx->getResourceManager().getSampler(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT);

    ctx->bindResourceSampler(GBUFFER_BINDING_LINEAR_WRAP_SAMPLER, linearWrapSampler);

    // These resources give each pixel's slot in the compacted GBuffer. They are null when sparse rendering is inactive,
    // in which case DXVK substitutes a null descriptor.
    ctx->bindResourceView(GBUFFER_BINDING_COMPACTED_PIXEL_INDICES_INPUT, rtOutput.m_sparseRenderingCompactedPixelIndices.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_TILE_ACTIVE_COUNTS_INPUT, rtOutput.m_sparseRenderingTileActiveCounts.view, nullptr);

    const RtxGlobalVolumetrics& globalVolumetrics = ctx->getCommonObjects()->metaGlobalVolumetrics();
    ctx->bindResourceView(GBUFFER_BINDING_VOLUME_FILTERED_RADIANCE_Y_INPUT, globalVolumetrics.getCurrentVolumeAccumulatedRadianceY().view, nullptr);
    ctx->bindResourceSampler(GBUFFER_BINDING_VOLUME_FILTERED_RADIANCE_Y_INPUT, linearClampSampler);
    ctx->bindResourceView(GBUFFER_BINDING_VOLUME_FILTERED_RADIANCE_CO_CG_INPUT, globalVolumetrics.getCurrentVolumeAccumulatedRadianceCoCg().view, nullptr);
    ctx->bindResourceSampler(GBUFFER_BINDING_VOLUME_FILTERED_RADIANCE_CO_CG_INPUT, linearClampSampler);

    ctx->bindResourceView(GBUFFER_BINDING_SKYMATTE, ctx->getResourceManager().getSkyMatte(ctx).view, nullptr);
    ctx->bindResourceSampler(GBUFFER_BINDING_SKYMATTE, linearClampSampler);
    ctx->bindResourceView(GBUFFER_BINDING_WATER_SIM_HEIGHT, ctx->getCommonObjects()->metaWaterSim().getHeightView(ctx), nullptr);
    ctx->bindResourceSampler(GBUFFER_BINDING_WATER_SIM_HEIGHT, linearWrapSampler);

    // Requires the probe too for PSRR/T miss
    ctx->bindResourceView(GBUFFER_BINDING_SKYPROBE, ctx->getResourceManager().getSkyProbe(ctx).view, nullptr);
    ctx->bindResourceSampler(GBUFFER_BINDING_SKYPROBE, linearClampSampler);

    // Output resources

    ctx->bindResourceView(GBUFFER_BINDING_SHARED_FLAGS_OUTPUT, rtOutput.m_downscaled.sharedFlags.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_RADIANCE_RG_OUTPUT, rtOutput.m_downscaled.sharedRadianceRG.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_RADIANCE_B_OUTPUT, rtOutput.m_downscaled.sharedRadianceB.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_SKY_ATTENUATION_OUTPUT, rtOutput.m_downscaled.primarySkyAttenuation.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_FOREGROUND_RADIANCE_OUTPUT, rtOutput.m_primaryForegroundRadiance.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_FOREGROUND_ATTENUATION_OUTPUT, rtOutput.m_primaryForegroundAttenuation.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_INTEGRATION_SURFACE_PDF_OUTPUT, rtOutput.m_downscaled.sharedIntegrationSurfacePdf.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_MATERIAL_DATA0_OUTPUT, rtOutput.m_downscaled.sharedMaterialData0.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_MATERIAL_DATA1_OUTPUT, rtOutput.m_downscaled.sharedMaterialData1.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_MEDIUM_MATERIAL_INDEX_OUTPUT, rtOutput.m_downscaled.sharedMediumMaterialIndex.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_BIAS_CURRENT_COLOR_MASK_OUTPUT, rtOutput.m_downscaled.sharedBiasCurrentColorMask.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_TEXTURE_COORD_OUTPUT, rtOutput.m_downscaled.sharedTextureCoord.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_TEXTURE_COORD_BOUNDS_OUTPUT,
      MaterialOptions::enableUvBoundsLooping()
        ? rtOutput.m_downscaled.sharedTextureCoordBounds.view
        : nullptr,
      nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_SURFACE_INDEX_OUTPUT, rtOutput.m_downscaled.sharedSurfaceIndex.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_SUBSURFACE_DATA_OUTPUT, rtOutput.m_downscaled.sharedSubsurfaceData.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_SUBSURFACE_DIFFUSION_PROFILE_DATA_OUTPUT, rtOutput.m_downscaled.sharedSubsurfaceDiffusionProfileData.view, nullptr);

    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_ATTENUATION_OUTPUT, rtOutput.m_downscaled.primaryAttenuation.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_WORLD_SHADING_NORMAL_OUTPUT, rtOutput.m_downscaled.primaryWorldShadingNormal.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_PERCEPTUAL_ROUGHNESS_OUTPUT, rtOutput.m_downscaled.primaryPerceptualRoughness.view, nullptr);
    // Temporarily holds the PSR continuation hit distance with the compacted GBuffer.
    // See geometryResolverStorePSRContinuation.
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_LINEAR_VIEW_Z_OUTPUT, rtOutput.m_downscaled.primaryLinearViewZ.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_ALBEDO_OUTPUT, rtOutput.m_downscaled.primaryAlbedo.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_BASE_REFLECTIVITY_OUTPUT, rtOutput.m_downscaled.primaryBaseReflectivity.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_VIRTUAL_MVEC_OUTPUT, rtOutput.m_downscaled.primaryVirtualMotionVector.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_SCREEN_SPACE_MOTION_OUTPUT, rtOutput.m_downscaled.primaryScreenSpaceMotionVector.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_VIRTUAL_WORLD_SHADING_NORMAL_OUTPUT, rtOutput.m_downscaled.primaryVirtualWorldShadingNormalPerceptualRoughness.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_VIRTUAL_WORLD_SHADING_NORMAL_DENOISING_OUTPUT,
      rtOutput.m_downscaled.primaryVirtualWorldShadingNormalPerceptualRoughnessDenoising.empty()
        ? nullptr
        : rtOutput.m_downscaled.primaryVirtualWorldShadingNormalPerceptualRoughnessDenoising.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_HIT_DISTANCE_OUTPUT, rtOutput.m_downscaled.primaryHitDistance.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_VIEW_DIRECTION_OUTPUT, rtOutput.m_downscaled.primaryViewDirection.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_CONE_RADIUS_OUTPUT, rtOutput.m_downscaled.primaryConeRadius.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_POSITION_ERROR_OUTPUT, rtOutput.m_downscaled.primaryPositionError.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_SHADOW_TERMINATOR_FIX_OUTPUT, rtOutput.getCurrentSharedTerminatorFix().view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_SURFACE_FLAGS_OUTPUT, rtOutput.m_downscaled.primarySurfaceFlags.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_DISOCCLUSION_THRESHOLD_MIX_OUTPUT, rtOutput.m_downscaled.primaryDisocclusionThresholdMix.view, nullptr);
    // Temporarily holds the PSR continuation cone radius with the compacted GBuffer.
    // See geometryResolverStorePSRContinuation.
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_DEPTH_OUTPUT, rtOutput.m_downscaled.primaryDepth.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_OBJECT_PICKING_OUTPUT, rtOutput.m_downscaled.primaryObjectPicking.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_FIRST_HIT_SURFACE_INDEX_OUTPUT, rtOutput.m_downscaled.primaryFirstHitSurfaceIndex.view, nullptr);

    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_WORLD_POSITION_RAW_OUTPUT, rtOutput.m_primaryWorldPositionRaw.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_TEXCOORDS_RAW_OUTPUT,     rtOutput.m_primaryTexcoordsRaw.view,     nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_NORMAL_F32_OUTPUT,        rtOutput.m_primaryNormalF32.view,        nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_COVERAGE_OUTPUT,          rtOutput.m_primaryCoverage.view,         nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_DLFG_SCREEN_SPACE_MOTION_OUTPUT, rtOutput.m_downscaled.dlfgScreenSpaceMotionVector.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_DLFG_DEPTH_OUTPUT, rtOutput.m_downscaled.dlfgDepth.view, nullptr);

    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_ATTENUATION_OUTPUT, rtOutput.m_downscaled.secondaryAttenuation.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_WORLD_SHADING_NORMAL_OUTPUT, rtOutput.m_downscaled.secondaryWorldShadingNormal.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_PERCEPTUAL_ROUGHNESS_OUTPUT, rtOutput.m_downscaled.secondaryPerceptualRoughness.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_LINEAR_VIEW_Z_OUTPUT, rtOutput.m_downscaled.secondaryLinearViewZ.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_ALBEDO_OUTPUT, rtOutput.m_downscaled.secondaryAlbedo.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_BASE_REFLECTIVITY_OUTPUT, rtOutput.m_downscaled.secondaryBaseReflectivity.view(Resources::AccessType::Write), nullptr);
    // The secondary motion vector is unbound when NRD will not read it,
    // because the compacted GBuffer then puts the dense copy of PSR slot 1 in its memory.
    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_VIRTUAL_MVEC_OUTPUT,
      rtOutput.m_raytraceArgs.writeSecondaryDenoisingGuides
        ? rtOutput.m_downscaled.secondaryVirtualMotionVector.view(Resources::AccessType::Write)
        : nullptr, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_VIRTUAL_WORLD_SHADING_NORMAL_OUTPUT, rtOutput.m_downscaled.secondaryVirtualWorldShadingNormalPerceptualRoughness.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_VIRTUAL_WORLD_SHADING_NORMAL_DENOISING_OUTPUT, rtOutput.m_downscaled.secondaryVirtualWorldShadingNormalPerceptualRoughnessDenoising.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_HIT_DISTANCE_OUTPUT, rtOutput.m_downscaled.secondaryHitDistance.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_VIEW_DIRECTION_OUTPUT, rtOutput.m_downscaled.secondaryViewDirection.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_CONE_RADIUS_OUTPUT, rtOutput.m_downscaled.secondaryConeRadius.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_POSITION_ERROR_OUTPUT, rtOutput.m_downscaled.secondaryPositionError.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SECONDARY_WORLD_POSITION_OUTPUT, rtOutput.m_downscaled.secondaryWorldPositionWorldTriangleNormal.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_ALPHA_BLEND_GBUFFER_OUTPUT, rtOutput.m_downscaled.alphaBlendGBuffer.view, nullptr);

    ctx->bindResourceView(GBUFFER_BINDING_REFLECTION_PSR_DATA_STORAGE_0, rtOutput.m_downscaled.gbufferPSRData[0].view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_WORLD_POSITION_OUTPUT, rtOutput.getCurrentPrimaryWorldPositionWorldTriangleNormal().view(Resources::AccessType::Write), nullptr);

    ctx->bindResourceView(GBUFFER_BINDING_REFLECTION_PSR_DATA_STORAGE_1,
      compactedGBuffer
        ? rtOutput.m_downscaled.gbufferPSRData1Dense.view(Resources::AccessType::Write)
        : rtOutput.m_downscaled.gbufferPSRData[1].view(Resources::AccessType::Write), nullptr);

    // Note: gbufferPSRData[1..2] are aliased with radiance textures that are used later as integrator outputs.
    ctx->bindResourceView(GBUFFER_BINDING_REFLECTION_PSR_DATA_STORAGE_2,
      compactedGBuffer
        ? rtOutput.m_downscaled.gbufferPSRData2Dense.view(Resources::AccessType::Write)
        : rtOutput.m_downscaled.gbufferPSRData[2].view(Resources::AccessType::Write), nullptr);
    // The RTXDI reservoir buffer's scratch page, which is idle until RTXDI initial sampling.
    ctx->bindResourceBuffer(GBUFFER_BINDING_TRANSMISSION_PSR_DATA_STORAGE, rtOutput.m_downscaled.transmissionPSRData.slice(Resources::AccessType::Write));

    // Bind necessary buffers for DLSS-RR. 
    // Note: RR uses different PSR rules compared to other uses, and its resolves are resolved in an another shader.
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_DEPTH_DLSSRR_OUTPUT, rtOutput.m_downscaled.primaryDepthDLSSRR.view(Resources::AccessType::Write), nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_NORMAL_DLSSRR_OUTPUT, rtOutput.m_downscaled.primaryWorldShadingNormalDLSSRR.view(Resources::AccessType::Write), nullptr);
    // The lean pass writes its quarter resolution grid into the top-left quadrant of the motion vectors. See leanOutputCoordinate.
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_SCREEN_SPACE_MOTION_DLSSRR_OUTPUT, rtOutput.m_downscaled.primaryScreenSpaceMotionVectorDLSSRR.view, nullptr);

    // With sparse rendering, the GBuffer also writes the flags densely for the passes that read them by pixel.
    ctx->bindResourceView(GBUFFER_BINDING_SHARED_FLAGS_DENSE_OUTPUT,
      compactedGBuffer
        ? rtOutput.m_downscaled.sharedFlagsDense.view(Resources::AccessType::Write)
        : nullptr, nullptr);

    // With sparse rendering, the GBuffer writes these dense guides at every pixel instead of the RR prepare pass.
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_ALBEDO_DLSSRR_OUTPUT, rtOutput.m_downscaled.primaryAlbedoDLSSRR.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_SPECULAR_ALBEDO_DLSSRR_OUTPUT, rtOutput.m_downscaled.primarySpecularAlbedoDLSSRR.view, nullptr);

    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_WORLD_POSITION_COMPACTED_OUTPUT,
      compactedGBuffer
        ? rtOutput.m_downscaled.primaryWorldPositionWorldTriangleNormalCompacted.view(Resources::AccessType::Write)
        : nullptr, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_PRIMARY_WORLD_SHADING_NORMAL_DENSE_OUTPUT,
      compactedGBuffer
        ? rtOutput.m_downscaled.primaryWorldShadingNormalDense.view
        : nullptr, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_DLSS_NR_CONTROL_MASK_OUTPUT, rtOutput.m_controlMask.view, nullptr);

    // Sparse rendering's disocclusion test reads the farthest depth each pixel saw in recent frames, and the full pass writes this frame's guide linear view Z.
    // These exist only in Importance mode.
    // The full pass writes the full resolution mask, and dispatchLean binds the quarter resolution one in its place.
    ctx->bindResourceView(GBUFFER_BINDING_SPARSE_PREVIOUS_LINEAR_VIEW_Z_INPUT,
      ctx->getCommonObjects()->metaSparseRendering().getDisocclusionLinearViewZ(rtOutput).view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SPARSE_GUIDE_LINEAR_VIEW_Z_OUTPUT,
      rtOutput.getCurrentSparseRenderingGuideLinearViewZ().view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SPARSE_DISOCCLUSION_OUTPUT, rtOutput.m_sparseRenderingDisocclusionDense.view, nullptr);
    // Only the full pass writes it, and only while it exists. See storeLayerTransmittance.
    ctx->bindResourceView(GBUFFER_BINDING_SPARSE_LAYER_TRANSMITTANCE_OUTPUT, rtOutput.m_sparseRenderingLayerTransmittance.view, nullptr);
    ctx->bindResourceView(GBUFFER_BINDING_SPARSE_PSR_TRANSMITTANCE_OUTPUT, rtOutput.m_sparseRenderingPsrTransmittance.view, nullptr);

    // Bind necessary resources for Neural Radiance Cache
    ctx->getCommonObjects()->metaNeuralRadianceCache().bindGBufferPathTracingResources(*ctx);

    // Bind necessary resources for Spatially Hashed Radiance Cache
    ctx->getCommonObjects()->metaSpatiallyHashedRadianceCache().bindGBufferPathTracingResources(*ctx);
  }

  void DxvkPathtracerGbuffer::dispatch(
    RtxContext* ctx,
    const Resources::RaytracingOutput& rtOutput) {
    ScopedGpuProfileZone(ctx, "Gbuffer Raytracing");
    ctx->setFramePassStage(RtxFramePassStage::GBufferPrimaryRays);

    bindResources(ctx, rtOutput);

    const VkExtent3D& rayDims = rtOutput.m_downscaled.compositeOutputExtent;

    NeuralRadianceCache& nrc = ctx->getCommonObjects()->metaNeuralRadianceCache();
    SpatiallyHashedRadianceCache& sharc = ctx->getCommonObjects()->metaSpatiallyHashedRadianceCache();
    const bool nrcEnabled = nrc.isActive();
    const bool sharcEnabled = sharc.isActive();
    const bool serEnabled = RtxOptions::isShaderExecutionReorderingInPathtracerGbufferEnabled();
    const bool ommEnabled = RtxOptions::getEnableOpacityMicromap();
    const bool includePortals = RtxOptions::rayPortalModelTextureHashes().size() > 0 || rtOutput.m_raytraceArgs.numActiveRayPortals > 0;
    const bool wboitEnabled = RtxOptions::wboitEnabled();
    const bool psrEnabled = rtOutput.m_raytraceArgs.enablePSRR || rtOutput.m_raytraceArgs.enablePSTR;
    const bool debugViewEnabled = rtOutput.m_raytraceArgs.debugView != 0;
    // Either first-hit image needs the shader variant that compiles the first-hit writes in.
    const bool firstHitImageEnabled = rtOutput.m_raytraceArgs.enableObjectPicking || rtOutput.m_raytraceArgs.enableFirstHitSurfaceIndex;
    const bool usePipelineDefaultFeatureVariant =
      rtOutput.m_raytraceArgs.enableDLSSRR ||
      rtOutput.m_raytraceArgs.enableRaytracedRenderTarget ||
      rtOutput.m_raytraceArgs.enableStochasticAlphaBlend;
    const uint32_t pipelineFeatureVariant = selectGbufferFeatureVariant(
      debugViewEnabled,
      firstHitImageEnabled,
      psrEnabled,
      usePipelineDefaultFeatureVariant);
    const bool deferUnorderedDecals =
      rtOutput.m_raytraceArgs.enableSeparateUnorderedApproximations &&
      rtOutput.m_raytraceArgs.enableDecalMaterialBlending;
    const uint32_t decalPrepareVariantKey = getGbufferDecalPrepareVariantKey(
      debugViewEnabled,
      firstHitImageEnabled);
    // Keep radiance cache updates on the original inline PSR sampling path. They depend
    // on knowing whether the current GBuffer hit is the final integrated
    // surface, which PSR prepare defers to a later pass.
    // The compacted GBuffer samples inline too, because PSR prepare reads the material back from the GBuffer,
    // which inactive pixels do not store. Its first hits then take their decals before sampling.
    // See geometryResolverResolvesDecalBeforePSR.
    // Simulated water samples inline too: only the inline path starts its refraction at the simulated surface (pomRayDistance, see geometry_resolver.slangh).
    const bool usePSRPrepare =
      psrEnabled &&
      !rtOutput.m_raytraceArgs.waterSimArgs.enable &&
      !nrcEnabled &&
      !sharcEnabled &&
      !rtOutput.m_raytraceArgs.enableRaytracedRenderTarget &&
      rtOutput.m_raytraceArgs.sparseRenderingArgs.mode == SparseRenderingMode::Off;
    const uint32_t rayQueryFeatureVariant = selectGbufferRayQueryFeatureVariant(
      debugViewEnabled,
      firstHitImageEnabled,
      psrEnabled,
      usePSRPrepare,
      rtOutput.m_raytraceArgs.enableRaytracedRenderTarget,
      rtOutput.m_raytraceArgs.enableStochasticAlphaBlend);
    const VkExtent3D workgroups = util::computeBlockCount(rayDims, VkExtent3D { 16, 8, 1 });
    const RaytraceMode raytraceMode = RtxOptions::renderPassGBufferRaytraceMode();

    // Binds the Primary Rays or PSR pass of the raytrace mode.
    auto bindPass = [&](const bool isPSRPass) {
      if (raytraceMode == RaytraceMode::RayQuery) {
        ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, getComputeShader(rayQueryFeatureVariant, isPSRPass, nrcEnabled, sharcEnabled, wboitEnabled));
      } else {
        ctx->bindRaytracingPipelineShaders(getPipelineShaders(
          pipelineFeatureVariant, isPSRPass, raytraceMode == RaytraceMode::RayQueryRayGen,
          serEnabled, ommEnabled, includePortals, nrcEnabled, sharcEnabled, wboitEnabled));
      }
    };

    // Always launched over the screen grid,
    // because every pixel is resolved and the compacted GBuffer only decides where each pixel stores its outputs.
    auto dispatchPass = [&]() {
      if (raytraceMode == RaytraceMode::RayQuery) {
        ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
      } else {
        ctx->traceRays(rayDims.width, rayDims.height, rayDims.depth);
      }
    };

    GbufferPushConstants pushArgs = {};
    pushArgs.usePSRPrepare = usePSRPrepare;
    ctx->setPushConstantBank(DxvkPushConstantBank::RTX);
    ctx->pushConstants(0, sizeof(pushArgs), &pushArgs);

    // The main GBuffer pass now leaves some uncommon work for small follow-up
    // passes. This keeps the hot Primary Rays shader variants from carrying
    // PSR sampling or unordered decal blending when those features are inactive
    // or rare.
    auto dispatchPSRPrepare = [&]() {
      if (!usePSRPrepare) {
        return;
      }

      // Classify PSR candidate pixels and serialize the PSR payloads used by
      // the Reflection/Transmission PSR passes. This avoids running the
      // material-heavy PSR sampling path for every primary hit.
      ScopedGpuProfileZone(ctx, "PSR Prepare");
      pushArgs.usePSRPrepare = 0;
      ctx->pushConstants(0, sizeof(pushArgs), &pushArgs);
      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, getGbufferPSRPrepareComputeShader());
      ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
    };

    auto dispatchDeferredDecals = [&]() {
      if (!deferUnorderedDecals) {
        return;
      }

      // Apply unordered decal material blending after the main GBuffer pass.
      // Decals are sparse, so keeping their sampling/blending out of Primary
      // Rays reduces register pressure in the common path.
      ScopedGpuProfileZone(ctx, "Unordered Decal Prepare");
      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, getGbufferDecalPrepareComputeShader(decalPrepareVariantKey));
      ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
    };

    if (raytraceMode >= RaytraceMode::Count) {
      assert(false && "Invalid RaytraceMode in DxvkPathtracerGbuffer::dispatch");
      return;
    }

    {
      ScopedGpuProfileZone(ctx, "Primary Rays");
      bindPass(false);
      dispatchPass();
    }

    dispatchDeferredDecals();
    dispatchPSRPrepare();

    const bool showTransmissionGuideRoughness = rtOutput.m_raytraceArgs.debugView == DEBUG_VIEW_PSR_TRANSMISSION_GUIDE_PERCEPTUAL_ROUGHNESS;
    if (rtOutput.m_raytraceArgs.enableDLSSRR &&
        ((rtOutput.m_raytraceArgs.enablePSTR && transmissionGuidePerceptualRoughnessThreshold() < 1.0f) || showTransmissionGuideRoughness)) {
      ScopedGpuProfileZone(ctx, "Transmission Guide Roughness");
      GbufferPushConstants args = {};
      args.usePSRPrepare = 0;
      args.classifyTransmissionGuideRoughness = true;
      args.transmissionGuidePerceptualRoughnessThreshold = transmissionGuidePerceptualRoughnessThreshold();
      ctx->pushConstants(0, sizeof(args), &args);
      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, getGbufferPSRPrepareComputeShader());
      ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
    }

    // The reflection and transmission PSR lobes depend on each other's data only at the same pixel,
    // so one launch resolves both in turn. See geometryPSRResolverPasses.
    {
      ScopedGpuProfileZone(ctx, "PSR");
      ctx->setFramePassStage(RtxFramePassStage::PSR);
      bindPass(true);
      ctx->pushConstants(0, sizeof(pushArgs), &pushArgs);
      dispatchPass();
    }
  }

  void DxvkPathtracerGbuffer::dispatchLean(
    RtxContext* ctx,
    const Resources::RaytracingOutput& rtOutput) {
    ScopedGpuProfileZone(ctx, "Gbuffer Raytracing (lean)");

    bindResources(ctx, rtOutput);
    ctx->bindResourceView(GBUFFER_BINDING_SPARSE_DISOCCLUSION_OUTPUT, rtOutput.m_sparseRenderingDisocclusion.view, nullptr);

    const VkExtent3D& rayDims = rtOutput.m_downscaled.compositeOutputExtent;
    const uint32_t blockShift = rtOutput.m_raytraceArgs.sparseRenderingArgs.leanBlockShift;
    const uint32_t blockSize = 1u << blockShift;
    const VkExtent3D launchDims = { (rayDims.width + blockSize - 1) >> blockShift, (rayDims.height + blockSize - 1) >> blockShift, 1 };
    const VkExtent3D workgroups = util::computeBlockCount(launchDims, VkExtent3D { 16, 8, 1 });

    // One dispatch resolves the primary ray and both PSR continuations, so the PSR payloads stay in registers.
    GbufferPushConstants pushArgs = {};
    // The lean pass samples PSR inline, so the prepare pass has nothing to hand it.
    pushArgs.usePSRPrepare = 0;
    ctx->setPushConstantBank(DxvkPushConstantBank::RTX);
    ctx->pushConstants(0, sizeof(pushArgs), &pushArgs);

    // The variant without portal crossing would report a ray portal's plane as the surface, while RR's guide follows the scene behind it.
    const bool includePortals = RtxOptions::rayPortalModelTextureHashes().size() > 0 || rtOutput.m_raytraceArgs.numActiveRayPortals > 0;
    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, getGbufferLeanComputeShader(includePortals));
    ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
  }

  DxvkRaytracingPipelineShaders DxvkPathtracerGbuffer::getPipelineShaders(
    const uint32_t featureVariant,
    const bool isPSRPass,
    const bool useRayQuery,
    const bool serEnabled,
    const bool ommEnabled,
    const bool includePortals,
    const bool nrcEnabled,
    const bool sharcEnabled,
    const bool wboitEnabled) {
    ScopedCpuProfileZone();

    const uint32_t rayGenBaseKey = getGbufferVariantKey(featureVariant, isPSRPass, nrcEnabled, sharcEnabled, wboitEnabled);
    const uint32_t passKey = getGbufferPassVariantKey(isPSRPass, nrcEnabled, sharcEnabled, wboitEnabled);
    DxvkRaytracingPipelineShaders shaders;
    static ShaderVariantNameCache s_names;

    // The name suffix is the generated axis ordinal of the feature variant, not a bit mask.
    // The ray query raygen does not depend on SER or portals, so only the TraceRay branch tags them.
    if (useRayQuery) {
      shaders.addGeneralShader(getGbufferRayQueryRayGenShader(rayGenBaseKey));
      shaders.debugName = s_names.get(
        isPSRPass ? "GBuffer PSR RayQuery (RGS)" : "GBuffer RayQuery (RGS)",
        {{"omm", ommEnabled}, {"nrc", nrcEnabled}, {"sharc", sharcEnabled}, {"wboit", wboitEnabled}}, featureVariant);
    } else {
      const uint32_t rayGenKey = rayGenBaseKey | (serEnabled ? kGbufferVariantSER : 0u);
      const uint32_t closestHitKey = passKey | (includePortals ? kGbufferVariantPortals : 0u);

      shaders.addGeneralShader(getGbufferTraceRayGenShader(rayGenKey));
      shaders.addGeneralShader(getGbufferMissShader(passKey));
      shaders.addHitGroup(getGbufferClosestHitShader(closestHitKey), nullptr, nullptr);
      shaders.debugName = s_names.get(
        isPSRPass ? "GBuffer PSR TraceRay (RGS)" : "GBuffer TraceRay (RGS)",
        {{"ser", serEnabled}, {"omm", ommEnabled}, {"portals", includePortals}, {"nrc", nrcEnabled}, {"sharc", sharcEnabled}, {"wboit", wboitEnabled}},
        featureVariant);
    }

    if (ommEnabled) {
      shaders.pipelineFlags |= VK_PIPELINE_CREATE_RAY_TRACING_OPACITY_MICROMAP_BIT_EXT;
    }

    return shaders;
  }

  Rc<DxvkShader> DxvkPathtracerGbuffer::getComputeShader(
    const uint32_t featureVariant,
    const bool isPSRPass,
    const bool nrcEnabled,
    const bool sharcEnabled,
    const bool wboitEnabled) const {
    return getGbufferRayQueryComputeShader(getGbufferRayQueryVariantKey(featureVariant, isPSRPass, nrcEnabled, sharcEnabled, wboitEnabled));
  }

  const char* DxvkPathtracerGbuffer::raytraceModeToString(RaytraceMode raytraceMode)
  {
    switch (raytraceMode)
    {
    case RaytraceMode::RayQuery:
      return "Ray Query [CS]";
    case RaytraceMode::RayQueryRayGen:
      return "Ray Query [RGS]";
    case RaytraceMode::TraceRay:
      return "Trace Ray [RGS]";
    default:
      return "Unknown";
    }
  }
}
