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

//!variant temporal_variance_map.comp
//!>       TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION=0
//!variant temporal_variance_map_half.comp
//!>       TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION=1
//!end-variants

// Port of Falcor TemporalVarianceMap.cs.slang::createVarianceMap.
// Exponentially weighted moving variance/average of CIE Lab L* (luminance).
// https://en.wikipedia.org/wiki/Moving_average#Exponentially_weighted_moving_variance_and_standard_deviation
// Unlike Falcor, the map also counts each pixel's history length, which raises the blend weight of a short history
// and drives the importance boost after a disocclusion. See temporal_variance_map.slangh for the packing.
//
// The pass also evaluates the signal terms of next frame's importance from this frame's data, see importance.slangh.
// The history follows RR's guide surface: it reprojects with RR's motion guide and restarts where the full GBuffer's
// disocclusion test, which compares RR's guide depth, finds a disocclusion.

#include "rtx/pass/common_bindings.slangh"
#include "rtx/pass/sparse_rendering/temporal_variance_map_binding_indices.h"
#include "rtx/pass/sparse_rendering/sparse_rendering.h"
#include "rtx/pass/sparse_rendering/sparse_rendering.slangh"
#include "rtx/pass/sparse_rendering/importance.slangh"
#include "rtx/pass/sparse_rendering/temporal_variance_map.slangh"
#include "rtx/utility/common.slangh"
#include "rtx/utility/debug_view_helpers.slangh"
#include "rtx/utility/geometry_flags.slangh"
#include "rtx/utility/noise.slangh"

// Inputs

layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_COLOR_INPUT)
Texture2D<float4> InputColor;

layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_SCREEN_SPACE_MOTION_INPUT)
Texture2D<float2> ScreenSpaceMotion;

layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_VARIANCE_AND_AVERAGE_HISTORY_INPUT)
Texture2D<uint2> VarianceAndAverageHistory;

layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_BILINEAR_SAMPLER)
SamplerState BilinearSampler;

layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_PERCEPTUAL_ROUGHNESS_INPUT)
Texture2D<float> PrimaryPerceptualRoughness;

layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_SPECULAR_ALBEDO_INPUT)
Texture2D<float4> PrimarySpecularAlbedo;

layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_SHARED_FLAGS_INPUT)
Texture2D<uint16_t> SharedFlags;

layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_ALBEDO_INPUT)
Texture2D<float4> Albedo;

// Holds this frame's full resolution disocclusion mask, which the full GBuffer writes. It is bound only while the reset is enabled.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_DISOCCLUSION_INPUT)
Texture2D<float> Disocclusion;

// These hold this frame's and last frame's linear view Z of RR's guide surface, which the full GBuffer writes.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_GUIDE_LINEAR_VIEW_Z_INPUT)
Texture2D<float> GuideLinearViewZ;

layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_GUIDE_LINEAR_VIEW_Z_INPUT)
Texture2D<float> PreviousGuideLinearViewZ;

// Holds the luminance of what composite renders at every pixel whether or not it is active, such as emission and dense sky.
// Composite writes it only while useNoiselessShare is set.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_NOISELESS_LUMINANCE_INPUT)
Texture2D<float> NoiselessLuminance;

// Holds the transmittance of the layers in front of the primary surface, which the full GBuffer writes under the same condition.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_LAYER_TRANSMITTANCE_INPUT)
Texture2D<float> LayerTransmittance;

layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_PSR_TRANSMITTANCE_INPUT)
Texture2D<float> PsrTransmittance;

// Holds this frame's active pixels.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_ACTIVE_PIXEL_MASK_INPUT)
Texture2D<uint> ActivePixelMask;

layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_PIXEL_SAMPLING_RATE_INPUT)
Texture2D<float> PixelSamplingRate;

// Holds last frame's per-pixel sampling rates. It is bound only while rtx.sparseRendering.temporalVarianceMap.skipRateChanges is set.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_PIXEL_SAMPLING_RATE_INPUT)
Texture2D<float> PreviousPixelSamplingRate;

// Holds this frame's direct illuminance, which the direct lighting pass writes at active pixels only.
// It is bound only while shadowEdgeWeight or revealEstimateWeight is above 0.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_DIRECT_ILLUMINANCE_INPUT)
Texture2D<float> DirectIlluminance;

// Holds last frame's accumulated direct illuminance and sample count in xy, and its primary shading normal's signed octahedral coordinates in zw.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_DIRECT_ILLUMINANCE_HISTORY_INPUT)
Texture2D<float4> DirectIlluminanceHistory;

// Holds this frame's packed primary shading normal at every pixel, including inactive sparse pixels.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_PRIMARY_WORLD_SHADING_NORMAL_INPUT)
Texture2D<uint> PrimaryWorldShadingNormal;

// Holds this frame's luminance of the direct light the primary surface reflects, which the direct lighting pass writes at active pixels only.
// It is bound only while shadowEdgeUsesReflectedLight is set.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_DIRECT_REFLECTED_LUMINANCE_INPUT)
Texture2D<float> DirectReflectedLuminance;

// Holds last frame's accumulated reflected direct luminance. See accumulateDirectReflectedLuminance.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_DIRECT_REFLECTED_LUMINANCE_HISTORY_INPUT)
Texture2D<float2> DirectReflectedLuminanceHistory;

// Holds the strong changes each pixel measured last frame, at the history extent. See encodeSurpriseRatio. It is bound only while propagateSurprises is set.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_SURPRISE_INPUT)
Texture2D<float> PreviousSurprise;

// Holds this frame's importance of each block before smoothing, which is last frame's signal importance reprojected to this frame's blocks.
// Revealed blocks hold the disocclusion weight. Negative values mark sky and unsampled blocks. See calculateImportanceBlockWidth.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_IMPORTANCE_INPUT)
Texture2D<float> Importance;

// These hold the screen-space motion and this frame's and last frame's world position of the primary surface, which the full GBuffer writes.
// At a PSR pixel, that is the surface the PSR path reached rather than RR's guide surface.
// They are read while directLightThroughPsr is set.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_PRIMARY_SCREEN_SPACE_MOTION_INPUT)
Texture2D<float2> PrimaryScreenSpaceMotion;

layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_PRIMARY_WORLD_POSITION_INPUT)
Texture2D<float4> PrimaryWorldPosition;

layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_PRIMARY_WORLD_POSITION_INPUT)
Texture2D<float4> PreviousPrimaryWorldPosition;

// Holds this frame's unstable thin feature flags, which next frame's importance pass reads.
// It is bound only while importanceUnstableThinBoostWeight is above 0, and only the importance sources view reads it.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_UNSTABLE_THIN_FEATURES_INPUT)
Texture2D<uint> UnstableThinFeatures;

// Holds last frame's linear view Z of the representative pixel of each history texel. See loadHistoryLinearViewZ.
// It is bound only in the half resolution variant.
layout(binding = TEMPORAL_VARIANCE_MAP_BINDING_PREVIOUS_HISTORY_LINEAR_VIEW_Z_INPUT)
Texture2D<float> PreviousHistoryLinearViewZ;

// Inputs/Outputs

// Holds the farthest linear view Z each pixel saw in recent frames. See updateFarthestLinearViewZ.
layout(r32f, binding = TEMPORAL_VARIANCE_MAP_BINDING_FARTHEST_LINEAR_VIEW_Z_INPUT_OUTPUT)
RWTexture2D<float> FarthestLinearViewZ;

// Holds the frames left during which a pixel holds the signal of thin geometry. It is bound only while thinGeometryHoldDecay is above 0.
layout(r8ui, binding = TEMPORAL_VARIANCE_MAP_BINDING_THIN_GEOMETRY_HOLD_INPUT_OUTPUT)
RWTexture2D<uint> ThinGeometryHold;

// Outputs

layout(rg32ui, binding = TEMPORAL_VARIANCE_MAP_BINDING_ACCUMULATED_VARIANCE_AND_AVERAGE_OUTPUT)
RWTexture2D<uint2> AccumulatedVarianceAndAverage;

layout(r16f, binding = TEMPORAL_VARIANCE_MAP_BINDING_SIGNAL_IMPORTANCE_OUTPUT)
RWTexture2D<float> SignalImportance;

// Holds the weighted shadow edge term of each block, which the next frame's importance pass reprojects before the blur spreads it,
// and the linear view Z of the block's representative pixel, which that reprojection tests. See evaluateBlockTerms.
// It holds one texel per block of pixels, like the importance images.
layout(rg16f, binding = TEMPORAL_VARIANCE_MAP_BINDING_SHADOW_EDGE_OUTPUT)
RWTexture2D<float2> ShadowEdgeOutput;

layout(rgba16f, binding = TEMPORAL_VARIANCE_MAP_BINDING_ACCUMULATED_DIRECT_ILLUMINANCE_OUTPUT)
RWTexture2D<float4> AccumulatedDirectIlluminance;

layout(rg16f, binding = TEMPORAL_VARIANCE_MAP_BINDING_ACCUMULATED_DIRECT_REFLECTED_LUMINANCE_OUTPUT)
RWTexture2D<float2> AccumulatedDirectReflectedLuminance;

layout(r8, binding = TEMPORAL_VARIANCE_MAP_BINDING_SURPRISE_OUTPUT)
RWTexture2D<float> Surprise;

layout(r32f, binding = TEMPORAL_VARIANCE_MAP_BINDING_HISTORY_LINEAR_VIEW_Z_OUTPUT)
RWTexture2D<float> HistoryLinearViewZ;

// The tiles hold this frame's inputs at the group's pixels and at the pixels within a border around them,
// for the taps at fixed offsets from a pixel. Each entry holds the value at its coordinate clamped to the screen.
// A tap clamped to the screen lies between the pixel and the unclamped tap, so a tap reads the entry at its unclamped coordinate.
static const int kGroupWidth = TEMPORAL_VARIANCE_MAP_THREADGROUP_SIZE_WIDTH;
static const int kGroupHeight = TEMPORAL_VARIANCE_MAP_THREADGROUP_SIZE_HEIGHT;
// The half resolution variant covers the group's pixels with one thread per 2x2 block. See calculatePixelPos.
#if TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
static const int kThreadGroupWidth = kGroupWidth / 2;
static const int kThreadGroupHeight = kGroupHeight / 2;
#else
static const int kThreadGroupWidth = kGroupWidth;
static const int kThreadGroupHeight = kGroupHeight;
#endif
static const uint kGroupThreadCount = uint(kThreadGroupWidth * kThreadGroupHeight);

// Covers the 3x3 pixels around each pixel.
static const int kNearTileBorder = 1;
static const int kNearTileWidth = kGroupWidth + 2 * kNearTileBorder;
static const int kNearTileHeight = kGroupHeight + 2 * kNearTileBorder;

// Covers the grid that loadBlockNearbyNoiselessLuminance reads.
static const int kNoiselessTileBorder = 6;
static const int kNoiselessTileWidth = kGroupWidth + 2 * kNoiselessTileBorder;
static const int kNoiselessTileHeight = kGroupHeight + 2 * kNoiselessTileBorder;

// Matches the largest rateChangeReach that the tile covers. A larger reach reads the texture instead.
static const int kSamplingRateTileBorder = 4;
static const int kSamplingRateTileWidth = kGroupWidth + 2 * kSamplingRateTileBorder;
static const int kSamplingRateTileHeight = kGroupHeight + 2 * kSamplingRateTileBorder;

// The tile keeps only the luminances that the pass reads from the post-RR color.
groupshared float s_postRrLuminance[kNearTileWidth * kNearTileHeight];
groupshared float s_postRrBt709Luminance[kNearTileWidth * kNearTileHeight];
groupshared float s_albedoLuminance[kNearTileWidth * kNearTileHeight];
groupshared bool s_hasAlbedo[kNearTileWidth * kNearTileHeight];
groupshared float s_guideLinearViewZ[kNearTileWidth * kNearTileHeight];
// Holds the noiseless luminance with non-finite and negative values at 0. It is loaded only while useNoiselessShare is set.
groupshared float s_noiselessLuminance[kNoiselessTileWidth * kNoiselessTileHeight];
// It is loaded only while usesSamplingRateTile returns true.
groupshared float s_pixelSamplingRate[kSamplingRateTileWidth * kSamplingRateTileHeight];

// The pixels of each 2x2 block share some terms, which the block's quad of lanes, or its thread in the half resolution variant,
// evaluates together. See evaluateBlockTerms.
// While the importance images hold a texel per pixel, each pixel is a block of its own, whose thread evaluates its terms where it needs them.
static const int kBlockGroupWidth = kGroupWidth / 2;
// Marks a block whose pixels are all off screen or primary misses.
static const uint kNoBlockRepresentative = 4u;
// Marks a block whose reveal estimate was not evaluated.
static const float kUnevaluatedRevealEstimate = -2.0f;

#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
// Returns whether each pixel is a block of its own. The half resolution variant always uses 2x2 blocks,
// and leaves out the code that calls this, because Slang keeps branches on constant conditions.
// The result holds for the whole dispatch, so the quad operations below may run under it.
bool usesPixelBlocks()
{
  return cb.sparseRenderingArgs.importanceBlockShift == 0u;
}

// Returns whether the four lanes of a block's quad split the block's taps between them.
bool splitsBlockTaps()
{
  return !usesPixelBlocks();
}
#endif

#if TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
// Returns the first pixel of a thread's 2x2 block. The thread evaluates the block's terms alone,
// so it takes the shares of the block's taps that the four lanes of a quad take in the full resolution variant.
uint2 calculatePixelPos(uint2 groupId, uint groupIndex)
{
  const uint2 block = uint2(groupIndex % uint(kBlockGroupWidth), groupIndex / uint(kBlockGroupWidth));
  return groupId * uint2(kGroupWidth, kGroupHeight) + 2u * block;
}
#else
// Returns the pixel of a thread. Each quad of lanes covers a 2x2 block, with lane bit 0 along x and bit 1 along y,
// so the block operations below can combine the shares of a block's taps that its four lanes evaluate.
uint2 calculatePixelPos(uint2 groupId, uint groupIndex)
{
  const uint blockIndex = groupIndex / 4u;
  const uint2 block = uint2(blockIndex % uint(kBlockGroupWidth), blockIndex / uint(kBlockGroupWidth));
  return groupId * uint2(kGroupWidth, kGroupHeight) + 2u * block + uint2(groupIndex & 1u, (groupIndex >> 1u) & 1u);
}
#endif

uint getBlockPixelCount()
{
#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (usesPixelBlocks())
  {
    return 1u;
  }
#endif

  return 4u;
}

// Returns the number of shares of a block's taps that a thread evaluates.
uint calculateBlockShareCount()
{
#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (splitsBlockTaps())
  {
    return 1u;
  }
#endif

  return 4u;
}

// Returns the quad lane whose share of a block's taps is the share-th of those that a thread evaluates.
uint calculateShareLane(uint quadLane, uint share)
{
#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (splitsBlockTaps())
  {
    return quadLane;
  }
#endif

  return share;
}

// Returns the index of a pixel within its block, in reading order.
// While the block's quad splits its taps, the index is also the pixel's lane within the quad.
uint calculateBlockPixelIndex(uint2 pixelPos)
{
#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (usesPixelBlocks())
  {
    return 0u;
  }
#endif

  return (pixelPos.y & 1u) * 2u + (pixelPos.x & 1u);
}

// Returns the first pixel of a pixel's block.
uint2 calculateBlockOrigin(uint2 pixelPos)
{
#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (usesPixelBlocks())
  {
    return pixelPos;
  }
#endif

  return pixelPos & ~1u;
}

uint2 calculateBlockPixel(uint2 blockOrigin, uint blockPixelIndex)
{
  return blockOrigin + uint2(blockPixelIndex & 1u, blockPixelIndex >> 1u);
}

// These combine a value over the shares of a block's taps.
// Where the shares lie on a quad's four lanes, all four must be active, and every lane returns the same result.
float blockSum(float value)
{
#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (splitsBlockTaps())
  {
    value += QuadReadAcrossX(value);
    value += QuadReadAcrossY(value);
  }
#endif

  return value;
}

float blockMin(float value)
{
#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (splitsBlockTaps())
  {
    value = min(value, QuadReadAcrossX(value));
    value = min(value, QuadReadAcrossY(value));
  }
#endif

  return value;
}

float blockMax(float value)
{
#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (splitsBlockTaps())
  {
    value = max(value, QuadReadAcrossX(value));
    value = max(value, QuadReadAcrossY(value));
  }
#endif

  return value;
}

bool blockAny(bool value)
{
#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (splitsBlockTaps())
  {
    uint bits = value ? 1u : 0u;
    bits |= QuadReadAcrossX(bits);
    bits |= QuadReadAcrossY(bits);
    value = bits != 0u;
  }
#endif

  return value;
}

// Returns a lane's axis within its quad: (1, 0), (0, 1), (1, 1) or (1, -1).
// Each lane takes the taps on both sides along its axis, which together cover a ring's 8 neighbors.
int2 calculateQuadAxis(uint quadLane)
{
  return int2(quadLane == 1u ? 0 : 1, quadLane == 0u ? 0 : (quadLane == 3u ? -1 : 1));
}

// The half resolution variant evaluates one pixel of each 2x2 block and stores its results at all of the block's pixels,
// so the passes that read them find a result at every pixel. The histories that only this pass reads hold one texel per block instead.
#if TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
static const uint kResultPixelCount = 4u;
#else
static const uint kResultPixelCount = 1u;
#endif

// Returns the i-th pixel that the results evaluated at pixelPos are stored at. It can lie past the screen's edge.
uint2 calculateResultPixel(uint2 pixelPos, uint i)
{
#if TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  return calculateBlockPixel(pixelPos & ~1u, i);
#else
  return pixelPos;
#endif
}

// Stores a result evaluated at pixelPos at every pixel on screen that it goes to.
void storeResult<T : ITexelElement>(RWTexture2D<T> texture, uint2 pixelPos, T value)
{
  [unroll]
  for (uint i = 0u; i < kResultPixelCount; ++i)
  {
    const uint2 pixel = calculateResultPixel(pixelPos, i);
    if (all(pixel < cb.camera.resolution))
    {
      texture[pixel] = value;
    }
  }
}

// Only pixels that took both PSR lobes have a current transmittance texel.
float loadPsrRefractorTransmittance(int2 pixel)
{
  if (!geometryFlagsReadFromGBuffer(pixel, SharedFlags).hasSecondarySurface())
  {
    return 0.0f;
  }

  return PsrTransmittance[pixel];
}

float calculatePsrRefractorFactor(int2 pixel, uint2 resolution, float transmittanceRange)
{
  if (transmittanceRange <= 0.0f)
  {
    return float(geometryFlagsReadFromGBuffer(pixel, SharedFlags).hasSecondarySurface());
  }

  const float center = loadPsrRefractorTransmittance(pixel);
  if (center == 0.0f)
  {
    return 0.0f;
  }

  float lowest = center;
  float highest = center;
  static const int2 offsets[4] = { int2(-2, 0), int2(2, 0), int2(0, -2), int2(0, 2) };
  [unroll]
  for (uint i = 0; i < 4; ++i)
  {
    const int2 tap = clamp(pixel + offsets[i], int2(0), int2(resolution) - 1);
    const float neighbor = loadPsrRefractorTransmittance(tap);
    if (neighbor > 0.0f)
    {
      lowest = min(lowest, neighbor);
      highest = max(highest, neighbor);
    }
  }

  return smoothstep(0.0f, transmittanceRange * (1.0f - kMinEncodedPsrTransmittance), highest - lowest);
}

// The half-resolution pass averages the glass factors over the on-screen pixels in its block.
float calculatePsrRefractorImportance(uint2 pixelPos, uint2 resolution, SparseRenderingImportanceArgs importanceArgs)
{
  if (importanceArgs.psrRefractorWeight <= 0.0f)
  {
    return 0.0f;
  }

  float sum = 0.0f;
  uint pixelCount = 0u;
  [unroll]
  for (uint i = 0u; i < kResultPixelCount; ++i)
  {
    const uint2 pixel = calculateResultPixel(pixelPos, i);
    if (all(pixel < resolution))
    {
      sum += calculatePsrRefractorFactor(int2(pixel), resolution, importanceArgs.psrRefractorTransmittanceRange);
      pixelCount++;
    }
  }

  return importanceArgs.psrRefractorWeight * sum / float(max(pixelCount, 1u));
}

// Returns the texel that holds a pixel's result in the histories that only this pass reads.
// The half resolution variant holds one texel per block there. Must match temporalVarianceMapHistoryShift.
int2 calculateHistoryTexel(int2 pixel)
{
#if TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  return pixel >> 1;
#else
  return pixel;
#endif
}

// Stores a result evaluated at pixelPos in a history that only this pass reads. See calculateHistoryTexel.
void storeHistory<T : ITexelElement>(RWTexture2D<T> texture, uint2 pixelPos, T value)
{
  if (all(pixelPos < cb.camera.resolution))
  {
    texture[calculateHistoryTexel(int2(pixelPos))] = value;
  }
}

