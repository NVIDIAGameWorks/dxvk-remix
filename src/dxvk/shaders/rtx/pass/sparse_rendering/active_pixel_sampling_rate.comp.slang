/*
* Copyright (c) 2026, NVIDIA CORPORATION. All rights reserved.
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
#include "rtx/pass/common_bindings.slangh"
#include "rtx/pass/sparse_rendering/active_pixel_mask_binding_indices.h"
#include "rtx/pass/sparse_rendering/sparse_rendering.slangh"
#include "rtx/pass/sparse_rendering/per_pixel_rate.slangh"
#include "rtx/pass/sharc/sharc_update_grid.slangh"

// Inputs

layout(binding = ACTIVE_PIXEL_MASK_BINDING_IMPORTANCE_REDUCTION_BUFFER_INPUT)
StructuredBuffer<ImportanceReduction> ImportanceReductionBuffer;

// Holds the combined importance that clamping_sums.comp.slang writes.
layout(binding = ACTIVE_PIXEL_MASK_BINDING_COMBINED_IMPORTANCE_INPUT)
Texture2D<float> CombinedImportance;

// Rescales a per-pixel importance value so the on-screen average sampling probability matches the target rate,
// subject to per-pixel rate clamps [minPerPixelSamplingRate, maxPerPixelSamplingRate].
// The standard rescale is rate = importance * factor + minRate.
// Pixels that would exceed maxRate are clamped, and the leftover budget is added as a constant to the other pixels' importance.
// clamping_sums.comp.slang fills nonClampedCount and excessImportance.
// Sky pixels that take no samples are left out of the pixel count and the sums.
float calculateRescaledRateFromImportance(float importance, SparseRenderingArgs args)
{
  const ImportanceRescaleBudget budget = calculateImportanceRescaleBudget(args, ImportanceReductionBuffer[0]);
  const float importanceSum = ImportanceReductionBuffer[0].sum;
  const float clampedTarget = budget.clampedTargetRate;
  const float minRate = args.minPerPixelSamplingRate;
  const float maxRate = args.maxPerPixelSamplingRate;

  if (importanceSum == 0.0f)
  {
    return clampedTarget;
  }
  if (clampedTarget <= minRate)
  {
    return minRate;
  }
  if (clampedTarget >= maxRate)
  {
    return maxRate;
  }

  const float factor = calculateStandardRescaleFactor(importanceSum, budget, args);
  const float upperLimit = calculateStandardClampImportanceLimit(importanceSum, budget, args);
  if (importance > upperLimit)
  {
    return maxRate;
  }

  const float numNonClamped = float(ImportanceReductionBuffer[0].nonClampedCount);
  const float excess = ImportanceReductionBuffer[0].excessImportance;
  if (numNonClamped <= 0.0f)
  {
    return maxRate;
  }

  const float scaled = (importance + excess / numNonClamped) * factor + minRate;
  return clamp(scaled, minRate, maxRate);
}

// Returns the per-pixel sampling rate in [0,1] for the active sparse rendering mode.
// minPerPixelSamplingRate and maxPerPixelSamplingRate describe the importance falloff, so they only apply to Importance mode.
float calculatePixelSamplingRate(uvec2 pixelCoordinate, SparseRenderingArgs args)
{
  switch (args.mode)
  {
    default:
    case SparseRenderingMode::Off:
      return 1.f;

    case SparseRenderingMode::Uniform:
      return args.pixelSamplingRate;

    case SparseRenderingMode::Importance:
    {
      // The pixels of each block share its importance. See calculateImportanceBlockWidth.
      const uvec2 blockCoordinate = calculateImportanceTexel(pixelCoordinate, args);
      const float importance = CombinedImportance[blockCoordinate];
      if (isSkyPixelImportance(importance))
      {
        return 0.0f;
      }

      return calculateRescaledRateFromImportance(importance, args);
    }
  }
}

// Input-Outputs

layout(r32ui, binding = ACTIVE_PIXEL_MASK_BINDING_RADIANCE_CACHE_UPDATE_QUERY_RESERVOIR_INPUT_OUTPUT)
RWTexture2D<uint> RadianceCacheUpdateQueryReservoir;

// Outputs

// Holds one bit per pixel of each block, set where the pixel is active.
layout(binding = ACTIVE_PIXEL_MASK_BINDING_ACTIVE_PIXEL_MASK_OUTPUT)
RWTexture2D<uint> ActivePixelMask;

layout(r8, binding = ACTIVE_PIXEL_MASK_BINDING_PIXEL_SAMPLING_RATE_OUTPUT)
RWTexture2D<float> PixelSamplingRate;

// Each threadgroup covers a whole number of mask blocks, so it writes their masks alone.
#if ACTIVE_PIXEL_MASK_THREADGROUP_SIZE_WIDTH % ACTIVE_PIXEL_MASK_BLOCK_WIDTH != 0 || ACTIVE_PIXEL_MASK_THREADGROUP_SIZE_HEIGHT % ACTIVE_PIXEL_MASK_BLOCK_HEIGHT != 0
#error "The threadgroup must cover a whole number of active pixel mask blocks."
#endif
static const uint kGroupMaskWidth = ACTIVE_PIXEL_MASK_THREADGROUP_SIZE_WIDTH / ACTIVE_PIXEL_MASK_BLOCK_WIDTH;
static const uint kGroupMaskHeight = ACTIVE_PIXEL_MASK_THREADGROUP_SIZE_HEIGHT / ACTIVE_PIXEL_MASK_BLOCK_HEIGHT;
static const uint kGroupMaskCount = kGroupMaskWidth * kGroupMaskHeight;
groupshared uint s_activePixelMasks[kGroupMaskCount];

// Stores a pixel's sampling rate and enters it into the cache update reservoirs.
// Returns whether the pixel is active.
bool storePixelSamplingRate(uvec2 pixelCoordinate)
{
  const float rate = calculatePixelSamplingRate(pixelCoordinate, cb.sparseRenderingArgs);

  // The rate is stored in an R8_UNORM texture (8-bit / 256 levels). Hardware UNORM
  // rounding is implementation-defined, so explicitly round-to-nearest here. This ensures the
  // value seen by every consumer is as intended, keeping the per-pixel sampling rate used for sample
  // drawing in sync with the scale used for radiance reconstruction.
  // The activity test below uses the dequantized value, so it matches the rate that every consumer reads back.
  const float quantizedRate = dequantizeSamplingRate(quantizeSamplingRate(rate));
  PixelSamplingRate[pixelCoordinate] = quantizedRate;

  // Enter this active candidate into its training cell's reservoir, carrying the pixel that drew the key.
  // The same test sets the pixel's bit in the active pixel mask.
  const bool isCacheUpdateCandidate =
    isActivePixelFromSamplingRate(pixelCoordinate, quantizedRate, cb.sparseRenderingArgs, cb.frameIdx);
  if (cb.sparseRenderingArgs.resampledNrcTrainingPaths && isCacheUpdateCandidate)
  {
    const uvec2 trainingPixelCoordinate = Nrc::calculateTrainingPixelCoordinate(pixelCoordinate, cb.nrcArgs);
    if (all(trainingPixelCoordinate < uvec2(cb.nrcArgs.activeTrainingDimensions)))
    {
      const uvec2 cellOrigin =
        Nrc::calculateTrainingCellOriginInQuerySpace(trainingPixelCoordinate, cb.nrcArgs);
      const uvec2 queryPixelOffsetInCell = pixelCoordinate - cellOrigin;

      // Only enter candidates the offset field can address. Storing a wrapped offset would hand the cell's training
      // path to a different pixel, which may not even be active this frame.
      if (Nrc::isNrcTrainingQueryPixelOffsetRepresentable(queryPixelOffsetInCell))
      {
        const uint key = calculateNrcTrainingQueryKey(pixelCoordinate, quantizedRate, cb.sparseRenderingArgs, cb.frameIdx);

        InterlockedMax(RadianceCacheUpdateQueryReservoir[trainingPixelCoordinate],
          Nrc::packNrcTrainingQueryReservoirEntry(key, queryPixelOffsetInCell));
      }
    }
  }

  if (cb.sparseRenderingArgs.resampledSharcUpdatePaths && isCacheUpdateCandidate)
  {
    const uvec2 updatePixelCoordinate = Sharc::calculateUpdatePixelCoordinate(pixelCoordinate, cb.sharcArgs);
    if (all(updatePixelCoordinate < uvec2(cb.sharcArgs.activeUpdateDimensions)))
    {
      const uvec2 cellOrigin = Sharc::calculateUpdateCellOriginInQuerySpace(updatePixelCoordinate, cb.sharcArgs);
      const uvec2 queryPixelOffsetInCell = pixelCoordinate - cellOrigin;

      // Being unsigned, the offset also fails this when the separately rounded scales put the cell origin past the pixel.
      if (isCacheUpdateQueryPixelOffsetRepresentable(queryPixelOffsetInCell))
      {
        const uint key = calculateNrcTrainingQueryKey(pixelCoordinate, quantizedRate, cb.sparseRenderingArgs, cb.frameIdx);
        InterlockedMax(RadianceCacheUpdateQueryReservoir[updatePixelCoordinate],
          packCacheUpdateQueryReservoirEntry(key, queryPixelOffsetInCell));
      }
    }
  }

  return isCacheUpdateCandidate;
}

[shader("compute")]
[numthreads(ACTIVE_PIXEL_MASK_THREADGROUP_SIZE_WIDTH, ACTIVE_PIXEL_MASK_THREADGROUP_SIZE_HEIGHT, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID, uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID, uint groupIndex : SV_GroupIndex)
{
  if (groupIndex < kGroupMaskCount)
  {
    s_activePixelMasks[groupIndex] = 0u;
  }

  GroupMemoryBarrierWithGroupSync();

  // Threads past the screen's edge still reach the barriers, and leave their bits clear.
  const uvec2 pixelCoordinate = dispatchThreadId.xy;
  bool isActive = false;
  if (all(pixelCoordinate < cb.camera.resolution))
  {
    isActive = storePixelSamplingRate(pixelCoordinate);
  }

  // Each block's bits are its pixels in reading order.
  const uvec2 blockSize = uvec2(ACTIVE_PIXEL_MASK_BLOCK_WIDTH, ACTIVE_PIXEL_MASK_BLOCK_HEIGHT);
  const uvec2 localBlock = groupThreadId.xy / blockSize;
  const uvec2 blockPixel = groupThreadId.xy % blockSize;
  const uint localBlockIndex = localBlock.y * kGroupMaskWidth + localBlock.x;
  const uint bitIndex = blockPixel.y * ACTIVE_PIXEL_MASK_BLOCK_WIDTH + blockPixel.x;
  if (isActive)
  {
    InterlockedOr(s_activePixelMasks[localBlockIndex], 1u << bitIndex);
  }

  GroupMemoryBarrierWithGroupSync();

  if (groupIndex < kGroupMaskCount)
  {
    const uvec2 groupMaskOrigin = groupId.xy * uvec2(kGroupMaskWidth, kGroupMaskHeight);
    const uvec2 maskCoordinate = groupMaskOrigin + uvec2(groupIndex % kGroupMaskWidth, groupIndex / kGroupMaskWidth);
    if (all(maskCoordinate < cb.sparseRenderingArgs.activePixelMaskExtent))
    {
      ActivePixelMask[maskCoordinate] = s_activePixelMasks[groupIndex];
    }
  }
}
