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
#include "rtx/pass/sparse_rendering/importance_reduction_binding_indices.h"
#include "rtx/pass/sparse_rendering/importance.slangh"
#include "rtx/pass/sparse_rendering/sparse_rendering.slangh"
#include "rtx/utility/debug_view_helpers.slangh"
#include "rtx/utility/shader_types.slangh"

// Inputs

// Holds last frame's signal importance, which the temporal variance map pass wrote after DLSS-RR.
layout(binding = IMPORTANCE_REDUCTION_BINDING_SIGNAL_IMPORTANCE_INPUT)
Texture2D<float> SignalImportance;

// Holds last frame's shadow edge importance of each block and the linear view Z of the pixel it was evaluated at.
layout(binding = IMPORTANCE_REDUCTION_BINDING_SHADOW_EDGE_INPUT)
Texture2D<float2> ShadowEdge;

// These hold this frame's lean pass outputs at quarter resolution, in the top-left quadrant. See leanOutputCoordinate.
layout(binding = IMPORTANCE_REDUCTION_BINDING_LEAN_SCREEN_SPACE_MOTION_INPUT)
Texture2D<float2> LeanScreenSpaceMotion;

layout(binding = IMPORTANCE_REDUCTION_BINDING_LEAN_DISOCCLUSION_INPUT)
Texture2D<float> LeanDisocclusion;

layout(binding = IMPORTANCE_REDUCTION_BINDING_LEAN_LINEAR_VIEW_Z_INPUT)
Texture2D<float> LeanLinearViewZ;

// Holds last frame's linear view Z of RR's guide surface, which the full GBuffer wrote.
layout(binding = IMPORTANCE_REDUCTION_BINDING_PREVIOUS_GUIDE_LINEAR_VIEW_Z_INPUT)
Texture2D<float> PreviousGuideLinearViewZ;

// Clamps to the edge, so a gather clamps each of its texels as a clamped load does.
layout(binding = IMPORTANCE_REDUCTION_BINDING_NEAREST_SAMPLER)
SamplerState NearestSampler;

// Holds last frame's unstable thin feature flags. It is bound only while importanceUnstableThinBoostWeight is above 0.
layout(binding = IMPORTANCE_REDUCTION_BINDING_UNSTABLE_THIN_FEATURES_INPUT)
Texture2D<uint> PreviousUnstableThinFeatures;

// Outputs

layout(binding = IMPORTANCE_REDUCTION_BINDING_BUFFER_OUTPUT)
RWStructuredBuffer<ImportanceReduction> ImportanceReductionBuffer;

// These hold one texel per block of pixels. See calculateImportanceBlockWidth.
layout(binding = IMPORTANCE_REDUCTION_BINDING_IMPORTANCE_OUTPUT)
RWTexture2D<float> ImportanceOutput;

layout(r16f, binding = IMPORTANCE_REDUCTION_BINDING_SHADOW_EDGE_IMPORTANCE_OUTPUT)
RWTexture2D<float> ShadowEdgeImportanceOutput;

// Holds the depth of the surface each block's importance comes from, for depth-aware smoothing. It is bound only while that is on.
layout(r16f, binding = IMPORTANCE_REDUCTION_BINDING_IMPORTANCE_DEPTH_OUTPUT)
RWTexture2D<float> ImportanceDepthOutput;

// Holds 1 at blocks that take the disocclusion weight, so the blurs keep the weight there.
// It is bound only while keepsRevealsInSmoothing is set.
layout(r8, binding = IMPORTANCE_REDUCTION_BINDING_REVEAL_MASK_OUTPUT)
RWTexture2D<float> RevealMaskOutput;

groupshared float s_waveSums[IMPORTANCE_REDUCTION_MAX_WAVES_PER_THREADGROUP];
groupshared uint  s_waveSkyCounts[IMPORTANCE_REDUCTION_MAX_WAVES_PER_THREADGROUP];

