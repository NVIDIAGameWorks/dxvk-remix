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

#define RAY_TRACING_PRIMARY_RAY
#define RESOLVE_OPACITY_LIGHTING_APPROXIMATION 1
#define OPAQUE_MATERIAL_USE_THIN_FILM 1
#define OPAQUE_MATERIAL_USE_POM 1

#include "rtx/pass/common_binding_indices.h"
#include "rtx/pass/common_bindings.slangh"
#include "rtx/pass/gbuffer/gbuffer_binding_indices.h"
#include "rtx/pass/gbuffer/gbuffer_bindings.slangh"
#include "rtx/algorithm/geometry_resolver_state.slangh"

#include "rtx/concept/camera/camera.slangh"
#include "rtx/algorithm/geometry_resolver.slangh"

float getTransmissionGuideViewZ(uint2 pixelCoordinate)
{
  const float2 uv = (float2(pixelCoordinate) + 0.5f) / float2(cb.camera.resolution);
  const float4 position = mul(cb.camera.projectionToViewJittered,
    float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), PrimaryDepthDLSSRR[pixelCoordinate], 1.0f));
  return position.z / position.w;
}

void classifyTransmissionGuideRoughness(uint2 pixelCoordinate)
{
  if (cb.debugView == DEBUG_VIEW_PSR_TRANSMISSION_GUIDE_PERCEPTUAL_ROUGHNESS)
  {
    storeInDebugView(pixelCoordinate, 0.0f);
  }

  if (!geometryResolverReadFlags(pixelCoordinate).performPSTR)
  {
    return;
  }

  const float3 normal = PrimaryWorldShadingNormalDLSSRR[pixelCoordinate].xyz;
  const float viewZ = getTransmissionGuideViewZ(pixelCoordinate);
  if (!all(isfinite(normal)) || !isfinite(viewZ))
  {
    return;
  }

  float normalDifferenceSquaredSum = 0.0f;
  const uint2 neighborMasks[2] = { uint2(1, 0), uint2(0, 1) };
  for (uint axis = 0; axis < 2; ++axis)
  {
    // Pair adjacent pixels as fine derivatives do in a 2x2 shading quad.
    const uint2 neighbor = pixelCoordinate ^ neighborMasks[axis];
    if (any(neighbor >= cb.camera.resolution))
    {
      continue;
    }

    if (!geometryResolverReadFlags(neighbor).performPSTR)
    {
      continue;
    }

    // Reject depth discontinuities before estimating variation along the surface.
    const float neighborViewZ = getTransmissionGuideViewZ(neighbor);
    if (!isfinite(neighborViewZ) || abs(neighborViewZ - viewZ) > 0.05f * abs(viewZ))
    {
      continue;
    }

    const float3 delta = PrimaryWorldShadingNormalDLSSRR[neighbor].xyz - normal;
    if (!all(isfinite(delta)))
    {
      continue;
    }

    // this is equivalent to dot(dndu, dndu) + dot(dndv, dndv) in the 2x2 shading quad.
    normalDifferenceSquaredSum += dot(delta, delta);
  }

  // Uses the conservative filter in Improved Geometric Specular Antialiasing [Tokuyoshi & Kaplanyan 2019], Listing 2.
  const float kScreenSpaceVariance = 0.25f;
  const float kKernelRoughnessClamp = 0.18f;
  const float variance = kScreenSpaceVariance * normalDifferenceSquaredSum;
  // this gives alpha^2 as per paper
  const float kernelRoughnessSquared = min(2.0f * variance, kKernelRoughnessClamp);
  // filteredRoughnessSquared = roughnessSquared + kernelRoughnessSquared, but roughnessSquared is zero for PSR surface
  const float perceptualRoughness = pow(kernelRoughnessSquared, 0.25f);
  if (cb.debugView == DEBUG_VIEW_PSR_TRANSMISSION_GUIDE_PERCEPTUAL_ROUGHNESS)
  {
    storeInDebugView(pixelCoordinate, perceptualRoughness);
  }

  if (perceptualRoughness > push.transmissionGuidePerceptualRoughnessThreshold)
  {
    markTransmissionPSRGuideRejected(pixelCoordinate);
  }
}

[shader("compute")]
[numthreads(16, 8, 1)]
void main(uint2 dispatchThreadId : SV_DispatchThreadID)
{
  if (any(dispatchThreadId >= cb.camera.resolution))
  {
    return;
  }

  if (push.classifyTransmissionGuideRoughness)
  {
    classifyTransmissionGuideRoughness(dispatchThreadId);
  }
  else
  {
    geometryPSRPreparePass(dispatchThreadId);
  }
}
