# Exposure, tone curves and grading

The developer menu's Tonemapping panel (Rendering > Post-Processing > Tonemapping) controls everything between the
rendered scene and the display encoding.

## For modders

The panel has four parts, in this order:

1. **Brightness.** Moves middle gray without changing black or the peak. Hidden in HDR, where paper white sets it.
2. **Tone mapper** (`rtx.tonemap.curve`). None, ACES (Hill or Narkowicz fit), Alt RGB shoulder, Spectre, or Adaptive
   Histogram. Game default uses the curve the game's configuration selects, see below. The curves are described in
   [HDR-TONE-MAPPERS.md](HDR-TONE-MAPPERS.md).
3. **Exposure type** (`rtx.tonemap.exposureMode`). Global auto exposure, Local adaptation, or None (manual exposure
   only), each with its settings below it. Game default uses the exposure the game's configuration selects.
4. **Color Grading.** Grading strength, contrast, saturation and color balance, applied after the curve for every
   exposure type and curve.

Exposure type and Tone mapper are independent. Local exposure can feed any curve.

**Game default** keeps the look of a game whose `rtx.conf` predates these options. It reads `rtx.tonemappingMode`,
`rtx.useLegacyACES`, `rtx.tonemap.tonemappingEnabled`, `rtx.tonemap.finalizeWithACES` and
`rtx.localtonemap.finalizeWithACES`:

| Game configuration | Exposure | Curve |
| --- | --- | --- |
| None of these options set | Local | Spectre |
| `tonemappingMode` Local (default) | Local | ACES, if `localtonemap.finalizeWithACES` (default on), otherwise None |
| `tonemappingMode` Global | Global | Adaptive Histogram, then ACES if `tonemap.finalizeWithACES`, if `tonemappingEnabled`; otherwise None |
| `tonemappingMode` Alt | Manual bias from `rtx.altTonemap.exposureBias`, multiplied by auto exposure when enabled | Alt RGB shoulder |

A Game default ACES curve takes its fit from `rtx.useLegacyACES`: true is Narkowicz, false is Hill. Half-Life 2 RTX
ships with `rtx.useLegacyACES = False`, so it resolves to the Hill fit.

## How it works

**Frame order.** `RtxContext::dispatchToneMapping` runs auto exposure, then the local exposure analysis when the exposure
type is Local (`DxvkLocalToneMapping::dispatchAnalysis`, which builds the exposure pyramid), then
`DxvkToneMapping::dispatchDisplayMapping`. Everything else happens in that one compute pass,
`tonemapping_apply_tonemapping.comp.slang`:

1. Multiply by the exposure: auto exposure times the manual bias, and the local gain when local exposure is on.
2. Apply the adaptive histogram curve, when it is selected or the game's Global mode adds it.
3. Apply the selected curve (`applyDisplayToneCurve` in `display_tone_mapping.slangh`).
4. Apply color grading.
5. Apply brightness as a signed power that keeps black and the peak, except for Spectre, which applies brightness
   through its middle-gray anchor. For peak P, gray G = 0.18 and target T = G times the brightness scale, the power is
   `log2(T / P) / log2(G / P)`, and `f(x) = sign(x) * P * (|x| / P)^power`.
6. Map Spectre's output into the display gamut, and clip None to the display in BT.2020.

In HDR the curves' peak is peak white / paper white (`DxvkHdrOutput::relativePeak`), otherwise 1. The pass works in
float32 and writes FP16. The dither pass that follows encodes the working buffer, see [HDR-OUTPUT.md](HDR-OUTPUT.md).

**Resolution.** `DxvkToneMapping::resolvedCurve` and `resolvedExposureMode` return the user's choice, or
`gameCurve` and `gameExposureMode` when it is Game default. `hasLegacyCurveSelection` checks whether any of the game's
options is set in a non-default option layer, which is what selects Spectre for games without a configuration.

**Local exposure.** The pyramid is unchanged from the original local tone mapper. Its final-combine pass is gone:
`local_exposure.slangh` reconstructs the guided gain per pixel inside the display pass (the `LOCAL_EXPOSURE=1` shader
variant) and inside the histogram pass, so the adaptive curve meters the locally exposed image. The coarsest pyramid
level follows the image height, `rtx.localtonemap.mip + log2(height / 1440)`, with the fraction blended between two
levels, so the adaptation footprint covers the same share of the frame at every resolution. The exposure setting
`rtx.localtonemap.exposure` is a linear factor that the menu shows in stops.

**Adaptive histogram curve.** `tonemapping_tone_curve.comp.slang` runs as a single workgroup, because every thread
reads the whole histogram and the shader clears it after use. The curve's top end follows the relative peak, so it
reaches the display's peak in HDR.
