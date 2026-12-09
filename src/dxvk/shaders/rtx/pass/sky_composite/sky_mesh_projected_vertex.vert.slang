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
#include "rtx/utility/shader_types.slangh"

layout(binding = SKY_MESH_VERTEX_BUFFER)
ByteAddressBuffer Vertices;

layout(binding = SKY_MESH_INDEX_BUFFER)
ByteAddressBuffer Indices;

layout(binding = SKY_MESH_TRANSFORM_BUFFER)
StructuredBuffer<mat4> ObjectToProjectionTransforms;

layout(push_constant)
ConstantBuffer<SkyMeshArgs> cb;

[shader("vertex")]
float4 main(
  uint vertexId : SV_VertexID,
  uint instanceId : SV_InstanceID,
  out float2 texcoord : TEXCOORD0,
  out float4 color : COLOR0) : SV_Position
{
  uint sourceVertex = vertexId;
  // Indexed draws read the vertex index from the index buffer.
  if (cb.drawParameters.y)
  {
    uint indexStride = cb.colorOffsetAndFlags.z;
    uint byteOffset = vertexId * indexStride;
    uint packedIndex = Indices.Load(byteOffset & ~3u);
    uint indexMask = indexStride == 1 ? 0xffu
      : (indexStride == 2 ? 0xffffu : 0xffffffffu);
    sourceVertex = (packedIndex >> ((byteOffset & 3u) * 8u)) & indexMask;
  }
  uint base = sourceVertex * cb.vertexParameters.y;

  float3 objectPosition = asfloat(
    Vertices.Load3(base + cb.vertexParameters.z));
  texcoord = asfloat(
    Vertices.Load2(base + cb.vertexParameters.w));
  color = unpackUnorm4x8(
    Vertices.Load(base + cb.colorOffsetAndFlags.x)).bgra;
  return mul(
    ObjectToProjectionTransforms[cb.drawParameters.x + instanceId],
    float4(objectPosition, 1.0));
}