// Returns last frame's linear view Z of the surface that the history texel holding a pixel tracks.
// The half resolution variant stores its representative's, which is not always the block's first pixel. See findBlockRepresentative.
float loadHistoryLinearViewZ(int2 pixel)
{
#if TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  return PreviousHistoryLinearViewZ[calculateHistoryTexel(pixel)];
#else
  return PreviousGuideLinearViewZ[pixel];
#endif
}

// Returns the first pixel of the group that a pixel belongs to.
int2 calculateGroupOrigin(uint2 pixelPos)
{
  return int2(pixelPos / uint2(kGroupWidth, kGroupHeight) * uint2(kGroupWidth, kGroupHeight));
}

// Returns the index of a pixel's entry in the tile of the group that pixelPos belongs to.
uint calculateTileIndex(uint2 pixelPos, int2 pixel, int tileBorder, int tileWidth)
{
  const int2 tilePixel = pixel - calculateGroupOrigin(pixelPos) + tileBorder;
  return uint(tilePixel.y * tileWidth + tilePixel.x);
}

uint calculateNearTileIndex(uint2 pixelPos, int2 pixel)
{
  return calculateTileIndex(pixelPos, pixel, kNearTileBorder, kNearTileWidth);
}

uint calculateNoiselessTileIndex(uint2 pixelPos, int2 pixel)
{
  return calculateTileIndex(pixelPos, pixel, kNoiselessTileBorder, kNoiselessTileWidth);
}

uint calculateSamplingRateTileIndex(uint2 pixelPos, int2 pixel)
{
  return calculateTileIndex(pixelPos, pixel, kSamplingRateTileBorder, kSamplingRateTileWidth);
}

bool usesSamplingRateTile(SparseRenderingArgs args)
{
  return args.importanceArgs.skipRateChanges && args.importanceArgs.rateChangeReach <= uint(kSamplingRateTileBorder);
}

// Returns the post-RR color at an internal resolution pixel's center.
// The accumulated map stays at internal resolution for next frame's 1:1 Importance lookup,
// while InputColor is at the post-RR output resolution, so the normalized pixel centers correspond.
float3 loadPostRrColor(uint2 pixelPos, uint2 resolution)
{
  const float2 colorTxcoords = (float2(pixelPos) + float2(0.5f, 0.5f)) / float2(resolution);
  return InputColor.SampleLevel(BilinearSampler, colorTxcoords, 0).rgb;
}

// Returns the pixel that a tile entry holds, clamped to the screen.
uint2 calculateTileEntryPixel(int2 groupOrigin, uint tileIndex, int tileBorder, int tileWidth, int2 maxPixel)
{
  const int2 tilePixel = int2(tileIndex % uint(tileWidth), tileIndex / uint(tileWidth));
  return uint2(clamp(groupOrigin - tileBorder + tilePixel, int2(0, 0), maxPixel));
}

static const uint kNearTileEntryCount = uint(kNearTileWidth * kNearTileHeight);
static const uint kNoiselessTileEntryCount = uint(kNoiselessTileWidth * kNoiselessTileHeight);
static const uint kSamplingRateTileEntryCount = uint(kSamplingRateTileWidth * kSamplingRateTileHeight);

// Loads the tiles. Every thread of the group must call it, including those past the screen's edge.
// The loops run a fixed number of times, so that all of a thread's loads can be in flight before it stores any entry.
void loadTiles(uint2 groupId, uint groupIndex, uint2 resolution, SparseRenderingArgs args)
{
  const int2 groupOrigin = int2(groupId * uint2(kGroupWidth, kGroupHeight));
  const int2 maxPixel = int2(resolution) - 1;

  [unroll]
  for (uint i = 0u; i < (kNearTileEntryCount + kGroupThreadCount - 1u) / kGroupThreadCount; ++i)
  {
    const uint tileIndex = groupIndex + i * kGroupThreadCount;
    if (tileIndex < kNearTileEntryCount)
    {
      const uint2 pixel = calculateTileEntryPixel(groupOrigin, tileIndex, kNearTileBorder, kNearTileWidth, maxPixel);
      const float3 albedo = Albedo[pixel].rgb;
      const float3 postRrColor = loadPostRrColor(pixel, resolution);
      s_postRrLuminance[tileIndex] = linearRgbToLuminance(postRrColor);
      s_postRrBt709Luminance[tileIndex] = calcBt709Luminance(postRrColor);
      s_albedoLuminance[tileIndex] = calcBt709Luminance(albedo);
      s_hasAlbedo[tileIndex] = any(albedo != float3(0.0f));
      s_guideLinearViewZ[tileIndex] = GuideLinearViewZ[pixel];
    }
  }

  if (args.importanceArgs.useNoiselessShare)
  {
    [unroll]
    for (uint i = 0u; i < (kNoiselessTileEntryCount + kGroupThreadCount - 1u) / kGroupThreadCount; ++i)
    {
      const uint tileIndex = groupIndex + i * kGroupThreadCount;
      if (tileIndex < kNoiselessTileEntryCount)
      {
        const uint2 pixel = calculateTileEntryPixel(groupOrigin, tileIndex, kNoiselessTileBorder, kNoiselessTileWidth, maxPixel);
        s_noiselessLuminance[tileIndex] = max(sanitize(NoiselessLuminance[pixel], 0.0f), 0.0f);
      }
    }
  }

  if (usesSamplingRateTile(args))
  {
    [unroll]
    for (uint i = 0u; i < (kSamplingRateTileEntryCount + kGroupThreadCount - 1u) / kGroupThreadCount; ++i)
    {
      const uint tileIndex = groupIndex + i * kGroupThreadCount;
      if (tileIndex < kSamplingRateTileEntryCount)
      {
        const uint2 pixel = calculateTileEntryPixel(groupOrigin, tileIndex, kSamplingRateTileBorder, kSamplingRateTileWidth, maxPixel);
        s_pixelSamplingRate[tileIndex] = PixelSamplingRate[pixel];
      }
    }
  }

  GroupMemoryBarrierWithGroupSync();
}

// Returns the relative luminance Y of linear sRGB, the Y row of Falcor's linearRGBToXYZ (Image Engineering sRGB/XYZ, D65).
float linearRgbToLuminance(float3 linearRgb)
{
  return (2613072.0f / 12288897.0f) * linearRgb.r + (8788810.0f / 12288897.0f) * linearRgb.g + (887015.0f / 12288897.0f) * linearRgb.b;
}

// Returns a tile entry's post-RR luminance as linearRgbToLuminance computes it.
float loadTilePostRrLuminance(uint tileIndex)
{
  return s_postRrLuminance[tileIndex];
}

// Returns a tile entry's post-RR luminance as calcBt709Luminance computes it.
float loadTilePostRrBt709Luminance(uint tileIndex)
{
  return s_postRrBt709Luminance[tileIndex];
}

// CIE Lab L* of a relative luminance, matching Falcor Utils/Color/ColorHelpers.slang XYZToCIELab, L channel only, D65.
float luminanceToCieLabL(float y)
{
  // Yn = 1, so Y/Yn is y.
  const float delta = 6.0f / 29.0f;
  const float deltaCube = delta * delta * delta;
  const float fy = (y > deltaCube)
    ? pow(y, 1.0f / 3.0f)
    : (y / (3.0f * delta * delta)) + (4.0f / 29.0f);
  return 116.0f * fy - 16.0f;
}

// Returns the relative luminance of a CIE Lab L*. Inverts luminanceToCieLabL.
float cieLabLToLuminance(float lightness)
{
  const float delta = 6.0f / 29.0f;
  const float fy = (lightness + 16.0f) / 116.0f;
  return (fy > delta)
    ? fy * fy * fy
    : 3.0f * delta * delta * (fy - 4.0f / 29.0f);
}


// Returns whether a pixel lies within a pixel of a depth step in this frame's guide depth.
// There the jittered sample lands on either side of the step from frame to frame, so the change between frames is coverage.
// A primary miss stores a depth beyond every hit, so a silhouette against the sky counts too.
bool isNearDepthEdge(uint2 pixelPos)
{
  float nearestLinearViewZ = floatMax;
  float farthestLinearViewZ = 0.0f;

  [unroll]
  for (int y = -1; y <= 1; ++y)
  {
    [unroll]
    for (int x = -1; x <= 1; ++x)
    {
      const float linearViewZ = abs(s_guideLinearViewZ[calculateNearTileIndex(pixelPos, int2(pixelPos) + int2(x, y))]);
      nearestLinearViewZ = min(nearestLinearViewZ, linearViewZ);
      farthestLinearViewZ = max(farthestLinearViewZ, linearViewZ);
    }
  }

  return !matchesExpectedPreviousLinearViewZ(farthestLinearViewZ, nearestLinearViewZ);
}

static const int kAliasingRadius = 2;
// Bounds the share of the 5x5 pixels around a pixel whose hit switched surfaces since last frame.
// Most of a region of geometry thinner than a pixel switches every frame and reaches the upper bound.
// A straight silhouette's whole column can flip together, a share of 0.2, so the caller also requires the width test.
static const float kAliasingMinSwitchShare = 0.15f;
static const float kAliasingMaxSwitchShare = 0.35f;

// Returns the aliasing factor of a pixel, from 0 to 1, from the share of the 5x5 pixels around it whose guide hit a surface
// that last frame's guide did not hold at the same place.
// The jitter lands the hits of geometry thinner than a pixel on the foreground and the background in turn, and Ray Reconstruction's output flickers there.
// All taps move with the pixel's own motion, and their depths are expected to change in the same ratio as the pixel's,
// which holds within the tolerance for the depth gaps between a fence and what lies behind it.
// hasSwitch is set when any of the 5x5 pixels switched. A region that aliases almost never has a frame without one,
// while its share swings around the lower bound from frame to frame.
// nearestLinearViewZ and farthestLinearViewZ bound the depths of the hits among the 5x5 pixels.
// nearestLinearViewZ exceeds farthestLinearViewZ when all of them are misses.
float calculateAliasingFactor(
  uint2 pixelPos, uint2 resolution, float2 previousPosition, float previousDepthRatio, out bool hasSwitch,
  out float nearestLinearViewZ, out float farthestLinearViewZ)
{
  const int kAliasingWidth = 2 * kAliasingRadius + 1;
  const int2 maxPixel = int2(resolution) - 1;
  const int2 previousPixel = int2(floor(previousPosition));
  uint switchCount = 0u;
  nearestLinearViewZ = floatMax;
  farthestLinearViewZ = 0.0f;

  [unroll]
  for (int y = -kAliasingRadius; y <= kAliasingRadius; ++y)
  {
    [unroll]
    for (int x = -kAliasingRadius; x <= kAliasingRadius; ++x)
    {
      const float guideLinearViewZ = GuideLinearViewZ[clamp(int2(pixelPos) + int2(x, y), int2(0, 0), maxPixel)];
      const float linearViewZ = abs(guideLinearViewZ);
      const float previousLinearViewZ = abs(PreviousGuideLinearViewZ[clamp(previousPixel + int2(x, y), int2(0, 0), maxPixel)]);
      if (!matchesExpectedPreviousLinearViewZ(previousLinearViewZ, linearViewZ * previousDepthRatio))
      {
        switchCount++;
      }

      if (guideLinearViewZ != cb.primaryDirectNrd.missLinearViewZ)
      {
        nearestLinearViewZ = min(nearestLinearViewZ, linearViewZ);
        farthestLinearViewZ = max(farthestLinearViewZ, linearViewZ);
      }
    }
  }

  hasSwitch = switchCount > 0u;
  const float switchShare = float(switchCount) / float(kAliasingWidth * kAliasingWidth);
  return saturate((switchShare - kAliasingMinSwitchShare) / (kAliasingMaxSwitchShare - kAliasingMinSwitchShare));
}

// Bounds the distance, in pixels, within which a thin feature's depth steps lie on both sides of a pixel.
static const int kThinGeometryReach = 2;
// Bounds the same distance for a feature about a pixel across. Such a feature has no pixel that hits it on every jitter offset.
static const int kSubpixelGeometryReach = 1;

// Returns whether a pixel has a depth step within reach pixels on both sides along a direction in a guide depth image.
// The reach is at most kThinGeometryReach.
// Returns false for a primary miss.
bool isThinAcross(Texture2D<float> guideLinearViewZ, int2 pixel, int2 direction, int reach, uint2 resolution)
{
  const float centerLinearViewZ = guideLinearViewZ[pixel];
  if (centerLinearViewZ == cb.primaryDirectNrd.missLinearViewZ)
  {
    return false;
  }

  const int2 maxPixel = int2(resolution) - 1;
  const float centerDepth = abs(centerLinearViewZ);
  bool hasStepBefore = false;
  bool hasStepAfter = false;

  [unroll]
  for (int distance = 1; distance <= kThinGeometryReach; ++distance)
  {
    if (distance <= reach)
    {
      const int2 beforePixel = clamp(pixel - distance * direction, int2(0, 0), maxPixel);
      const int2 afterPixel = clamp(pixel + distance * direction, int2(0, 0), maxPixel);
      hasStepBefore = hasStepBefore || !matchesSmoothingDepth(abs(guideLinearViewZ[beforePixel]), centerDepth);
      hasStepAfter = hasStepAfter || !matchesSmoothingDepth(abs(guideLinearViewZ[afterPixel]), centerDepth);
    }
  }

  return hasStepBefore && hasStepAfter;
}

// Returns whether a feature that is thin across a direction continues for kThinGeometryReach pixels on both sides of a pixel.
// The rows or columns that far along the feature must each hold a pixel that is thin across the direction within reach too.
// Those pixels may lie up to kThinGeometryReach pixels to either side, so a feature as slanted as a diagonal still continues.
// The corner of an opening between wide bars, which narrows to a point, fails toward its tip.
bool continuesThinRun(Texture2D<float> guideLinearViewZ, int2 pixel, int2 direction, int reach, uint2 resolution)
{
  const int2 maxPixel = int2(resolution) - 1;
  const int2 along = direction.yx;
  bool continuesBefore = false;
  bool continuesAfter = false;

  for (int offset = -kThinGeometryReach; offset <= kThinGeometryReach; ++offset)
  {
    const int2 beforePixel = clamp(pixel - kThinGeometryReach * along + offset * direction, int2(0, 0), maxPixel);
    const int2 afterPixel = clamp(pixel + kThinGeometryReach * along + offset * direction, int2(0, 0), maxPixel);
    continuesBefore = continuesBefore || isThinAcross(guideLinearViewZ, beforePixel, direction, reach, resolution);
    continuesAfter = continuesAfter || isThinAcross(guideLinearViewZ, afterPixel, direction, reach, resolution);
    if (continuesBefore && continuesAfter)
    {
      return true;
    }
  }

  return false;
}

// Returns whether a pixel lies on geometry up to 2 * reach - 1 pixels across in a guide depth image, such as a fence bar or a gap between bars.
// Such a pixel has a depth step within reach pixels on both sides along a row or a column, while a plain silhouette has one on one side only.
// Each step of a slanted silhouette's staircase would pass a diagonal test, while a diagonal bar passes the row and column tests too.
// With requiresRun, the feature must also continue along its length. See continuesThinRun.
// Returns false for a primary miss, whose samples cannot gain from the boost.
bool isThinGeometry(Texture2D<float> guideLinearViewZ, int2 pixel, uint2 resolution, int reach, bool requiresRun)
{
  const int2 directions[2] = { int2(1, 0), int2(0, 1) };

  [unroll]
  for (uint i = 0; i < 2; ++i)
  {
    if (isThinAcross(guideLinearViewZ, pixel, directions[i], reach, resolution) &&
        (!requiresRun || continuesThinRun(guideLinearViewZ, pixel, directions[i], reach, resolution)))
    {
      return true;
    }
  }

  return false;
}

// Bounds the step in the noiseless luminance between two adjacent pixels, as a share of the post-RR luminance,
// above which the pixels within two of it count as being on the edge of an emitter or another noiseless region.
static const float kNoiselessEdgeShare = 0.1f;
// Bounds the step as a share of the brighter of the two pixels' noiseless luminance, below which it is not an edge.
// An emitter's border steps from almost nothing to the emitter, while the blocks of volumetrics step by a few percent of the fog.
static const float kNoiselessEdgeMinContrast = 0.5f;

// Returns the step between two adjacent pixels' noiseless luminance, or 0 when it is too small a share of the brighter one to be an edge.
float calculateNoiselessEdgeStep(float noiselessLuminance, float neighborNoiselessLuminance)
{
  const float step = abs(noiselessLuminance - neighborNoiselessLuminance);
  if (step < kNoiselessEdgeMinContrast * max(noiselessLuminance, neighborNoiselessLuminance))
  {
    return 0.0f;
  }

  return step;
}

// Returns the steepest step in the noiseless luminance between adjacent pixels within two pixels of any pixel of a 2x2 block.
// A pixel lies on the edge of an emitter or another noiseless region when the step is a large share of its post-RR luminance.
// The stripping reads that image at the pixel center from the jittered samples, so across the step the value it reads
// jumps from frame to frame while the post-RR image stays put. The change there is coverage, as at a depth step.
// The band is wider than at a depth step, because Ray Reconstruction spreads an emitter's edge over about two pixels.
// Only steps between adjacent pixels count, so a smooth glow, whose range across the area can still be large, measures its own variance.
// They must also be a large share of the brighter side, so the blocks of volumetrics in a dark region do not read as edges.
// The area's 6 rows and 6 columns of 5 steps each are split over the quad's lanes, 3 lines per lane.
float calculateBlockSteepestNoiselessStep(uint quadLane, uint2 blockOrigin)
{
  float steepestStep = 0.0f;

  [unroll]
  for (uint share = 0u; share < calculateBlockShareCount(); ++share)
  {
    const uint lane = calculateShareLane(quadLane, share);

    [unroll]
    for (uint i = 0u; i < 3u; ++i)
    {
      // Lines 0 to 5 are rows and 6 to 11 are columns. Lanes 0 and 1 take two rows and a column, and lanes 2 and 3 a row and two columns.
      const int line = int(lane) + (i == 0u ? 0 : (lane < 2u ? 2 : 4) + 2 * int(i));
      const int2 lineStart = line < 6 ? int2(-2, line - 2) : int2(line - 8, -2);
      const int2 lineStep = line < 6 ? int2(1, 0) : int2(0, 1);
      float previous = s_noiselessLuminance[calculateNoiselessTileIndex(blockOrigin, int2(blockOrigin) + lineStart)];

      [unroll]
      for (int j = 1; j <= 5; ++j)
      {
        const float current = s_noiselessLuminance[calculateNoiselessTileIndex(blockOrigin, int2(blockOrigin) + lineStart + j * lineStep)];
        steepestStep = max(steepestStep, calculateNoiselessEdgeStep(previous, current));
        previous = current;
      }
    }
  }

  return blockMax(steepestStep);
}

// Returns the steepest step in the noiseless luminance between adjacent pixels within two pixels of a pixel.
// See calculateBlockSteepestNoiselessStep.
float calculatePixelSteepestNoiselessStep(uint2 pixelPos)
{
  float noiselessLuminances[25];

  [unroll]
  for (int y = -2; y <= 2; ++y)
  {
    [unroll]
    for (int x = -2; x <= 2; ++x)
    {
      noiselessLuminances[(y + 2) * 5 + (x + 2)] = s_noiselessLuminance[calculateNoiselessTileIndex(pixelPos, int2(pixelPos) + int2(x, y))];
    }
  }

  float steepestStep = 0.0f;

  [unroll]
  for (int y = 0; y < 5; ++y)
  {
    [unroll]
    for (int x = 0; x < 5; ++x)
    {
      const float noiselessLuminance = noiselessLuminances[y * 5 + x];
      if (x < 4)
      {
        steepestStep = max(steepestStep, calculateNoiselessEdgeStep(noiselessLuminance, noiselessLuminances[y * 5 + x + 1]));
      }
      if (y < 4)
      {
        steepestStep = max(steepestStep, calculateNoiselessEdgeStep(noiselessLuminance, noiselessLuminances[(y + 1) * 5 + x]));
      }
    }
  }

  return steepestStep;
}

// Returns the highest noiseless luminance over a 5x5 grid of pixels spaced three apart around a block's first pixel.
// The grid's 25 taps are split over the quad's lanes.
float loadBlockNearbyNoiselessLuminance(uint quadLane, uint2 blockOrigin)
{
  float highestNoiselessLuminance = 0.0f;

  [unroll]
  for (uint share = 0u; share < calculateBlockShareCount(); ++share)
  {
    [unroll]
    for (uint i = 0u; i < 7u; ++i)
    {
      const uint tap = calculateShareLane(quadLane, share) + 4u * i;
      if (tap < 25u)
      {
        const int2 offset = 3 * (int2(tap % 5u, tap / 5u) - 2);
        highestNoiselessLuminance =
          max(highestNoiselessLuminance, s_noiselessLuminance[calculateNoiselessTileIndex(blockOrigin, int2(blockOrigin) + offset)]);
      }
    }
  }

  return blockMax(highestNoiselessLuminance);
}

