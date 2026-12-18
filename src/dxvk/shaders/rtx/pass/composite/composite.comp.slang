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
#include "rtx/concept/surface_material/surface_material.h"
#include "rtx/pass/composite/composite_bindings.slangh"

#include "rtx/pass/composite/composite_args.h"
#include "rtx/pass/composite/composite.slangh"

#include "rtx/utility/common.slangh"
#include "rtx/utility/packing.slangh"
#include "rtx/utility/noise.slangh"
#include "rtx/utility/color.slangh"
#include "rtx/utility/froxel.slangh"
#include "rtx/utility/brdf.slangh"
#include "rtx/concept/surface_material/translucent_surface_material.slangh"
#include "rtx/utility/demodulate_helpers.slangh"
#include "rtx/utility/debug_view_helpers.slangh"
#include "rtx/concept/camera/camera.slangh"
#include "rtx/concept/surface/alpha_blend_surface.slangh"
#include "rtx/utility/geometry_flags.slangh"
#include "rtx/pass/post_fx/post_fx_motion_blur_geometry_flags.slangh"

#include "rtx/algorithm/volume_composite_helpers.slangh"
#include "rtx/algorithm/accumulate.slangh"
#include "rtx/algorithm/view_distance.slangh"
#include "rtx/pass/sparse_rendering/sparse_rendering.slangh"
#include "rtx/pass/sparse_rendering/compact_active_pixels.slangh"

void preCompositeDebugView(uint2 pixelCoordinate, uint2 compactedCoordinate, bool pixelIsActive)
{
  // Debug views that need to run before the active early-out so they cover every pixel.
  switch(cb.debugViewIdx)
  {
  case DEBUG_VIEW_SPARSE_RENDERING_PIXEL_SAMPLING_RATE:
    storeInDebugView(pixelCoordinate, SparseRenderingPixelSamplingRate[pixelCoordinate]);
    break;
  case DEBUG_VIEW_DENOISED_PRIMARY_INDIRECT_DIFFUSE_RADIANCE:
  case DEBUG_VIEW_DENOISED_PRIMARY_INDIRECT_DIFFUSE_HIT_T:
    // Inactive pixels have no compacted radiance and keep the cleared value.
    if (cb.enableSeparatedDenoisers && pixelIsActive)
    {
      storeInDebugView(pixelCoordinate, PrimaryIndirectDiffuseRadianceHitDistance[compactedCoordinate]);
    }
    break;
  case DEBUG_VIEW_DENOISED_PRIMARY_INDIRECT_SPECULAR_RADIANCE:
  case DEBUG_VIEW_DENOISED_PRIMARY_INDIRECT_SPECULAR_HIT_T:
    if (cb.enableSeparatedDenoisers && pixelIsActive)
    {
      storeInDebugView(pixelCoordinate, PrimaryIndirectSpecularRadianceHitDistance[compactedCoordinate]);
    }
    break;

  case DEBUG_VIEW_SPARSE_RENDERING_ACTIVE_PIXELS_OUTPUT_SCALE:
  {
    const float rate = SparseRenderingPixelSamplingRate[pixelCoordinate];
    storeInDebugView(pixelCoordinate, rate > 0.f ? calculateRadianceScaleFromSamplingRate(rate, cb.sparseRenderingArgs) : 0.f);
    break;
  }

  // Shows the rate relative to its 5x5 neighborhood's average, halved, so mid grey is an even density and white is twice it.
  case DEBUG_VIEW_SPARSE_RENDERING_RATE_CONTRAST:
  {
    const int2 maxPixel = int2(cb.camera.resolution) - 1;
    float rateSum = 0.0f;
    [unroll]
    for (int y = -2; y <= 2; ++y)
    {
      [unroll]
      for (int x = -2; x <= 2; ++x)
      {
        rateSum += SparseRenderingPixelSamplingRate[clamp(int2(pixelCoordinate) + int2(x, y), int2(0, 0), maxPixel)];
      }
    }

    const float averageRate = rateSum / 25.0f;
    const float rate = SparseRenderingPixelSamplingRate[pixelCoordinate];
    storeInDebugView(pixelCoordinate, averageRate > 0.0f ? 0.5f * rate / averageRate : 0.0f);
    break;
  }

  case DEBUG_VIEW_SPARSE_RENDERING_ACTIVE_PIXELS_MASK:
  {
    if (isActivePixelFromMask(SparseRenderingActivePixelMask, pixelCoordinate))
    {
      storeInDebugView(pixelCoordinate, 1.0);
    }
    break;
  }

  case DEBUG_VIEW_NAN:
  {
    bool isValid = true;
    // DEBUG_VIEW_SPARSE_RENDERING_PIXEL_SAMPLING_RATE / _ACTIVE_PIXELS_OUTPUT_SCALE
    isValid &= isValidValue(SparseRenderingPixelSamplingRate[pixelCoordinate]);
    // DEBUG_VIEW_SPARSE_RENDERING_ACTIVE_PIXELS_MASK
    isValid &= isValidValue(float(isActivePixelFromMask(SparseRenderingActivePixelMask, pixelCoordinate)));

    accumulateInDebugViewAnd(pixelCoordinate, isValid);
    break;
  }
  }
}

void updateAlphaBlendDebugView(
  uint2 pixelCoordinate,
  AlphaBlendSurface surface)
{
  // Output Debug Information
  switch(cb.debugViewIdx)
  {
  case DEBUG_VIEW_STOCHASTIC_ALPHA_BLEND_COLOR:
    storeInDebugView(pixelCoordinate, surface.isValid() ? surface.color.rgb : f16vec3(1,0,1));
    break;
  case DEBUG_VIEW_STOCHASTIC_ALPHA_BLEND_NORMAL:
    storeInDebugView(pixelCoordinate, surface.isValid() ? surface.normal : f16vec3(0));
    break;
  case DEBUG_VIEW_STOCHASTIC_ALPHA_BLEND_GEOMETRY_HASH:
    storeInDebugView(pixelCoordinate, r5g6b5ToColor(surface.geometryHash));
    break;    
  case DEBUG_VIEW_STOCHASTIC_ALPHA_BLEND_BACKGROUND_TRANSPARENCY:
    storeInDebugView(pixelCoordinate, surface.backgroundTransparency);
    break;
  }
}

