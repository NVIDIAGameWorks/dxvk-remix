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
#include "rtx_tone_mapping.h"
#include "rtx_local_tone_mapping.h"
#include "rtx_dlss_neural_rendering.h"
#include "dxvk_device.h"
#include "dxvk_scoped_annotation.h"
#include "rtx_render/rtx_shader_manager.h"
#include "rtx.h"
#include "rtx/pass/tonemap/tonemapping.h"

#include <rtx_shaders/auto_exposure.h>
#include <rtx_shaders/auto_exposure_histogram.h>
#include <rtx_shaders/tonemapping_histogram.h>
#include <rtx_shaders/tonemapping_histogram_local.h>
#include <rtx_shaders/tonemapping_tone_curve.h>
#include <rtx_shaders/tonemapping_apply_tonemapping.h>
#include <rtx_shaders/tonemapping_apply_tonemapping_local.h>
#include <rtx_shaders/tonemapping_fast_tonemapping.h>
#include <rtx_shaders/tonemapping_inverse_tonemapping.h>
#include "rtx_imgui.h"
#include "rtx/utility/debug_view_indices.h"

static_assert(sizeof(DisplayToneMappingArgs) <= 128, "Push constants are limited to 128 bytes.");
static_assert(sizeof(ToneMappingHistogramArgs) == 48);

static_assert((TONEMAPPING_TONE_CURVE_SAMPLE_COUNT & 1) == 0, "The shader expects a sample count that is a multiple of 2.");

namespace dxvk {

  // Defined within an unnamed namespace to ensure unique definition across binary
  namespace {
    class DisplayTonemappingShader : public ManagedShader {
      SHADER_SOURCE(DisplayTonemappingShader, VK_SHADER_STAGE_COMPUTE_BIT, tonemapping_apply_tonemapping)
      PUSH_CONSTANTS(DisplayToneMappingArgs)
      BEGIN_PARAMETER()
        RW_TEXTURE2D(DISPLAY_TONEMAPPING_COLOR_INPUT_OUTPUT)
        RW_TEXTURE1D_READONLY(DISPLAY_TONEMAPPING_EXPOSURE_INPUT)
        SAMPLER1D(2)
        SAMPLER2D(LOCAL_EXPOSURE_ASSEMBLED_INPUT)
        SAMPLER2D(LOCAL_EXPOSURE_GUIDANCE_INPUT)
        TEXTURE2D(LOCAL_EXPOSURE_LUMINANCE_INPUT)
        TEXTURE2D(LOCAL_EXPOSURE_WEIGHT_INPUT)
      END_PARAMETER()
    };

    class HistogramShader : public ManagedShader
    {
      SHADER_SOURCE(HistogramShader, VK_SHADER_STAGE_COMPUTE_BIT, tonemapping_histogram)

      PUSH_CONSTANTS(ToneMappingHistogramArgs)

      BEGIN_PARAMETER()
        RW_TEXTURE1D(TONEMAPPING_HISTOGRAM_HISTOGRAM_INPUT_OUTPUT)
        RW_TEXTURE2D_READONLY(TONEMAPPING_HISTOGRAM_COLOR_INPUT)
        RW_TEXTURE1D_READONLY(TONEMAPPING_HISTOGRAM_EXPOSURE_INPUT)
        SAMPLER2D(LOCAL_EXPOSURE_ASSEMBLED_INPUT)
        SAMPLER2D(LOCAL_EXPOSURE_GUIDANCE_INPUT)
        TEXTURE2D(LOCAL_EXPOSURE_LUMINANCE_INPUT)
        TEXTURE2D(LOCAL_EXPOSURE_WEIGHT_INPUT)
      END_PARAMETER()
    };

    class ToneCurveShader : public ManagedShader
    {
      SHADER_SOURCE(ToneCurveShader, VK_SHADER_STAGE_COMPUTE_BIT, tonemapping_tone_curve)

      PUSH_CONSTANTS(ToneMappingCurveArgs)

      BEGIN_PARAMETER()
        RW_TEXTURE1D(TONEMAPPING_TONE_CURVE_HISTOGRAM_INPUT_OUTPUT)
        RW_TEXTURE1D(TONEMAPPING_TONE_CURVE_TONE_CURVE_INPUT_OUTPUT)
      END_PARAMETER()
    };