// Performs a threadgroup-level reduction of per-block importance into ImportanceReductionBuffer[0].
// Each block counts once for each of its pixels on screen, so the sums and counts are those of the pixels.
// The host zero-clears the buffer.
// Out-of-bounds threads and sky blocks add nothing to the sum.
// Sky blocks are counted instead, so the rescale can leave them out.
void importanceReductionAccumulate(uint groupIndex, bool inBounds, float importance, uint pixelCount)
{
  const uint laneCount = WaveGetLaneCount();
  const uint waveIndex = groupIndex / laneCount;
  const uint numWaves = (IMPORTANCE_REDUCTION_THREADGROUP_SIZE + laneCount - 1u) / laneCount;
  const bool isSky = inBounds && isSkyPixelImportance(importance);
  const bool counts = inBounds && !isExcludedPixelImportance(importance);

  const float waveSum = WaveActiveSum(counts ? float(pixelCount) * importance : 0.0f);
  const uint  waveSkyCount = WaveActiveSum(isSky ? pixelCount : 0u);

  if (WaveIsFirstLane())
  {
    s_waveSums[waveIndex] = waveSum;
    s_waveSkyCounts[waveIndex] = waveSkyCount;
  }

  GroupMemoryBarrierWithGroupSync();

  if (groupIndex == 0)
  {
    float groupSum = 0.0f;
    uint  groupSkyCount = 0u;

    for (uint i = 0; i < numWaves; i++)
    {
      groupSum += s_waveSums[i];
      groupSkyCount += s_waveSkyCounts[i];
    }

    uint origVal;
    if (groupSum != 0.0f)
    {
      InterlockedAddFloat(ImportanceReductionBuffer[0].sum, groupSum);
    }
    if (groupSkyCount > 0u)
    {
      InterlockedAdd(ImportanceReductionBuffer[0].skyPixelCount, groupSkyCount, origVal);
    }
  }
}

// Returns the lean texel of the block that a pixel lies in. See leanBlockShift.
uvec2 calculateLeanCoordinate(uvec2 pixelCoordinate)
{
  return pixelCoordinate >> cb.sparseRenderingArgs.leanBlockShift;
}

// Reads the 2x2 lean texels nearest to a pixel: its own block's, and the neighbors on the side of the block the pixel lies in.
// The lean pass traces only one pixel of each block.
// Returns the texel closest to the camera, whose motion the pixel takes, so a pixel at a silhouette moves with the foreground,
// as temporal upscalers do.
// Returns the largest disocclusion among them, which widens strips too thin for one sample per block to catch reliably.
void loadDilatedLeanTexel(uvec2 pixelCoordinate, out uvec2 closestCoordinate, out float disocclusion)
{
  const uint blockShift = cb.sparseRenderingArgs.leanBlockShift;
  const int2 leanCoordinate = int2(calculateLeanCoordinate(pixelCoordinate));
  const int2 maxLeanCoordinate = int2((cb.camera.resolution + (1u << blockShift) - 1u) >> blockShift) - 1;
  const int2 neighborStep = int2((pixelCoordinate >> (blockShift - 1u)) & 1u) * 2 - 1;

  // Misses store a depth beyond every hit, so a hit is always preferred.
  float closestLinearViewZ = floatMax;
  closestCoordinate = uvec2(leanCoordinate);
  disocclusion = 0.0f;

  [unroll]
  for (int y = 0; y <= 1; ++y)
  {
    [unroll]
    for (int x = 0; x <= 1; ++x)
    {
      const int2 neighborOffset = int2(x, y) * neighborStep;
      const uvec2 neighborCoordinate = uvec2(clamp(leanCoordinate + neighborOffset, int2(0, 0), maxLeanCoordinate));
      disocclusion = max(disocclusion, LeanDisocclusion[neighborCoordinate]);

      const float linearViewZ = abs(LeanLinearViewZ[neighborCoordinate]);
      if (linearViewZ < closestLinearViewZ)
      {
        closestLinearViewZ = linearViewZ;
        closestCoordinate = neighborCoordinate;
      }
    }
  }
}

