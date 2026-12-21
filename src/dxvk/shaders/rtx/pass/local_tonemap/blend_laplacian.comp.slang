/*
* Copyright (c) 2022-2023, NVIDIA CORPORATION. All rights reserved.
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
#include "rtx/pass/local_tonemap/local_tonemapping.slangh"

layout(binding = BLEND_LAPLACIAN_EXPOSURE_INPUT)
Sampler2D ExposuresTexture;

layout(binding = BLEND_LAPLACIAN_EXPOSURE_COARSER_INPUT)
Sampler2D ExposuresCoarserTexture;

layout(binding = BLEND_LAPLACIAN_WEIGHT_INPUT)
Sampler2D WeightTexture;

layout(binding = BLEND_LAPLACIAN_ACCUMULATE_INPUT)
Sampler2D AccumulateTexture;

layout(binding = BLEND_LAPLACIAN_OUTPUT)
RWTexture2D<vec4> OutputTexture;

layout(binding = BLEND_LAPLACIAN_DEBUG_VIEW_OUTPUT)
RWTexture2D<float4> DebugView;

#include "rtx/utility/debug_view_helpers.slangh"

layout(push_constant)
ConstantBuffer<BlendLaplacianArgs> cb;

[shader("compute")]
[numthreads(16, 16, 1)]
void main(uint2 threadId : SV_DispatchThreadID)
{
  if (any(threadId >= cb.resolution))
  {
    return;
  }
  
  vec2 vUv = (threadId + 0.5) / cb.resolution;

  // Blend the Laplacians based on exposure weights.
  float accumSoFar = AccumulateTexture.SampleLevel(vUv, 0).x;
  vec3 exposures = ExposuresTexture.SampleLevel(vUv, 0).xyz;
  vec3 laplacians = exposures - ExposuresCoarserTexture.SampleLevel(vUv, 0).xyz;
  vec3 rawWeights = WeightTexture.SampleLevel(vUv, 0).xyz;
  float directBlend = dot(exposures, rawWeights) / (dot(rawWeights, vec3(1.0)) + 0.0001);
  vec3 weights = rawWeights * (cb.boostLocalContrast > 0 ? abs(laplacians) + 0.00001 : vec3(1.0));
  weights /= dot(weights, vec3(1.0)) + 0.00001;
  float laplac = dot(laplacians * weights, vec3(1.0));
  OutputTexture[threadId] = vec4(vec3(mix(directBlend, accumSoFar + laplac, cb.coarsestBlend)), 1.0);
}