// Returns where this frame's samples sit relative to the pixel centers, in pixels.
// A pixel's traced ray passes through its jittered position, which the unjittered projection of the ray's direction recovers.
float2 calculateJitterInPixels()
{
  const ivec2 centerPixel = ivec2(cb.camera.resolution / 2u);
  const vec3 jitteredViewDirection = cameraPixelCoordinateToDirection(cb.camera, centerPixel, true).viewDirection;
  const vec4 clip = mul(cb.camera.viewToProjection, vec4(jitteredViewDirection, 1.0f));
  const vec2 screenUV = cameraNDCToScreenUV(cb.camera, clip.xy / clip.w);
  return screenUV * vec2(cb.camera.resolution) - (vec2(centerPixel) + 0.5f);
}

// Returns the texel of a jittered per-pixel input whose sample lies closest to the pixel center.
// A bilinear read would blend in the neighbors' surfaces, so a thin fence bar in front of an emitter would read as mostly emission.
int2 calculateDejitteredTexel(uint2 pixelPos, uint2 resolution)
{
  const int2 texel = int2(floor(float2(pixelPos) + 0.5f - calculateJitterInPixels()));
  return clamp(texel, int2(0, 0), int2(resolution) - 1);
}

// Returns the specular guide's length without the roughness factor that the compacted GBuffer scales the guide by.
// Mirrors guideRoughnessFactor in gbuffer_guides_output.slangh.
float calculateSpecularGuideLength(float3 specularGuide, float perceptualRoughness, SparseRenderingArgs args)
{
  const float guideLength = length(specularGuide);
  if (!args.guideCombineSpecularAlbedo)
  {
    return guideLength;
  }

  const float roughnessFactor = args.guideRoughnessDemodulationMultiplier *
    pow(1.0f / (perceptualRoughness + 0.1f), args.guideRoughnessDemodulationOffset);
  if (!(roughnessFactor > 0.0f))
  {
    return 0.0f;
  }

  return guideLength / roughnessFactor;
}

// The half resolution variant holds its histories at one texel per 2x2 block, so its bilinear history taps lie a block apart,
// and so do the neighbors that lend their history when no tap matches.
// Taps a pixel apart would mostly read a single block, so the history would step between blocks instead of blending them.
#if TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
static const int kHistoryTapSpacing = 2;
#else
static const int kHistoryTapSpacing = 1;
#endif

// Returns the first of the four bilinear history taps around a pixel space position, and the position's fraction between the taps.
// The taps lie kHistoryTapSpacing pixels apart, which is one history texel.
// In the half resolution variant they lie at the first pixels of blocks, and loadHistoryLinearViewZ returns the depth of each block's representative.
int2 calculateHistoryFootprint(float2 position, out float2 fraction)
{
  const float2 tapPosition = (position - 0.5f) / float(kHistoryTapSpacing);
  const float2 baseTap = floor(tapPosition);
  fraction = tapPosition - baseTap;
  return int2(baseTap) * kHistoryTapSpacing;
}

// Returns the history bilinearly filtered at a pixel space position, with the footprint clamped to the edge.
// The packed texels cannot be filtered by the sampler, so the four taps are blended here.
// Taps whose last frame depth does not match the expected one are left out, so a moving silhouette does not blend
// the foreground's history into the background's or the other way round.
// When no tap with weight matches, the history belongs to another surface, such as a thin object that has just moved on
// or a sliver next to a silhouette, which the disocclusion test leaves out because it needs a wider reveal.
// Unless a neighbor held this surface, blending would carry that surface's statistics over,
// so restartStatistics is set, and the age of the oldest tap is kept. The caller restarts the age too under restartAgeWithStatistics.
// A primary miss has no depth to test, so all four are blended.
// Otherwise the active sample flag and the rate change hold come from the blended tap with the most weight,
// so under motion neither spreads a pixel per frame in the direction the footprint leans.
// Once every blended tap is past the age boost, the history length is blended like the statistics and rounded at random,
// so the settle fade moves with the surface instead of in whole pixels.
// While any blended tap is within the boost, the length comes from the tap with the most weight,
// so an older tap never ends a revealed surface's boost early through a small bilinear weight.
// usedAllTaps is set when no tap matched, whether or not the statistics restart.
// averageRange holds the lowest and highest average among the blended taps.
// Bit i of matchMask is set when the i-th of the four taps matched, which accumulateDirectIlluminance reuses.
// matchedPosition is where those taps lie, which is position unless a neighbor lends its history.
TemporalVarianceMapTexel loadBilinearHistory(
  float2 position, uint2 resolution, bool testDepth, float expectedPreviousLinearViewZ,
  out bool restartStatistics, out bool usedAllTaps, out float2 averageRange, out uint matchMask, out float2 matchedPosition)
{
  matchedPosition = position;
  float2 fraction;
  const int2 baseTexel = calculateHistoryFootprint(position, fraction);
  const int2 maxTexel = int2(resolution) - 1;

  const int2 offsets[4] = { int2(0, 0), int2(1, 0), int2(0, 1), int2(1, 1) };
  const float weights[4] = {
    (1.0f - fraction.x) * (1.0f - fraction.y),
    fraction.x * (1.0f - fraction.y),
    (1.0f - fraction.x) * fraction.y,
    fraction.x * fraction.y };

  TemporalVarianceMapTexel texels[4];
  bool matches[4];
  float matchedWeight = 0.0f;
  uint oldestHistoryLength = 0u;
  matchMask = 0u;

  [unroll]
  for (uint i = 0; i < 4; ++i)
  {
    const int2 texelCoordinate = clamp(baseTexel + offsets[i] * kHistoryTapSpacing, int2(0, 0), maxTexel);
    texels[i] = unpackTemporalVarianceMapTexel(VarianceAndAverageHistory[calculateHistoryTexel(texelCoordinate)]);
    oldestHistoryLength = max(oldestHistoryLength, texels[i].historyLength);

    matches[i] = true;
    if (testDepth)
    {
      matches[i] = matchesExpectedPreviousLinearViewZ(loadHistoryLinearViewZ(texelCoordinate), expectedPreviousLinearViewZ);
    }

    if (matches[i])
    {
      matchedWeight += weights[i];
      matchMask |= 1u << i;
    }
  }

  // At the side of a thin occluder, the jittered guide alternates between the occluder and the surface behind it, so the pixel's own texel
  // often held the other surface last frame. A neighbor that held this surface then lends its history,
  // so the statistics do not restart, and the age boost does not hold, every time the guide switches.
  // The closer neighbors are tried first. The pixel keeps the age of its oldest tap when that is older,
  // so a neighbor revealed moments ago does not pass its age boost on, and from there across the next pixels.
  if (!(matchedWeight > 0.0f) && testDepth)
  {
    const int2 centerTexel = clamp(int2(floor(position)), int2(0, 0), maxTexel);
    const int2 neighborOffsets[8] = {
      int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1), int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1) };

    [unroll]
    for (uint i = 0; i < 8; ++i)
    {
      const int2 neighborCoordinate = clamp(centerTexel + neighborOffsets[i] * kHistoryTapSpacing, int2(0, 0), maxTexel);
      if (matchesExpectedPreviousLinearViewZ(loadHistoryLinearViewZ(neighborCoordinate), expectedPreviousLinearViewZ))
      {
        restartStatistics = false;
        usedAllTaps = false;
        TemporalVarianceMapTexel neighborHistory = unpackTemporalVarianceMapTexel(VarianceAndAverageHistory[calculateHistoryTexel(neighborCoordinate)]);
        neighborHistory.historyLength = max(neighborHistory.historyLength, oldestHistoryLength);
        averageRange = float2(neighborHistory.average, neighborHistory.average);

        // The direct light history is then read at the lender alone, so it follows the same surface rather than restarting.
        // Snapped to the tap grid, the lender becomes the first tap with all of the weight.
        matchedPosition = float2(neighborCoordinate & ~(kHistoryTapSpacing - 1)) + 0.5f;
        matchMask = 1u;
        return neighborHistory;
      }
    }
  }

  const bool useAllTaps = !(matchedWeight > 0.0f);
  usedAllTaps = useAllTaps;
  const float rcpWeightSum = useAllTaps ? 1.0f : 1.0f / matchedWeight;
  restartStatistics = useAllTaps && testDepth;

  TemporalVarianceMapTexel history;
  history.average = 0.0f;
  history.variance = 0.0f;
  history.historyLength = kTemporalVarianceMapMaxHistoryLength;
  history.noiselessShare = 0.0f;
  history.hasActiveSample = true;
  history.rateChangeHoldFrames = 0u;
  history.snapshotSamplingRate = 0.0f;
  float heaviestWeight = 0.0f;
  float blendedHistoryLength = 0.0f;
  bool isWithinAgeBoost = false;
  averageRange = float2(1.0e30f, -1.0e30f);
  const uint ageBoostFrames = uint(round(1.0f / cb.sparseRenderingArgs.importanceArgs.reprojection.rcpDisocclusionAgeFrames));

  [unroll]
  for (uint i = 0; i < 4; ++i)
  {
    float weight = 0.0f;
    if (useAllTaps || matches[i])
    {
      weight = weights[i] * rcpWeightSum;
    }

    history.average += weight * texels[i].average;
    history.variance += weight * texels[i].variance;
    history.noiselessShare += weight * texels[i].noiselessShare;
    history.snapshotSamplingRate += weight * texels[i].snapshotSamplingRate;
    blendedHistoryLength += weight * float(texels[i].historyLength);

    if (weight > 0.0f)
    {
      averageRange = float2(min(averageRange.x, texels[i].average), max(averageRange.y, texels[i].average));
    }

    if (weight > 0.0f && calculateTemporalVarianceMapHistoryFrames(texels[i].historyLength) <= ageBoostFrames + 1u)
    {
      isWithinAgeBoost = true;
    }

    if (weight > heaviestWeight)
    {
      heaviestWeight = weight;
      history.historyLength = texels[i].historyLength;
      history.hasActiveSample = texels[i].hasActiveSample;
      history.rateChangeHoldFrames = texels[i].rateChangeHoldFrames;
    }
  }

  if (!isWithinAgeBoost)
  {
    const float random = float(uintHash(uint3(uint2(position), cb.frameIdx)) & 0xFFFFu) / 65536.0f;
    history.historyLength = min(uint(floor(blendedHistoryLength + random)), kTemporalVarianceMapMaxHistoryLength);
  }

  if (restartStatistics)
  {
    history.historyLength = oldestHistoryLength;
  }

  return history;
}

// Holds what the temporal variance map's debug views show for a pixel.
struct TemporalVarianceMapDebugValues
{
  // Holds the temporal variance, history age and temporal residual terms, before the visible share scales them.
  float3 signalTerms;
  float varianceScale;
  float visibleSurfaceShare;
  // Holds this frame's noiseless share and spill share, before the smoothing, and the weight of the variance cap near noiseless content.
  float3 noiselessTerms;
  float layerTransmittance;
  float surfaceLightness;
  float3 historyStatusColor;
  // Holds the change in L* from the stored value, before any rule decides whether it enters the variance.
  float frameDifference;
  float3 varianceUpdateColor;
  float settleFactor;
  // Holds the accumulated direct illuminance's L* and active samples. See accumulateDirectIlluminance.
  float2 directIlluminance;
  // Holds the aliasing term, the held signal where it raised the signal, and the share of the hold frames left. See applyThinGeometryTerms.
  float3 thinGeometryTerms;
  // Holds the color of the term that adds the most importance, scaled by the total. See calculateImportanceSourcesColor.
  float3 importanceSourcesColor;
};

// Holds the colors of the importance sources view, in the order calculateImportanceSourcesColor takes the terms.
static const uint kImportanceSourceCount = 10u;
static const float3 kImportanceSourceColors[kImportanceSourceCount] = {
  float3(1.0f, 0.1f, 0.1f),  // Temporal variance: red.
  float3(0.2f, 0.4f, 1.0f),  // Temporal residual: blue.
  float3(0.1f, 1.0f, 0.1f),  // Age boost: green.
  float3(0.0f, 1.0f, 1.0f),  // Reveal estimate: cyan.
  float3(1.0f, 1.0f, 0.0f),  // Shadow edge: yellow.
  float3(1.0f, 0.0f, 1.0f),  // Aliasing: magenta.
  float3(1.0f, 0.5f, 0.0f),  // Thin geometry hold: orange.
  float3(0.55f, 0.25f, 1.0f), // PSR refractor: purple.
  float3(1.0f, 1.0f, 1.0f),  // Disocclusion: white.
  float3(1.0f, 0.6f, 0.75f)  // Unstable thin feature boost: pink.
};
static const uint kImportanceSourceDisocclusion = 8u;
static const uint kImportanceSourceUnstableThinBoost = 9u;

// Adds the terms that the importance pass adds on top of the signal.
// The disocclusion weight follows this frame's reveals, which the importance pass found at the start of this frame.
// The unstable thin feature boost follows this frame's flags, which the importance pass reads next frame.
// The boost counts the importance it adds over the other terms, since it only raises a pixel to the boost weight.
void addImportancePassSources(uint2 pixelPos, SparseRenderingArgs args, inout float terms[kImportanceSourceCount])
{
  const float disocclusionWeight = args.importanceArgs.reprojection.disocclusionWeight;
  if (disocclusionWeight > 0.0f && Disocclusion[pixelPos] > 0.5f)
  {
    terms[kImportanceSourceDisocclusion] = disocclusionWeight;
  }

  const float boostWeight = args.importanceUnstableThinBoostWeight;
  if (boostWeight > 0.0f && (UnstableThinFeatures[pixelPos] & UNSTABLE_THIN_FEATURE_HOLD_MASK) != 0u)
  {
    float otherTotal = 0.0f;

    [unroll]
    for (uint i = 0u; i < kImportanceSourceCount; ++i)
    {
      otherTotal += max(terms[i], 0.0f);
    }

    terms[kImportanceSourceUnstableThinBoost] = max(boostWeight - otherTotal, 0.0f);
  }
}
// Holds the total importance that shows at full brightness in the importance sources view.
static const float kImportanceSourcesFullBrightness = 0.25f;

// Returns the color of the largest of a pixel's importance terms, at a brightness that follows their total.
float3 calculateImportanceSourcesColor(float terms[kImportanceSourceCount])
{
  float total = 0.0f;
  float largest = 0.0f;
  uint largestIndex = 0u;

  [unroll]
  for (uint i = 0u; i < kImportanceSourceCount; ++i)
  {
    const float term = max(terms[i], 0.0f);
    total += term;
    if (term > largest)
    {
      largest = term;
      largestIndex = i;
    }
  }

  if (!(largest > 0.0f))
  {
    return float3(0.0f);
  }

  return kImportanceSourceColors[largestIndex] * saturate(total / kImportanceSourcesFullBrightness);
}

// The history status colors.
static const float3 kHistoryStatusMatchedColor = float3(0.0f, 1.0f, 0.0f);
static const float3 kHistoryStatusAllTapsColor = float3(1.0f, 1.0f, 0.0f);
static const float3 kHistoryStatusRestartedStatisticsColor = float3(1.0f, 0.0f, 0.0f);
static const float3 kHistoryStatusResetColor = float3(0.0f, 0.0f, 1.0f);

// The variance update colors, one per rule that decided this frame's update.
static const float3 kVarianceUpdateCountedColor = float3(1.0f, 0.0f, 0.0f);
static const float3 kVarianceUpdateInactiveColor = float3(0.25f, 0.25f, 0.25f);
static const float3 kVarianceUpdateFirstActiveColor = float3(1.0f, 1.0f, 0.0f);
static const float3 kVarianceUpdateCoverageEdgeColor = float3(0.0f, 0.0f, 1.0f);
static const float3 kVarianceUpdateConvergingColor = float3(0.0f, 1.0f, 0.0f);
static const float3 kVarianceUpdateRestartedColor = float3(1.0f, 0.0f, 1.0f);
static const float3 kVarianceUpdateSnapshotColor = float3(1.0f, 0.5f, 0.0f);
static const float3 kVarianceUpdateCoveredColor = float3(0.0f, 1.0f, 1.0f);
static const float3 kVarianceUpdateSurpriseColor = float3(1.0f, 0.4f, 0.7f);
static const float3 kVarianceUpdateBackoffColor = float3(0.6f, 0.3f, 1.0f);
static const float3 kVarianceUpdateRateChangeColor = float3(0.0f, 0.5f, 0.5f);
static const float3 kVarianceUpdateResetColor = float3(1.0f, 1.0f, 1.0f);
static const float3 kVarianceUpdatePropagatedColor = float3(0.6f, 0.3f, 0.1f);

void storeTemporalVarianceMapDebugView(uint2 pixelPos, TemporalVarianceMapDebugValues values)
{
  switch (cb.debugView)
  {
  case DEBUG_VIEW_SPARSE_RENDERING_PSR_REFRACTOR_FACTOR:
    {
      const SparseRenderingImportanceArgs importance = cb.sparseRenderingArgs.importanceArgs;
      const float factor = importance.psrRefractorWeight > 0.0f
        ? calculatePsrRefractorFactor(int2(pixelPos), cb.camera.resolution, importance.psrRefractorTransmittanceRange)
        : 0.0f;
      storeInDebugView(pixelPos, factor);
    }
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_SIGNAL_TERMS:
    storeInDebugView(pixelPos, values.signalTerms);
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_IMPORTANCE_SOURCES:
    storeInDebugView(pixelPos, values.importanceSourcesColor);
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_SPECULAR_VARIANCE_SCALE:
    storeInDebugView(pixelPos, values.varianceScale);
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_VISIBLE_SURFACE_SHARE:
    storeInDebugView(pixelPos, values.visibleSurfaceShare);
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_NOISELESS_SHARE:
    storeInDebugView(pixelPos, values.noiselessTerms);
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_LAYER_TRANSMITTANCE:
    storeInDebugView(pixelPos, values.layerTransmittance);
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_SURFACE_LIGHTNESS:
    storeInDebugView(pixelPos, values.surfaceLightness);
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_HISTORY_STATUS:
    storeInDebugView(pixelPos, values.historyStatusColor);
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_FRAME_DIFFERENCE:
    // Scaled by 1/10 like the temporal variance view, so 10 L* is white.
    storeInDebugView(pixelPos, values.frameDifference * 0.1f);
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_VARIANCE_UPDATE:
    storeInDebugView(pixelPos, values.varianceUpdateColor);
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_SETTLE_FACTOR:
    storeInDebugView(pixelPos, values.settleFactor);
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_DIRECT_ILLUMINANCE:
    {
      // An accumulation that is not yet fully trusted shows red.
      const float trust = saturate(values.directIlluminance.y / kTrustedDirectIlluminanceSamples);
      storeInDebugView(pixelPos, values.directIlluminance.x * 0.01f * float3(1.0f, trust, trust));
    }
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_THIN_GEOMETRY_TERMS:
    storeInDebugView(pixelPos, values.thinGeometryTerms);
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_SHARED_FLAGS:
    {
      // Each result pixel reads its own flags, so the view stays at full resolution under the half resolution variant.
      const GeometryFlags geometryFlags = geometryFlagsReadFromGBuffer(int2(pixelPos), SharedFlags);
      storeInDebugView(pixelPos, float3(
        geometryFlags.primarySelectedIntegrationSurface ? 1.0f : 0.0f,
        geometryFlags.performPSRR ? 1.0f : 0.0f,
        geometryFlags.performPSTR ? 1.0f : 0.0f));
    }
    break;
  }
}

// Stores the debug view values evaluated at pixelPos at every pixel on screen that its results go to.
void storeDebugViewResult(uint2 pixelPos, TemporalVarianceMapDebugValues values)
{
  [unroll]
  for (uint i = 0u; i < kResultPixelCount; ++i)
  {
    const uint2 pixel = calculateResultPixel(pixelPos, i);
    if (all(pixel < cb.camera.resolution))
    {
      storeTemporalVarianceMapDebugView(pixel, values);
    }
  }
}