    class FastTonemappingShader : public ManagedShader {
      SHADER_SOURCE(FastTonemappingShader, VK_SHADER_STAGE_COMPUTE_BIT, tonemapping_fast_tonemapping)

      PUSH_CONSTANTS(FastToneMappingArgs)

      BEGIN_PARAMETER()
        TEXTURE2D(TONEMAPPING_APPLY_TONEMAPPING_COLOR_INPUT)
        RW_TEXTURE1D_READONLY(TONEMAPPING_APPLY_TONEMAPPING_EXPOSURE_INPUT)
        RW_TEXTURE2D(TONEMAPPING_APPLY_TONEMAPPING_COLOR_OUTPUT)
      END_PARAMETER()
    };

    class InverseTonemappingShader : public ManagedShader {
      SHADER_SOURCE(InverseTonemappingShader, VK_SHADER_STAGE_COMPUTE_BIT, tonemapping_inverse_tonemapping)

      PUSH_CONSTANTS(FastToneMappingArgs)

      BEGIN_PARAMETER()
        TEXTURE2D(TONEMAPPING_APPLY_TONEMAPPING_COLOR_INPUT)
        RW_TEXTURE1D_READONLY(TONEMAPPING_APPLY_TONEMAPPING_EXPOSURE_INPUT)
        RW_TEXTURE2D(TONEMAPPING_APPLY_TONEMAPPING_COLOR_OUTPUT)
      END_PARAMETER()
    };

  }

  DxvkToneMapping::DxvkToneMapping(DxvkDevice* device)
  : CommonDeviceObject(device)  {
  }

  DxvkToneMapping::~DxvkToneMapping()  {  }

  DxvkToneMapping::ExposureMode DxvkToneMapping::resolvedExposureMode() {
    switch (exposureMode()) {
    case ExposureMode::Global:
    case ExposureMode::Local:
    case ExposureMode::None:
      return exposureMode();
    default:
      return gameExposureMode();
    }
  }

  DxvkToneMapping::ExposureMode DxvkToneMapping::gameExposureMode() {
    switch (RtxOptions::effectiveTonemappingMode()) {
    case TonemappingMode::Local: return ExposureMode::Local;
    case TonemappingMode::Alt: return ExposureMode::None;
    default: return ExposureMode::Global;
    }
  }

  bool DxvkToneMapping::hasLegacyCurveSelection() {
    const RtxOptionImpl* options[] = {
      &RtxOptions::tonemappingModeObject(), &RtxOptions::useLegacyACESObject(),
      &tonemappingEnabledObject(), &finalizeWithACESObject(), &DxvkLocalToneMapping::gameCurveOption(),
    };
    for (const auto* option : options) {
      bool configured = false;
      option->forEachLayerValue([&configured](const RtxOptionLayer* layer, const GenericValue&) {
        configured = layer != RtxOptionLayer::getDefaultLayer();
        return !configured;
      });
      if (configured) {
        return true;
      }
    }
    return false;
  }

  DxvkToneMapping::Curve DxvkToneMapping::selectedCurve() {
    return uint32_t(curve()) <= uint32_t(Curve::Adaptive) ? curve() : Curve::GameDefault;
  }

  DxvkToneMapping::Curve DxvkToneMapping::resolvedCurve() {
    if (selectedCurve() != Curve::GameDefault) {
      return selectedCurve();
    }
    return gameCurve();
  }

  DxvkToneMapping::Curve DxvkToneMapping::gameCurve() {
    if (!hasLegacyCurveSelection()) {
      return Curve::Spectre;
    }
    const auto legacy = RtxOptions::effectiveTonemappingMode();
    if (legacy == TonemappingMode::Alt) {
      return Curve::Alt;
    }
    const bool aces = legacy == TonemappingMode::Local
      ? DxvkLocalToneMapping::gameFinalizesWithACES() : (tonemappingEnabled() && finalizeWithACES());
    if (aces) {
      return Curve::Aces;
    }
    return legacy == TonemappingMode::Global && tonemappingEnabled() ? Curve::Adaptive : Curve::None;
  }

