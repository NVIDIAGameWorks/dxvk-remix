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
#pragma once

#include "dxvk_format.h"
#include "dxvk_include.h"
#include "dxvk_context.h"
#include "rtx_resources.h"

#include "../spirv/spirv_code_buffer.h"
#include "../util/util_matrix.h"
#include "rtx_options.h"
#include "rtx/pass/tonemap/tonemapping.h"

namespace dxvk {

  class DxvkDevice;
  class DxvkPipelineManager;

  class DxvkToneMapping: public CommonDeviceObject {
  public:
    explicit DxvkToneMapping(DxvkDevice* device);
    ~DxvkToneMapping();

    void dispatchFastToneMapping(
      Rc<RtxContext> ctx,
      Rc<DxvkImageView> exposureView,
      const Resources::RaytracingOutput& rtOutput,
      bool autoExposureEnabled);

    void dispatchInverseToneMapping(
      Rc<RtxContext> ctx,
      Rc<DxvkImageView> exposureView,
      const Resources::RaytracingOutput& rtOutput,
      bool autoExposureEnabled);

    void prewarmShaders(DxvkPipelineManager& pipelineManager) const;

    void showImguiSettings();
    void showGlobalExposureSettings(bool exposureControls = true);
    void dispatchDisplayMapping(Rc<RtxContext> ctx, Rc<DxvkImageView> exposureView,
      const Resources::RaytracingOutput& rtOutput, bool autoExposureEnabled, bool resetHistory);

    enum class ExposureMode : uint32_t { GameDefault = 0, Global = 1, Local = 2, None = 3 };
    enum class Curve : uint32_t {
      GameDefault = kDisplayCurveGameDefault,
      None = kDisplayCurveNone,
      Aces = kDisplayCurveAces,
      Alt = kDisplayCurveAlt,
      Spectre = kDisplayCurveSpectre,
      Adaptive = kDisplayCurveAdaptive,
    };
    enum class AcesFit : uint32_t { Hill = 0, Narkowicz = 1 };

    // The exposure mode, curve and ACES fit in effect: the user's choice, or the game's when that is Game default.
    static ExposureMode resolvedExposureMode();
    static Curve resolvedCurve();
    static AcesFit resolvedAcesFit();
    // The exposure mode, curve and ACES fit that the game's configuration selects, whatever the user picked.
    static ExposureMode gameExposureMode();
    static Curve gameCurve();
    static AcesFit gameAcesFit();
    // Returns whether the game's configuration adds the adaptive histogram response before its curve.
    static bool gameAddsAdaptiveCurve();
    static bool usesAdaptiveCurve();
    static float globalExposureFactor();
    // Returns whether the game's configuration selects the Alt tone mapper (rtx.tonemappingMode = 2).
    static bool legacyAltActive();

    // The Alt tone mapper's own settings. Its exposure bias is the game default exposure while legacyAltActive().
    struct AltTonemap {
      RTX_OPTION("rtx.altTonemap", float, exposureBias, -2.0f,
        "Manual exposure in EV while the game selects the Alt tone mapper and the exposure type is Game default. "
        "Auto exposure multiplies it when enabled.");
      RTX_OPTION("rtx.altTonemap", bool, enableToe, true,
        "Adds a smooth toe below middle gray (0.18) to the Alt RGB shoulder. The toe runs before the shoulder, "
        "in BT.709 with its primaries pulled 15% toward white, so deepened shadows do not oversaturate.");
      RTX_OPTION("rtx.altTonemap", float, toeStrength, 1.3f,
        "Strength of the Alt toe. 1 is neutral, values above 1 deepen shadows and values below 1 lift them.");
    };

    RTX_OPTION("rtx.tonemap", ExposureMode, exposureMode, ExposureMode::GameDefault,
      "Exposure adaptation before the final tone curve: 0: Game default, 1: Global auto exposure, 2: Local adaptation, 3: None (manual exposure only).");
    RTX_OPTION("rtx.tonemap", Curve, curve, Curve::GameDefault,
      "Final display tone curve, independent of exposure adaptation: 0: Game default (the curve the game's rtx.tonemappingMode and ACES options select, or Spectre when they are not set), "
      "1: None (clipped to the display), 2: ACES (rtx.tonemap.acesFit selects the fit), 3: Alt RGB shoulder, 4: Spectre (expanded BT.709), 5: Adaptive histogram (luminance).");
    RTX_OPTION("rtx.tonemap", AcesFit, acesFit, AcesFit::Hill,
      "ACES fit used when rtx.tonemap.curve is 2: 0: Hill fit, with its input and output color matrices, 1: Narkowicz fit, per channel. A Game default ACES curve follows rtx.useLegacyACES instead.");