// Bounds the active samples a pixel's accumulated direct illuminance counts.
// Beyond it each new sample keeps that share of the weight, so the accumulation still follows lighting changes.
static const float kMaxDirectIlluminanceSamples = 32.0f;
// Bounds the active samples after which the accumulated direct illuminance is fully trusted. Fewer leave its noise too high.
static const float kTrustedDirectIlluminanceSamples = 16.0f;
// These bound the difference between a pixel's accumulated L* and its neighbors' mean, as a share of the larger,
// over which the shadow edge term ramps up to its weight once the taps hold kTrustedDirectIlluminanceSamples.
// The direct illuminance is HDR, so an absolute L* difference would grow with the brightness of the light.
// The lower bound leaves out the noise that the accumulated one-light samples still carry.
static const float kShadowEdgeMinShare = 0.25f;
static const float kShadowEdgeFullShare = 0.75f;
// Bounds the shares that fewer samples raise the ramp to, so a full contrast still reaches part of the weight.
static const float kShadowEdgeMaxMinShare = 0.6f;
static const float kShadowEdgeMaxFullShare = 1.0f;
// Bounds the L* that the difference is taken as a share of from below.
// Inside a shadow the remaining noise of about 1 L* would otherwise read as a large share of the dark illuminance.
static const float kShadowEdgeMinLightness = 10.0f;
// Matches the maximum of rtx.sparseRendering.importanceShadowEdgeRadius.
static const int kMaxShadowEdgeRadius = 4;
// The half resolution variant accumulates the direct illuminance once per 2x2 block, so its shadow edge rings lie a block apart.
// A ring 1 pixel out would read the center's own block on one side.
#if TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
static const int kShadowEdgeRingSpacing = 2;
#else
static const int kShadowEdgeRingSpacing = 1;
#endif

// Returns the texel of last frame's maps nearest to a pixel space position.
int2 calculateNearestTexel(float2 position, uint2 resolution)
{
  return clamp(int2(floor(position)), int2(0, 0), int2(resolution) - 1);
}

// Describes where a pixel's direct light history is read on last frame's screen, and how its taps are matched. See loadDirectLightHistoryOrigin.
struct DirectLightHistoryOrigin
{
  float2 previousPosition;
  // Holds the linear view Z magnitude of the surface the history follows, this frame and as expected last frame.
  float linearViewZ;
  float expectedPreviousLinearViewZ;
  // Holds the results of loadBilinearHistory's tests of the same taps and depth while hasMatchMask is set.
  uint matchMask;
  bool hasMatchMask;
  bool canUseHistory;
  // Holds whether the taps are matched by the primary surface's world position rather than by the depth of RR's guide surface.
  bool matchesWorldPosition;
  // Holds whether the primary shading normal describes the surface the direct light history follows.
  bool matchesShadingNormal;
  // Holds whether the primary surface is a miss, such as where a PSR path left the scene.
  bool isMiss;
};

// Returns the linear view Z magnitude of a world position under a world to view transform.
float calculateWorldPositionLinearViewZ(mat4 worldToView, float3 worldPosition)
{
  return abs(mul(worldToView, vec4(worldPosition, 1.0f)).z);
}

// Returns whether a pixel's direct light history follows the primary surface rather than RR's guide surface.
// At a PSR pixel the direct light belongs to the surface the PSR path reached, while RR's guides stay on a mirror,
// and on glass where the refraction is strong.
bool tracksPrimarySurfaceDirectLight(int2 pixel, SparseRenderingArgs args)
{
  return args.directLightThroughPsr && geometryFlagsReadFromGBuffer(pixel, SharedFlags).performedAnyPSR();
}

// Returns where a pixel's direct light history is read and how its taps are matched.
// It follows RR's guide surface with the given depths, position, history condition and match mask, like the variance history.
// At the pixels tracksPrimarySurfaceDirectLight selects, it follows the primary surface's own motion and world position instead,
// so RR's guides switching surfaces, such as at the refraction cutoff on glass, does not restart it.
DirectLightHistoryOrigin loadDirectLightHistoryOrigin(
  uint2 pixelPos, uint2 resolution, float guideLinearViewZ, float2 guidePreviousPosition, float guideExpectedPreviousLinearViewZ,
  bool canUseGuideHistory, bool hasGuideMatchMask, uint guideMatchMask, SparseRenderingArgs args)
{
  DirectLightHistoryOrigin origin;
  origin.previousPosition = guidePreviousPosition;
  origin.linearViewZ = abs(guideLinearViewZ);
  origin.expectedPreviousLinearViewZ = guideExpectedPreviousLinearViewZ;
  origin.matchMask = guideMatchMask;
  origin.hasMatchMask = hasGuideMatchMask;
  origin.canUseHistory = canUseGuideHistory;
  origin.matchesWorldPosition = tracksPrimarySurfaceDirectLight(int2(pixelPos), args);
  origin.matchesShadingNormal = args.directLightThroughPsr || !geometryFlagsReadFromGBuffer(int2(pixelPos), SharedFlags).performedAnyPSR();
  origin.isMiss = false;
  if (!origin.matchesWorldPosition)
  {
    return origin;
  }

  // The GBuffer writes an infinite position at a miss.
  const float3 worldPosition = PrimaryWorldPosition[pixelPos].xyz;
  origin.isMiss = any(isinf(worldPosition));
  origin.previousPosition = float2(pixelPos) + float2(0.5f, 0.5f);
  if (args.useTemporalVarianceMotionVectors)
  {
    origin.previousPosition += PrimaryScreenSpaceMotion[pixelPos];
  }

  origin.linearViewZ = calculateWorldPositionLinearViewZ(cb.camera.worldToView, worldPosition);
  origin.expectedPreviousLinearViewZ = calculateWorldPositionLinearViewZ(cb.camera.prevWorldToView, worldPosition);
  origin.matchMask = 0u;
  origin.hasMatchMask = false;
  origin.canUseHistory = !args.resetTemporalVarianceAccumulation && !origin.isMiss &&
    all(origin.previousPosition >= float2(0.0f)) && all(origin.previousPosition <= float2(resolution));
  return origin;
}

// Returns whether last frame's direct light history at a texel belongs to the surface an origin expects.
bool matchesDirectLightHistoryTap(int2 texel, DirectLightHistoryOrigin origin)
{
  float previousLinearViewZ;
  if (origin.matchesWorldPosition)
  {
    previousLinearViewZ = calculateWorldPositionLinearViewZ(cb.camera.prevWorldToView, PreviousPrimaryWorldPosition[texel].xyz);
  }
  else
  {
    previousLinearViewZ = loadHistoryLinearViewZ(texel);
  }

  return matchesExpectedPreviousLinearViewZ(previousLinearViewZ, origin.expectedPreviousLinearViewZ);
}

// Returns the world position of last frame's primary surface at a pixel. It is infinite at a miss.
float3 loadPreviousWorldPosition(int2 pixel)
{
  return PreviousPrimaryWorldPosition[pixel].xyz;
}

// Holds the bilinear taps of a direct light history read at where a surface came from.
// A tap that does not match the surface weighs 0.
struct DirectLightHistoryTaps
{
  int2 texels[4];
  float weights[4];
};

// Returns the bilinear taps of a direct light history read at where the surface came from.
// All taps weigh 0 where the origin cannot use the history.
DirectLightHistoryTaps calculateDirectLightHistoryTaps(uint2 resolution, DirectLightHistoryOrigin origin)
{
  DirectLightHistoryTaps taps;
  const int2 maxTexel = int2(resolution) - 1;
  float2 fraction;
  const int2 baseTexel = calculateHistoryFootprint(origin.previousPosition, fraction);

  [unroll]
  for (int y = 0; y <= 1; ++y)
  {
    [unroll]
    for (int x = 0; x <= 1; ++x)
    {
      const uint i = uint(y * 2 + x);
      taps.texels[i] = clamp(baseTexel + int2(x, y) * kHistoryTapSpacing, int2(0, 0), maxTexel);
      taps.weights[i] = 0.0f;
      if (origin.canUseHistory)
      {
        const bool matches = origin.hasMatchMask
          ? (origin.matchMask & (1u << i)) != 0u
          : matchesDirectLightHistoryTap(taps.texels[i], origin);
        if (matches)
        {
          taps.weights[i] = lerp(1.0f - fraction.x, fraction.x, float(x)) * lerp(1.0f - fraction.y, fraction.y, float(y));
        }
      }
    }
  }

  return taps;
}

// Returns an accumulated direct light history at where the surface came from, blended from the bilinear taps around it.
// Reading the nearest texel would shift it by a fraction of a pixel each frame of motion, which the long accumulation carries along as warping.
// Only taps at the depth the surface is expected to have had count, so an occluder in front is never blended in.
// hasHistory is set when any tap matched.
float2 loadDirectLightHistory<let N : int>(Texture2D<vector<float, N>> history, uint2 resolution, DirectLightHistoryOrigin origin, out bool hasHistory)
{
  const DirectLightHistoryTaps taps = calculateDirectLightHistoryTaps(resolution, origin);
  float2 weightedSum = float2(0.0f, 0.0f);
  float weightSum = 0.0f;

  [unroll]
  for (uint i = 0u; i < 4u; ++i)
  {
    if (taps.weights[i] > 0.0f)
    {
      const vector<float, N> value = history[calculateHistoryTexel(taps.texels[i])];
      weightedSum += taps.weights[i] * float2(value[0], value[1]);
      weightSum += taps.weights[i];
    }
  }

  hasHistory = weightSum > 0.0f;
  if (!hasHistory)
  {
    return float2(0.0f, 0.0f);
  }

  return weightedSum / weightSum;
}

// Returns a history with this frame's sample blended in, as the accumulated value and the active samples it holds.
float2 accumulateDirectLightSample(float2 accumulated, float value)
{
  const float sampleCount = min(accumulated.y + 1.0f, kMaxDirectIlluminanceSamples);
  return float2(lerp(accumulated.x, value, 1.0f / sampleCount), sampleCount);
}

// Returns the direct illuminance accumulated at a pixel up to this frame, as its L* and the active samples it holds.
// The direct lighting pass writes the illuminance before Ray Reconstruction, so it keeps shadows that Ray Reconstruction smooths away.
// It holds the light's radiance and the shadow ray's visibility without the albedo, so texture detail does not show in it.
// See loadDirectLightHistory for the history read and hasHistory.
// shadingNormal returns the signed octahedral shading normal to store with the illuminance.
// While shadowEdgeAveragesShadingNormal is set, it is accumulated with the same weights as the illuminance, so both describe the same hits.
// A feature thinner than a pixel, such as a distant normal-mapped groove, then tilts the normal as steadily as it darkens the illuminance.
// Otherwise it is this frame's shading normal.
float2 accumulateDirectIlluminance(
  uint2 pixelPos, uint2 resolution, DirectLightHistoryOrigin origin, bool hasSample, SparseRenderingArgs args,
  out bool hasHistory, out float2 shadingNormal)
{
  const float2 currentShadingNormal = snorm2x16ToFloat2x32(PrimaryWorldShadingNormal[pixelPos]);
  shadingNormal = currentShadingNormal;
  const DirectLightHistoryTaps taps = calculateDirectLightHistoryTaps(resolution, origin);
  float2 weightedSum = float2(0.0f, 0.0f);
  float weightSum = 0.0f;
  float3 normalSum = float3(0.0f);

  [unroll]
  for (uint i = 0u; i < 4u; ++i)
  {
    if (taps.weights[i] > 0.0f)
    {
      const float4 value = DirectIlluminanceHistory[calculateHistoryTexel(taps.texels[i])];
      weightedSum += taps.weights[i] * value.xy;
      weightSum += taps.weights[i];

      // A texel without samples stores no normal.
      if (args.shadowEdgeAveragesShadingNormal && value.y > 0.0f)
      {
        normalSum += taps.weights[i] * signedOctahedralToSphereDirection(value.zw);
      }
    }
  }

  float2 accumulated = float2(0.0f, 0.0f);
  hasHistory = weightSum > 0.0f;
  if (hasHistory)
  {
    accumulated = weightedSum / weightSum;
  }

  const bool hasHistoryNormal = args.shadowEdgeAveragesShadingNormal && any(normalSum != float3(0.0f));
  float3 accumulatedNormal = float3(0.0f);
  if (hasHistoryNormal)
  {
    accumulatedNormal = normalize(normalSum);
    shadingNormal = sphereDirectionToSignedOctahedral(accumulatedNormal);
  }

  if (hasSample)
  {
    const float lightness = luminanceToCieLabL(max(sanitize(DirectIlluminance[pixelPos], 0.0f), 0.0f));
    accumulated = accumulateDirectLightSample(accumulated, lightness);

    if (hasHistoryNormal)
    {
      const float3 sampledNormal = signedOctahedralToSphereDirection(currentShadingNormal);
      accumulatedNormal = safeNormalize(lerp(accumulatedNormal, sampledNormal, 1.0f / accumulated.y), sampledNormal);
      shadingNormal = sphereDirectionToSignedOctahedral(accumulatedNormal);
    }
  }

  return accumulated;
}

// Returns the luminance of the direct light the primary surface reflects, accumulated at a pixel up to this frame, and the active samples it holds.
// Unlike the direct illuminance, it includes the material and the light's angle, so a step in it is a step in the surface's luminance.
// It is linear rather than L*, because calculateShadowEdgeVisibility compares its step with the surface's luminance.
// See loadDirectLightHistory for the history read.
float2 accumulateDirectReflectedLuminance(uint2 pixelPos, uint2 resolution, DirectLightHistoryOrigin origin, bool hasSample)
{
  bool hasHistory;
  float2 accumulated = loadDirectLightHistory(DirectReflectedLuminanceHistory, resolution, origin, hasHistory);

  if (hasSample)
  {
    accumulated = accumulateDirectLightSample(accumulated, max(sanitize(DirectReflectedLuminance[pixelPos], 0.0f), 0.0f));
  }

  return accumulated;
}

// Returns the shadow edge ramp, from 0 to 1, for the difference between a pixel's accumulated direct illuminance and its neighbors' mean, both in L*.
// fewestSamples is the fewest active samples that the pixel and its neighbors hold. See calculateBlockShadowEdgeImportance.
float calculateShadowEdgeRamp(float centerLightness, float neighborMean, float fewestSamples)
{
  const float differenceShare = abs(centerLightness - neighborMean) / max(max(centerLightness, neighborMean), kShadowEdgeMinLightness);
  const float noiseScale = sqrt(kTrustedDirectIlluminanceSamples / clamp(fewestSamples, 1.0f, kTrustedDirectIlluminanceSamples));
  const float minShare = min(kShadowEdgeMinShare * noiseScale, kShadowEdgeMaxMinShare);
  const float fullShare = min(kShadowEdgeFullShare * noiseScale, kShadowEdgeMaxFullShare);
  return smoothstep(minShare, fullShare, differenceShare);
}

// Holds the weighted shadow edge taps around a pixel, combined over its block.
struct ShadowEdgeNeighbors
{
  float sum;
  float weight;
  float fewestSamples;
  float reflectedSum;
  float reflectedWeight;
};

// Returns the weight of a shadow edge tap from the cosine of the angle that separates it from the pixel's surface.
// The weight halves at importanceShadowEdgeCreaseHalfAngle and falls off exponentially beyond it.
// A NaN cosine, from a direction that does not normalize, gives 0.
float calculateShadowEdgeCreaseWeight(float cosine, SparseRenderingArgs args)
{
  if (!(cosine > 0.0f))
  {
    return 0.0f;
  }

  return pow(min(cosine, 1.0f), args.shadowEdgeCreaseExponent);
}

// Returns the block's shadow edge taps at the expected depth, each weighted by how compatible its surface is with the pixel's.
// See calculateBlockShadowEdgeImportance for the taps.
// Ray Reconstruction keeps a lighting step sharp where its guides change, so only a step within a compatible surface needs samples.
// Where origin.matchesShadingNormal is set, the angle between the tap's shading normal and the pixel's weights it.
// The shading normal holds the creases that normal maps and POM draw on a flat face.
// While shadowEdgeTestsPositions is set, the bend of the surface between them weights it too.
// The points of one flat face along a row or a column lie on a straight line, and a crease or a step between surfaces bends it.
// The bend is measured at the pixel, between its two nearest taps, and from the line through them out to the tap.
// A tap lit like the pixel takes the full weight without these tests. That can only lower the step.
// Only the other taps read last frame's world positions, so blocks without a lighting step rarely read them.
// The taps within the half angle hold the fewest samples, so a tap with little weight does not raise the ramp.
ShadowEdgeNeighbors gatherShadowEdgeNeighbors(
  uint quadLane, int2 centerTexel, float4 center, uint2 resolution, DirectLightHistoryOrigin origin, SparseRenderingArgs args)
{
  const int2 maxTexel = int2(resolution) - 1;
  float3 centerShadingNormal = float3(0.0f);
  if (origin.matchesShadingNormal)
  {
    centerShadingNormal = signedOctahedralToSphereDirection(center.zw);
  }

  bool hasCenterPosition = false;
  float3 centerPosition = float3(0.0f);

  ShadowEdgeNeighbors neighbors;
  neighbors.sum = 0.0f;
  neighbors.weight = 0.0f;
  neighbors.fewestSamples = center.y;
  neighbors.reflectedSum = 0.0f;
  neighbors.reflectedWeight = 0.0f;

  [unroll]
  for (uint share = 0u; share < calculateBlockShareCount(); ++share)
  {
    const int2 axis = calculateQuadAxis(calculateShareLane(quadLane, share));

    // The line through the pixel is read only when a tap along this axis first needs it.
    bool hasLine = false;
    float centerBendWeight = 0.0f;
    float3 lineDirection = float3(0.0f);

    [unroll]
    for (int ring = 1; ring <= kMaxShadowEdgeRadius; ++ring)
    {
      if (ring > int(args.shadowEdgeRadius))
      {
        break;
      }

      [unroll]
      for (int side = -1; side <= 1; side += 2)
      {
        const int2 texelCoordinate = clamp(centerTexel + axis * (side * ring * kShadowEdgeRingSpacing), int2(0, 0), maxTexel);
        const float4 neighbor = DirectIlluminanceHistory[calculateHistoryTexel(texelCoordinate)];
        if (neighbor.y > 0.0f && matchesDirectLightHistoryTap(texelCoordinate, origin))
        {
          float weight = 1.0f;
          const bool isLitLikeCenter =
            abs(neighbor.x - center.x) <= kShadowEdgeMinShare * max(max(neighbor.x, center.x), kShadowEdgeMinLightness);
          if (!isLitLikeCenter)
          {
            if (origin.matchesShadingNormal)
            {
              const float3 neighborShadingNormal = signedOctahedralToSphereDirection(neighbor.zw);
              weight = calculateShadowEdgeCreaseWeight(dot(centerShadingNormal, neighborShadingNormal), args);
            }

            if (args.shadowEdgeTestsPositions && weight > 0.0f)
            {
              if (!hasCenterPosition)
              {
                centerPosition = loadPreviousWorldPosition(centerTexel);
                hasCenterPosition = true;
              }

              if (!hasLine)
              {
                // At the screen's border a tap clamps onto the pixel. Its zero-length direction does not normalize, which gives a weight of 0.
                const int2 beforeTexel = clamp(centerTexel - axis * kShadowEdgeRingSpacing, int2(0, 0), maxTexel);
                const int2 afterTexel = clamp(centerTexel + axis * kShadowEdgeRingSpacing, int2(0, 0), maxTexel);
                const float3 beforeDirection = normalize(centerPosition - loadPreviousWorldPosition(beforeTexel));
                const float3 afterDirection = normalize(loadPreviousWorldPosition(afterTexel) - centerPosition);
                centerBendWeight = calculateShadowEdgeCreaseWeight(dot(beforeDirection, afterDirection), args);
                lineDirection = normalize(beforeDirection + afterDirection);
                hasLine = true;
              }

              const float3 tapDirection = float(side) * normalize(loadPreviousWorldPosition(texelCoordinate) - centerPosition);
              weight *= centerBendWeight * calculateShadowEdgeCreaseWeight(dot(tapDirection, lineDirection), args);
            }
          }

          if (weight > 0.0f)
          {
            neighbors.sum += weight * neighbor.x;
            neighbors.weight += weight;
            if (weight >= 0.5f)
            {
              neighbors.fewestSamples = min(neighbors.fewestSamples, neighbor.y);
            }

            if (args.shadowEdgeUsesReflectedLight)
            {
              const float2 reflectedNeighbor = DirectReflectedLuminanceHistory[calculateHistoryTexel(texelCoordinate)];
              if (reflectedNeighbor.y > 0.0f)
              {
                neighbors.reflectedSum += weight * reflectedNeighbor.x;
                neighbors.reflectedWeight += weight;
              }
            }
          }
        }
      }
    }
  }

  neighbors.sum = blockSum(neighbors.sum);
  neighbors.weight = blockSum(neighbors.weight);
  neighbors.fewestSamples = blockMin(neighbors.fewestSamples);
  if (args.shadowEdgeUsesReflectedLight)
  {
    neighbors.reflectedSum = blockSum(neighbors.reflectedSum);
    neighbors.reflectedWeight = blockSum(neighbors.reflectedWeight);
  }

  return neighbors;
}

