# HUD-less input for DLSS Frame Generation

DLSS Frame Generation receives the rendered scene before the game draws its UI, as `pHudless`, next to the final
composited frame as `pBackbuffer`. No separate UI color or UI alpha buffer is supplied. HDR output is HDR10 only, which
Frame Generation supports.

## Capture

`RtxContext::dispatchDLFG` copies the game target right after Remix blits its finished scene into it, so the snapshot
has the selected tone mapper, lens effects, output gamma and dithering, and the game target's format and sample count.
Later game draws, including the game's UI, and the Remix menus are not in it. This relies on the existing boundary
between Remix's rendering and the game's raster draws: UI a game draws earlier is in the snapshot, and post-processing a
game draws later is missing from it.

## Encoding and synchronization

At presentation `RtxContext::prepareDLFG` converts the snapshot with the same `DxvkSwapchainBlitter` shaders, rectangles,
gamma ramp, output mode and paper white as the final image, on its own context so the game's pipeline state is left
alone. Each virtual back buffer of `DxvkDLFGPresenter` has a matching HUD-less image, following the same acquire and
present semaphores. The conversion is submitted after the final frame's command list on the graphics queue, and only the
last submission signals the semaphore that wakes Frame Generation. When graphics and Frame Generation use different
queue families the images use concurrent sharing. `DxvkDLFG::dispatch` rebuilds the NGX feature when the output format or
the HDR flag changes, and `NGXDLFGContext::evaluate` rejects a HUD-less image whose format or extent differs from the
composited frame.

Interpolation metadata is consumed once per presentation and checked against the frame ID, so a frame without a new
scene does not reuse an older snapshot. Before the swapchain is recreated, queued CS work and the submission queue are
drained, because a present status can be reused while older present jobs still read the HUD-less and color views.

## Cost and scope

One scene copy and one presentation conversion per rendered frame, one snapshot in the game target's format, and one
encoded image per virtual back buffer. Nothing is allocated per frame once sizes are stable. The game's blend sequence is
unchanged, so UI drawn with destination-dependent or subtractive blends works. Supplying the clean image does not by
itself remove every UI artifact from generated frames.

NVIDIA's [DLSS-G integration guide](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS_G.md)
asks for a HUD-less input with the final buffer's color space, post-processing and dimensions, which this provides.
Remix uses the bundled NGX Vulkan SDK directly rather than Streamline.