// Holds the depths that loadReprojectedSignalImportance tests each tap's last frame linear view Z against.
struct ReprojectedDepthTest
{
  bool testDepth;
  bool testOwnDepth;
  bool testNearestDepth;
  float expectedPreviousLinearViewZ;
  float expectedOwnPreviousLinearViewZ;
  float nearestPreviousLinearViewZ;

  bool matches(float previousLinearViewZ)
  {
    if (!testDepth)
    {
      return true;
    }

    if (testNearestDepth)
    {
      return matchesExpectedPreviousLinearViewZ(previousLinearViewZ, nearestPreviousLinearViewZ);
    }

    return matchesExpectedPreviousLinearViewZ(previousLinearViewZ, expectedPreviousLinearViewZ) ||
           (testOwnDepth && matchesExpectedPreviousLinearViewZ(previousLinearViewZ, expectedOwnPreviousLinearViewZ));
  }
};

// Returns the bilinear weights of the 2x2 taps at offsets (0, 0), (1, 0), (0, 1) and (1, 1) from the base texel.
float4 calculateBilinearWeights(float2 fraction)
{
  return float4(
    (1.0f - fraction.x) * (1.0f - fraction.y),
    fraction.x * (1.0f - fraction.y),
    (1.0f - fraction.x) * fraction.y,
    fraction.x * fraction.y);
}

// Returns last frame's shadow edge importance at a pixel space position, blended bilinearly from the map's blocks
// with the footprint clamped to the edge. Each block holds the depth of the pixel its term was evaluated at,
// and only blocks whose depth passes the same test as the signal's taps are blended. When none passes, all four are blended.
float loadReprojectedShadowEdgeImportance(float2 position, ReprojectedDepthTest depthTest)
{
  const SparseRenderingArgs args = cb.sparseRenderingArgs;
  const float2 texelPosition = position / float(calculateImportanceBlockWidth(args)) - 0.5f;
  const float2 baseTexel = floor(texelPosition);
  const float4 weights = calculateBilinearWeights(texelPosition - baseTexel);
  const int2 maxTexel = int2(calculateImportanceResolution(cb.camera.resolution, args)) - 1;
  const int2 offsets[4] = { int2(0, 0), int2(1, 0), int2(0, 1), int2(1, 1) };

  float matchedShadowEdge = 0.0f;
  float matchedWeight = 0.0f;
  float blendedShadowEdge = 0.0f;

  [unroll]
  for (uint i = 0; i < 4; ++i)
  {
    const float2 shadowEdge = ShadowEdge[clamp(int2(baseTexel) + offsets[i], int2(0, 0), maxTexel)];
    const float importance = max(shadowEdge.x, 0.0f);
    blendedShadowEdge += weights[i] * importance;
    if (depthTest.matches(shadowEdge.y))
    {
      matchedShadowEdge += weights[i] * importance;
      matchedWeight += weights[i];
    }
  }

  if (!(matchedWeight > 0.0f))
  {
    return blendedShadowEdge;
  }

  return matchedShadowEdge / matchedWeight;
}

