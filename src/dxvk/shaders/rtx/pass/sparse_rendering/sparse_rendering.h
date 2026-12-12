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
#pragma once

#include "rtxdi/SparseNeighborSearchParameters.h"

enum class SparseRenderingMode : uint32_t {
  Off = 0,
  Uniform = 1,
  // Derives the per-pixel rates from a per-pixel importance map that is normalized so their average matches pixelSamplingRate.
  Importance = 2,
};

// Selects the [0,1) sample source used to threshold per-pixel sampling rates.
enum class PerPixelRateNoiseSource : uint32_t {
  WhiteNoise = 0,    //  wangHash ~ white-noise per-pixel hash.
  BlueNoise128x128x64x8 = 1, // 8 bit 128x128 blue-noise 64 frame length.
};

// The unstable thin feature texels hold the frames a pixel stays flagged in their low 7 bits.
#define UNSTABLE_THIN_FEATURE_HOLD_MASK 0x7Fu

// Holds a per-threadgroup reduction of the per-pixel importance signal.
// importance_reduction.comp.slang accumulates the sum and the sky pixel count atomically.
// clamping_sums.comp.slang adds the non-clamped count and the excess.
// active_pixel_sampling_rate.comp.slang consumes it for the rate normalization.
struct ImportanceReduction
{
  float sum;
  uint  nonClampedCount;
  float excessImportance;
  // Counts the sky pixels that take no samples. The rescale spreads the budget over the other pixels.
  uint  skyPixelCount;
};

// Counts the pixels the active pixel mask selects before compaction.
// It is filled only while rtx.sparseRendering.showSampleRateDebugInfo is on, and the host clears it each frame.
struct SampleRateDebugStats
{
  uint selectedCount;
  uint pad0;
  uint pad1;
  uint pad2;
};

// Drives the importance terms that boost pixels the previous frame did not see.
// The lean pass runs the disocclusion test, and the importance pass applies the weight.
// The age boost then fades out over the first frames of the temporal variance map's history.
struct SparseRenderingImportanceReprojectionArgs
{
  float disocclusionWeight;
  float disocclusionPixelMargin;
  float disocclusionAgeWeight;
  float rcpDisocclusionAgeFrames;
};

// Temporary debug bits in useNoiselessShare, above the bit that enables it. See temporalVarianceMap.noiselessDebugMode.
#define SPARSE_RENDERING_NOISELESS_DEBUG_NO_GATES     0x2u
#define SPARSE_RENDERING_NOISELESS_DEBUG_NO_STRIPPING 0x4u

struct SparseRenderingImportanceArgs
{
  SparseRenderingImportanceReprojectionArgs reprojection;
  // Holds 1 when the temporal variance map scales the signal by the share of the post-RR image that sampling renders.
  // Composite writes the noiseless luminance only while this is set.
  uint useNoiselessShare;
  // Holds 1 when the temporal variance map estimates the variance from changes between active frames. Its average then holds a snapshot of an active frame's L*.
  uint useSuccessiveDifferences;
  // Holds the upper limit of the variance update weight once successive differences divide it by the pixel's sampling rate.
  float maxRateScaledVarianceWeight;
  // Holds how many frames the disocclusion tests remember the farthest depth a static pixel saw. 0 disables the memory.
  uint disocclusionMemoryFrames;
  // Holds 1 when the camera's unjittered world-to-projection transform changed since last frame.
  uint isCameraMoving;
  // Holds how many frames apart the temporal variance map refreshes its snapshot under successive differences. 1 compares consecutive active frames.
  uint differenceLagFrames;
  // Holds the lowest share of the signal that a layer covering the primary surface can leave.
  float minSurfaceVisibility;
  // Falcor Classic ImportanceParams weights. 0 disables the term. Nested size is a
  // multiple of 16 so SparseRenderingArgs stays aligned on CPU and GPU.
  float temporalVarianceWeight;
  float specularWeight;
  float temporalResidualWeight;
  // Holds 1 when sky pixels take no samples, which needs the sky and the volumetrics at misses to be rendered densely.
  uint excludeSkyPixels;
  // Holds the frames over which a quiet region's variance and residual terms fade to settleMinFactor once the age boost ends.
  // 0 while the fade is off.
  uint settleFadeFrames;
  float settleMinFactor;
  // Holds how many times the variance half the squared change between active frames must exceed to restart the fade or to step it back.
  float settleSurpriseFactor;
  float settleBackoffFactor;

  // Holds 1 when successive differences skip a pixel's changes while Ray Reconstruction settles after a nearby sampling rate change.
  uint skipRateChanges;
  // Holds how far from the pixel, in pixels, a sampling rate change starts a hold.
  uint rateChangeReach;
  // Holds the frames a hold lasts, including the frame of the change.
  uint rateChangeHoldFrames;
  // Holds the additive importance of pixels that took both reflection and transmission PSR.
  float psrRefractorWeight;
  float psrRefractorTransmittanceRange;
};

// Note: ensure 16B alignment
struct SparseRenderingArgs
{
  // uint4 size
  RTXDI_SparseNeighborSearchParameters rtxdiSparseNeighborSearch;