// Returns the importance of a boundary in last frame's accumulated direct illuminance around where a block's representative pixel came from,
// such as a thin shadow's edge. It compares the pixel with the mean of shadowEdgeRadius rings of 8 neighbors, kShadowEdgeRingSpacing pixels apart,
// which averages their noise.
// Fewer outer taps cross the boundary as a pixel moves away from it, so the term tapers off over the radius on each side instead of ending abruptly.
// Only taps on a surface compatible with the pixel's count, so surface boundaries and creases do not read as shadow edges.
// See gatherShadowEdgeNeighbors.
// See loadDirectLightHistoryOrigin for where the history is read and how the taps are matched.
// The noise of an accumulation falls with the square root of its samples, so the ramp rises by that factor while the taps hold few.
// A strong boundary on a surface that was just revealed then counts after a sample or two, while a faint one waits until the noise has settled.
// The term never exceeds its weight, so the noise that remains cannot dominate the importance.
// Each lane of the block's quad reads the neighbors along its own axis.
// illuminanceStep returns the pixel's linear direct illuminance minus its neighbors' mean, which calculateShadowEdgeVisibility reads.
// reflectedLuminanceStep returns the same step in the reflected direct luminance, over the same neighbors.
// It is evaluated only while shadowEdgeUsesReflectedLight is set, and is 0 otherwise.
float calculateBlockShadowEdgeImportance(
  uint quadLane, uint2 resolution, DirectLightHistoryOrigin origin, SparseRenderingArgs args,
  out float illuminanceStep, out float reflectedLuminanceStep)
{
  illuminanceStep = 0.0f;
  reflectedLuminanceStep = 0.0f;
  const int2 centerTexel = calculateNearestTexel(origin.previousPosition, resolution);
  const float4 center = DirectIlluminanceHistory[calculateHistoryTexel(centerTexel)];
  if (!(center.y > 0.0f))
  {
    return 0.0f;
  }

  // At a silhouette, the center texel can hold the occluder's history while the matched neighbors hold the surface's.
  if (!matchesDirectLightHistoryTap(centerTexel, origin))
  {
    return 0.0f;
  }

  const ShadowEdgeNeighbors neighbors = gatherShadowEdgeNeighbors(quadLane, centerTexel, center, resolution, origin, args);
  if (!(neighbors.weight > 0.0f))
  {
    return 0.0f;
  }

  const float neighborMean = neighbors.sum / neighbors.weight;
  illuminanceStep = cieLabLToLuminance(center.x) - cieLabLToLuminance(neighborMean);
  const float2 reflectedCenter = bool(args.shadowEdgeUsesReflectedLight) ? DirectReflectedLuminanceHistory[calculateHistoryTexel(centerTexel)] : float2(0.0f, 0.0f);
  if (reflectedCenter.y > 0.0f && neighbors.reflectedWeight > 0.0f)
  {
    reflectedLuminanceStep = reflectedCenter.x - neighbors.reflectedSum / neighbors.reflectedWeight;
  }

  return args.shadowEdgeWeight * calculateShadowEdgeRamp(center.x, neighborMean, neighbors.fewestSamples);
}

// Converts a step in the direct illuminance to a step in the reflected luminance per unit albedo.
// The illuminance holds a light sample's radiance over its PDF, without a diffuse lobe's cosine and 1/pi, so this assumes a cosine of 1.
static const float kShadowEdgeIlluminanceToRadiance = 1.0f / pi;

// Returns how much a step in the direct illuminance changes the surface's luminance, estimated from the surface's albedo.
float estimateShadowEdgeLuminanceStep(uint2 pixelPos, float illuminanceStep, SparseRenderingArgs args)
{
  const float3 specularGuide = PrimarySpecularAlbedo[pixelPos].rgb;
  const float specularGuideLength = length(specularGuide);
  float specularLuminance = 0.0f;
  if (specularGuideLength > 0.0f)
  {
    const float specularLength = calculateSpecularGuideLength(specularGuide, PrimaryPerceptualRoughness[pixelPos], args);
    specularLuminance = calcBt709Luminance(specularGuide) * specularLength / specularGuideLength;
  }

  const float albedoLuminance = s_albedoLuminance[calculateNearTileIndex(pixelPos, int2(pixelPos))] + specularLuminance;
  return illuminanceStep * albedoLuminance * kShadowEdgeIlluminanceToRadiance;
}

// Returns how visible a shadow edge is on its surface, from 0 to 1.
// The boundary's step in the surface's luminance is compared with the surface's luminance, and the result ramps on that change in L*.
// A light that adds little to the surface, or a dark surface, then shows little.
// The step is the measured step in the reflected direct luminance while shadowEdgeUsesReflectedLight is set.
// Otherwise it is estimated from the step in the direct illuminance and the albedo.
// surfaceLuminance is the surface's own post-RR luminance, so the layers and noiseless content that surfaceVisibility covers do not count twice.
float calculateShadowEdgeVisibility(
  uint2 pixelPos, float illuminanceStep, float reflectedLuminanceStep, float surfaceLuminance, SparseRenderingArgs args)
{
  const float luminanceStep = bool(args.shadowEdgeUsesReflectedLight)
    ? reflectedLuminanceStep
    : estimateShadowEdgeLuminanceStep(pixelPos, illuminanceStep, args);
  const float otherSideLuminance = max(surfaceLuminance - luminanceStep, 0.0f);
  const float contrast = abs(luminanceToCieLabL(surfaceLuminance) - luminanceToCieLabL(otherSideLuminance));
  return smoothstep(args.shadowEdgeMinVisibleContrast, args.shadowEdgeFullVisibleContrast, contrast);
}

// Bounds the active direct illuminance samples over which the temporal variance takes over from the reveal estimate.
static const float kRevealHandoffSamples = 4.0f;
// Bounds the taps below which the reveal estimate is too noisy to use, so the age boost applies instead.
static const float kRevealEstimateMinTaps = 3.0f;
// Bounds the spread of the taps' L*, as a share of their mean, at which the reveal estimate reaches its weight.
static const float kRevealEstimateFullShare = 0.5f;

// Returns whether this frame's direct illuminance at a pixel belongs to the surface whose depth its direct light taps compare.
// Away from PSR, it does.
// At a PSR pixel, it does where matchesWorldPosition is set and the direct lighting pass integrated the primary surface this frame.
bool hasDirectLightSurfaceIlluminance(int2 pixel, bool matchesWorldPosition)
{
  const GeometryFlags geometryFlags = geometryFlagsReadFromGBuffer(pixel, SharedFlags);
  if (!geometryFlags.performedAnyPSR())
  {
    return true;
  }

  return matchesWorldPosition && geometryFlags.primarySelectedIntegrationSurface;
}

// Returns the linear view Z magnitude of the surface a pixel's direct light taps compare.
// It is the primary surface's where matchesWorldPosition is set, and RR's guide surface's otherwise.
float loadDirectLightLinearViewZ(int2 pixel, bool matchesWorldPosition)
{
  if (matchesWorldPosition)
  {
    return calculateWorldPositionLinearViewZ(cb.camera.worldToView, PrimaryWorldPosition[pixel].xyz);
  }

  return abs(GuideLinearViewZ[pixel]);
}

// Adds a reveal estimate tap's L* and its square to the moments' x and y, and counts it in z,
// when the pixel is active, at the center's depth and its illuminance belongs to that surface. See hasDirectLightSurfaceIlluminance.
void accumulateRevealEstimateTap(int2 pixel, uint2 resolution, float centerLinearViewZ, bool matchesWorldPosition, inout float3 moments)
{
  const int2 tapPixel = clamp(pixel, int2(0, 0), int2(resolution) - 1);
  if (isActivePixelFromMask(ActivePixelMask, uint2(tapPixel)) &&
      matchesExpectedPreviousLinearViewZ(loadDirectLightLinearViewZ(tapPixel, matchesWorldPosition), centerLinearViewZ) &&
      hasDirectLightSurfaceIlluminance(tapPixel, matchesWorldPosition))
  {
    const float lightness = luminanceToCieLabL(max(sanitize(DirectIlluminance[tapPixel], 0.0f), 0.0f));
    moments += float3(lightness, lightness * lightness, 1.0f);
  }
}

// Returns the reveal estimate from the moments of its taps, or -1 when fewer than kRevealEstimateMinTaps matched.
float finalizeRevealEstimateImportance(float3 moments, SparseRenderingArgs args)
{
  if (moments.z < kRevealEstimateMinTaps)
  {
    return -1.0f;
  }

  const float mean = moments.x / moments.z;
  const float standardDeviation = sqrt(max(moments.y / moments.z - mean * mean, 0.0f));
  const float spreadShare = standardDeviation / max(mean, kShadowEdgeMinLightness);
  return args.revealEstimateWeight * saturate(spreadShare / kRevealEstimateFullShare);
}

// Returns the importance of a surface with few direct illuminance samples, such as one that was just revealed,
// from the spread of this frame's direct illuminance at the active pixels of the same surface around it.
// RTXDI has no temporal reservoirs there, so the spread holds RTXDI's noise as well as any shadow edge, and both need samples.
// The taps are shadowEdgeRadius rings of 8 neighbors, 1 pixel apart, and the pixel itself, and only those at the pixel's depth count.
// See loadDirectLightLinearViewZ for centerLinearViewZ and matchesWorldPosition.
// Returns -1 when fewer than kRevealEstimateMinTaps match, such as on a strip only a pixel or two wide.
float calculateRevealEstimateImportance(
  uint2 pixelPos, uint2 resolution, float centerLinearViewZ, bool matchesWorldPosition, SparseRenderingArgs args)
{
  float3 moments = float3(0.0f);

  [unroll]
  for (int ring = 0; ring <= kMaxShadowEdgeRadius; ++ring)
  {
    if (ring > int(args.shadowEdgeRadius))
    {
      break;
    }

    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
      [unroll]
      for (int x = -1; x <= 1; ++x)
      {
        if ((ring == 0) != (x == 0 && y == 0))
        {
          continue;
        }

        accumulateRevealEstimateTap(int2(pixelPos) + int2(x, y) * ring, resolution, centerLinearViewZ, matchesWorldPosition, moments);
      }
    }
  }

  return finalizeRevealEstimateImportance(moments, args);
}

// Returns the reveal estimate of a block's representative pixel. Each lane of the block's quad reads the taps along its own axis,
// and the first lane reads the pixel itself. See calculateRevealEstimateImportance.
float calculateBlockRevealEstimateImportance(
  uint quadLane, uint2 pixelPos, uint2 resolution, float centerLinearViewZ, bool matchesWorldPosition, SparseRenderingArgs args)
{
  float3 moments = float3(0.0f);

  [unroll]
  for (uint share = 0u; share < calculateBlockShareCount(); ++share)
  {
    const uint lane = calculateShareLane(quadLane, share);
    const int2 axis = calculateQuadAxis(lane);
    if (lane == 0u)
    {
      accumulateRevealEstimateTap(int2(pixelPos), resolution, centerLinearViewZ, matchesWorldPosition, moments);
    }

    [unroll]
    for (int ring = 1; ring <= kMaxShadowEdgeRadius; ++ring)
    {
      if (ring > int(args.shadowEdgeRadius))
      {
        break;
      }

      [unroll]
      for (int side = -1; side <= 1; side += 2)
      {
        accumulateRevealEstimateTap(int2(pixelPos) + axis * (side * ring), resolution, centerLinearViewZ, matchesWorldPosition, moments);
      }
    }
  }

  moments = float3(blockSum(moments.x), blockSum(moments.y), blockSum(moments.z));
  return finalizeRevealEstimateImportance(moments, args);
}

bool hasSampledAlbedo(uint2 pixelPos, int2 pixel, int2 maxPixel)
{
  return s_hasAlbedo[calculateNearTileIndex(pixelPos, pixel)] ||
         any(PrimarySpecularAlbedo[clamp(pixel, int2(0, 0), maxPixel)].rgb != float3(0.0f));
}

// Returns whether a pixel's samples cannot change the image, so its signal earns no importance.
// The integrated lighting is multiplied by the albedo guides, which are both zero where nothing reflects, such as on a ray portal's ring.
// The guides are jittered, so at the side of a thin bar in front of an emitter they hit the emitter on some frames only.
// The albedo therefore has to be zero at all 3x3 pixels, which leaves a 1 pixel margin around anything that reflects.
// Emission reaches every pixel densely, and volumetrics do too unless they are rendered sparsely.
// A miss takes the sky, which is dense unless sparse miss composition or sparse miss volumetrics are on.
bool hasNoSampledContribution(uint2 pixelPos, uint2 resolution, bool isMiss, SparseRenderingArgs args)
{
  if (isMiss)
  {
    return !args.enableSparsePrimaryRayMissComposition && !args.enableSparseVolumetricsPrimaryMiss;
  }

  if (args.enableSparseVolumetricsPrimaryHit)
  {
    return false;
  }

  const int2 maxPixel = int2(resolution) - 1;

  [unroll]
  for (int y = -1; y <= 1; ++y)
  {
    [unroll]
    for (int x = -1; x <= 1; ++x)
    {
      if (hasSampledAlbedo(pixelPos, int2(pixelPos) + int2(x, y), maxPixel))
      {
        return false;
      }
    }
  }

  return true;
}

// Reads the BT.709 luminance of the post-RR image from the tile of the group that pixelPos belongs to.
// A non-finite color returns 0, which the gradient skips.
struct PostRrLuminanceTileTaps : ISpatialGradientTaps
{
  uint2 pixelPos;

  float loadLuminance(uint2 pixel)
  {
    return sanitize(loadTilePostRrBt709Luminance(calculateNearTileIndex(pixelPos, int2(pixel))), 0.0f);
  }
};

// Reads the BT.709 luminance of the albedo from the tile of the group that pixelPos belongs to.
struct AlbedoLuminanceTileTaps : ISpatialGradientTaps
{
  uint2 pixelPos;

  float loadLuminance(uint2 pixel)
  {
    return s_albedoLuminance[calculateNearTileIndex(pixelPos, int2(pixel))];
  }
};

// Returns Falcor Classic's spatial gradient of the post-RR image. See computeSpatialGradient.
float computePostRrSpatialGradient(uint2 pixelPos, uint2 resolution)
{
  PostRrLuminanceTileTaps taps;
  taps.pixelPos = pixelPos;
  return computeSpatialGradient(taps, pixelPos, resolution);
}

// Returns Falcor Classic's spatial gradient of the albedo. See computeSpatialGradient.
float computeAlbedoSpatialGradient(uint2 pixelPos, uint2 resolution)
{
  AlbedoLuminanceTileTaps taps;
  taps.pixelPos = pixelPos;
  return computeSpatialGradient(taps, pixelPos, resolution);
}

// Holds the weight with which a pixel whose change reads as coverage blends toward its neighborhood's variance each frame.
static const float kCoverageFillWeight = 0.5f;

// Bounds the smallest variance a surprise is measured against, so a change of a few L* on a perfectly stable surface does not count as one.
static const float kMinSurpriseVariance = 0.5f;

// Returns the frames the disocclusion age boost lasts.
uint calculateDisocclusionAgeFrames(SparseRenderingArgs args)
{
  return uint(round(1.0f / args.importanceArgs.reprojection.rcpDisocclusionAgeFrames));
}

// Returns the frames the settle fade takes.
// The history length saturates, so a longer fade would never reach settleMinFactor.
uint calculateEffectiveSettleFadeFrames(SparseRenderingArgs args)
{
  const uint maxHistoryFrames = calculateTemporalVarianceMapHistoryFrames(kTemporalVarianceMapMaxHistoryLength);
  const uint maxSettledFrames = maxHistoryFrames - 1u - min(calculateDisocclusionAgeFrames(args), maxHistoryFrames - 2u);
  return max(min(args.importanceArgs.settleFadeFrames, maxSettledFrames), 1u);
}

// Returns the share of the variance and residual terms that a pixel keeps.
// The budget stays the same, so a settled region hands its samples to the regions that need them.
// Once the age boost ends, it fades from 1 to settleMinFactor over settleFadeFrames, because Ray Reconstruction's history there keeps growing.
// A disocclusion, or a surprise in the variance, restarts the history and so the fade, and a smaller rise steps it back.
float calculateSettleFactor(uint historyLength, SparseRenderingArgs args)
{
  if (args.importanceArgs.settleFadeFrames == 0u)
  {
    return 1.0f;
  }

  const float ageFrames = float(calculateDisocclusionAgeFrames(args));
  const float settledFrames = float(calculateTemporalVarianceMapHistoryFrames(historyLength)) - 1.0f - ageFrames;
  return lerp(1.0f, args.importanceArgs.settleMinFactor, saturate(settledFrames / float(calculateEffectiveSettleFadeFrames(args))));
}

// Bounds the frames that one counted frame advances the settle fade by, so a very low rate does not jump through the fade.
static const float kMaxFramesPerCountedFrame = 16.0f;

// Returns the frames that one counted frame advances the settle fade by. A pixel counts about one frame in 1 / rate.
float calculateFramesPerCountedFrame(float samplingRate)
{
  return min(1.0f / max(samplingRate, 1.0f / 255.0f), kMaxFramesPerCountedFrame);
}

// Returns how much a counted frame's surprise ratio is lowered by before the settle tests, see settleRateAwareThresholds.
// A pixel at a high rate tests more frames per fade. With fixed thresholds, noise alone then steps its fade back faster than the fade advances.
// Twice the log of the ratio raises a chi-square tail's threshold enough to divide its probability by that ratio.
float calculateSurpriseRatioOffset(float samplingRate)
{
  return 2.0f * log(kMaxFramesPerCountedFrame / calculateFramesPerCountedFrame(samplingRate));
}

// Returns the history length one counted frame later.
// A counted frame advances the history by the frames it stands for, so the fade takes about settleFadeFrames frames at any rate.
// The length rounds at random, because the coarse steps, and the fine ones at fractional rates, would otherwise always round the same way.
uint advanceCountedHistoryLength(uint historyLength, uint2 pixelPos, float samplingRate)
{
  const float advanceFrames = calculateFramesPerCountedFrame(samplingRate);
  const float frames = float(calculateTemporalVarianceMapHistoryFrames(historyLength)) + advanceFrames;
  float length = frames;
  if (frames > float(kTemporalVarianceMapFineHistoryLength))
  {
    length = float(kTemporalVarianceMapFineHistoryLength) +
      (frames - float(kTemporalVarianceMapFineHistoryLength)) / float(kTemporalVarianceMapCoarseHistoryStep);
  }

  const float random = float(uintHash(uint3(pixelPos, cb.frameIdx)) & 0xFFFFu) / 65536.0f;
  return min(uint(floor(length + random)), kTemporalVarianceMapMaxHistoryLength);
}

// Bounds the share of the post-RR luminance that noiseless content within six pixels could spill onto a pixel,
// above which the pixel counts as near noiseless content, so its variance is capped by the surface's around it.
// It also bounds the noiseless share above which a pixel under a layer, such as a ray portal ring, counts as covered.
static const float kNearNoiselessShare = 0.005f;
// Bounds the noiseless share above which a pixel under no layer counts as covered, so its variance is capped too,
// and the smoothed share above which a texel barely counts toward the surface's variance.
static const float kCoveredNoiselessShare = 0.05f;
// Bound the range, as multiples of the thresholds above, over which the variance cap near noiseless content fades in.
static const float kNoiselessCapRampStart = 0.4f;
static const float kNoiselessCapRampEnd = 2.0f;
// Bounds the share by which the cap must lower the variance for the Variance Update debug view to show it.
static const float kVarianceUpdateCoveredMinReduction = 0.1f;

// Returns the mean of last frame's variance over a 3x3 grid of texels spaced three pixels apart around a position,
// weighted toward uncovered texels, so a faintly covered texel that still measures its own variance cannot dominate.
// A covered region's own texels still carry a little weight, so the surface's variance spreads inward over a few frames.
float loadSurfaceVariance(float2 position, uint2 resolution)
{
  const int2 centerTexel = int2(floor(position));
  const int2 maxTexel = int2(resolution) - 1;
  float varianceSum = 0.0f;
  float weightSum = 0.0f;

  [unroll]
  for (int y = -1; y <= 1; ++y)
  {
    [unroll]
    for (int x = -1; x <= 1; ++x)
    {
      const int2 texelCoordinate = clamp(centerTexel + 3 * int2(x, y), int2(0, 0), maxTexel);
      const TemporalVarianceMapTexel neighbor = unpackTemporalVarianceMapTexel(VarianceAndAverageHistory[calculateHistoryTexel(texelCoordinate)]);
      const float uncovered = saturate(1.0f - sanitize(neighbor.noiselessShare, 1.0f) / kCoveredNoiselessShare);
      const float weight = uncovered * uncovered + 0.01f;
      varianceSum += weight * max(sanitize(neighbor.variance, 0.0f), 0.0f);
      weightSum += weight;
    }
  }

  return varianceSum / weightSum;
}