void postCompositeDebugView(
  uint2 pixelCoordinate,
  GeometryFlags geometryFlags,
  bool pixelIsActive)
{
  // Output Debug Information
  switch(cb.debugViewIdx)
  {
  case DEBUG_VIEW_GEOMETRY_FLAGS_FIRST_SAMPLED_LOBE_IS_SPECULAR:
    storeInDebugView(pixelCoordinate, geometryFlags.firstSampledLobeIsSpecular);
    break;
  case DEBUG_VIEW_RAY_RECONSTRUCTION_HIT_DISTANCE:
    if (cb.writeRayReconstructionHitDistance)
    {
      storeInDebugView(pixelCoordinate, RayReconstructionHitDistanceOutput[pixelCoordinate] / 1000.0);
    }
    break;
  case DEBUG_VIEW_SPARSE_RENDERING_ACTIVE_THREADS:
    if (pixelIsActive)
    {
      storeInDebugView(pixelCoordinate, 1.0);
    }
    break;

  case DEBUG_VIEW_NAN:
  {
    bool isValid = true;
    // DEBUG_VIEW_GEOMETRY_FLAGS_FIRST_SAMPLED_LOBE_IS_SPECULAR
    isValid &= isValidValue(float(geometryFlags.firstSampledLobeIsSpecular));
    // DEBUG_VIEW_RAY_RECONSTRUCTION_HIT_DISTANCE
    if (cb.writeRayReconstructionHitDistance)
    {
      isValid &= isValidValue(RayReconstructionHitDistanceOutput[pixelCoordinate]);
    }

    accumulateInDebugViewAnd(pixelCoordinate, isValid);
    break;
  }
  }
}

// Loads the secondary (PSR) radiance contribution. RR consumes the raw combined signal directly;
// other upscalers retain the NRD unpack and remodulation path.
vec3 loadSecondaryRadiance(
  uint2 compactedCoordinate,
  GeometryFlags geometryFlags,
  vec3 secondaryAlbedo,
  vec3 secondarySpecularAlbedo,
  vec3 secondaryAttenuation)
{
  if (!geometryFlags.secondarySurfaceMask)
  {
    return vec3(0);
  }

  vec3 secondaryCombinedDiffuseRadiance = SecondaryCombinedDiffuseRadianceHitDistance[compactedCoordinate].xyz;
  vec3 secondaryCombinedSpecularRadiance = SecondaryCombinedSpecularRadianceHitDistance[compactedCoordinate].xyz;

  if (!cb.compositeSecondaryCombinedDiffuse)
  {
    secondaryCombinedDiffuseRadiance = vec3(0);
  }
  if (!cb.compositeSecondaryCombinedSpecular)
  {
    secondaryCombinedSpecularRadiance = vec3(0);
  }

  if (cb.useRayReconstruction)
  {
    return (secondaryCombinedDiffuseRadiance + secondaryCombinedSpecularRadiance) * secondaryAttenuation;
  }

  unpackDenoiserRadiance(secondaryCombinedDiffuseRadiance, cb.secondaryCombinedDenoiser);
  unpackDenoiserRadiance(secondaryCombinedSpecularRadiance, cb.secondaryCombinedDenoiser);

  return (secondaryCombinedDiffuseRadiance * secondaryAlbedo +
          secondaryCombinedSpecularRadiance * secondarySpecularAlbedo) * secondaryAttenuation;
}

// Loads, combines, and remodulates the primary direct + indirect radiance contribution.
// Caller must gate this on pixelIsActive — the radiance inputs are only valid on active pixels.
vec3 loadPrimaryRadiance(
  uint2 pixelCoordinate,
  uvec2 compactedCoordinate,
  vec3 primaryAlbedo,
  vec3 primarySpecularAlbedo,
  vec3 primaryAttenuation,
  float perceptualRoughness,
  bool primaryMiss)
{
  // In combined-denoiser mode the indirect radiance is combined in the direct buffer.
  vec3 primaryDirectDiffuseRadiance = PrimaryDirectDiffuseRadianceHitDistance[compactedCoordinate].xyz;
  vec3 primaryDirectSpecularRadiance = PrimaryDirectSpecularRadianceHitDistance[compactedCoordinate].xyz;

  unpackDenoiserRadiance(primaryDirectDiffuseRadiance, cb.primaryDirectDenoiser);
  unpackDenoiserRadiance(primaryDirectSpecularRadiance, cb.primaryDirectDenoiser);

  vec3 primaryIndirectDiffuseRadiance = vec3(0);
  vec3 primaryIndirectSpecularRadiance = vec3(0);

  if (cb.enableSeparatedDenoisers)
  {
    if (cb.usePostFilter)
    {
      primaryIndirectDiffuseRadiance = applyPostFilter(PrimaryIndirectDiffuseRadianceHitDistance, pixelCoordinate, cb.primaryIndirectDenoiser);
      primaryIndirectSpecularRadiance = applyPostFilter(PrimaryIndirectSpecularRadianceHitDistance, pixelCoordinate, cb.primaryIndirectDenoiser);
    }
    else
    {
      primaryIndirectDiffuseRadiance = PrimaryIndirectDiffuseRadianceHitDistance[compactedCoordinate].xyz;
      primaryIndirectSpecularRadiance = PrimaryIndirectSpecularRadianceHitDistance[compactedCoordinate].xyz;

      unpackDenoiserRadiance(primaryIndirectDiffuseRadiance, cb.primaryIndirectDenoiser);
      unpackDenoiserRadiance(primaryIndirectSpecularRadiance, cb.primaryIndirectDenoiser);
    }
  }

  if (!cb.compositePrimaryDirectDiffuse)
  {
    primaryDirectDiffuseRadiance = vec3(0);
  }
  if (!cb.compositePrimaryDirectSpecular)
  {
    primaryDirectSpecularRadiance = vec3(0);
  }
  if (!cb.compositePrimaryIndirectDiffuse)
  {
    primaryIndirectDiffuseRadiance = vec3(0);
  }
  if (!cb.compositePrimaryIndirectSpecular)
  {
    primaryIndirectSpecularRadiance = vec3(0);
  }

  vec2 bsdfFactor = vec2(1);
  if (cb.enableRtxdi)
  {
    bsdfFactor = BSDFFactor[compactedCoordinate].xy;
  }

  vec2 bsdfFactor2 = vec2(1);
  if (cb.enableReSTIRGI)
  {
    bsdfFactor2 = BSDFFactor2[pixelCoordinate].xy;
  }

  if (cb.enhanceAlbedo && cb.enableReSTIRGI)
  {
    // Note: this is not a reachable path when Sparse Rendering is enabled (bsdfFactor2.x == 1.0f),
    // since only NRC path is supported. Otherwise, this would have to be done for inactive pixels as well.
    PrimaryAlbedo[compactedCoordinate].xyz = primaryAlbedo * sqrt(bsdfFactor2.x);
  }

  vec3 primaryCombinedDiffuseRadiance;
  vec3 primaryCombinedSpecularRadiance;

  if (cb.enableSeparatedDenoisers)
  {
    primaryCombinedDiffuseRadiance = primaryDirectDiffuseRadiance * bsdfFactor.x + primaryIndirectDiffuseRadiance * bsdfFactor2.x;
    primaryCombinedSpecularRadiance = primaryDirectSpecularRadiance * bsdfFactor.y + primaryIndirectSpecularRadiance * bsdfFactor2.y;
  }
  else
  {
    bsdfFactor.x = clamp(bsdfFactor.x, 0.7f, 1.3f);
    bsdfFactor = 0.5f * (bsdfFactor + bsdfFactor2);
    primaryCombinedDiffuseRadiance = primaryDirectDiffuseRadiance * bsdfFactor.x;
    primaryCombinedSpecularRadiance = primaryDirectSpecularRadiance * bsdfFactor.y;
  }

  float roughnessFactor = 1.0f;
  if (cb.demodulateRoughness)
  {
    roughnessFactor = getRoughnessDemodulationFactor(perceptualRoughness, cb.roughnessDemodulationOffset);
  }

  vec3 remodulatedTotalPrimaryRadiance =
    (primaryCombinedDiffuseRadiance * primaryAlbedo +
     primaryCombinedSpecularRadiance * primarySpecularAlbedo / roughnessFactor) * primaryAttenuation;

  if (cb.enableReSTIRGI)
  {
    float specularWeight = pow(perceptualRoughness, cb.pixelHighlightReuseStrength);
    LastFinalOutput[pixelCoordinate] = primaryMiss
      ? vec4(0)
      : vec4(primaryIndirectDiffuseRadiance, calcBt709Luminance(primaryIndirectSpecularRadiance) / roughnessFactor * specularWeight);
  }

  return primaryMiss ? cb.clearColorFinalColor : remodulatedTotalPrimaryRadiance;
}

