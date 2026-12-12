/*
* Copyright (c) 2023-2026, NVIDIA CORPORATION. All rights reserved.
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
#include "rtx/pass/composite/composite_bindings.slangh"

#include "rtx/pass/composite/composite_args.h"

#include "rtx/utility/common.slangh"
#include "rtx/utility/noise.slangh"
#include "rtx/utility/packing.slangh"
#include "rtx/utility/color.slangh"
#include "rtx/utility/froxel.slangh"
#include "rtx/utility/brdf.slangh"
#include "rtx/utility/demodulate_helpers.slangh"
#include "rtx/utility/debug_view_helpers.slangh"
#include "rtx/concept/camera/camera.slangh"
#include "rtx/concept/surface/alpha_blend_surface.slangh"
#include "rtx/external/NRD.slangh"
#include "rtx/utility/geometry_flags.slangh"
#include "rtx/algorithm/volume_lighting.slangh"
#include "rtx/pass/sparse_rendering/sparse_rendering.slangh"
#include "rtx/pass/sparse_rendering/compact_active_pixels.slangh"

groupshared uint samplePixel[16 * 8];

// Bounds the search budget that sparse rendering scales up at low sampling rates.
static const int kMaxSparseSearchIterationCount = 32;
// Number of matching neighbours whose lighting match averaging averages.
static const int kMaxSearchMatchCount = 4;

// Returns the lighting of an active neighbour, applied to the alpha blend surface's color.
vec3 calculateNeighborLight(uvec2 compactedNeighborCoordinate, int2 neighborPixel, AlphaBlendSurface surface)
{
  vec3 diffuseLight = 0;
  diffuseLight += PrimaryDirectDiffuseRadianceHitDistance[compactedNeighborCoordinate].xyz * surface.color.xyz;
  if (cb.enableSeparatedDenoisers)
  {
    diffuseLight += PrimaryIndirectDiffuseRadianceHitDistance[compactedNeighborCoordinate].xyz * surface.color.xyz;
  }

  float perceptualRoughness = PrimaryVirtualWorldNormalPerceptualRoughness[compactedNeighborCoordinate].a;

  float roughnessFactor = 1.0;
  if (cb.demodulateRoughness)
  {
    roughnessFactor = getRoughnessDemodulationFactor(perceptualRoughness, cb.roughnessDemodulationOffset);
  }

  const vec3 primarySpecularAlbedo = PrimarySpecularAlbedo[compactedNeighborCoordinate].xyz;
  vec3 specularLight = PrimaryDirectSpecularRadianceHitDistance[compactedNeighborCoordinate].xyz;
  if (cb.enableSeparatedDenoisers)
  {
    specularLight += PrimaryIndirectSpecularRadianceHitDistance[compactedNeighborCoordinate].xyz;
  }
  specularLight = primarySpecularAlbedo * specularLight / roughnessFactor;

  vec3 neighborLight = diffuseLight + specularLight;

  // Demodulate scales active radiance by the inverse sampling rate, but the particle is lit at every pixel.
  if (cb.sparseRenderingArgs.mode != SparseRenderingMode::Off)
  {
    neighborLight *= calculateEffectiveSamplingRate(SparseRenderingPixelSamplingRate[neighborPixel], cb.sparseRenderingArgs);
  }

  return neighborLight;
}

[shader("compute")]
[numthreads(COMPOSITE_THREAD_GROUP_WIDTH, COMPOSITE_THREAD_GROUP_HEIGHT, 1)]
void main(uint2 thread_id : SV_DispatchThreadID, uint2 localIndex : SV_GroupThreadID)
{
  samplePixel[localIndex.y * 16 + localIndex.x] = 0xffffffff;
  GroupMemoryBarrierWithGroupSync();

  // Early out for pixels outside the camera
  if (any(thread_id >= cb.camera.resolution))
  {
    return;
  }

  const float primaryLinearViewZ = texelFetch(PrimaryLinearViewZ, thread_id.xy, 0).x;
  const bool primaryMiss = primaryLinearViewZ == cb.primaryDirectMissLinearViewZ;
  const CameraDirections primaryRayDirections = cameraPixelCoordinateToDirection(cb.camera, thread_id.xy);
  const vec3 viewPosition = cameraReconstructViewPosition(cb.camera, primaryRayDirections.viewDirection, primaryLinearViewZ);
  const float viewDistance = length(viewPosition);
  vec3 cameraPosition = cameraGetWorldPosition(cb.camera);

  AlphaBlendSurface surface = AlphaBlendSurface.createFromPacked(AlphaBlendGBuffer[thread_id], cb.alphaBlendSurfacePackMult);
  vec3 surfaceLight = 0;
  vec4 debugValue = 0;
  vec3 surfacePosition = cameraPosition + surface.hitT * primaryRayDirections.worldDirection;
  if (surface.isValid())
  {
    vec3 particleNormal = surface.normal;

    RNG randomState = createRNG(thread_id, cb.frameIdx, 4);

    int2 centerPixel = thread_id;
    int2 neighborPixel = centerPixel;
    float radius = cb.stochasticAlphaBlendInitialSearchRadius;
    float closestDepth = 1e10;
    bool found = false;

    if (cb.stochasticAlphaBlendUseNeighborSearch)
    {
      // Holds the compacted coordinate of the neighbour that the search settles on, which is always active.
      // It is read only once `found` is set, right after a lookup wrote it.
      uvec2 compactedNeighborCoordinate = uvec2(kInvalidCompactedCoordinate);

      const bool isSparseAwareSearchActive =
        cb.sparseRenderingArgs.mode != SparseRenderingMode::Off && cb.sparseRenderingArgs.enableSparseAwareAlphaBlendSearch;
      const bool isMatchAveragingActive = cb.stochasticAlphaBlendAverageSearchMatches;

      // Only active pixels have lighting, so the sparse-aware search scales the budget to keep the number of attempts that land on one.
      // The budget uses the uniform rate, or the target average rate in Importance mode,
      // which keeps the count, and the barrier below, the same for every thread.
      int searchIterationCount = cb.stochasticAlphaBlendSearchIteration;
      if (isSparseAwareSearchActive)
      {
        searchIterationCount = min(
          int(ceil(searchIterationCount / calculateEffectiveSamplingRate(cb.sparseRenderingArgs.pixelSamplingRate, cb.sparseRenderingArgs))),
          kMaxSparseSearchIterationCount);
      }

      // A single matching neighbour's noisy lighting flickers, so match averaging averages several matches.
      vec3 accumulatedNeighborLight = vec3(0.0f);
      int matchCount = 0;

      for (int i = 0; i < searchIterationCount; ++i)
      {
        if (!found)
        {
          // Activity and storage slot must come from the same lookup.
          // The active-pixel mask is built before compaction assigns slots,
          // so it still reports a pixel dropped past the storage capacity as active,
          // while that pixel's table entry resolves to the never-written scratch slot.
          const bool neighborIsActive = compactedCoordinateFromPixelIfActive(
            CompactedPixelIndices, TileActiveCounts, uint2(neighborPixel.xy), cb.sparseRenderingArgs, compactedNeighborCoordinate);

          // An inactive pixel has no lighting but says nothing about the area, so the sparse-aware search keeps the radius.
          if (!neighborIsActive && !isSparseAwareSearchActive)
          {
            radius *= cb.stochasticAlphaBlendRadiusExpandFactor;
          }

          if (neighborIsActive)
          {
            float neighborViewZ = texelFetch(PrimaryLinearViewZ, neighborPixel, 0).x;
            const vec4 neighborNormalData = PrimaryVirtualWorldNormalPerceptualRoughness[compactedNeighborCoordinate];
            const vec3 neighborNormal = neighborNormalData.xyz * 2-1;
            const CameraDirections neighborRayDirections = cameraPixelCoordinateToDirection(cb.camera, neighborPixel.xy);
            float neighborDistance = abs(neighborViewZ / neighborRayDirections.viewDirection.z);
            vec3 neighborPosition = cameraPosition + neighborDistance * neighborRayDirections.worldDirection;
            float depthDiff = abs(neighborDistance - surface.hitT);
            float3 positionDiff = neighborPosition-surfacePosition;

            bool isMiss = neighborViewZ == cb.primaryDirectMissLinearViewZ;
            bool isCoplanar = (abs(dot(normalize(positionDiff), particleNormal)) < cb.stochasticAlphaBlendPlanarDifference && depthDiff < surface.hitT * 0.2);
            bool isDepthSimilar = length(positionDiff) < cb.stochasticAlphaBlendDepthDifference;
            bool isNormalSimilar = dot(neighborNormal, particleNormal) > cb.stochasticAlphaBlendNormalSimilarity;
            bool isSameGeometry = true;
            if (cb.stochasticAlphaBlendSearchTheSameObject)
            {
              if (i != 0)
              {
                uint16_t neighborGeometryHash = AlphaBlendSurface.createFromPacked(AlphaBlendGBuffer[neighborPixel], cb.alphaBlendSurfacePackMult).geometryHash;
                isSameGeometry = surface.geometryHash == neighborGeometryHash;
              }
            }
            if (!isMiss && (isCoplanar || isDepthSimilar) && isNormalSimilar && isSameGeometry)
            {
              samplePixel[localIndex.y * 16 + localIndex.x] = (neighborPixel.x << 16) | neighborPixel.y;

              if (isMatchAveragingActive)
              {
                accumulatedNeighborLight += calculateNeighborLight(compactedNeighborCoordinate, neighborPixel, surface);
                ++matchCount;
                found = matchCount >= kMaxSearchMatchCount;
              }
              else
              {
                found = true;
              }
            }
            else
            {
              radius *= cb.stochasticAlphaBlendRadiusExpandFactor;
            }
          }
        }

        GroupMemoryBarrierWithGroupSync();

        if (!found)
        {
          vec2 offset = vec2(getNextSampleBlueNoise(randomState), getNextSampleBlueNoise(randomState)) * 2 - 1;

          uint neighborResult = -1;
          if (cb.stochasticAlphaBlendShareNeighbors)
          {
            for (int i = 0; i < 4; ++i)
            {
              int2 idx = int2(i&1, i>>1) * 2 - 1;
              int2 neighborLocalIndex = clamp(localIndex, 1, int2(16 ,8) - 2) + idx;
              neighborResult = samplePixel[neighborLocalIndex.y * 16 + neighborLocalIndex.x];
              if (neighborResult != -1)
              {
                break;
              }
            }
          }

          if (neighborResult != -1 && cb.stochasticAlphaBlendShareNeighbors)
          {
            neighborPixel = int2((neighborResult >> 16) & 0xffff, neighborResult & 0xffff);
            vec2 offset2 = vec2(getNextSampleBlueNoise(randomState), getNextSampleBlueNoise(randomState)) * 2 - 1;
            neighborPixel += int2(offset2 * min(60, radius * 0.15));
          }
          else
          {
            neighborPixel = clamp(centerPixel.xy + offset * radius, 0, cb.camera.resolution - 1);
          }
          radius = clamp(radius, 2, 200);
        }
      }
      centerPixel = neighborPixel;

      if (isMatchAveragingActive)
      {
        found = matchCount > 0;
        if (found)
        {
          surfaceLight += accumulatedNeighborLight / float(matchCount);
        }
      }
      else if (found)
      {
        surfaceLight += calculateNeighborLight(compactedNeighborCoordinate, neighborPixel, surface);
      }
    }

    if (cb.stochasticAlphaBlendUseRadianceVolume && !found)
    {
      uint froxelVolumeHint = froxelVolumeMain;

      MinimalSurfaceInteraction surfaceInteraction = (MinimalSurfaceInteraction)0;
      surfaceInteraction.position = surfacePosition;
      vec3 radiance = evalVolumetricNEE(VolumeFilteredRadianceY, VolumeFilteredRadianceCoCg, cb.volumeArgs, surfaceInteraction, froxelVolumeHint);
      surfaceLight = radiance * surface.color.xyz * cb.stochasticAlphaBlendRadianceVolumeMultiplier;
    }
  }

  // Both readers only read it where the surface is valid.
  if (surface.isValid())
  {
    AlphaBlendRadiance[thread_id.xy] = vec4(surfaceLight * surface.color.a,1);
  }
}
