# HDR output

Remix can present in HDR10 on a monitor where Windows HDR is on. The scene keeps its highlights above paper white, the
game's own UI stays at paper white, and the Remix menus stay SDR.

## For modders and players

1. Turn on Windows HDR for the monitor the game runs on.
2. Press Alt+X, open the Display tab and tick HDR. The checkbox only appears while that monitor reports HDR.
3. Set **Paper white** to the brightness of UI white and diffuse white, in nits. 203 is the default.
4. **Peak white** is read from the monitor. Tick **Override peak white** to set it yourself, for example when the
   monitor reports a peak it cannot reach.

The Brightness slider is hidden in HDR, because paper white takes its place. HDR falls back to SDR while the window is
on an SDR monitor or Windows HDR is off, and comes back when it is available again. HDR output is always HDR10, because
DLSS Frame Generation does not support scRGB.

The settings are `rtx.hdr.enabled`, `rtx.hdr.paperWhiteNits`, `rtx.hdr.overridePeakWhite` and `rtx.hdr.peakWhiteNits`.
Paper white is limited to 48 to 500 nits and never exceeds the peak. A manual peak is limited to 48 to 4000 nits. The
older `rtx.hdr.paperWhite`, in 80-nit units, is read when `rtx.hdr.paperWhiteNits` is zero.

## How it works

**Monitor state.** `DxvkHdrOutput` (`rtx_hdr_output.cpp`) finds the window's monitor and reads its `DXGI_OUTPUT_DESC1`
through the system `dxgi.dll`, loaded by absolute path so that DXVK's own DXGI is not used. HDR is available when the
output's color space is BT.2020 PQ. The query runs when the monitor changes, when `WM_DISPLAYCHANGE` or
`WM_SETTINGCHANGE` arrives, and otherwise once a second, outside the mutex the render thread takes. Invalid or missing
peak metadata counts as 1000 nits. `resolveHdrLuminance` turns the settings and the monitor's peak into the paper white
and peak white the frame is rendered for.

**Swapchain.** `D3D9SwapChainEx` requests an HDR10 swapchain format (`A2B10G10R10` or `A2R10G10B10` with
`VK_COLOR_SPACE_HDR10_ST2084_EXT`) when HDR is enabled and available, with the SDR formats as the fallback. The game's
back buffers are promoted to `A16B16G16R16F` so the scene can exceed 1.0 while the game's UI composites over it. The
promotion happens in place, keeping the game's surface objects, and lasts until the game resets the device. While HDR is
active the Remix HUD and menus are drawn into the back buffer before presentation, so they land at paper white rather
than at the PQ maximum.

**Working buffer.** The display pass tone maps to a relative peak of peak white / paper white, so 1.0 is paper white. The
dither pass stores the result as signed gamma 2.2 in extended Rec.709: `sign(x) * abs(x)^(1/2.2)`. Negative channels
represent colors outside Rec.709 and survive the game's UI blending.

**Presentation.** The present shaders share `dxvk_present_hdr.h`: decode gamma 2.2, convert Rec.709 to BT.2020, clamp
negatives, scale by paper white over 10,000 nits, PQ encode and dither to 10 bits. The SDR gamma ramp is skipped in HDR.
`DxvkSwapchainBlitter::setHdrOutput` carries the mode and paper white into the push constants.

**Known limits.**
- The promoted back buffer reports `A16B16G16R16F`, so a game that copies its back buffer into a surface of the format
  it asked for fails the format check in `GetRenderTargetData`.
- A game that asked for an X8 back buffer gets a real alpha channel after promotion. Blends that read destination alpha
  behave differently from the always-one alpha DXVK gives X8 targets.
- Promotion is one way until the next device reset, so these differences persist after HDR is switched off.
- Subtractive UI blends into the FP16 back buffer are emulated, see [HDR-SUBTRACTIVE-UI.md](HDR-SUBTRACTIVE-UI.md).
  Other blends keep hardware blending and can produce values below zero or above one that an 8-bit target would clamp.
