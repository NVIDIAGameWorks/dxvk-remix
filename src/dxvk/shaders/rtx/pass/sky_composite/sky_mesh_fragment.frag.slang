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
#include "sky_mesh.h"

layout(binding = SKY_MESH_ALBEDO_TEXTURE)
Sampler2D<float4> AlbedoTexture;

layout(binding = SKY_MESH_EMISSIVE_TEXTURE)
Sampler2D<float4> EmissiveTexture;

layout(push_constant)
ConstantBuffer<SkyMeshArgs> cb;

struct FragmentInput
{
  float4 position : SV_Position;
  float2 texcoord : TEXCOORD0;
  float4 color : COLOR0;
};

bool passesAlphaTest(float alpha)
{
  if (!cb.drawParameters.z)
  {
    return true;
  }

  float reference = asfloat(cb.vertexParameters.x);
  switch (cb.drawParameters.w)
  {
  case 0: return false;
  case 1: return alpha < reference;
  case 2: return alpha == reference;
  case 3: return alpha <= reference;
  case 4: return alpha > reference;
  case 5: return alpha != reference;
  case 6: return alpha >= reference;
  default: return true;
  }
}

[shader("fragment")]
float4 main(FragmentInput input) : SV_Target0
{
  float4 albedo = AlbedoTexture.Sample(input.texcoord);
  float4 output = albedo * cb.albedoOpacity * input.color;
  if (!passesAlphaTest(output.a))
  {
    discard;
  }

  float3 emissiveColor =
    EmissiveTexture.Sample(input.texcoord).rgb *
    cb.emissiveColorAndIntensity.rgb;
  output.rgb +=
    emissiveColor *
    cb.emissiveColorAndIntensity.a *
    input.color.rgb;
  if (cb.colorOffsetAndFlags.y)
  {
    output.rgb *= output.a;
  }
  return output;
}
