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

//!variant integrate_nee.comp
//!>       INTEGRATE_NEE_RESTIR_GI=0

//!variant integrate_nee_restir_gi.comp
//!>       INTEGRATE_NEE_RESTIR_GI=1

//!end-variants

#define RAB_HAS_CURRENT_GBUFFER 1
#define RAB_HAS_RESTIR_GI_RESERVOIRS 1
#define OPAQUE_MATERIAL_USE_POM 1
#define ENABLE_NRC 1

#include "rtx/pass/integrate/integrate_nee_binding_indices.h"

#include "rtx/pass/common_bindings.slangh"
#include "rtx/pass/integrate/integrate_nee_bindings.slangh"
#include "rtx/pass/sparse_rendering/sparse_rendering.slangh"
#include "rtx/pass/sparse_rendering/compact_active_pixels.slangh"
#include "rtx/utility/gbuffer_helpers.slangh"
#include "rtx/utility/debug_view_helpers.slangh"
#include "rtx/algorithm/integrator_helpers.slangh"
#include "rtxdi/DlssEnhancementFilterFunctions.slangh"
#include "rtx/algorithm/nee_cache.h"
#include "rtx/algorithm/integrator.slangh"
#include "rtx/pass/nrc/nrc_utilities.slangh"
#include "rtx/pass/nrc/nrc_debug_view_utilities.slangh"

float getLobeAngleFromMaterial(OpaqueSurfaceMaterialInteraction opaqueSurfaceMaterialInteraction)
{
  const float perceptualRoughnessSquared = opaqueSurfaceMaterialInteraction.isotropicRoughness;
  const float lobeAngleNorm = 2.0 * perceptualRoughnessSquared / (1.0 + perceptualRoughnessSquared);
  const float specularRatio = calcBt709Luminance(opaqueSurfaceMaterialInteraction.baseReflectivity)
                            / calcBt709Luminance(opaqueSurfaceMaterialInteraction.albedo + opaqueSurfaceMaterialInteraction.baseReflectivity);
  const float finalLobeAngleNorm = lerp(1.0, lobeAngleNorm, specularRatio);
  return pi * 0.25 * finalLobeAngleNorm;
}

void addRadianceToNrcTrainingPathVertex(
  uvec2 trainingPixelCoordinate,
  uint bounceIndex,
  vec3 radiance)
{
  const uint trainingPathVertexIndex = NrcCalculateTrainingPathVertexIndex(
    cb.nrcArgs.nrcConstants.trainingDimensions,
    trainingPixelCoordinate,
    bounceIndex, 
    cb.nrcArgs.nrcConstants.maxPathVertices);

  // Sanitize the inputs since they occasionally have NaNs
  f16vec3 dummyThroughput = f16vec3(1); 
  Nrc::sanitizeNrcInputs(true, cb.nrcArgs, dummyThroughput, radiance);

  // Combine with previous radiance
  NrcPackedPathVertex nrcPackedPathVertex = TrainingPathVertices[trainingPathVertexIndex];
  nrcPackedPathVertex.data[0] = NrcEncodeLogLuvHdr(radiance + NrcDecodeLogLuvHdr(nrcPackedPathVertex.data[0]));
  
  // Write the combined radiance out
  TrainingPathVertices[trainingPathVertexIndex] = nrcPackedPathVertex;
  
  // Register radiance for a training path
  Nrc::debugRegisterNrcRadiance(trainingPixelCoordinate, true, bounceIndex, radiance, dummyThroughput, cb.debugView);
}

#if (INTEGRATE_NEE_THREADS_DISPATCH_WIDTH * INTEGRATE_NEE_THREADS_DISPATCH_HEIGHT) != COMPACT_ACTIVE_PIXELS_CONSUMER_GROUP_SIZE
#error "A compacted launch needs COMPACT_ACTIVE_PIXELS_CONSUMER_GROUP_SIZE threads per group."
#endif

