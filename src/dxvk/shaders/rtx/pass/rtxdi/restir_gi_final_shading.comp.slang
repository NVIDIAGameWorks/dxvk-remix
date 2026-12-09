/*
* Copyright (c) 2022-2026, NVIDIA CORPORATION. All rights reserved.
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
#define RAB_HAS_CURRENT_GBUFFER 1
#define RAB_HAS_RESTIR_GI_RESERVOIRS 1
#define OPAQUE_MATERIAL_USE_POM 1

#include "rtx/pass/common_bindings.slangh"
#include "rtx/pass/rtxdi/restir_gi_final_shading_bindings.slangh"
#include "rtx/utility/gbuffer_helpers.slangh"
#include "rtx/utility/debug_view_helpers.slangh"
#include "rtx/algorithm/integrator_helpers.slangh"
#include "rtxdi/DlssEnhancementFilterFunctions.slangh"

#define RESTIR_GI_BOILING_FILTER_MIN_LANE_COUNT 32
#define RESTIR_GI_BOILING_FILTER_GROUP_SIZE 8

static const int misDisabledMode = 0;
static const int misRoughnessMode = 1;
static const int misParallaxMode = 2;

groupshared vec2 s_weights[(RESTIR_GI_BOILING_FILTER_GROUP_SIZE * RESTIR_GI_BOILING_FILTER_GROUP_SIZE + RESTIR_GI_BOILING_FILTER_MIN_LANE_COUNT - 1) / RESTIR_GI_BOILING_FILTER_MIN_LANE_COUNT];
groupshared uint s_count[(RESTIR_GI_BOILING_FILTER_GROUP_SIZE * RESTIR_GI_BOILING_FILTER_GROUP_SIZE + RESTIR_GI_BOILING_FILTER_MIN_LANE_COUNT - 1) / RESTIR_GI_BOILING_FILTER_MIN_LANE_COUNT];

// Parallax MIS measures how good a neighbor sample can contribute to current pixel's specular lobe.
// Suppose the current pixel is borrowing a sample from a neighbor with distance neighborDistance, the sample is
// inside the neighbor's specular lobe. We calculate it's possible input direction to current pixel, corrected
// by parallax. Later we calculate original direction's BRDF value and parallax corrected direction's BRDF value,
// and use their ratio to determine MIS weight.
vec3 getParallaxDirection(vec3 position, vec3 samplePosition, vec3 normal, vec3 viewDirection)
{
  float depth = length(cameraGetWorldPosition(cb.camera) - position);
  float neighborDistance = depth * cb.reSTIRGIMISParallaxAmount;
  vec3 incidentDirection = normalize(samplePosition - position);
  vec3 bidirection = normalize(cross(normal, incidentDirection));
  if (dot(bidirection, viewDirection) < 0.0f)
  {
    bidirection *= -1.0f;
  }
  vec3 testPoint = samplePosition + bidirection * neighborDistance;
  return normalize(testPoint - position);
}

void applyBoilingFilter(uint2 threadIndex, uint2 LocalIndex, float boilingFilterMultiplier, inout vec3 diffuseLight, inout vec3 specularLight, inout ReSTIRGI_Reservoir spatialReservoir)
{
  // The following code is borrowed from RTXDI SDK. Unlike RTXDI, we use boiling filter to
  // filter fireflies in the ReSTIR output data. Those fireflies may not be filtered by denoisers
  // due to small normal details. We calculate the output samples' local average and use that
  // to remove outliers.

  // Start with average nonzero weight within the wavefront
  vec2 luminance = vec2(calcBt709Luminance(diffuseLight), calcBt709Luminance(specularLight));
  vec2 waveWeight = WaveActiveSum(luminance);
  uint waveCount = WaveActiveCountBits(spatialReservoir.avgWeight > 0);

  // Store the results of each wavefront into shared memory
  uint linearThreadIndex = LocalIndex.x + LocalIndex.y * RESTIR_GI_BOILING_FILTER_GROUP_SIZE;
  uint waveIndex = linearThreadIndex / WaveGetLaneCount();

  if (WaveIsFirstLane())
  {
      s_weights[waveIndex] = waveWeight;
      s_count[waveIndex] = waveCount;
  }

  GroupMemoryBarrierWithGroupSync();

  // Reduce the per-wavefront averages into a global average using one wavefront
  if (linearThreadIndex < (RESTIR_GI_BOILING_FILTER_GROUP_SIZE * RESTIR_GI_BOILING_FILTER_GROUP_SIZE + WaveGetLaneCount() - 1) / WaveGetLaneCount())
  {
      waveWeight = s_weights[linearThreadIndex];
      waveCount = s_count[linearThreadIndex];

      waveWeight = WaveActiveSum(waveWeight);
      waveCount = WaveActiveSum(waveCount);

      if (linearThreadIndex == 0)
      {
          s_weights[0] = (waveCount > 0) ? (waveWeight / float(waveCount)) : 0.0;
      }
  }

  GroupMemoryBarrierWithGroupSync();

  // Read the per-group average and apply the threshold
  vec2 averageNonzeroWeight = s_weights[0];
  if (spatialReservoir.M >= cb.temporalHistoryLength)
  {
    if (calcBt709Luminance(specularLight) > averageNonzeroWeight.y * cb.boilingFilterRemoveReservoirThreshold)
    {
      spatialReservoir.M = 0;
      RAB_StoreGIReservoir(spatialReservoir, threadIndex, ReSTIRGI_GetSpatialOutputPage());
    }

    if (calcBt709Luminance(diffuseLight) > averageNonzeroWeight.x * boilingFilterMultiplier)
    {
      diffuseLight *= averageNonzeroWeight.x / calcBt709Luminance(diffuseLight);
    }
    if (calcBt709Luminance(specularLight) > averageNonzeroWeight.y * boilingFilterMultiplier)
    {
      specularLight *= averageNonzeroWeight.y / calcBt709Luminance(specularLight);
    }
  }
}

SurfaceMaterialInteractionSplitWeight calcGiProjectedWeight(
  OpaqueSurfaceMaterialInteraction material,
  MinimalRayInteraction rayInteraction,
  vec3 direction)
{
  SurfaceMaterialInteractionSplitWeight weight =
    opaqueSurfaceMaterialInteractionCalcProjectedWeight(material, rayInteraction, direction);
  if (cb.sssArgs.disableThinOpaqueInSecondaryRays &&
      isThinOpaqueSubsurfaceMaterial(material))
  {
    weight.diffuseTransmissionWeight = vec3(0.0f);
  }
  return weight;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint2 threadIndex : SV_DispatchThreadID, uint2 LocalIndex : SV_GroupThreadID)
{
  if (any(threadIndex >= cb.camera.resolution))
    return;

  const Camera camera = cb.camera;

  // Note: Re-derive the original primary ray direction.
  const Ray originalPrimaryRay = rayCreatePrimaryFromPixel(camera, threadIndex);

  RNG rng = createRNG(uvec2(threadIndex), cb.frameIdx);

  const GeometryFlags geometryFlags = geometryFlagsReadFromGBuffer(threadIndex, SharedFlags);
  const bool gBufferMiss = isGBufferMiss(threadIndex, PrimaryConeRadius);

  MinimalRayInteraction minimalRayInteraction = (MinimalRayInteraction)0;
  MinimalSurfaceInteraction minimalSurfaceInteraction = (MinimalSurfaceInteraction)0;
  PolymorphicSurfaceMaterialInteraction polymorphicSurfaceMaterialInteraction = (PolymorphicSurfaceMaterialInteraction)0;
  ReSTIRGI_Reservoir spatialReservoir = ReSTIRGI_Reservoir.createEmpty();

  if (!gBufferMiss)
  {
    // Deserialize the Ray Interaction
    minimalRayInteraction = minimalRayInteractionReadFromGBuffer(
      originalPrimaryRay, threadIndex, PrimaryViewDirection, PrimaryConeRadius);

    // Deserialize the Surface Interaction
    minimalSurfaceInteraction = minimalSurfaceInteractionReadFromGBufferWithError(
      threadIndex, PrimaryWorldPositionWorldTriangleNormal, PrimaryPositionError);

    // Deserialize the Surface Material Interaction
    // Sparse rendering is off whenever ReSTIR GI runs, so the GBuffer is addressed by pixel coordinate.
    polymorphicSurfaceMaterialInteraction = polymorphicSurfaceMaterialInteractionReadFromGBuffer(
      threadIndex, threadIndex, threadIndex, PrimaryWorldShadingNormal, PrimaryPerceptualRoughness, PrimaryAlbedo, PrimaryBaseReflectivity,
      SharedMaterialData0, SharedMaterialData1, SharedSurfaceIndex, SharedSubsurfaceData, SharedSubsurfaceDiffusionProfileData);

    spatialReservoir = RAB_LoadGIReservoir(threadIndex, ReSTIRGI_GetSpatialOutputPage());
  }

  vec3 filterColor = vec3(1);
  bool staleSample = false;
  if (gBufferMiss || all(minimalSurfaceInteraction.position == spatialReservoir.position))
  {
    filterColor = vec3(0);
  }
  else if (cb.enableReSTIRGIFinalVisibility || cb.reSTIRGIBiasCorrectionMode == RTXDI_BIAS_CORRECTION_PAIRWISE_RAY_TRACED)
  {
    uint8_t portalID = ReSTIRGI_PortalID2BitTo8Bit(spatialReservoir.getPortalID());
    if (portalID == invalidRayPortalIndex || portalID < cb.numActiveRayPortals)
    {
      uint8_t rayMask = OBJECT_MASK_OPAQUE | (geometryFlags.objectMask & OBJECT_MASK_ALL_DYNAMIC);
      rayMask |= (cb.enableIndirectAlphaBlendShadows) ? OBJECT_MASK_ALPHA_BLEND : 0;

      // Use non-zero cone spread angle to reduce noise if there are alpha tested objects, like the fences in the portal game.
      // The value is based on experiment. If incorrect shadows are observed, a smaller value should be used.
      float coneSpreadAngle = 0.025f;
      vec3 samplePosition = spatialReservoir.getVisibilityPoint(minimalSurfaceInteraction.position);
      uint primarySurfaceIndex = cb.pomEnableReSTIRGI && polymorphicSurfaceMaterialInteractionHasHeightTexture(polymorphicSurfaceMaterialInteraction) ?
        uint(SharedSurfaceIndex[threadIndex]) : SURFACE_INDEX_INVALID;

      // Enable visibility validation when spatial reservoir is not inside portal, and from an opaque hit point.
      // If the actual hit distance is beyond sampleDistance * validSampleMaxRange, the sample should be invalidated because the surface is no longer there.
      // If the actual hit distance is within sampleDistance * [visibleSampleMinRange, validSampleMaxRange], the sample is valid and the surface is visible to that sample.
      // If the actual hit distance is lower than sampleDistance * visibleSampleMinRange, the samle is valid but the surface is in the shadow area.
      const float visibleSampleMinRange = RAB_RESTIR_GI_VISIBILITY_SHORTENING;
      const float validSampleMaxRange = cb.reSTIRGIVisibilityValidationRange;
      const bool validateSamples = cb.enableReSTIRGIVisibilityValidation && portalID == invalidRayPortalIndex &&
       !spatialReservoir.getFlag(RESTIR_GI_FLAG_NON_OPAQUE_HIT) &&
       spatialReservoir.getVirtualFraction() == 0.0;
      float tMaxFactor = RAB_RESTIR_GI_VISIBILITY_SHORTENING;
      if (validateSamples)
      {
        // Extend rays to search actual surface
        tMaxFactor = validSampleMaxRange;
      }

      float4 texcoordBounds = 0..xxxx;
      if (cb.enableUvBoundsLooping)
      {
        texcoordBounds = SharedTextureCoordBounds[threadIndex];
      }

      // TODO: Why ignore SSS here?
      VisibilityResult visibility = traceVisibilityRay<visibilityModeEnablePom | visibilityModeAccurateHitDistance>(minimalSurfaceInteraction,
        samplePosition, rayMask, portalID,
        geometryFlags.portalSpace, geometryFlags.pomOpaqueSurfaceEncountered, 0, coneSpreadAngle, tMaxFactor, geometryFlags.isViewModel, 
        false, primarySurfaceIndex, SharedTextureCoord[threadIndex],
        /*isThinOpaqueSubsurface*/ false, /*shadingNormal*/ vec3(0.0f),
        /*clearOpaqueHitAttenuation*/ !validateSamples,
        texcoordBounds);

      filterColor = visibility.attenuation;      
      if (validateSamples && !visibility.hasPOMHit)
      {
        const float3 cameraPosition = cameraGetWorldPosition(camera);
        float sampleDistance = length(samplePosition - minimalSurfaceInteraction.position);
        if (!visibility.hasOpaqueHit)
        {
          // Hit point is beyond search range, visibility has changed.
          // Always keep samples whose sampleDistance is too small to improve stability, the threshold is based on experiments.
          const float minValidDistanceRatio = 0.01;
          if (sampleDistance > length(cameraPosition - minimalSurfaceInteraction.position) * minValidDistanceRatio)
          {
            staleSample = true;
          }
        }
        else if (visibility.hitDistance < sampleDistance * visibleSampleMinRange)
        {
          // Hit point is shorter than expected, surface is in shadow
          filterColor = 0.0;
        }
      }
    }
    else
    {
      filterColor = vec3(0);
    }
  }

  vec3 diffuseLight = vec3(0);
  vec3 specularLight = vec3(0);
  float initialWeight = 1;
  float restirWeight = 0;
  float VdotN = dot(minimalRayInteraction.viewDirection, minimalSurfaceInteraction.geometryNormal);
  if (!gBufferMiss && polymorphicSurfaceMaterialInteractionGetTypeHelper(polymorphicSurfaceMaterialInteraction) == surfaceMaterialTypeOpaque)
  {
    OpaqueSurfaceMaterialInteraction material = opaqueSurfaceMaterialInteractionCreate(polymorphicSurfaceMaterialInteraction);

    // Adjust primary base reflectivity based on opacity. For more details, see integrate.slangh, but do note ReSTIR GI needs to read from an un-adjusted
    // primary base reflectivity, so it cannot be adjusted in the typical direct integration pass if ReSTIR GI is enabled, and thus has to happen here. When
    // ReSTIR GI is disabled this code will not run and thus double-adjustment will not happen either.
    const vec3 adjustedBaseReflectivity = opaqueSurfaceMaterialGetAdjustedBaseReflectivity(material);
    if (geometryFlags.primarySelectedIntegrationSurface)
    {
      imageStore(PrimaryBaseReflectivity, threadIndex, vec4(adjustedBaseReflectivity, 0.0f));
    }

    // Calulate MIS weight
    if (any(filterColor > vec3(0)))
    {
      vec3 L = normalize(spatialReservoir.position - minimalSurfaceInteraction.position);
      SurfaceMaterialInteractionSplitWeight brdf = calcGiProjectedWeight(material, minimalRayInteraction, L);

      diffuseLight  = spatialReservoir.radiance * (brdf.diffuseReflectionWeight + brdf.diffuseTransmissionWeight) * spatialReservoir.avgWeight;
      specularLight = spatialReservoir.radiance * brdf.specularReflectionWeight * spatialReservoir.avgWeight;

      // Calculate MIS weight
      if (geometryFlags.primarySelectedIntegrationSurface && cb.reSTIRGIMISMode != misDisabledMode)
      {
        ReSTIRGI_Reservoir initialReservoir = RAB_LoadGIReservoir(threadIndex, ReSTIRGI_GetInitSamplePage());

        vec3 L0 = normalize(initialReservoir.position - minimalSurfaceInteraction.position);


        // Calculate MIS weight for restir output
        SurfaceMaterialInteractionSplitWeight brdf0 = calcGiProjectedWeight(material, minimalRayInteraction, L0);

        bool useRoughnessMIS = cb.reSTIRGIMISMode == misRoughnessMode;
        vec3 parallaxL, parallaxL0;
        if (useRoughnessMIS)
        {
          material.isotropicRoughness = max(material.isotropicRoughness, cb.reSTIRGIMISRoughness);
          material.anisotropicRoughness = max(material.anisotropicRoughness, vec2(cb.reSTIRGIMISRoughness));
          parallaxL = L;
          parallaxL0 = L0;
        }
        else
        {
          parallaxL  = getParallaxDirection(minimalSurfaceInteraction.position, spatialReservoir.position, material.shadingNormal, minimalRayInteraction.viewDirection);
          parallaxL0 = getParallaxDirection(minimalSurfaceInteraction.position, initialReservoir.position, material.shadingNormal, minimalRayInteraction.viewDirection);
        }

        SurfaceMaterialInteractionSplitWeight roughBrdf = calcGiProjectedWeight(material, minimalRayInteraction, parallaxL);
        restirWeight = 1.0 - RAB_GetInitialSampleMISWeight(roughBrdf.specularReflectionWeight, brdf.specularReflectionWeight);

        // Calculate MIS weight for initial sample.
        // ReSTIR GI cannot handle transmissive rays. In that case, the initialWeight is 1.
        if (dot(parallaxL0, material.shadingNormal) > 0)
        {
          SurfaceMaterialInteractionSplitWeight roughBrdf0 = calcGiProjectedWeight(material, minimalRayInteraction, parallaxL0);
          initialWeight = RAB_GetInitialSampleMISWeight(roughBrdf0.specularReflectionWeight, brdf0.specularReflectionWeight);
        }

        // The above MIS cannot work well in very low roughness case because of floating point precision,
        // transition to initial samples in that case.
        const float fullMISRoughness = RAB_RESTIR_GI_DELTA_ROUGHNESS;
        const float noMISRoughness = 0.01;
        const float misWeight = saturate((material.isotropicRoughness - noMISRoughness) / (fullMISRoughness - noMISRoughness));
        initialWeight = lerp(1.0, initialWeight, misWeight);
        restirWeight = lerp(0.0, restirWeight, misWeight);
      }
    }
  }


  // Boiling filter
  // Apply a boiling filter only to thread groups that fully fit within screen bounds
  // Note that invalid pixel threads with gBufferMiss == true are also active in the boiling filter, because the filter requires them for
  // some gathering calculation.
  float boilingFilterMultiplier = lerp(cb.boilingFilterLowerThreshold, cb.boilingFilterHigherThreshold, VdotN);
  uint2 groupCornerThreadID = threadIndex & ~(RESTIR_GI_BOILING_FILTER_GROUP_SIZE - 1);
  if (cb.enableReSTIRGIBoilingFilter && all(groupCornerThreadID + RESTIR_GI_BOILING_FILTER_GROUP_SIZE - 1 < cb.camera.resolution))
  {
    applyBoilingFilter(threadIndex, LocalIndex, boilingFilterMultiplier, diffuseLight, specularLight, spatialReservoir);
  }

  // Early out if the primary surface was a miss or if the indirect integrator was not selected
  // to output indirect lighting information
  if (gBufferMiss)
  {
    // Note: Ensure zeros and a proper miss value is written to the Primary Indirect Diffuse/Specular texture
    // on miss to match logic in the typiacl Integration pass (as denoisers or other passes may get confused
    // with uninitialized data in these textures in miss regions).
    PrimaryIndirectDiffuseLobeRadianceHitDistance[threadIndex] = vec4(vec3(0), kEmptyPixelHitDistance);
    PrimaryIndirectSpecularLobeRadianceHitDistance[threadIndex] = vec4(vec3(0), kEmptyPixelHitDistance);
    return;
  }

  // Set reservoir flags
  bool needToStoreReservoir = false;
  if (all(filterColor == vec3(0)))
  {
    spatialReservoir.setFlag(RESTIR_GI_FLAG_OCCLUDED_SAMPLE);

    const bool removeOccludedSamples = false;

    if (removeOccludedSamples)
    {
      spatialReservoir.M = 0;
    }

    needToStoreReservoir = true;
  }

  // Invalidate stale sample by setting its history length to 0
  if (staleSample)
  {
    spatialReservoir.M = 0;
    needToStoreReservoir = true;
  }

  if (needToStoreReservoir)
  {
    RAB_StoreGIReservoir(spatialReservoir, threadIndex, ReSTIRGI_GetSpatialOutputPage());
  }
  
  // Restir GI processes primary surface data, but it can produce dense output, so doesn't need to skip secondary pixels
  // Add ReSTIR GI contribution to indirect light buffers, MIS is needed here.
  {
    float hitDistance = length(spatialReservoir.position - minimalSurfaceInteraction.position);
    vec4 diffuseOutput = sanitizeRadianceHitDistance(diffuseLight, hitDistance);
    vec4 specularOutput = sanitizeRadianceHitDistance(specularLight, hitDistance);

    const bool useDiffuseMIS = false;
    if (cb.reSTIRGIMISMode != misDisabledMode)
    {
      vec4 initialDiffuseOutput = PrimaryIndirectDiffuseLobeRadianceHitDistance[threadIndex];
      vec4 initialSpecularOutput = PrimaryIndirectSpecularLobeRadianceHitDistance[threadIndex];

      if (useDiffuseMIS)
      {
        diffuseOutput = initialDiffuseOutput * initialWeight + diffuseOutput * restirWeight;
      }
      specularOutput = initialSpecularOutput * initialWeight + specularOutput * restirWeight;

      specularOutput.a = initialSpecularOutput.a;
      diffuseOutput.a = initialDiffuseOutput.a; 
    }

    // Note: These outputs include radiance often even if the Hit T value is 0 due to not being selected for integration. This indicates NRD
    // should fill in the Hit T value but also use the radiance as-is. This works because the diffuse/specular data is not stochastically selected
    // unlike we do in indirect integration typically, but rather is a more "solid" signal.
    PrimaryIndirectDiffuseLobeRadianceHitDistance[threadIndex] = diffuseOutput;
    PrimaryIndirectSpecularLobeRadianceHitDistance[threadIndex] = specularOutput;
  }

  // DLSS enhancement
  vec2 factor = vec2(1);
  if (cb.enableEnhanceBSDFDetail && all(minimalSurfaceInteraction.position != spatialReservoir.position))
  {
    if (cb.enhanceBSDFIndirectMode == 0)
    {
      const float3 cameraPosition = cameraGetWorldPosition(camera);
      ReSTIRGI_Reservoir temporalReservoir = RAB_LoadGIReservoir(threadIndex, ReSTIRGI_GetTemporalOutputPage());

      // NOTE: The offset pattern must match the pattern in ReSTIRGI_GetDlssEnhancementIndirectFactorLaplacian in RTXDI
      uint16_t opacityMask = 0;
      [unroll]
      for (int i = 0; i < 5; ++i)
      {
        int2 offset;
        switch (i)
        {
          case 0: offset = int2( 0,  0); break;
          case 1: offset = int2( 1,  0); break;
          case 2: offset = int2( 0,  1); break;
          case 3: offset = int2(-1,  0); break;
          case 4: offset = int2( 0, -1); break;
        }
        const uint opacityData = SharedMaterialData0[threadIndex + offset];
        const float opacity = unorm8ToF32(uint8_t(opacityData >> 8));
        opacityMask |= uint16_t(opacity < 1.0f ? 0 : (1 << i));
      }

      factor = ReSTIRGI_GetDlssEnhancementIndirectFactorLaplacian(
        (int2)threadIndex, cameraPosition, minimalSurfaceInteraction.position, opacityMask,
        spatialReservoir, temporalReservoir,
        cb.enhanceBSDFIndirectLightMinRoughness, vec2(0.01f, 0.01f), vec2(10000.0f));

      factor = pow(factor, vec2(cb.enhanceBSDFIndirectLightPower));
      factor = clamp(factor, vec2(0.0), vec2(cb.enhanceBSDFIndirectLightMaxValue));
    }
    else if (cb.enhanceBSDFIndirectMode == 1)
    {
      factor = ReSTIRGI_GetDlssEnhancementIndirectFactorNormalDifference(
        (int2)threadIndex, minimalSurfaceInteraction.position, minimalSurfaceInteraction.geometryNormal, spatialReservoir,
        cb.enhanceBSDFIndirectLightMinRoughness, vec2(0.05f, 0.01f), vec2(1.0f, 100.0f));

      // Scale and clamp factor
      factor = pow(factor, cb.enhanceBSDFIndirectLightPower * vec2(1.5f, 0.5f));
      factor = clamp(factor, vec2(0.0), vec2(cb.enhanceBSDFIndirectLightMaxValue));
    }
  }
  BSDFFactor2[threadIndex] = vec2(factor);

  if (cb.debugView == DEBUG_VIEW_RESTIR_GI_FINAL_SHADING)
  {
    storeInDebugView(threadIndex, vec3(initialWeight, restirWeight, 0));
  }
  else if (cb.debugView == DEBUG_VIEW_RESTIR_GI_VIRTUAL_HIT_T)
  {
    float totalLength = length(spatialReservoir.position - minimalSurfaceInteraction.position);
    float virtualFraction = spatialReservoir.getVirtualFraction();
    storeInDebugView(threadIndex, virtualFraction / (totalLength + 0.001));
  }
  else if (cb.debugView == DEBUG_VIEW_RESTIR_GI_VISIBILITY_INVALID_SAMPLES)
  {
    storeInDebugView(threadIndex, staleSample);
  }
  else if (cb.debugView == DEBUG_VIEW_NAN)
  {
    bool isValid = true;

    // DEBUG_VIEW_RESTIR_GI_FINAL_SHADING
    isValid &= isValidValue(vec3(initialWeight, restirWeight, 0));

    // DEBUG_VIEW_RESTIR_GI_VIRTUAL_HIT_T
    isValid &= isValidValue(spatialReservoir.getVirtualFraction());

    // Skipped - as it's a simple bool state
    // DEBUG_VIEW_RESTIR_GI_VISIBILITY_INVALID_SAMPLES

    accumulateInDebugViewAnd(threadIndex, isValid);
  }
}
