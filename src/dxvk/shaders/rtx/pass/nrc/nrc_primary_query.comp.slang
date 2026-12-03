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
* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
* THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
* LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
* FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
* DEALINGS IN THE SOFTWARE.
*/

#define ENABLE_NRC 1
#define NRC_QUERY 1

#include "rtx/pass/common_bindings.slangh"
#include "rtx/pass/nrc/nrc_primary_query_binding_indices.h"
#include "rtx/external/NRC.slangh"

layout(binding = NRC_PRIMARY_QUERY_BINDING_ACTIVE_LOCAL_PIXEL_COORDS_INPUT)
Texture2D<uint16_t> ActiveLocalPixelCoords;
layout(binding = NRC_PRIMARY_QUERY_BINDING_TILE_ACTIVE_COUNTS_INPUT)
Texture2D<uint2> TileActiveCounts;
layout(r32ui, binding = NRC_PRIMARY_QUERY_BINDING_SHARED_MATERIAL_DATA0_INPUT)
Texture2D<uint> SharedMaterialData0;
layout(rg16ui, binding = NRC_PRIMARY_QUERY_BINDING_SHARED_SUBSURFACE_DATA_INPUT)
Texture2D<uint2> SharedSubsurfaceData;
layout(r16ui, binding = NRC_PRIMARY_QUERY_BINDING_SHARED_FLAGS_INPUT)
Texture2D<uint16_t> SharedFlags;
layout(r16f, binding = NRC_PRIMARY_QUERY_BINDING_SHARED_INTEGRATION_SURFACE_PDF_INPUT)
Texture2D<float> SharedIntegrationSurfacePdf;

layout(r32ui, binding = NRC_PRIMARY_QUERY_BINDING_PRIMARY_WORLD_SHADING_NORMAL_INPUT)
Texture2D<uint> PrimaryWorldShadingNormal;
layout(r8, binding = NRC_PRIMARY_QUERY_BINDING_PRIMARY_PERCEPTUAL_ROUGHNESS_INPUT)
Texture2D<float> PrimaryPerceptualRoughness;
layout(rgb10_a2, binding = NRC_PRIMARY_QUERY_BINDING_PRIMARY_ALBEDO_INPUT)
Texture2D<float4> PrimaryAlbedo;
layout(rgb10_a2, binding = NRC_PRIMARY_QUERY_BINDING_PRIMARY_BASE_REFLECTIVITY_INPUT)
Texture2D<float4> PrimaryBaseReflectivity;
layout(rgba32f, binding = NRC_PRIMARY_QUERY_BINDING_PRIMARY_WORLD_POSITION_INPUT)
Texture2D<float4> PrimaryWorldPosition;
layout(rg16_snorm, binding = NRC_PRIMARY_QUERY_BINDING_PRIMARY_VIEW_DIRECTION_INPUT)
Texture2D<float2> PrimaryViewDirection;
layout(r16f, binding = NRC_PRIMARY_QUERY_BINDING_PRIMARY_CONE_RADIUS_INPUT)
Texture2D<float> PrimaryConeRadius;
layout(r32f, binding = NRC_PRIMARY_QUERY_BINDING_PRIMARY_HIT_DISTANCE_INPUT)
Texture2D<float> PrimaryHitDistance;

layout(binding = NRC_PRIMARY_QUERY_BINDING_QUERY_PATH_INFO_INPUT_OUTPUT)
RWStructuredBuffer<NrcPackedQueryPathInfo> QueryPathInfo;
layout(binding = NRC_PRIMARY_QUERY_BINDING_QUERY_RADIANCE_PARAMS_INPUT_OUTPUT)
RWStructuredBuffer<NrcRadianceParams> QueryRadianceParams;
layout(binding = NRC_PRIMARY_QUERY_BINDING_COUNTERS_INPUT_OUTPUT)
RWStructuredBuffer<uint> CountersData;
layout(binding = NRC_PRIMARY_QUERY_BINDING_TRAINING_PATH_INFO_INPUT_OUTPUT)
RWStructuredBuffer<NrcPackedTrainingPathInfo> TrainingPathInfo;
layout(binding = NRC_PRIMARY_QUERY_BINDING_TRAINING_PATH_VERTICES_INPUT_OUTPUT)
RWStructuredBuffer<NrcPackedPathVertex> TrainingPathVertices;
layout(rg32ui, binding = NRC_PRIMARY_QUERY_BINDING_PATH_DATA0_INPUT_OUTPUT)
RWTexture2D<uint2> NrcPathData0;
layout(rgba16ui, binding = NRC_PRIMARY_QUERY_BINDING_PATH_DATA1_INPUT_OUTPUT)
RWTexture2D<uint4> NrcPathData1;

#include "rtx/concept/ray/ray.slangh"
#include "rtx/utility/debug_view_helpers.slangh"
#include "rtx/concept/surface_material/surface_material.slangh"
#include "rtx/utility/geometry_flags.slangh"
#include "rtx/pass/nrc/nrc_utilities.slangh"
#include "rtx/pass/sparse_rendering/sparse_rendering.slangh"
#include "rtx/pass/sparse_rendering/compact_active_pixels.slangh"

vec3 loadPrimaryNormal(uint2 pixelCoordinate)
{
  return signedOctahedralToSphereDirection(snorm2x16ToFloat2x32(PrimaryWorldShadingNormal[pixelCoordinate]));
}

