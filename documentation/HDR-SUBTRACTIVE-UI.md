# Ordered subtractive UI blending

In HDR the game's back buffer is gamma-2.2 encoded RGBA16F, see [HDR-OUTPUT.md](HDR-OUTPUT.md). Hardware blending into
a float target does not clamp the way the 8-bit target the game expects would, and subtractive blends then drive pixels
below zero. D3D9 draws that blend with `SUBTRACT` or `REVSUBTRACT` into that back buffer, on a written RGB or alpha
channel, go through an emulated blend instead. Every other draw keeps its fragment shader and hardware blending.

## Blend behavior

The emulation follows Filippo Tarpini's Luma-Framework helpers, see `documentation/licenses/Luma-LICENSE.md`. It keeps
the source and destination factors, constant factors, separate RGB and alpha operations and the channel write mask.
Source RGB is floored at zero and source alpha clamped to 0 to 1. After each fragment, RGB is floored at
min(previous background, 0) and alpha is clamped to 0 to 1, so ordinary content cannot go negative through subtraction
while existing negative values, colors outside Rec.709, survive. Values above 1 stay available for highlights. The
clamps apply per fragment, including between overlapping primitives of one draw. 8-bit rounding and an upper RGB clamp
are not emulated.

## Implementation

`D3D9DeviceEx::ShouldEmulateSubtractiveBlend` selects the path per draw, and `RtxContext::drawSubtractive` or
`drawIndexedSubtractive` wraps the draw in `RtxSubtractiveBlend::begin` and `end`. `begin` removes the color target from
the framebuffer, binds it as a coherent storage image, and binds a fragment shader that `createSubtractiveBlendCode`
builds from the original SPIR-V: a new entry point that calls the original, then inside an ordered fragment interlock
loads the destination, evaluates the blend, clamps, applies the write mask and stores. The variant keeps the original's
resource declarations and specialization constants and has its own shader key. Blend constants come from a uniform
buffer slice per draw. Single-sample draws use `PixelInterlockOrderedEXT`, multisampled draws `SampleInterlockOrderedEXT`
with per-sample storage access. `end` restores the shader, targets, bindings, sample count, viewports and scissors.

The back buffer gets `VK_IMAGE_USAGE_STORAGE_BIT` in `D3D9CommonTexture` when the device supports the interlock and the
format and sample count allow it. `VK_EXT_fragment_shader_interlock` is an optional device extension.

## Fallbacks

The hardware blend is kept, with one warning per device, when the interlock or fragment storage writes are unavailable,
when a multisampled target lacks sample interlock, multisample storage images or sample-rate shading, and for draws the
wrapper cannot preserve: multiple color targets, dual-source blending, fragment depth or sample-mask outputs, depth
writes with depth testing, stencil writes, logic operations and alpha-to-coverage. Early fragment tests must not commit
depth or stencil before the original shader's discard runs, which is why those cases are excluded.