// Returns last frame's normal and shadow edge importance at a pixel space position, with the 2x2 footprint clamped to the edge.
// The taps whose last frame depth matches either expected depth are blended bilinearly.
// The first comes from the closest lean texel, whose motion the block takes, and the second from the block's own lean texel,
// which often holds the background next to a silhouette.
// The lean pass traces one pixel per lean block, so both miss a thin occluder such as a fence bar, whose taps would then be left out.
// When the texel under the position, which holds what the block's center showed at full resolution, matches either or is nearer than both,
// only taps at its depth are blended instead.
// When none matches, as for a surface moving in depth, all four are blended.
// A primary miss has no depth to test, so all four are blended.
float2 loadReprojectedSignalImportance(
  float2 position, bool testDepth, float expectedPreviousLinearViewZ, bool testOwnDepth, float expectedOwnPreviousLinearViewZ, bool includeShadow)
{
  const float2 texelPosition = position - 0.5f;
  const float2 baseTexel = floor(texelPosition);
  const float4 weights = calculateBilinearWeights(texelPosition - baseTexel);
  const int2 maxTexel = int2(cb.camera.resolution) - 1;

  ReprojectedDepthTest depthTest;
  depthTest.testDepth = testDepth;
  depthTest.testOwnDepth = testOwnDepth;
  depthTest.testNearestDepth = false;
  depthTest.expectedPreviousLinearViewZ = expectedPreviousLinearViewZ;
  depthTest.expectedOwnPreviousLinearViewZ = expectedOwnPreviousLinearViewZ;
  depthTest.nearestPreviousLinearViewZ = 0.0f;
  if (testDepth)
  {
    const float nearestPreviousLinearViewZ = abs(PreviousGuideLinearViewZ[clamp(int2(floor(position)), int2(0, 0), maxTexel)]);
    const float nearerLimit = 1.0f - kReprojectionDepthTolerance;
    const bool isNearer = nearestPreviousLinearViewZ < expectedPreviousLinearViewZ * nearerLimit &&
                          (!testOwnDepth || nearestPreviousLinearViewZ < expectedOwnPreviousLinearViewZ * nearerLimit);
    depthTest.testNearestDepth = isNearer ||
                                 matchesExpectedPreviousLinearViewZ(nearestPreviousLinearViewZ, expectedPreviousLinearViewZ) ||
                                 (testOwnDepth && matchesExpectedPreviousLinearViewZ(nearestPreviousLinearViewZ, expectedOwnPreviousLinearViewZ));
    depthTest.nearestPreviousLinearViewZ = nearestPreviousLinearViewZ;
  }

  const int2 offsets[4] = { int2(0, 0), int2(1, 0), int2(0, 1), int2(1, 1) };
  float matchedSignalImportance = 0.0f;
  float matchedWeight = 0.0f;
  float blendedSignalImportance = 0.0f;

  [unroll]
  for (uint i = 0; i < 4; ++i)
  {
    const int2 texelCoordinate = clamp(int2(baseTexel) + offsets[i], int2(0, 0), maxTexel);
    // An unsampled pixel's marker counts as no signal.
    const float signalImportance = max(SignalImportance[texelCoordinate], 0.0f);
    blendedSignalImportance += weights[i] * signalImportance;

    bool matches = true;
    if (testDepth)
    {
      matches = depthTest.matches(PreviousGuideLinearViewZ[texelCoordinate]);
    }

    if (matches)
    {
      matchedSignalImportance += weights[i] * signalImportance;
      matchedWeight += weights[i];
    }
  }

  float2 reprojectedImportance = float2(blendedSignalImportance, 0.0f);
  if (matchedWeight > 0.0f)
  {
    reprojectedImportance.x = matchedSignalImportance / matchedWeight;
  }

  if (includeShadow)
  {
    reprojectedImportance.y = loadReprojectedShadowEdgeImportance(position, depthTest);
  }

  return reprojectedImportance;
}

// Bounds the rings of neighbors that the signal falloff reads.
static const int kMaxSignalFalloffRadius = 3;

// Returns the highest of last frame's signal importance around a pixel space position, each scaled by signalFalloff per pixel of distance.
// Ray Reconstruction's output flickers where the sampling density steps sharply, and that flicker raises the importance that caused it.
// Keeping a share of a nearby peak turns the step around a thin raised line into a slope, so the line cannot hold itself.
// Taps at any depth count, because the flicker follows the density on screen whatever surface it lands on.
float loadSignalFalloff(float2 position, float signalFalloff)
{
  const int2 maxTexel = int2(cb.camera.resolution) - 1;
  const int2 centerTexel = clamp(int2(floor(position)), int2(0, 0), maxTexel);
  const float log2Falloff = log2(signalFalloff);
  float highestSignalImportance = 0.0f;

  [unroll]
  for (int y = -kMaxSignalFalloffRadius; y <= kMaxSignalFalloffRadius; ++y)
  {
    [unroll]
    for (int x = -kMaxSignalFalloffRadius; x <= kMaxSignalFalloffRadius; ++x)
    {
      if (x == 0 && y == 0)
      {
        continue;
      }

      // An unsampled pixel's marker counts as no signal.
      const int2 texelCoordinate = clamp(centerTexel + int2(x, y), int2(0, 0), maxTexel);
      const float share = exp2(log2Falloff * length(float2(x, y)));
      highestSignalImportance = max(highestSignalImportance, share * max(SignalImportance[texelCoordinate], 0.0f));
    }
  }

  return highestSignalImportance;
}