  DxvkToneMapping::AcesFit DxvkToneMapping::resolvedAcesFit() {
    if (selectedCurve() == Curve::Aces) {
      return acesFit() == AcesFit::Narkowicz ? AcesFit::Narkowicz : AcesFit::Hill;
    }
    return gameAcesFit();
  }

  DxvkToneMapping::AcesFit DxvkToneMapping::gameAcesFit() {
    return RtxOptions::useLegacyACES() ? AcesFit::Narkowicz : AcesFit::Hill;
  }

  bool DxvkToneMapping::legacyAltActive() {
    return RtxOptions::effectiveTonemappingMode() == TonemappingMode::Alt;
  }

  float DxvkToneMapping::globalExposureFactor() {
    const bool legacyAlt = exposureMode() == ExposureMode::GameDefault && legacyAltActive();
    return exp2f(legacyAlt ? AltTonemap::exposureBias() : exposureBias());
  }

  bool DxvkToneMapping::usesAdaptiveCurve() {
    return resolvedCurve() == Curve::Adaptive || (selectedCurve() == Curve::GameDefault && gameAddsAdaptiveCurve());
  }

  bool DxvkToneMapping::gameAddsAdaptiveCurve() {
    return hasLegacyCurveSelection() && RtxOptions::effectiveTonemappingMode() == TonemappingMode::Global && tonemappingEnabled();
  }

  float DxvkToneMapping::neuralRenderingExposureFactor() {
    // The DLSS-NR passes expose with the selected tone mapper's bias. Their compression is the same for every curve.
    return exp2f(legacyAltActive() ? AltTonemap::exposureBias() : exposureBias());
  }

  void DxvkToneMapping::prewarmShaders(DxvkPipelineManager& pipelineManager) const {
    const auto& dlssNeuralRendering = m_device->getCommon()->metaDlssNeuralRendering();
    // Prewarm requested neural-rendering shaders while NGX checks support in the background.
    if (DlssNeuralRendering::enable() &&
        (!dlssNeuralRendering.isSupportChecked() || dlssNeuralRendering.supportsDlssNeuralRendering())) {
      FastTonemappingShader::getShader();
      InverseTonemappingShader::getShader();
    }

    DisplayTonemappingShader::getShader();
    GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, DisplayTonemappingShader, tonemapping_apply_tonemapping_local);
    if (!usesAdaptiveCurve()) {
      return;
    }