void loadInputRadiance(
  uint2 pixelCoordinate,
  uvec2 compactedCoordinate,
  GeometryFlags geometryFlags,
  bool pixelIsActive,
  vec3 primaryAlbedo,
  vec3 primarySpecularAlbedo,
  vec3 primaryAttenuation,
  vec3 secondaryAlbedo,
  vec3 secondarySpecularAlbedo,
  vec3 secondaryAttenuation,
  float perceptualRoughness,
  bool primaryMiss,
  out vec3 sharedRadiance,
  out vec3 remodulatedTotalPrimaryRadiance,
  out vec3 remodulatedTotalSecondaryRadiance)
{
  // Shared radiance (emissive + pre-attenuated layers) is addressed by pixel in every mode.
  sharedRadiance = vec3(SharedRadianceRG[pixelCoordinate].xy, SharedRadianceB[pixelCoordinate]);

  // Inactive pixels take default flags with no secondary surface, so this returns zero there.
  remodulatedTotalSecondaryRadiance = loadSecondaryRadiance(
    compactedCoordinate, geometryFlags,
    secondaryAlbedo, secondarySpecularAlbedo, secondaryAttenuation);

  remodulatedTotalPrimaryRadiance = vec3(0);
  if (pixelIsActive)
  {
    remodulatedTotalPrimaryRadiance = loadPrimaryRadiance(
      pixelCoordinate,
      compactedCoordinate,
      primaryAlbedo, primarySpecularAlbedo, primaryAttenuation,
      perceptualRoughness, primaryMiss);
  }
}

vec3 integrateVolumetricTransmittance(
  inout RNG randomState,
  const VolumeArgs volumeArgs,
  const float timeMS,
  const bool primaryMiss,
  const vec3 startPosition,
  const float hitDistance,
  const vec3 viewDir)
{
  if (!volumeArgs.enable)
  {
    return vec3(1.0f);
  }

  const VolumeDefinitionCamera camera = volumeArgs.cameras[froxelVolumeMain];
  float maxPathDistance = primaryMiss
    ? volumeArgs.froxelMaxDistance
    : hitDistance - (volumeArgs.froxelMaxDistance / volumeArgs.froxelDepthSlices) * volumeArgs.depthOffset;
  maxPathDistance = clamp(maxPathDistance, 0.0f, volumeArgs.froxelMaxDistance);

  const vec3 targetPosition = startPosition + viewDir * maxPathDistance;
  const vec3 startPositionTranslated = worldToTranslatedWorld(camera, startPosition);
  const vec3 targetPositionTranslated = worldToTranslatedWorld(camera, targetPosition);
  const vec3 targetVector = targetPositionTranslated - startPositionTranslated;
  const uint numSteps = volumeArgs.froxelDepthSlices / 4;

  vec3 previousTranslatedWorldPosition = startPositionTranslated;
  vec3 accumulatedTransmittance = vec3(1.0f);

  for (uint z = 0; z < numSteps; z++)
  {
    const float t = (float(z + 1) + getNextSampleBlueNoise(randomState)) / float(numSteps + 1);
    const float nonlinearT = pow(t, volumeArgs.froxelDepthSliceDistributionExponent);
    const vec3 currentTranslatedWorldPosition = startPositionTranslated + targetVector * nonlinearT;
    const float stepSize = length(currentTranslatedWorldPosition - previousTranslatedWorldPosition);
    const float density = sampleDensityField(
      volumeArgs,
      camera,
      previousTranslatedWorldPosition,
      currentTranslatedWorldPosition,
      stepSize,
      timeMS);

    accumulatedTransmittance *= calcVolumetricAttenuation(
      volumeArgs,
      camera,
      false,
      stepSize,
      previousTranslatedWorldPosition,
      viewDir,
      density);
    previousTranslatedWorldPosition = currentTranslatedWorldPosition;
  }

  if (primaryMiss)
  {
    accumulatedTransmittance *= calcVolumetricAttenuation(
      volumeArgs, camera, true, 0.0f, previousTranslatedWorldPosition, viewDir);
  }
  else if (hitDistance > volumeArgs.froxelMaxDistance)
  {
    accumulatedTransmittance *= calcVolumetricAttenuation(
      volumeArgs,
      camera,
      false,
      hitDistance - volumeArgs.froxelMaxDistance,
      previousTranslatedWorldPosition,
      viewDir);
  }

  return accumulatedTransmittance;
}

