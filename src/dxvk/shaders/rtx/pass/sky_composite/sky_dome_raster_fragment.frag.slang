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
#include "sky_dome_raster.h"
#include "rtx/concept/surface/surface_shared.h"
#include "rtx/utility/math.slangh"

layout(binding = SKY_DOME_RASTER_SOURCE)
Sampler2D<float4> Source;

layout(push_constant)
ConstantBuffer<SkyDomeRasterArgs> cb;

float3 getSourceTerm(float3 source, float sourceAlpha, uint blendType)
{
  switch (blendType)
  {
  case uint(BlendType::kAlphaEmissive):
    return source * sourceAlpha;
  case uint(BlendType::kReverseAlphaEmissive):
  case uint(BlendType::kReverseAlpha):
    return source * (1.0 - sourceAlpha);
  case uint(BlendType::kColor):
  case uint(BlendType::kColorEmissive):
    return source * source;
  case uint(BlendType::kReverseColorEmissive):
  case uint(BlendType::kReverseColor):
    return source * (1.0 - source);
  case uint(BlendType::kEmissive):
    return source;
  case uint(BlendType::kMultiplicative):
  case uint(BlendType::kDoubleMultiplicative):
    return 0.0;
  default:
  case uint(BlendType::kAlpha):
    return source * sourceAlpha;
  }
}

float3 getDestinationFactor(
  float3 source,
  float sourceAlpha,
  uint blendType)
{
  switch (blendType)
  {
  case uint(BlendType::kColor):
    return 1.0 - source;
  case uint(BlendType::kMultiplicative):
    return source;
  case uint(BlendType::kDoubleMultiplicative):
    return 2.0 * source;
  case uint(BlendType::kReverseAlpha):
    return sourceAlpha;
  case uint(BlendType::kReverseColor):
    return source;
  case uint(BlendType::kAlpha):
    return 1.0 - sourceAlpha;
  default:
    return 1.0;
  }
}

[shader("fragment")]
float4 main(float4 position : SV_Position) : SV_Target
{
  float2 screenUv = position.xy / cb.extentBlendAndPass.xy;
  float2 ndc = float2(
    screenUv.x * 2.0 - 1.0,
    1.0 - screenUv.y * 2.0);
  float4 lightPosition = mul(
    cb.projectionToLight,
    float4(ndc, 1.0, 1.0));
  float3 lightDirection = normalize(
    lightPosition.xyz / lightPosition.w -
    cb.lightSpaceCameraPosition.xyz);
  float2 sourceUv = cartesianDirectionToLatLongSphere(normalize(lightDirection));
  float4 source = Source.SampleLevel(sourceUv, 0);
  source.rgb *= cb.radianceAndOpacity.xyz;

  float opacity = cb.radianceAndOpacity.w;
  float sourceAlpha = source.a * opacity;
  uint blendType = cb.extentBlendAndPass.z;
  if (cb.extentBlendAndPass.w == 0)
  {
    float3 destinationAttenuation = opacity * (
      1.0 - getDestinationFactor(
        source.rgb,
        source.a,
        blendType));
    return float4(destinationAttenuation, sourceAlpha);
  }

  return float4(
    opacity * getSourceTerm(source.rgb, source.a, blendType),
    sourceAlpha);
}
