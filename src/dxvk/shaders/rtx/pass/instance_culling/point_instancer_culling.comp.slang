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

// GPU compute shader for radius-based culling of USD PointInstancer instances.
//
// Visible instances get a complete VkAccelerationStructureInstanceKHR entry.
// Inactive entries only need the null BLAS reference
//
// Each PointInstancer instance gets its own surface entry so that it can have a
// unique surface ID in the customInstanceIndex field.  The CPU reserves N contiguous
// surface slots and populates only the first (the "template").  This shader copies
// the template surface to each instance's slot and patches per-instance
// objectToWorld/prevObjectToWorld/normalObjectToWorld transforms.  The copies keep
// the template's surfaceMaterialIndex, so material slots are not duplicated.
//
// Culled instances get a null BLAS reference which the builder ignores
// Their surfaces don't need to be written because rays cannot hit them
// The only exception is that a non-updating NEE cache could potentially read them
// so in that case write all the surfaces

#include "rtx/pass/instance_culling/point_instancer_culling_bindings.slangh"

// Size of VkAccelerationStructureInstanceKHR in bytes
static const uint kVkAccelInstanceSize = 64;

[shader("compute")]
[numthreads(POINT_INSTANCER_CULLING_THREAD_GROUP_SIZE, 1, 1)]
void main(uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID) {
  // One dispatch culls all batches: each batch owns consecutive workgroups, and a table gives each workgroup its batch
  const PointInstancerCullingConstants cb = batches[workgroupBatches[groupId.x]];

  // The last workgroup of a batch has threads past its instances
  uint instanceIdx = (groupId.x - cb.firstWorkgroup) * POINT_INSTANCER_CULLING_THREAD_GROUP_SIZE + groupThreadId.x;
  if (instanceIdx >= cb.totalInstanceCount) {
    return;
  }

  // Read the instance-to-object transform (column-major float4x4)
  float4x4 instanceToObject = inputTransforms[cb.firstTransform + instanceIdx];

  // Compute the combined object-to-world * instance-to-object transform.
  // The translation column (col 3) gives us the world-space origin directly.
  // Note: In HLSL/Slang, matrix[i] returns ROW i, not column i.
  // Translation lives in column 3, accessed as (row0.w, row1.w, row2.w).
  float4x4 fullTransform = mul(cb.objectToWorld, instanceToObject);
  float3 worldPos = float3(fullTransform[0].w, fullTransform[1].w, fullTransform[2].w);

  // Squared-distance cull (avoid sqrt in the common rejection case)
  float3 delta    = worldPos - cb.cameraPosition;
  float  distSq   = dot(delta, delta);
  float  radiusSq = cb.cullingRadius * cb.cullingRadius;

  bool visible = (distSq <= radiusSq);

  // Optional density fade: stochastically reject instances in the fade region.
  if (visible && cb.fadeStartRadius > 0.0 && distSq > cb.fadeStartRadius * cb.fadeStartRadius && cb.cullingRadius > cb.fadeStartRadius) {
    float dist       = sqrt(distSq);
    float fadeRange  = cb.cullingRadius - cb.fadeStartRadius;
    float fadeFactor = (dist - cb.fadeStartRadius) / fadeRange; // 0..1

    // Deterministic hash-based rejection (stable per instance, no flickering)
    uint  hash   = instanceIdx * 2654435761u; // Knuth multiplicative hash
    float rand01 = float(hash & 0xFFFFu) / 65535.0;

    if (rand01 < fadeFactor) {
      visible = false;
    }
  }

  uint mask = visible ? cb.instanceMask : 0;

  const bool skipSurfaceWrites = (cb.flags & POINT_INSTANCER_CULLING_FLAG_SKIP_SURFACE_WRITES) != 0;
  const bool writeCulledSurfaces = (cb.flags & POINT_INSTANCER_CULLING_FLAG_WRITE_CULLED_SURFACES) != 0;

  // We need to write the first instance surface because it gets mapped across frames
  const bool writeSurface = !skipSurfaceWrites && (visible || instanceIdx == 0 || writeCulledSurfaces);

  // === Per-instance surface data: copy template and patch transforms ===

  if (writeSurface) {
    // per-instance surface index = baseSurfaceIndex + instanceIdx
    // Copy the template surface and then write instance transforms
    Surface surface = surfaceBuffer[cb.baseSurfaceIndex];

    float4x4 prevFull = mul(cb.prevObjectToWorld, instanceToObject);
    float3x3 normalMat = transpose(inverse((float3x3)fullTransform));

    surface.objectToWorld       = (mat4x3)fullTransform;
    surface.prevObjectToWorld   = (mat4x3)prevFull;
    surface.normalObjectToWorld = normalMat;

    surfaceBuffer[cb.baseSurfaceIndex + instanceIdx] = surface;
  }

  uint byteOffset = cb.instanceBufferOffset + instanceIdx * kVkAccelInstanceSize;

  // We still need to write the culled entries because the entry positions will move every frame
  // A null BLAS reference makes the instance inactive so the builder ignores the rest of the entry
  // Write the null references into the instance buffer at the offsets
  if (!visible) {
    instanceBuffer.Store(byteOffset + 48, 0u); // see below: instanceCustomIndex:24 | mask:8
    instanceBuffer.Store(byteOffset + 56, 0u); // see below: accelerationStructureReference (uint64LE)
    instanceBuffer.Store(byteOffset + 60, 0u);
    return;
  }

  // VkTransformMatrixKHR is a 3x4 ROW-major matrix.
  // In HLSL/Slang, matrix[i] returns row i, so we write each row directly:
  //   Row 0 = fullTransform[0] = (r00, r01, r02, tx)
  //   Row 1 = fullTransform[1] = (r10, r11, r12, ty)
  //   Row 2 = fullTransform[2] = (r20, r21, r22, tz)

  // Row 0
  instanceBuffer.Store(byteOffset +  0, asuint(fullTransform[0].x));
  instanceBuffer.Store(byteOffset +  4, asuint(fullTransform[0].y));
  instanceBuffer.Store(byteOffset +  8, asuint(fullTransform[0].z));
  instanceBuffer.Store(byteOffset + 12, asuint(fullTransform[0].w));
  // Row 1
  instanceBuffer.Store(byteOffset + 16, asuint(fullTransform[1].x));
  instanceBuffer.Store(byteOffset + 20, asuint(fullTransform[1].y));
  instanceBuffer.Store(byteOffset + 24, asuint(fullTransform[1].z));
  instanceBuffer.Store(byteOffset + 28, asuint(fullTransform[1].w));
  // Row 2
  instanceBuffer.Store(byteOffset + 32, asuint(fullTransform[2].x));
  instanceBuffer.Store(byteOffset + 36, asuint(fullTransform[2].y));
  instanceBuffer.Store(byteOffset + 40, asuint(fullTransform[2].z));
  instanceBuffer.Store(byteOffset + 44, asuint(fullTransform[2].w));

  // instanceCustomIndex:24 | mask:8 — each instance gets its own surface index
  uint perInstanceSurfaceIndex = cb.baseSurfaceIndex + instanceIdx;
  uint customIndexAndMask = (cb.customIndexFlags | (perInstanceSurfaceIndex & CUSTOM_INDEX_SURFACE_MASK)) | (mask << 24);
  instanceBuffer.Store(byteOffset + 48, customIndexAndMask);

  // instanceShaderBindingTableRecordOffset:24 | flags:8
  instanceBuffer.Store(byteOffset + 52, cb.sbtOffsetAndFlags);

  // accelerationStructureReference (uint64LE)
  instanceBuffer.Store(byteOffset + 56, cb.blasRefLo);
  instanceBuffer.Store(byteOffset + 60, cb.blasRefHi);
}