// Returns the mean of last frame's variance over a 3x3 grid of texels spaced three pixels apart around a position, without its two highest.
// Leaving out the highest keeps a few very noisy texels, such as a sliver of the view through a ray portal, from raising a whole region.
// A median would do that too, but it preserves edges, so a wide region could not fill in from its border.
float loadNeighborhoodVariance(float2 position, uint2 resolution)
{
  const int2 centerTexel = int2(floor(position));
  const int2 maxTexel = int2(resolution) - 1;
  float varianceSum = 0.0f;
  float highestVariance = 0.0f;
  float secondHighestVariance = 0.0f;

  [unroll]
  for (int y = -1; y <= 1; ++y)
  {
    [unroll]
    for (int x = -1; x <= 1; ++x)
    {
      const int2 texelCoordinate = clamp(centerTexel + 3 * int2(x, y), int2(0, 0), maxTexel);
      const float variance = max(sanitize(unpackTemporalVarianceMapTexel(VarianceAndAverageHistory[calculateHistoryTexel(texelCoordinate)]).variance, 0.0f), 0.0f);
      varianceSum += variance;
      secondHighestVariance = max(secondHighestVariance, min(variance, highestVariance));
      highestVariance = max(highestVariance, variance);
    }
  }

  return (varianceSum - highestVariance - secondHighestVariance) / 7.0f;
}

// Bounds the ratio of a change to the variance that the surprise maps can hold, as a power of two.
static const float kSurpriseLog2Range = 8.0f;
// Bounds the reach of the neighbors whose surprises a pixel reads.
static const int kMaxSurpriseReach = 4;
// Holds the share of the way to a surprised neighbor's variance that a pixel's variance rises.
static const float kPropagatedVarianceWeight = 0.5f;

// Returns a surprise ratio in the surprise maps' 8-bit encoding. 0 holds a ratio of 1 or less, which neither threshold exceeds.
float encodeSurpriseRatio(float surpriseRatio)
{
  return saturate(log2(max(surpriseRatio, 1.0f)) / kSurpriseLog2Range);
}

float decodeSurpriseRatio(float encodedSurpriseRatio)
{
  return exp2(encodedSurpriseRatio * kSurpriseLog2Range);
}

// Returns the strongest surprise ratio that the 8 pixels around a position measured last frame, and that pixel's variance.
// Only pixels at the depth the surface is expected to have had count.
// The pixels lie 1 / sqrt(rate) apart, so a pixel at a low rate, which measures rarely itself, hears from about as many measurements per frame
// over a wider area.
// They lie at least kHistoryTapSpacing apart, so none of them reads the history texel of the pixel's own block.
float loadNeighborSurpriseRatio(
  float2 position, uint2 resolution, float expectedPreviousLinearViewZ, float samplingRate, out float neighborVariance)
{
  const int reach = clamp(int(round(1.0f / sqrt(max(samplingRate, 1.0f / 255.0f)))), kHistoryTapSpacing, kMaxSurpriseReach);
  const int2 centerTexel = calculateNearestTexel(position, resolution);
  const int2 maxTexel = int2(resolution) - 1;
  float strongestSurpriseRatio = 0.0f;
  neighborVariance = 0.0f;

  [unroll]
  for (int y = -1; y <= 1; ++y)
  {
    [unroll]
    for (int x = -1; x <= 1; ++x)
    {
      if (x == 0 && y == 0)
      {
        continue;
      }

      const int2 texelCoordinate = clamp(centerTexel + reach * int2(x, y), int2(0, 0), maxTexel);
      const float encodedSurpriseRatio = PreviousSurprise[calculateHistoryTexel(texelCoordinate)];
      if (encodedSurpriseRatio > 0.0f &&
          matchesExpectedPreviousLinearViewZ(loadHistoryLinearViewZ(texelCoordinate), expectedPreviousLinearViewZ))
      {
        const float surpriseRatio = decodeSurpriseRatio(encodedSurpriseRatio);
        if (surpriseRatio > strongestSurpriseRatio)
        {
          strongestSurpriseRatio = surpriseRatio;
          neighborVariance = max(sanitize(unpackTemporalVarianceMapTexel(VarianceAndAverageHistory[calculateHistoryTexel(texelCoordinate)]).variance, 0.0f), 0.0f);
        }
      }
    }
  }

  return strongestSurpriseRatio;
}

// Returns how much a change in the surface's lightness changes the post-RR lightness, which scales the signal.
// The post-RR luminance is the layer transmittance times the surface's luminance plus the noiseless rest, and L* follows about its cube root,
// so the derivative is transmittance^(1/3) times visible share^(2/3). A bright layer masks the surface far less than its share of the luminance.
// The floor keeps enough samples under the layer that Ray Reconstruction does not render the surface there differently from around it.
float calculateSurfaceVisibility(float visibleSurfaceShare, float layerTransmittance, SparseRenderingArgs args)
{
  const float visibility = pow(max(layerTransmittance, kMinLayerTransmittance), 1.0f / 3.0f) * pow(saturate(visibleSurfaceShare), 2.0f / 3.0f);
  return max(visibility, args.importanceArgs.minSurfaceVisibility);
}

// Rates below this compare as this rate, so the R8 quantization of low rates does not read as a change.
static const float kMinComparedSamplingRate = 1.0f / 64.0f;

// Returns whether two sampling rates differ by more than a factor of two.
bool isSamplingRateChange(float samplingRate, float otherSamplingRate)
{
  const float rate = max(samplingRate, kMinComparedSamplingRate);
  const float otherRate = max(otherSamplingRate, kMinComparedSamplingRate);
  return max(rate, otherRate) > 2.0f * min(rate, otherRate);
}

// Returns this frame's sampling rate at a pixel, which the tile holds while usesSamplingRateTile returns true.
float loadPixelSamplingRate(uint2 pixelPos, int2 pixel, uint2 resolution, SparseRenderingArgs args)
{
  if (usesSamplingRateTile(args))
  {
    return s_pixelSamplingRate[calculateSamplingRateTileIndex(pixelPos, pixel)];
  }

  return PixelSamplingRate[clamp(pixel, int2(0, 0), int2(resolution) - 1)];
}

// Returns whether the sampling rate changed by more than a factor of two since last frame,
// at a block's first pixel or at one of the 8 pixels rateChangeReach away from it.
// Ray Reconstruction's spatial filter carries a neighbor's shift into this pixel's output, so the pixel's own rate alone misses it.
// The 9 taps are split over the block's quad of lanes.
bool hasBlockSamplingRateChanged(uint quadLane, uint2 blockOrigin, float2 previousPosition, uint2 resolution, SparseRenderingArgs args)
{
  const int2 maxPixel = int2(resolution) - 1;
  const int2 previousPixel = int2(floor(previousPosition));
  const int reach = int(args.importanceArgs.rateChangeReach);
  bool hasChanged = false;

  [unroll]
  for (uint share = 0u; share < calculateBlockShareCount(); ++share)
  {
    [unroll]
    for (uint i = 0u; i < 3u; ++i)
    {
      const uint tap = calculateShareLane(quadLane, share) + 4u * i;
      if (tap < 9u)
      {
        const int2 offset = reach * (int2(tap % 3u, tap / 3u) - 1);
        const float currentRate = loadPixelSamplingRate(blockOrigin, int2(blockOrigin) + offset, resolution, args);
        const float previousRate = PreviousPixelSamplingRate[clamp(previousPixel + offset, int2(0, 0), maxPixel)];
        hasChanged = hasChanged || isSamplingRateChange(currentRate, previousRate);
      }
    }
  }

  return blockAny(hasChanged);
}

// Returns whether an active pixel refreshes its successive differences snapshot this frame.
// A hash staggers the refreshes across pixels, so the whole screen never takes its snapshot on the same frame.
// A linear stagger would keep content moving at some speeds on the same phase, so it would never refresh.
// At low rates a pixel is rarely active on one given frame, so the refresh may happen on any of the first 1 / rate frames of each cycle.
bool isSnapshotFrame(uint2 pixelPos, uint lagFrames, float samplingRate)
{
  const uint phase = (cb.frameIdx + uintHash(pixelPos)) % lagFrames;
  const uint refreshFrames = min(lagFrames, uint(ceil(1.0f / samplingRate)));
  return phase < refreshFrames;
}

// The low mantissa bits of each farthest linear view Z hold its age in frames.
// They move the depth by under 2e-5 of its value, far below the disocclusion tests' tolerance, so the tests read the texel as a plain depth.
static const uint kFarthestLinearViewZAgeMask = 0x7Fu;
// Two depths within this share of each other belong to the same surface.
static const float kFarthestLinearViewZSameSurfaceTolerance = 0.01f;
// A surface whose screen-space motion stays below this many pixels counts as static.
static const float kStaticMotionPixels = 0.01f;

// Stores the farthest linear view Z the pixel saw within the last disocclusionMemoryFrames frames, which next frame's disocclusion tests compare against.
// Behind two layers of fence, the background shows only on some jitter offsets, and a test against last frame alone reads each of those hits as a reveal.
// A moving camera or a moving surface over the pixel invalidates what it saw before, so the memory then holds this frame's depth.
void updateFarthestLinearViewZ(uint2 pixelPos, float linearViewZ, SparseRenderingArgs args)
{
  const float currentLinearViewZ = abs(sanitize(linearViewZ, 0.0f));
  float farthestLinearViewZ = currentLinearViewZ;
  uint age = 0u;

  const uint memoryFrames = args.importanceArgs.disocclusionMemoryFrames;
  const bool isStatic = !args.importanceArgs.isCameraMoving && all(abs(ScreenSpaceMotion[pixelPos]) < kStaticMotionPixels);
  bool hasRemembered = false;
  uint rememberedBits = 0u;
  if (memoryFrames && isStatic && !args.resetTemporalVarianceAccumulation)
  {
    hasRemembered = true;
    rememberedBits = asuint(FarthestLinearViewZ[pixelPos]);
    const float rememberedLinearViewZ = asfloat(rememberedBits & ~kFarthestLinearViewZAgeMask);
    const uint rememberedAge = rememberedBits & kFarthestLinearViewZAgeMask;
    if (currentLinearViewZ >= rememberedLinearViewZ * (1.0f - kFarthestLinearViewZSameSurfaceTolerance))
    {
      farthestLinearViewZ = max(currentLinearViewZ, rememberedLinearViewZ);
    }
    else if (rememberedAge < memoryFrames)
    {
      farthestLinearViewZ = rememberedLinearViewZ;
      age = rememberedAge + 1u;
    }
  }

  // A static pixel's memory mostly holds its value already, and is then not written again.
  const uint farthestBits = (asuint(farthestLinearViewZ) & ~kFarthestLinearViewZAgeMask) | age;
  if (!hasRemembered || farthestBits != rememberedBits)
  {
    FarthestLinearViewZ[pixelPos] = asfloat(farthestBits);
  }
}

// Returns whether a pixel's depth steps can count as thin geometry.
// RR's guides switch between glass and what lies behind it where the refraction crosses isRefractionDistorted's threshold, which mimics a thin feature.
bool tracksThinFeatures(uint2 pixelPos, SparseRenderingArgs args)
{
  return args.thinFeaturesThroughTransmission || !geometryFlagsReadFromGBuffer(int2(pixelPos), SharedFlags).performPSTR;
}

// Returns the share of the aliasing term that a pixel keeps, from how much Ray Reconstruction's output flickers around it.
// The flicker is last frame's mean variance over a 3x3 grid of texels spaced three pixels apart,
// counting only texels whose depth lies between the nearest and the farthest hit around the pixel, so thin geometry and the gaps between it count.
// A texel whose statistics restarted holds no variance yet and does not count.
// Returns 1 when no texel counts, so the term stays where nothing has been measured.
// The variance is scaled to a sampling rate of 1, so a rate that the term raises does not close the gate again.
float calculateAliasingVarianceGate(
  float2 previousPosition, uint2 resolution, float nearestLinearViewZ, float farthestLinearViewZ, float previousDepthRatio,
  float samplingRate, SparseRenderingArgs args)
{
  if (nearestLinearViewZ > farthestLinearViewZ)
  {
    return 1.0f;
  }

  const float minLinearViewZ = nearestLinearViewZ * previousDepthRatio * (1.0f - kReprojectionDepthTolerance);
  const float maxLinearViewZ = farthestLinearViewZ * previousDepthRatio * (1.0f + kReprojectionDepthTolerance);
  const int2 centerTexel = int2(floor(previousPosition));
  const int2 maxTexel = int2(resolution) - 1;
  float varianceSum = 0.0f;
  uint varianceCount = 0u;

  [unroll]
  for (int y = -1; y <= 1; ++y)
  {
    [unroll]
    for (int x = -1; x <= 1; ++x)
    {
      const int2 texelCoordinate = clamp(centerTexel + 3 * int2(x, y), int2(0, 0), maxTexel);
      const float previousLinearViewZ = loadHistoryLinearViewZ(texelCoordinate);
      const float tapLinearViewZ = abs(previousLinearViewZ);
      if (previousLinearViewZ == cb.primaryDirectNrd.missLinearViewZ || tapLinearViewZ < minLinearViewZ || tapLinearViewZ > maxLinearViewZ)
      {
        continue;
      }

      const float variance = sanitize(unpackTemporalVarianceMapTexel(VarianceAndAverageHistory[calculateHistoryTexel(texelCoordinate)]).variance, 0.0f);
      if (variance > 0.0f)
      {
        varianceSum += variance;
        varianceCount++;
      }
    }
  }

  if (varianceCount == 0u)
  {
    return 1.0f;
  }

  const float meanVariance = varianceSum / float(varianceCount);
  const float fullRateStdDev = sqrt(meanVariance * max(samplingRate, 1.0f / 255.0f));
  return saturate((fullRateStdDev - args.aliasingMinStdDev) / (args.aliasingFullStdDev - args.aliasingMinStdDev));
}

// Returns the signal with the aliasing term added and the signal of thin geometry held, and their parts for the debug view.
// isSubpixelFeature comes from the width test on this frame's or last frame's guide, so the border of an ordinary silhouette,
// whose whole column flips when the jitter crosses it, earns no aliasing term.
// A wider feature has pixels that hit it on every jitter offset, so Ray Reconstruction resolves it and it earns no aliasing term either.
// canHold is false where the pixel's statistics restarted. Its importance then holds a reveal's weight or another surface's signal.
// canRefreshHold is false where a thin feature does not refresh the hold. See thinGeometryHoldRequiresBothFrames.
float applyThinGeometryTerms(
  uint2 pixelPos, uint2 resolution, float signal, float linearViewZ, bool isMiss, float2 previousPosition,
  bool hasGuideHistory, bool canHold, bool isSubpixelFeature, bool canRefreshHold, float surfaceVisibility, float samplingRate, SparseRenderingArgs args,
  out float3 debugTerms)
{
  debugTerms = float3(0.0f);

  // The aliasing term is part of the signal, so the hold below keeps it rather than adding it up frame after frame.
  // It does not read the pixel's own history, so a disocclusion at the pixel does not stop it.
  bool hasNearbySwitch = false;
  if (args.aliasingWeight > 0.0f && hasGuideHistory && isSubpixelFeature)
  {
    float previousDepthRatio = 1.0f;
    if (!isMiss)
    {
      previousDepthRatio = calculateExpectedPreviousLinearViewZ(cb.camera, pixelPos, linearViewZ) / max(abs(linearViewZ), 1.0e-6f);
    }

    float nearestLinearViewZ;
    float farthestLinearViewZ;
    const float aliasingFactor = calculateAliasingFactor(
      pixelPos, resolution, previousPosition, previousDepthRatio, hasNearbySwitch, nearestLinearViewZ, farthestLinearViewZ);
    float aliasingTerm = args.aliasingWeight * aliasingFactor;
    if (args.aliasingFullStdDev > 0.0f && aliasingTerm > 0.0f)
    {
      aliasingTerm *= calculateAliasingVarianceGate(
        previousPosition, resolution, nearestLinearViewZ, farthestLinearViewZ, previousDepthRatio, samplingRate, args);
    }

    if (args.importanceArgs.useNoiselessShare)
    {
      aliasingTerm *= surfaceVisibility;
    }

    signal += aliasingTerm;
    debugTerms.x = aliasingTerm;
  }

  if (args.thinGeometryHoldDecay <= 0.0f)
  {
    return signal;
  }

  // The frames left count down at the pixel, so a feature that misses it on several frames in a row is still held.
  uint holdFrames = 0u;
  if (hasGuideHistory)
  {
    holdFrames = ThinGeometryHold[calculateHistoryTexel(int2(pixelPos))];
    if (canRefreshHold && (isSubpixelFeature || hasNearbySwitch))
    {
      holdFrames = args.thinGeometryHoldFrames;
    }
    else if (holdFrames > 0u)
    {
      holdFrames--;
    }
  }

  storeHistory(ThinGeometryHold, pixelPos, holdFrames);
  debugTerms.z = float(holdFrames) / float(max(args.thinGeometryHoldFrames, 1u));

  // The jitter moves a thin occluder's hits between surfaces, so its signal decays from last frame's rather than dropping on the frames it misses.
  // The importance pass already moved last frame's signal with the motion, so the hold follows the occluder while the camera moves.
  // A sky or unsampled marker is negative, so it holds nothing.
  if (holdFrames > 0u && canHold)
  {
    const float heldSignal = max(Importance[calculateImportanceTexel(pixelPos, args)], 0.0f) * args.thinGeometryHoldDecay;
    if (heldSignal > signal)
    {
      debugTerms.y = heldSignal;
      signal = heldSignal;
    }
  }

  return signal;
}

// Returns the pixel space position on last frame's screen that a pixel's history is read at.
float2 calculateHistoryPosition(uint2 pixelPos, SparseRenderingArgs args)
{
  float2 previousPosition = float2(pixelPos) + float2(0.5f, 0.5f);
  if (args.useTemporalVarianceMotionVectors)
  {
    previousPosition += ScreenSpaceMotion[pixelPos];
  }

  return previousPosition;
}

// Returns the index of the block's first pixel, in reading order, that is on screen and not a primary miss.
// Returns kNoBlockRepresentative when there is none.
uint findBlockRepresentative(uint2 blockOrigin, uint2 resolution)
{
  [unroll]
  for (uint i = 0u; i < getBlockPixelCount(); ++i)
  {
    const uint2 pixel = calculateBlockPixel(blockOrigin, i);
    if (all(pixel < resolution) &&
        s_guideLinearViewZ[calculateNearTileIndex(blockOrigin, int2(pixel))] != cb.primaryDirectNrd.missLinearViewZ)
    {
      return i;
    }
  }

  return kNoBlockRepresentative;
}

// Holds the terms that the pixels of a block share. See evaluateBlockTerms.
struct BlockTerms
{
  uint representative;
  float representativeLinearViewZ;
  // Holds the shadow edge term at the representative, before its own history and visibility apply.
  float shadowEdge;
  // These hold the representative's steps in the linear direct illuminance and the reflected direct luminance. See calculateShadowEdgeVisibility.
  float shadowEdgeIlluminanceStep;
  float shadowEdgeReflectedLuminanceStep;
  // Holds kUnevaluatedRevealEstimate where the representative's surface likely holds enough direct illuminance samples.
  float revealEstimate;
  // These hold the depth and depth source that the representative's reveal estimate taps compared. See loadDirectLightLinearViewZ.
  float directLightLinearViewZ;
  bool directLightMatchesWorldPosition;
  bool hasSamplingRateChange;
  float nearbyNoiselessLuminance;
  float steepestNoiselessStep;
};