  // The fields below serve Importance mode and the lean pass that feeds importance.
  SparseRenderingImportanceArgs importanceArgs;

  // ------------------------- Structs above this line, non structs below this line -----------------------------------

  // Every mode other than Off also compacts the GBuffer.
  // Compaction runs ahead of the GBuffer, active pixels store their GBuffer at their compacted slot,
  // and inactive pixels store only the per-pixel outputs.
  // Code that holds only a pixel coordinate reaches the compacted outputs through CompactedPixelIndices.
  SparseRenderingMode mode;
  PerPixelRateNoiseSource perPixelRateNoiseSource;
  // Holds the per-pixel rate in Uniform mode and the target average rate in Importance mode.
  float pixelSamplingRate;
  uint resampledNrcTrainingPaths;

  uint enableSparsePrimaryRayMissComposition;
  uint enableSparseVolumetricsPrimaryHit;
  uint enableSparseVolumetricsPrimaryMiss;
  uint enableLightIdentityResolution;

  // Dimensions of the active-pixel mask buffer in mask elements (ceil(resolution / blockSize)).
  uvec2 activePixelMaskExtent;
  // Holds the number of 64x64 Morton squares that fit across the compacted storage.
  uint compactedStorageSquaresPerRow;
  // Holds the number of usable compacted storage slots. Active pixels past it are clamped to inactive.
  uint compactedStorageCapacity;

  // These are the albedo guide settings of the prepare RR pass, which the compacted GBuffer applies itself.
  uint guideCombineSpecularAlbedo;
  float guideRoughnessDemodulationMultiplier;
  float guideRoughnessDemodulationOffset;
  uint resampledSharcUpdatePaths;

  uint enableSparseAwareAlphaBlendSearch;
  // Holds 1 when neighboring lean blocks sample different pixels in the same frame. See leanTracePixelCoordinate.
  uint leanJitterPerBlock;
  // These clamp the per-pixel rates of Importance mode.
  float minPerPixelSamplingRate;
  float maxPerPixelSamplingRate;

  // Holds float(extent.width) * float(extent.height), precomputed for the rescale arithmetic.
  float renderNumPixels;
  // Holds 1 when the reprojection history is valid this frame.
  // A value of 0 forces off all reprojection contributions.
  uint hasValidHistory;
  // Holds the exponent of the cosine that weights a shadow edge neighbor by the angle that separates it from the pixel's surface.
  // See calculateShadowEdgeCreaseWeight.
  float shadowEdgeCreaseExponent;
  // Holds 1 when the direct illuminance history accumulates the shading normal with the illuminance. See accumulateDirectIlluminance.
  uint shadowEdgeAveragesShadingNormal;

  // These drive temporal_variance_map.comp.slang.
  // The host picks the blend factor, and the history resets on camera cuts, option changes and out-of-bounds motion.
  float temporalVarianceBlendFactor;
  uint resetTemporalVarianceAccumulation;
  uint useTemporalVarianceMotionVectors;
  // Holds 1 when the map restarts its history at pixels the full GBuffer found disoccluded this frame.
  // The full GBuffer writes its full resolution disocclusion mask only while this is set.
  uint useTemporalVarianceDisocclusion;

  // Holds the most importance that a boundary in the direct illuminance accumulated before Ray Reconstruction adds, such as a thin shadow's edge.
  // 0 turns the term off, and the temporal variance map then reads and accumulates the illuminance only for revealEstimateWeight.
  float shadowEdgeWeight;
  // Holds the rings of neighbors, 1 pixel apart, that the shadow edge term compares a pixel with, which is how far it extends from a boundary.
  // The reveal estimate gathers the same rings.
  uint shadowEdgeRadius;
  // Holds 1 when the importance blurs leave out pixels whose samples cannot change the image, such as an emitter with no albedo.
  uint smoothingSkipsUnsampled;
  // Holds 1 when the importance blurs leave out taps at a different depth than the center. The importance pass then writes the depth.
  uint useDepthAwareSmoothing;

  // Holds 1 when a strong change that a pixel measures also counts at the pixels around it on the next frame.
  // The temporal variance map then writes and reads the surprise maps.
  uint propagateSurprises;
  // Holds 1 when the full GBuffer writes the guide linear view Z, which Importance mode and the unstable thin feature pass read.
  uint writeGuideLinearViewZ;
  // Holds the share of the 5x5 pixels around a pixel whose primary hit must have switched surfaces for it to count as an unstable thin feature.
  float unstableThinSwitchShare;
  // Holds the frames, including the frame it is found, during which a pixel keeps counting as an unstable thin feature.
  uint unstableThinHoldFrames;

  // Holds the share of adjacent pixel pairs around a pixel whose guide depths must differ for it to count as an unstable thin feature.
  float unstableThinMinStepDensity;
  // These hold the L* by which a shadow edge must change its surface's post-RR lightness to start counting and to reach its weight.
  // 0 in shadowEdgeFullVisibleContrast turns the scaling off. See calculateShadowEdgeVisibility.
  float shadowEdgeMinVisibleContrast;
  float shadowEdgeFullVisibleContrast;
  // Holds 1 when a pixel whose history no texel around its previous position held restarts its history age along with its statistics.
  uint restartAgeWithStatistics;

