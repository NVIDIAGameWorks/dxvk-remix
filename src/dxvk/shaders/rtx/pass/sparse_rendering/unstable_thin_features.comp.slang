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

// Flags pixels on geometry about a pixel wide whose primary hits switch surfaces between frames, such as fences at grazing angles.
// Ray Reconstruction has too few neighbors there to filter the path-traced noise, so Importance mode raises their sampling rate.
// It runs after the full GBuffer, which writes this frame's guides at every pixel.

#include "rtx/pass/common_bindings.slangh"
#include "rtx/pass/sparse_rendering/unstable_thin_features_binding_indices.h"
#include "rtx/pass/sparse_rendering/thin_geometry.slangh"
#include "rtx/utility/debug_view_helpers.slangh"
#include "rtx/utility/geometry_flags.slangh"

// Inputs

// These hold this frame's and last frame's linear view Z of RR's guide surface, which the full GBuffer writes.
layout(binding = UNSTABLE_THIN_FEATURES_BINDING_GUIDE_LINEAR_VIEW_Z_INPUT)
Texture2D<float> GuideLinearViewZ;

layout(binding = UNSTABLE_THIN_FEATURES_BINDING_PREVIOUS_GUIDE_LINEAR_VIEW_Z_INPUT)
Texture2D<float> PreviousGuideLinearViewZ;

layout(binding = UNSTABLE_THIN_FEATURES_BINDING_SCREEN_SPACE_MOTION_INPUT)
Texture2D<float2> ScreenSpaceMotion;

layout(binding = UNSTABLE_THIN_FEATURES_BINDING_PREVIOUS_HOLD_INPUT)
Texture2D<uint> PreviousHold;

layout(binding = UNSTABLE_THIN_FEATURES_BINDING_SHARED_FLAGS_INPUT)
Texture2D<uint16_t> SharedFlags;

// Outputs

// Holds the frames each pixel keeps counting as an unstable thin feature.
layout(r8ui, binding = UNSTABLE_THIN_FEATURES_BINDING_HOLD_OUTPUT)
RWTexture2D<uint> Hold;

// Only geometry whose depth steps on both sides of a single pixel counts, so the border of anything 2 or more pixels wide does not.
static const int kUnstableThinFeatureReach = 1;

[shader("compute")]
[numthreads(UNSTABLE_THIN_FEATURES_THREADGROUP_SIZE_WIDTH, UNSTABLE_THIN_FEATURES_THREADGROUP_SIZE_HEIGHT, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID)
{
  const uint2 resolution = cb.camera.resolution;
  const uint2 pixelCoordinate = dispatchThreadId.xy;
  if (any(pixelCoordinate >= resolution))
  {
    return;
  }

  const SparseRenderingArgs args = cb.sparseRenderingArgs;
  const float linearViewZ = GuideLinearViewZ[pixelCoordinate];
  const bool isMiss = linearViewZ == cb.primaryDirectNrd.missLinearViewZ;

  const float2 previousPosition = float2(pixelCoordinate) + 0.5f + ScreenSpaceMotion[pixelCoordinate];
  const bool hasHistory = bool(args.hasValidHistory) &&
                          all(previousPosition >= float2(0.0f)) && all(previousPosition <= float2(resolution));

  // The jitter moves a thin feature's hits between pixels, so the hold follows the surface and keeps a pixel flagged on the frames it misses.
  uint holdFrames = 0u;
  bool isSeed = false;
  float switchShare = 0.0f;
  bool isThin = false;
  if (hasHistory)
  {
    const int2 previousPixel = clamp(int2(floor(previousPosition)), int2(0, 0), int2(resolution) - 1);
    holdFrames = PreviousHold[previousPixel] & UNSTABLE_THIN_FEATURE_HOLD_MASK;

    // A thin feature narrower than a pixel shows in the guide on some jitter offsets only, so last frame's guide is tested too.
    if (!isMiss)
    {
      isThin = isThinGeometry(GuideLinearViewZ, int2(pixelCoordinate), resolution, kUnstableThinFeatureReach, false) ||
               isThinGeometry(PreviousGuideLinearViewZ, previousPixel, resolution, kUnstableThinFeatureReach, false);

      // The switch share reads 50 taps, so it is computed only where it can seed a pixel.
      if (isThin)
      {
        const float previousDepthRatio = calculatePreviousDepthRatio(cb.camera, pixelCoordinate, linearViewZ, isMiss);
        switchShare = calculateSwitchShare(
          GuideLinearViewZ, PreviousGuideLinearViewZ, pixelCoordinate, resolution, previousPosition, previousDepthRatio);
      }

      isSeed = isThin && switchShare >= args.unstableThinSwitchShare;

      // RR's guides switch between glass and what lies behind it where the refraction crosses isRefractionDistorted's threshold, which mimics a thin feature.
      if (isSeed && !args.thinFeaturesThroughTransmission)
      {
        isSeed = !geometryFlagsReadFromGBuffer(int2(pixelCoordinate), SharedFlags).performPSTR;
      }

      // Where the background between a feature's pixels is wide, Ray Reconstruction finds enough of it to filter, so the pixel is not seeded there.
      if (isSeed && args.unstableThinMinStepDensity > 0.0f)
      {
        isSeed = calculateStepDensity(GuideLinearViewZ, int2(pixelCoordinate), resolution) >= args.unstableThinMinStepDensity;
      }
    }
  }

  if (isSeed)
  {
    holdFrames = args.unstableThinHoldFrames;
  }
  else if (holdFrames > 0u)
  {
    holdFrames--;
  }

  Hold[pixelCoordinate] = holdFrames;

  // Seeds show white, and held pixels fade out in green.
  if (cb.debugView == DEBUG_VIEW_SPARSE_RENDERING_UNSTABLE_THIN_FEATURES)
  {
    const float holdShare = float(holdFrames) / float(max(args.unstableThinHoldFrames, 1u));
    float3 color = float3(0.0f, holdShare, 0.0f);
    if (isSeed)
    {
      color = float3(1.0f, 1.0f, 1.0f);
    }

    storeInDebugView(pixelCoordinate, color);
  }
}
