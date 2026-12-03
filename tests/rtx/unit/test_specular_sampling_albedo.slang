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
#include "rtx/utility/shader_types.slangh"
#include "rtx/utility/brdf.slangh"

RWStructuredBuffer<float4> results;

static const uint kRoughnessCount = 3;
static const float kRoughnesses[kRoughnessCount] = { 0.05f, 0.5f, 1.0f };
// A grazing view, where Schlick's approximation reflects 0.8^5 of the light at a base reflectivity of 0.
static const float kGrazingNormalDotView = 0.2f;

[shader("compute")]
[numthreads(1, 1, 1)]
void testSpecularSamplingAlbedo()
{
  for (uint i = 0; i < kRoughnessCount; ++i)
  {
    const float roughness = kRoughnesses[i];

    // x: The sampling estimate at a base reflectivity of 0.
    // y: The demodulation estimate at a base reflectivity of 0.
    // z: The sampling estimate at the dielectric base reflectivity.
    // w: The demodulation estimate at the dielectric base reflectivity.
    results[i] = float4(
      evalSpecularSamplingAlbedoGGXSchlick(float3(0.0f), roughness, kGrazingNormalDotView).g,
      evalSpecularAlbedoGGXSchlick(float3(0.0f), roughness, kGrazingNormalDotView).g,
      evalSpecularSamplingAlbedoGGXSchlick(float3(0.04f), roughness, kGrazingNormalDotView).g,
      evalSpecularAlbedoGGXSchlick(float3(0.04f), roughness, kGrazingNormalDotView).g);
  }
}
