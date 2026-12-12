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

//!variant importance_blur.comp
//!>       IMPORTANCE_BLUR_VERTICAL=0
//!variant importance_blur_vertical.comp
//!>       IMPORTANCE_BLUR_VERTICAL=1
//!end-variants

#include "rtx/pass/sparse_rendering/importance_blur_binding_indices.h"
#include "rtx/pass/sparse_rendering/importance_blur.slangh"
#include "rtx/pass/sparse_rendering/sparse_rendering.slangh"

#ifndef IMPORTANCE_BLUR_VERTICAL
#define IMPORTANCE_BLUR_VERTICAL 0
#endif

// The two variants are the passes of a separable Gaussian blur.
// While blursImportance is set, they blur the importance, combined with the shadow edge term while includesShadowEdges is set.
// Otherwise they blur only the shadow edge importance.
// See "Importance blur" in documentation/SparseRenderingImportance.md.

// Inputs

// These hold one texel per block of pixels. See calculateImportanceBlockWidth.
// The importance also holds the markers of the blocks that the blur leaves out.
// The vertical pass reads it only at its own block.
layout(binding = IMPORTANCE_BLUR_BINDING_IMPORTANCE_INPUT)
Texture2D<float> ImportanceInput;

// Holds the shadow edge term that the importance pass reprojected.
// The horizontal pass reads it while it blurs the term, and the vertical pass reads it at its own block while includesShadowEdges is set.
layout(binding = IMPORTANCE_BLUR_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT)
Texture2D<float> ShadowEdgeImportanceInput;

// Holds the depth the importance pass writes for depth-aware smoothing. It is bound only while useDepthAwareSmoothing is set.
layout(binding = IMPORTANCE_BLUR_BINDING_IMPORTANCE_DEPTH_INPUT)
Texture2D<float> ImportanceDepth;

// Holds 1 at the blocks that take the disocclusion weight. It is bound only while revealImportance is above 0.
layout(binding = IMPORTANCE_BLUR_BINDING_REVEAL_MASK_INPUT)
Texture2D<float> RevealMask;

// Holds the sums that the horizontal pass writes. See ScratchOutput.
layout(binding = IMPORTANCE_BLUR_BINDING_SCRATCH_INPUT)
Texture2D<float2> ScratchInput;

// Input-Outputs

// The vertical pass blurs the shadow edge importance in place while blursImportance is not set.
// Each thread reads its own block's term before overwriting it, and reads the taps from the scratch.
layout(r16f, binding = IMPORTANCE_BLUR_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT_OUTPUT)
RWTexture2D<float> ShadowEdgeImportance;

// Outputs

// Holds the weighted sum of the blurred value over each block's row of taps, and the sum of the weights.
layout(rg16f, binding = IMPORTANCE_BLUR_BINDING_SCRATCH_OUTPUT)
RWTexture2D<float2> ScratchOutput;

// It is bound only while blursImportance is set.
layout(binding = IMPORTANCE_BLUR_BINDING_IMPORTANCE_OUTPUT)
RWTexture2D<float> ImportanceOutput;

layout(push_constant)
ConstantBuffer<ImportanceBlurArgs> cb;

// The tile spans the group and the taps on either side of it along the pass's axis. The group is square, so this fits either axis.
static const uint kTileSize =
  (IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH + 2u * IMPORTANCE_BLUR_MAX_RADIUS) * IMPORTANCE_BLUR_THREADGROUP_SIZE_HEIGHT;
static const uint kWeightCount = 2u * IMPORTANCE_BLUR_MAX_RADIUS + 1u;

groupshared float s_weights[kWeightCount];
#if IMPORTANCE_BLUR_VERTICAL
// Each entry packs the two sums into 16-bit floats, which is what the scratch holds.
groupshared uint s_sums[kTileSize];
groupshared float s_depth[kTileSize];
#else
// Each entry packs the blurred value and the depth into 16-bit floats.
groupshared uint s_valueAndDepth[kTileSize];
#endif

// Stores the weights of the taps out to the radius.
void storeBlurWeights(uint groupIndex, uint radius)
{
  if (groupIndex <= 2u * radius)
  {
    const int offset = int(groupIndex) - int(radius);
    s_weights[groupIndex] = exp(float(offset * offset) * cb.exponentScale);
  }
}

#if IMPORTANCE_BLUR_VERTICAL