  private:
    void createResources(Rc<RtxContext> ctx);

    // Returns whether any of the game's tone mapping options is set, so Game default follows them instead of Spectre.
    static bool hasLegacyCurveSelection();
    static Curve selectedCurve();
    static float neuralRenderingExposureFactor();

    void dispatchHistogram(
      Rc<RtxContext> ctx,
      Rc<DxvkImageView> exposureView,
      const Resources::Resource& colorBuffer,
      bool autoExposureEnabled,
      bool localExposure,
      float exposureFactor);

    void dispatchToneCurve(
      Rc<RtxContext> ctx);

    Resources::Resource m_toneHistogram;
    Resources::Resource m_toneCurve;

    // The adaptive curve's history resets when any of these changes.
    float m_outputPeak = 1.0f;
    ExposureMode m_previousExposureMode = ExposureMode::GameDefault;
    Curve m_previousCurve = Curve::GameDefault;
    bool m_resetState = true;
    bool m_previouslyAdaptive = false;

    RTX_OPTION("rtx.tonemap", float, exposureBias, 0.f, "The exposure value to use for the global tonemapper when auto exposure is disabled, or a bias multiplier on top of the auto exposure's calculated exposure value.");
    RTX_OPTION("rtx.tonemap", bool, tonemappingEnabled, true, "Enables the adaptive histogram tone curve when rtx.tonemappingMode is Global and rtx.tonemap.curve is Game default.");
    RTX_OPTION("rtx.tonemap", bool, colorGradingEnabled, false, "Enables color grading after the display tone curve.");
    RTX_OPTION("rtx.tonemap", float, colorGradingStrength, 1.0f, "Blend between the ungraded and the graded color. Range 0 to 1.");

    // Color grading settings
    RTX_OPTION("rtx.tonemap", Vector3, colorBalance, Vector3(1.0f, 1.0f, 1.0f), "The color tint to apply after tonemapping when color grading is enabled for the tonemapper (rtx.tonemap.colorGradingEnabled). Values should be in the range [0, 2].");
    RTX_OPTION("rtx.tonemap", float, contrast, 1.0f, "The contrast adjustment to apply after tonemapping when color grading is enabled for the tonemapper (rtx.tonemap.colorGradingEnabled). Values should be in the range [0, 2].");
    RTX_OPTION("rtx.tonemap", float, saturation, 1.0f, "The saturation adjustment to apply after tonemapping when color grading is enabled for the tonemapper (rtx.tonemap.colorGradingEnabled). Values should be in the range [0, 2].");

    // Tone curve settings
    // Important that the min/max here do now under/overflow the dyamic range of input, or visual errors will be noticeable
    RTX_OPTION("rtx.tonemap", float, toneCurveMinStops, -24.0f, "Low endpoint of the tone curve (in log2(linear)).");
    RTX_OPTION("rtx.tonemap", float, toneCurveMaxStops, 8.0f, "High endpoint of the tone curve (in log2(linear))."); 
    RTX_OPTION("rtx.tonemap", bool,  tuningMode, false, "A flag to enable a debug visualization to tune the tonemapping exposure curve with, as well as exposing parameters for tuning the tonemapping in the UI.");
    RTX_OPTION("rtx.tonemap", bool,  finalizeWithACES, false, "A flag to enable applying a final pass of ACES tonemapping to the tonemapped result.");
    RTX_OPTION("rtx.tonemap", float, dynamicRange, 15.f, "Range [0, inf). Without further adjustments, the tone curve will try to fit the entire luminance of the scene into the range [-dynamicRange, 0] in linear photographic stops. Higher values adjust for ambient monitor lighting; perfect conditions -> 17.587 stops.");
    RTX_OPTION("rtx.tonemap", float, shadowMinSlope, 0.f, "Range [0, inf). Forces the tone curve below a linear value of 0.18 to have at least this slope, making the tone darker.");
    RTX_OPTION("rtx.tonemap", float, shadowContrast, 0.f, "Range [0, inf). Additional gamma power to apply to the tone of the tone curve below shadowContrastEnd.");
    RTX_OPTION("rtx.tonemap", float, shadowContrastEnd, 0.f, "Range (-inf, 0]. High endpoint for the shadow contrast effect in linear stops; values above this are unaffected.");
    RTX_OPTION("rtx.tonemap", float, curveShift, 0.0f, "Range [0, inf). Amount by which to shift the tone curve up or down. Nonzero values will cause additional clipping.");
    RTX_OPTION("rtx.tonemap", float, maxExposureIncrease, 5.f, "Range [0, inf). Forces the tone curve to not increase luminance values at any point more than this value.");
  };
  
}
