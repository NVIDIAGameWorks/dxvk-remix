# Display tone curves

## Code layout

`tone_curves.slangh` includes the Hill fit from `ACES.hlsl` and defines the Narkowicz fit, both HDR extensions and the Nova curve.
`display_tone_mapping.slangh` selects the curve and applies grading and brightness.
`tonemapping.slangh` contains the exposure helpers and `display_color_spaces.slangh` contains the color transforms.

## The curves

| `rtx.tonemap.curve` | Curve |
| --- | --- |
| 0 | Game default, see [HDR-DISPLAY-PIPELINE.md](HDR-DISPLAY-PIPELINE.md) |
| 1 | None. No shoulder. SDR clips to 0 to 1, HDR clips to the peak in BT.2020. |
| 2 | ACES. `rtx.tonemap.acesFit` picks the Hill fit (0, default) or the Narkowicz fit (1). |
| 3 | Nova, with a toe below middle gray (`rtx.novaTonemap.enableToe`, `rtx.novaTonemap.toeStrength`). |
| 4 | Adaptive histogram, a luminance curve built from the image's histogram each frame. |

In SDR every curve's peak is 1. In HDR it is peak white / paper white.

The Tone mapper menu lists the two ACES fits as separate entries, ACES (Hill fit) and ACES (Narkowicz fit).
Choosing either one sets both `rtx.tonemap.curve` and `rtx.tonemap.acesFit`, so config files keep working unchanged.

### ACES

SDR uses two fits: `ACESFilmApproximation` (Narkowicz, per Rec.709 channel) and `ACESFitted` (Hill,
between its input and output matrices). In both SDR and HDR, the Hill fit fades in its black offset with a quintic
weight below an input of about 0.00827 per channel. This preserves detail near black. Above that point the offset
matches the original fit. HDR extends both curves in two steps:

1. `narkowiczAcesExtended` or `hillAcesExtended` extends the fit without an upper limit. Each fit is a quadratic over
   a quadratic, f(x) = N(x) / D(x). Below x0, the input where f outputs middle gray, the extended fit returns f. Above
   x0 it continues along the tangent, 0.18 + m (x - x0), where m = f'(x0).
2. `ACESFilmHDR` applies `reinhardPiecewiseSmooth` anchored at 0.18, per Rec.709 channel, which rolls the result off
   to the peak.

x0 is the positive root of N(x) - 0.18 D(x) = 0 and m follows from the quotient rule. Both are stored as constants:

| Fit | x0 | m |
| --- | --- | --- |
| Narkowicz | 0.130170745 | 1.796230402 |
| Hill | 0.263146682 | 0.903885212 |

The two fits put middle gray at different brightness: Narkowicz maps 0.18 to 0.267 and Hill maps it to about 0.106, so
switching fits changes the overall brightness by about 1.3 stops.

### Nova

`novaToneCurve` runs the toe first, in BT.709 with each primary pulled 15% toward D65 so deepened shadows do not
oversaturate. It then applies a shoulder anchored at 0.18 in expanded BT.709. Both steps pass negative channel values through.

### DLSS-NR round trip

DLSS neural rendering works on SDR, so `tonemapping_fast_tonemapping.comp.slang` compresses the exposed scene before it
and `tonemapping_inverse_tonemapping.comp.slang` restores it afterwards. Both use `reinhardPiecewiseSmooth(x, 1, 0.18)`.
Values up to middle gray pass through, and the inverse pass multiplies
the result by the original over its compressed value per channel, so a pixel NR leaves alone comes back exactly. The
compression is the same for every curve. Only the exposure follows the selected tone mapper. Highlight recovery blends
channels that were very bright and compressed heavily back to their original value, per channel, so colored highlights
keep their hue.

## Working space

HDR working RGB uses extended Rec.709, so negative components represent colors outside Rec.709. Gamma encoding is
`sign(x) * abs(x)^(1/2.2)` with the matching signed decode at presentation. HDR10 presentation converts to BT.2020,
clamps negatives, scales by paper white and applies PQ.