// Returns the terms that the pixels of a 2x2 block share: the shadow edge term and the reveal estimate at the block's representative pixel,
// and the sampling rate change test and the noiseless neighborhood at its first pixel.
// Their taps sit up to a pixel from where each pixel's own would, which their reach of 2 to 6 pixels absorbs.
// Where the block's quad of lanes evaluates them together, every lane must call it,
// including those past the screen's edge, and every branch below depends only on the block.
// The reveal estimate is evaluated only where the representative's history held few samples or another surface.
// Elsewhere the pixels that still need one evaluate their own.
// Where each pixel is a block of its own, it returns only the representative,
// and main evaluates the other terms where it reads them. See calculateShadowEdgeImportance.
BlockTerms evaluateBlockTerms(uint2 pixelPos, uint2 resolution, SparseRenderingArgs args)
{
  const uint quadLane = calculateBlockPixelIndex(pixelPos);
  const uint2 blockOrigin = calculateBlockOrigin(pixelPos);
  const bool isBlockOnScreen = all(blockOrigin < resolution);

  BlockTerms terms;
  terms.representative = findBlockRepresentative(blockOrigin, resolution);
  terms.representativeLinearViewZ = 0.0f;
  terms.shadowEdge = 0.0f;
  terms.shadowEdgeIlluminanceStep = 0.0f;
  terms.shadowEdgeReflectedLuminanceStep = 0.0f;
  terms.revealEstimate = kUnevaluatedRevealEstimate;
  terms.directLightLinearViewZ = 0.0f;
  terms.directLightMatchesWorldPosition = false;
  terms.hasSamplingRateChange = false;
  terms.nearbyNoiselessLuminance = 0.0f;
  terms.steepestNoiselessStep = 0.0f;

#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (usesPixelBlocks())
  {
    return terms;
  }
#endif

  if (args.importanceArgs.skipRateChanges && isBlockOnScreen)
  {
    terms.hasSamplingRateChange =
      hasBlockSamplingRateChanged(quadLane, blockOrigin, calculateHistoryPosition(blockOrigin, args), resolution, args);
  }

  if (args.importanceArgs.useNoiselessShare && isBlockOnScreen)
  {
    terms.nearbyNoiselessLuminance = loadBlockNearbyNoiselessLuminance(quadLane, blockOrigin);
    terms.steepestNoiselessStep = calculateBlockSteepestNoiselessStep(quadLane, blockOrigin);
  }

  const bool usesDirectIlluminance = args.shadowEdgeWeight > 0.0f || args.revealEstimateWeight > 0.0f;
  if (!usesDirectIlluminance || terms.representative == kNoBlockRepresentative)
  {
    return terms;
  }

  const uint2 representativePixel = calculateBlockPixel(blockOrigin, terms.representative);
  terms.representativeLinearViewZ = s_guideLinearViewZ[calculateNearTileIndex(blockOrigin, int2(representativePixel))];
  const float2 previousPosition = calculateHistoryPosition(representativePixel, args);
  const float expectedPreviousLinearViewZ =
    calculateExpectedPreviousLinearViewZ(cb.camera, representativePixel, terms.representativeLinearViewZ);
  const bool canUseHistory = !args.resetTemporalVarianceAccumulation &&
    all(previousPosition >= float2(0.0f)) && all(previousPosition <= float2(resolution));
  const DirectLightHistoryOrigin origin = loadDirectLightHistoryOrigin(
    representativePixel, resolution, terms.representativeLinearViewZ, previousPosition, expectedPreviousLinearViewZ, canUseHistory,
    false, 0u, args);
  if (origin.isMiss)
  {
    return terms;
  }

  if (args.shadowEdgeWeight > 0.0f)
  {
    terms.shadowEdge = calculateBlockShadowEdgeImportance(
      quadLane, resolution, origin, args, terms.shadowEdgeIlluminanceStep, terms.shadowEdgeReflectedLuminanceStep);
  }

  if (args.revealEstimateWeight > 0.0f && hasDirectLightSurfaceIlluminance(int2(representativePixel), origin.matchesWorldPosition))
  {
    const int2 previousTexel = calculateNearestTexel(origin.previousPosition, resolution);
    const bool mayHoldFewSamples =
      !origin.canUseHistory ||
      DirectIlluminanceHistory[calculateHistoryTexel(previousTexel)].y < kRevealHandoffSamples + 1.0f ||
      !matchesDirectLightHistoryTap(previousTexel, origin);
    if (mayHoldFewSamples)
    {
      terms.directLightLinearViewZ = origin.linearViewZ;
      terms.directLightMatchesWorldPosition = origin.matchesWorldPosition;
      terms.revealEstimate = calculateBlockRevealEstimateImportance(
        quadLane, representativePixel, resolution, origin.linearViewZ, origin.matchesWorldPosition, args);
    }
  }

  return terms;
}

// These return a pixel's terms from its block's terms.
// Where each pixel is a block of its own, they evaluate the terms at the pixel instead, and only where main needs them,
// which costs less than evaluating all of them.
float loadNearbyNoiselessLuminance(BlockTerms terms, uint2 pixelPos)
{
#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (usesPixelBlocks())
  {
    return loadBlockNearbyNoiselessLuminance(0u, pixelPos);
  }
#endif

  return terms.nearbyNoiselessLuminance;
}

float calculateSteepestNoiselessStep(BlockTerms terms, uint2 pixelPos)
{
#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (usesPixelBlocks())
  {
    return calculatePixelSteepestNoiselessStep(pixelPos);
  }
#endif

  return terms.steepestNoiselessStep;
}

bool hasSamplingRateChanged(BlockTerms terms, uint2 pixelPos, float2 previousPosition, uint2 resolution, SparseRenderingArgs args)
{
#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (usesPixelBlocks())
  {
    return hasBlockSamplingRateChanged(0u, pixelPos, previousPosition, resolution, args);
  }
#endif

  return terms.hasSamplingRateChange;
}

float calculateShadowEdgeImportance(
  BlockTerms terms, uint2 resolution, DirectLightHistoryOrigin origin, SparseRenderingArgs args,
  out float illuminanceStep, out float reflectedLuminanceStep)
{
#if !TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  if (usesPixelBlocks())
  {
    return calculateBlockShadowEdgeImportance(0u, resolution, origin, args, illuminanceStep, reflectedLuminanceStep);
  }
#endif

  illuminanceStep = terms.shadowEdgeIlluminanceStep;
  reflectedLuminanceStep = terms.shadowEdgeReflectedLuminanceStep;
  return terms.shadowEdge;
}