bool isThinOpaquePrimarySurface(uint2 pixelCoordinate)
{
  const uint materialType =
    (SharedMaterialData0[pixelCoordinate] >> 30) & surfaceMaterialTypeMask;
  const SubsurfaceMaterialInteraction subsurface =
    subSurfaceMaterialReadHelper(SharedSubsurfaceData[pixelCoordinate], uint2(0));
  return materialType == surfaceMaterialTypeOpaque &&
    subsurface.measurementDistance > 0.0h &&
    subsurface.maxSampleRadius == 0;
}

// GBuffer inputs are read at the compacted coordinate. The primary ray and the dense primary roughness use the screen pixel.
NrcSurfaceAttributes loadQuerySurface(uint2 pixelCoordinate, uint2 compactedCoordinate)
{
  GBufferMemoryPolymorphicSurfaceMaterialInteraction material = {};
  material.data0 = SharedMaterialData0[compactedCoordinate];
  GBufferMemoryMinimalRayInteraction rayMemory;
  material.worldShadingNormal = f16vec3(loadPrimaryNormal(compactedCoordinate));
  material.perceptualRoughness = float16_t(PrimaryPerceptualRoughness[pixelCoordinate]);
  material.albedo = f16vec3(PrimaryAlbedo[compactedCoordinate].xyz);
  material.baseReflectivity = f16vec3(PrimaryBaseReflectivity[compactedCoordinate].xyz);
  rayMemory.encodedViewDirection = PrimaryViewDirection[compactedCoordinate];
  rayMemory.encodedConeRadius = float16_t(PrimaryConeRadius[compactedCoordinate]);
  const vec3 worldPosition = PrimaryWorldPosition[compactedCoordinate].xyz;

  const Ray primaryRay = rayCreatePrimaryFromPixel(cb.camera, pixelCoordinate);
  const MinimalRayInteraction rayInteraction = minimalRayInteractionCreate(rayMemory, primaryRay);
  const uint8_t materialType = gBufferMemoryPolymorphicSurfaceMaterialInteractionGetTypeHelper(material);

  NrcSurfaceAttributes attributes = {};
  attributes.encodedPosition = NrcEncodePosition(Nrc::nrcCachePosition(worldPosition), cb.nrcArgs.nrcConstants);
  attributes.roughness = material.perceptualRoughness;
  attributes.specularF0 = material.baseReflectivity;
  attributes.diffuseReflectance = material.albedo;
  attributes.shadingNormal = material.worldShadingNormal;
  attributes.viewVector = rayInteraction.viewDirection;
  attributes.isDeltaLobe = Nrc::isDeltaLobe(material.perceptualRoughness, materialType);
  return attributes;
}

// Query paths are registered at the compacted coordinate.
void queryPrimarySurface(uint2 compactedCoordinate, NrcSurfaceAttributes attributes, float hitDistance)
{
  // NRC_QUERY makes the training-buffer branches unreachable in this pass.
  NrcBuffers buffers;
  buffers.queryPathInfo = QueryPathInfo;
  buffers.trainingPathInfo = TrainingPathInfo;
  buffers.trainingPathVertices = TrainingPathVertices;
  buffers.queryRadianceParams = QueryRadianceParams;
  buffers.countersData = CountersData;
  NrcContext context = NrcCreateContext(cb.nrcArgs.nrcConstants, buffers, compactedCoordinate);
  context.constants.enableTerminationHeuristic = false;
  context.constants.radianceCacheDirect = false;

  NrcPathState pathState = NrcCreatePathState(context.constants, 0.0f);
  const float integrationSurfacePdf = SharedIntegrationSurfacePdf[compactedCoordinate];
  vec3 throughput = vec3(1.0f / integrationSurfacePdf);
  vec3 radiance = vec3(0.0f);
  const NrcProgressState progress = NrcUpdateOnHit(
    context, pathState, attributes, hitDistance, 0u, throughput, radiance);
  if (progress == NrcProgressState::Continue)
  {
    return;
  }

  if (progress == NrcProgressState::TerminateImmediately)
  {
    NrcWriteFinalPathInfo(context, pathState, throughput, radiance);
  }
  Nrc::storeNrcPathState(compactedCoordinate, true, pathState, progress, NrcPathData0, NrcPathData1);
}

[shader("compute")]
[numthreads(NRC_PRIMARY_QUERY_THREADS_DISPATCH_WIDTH, NRC_PRIMARY_QUERY_THREADS_DISPATCH_HEIGHT, 1)]
void main(uint2 threadIndex : SV_DispatchThreadID)
{
  if (any(threadIndex >= cb.camera.resolution))
  {
    return;
  }

  uvec2 pixelCoordinate;
  uvec2 compactedCoordinate;
  if (!loadPixelCoordinate(
        threadIndex, ActiveLocalPixelCoords, TileActiveCounts, cb.camera.resolution, cb.sparseRenderingArgs,
        pixelCoordinate, compactedCoordinate))
  {
    return;
  }

  const float primaryHitDistance = PrimaryHitDistance[compactedCoordinate];
  if (primaryHitDistance == -1.0f)
  {
    return;
  }

  if (!geometryFlagsReadFromGBuffer(compactedCoordinate, SharedFlags).primarySelectedIntegrationSurface)
  {
    return;
  }
  if (!isThinOpaquePrimarySurface(compactedCoordinate))
  {
    return;
  }

  // DirectCacheView can already have finalized a primary query in the GBuffer pass.
  if (Nrc::decodeNrcProgressState(u16vec4(NrcPathData1[compactedCoordinate])) != NrcProgressState::Continue)
  {
    return;
  }

  queryPrimarySurface(
    compactedCoordinate,
    loadQuerySurface(pixelCoordinate, compactedCoordinate),
    primaryHitDistance);
}
