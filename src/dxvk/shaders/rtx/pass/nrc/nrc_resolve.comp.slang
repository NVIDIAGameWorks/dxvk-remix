/*
* Copyright (c) 2024-2026, NVIDIA CORPORATION. All rights reserved.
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

#include "rtx/pass/nrc/nrc_resolve_binding_indices.h"

#define ENABLE_NRC 1  // Needed to access global values guarded by the define
#include "rtx/external/NRC.slangh"
#include "nrc/include/NRCHelpers.hlsli"
#include "rtx/utility/geometry_flags.slangh"
#include "rtx/concept/ray/ray_helper.slangh"
#include "rtx/pass/raytrace_args.h"
#include "rtx/utility/gpu_printing.slangh"
#include "rtx/pass/nrc/nrc_utilities.slangh"
#include "rtx/utility/debug_view_helpers.slangh"
#include "rtx/pass/sparse_rendering/sparse_rendering.slangh"
#include "rtx/pass/sparse_rendering/compact_active_pixels.slangh"

// Inputs

layout(binding = NRC_RESOLVE_BINDING_RAYTRACE_ARGS_INPUT)
ConstantBuffer<RaytraceArgs> cb;

layout(binding = NRC_RESOLVE_BINDING_NRC_QUERY_PATH_INFO_INPUT)
StructuredBuffer<NrcPackedQueryPathInfo> QueryPathInfo;

layout(binding = NRC_RESOLVE_BINDING_NRC_QUERY_RADIANCE_INPUT)
StructuredBuffer<vec3> QueryRadiance;

layout(binding = NRC_RESOLVE_BINDING_NRC_TRAINING_PATH_INFO_INPUT)
StructuredBuffer<NrcPackedTrainingPathInfo> TrainingPathInfo;

layout(r16ui, binding = NRC_RESOLVE_BINDING_SHARED_FLAGS_INPUT)
Texture2D<uint16_t> SharedFlags;

layout(rgba16ui, binding = NRC_RESOLVE_BINDING_NRC_PATH_DATA1_INPUT)
Texture2D<uvec4> NrcPathData1;

layout(binding = NRC_RESOLVE_BINDING_ACTIVE_LOCAL_PIXEL_COORDS_INPUT)
Texture2D<uint16_t> ActiveLocalPixelCoords;

layout(binding = NRC_RESOLVE_BINDING_TILE_ACTIVE_COUNTS_INPUT)
Texture2D<uint2> TileActiveCounts;

// Inputs / Outputs

layout(binding = NRC_RESOLVE_BINDING_NRC_DEBUG_TRAINING_PATH_INFO_INPUT_OUTPUT)
RWStructuredBuffer<NrcDebugTrainingPathInfo> DebugTrainingPathInfo;

layout(rgba16f, binding = NRC_RESOLVE_BINDING_PRIMARY_DIFFUSE_RADIANCE_HIT_DISTANCE_INPUT_OUTPUT)
RWTexture2D<vec4> PrimaryDiffuseRadianceHitDistance;

layout(rgba16f, binding = NRC_RESOLVE_BINDING_PRIMARY_SPECULAR_RADIANCE_HIT_DISTANCE_INPUT_OUTPUT)
RWTexture2D<vec4> PrimarySpecularRadianceHitDistance;

layout(rgba16f, binding = NRC_RESOLVE_BINDING_INDIRECT_RADIANCE_HIT_DISTANCE_INPUT_OUTPUT)
RWTexture2D<vec4> IndirectRadianceHitDistance;

layout(rgba16f, binding = NRC_RESOLVE_BINDING_PRIMARY_DIRECT_DIFFUSE_RADIANCE_INPUT_OUTPUT)
RWTexture2D<vec4> PrimaryDirectDiffuseRadiance;

layout(rgba16f, binding = NRC_RESOLVE_BINDING_PRIMARY_DIRECT_SPECULAR_RADIANCE_INPUT_OUTPUT)
RWTexture2D<vec4> PrimaryDirectSpecularRadiance;

layout(rgba16f, binding = NRC_RESOLVE_BINDING_SECONDARY_COMBINED_DIFFUSE_RADIANCE_INPUT_OUTPUT)
RWTexture2D<vec4> SecondaryCombinedDiffuseRadiance;

layout(rgba16f, binding = NRC_RESOLVE_BINDING_SECONDARY_COMBINED_SPECULAR_RADIANCE_INPUT_OUTPUT)
RWTexture2D<vec4> SecondaryCombinedSpecularRadiance;

// Outputs

layout(rgba32f, binding = NRC_RESOLVE_BINDING_DEBUG_VIEW_TEXTURE_OUTPUT)
RWTexture2D<vec4> DebugView;

layout(binding = NRC_RESOLVE_BINDING_GPU_PRINT_BUFFER_OUTPUT) 
RWStructuredBuffer<GpuPrintBufferElement> GpuPrintBuffer;

layout(push_constant)
ConstantBuffer<NrcResolvePushConstants> push;

enum class OutputMode
{
  Add,
  Replace,
};

void writeToDebugView(
  OutputMode outputMode,
  uint2 pixelCoordinate,
  vec3 color)
{
  // Prevent NaNs and Infs leaking into final image
  if (NrcIsNan(color) || NrcIsInf(color))
  {
    return;
  }

  const uint samplesPerPixel = push.samplesPerPixel;

  if (samplesPerPixel > 1)
  {
    // When more samples per pixel are used, we need to average their contribution.
    color /= float(samplesPerPixel);
  }
  vec4 outputValue = vec4(color, 0);

  switch (outputMode)
  {
  case OutputMode::Add:
    outputValue += DebugView[pixelCoordinate];
    break;

  case OutputMode::Replace:
    break;
  }

  DebugView[pixelCoordinate] = outputValue;
}

// Heat map where 0->1 maps to
//   0   0.25   0.5   0.75   1
// Black->Red->Green->Blue->White
vec3 HeatMap(float val)
{
  val *= 4;
  float a = saturate(val - 0);
  float b = saturate(val - 1);
  float c = saturate(val - 2);
  float d = saturate(val - 3);
  vec3 color;
  color.r = saturate(a - b + d); //   /\_/
  color.g = saturate(b - c + d); //   _/\/
  color.b = c;                   //   __/-
  return color;
}

vec3 IndexToColor(uint x)
{
  x += x << 10;
  x ^= x >> 6;
  x += x << 3;
  x ^= x >> 11;
  x += x << 15;

  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;

  vec3 color;
  color.r = float(x >> 21) * (float)1.f / (float)0x7ff;
  color.g = float((x >> 10) & 0x7ff) * (float)1.f / (float)0x7ff;
  color.b = float(x & 0x7ff) * (float)1.f / (float)0x7ff;
  color *= color;
  return color;
}

// `compactedPixelIndex` addresses the query paths and is only meaningful for active pixels.
// The modes that are reachable at inactive pixels are all training-pixel-backed.
void debugResolve(uint2 pixelIndex, uint2 compactedPixelIndex, bool pixelIsActive)
{
  // Early out on out-of-frame pixels
  const uint2 frameDimensions = cb.camera.resolution;
  if (any(pixelIndex >= frameDimensions))
  {
    return;
  }

  // Under sparse rendering, inactive screen pixels have no valid per-pixel query data. Only the
  // training-pixel-backed modes are valid for inactive pixels (their source is DebugTrainingPathInfo
  // which is per training pixel, shared across every screen pixel in the same training tile).
  if (!pixelIsActive)
  {
    switch (push.resolveMode)
    {
    case NrcResolveMode::TrainingBounceHeatMap:
    case NrcResolveMode::TrainingBounceHeatMapSmoothed:
    case NrcResolveMode::PrimaryVertexTrainingRadiance:
    case NrcResolveMode::PrimaryVertexTrainingRadianceSmoothed:
    case NrcResolveMode::SecondaryVertexTrainingRadiance:
    case NrcResolveMode::SecondaryVertexTrainingRadianceSmoothed:
    case NrcResolveMode::TrainingQueryIndex:
      break;
    default:
      return;
    }
  }

  const uint samplesPerPixel = push.samplesPerPixel;

  const uint queryPathIndexBase =
    NrcCalculateQueryPathIndex(cb.nrcArgs.nrcConstants.frameDimensions, compactedPixelIndex, 0, samplesPerPixel);

  // Load corresponding training path info for debug visualizations
  uint2 trainingPixelIndex = Nrc::calculateTrainingPixelCoordinate(pixelIndex, cb.nrcArgs);
  const uint trainingPathIndex = NrcCalculateTrainingPathIndex(cb.nrcArgs.nrcConstants.trainingDimensions, trainingPixelIndex);
  NrcTrainingPathInfo trainingPath = NrcUnpackTrainingPathInfo(TrainingPathInfo[trainingPathIndex]);

  // Resolve output color according to set NrcResolveMode

  vec3 outputColor = 0..xxx;
  for (uint sampleIndex = 0; sampleIndex < samplesPerPixel; ++sampleIndex)
  {
    // Load path info for this pixel
    const NrcQueryPathInfo queryPath = NrcUnpackQueryPathInfo(QueryPathInfo[queryPathIndexBase + sampleIndex]);

    switch (push.resolveMode)
    {
    case NrcResolveMode::AddQueryResultToOutput:
    case NrcResolveMode::DirectCacheView:
    case NrcResolveMode::ReplaceOutputWithQueryResult:
      if (queryPath.queryBufferIndex != Nrc::kInvalidQueryBufferIndex)
      {
        outputColor += 
          NrcUnpackQueryRadiance(cb.nrcArgs.nrcConstants, QueryRadiance[queryPath.queryBufferIndex]) 
          * queryPath.prefixThroughput;
      }
      break;

    case NrcResolveMode::TrainingBounceHeatMap:
    case NrcResolveMode::TrainingBounceHeatMapSmoothed:
      // Vertex count heat map
      outputColor += HeatMap(float(trainingPath.packedData & nrcVertexCountMask) / 8.f);
      break;

    case NrcResolveMode::PrimaryVertexTrainingRadiance:
    case NrcResolveMode::PrimaryVertexTrainingRadianceSmoothed:
    case NrcResolveMode::SecondaryVertexTrainingRadiance:
    case NrcResolveMode::SecondaryVertexTrainingRadianceSmoothed:
      if (push.debugBuffersAreEnabled)
      {
        //  Radiance passed to training at the primary/secoundary vertex
      outputColor += DebugTrainingPathInfo[trainingPathIndex].debugRadiance;
      }
      break;

    case NrcResolveMode::QueryIndex:
      outputColor += IndexToColor(queryPath.queryBufferIndex);
      break;

    case NrcResolveMode::TrainingQueryIndex:
      outputColor += IndexToColor(trainingPath.queryBufferIndex);
      break;
    }
  }

  // Determine accumulation mode 

  OutputMode outputMode;
  outputMode = OutputMode::Replace;

  switch (push.resolveMode)
  {
  case NrcResolveMode::AddQueryResultToOutput:
    outputMode = OutputMode::Add;
    break;

  case NrcResolveMode::TrainingBounceHeatMapSmoothed:
  case NrcResolveMode::PrimaryVertexTrainingRadianceSmoothed:
  case NrcResolveMode::SecondaryVertexTrainingRadianceSmoothed:
  {
    if (push.debugBuffersAreEnabled)
    {
      // We store smoothed color data in one of our debug buffers.
      // Only active screen pixels update the per-training-pixel accumulation; inactive pixels just
      // read the latest accumulated value for display. This avoids both racing writes and repeated
      // lerps within a single training tile under sparse rendering.
      vec3 previous = DebugTrainingPathInfo[trainingPathIndex].accumulation;
      if (pixelIsActive)
      {
        outputColor = lerp(previous, outputColor, push.resolveModeAccumulationWeight);
        DebugTrainingPathInfo[trainingPathIndex].accumulation = outputColor;
      }
      else
      {
        outputColor = previous;
      }
      }
    }
    break;

  default:
    break;
  }

  writeToDebugView(outputMode, pixelIndex, outputColor);
}

// The split primary radiance buffers and IndirectRadianceHitDistance are all compacted.
vec3 loadIndirectRadiance(
  uint2 compactedCoordinate,
  GeometryFlags geometryFlags)
{
  // Indirect NEE shader already split radiance into diffuse and specular resources for the primary surface
  if (geometryFlags.primarySelectedIntegrationSurface) 
  {
    if (geometryFlags.firstSampledLobeIsSpecular)
    {
      return PrimarySpecularRadianceHitDistance[compactedCoordinate].xyz;
    }
    else
    {
      return PrimaryDiffuseRadianceHitDistance[compactedCoordinate].xyz;
    }
  }
  else
  {
    return IndirectRadianceHitDistance[compactedCoordinate].xyz;
  }
}

void storeIndirectRadiance(
  uint2 pixelCoordinate,
  uint2 compactedCoordinate,
  GeometryFlags geometryFlags,
  vec3 indirectRadiance)
{
  if (geometryFlags.primarySelectedIntegrationSurface) 
  {
    if (geometryFlags.firstSampledLobeIsSpecular)
    {
      PrimarySpecularRadianceHitDistance[compactedCoordinate].xyz = indirectRadiance;
    }
    else
    {
      PrimaryDiffuseRadianceHitDistance[compactedCoordinate].xyz = indirectRadiance;
    }
  }
  else
  {
    IndirectRadianceHitDistance[compactedCoordinate].xyz = indirectRadiance;
  }

  if (cb.debugView == DEBUG_VIEW_NRC_RESOLVED_RADIANCE)
  {
    storeInDebugView(pixelCoordinate, indirectRadiance);
  }
}

void clearDirectLightingOnPrimaryTermination(uint2 compactedCoordinate)
{
  const NrcProgressState primaryProgressState = Nrc::decodeNrcProgressState(u16vec4(NrcPathData1[compactedCoordinate]));
  if (primaryProgressState != NrcProgressState::TerminateImmediately)
  {
    return;
  }

  // Training has consumed these shared inputs; the primary NRC query replaces their direct lighting.
  const vec4 emptyRadiance = vec4(vec3(0), kEmptyPixelHitDistance);
  PrimaryDirectDiffuseRadiance[compactedCoordinate] = emptyRadiance;
  PrimaryDirectSpecularRadiance[compactedCoordinate] = emptyRadiance;
  SecondaryCombinedDiffuseRadiance[compactedCoordinate] = emptyRadiance;
  SecondaryCombinedSpecularRadiance[compactedCoordinate] = emptyRadiance;
}

[shader("compute")]
[numthreads(NRC_RESOLVE_THREADS_DISPATCH_WIDTH, NRC_RESOLVE_THREADS_DISPATCH_HEIGHT, 1)]
void main(uint2 threadIndex: SV_DispatchThreadID)
{
  if (any(threadIndex >= cb.camera.resolution))
  {
    return;
  }

  // Only the debug outputs need the screen pixel.
  // The resolve itself uses the compacted coordinate.
  uvec2 pixelCoordinate = threadIndex;
  uvec2 compactedCoordinate;
  bool pixelIsActive;

  if (push.resolveMode != NrcResolveMode::AddQueryResultToOutput ||
      cb.debugView == DEBUG_VIEW_NRC_RESOLVED_RADIANCE)
  {
    pixelIsActive = loadPixelCoordinate(
      threadIndex, ActiveLocalPixelCoords, TileActiveCounts, cb.camera.resolution, cb.sparseRenderingArgs,
      pixelCoordinate, compactedCoordinate);
  }
  else
  {
    pixelIsActive = loadCompactedCoordinateFromDispatchIndex(
      TileActiveCounts, threadIndex, cb.camera.resolution, cb.sparseRenderingArgs, compactedCoordinate);
  }

  if (push.resolveMode != NrcResolveMode::AddQueryResultToOutput)
  {
    debugResolve(pixelCoordinate, compactedCoordinate, pixelIsActive);
  }

  if (!pixelIsActive)
  {
    return;
  }
    
  const GeometryFlags geometryFlags = geometryFlagsReadFromGBuffer(ivec2(compactedCoordinate), SharedFlags);

  const uint sampleIndex = 0;
  const uint samplesPerPixel = push.samplesPerPixel;

  vec3 indirectRadiance = vec3(0);

  if (push.addPathtracedRadiance)
  {
    indirectRadiance = loadIndirectRadiance(compactedCoordinate, geometryFlags);
  }

  // Resolve NRC radiance
  if (push.addNrcRadiance)
  {
    // Query paths were registered at the compacted coordinate, so they are resolved there too.
    // The index uses NRC's frame dimensions, which match the compacted storage under sparse rendering.
    const uint pathIndex = NrcCalculateQueryPathIndex(
      cb.nrcArgs.nrcConstants.frameDimensions, compactedCoordinate, sampleIndex, samplesPerPixel);
    const NrcQueryPathInfo queryPathInfo = NrcUnpackQueryPathInfo(QueryPathInfo[pathIndex]);

    if (queryPathInfo.queryBufferIndex != Nrc::kInvalidQueryBufferIndex)
    {
      clearDirectLightingOnPrimaryTermination(compactedCoordinate);

      const vec3 nrcRadiance = queryPathInfo.prefixThroughput * NrcUnpackQueryRadiance(
        cb.nrcArgs.nrcConstants, QueryRadiance[queryPathInfo.queryBufferIndex]);

      if (!NrcIsNan(nrcRadiance) && !NrcIsInf(nrcRadiance))
      {
        indirectRadiance += nrcRadiance;
      }
    }
  }

  storeIndirectRadiance(pixelCoordinate, compactedCoordinate, geometryFlags, indirectRadiance);
}
