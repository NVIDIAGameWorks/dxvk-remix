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
#include "rtx/pass/sparse_rendering/clamping_sums_binding_indices.h"
#include "rtx/pass/sparse_rendering/sparse_rendering.slangh"
#include "rtx/utility/shader_types.slangh"

// Inputs

// These hold one texel per block of pixels. See calculateImportanceBlockWidth.
layout(binding = CLAMPING_SUMS_BINDING_IMPORTANCE_INPUT)
Texture2D<float> Importance;

layout(binding = CLAMPING_SUMS_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT)
Texture2D<float> ShadowEdgeImportance;

// Input-Outputs

layout(binding = CLAMPING_SUMS_BINDING_BUFFER_INPUT_OUTPUT)
RWStructuredBuffer<ImportanceReduction> ImportanceReductionBuffer;

// Outputs

// Holds the importance of each block of pixels combined with the shadow edge term, which the rate pass reads rather than combining again.
// An unsampled block holds 0, and a sky block keeps its marker.
layout(binding = CLAMPING_SUMS_BINDING_COMBINED_IMPORTANCE_OUTPUT)
RWTexture2D<float> CombinedImportance;

groupshared uint  s_waveCounts[CLAMPING_SUMS_MAX_WAVES_PER_THREADGROUP];
groupshared float s_waveExcess[CLAMPING_SUMS_MAX_WAVES_PER_THREADGROUP];

// Threadgroup reduction of Falcor AdaptiveSampler clamping stats: the non-clamped pixel count,
// and the excess importance on pixels that Standard rescale would push above maxPerPixelSamplingRate.
// Each block counts once for each of its pixels on screen.
// Host zero-clears those fields; this pass only adds.
// Blocks that do not count, which are the out-of-bounds and the sky blocks, take no part.
void clampingSumsAccumulate(uint groupIndex, bool counts, float importance, float upperLimit, uint pixelCount)
{
  const bool blockIsClamped = counts && (importance > upperLimit);
  const bool blockIsNonClamped = counts && !blockIsClamped;

  const uint laneCount = WaveGetLaneCount();
  const uint waveIndex = groupIndex / laneCount;
  const uint numWaves = (CLAMPING_SUMS_THREADGROUP_SIZE + laneCount - 1u) / laneCount;

  const uint  waveCount = WaveActiveSum(blockIsNonClamped ? pixelCount : 0u);
  const float waveExcess = WaveActiveSum(blockIsClamped ? float(pixelCount) * (importance - upperLimit) : 0.0f);

  if (WaveIsFirstLane())
  {
    s_waveCounts[waveIndex] = waveCount;
    s_waveExcess[waveIndex] = waveExcess;
  }

  GroupMemoryBarrierWithGroupSync();

  if (groupIndex == 0)
  {
    uint  groupCount = 0u;
    float groupExcess = 0.0f;

    for (uint i = 0; i < numWaves; i++)
    {
      groupCount += s_waveCounts[i];
      groupExcess += s_waveExcess[i];
    }

    uint origVal;
    if (groupCount > 0u)
    {
      InterlockedAdd(ImportanceReductionBuffer[0].nonClampedCount, groupCount, origVal);
    }
    if (groupExcess > 0.0f)
    {
      InterlockedAddFloat(ImportanceReductionBuffer[0].excessImportance, groupExcess);
    }
  }
}

// Each thread combines the importance of a block of pixels. See calculateImportanceBlockWidth.
[shader("compute")]
[numthreads(CLAMPING_SUMS_THREADGROUP_SIZE_WIDTH, CLAMPING_SUMS_THREADGROUP_SIZE_HEIGHT, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex)
{
  const uvec2 blockCoordinate = dispatchThreadId.xy;
  const bool inBounds = all(blockCoordinate < calculateImportanceResolution(cb.camera.resolution, cb.sparseRenderingArgs));

  // The rate pass reads this combined importance, so the excess the clamping sums measure matches the rates.
  float importance = 0.0f;
  uint pixelCount = 0u;
  if (inBounds)
  {
    pixelCount = calculateImportanceBlockPixelCount(blockCoordinate, cb.camera.resolution, cb.sparseRenderingArgs);
    importance = loadCombinedImportance(Importance, ShadowEdgeImportance, blockCoordinate, cb.sparseRenderingArgs);
    if (isUnsampledPixelImportance(importance))
    {
      importance = 0.0f;
    }

    // Rounds to the 16-bit float that the image stores, so the sums add exactly the stored value.
    importance = f16tof32(f32tof16(importance));
    CombinedImportance[blockCoordinate] = importance;
  }
  const ImportanceRescaleBudget budget =
    calculateImportanceRescaleBudget(cb.sparseRenderingArgs, ImportanceReductionBuffer[0]);
  const float upperLimit = calculateStandardClampImportanceLimit(ImportanceReductionBuffer[0].sum, budget, cb.sparseRenderingArgs);

  clampingSumsAccumulate(groupIndex, inBounds && !isExcludedPixelImportance(importance), importance, upperLimit, pixelCount);
}