  // Holds 1 when the settle tests raise their thresholds with the pixel's sampling rate.
  uint settleRateAwareThresholds;
  // Holds 1 when a pixel whose history shifted while it was inactive drops its snapshot.
  uint dropShiftedSnapshots;
  // Holds 1 while the camera moves and for shiftSettleFrames frames after it stops. See dropShiftedSnapshots.
  uint isCameraSettling;
  // Holds 1 on the first frame that the camera moves after holding still.
  uint hasCameraStartedMoving;

  // Holds the share of a nearby signal peak that a pixel keeps per pixel of distance. 0 turns the falloff off.
  float signalFalloff;
  // Holds how much more than 1 the temporal variance term is scaled by on thin geometry, which then measures its own variance. 0 turns both off.
  float thinGeometryWeight;
  // Holds the share of its reprojected signal importance that a pixel next to a depth step keeps per frame. 0 turns the hold off.
  float thinGeometryHoldDecay;
  // Holds the signal importance that a pixel among densely packed depth steps gains, such as on a fence that aliases. 0 turns the term off.
  float aliasingWeight;

  // Holds the importance that the pixels flagged by last frame's unstable thin feature pass take at least. 0 turns the boost off.
  float importanceUnstableThinBoostWeight;
  // Holds the frames a pixel keeps holding the signal of thin geometry after it last found it, see thinGeometryHoldDecay.
  uint thinGeometryHoldFrames;
  // Holds 1 when the direct lighting pass writes the luminance of the direct light the primary surface reflects,
  // and the shadow edge visibility reads its accumulation instead of estimating it from the albedo. See calculateShadowEdgeVisibility.
  uint shadowEdgeUsesReflectedLight;
  uint rtxdiCompactedHistoryValid;

  // Holds 1 when the importance pass writes the reveal mask, and the blurs keep the disocclusion weight at revealed blocks.
  uint keepsRevealsInSmoothing;
  // Holds the most importance that the spread of the direct illuminance gives a surface with few samples of it, such as one just revealed.
  // 0 turns the estimate off. See calculateRevealEstimateImportance.
  float revealEstimateWeight;
  // Holds 1 when a shifted active pixel counts its change before refreshing its snapshot. See dropShiftedSnapshots.
  uint countShiftedFrames;
  // Bounds the separable Gaussian blur of the shadow edge importance to 64 pixels.
  uint shadowEdgeBlurRadius;

  // Holds log2 of the width of the square blocks that the lean pass traces one pixel of. See leanTracePixelCoordinate.
  uint leanBlockShift;
  // Holds log2 of the width of the square blocks that the importance images hold one texel of. See rtx.sparseRendering.importancePerBlock.
  uint importanceBlockShift;
  // Holds 1 when pixels whose first hit took transmission PSR count as thin features, for the aliasing term, the thin geometry hold and the unstable thin feature pass.
  uint thinFeaturesThroughTransmission;
  // Holds 1 when the rate passes read the blurred importance, which already includes the shadow edge term. See loadCombinedImportance.
  uint importanceIncludesShadowEdges;

  // Holds 1 when the lean pass's disocclusion test does not count last frame's depth at the surfaces a transmission path moved the guide through.
  uint leanRevealSkipsTransmittingSurface;
  // Holds 1 when PSR pixels feed the direct illuminance of the shadow edge term and the reveal estimate,
  // with its history following the surface the PSR path reached rather than RR's guides.
  uint directLightThroughPsr;
  // Holds log2 of the width of the square blocks that the temporal variance map's own histories hold one texel of. See calculateHistoryTexel.
  uint temporalVarianceMapHistoryShift;
  // These hold the standard deviations in L*, at a sampling rate of 1, at which the aliasing term starts to count and reaches its weight.
  // 0 in aliasingFullStdDev turns the gate off. See calculateAliasingVarianceGate.
  float aliasingMinStdDev;

  float aliasingFullStdDev;
  // Holds 1 when only a pixel that the width test finds thin on both this frame's and last frame's guide refreshes the thin geometry hold.
  uint thinGeometryHoldRequiresBothFrames;
  // Holds 1 when thin geometry must also continue along its length, so the narrowing corner of an opening does not count. See continuesThinRun.
  uint thinGeometryRequiresRun;
  // Holds 1 when the shadow edge term also tests last frame's world positions for creases and steps, which needs last frame's GBuffer image.
  // See gatherShadowEdgeNeighbors.
  uint shadowEdgeTestsPositions;
};

#ifdef __cplusplus
static_assert(sizeof(RTXDI_SparseNeighborSearchParameters) == 16);
static_assert(sizeof(SparseRenderingImportanceArgs) == 96);
static_assert(sizeof(SparseRenderingArgs) % 16 == 0);
static_assert(sizeof(SparseRenderingArgs) == 384);
static_assert(sizeof(ImportanceReduction) == 16);
#endif