// Blurs a block's column of sums from the tile and writes the result.
// Returns the change of the block's importance, counted once for each of its pixels.
float blurColumn(uint2 blockCoordinate, uint centerIndex, uint radius)
{
  const float centerImportance = ImportanceInput[blockCoordinate];
  if (isExcludedPixelImportance(centerImportance))
  {
    if (cb.blursImportance)
    {
      ImportanceOutput[blockCoordinate] = centerImportance;
    }
    return 0.0f;
  }

  const float centerDepth = s_depth[centerIndex];
  float sum = 0.0f;
  float weightSum = 0.0f;
  for (int offset = -int(radius); offset <= int(radius); ++offset)
  {
    const uint tapIndex = uint(int(centerIndex) + offset * IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH);
    if (cb.useDepthAwareSmoothing && !matchesSmoothingDepth(s_depth[tapIndex], centerDepth))
    {
      continue;
    }

    const uint sums = s_sums[tapIndex];
    const float weight = s_weights[uint(offset + int(radius))];
    sum += weight * f16tof32(sums);
    weightSum += weight * f16tof32(sums >> 16u);
  }

  // The block's own tap has a weight of 1 in both passes, so the sum of the weights is at least 1.
  float blurredValue = sum / weightSum;

  // Only this pass raises a revealed block, because the horizontal pass's sums would spread a raise along the block's column.
  const bool isReveal = cb.revealImportance > 0.0f && RevealMask[blockCoordinate] > 0.5f;
  const float pixelCount = calculateBlurBlockPixelCount(blockCoordinate, cb.pixelResolution, cb.blockShift);

  if (cb.blursImportance)
  {
    // The importance pass summed the importance combined with the shadow edge term exactly when the blur includes the term.
    float centerValue = centerImportance;
    if (cb.includesShadowEdges)
    {
      centerValue = combineImportance(centerImportance, ShadowEdgeImportanceInput[blockCoordinate]);
    }

    // The value holds both terms, so the block keeps at least the reveal importance, up to its own value. See keepRevealImportance.
    if (isReveal)
    {
      blurredValue = max(blurredValue, min(centerValue, cb.revealImportance));
    }

    // Rounds to the 16-bit float that the image stores, so the change counts exactly the stored value.
    blurredValue = f16tof32(f32tof16(blurredValue));
    ImportanceOutput[blockCoordinate] = blurredValue;
    return pixelCount * (blurredValue - centerValue);
  }

  // The importance stays unblurred, so only the shadow edge term can rise.
  const float centerShadowEdge = ShadowEdgeImportance[blockCoordinate];
  if (isReveal)
  {
    float importance = centerImportance;
    keepRevealImportance(importance, blurredValue, centerImportance, centerShadowEdge, cb.revealImportance);
  }

  // The change counts the 16-bit float that the image stores.
  blurredValue = f16tof32(f32tof16(blurredValue));
  ShadowEdgeImportance[blockCoordinate] = blurredValue;
  return pixelCount * (blurredValue - centerShadowEdge);
}

// Each thread sums the horizontal pass's sums over its block's column, and divides by the summed weights.
// A tap that either pass left out then takes no part in the normalization.
// Under depth-aware smoothing, the horizontal pass compares a tap with the block of its row in this block's column,
// and this pass compares that block with this one.
// A block marked as sky, revealed or unsampled keeps its marker and its shadow edge term.
[shader("compute")]
[numthreads(IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH, IMPORTANCE_BLUR_THREADGROUP_SIZE_HEIGHT, 1)]
void main(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID, uint groupIndex : SV_GroupIndex)
{
  const uint radius = min(cb.radius, uint(IMPORTANCE_BLUR_MAX_RADIUS));
  const int2 groupOrigin = int2(groupId.xy * uint2(IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH, IMPORTANCE_BLUR_THREADGROUP_SIZE_HEIGHT));
  const uint tileHeight = IMPORTANCE_BLUR_THREADGROUP_SIZE_HEIGHT + 2u * radius;
  const int2 maxBlock = int2(cb.resolution) - 1;

  for (uint i = groupIndex; i < IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH * tileHeight; i += IMPORTANCE_BLUR_THREADGROUP_SIZE)
  {
    const int2 tileOffset = int2(int(i % IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH), int(i / IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH) - int(radius));
    const int2 tapCoordinate = clamp(groupOrigin + tileOffset, int2(0, 0), maxBlock);
    const float2 sums = ScratchInput[tapCoordinate];
    s_sums[i] = f32tof16(sums.x) | (f32tof16(sums.y) << 16u);
    s_depth[i] = cb.useDepthAwareSmoothing ? ImportanceDepth[tapCoordinate] : 0.0f;
  }

  storeBlurWeights(groupIndex, radius);

  GroupMemoryBarrierWithGroupSync();

  const uint2 blockCoordinate = uint2(groupOrigin) + localId.xy;
  float sumChange = 0.0f;
  if (all(blockCoordinate < cb.resolution))
  {
    const uint centerIndex = (localId.y + radius) * IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH + localId.x;
    sumChange = blurColumn(blockCoordinate, centerIndex, radius);
  }

  accumulateImportanceSumChange(groupIndex, sumChange);
}

