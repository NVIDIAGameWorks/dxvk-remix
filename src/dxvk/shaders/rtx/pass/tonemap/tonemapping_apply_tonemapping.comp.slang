//!variant tonemapping_apply_tonemapping.comp LOCAL_EXPOSURE=0
//!variant tonemapping_apply_tonemapping_local.comp LOCAL_EXPOSURE=1
//!end-variants

#ifndef LOCAL_EXPOSURE
#define LOCAL_EXPOSURE 0
#endif

#include "rtx/pass/tonemap/display_tone_mapping.slangh"
#if LOCAL_EXPOSURE
#include "rtx/pass/local_tonemap/local_exposure.slangh"
#endif

[[vk::binding(DISPLAY_TONEMAPPING_COLOR_INPUT_OUTPUT)]]
RWTexture2D<float4> InOutColorBuffer;
[[vk::binding(DISPLAY_TONEMAPPING_EXPOSURE_INPUT)]]
RWTexture1D<float> InExposure;
[[vk::binding(2)]]
Sampler1D<float> AdaptiveCurve;

layout(push_constant)
ConstantBuffer<DisplayToneMappingArgs> cb;

float3 applyAdaptiveCurve(float3 color)
{
  const float luminance = max(calcBt709Luminance(color), exp2(cb.toneCurveMinStops));
  const float coordinate = (log2(luminance) - cb.toneCurveMinStops) / max(cb.toneCurveMaxStops - cb.toneCurveMinStops, 1e-6f);
  const float mapped = exp2(AdaptiveCurve.SampleLevel(saturate(coordinate), 0).r);
  return color * (mapped / luminance);
}

[shader("compute")]
[numthreads(16, 16, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
  uint width, height;
  InOutColorBuffer.GetDimensions(width, height);
  if (any(pixel >= uint2(width, height)))
  {
    return;
  }
  const float4 source = InOutColorBuffer[pixel];
  float3 color = source.rgb * getExposure(InExposure, cb.enableAutoExposure, cb.exposureFactor);
#if LOCAL_EXPOSURE
  const float localGain = reconstructLocalExposureGain(color, pixel, uint2(width, height), cb.localExposureArgs);
  float4 debugColor;
  if (localExposureDebugColor(pixel, uint2(width, height), localGain, cb.localExposureArgs.debugView, debugColor))
  {
    InOutColorBuffer[pixel] = debugColor;
    return;
  }
  color *= localGain;
#endif
  if (cb.debugMode)
  {
    const float2 uv = pixel / float2(width, height);
    if (uv.x > .475f)
    {
      color = applyAdaptiveCurve(color);
    }
    const float plot = 1.0f - (1.0f + AdaptiveCurve.SampleLevel(uv.x, 0).r * .5f / 15.5876f);
    if (abs(uv.y - plot) <= .005f)
    {
      color = lerp(color, float3(1), .5f);
    }
  }
  else
  {
    if (cb.adaptiveCurve)
    {
      color = applyAdaptiveCurve(color);
    }
    color = applyDisplayToneCurve(color, cb.curve, cb.acesNarkowiczFit, cb.outputPeak, cb.midGrayScale, cb.altToeStrength);
  }
  if (cb.colorGradingEnabled)
  {
    color = gradeDisplayColor(color, cb.colorBalance, cb.contrast, cb.saturation, cb.gradingStrength);
  }
  // Spectre applies brightness through its anchor.
  if (cb.curve != kDisplayCurveSpectre)
  {
    color = applyDisplayBrightnessPower(color, cb.midGrayScale, cb.outputPeak);
  }
  if (cb.curve == kDisplayCurveSpectre)
  {
    mapDisplayGamut(color, cb.outputPeak, cb.hdrOutput);
  }
  if (cb.hdrOutput && cb.curve == kDisplayCurveNone)
  {
    const float3 clipped = clamp(mul(kDisplay709To2020, color), 0.0f, cb.outputPeak);
    color = mul(kDisplay2020To709, clipped);
  }
  color = cb.hdrOutput ? clamp(color, -float16Max, float16Max) : saturate(color);
  InOutColorBuffer[pixel] = float4(color, 1.0f);
}
