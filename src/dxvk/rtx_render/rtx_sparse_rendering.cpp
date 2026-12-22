/*
* Copyright (c) 2025-2026, NVIDIA CORPORATION. All rights reserved.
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
#include "rtx_sparse_rendering.h"

#include "dxvk_device.h"
#include "rtx_context.h"
#include "rtx_debug_view.h"
#include "rtx_scene_manager.h"
#include "rtx_light_manager.h"
#include "rtx_neural_radiance_cache.h"
#include "rtx_spatially_hashed_radiance_cache.h"
#include "rtx_ray_reconstruction.h"
#include "rtx_rtxdi_rayquery.h"
#include "rtx_options.h"
#include "rtx_shader_manager.h"
#include "rtx_imgui.h"
#include "rtx_utils.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>

#include "rtx/pass/sparse_rendering/active_pixel_mask_binding_indices.h"
#include "rtx/pass/sparse_rendering/clamping_sums_binding_indices.h"
#include "rtx/pass/sparse_rendering/compact_active_pixels_binding_indices.h"
#include "rtx/pass/sparse_rendering/importance_blur_binding_indices.h"
#include "rtx/pass/sparse_rendering/importance_reduction_binding_indices.h"
#include "rtx/pass/sparse_rendering/sample_rate_debug_stats_binding_indices.h"
#include "rtx/pass/sparse_rendering/temporal_variance_map_binding_indices.h"
#include "rtx/pass/sparse_rendering/unstable_thin_features_binding_indices.h"

#include <dxvk_scoped_annotation.h>
#include "../util/log/log.h"
#include "../util/util_once.h"

#include <rtx_shaders/active_pixel_sampling_rate.h>
#include <rtx_shaders/clamping_sums.h>
#include <rtx_shaders/compact_active_pixels.h>
#include <rtx_shaders/importance_blur.h>
#include <rtx_shaders/importance_blur_vertical.h>
#include <rtx_shaders/importance_reduction.h>
#include <rtx_shaders/sample_rate_debug_stats.h>
#include <rtx_shaders/temporal_variance_map.h>
#include <rtx_shaders/temporal_variance_map_half.h>
#include <rtx_shaders/unstable_thin_features.h>

namespace dxvk {

  static_assert(sizeof(SampleRateDebugStats) == 16);
  static_assert(sizeof(ImportanceBlurArgs) == 48);

  namespace {
    RemixGui::ComboWithKey<SparseRenderingMode> s_modeCombo {
      "Sparse Rendering Mode",
      RemixGui::ComboWithKey<SparseRenderingMode>::ComboEntries { {
          {SparseRenderingMode::Uniform,    "Uniform",    "Every pixel uses the configured sampling rate."},
          {SparseRenderingMode::Importance, "Importance", "Per-pixel importance from temporal variance, specular reflectance and a temporal residual, rescaled so the on-screen average matches the target sampling rate."}
      } }
    };

    RemixGui::ComboWithKey<PerPixelRateNoiseSource> s_perPixelRateNoiseSourceCombo {
      "Per-Pixel Rate Noise Source",
      RemixGui::ComboWithKey<PerPixelRateNoiseSource>::ComboEntries { {
          {PerPixelRateNoiseSource::WhiteNoise, "White Noise (Hash)", "Per-pixel wangHash / whiteNoise; cheap and stateless."},
          {PerPixelRateNoiseSource::BlueNoise128x128x64x8, "Blue Noise (R8 128x128x64)", "R8 128x128 blue noise 64 frame length."}
      } }
    };

    class ActivePixelSamplingRateShader : public ManagedShader {
      SHADER_SOURCE(ActivePixelSamplingRateShader, VK_SHADER_STAGE_COMPUTE_BIT, active_pixel_sampling_rate)

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS

        // Inputs
        STRUCTURED_BUFFER(ACTIVE_PIXEL_MASK_BINDING_IMPORTANCE_REDUCTION_BUFFER_INPUT)
        TEXTURE2D(ACTIVE_PIXEL_MASK_BINDING_COMBINED_IMPORTANCE_INPUT)

        // Input-Outputs
        RW_TEXTURE2D(ACTIVE_PIXEL_MASK_BINDING_RADIANCE_CACHE_UPDATE_QUERY_RESERVOIR_INPUT_OUTPUT)

        // Outputs
        RW_TEXTURE2D(ACTIVE_PIXEL_MASK_BINDING_ACTIVE_PIXEL_MASK_OUTPUT)
        RW_TEXTURE2D(ACTIVE_PIXEL_MASK_BINDING_PIXEL_SAMPLING_RATE_OUTPUT)
      END_PARAMETER()
    };

    class CompactActivePixelsShader : public ManagedShader {
      SHADER_SOURCE(CompactActivePixelsShader, VK_SHADER_STAGE_COMPUTE_BIT, compact_active_pixels)

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS

        // Inputs
        TEXTURE2D(COMPACT_ACTIVE_PIXELS_BINDING_ACTIVE_PIXEL_MASK_INPUT)

        // Inputs/Outputs
        RW_STRUCTURED_BUFFER(COMPACT_ACTIVE_PIXELS_BINDING_ACTIVE_PIXEL_COUNT_INPUT_OUTPUT)

        // Outputs
        RW_TEXTURE2D(COMPACT_ACTIVE_PIXELS_BINDING_ACTIVE_LOCAL_PIXEL_COORDS_OUTPUT)
        RW_TEXTURE2D(COMPACT_ACTIVE_PIXELS_BINDING_COMPACTED_PIXEL_INDICES_OUTPUT)
        RW_TEXTURE2D(COMPACT_ACTIVE_PIXELS_BINDING_TILE_ACTIVE_COUNTS_OUTPUT)
        RW_TEXTURE2D(COMPACT_ACTIVE_PIXELS_BINDING_BLOCK_RANK_OFFSETS_OUTPUT)
        RW_STRUCTURED_BUFFER(COMPACT_ACTIVE_PIXELS_BINDING_ACTIVE_PIXEL_COORDS_OUTPUT)
        RW_STRUCTURED_BUFFER(COMPACT_ACTIVE_PIXELS_BINDING_TRACE_RAYS_ARGS_OUTPUT)
        RW_STRUCTURED_BUFFER(COMPACT_ACTIVE_PIXELS_BINDING_DISPATCH_ARGS_OUTPUT)
      END_PARAMETER()
    };

    class ClampingSumsShader : public ManagedShader {
      SHADER_SOURCE(ClampingSumsShader, VK_SHADER_STAGE_COMPUTE_BIT, clamping_sums)

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS

        // Inputs
        TEXTURE2D(CLAMPING_SUMS_BINDING_IMPORTANCE_INPUT)
        TEXTURE2D(CLAMPING_SUMS_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT)

        // Input-Outputs
        RW_STRUCTURED_BUFFER(CLAMPING_SUMS_BINDING_BUFFER_INPUT_OUTPUT)

        // Outputs
        RW_TEXTURE2D(CLAMPING_SUMS_BINDING_COMBINED_IMPORTANCE_OUTPUT)
      END_PARAMETER()
    };

    class SampleRateDebugStatsShader : public ManagedShader {
      SHADER_SOURCE(SampleRateDebugStatsShader, VK_SHADER_STAGE_COMPUTE_BIT, sample_rate_debug_stats)

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS

        TEXTURE2D(SAMPLE_RATE_DEBUG_STATS_BINDING_ACTIVE_PIXEL_MASK_INPUT)
        RW_STRUCTURED_BUFFER(SAMPLE_RATE_DEBUG_STATS_BINDING_BUFFER_OUTPUT)
      END_PARAMETER()
    };

    class ImportanceReductionShader : public ManagedShader {
      SHADER_SOURCE(ImportanceReductionShader, VK_SHADER_STAGE_COMPUTE_BIT, importance_reduction)

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS

        // Inputs
        TEXTURE2D(IMPORTANCE_REDUCTION_BINDING_SIGNAL_IMPORTANCE_INPUT)
        TEXTURE2D(IMPORTANCE_REDUCTION_BINDING_SHADOW_EDGE_INPUT)
        TEXTURE2D(IMPORTANCE_REDUCTION_BINDING_LEAN_SCREEN_SPACE_MOTION_INPUT)
        TEXTURE2D(IMPORTANCE_REDUCTION_BINDING_LEAN_DISOCCLUSION_INPUT)
        TEXTURE2D(IMPORTANCE_REDUCTION_BINDING_LEAN_LINEAR_VIEW_Z_INPUT)
        TEXTURE2D(IMPORTANCE_REDUCTION_BINDING_PREVIOUS_GUIDE_LINEAR_VIEW_Z_INPUT)
        SAMPLER(IMPORTANCE_REDUCTION_BINDING_NEAREST_SAMPLER)
        TEXTURE2D(IMPORTANCE_REDUCTION_BINDING_UNSTABLE_THIN_FEATURES_INPUT)

        // Outputs
        RW_STRUCTURED_BUFFER(IMPORTANCE_REDUCTION_BINDING_BUFFER_OUTPUT)
        RW_TEXTURE2D(IMPORTANCE_REDUCTION_BINDING_IMPORTANCE_OUTPUT)
        RW_TEXTURE2D(IMPORTANCE_REDUCTION_BINDING_SHADOW_EDGE_IMPORTANCE_OUTPUT)
        RW_TEXTURE2D(IMPORTANCE_REDUCTION_BINDING_IMPORTANCE_DEPTH_OUTPUT)
        RW_TEXTURE2D(IMPORTANCE_REDUCTION_BINDING_REVEAL_MASK_OUTPUT)
      END_PARAMETER()
    };

    class TemporalVarianceMapShader : public ManagedShader {
      SHADER_SOURCE(TemporalVarianceMapShader, VK_SHADER_STAGE_COMPUTE_BIT, temporal_variance_map)

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS

        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_COLOR_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_SCREEN_SPACE_MOTION_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_VARIANCE_AND_AVERAGE_HISTORY_INPUT)
        SAMPLER(TEMPORAL_VARIANCE_MAP_BINDING_BILINEAR_SAMPLER)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_PERCEPTUAL_ROUGHNESS_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_SPECULAR_ALBEDO_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_SHARED_FLAGS_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_ALBEDO_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_DISOCCLUSION_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_GUIDE_LINEAR_VIEW_Z_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_GUIDE_LINEAR_VIEW_Z_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_NOISELESS_LUMINANCE_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_LAYER_TRANSMITTANCE_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_PSR_TRANSMITTANCE_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_ACTIVE_PIXEL_MASK_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_PIXEL_SAMPLING_RATE_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_PIXEL_SAMPLING_RATE_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_DIRECT_ILLUMINANCE_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_DIRECT_ILLUMINANCE_HISTORY_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_DIRECT_REFLECTED_LUMINANCE_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_DIRECT_REFLECTED_LUMINANCE_HISTORY_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_SURPRISE_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_IMPORTANCE_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_PRIMARY_SCREEN_SPACE_MOTION_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_PRIMARY_WORLD_POSITION_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_PRIMARY_WORLD_POSITION_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_PRIMARY_WORLD_SHADING_NORMAL_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_UNSTABLE_THIN_FEATURES_INPUT)
        TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_HISTORY_LINEAR_VIEW_Z_INPUT)
        RW_TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_FARTHEST_LINEAR_VIEW_Z_INPUT_OUTPUT)
        RW_TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_THIN_GEOMETRY_HOLD_INPUT_OUTPUT)
        RW_TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_ACCUMULATED_VARIANCE_AND_AVERAGE_OUTPUT)
        RW_TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_SIGNAL_IMPORTANCE_OUTPUT)
        RW_TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_SHADOW_EDGE_OUTPUT)
        RW_TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_ACCUMULATED_DIRECT_ILLUMINANCE_OUTPUT)
        RW_TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_ACCUMULATED_DIRECT_REFLECTED_LUMINANCE_OUTPUT)
        RW_TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_SURPRISE_OUTPUT)
        RW_TEXTURE2D(TEMPORAL_VARIANCE_MAP_BINDING_HISTORY_LINEAR_VIEW_Z_OUTPUT)
      END_PARAMETER()
    };

    // Returns the half resolution variant when the histories hold a texel per 2x2 block. See calculateTemporalVarianceMapHistoryShift.
    // Returns the full resolution variant otherwise.
    Rc<DxvkShader> getTemporalVarianceMapShader(const SparseRenderingArgs& args) {
      if (args.temporalVarianceMapHistoryShift != 0u) {
        return GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, TemporalVarianceMapShader, temporal_variance_map_half);
      }
      return TemporalVarianceMapShader::getShader();
    }

    class ImportanceBlurShader : public ManagedShader {
      SHADER_SOURCE(ImportanceBlurShader, VK_SHADER_STAGE_COMPUTE_BIT, importance_blur)

      PUSH_CONSTANTS(ImportanceBlurArgs)

      BEGIN_PARAMETER()
        // Inputs
        TEXTURE2D(IMPORTANCE_BLUR_BINDING_IMPORTANCE_INPUT)
        TEXTURE2D(IMPORTANCE_BLUR_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT)
        TEXTURE2D(IMPORTANCE_BLUR_BINDING_IMPORTANCE_DEPTH_INPUT)
        TEXTURE2D(IMPORTANCE_BLUR_BINDING_REVEAL_MASK_INPUT)
        TEXTURE2D(IMPORTANCE_BLUR_BINDING_SCRATCH_INPUT)

        // Input-Outputs
        RW_TEXTURE2D(IMPORTANCE_BLUR_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT_OUTPUT)
        RW_STRUCTURED_BUFFER(IMPORTANCE_BLUR_BINDING_REDUCTION_BUFFER_INPUT_OUTPUT)

        // Outputs
        RW_TEXTURE2D(IMPORTANCE_BLUR_BINDING_SCRATCH_OUTPUT)
        RW_TEXTURE2D(IMPORTANCE_BLUR_BINDING_IMPORTANCE_OUTPUT)
      END_PARAMETER()
    };

    class UnstableThinFeaturesShader : public ManagedShader {
      SHADER_SOURCE(UnstableThinFeaturesShader, VK_SHADER_STAGE_COMPUTE_BIT, unstable_thin_features)

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS

        // Inputs
        TEXTURE2D(UNSTABLE_THIN_FEATURES_BINDING_GUIDE_LINEAR_VIEW_Z_INPUT)
        TEXTURE2D(UNSTABLE_THIN_FEATURES_BINDING_PREVIOUS_GUIDE_LINEAR_VIEW_Z_INPUT)
        TEXTURE2D(UNSTABLE_THIN_FEATURES_BINDING_SCREEN_SPACE_MOTION_INPUT)
        TEXTURE2D(UNSTABLE_THIN_FEATURES_BINDING_PREVIOUS_HOLD_INPUT)
        TEXTURE2D(UNSTABLE_THIN_FEATURES_BINDING_SHARED_FLAGS_INPUT)

        // Outputs
        RW_TEXTURE2D(UNSTABLE_THIN_FEATURES_BINDING_HOLD_OUTPUT)
      END_PARAMETER()
    };
  }

  SparseRendering::SparseRendering(dxvk::DxvkDevice* device)
    : CommonDeviceObject(device)
    , RtxPass(device) {
  }

  namespace {
    // Declining when the destination already holds a value on this layer keeps a rate the user set
    // explicitly intact, and keeps the migration idempotent - a transform that combined the two
    // values would fold its own previous result back in every time a deprecated rate is set again.
    bool migrateSamplingRate(const GenericValue& src, GenericValue& dest, bool destHasExistingValue) {
      if (destHasExistingValue) {
        return false;
      }

      dest.f = src.f;
      return true;
    }
  }

  // Both deprecated rates route here so the order they are attempted in is fixed: with a value on
  // the same layer for each, the direct rate is the one that migrates.
  void SparseRendering::Options::deprecatedSamplingRateOnChange(DxvkDevice* device) {
    bool migrated = directLightingSamplingRate.migrateValuesTo(&samplingRateObject(), migrateSamplingRate);
    migrated |= indirectLightingSamplingRate.migrateValuesTo(&samplingRateObject(), migrateSamplingRate);

    if (migrated) {
      directLightingSamplingRate.clearFromStrongerLayers(RtxOptionLayer::getDefaultLayer());
      indirectLightingSamplingRate.clearFromStrongerLayers(RtxOptionLayer::getDefaultLayer());

      Logger::info("[Deprecated Config] rtx.sparseRendering.directLightingSamplingRate and "
                   "rtx.sparseRendering.indirectLightingSamplingRate have been deprecated, we have migrated them to "
                   "rtx.sparseRendering.samplingRate, no further action is required from you. "
                   "Please re-save your rtx config to get rid of this message.");
    }
  }

  bool SparseRendering::isEnabled() const {
    if (!Options::enableSparseRendering()) {
      return false;
    }

    if (!device()->getCommon()->metaRayReconstruction().useRayReconstruction()) {
      // Reason:
      //   RR has been tested to be able reconstruct sparse signal.
      ONCE(Logger::warn("[RTX Sparse Rendering] DLSS Ray Reconstruction is disabled; sparse rendering will not run. "
                        "It will resume automatically when DLSS Ray Reconstruction is re-enabled."));
      return false;
    }

    // ReSTIR GI would have to apply bsdfFactor2.x to inactive pixels as well, which the sparse path does not do.
    if (RtxOptions::integrateIndirectMode() == IntegrateIndirectMode::ReSTIRGI) {
      ONCE(Logger::warn("[RTX Sparse Rendering] ReSTIR GI indirect illumination is not supported with sparse rendering; sparse rendering will not run. "
                        "It will resume automatically when another indirect illumination mode is selected."));
      return false;
    }

    // Runs before the capacity check, because unsupported devices also get zero capacity
    // and this check logs the real reason.
    if (!checkCompactActivePixelsRequirements()) {
      return false;
    }

    // Runs before the capacity check for the same reason.
    const VkExtent3D& downscaledExtent = device()->getCommon()->getResources().getDownscaleDimensions();
    if (calculateSamplingRate(downscaledExtent.width * downscaledExtent.height) > Options::maxSamplingRate()) {
      ONCE(Logger::info("[RTX Sparse Rendering] The sampling rate for this render resolution exceeds rtx.sparseRendering.maxSamplingRate; sparse rendering will not run. "
                        "It will resume automatically at a higher render resolution or a lower sampling rate."));
      return false;
    }

    // The capacity is zero when the compacted storage exceeds the render extent or device limits.
    // See calculateCompactedStorageLayout.
    if (device()->getCommon()->getResources().getCompactedStorageCapacity() == 0) {
      ONCE(Logger::warn("[RTX Sparse Rendering] The compacted resources exceed the render extent or device limits; sparse rendering will not run. "
                        "It will resume automatically at a lower sampling rate or a higher render resolution."));
      return false;
    }

    return true;
  }

  bool SparseRendering::onActivation(Rc<DxvkContext>& ctx) {
    allocateImportanceReductionBuffer();
    m_hasValidHistory = false;
    return true;
  }

  void SparseRendering::onDeactivation() {
    m_importanceReductionBuffer = nullptr;
    m_hasValidHistory = false;
    m_resetTemporalVarianceAccumulation = true;
    m_sampleRateDebug.bufferGpu = nullptr;
    m_sampleRateDebug.bufferHost = nullptr;
    m_sampleRateDebug.wasEnabled = false;
    resetSampleRateDebugHistory();
  }

  void SparseRendering::onFrameBegin(Rc<DxvkContext>& ctx, const FrameBeginContext& frameBeginCtx) {
    RtxPass::onFrameBegin(ctx, frameBeginCtx);

    if (!isActive()) {
      return;
    }

    // Force disable dithering as it adds to correlation artifacts when using RR
    if (RtxOptions::enableFirstBounceLobeProbabilityDithering()) {
      ONCE(Logger::warn("[RTX] First bounce lobe probability dithering is not supported with Sparse Rendering enabled to avoid conflicts with DLSS Ray Reconstruction. It will be automatically disabled."));
      RtxOptions::enableFirstBounceLobeProbabilityDithering.setImmediately(false);
    }

    if (frameBeginCtx.resetHistory) {
      m_hasValidHistory = false;
      m_compactedHistoryFrameIndex = ~0u;
    }

    // Compact RTXDI reservoirs preserve the previous frame's sparse pixel mapping and reuse the older buffers for this frame.
    auto& rtOutput = device()->getCommon()->getResources().getRaytracingOutput();
    std::swap(rtOutput.m_sparseRenderingCompactedPixelIndices, rtOutput.m_sparseRenderingPreviousCompactedPixelIndices);
    std::swap(rtOutput.m_sparseRenderingTileActiveCounts, rtOutput.m_sparseRenderingPreviousTileActiveCounts);
    std::swap(rtOutput.m_sparseRenderingBlockRankOffsets, rtOutput.m_sparseRenderingPreviousBlockRankOffsets);

    updateImportanceResources(ctx, device()->getCommon()->getResources().getDownscaleDimensions());

    // The rate pass rewrites every pixel's rate each frame, so last frame's rates stay behind for the temporal variance map.
    Resources::Resource& previousPixelSamplingRate = rtOutput.m_sparseRenderingPreviousPixelSamplingRate;
    if (previousPixelSamplingRate.isValid()) {
      std::swap(rtOutput.m_sparseRenderingPixelSamplingRate, previousPixelSamplingRate);
    }

    if (frameBeginCtx.resetHistory || !m_hasValidHistory || Options::s_temporalVarianceMapDirty) {
      m_resetTemporalVarianceAccumulation = true;
    }
    Options::s_temporalVarianceMapDirty = false;
  }

  void SparseRendering::allocateImportanceReductionBuffer() {
    DxvkBufferCreateInfo info = {};
    info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_TRANSFER_BIT;
    info.access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    info.size = sizeof(ImportanceReduction);
    m_importanceReductionBuffer = device()->createBuffer(info,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer,
      "Sparse Rendering Importance Reduction Buffer");
  }

  bool SparseRendering::checkCompactActivePixelsRequirements() const {
    // compact_active_pixels.comp.slang supports 32-lane and 64-lane subgroups: the Phase-1 bitmap
    // fill packs WaveActiveBallot results into ballot.x (32-lane) or ballot.x/.y (64-lane), and
    // s_waveTotals is sized for COMPACT_ACTIVE_PIXELS_GROUP_SIZE / 32 waves (32 waves at 32-lane,
    // 16 waves at 64-lane). Subgroups smaller than 32 (e.g. 16-lane) would overflow s_waveTotals
    // and break the single-wave prefix fixup — reject unsupported subgroup sizes.
    const uint32_t subgroupSize = device()->properties().coreSubgroup.subgroupSize;
    if (subgroupSize != 32 && subgroupSize != 64) {
      ONCE(Logger::warn(str::format(
        "[RTX Sparse Rendering] Device subgroup size is ", subgroupSize,
        ", but compact_active_pixels.comp.slang requires 32 or 64. Sparse rendering will be disabled.")));
      return false;
    }

    // The RTXDI and integrate passes launch indirectly over the active-pixel list.
    if (!device()->features().khrDeviceRayTracingPipelineFeatures.rayTracingPipelineTraceRaysIndirect) {
      ONCE(Logger::warn("[RTX Sparse Rendering] Device does not support indirect ray dispatch. Sparse rendering will be disabled."));
      return false;
    }

    // The importance reduction, clamping sums and importance blur add floats atomically.
    if (Options::mode() != SparseRenderingMode::Uniform && !device()->features().extShaderAtomicFloat.shaderBufferFloat32AtomicAdd) {
      ONCE(Logger::warn("[RTX Sparse Rendering] Device does not support buffer float atomic add, which the Importance mode needs. "
                        "Sparse rendering will be disabled. Select the Uniform mode to use it on this device."));
      return false;
    }
    return true;
  }

  namespace {
    // The blue noise table isn't perfectly even, so slightly more pixels can be active than the rate predicts.
    // This adds room for them. At worst, 0.325% more pixels were active, across every case we measured.
    // Re-measure it if the blue noise table is replaced.
    constexpr double kBlueNoiseDistributionBound = 0.004;

    // Bounds the per-frame chance that a random selection overflows the capacity to one in a billion.
    // It covers only the random spread of the count. The rate already includes kBlueNoiseDistributionBound for the table's bias.
    // At 1080p internal and above, each further 0.02% of the active pixels past the capacity makes an overflow another factor of e less likely.
    // So an overflow drops about 0.02% of the active pixels, in the tiles that claim their storage last, which form a region of the screen.
    constexpr double kCapacityOverflowProbability = 1e-9;

    // Returns log2 of the width of the square blocks that the importance images hold one texel of. See importanceBlockShift in sparse_rendering.h.
    uint32_t calculateImportanceBlockShift() {
      return SparseRendering::Options::importancePerBlock() ? 1u : 0u;
    }

    // Returns the extent of the images that hold one texel per block of pixels, such as the importance and shadow edge maps.
    // Must match calculateImportanceResolution() in sparse_rendering.slangh.
    VkExtent3D calculateImportanceExtent(const VkExtent3D& extent, uint32_t blockShift) {
      const uint32_t blockWidth = 1u << blockShift;
      return { (extent.width + blockWidth - 1u) >> blockShift, (extent.height + blockWidth - 1u) >> blockShift, 1u };
    }

    // Returns log2 of the width of the square blocks that the temporal variance map's own histories hold one texel of.
    // Must match calculateHistoryTexel() in temporal_variance_map.comp.slang.
    uint32_t calculateTemporalVarianceMapHistoryShift(uint32_t importanceBlockShift) {
      return SparseRendering::Options::halfResolution() && importanceBlockShift != 0u;
    }

    struct PerPixelSamplingRateClamps {
      float minRate;
      float maxRate;
    };

    // Returns the per-pixel rate clamps of Importance mode.
    PerPixelSamplingRateClamps calculatePerPixelSamplingRateClamps() {
      const float floorRate = SparseRendering::Options::importanceMinPerPixelSamplingRate();
      const float ceilingRate = SparseRendering::Options::maxPerPixelSamplingRate();
      return { std::min(floorRate, ceilingRate), std::max(floorRate, ceilingRate) };
    }

    // Returns the target rate that the shader uses, which Importance mode clamps to its per-pixel rate range.
    float calculateTargetSamplingRate(const float samplingRate, const SparseRenderingMode mode) {
      if (mode != SparseRenderingMode::Importance) {
        return samplingRate;
      }

      const PerPixelSamplingRateClamps clamps = calculatePerPixelSamplingRateClamps();
      return std::clamp(samplingRate, clamps.minRate, clamps.maxRate);
    }

    // Must match quantizeSamplingRate() in per_pixel_rate.slangh.
    uint32_t quantizeSamplingRate(const float samplingRate) {
      return uint32_t(std::round(std::clamp(samplingRate, 0.0f, 1.0f) * 255.0f));
    }

    // Returns the smallest delta that keeps P(count >= (1 + delta) * mu) under kCapacityOverflowProbability,
    // for a sum of independent Bernoulli trials whose expected total is at most mu.
    // Solves the Chernoff bound exp(-delta^2 * mu / (2 + delta)) for delta.
    double calculateChernoffMargin(const double mu) {
      if (mu <= 0.0) {
        return 0.0;
      }

      const double t = std::log(1.0 / kCapacityOverflowProbability);
      return (t + std::sqrt(t * t + 8.0 * mu * t)) / (2.0 * mu);
    }
  }

  float SparseRendering::calculateSamplingRate(const uint32_t pixelCount) {
    const RtxOption<float>& samplingRateOption = Options::samplingRateObject();
    const float minSamplingRate = samplingRateOption.getMinValue().value();

    if (!Options::enableAdaptiveSamplingRate()) {
      return std::clamp(Options::samplingRate(), minSamplingRate, samplingRateOption.getMaxValue().value());
    }

    // The raytracing resolution of 4K with DLSS Auto, where samplingRate was tuned.
    constexpr float kReferencePixelCount = 2227.0f * 1238.0f;

    const float maxSamplingRate = samplingRateOption.getMaxValue().value();
    const float scaledSamplingRate = Options::samplingRate() *
      std::pow(kReferencePixelCount / float(std::max(pixelCount, 1u)), Options::samplingRateResolutionExponent());
    const float calculatedSamplingRate = std::clamp(scaledSamplingRate, minSamplingRate, maxSamplingRate);

    // The quality interpolates in log space from the calculated rate at 0.5 to the bounds at 0 and 1,
    // so equal slider steps make about equal steps in image quality.
    // A quality of 1 reaches the full rate, so sparse rendering turns off once the rate passes Options::maxSamplingRate.
    const float quality = Options::quality();
    const float boundSamplingRate = quality >= 0.5f ? maxSamplingRate : minSamplingRate;
    const float qualitySamplingRate =
      calculatedSamplingRate * std::pow(boundSamplingRate / calculatedSamplingRate, std::abs(2.0f * quality - 1.0f));

    // Rounding can overshoot the bounds, so the result is kept within them.
    return std::clamp(qualitySamplingRate,
                      std::min(calculatedSamplingRate, boundSamplingRate),
                      std::max(calculatedSamplingRate, boundSamplingRate));
  }

  float SparseRendering::getSamplingRate() const {
    if (!isEnabled()) {
      return 1.0f;
    }

    const VkExtent3D& downscaledExtent = device()->getCommon()->getResources().getDownscaleDimensions();
    return calculateTargetSamplingRate(calculateSamplingRate(downscaledExtent.width * downscaledExtent.height), Options::mode());
  }

  float SparseRendering::calculateCapacityRate(const uint32_t pixelCount) {
    const bool blueNoise = Options::perPixelRateNoiseSource() == PerPixelRateNoiseSource::BlueNoise128x128x64x8;

    if (Options::mode() == SparseRenderingMode::Uniform) {
      const uint32_t level = quantizeSamplingRate(calculateSamplingRate(pixelCount));

      // With blue noise, a level passes floor(256 * level / 255) of the 256 noise values, so about that share of pixels is active.
      // The actual count can run slightly higher, because the blue noise table is not perfectly even and each draw reads it at a different offset.
      // kBlueNoiseDistributionBound adds headroom for those errors, so the capacity always fits every active pixel.
      if (blueNoise) {
        const uint32_t passingThresholds = level * 256u / 255u;
        return float(std::min(1.0, passingThresholds / 256.0 + kBlueNoiseDistributionBound));
      }

      // White noise passes each pixel independently, with probability equal to its quantized rate.
      const double rate = level / 255.0;
      return float(std::min(1.0, rate * (1.0 + calculateChernoffMargin(pixelCount * rate))));
    }

    // The importance rescale keeps the mean rate at the clamped target, and the min/max clamp only lowers it.
    // Quantizing a rate raises it by at most half a step,
    // and a level-j blue noise test passes at most j/255 plus the table's departure.
    // This estimate treats the rate map as uncorrelated with the noise.
    const PerPixelSamplingRateClamps clamps = calculatePerPixelSamplingRateClamps();
    const double targetRate = std::clamp(calculateSamplingRate(pixelCount), clamps.minRate, clamps.maxRate);
    const double noiseBias = blueNoise ? kBlueNoiseDistributionBound : 0.0;
    const double rate = targetRate + 0.5 / 255.0 + noiseBias;

    return float(std::min(1.0, rate * (1.0 + calculateChernoffMargin(pixelCount * rate))));
  }

  SparseRendering::CompactedStorageLayout SparseRendering::calculateCompactedStorageLayout(const VkExtent3D& downscaledExtent) const {
    CompactedStorageLayout layout;

    const uint32_t pixelCount = downscaledExtent.width * downscaledExtent.height;

    // Without sparse rendering a capacity of zero keeps the resources at the render extent,
    // and a row length of one keeps the storage mapping defined for any caller that reaches it regardless.
    layout.extent = downscaledExtent;
    layout.squaresPerRow = 1u;
    layout.capacity = 0u;

    if (!isEnabledAndSupported()) {
      return layout;
    }

    // Keeps the resources dense where isEnabled turns sparse rendering off for the rate.
    if (calculateSamplingRate(pixelCount) > Options::maxSamplingRate()) {
      return layout;
    }

    constexpr uint32_t kSquareSize = COMPACT_ACTIVE_PIXELS_STORAGE_SQUARE_SIZE;
    constexpr uint32_t kSquareArea = COMPACT_ACTIVE_PIXELS_STORAGE_SQUARE_AREA;

    // Quantized to whole squares so that nudging the capacity rate only changes the layout
    // when it actually changes the allocation. The resources are recreated whenever this function's result differs.
    const float capacityRate = calculateCapacityRate(pixelCount);
    const uint32_t requestedCapacity = uint32_t(std::ceil(pixelCount * capacityRate));
    const uint32_t usableSquares = std::max(1u, (requestedCapacity + kSquareArea - 1u) / kSquareArea);

    // Resources that stay at the render extent to alias are addressed at storage coordinates,
    // so the storage must not outgrow it in either axis.
    const uint32_t maxSquaresPerRow = downscaledExtent.width / kSquareSize;
    const uint32_t maxSquareRows = downscaledExtent.height / kSquareSize;

    // A square past the capacity absorbs stores from threads with no slot.
    const uint32_t requiredSquares = usableSquares + 1u;

    // When the render extent cannot hold them, packing would drop active pixels, so sparse rendering stays off instead.
    // See isEnabled. Only very high sampling rates or tiny render extents get here.
    if (requiredSquares > maxSquaresPerRow * maxSquareRows) {
      return layout;
    }

    // The loop finds the smallest rectangle of whole squares that holds the required squares.
    uint32_t squaresPerRow = 0u;
    uint32_t squareRows = 0u;

    for (uint32_t candidatePerRow = 1u; candidatePerRow <= maxSquaresPerRow; ++candidatePerRow) {
      const uint32_t candidateRows = (requiredSquares + candidatePerRow - 1u) / candidatePerRow;

      if (candidateRows > maxSquareRows) {
        continue;
      }

      if (squaresPerRow == 0u || candidatePerRow * candidateRows < squaresPerRow * squareRows) {
        squaresPerRow = candidatePerRow;
        squareRows = candidateRows;
      }
    }

    assert(squaresPerRow != 0u && "The full width always fits a square count within the render extent.");

    // The last square is the scratch one, and the padding before it is capacity like any other slot.
    const uint32_t capacity = std::min(pixelCount, (squaresPerRow * squareRows - 1u) * kSquareArea);

    // Neighbor caches and selection guides each store four uints per compacted slot.
    const VkDeviceSize selectionBufferSize = VkDeviceSize(capacity) * 4 * sizeof(uint32_t);
    const VkDeviceSize maxRange = device()->properties().core.properties.limits.maxStorageBufferRange;
    if (capacity > std::numeric_limits<uint32_t>::max() / 4 || selectionBufferSize > maxRange) {
      ONCE(Logger::warn(str::format("[RTX Sparse Rendering] RTXDI selection buffers exceed the device range or shader index limits at capacity ",
        capacity, ": buffer size ", selectionBufferSize, " bytes, maxStorageBufferRange ", maxRange,
        " bytes. Sparse rendering will not run.")));
      return layout;
    }

    // The compacted launches never exceed the capacity, so it bounds what the device has to dispatch.
    if (!checkCompactedLaunchLimits(capacity)) {
      return layout;
    }

    layout.extent = { squaresPerRow * kSquareSize, squareRows * kSquareSize, 1u };
    layout.squaresPerRow = squaresPerRow;
    layout.capacity = capacity;

    return layout;
  }

  void SparseRendering::createDownscaledResource(Rc<DxvkContext>& ctx, const VkExtent3D& downscaledExtent) {
    Resources::RaytracingOutput& rtOutput = device()->getCommon()->getResources().getRaytracingOutput();

    rtOutput.m_sparseRenderingActiveLocalPixelCoords =
      Resources::createImageResource(ctx, "Sparse Rendering Active Local Coords", downscaledExtent, VK_FORMAT_R16_UINT);
    // Counted from the tile's base, so 16 bits hold it.
    rtOutput.m_sparseRenderingCompactedPixelIndices =
      Resources::createImageResource(ctx, "Sparse Rendering Compacted Pixel Indices", downscaledExtent, VK_FORMAT_R16_UINT);
    const VkExtent3D tileExtent = util::computeBlockCount(
      downscaledExtent, VkExtent3D { COMPACT_ACTIVE_PIXELS_TILE_SIZE_X, COMPACT_ACTIVE_PIXELS_TILE_SIZE_Y, 1 });
    // The x channel holds the tile's active count, and the y channel holds the start of the tile's run in the compacted storage.
    // Consumers need both values and already pay for one tile-uniform read.
    rtOutput.m_sparseRenderingTileActiveCounts =
      Resources::createImageResource(ctx, "Sparse Rendering Tile Active Counts", tileExtent, VK_FORMAT_R32G32_UINT);

    if (device()->getCommon()->getResources().getCompactedStorageCapacity()) {
      rtOutput.m_sparseRenderingPreviousCompactedPixelIndices =
        Resources::createImageResource(ctx, "Sparse Rendering Previous Compacted Pixel Indices", downscaledExtent, VK_FORMAT_R16_UINT);
      rtOutput.m_sparseRenderingPreviousTileActiveCounts =
        Resources::createImageResource(ctx, "Sparse Rendering Previous Tile Active Counts", tileExtent, VK_FORMAT_R32G32_UINT);

      // Each texel describes an 8x4 screen block for RTXDI neighbor searches, including at inactive pixels.
      // The x channel holds the global list index of the block's first retained active pixel.
      // The y channel holds the block's retained active pixels as a Morton-ordered mask, so a search reaches them without the list.
      const VkExtent3D blockExtent = util::computeBlockCount(
        downscaledExtent, VkExtent3D { COMPACT_ACTIVE_PIXELS_BLOCK_SIZE_X, COMPACT_ACTIVE_PIXELS_BLOCK_SIZE_Y, 1 });
      rtOutput.m_sparseRenderingBlockRankOffsets =
        Resources::createImageResource(ctx, "Sparse Rendering Block Rank Offsets", blockExtent, VK_FORMAT_R32G32_UINT);
      rtOutput.m_sparseRenderingPreviousBlockRankOffsets =
        Resources::createImageResource(ctx, "Sparse Rendering Previous Block Rank Offsets", blockExtent, VK_FORMAT_R32G32_UINT);
    } else {
      rtOutput.m_sparseRenderingPreviousCompactedPixelIndices.reset();
      rtOutput.m_sparseRenderingPreviousTileActiveCounts.reset();
      rtOutput.m_sparseRenderingBlockRankOffsets.reset();
      rtOutput.m_sparseRenderingPreviousBlockRankOffsets.reset();
    }

    m_compactedHistoryFrameIndex = ~0u;
    rtOutput.m_sparseRenderingPixelSamplingRate =
      Resources::createImageResource(ctx, "Sparse Rendering Pixel Sampling Rate", downscaledExtent, VK_FORMAT_R8_UNORM);

    updateImportanceResources(ctx, downscaledExtent);

    // The new images start zero-filled, so the accumulation and the history start over.
    m_resetTemporalVarianceAccumulation = true;
    m_hasValidHistory = false;

    const VkExtent3D blockSize = { ACTIVE_PIXEL_MASK_BLOCK_WIDTH, ACTIVE_PIXEL_MASK_BLOCK_HEIGHT, 1u };
    const VkExtent3D maskExtent = util::computeBlockCount(downscaledExtent, blockSize);
    m_activePixelMaskExtent = maskExtent;
    rtOutput.m_sparseRenderingActivePixelMask =
      Resources::createImageResource(ctx, "Sparse Rendering Active Pixel Mask", maskExtent, VK_FORMAT_R8_UINT);

    allocateActivePixelListBuffers(ctx, rtOutput);
  }

  bool SparseRendering::usesThinGeometryHold() {
    return Options::mode() == SparseRenderingMode::Importance &&
           Options::importanceAliasingWeight() > 0.0f &&
           Options::importanceThinGeometryHoldFrames() > 0;
  }

  bool SparseRendering::usesUnstableThinFeatures() {
    return Options::mode() == SparseRenderingMode::Importance && Options::importanceUnstableThinBoostWeight() > 0.0f;
  }

  void SparseRendering::updateUnstableThinFeatureResources(Rc<DxvkContext>& ctx, const VkExtent3D& downscaledExtent) {
    Resources::RaytracingOutput& rtOutput = device()->getCommon()->getResources().getRaytracingOutput();
    Resources::Resource* hold = rtOutput.m_sparseRenderingUnstableThinFeatures;

    if (!usesUnstableThinFeatures()) {
      hold[0].reset();
      hold[1].reset();
      return;
    }

    // The new images start zero-filled, which flags no pixels, and the pass skips its first frame until the GBuffer has written a guide.
    if (!hold[0].isValid() || hold[0].image->info().extent != downscaledExtent) {
      hold[0] = Resources::createImageResource(ctx, "Sparse Rendering Unstable Thin Features 0", downscaledExtent, VK_FORMAT_R8_UINT);
      hold[1] = Resources::createImageResource(ctx, "Sparse Rendering Unstable Thin Features 1", downscaledExtent, VK_FORMAT_R8_UINT);
      m_hasUnstableThinFeatureHistory = false;
    }
  }

  void SparseRendering::updateImportanceResources(Rc<DxvkContext>& ctx, const VkExtent3D& downscaledExtent) {
    Resources::RaytracingOutput& rtOutput = device()->getCommon()->getResources().getRaytracingOutput();

    updateUnstableThinFeatureResources(ctx, downscaledExtent);

    // The importance passes write these at every block before the rate pass reads them, so they need no reset.
    // They hold one texel per block of pixels, as do the reveal mask, the importance depth and the shadow edge images below.
    // See calculateImportanceResolution in sparse_rendering.slangh.
    m_importanceBlockShift = calculateImportanceBlockShift();
    const VkExtent3D importanceExtent = calculateImportanceExtent(downscaledExtent, m_importanceBlockShift);

    // The temporal variance map's own histories hold one texel per block that it evaluates.
    // A change of block width reallocates them, and the new images start zero-filled, which restarts them.
    const VkExtent3D historyExtent =
      calculateImportanceExtent(downscaledExtent, calculateTemporalVarianceMapHistoryShift(m_importanceBlockShift));

    Resources::Resource& importance = rtOutput.m_sparseRenderingImportance;
    if (Options::mode() == SparseRenderingMode::Uniform) {
      importance.reset();
      rtOutput.m_sparseRenderingCombinedImportance.reset();
    } else if (!importance.isValid() || importance.image->info().extent != importanceExtent) {
      importance = Resources::createImageResource(ctx, "Sparse Rendering Importance", importanceExtent, VK_FORMAT_R16_SFLOAT);
      rtOutput.m_sparseRenderingCombinedImportance =
        Resources::createImageResource(ctx, "Sparse Rendering Combined Importance", importanceExtent, VK_FORMAT_R16_SFLOAT);
    }

    if (Options::mode() != SparseRenderingMode::Importance) {
      rtOutput.m_sparseRenderingVarianceAndAverage[0].reset();
      rtOutput.m_sparseRenderingVarianceAndAverage[1].reset();
      rtOutput.m_sparseRenderingSignalImportance.reset();
      rtOutput.m_sparseRenderingShadowEdge.reset();
      rtOutput.m_sparseRenderingShadowEdgeImportance.reset();
      rtOutput.m_sparseRenderingGuideLinearViewZ[0].reset();
      rtOutput.m_sparseRenderingGuideLinearViewZ[1].reset();
      rtOutput.m_sparseRenderingFarthestLinearViewZ.reset();
      rtOutput.m_sparseRenderingPreviousPixelSamplingRate.reset();
      rtOutput.m_sparseRenderingDisocclusion.reset();
      rtOutput.m_sparseRenderingDisocclusionDense.reset();
      rtOutput.m_sparseRenderingNoiselessLuminance.reset();
      rtOutput.m_sparseRenderingLayerTransmittance.reset();
      rtOutput.m_sparseRenderingPsrTransmittance.reset();
      rtOutput.m_sparseRenderingDirectIlluminance[0].reset();
      rtOutput.m_sparseRenderingDirectIlluminance[1].reset();
      rtOutput.m_sparseRenderingDirectReflectedLuminance.reset();
      rtOutput.m_sparseRenderingAccumulatedDirectReflectedLuminance[0].reset();
      rtOutput.m_sparseRenderingAccumulatedDirectReflectedLuminance[1].reset();
      rtOutput.m_sparseRenderingSurprise[0].reset();
      rtOutput.m_sparseRenderingSurprise[1].reset();
      rtOutput.m_sparseRenderingHistoryLinearViewZ[0].reset();
      rtOutput.m_sparseRenderingHistoryLinearViewZ[1].reset();
      rtOutput.m_sparseRenderingThinGeometryHold.reset();
      rtOutput.m_sparseRenderingImportanceDepth.reset();
      rtOutput.m_sparseRenderingRevealMask.reset();
      rtOutput.m_sparseRenderingBlurredImportance.reset();
      rtOutput.m_sparseRenderingImportanceBlurScratch.reset();
      return;
    }

    // The importance pass writes the mask at every block before the blurs read it, so it needs no reset.
    Resources::Resource& revealMask = rtOutput.m_sparseRenderingRevealMask;
    const bool blursShadowEdges = Options::usesShadowEdges() && Options::importanceShadowEdgeBlurRadius() > 0;
    const bool runsBlurs = Options::usesImportanceBlur() || blursShadowEdges;
    if (!runsBlurs || !(Options::importanceDisocclusionWeight() > 0.0f)) {
      revealMask.reset();
    } else if (!revealMask.isValid() || revealMask.image->info().extent != importanceExtent) {
      revealMask = Resources::createImageResource(ctx, "Sparse Rendering Reveal Mask", importanceExtent, VK_FORMAT_R8_UNORM);
    }

    // The new image starts zero-filled, which holds nothing.
    Resources::Resource& thinGeometryHold = rtOutput.m_sparseRenderingThinGeometryHold;
    if (!usesThinGeometryHold()) {
      thinGeometryHold.reset();
    } else if (!thinGeometryHold.isValid() || thinGeometryHold.image->info().extent != historyExtent) {
      thinGeometryHold = Resources::createImageResource(ctx, "Sparse Rendering Thin Geometry Hold", historyExtent, VK_FORMAT_R8_UINT);
    }

    // The importance pass writes the depth at every block before the blurs read it, so it needs no reset.
    Resources::Resource& importanceDepth = rtOutput.m_sparseRenderingImportanceDepth;
    if (!runsBlurs || !Options::importanceDepthAwareSmoothing()) {
      importanceDepth.reset();
    } else if (!importanceDepth.isValid() || importanceDepth.image->info().extent != importanceExtent) {
      importanceDepth = Resources::createImageResource(ctx, "Sparse Rendering Importance Depth", importanceExtent, VK_FORMAT_R16_SFLOAT);
    }

    // The blur writes this at every block before it is read, so it needs no reset.
    Resources::Resource& blurredImportance = rtOutput.m_sparseRenderingBlurredImportance;
    if (!Options::usesImportanceBlur()) {
      blurredImportance.reset();
    } else if (!blurredImportance.isValid() || blurredImportance.image->info().extent != importanceExtent) {
      blurredImportance = Resources::createImageResource(ctx, "Sparse Rendering Blurred Importance", importanceExtent, VK_FORMAT_R16_SFLOAT);
    }

    // The full pass writes this mask at every pixel before the temporal variance map reads it, so it needs no reset.
    Resources::Resource& disocclusionDense = rtOutput.m_sparseRenderingDisocclusionDense;
    if (!Options::useDisocclusion()) {
      disocclusionDense.reset();
    } else if (!disocclusionDense.isValid() || disocclusionDense.image->info().extent != downscaledExtent) {
      disocclusionDense = Resources::createImageResource(ctx, "Sparse Rendering Disocclusion Dense", downscaledExtent, VK_FORMAT_R8_UNORM);
    }

    // Composite and the full GBuffer write these at every pixel before the temporal variance map reads them, so they need no reset either.
    Resources::Resource& noiselessLuminance = rtOutput.m_sparseRenderingNoiselessLuminance;
    Resources::Resource& layerTransmittance = rtOutput.m_sparseRenderingLayerTransmittance;
    if (!Options::importanceDiscountNoiseless()) {
      noiselessLuminance.reset();
      layerTransmittance.reset();
    } else if (!noiselessLuminance.isValid() || noiselessLuminance.image->info().extent != downscaledExtent) {
      noiselessLuminance = Resources::createImageResource(ctx, "Sparse Rendering Noiseless Luminance", downscaledExtent, VK_FORMAT_R16_SFLOAT);
      layerTransmittance = Resources::createImageResource(ctx, "Sparse Rendering Layer Transmittance", downscaledExtent, VK_FORMAT_R8_UNORM);
    }

    Resources::Resource& psrTransmittance = rtOutput.m_sparseRenderingPsrTransmittance;
    if (Options::importancePsrRefractorWeight() <= 0.0f || Options::importancePsrRefractorTransmittanceRange() <= 0.0f) {
      psrTransmittance.reset();
    } else if (!psrTransmittance.isValid() || psrTransmittance.image->info().extent != downscaledExtent) {
      psrTransmittance = Resources::createImageResource(ctx, "Sparse Rendering PSR Transmittance", downscaledExtent, VK_FORMAT_R8_UNORM);
    }

    // The new images start zero-filled, which holds no samples, so the accumulation starts over by itself.
    Resources::Resource* directIlluminance = rtOutput.m_sparseRenderingDirectIlluminance;
    if (!Options::usesDirectIlluminance() || !device()->getCommon()->getResources().areRtxdiIlluminanceResourcesAllocated()) {
      directIlluminance[0].reset();
      directIlluminance[1].reset();
    } else if (!directIlluminance[0].isValid() || directIlluminance[0].image->info().extent != historyExtent) {
      directIlluminance[0] = Resources::createImageResource(ctx, "Sparse Rendering Direct Illuminance 0", historyExtent, VK_FORMAT_R16G16B16A16_SFLOAT);
      directIlluminance[1] = Resources::createImageResource(ctx, "Sparse Rendering Direct Illuminance 1", historyExtent, VK_FORMAT_R16G16B16A16_SFLOAT);
    }

    // The new accumulation images start zero-filled, which holds no samples, so the accumulation starts over by itself.
    Resources::Resource& directReflectedLuminance = rtOutput.m_sparseRenderingDirectReflectedLuminance;
    Resources::Resource* accumulatedDirectReflectedLuminance = rtOutput.m_sparseRenderingAccumulatedDirectReflectedLuminance;
    if (!Options::usesShadowEdgeReflectedLight() || !directIlluminance[0].isValid()) {
      directReflectedLuminance.reset();
      accumulatedDirectReflectedLuminance[0].reset();
      accumulatedDirectReflectedLuminance[1].reset();
    } else {
      if (!directReflectedLuminance.isValid() || directReflectedLuminance.image->info().extent != downscaledExtent) {
        directReflectedLuminance = Resources::createImageResource(ctx, "Sparse Rendering Direct Reflected Luminance", downscaledExtent, VK_FORMAT_R16_SFLOAT);
      }
      if (!accumulatedDirectReflectedLuminance[0].isValid() || accumulatedDirectReflectedLuminance[0].image->info().extent != historyExtent) {
        accumulatedDirectReflectedLuminance[0] = Resources::createImageResource(
          ctx, "Sparse Rendering Accumulated Direct Reflected Luminance 0", historyExtent, VK_FORMAT_R16G16_SFLOAT);
        accumulatedDirectReflectedLuminance[1] = Resources::createImageResource(
          ctx, "Sparse Rendering Accumulated Direct Reflected Luminance 1", historyExtent, VK_FORMAT_R16G16_SFLOAT);
      }
    }

    // The shadow edge map holds a term and a depth for each block. See evaluateBlockTerms in temporal_variance_map.comp.slang.
    // A map left over from the other block width starts over zero-filled, which holds no shadow edges.
    Resources::Resource& shadowEdge = rtOutput.m_sparseRenderingShadowEdge;
    Resources::Resource& shadowEdgeImportance = rtOutput.m_sparseRenderingShadowEdgeImportance;
    if (!Options::usesShadowEdges() || !directIlluminance[0].isValid()) {
      shadowEdge.reset();
      shadowEdgeImportance.reset();
    } else if (!shadowEdge.isValid() || !shadowEdgeImportance.isValid() ||
               shadowEdge.image->info().extent != importanceExtent || shadowEdgeImportance.image->info().extent != importanceExtent) {
      shadowEdge = Resources::createImageResource(ctx, "Sparse Rendering Shadow Edge", importanceExtent, VK_FORMAT_R16G16_SFLOAT);
      shadowEdgeImportance = Resources::createImageResource(ctx, "Sparse Rendering Shadow Edge Importance", importanceExtent, VK_FORMAT_R16_SFLOAT);
    }

    // The horizontal blur pass writes the sums at every block before the vertical pass reads them, so this needs no reset.
    Resources::Resource& importanceBlurScratch = rtOutput.m_sparseRenderingImportanceBlurScratch;
    if (!Options::usesImportanceBlur() && !(blursShadowEdges && shadowEdgeImportance.isValid())) {
      importanceBlurScratch.reset();
    } else if (!importanceBlurScratch.isValid() || importanceBlurScratch.image->info().extent != importanceExtent) {
      importanceBlurScratch = Resources::createImageResource(ctx, "Sparse Rendering Importance Blur Scratch", importanceExtent, VK_FORMAT_R16G16_SFLOAT);
    }

    // The new images start zero-filled, which holds no surprises.
    Resources::Resource* surprise = rtOutput.m_sparseRenderingSurprise;
    if (!Options::propagateSurprises()) {
      surprise[0].reset();
      surprise[1].reset();
    } else if (!surprise[0].isValid() || surprise[0].image->info().extent != historyExtent) {
      surprise[0] = Resources::createImageResource(ctx, "Sparse Rendering Surprise 0", historyExtent, VK_FORMAT_R8_UNORM);
      surprise[1] = Resources::createImageResource(ctx, "Sparse Rendering Surprise 1", historyExtent, VK_FORMAT_R8_UNORM);
    }

    // Only the half resolution variant reads these. They match the guide's R32F, so a miss still equals missLinearViewZ.
    Resources::Resource* historyLinearViewZ = rtOutput.m_sparseRenderingHistoryLinearViewZ;
    if (calculateTemporalVarianceMapHistoryShift(m_importanceBlockShift) == 0u) {
      historyLinearViewZ[0].reset();
      historyLinearViewZ[1].reset();
    } else if (!historyLinearViewZ[0].isValid() || historyLinearViewZ[0].image->info().extent != historyExtent) {
      historyLinearViewZ[0] = Resources::createImageResource(ctx, "Sparse Rendering History Linear View Z 0", historyExtent, VK_FORMAT_R32_SFLOAT);
      historyLinearViewZ[1] = Resources::createImageResource(ctx, "Sparse Rendering History Linear View Z 1", historyExtent, VK_FORMAT_R32_SFLOAT);
      m_resetTemporalVarianceAccumulation = true;
    }

    // Each texel packs the average, the variance and the history length. See temporal_variance_map.slangh.
    Resources::Resource* varianceAndAverage = rtOutput.m_sparseRenderingVarianceAndAverage;
    if (!varianceAndAverage[0].isValid() || varianceAndAverage[0].image->info().extent != historyExtent) {
      varianceAndAverage[0] =
        Resources::createImageResource(ctx, "Sparse Rendering Variance And Average 0", historyExtent, VK_FORMAT_R32G32_UINT);
      varianceAndAverage[1] =
        Resources::createImageResource(ctx, "Sparse Rendering Variance And Average 1", historyExtent, VK_FORMAT_R32G32_UINT);
      m_resetTemporalVarianceAccumulation = true;
    }

    const Resources::Resource& signalImportance = rtOutput.m_sparseRenderingSignalImportance;
    if (signalImportance.isValid() && signalImportance.image->info().extent == downscaledExtent) {
      return;
    }

    rtOutput.m_sparseRenderingSignalImportance =
      Resources::createImageResource(ctx, "Sparse Rendering Signal Importance", downscaledExtent, VK_FORMAT_R16_SFLOAT);
    rtOutput.m_sparseRenderingGuideLinearViewZ[0] =
      Resources::createImageResource(ctx, "Sparse Rendering Guide Linear View Z 0", downscaledExtent, VK_FORMAT_R32_SFLOAT);
    rtOutput.m_sparseRenderingGuideLinearViewZ[1] =
      Resources::createImageResource(ctx, "Sparse Rendering Guide Linear View Z 1", downscaledExtent, VK_FORMAT_R32_SFLOAT);
    rtOutput.m_sparseRenderingFarthestLinearViewZ =
      Resources::createImageResource(ctx, "Sparse Rendering Farthest Linear View Z", downscaledExtent, VK_FORMAT_R32_SFLOAT);
    rtOutput.m_sparseRenderingPreviousPixelSamplingRate =
      Resources::createImageResource(ctx, "Sparse Rendering Previous Pixel Sampling Rate", downscaledExtent, VK_FORMAT_R8_UNORM);

    // The lean pass writes one texel per 2x2 block. See leanOutputCoordinate.
    const VkExtent3D leanExtent = { (downscaledExtent.width + 1) / 2, (downscaledExtent.height + 1) / 2, 1 };
    rtOutput.m_sparseRenderingDisocclusion =
      Resources::createImageResource(ctx, "Sparse Rendering Disocclusion", leanExtent, VK_FORMAT_R8_UNORM);

    // The new images start zero-filled, so the accumulation and the history start over.
    m_resetTemporalVarianceAccumulation = true;
    m_hasValidHistory = false;
    m_hasFarthestLinearViewZ = false;
  }

  void SparseRendering::allocateActivePixelListBuffers(Rc<DxvkContext>& ctx, Resources::RaytracingOutput& rtOutput) const {
    DxvkBufferCreateInfo listInfo = {};
    listInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    listInfo.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_TRANSFER_BIT;
    listInfo.access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;

    // An entry holds only the pixel coordinate, because its position in the list is already the global compacted index,
    // which is all the storage coordinate needs. Pixels past the capacity get no entry.
    const uint32_t capacity = device()->getCommon()->getResources().getCompactedStorageCapacity();
    listInfo.size = VkDeviceSize(std::max(1u, capacity)) * sizeof(uint32_t);

    rtOutput.m_sparseRenderingActivePixelCoords = device()->createBuffer(listInfo,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer,
      "Sparse Rendering Active Pixel Coords");

    DxvkBufferCreateInfo countInfo = listInfo;
    countInfo.size = sizeof(uint32_t) * COMPACT_ACTIVE_PIXELS_COUNT_SLOT_COUNT;
    rtOutput.m_sparseRenderingActivePixelCount = device()->createBuffer(countInfo,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer,
      "Sparse Rendering Active Pixel Count");

    // The ray tracing args are read through a device address, so they additionally need the address usage bit.
    DxvkBufferCreateInfo argsInfo = {};
    argsInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    argsInfo.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                      VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    argsInfo.access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                      VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    argsInfo.size = sizeof(VkTraceRaysIndirectCommandKHR);
    rtOutput.m_sparseRenderingTraceRaysIndirectArgs = device()->createBuffer(argsInfo,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer,
      "Sparse Rendering Trace Rays Indirect Args");

    argsInfo.size = sizeof(VkDispatchIndirectCommand);
    rtOutput.m_sparseRenderingDispatchIndirectArgs = device()->createBuffer(argsInfo,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer,
      "Sparse Rendering Dispatch Indirect Args");

    // A launch reading these before the args pass has written them would otherwise take uninitialized device memory
    // as its dimensions, which hangs the GPU rather than failing visibly.
    ctx->clearBuffer(rtOutput.m_sparseRenderingTraceRaysIndirectArgs, 0, rtOutput.m_sparseRenderingTraceRaysIndirectArgs->info().size, 0);
    ctx->clearBuffer(rtOutput.m_sparseRenderingDispatchIndirectArgs, 0, rtOutput.m_sparseRenderingDispatchIndirectArgs->info().size, 0);
    ctx->clearBuffer(rtOutput.m_sparseRenderingActivePixelCount, 0, rtOutput.m_sparseRenderingActivePixelCount->info().size, 0);
  }

  void SparseRendering::releaseDownscaledResource() {
    Resources::RaytracingOutput& rtOutput = device()->getCommon()->getResources().getRaytracingOutput();
    rtOutput.m_sparseRenderingActiveLocalPixelCoords.reset();
    rtOutput.m_sparseRenderingCompactedPixelIndices.reset();
    rtOutput.m_sparseRenderingTileActiveCounts.reset();
    rtOutput.m_sparseRenderingPixelSamplingRate.reset();
    rtOutput.m_sparseRenderingActivePixelMask.reset();
    rtOutput.m_sparseRenderingImportance.reset();
    rtOutput.m_sparseRenderingCombinedImportance.reset();
    rtOutput.m_sparseRenderingBlurredImportance.reset();
    rtOutput.m_sparseRenderingImportanceBlurScratch.reset();
    rtOutput.m_sparseRenderingImportanceDepth.reset();
    rtOutput.m_sparseRenderingRevealMask.reset();
    rtOutput.m_sparseRenderingVarianceAndAverage[0].reset();
    rtOutput.m_sparseRenderingVarianceAndAverage[1].reset();
    rtOutput.m_sparseRenderingSignalImportance.reset();
    rtOutput.m_sparseRenderingShadowEdge.reset();
    rtOutput.m_sparseRenderingShadowEdgeImportance.reset();
    rtOutput.m_sparseRenderingGuideLinearViewZ[0].reset();
    rtOutput.m_sparseRenderingGuideLinearViewZ[1].reset();
    rtOutput.m_sparseRenderingFarthestLinearViewZ.reset();
    rtOutput.m_sparseRenderingPreviousPixelSamplingRate.reset();
    rtOutput.m_sparseRenderingDisocclusion.reset();
    rtOutput.m_sparseRenderingDisocclusionDense.reset();
    rtOutput.m_sparseRenderingNoiselessLuminance.reset();
    rtOutput.m_sparseRenderingLayerTransmittance.reset();
    rtOutput.m_sparseRenderingPsrTransmittance.reset();
    rtOutput.m_sparseRenderingDirectIlluminance[0].reset();
    rtOutput.m_sparseRenderingDirectIlluminance[1].reset();
    rtOutput.m_sparseRenderingDirectReflectedLuminance.reset();
    rtOutput.m_sparseRenderingAccumulatedDirectReflectedLuminance[0].reset();
    rtOutput.m_sparseRenderingAccumulatedDirectReflectedLuminance[1].reset();
    rtOutput.m_sparseRenderingSurprise[0].reset();
    rtOutput.m_sparseRenderingSurprise[1].reset();
    rtOutput.m_sparseRenderingHistoryLinearViewZ[0].reset();
    rtOutput.m_sparseRenderingHistoryLinearViewZ[1].reset();
    rtOutput.m_sparseRenderingThinGeometryHold.reset();
    rtOutput.m_sparseRenderingUnstableThinFeatures[0].reset();
    rtOutput.m_sparseRenderingUnstableThinFeatures[1].reset();
    rtOutput.m_sparseRenderingActivePixelCoords = nullptr;
    rtOutput.m_sparseRenderingActivePixelCount = nullptr;
    rtOutput.m_sparseRenderingTraceRaysIndirectArgs = nullptr;
    rtOutput.m_sparseRenderingDispatchIndirectArgs = nullptr;
    m_activePixelMaskExtent = { 0u, 0u, 0u };

    rtOutput.m_sparseRenderingPreviousCompactedPixelIndices.reset();
    rtOutput.m_sparseRenderingPreviousTileActiveCounts.reset();
    rtOutput.m_sparseRenderingBlockRankOffsets.reset();
    rtOutput.m_sparseRenderingPreviousBlockRankOffsets.reset();
    m_compactedHistoryFrameIndex = ~0u;
  }

  // The compacted launches are sized from a GPU-side count, so the limits have to hold for the largest count possible.
  bool SparseRendering::checkCompactedLaunchLimits(const uint32_t maxLaunchPixels) const {
    const auto& limits = device()->properties().core.properties.limits;
    const uint32_t requiredGroups = dxvk::util::ceilDivide(maxLaunchPixels, uint32_t(COMPACT_ACTIVE_PIXELS_CONSUMER_GROUP_SIZE));

    if (requiredGroups > limits.maxComputeWorkGroupCount[0]) {
      ONCE(Logger::warn(str::format("[RTX Sparse Rendering] The compacted launch needs ", requiredGroups,
                                    " compute workgroups but the device allows ", limits.maxComputeWorkGroupCount[0],
                                    "; sparse rendering will not run.")));
      return false;
    }

    // Trace rays counts invocations, and its width is capped by the compute group count times the group size.
    const uint64_t maxTraceRaysWidth = uint64_t(limits.maxComputeWorkGroupCount[0]) * limits.maxComputeWorkGroupSize[0];
    if (uint64_t(maxLaunchPixels) > maxTraceRaysWidth) {
      ONCE(Logger::warn(str::format("[RTX Sparse Rendering] The compacted launch needs an indirect ray dispatch width of ", maxLaunchPixels,
                                    " but the device allows ", maxTraceRaysWidth, "; sparse rendering will not run.")));
      return false;
    }

    return true;
  }

  bool SparseRendering::isEnabledByOptions() {
    if (!Options::enableSparseRendering() || Options::mode() == SparseRenderingMode::Off) {
      return false;
    }
    // See SparseRendering::isEnabled() for explanation on why these checks are necessary.
    if (!RtxOptions::isRayReconstructionEnabled()) {
      return false;
    }
    if (RtxOptions::integrateIndirectMode() == IntegrateIndirectMode::ReSTIRGI) {
      return false;
    }
    return true;
  }

  bool SparseRendering::isEnabledAndSupported() const {
    return isEnabledByOptions() &&
           device()->getCommon()->metaRayReconstruction().useRayReconstruction() &&
           checkCompactActivePixelsRequirements();
  }

  bool SparseRendering::resamplesNrcTrainingPaths(const bool nrcIsActive) const {
    // Deliberately not gated on NrcOptions::trainCache(): update rows are dispatched regardless of it, and they
    // rely on this staying true to resolve their GBuffer pixel through the query-pixel map.
    return nrcIsActive && isActive();
  }

  void SparseRendering::dispatchCompactedConsumer(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput, const VkExtent3D& workgroups) {
    if (rtOutput.m_raytraceArgs.sparseRenderingArgs.mode != SparseRenderingMode::Off) {
      ctx.bindDrawBuffers(
        DxvkBufferSlice(rtOutput.m_sparseRenderingDispatchIndirectArgs, 0, sizeof(VkDispatchIndirectCommand)),
        DxvkBufferSlice());
      ctx.dispatchIndirect(0);
    } else {
      ctx.dispatch(workgroups.width, workgroups.height, workgroups.depth);
    }
  }

  void SparseRendering::prewarmShaders(DxvkPipelineManager& pipelineManager) const {
    if (!isEnabledByOptions() || !checkCompactActivePixelsRequirements()) {
      return;
    }

    ActivePixelSamplingRateShader::getShader();
    CompactActivePixelsShader::getShader();
    if (Options::mode() != SparseRenderingMode::Uniform) {
      ImportanceReductionShader::getShader();
      ClampingSumsShader::getShader();
    }
    if (Options::mode() == SparseRenderingMode::Importance) {
      if (calculateTemporalVarianceMapHistoryShift(calculateImportanceBlockShift()) != 0u) {
        GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, TemporalVarianceMapShader, temporal_variance_map_half);
      } else {
        TemporalVarianceMapShader::getShader();
      }
      if (Options::usesImportanceBlur() || (Options::usesShadowEdges() && Options::importanceShadowEdgeBlurRadius() > 0)) {
        ImportanceBlurShader::getShader();
        GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, ImportanceBlurShader, importance_blur_vertical);
      }
    }
    if (usesUnstableThinFeatures()) {
      UnstableThinFeaturesShader::getShader();
    }
    if (Options::showSampleRateDebugInfo()) {
      SampleRateDebugStatsShader::getShader();
    }
  }

  void SparseRendering::dispatch(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput) {
    if (!isActive()) {
      return;
    }

    ScopedGpuProfileZone(&ctx, "Sparse Rendering");

    ctx.setFramePassStage(RtxFramePassStage::SparseRendering);

    ctx.bindCommonRayTracingResources(rtOutput);

    dispatchImportanceReduction(ctx, rtOutput);
    dispatchImportanceBlur(ctx, rtOutput);
    dispatchClampingSums(ctx, rtOutput);
    dispatchActivePixelSamplingRate(ctx, rtOutput);
    if (Options::showSampleRateDebugInfo()) {
      dispatchSampleRateDebugStats(ctx, rtOutput);
    } else {
      m_sampleRateDebug.wasEnabled = false;
      m_sampleRateDebug.hasValidReadback = false;
    }
    dispatchCompactActivePixels(ctx, rtOutput);

    m_hasValidHistory = true;
  }

  void SparseRendering::dispatchImportanceReduction(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput) {
    // Uniform mode reads neither the importance nor its reduction. See calculatePixelSamplingRate.
    if (m_importanceReductionBuffer == nullptr ||
        rtOutput.m_raytraceArgs.sparseRenderingArgs.mode == SparseRenderingMode::Uniform) {
      return;
    }

    ScopedGpuProfileZone(&ctx, "Sparse Rendering Importance Reduction");

    // Zero-clear the sum and the clamping fields so the per-threadgroup atomics start from identity.
    const ImportanceReduction clearValues = {};
    ctx.writeToBuffer(m_importanceReductionBuffer, 0, sizeof(clearValues), &clearValues);

    ctx.bindShader(VK_SHADER_STAGE_COMPUTE_BIT, ImportanceReductionShader::getShader());

    // Inputs
    // The signal importance holds last frame's data, because the temporal variance map pass writes it after DLSS-RR.
    // The lean pass has just written this frame's motion and disocclusion.
    ctx.bindResourceView(IMPORTANCE_REDUCTION_BINDING_SIGNAL_IMPORTANCE_INPUT, rtOutput.m_sparseRenderingSignalImportance.view, nullptr);
    ctx.bindResourceView(IMPORTANCE_REDUCTION_BINDING_SHADOW_EDGE_INPUT, rtOutput.m_sparseRenderingShadowEdge.view, nullptr);
    ctx.bindResourceView(IMPORTANCE_REDUCTION_BINDING_LEAN_SCREEN_SPACE_MOTION_INPUT, rtOutput.m_downscaled.primaryScreenSpaceMotionVectorDLSSRR.view, nullptr);
    ctx.bindResourceView(IMPORTANCE_REDUCTION_BINDING_LEAN_DISOCCLUSION_INPUT, rtOutput.m_sparseRenderingDisocclusion.view, nullptr);
    ctx.bindResourceView(IMPORTANCE_REDUCTION_BINDING_LEAN_LINEAR_VIEW_Z_INPUT, rtOutput.m_downscaled.primaryLinearViewZ.view, nullptr);
    // This is last frame's guide depth. The full GBuffer writes this frame's into the other slot later in the frame.
    ctx.bindResourceView(IMPORTANCE_REDUCTION_BINDING_PREVIOUS_GUIDE_LINEAR_VIEW_Z_INPUT,
      rtOutput.getPreviousSparseRenderingGuideLinearViewZ().view, nullptr);
    ctx.bindResourceSampler(IMPORTANCE_REDUCTION_BINDING_NEAREST_SAMPLER, ctx.getResourceManager().getSampler(
      VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
    // Last frame's flags, which the unstable thin feature pass wrote after last frame's GBuffer.
    ctx.bindResourceView(IMPORTANCE_REDUCTION_BINDING_UNSTABLE_THIN_FEATURES_INPUT,
      rtOutput.m_raytraceArgs.sparseRenderingArgs.importanceUnstableThinBoostWeight > 0.0f
        ? rtOutput.getPreviousSparseRenderingUnstableThinFeatures().view
        : nullptr, nullptr);

    // Outputs
    ctx.bindResourceBuffer(IMPORTANCE_REDUCTION_BINDING_BUFFER_OUTPUT,
      DxvkBufferSlice(m_importanceReductionBuffer, 0, m_importanceReductionBuffer->info().size));
    ctx.bindResourceView(IMPORTANCE_REDUCTION_BINDING_IMPORTANCE_OUTPUT, rtOutput.m_sparseRenderingImportance.view, nullptr);
    ctx.bindResourceView(IMPORTANCE_REDUCTION_BINDING_SHADOW_EDGE_IMPORTANCE_OUTPUT, rtOutput.m_sparseRenderingShadowEdgeImportance.view, nullptr);
    ctx.bindResourceView(IMPORTANCE_REDUCTION_BINDING_IMPORTANCE_DEPTH_OUTPUT, rtOutput.m_sparseRenderingImportanceDepth.view, nullptr);
    ctx.bindResourceView(IMPORTANCE_REDUCTION_BINDING_REVEAL_MASK_OUTPUT, rtOutput.m_sparseRenderingRevealMask.view, nullptr);

    // Each thread handles a block of pixels.
    const VkExtent3D extent =
      calculateImportanceExtent(rtOutput.m_downscaled.compositeOutputExtent, rtOutput.m_raytraceArgs.sparseRenderingArgs.importanceBlockShift);
    const VkExtent3D groupSize = { IMPORTANCE_REDUCTION_THREADGROUP_SIZE_WIDTH, IMPORTANCE_REDUCTION_THREADGROUP_SIZE_HEIGHT, 1u };
    const VkExtent3D workgroups = util::computeBlockCount(extent, groupSize);
    ctx.dispatch(workgroups.width, workgroups.height, workgroups.depth);
  }

  void SparseRendering::dispatchImportanceBlur(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput) {
    const SparseRenderingArgs& sparseArgs = rtOutput.m_raytraceArgs.sparseRenderingArgs;
    const Resources::Resource& importance = rtOutput.m_sparseRenderingImportance;
    const Resources::Resource& blurScratch = rtOutput.m_sparseRenderingImportanceBlurScratch;
    const Resources::Resource& blurredImportance = rtOutput.m_sparseRenderingBlurredImportance;
    const Resources::Resource& shadowEdgeImportance = rtOutput.m_sparseRenderingShadowEdgeImportance;

    // getSparseRenderingRateImportance returns the blurred copy whenever it exists, so the importance blur runs whenever that image does.
    // The shadow edge blur runs only while the importance blur does not. See usesShadowEdgeBlur.
    const bool blursImportance = sparseArgs.mode == SparseRenderingMode::Importance && blurredImportance.isValid() && blurScratch.isValid();
    const bool blursShadowEdges = usesShadowEdgeBlur(rtOutput);
    if (m_importanceReductionBuffer == nullptr || (!blursImportance && !blursShadowEdges)) {
      return;
    }

    ScopedGpuProfileZone(&ctx, "Sparse Rendering Importance Blur");

    // The importance images hold one texel per block of pixels, so a radius in pixels spans the radius divided by the block width in texels, rounded up.
    // The standard deviation is half the radius in pixels, whatever the radius in texels.
    // The blur writes the blurred importance even when the option has just turned to 0, because the rate passes read it while it exists.
    const uint32_t blockShift = sparseArgs.importanceBlockShift;
    const VkExtent3D extent = calculateImportanceExtent(rtOutput.m_downscaled.compositeOutputExtent, blockShift);
    const uint32_t blockWidth = 1u << blockShift;
    const uint32_t radius = blursImportance
      ? static_cast<uint32_t>(std::clamp(Options::importanceBlurRadius(), 1, 64))
      : sparseArgs.shadowEdgeBlurRadius;

    ImportanceBlurArgs args = {};
    args.resolution = { extent.width, extent.height };
    args.pixelResolution = { rtOutput.m_downscaled.compositeOutputExtent.width, rtOutput.m_downscaled.compositeOutputExtent.height };
    args.radius = std::min((radius + blockWidth - 1u) >> blockShift, static_cast<uint32_t>(IMPORTANCE_BLUR_MAX_RADIUS));
    args.exponentScale = -2.0f * static_cast<float>(blockWidth * blockWidth) / static_cast<float>(std::max(radius * radius, 1u));
    args.blockShift = blockShift;
    args.useDepthAwareSmoothing = sparseArgs.useDepthAwareSmoothing;
    args.revealImportance = sparseArgs.keepsRevealsInSmoothing ? sparseArgs.importanceArgs.reprojection.disocclusionWeight : 0.0f;
    args.blursImportance = blursImportance;
    // The rate passes add the shadow edge term under the same conditions. See usesShadowEdgeImportance in sparse_rendering.slangh.
    args.includesShadowEdges = blursImportance && sparseArgs.shadowEdgeWeight > 0.0f && sparseArgs.hasValidHistory &&
                               !sparseArgs.resetTemporalVarianceAccumulation;

    // The passes that write a final image add their change of the importance to the reduction's sum, which the rate passes divide by.
    // See accumulateImportanceSumChange in importance_blur.slangh.
    // Every pass binds each of its slots, because the importance pass leaves other images bound to some of them.
    ctx.setPushConstantBank(DxvkPushConstantBank::RTX);
    ctx.bindResourceView(IMPORTANCE_BLUR_BINDING_IMPORTANCE_INPUT, importance.view, nullptr);
    ctx.bindResourceView(IMPORTANCE_BLUR_BINDING_IMPORTANCE_DEPTH_INPUT, rtOutput.m_sparseRenderingImportanceDepth.view, nullptr);
    ctx.bindResourceView(IMPORTANCE_BLUR_BINDING_REVEAL_MASK_INPUT, rtOutput.m_sparseRenderingRevealMask.view, nullptr);
    ctx.bindResourceBuffer(IMPORTANCE_BLUR_BINDING_REDUCTION_BUFFER_INPUT_OUTPUT,
      DxvkBufferSlice(m_importanceReductionBuffer, 0, m_importanceReductionBuffer->info().size));

    const VkExtent3D groupSize = { IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH, IMPORTANCE_BLUR_THREADGROUP_SIZE_HEIGHT, 1u };
    const VkExtent3D workgroups = util::computeBlockCount(extent, groupSize);

    // The passes blur the importance, combined with the shadow edge term, or else only the shadow edge importance.
    const bool readsShadowEdges = !blursImportance || args.includesShadowEdges;

    // The horizontal pass writes the sums over each block's row into the scratch.
    ctx.bindShader(VK_SHADER_STAGE_COMPUTE_BIT, ImportanceBlurShader::getShader());
    ctx.pushConstants(0, sizeof(args), &args);
    ctx.bindResourceView(IMPORTANCE_BLUR_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT, readsShadowEdges ? shadowEdgeImportance.view : nullptr, nullptr);
    ctx.bindResourceView(IMPORTANCE_BLUR_BINDING_SCRATCH_INPUT, nullptr, nullptr);
    ctx.bindResourceView(IMPORTANCE_BLUR_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT_OUTPUT, nullptr, nullptr);
    ctx.bindResourceView(IMPORTANCE_BLUR_BINDING_SCRATCH_OUTPUT, blurScratch.view, nullptr);
    ctx.bindResourceView(IMPORTANCE_BLUR_BINDING_IMPORTANCE_OUTPUT, nullptr, nullptr);
    ctx.dispatch(workgroups.width, workgroups.height, workgroups.depth);

    // The vertical pass writes the blurred importance, or else blurs the shadow edge importance in place.
    ctx.bindShader(VK_SHADER_STAGE_COMPUTE_BIT, GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, ImportanceBlurShader, importance_blur_vertical));
    ctx.pushConstants(0, sizeof(args), &args);
    ctx.bindResourceView(IMPORTANCE_BLUR_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT, args.includesShadowEdges ? shadowEdgeImportance.view : nullptr, nullptr);
    ctx.bindResourceView(IMPORTANCE_BLUR_BINDING_SCRATCH_INPUT, blurScratch.view, nullptr);
    ctx.bindResourceView(IMPORTANCE_BLUR_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT_OUTPUT, blursImportance ? nullptr : shadowEdgeImportance.view, nullptr);
    ctx.bindResourceView(IMPORTANCE_BLUR_BINDING_SCRATCH_OUTPUT, nullptr, nullptr);
    ctx.bindResourceView(IMPORTANCE_BLUR_BINDING_IMPORTANCE_OUTPUT, blursImportance ? blurredImportance.view : nullptr, nullptr);
    ctx.dispatch(workgroups.width, workgroups.height, workgroups.depth);
  }

  void SparseRendering::dispatchClampingSums(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput) {
    // Uniform mode skips the importance pass, which also clears the reduction buffer, and reads neither result.
    const SparseRenderingArgs& args = rtOutput.m_raytraceArgs.sparseRenderingArgs;
    if (m_importanceReductionBuffer == nullptr || args.mode == SparseRenderingMode::Uniform) {
      return;
    }

    ScopedGpuProfileZone(&ctx, "Sparse Rendering Clamping Sums");

    ctx.bindShader(VK_SHADER_STAGE_COMPUTE_BIT, ClampingSumsShader::getShader());

    // Inputs
    ctx.bindResourceView(CLAMPING_SUMS_BINDING_IMPORTANCE_INPUT, rtOutput.getSparseRenderingRateImportance().view, nullptr);
    ctx.bindResourceView(CLAMPING_SUMS_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT, rtOutput.m_sparseRenderingShadowEdgeImportance.view, nullptr);

    // Input-Outputs
    ctx.bindResourceBuffer(CLAMPING_SUMS_BINDING_BUFFER_INPUT_OUTPUT,
      DxvkBufferSlice(m_importanceReductionBuffer, 0, m_importanceReductionBuffer->info().size));

    // Outputs
    ctx.bindResourceView(CLAMPING_SUMS_BINDING_COMBINED_IMPORTANCE_OUTPUT, rtOutput.m_sparseRenderingCombinedImportance.view, nullptr);

    // Each thread handles a block of pixels.
    const VkExtent3D extent = calculateImportanceExtent(rtOutput.m_downscaled.compositeOutputExtent, args.importanceBlockShift);
    const VkExtent3D groupSize = { CLAMPING_SUMS_THREADGROUP_SIZE_WIDTH, CLAMPING_SUMS_THREADGROUP_SIZE_HEIGHT, 1u };
    const VkExtent3D workgroups = util::computeBlockCount(extent, groupSize);
    ctx.dispatch(workgroups.width, workgroups.height, workgroups.depth);
  }

  void SparseRendering::dispatchActivePixelSamplingRate(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput) {
    ScopedGpuProfileZone(&ctx, "Sparse Pixel Sampling Rate");

    ctx.bindShader(VK_SHADER_STAGE_COMPUTE_BIT, ActivePixelSamplingRateShader::getShader());

    // Inputs
    if (m_importanceReductionBuffer != nullptr) {
      ctx.bindResourceBuffer(ACTIVE_PIXEL_MASK_BINDING_IMPORTANCE_REDUCTION_BUFFER_INPUT,
        DxvkBufferSlice(m_importanceReductionBuffer, 0, m_importanceReductionBuffer->info().size));
    }
    ctx.bindResourceView(ACTIVE_PIXEL_MASK_BINDING_COMBINED_IMPORTANCE_INPUT, rtOutput.m_sparseRenderingCombinedImportance.view, nullptr);

    // Input-Outputs
    // Radiance cache update query-pixel reservoir, accumulated over active pixels. Only allocated while update-path
    // resampling is on, which is also the only case the shader touches it.
    Rc<DxvkImageView> updateQueryReservoirView = nullptr;
    if (rtOutput.m_raytraceArgs.sparseRenderingArgs.resampledNrcTrainingPaths) {
      updateQueryReservoirView = ctx.getCommonObjects()->metaNeuralRadianceCache().getTrainingQueryReservoir().view;
    } else if (rtOutput.m_raytraceArgs.sparseRenderingArgs.resampledSharcUpdatePaths) {
      updateQueryReservoirView = ctx.getCommonObjects()->metaSpatiallyHashedRadianceCache().getUpdateQueryReservoir().view;
    }
    ctx.bindResourceView(ACTIVE_PIXEL_MASK_BINDING_RADIANCE_CACHE_UPDATE_QUERY_RESERVOIR_INPUT_OUTPUT, updateQueryReservoirView, nullptr);

    // Outputs
    ctx.bindResourceView(ACTIVE_PIXEL_MASK_BINDING_ACTIVE_PIXEL_MASK_OUTPUT, rtOutput.m_sparseRenderingActivePixelMask.view, nullptr);
    ctx.bindResourceView(ACTIVE_PIXEL_MASK_BINDING_PIXEL_SAMPLING_RATE_OUTPUT, rtOutput.m_sparseRenderingPixelSamplingRate.view, nullptr);

    const VkExtent3D& extent = rtOutput.m_downscaled.compositeOutputExtent;
    const VkExtent3D groupSize = { ACTIVE_PIXEL_MASK_THREADGROUP_SIZE_WIDTH, ACTIVE_PIXEL_MASK_THREADGROUP_SIZE_HEIGHT, 1u };
    const VkExtent3D workgroups = util::computeBlockCount(extent, groupSize);
    ctx.dispatch(workgroups.width, workgroups.height, workgroups.depth);
  }

  void SparseRendering::resetSampleRateDebugHistory() {
    m_sampleRateDebug.hasValidReadback = false;
    m_sampleRateDebug.framesEnabled = 0;
    m_sampleRateDebug.selectedFraction = 0.f;
    m_sampleRateDebug.targetAvg = 0.f;
    m_sampleRateDebug.avgHistorySum = 0.0;
    m_sampleRateDebug.avgHistoryCount = 0;
    m_sampleRateDebug.avgHistoryMin = std::numeric_limits<float>::max();
    m_sampleRateDebug.avgHistoryMax = 0.f;
    m_sampleRateDebug.droppedCount = 0;
    m_sampleRateDebug.droppedShare = 0.f;
    m_sampleRateDebug.maxDroppedShare = 0.f;
    m_sampleRateDebug.droppedFrameCount = 0;
  }

  void SparseRendering::allocateSampleRateDebugBuffers() {
    if (m_sampleRateDebug.bufferGpu != nullptr) {
      return;
    }

    // The GPU record stays at offset 0 to keep its storage binding aligned. Only the host copy rotates per frame.
    const VkDeviceSize size = kMaxFramesInFlight * sizeof(SampleRateDebugStats);

    DxvkBufferCreateInfo gpuInfo = {};
    gpuInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    gpuInfo.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    gpuInfo.access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    gpuInfo.size = sizeof(SampleRateDebugStats);
    m_sampleRateDebug.bufferGpu = device()->createBuffer(gpuInfo,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer,
      "Sparse Rendering Sample Rate Debug GPU");

    DxvkBufferCreateInfo hostInfo = {};
    hostInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    hostInfo.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
    hostInfo.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
    hostInfo.size = size;
    m_sampleRateDebug.bufferHost = device()->createBuffer(hostInfo,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
      DxvkMemoryStats::Category::RTXBuffer,
      "Sparse Rendering Sample Rate Debug Host");

    SampleRateDebugStats* pHost = reinterpret_cast<SampleRateDebugStats*>(m_sampleRateDebug.bufferHost->mapPtr(0));
    for (uint32_t i = 0; i < kMaxFramesInFlight; i++) {
      pHost[i] = {};
    }
  }

  void SparseRendering::dispatchSampleRateDebugStats(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput) {
    if (!rtOutput.m_sparseRenderingActivePixelMask.isValid()) {
      return;
    }

    allocateSampleRateDebugBuffers();
    if (m_sampleRateDebug.bufferGpu == nullptr || m_sampleRateDebug.bufferHost == nullptr) {
      return;
    }

    if (!m_sampleRateDebug.wasEnabled) {
      resetSampleRateDebugHistory();
      m_sampleRateDebug.wasEnabled = true;
      m_sampleRateDebug.trackedMode = Options::mode();
    } else if (m_sampleRateDebug.trackedMode != Options::mode()) {
      resetSampleRateDebugHistory();
      m_sampleRateDebug.trackedMode = Options::mode();
    }

    const uint32_t frameIdx = ctx.getDevice()->getCurrentFrameId();
    const uint32_t readSlot = (frameIdx + 1u) % kMaxFramesInFlight;
    const uint32_t writeSlot = frameIdx % kMaxFramesInFlight;
    const VkDeviceSize slotSize = sizeof(SampleRateDebugStats);
    const VkDeviceSize readOffset = readSlot * slotSize;
    const VkDeviceSize writeOffset = writeSlot * slotSize;

    if (m_sampleRateDebug.framesEnabled >= kMaxFramesInFlight) {
      const SampleRateDebugStats stats =
        *reinterpret_cast<const SampleRateDebugStats*>(m_sampleRateDebug.bufferHost->mapPtr(readOffset));
      const uint32_t numPixels = m_sampleRateDebug.writeNumPixels[readSlot];
      if (numPixels > 0u) {
        const float rcpPixels = 1.0f / static_cast<float>(numPixels);
        m_sampleRateDebug.selectedFraction = static_cast<float>(stats.selectedCount) * rcpPixels;
        m_sampleRateDebug.targetAvg = m_sampleRateDebug.writeTargetAvg[readSlot];
        m_sampleRateDebug.hasValidReadback = true;

        m_sampleRateDebug.avgHistorySum += static_cast<double>(m_sampleRateDebug.selectedFraction);
        m_sampleRateDebug.avgHistoryCount += 1u;
        m_sampleRateDebug.avgHistoryMin = std::min(m_sampleRateDebug.avgHistoryMin, m_sampleRateDebug.selectedFraction);
        m_sampleRateDebug.avgHistoryMax = std::max(m_sampleRateDebug.avgHistoryMax, m_sampleRateDebug.selectedFraction);

        // Compaction keeps the first selected pixels up to its capacity and drops the rest. A capacity of 0 means the storage is dense.
        const uint32_t capacity = m_sampleRateDebug.writeCapacity[readSlot];
        m_sampleRateDebug.droppedCount = capacity > 0u && stats.selectedCount > capacity ? stats.selectedCount - capacity : 0u;
        m_sampleRateDebug.droppedShare = stats.selectedCount > 0u
          ? static_cast<float>(m_sampleRateDebug.droppedCount) / static_cast<float>(stats.selectedCount)
          : 0.f;
        m_sampleRateDebug.maxDroppedShare = std::max(m_sampleRateDebug.maxDroppedShare, m_sampleRateDebug.droppedShare);
        if (m_sampleRateDebug.droppedCount > 0u) {
          m_sampleRateDebug.droppedFrameCount += 1u;
        }
      }
    }

    ScopedGpuProfileZone(&ctx, "Sparse Rendering Sample Rate Debug Stats");

    const SampleRateDebugStats identity = {};
    ctx.writeToBuffer(m_sampleRateDebug.bufferGpu, 0, slotSize, &identity);

    ctx.bindShader(VK_SHADER_STAGE_COMPUTE_BIT, SampleRateDebugStatsShader::getShader());
    ctx.bindResourceView(SAMPLE_RATE_DEBUG_STATS_BINDING_ACTIVE_PIXEL_MASK_INPUT,
      rtOutput.m_sparseRenderingActivePixelMask.view, nullptr);
    ctx.bindResourceBuffer(SAMPLE_RATE_DEBUG_STATS_BINDING_BUFFER_OUTPUT,
      DxvkBufferSlice(m_sampleRateDebug.bufferGpu, 0, slotSize));

    const VkExtent3D& extent = rtOutput.m_downscaled.compositeOutputExtent;
    const VkExtent3D groupSize = {
      SAMPLE_RATE_DEBUG_STATS_THREADGROUP_SIZE_WIDTH,
      SAMPLE_RATE_DEBUG_STATS_THREADGROUP_SIZE_HEIGHT,
      1u };
    const VkExtent3D workgroups = util::computeBlockCount(extent, groupSize);
    ctx.dispatch(workgroups.width, workgroups.height, workgroups.depth);

    ctx.copyBuffer(m_sampleRateDebug.bufferHost, writeOffset,
                   m_sampleRateDebug.bufferGpu, 0, slotSize);

    m_sampleRateDebug.writeNumPixels[writeSlot] = extent.width * extent.height;
    // Records the target the shader used, which is auto-scaled, quantized in Uniform mode and clamped in Importance mode.
    const SparseRenderingArgs& args = rtOutput.m_raytraceArgs.sparseRenderingArgs;
    m_sampleRateDebug.writeTargetAvg[writeSlot] = args.mode == SparseRenderingMode::Uniform
      ? std::round(std::clamp(args.pixelSamplingRate, 0.0f, 1.0f) * 255.0f) / 255.0f
      : args.pixelSamplingRate;
    m_sampleRateDebug.writeCapacity[writeSlot] = args.compactedStorageCapacity;
    m_sampleRateDebug.framesEnabled += 1u;
  }

  void SparseRendering::dispatchCompactActivePixels(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput) {
    ScopedGpuProfileZone(&ctx, "Compact Active Pixels");

    ctx.bindShader(VK_SHADER_STAGE_COMPUTE_BIT, CompactActivePixelsShader::getShader());

    // Inputs
    ctx.bindResourceView(COMPACT_ACTIVE_PIXELS_BINDING_ACTIVE_PIXEL_MASK_INPUT, rtOutput.m_sparseRenderingActivePixelMask.view, nullptr);

    // Inputs/Outputs
    ctx.bindResourceBuffer(COMPACT_ACTIVE_PIXELS_BINDING_ACTIVE_PIXEL_COUNT_INPUT_OUTPUT,
                           optionalBufferSlice(rtOutput.m_sparseRenderingActivePixelCount));

    // Outputs
    ctx.bindResourceView(COMPACT_ACTIVE_PIXELS_BINDING_ACTIVE_LOCAL_PIXEL_COORDS_OUTPUT,
                         rtOutput.m_sparseRenderingActiveLocalPixelCoords.view, nullptr);
    ctx.bindResourceView(COMPACT_ACTIVE_PIXELS_BINDING_COMPACTED_PIXEL_INDICES_OUTPUT,
                         rtOutput.m_sparseRenderingCompactedPixelIndices.view, nullptr);
    ctx.bindResourceView(COMPACT_ACTIVE_PIXELS_BINDING_TILE_ACTIVE_COUNTS_OUTPUT,
                         rtOutput.m_sparseRenderingTileActiveCounts.view, nullptr);
    ctx.bindResourceView(COMPACT_ACTIVE_PIXELS_BINDING_BLOCK_RANK_OFFSETS_OUTPUT,
                         rtOutput.m_sparseRenderingBlockRankOffsets.view, nullptr);

    ctx.bindResourceBuffer(COMPACT_ACTIVE_PIXELS_BINDING_ACTIVE_PIXEL_COORDS_OUTPUT,
                           optionalBufferSlice(rtOutput.m_sparseRenderingActivePixelCoords));
    ctx.bindResourceBuffer(COMPACT_ACTIVE_PIXELS_BINDING_TRACE_RAYS_ARGS_OUTPUT,
                           optionalBufferSlice(rtOutput.m_sparseRenderingTraceRaysIndirectArgs));
    ctx.bindResourceBuffer(COMPACT_ACTIVE_PIXELS_BINDING_DISPATCH_ARGS_OUTPUT,
                           optionalBufferSlice(rtOutput.m_sparseRenderingDispatchIndirectArgs));

    const VkExtent3D extent = rtOutput.m_downscaled.compositeOutputExtent;
    const VkExtent3D tileSize = { COMPACT_ACTIVE_PIXELS_TILE_SIZE_X, COMPACT_ACTIVE_PIXELS_TILE_SIZE_Y, 1 };
    const VkExtent3D workgroups = util::computeBlockCount(extent, tileSize);

    ctx.dispatch(workgroups.width, workgroups.height, workgroups.depth);
    m_compactedHistoryFrameIndex = device()->getCurrentFrameId();
  }

  void SparseRendering::dispatchTemporalVarianceMap(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput,
                                                    const Rc<DxvkImageView>& inputColor) {
    // Only Importance mode reads the outputs.
    // Skipping a frame restarts the accumulation and makes next frame's importance pass ignore the stale outputs.
    const bool hasConsumer =
      rtOutput.m_raytraceArgs.sparseRenderingArgs.mode == SparseRenderingMode::Importance &&
      (Options::importanceTemporalVarianceWeight() > 0.0f ||
       Options::importanceSpecularWeight() > 0.0f ||
       Options::importancePsrRefractorWeight() > 0.0f ||
       Options::importanceTemporalResidualWeight() > 0.0f ||
       Options::usesDirectIlluminance() ||
       Options::importanceDisocclusionWeight() > 0.0f ||
       Options::importanceAliasingWeight() > 0.0f);

    // A debug view that replaces the composite output reaches DLSS-RR, and measuring it would steer the importance.
    const DebugView& debugView = ctx.getCommonObjects()->metaDebugView();
    const bool debugViewReplacesComposite = debugView.isActive() && debugView.shouldRunDispatchPostCompositePass();

    if (!hasConsumer ||
        debugViewReplacesComposite ||
        !isActive() ||
        inputColor == nullptr ||
        !rtOutput.m_sparseRenderingVarianceAndAverage[0].isValid() ||
        !rtOutput.m_sparseRenderingVarianceAndAverage[1].isValid() ||
        !rtOutput.m_sparseRenderingSignalImportance.isValid() ||
        rtOutput.m_downscaled.sharedFlagsDense.empty() ||
        !rtOutput.m_sparseRenderingFarthestLinearViewZ.isValid() ||
        !rtOutput.m_sparseRenderingPreviousPixelSamplingRate.isValid()) {
      m_resetTemporalVarianceAccumulation = true;
      m_hasFarthestLinearViewZ = false;
      return;
    }

    // The history was written on the previous frame, or the reset above restarts the accumulation and ignores it.
    const Resources::Resource& varianceAndAverage = rtOutput.getCurrentSparseRenderingVarianceAndAverage();
    const Resources::Resource& varianceAndAverageHistory = rtOutput.getPreviousSparseRenderingVarianceAndAverage();
    const VkExtent3D& renderExtent = rtOutput.m_downscaled.compositeOutputExtent;

    ScopedGpuProfileZone(&ctx, "Sparse Rendering Temporal Variance Map");

    ctx.bindCommonRayTracingResources(rtOutput);
    ctx.bindShader(
      VK_SHADER_STAGE_COMPUTE_BIT,
      getTemporalVarianceMapShader(rtOutput.m_raytraceArgs.sparseRenderingArgs));

    Rc<DxvkSampler> bilinearSampler = ctx.getResourceManager().getSampler(
      VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);

    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_COLOR_INPUT, inputColor, nullptr);
    // The history follows RR's motion guide, so it restarts and reprojects where RR's own history does.
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_SCREEN_SPACE_MOTION_INPUT, rtOutput.m_downscaled.primaryScreenSpaceMotionVectorDLSSRR.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_VARIANCE_AND_AVERAGE_HISTORY_INPUT,
                         varianceAndAverageHistory.view, nullptr);
    ctx.bindResourceSampler(TEMPORAL_VARIANCE_MAP_BINDING_BILINEAR_SAMPLER, bilinearSampler);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_PERCEPTUAL_ROUGHNESS_INPUT,
                         rtOutput.m_downscaled.primaryPerceptualRoughness.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_SPECULAR_ALBEDO_INPUT,
                         rtOutput.m_downscaled.primarySpecularAlbedoDLSSRR.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_SHARED_FLAGS_INPUT,
                         rtOutput.m_downscaled.sharedFlagsDense.view(Resources::AccessType::Read), nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_ALBEDO_INPUT,
                         rtOutput.m_downscaled.primaryAlbedoDLSSRR.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_DISOCCLUSION_INPUT,
                         rtOutput.m_sparseRenderingDisocclusionDense.view, nullptr);
    // The history read tests last frame's depth of RR's guide surface against this frame's. See loadBilinearHistory.
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_GUIDE_LINEAR_VIEW_Z_INPUT,
                         rtOutput.getCurrentSparseRenderingGuideLinearViewZ().view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_GUIDE_LINEAR_VIEW_Z_INPUT,
                         rtOutput.getPreviousSparseRenderingGuideLinearViewZ().view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_NOISELESS_LUMINANCE_INPUT,
                         rtOutput.m_sparseRenderingNoiselessLuminance.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_LAYER_TRANSMITTANCE_INPUT,
                         rtOutput.m_sparseRenderingLayerTransmittance.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_PSR_TRANSMITTANCE_INPUT,
                         rtOutput.m_sparseRenderingPsrTransmittance.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_ACTIVE_PIXEL_MASK_INPUT,
                         rtOutput.m_sparseRenderingActivePixelMask.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_PIXEL_SAMPLING_RATE_INPUT,
                         rtOutput.m_sparseRenderingPixelSamplingRate.view, nullptr);
    const bool skipRateChanges = Options::skipRateChanges();
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_PIXEL_SAMPLING_RATE_INPUT,
                         skipRateChanges ? rtOutput.m_sparseRenderingPreviousPixelSamplingRate.view : nullptr, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_FARTHEST_LINEAR_VIEW_Z_INPUT_OUTPUT,
                         rtOutput.m_sparseRenderingFarthestLinearViewZ.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_THIN_GEOMETRY_HOLD_INPUT_OUTPUT,
                         rtOutput.m_sparseRenderingThinGeometryHold.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_ACCUMULATED_VARIANCE_AND_AVERAGE_OUTPUT,
                         varianceAndAverage.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_SIGNAL_IMPORTANCE_OUTPUT,
                         rtOutput.m_sparseRenderingSignalImportance.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_SHADOW_EDGE_OUTPUT,
                         rtOutput.m_sparseRenderingShadowEdge.view, nullptr);

    // The direct lighting pass writes this frame's illuminance at active pixels, and nothing writes it again before this pass.
    const SparseRenderingArgs& sparseArgs = rtOutput.m_raytraceArgs.sparseRenderingArgs;
    const bool usesDirectIlluminance = sparseArgs.shadowEdgeWeight > 0.0f || sparseArgs.revealEstimateWeight > 0.0f;
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_DIRECT_ILLUMINANCE_INPUT,
                         usesDirectIlluminance ? rtOutput.getCurrentRtxdiIlluminance().view(Resources::AccessType::Read) : nullptr, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_DIRECT_ILLUMINANCE_HISTORY_INPUT,
                         rtOutput.getPreviousSparseRenderingDirectIlluminance().view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_ACCUMULATED_DIRECT_ILLUMINANCE_OUTPUT,
                         rtOutput.getCurrentSparseRenderingDirectIlluminance().view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_PRIMARY_WORLD_SHADING_NORMAL_INPUT,
                         usesDirectIlluminance ? rtOutput.m_downscaled.primaryWorldShadingNormalDense.view : nullptr, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_DIRECT_REFLECTED_LUMINANCE_INPUT,
                         rtOutput.m_sparseRenderingDirectReflectedLuminance.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_DIRECT_REFLECTED_LUMINANCE_HISTORY_INPUT,
                         rtOutput.getPreviousSparseRenderingAccumulatedDirectReflectedLuminance().view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_ACCUMULATED_DIRECT_REFLECTED_LUMINANCE_OUTPUT,
                         rtOutput.getCurrentSparseRenderingAccumulatedDirectReflectedLuminance().view, nullptr);

    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_SURPRISE_INPUT,
                         rtOutput.getPreviousSparseRenderingSurprise().view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_SURPRISE_OUTPUT,
                         rtOutput.getCurrentSparseRenderingSurprise().view, nullptr);

    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_HISTORY_LINEAR_VIEW_Z_INPUT,
                         rtOutput.getPreviousSparseRenderingHistoryLinearViewZ().view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_HISTORY_LINEAR_VIEW_Z_OUTPUT,
                         rtOutput.getCurrentSparseRenderingHistoryLinearViewZ().view, nullptr);

    // The importance pass wrote last frame's signal there at the start of this frame, reprojected to this frame's pixels.
    // The hold reads it rather than getSparseRenderingRateImportance, so the importance blur does not spread what it holds.
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_IMPORTANCE_INPUT,
                         rtOutput.m_sparseRenderingImportance.view, nullptr);

    // The unstable thin feature pass wrote this frame's flags after the full GBuffer, and next frame's importance pass reads them.
    // Only the Importance Sources debug view reads them here.
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_UNSTABLE_THIN_FEATURES_INPUT,
                         sparseArgs.importanceUnstableThinBoostWeight > 0.0f ? rtOutput.getCurrentSparseRenderingUnstableThinFeatures().view : nullptr, nullptr);

    // A PSR pixel's direct light history follows the surface its PSR path reached. See loadDirectLightHistoryOrigin.
    const bool directLightThroughPsr = usesDirectIlluminance && sparseArgs.directLightThroughPsr;
    const uint32_t frameIdx = ctx.getDevice()->getCurrentFrameId();
    const Resources::AliasedResource& previousPrimaryWorldPosition = rtOutput.getPreviousPrimaryWorldPositionWorldTriangleNormal();
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_PRIMARY_SCREEN_SPACE_MOTION_INPUT,
                         rtOutput.m_downscaled.primaryScreenSpaceMotionVector.view, nullptr);
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_PRIMARY_WORLD_POSITION_INPUT,
                         rtOutput.getCurrentPrimaryWorldPositionWorldTriangleNormal().view(Resources::AccessType::Read, directLightThroughPsr), nullptr);
    // The shadow edge term reads last frame's world positions at its taps while it tests them.
    const bool readsPreviousPrimaryWorldPosition = directLightThroughPsr || sparseArgs.shadowEdgeTestsPositions;
    ctx.bindResourceView(TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_PRIMARY_WORLD_POSITION_INPUT,
                         previousPrimaryWorldPosition.view(Resources::AccessType::Read,
                                                           readsPreviousPrimaryWorldPosition && previousPrimaryWorldPosition.matchesWriteFrameIdx(frameIdx - 1)), nullptr);

    const VkExtent3D groupSize = {
      TEMPORAL_VARIANCE_MAP_THREADGROUP_SIZE_WIDTH, TEMPORAL_VARIANCE_MAP_THREADGROUP_SIZE_HEIGHT, 1u };
    const VkExtent3D workgroups = util::computeBlockCount(renderExtent, groupSize);
    ctx.dispatch(workgroups.width, workgroups.height, workgroups.depth);

    m_resetTemporalVarianceAccumulation = false;
    m_hasFarthestLinearViewZ = true;
    m_framesSinceCameraMoved = rtOutput.m_raytraceArgs.sparseRenderingArgs.importanceArgs.isCameraMoving
      ? 0u
      : std::min(m_framesSinceCameraMoved + 1u, kMaxFramesSinceCameraMoved);
  }

  void SparseRendering::dispatchUnstableThinFeatures(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput) {
    const Resources::Resource& hold = rtOutput.getCurrentSparseRenderingUnstableThinFeatures();
    if (!isActive() || !hold.isValid() || rtOutput.m_downscaled.sharedFlagsDense.empty() ||
        !rtOutput.m_raytraceArgs.sparseRenderingArgs.writeGuideLinearViewZ) {
      return;
    }

    // Both holds start zero-filled, so skipping the frame flags no pixels while the GBuffer writes the first guide.
    if (!m_hasUnstableThinFeatureHistory) {
      m_hasUnstableThinFeatureHistory = true;
      return;
    }

    ScopedGpuProfileZone(&ctx, "Sparse Rendering Unstable Thin Features");

    ctx.bindCommonRayTracingResources(rtOutput);
    ctx.bindShader(VK_SHADER_STAGE_COMPUTE_BIT, UnstableThinFeaturesShader::getShader());

    ctx.bindResourceView(UNSTABLE_THIN_FEATURES_BINDING_GUIDE_LINEAR_VIEW_Z_INPUT,
                         rtOutput.getCurrentSparseRenderingGuideLinearViewZ().view, nullptr);
    ctx.bindResourceView(UNSTABLE_THIN_FEATURES_BINDING_PREVIOUS_GUIDE_LINEAR_VIEW_Z_INPUT,
                         rtOutput.getPreviousSparseRenderingGuideLinearViewZ().view, nullptr);
    // The hold follows RR's motion guide, which the full GBuffer writes at every pixel.
    ctx.bindResourceView(UNSTABLE_THIN_FEATURES_BINDING_SCREEN_SPACE_MOTION_INPUT, rtOutput.m_downscaled.primaryScreenSpaceMotionVectorDLSSRR.view, nullptr);
    ctx.bindResourceView(UNSTABLE_THIN_FEATURES_BINDING_PREVIOUS_HOLD_INPUT,
                         rtOutput.getPreviousSparseRenderingUnstableThinFeatures().view, nullptr);
    ctx.bindResourceView(UNSTABLE_THIN_FEATURES_BINDING_SHARED_FLAGS_INPUT,
                         rtOutput.m_downscaled.sharedFlagsDense.view(Resources::AccessType::Read), nullptr);
    ctx.bindResourceView(UNSTABLE_THIN_FEATURES_BINDING_HOLD_OUTPUT, hold.view, nullptr);

    const VkExtent3D groupSize = {
      UNSTABLE_THIN_FEATURES_THREADGROUP_SIZE_WIDTH, UNSTABLE_THIN_FEATURES_THREADGROUP_SIZE_HEIGHT, 1u };
    const VkExtent3D workgroups = util::computeBlockCount(hold.image->info().extent, groupSize);
    ctx.dispatch(workgroups.width, workgroups.height, workgroups.depth);
  }

  const Resources::Resource& SparseRendering::getDisocclusionLinearViewZ(const Resources::RaytracingOutput& rtOutput) const {
    if (m_hasFarthestLinearViewZ && rtOutput.m_sparseRenderingFarthestLinearViewZ.isValid()) {
      return rtOutput.m_sparseRenderingFarthestLinearViewZ;
    }
    return rtOutput.getPreviousSparseRenderingGuideLinearViewZ();
  }

  bool SparseRendering::usesShadowEdgeBlur(const Resources::RaytracingOutput& rtOutput) {
    const SparseRenderingArgs& args = rtOutput.m_raytraceArgs.sparseRenderingArgs;
    // The importance blur blurs the term along with the importance, so this blur does not run while that one does.
    return args.mode == SparseRenderingMode::Importance && args.shadowEdgeWeight > 0.0f && args.shadowEdgeBlurRadius > 0u &&
           !args.importanceIncludesShadowEdges && rtOutput.m_sparseRenderingImportanceBlurScratch.isValid();
  }

  void SparseRendering::setSparseRenderingArgs(RtxContext& ctx, SparseRenderingArgs& args) const {
    args.mode = isActive() ? Options::mode() : SparseRenderingMode::Off;

    // Everything downstream keys off the resolved mode rather than off whether the pass is enabled.
    // Off means nothing is compacted.
    const bool active = args.mode != SparseRenderingMode::Off;

    args.perPixelRateNoiseSource = Options::perPixelRateNoiseSource();
    args.enableSparsePrimaryRayMissComposition = Options::enableSparsePrimaryRayMissComposition();
    args.enableSparseVolumetricsPrimaryHit = Options::enableSparseVolumetricsPrimaryHit();
    args.enableSparseVolumetricsPrimaryMiss = Options::enableSparseVolumetricsPrimaryMiss();
    args.enableLightIdentityResolution = ctx.getSceneManager().getLightManager().isLightIdentityTableBuilt() ? 1u : 0u;
    args.enableSparseAwareAlphaBlendSearch = Options::enableSparseAwareAlphaBlendSearch();

    auto& sparseNeighborSearch = args.rtxdiSparseNeighborSearch;
    sparseNeighborSearch.temporalCandidateCount = DxvkRtxdiRayQuery::getSparseTemporalNeighborCandidateCount();
    sparseNeighborSearch.spatialCandidateCount = DxvkRtxdiRayQuery::getSparseSpatialNeighborCandidateCount();
    sparseNeighborSearch.temporalSearchRadius = DxvkRtxdiRayQuery::sparseTemporalNeighborSearchRadius();
    sparseNeighborSearch.spatialSearchRadius = DxvkRtxdiRayQuery::sparseSpatialNeighborSearchRadius();

    args.rtxdiCompactedHistoryValid = m_compactedHistoryFrameIndex != ~0u &&
      m_compactedHistoryFrameIndex == ctx.getDevice()->getCurrentFrameId() - 1;
    NeuralRadianceCache& nrc = ctx.getCommonObjects()->metaNeuralRadianceCache();
    args.resampledNrcTrainingPaths = resamplesNrcTrainingPaths(nrc.isActive());
    SpatiallyHashedRadianceCache& sharc = ctx.getCommonObjects()->metaSpatiallyHashedRadianceCache();
    args.resampledSharcUpdatePaths =
      isActive() && sharc.isActive() && SpatiallyHashedRadianceCache::SharcOptions::enableUpdate();

    // Uses the pixel count that the compacted storage capacity was sized for.
    const VkExtent3D& downscaledExtent = ctx.getResourceManager().getDownscaleDimensions();
    args.pixelSamplingRate = calculateSamplingRate(downscaledExtent.width * downscaledExtent.height);

    const PerPixelSamplingRateClamps clamps = calculatePerPixelSamplingRateClamps();
    args.minPerPixelSamplingRate = clamps.minRate;
    args.maxPerPixelSamplingRate = clamps.maxRate;
    // The shader clamps the target the same way, so this only lets the other consumers see the real average.
    args.pixelSamplingRate = calculateTargetSamplingRate(args.pixelSamplingRate, args.mode);

    const VkExtent3D& renderExtent = ctx.getResourceManager().getRaytracingOutput().m_downscaled.compositeOutputExtent;
    args.renderNumPixels = static_cast<float>(renderExtent.width) * static_cast<float>(renderExtent.height);
    args.hasValidHistory = active && m_hasValidHistory;

    args.activePixelMaskExtent = { m_activePixelMaskExtent.width, m_activePixelMaskExtent.height };

    args.leanJitterPerBlock = Options::leanJitterPerBlock();
    args.leanBlockShift = Options::leanSixteenthResolution() ? 2u : 1u;
    args.importanceBlockShift = m_importanceBlockShift;
    args.temporalVarianceMapHistoryShift = calculateTemporalVarianceMapHistoryShift(m_importanceBlockShift);

    // The compacted GBuffer builds the albedo guides itself with prepare RR's settings.
    // A multiplier of 1 and an offset of 0 leave the roughness unchanged.
    args.guideCombineSpecularAlbedo = DxvkRayReconstruction::combineSpecularAlbedo();
    const bool demodulateRoughness = DxvkRayReconstruction::demodulateRoughness();
    args.guideRoughnessDemodulationMultiplier = demodulateRoughness
      ? DxvkRayReconstruction::upscalerRoughnessDemodulationMultiplier()
      : 1.0f;
    args.guideRoughnessDemodulationOffset = demodulateRoughness
      ? DxvkRayReconstruction::upscalerRoughnessDemodulationOffset()
      : 0.0f;

    // These fields describe the allocated storage layout. See getCompactedStorageCapacity.
    args.compactedStorageSquaresPerRow = ctx.getResourceManager().getCompactedStorageSquaresPerRow();
    args.compactedStorageCapacity = ctx.getResourceManager().getCompactedStorageCapacity();

    args.importanceArgs.reprojection.disocclusionWeight = Options::importanceDisocclusionWeight();
    args.importanceArgs.reprojection.disocclusionPixelMargin = Options::importanceDisocclusionPixelMargin();
    // The age term scales with the disocclusion weight, so it stays on the scale of the reveal it follows.
    args.importanceArgs.reprojection.disocclusionAgeWeight =
      Options::importanceDisocclusionAgeWeight() * Options::importanceDisocclusionWeight();
    args.importanceArgs.reprojection.rcpDisocclusionAgeFrames =
      1.0f / static_cast<float>(std::max(Options::importanceDisocclusionAgeFrames(), 1u));

    // Composite and the full GBuffer write their images only while this is set, which is when they exist. See updateImportanceResources.
    const Resources::RaytracingOutput& rtOutput = ctx.getResourceManager().getRaytracingOutput();
    args.importanceArgs.useNoiselessShare = args.mode == SparseRenderingMode::Importance &&
                                            rtOutput.m_sparseRenderingNoiselessLuminance.isValid() &&
                                            rtOutput.m_sparseRenderingLayerTransmittance.isValid();
    if (args.importanceArgs.useNoiselessShare) {
      args.importanceArgs.useNoiselessShare |= (Options::noiselessDebugMode() & 3u) << 1u;
    }

    args.importanceArgs.minSurfaceVisibility = Options::importanceMinSurfaceVisibility();
    args.importanceArgs.temporalVarianceWeight = Options::importanceTemporalVarianceWeight();
    args.importanceArgs.specularWeight = Options::importanceSpecularWeight();
    args.importanceArgs.psrRefractorWeight = Options::importancePsrRefractorWeight();
    args.importanceArgs.psrRefractorTransmittanceRange = rtOutput.m_sparseRenderingPsrTransmittance.isValid()
      ? Options::importancePsrRefractorTransmittanceRange()
      : 0.0f;
    args.importanceArgs.temporalResidualWeight = Options::importanceTemporalResidualWeight();
    // A sky pixel adds nothing only while composite renders the sky and the volumetrics at misses at every pixel.
    args.importanceArgs.excludeSkyPixels = Options::importanceExcludeSkyPixels() &&
                                           !args.enableSparsePrimaryRayMissComposition &&
                                           !args.enableSparseVolumetricsPrimaryMiss;

    // The camera counts as moving when its unjittered world-to-projection transform changed, as for accumulation.
    const RtCamera& camera = ctx.getSceneManager().getCamera();
    const Matrix4d prevWorldToProjection = camera.getPreviousViewToProjection() * camera.getPreviousWorldToView();
    const Matrix4d worldToProjection = camera.getViewToProjection() * camera.getWorldToView();
    const bool isCameraMoving = prevWorldToProjection != worldToProjection;
    args.temporalVarianceBlendFactor = isCameraMoving
      ? Options::temporalVarianceBlendFactorMoving()
      : Options::temporalVarianceBlendFactorStatic();
    args.importanceArgs.isCameraMoving = isCameraMoving;
    const uint32_t framesSinceCameraMoved = isCameraMoving ? 0u : std::min(m_framesSinceCameraMoved + 1u, kMaxFramesSinceCameraMoved);
    args.isCameraSettling = framesSinceCameraMoved < std::min(Options::shiftSettleFrames(), 240u);
    args.hasCameraStartedMoving = isCameraMoving && m_framesSinceCameraMoved > 0u;
    args.importanceArgs.disocclusionMemoryFrames = Options::importanceDisocclusionMemoryFrames();
    args.importanceArgs.settleFadeFrames = Options::importanceSettleFade() ? std::max(Options::importanceSettleFadeFrames(), 1u) : 0u;
    args.importanceArgs.settleMinFactor = Options::importanceSettleMinFactor();
    args.importanceArgs.settleSurpriseFactor = Options::importanceSettleSurpriseFactor();
    args.importanceArgs.settleBackoffFactor = Options::importanceSettleBackoffFactor();
    args.resetTemporalVarianceAccumulation = m_resetTemporalVarianceAccumulation ? 1u : 0u;
    args.useTemporalVarianceMotionVectors = Options::useMotionVectors() ? 1u : 0u;
    args.importanceArgs.useSuccessiveDifferences = Options::useSuccessiveDifferences();
    args.importanceArgs.maxRateScaledVarianceWeight = Options::maxRateScaledWeight();
    args.importanceArgs.differenceLagFrames = std::max(Options::differenceLagFrames(), 1u);
    args.importanceArgs.skipRateChanges = Options::skipRateChanges();
    args.importanceArgs.rateChangeReach = std::min(Options::rateChangeReach(), 8u);
    args.importanceArgs.rateChangeHoldFrames = std::clamp(Options::rateChangeHoldFrames(), 1u, 15u);
    // The full GBuffer writes the mask only while this is set, which is when it exists. See updateImportanceResources.
    args.useTemporalVarianceDisocclusion = args.mode == SparseRenderingMode::Importance && Options::useDisocclusion();
    // The images exist only while the term is on and RTXDI writes the illuminance. See updateImportanceResources.
    args.shadowEdgeWeight = 0.0f;
    args.revealEstimateWeight = 0.0f;
    if (args.mode == SparseRenderingMode::Importance && rtOutput.m_sparseRenderingDirectIlluminance[0].isValid() &&
        ctx.getResourceManager().areRtxdiIlluminanceResourcesAllocated()) {
      if (Options::usesShadowEdges() && rtOutput.m_sparseRenderingShadowEdge.isValid() && rtOutput.m_sparseRenderingShadowEdgeImportance.isValid()) {
        args.shadowEdgeWeight = Options::importanceShadowEdgeWeight();
      }
      if (Options::usesRevealEstimate()) {
        args.revealEstimateWeight = Options::importanceRevealEstimateWeight();
      }
    }
    args.shadowEdgeRadius = static_cast<uint32_t>(Options::importanceShadowEdgeRadius());
    args.shadowEdgeMinVisibleContrast = Options::importanceShadowEdgeMinVisibleContrast();
    args.shadowEdgeFullVisibleContrast = 0.0f;
    if (Options::importanceShadowEdgeVisibleContrast()) {
      args.shadowEdgeFullVisibleContrast =
        std::max(Options::importanceShadowEdgeFullVisibleContrast(), args.shadowEdgeMinVisibleContrast + 0.01f);
    }
    // The images exist only while the option is on and the shadow edge term runs. See updateImportanceResources.
    args.shadowEdgeUsesReflectedLight =
      args.shadowEdgeWeight > 0.0f && args.shadowEdgeFullVisibleContrast > 0.0f && rtOutput.m_sparseRenderingDirectReflectedLuminance.isValid();
    args.shadowEdgeBlurRadius = static_cast<uint32_t>(std::clamp(Options::importanceShadowEdgeBlurRadius(), 0, 64));
    // The world positions come from last frame's GBuffer image, which holds them only when last frame wrote it.
    args.shadowEdgeTestsPositions = args.shadowEdgeWeight > 0.0f &&
      rtOutput.getPreviousPrimaryWorldPositionWorldTriangleNormal().matchesWriteFrameIdx(ctx.getDevice()->getCurrentFrameId() - 1);
    // The weight is the cosine raised to this exponent, which halves it at the half angle.
    const float creaseHalfAngle = std::clamp(Options::importanceShadowEdgeCreaseHalfAngle(), 1.0f, 89.0f) * kDegreesToRadians;
    args.shadowEdgeCreaseExponent = std::log(0.5f) / std::log(std::cos(creaseHalfAngle));
    args.shadowEdgeAveragesShadingNormal = Options::importanceShadowEdgeAveragesShadingNormal();
    args.smoothingSkipsUnsampled = args.mode == SparseRenderingMode::Importance && Options::importanceSmoothingSkipsUnsampled();
    // The image exists only while this is set. See updateImportanceResources.
    args.useDepthAwareSmoothing = args.mode == SparseRenderingMode::Importance && rtOutput.m_sparseRenderingImportanceDepth.isValid();
    // The image exists only while this is set. See updateImportanceResources.
    args.keepsRevealsInSmoothing = args.mode == SparseRenderingMode::Importance && rtOutput.m_sparseRenderingRevealMask.isValid();
    // The importance blur runs whenever the image exists, and the rate passes then read it. See getSparseRenderingRateImportance.
    args.importanceIncludesShadowEdges = args.mode == SparseRenderingMode::Importance && rtOutput.m_sparseRenderingBlurredImportance.isValid();
    // The images exist only while this is set. See updateImportanceResources.
    args.propagateSurprises = args.mode == SparseRenderingMode::Importance && rtOutput.m_sparseRenderingSurprise[0].isValid();
    // The images exist only in Importance mode. See updateImportanceResources.
    args.writeGuideLinearViewZ = active && rtOutput.getCurrentSparseRenderingGuideLinearViewZ().isValid();
    args.unstableThinSwitchShare = Options::unstableThinSwitchShare();
    args.unstableThinHoldFrames = std::clamp(Options::unstableThinHoldFrames(), 1u, UNSTABLE_THIN_FEATURE_HOLD_MASK);
    args.unstableThinMinStepDensity = Options::unstableThinMinStepDensity();
    args.thinFeaturesThroughTransmission = Options::thinFeaturesThroughTransmission();
    args.leanRevealSkipsTransmittingSurface = Options::leanRevealSkipsTransmittingSurface();
    args.directLightThroughPsr = Options::directLightThroughPsr();
    // The holds exist only while the boost is on. See updateUnstableThinFeatureResources.
    args.importanceUnstableThinBoostWeight = 0.0f;
    if (args.mode == SparseRenderingMode::Importance && rtOutput.getPreviousSparseRenderingUnstableThinFeatures().isValid()) {
      args.importanceUnstableThinBoostWeight = Options::importanceUnstableThinBoostWeight();
    }

    args.restartAgeWithStatistics = Options::restartAgeWithStatistics();    args.settleRateAwareThresholds = Options::importanceSettleRateAwareThresholds();
    args.dropShiftedSnapshots = Options::dropShiftedSnapshots();
    args.countShiftedFrames = Options::countShiftedFrames();
    args.signalFalloff = 0.0f;
    if (args.mode == SparseRenderingMode::Importance && Options::importanceSignalFalloff()) {
      args.signalFalloff = std::clamp(Options::importanceSignalFalloffFactor(), 0.05f, 0.9f);
    }
    args.thinGeometryWeight = 0.0f;
    args.thinGeometryHoldDecay = 0.0f;
    args.thinGeometryHoldFrames = 0u;
    args.thinGeometryHoldRequiresBothFrames = Options::importanceThinGeometryHoldRequiresBothFrames();
    args.thinGeometryRequiresRun = Options::importanceThinGeometryRequiresRun();
    args.aliasingWeight = 0.0f;
    args.aliasingMinStdDev = Options::importanceAliasingMinStdDev();
    args.aliasingFullStdDev = 0.0f;
    if (args.mode == SparseRenderingMode::Importance) {
      args.aliasingWeight = Options::importanceAliasingWeight();
      if (Options::importanceAliasingVarianceGate()) {
        args.aliasingFullStdDev = std::max(Options::importanceAliasingFullStdDev(), args.aliasingMinStdDev + 0.01f);
      }
      args.thinGeometryWeight = Options::importanceThinGeometryWeight();
      // The image exists only while the hold is on. See updateImportanceResources.
      if (rtOutput.m_sparseRenderingThinGeometryHold.isValid()) {
        args.thinGeometryHoldDecay = std::exp2(-1.0f / static_cast<float>(Options::importanceThinGeometryHoldFrames()));
        args.thinGeometryHoldFrames = std::min(Options::importanceThinGeometryHoldFrames(), 255u);
      }
    }
  }

  void SparseRendering::showImguiSettings() {
    // Sparse rendering relies on ray reconstruction for reconstructing inactive pixels,
    // so disable the UI when ray reconstruction is disabled to avoid confusion.
    ImGui::BeginDisabled(!device()->getCommon()->metaRayReconstruction().useRayReconstruction());

    constexpr ImGuiSliderFlags sliderFlags = ImGuiSliderFlags_AlwaysClamp;
    constexpr ImGuiTreeNodeFlags collapsingHeaderClosedFlags = ImGuiTreeNodeFlags_CollapsingHeader;
    constexpr ImGuiTreeNodeFlags collapsingHeaderOpenFlags = collapsingHeaderClosedFlags | ImGuiTreeNodeFlags_DefaultOpen;

    RemixGui::Checkbox("Enable Sparse Rendering", &Options::enableSparseRenderingObject());

    if (s_modeCombo.getKey(&Options::modeObject())) {
      resetSampleRateDebugHistory();
    }

    RemixGui::Checkbox("Enable Auto Scaling", &Options::enableAdaptiveSamplingRateObject());

    if (Options::enableAdaptiveSamplingRate()) {
      RemixGui::DragFloat("Quality", &Options::qualityObject(), 0.01f, 0.0f, 1.0f, "%.3f", sliderFlags);

      const VkExtent3D& downscaledExtent = device()->getCommon()->getResources().getDownscaleDimensions();
      const float samplingRate = calculateSamplingRate(downscaledExtent.width * downscaledExtent.height);
      if (isEnabled()) {
        RemixGui::LabelText("Effective Sampling Rate", "%.3f", samplingRate);
      } else if (samplingRate > Options::maxSamplingRate()) {
        RemixGui::LabelText("Effective Sampling Rate", "Off (%.3f exceeds Max Sampling Rate %.3f)", samplingRate, Options::maxSamplingRate());
      } else {
        RemixGui::LabelText("Effective Sampling Rate", "Off");
      }
    } else {
      RemixGui::DragFloat("Sampling Rate", &Options::samplingRateObject(), 0.01f, 1.0f / 128.0f, 1.0f, "%.3f", sliderFlags);
    }

    const SparseRenderingMode currentMode = Options::mode();

    // The Sampling Rate slider below shares this header's label, so the header needs its own ID.
    if (RemixGui::CollapsingHeader("Sampling Rate##Header", collapsingHeaderClosedFlags)) {
      ImGui::Indent();

      if (Options::enableAdaptiveSamplingRate()) {
        RemixGui::DragFloat("Sampling Rate", &Options::samplingRateObject(), 0.01f, 1.0f / 128.0f, 1.0f, "%.3f", sliderFlags);
        RemixGui::DragFloat("Resolution Scaling Exponent", &Options::samplingRateResolutionExponentObject(), 0.01f, 0.0f, 1.0f, "%.3f", sliderFlags);
        RemixGui::DragFloat("Max Sampling Rate", &Options::maxSamplingRateObject(), 0.01f, 1.0f / 16.0f, 1.0f, "%.3f", sliderFlags);
      }

      if (currentMode == SparseRenderingMode::Importance) {
        RemixGui::DragFloat("Min Per-Pixel Sampling Rate", &Options::importanceMinPerPixelSamplingRateObject(), 0.01f, 1.0f / 255.0f, 1.0f, "%.4f", sliderFlags);
        RemixGui::DragFloat("Max Per-Pixel Sampling Rate", &Options::maxPerPixelSamplingRateObject(), 0.01f, 0.0f, 1.0f, "%.4f", sliderFlags);
      }

      if (RemixGui::Checkbox("Show Sample Rate Debug Info", &Options::showSampleRateDebugInfoObject())) {
        resetSampleRateDebugHistory();
      }
      if (Options::showSampleRateDebugInfo()) {
        if (!isActive()) {
          ImGui::TextWrapped("Sample rate debug info runs only while sparse rendering is active.");
        } else if (m_sampleRateDebug.hasValidReadback && m_sampleRateDebug.avgHistoryCount > 0u) {
          // The fraction comes from the random draw, so it differs from the target by sampling noise as well as by clamping.
          ImGui::Text(
            "Selected pixel fraction before compaction: %4.3f\n"
            "Target sampling rate: %4.3f",
            m_sampleRateDebug.selectedFraction,
            m_sampleRateDebug.targetAvg);
          const float historyMean = static_cast<float>(
            m_sampleRateDebug.avgHistorySum / static_cast<double>(m_sampleRateDebug.avgHistoryCount));
          ImGui::Text("Selected fraction history: Avg: %4.3f, Min: %4.3f, Max: %4.3f (over many frames)",
            historyMean, m_sampleRateDebug.avgHistoryMin, m_sampleRateDebug.avgHistoryMax);
          // The text stays red after a single dropped frame, because the current count usually returns to 0 on the next one.
          const bool hasDroppedPixels = m_sampleRateDebug.droppedFrameCount > 0u;
          if (hasDroppedPixels) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.3f, 0.3f, 1.0f));
          }
          ImGui::Text(
            "Dropped by compaction: %u pixels, %.3f%% of the selected\n"
            "Frames with dropped pixels: %u of %u, worst %.3f%%",
            m_sampleRateDebug.droppedCount, 100.0f * m_sampleRateDebug.droppedShare,
            m_sampleRateDebug.droppedFrameCount, m_sampleRateDebug.avgHistoryCount, 100.0f * m_sampleRateDebug.maxDroppedShare);
          if (hasDroppedPixels) {
            ImGui::PopStyleColor();
          }
        } else {
          ImGui::TextWrapped("Gathering sample rate stats (a few frames of GPU latency)...");
        }
      }
      ImGui::Unindent();
    }

    if (currentMode == SparseRenderingMode::Importance) {
      if (RemixGui::CollapsingHeader("Importance Weights", collapsingHeaderOpenFlags)) {
        ImGui::Indent();
        RemixGui::DragFloat("Temporal Variance Weight", &Options::importanceTemporalVarianceWeightObject(), 0.01f, 0.0f, 16.0f, "%.3f", sliderFlags);
        RemixGui::DragFloat("Temporal Residual Weight", &Options::importanceTemporalResidualWeightObject(), 0.01f, 0.0f, 16.0f, "%.3f", sliderFlags);
        RemixGui::DragFloat("Disocclusion Weight", &Options::importanceDisocclusionWeightObject(), 0.001f, 0.0f, 16.0f, "%.4f", sliderFlags);
        RemixGui::DragFloat("Shadow Edge Weight", &Options::importanceShadowEdgeWeightObject(), 0.01f, 0.0f, 4.0f, "%.3f", sliderFlags);
        RemixGui::DragFloat("Reveal Estimate Weight", &Options::importanceRevealEstimateWeightObject(), 0.01f, 0.0f, 4.0f, "%.3f", sliderFlags);
        RemixGui::DragFloat("PSR Refractor Weight", &Options::importancePsrRefractorWeightObject(), 0.01f, 0.0f, 16.0f, "%.3f", sliderFlags);
        RemixGui::DragFloat("PSR Refractor Transmittance Range", &Options::importancePsrRefractorTransmittanceRangeObject(), 0.005f, 0.0f, 1.0f, "%.3f", sliderFlags);
        RemixGui::DragFloat("Thin Geometry Weight", &Options::importanceThinGeometryWeightObject(), 0.01f, 0.0f, 16.0f, "%.3f", sliderFlags);
        RemixGui::DragFloat("Aliasing Weight", &Options::importanceAliasingWeightObject(), 0.01f, 0.0f, 16.0f, "%.3f", sliderFlags);
        RemixGui::DragFloat("Unstable Thin Features Weight", &Options::importanceUnstableThinBoostWeightObject(), 0.001f, 0.0f, 16.0f, "%.4f", sliderFlags);
        if (Options::usesDirectIlluminance() && !device()->getCommon()->getResources().areRtxdiIlluminanceResourcesAllocated()) {
          ImGui::TextWrapped("Shadow edges and the reveal estimate are inactive: they need RTXDI with best light sampling or gradients on.");
        }

        if (RemixGui::CollapsingHeader("Advanced", collapsingHeaderClosedFlags)) {
          ImGui::Indent();

          if (RemixGui::CollapsingHeader("Temporal Variance", collapsingHeaderClosedFlags)) {
            ImGui::Indent();
            RemixGui::DragFloat("Specular Weight", &Options::importanceSpecularWeightObject(), 0.01f, 0.0f, 16.0f, "%.3f", sliderFlags);
            RemixGui::Checkbox("Discount Noiseless Content", &Options::importanceDiscountNoiselessObject());
            RemixGui::DragFloat("Min Surface Visibility", &Options::importanceMinSurfaceVisibilityObject(), 0.005f, 0.0f, 1.0f, "%.3f", sliderFlags);
            ImGui::Unindent();
          }

          if (RemixGui::CollapsingHeader("Disocclusion", collapsingHeaderClosedFlags)) {
            ImGui::Indent();
            RemixGui::DragFloat("Disocclusion Pixel Margin", &Options::importanceDisocclusionPixelMarginObject(), 0.1f, 0.0f, 16.0f, "%.1f", sliderFlags);
            RemixGui::Checkbox("Lean Reveal Skips Transmitting Surface", &Options::leanRevealSkipsTransmittingSurfaceObject());
            RemixGui::DragFloat("Disocclusion Age Weight", &Options::importanceDisocclusionAgeWeightObject(), 0.01f, 0.0f, 16.0f, "%.3f", sliderFlags);
            RemixGui::DragInt("Disocclusion Age Frames", &Options::importanceDisocclusionAgeFramesObject(), 1.0f, 1, 64, "%d", sliderFlags);
            RemixGui::DragInt("Disocclusion Memory Frames", &Options::importanceDisocclusionMemoryFramesObject(), 1.0f, 0, 127, "%d", sliderFlags);
            RemixGui::Checkbox("Steadier Thin Wires Against Sky (Untested)", &Options::leanJitterPerBlockObject());
            ImGui::Unindent();
          }

          if (RemixGui::CollapsingHeader("Shadow Edge", collapsingHeaderClosedFlags)) {
            ImGui::Indent();
            ImGui::BeginDisabled(!Options::usesShadowEdges());
            // The importance blur blurs the shadow edge term along with the importance.
            ImGui::BeginDisabled(Options::importanceBlurRadius() > 0);
            bool blurShadowEdges = Options::importanceShadowEdgeBlurRadius() > 0;
            if (ImGui::Checkbox("Blur Shadow Edges", &blurShadowEdges)) {
              Options::importanceShadowEdgeBlurRadiusObject().setDeferred(
                blurShadowEdges
                  ? Options::importanceShadowEdgeBlurRadiusObject().getDefaultValue()
                  : 0);
            }
            ImGui::BeginDisabled(!blurShadowEdges);
            RemixGui::DragInt("Shadow Edge Blur Radius", &Options::importanceShadowEdgeBlurRadiusObject(), 0.5f, 1, 64, "%d", sliderFlags);
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            RemixGui::Checkbox("Shadow Edge Visible Contrast", &Options::importanceShadowEdgeVisibleContrastObject());
            ImGui::BeginDisabled(!Options::importanceShadowEdgeVisibleContrast());
            RemixGui::Checkbox("Visible Contrast From Reflected Light", &Options::importanceShadowEdgeVisibleContrastFromReflectedLightObject());
            RemixGui::DragFloat("Min Visible Contrast (L*)", &Options::importanceShadowEdgeMinVisibleContrastObject(), 0.1f, 0.0f, 100.0f, "%.1f", sliderFlags);
            RemixGui::DragFloat("Full Visible Contrast (L*)", &Options::importanceShadowEdgeFullVisibleContrastObject(), 0.1f, 0.0f, 100.0f, "%.1f", sliderFlags);
            ImGui::EndDisabled();
            RemixGui::DragFloat("Shadow Edge Crease Half Angle (deg)", &Options::importanceShadowEdgeCreaseHalfAngleObject(), 0.5f, 1.0f, 89.0f, "%.1f", sliderFlags);
            RemixGui::Checkbox("Average Shading Normals", &Options::importanceShadowEdgeAveragesShadingNormalObject());
            ImGui::EndDisabled();
            ImGui::BeginDisabled(!Options::usesDirectIlluminance());
            RemixGui::DragInt("Shadow Edge Radius", &Options::importanceShadowEdgeRadiusObject(), 0.1f, 1, 4, "%d", sliderFlags);
            RemixGui::Checkbox("Direct Light Through PSR", &Options::directLightThroughPsrObject());
            ImGui::EndDisabled();
            ImGui::TextWrapped("Shadow Edge Radius and Direct Light Through PSR also apply to the reveal estimate.");
            ImGui::Unindent();
          }

          if (RemixGui::CollapsingHeader("Thin Geometry", collapsingHeaderClosedFlags)) {
            ImGui::Indent();
            ImGui::BeginDisabled(!(Options::importanceAliasingWeight() > 0.0f));
            RemixGui::DragInt("Thin Geometry Hold Frames", &Options::importanceThinGeometryHoldFramesObject(), 1.0f, 0, 240, "%d", sliderFlags);
            RemixGui::Checkbox("Hold Requires Both Frames", &Options::importanceThinGeometryHoldRequiresBothFramesObject());
            RemixGui::Checkbox("Thin Geometry Requires Run", &Options::importanceThinGeometryRequiresRunObject());
            ImGui::EndDisabled();
            RemixGui::Checkbox("Thin Features Through Transmission PSR", &Options::thinFeaturesThroughTransmissionObject());
            ImGui::TextWrapped("Thin Features Through Transmission PSR also applies to the aliasing and unstable thin feature terms.");
            ImGui::Unindent();
          }

          if (RemixGui::CollapsingHeader("Aliasing", collapsingHeaderClosedFlags)) {
            ImGui::Indent();
            ImGui::BeginDisabled(!(Options::importanceAliasingWeight() > 0.0f));
            RemixGui::Checkbox("Aliasing Variance Gate", &Options::importanceAliasingVarianceGateObject());
            ImGui::BeginDisabled(!Options::importanceAliasingVarianceGate());
            RemixGui::DragFloat("Aliasing Min Std Dev (L*)", &Options::importanceAliasingMinStdDevObject(), 0.05f, 0.0f, 100.0f, "%.2f", sliderFlags);
            RemixGui::DragFloat("Aliasing Full Std Dev (L*)", &Options::importanceAliasingFullStdDevObject(), 0.05f, 0.0f, 100.0f, "%.2f", sliderFlags);
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            ImGui::Unindent();
          }

          if (RemixGui::CollapsingHeader("Unstable Thin Features", collapsingHeaderClosedFlags)) {
            ImGui::Indent();
            ImGui::BeginDisabled(!usesUnstableThinFeatures());
            RemixGui::DragFloat("Switch Share", &Options::unstableThinSwitchShareObject(), 0.005f, 0.0f, 1.0f, "%.3f", sliderFlags);
            RemixGui::DragFloat("Min Step Density", &Options::unstableThinMinStepDensityObject(), 0.005f, 0.0f, 1.0f, "%.3f", sliderFlags);
            RemixGui::DragInt("Hold Frames", &Options::unstableThinHoldFramesObject(), 0.1f, 1, 127, "%d", sliderFlags);
            ImGui::EndDisabled();
            ImGui::Unindent();
          }

          if (RemixGui::CollapsingHeader("Importance Map", collapsingHeaderClosedFlags)) {
            ImGui::Indent();
            RemixGui::Checkbox("Exclude Sky Pixels", &Options::importanceExcludeSkyPixelsObject());
            RemixGui::Checkbox("Importance Per 2x2 Block", &Options::importancePerBlockObject());
            RemixGui::Checkbox("Smoothing Skips Unsampled Pixels", &Options::importanceSmoothingSkipsUnsampledObject());
            RemixGui::Checkbox("Depth-Aware Smoothing", &Options::importanceDepthAwareSmoothingObject());
            RemixGui::Checkbox("Signal Falloff", &Options::importanceSignalFalloffObject());
            ImGui::BeginDisabled(!Options::importanceSignalFalloff());
            RemixGui::DragFloat("Signal Falloff Factor", &Options::importanceSignalFalloffFactorObject(), 0.01f, 0.05f, 0.9f, "%.2f", sliderFlags);
            ImGui::EndDisabled();
            bool blurImportance = Options::importanceBlurRadius() > 0;
            if (ImGui::Checkbox("Blur Importance", &blurImportance)) {
              Options::importanceBlurRadiusObject().setDeferred(
                blurImportance
                  ? Options::importanceBlurRadiusObject().getDefaultValue()
                  : 0);
            }
            ImGui::BeginDisabled(!blurImportance);
            RemixGui::DragInt("Importance Blur Radius", &Options::importanceBlurRadiusObject(), 0.5f, 1, 64, "%d", sliderFlags);
            ImGui::EndDisabled();
            ImGui::Unindent();
          }

          if (RemixGui::CollapsingHeader("Settle Fade", collapsingHeaderClosedFlags)) {
            ImGui::Indent();
            RemixGui::Checkbox("Enable Settle Fade", &Options::importanceSettleFadeObject());
            ImGui::BeginDisabled(!Options::importanceSettleFade());
            RemixGui::DragInt("Settle Fade Frames", &Options::importanceSettleFadeFramesObject(), 1.0f, 1, 440, "%d", sliderFlags);
            RemixGui::DragFloat("Settle Min Factor", &Options::importanceSettleMinFactorObject(), 0.005f, 0.0f, 1.0f, "%.3f", sliderFlags);
            RemixGui::DragFloat("Settle Surprise Factor", &Options::importanceSettleSurpriseFactorObject(), 0.1f, 1.0f, 100.0f, "%.1f", sliderFlags);
            RemixGui::DragFloat("Settle Back-off Factor", &Options::importanceSettleBackoffFactorObject(), 0.1f, 1.0f, 100.0f, "%.1f", sliderFlags);
            RemixGui::Checkbox("Settle Rate-Aware Thresholds", &Options::importanceSettleRateAwareThresholdsObject());
            ImGui::EndDisabled();
            ImGui::Unindent();
          }

          if (RemixGui::CollapsingHeader("Temporal Variance Map", collapsingHeaderClosedFlags)) {
            ImGui::Indent();
            RemixGui::DragFloat("Blend Factor (Moving)", &Options::temporalVarianceBlendFactorMovingObject(), 0.005f, 0.0f, 1.0f, "%.3f", sliderFlags);
            RemixGui::DragFloat("Blend Factor (Static)", &Options::temporalVarianceBlendFactorStaticObject(), 0.005f, 0.0f, 1.0f, "%.3f", sliderFlags);
            RemixGui::Checkbox("Use Successive Differences", &Options::useSuccessiveDifferencesObject());
            RemixGui::DragFloat("Max Rate-Scaled Weight", &Options::maxRateScaledWeightObject(), 0.005f, 0.0f, 1.0f, "%.3f", sliderFlags);
            RemixGui::DragInt("Difference Lag Frames", &Options::differenceLagFramesObject(), 0.1f, 1, 32, "%d", sliderFlags);
            RemixGui::Checkbox("Skip Rate Changes", &Options::skipRateChangesObject());
            ImGui::BeginDisabled(!Options::skipRateChanges());
            RemixGui::DragInt("Rate Change Reach", &Options::rateChangeReachObject(), 0.1f, 0, 8, "%d", sliderFlags);
            RemixGui::DragInt("Rate Change Hold Frames", &Options::rateChangeHoldFramesObject(), 0.1f, 1, 15, "%d", sliderFlags);
            ImGui::EndDisabled();
            RemixGui::Checkbox("Propagate Surprises", &Options::propagateSurprisesObject());
            RemixGui::Checkbox("Restart Age With Statistics", &Options::restartAgeWithStatisticsObject());
            RemixGui::Checkbox("Drop Shifted Snapshots", &Options::dropShiftedSnapshotsObject());
            ImGui::BeginDisabled(!Options::dropShiftedSnapshots());
            RemixGui::DragInt("Shift Settle Frames", &Options::shiftSettleFramesObject(), 0.5f, 0, 240, "%d", sliderFlags);
            RemixGui::Checkbox("Count Shifted Frames", &Options::countShiftedFramesObject());
            ImGui::EndDisabled();
            RemixGui::DragInt("Noiseless Debug Mode", &Options::noiselessDebugModeObject(), 0.1f, 0, 3, "%d", sliderFlags);
            RemixGui::Checkbox("Use Motion Vectors", &Options::useMotionVectorsObject());
            RemixGui::Checkbox("Reset At Disocclusions", &Options::useDisocclusionObject());
            ImGui::BeginDisabled(!Options::importancePerBlock());
            RemixGui::Checkbox("Half Resolution", &Options::halfResolutionObject());
            ImGui::EndDisabled();
            ImGui::Unindent();
          }
          ImGui::Unindent();
        }
        ImGui::Unindent();
      }
    }

    RemixGui::Checkbox("Sparse-Aware Alpha Blend Search", &Options::enableSparseAwareAlphaBlendSearchObject());

    if (RemixGui::CollapsingHeader("Experimental", collapsingHeaderClosedFlags)) {
      ImGui::Indent();
      ImGui::TextWrapped("The following options are experimental and for development only. Toggling them may cause visual issues.");
      RemixGui::Checkbox("Sparse Primary Ray Miss Composition", &Options::enableSparsePrimaryRayMissCompositionObject());
      RemixGui::Checkbox("Sparse Volumetrics (Primary Hit)", &Options::enableSparseVolumetricsPrimaryHitObject());
      RemixGui::Checkbox("Sparse Volumetrics (Primary Miss)", &Options::enableSparseVolumetricsPrimaryMissObject());
      s_perPixelRateNoiseSourceCombo.getKey(&Options::perPixelRateNoiseSourceObject());
      ImGui::Unindent();
    }

    ImGui::EndDisabled();
  }

} // namespace dxvk