#else

// Returns the value that the passes blur at a block, which holds the importance's marker at a block that the blur leaves out.
float loadBlurValue(int2 blockCoordinate)
{
  const float importance = ImportanceInput[blockCoordinate];
  if (isExcludedPixelImportance(importance))
  {
    return importance;
  }

  if (cb.blursImportance)
  {
    return cb.includesShadowEdges ? combineImportance(importance, ShadowEdgeImportanceInput[blockCoordinate]) : importance;
  }

  return ShadowEdgeImportanceInput[blockCoordinate];
}

// Each thread sums the taps in its block's row, leaving out excluded blocks, and taps at another depth under depth-aware smoothing.
// It sums at excluded blocks too, because the taps in their rows still count for the blocks above and below them.
[shader("compute")]
[numthreads(IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH, IMPORTANCE_BLUR_THREADGROUP_SIZE_HEIGHT, 1)]
void main(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID, uint groupIndex : SV_GroupIndex)
{
  const uint radius = min(cb.radius, uint(IMPORTANCE_BLUR_MAX_RADIUS));
  const int2 groupOrigin = int2(groupId.xy * uint2(IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH, IMPORTANCE_BLUR_THREADGROUP_SIZE_HEIGHT));
  const uint tileWidth = IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH + 2u * radius;
  const int2 maxBlock = int2(cb.resolution) - 1;

  // Every lane loads the halo before out-of-bounds lanes leave the group.
  for (uint i = groupIndex; i < tileWidth * IMPORTANCE_BLUR_THREADGROUP_SIZE_HEIGHT; i += IMPORTANCE_BLUR_THREADGROUP_SIZE)
  {
    const int2 tileOffset = int2(int(i % tileWidth) - int(radius), int(i / tileWidth));
    const int2 tapCoordinate = clamp(groupOrigin + tileOffset, int2(0, 0), maxBlock);
    const float depth = cb.useDepthAwareSmoothing ? ImportanceDepth[tapCoordinate] : 0.0f;
    s_valueAndDepth[i] = f32tof16(loadBlurValue(tapCoordinate)) | (f32tof16(depth) << 16u);
  }

  storeBlurWeights(groupIndex, radius);

  GroupMemoryBarrierWithGroupSync();

  const uint2 blockCoordinate = uint2(groupOrigin) + localId.xy;
  if (any(blockCoordinate >= cb.resolution))
  {
    return;
  }

  const uint centerIndex = localId.y * tileWidth + localId.x + radius;
  const uint centerValueAndDepth = s_valueAndDepth[centerIndex];

  // A sky block has no depth to compare the taps with, so its sums stay 0 under depth-aware smoothing.
  if (cb.useDepthAwareSmoothing && isSkyPixelImportance(f16tof32(centerValueAndDepth)))
  {
    ScratchOutput[blockCoordinate] = float2(0.0f, 0.0f);
    return;
  }

  const float centerDepth = f16tof32(centerValueAndDepth >> 16u);
  float sum = 0.0f;
  float weightSum = 0.0f;
  for (int offset = -int(radius); offset <= int(radius); ++offset)
  {
    const uint valueAndDepth = s_valueAndDepth[uint(int(centerIndex) + offset)];
    const float value = f16tof32(valueAndDepth);
    if (isExcludedPixelImportance(value))
    {
      continue;
    }

    if (cb.useDepthAwareSmoothing && !matchesSmoothingDepth(f16tof32(valueAndDepth >> 16u), centerDepth))
    {
      continue;
    }

    const float weight = s_weights[uint(offset + int(radius))];
    sum += weight * value;
    weightSum += weight;
  }

  ScratchOutput[blockCoordinate] = float2(sum, weightSum);
}

#endif