[shader("compute")]
[numthreads(INTEGRATE_NEE_THREADS_DISPATCH_WIDTH, INTEGRATE_NEE_THREADS_DISPATCH_HEIGHT, 1)]
void main(uint2 dispatchThreadId : SV_DispatchThreadID, uint3 groupId : SV_GroupID, uint groupIndex : SV_GroupIndex)
{
  uint2 threadIndex;
  uvec2 compactedCoordinate;
  if (!loadCompactedCoordinate(dispatchThreadId, groupId.x, groupIndex, ActivePixelCount,
                              cb.camera.resolution, cb.sparseRenderingArgs, threadIndex, compactedCoordinate))
  {
    return;
  }

  const bool gBufferMiss = isGBufferMiss(compactedCoordinate, PrimaryConeRadius);

  // Early out if the primary surface was a miss or if the indirect integrator was not selected
  // to output indirect lighting information
  if (gBufferMiss)
  {
    // Make sure to clear out pixels we're skipping over since NRC resolve pass reads from all the output pixels after this pass
    PrimaryIndirectDiffuseLobeRadianceHitDistance[compactedCoordinate] = vec4(vec3(0), kEmptyPixelHitDistance);
    PrimaryIndirectSpecularLobeRadianceHitDistance[compactedCoordinate] = vec4(vec3(0), kEmptyPixelHitDistance);

    return;
  }

  const GeometryFlags geometryFlags = geometryFlagsReadFromGBuffer(compactedCoordinate, SharedFlags);

  vec4 indirectDiffuseOutput = vec4(0);
  vec4 indirectSpecularOutput = vec4(0);
  if (geometryFlags.primarySelectedIntegrationSurface)
  {
    const vec4 indirectRadianceHitDistance = IndirectRadianceHitDistance[compactedCoordinate];
    if (geometryFlags.firstSampledLobeIsSpecular) 
    {
      indirectSpecularOutput = indirectRadianceHitDistance;
      indirectSpecularOutput.xyz = clamp(indirectSpecularOutput.xyz, 0, cb.primaryIndirectSpecularFireflyFilteringThreshold);
    }
    else
    {
      indirectDiffuseOutput = indirectRadianceHitDistance;
    }
  }

  // Early out in case when NEE cache is disabled.
  if (!cb.neeCacheArgs.enable)
  {
    PrimaryIndirectDiffuseLobeRadianceHitDistance[compactedCoordinate] = indirectDiffuseOutput;
    PrimaryIndirectSpecularLobeRadianceHitDistance[compactedCoordinate] = indirectSpecularOutput;
    return;
  }

  // Everything above is addressed by the compacted coordinate, so the pixel coordinate is deferred past both early-outs.
  const uvec2 pixelCoordinate = loadLaunchPixelCoordinate(threadIndex, ActivePixelCoords, cb.sparseRenderingArgs);

  // Note: Re-derive the original primary ray direction.
  const Ray originalPrimaryRay = rayCreatePrimaryFromPixel(cb.camera, pixelCoordinate);

  RAB_RandomSamplerState rtxdiRNG = RAB_InitRandomSampler(pixelCoordinate, cb.frameIdx, 7);

  // Deserialize the Ray
  GBufferMemoryMinimalRay gBufferMemoryMinimalRay;
  gBufferMemoryMinimalRay.spreadAngle = float16_t(cb.screenSpacePixelSpreadHalfAngle);
  const MinimalRay minimalRay = minimalRayCreate(gBufferMemoryMinimalRay);
  Ray primaryRay;
  primaryRay.spreadAngle = minimalRay.spreadAngle;

  // Deserialize the Ray Interaction
  MinimalRayInteraction minimalRayInteraction = minimalRayInteractionReadFromGBuffer(
    originalPrimaryRay, compactedCoordinate, PrimaryViewDirection, PrimaryConeRadius);

  // Deserialize the Surface Interaction
  MinimalSurfaceInteraction minimalSurfaceInteraction = minimalSurfaceInteractionReadFromGBufferWithError(
    compactedCoordinate, PrimaryWorldPositionWorldTriangleNormal, PrimaryPositionError);

  // Deserialize the Surface Material Interaction
  PolymorphicSurfaceMaterialInteraction polymorphicSurfaceMaterialInteraction = polymorphicSurfaceMaterialInteractionReadFromGBuffer(
    pixelCoordinate, compactedCoordinate, pixelCoordinate,
    PrimaryWorldShadingNormal, PrimaryPerceptualRoughness, PrimaryAlbedo, PrimaryBaseReflectivity,
    SharedMaterialData0, SharedMaterialData1, SharedSurfaceIndex, SharedSubsurfaceData, SharedSubsurfaceDiffusionProfileData);

  // Perform next event estimation on cached emissive triangle list
  // Also add NEE sample to sample reservoir
  // ToDo - calculate non-Restir GI portion to secondary signal as well
#if INTEGRATE_NEE_RESTIR_GI
  ReSTIRGI_Reservoir resultReservoir = ReSTIRGI_Reservoir.createEmpty();
#endif
  if (cb.neeCacheArgs.enable && cb.neeCacheArgs.enableOnFirstBounce &&
      polymorphicSurfaceMaterialInteractionGetTypeHelper(polymorphicSurfaceMaterialInteraction) == surfaceMaterialTypeOpaque)
  {
    uint jitter = sampleUniformIntRng(rtxdiRNG);
    NEECell cell = NEECache.getCell(NEECache.pointToOffset(minimalSurfaceInteraction.position, minimalSurfaceInteraction.geometryNormal, jitter));
    if (cell.isValid())
    {
      int candidateCount = cell.getCandidateCount();
      bool reshuffleResilience = cb.neeCacheArgs.enableReshuffleResilience;

      OpaqueSurfaceMaterialInteraction opaqueSurfaceMaterialInteraction = opaqueSurfaceMaterialInteractionCreate(polymorphicSurfaceMaterialInteraction);

      LightSample lightSample;
      bool usedCachedSample = false;
      int primitiveIndex = 0;
      NEECandidate candidate;

      if (candidateCount > 0)
      {
        float lightObjectPdf = 0;
        candidate = cell.sampleCandidate(RAB_GetNextRandom(rtxdiRNG), lightObjectPdf);
        primitiveIndex = candidate.getPrimitiveID();
        vec3 uvw = vec3(RAB_GetNextRandom(rtxdiRNG), RAB_GetNextRandom(rtxdiRNG), RAB_GetNextRandom(rtxdiRNG));
        float triangleArea;
        float spreadAngle = getLobeAngleFromMaterial(opaqueSurfaceMaterialInteraction);
        lightSample = NEECacheUtils.calculateLightSampleFromCandidate(
          candidate.getSurfaceID(), primitiveIndex, candidate.getRange(), PrimitiveIDPrefixSum, uvw, lightObjectPdf, minimalSurfaceInteraction.position,
          minimalRayInteraction.coneRadius, spreadAngle, triangleArea, true, kFootprintFromRayOriginClamped);
      }
      else if (reshuffleResilience)
      {
        // Fallback: candidates lost or reshuffled (BLAS rebuild changed prim count).
        // Use cached world-space samples preserved by the update shader.
        uint triangleID;
        float spreadAngle = getLobeAngleFromMaterial(opaqueSurfaceMaterialInteraction);
        lightSample = cell.getCachedLightSample(RAB_GetNextRandom(rtxdiRNG), minimalSurfaceInteraction.position,
          minimalRayInteraction.coneRadius, spreadAngle, triangleID);
        usedCachedSample = true;
        // Invalidate cached samples whose pdf became zero (e.g. triangle faces away
        // from the current shading point) to prevent NaN in MIS weight division.
        if (lightSample.solidAnglePdf <= 0)
        {
          lightSample.radiance = 0;
        }
      }

      if (any(lightSample.radiance > 0))
      {
        bool isVisible = false;
        vec3 diffuseLight = 0;
        vec3 specularLight = 0;
        vec3 inputDirection = normalize(lightSample.position - minimalSurfaceInteraction.position);
        float brdfSampleSolidAnglePdf = opaqueSurfaceMaterialInteractionCalcSolidAnglePdf(opaqueSurfaceMaterialInteraction, minimalRayInteraction, inputDirection);
        float misWeight = lightSample.solidAnglePdf / (brdfSampleSolidAnglePdf + lightSample.solidAnglePdf);
        lightSample.radiance *= misWeight;

        evaluateUnshadowedLight(lightSample, opaqueSurfaceMaterialInteraction, minimalRayInteraction, inputDirection, diffuseLight, specularLight);

        uint8_t rayMask = OBJECT_MASK_OPAQUE | (geometryFlags.objectMask & OBJECT_MASK_ALL_DYNAMIC);
        rayMask |= (cb.enableIndirectAlphaBlendShadows) ? OBJECT_MASK_ALPHA_BLEND : 0;

        bool pomOpaqueSurfaceEncountered = cb.pomEnableNEECache && opaqueSurfaceMaterialInteractionHasHeightTexture(opaqueSurfaceMaterialInteraction);
        float4 texcoordBounds = 0..xxxx;
        if (cb.enableUvBoundsLooping)
        {
          texcoordBounds = SharedTextureCoordBounds[compactedCoordinate];
        }

        isVisible = evalNEESecondary(
          lightSample, invalidRayPortalIndex, geometryFlags.portalSpace, rayMask, pomOpaqueSurfaceEncountered,
          geometryFlags.isViewModel, primaryRay,
          minimalRayInteraction, minimalSurfaceInteraction, opaqueSurfaceMaterialInteraction,
          diffuseLight, specularLight,
          SharedSurfaceIndex[compactedCoordinate],
          SharedTextureCoord[compactedCoordinate],
          texcoordBounds);

        // Coordinate of a training path in NRC training pixel coordinate space
        uvec2 nrcTrainingPixelCoordinate;
        bool hasNrcTrainingPath = false;

        if (cb.enableNrc)
        {
          // Resampling picks a cell's query pixel out of pixel activity, so the deterministic lattice would credit
          // this radiance to a cell whose path was drawn from some other pixel.
          hasNrcTrainingPath = Nrc::calculateNrcTrainingPathForQueryPixel(
            pixelCoordinate, cb.sparseRenderingArgs.resampledNrcTrainingPaths,
            NrcTrainingQueryReservoir, cb.nrcArgs, nrcTrainingPixelCoordinate);
        }

        // Feed back to NEE cache hash tasks (skip when using cached samples — triangleID may be stale)
        if ((!usedCachedSample || !reshuffleResilience)
          && any(diffuseLight + specularLight) > 0
          && (hasNrcTrainingPath
              || (pixelCoordinate.x + pixelCoordinate.y) % 4 == 0))
        {
          int prefixTask = NEECacheUtils.convertIDToPrefixSumID(candidate.getSurfaceID(), primitiveIndex, PrimitiveIDPrefixSum);
          if (cb.neeCacheArgs.enableSpatialReuse)
          {
            jitter = sampleUniformIntRng(rtxdiRNG);
            cell = NEECache.getCell(NEECache.pointToOffset(minimalSurfaceInteraction.position, minimalSurfaceInteraction.geometryNormal, jitter));
          }
          cell.insertSlotTask(prefixTask, diffuseLight + specularLight, false);
        }

        indirectDiffuseOutput.xyz += diffuseLight;
        indirectSpecularOutput.xyz += specularLight;

        // Add the sampled NEE Cache light radiance to NRC training paths
        if (hasNrcTrainingPath)
        {
          const uint bounceIndex = 0;
          const vec3 neeRadiance = diffuseLight + specularLight;
          addRadianceToNrcTrainingPathVertex(nrcTrainingPixelCoordinate, bounceIndex, neeRadiance);
        }

#if INTEGRATE_NEE_RESTIR_GI
        if (isVisible)
        {
          ReSTIRGI_Reservoir neeSample = ReSTIRGI_Reservoir.createEmpty();
          neeSample.M = 1;
          neeSample.avgWeight = 1;
          neeSample.flagsAndVirtualFraction = 0;
          neeSample.radiance = vec3(0);
          neeSample.setPortalID(RESTIR_GI_INVALID_INDIRECT_LIGHT_PORTAL_ID);
          neeSample.position = lightSample.position;
          neeSample.normal = lightSample.normal;
          // TODO: The radiance value is stored in 16bit floats and clamping is needed to avoid NaN issue.
          // Need to move clamping to the ReSTIRGI_Reservoir::pack() function.
          neeSample.radiance = min(lightSample.radiance / lightSample.solidAnglePdf, float16Max);
          neeSample.setVirtualFraction(0.0);

          // Only ReSTIR GI's target PDF needs the full surface.
          const RAB_Surface surface = RAB_GetGBufferSurface(pixelCoordinate, false, compactedCoordinate);
          float wi = RAB_GetGITargetPdfForSurface(neeSample.radiance, neeSample.position, surface);
          resultReservoir.update(wi, neeSample, 0.5);
        }
#endif
      }
    }
  }

#if INTEGRATE_NEE_RESTIR_GI
  RAB_StoreGIReservoir(resultReservoir, pixelCoordinate, ReSTIRGI_GetInitSamplePage());
#endif

  PrimaryIndirectDiffuseLobeRadianceHitDistance[compactedCoordinate] = indirectDiffuseOutput;
  PrimaryIndirectSpecularLobeRadianceHitDistance[compactedCoordinate] = indirectSpecularOutput;
}
