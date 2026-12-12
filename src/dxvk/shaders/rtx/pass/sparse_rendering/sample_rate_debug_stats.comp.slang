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
#include "rtx/pass/sparse_rendering/sample_rate_debug_stats_binding_indices.h"
#include "rtx/pass/sparse_rendering/sparse_rendering.slangh"

// Inputs

layout(binding = SAMPLE_RATE_DEBUG_STATS_BINDING_ACTIVE_PIXEL_MASK_INPUT)
Texture2D<uint> ActivePixelMask;

// Outputs

layout(binding = SAMPLE_RATE_DEBUG_STATS_BINDING_BUFFER_OUTPUT)
RWStructuredBuffer<SampleRateDebugStats> SampleRateDebugStatsBuffer;

groupshared uint s_waveSums[SAMPLE_RATE_DEBUG_STATS_MAX_WAVES_PER_THREADGROUP];

// Threadgroup reduction of the 0/1 active pixel mask.
void sampleRateDebugAccumulate(uint groupIndex, uint sample)
{
  const uint laneCount = WaveGetLaneCount();
  const uint waveIndex = groupIndex / laneCount;
  const uint numWaves = (SAMPLE_RATE_DEBUG_STATS_THREADGROUP_SIZE + laneCount - 1u) / laneCount;

  const uint waveSum = WaveActiveSum(sample);

  if (WaveIsFirstLane())
  {
    s_waveSums[waveIndex] = waveSum;
  }

  GroupMemoryBarrierWithGroupSync();

  if (groupIndex == 0)
  {
    uint groupSum = 0u;

    for (uint i = 0; i < numWaves; i++)
    {
      groupSum += s_waveSums[i];
    }

    uint origVal;
    if (groupSum > 0u)
    {
      InterlockedAdd(SampleRateDebugStatsBuffer[0].selectedCount, groupSum, origVal);
    }
  }
}

[shader("compute")]
[numthreads(SAMPLE_RATE_DEBUG_STATS_THREADGROUP_SIZE_WIDTH, SAMPLE_RATE_DEBUG_STATS_THREADGROUP_SIZE_HEIGHT, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex)
{
  const uvec2 pixelCoordinate = dispatchThreadId.xy;
  const bool inBounds = all(pixelCoordinate < cb.camera.resolution);
  const uint sample = (inBounds && isActivePixelFromMask(ActivePixelMask, pixelCoordinate)) ? 1u : 0u;

  sampleRateDebugAccumulate(groupIndex, sample);
}