void applyVolumetricLighting(
  uint2 pixelCoordinate,
  inout RNG randomState,
  CameraDirections primaryRayDirections,
  bool pixelIsActive,
  bool primaryMiss,
  float viewDistance,
  float radianceScale,
  float volumetricRadianceScale,
  vec3 remodulatedTotalSecondaryRadiance,
  vec3 sharedRadiance,
  out vec3 volumetricPreintegratedRadiance,
  out vec3 volumeAttenuation,
  out vec3 controlMaskVolumeAttenuation,
  out vec3 alphaBlendOutput,
  out float backgroundAlpha,
  out vec3 radianceOutput)
{
  // Override the default volume sampling RNG seed offset
  setVolumeSamplingRngSeed(1);

  // Calculate volumetric radiance and attenuation if volumetric lighting is enabled

  volumetricPreintegratedRadiance = vec3(0);
  volumeAttenuation = vec3(1);
  controlMaskVolumeAttenuation = vec3(1);
  alphaBlendOutput = vec3(0);
  backgroundAlpha = 1.0f;

  // Note: This is only evaluated when volumetrics are enabled, no external check is needed.
  // Todo: Using Primary linear view Z for now, not the best option as this does not work with PSR (among other effects like
  // Portals and particles), but fine for initial testing.
  // Skipped at union-inactive pixels: the integration is expensive and its result only contributes
  // through paths gated on remodulated radiance, which is zero at those pixels anyway.
  // When sparse volumetrics is disabled for this pixel's primary classification, volumetrics run at
  // every pixel (full rate) and are not scaled below.
  const bool fullRateVolumetrics = primaryMiss
    ? !bool(cb.sparseRenderingArgs.enableSparseVolumetricsPrimaryMiss)
    : !bool(cb.sparseRenderingArgs.enableSparseVolumetricsPrimaryHit);
  if (pixelIsActive || fullRateVolumetrics)
  {
    vec2 volumeUV = cameraPixelCoordinateToScreenUV(cb.camera, pixelCoordinate);
    volumeUV.x /= cb.volumeArgs.numFroxelVolumes;
    integrateVolumetricNEE(
      randomState, VolumeFilteredRadianceAge, VolumeFilteredRadianceY, VolumeFilteredRadianceCoCg,
      cb.volumeArgs, cb.timeSinceStartMS, pixelCoordinate, volumeUV, primaryMiss, cameraGetWorldPosition(cb.camera), viewDistance, primaryRayDirections.worldDirection,
      volumetricPreintegratedRadiance, volumeAttenuation);
    controlMaskVolumeAttenuation = volumeAttenuation;
  }
  else
  {
    // The control mask remains dense when volumetric radiance integration uses sparse pixels.
    // Dense sky composition also needs the transmittance at inactive misses, since the sky is attenuated by it.
    const bool denseSky = primaryMiss && !cb.sparseRenderingArgs.enableSparsePrimaryRayMissComposition;
    if (cb.enableDlssNrVolumetricControlMask || denseSky)
    {
      RNG transmittanceRandomState = randomState;
      const vec3 transmittance = integrateVolumetricTransmittance(
        transmittanceRandomState,
        cb.volumeArgs,
        cb.timeSinceStartMS,
        primaryMiss,
        cameraGetWorldPosition(cb.camera),
        viewDistance,
        primaryRayDirections.worldDirection);
      controlMaskVolumeAttenuation = transmittance;
      if (denseSky)
      {
        volumeAttenuation = transmittance;
      }
    }
  }

  // Stochastic alpha blend

  if (cb.enableStochasticAlphaBlend)
  {    
    AlphaBlendSurface surface = AlphaBlendSurface.createFromPacked(AlphaBlendGBuffer[pixelCoordinate], cb.alphaBlendSurfacePackMult);
    vec3 cameraPosition = cameraGetWorldPosition(cb.camera);

    // composite_alpha_blend only writes the radiance where the surface is valid.
    vec4 centerLight = vec4(0.0f);
    if (surface.isValid())
    {
      centerLight = AlphaBlendRadiance[pixelCoordinate];
    }

    bool discardPixel = cb.stochasticAlphaBlendDiscardBlackPixel && all(centerLight.xyz == 0);

    if (!discardPixel && surface.isValid())
    {
      vec3 particleNormal = surface.normal;
      backgroundAlpha = surface.backgroundTransparency;

      vec4 totalLight = vec4(centerLight.xyz, 1);

      if (cb.stochasticAlphaBlendEnableFilter)
      {
        float minHitT = surface.hitT;
        float maxHitT = surface.hitT;
        float4 multilayerLight = totalLight;
        for (int i = 0; i < 25; ++i)
        {
          int2 offset = int2(i % 5, i / 5) - 2;
          if (all(offset == 0))
          {
            continue;
          }
          int2 neighborPixel = clamp(int2(pixelCoordinate) + offset * 2, int2(0), cb.camera.resolution - 1);

          AlphaBlendSurface neighborSurface = AlphaBlendSurface.createFromPacked(AlphaBlendGBuffer[neighborPixel], cb.alphaBlendSurfacePackMult);
          if (neighborSurface.isValid())
          {
            const CameraDirections neighborRayDirections = cameraPixelCoordinateToDirection(cb.camera, neighborPixel.xy);
            vec3 neighborPosition = cameraPosition + neighborSurface.hitT * neighborRayDirections.worldDirection;

            const float transparencyBandwidth = 0.05;
            const float distanceWeight = 0.5;
            float weight = exp(
              -abs(neighborSurface.backgroundTransparency - surface.backgroundTransparency) / transparencyBandwidth +
              // Note: Convert offset to float to avoid need for integer dot product Vulkan feature to be enabled.
              -distanceWeight * dot(float2(offset), float2(offset))
            );

            minHitT = min(minHitT, neighborSurface.hitT);
            maxHitT = max(maxHitT, neighborSurface.hitT);

            vec4 neighborLight = AlphaBlendRadiance[neighborPixel];
            multilayerLight += vec4(neighborLight.xyz * weight, weight);
          }
        }
        multilayerLight.rgb /= multilayerLight.w;

        float depthRange = maxHitT - minHitT;
        float depthBandwidth = 0.05;
        totalLight.xyz = lerp(totalLight.xyz, multilayerLight.xyz, saturate(depthRange / surface.hitT / depthBandwidth));
      }
      alphaBlendOutput = totalLight.xyz;

      if (cb.volumeArgs.enable)
      {
        float alphaBlendSurfaceLinearViewZ = surface.hitT * primaryRayDirections.viewDirection.z;

        vec2 volumeUV = cameraPixelCoordinateToScreenUV(cb.camera, pixelCoordinate);
        volumeUV.x /= cb.volumeArgs.numFroxelVolumes;
        
        vec3 alphaVolumetricPreintegratedRadiance = vec3(0.0f, 0.0f, 0.0f);
        vec3 alphaVolumetricAttenuation = vec3(1.0f, 1.0f, 1.0f);
        integrateVolumetricNEE(
          randomState, VolumeFilteredRadianceAge, VolumeFilteredRadianceY, VolumeFilteredRadianceCoCg,
          cb.volumeArgs, cb.timeSinceStartMS, pixelCoordinate, volumeUV, false, cameraGetWorldPosition(cb.camera), surface.hitT, primaryRayDirections.worldDirection,
          alphaVolumetricPreintegratedRadiance, alphaVolumetricAttenuation);

        alphaBlendOutput *= alphaVolumetricAttenuation * (1 - backgroundAlpha);
        alphaBlendOutput += alphaVolumetricPreintegratedRadiance * (1 - backgroundAlpha);
      }
      else
      {
        const vec4 fogColor = calculateFog(surface.hitT);
        alphaBlendOutput = alphaBlendOutput * (1.0f - fogColor.a) + fogColor.rgb * fogColor.a;
        alphaBlendOutput *= (1 - backgroundAlpha);
      }

      // No sparse compensation scaling: alphaBlendOutput is already a dense per-pixel signal.
      // composite_alpha_blend writes AlphaBlendRadiance at every valid surface,
      // and it undoes the sparse scale of the neighbor radiance it samples, so there are no sparse holes to compensate for.
      // Applying radianceScale here would over-count active pixels and amplify surfaces seen
      // through alpha-blended particles.

      if (surface.hasEmissive)
      {
        alphaBlendOutput += sharedRadiance;
      }
    }

    updateAlphaBlendDebugView(pixelCoordinate, surface);
  }

  radianceOutput = volumetricPreintegratedRadiance * volumetricRadianceScale;
  radianceOutput += remodulatedTotalSecondaryRadiance * volumeAttenuation;
}