bool isOnScreen(float2 position)
{
  return all(position >= float2(0.0f)) && all(position < float2(cb.camera.resolution));
}

// Returns the offset of the i-th pixel of a 2x2 block from its first pixel, in reading order.
int2 calculateBlockPixelOffset(uint i)
{
  return int2(i & 1u, i >> 1u);
}

// Returns whether last frame's full resolution guide misses at every pixel within a radius of the square of blockWidth pixels
// starting at a pixel. blockWidth is 1 or 2.
// Each 2x2 gather covers the pixels at offsets x and x + 1 and rows y and y + 1. The second ones lie outside the window when blockWidth is 1.
// In a sky-heavy frame, the gathers made the importance pass about 2.7 times faster than one load per pixel did.
bool isPreviousGuideMissAround(int2 firstPreviousPixel, const int radius, int blockWidth)
{
  const float2 rcpResolution = 1.0f / float2(cb.camera.resolution);
  const float missLinearViewZ = cb.primaryDirectNrd.missLinearViewZ;
  bool allMisses = true;

  [unroll]
  for (int y = -radius; y <= radius; y += 2)
  {
    [unroll]
    for (int x = -radius; x <= radius; x += 2)
    {
      // The corner between the 2x2 pixels makes the gather return exactly them.
      const int2 firstPixel = firstPreviousPixel + int2(x, y);
      const float2 gatherPosition = float2(firstPixel + 1) * rcpResolution;
      const float4 linearViewZ = PreviousGuideLinearViewZ.GatherRed(NearestSampler, gatherPosition);
      const bool includesRight = x + 1 < radius + blockWidth;
      const bool includesBottom = y + 1 < radius + blockWidth;

      // The gather returns the pixels in the order bottom left, bottom right, top right, top left.
      if (linearViewZ.w != missLinearViewZ ||
          (includesRight && linearViewZ.z != missLinearViewZ) ||
          (includesBottom && linearViewZ.x != missLinearViewZ) ||
          (includesRight && includesBottom && linearViewZ.y != missLinearViewZ))
      {
        allMisses = false;
      }
    }
  }

  return allMisses;
}

// Returns whether a block is sky that takes no samples.
// All 2x2 nearest lean texels must miss, and so must last frame's full resolution guide in the pixels around where the block's pixels came from
// that hold every pixel those lean texels can sample, so a static sky pixel next to geometry cannot flicker.
// Those are the pixels within 2 of them for 2x2 lean blocks and within 5 for 4x4 lean blocks.
// The lean pass traces one pixel per block, so geometry thinner than a block slips between its samples,
// and such a pixel would never be active while its samples elsewhere are scaled as if it were.
// Without valid history nothing confirms it, so no block counts as sky.
bool isSkyBlock(float2 previousPosition, int2 firstPreviousPixel, bool isMiss, SparseRenderingArgs args)
{
  if (!args.importanceArgs.excludeSkyPixels || !isMiss || !args.hasValidHistory)
  {
    return false;
  }

  // Content entering the screen has no previous guide to confirm it, and the lean texels can miss a thin wire there.
  // It takes the disocclusion weight as a reveal instead.
  if (!isOnScreen(previousPosition))
  {
    return false;
  }

  const int blockWidth = int(calculateImportanceBlockWidth(args));
  if (args.leanBlockShift > 1u)
  {
    return isPreviousGuideMissAround(firstPreviousPixel, 5, blockWidth);
  }

  return isPreviousGuideMissAround(firstPreviousPixel, 2, blockWidth);
}

