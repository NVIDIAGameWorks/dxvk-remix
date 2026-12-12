/*
* Copyright (c) 2025-2026, NVIDIA CORPORATION. All rights reserved.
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

#include "rtx_option.h"
#include "rtx_resources.h"
#include "rtx_common_object.h"
#include "rtx/pass/sparse_rendering/sparse_rendering.h"

#include <memory>

namespace dxvk {

  class RtxContext;
  class DxvkDevice;
  class DxvkPipelineManager;
  class DxvkImageView;

  class SparseRendering : public CommonDeviceObject, public RtxPass {
  public:

    struct Options {
      RTX_OPTION_ARGS("rtx.sparseRendering", bool, enableSparseRendering, false,
        "Enables sparse rendering. When enabled, applies a per-pixel sampling rate across the screen. DLSS Ray Reconstruction is required.",
            args.environment = "RTX_SPARSE_RENDERING_ENABLE");

      RTX_OPTION_ENV("rtx.sparseRendering", SparseRenderingMode, mode, SparseRenderingMode::Uniform, "RTX_SPARSE_RENDERING_MODE",
        "Sparse rendering mode driving per-pixel sampling rate selection.\n"
        "Uniform (1): every pixel uses samplingRate directly.\n"
        "Importance (2): per-pixel importance from temporal variance, specular reflectance and a temporal residual is rescaled so the average matches samplingRate.");

      RTX_OPTION_ENV("rtx.sparseRendering", PerPixelRateNoiseSource, perPixelRateNoiseSource, PerPixelRateNoiseSource::BlueNoise128x128x64x8, "RTX_SPARSE_RENDERING_PER_PIXEL_RATE_NOISE_SOURCE",
        "Selects the noise source used to threshold per-pixel sampling rates.\n"
        "WhiteNoise (0): wangHash ~ white-noise.\n"
        "BlueNoise128x128x64x8 (1): 8 bit 128x128 blue-noise 64 frame length.");

      RTX_OPTION_ARGS("rtx.sparseRendering", float, samplingRate, 0.357f,
        "Per-pixel sampling rate.\n"
        "In Uniform mode this is the constant per-pixel rate. In Importance mode it is the target average rate.\n"
        "When enableAdaptiveSamplingRate is set, it applies at the reference internal resolution and other internal resolutions scale it, see samplingRateResolutionExponent.\n"
        "Graphics presets set it together with samplingRateResolutionExponent. The default is the Ultra preset's rate at 4K with DLSS Auto.\n"
        "Lower values boost performance at the cost of image detail and temporal stability.\n"
        "Range [0.0625, 1.0]. Rates below ~0.2 tend to suffer from undersampling and yield diminishing performance returns.\n"
        "Sparse rendering turns off when the scaled rate exceeds maxSamplingRate.",
        args.environment = "RTX_SPARSE_RENDERING_SAMPLING_RATE",
        // 1/255 is the absolute minimum, but 1/16 is a more reasonable lower bound for image quality. Even 1/16 will show temporal instabilities but tends to not be catastrophic.
        // Second, there are diminishing returns on performance with lower rates so aggressive rates don't provide much more performance but can cause very bad image quality.
        args.minValue = 1.0f / 16.0f,
        args.maxValue = 1.0f,
        args.flags = RtxOptionFlags::UserSetting);

      RTX_OPTION("rtx.sparseRendering", bool, enableAdaptiveSamplingRate, true,
        "Picks the sampling rate automatically for the current resolution. Use the quality option to further tune the balance of performance and quality.\n"
        "When disabled, samplingRate is used as is at every resolution.");

      RTX_OPTION_ARGS("rtx.sparseRendering", float, samplingRateResolutionExponent, 0.69f,
        "Scales samplingRate by the reference internal resolution's pixel count divided by the current internal resolution's pixel count, raised to this exponent.\n"
        "Graphics presets set it together with samplingRate.\n"
        "The scaled rate stays within samplingRate's range. 0 applies samplingRate at every resolution, and 1 keeps the number of active pixels constant.",
        args.minValue = 0.0f,
        args.maxValue = 1.0f,
        args.flags = RtxOptionFlags::UserSetting);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, quality, 0.5f,
        "Trades performance for image quality when auto scaling is enabled.\n"
        "0.5 is the default and recommended value, 1 gives the highest quality and 0 the highest performance.\n"
        "Values toward 1 can raise the rate above maxSamplingRate, which turns sparse rendering off.\n"
        "The auto scaled rate is already adjusted for each graphics preset and resolution, so this is meant for slight fine tuning.\n"
        "Setting it too low is not recommended, since image quality degrades quickly at low rates.\n"
        "Adjusts the rate that auto scaling calculates from samplingRate and samplingRateResolutionExponent.",
        args.environment = "RTX_SPARSE_RENDERING_QUALITY",
        args.minValue = 0.0f,
        args.maxValue = 1.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, maxSamplingRate, 0.75f,
        "Sparse rendering turns off when the scaled samplingRate exceeds this, since above it the performance gain is no longer worth the loss in image quality.",
        args.minValue = 1.0f / 16.0f,
        args.maxValue = 1.0f);

      // Deprecated per-signal rates - these are migrated to samplingRate via an onChange callback.
      static void deprecatedSamplingRateOnChange(DxvkDevice* device);
      RTX_OPTION_ARGS("rtx.sparseRendering", float, directLightingSamplingRate, 1.0f,
        "Warning: This option is deprecated, please use rtx.sparseRendering.samplingRate instead.\n"
        "Direct and indirect lighting use a single shared rate. A value set here migrates to that option unless it\n"
        "already holds a value from the same config, which is left as it is.",
        args.environment = "RTX_SPARSE_RENDERING_DIRECT_LIGHTING_SAMPLING_RATE",
        args.minValue = 1.0f / 16.0f,
        args.maxValue = 1.0f,
        args.onChangeCallback = &deprecatedSamplingRateOnChange);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, indirectLightingSamplingRate, 1.0f,
        "Warning: This option is deprecated, please use rtx.sparseRendering.samplingRate instead.\n"
        "Direct and indirect lighting use a single shared rate. A value set here migrates to that option unless it\n"
        "already holds a value from the same config, which is left as it is - including one migrated from\n"
        "rtx.sparseRendering.directLightingSamplingRate, which takes precedence when both are set.",
        args.environment = "RTX_SPARSE_RENDERING_INDIRECT_LIGHTING_SAMPLING_RATE",
        args.minValue = 1.0f / 16.0f,
        args.maxValue = 1.0f,
        args.onChangeCallback = &deprecatedSamplingRateOnChange);

      RTX_OPTION_ARGS("rtx.sparseRendering", bool, enableSparseAwareAlphaBlendSearch, true,
        "Improves the lighting of semi-transparent surfaces, such as particles and smoke, when sparse rendering is enabled.\n"
        "Costs a little performance, more so at lower sampling rates.",
        args.flags = RtxOptionFlags::UserSetting);

      RTX_OPTION("rtx.sparseRendering", bool, enableSparsePrimaryRayMissComposition, false,
        "When enabled, primary miss pixels (sky) use sparse rendering.\n"
        "This improves performance at the cost of sky reconstruction artifacts.");

      RTX_OPTION("rtx.sparseRendering", bool, enableSparseVolumetricsPrimaryHit, false,
        "When enabled, volumetric NEE integration at primary-hit pixels uses sparse rendering.");

      RTX_OPTION("rtx.sparseRendering", bool, enableSparseVolumetricsPrimaryMiss, false,
        "When enabled, volumetric NEE integration at primary-miss (sky) pixels uses sparse rendering.");

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceMinPerPixelSamplingRate, 0.0625f,
        "Importance mode: lower clamp applied to per-pixel rescaled rates.\n"
        "Rates below about 0.08 can leave some pixels inactive for many frames in a row.",
        args.environment = "RTX_SPARSE_RENDERING_IMPORTANCE_MIN_PER_PIXEL_SAMPLING_RATE",
        args.minValue = 1.0f / 255.0f,
        args.maxValue = 1.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceMinSurfaceVisibility, 0.25f,
        "Importance mode: lowest share of the signal importance that a layer covering the primary surface can leave,\n"
        "such as a bright ray portal ring, while rtx.sparseRendering.importanceDiscountNoiseless is set.\n"
        "Ray Reconstruction renders a surface sampled much more sparsely than its surroundings differently, so the layer's border shows as an edge.",
        args.minValue = 0.0f,
        args.maxValue = 1.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, maxPerPixelSamplingRate, 1.0f,
        "Importance mode: upper clamp applied to per-pixel rescaled rates.\n"
        "Pixels that would exceed it are clamped, and the leftover budget is added as a constant to the other pixels' importance.",
        args.environment = "RTX_SPARSE_RENDERING_MAX_PER_PIXEL_SAMPLING_RATE",
        args.minValue = 0.0f,
        args.maxValue = 1.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceDisocclusionWeight, 0.05f,
        "Importance mode: importance of a pixel whose surface was hidden or off screen last frame, which the quarter resolution lean pass detects.\n"
        "It is on the scale of the signal importance, and the blur and the rescale treat it like any other importance.\n"
        "It also scales the boost that keeps the rate raised in the frames after, see importanceDisocclusionAgeWeight. 0 disables both.",
        args.environment = "RTX_SPARSE_RENDERING_IMPORTANCE_DISOCCLUSION_WEIGHT",
        args.minValue = 0.0f,
        args.maxValue = 16.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceDisocclusionPixelMargin, 5.0f,
        "Importance mode: tolerance, in pixels of the surface's linear view Z gradient along the pixel's ray, when classifying disocclusions.\n"
        "Larger values suppress more false detections on surfaces seen at grazing angles.",
        args.environment = "RTX_SPARSE_RENDERING_IMPORTANCE_DISOCCLUSION_PIXEL_MARGIN",
        args.minValue = 0.0f,
        args.maxValue = 16.0f);

      RTX_OPTION("rtx.sparseRendering", bool, leanRevealSkipsTransmittingSurface, true,
        "Importance mode: the lean pass's disocclusion test does not count last frame's depth anywhere from the first to the last glass or water\n"
        "that a transmission path moved the guide through. The lean pass does not resolve decals, while the full GBuffer's guide stays on the glass\n"
        "where a decal darkens what shows through it, so the lean pass would find the surface behind it revealed on every frame.\n"
        "An occluder between two such surfaces is not found revealed either.");

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceDisocclusionAgeWeight, 0.5f,
        "Importance mode: multiplier of importanceDisocclusionWeight that a pixel keeps in the frames after its temporal variance history restarts,\n"
        "fading out over importanceDisocclusionAgeFrames. RR has little history for a newly revealed surface,\n"
        "so it needs more samples there even when the surface looks stable.\n"
        "It follows disocclusions only while rtx.sparseRendering.temporalVarianceMap.useDisocclusion is set. 0 disables it, as does a disocclusion weight of 0.",
        args.minValue = 0.0f,
        args.maxValue = 16.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", uint32_t, importanceDisocclusionAgeFrames, 8u,
        "Importance mode: number of frames over which the boost of importanceDisocclusionAgeWeight fades out.",
        args.minValue = 1u,
        args.maxValue = 64u);

      RTX_OPTION_ARGS("rtx.sparseRendering", uint32_t, importanceDisocclusionMemoryFrames, 72u,
        "Importance mode: number of frames for which the disocclusion tests remember the farthest depth a pixel saw while the camera and the surface over it are static.\n"
        "Where a background shows only through small gaps, such as through two layers of fence, the jitter reaches it on some frames only,\n"
        "and comparing against last frame alone reads each of those frames as a reveal. 0 compares against last frame only.\n"
        "A gap may be reached on a single phase of the jitter cycle, so this should exceed rtx.cameraJitterSequenceLength.",
        args.minValue = 0u,
        args.maxValue = 127u);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceAliasingWeight, 0.05f,
        "Importance mode: the most signal importance added on geometry about a pixel across, where the hits of the 5x5 pixels around a pixel\n"
        "switch surfaces from frame to frame, that is, where this frame's guide depth no longer matches last frame's at the same reprojected place.\n"
        "Geometry thinner than a pixel, such as a fence mesh at a grazing angle, lands its hits on the foreground and the background in turn,\n"
        "and Ray Reconstruction's output flickers there. Wider geometry has pixels that hit it on every frame, so Ray Reconstruction resolves it,\n"
        "and it gains samples only through importanceThinGeometryWeight. A share of 15% or less adds nothing, and 35% gives the full weight.\n"
        "The term needs no measured variance unless importanceAliasingVarianceGate is on, does not settle and follows the camera.\n"
        "importanceThinGeometryHoldFrames holds it. Such pixels also measure their own variance rather than taking it from the surfaces around them.\n"
        "0 disables the term, the hold and the variance measurement.",
        args.minValue = 0.0f,
        args.maxValue = 16.0f);

      RTX_OPTION("rtx.sparseRendering", bool, importanceAliasingVarianceGate, false,
        "Importance mode: scales importanceAliasingWeight's term by how much Ray Reconstruction's output actually flickers around the pixel.\n"
        "A fence that Ray Reconstruction already resolves steadily then gives its samples to the rest of the screen.\n"
        "The flicker is the measured variance of the surrounding pixels whose depth lies between the nearest and the farthest hit around the pixel,\n"
        "so the fence and what shows between its bars count, and other surfaces do not. The variance is taken at a sampling rate of 1,\n"
        "so a rate the term raises does not close the gate again. The term ramps from importanceAliasingMinStdDev to importanceAliasingFullStdDev.");

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceAliasingMinStdDev, 0.5f,
        "Importance mode: the standard deviation in L* at which the aliasing term starts to count, see importanceAliasingVarianceGate.",
        args.minValue = 0.0f, args.maxValue = 100.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceAliasingFullStdDev, 2.0f,
        "Importance mode: the standard deviation in L* at which the aliasing term reaches its weight, see importanceAliasingVarianceGate.\n"
        "It is kept above importanceAliasingMinStdDev.",
        args.minValue = 0.0f, args.maxValue = 100.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceThinGeometryWeight, 0.1f,
        "Importance mode: scales the temporal variance term by one plus this weight on geometry up to about 3 pixels across, such as a fence\n"
        "and the gaps between its bars, which have a depth step more than 10% deep within 2 pixels on both sides. The jitter moves their primary hit\n"
        "between surfaces, so Ray Reconstruction converges their indirect lighting slowly. Only noisy thin geometry gains samples from it. 0 disables it.",
        args.minValue = 0.0f,
        args.maxValue = 16.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", uint32_t, importanceThinGeometryHoldFrames, 30u,
        "Importance mode: half-life, in frames, over which a pixel on geometry about a pixel across keeps its reprojected signal importance when the signal falls.\n"
        "The jitter moves the hits of a thin occluder between surfaces, so its signal otherwise drops on the frames it misses.\n"
        "With importanceSignalFalloff on, the held signal includes the falloff, which then spreads a little further along depth edges.\n"
        "The hold only keeps a pixel's own signal, so a stable edge gains nothing. A pixel whose history restarted holds nothing.\n"
        "A pixel keeps holding for this many frames after it last finds such geometry, so a feature that misses it on several frames in a row is still held.\n"
        "Applies only while importanceAliasingWeight is above 0. 0 disables it.",
        args.minValue = 0u,
        args.maxValue = 240u);

      RTX_OPTION("rtx.sparseRendering", bool, importanceThinGeometryHoldRequiresBothFrames, true,
        "Importance mode: only a pixel found on geometry about a pixel across in both this frame and the last refreshes the thin geometry hold.\n"
        "The jitter can make the edge of a wide object look thin for a single frame, and each such frame would otherwise\n"
        "hold its importance for importanceThinGeometryHoldFrames. Thin geometry that shows only on some jitter offsets needs two frames in a row to be held.");

      RTX_OPTION("rtx.sparseRendering", bool, importanceThinGeometryRequiresRun, true,
        "Importance mode: counts a pixel as thin geometry only where the thin feature also continues for 2 pixels along its length on both sides.\n"
        "The corners of the openings between wide bars narrow to a point and otherwise count as thin gaps.\n"
        "Affects importanceThinGeometryWeight, importanceAliasingWeight and importanceThinGeometryHoldFrames, and costs more where much of the screen is thin.");

      RTX_OPTION("rtx.sparseRendering", bool, importanceSettleFade, true,
        "Importance mode: lowers the importance of regions that stay quiet toward importanceSettleMinFactor of their variance and residual terms.\n"
        "The budget stays the same, so their samples go to the regions that need them.");

      RTX_OPTION_ARGS("rtx.sparseRendering", uint32_t, importanceSettleFadeFrames, 240u,
        "Importance mode: number of frames over which the variance and residual terms of a region that stays quiet fade to importanceSettleMinFactor,\n"
        "once the disocclusion age boost ends. Ray Reconstruction's history there keeps growing, so it needs fewer samples.\n"
        "A disocclusion restarts the fade. With successive differences only frames whose change enters the variance advance it,\n"
        "each by the frames it stands for at the pixel's sampling rate, so the fade takes about as long at any rate,\n"
        "and a change much larger than the measured variance restarts the fade, while a smaller rise steps it back by a quarter.",
        args.minValue = 1u,
        args.maxValue = 440u);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceSettleMinFactor, 0.25f,
        "Importance mode: share of the variance and residual terms that a fully settled region keeps.\n"
        "Ray Reconstruction can smooth detail away at low rates, which also reads as stable, so the fade should not go much further.",
        args.minValue = 0.0f,
        args.maxValue = 1.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceSettleSurpriseFactor, 9.0f,
        "Importance mode: how many times the measured variance half the squared change between active frames must exceed to restart the settle fade.\n"
        "Only successive differences test it. 9 is a change of three standard deviations.",
        args.minValue = 1.0f,
        args.maxValue = 100.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceSettleBackoffFactor, 4.0f,
        "Importance mode: how many times the measured variance half the squared change between active frames must exceed to step the settle fade\n"
        "back by a quarter. Only successive differences test it. Noise keeps stepping the fade back, so noisy content settles less than quiet content.",
        args.minValue = 1.0f,
        args.maxValue = 100.0f);

      RTX_OPTION("rtx.sparseRendering", bool, importanceSettleRateAwareThresholds, false,
        "Importance mode: raises the settle surprise and back-off thresholds by twice the log of how many more frames a pixel tests per fade\n"
        "than one at a rate of 1/16 or below, by up to 5.5 at a rate of 1, so noise steps the fade back about as often per second at any rate.\n"
        "With fixed thresholds, a pixel at a rate above about 0.3 steps back faster than it advances on noise alone and never settles,\n"
        "so its raised importance keeps its rate high.");

      RTX_OPTION("rtx.sparseRendering", bool, importanceSignalFalloff, false,
        "Importance mode: a pixel keeps at least importanceSignalFalloffFactor of a nearby pixel's signal importance per pixel of distance, up to 3 pixels away.\n"
        "Ray Reconstruction's output flickers where the sampling density steps sharply, and that flicker raises the importance that caused it,\n"
        "which can hold a thin line of raised rates in place indefinitely. The falloff turns such a step into a slope and keeps the line's peak,\n"
        "which the blur lowers. The slope's samples come out of the same budget.");

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceSignalFalloffFactor, 0.5f,
        "Importance mode: share of a nearby pixel's signal importance that a pixel keeps per pixel of distance, see importanceSignalFalloff.",
        args.minValue = 0.05f,
        args.maxValue = 0.9f);

      RTX_OPTION("rtx.sparseRendering", bool, importanceSmoothingSkipsUnsampled, false,
        "Importance mode: leaves pixels whose samples cannot change the image out of the importance blurs, such as emitters with no albedo\n"
        "and a densely rendered sky. Their importance of 0 then does not lower the rates of thin geometry in front of them, such as a fence.\n"
        "They keep the rate of importance 0.");

      RTX_OPTION("rtx.sparseRendering", bool, importanceDepthAwareSmoothing, false,
        "Importance mode: leaves taps more than 10% away in depth out of the importance blurs, so the importance of a thin occluder\n"
        "and of the surface behind it do not blend. The depth comes from last frame's full resolution guide, which holds thin geometry.\n"
        "Allocates a 16-bit float image at the importance resolution while a blur runs.");

      RTX_OPTION("rtx.sparseRendering", bool, importancePerBlock, true,
        "Importance mode: hold the importance and its blur once per 2x2 block of pixels, which then share a sampling rate.\n"
        "It then also holds the shadow edge map per block, and evaluates the temporal variance map's shadow edge term, reveal estimate,\n"
        "sampling rate change test and noiseless neighborhood once per block, whose taps then sit up to a pixel from where each pixel's own would.\n"
        "When disabled, all of them are per pixel, which costs more. rtx.sparseRendering.temporalVarianceMap.halfResolution applies only while this is enabled.");

      RTX_OPTION_ARGS("rtx.sparseRendering", int, importanceBlurRadius, 8,
        "Importance mode: radius, in internal-resolution pixels, of a Gaussian blur of the importance before it becomes sampling rates.\n"
        "Ray Reconstruction's output flickers where the sampling density changes sharply, and that flicker raises the importance\n"
        "that caused it, which can hold a band of raised rates in place indefinitely. The blur keeps density changes gradual.\n"
        "Its standard deviation is half the radius. While importancePerBlock is enabled, the importance holds one texel per 2x2 block, and the blur spans half as many texels, rounded up.\n"
        "It blurs the importance together with the shadow edge term, so the shadow edge blur does not run while it is on, see importanceShadowEdgeBlurRadius.\n"
        "It skips sky blocks, the blocks that importanceSmoothingSkipsUnsampled leaves out, and the taps that importanceDepthAwareSmoothing leaves out.\n"
        "A revealed block keeps at least importanceDisocclusionWeight.\n"
        "The rates follow the blurred importance's share of its total, so the active pixels still meet the budget.\n"
        "The sampling rates use the blurred importance, while the thin geometry hold reads the unblurred one, see importanceThinGeometryHoldFrames.\n"
        "Allocates a 16-bit float image and a two-channel 16-bit float image at the importance resolution.\n"
        "0 disables it.",
        args.minValue = 0, args.maxValue = 64);

      static bool usesImportanceBlur() {
        return mode() == SparseRenderingMode::Importance && importanceBlurRadius() > 0;
      }

      RTX_OPTION("rtx.sparseRendering", bool, importanceExcludeSkyPixels, true,
        "Importance mode: sky pixels take no samples, and their share of the sampling budget goes to the other pixels.\n"
        "The number of active pixels stays the same, so a frame with much sky costs more, because the other pixels cost more than sky.\n"
        "It applies only while the sky and the volumetrics at primary misses are rendered densely, see\n"
        "enableSparsePrimaryRayMissComposition and enableSparseVolumetricsPrimaryMiss.");

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceTemporalVarianceWeight, 0.1f,
        "Importance mode: weight on the temporal standard deviation of CIE L* of the post-RR image. 0 disables the term.",
        args.environment = "RTX_SPARSE_RENDERING_IMPORTANCE_TEMPORAL_VARIANCE_WEIGHT",
        args.minValue = 0.0f,
        args.maxValue = 16.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceSpecularWeight, 0.5f,
        "Importance mode: scales the temporal variance term on smooth and reflective surfaces by up to one plus this weight.\n"
        "It scales the variance rather than adding to it, so stable glossy surfaces and silhouettes earn nothing. 0 disables it.",
        args.environment = "RTX_SPARSE_RENDERING_IMPORTANCE_SPECULAR_WEIGHT",
        args.minValue = 0.0f,
        args.maxValue = 16.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceShadowEdgeWeight, 0.1f,
        "Importance mode: the most importance that a boundary in the direct lighting adds, such as a thin shadow's edge.\n"
        "The boundary comes from the direct illuminance accumulated over active frames before Ray Reconstruction,\n"
        "so it finds shadows that Ray Reconstruction smooths away. While the accumulation holds few active samples only strong boundaries count, and the term does not settle.\n"
        "Only a boundary within one surface counts. Ray Reconstruction keeps a lighting step that follows a crease sharp,\n"
        "whether the crease is in the geometry or in a normal map or POM, so such a step adds nothing.\n"
        "Needs RTXDI with best light sampling or gradients on, which write the illuminance.\n"
        "0 disables it and frees its images.",
        args.environment = "RTX_SPARSE_RENDERING_IMPORTANCE_SHADOW_EDGE_WEIGHT",
        args.minValue = 0.0f,
        args.maxValue = 4.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", int, importanceShadowEdgeRadius, 2,
        "Importance mode: how many pixels the shadow edge term extends from a boundary on each side. It tapers off over that distance.\n"
        "Each pixel adds 8 taps of the accumulated direct illuminance and depth. The reveal estimate gathers the same rings.\n"
        "While importancePerBlock is enabled, the term is evaluated once per 2x2 block, at the block's first pixel that hits geometry.",
        args.environment = "RTX_SPARSE_RENDERING_IMPORTANCE_SHADOW_EDGE_RADIUS",
        args.minValue = 1,
        args.maxValue = 4);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceShadowEdgeCreaseHalfAngle, 12.0f,
        "Importance mode: the angle, in degrees, at which a neighbor's say in the shadow edge term halves, between its shading normal and the pixel's\n"
        "and in the bend of the surface between them. Its say falls off exponentially with the angle beyond that.\n"
        "Ray Reconstruction keeps a lighting step that follows a crease sharp, whether the crease is in the geometry or in a normal map or POM.\n"
        "Lower values treat gentler bevels and grooves as such creases, so they add less importance. Higher values let them count as one surface.",
        args.minValue = 1.0f,
        args.maxValue = 89.0f);

      RTX_OPTION("rtx.sparseRendering", bool, importanceShadowEdgeAveragesShadingNormal, true,
        "Importance mode: averages the shading normal that the shadow edge term compares neighbors by over the same frames as the direct light.\n"
        "Far away or at oblique angles, a groove or bevel from a normal map or POM can be thinner than a pixel. It then darkens the accumulated light\n"
        "of the pixels it crosses, but only some frames' normals show it, so it can read as a shadow edge. The averaged normal tilts with the darkening,\n"
        "so importanceShadowEdgeCreaseHalfAngle catches such a groove steadily.");

      RTX_OPTION_ARGS("rtx.sparseRendering", int, importanceShadowEdgeBlurRadius, 16,
        "Importance mode: radius in internal-resolution pixels of the separable Gaussian blur applied to weighted shadow edge importance.\n"
        "While importancePerBlock is enabled, the shadow edge map holds one texel per 2x2 block, and the blur spans half as many texels, rounded up.\n"
        "Applies only while importanceBlurRadius is 0, because the importance blur blurs the term along with the importance.\n"
        "0 bypasses the blur.",
        args.minValue = 0, args.maxValue = 64);

      RTX_OPTION("rtx.sparseRendering", bool, directLightThroughPsr, true,
        "Importance mode: pixels that took reflection or transmission PSR feed the direct illuminance of the shadow edge term and the reveal estimate,\n"
        "on frames that integrate the primary surface, so shadow edges seen in mirrors and through glass or water count.\n"
        "Their direct light history follows the motion and world position of the surface the PSR path reached rather than RR's guides,\n"
        "which stay on a mirror, and on glass where the refraction is strong.\n"
        "Otherwise PSR pixels feed no direct illuminance.");

      RTX_OPTION("rtx.sparseRendering", bool, importanceShadowEdgeVisibleContrast, true,
        "Importance mode: scales the shadow edge term by how much the boundary changes its surface's post-RR lightness.\n"
        "The boundary's step in the direct illuminance times the surface's albedo is the change, which is compared with the surface's luminance in L*.\n"
        "A boundary of a light that adds little to the surface, such as one under strong indirect light, or one on a dark surface, then adds little importance.\n"
        "The term ramps from importanceShadowEdgeMinVisibleContrast to importanceShadowEdgeFullVisibleContrast.");

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceShadowEdgeMinVisibleContrast, 1.0f,
        "Importance mode: the change in L* at which the shadow edge term starts to count, see importanceShadowEdgeVisibleContrast.",
        args.minValue = 0.0f, args.maxValue = 100.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceShadowEdgeFullVisibleContrast, 8.0f,
        "Importance mode: the change in L* at which the shadow edge term reaches its weight, see importanceShadowEdgeVisibleContrast.\n"
        "It is kept above importanceShadowEdgeMinVisibleContrast.",
        args.minValue = 0.0f, args.maxValue = 100.0f);

      RTX_OPTION("rtx.sparseRendering", bool, importanceShadowEdgeVisibleContrastFromReflectedLight, true,
        "Importance mode: measures importanceShadowEdgeVisibleContrast's change in the surface's luminance from the direct light the surface reflects,\n"
        "which the direct lighting pass writes and the temporal variance map accumulates, rather than estimating it from the albedo.\n"
        "The reflected light includes the material's diffuse and specular response and the light's angle, which the estimate approximates.\n"
        "Allocates a 16-bit float image and two two-channel 16-bit float images at the internal resolution.");

      static bool usesShadowEdgeReflectedLight() {
        return usesShadowEdges() && importanceShadowEdgeVisibleContrast() && importanceShadowEdgeVisibleContrastFromReflectedLight();
      }

      static bool usesShadowEdges() {
        return importanceShadowEdgeWeight() > 0.0f;
      }

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceRevealEstimateWeight, 0.1f,
        "Importance mode: the most importance that a surface with few active direct illuminance samples, such as one just revealed, takes from\n"
        "the spread of this frame's direct illuminance at active pixels of the same surface within importanceShadowEdgeRadius.\n"
        "A stable surface then gives its samples back after a frame or two, while a noisy one or a new shadow edge keeps them.\n"
        "It replaces the disocclusion age boost wherever the direct illuminance is tracked, and the temporal variance term takes over\n"
        "over the surface's first 4 active samples. A surface with fewer than 3 such neighbors keeps the age boost until it holds the samples.\n"
        "Needs RTXDI with best light sampling or gradients on, which write the illuminance.\n"
        "0 disables it and frees its images unless the shadow edge term uses them.",
        args.environment = "RTX_SPARSE_RENDERING_IMPORTANCE_REVEAL_ESTIMATE_WEIGHT",
        args.minValue = 0.0f,
        args.maxValue = 4.0f);

      static bool usesRevealEstimate() {
        return importanceRevealEstimateWeight() > 0.0f;
      }

      static bool usesDirectIlluminance() {
        return usesShadowEdges() || usesRevealEstimate();
      }

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceTemporalResidualWeight, 0.05f,
        "Importance mode: weight on the difference between the albedo's spatial gradient and the post-RR image's spatial gradient.\n"
        "0 disables the term.",
        args.environment = "RTX_SPARSE_RENDERING_IMPORTANCE_TEMPORAL_RESIDUAL_WEIGHT",
        args.minValue = 0.0f,
        args.maxValue = 16.0f);

      RTX_OPTION("rtx.sparseRendering", bool, leanJitterPerBlock, false,
        "Importance mode: neighboring lean blocks sample different pixels in the same frame.\n"
        "A wire one or two pixels wide against the sky is then caught by some of its blocks every frame, rather than by all of them\n"
        "one frame in four, so it keeps its importance and flickers less while it moves fast against the sky.\n"
        "Features four or more pixels wide are caught every frame either way.");

      RTX_OPTION("rtx.sparseRendering", bool, leanSixteenthResolution, true,
        "Importance mode: when enabled, the lean pass traces one pixel of each 4x4 block rather than of each 2x2 block.\n"
        "It traces a quarter of the rays, but finds disocclusions, motion and sky at a coarser grain,\n"
        "so a revealed strip narrower than 4 pixels can take a few frames to raise its rate.");

      RTX_OPTION("rtx.sparseRendering", bool, showSampleRateDebugInfo, false,
        "Debug. When enabled, reduces the active-pixel map and shows the minimum, average and maximum rates in the sparse rendering panel.\n"
        "It also shows how many selected pixels the compacted storage could not hold. Those pixels render no light that frame.\n"
        "The extra pass and readback run only while this is enabled. The numbers lag a few frames so the GPU is never stalled.");

      // A weight or history-path change must not blend into values accumulated under the previous settings,
      // so the options below restart the accumulation.
      inline static bool s_temporalVarianceMapDirty { false };
      static void temporalVarianceMapOnChange(DxvkDevice* device) {
        s_temporalVarianceMapDirty = true;
      }

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importancePsrRefractorWeight, 0.2f,
        "Importance mode: adds sampling priority to refractors that both reflect and transmit light through primary surface replacement (PSR).\n"
        "Higher values give these pixels more of the fixed sampling budget, even when their measured variance is low. 0 disables the term.",
        args.environment = "RTX_SPARSE_RENDERING_IMPORTANCE_PSR_REFRACTOR_WEIGHT",
        args.minValue = 0.0f,
        args.maxValue = 16.0f,
        args.onChangeCallback = &temporalVarianceMapOnChange);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importancePsrRefractorTransmittanceRange, 0.10f,
        "Gives textured glass more sampling priority where nearby pixels transmit different amounts of light.\n"
        "Sets the local transmittance difference needed for the full PSR refractor weight. 0 gives all PSR refractors the full weight.",
        args.environment = "RTX_SPARSE_RENDERING_IMPORTANCE_PSR_REFRACTOR_TRANSMITTANCE_RANGE",
        args.minValue = 0.0f,
        args.maxValue = 1.0f,
        args.onChangeCallback = &temporalVarianceMapOnChange);

      RTX_OPTION_ARGS("rtx.sparseRendering.temporalVarianceMap", float, temporalVarianceBlendFactorMoving, 0.2f,
        "Importance mode: how much each new frame blends into the temporal variance map's history while the camera is moving.\n"
        "Higher values react faster to change, and lower values give a steadier estimate.",
        args.minValue = 0.0f,
        args.maxValue = 1.0f,
        args.onChangeCallback = &temporalVarianceMapOnChange);

      RTX_OPTION_ARGS("rtx.sparseRendering.temporalVarianceMap", float, temporalVarianceBlendFactorStatic, 0.1f,
        "Importance mode: how much each new frame blends into the temporal variance map's history while the camera is static.\n"
        "Higher values react faster to change, and lower values give a steadier estimate.",
        args.minValue = 0.0f,
        args.maxValue = 1.0f,
        args.onChangeCallback = &temporalVarianceMapOnChange);

      RTX_OPTION_ARGS("rtx.sparseRendering.temporalVarianceMap", bool, useSuccessiveDifferences, true,
        "Importance mode: estimates the temporal variance from the change between consecutive frames rather than from\n"
        "the deviation from a moving average. Noise gives the same variance either way, but a trend, such as Ray Reconstruction\n"
        "converging after a disocclusion or settling after the sampling rate changes, adds to the variance for a frame\n"
        "instead of for as long as the average lags. This keeps the importance from sustaining itself behind moving objects.",
        args.onChangeCallback = &temporalVarianceMapOnChange);

      RTX_OPTION_ARGS("rtx.sparseRendering.temporalVarianceMap", float, maxRateScaledWeight, 0.25f,
        "Importance mode: upper limit of the variance update weight once successive differences divide it by the pixel's sampling rate.\n"
        "Only frames in which a pixel is sampled update its variance, so without the division a pixel at rate r converges 1 / r times slower.\n"
        "A higher limit converges faster at low rates, but each update then rests on fewer samples. At or below the temporal weight, the rate has no effect.",
        args.minValue = 0.0f,
        args.maxValue = 1.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering.temporalVarianceMap", uint32_t, noiselessDebugMode, 0u,
        "Importance mode, temporary debugging aid: turns off parts of rtx.sparseRendering.importanceDiscountNoiseless.\n"
        "0: All parts, 1: No noiseless edge gate or surface cap, 2: No stripping of the noiseless luminance, 3: Neither.",
        args.minValue = 0u,
        args.maxValue = 3u);

      RTX_OPTION_ARGS("rtx.sparseRendering.temporalVarianceMap", uint32_t, differenceLagFrames, 8u,
        "Importance mode: number of frames between the snapshots that successive differences compare each active frame against.\n"
        "Ray Reconstruction's slow boiling barely changes from one frame to the next, so a longer lag lets it register in the variance.\n"
        "A slow trend, such as Ray Reconstruction settling after the sampling rate changes, also registers more. 1 compares consecutive active frames.",
        args.minValue = 1u,
        args.maxValue = 32u);

      RTX_OPTION("rtx.sparseRendering.temporalVarianceMap", bool, skipRateChanges, true,
        "Importance mode: with successive differences, a pixel near a sampling rate change of more than a factor of two since last frame,\n"
        "or whose own rate drifted that far since its last snapshot, refreshes its snapshot instead of counting its changes for rateChangeHoldFrames frames.\n"
        "Ray Reconstruction's output shifts while it settles\n"
        "on a new sampling density, and counting that as noise would raise the rate around the pixel, which spreads the shift outward.");

      RTX_OPTION_ARGS("rtx.sparseRendering.temporalVarianceMap", uint32_t, rateChangeReach, 4u,
        "Importance mode: distance in pixels at which a sampling rate change starts a hold, see skipRateChanges.\n"
        "Ray Reconstruction's spatial filter carries a change into the pixels around it. 0 checks only the pixel itself.",
        args.minValue = 0u,
        args.maxValue = 8u);

      RTX_OPTION_ARGS("rtx.sparseRendering.temporalVarianceMap", uint32_t, rateChangeHoldFrames, 8u,
        "Importance mode: number of frames, including the frame of the change, during which a pixel skips its changes after a nearby sampling rate change.\n"
        "See skipRateChanges.",
        args.minValue = 1u,
        args.maxValue = 15u);

      RTX_OPTION("rtx.sparseRendering.temporalVarianceMap", bool, propagateSurprises, false,
        "Importance mode: a change that a pixel measures far beyond its variance, which restarts or steps back its settle fade,\n"
        "does the same on the next frame at the pixels around it on the same surface, and raises their variance toward the pixel's.\n"
        "A pixel at a low sampling rate measures rarely, so it otherwise responds to new noise only after seconds.\n"
        "The reach grows as the pixel's rate falls, up to 4 pixels. Allocates two 8-bit images at the internal resolution.");

      RTX_OPTION("rtx.sparseRendering.temporalVarianceMap", bool, restartAgeWithStatistics, false,
        "Importance mode: when no texel around a pixel's previous position held its surface last frame, the pixel's history age restarts\n"
        "along with its statistics, as at a disocclusion. A sliver revealed next to a silhouette is too narrow for the disocclusion test,\n"
        "so this gives it the age boost, and Ray Reconstruction's convergence there does not count as noise.\n"
        "The side of a thin occluder that alternates between surfaces every frame can then hold the age boost.");
      RTX_OPTION("rtx.sparseRendering.temporalVarianceMap", bool, dropShiftedSnapshots, true,
        "Importance mode: with successive differences, a pixel whose content moves on screen while it is inactive drops its snapshot,\n"
        "so its next active frame stores a new one instead of counting the change, and a moving active pixel refreshes it every frame.\n"
        "Ray Reconstruction smears a shifted image and re-sharpens it after, and the history read resamples the snapshot,\n"
        "so even a fraction of a pixel's shift would otherwise count as noise along texture detail and can leave lines of raised rates.\n"
        "The first frame of a camera move also stores only, and every pixel counts as shifted for shiftSettleFrames frames after the camera stops.");

      RTX_OPTION_ARGS("rtx.sparseRendering.temporalVarianceMap", uint32_t, shiftSettleFrames, 60u,
        "Importance mode: number of frames after the camera stops during which every pixel counts as shifted, see dropShiftedSnapshots.\n"
        "Ray Reconstruction keeps re-sharpening the image for about a second at low sampling rates. 0 counts only the pixel's own motion.",
        args.minValue = 0u,
        args.maxValue = 240u);

      RTX_OPTION("rtx.sparseRendering.temporalVarianceMap", bool, countShiftedFrames, true,
        "Importance mode: with dropShiftedSnapshots, a shifted active pixel counts its change before refreshing its snapshot.\n"
        "Only the change beyond the range of the snapshots around its previous position counts,\n"
        "because the history read's resampling and Ray Reconstruction's smearing of the moving image stay within that range.\n"
        "When disabled, a shifted active pixel only refreshes its snapshot, so the variance holds while the camera moves.");

      RTX_OPTION_ARGS("rtx.sparseRendering.temporalVarianceMap", bool, useMotionVectors, true,
        "Importance mode: reads the temporal variance map history at the previous pixel, found through the screen-space motion vectors.\n"
        "When disabled, the history is read at the current pixel.",
        args.environment = "RTX_SPARSE_RENDERING_TEMPORAL_VARIANCE_USE_MOTION_VECTORS",
        args.onChangeCallback = &temporalVarianceMapOnChange);

      RTX_OPTION_ARGS("rtx.sparseRendering.temporalVarianceMap", bool, useDisocclusion, true,
        "Importance mode: restarts the temporal variance map's history at pixels the GBuffer finds disoccluded,\n"
        "so a newly revealed surface does not inherit the variance of what was there before.\n"
        "The test runs at full resolution, so the history of the pixels around a disocclusion is kept.",
        args.onChangeCallback = &temporalVarianceMapOnChange);

      RTX_OPTION_ARGS("rtx.sparseRendering.temporalVarianceMap", bool, halfResolution, true,
        "Importance mode: evaluates the temporal variance map once per 2x2 block, at the block's first pixel that is not a primary miss,\n"
        "and holds its histories at one texel per block. This costs less, but the importance then resolves only 2x2 blocks,\n"
        "and the other three pixels follow the history of the one evaluated, which can lie on another surface at a silhouette.\n"
        "The image also loses some quality during and shortly after fast camera turns, less so with dropShiftedSnapshots.\n"
        "Applies only while rtx.sparseRendering.importancePerBlock is enabled.",
        args.onChangeCallback = &temporalVarianceMapOnChange);

      RTX_OPTION_ARGS("rtx.sparseRendering", bool, importanceDiscountNoiseless, true,
        "Importance mode: measures the temporal variance on the primary surface's own signal, with the layers in front of it\n"
        "and everything else that does not depend on sampling stripped from the post-RR image, such as emission, ray portal\n"
        "outlines, particles, and densely rendered sky, fog and volumetrics. The signal importance is then scaled by how much\n"
        "a change in the surface changes the post-RR lightness, so pixels dominated by noise-free content earn fewer samples.\n"
        "Costs two render resolution images, one R16F that composite writes and one R8 that the GBuffer writes.",
        args.onChangeCallback = &temporalVarianceMapOnChange);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, unstableThinSwitchShare, 0.5f,
        "Share of the 5x5 pixels around a pixel whose primary hit must have switched surfaces since last frame for the pixel to count as an unstable thin feature,\n"
        "which rtx.sparseRendering.importanceUnstableThinBoostWeight boosts in Importance mode. The pixel must also lie on geometry about a pixel wide.\n"
        "Lower values also catch thin features that alias less often.",
        args.minValue = 0.0f,
        args.maxValue = 1.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", uint32_t, unstableThinHoldFrames, 8u,
        "Number of frames, including the frame it is found, during which a pixel keeps counting as an unstable thin feature.\n"
        "The jitter moves a thin feature's hits between pixels, so this keeps the pixels it crosses flagged on the frames it misses them.",
        args.minValue = 1u,
        args.maxValue = 127u);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, importanceUnstableThinBoostWeight, 0.0f,
        "Importance mode: importance that unstable thin feature pixels take at least, on the scale of the signal importance.\n"
        "Ray Reconstruction cannot fill the gaps between sparse samples where the primary hits alias, such as on fences at grazing angles,\n"
        "so they need a higher rate. The blur and the rescale treat it like any other importance, so the rest of the screen keeps its share.\n"
        "Above 0 it runs the unstable thin feature pass. 0 disables it.",
        args.minValue = 0.0f,
        args.maxValue = 16.0f);

      RTX_OPTION_ARGS("rtx.sparseRendering", float, unstableThinMinStepDensity, 0.0f,
        "Share of the adjacent pixel pairs in the 5x5 pixels around a pixel whose depths must differ for the pixel to count as an unstable thin feature.\n"
        "It is close to 1 where a thin feature's pixels lie next to each other on screen and falls as the background between them widens,\n"
        "where Ray Reconstruction has enough of it to filter. 0 disables the test.",
        args.minValue = 0.0f,
        args.maxValue = 1.0f);

      RTX_OPTION("rtx.sparseRendering", bool, thinFeaturesThroughTransmission, false,
        "Importance mode: counts pixels whose first hit took transmission PSR as thin features,\n"
        "for importanceAliasingWeight, importanceThinGeometryWeight, importanceThinGeometryHoldFrames and importanceUnstableThinBoostWeight.\n"
        "RR's guides follow transmission PSR only where the refraction moves the hit by less than a few pixels, so along that boundary\n"
        "they switch between the glass and the surface behind it as the jitter moves, which the thin feature tests read as aliasing.\n"
        "Off, thin features seen through glass or water do not get those boosts.");
    };

    // Describes the placement of the compacted storage. Holds the extent that the compacted resources are allocated at
    // and the two parameters that map a global compacted index into that extent.
    // Falls back to the render extent with no capacity when sparse rendering is disabled or the storage cannot be packed,
    // which keeps sparse rendering off.
    struct CompactedStorageLayout {
      VkExtent3D extent;
      uint32_t squaresPerRow;
      uint32_t capacity;
    };

    // Derives the layout from the render extent, the options and isEnabledAndSupported,
    // so the resources and the shader args cannot disagree.
    CompactedStorageLayout calculateCompactedStorageLayout(const VkExtent3D& downscaledExtent) const;

    SparseRendering(dxvk::DxvkDevice* device);

    // Config-only mirror of isEnabled(): true iff the RTX options required for sparse rendering
    // (SR option with a mode other than Off, DLSS-RR, NRC indirect mode) are configured to be enabled. Safe to call at
    // startup before NRC/RR have finished initialising. Use this for shader prewarming;
    // use isActive() for per-frame dispatch decisions.
    static bool isEnabledByOptions();

    bool resamplesNrcTrainingPaths(bool nrcIsActive) const;

    // Returns the target sampling rate that the shader uses at the current render resolution.
    // Returns 1 when sparse rendering is off, including when the rate exceeds maxSamplingRate.
    float getSamplingRate() const;

    // Launches a compute pass over the active-pixel list under sparse rendering.
    // Launches it over the given workgroups when sparse rendering is off.
    static void dispatchCompactedConsumer(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput, const VkExtent3D& workgroups);

    void showImguiSettings();
    void dispatch(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput);
    // Updates the temporal variance map, an EWMA of CIE L* of the post-RR image, at internal resolution.
    // It also writes next frame's signal importance.
    // inputColor may be at the output resolution, so it is sampled at normalized pixel centers.
    void dispatchTemporalVarianceMap(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput,
                                     const Rc<DxvkImageView>& inputColor);
    // Flags the pixels on geometry about a pixel wide whose primary hits switch surfaces between frames.
    // It reads the full GBuffer's guides, and next frame's importance pass reads its output.
    void dispatchUnstableThinFeatures(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput);
    void setSparseRenderingArgs(RtxContext& ctx, SparseRenderingArgs& args) const;
    // Returns the depths that this frame's disocclusion tests compare against: the farthest each pixel saw in recent frames,
    // or last frame's guide depths while the temporal variance map pass did not write those on the previous frame.
    const Resources::Resource& getDisocclusionLinearViewZ(const Resources::RaytracingOutput& rtOutput) const;
    void prewarmShaders(DxvkPipelineManager& pipelineManager) const;

  protected:
    bool isEnabled() const override;
    bool onActivation(Rc<DxvkContext>& ctx) override;
    void onDeactivation() override;
    void onFrameBegin(Rc<DxvkContext>& ctx, const FrameBeginContext& frameBeginCtx) override;
    void createDownscaledResource(Rc<DxvkContext>& ctx, const VkExtent3D& downscaledExtent) override;
    void releaseDownscaledResource() override;

  private:
    // Returns whether sparse rendering can run on this device and configuration.
    // Leaves out only the storage capacity check, because the capacity is sized from this result.
    // Resources are compacted exactly when this holds, so the dense GBuffer path never sees compacted resources.
    bool isEnabledAndSupported() const;

    // Returns samplingRate scaled for a raytracing resolution with this many pixels.
    static float calculateSamplingRate(uint32_t pixelCount);
    static float calculateCapacityRate(uint32_t pixelCount);

    void dispatchImportanceReduction(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput);
    // Blurs the importance and the shadow edge importance after the importance pass, while their blurs are on.
    void dispatchImportanceBlur(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput);
    void dispatchClampingSums(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput);
    void dispatchActivePixelSamplingRate(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput);
    void dispatchSampleRateDebugStats(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput);
    void dispatchCompactActivePixels(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput);
    void allocateSampleRateDebugBuffers();
    void resetSampleRateDebugHistory();
    bool checkCompactActivePixelsRequirements() const;
    bool checkCompactedLaunchLimits(uint32_t maxLaunchPixels) const;
    void allocateActivePixelListBuffers(Rc<DxvkContext>& ctx, Resources::RaytracingOutput& rtOutput) const;
    void allocateImportanceReductionBuffer();
    // Allocates the temporal variance map, the signal importance, the guide linear view Z and the disocclusion masks
    // in Importance mode, the only mode that reads them, and releases them otherwise.
    void updateImportanceResources(Rc<DxvkContext>& ctx, const VkExtent3D& downscaledExtent);
    // Allocates the unstable thin feature holds while Importance mode boosts their pixels, and releases them otherwise.
    void updateUnstableThinFeatureResources(Rc<DxvkContext>& ctx, const VkExtent3D& downscaledExtent);
    static bool usesUnstableThinFeatures();
    static bool usesThinGeometryHold();
    // Returns whether this frame blurs the shadow edge importance by itself, which it does only while the importance blur is off.
    static bool usesShadowEdgeBlur(const Resources::RaytracingOutput& rtOutput);

    uint32_t m_compactedHistoryFrameIndex = ~0u;

    VkExtent3D m_activePixelMaskExtent = { 0u, 0u, 0u };
    // Holds whether last frame wrote the unstable thin feature holds and the guide linear view Z they compare against.
    bool m_hasUnstableThinFeatureHistory = false;
    // Holds the importanceBlockShift that updateImportanceResources sized the importance images for, which the args then take.
    uint32_t m_importanceBlockShift = 1u;

    // Importance-mode state.
    Rc<DxvkBuffer> m_importanceReductionBuffer;
    bool m_hasValidHistory = false;
    bool m_resetTemporalVarianceAccumulation = true;
    bool m_hasFarthestLinearViewZ = false;
    // Counts the frames since the temporal variance map last ran with a moving camera, up to kMaxFramesSinceCameraMoved.
    static constexpr uint32_t kMaxFramesSinceCameraMoved = 1024u;
    uint32_t m_framesSinceCameraMoved = kMaxFramesSinceCameraMoved;

    // Extra reduction of the 0/1 active-pixel map for the debug overlay. Allocated on first
    // enable; the pass does not run while showSampleRateDebugInfo is off.
    struct SampleRateDebugState {
      Rc<DxvkBuffer> bufferGpu;
      Rc<DxvkBuffer> bufferHost;
      bool wasEnabled = false;
      bool hasValidReadback = false;
      uint32_t framesEnabled = 0;
      SparseRenderingMode trackedMode = SparseRenderingMode::Off;
      uint32_t writeNumPixels[kMaxFramesInFlight] = {};
      float writeTargetAvg[kMaxFramesInFlight] = {};
      uint32_t writeCapacity[kMaxFramesInFlight] = {};
      float selectedFraction = 0.f;
      float targetAvg = 0.f;
      double avgHistorySum = 0.0;
      uint32_t avgHistoryCount = 0;
      float avgHistoryMin = 0.f;
      float avgHistoryMax = 0.f;
      // These hold the selected pixels that compaction dropped for lack of storage, which render no light that frame.
      uint32_t droppedCount = 0;
      float droppedShare = 0.f;
      float maxDroppedShare = 0.f;
      uint32_t droppedFrameCount = 0;
    };
    SampleRateDebugState m_sampleRateDebug;
  };

} // namespace dxvk