// Returns the sky radiance along the primary ray before attenuation
vec3 calculateSkyRadiance(
  uint2 pixelCoordinate,
  CameraDirections primaryRayDirections,
  bool primaryMiss,
  float radianceScale)
{
  // A zero scale marks an inactive sparse miss, whose sky comes from ray reconstruction.
  if (!primaryMiss || radianceScale == 0.f)
  {
    return vec3(0.0f);
  }

  vec3 skyRadiance;
  if (cb.skyUseProbeForPrimaryRays)
  {
    skyRadiance = cb.skyBrightness * SkyProbe.SampleLevel(primaryRayDirections.worldDirection, 0);
  }
  else
  {
    vec2 screenUV = cameraPixelCoordinateToScreenUV(cb.camera, pixelCoordinate);
    skyRadiance = cb.skyBrightness * SkyLight.SampleLevel(screenUV, 0);
  }

  if (cb.sparseRenderingArgs.mode != SparseRenderingMode::Off &&
      cb.sparseRenderingArgs.enableSparsePrimaryRayMissComposition)
  {
    skyRadiance *= radianceScale;
  }

  return skyRadiance;
}

// Returns the transmittance of the fog, and outputs the fog radiance blended in.
float applyFog(
  float viewDistance,
  float radianceScale,
  inout vec3 radianceOutput,
  out vec3 fogRadiance)
{
  fogRadiance = vec3(0.0f);
  if (cb.volumeArgs.enable)
  {
    return 1.0f; // Volumetric fog is applied in volume integration
  }

  // Todo: Using view distance is a bit of a hack here, the primary emissive contribution will not be fully weighted correctly
  // as emissive hits will be over-attenuated.
  vec4 fogColor = calculateFog(viewDistance);

  if (cb.sparseRenderingArgs.mode != SparseRenderingMode::Off)
  {
    fogColor.xyz *= radianceScale;
  }

  // Blend fog over output
  radianceOutput = lerp(radianceOutput, fogColor.rgb, fogColor.a);
  fogRadiance = fogColor.rgb * fogColor.a;

  return 1.0f - fogColor.a;
}

// Sparse rendering scale for sky and fog in-scatter: 1 / rate at active sparse misses, 0 at inactive ones, otherwise 1.
float calculateRadianceScale(uint2 pixelCoordinate, bool pixelIsActive, bool primaryMiss)
{
  // Hits blend fog at every pixel, so only sparse misses need a scale.
  if (cb.sparseRenderingArgs.mode == SparseRenderingMode::Off ||
      !primaryMiss ||
      !cb.sparseRenderingArgs.enableSparsePrimaryRayMissComposition)
  {
    return 1.f;
  }

  if (!pixelIsActive)
  {
    // Inactive misses get no sky or fog in-scatter; active misses carry both at 1 / rate for ray reconstruction.
    return 0.f;
  }

  return calculateRadianceScaleFromSamplingRate(SparseRenderingPixelSamplingRate[pixelCoordinate], cb.sparseRenderingArgs);
}