// Returns the share of a block's pixels on screen that last frame's unstable thin feature pass flagged,
// where each pixel reads the pixel next to firstPreviousPixel at its offset within the block.
// Boosting the whole block whenever any pixel is flagged would boost up to 4 times the area that the flags cover.
float calculateUnstableThinFeatureShare(int2 firstPreviousPixel, uint2 blockSize)
{
  const int2 maxPixel = int2(cb.camera.resolution) - 1;
  uint flaggedCount = 0u;

  [unroll]
  for (uint i = 0u; i < 4u; ++i)
  {
    const int2 offset = calculateBlockPixelOffset(i);
    if (all(uint2(offset) < blockSize) &&
        (PreviousUnstableThinFeatures[clamp(firstPreviousPixel + offset, int2(0, 0), maxPixel)] & UNSTABLE_THIN_FEATURE_HOLD_MASK) != 0u)
    {
      flaggedCount++;
    }
  }

  return float(flaggedCount) / float(blockSize.x * blockSize.y);
}

// Returns whether the temporal variance map left all of the square of blockWidth pixels starting at a previous pixel unsampled.
bool isUnsampledAround(int2 firstPreviousPixel, uint blockWidth)
{
  const int2 maxPixel = int2(cb.camera.resolution) - 1;
  bool allUnsampled = true;

  [unroll]
  for (uint i = 0u; i < 4u; ++i)
  {
    const int2 offset = calculateBlockPixelOffset(i);
    if (all(uint2(offset) < blockWidth))
    {
      const int2 previousPixel = clamp(firstPreviousPixel + offset, int2(0, 0), maxPixel);
      allUnsampled = allUnsampled && SignalImportance[previousPixel] == kUnsampledSignalImportance;
    }
  }

  return allUnsampled;
}

// Stores a value in the debug view at each of a block's pixels on screen.
void storeBlockInDebugView(uvec2 blockOrigin, uint2 blockSize, float value)
{
  for (uint i = 0u; i < 4u; ++i)
  {
    const uint2 offset = uint2(calculateBlockPixelOffset(i));
    if (all(offset < blockSize))
    {
      storeInDebugView(blockOrigin + offset, value);
    }
  }
}

// Returns last frame's normal and shadow edge importance at previousPosition, where a block's surface came from.
// linearViewZ is the depth of the lean texel whose motion the block takes, and ownLinearViewZ is the depth of the block's own lean texel.
float2 calculateReprojectedImportance(
  uvec2 blockOrigin, float2 previousPosition, float linearViewZ, bool isMiss, float ownLinearViewZ, SparseRenderingArgs args)
{
  // The signal map is missing after the temporal variance map restarted or skipped a frame.
  if (args.resetTemporalVarianceAccumulation)
  {
    return float2(0.0f);
  }

  // A position off the previous screen has no signal.
  if (!isOnScreen(previousPosition))
  {
    return float2(0.0f);
  }

  // The expected depth sees the lean texel's depth along the ray of the block's first pixel.
  // Within a lean block that is close enough for the tolerance. A primary miss has no depth to test.
  const bool testDepth = !isMiss;
  float expectedPreviousLinearViewZ = 0.0f;
  if (testDepth)
  {
    expectedPreviousLinearViewZ = calculateExpectedPreviousLinearViewZ(cb.camera, blockOrigin, linearViewZ);
  }

  const bool testOwnDepth = ownLinearViewZ != cb.primaryDirectNrd.missLinearViewZ && ownLinearViewZ != linearViewZ;
  float expectedOwnPreviousLinearViewZ = 0.0f;
  if (testOwnDepth)
  {
    expectedOwnPreviousLinearViewZ = calculateExpectedPreviousLinearViewZ(cb.camera, blockOrigin, ownLinearViewZ);
  }

  return loadReprojectedSignalImportance(
    previousPosition, testDepth, expectedPreviousLinearViewZ, testOwnDepth, expectedOwnPreviousLinearViewZ, args.shadowEdgeWeight > 0.0f);
}