    HistogramShader::getShader();
    GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, HistogramShader, tonemapping_histogram_local);
    ToneCurveShader::getShader();
  }

  void DxvkToneMapping::showImguiSettings() {
    // HDR output sets brightness with paper white, so the SDR brightness slider is hidden and ignored then.
    if (!m_device->getCommon()->metaHdrOutput().active()) {
      RemixGui::SliderInt("Brightness", &RtxOptions::userBrightnessObject(), 0, 100, "%d");
    }

    // The Game default entries name what the game's configuration resolves to. The arrays are indexed by enum value.
    static const char* const kCurveNames[] = { "Game default", "None", "ACES", "Alt RGB shoulder", "Spectre (expanded BT.709)", "Adaptive Histogram (luminance)" };
    static const char* const kExposureNames[] = { "Game default", "Global", "Local", "None" };
    static_assert(IM_ARRAYSIZE(kCurveNames) == uint32_t(Curve::Adaptive) + 1);
    static_assert(IM_ARRAYSIZE(kExposureNames) == uint32_t(ExposureMode::None) + 1);

    const Curve gameDefault = gameCurve();
    std::string gameCurveDetail = gameDefault == Curve::Aces
      ? str::format("ACES, ", gameAcesFit() == AcesFit::Narkowicz ? "Narkowicz" : "Hill", " fit")
      : std::string(kCurveNames[uint32_t(gameDefault)]);
    if (gameAddsAdaptiveCurve() && gameDefault != Curve::Adaptive) {
      gameCurveDetail += ", adaptive histogram";
    }
    const std::string gameCurveName = str::format("Game default (", gameCurveDetail, ")");
    const char* curveNames[IM_ARRAYSIZE(kCurveNames)];
    std::copy(std::begin(kCurveNames), std::end(kCurveNames), curveNames);
    curveNames[0] = gameCurveName.c_str();
    RemixGui::Combo("Tone mapper", &curveObject(), curveNames, IM_ARRAYSIZE(curveNames));
    if (selectedCurve() == Curve::Aces) {
      RemixGui::Combo("ACES Fit", &acesFitObject(), "Hill (newer fit)\0Narkowicz (legacy fit)\0");
    }
    if (resolvedCurve() == Curve::Alt) {
      RemixGui::Checkbox("Toe", &AltTonemap::enableToeObject());
      if (AltTonemap::enableToe()) {
        RemixGui::SliderFloat("Toe Strength", &AltTonemap::toeStrengthObject(), 0.5f, 3.f);
      }
    }
    RemixGui::Separator();

    const std::string gameExposureName = str::format("Game default (", kExposureNames[uint32_t(gameExposureMode())], ")");
    const char* exposureNames[IM_ARRAYSIZE(kExposureNames)];
    std::copy(std::begin(kExposureNames), std::end(kExposureNames), exposureNames);
    exposureNames[0] = gameExposureName.c_str();
    RemixGui::Combo("Exposure type", &exposureModeObject(), exposureNames, IM_ARRAYSIZE(exposureNames));
    if (resolvedExposureMode() == ExposureMode::Local) {
      m_device->getCommon()->metaLocalToneMapping().showImguiSettings();
      if (usesAdaptiveCurve()) {
        showGlobalExposureSettings(false);
      }
    } else {
      showGlobalExposureSettings();
    }
    RemixGui::Separator();

    RemixGui::Checkbox("Color Grading", &colorGradingEnabledObject());
    if (colorGradingEnabled()) {
      ImGui::Indent();
      RemixGui::SliderFloat("Grading Strength", &colorGradingStrengthObject(), 0.f, 1.f);
      RemixGui::DragFloat("Contrast", &contrastObject(), 0.01f, 0.f, 2.f);
      RemixGui::DragFloat("Saturation", &saturationObject(), 0.01f, 0.f, 2.f);
      RemixGui::DragFloat3("Color Balance", &colorBalanceObject(), 0.01f, 0.f, 2.f);
      ImGui::Unindent();
    }
  }

  void DxvkToneMapping::showGlobalExposureSettings(bool exposureControls) {
    if (exposureControls) {
      if (exposureMode() == ExposureMode::GameDefault && legacyAltActive()) {
        RemixGui::DragFloat("Manual Exposure (EV)", &AltTonemap::exposureBiasObject(), 0.01f, -4.f, 4.f);
      } else {
        RemixGui::DragFloat("Manual Exposure (EV)", &exposureBiasObject(), 0.01f, -12.f, 12.f);
      }
    }
    if (usesAdaptiveCurve()) {
      RemixGui::Checkbox("Adaptive Tone Curve Debug", &tuningModeObject());
      if (tuningMode()) {
        ImGui::Indent();
        RemixGui::DragFloat("Curve Shift", &curveShiftObject(), 0.01f, 0.f, 0.f);
        RemixGui::DragFloat("Shadow Min Slope", &shadowMinSlopeObject(), 0.01f, 0.f, 0.f);
        RemixGui::DragFloat("Shadow Contrast", &shadowContrastObject(), 0.01f, 0.f, 0.f);
        RemixGui::DragFloat("Shadow Contrast End", &shadowContrastEndObject(), 0.01f, 0.f, 0.f);
        RemixGui::DragFloat("Min Stops", &toneCurveMinStopsObject(), 0.01f, 0.f, 0.f);
        RemixGui::DragFloat("Max Stops", &toneCurveMaxStopsObject(), 0.01f, 0.f, 0.f);
        RemixGui::DragFloat("Max Exposure Increase", &maxExposureIncreaseObject(), 0.01f, 0.f, 0.f);
        RemixGui::DragFloat("Dynamic Range", &dynamicRangeObject(), 0.01f, 0.f, 0.f);
        ImGui::Unindent();
      }
    }
  }

  void DxvkToneMapping::dispatchDisplayMapping(Rc<RtxContext> ctx, Rc<DxvkImageView> exposureView,
    const Resources::RaytracingOutput& rtOutput, bool autoExposureEnabled, bool resetHistory) {
    ScopedGpuProfileZone(ctx, "Display Tone Curve and Grading");
    ctx->setPushConstantBank(DxvkPushConstantBank::RTX);
    const auto& hdrOutput = m_device->getCommon()->metaHdrOutput();
    const float peak = hdrOutput.relativePeak();
    const ExposureMode exposure = resolvedExposureMode();
    const Curve curve = resolvedCurve();
    const bool adaptive = usesAdaptiveCurve();
    const bool localExposure = exposure == ExposureMode::Local;
    const bool meterExposure = autoExposureEnabled && (exposure != ExposureMode::None || exposureMode() == ExposureMode::GameDefault);
    const float exposureFactor = localExposure ? DxvkLocalToneMapping::exposureFactor() : globalExposureFactor();
    m_resetState |= resetHistory || peak != m_outputPeak || exposure != m_previousExposureMode || curve != m_previousCurve || adaptive != m_previouslyAdaptive;
    if (exposure != m_previousExposureMode || curve != m_previousCurve) {
      Logger::info(str::format("Display pipeline: exposure=", uint32_t(exposure), "; curve=", uint32_t(curve), "; adaptive=", adaptive));
    }
    m_outputPeak = peak;
    m_previousExposureMode = exposure;
    m_previousCurve = curve;
    m_previouslyAdaptive = adaptive;
    if (m_toneHistogram.image == nullptr) {
      createResources(ctx);
      m_resetState = true;
    }
    if (adaptive) {
      dispatchHistogram(ctx, exposureView, rtOutput.m_finalOutput.resource(Resources::AccessType::Read), meterExposure, localExposure, exposureFactor);
      dispatchToneCurve(ctx);
      m_resetState = false;
    }
    DisplayToneMappingArgs args{};
    args.curve = uint32_t(curve);
    args.acesNarkowiczFit = resolvedAcesFit() == AcesFit::Narkowicz;
    args.localExposure = localExposure;
    args.enableAutoExposure = meterExposure;
    args.exposureFactor = exposureFactor;
    args.outputPeak = peak;
    args.adaptiveCurve = adaptive;
    args.debugMode = tuningMode() && adaptive;
    args.hdrOutput = hdrOutput.active();
    args.altToeStrength = AltTonemap::enableToe() ? AltTonemap::toeStrength() : 1.0f;
    args.toneCurveMinStops = toneCurveMinStops();
    args.toneCurveMaxStops = toneCurveMaxStops();
    args.midGrayScale = hdrOutput.active() ? 1.0f : exp2f(RtxOptions::calcUserEVBias());
    args.colorGradingEnabled = colorGradingEnabled();
    args.colorBalance = colorBalance();
    args.contrast = contrast();
    args.saturation = saturation();
    args.gradingStrength = std::clamp(colorGradingStrength(), 0.0f, 1.0f);
    if (args.localExposure) {
      m_device->getCommon()->metaLocalToneMapping().bindExposureResources(ctx, rtOutput.m_finalOutputExtent, args.localExposureArgs);
    }
    ctx->pushConstants(0, sizeof(args), &args);
    ctx->bindResourceView(DISPLAY_TONEMAPPING_COLOR_INPUT_OUTPUT, rtOutput.m_finalOutput.view(Resources::AccessType::ReadWrite), nullptr);
    ctx->bindResourceView(DISPLAY_TONEMAPPING_EXPOSURE_INPUT, exposureView, nullptr);
    ctx->bindResourceView(2, m_toneCurve.view, nullptr);
    ctx->bindResourceSampler(2, ctx->getResourceManager().getSampler(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, args.localExposure ? GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, DisplayTonemappingShader, tonemapping_apply_tonemapping_local) : DisplayTonemappingShader::getShader());
    const auto groups = util::computeBlockCount(rtOutput.m_finalOutputExtent, VkExtent3D {16, 16, 1});
    ctx->dispatch(groups.width, groups.height, groups.depth);
  }

  void DxvkToneMapping::createResources(Rc<RtxContext> ctx) {
    DxvkImageCreateInfo desc = {};
    desc.type = VK_IMAGE_TYPE_1D;
    desc.flags = 0;
    desc.sampleCount = VK_SAMPLE_COUNT_1_BIT;
    desc.numLayers = 1;
    desc.mipLevels = 1;
    desc.stages = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    desc.access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    desc.tiling = VK_IMAGE_TILING_OPTIMAL;
    desc.layout = VK_IMAGE_LAYOUT_UNDEFINED;

    DxvkImageViewCreateInfo viewInfo = {};
    viewInfo.type = VK_IMAGE_VIEW_TYPE_1D;
    viewInfo.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.minLevel = 0;
    viewInfo.numLevels = 1;
    viewInfo.minLayer = 0;
    viewInfo.numLayers = 1;

    desc.extent = VkExtent3D{ TONEMAPPING_TONE_CURVE_SAMPLE_COUNT, 1, 1 };

    viewInfo.format = desc.format = VK_FORMAT_R32_UINT;
    viewInfo.usage = desc.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    m_toneHistogram.image = device()->createImage(desc, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXRenderTarget, "tone mapper histogram");
    m_toneHistogram.view = device()->createImageView(m_toneHistogram.image, viewInfo);
    ctx->changeImageLayout(m_toneHistogram.image, VK_IMAGE_LAYOUT_GENERAL);

    viewInfo.format = desc.format = VK_FORMAT_R32_SFLOAT;
    viewInfo.usage = desc.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    m_toneCurve.image = device()->createImage(desc, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXRenderTarget, "tone mapper curve");
    m_toneCurve.view = device()->createImageView(m_toneCurve.image, viewInfo);
    ctx->changeImageLayout(m_toneCurve.image, VK_IMAGE_LAYOUT_GENERAL);
  }

  void DxvkToneMapping::dispatchHistogram(
    Rc<RtxContext> ctx,
    Rc<DxvkImageView> exposureView,
    const Resources::Resource& colorBuffer,
    bool autoExposureEnabled,
    bool localExposure,
    float exposureFactor) {

    ScopedGpuProfileZone(ctx, "Tonemap: Generate Histogram");

    // Clear the histogram resource
    if(m_resetState) {
      VkClearColorValue clearColor;
      clearColor.float32[0] = clearColor.float32[1] = clearColor.float32[2] = clearColor.float32[3] = 0;

      VkImageSubresourceRange subRange = {};
      subRange.layerCount = 1;
      subRange.levelCount = 1;
      subRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

      ctx->clearColorImage(m_toneHistogram.image, clearColor, subRange);
    }

    // Prepare shader arguments
    ToneMappingHistogramArgs pushArgs = {};
    pushArgs.enableAutoExposure = autoExposureEnabled;
    if (localExposure) {
      m_device->getCommon()->metaLocalToneMapping().bindExposureResources(ctx, colorBuffer.view->imageInfo().extent, pushArgs.localExposure);
    }
    pushArgs.toneCurveMinStops = toneCurveMinStops();
    pushArgs.toneCurveMaxStops = toneCurveMaxStops();
    pushArgs.exposureFactor = exposureFactor;

    ctx->pushConstants(0, sizeof(pushArgs), &pushArgs);

    VkExtent3D workgroups = util::computeBlockCount(colorBuffer.view->imageInfo().extent, VkExtent3D{16, 16, 1 });

    ctx->bindResourceView(TONEMAPPING_HISTOGRAM_COLOR_INPUT, colorBuffer.view, nullptr);
    ctx->bindResourceView(TONEMAPPING_HISTOGRAM_HISTOGRAM_INPUT_OUTPUT, m_toneHistogram.view, nullptr);
    ctx->bindResourceView(TONEMAPPING_HISTOGRAM_EXPOSURE_INPUT, exposureView, nullptr);
    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, localExposure ? GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, HistogramShader, tonemapping_histogram_local) : HistogramShader::getShader());
    ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
  }

  void DxvkToneMapping::dispatchToneCurve(
    Rc<RtxContext> ctx) {

    ScopedGpuProfileZone(ctx, "Tonemap: Calculate Tone Curve");

    // Prepare shader arguments
    ToneMappingCurveArgs pushArgs = {};
    pushArgs.dynamicRange = dynamicRange();
    pushArgs.shadowMinSlope = shadowMinSlope();
    pushArgs.shadowContrast = shadowContrast();
    pushArgs.shadowContrastEnd = shadowContrastEnd();
    pushArgs.maxExposureIncrease = maxExposureIncrease();
    pushArgs.curveShift = curveShift();
    pushArgs.toneCurveMinStops = toneCurveMinStops();
    pushArgs.toneCurveMaxStops = toneCurveMaxStops();
    pushArgs.needsReset = m_resetState;
    pushArgs.outputPeak = m_device->getCommon()->metaHdrOutput().relativePeak();

    ctx->bindResourceView(TONEMAPPING_TONE_CURVE_HISTOGRAM_INPUT_OUTPUT, m_toneHistogram.view, nullptr);
    ctx->bindResourceView(TONEMAPPING_TONE_CURVE_TONE_CURVE_INPUT_OUTPUT, m_toneCurve.view, nullptr);
    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, ToneCurveShader::getShader());
    ctx->pushConstants(0, sizeof(pushArgs), &pushArgs);
    // One workgroup owns the complete curve and clears its histogram after reading it.
    ctx->dispatch(1, 1, 1);
  }

  void DxvkToneMapping::dispatchFastToneMapping(
    Rc<RtxContext> ctx,
    Rc<DxvkImageView> exposureView,
    const Resources::RaytracingOutput& rtOutput,
    bool autoExposureEnabled) {

    ScopedGpuProfileZone(ctx, "Fast Tone Mapping");

    // Prepare shader arguments
    FastToneMappingArgs pushArgs = {};
    pushArgs.enableAutoExposure = autoExposureEnabled;
    pushArgs.exposureFactor = neuralRenderingExposureFactor();

    const Resources::Resource& inputColorTexture = rtOutput.m_finalOutput.resource(Resources::AccessType::Read);
    const VkExtent3D workgroups = util::computeBlockCount(inputColorTexture.view->imageInfo().extent, VkExtent3D { 16 , 16, 1 });

    ctx->bindResourceView(TONEMAPPING_APPLY_TONEMAPPING_COLOR_INPUT, inputColorTexture.view, nullptr);
    ctx->bindResourceView(TONEMAPPING_APPLY_TONEMAPPING_EXPOSURE_INPUT, exposureView, nullptr);
    ctx->bindResourceView(TONEMAPPING_APPLY_TONEMAPPING_COLOR_OUTPUT, rtOutput.m_neuralRenderingInput.resource(Resources::AccessType::Write).view, nullptr);
    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, FastTonemappingShader::getShader());
    ctx->pushConstants(0, sizeof(pushArgs), &pushArgs);
    ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
  }

  void DxvkToneMapping::dispatchInverseToneMapping(
    Rc<RtxContext> ctx,
    Rc<DxvkImageView> exposureView,
    const Resources::RaytracingOutput& rtOutput,
    bool autoExposureEnabled) {

    ScopedGpuProfileZone(ctx, "Inverse Tone Mapping");

    // Prepare shader arguments
    FastToneMappingArgs pushArgs = {};
    pushArgs.enableAutoExposure = autoExposureEnabled;
    pushArgs.exposureFactor = neuralRenderingExposureFactor();
    // Highlight recovery (inverse-tonemap only path)
    pushArgs.enableHighlightRecovery = DlssNeuralRendering::enableHighlightRecovery() ? 1u : 0u;
    {
      const Vector4& t = DlssNeuralRendering::highlightRecoveryThresholds();
      pushArgs.highlightRecoveryThresholds = vec4(t.x, t.y, t.z, t.w);
    }

    const Resources::Resource& inputColorTexture = rtOutput.m_neuralRenderingOutput.resource(Resources::AccessType::Read);
    const Resources::Resource& inOutColorTexture = rtOutput.m_finalOutput.resource(Resources::AccessType::ReadWrite);
    const VkExtent3D workgroups = util::computeBlockCount(inputColorTexture.view->imageInfo().extent, VkExtent3D { 16 , 16, 1 });

    ctx->bindResourceView(TONEMAPPING_APPLY_TONEMAPPING_COLOR_INPUT, inputColorTexture.view, nullptr);
    ctx->bindResourceView(TONEMAPPING_APPLY_TONEMAPPING_EXPOSURE_INPUT, exposureView, nullptr);
    ctx->bindResourceView(TONEMAPPING_APPLY_TONEMAPPING_COLOR_OUTPUT, inOutColorTexture.view, nullptr);
    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, InverseTonemappingShader::getShader());
    ctx->pushConstants(0, sizeof(pushArgs), &pushArgs);
    ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
  }
}