// Volumetric in-scatter is integrated at active pixels independently of sparse sky composition; full-rate volumetrics need no scale.
float calculateVolumetricRadianceScale(uint2 pixelCoordinate, bool pixelIsActive, bool primaryMiss)
{
  const bool sparseVolumetrics = primaryMiss
    ? bool(cb.sparseRenderingArgs.enableSparseVolumetricsPrimaryMiss)
    : bool(cb.sparseRenderingArgs.enableSparseVolumetricsPrimaryHit);
  if (!pixelIsActive || cb.sparseRenderingArgs.mode == SparseRenderingMode::Off || !sparseVolumetrics)
  {
    return 1.f;
  }

  return calculateRadianceScaleFromSamplingRate(SparseRenderingPixelSamplingRate[pixelCoordinate], cb.sparseRenderingArgs);
}

vec4 compositeResult(
  uint2 pixelCoordinate,
  uvec2 compactedCoordinate,
  bool pixelIsActive,
  GeometryFlags geometryFlags,
  float primaryLinearViewZ,
  bool primaryMiss,
  out float controlMaskTransmittance,
  out float noiselessLuminance,
  out vec3 colorBeforeTransparency)
{
  RNG randomState = createRNG(pixelCoordinate, cb.frameIdx, 0);

  // Load GBuffer Information.
  // Inactive pixels have no compacted slot.
  // The primary reads are therefore gated on activity, and the default flags of inactive pixels skip the secondary reads.
  vec3 primaryAttenuation = vec3(0);
  vec3 primaryAlbedo = vec3(0);
  vec3 primarySpecularAlbedo = vec3(0);
  float perceptualRoughness = 0.0f;
  vec3 secondaryAttenuation = vec3(0);
  vec3 secondaryAlbedo = vec3(0);
  vec3 secondarySpecularAlbedo = vec3(0);
  if (geometryFlags.secondarySurfaceMask)
  {
    // NV-DXVK start: Preserve emissive camera gain in composite.
    secondaryAttenuation = unpackAttenuation(imageLoad(SecondaryAttenuation, ivec2(compactedCoordinate)));
    // NV-DXVK end
    secondaryAlbedo = SecondaryAlbedo[compactedCoordinate].xyz;
    secondarySpecularAlbedo = SecondarySpecularAlbedo[compactedCoordinate].xyz;
  }
  if (pixelIsActive)
  {
    // NV-DXVK start: Preserve emissive camera gain in composite.
    primaryAttenuation = unpackAttenuation(PrimaryAttenuation[compactedCoordinate]);
    // NV-DXVK end
    primaryAlbedo = PrimaryAlbedo[compactedCoordinate].xyz;
    primarySpecularAlbedo = PrimarySpecularAlbedo[compactedCoordinate].xyz;
    perceptualRoughness = PrimaryVirtualWorldNormalPerceptualRoughness[compactedCoordinate].w;
  }

  // Reconstruct the primary ray direction and view hit distance for the current pixel

  const CameraDirections primaryRayDirections = cameraPixelCoordinateToDirection(cb.camera, pixelCoordinate);
  const vec3 viewPosition = cameraReconstructViewPosition(cb.camera, primaryRayDirections.viewDirection, primaryLinearViewZ);
  // Note: Should be equal to the virtual hit distance just without needing to read it (since we need the linear view Z in world space for
  // other calculations here anyways and can just use it to reconstruct this).
  const float viewDistance = length(viewPosition);

  vec3 sharedRadiance;
  vec3 remodulatedTotalPrimaryRadiance;
  vec3 remodulatedTotalSecondaryRadiance;

  vec3 volumetricPreintegratedRadiance;
  vec3 volumeAttenuation;
  vec3 controlMaskVolumeAttenuation;
  vec3 alphaBlendOutput;
  float backgroundAlpha;
  vec3 radianceOutput;
  vec3 sharedFinalOutput;

  const float radianceScale = calculateRadianceScale(pixelCoordinate, pixelIsActive, primaryMiss);
  const float volumetricRadianceScale = calculateVolumetricRadianceScale(pixelCoordinate, pixelIsActive, primaryMiss);

  // Load Input Radiance
  loadInputRadiance(
    pixelCoordinate, compactedCoordinate, geometryFlags, pixelIsActive,
    primaryAlbedo, primarySpecularAlbedo, primaryAttenuation,
    secondaryAlbedo, secondarySpecularAlbedo, secondaryAttenuation,
    perceptualRoughness, primaryMiss,
    sharedRadiance,
    remodulatedTotalPrimaryRadiance, remodulatedTotalSecondaryRadiance);

  // For RR's color before transparency guide the gbuffer stores the radiance at the first opaque surface
  // Add the transparent layers' radiance and transmittance to the frame here (but keep the guide as is)
  vec3 foregroundRadiance = vec3(0.0f);
  vec3 foregroundAttenuation = vec3(1.0f);
  vec3 backgroundLitRadiance = vec3(0.0f);
  vec3 backgroundSharedRadiance = vec3(0.0f);
  if (cb.writeColorBeforeTransparencyGuide)
  {
    foregroundRadiance = PrimaryForegroundRadiance[pixelCoordinate].rgb;
    foregroundAttenuation = unpackAttenuation(PrimaryForegroundAttenuation[pixelCoordinate]);
    backgroundLitRadiance = remodulatedTotalPrimaryRadiance + remodulatedTotalSecondaryRadiance;
    backgroundSharedRadiance = sharedRadiance;

    sharedRadiance = foregroundRadiance + sharedRadiance * foregroundAttenuation;
    remodulatedTotalSecondaryRadiance *= foregroundAttenuation;
    // Miss takes the clear color without attenuating it
    if (!primaryMiss)
    {
      remodulatedTotalPrimaryRadiance *= foregroundAttenuation;
    }
  }

  // Calculate volumetric lighting
  applyVolumetricLighting(
    pixelCoordinate, randomState, primaryRayDirections, pixelIsActive, primaryMiss, viewDistance,
    radianceScale, volumetricRadianceScale, remodulatedTotalSecondaryRadiance, sharedRadiance,
    volumetricPreintegratedRadiance, volumeAttenuation, controlMaskVolumeAttenuation,
    alphaBlendOutput, backgroundAlpha, radianceOutput);

  // Calculate final combined radiance output
  // Note: The primary hit accumulated radiance value is not affected by the throughput (rather takes attenuation into account
  // while accumulating already), so it can be added in here without issue.
  radianceOutput += remodulatedTotalPrimaryRadiance * volumeAttenuation;

  // Tracks the part of the radiance that comes from sampling, through the same affine steps as the radiance.
  // The rest is what composite renders at every pixel whether or not it is active.
  vec3 sampledRadiance = (remodulatedTotalPrimaryRadiance + remodulatedTotalSecondaryRadiance) * volumeAttenuation;
  const bool sparseVolumetrics = primaryMiss
    ? bool(cb.sparseRenderingArgs.enableSparseVolumetricsPrimaryMiss)
    : bool(cb.sparseRenderingArgs.enableSparseVolumetricsPrimaryHit);
  if (sparseVolumetrics)
  {
    sampledRadiance += volumetricPreintegratedRadiance * volumetricRadianceScale;
  }

  // Note: Shared radiance should always be pre-attenuated so no need to factor that in here - it contains multiple layers of signal so each contribution must be attenuated inline.
  radianceOutput += sharedRadiance;

  // The color before transparency guide for RR repeats this composition without the transparent layers in front of the first opaque surface
  colorBeforeTransparency = vec3(0.0f);
  if (cb.writeColorBeforeTransparencyGuide)
  {
    colorBeforeTransparency = volumetricPreintegratedRadiance * volumetricRadianceScale;
    colorBeforeTransparency += backgroundLitRadiance * volumeAttenuation;
    colorBeforeTransparency += backgroundSharedRadiance;
  }

  // Add sky radiance
  // Foreground particles transmit only part of the sky behind them.
  const vec3 skyAttenuation = primaryMiss ? volumeAttenuation * unpackAttenuation(PrimarySkyAttenuation[pixelCoordinate]) : volumeAttenuation;
  // Under sparse miss composition, the sky and the fog at a miss are sampled.
  const bool isSparseMiss = primaryMiss && cb.sparseRenderingArgs.enableSparsePrimaryRayMissComposition;
  const vec3 missSkyRadiance = calculateSkyRadiance(pixelCoordinate, primaryRayDirections, primaryMiss, radianceScale);
  const vec3 skyContribution = missSkyRadiance * skyAttenuation;
  radianceOutput += skyContribution;
  // RR's guide sky keeps the camera medium's transmittance and leaves out the transparent layers in front
  vec3 backgroundSkyAttenuation = vec3(1.0f);
  if (cb.writeColorBeforeTransparencyGuide)
  {
    // Camera medium's transmittance is constant
    if (cb.startInMediumMaterialIndex != SURFACE_INDEX_INVALID)
    {
      backgroundSkyAttenuation = translucentSurfaceMaterialEvalInfiniteVolumeTransmittance(translucentSurfaceMaterialCreate(surfaceMaterials[cb.startInMediumMaterialIndex]));
    }
    colorBeforeTransparency += missSkyRadiance * volumeAttenuation * backgroundSkyAttenuation;
  }
  if (isSparseMiss)
  {
    sampledRadiance += skyContribution;
  }

  // Blend distant primary surfaces into the sky, keeping the volumetric inscattering in front of them
  // WARN: 'rtx.sparseRendering.enableSparsePrimaryRayMissComposition' ON makes the fade end shimmer against the sky
  bool blendIntoSky = cb.viewDistanceArgs.distanceMode == viewDistanceModeCoherentNoiseSmoothPrimary && !primaryMiss;

  // A PSR pixel that stores the miss view Z fades only when the view distance discarded the hit of its path.
  // A PSR path that left the scene already holds its attenuated sky.
  if (blendIntoSky && primaryLinearViewZ == cb.primaryDirectMissLinearViewZ)
  {
    blendIntoSky = packedFlagGet(PrimarySurfaceFlags[pixelCoordinate], kPrimarySurfaceFlagDiscardedPSRHit);
  }

  if (blendIntoSky)
  {
    const vec3 worldPosition = cameraGetWorldPosition(cb.camera) + primaryRayDirections.worldDirection * viewDistance;
    const float fade = calcViewDistanceFade(cb.viewDistanceArgs, cb.isZUp, cb.camera, worldPosition);
    if (fade > 0.0f)
    {
      // Only the distant surface fades. Particles in front of it keep their emission and transmission.
      // PrimarySkyAttenuation holds the sky's transmission through the layers in front of the first surface, saved before PSR.
      const vec3 foregroundTransmission = unpackAttenuation(PrimarySkyAttenuation[pixelCoordinate]);
      vec3 skyRadiance = PrimaryForegroundRadiance[pixelCoordinate].rgb + volumetricPreintegratedRadiance * volumetricRadianceScale;
      // The sky is attenuated as infinitely distant, as at primary misses.
      const VolumeDefinitionCamera volumeCamera = cb.volumeArgs.cameras[froxelVolumeMain];
      const vec3 skyVolumeAttenuation = volumeAttenuation * calcVolumetricAttenuation(
        cb.volumeArgs, volumeCamera, true, 0.0f, worldToTranslatedWorld(volumeCamera, worldPosition), primaryRayDirections.worldDirection);
      const vec3 fadeSkyRadiance = calculateSkyRadiance(pixelCoordinate, primaryRayDirections, true, radianceScale);
      const vec3 fadedSkyContribution = fadeSkyRadiance * skyVolumeAttenuation * foregroundTransmission;
      skyRadiance += fadedSkyContribution;
      radianceOutput = lerp(radianceOutput, skyRadiance, fade);

      if (cb.writeColorBeforeTransparencyGuide)
      {
        const vec3 skyRadianceBeforeTransparency = volumetricPreintegratedRadiance * volumetricRadianceScale +
          fadeSkyRadiance * skyVolumeAttenuation * backgroundSkyAttenuation;
        colorBeforeTransparency = lerp(colorBeforeTransparency, skyRadianceBeforeTransparency, fade);
      }

      // The sampled part fades toward the sky's own sampled part, as the misses above count it.
      vec3 skySampledRadiance = vec3(0.0f);
      if (sparseVolumetrics)
      {
        skySampledRadiance += volumetricPreintegratedRadiance * volumetricRadianceScale;
      }
      if (cb.sparseRenderingArgs.enableSparsePrimaryRayMissComposition)
      {
        skySampledRadiance += fadedSkyContribution;
      }
      sampledRadiance = lerp(sampledRadiance, skySampledRadiance, fade);
    }
  }

  // Apply fog
  vec3 fogRadiance;
  const float fogTransmittance = applyFog(viewDistance, radianceScale, radianceOutput, fogRadiance);
  sampledRadiance *= fogTransmittance;
  if (isSparseMiss)
  {
    sampledRadiance += fogRadiance;
  }
  controlMaskTransmittance = calcBt709Luminance(saturate(controlMaskVolumeAttenuation));
  controlMaskTransmittance *= fogTransmittance * backgroundAlpha;

  // The alpha-blended foreground borrows its lighting from active neighbors, so it counts as sampled.
  noiselessLuminance = calcBt709Luminance(max((radianceOutput - sampledRadiance) * backgroundAlpha, vec3(0.0f)));

  if (cb.enableCoverageAov != 0) {
    PrimaryCoverage[pixelCoordinate] = saturate(1.0f - PrimaryCoverage[pixelCoordinate] * backgroundAlpha);
  }

  // Combine the alpha-blended foreground with the background before upscaling.
  const vec3 finalOutput = radianceOutput * backgroundAlpha + alphaBlendOutput;

  if (cb.writeColorBeforeTransparencyGuide)
  {
    // RR reads any difference from the final output as a transparency so any samples without layers in front of the first opaque surface just get the final output value
    const bool hasTransparency = any(foregroundRadiance != vec3(0.0f)) || any(foregroundAttenuation != vec3(1.0f)) || backgroundAlpha != 1.0f || any(alphaBlendOutput != vec3(0.0f));
    colorBeforeTransparency = hasTransparency ? colorBeforeTransparency * fogTransmittance + fogRadiance : finalOutput;
  }

  return vec4(finalOutput, 1.f);
}