// Aggregates this frame's importance of a block of pixels, which all of its pixels share. See calculateImportanceBlockWidth.
// The center of the block's pixels on screen stands in for them, so the reprojection blends the 2x2 pixels around where it came from.
// Within a 4x4 lean block, the block's pixels share their nearest lean texels, so only the reprojection sees them apart.
// Returns the importance for the threadgroup reduction.
// Returns kSkyPixelImportance for a sky block that takes no samples.
// Returns 0 for an unsampled block, which it stores as kUnsampledPixelImportance.
float computeAndStoreBlockImportance(uvec2 blockCoordinate, uint2 blockSize)
{
  const SparseRenderingArgs args = cb.sparseRenderingArgs;
  const uvec2 blockOrigin = blockCoordinate << args.importanceBlockShift;
  const float2 blockCenter = float2(blockOrigin) + 0.5f * float2(blockSize);
  float importance = calculateBasePerPixelImportance(blockOrigin, args, cb.camera);
  float reprojectedSignal = 0.0f;
  float shadowImportance = 0.0f;
  float smoothingDepth = 0.0f;
  bool isUnsampled = false;
  bool isReveal = false;
  if (args.shadowEdgeWeight > 0.0f) {
    ShadowEdgeImportanceOutput[blockCoordinate] = 0.0f;
  }

  if (args.mode == SparseRenderingMode::Importance)
  {
    uvec2 motionCoordinate;
    float disocclusion;
    loadDilatedLeanTexel(blockOrigin, motionCoordinate, disocclusion);
    const float linearViewZ = LeanLinearViewZ[motionCoordinate];
    const bool isMiss = linearViewZ == cb.primaryDirectNrd.missLinearViewZ;
    smoothingDepth = abs(linearViewZ);

    // The block's first pixel came from firstPreviousPixel, and its other pixels from the pixels next to that.
    const float2 motion = LeanScreenSpaceMotion[motionCoordinate];
    const float2 previousPosition = blockCenter + motion;
    const int2 firstPreviousPixel = int2(floor(float2(blockOrigin) + 0.5f + motion));

    // The closest of the 2x2 lean texels is a miss only when all of them are.
    // While the sky is rendered densely, a sky pixel's sample adds nothing, so its share of the budget goes elsewhere.
    if (isSkyBlock(previousPosition, firstPreviousPixel, isMiss, args))
    {
      ImportanceOutput[blockCoordinate] = kSkyPixelImportance;
      if (bool(args.keepsRevealsInSmoothing))
      {
        RevealMaskOutput[blockCoordinate] = 0.0f;
      }
      if (cb.debugView == DEBUG_VIEW_SPARSE_RENDERING_REPROJECTED_SIGNAL)
      {
        storeBlockInDebugView(blockOrigin, blockSize, 0.0f);
      }
      return kSkyPixelImportance;
    }

    // Without valid history, last frame's maps and guide depth describe another view.
    // The importance then stays 0, and the rescale falls back to the target rate.
    if (args.hasValidHistory)
    {
      const bool hasPreviousPosition = isOnScreen(previousPosition);

      const float ownLinearViewZ = LeanLinearViewZ[calculateLeanCoordinate(blockOrigin)];

      // A block whose surface was hidden or off screen last frame takes the disocclusion weight as its importance.
      // A position off the previous screen counts too, because the lean test lets content within a pixel of the edge through.
      // The disocclusion is widened over the 2x2 nearest lean texels, so a block whose own texel was not revealed keeps its signal if larger.
      const float disocclusionWeight = args.importanceArgs.reprojection.disocclusionWeight;
      const bool isOwnReveal = disocclusionWeight > 0.0f && (LeanDisocclusion[calculateLeanCoordinate(blockOrigin)] > 0.0f || !hasPreviousPosition);
      const bool isNearReveal = disocclusionWeight > 0.0f && disocclusion > 0.0f;
      isReveal = isOwnReveal || isNearReveal;

      if (isOwnReveal)
      {
        // A revealed surface has no history to reproject, so the weight is its whole signal.
        // Its own lean texel holds its depth, while the closest of the 2x2 is usually the occluder.
        importance += disocclusionWeight;
        smoothingDepth = abs(ownLinearViewZ);
      }
      else
      {
        const float2 reprojectedImportance = calculateReprojectedImportance(blockOrigin, previousPosition, linearViewZ, isMiss, ownLinearViewZ, args);
        reprojectedSignal = reprojectedImportance.x;
        shadowImportance = f16tof32(f32tof16(reprojectedImportance.y));

        // The falloff runs ahead of the reduction, so the rescale's sums include it and the sampling budget holds.
        if (args.signalFalloff > 0.0f && !args.resetTemporalVarianceAccumulation && hasPreviousPosition)
        {
          reprojectedSignal = max(reprojectedSignal, loadSignalFalloff(previousPosition, args.signalFalloff));
        }

        importance += reprojectedSignal;
        if (isNearReveal)
        {
          importance = max(importance, disocclusionWeight - shadowImportance);
        }

        // Last frame's full resolution guide holds thin geometry, such as a fence, that the lean pass's samples miss.
        const int2 previousPixel = clamp(int2(floor(previousPosition)), int2(0, 0), int2(cb.camera.resolution) - 1);
        smoothingDepth = abs(PreviousGuideLinearViewZ[previousPixel]);
        isUnsampled = args.smoothingSkipsUnsampled && !args.resetTemporalVarianceAccumulation &&
                      isUnsampledAround(firstPreviousPixel, calculateImportanceBlockWidth(args));
      }

      // Ray Reconstruction cannot fill the gaps between sparse samples on unstable thin features, so their pixels take at least the boost weight.
      // The flags follow the surface, so the background seen through the feature is boosted too, which aliases with it.
      // The block takes the mean of its flagged pixels' boosted importance and its other pixels' importance.
      const float boostWeight = args.importanceUnstableThinBoostWeight;
      if (boostWeight > 0.0f && hasPreviousPosition)
      {
        const float unstableThinShare = calculateUnstableThinFeatureShare(firstPreviousPixel, blockSize);
        if (unstableThinShare > 0.0f)
        {
          importance = lerp(importance, max(importance, boostWeight - shadowImportance), unstableThinShare);
          isUnsampled = false;
        }
      }
    }
  }

  if (cb.debugView == DEBUG_VIEW_SPARSE_RENDERING_REPROJECTED_SIGNAL)
  {
    storeBlockInDebugView(blockOrigin, blockSize, combineImportance(reprojectedSignal, shadowImportance));
  }

  if (args.useDepthAwareSmoothing)
  {
    ImportanceDepthOutput[blockCoordinate] = min(smoothingDepth, kMaxSmoothingDepth);
  }

  if (bool(args.keepsRevealsInSmoothing))
  {
    RevealMaskOutput[blockCoordinate] = float(isReveal);
  }

  if (isUnsampled)
  {
    ImportanceOutput[blockCoordinate] = kUnsampledPixelImportance;
    return 0.0f;
  }

  // Rounds to the 16-bit float that the image stores, so the sum adds exactly the stored value.
  importance = f16tof32(f32tof16(finalizeImportance(importance)));
  ImportanceOutput[blockCoordinate] = importance;
  if (args.shadowEdgeWeight > 0.0f) {
    ShadowEdgeImportanceOutput[blockCoordinate] = shadowImportance;
  }
  return combineImportance(importance, shadowImportance);
}

// Each thread aggregates the importance of a block of pixels. See calculateImportanceBlockWidth.
[shader("compute")]
[numthreads(IMPORTANCE_REDUCTION_THREADGROUP_SIZE_WIDTH, IMPORTANCE_REDUCTION_THREADGROUP_SIZE_HEIGHT, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex)
{
  const uvec2 blockCoordinate = dispatchThreadId.xy;
  const bool inBounds = all(blockCoordinate < calculateImportanceResolution(cb.camera.resolution, cb.sparseRenderingArgs));

  float importance = 0.0f;
  uint pixelCount = 0u;
  if (inBounds)
  {
    const uint2 blockSize = calculateImportanceBlockSize(blockCoordinate, cb.camera.resolution, cb.sparseRenderingArgs);
    pixelCount = blockSize.x * blockSize.y;
    importance = computeAndStoreBlockImportance(blockCoordinate, blockSize);
  }

  importanceReductionAccumulate(groupIndex, inBounds, importance, pixelCount);
}