[shader("compute")]
[numthreads(kThreadGroupWidth, kThreadGroupHeight, 1)]
void main(uint3 groupId : SV_GroupID, uint groupIndex : SV_GroupIndex)
{
  const uint2 resolution = cb.camera.resolution;
  const SparseRenderingArgs args = cb.sparseRenderingArgs;
  uint2 pixelPos = calculatePixelPos(groupId.xy, groupIndex);
  loadTiles(groupId.xy, groupIndex, resolution, args);
  const BlockTerms blockTerms = evaluateBlockTerms(pixelPos, resolution, args);
#if TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  // The representative is evaluated for its whole block, and the first pixel for a block without one.
  if (blockTerms.representative != kNoBlockRepresentative)
  {
    pixelPos = calculateBlockPixel(pixelPos, blockTerms.representative);
  }
#endif
  if (any(pixelPos >= resolution))
  {
    return;
  }

  // The representative writes its block's texel of the shadow edge map, and the first pixel writes a block without one.
  const uint blockPixelIndex = calculateBlockPixelIndex(pixelPos);
  const bool writesBlockShadowEdge = args.shadowEdgeWeight > 0.0f && blockTerms.representative == blockPixelIndex;
  if (args.shadowEdgeWeight > 0.0f && blockTerms.representative == kNoBlockRepresentative && blockPixelIndex == 0u)
  {
    ShadowEdgeOutput[calculateImportanceTexel(pixelPos, args)] = float2(0.0f, 0.0f);
  }

  // A non-finite radiance would make delta, and from it the variance, non-finite for good: the bilinear history read
  // below then bleeds it into the neighbouring pixels a little further every frame.
  const float postRrLuminance = max(sanitize(loadTilePostRrLuminance(calculateNearTileIndex(pixelPos, int2(pixelPos))), 0.0f), 0.0f);

  const float linearViewZ = s_guideLinearViewZ[calculateNearTileIndex(pixelPos, int2(pixelPos))];
  const bool isMiss = linearViewZ == cb.primaryDirectNrd.missLinearViewZ;

  // Next frame's disocclusion tests compare each pixel's own depth, so every pixel of a block keeps its own farthest depth.
#if TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  [unroll]
  for (uint i = 0u; i < 4u; ++i)
  {
    const uint2 pixel = calculateResultPixel(pixelPos, i);
    if (all(pixel < resolution))
    {
      updateFarthestLinearViewZ(pixel, s_guideLinearViewZ[calculateNearTileIndex(pixel, int2(pixel))], args);
    }
  }
#else
  updateFarthestLinearViewZ(pixelPos, linearViewZ, args);
#endif

  // The history then tracks the primary surface's own signal: the post-RR luminance without what composite renders at every pixel,
  // such as emission and dense sky, divided by the transmittance of the layers in front of the surface.
  // So the layers' animation, such as a ray portal ring's, does not read as lighting change.
  // The noiseless share then weights the signal by how much of the pixel the surface accounts for.
  // Both inputs come from the jittered samples, so they are read from the sample closest to the pixel center, where the post-RR image is read.
  float surfaceLuminance = postRrLuminance;
  float noiselessShare = 0.0f;
  float noiselessSpillShare = 0.0f;
  float layerTransmittance = 1.0f;
  if (args.importanceArgs.useNoiselessShare)
  {
    const int2 dejitteredTexel = calculateDejitteredTexel(pixelPos, resolution);
    const float noiselessLuminance = all(abs(dejitteredTexel - int2(pixelPos)) <= kNoiselessTileBorder)
      ? s_noiselessLuminance[calculateNoiselessTileIndex(pixelPos, dejitteredTexel)]
      : max(sanitize(NoiselessLuminance[dejitteredTexel], 0.0f), 0.0f);
    layerTransmittance = sanitize(LayerTransmittance[dejitteredTexel], 1.0f);
    const float sampledLuminance = max(postRrLuminance - noiselessLuminance, 0.0f);
    if ((args.importanceArgs.useNoiselessShare & SPARSE_RENDERING_NOISELESS_DEBUG_NO_STRIPPING) == 0)
    {
      surfaceLuminance = sampledLuminance / max(layerTransmittance, kMinLayerTransmittance);
    }

    // Ray Reconstruction spreads noiseless content, such as an animated ray portal glow, a few pixels past where composite renders it,
    // and the stripping finds nothing to remove there. The spill share therefore counts how far the brightest noiseless luminance within six pixels
    // of the block exceeds the pixel's own, so content spread evenly over the area, such as volumetric in-scatter, does not mark dark pixels as near noiseless content.
    // Only the variance cap uses it. The visibility weight uses the pixel's own share, so a surface the content does not cover keeps its weight.
    if (postRrLuminance > 0.0f)
    {
      noiselessShare = 1.0f - sampledLuminance / postRrLuminance;
      const float noiselessSpill = max(loadNearbyNoiselessLuminance(blockTerms, pixelPos) - noiselessLuminance, 0.0f);
      noiselessSpillShare = saturate(noiselessSpill / postRrLuminance);
    }
  }

  const float luminance = sanitize(luminanceToCieLabL(surfaceLuminance), 0.0f);

  // Reads the history at the previous pixel, or at the same pixel as Falcor's kUseMotionVectors == false.
  // Remix screen-space motion is already a pixel offset, unlike Falcor's UV motion.
  TemporalVarianceMapTexel history;
  bool hasHistory = true;
  bool restartStatistics = false;
  bool usedAllTaps = false;
  bool hasHistoryMatchMask = false;
  uint historyMatchMask = 0u;
  float2 historyAverageRange = float2(0.0f, 0.0f);
  const float2 previousPosition = calculateHistoryPosition(pixelPos, args);
  float2 historyMatchedPosition = previousPosition;
  // A primary miss has no depth to test, and the sky's history needs no separation.
  float expectedPreviousLinearViewZ = 0.0f;
  if (!isMiss)
  {
    expectedPreviousLinearViewZ = calculateExpectedPreviousLinearViewZ(cb.camera, pixelPos, linearViewZ);
  }

  if (args.useTemporalVarianceMotionVectors)
  {
    hasHistory = all(previousPosition >= float2(0.0f)) && all(previousPosition <= float2(resolution));
    if (hasHistory)
    {
      history = loadBilinearHistory(
        previousPosition, resolution, !isMiss, expectedPreviousLinearViewZ, restartStatistics, usedAllTaps, historyAverageRange,
        historyMatchMask, historyMatchedPosition);
      hasHistoryMatchMask = !isMiss;
    }
  }
  else
  {
    history = unpackTemporalVarianceMapTexel(VarianceAndAverageHistory[calculateHistoryTexel(int2(pixelPos))]);
    historyAverageRange = float2(history.average, history.average);
  }

  // A thin occluder narrower than a pixel shows in the guide on some jitter offsets only, so last frame's guide is tested too.
  // A subpixel feature is also a thin feature, so its width test runs only where the thin one passed.
  bool isThinFeature = false;
  bool isSubpixelFeature = false;
  // A single frame's pass, such as a jitter catching a notch in a wide silhouette, does not refresh the hold while the hold requires both frames.
  bool canRefreshHold = !args.thinGeometryHoldRequiresBothFrames;
  if (args.thinGeometryWeight > 0.0f || args.aliasingWeight > 0.0f)
  {
    const bool isThinNow = isThinGeometry(GuideLinearViewZ, int2(pixelPos), resolution, kThinGeometryReach, args.thinGeometryRequiresRun);
    const bool isSubpixelNow = args.aliasingWeight > 0.0f && isThinNow &&
                               isThinGeometry(GuideLinearViewZ, int2(pixelPos), resolution, kSubpixelGeometryReach, args.thinGeometryRequiresRun);
    bool wasThin = false;
    bool wasSubpixel = false;
    if ((!isSubpixelNow || args.thinGeometryHoldRequiresBothFrames) && hasHistory)
    {
      const int2 previousPixel = clamp(int2(floor(previousPosition)), int2(0, 0), int2(resolution) - 1);
      wasThin = isThinGeometry(PreviousGuideLinearViewZ, previousPixel, resolution, kThinGeometryReach, args.thinGeometryRequiresRun);
      wasSubpixel = args.aliasingWeight > 0.0f && wasThin &&
                    isThinGeometry(PreviousGuideLinearViewZ, previousPixel, resolution, kSubpixelGeometryReach, args.thinGeometryRequiresRun);
    }

    isThinFeature = isThinNow || wasThin;
    isSubpixelFeature = isSubpixelNow || wasSubpixel;
    if (isThinFeature && !tracksThinFeatures(pixelPos, args))
    {
      isThinFeature = false;
      isSubpixelFeature = false;
    }

    if (args.thinGeometryHoldRequiresBothFrames)
    {
      canRefreshHold = isSubpixelNow && wasSubpixel;
    }
  }

  // The thin geometry weight only scales the variance term. The coverage fill, the aliasing term and the hold follow isSubpixelFeature.
  const bool isThin = args.thinGeometryWeight > 0.0f && isThinFeature;

  // A surface the previous frame did not see has no history to blend with, as in Falcor's SA.py.
  bool resetHistory = args.resetTemporalVarianceAccumulation || !hasHistory;
  if (args.useTemporalVarianceDisocclusion && Disocclusion[pixelPos] > 0.5f)
  {
    resetHistory = true;
  }

  // Ray Reconstruction settles over several frames after the sampling rate around a pixel changes, so a change starts a hold for all of them.
  uint rateChangeHoldFrames = 0u;
  if (!resetHistory && history.rateChangeHoldFrames)
  {
    rateChangeHoldFrames = history.rateChangeHoldFrames - 1u;
  }

  // A rate that creeps in steps below the threshold is caught against the rate at the last snapshot.
  const float currentSamplingRate = loadPixelSamplingRate(pixelPos, int2(pixelPos), resolution, args);
  const bool hasRateDriftedSinceSnapshot =
    !resetHistory && !restartStatistics && isSamplingRateChange(currentSamplingRate, history.snapshotSamplingRate);
  if (args.importanceArgs.skipRateChanges &&
      (hasRateDriftedSinceSnapshot || hasSamplingRateChanged(blockTerms, pixelPos, previousPosition, resolution, args)))
  {
    rateChangeHoldFrames = args.importanceArgs.rateChangeHoldFrames;
  }

  // A restarted history holds this frame's L*, which is a sampled value only when the pixel is active.
  const bool isActive = isActivePixelFromMask(ActivePixelMask, pixelPos);
  float frameDifference = 0.0f;
  float nearNoiselessWeight = 0.0f;
  float3 varianceUpdateColor = kVarianceUpdateResetColor;
  float emittedSurpriseRatio = 0.0f;

  TemporalVarianceMapTexel texel;
  if (resetHistory)
  {
    texel.average = luminance;
    texel.variance = 0.0f;
    texel.historyLength = 1u;
    texel.snapshotSamplingRate = currentSamplingRate;
    texel.noiselessShare = noiselessShare;
    texel.hasActiveSample = isActive;
  }
  else if (restartStatistics)
  {
    texel.average = luminance;
    texel.variance = 0.0f;
    texel.historyLength = advanceTemporalVarianceMapHistoryLength(history.historyLength, cb.frameIdx);
    texel.noiselessShare = noiselessShare;
    texel.hasActiveSample = isActive;
    texel.snapshotSamplingRate = currentSamplingRate;
    varianceUpdateColor = kVarianceUpdateRestartedColor;

    // A sliver revealed next to a silhouette is too narrow for the disocclusion test, so its age restarts as at a disocclusion.
    if (args.restartAgeWithStatistics)
    {
      texel.historyLength = 1u;
    }
  }
  else
  {
    // While the history holds fewer than 1 / weight frames, the weight is 1 / (frames held),
    // so the variance is the exact running variance rather than an estimate that starts biased toward 0.
    texel.historyLength = advanceTemporalVarianceMapHistoryLength(history.historyLength, cb.frameIdx);
    const uint historyFrames = calculateTemporalVarianceMapHistoryFrames(texel.historyLength);
    const float temporalWeight = max(args.temporalVarianceBlendFactor, 1.0f / float(historyFrames));

    const float previousAverage = sanitize(history.average, luminance);
    const float previousVariance = sanitize(history.variance, 0.0f);
    const float delta = luminance - previousAverage;

    // With successive differences the average holds a snapshot of the L* of an active frame, and half the squared change
    // since the snapshot estimates the variance. White noise gives the same variance as the moving average does,
    // but a trend adds to it only over the lag, so a convergence or a rate change does not keep it raised.
    // Refreshing the snapshot every differenceLagFrames frames rather than every active frame lets the change span longer lags,
    // so Ray Reconstruction's slow boiling, which barely changes from one frame to the next, registers too.
    // Ray Reconstruction's output differs between frames that sampled a pixel and frames that reconstructed it,
    // so comparing across that switch would read the pixel's own activity as noise, and the importance would sustain itself.
    // An inactive frame therefore leaves the average and the variance as they are.
    // The first active frame after a restart has only a reconstructed value to compare with, so it only stores its own.
    float sampledVariance = (1.0f - temporalWeight) * (previousVariance + temporalWeight * delta * delta);
    float surpriseRatio = 0.0f;
    bool isCountedFrame = false;

    // A shift resamples the snapshot from its neighbors, and Ray Reconstruction smears a shifted image and re-sharpens it after.
    // A snapshot that a shift passed over while the pixel was inactive is therefore dropped, so its next active frame only stores.
    // A shifted active frame refreshes the snapshot, so continuous motion compares consecutive active frames, unless countShiftedFrames is off.
    // On the first frame of a camera move, every snapshot predates the shift, so no active frame compares with it.
    const bool isShifted = args.dropShiftedSnapshots &&
                           (args.isCameraSettling || any(abs(ScreenSpaceMotion[pixelPos]) >= kStaticMotionPixels));
    const bool hasComparableSnapshot = history.hasActiveSample &&
                                       !(args.dropShiftedSnapshots && args.hasCameraStartedMoving) &&
                                       !(isShifted && !args.countShiftedFrames);
    texel.hasActiveSample = isActive || (history.hasActiveSample && !isShifted);
    texel.snapshotSamplingRate = history.snapshotSamplingRate;
    frameDifference = abs(delta);
    varianceUpdateColor = kVarianceUpdateCountedColor;
    if (!args.importanceArgs.useSuccessiveDifferences)
    {
      texel.average = previousAverage + temporalWeight * delta;
      texel.snapshotSamplingRate = currentSamplingRate;
    }
    else if (isActive && hasComparableSnapshot)
    {
      // Only active frames update the variance, so dividing the weight by the sampling rate keeps the convergence time the same at any rate.
      // The cap limits how much of the estimate a single update replaces at low rates.
      const float samplingRate = max(currentSamplingRate, 1.0f / 255.0f);

      // Ray Reconstruction's output shifts when the sampling density around the pixel changes, which is not noise.
      // Counting it would raise the importance and so the rate around the pixel, which spreads the shift outward.
      // A pixel that has not measured a variance yet, such as a revealed one, measures anyway. The age boost holds until it does,
      // and the boost's own rate change would otherwise keep the measurement off, so the boost would never end, or end with no variance.
      if (rateChangeHoldFrames && previousVariance > 0.0f)
      {
        texel.average = luminance;
        texel.snapshotSamplingRate = currentSamplingRate;
        sampledVariance = previousVariance;
        varianceUpdateColor = kVarianceUpdateRateChangeColor;
      }
      else
      {
        isCountedFrame = true;

        // A shifted pixel counts only its change beyond the range of the snapshots around its previous position,
        // because the snapshot's resampling and Ray Reconstruction's smearing of the moving image both stay within that range.
        float countedDelta = delta;
        if (isShifted)
        {
          countedDelta = sanitize(luminance - clamp(luminance, historyAverageRange.x, historyAverageRange.y), delta);
          frameDifference = abs(countedDelta);
        }

        const float rateScaledWeight = min(args.temporalVarianceBlendFactor / samplingRate, args.importanceArgs.maxRateScaledVarianceWeight);
        sampledVariance = lerp(previousVariance, 0.5f * countedDelta * countedDelta, max(temporalWeight, rateScaledWeight));
        surpriseRatio = 0.5f * countedDelta * countedDelta / max(previousVariance, kMinSurpriseVariance);
        if (args.settleRateAwareThresholds)
        {
          surpriseRatio = max(surpriseRatio - calculateSurpriseRatioOffset(samplingRate), 0.0f);
        }
        texel.average = previousAverage;
        if (isShifted || isSnapshotFrame(pixelPos, args.importanceArgs.differenceLagFrames, samplingRate))
        {
          texel.average = luminance;
          texel.snapshotSamplingRate = currentSamplingRate;
          varianceUpdateColor = kVarianceUpdateSnapshotColor;
        }
      }
    }
    else if (isActive)
    {
      texel.average = luminance;
      texel.snapshotSamplingRate = currentSamplingRate;
      sampledVariance = previousVariance;
      varianceUpdateColor = kVarianceUpdateFirstActiveColor;
    }
    else
    {
      texel.average = previousAverage;
      sampledVariance = previousVariance;
      varianceUpdateColor = kVarianceUpdateInactiveColor;
    }

    // Under noiseless content, such as a ray portal ring's glow, Ray Reconstruction's output lags this frame's noiseless luminance when it animates,
    // so the pixel's own change overstates the surface's. Near such content the variance is therefore at most that of the uncovered surface around it,
    // and the visibility weight then scales the signal down from there, so covering content only ever lowers the importance.
    // Next to a depth step or a sharp noiseless step the change is coverage rather than noise, so it does not enter the variance.
    // The variance blends toward its neighborhood's instead, so a thin edge takes that of the surfaces on either side.
    // While the history is younger than the disocclusion age boost, Ray Reconstruction is still converging on a revealed surface.
    // The age boost covers that time, so the convergence does not enter the variance either.
    texel.noiselessShare = lerp(sanitize(history.noiselessShare, noiselessShare), noiselessShare, temporalWeight);
    const bool useNoiselessGates = args.importanceArgs.useNoiselessShare &&
                                   (args.importanceArgs.useNoiselessShare & SPARSE_RENDERING_NOISELESS_DEBUG_NO_GATES) == 0;

    // A layer's content, such as a ray portal ring's glow, can animate, so even a faint share of it makes the pixel's own change untrustworthy.
    // Content with no layer, such as volumetric in-scatter, holds still, so a dark pixel in fog keeps measuring its own variance.
    const float coveredNoiselessShare = layerTransmittance < 1.0f ? kNearNoiselessShare : kCoveredNoiselessShare;
    const bool isNearNoiseless = useNoiselessGates &&
                                 (noiselessSpillShare > kNearNoiselessShare || noiselessShare > coveredNoiselessShare);

    // A subpixel feature measures its own change, because the pixels around it lie on depth edges too and have no variance of their own to fill it with.
    const bool isNearCoverageEdge =
      (!isSubpixelFeature && isNearDepthEdge(pixelPos)) ||
      (useNoiselessGates && calculateSteepestNoiselessStep(blockTerms, pixelPos) > kNoiselessEdgeShare * max(postRrLuminance, 1.0e-6f));
    const bool isConverging = !isSubpixelFeature && float(historyFrames - 1u) * args.importanceArgs.reprojection.rcpDisocclusionAgeFrames < 1.0f;
    if (isNearCoverageEdge)
    {
      texel.variance = lerp(previousVariance, loadNeighborhoodVariance(previousPosition, resolution), kCoverageFillWeight);
      varianceUpdateColor = kVarianceUpdateCoverageEdgeColor;
    }
    else if (isConverging)
    {
      texel.variance = (1.0f - temporalWeight) * previousVariance;
      varianceUpdateColor = kVarianceUpdateConvergingColor;
    }
    else
    {
      texel.variance = sampledVariance;

      // A pixel at a low rate measures rarely, so a strong change that a pixel around it measured last frame counts here too.
      float neighborSurpriseRatio = 0.0f;
      if (args.propagateSurprises && !isNearNoiseless && !isMiss)
      {
        float neighborVariance;
        neighborSurpriseRatio =
          loadNeighborSurpriseRatio(previousPosition, resolution, expectedPreviousLinearViewZ, currentSamplingRate, neighborVariance);
        if (neighborSurpriseRatio > args.importanceArgs.settleBackoffFactor)
        {
          texel.variance = max(texel.variance, lerp(texel.variance, neighborVariance, kPropagatedVarianceWeight));
        }
      }

      // Only a pixel's own changes propagate, so a surprise reaches no further than the pixels around the one that measured it.
      if (isCountedFrame && !isNearNoiseless)
      {
        emittedSurpriseRatio = surpriseRatio;
      }

      // Near noiseless content the pixel's own change is not trusted, so it cannot move the fade, which then counts every frame.
      const uint fadeFrames = args.importanceArgs.settleFadeFrames;
      if (fadeFrames && !isNearNoiseless)
      {
        // Successive differences test the restarts below on counted frames only, so past the age boost the fade advances on those frames only.
        // Each advances it by the frames it stands for, so the fade does not take 1 / rate times longer at low rates.
        // Noise is tested less often there, so a noisy low-rate region settles somewhat more readily.
        if (args.importanceArgs.useSuccessiveDifferences)
        {
          texel.historyLength = isCountedFrame
            ? advanceCountedHistoryLength(history.historyLength, pixelPos, currentSamplingRate)
            : history.historyLength;
        }

        // A change far beyond the measured variance means the region is no longer settled, so the fade restarts right after the age boost.
        // A smaller rise steps the fade back by a quarter, from no later than its end, so a region that settled long ago responds at once.
        const uint settledFrames = calculateDisocclusionAgeFrames(args) + 1u;
        const float fadeSurpriseRatio = max(surpriseRatio, neighborSurpriseRatio);
        if (fadeSurpriseRatio > args.importanceArgs.settleSurpriseFactor)
        {
          texel.historyLength = calculateTemporalVarianceMapHistoryLength(settledFrames);
          varianceUpdateColor = kVarianceUpdateSurpriseColor;
        }
        else if (fadeSurpriseRatio > args.importanceArgs.settleBackoffFactor)
        {
          const uint backoffFrames = fadeFrames / 4u;
          const uint fadeEndFrames = settledFrames + calculateEffectiveSettleFadeFrames(args);
          const uint currentFrames = min(calculateTemporalVarianceMapHistoryFrames(texel.historyLength), fadeEndFrames);
          const uint steppedBackFrames = max(currentFrames, settledFrames + backoffFrames) - backoffFrames;
          texel.historyLength = calculateTemporalVarianceMapHistoryLength(steppedBackFrames);
          varianceUpdateColor = kVarianceUpdateBackoffColor;
        }

        if (fadeSurpriseRatio > args.importanceArgs.settleBackoffFactor && neighborSurpriseRatio > surpriseRatio)
        {
          varianceUpdateColor = kVarianceUpdatePropagatedColor;
        }
      }
    }

    // The cap fades in over a range around each threshold rather than switching at it.
    // Volumetric in-scatter shifts cell by cell as the camera turns, so a share near a threshold would otherwise switch the cap in patches.
    if (useNoiselessGates)
    {
      nearNoiselessWeight = max(
        smoothstep(kNoiselessCapRampStart * kNearNoiselessShare, kNoiselessCapRampEnd * kNearNoiselessShare, noiselessSpillShare),
        smoothstep(kNoiselessCapRampStart * coveredNoiselessShare, kNoiselessCapRampEnd * coveredNoiselessShare, noiselessShare));
    }

    if (nearNoiselessWeight > 0.0f)
    {
      const float surfaceVariance = lerp(previousVariance, loadSurfaceVariance(previousPosition, resolution), kCoverageFillWeight);
      if (surfaceVariance < texel.variance)
      {
        const float uncappedVariance = texel.variance;
        texel.variance = lerp(texel.variance, surfaceVariance, nearNoiselessWeight);
        if (nearNoiselessWeight > 0.5f && texel.variance < (1.0f - kVarianceUpdateCoveredMinReduction) * uncappedVariance)
        {
          varianceUpdateColor = kVarianceUpdateCoveredColor;
        }
      }
    }
  }

  // The direct illuminance is accumulated wherever the surface stays visible, even where the variance history restarts.
  // A PSR pixel's illuminance belongs to whichever surface it integrated. See loadDirectLightHistoryOrigin and hasDirectLightSurfaceIlluminance.
  const bool usesDirectIlluminance = args.shadowEdgeWeight > 0.0f || args.revealEstimateWeight > 0.0f;
  bool hasDirectIlluminanceHistory = false;
  bool hasDirectLightSurface = false;
  bool tracksDirectIlluminance = false;
  DirectLightHistoryOrigin directLightOrigin;
  float2 accumulatedDirectIlluminance = float2(0.0f, 0.0f);
  if ((usesDirectIlluminance || args.shadowEdgeUsesReflectedLight) && !isMiss)
  {
    directLightOrigin = loadDirectLightHistoryOrigin(
      pixelPos, resolution, linearViewZ, historyMatchedPosition, expectedPreviousLinearViewZ, !resetHistory, hasHistoryMatchMask,
      historyMatchMask, args);
    hasDirectLightSurface = !directLightOrigin.isMiss;
    tracksDirectIlluminance =
      hasDirectLightSurface && hasDirectLightSurfaceIlluminance(int2(pixelPos), directLightOrigin.matchesWorldPosition);
  }

  if (usesDirectIlluminance)
  {
    float2 accumulatedShadingNormal = float2(0.0f);
    if (hasDirectLightSurface)
    {
      accumulatedDirectIlluminance = accumulateDirectIlluminance(
        pixelPos, resolution, directLightOrigin, isActive && tracksDirectIlluminance, args, hasDirectIlluminanceHistory,
        accumulatedShadingNormal);
    }

    float2 shadingNormal = float2(0.0f);
    if (hasDirectLightSurface && accumulatedDirectIlluminance.y > 0.0f)
    {
      shadingNormal = accumulatedShadingNormal;
    }

    // The normal belongs to this history texel's representative, including in the half resolution variant.
    storeHistory(AccumulatedDirectIlluminance, pixelPos, float4(accumulatedDirectIlluminance, shadingNormal));
  }

  if (args.shadowEdgeUsesReflectedLight)
  {
    float2 accumulatedDirectReflectedLuminance = float2(0.0f, 0.0f);
    if (hasDirectLightSurface)
    {
      accumulatedDirectReflectedLuminance =
        accumulateDirectReflectedLuminance(pixelPos, resolution, directLightOrigin, isActive && tracksDirectIlluminance);
    }

    storeHistory(AccumulatedDirectReflectedLuminance, pixelPos, accumulatedDirectReflectedLuminance);
  }

  // A pixel whose samples cannot change the image has no variance worth keeping, and storing it would feed its neighbors' coverage fill.
  const bool hasNoSampledSignal = hasNoSampledContribution(pixelPos, resolution, isMiss, args);
  if (hasNoSampledSignal)
  {
    texel.variance = 0.0f;
  }

  if (args.propagateSurprises)
  {
    float encodedSurpriseRatio = 0.0f;
    if (!hasNoSampledSignal)
    {
      encodedSurpriseRatio = encodeSurpriseRatio(emittedSurpriseRatio);
    }

    storeHistory(Surprise, pixelPos, encodedSurpriseRatio);
  }

  texel.rateChangeHoldFrames = rateChangeHoldFrames;
  storeHistory(AccumulatedVarianceAndAverage, pixelPos, packTemporalVarianceMapTexel(texel));
#if TEMPORAL_VARIANCE_MAP_HALF_RESOLUTION
  storeHistory(HistoryLinearViewZ, pixelPos, linearViewZ);
#endif

  TemporalVarianceMapDebugValues debugValues;
  debugValues.signalTerms = float3(0.0f);
  debugValues.varianceScale = 1.0f;
  debugValues.settleFactor = 1.0f;
  debugValues.directIlluminance = accumulatedDirectIlluminance;
  debugValues.thinGeometryTerms = float3(0.0f);
  debugValues.importanceSourcesColor = float3(0.0f);
  const float surfaceVisibility = calculateSurfaceVisibility(1.0f - texel.noiselessShare, layerTransmittance, args);
  debugValues.visibleSurfaceShare = surfaceVisibility;
  // The shares are scaled so that their thresholds for an uncovered surface show at half intensity.
  debugValues.noiselessTerms =
    float3(noiselessShare * (0.5f / kCoveredNoiselessShare), noiselessSpillShare * (0.5f / kNearNoiselessShare), nearNoiselessWeight);
  debugValues.layerTransmittance = layerTransmittance;
  debugValues.surfaceLightness = luminance * 0.01f;
  debugValues.frameDifference = frameDifference;
  debugValues.varianceUpdateColor = varianceUpdateColor;
  debugValues.historyStatusColor = kHistoryStatusMatchedColor;
  if (resetHistory)
  {
    debugValues.historyStatusColor = kHistoryStatusResetColor;
  }
  else if (restartStatistics)
  {
    debugValues.historyStatusColor = kHistoryStatusRestartedStatisticsColor;
  }
  else if (usedAllTaps)
  {
    debugValues.historyStatusColor = kHistoryStatusAllTapsColor;
  }

  // The aliasing term and the hold do not read the history's statistics, which matter only where samples change the image.
  const bool hasGuideHistory = hasHistory && !args.resetTemporalVarianceAccumulation;
  const bool canHold = !resetHistory && !restartStatistics;
  const float blockLinearViewZ = min(abs(linearViewZ), kMaxSmoothingDepth);

  if (hasNoSampledSignal)
  {
    if (writesBlockShadowEdge)
    {
      ShadowEdgeOutput[calculateImportanceTexel(pixelPos, args)] = float2(0.0f, blockLinearViewZ);
    }

    // The jitter lands the hits next to a thin occluder on the sky or an emitter on some frames,
    // so such a pixel still takes the occluder's terms rather than dropping to 0 on those frames.
    const float thinGeometrySignal = applyThinGeometryTerms(
      pixelPos, resolution, 0.f, linearViewZ, isMiss, previousPosition,
      hasGuideHistory, canHold, isSubpixelFeature, canRefreshHold, surfaceVisibility, currentSamplingRate, args, debugValues.thinGeometryTerms);

    float unsampledSignal = 0.0f;
    if (thinGeometrySignal > 0.0f)
    {
      unsampledSignal = finalizeImportance(thinGeometrySignal);
    }
    else if (args.smoothingSkipsUnsampled)
    {
      unsampledSignal = kUnsampledSignalImportance;
    }

    if (cb.debugView == DEBUG_VIEW_SPARSE_RENDERING_IMPORTANCE_SOURCES)
    {
      const float aliasingTerm = debugValues.thinGeometryTerms.x;
      float terms[kImportanceSourceCount] = {
        0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
        aliasingTerm,
        max(thinGeometrySignal - aliasingTerm, 0.0f),
        0.0f, 0.0f, 0.0f };
      addImportancePassSources(pixelPos, args, terms);
      debugValues.importanceSourcesColor = calculateImportanceSourcesColor(terms);
    }

    storeResult(SignalImportance, pixelPos, unsampledSignal);
    storeDebugViewResult(pixelPos, debugValues);
    return;
  }

  // These are the signal terms of next frame's importance, from this frame's data at this pixel.
  // The importance pass reprojects them with next frame's motion.
  float varianceScale = 1.0f;
  if (args.importanceArgs.specularWeight > 0.0f)
  {
    // Under PSR the primary surface is the reflected or transmitted one, so PSR pixels count as Falcor's delta mirrors.
    const float perceptualRoughness = PrimaryPerceptualRoughness[pixelPos];
    const bool isMirror = geometryFlagsReadFromGBuffer(int2(pixelPos), SharedFlags).performedAnyPSR();
    const float spec = calculateSpecularGuideLength(PrimarySpecularAlbedo[pixelPos].rgb, perceptualRoughness, args);
    varianceScale = calculateSpecularVarianceScale(args, spec, perceptualRoughness, isMirror);
  }

  if (isThin)
  {
    varianceScale *= 1.0f + args.thinGeometryWeight;
  }

  const float varianceStdDev = sqrt(abs(texel.variance));
  float varianceTerm = varianceStdDev * args.importanceArgs.temporalVarianceWeight * varianceScale;
  float ageTerm =
    calculateHistoryAgeImportance(args, calculateTemporalVarianceMapHistoryFrames(texel.historyLength), texel.variance > 0.0f);

  // The reveal estimate takes the age boost's place, and the temporal variance takes over from it as active samples arrive.
  // A surface with too few taps for the estimate keeps the age boost until it holds the samples.
  bool ageTermIsRevealEstimate = false;
  if (args.revealEstimateWeight > 0.0f && tracksDirectIlluminance)
  {
    const float handoff = saturate(max(accumulatedDirectIlluminance.y - 1.0f, 0.0f) / kRevealHandoffSamples);
    if (handoff >= 1.0f)
    {
      ageTerm = 0.0f;
    }
    else
    {
      // A pixel on another surface than the block's representative, or in a block that did not evaluate the estimate, evaluates its own.
      float revealTerm = blockTerms.revealEstimate;
      if (revealTerm == kUnevaluatedRevealEstimate ||
          blockTerms.directLightMatchesWorldPosition != directLightOrigin.matchesWorldPosition ||
          !matchesExpectedPreviousLinearViewZ(directLightOrigin.linearViewZ, blockTerms.directLightLinearViewZ))
      {
        revealTerm = calculateRevealEstimateImportance(
          pixelPos, resolution, directLightOrigin.linearViewZ, directLightOrigin.matchesWorldPosition, args);
      }

      if (revealTerm >= 0.0f)
      {
        varianceTerm *= handoff;
        ageTerm = revealTerm * (1.0f - handoff);
        ageTermIsRevealEstimate = true;
      }
    }
  }

  const float settleFactor = calculateSettleFactor(texel.historyLength, args);

  float residualTerm = 0.0f;
  if (args.importanceArgs.temporalResidualWeight > 0.0f)
  {
    const float albedoGradient = computeAlbedoSpatialGradient(pixelPos, resolution);
    const float colorGradient = computePostRrSpatialGradient(pixelPos, resolution);
    residualTerm = calculateTemporalResidualImportance(args, albedoGradient, colorGradient);
  }

  // The settle fade leaves the shadow edge term alone, so a boundary keeps its samples for as long as it stays visible.
  // The term is the block's, and only its representative's own history and visibility apply to the stored one.
  float shadowEdgeTerm = 0.0f;
  if (args.shadowEdgeWeight > 0.0f && hasDirectIlluminanceHistory)
  {
    float illuminanceStep;
    float reflectedLuminanceStep;
    shadowEdgeTerm = calculateShadowEdgeImportance(
      blockTerms, resolution, directLightOrigin, args, illuminanceStep, reflectedLuminanceStep);
    if (args.shadowEdgeFullVisibleContrast > 0.0f && shadowEdgeTerm > 0.0f)
    {
      shadowEdgeTerm *= calculateShadowEdgeVisibility(pixelPos, illuminanceStep, reflectedLuminanceStep, surfaceLuminance, args);
    }
  }

  float signal = (varianceTerm + residualTerm) * settleFactor + ageTerm;
  if (args.importanceArgs.useNoiselessShare)
  {
    signal *= surfaceVisibility;
    shadowEdgeTerm *= surfaceVisibility;
  }

  if (writesBlockShadowEdge)
  {
    ShadowEdgeOutput[calculateImportanceTexel(pixelPos, args)] = float2(finalizeImportance(shadowEdgeTerm), blockLinearViewZ);
  }
  
  const float psrRefractorTerm = calculatePsrRefractorImportance(pixelPos, resolution, args.importanceArgs);
  signal += psrRefractorTerm;
  const float signalBeforeThinGeometry = signal;
  signal = applyThinGeometryTerms(
    pixelPos, resolution, signal, linearViewZ, isMiss, previousPosition,
    hasGuideHistory, canHold, isSubpixelFeature, canRefreshHold, surfaceVisibility, currentSamplingRate, args, debugValues.thinGeometryTerms);

  storeResult(SignalImportance, pixelPos, finalizeImportance(signal));

  // Each term is taken as it reaches the importance, after the settle fade and the visible surface share.
  if (cb.debugView == DEBUG_VIEW_SPARSE_RENDERING_IMPORTANCE_SOURCES)
  {
    const float visibility = args.importanceArgs.useNoiselessShare ? surfaceVisibility : 1.0f;
    const float aliasingTerm = debugValues.thinGeometryTerms.x;
    const float heldTerm = max(signal - signalBeforeThinGeometry - aliasingTerm, 0.0f);
    float terms[kImportanceSourceCount] = {
      varianceTerm * settleFactor * visibility,
      residualTerm * settleFactor * visibility,
      ageTermIsRevealEstimate ? 0.0f : ageTerm * visibility,
      ageTermIsRevealEstimate ? ageTerm * visibility : 0.0f,
      shadowEdgeTerm,
      aliasingTerm,
      heldTerm,
      psrRefractorTerm,
      0.0f,
      0.0f };
    addImportancePassSources(pixelPos, args, terms);
    debugValues.importanceSourcesColor = calculateImportanceSourcesColor(terms);
  }

  debugValues.signalTerms = float3(varianceTerm, ageTerm, residualTerm);
  debugValues.varianceScale = varianceScale;
  debugValues.settleFactor = settleFactor;
  storeDebugViewResult(pixelPos, debugValues);
}