[shader("compute")]
[numthreads(COMPOSITE_THREAD_GROUP_WIDTH, COMPOSITE_THREAD_GROUP_HEIGHT, 1)]
void main(uint2 threadIndex : SV_DispatchThreadID, uint2 localIndex : SV_GroupThreadID)
{
  // Launched over the screen grid even with sparse rendering on,
  // because inactive pixels are still composited and the debug views below need every pixel.
  if (any(threadIndex >= cb.camera.resolution))
  {
    return;
  }

  uvec2 pixelCoordinate;
  uvec2 compactedCoordinate;
  const bool pixelIsActive = loadPixelCoordinate(
    threadIndex, ActiveLocalPixelCoords, TileActiveCounts,
    cb.camera.resolution, cb.sparseRenderingArgs,
    pixelCoordinate, compactedCoordinate);

  // Takes the resolved coordinates rather than the dispatch index, because the compaction table permutes pixels within each tile.
  preCompositeDebugView(pixelCoordinate, compactedCoordinate, pixelIsActive);

  // Load GBuffer Information.
  // Linear view Z is per pixel.
  // SharedFlags is compacted, so inactive pixels take default flags,
  // which have no PSR and no secondary surface and therefore also skip the secondary reads below.
  GeometryFlags geometryFlags = geometryFlagsDecode(uint16_t(0));
  if (pixelIsActive)
  {
    geometryFlags = geometryFlagsReadFromGBuffer(compactedCoordinate, SharedFlags);
  }
  const float primaryLinearViewZ = PrimaryLinearViewZ[pixelCoordinate];
  // Note: Relying on the same sentinel value outputted to the linear view Z which NRD relies on, so this is safe (and lets us not have to read
  // in the cone radius texture which typically contains the flag we use to determine this).
  bool primaryMiss = primaryLinearViewZ == cb.primaryDirectMissLinearViewZ
                     && !geometryFlags.performedAnyPSR();  // must not be PSR

  // Inactive pixels take default flags, so a PSR lobe that missed would pass the check above.
  if (primaryMiss && !pixelIsActive && usesPrimaryRayMissFlag(cb.sparseRenderingArgs))
  {
    primaryMiss = packedFlagGet(PrimarySurfaceFlags[pixelCoordinate], kPrimarySurfaceFlagPrimaryRayMiss);
  }

  // Written from composite (rather than the prepare RR pass) so the value is gated by sparse activity
  if (cb.writeRayReconstructionHitDistance)
  {
    float hitDistance = 0;
    if (pixelIsActive && !primaryMiss &&
        (cb.enableReSTIRGI || geometryFlags.firstSampledLobeIsSpecular))
    {
      hitDistance = PrimaryIndirectSpecularRadianceHitDistance[compactedCoordinate].a;
    }
    RayReconstructionHitDistanceOutput[pixelCoordinate] = hitDistance;
  }

  float controlMaskTransmittance;
  float noiselessLuminance;
  vec3 colorBeforeTransparency;
  vec4 finalOutput = compositeResult(
    pixelCoordinate, compactedCoordinate, pixelIsActive, geometryFlags, primaryLinearViewZ, primaryMiss,
    controlMaskTransmittance, noiselessLuminance, colorBeforeTransparency);

  if (cb.writeColorBeforeTransparencyGuide)
  {
    ColorBeforeTransparencyOutput[pixelCoordinate] = vec4(colorBeforeTransparency, 1.0f);
  }

  if (cb.sparseRenderingArgs.importanceArgs.useNoiselessShare)
  {
    NoiselessLuminanceOutput[pixelCoordinate] = noiselessLuminance;
  }

  if (cb.enableDlssNrVolumetricControlMask)
  {
    // Fog and alpha-blended volumetrics carry no stable surface detail for DLSS-NR to enhance.
    // Transmittance preserves the surface controls in clear regions and suppresses them as fog becomes opaque.
    const vec4 surfaceControlMask = DlssNrControlMask[pixelCoordinate];
    DlssNrControlMask[pixelCoordinate] = vec4(surfaceControlMask.rgb * controlMaskTransmittance, 1.f);
  }

  FinalOutput[pixelCoordinate] = accumulate(pixelCoordinate, finalOutput, cb.accumulationArgs, true, AccumulatedFinalOutput);

  // Note: we only debug output for active pixels
  postCompositeDebugView(pixelCoordinate, geometryFlags, pixelIsActive);
}
