# Importance in Sparse Rendering

Sparse rendering traces only a share of the pixels each frame, and Ray
Reconstruction (RR) fills in the rest. A uniform rate wastes samples where RR
has already converged, and starves the places that RR cannot fill well. The
**Importance** mode moves a fixed sample budget toward those places. It finds
where RR's output is still unstable, or where RR has no history yet, and gives
those pixels higher sampling rates. The other pixels get lower rates, so the
number of traced pixels stays the same.

## Configuration

`rtx.sparseRendering.mode` selects how the rates vary across the screen.
Uniform is the default until importance mode gets tuned.

| Mode | Rates |
| --- | --- |
| Uniform (1) | Every pixel uses the target rate. |
| Importance (2) | The rates follow an importance map, as this page describes. |

The target rate sets the budget, and the importance only moves samples around.
Raising one weight therefore takes samples from everything else. The rates stay
between `importanceMinPerPixelSamplingRate` and `maxPerPixelSamplingRate`.

Each kind of content that earns samples has its own weight. All options below
are under `rtx.sparseRendering`, and 0 disables a term.

| Gives samples to | Option | Default |
| --- | --- | --- |
| Noise in RR's output | `importanceTemporalVarianceWeight` | 0.1 |
| Noisy glossy and mirror surfaces | `importanceSpecularWeight` | 0.5 |
| Detail that RR smooths away | `importanceTemporalResidualWeight` | 0.05 |
| Newly revealed surfaces | `importanceDisocclusionWeight` | 0.05 |
| The frames after a reveal | `importanceDisocclusionAgeWeight` | 0.5 |
| Revealed surfaces with noisy direct light | `importanceRevealEstimateWeight` | 0.1 |
| Shadow edges | `importanceShadowEdgeWeight` | 0.1 |
| Geometry about a pixel across that flickers, such as fences | `importanceAliasingWeight` | 0.05 |
| Noisy thin geometry | `importanceThinGeometryWeight` | 0.1 |
| A minimum for geometry about a pixel wide that flickers | `importanceUnstableThinBoostWeight` | 0 |
| Glass and water that both reflect and refract | `importancePsrRefractorWeight` | 0.2 |

The specular and thin geometry weights scale the noise term rather than add to
it. The age weight is a share of the disocclusion weight. The shadow edge and
reveal estimate terms need RTXDI with best light sampling or gradients on.

These options trade quality for cost:

| Option | Default | Effect |
| --- | --- | --- |
| `importancePerBlock` | On | Each 2x2 block of pixels shares one rate. Off gives sharper rates but costs more. |
| `temporalVarianceMap.halfResolution` | On | Measures the noise once per 2x2 block. It costs less, but loses some quality during fast camera turns. It needs `importancePerBlock`. |
| `leanSixteenthResolution` | On | The lean pass traces one pixel per 4x4 block rather than per 2x2 block. A narrow reveal can then take a few frames to raise its rate. |
| `importanceBlurRadius` | 8 | Blurs the importance over this many pixels, so the rates change gradually. 0 disables it. |
| `importanceExcludeSkyPixels` | On | The sky takes no samples, and its share goes to the other pixels. Frames with much sky then cost more. It applies only while the sky is rendered densely. |
| `importanceSettleFade` | On | Lowers the importance of regions that stay quiet. |
| `importanceDiscountNoiseless` | On | Measures the noise on the surface itself, without emission, layers, dense sky or fog. |

Several other options are off by default. They change details of the terms
above, and RtxOptions.md describes them.

### Debug views

| Debug view | Shows |
| --- | --- |
| Sparse Rendering Importance | The importance that sets the rates. |
| Sparse Rendering Importance Sources | The term that adds the most importance at each pixel, by color. The brightness follows the total, and is full at 0.25. |
| Sparse Rendering Signal Terms | The noise (red), age (green) and residual (blue) terms. |
| Sparse Rendering Shadow Edge | The shadow edge term. |
| Sparse Rendering Disocclusion | The reveals that the lean pass found. |
| Sparse Rendering Temporal Variance | The measured noise. |
| Sparse Rendering Variance Update | The rule that decided each pixel's noise update this frame. |
| Sparse Rendering History Status | Whether each pixel's history matched or restarted. |
| Sparse Rendering Settle Factor | How far the settle fade has lowered each pixel. |
| Sparse Rendering Rate Contrast | Each pixel's rate against its neighbors'. Mid grey is an even rate. |
| Sparse Rendering Thin Geometry Terms | The aliasing term, the held signal and the hold frames. |
| Sparse Rendering Unstable Thin Features | The pixels that take the unstable thin feature boost. |

The Importance Sources colors are:

- Red: noise
- Blue: temporal residual
- Green: age boost
- Cyan: reveal estimate
- Yellow: shadow edges
- Magenta: aliasing
- Orange: thin geometry hold
- Purple: PSR refractors
- White: disocclusions
- Pink: unstable thin feature boost

`showSampleRateDebugInfo` shows the minimum, average and maximum rates in the
sparse rendering panel. While `rtx.debugView.replaceCompositeOutput` is on, the
noise is not measured, and Importance mode runs without its measured terms.

## Implementation

### How it works

The importance runs as a loop across frames:

1. At the end of a frame, the temporal variance map (TVM) pass reads RR's
   output. It measures where the output is unstable and writes a signal
   importance per pixel.
2. At the start of the next frame, the lean GBuffer pass traces one pixel per
   block to find this frame's motion and reveals.
3. The importance pass reprojects last frame's signal with that motion. It gives
   revealed surfaces the disocclusion weight.
4. The blur and the rescale turn the importance into sampling rates that meet
   the budget.

The rates must be known before the full GBuffer runs, because it stores only
the active pixels. The measured terms therefore come from last frame. The lean
pass supplies what has to come from this frame.

The noise terms follow Falcor's adaptive sampler. They are the temporal standard
deviation of the post-RR lightness, a specular scale and a temporal residual.
The other terms cover what RR needs beyond them, such as reveals, shadow edges
and thin geometry.

### Passes

In frame order:

| Pass | Role |
| --- | --- |
| Lean GBuffer | Runs before the rates are set. It traces one pixel per 4x4 block, or per 2x2 block, and writes the depth, motion and reveals of RR's guide surface. The traced pixel rotates every frame. |
| Importance | Works per 2x2 block by default. It finds the sky, reprojects last frame's signal and shadow edge terms, and adds the reveal and boost terms. It sums the importance for the rescale. |
| Importance blur | Blurs the importance in a horizontal and a vertical pass. See [Importance blur](#importance-blur). |
| Clamping sums | Sums what the clamp at the maximum rate needs. It also combines the importance with the shadow edge term for the sampling rate pass. |
| Sampling rate | Rescales the importance to a rate per pixel, and picks the active pixels. |
| Full GBuffer | Also writes the reveals at every pixel, the guide depth that next frame's tests compare against, and the transmittance of the layers in front of the surface. |
| Unstable thin features | Flags thin geometry whose hits switch surfaces between frames. The next frame's importance pass reads the flags. |
| Direct lighting | Its direct illuminance feeds the shadow edge term and the reveal estimate. It also writes the direct light that the surface reflects, for the shadow edge term. |
| Composite | Also writes the luminance that it renders at every pixel, whether active or not. |
| Temporal variance map | Runs after RR. It measures RR's output at each render pixel, and writes the signal and shadow edge terms for the next frame. |

### Importance terms

The terms fall into these groups.

**Noise.** The TVM measures the temporal standard deviation of RR's output in
CIE L*, which follows perceived lightness. This is the main term. Glossy and
mirror surfaces scale it up, and so do pixels on thin geometry. The temporal
residual adds the difference between the albedo's spatial gradient and the
post-RR image's. It is high where RR has smoothed detail away.

**History.** RR has no history on a surface that was just revealed. Such a
surface needs more samples even when it looks stable.

- A revealed block takes the disocclusion weight in place of its reprojected
  signal. A block next to a reveal takes at least that weight.
- After the TVM's history restarts, an age boost fades out over its first
  frames.
- Where the direct light is tracked, the reveal estimate replaces the age boost.
  It reads the spread of this frame's direct light at the active pixels of the
  same surface nearby. A stable surface gives its samples back after a frame or
  two. Over the surface's first active samples, the noise term fades in as the
  estimate fades out.

**Shadow edges.** RR smooths thin shadows and sharp shadow edges away. A
smoothed shadow looks stable, so the noise term misses it. The TVM therefore
accumulates the direct illuminance before RR, over the active frames. It finds
steps between a pixel and its neighbors on the same surface. While the
accumulation holds few samples, only strong steps count. The term is scaled by
how much the step changes the surface's visible lightness. RR keeps a step that
follows a crease sharp, such as a floor and wall seam or a groove in a normal
map, so neighbors count by how compatible their surface is with the pixel's.
Their say halves at `importanceShadowEdgeCreaseHalfAngle`, 12 degrees by
default, between the shading normals and in the bend of the surface between
them, and falls off exponentially beyond it. The settle fade does
not apply to it, so a visible edge keeps its samples for as long as it stays in
view. The TVM stores the term per block, with its depth, and the importance
pass reprojects it separately from the signal.

**Thin geometry.** The jitter moves the hits of geometry thinner than a pixel,
such as fences and wires, between the geometry and what lies behind it. RR's
output flickers there. Geometry 2 or 3 pixels across has pixels that hit it on
every frame, so RR resolves it. It gains samples only through the thin geometry
scale of its noise term.

- The aliasing term applies to geometry about a pixel across. It rises with the
  share of the hits around the feature that switched surfaces since last frame.
- The thin geometry hold lets such a feature's importance decay from last
  frame's, rather than drop on the frames that the jitter misses it.
- Such a feature's pixels measure their own noise. Other pixels next to a depth
  step take it from the surfaces around them, because the change there is
  coverage rather than noise.
- The unstable thin feature pass flags pixels on geometry about a pixel wide
  whose hits switch surfaces. The importance pass raises their blocks toward the
  boost weight.

**PSR refractors.** Glass and water that both reflect and refract through PSR
take a constant extra term, even where their measured noise is low.

**Modifiers.**

- The settle fade lowers the noise and residual terms of a region that stays
  quiet, down to a quarter over 240 frames. RR's history there keeps improving,
  so it needs fewer samples. A change much larger than the measured noise
  restarts the fade, and a smaller rise steps it back.
- The visible share scales the terms by how much the surface shows through
  layers and noiseless content, such as a ray portal's glow. It has a floor,
  because RR renders a surface under a layer differently from its surroundings
  when the surface gets far fewer samples.
- Sky blocks take no samples while the sky is rendered densely.
- A pixel whose samples cannot change the image takes no noise term. Examples
  are emitters with no albedo and a densely rendered sky.

The TVM combines its terms like this:

```text
noise term  = standard deviation * weight * specular scale * thin geometry scale
signal      = (noise term + residual term) * settle fade + age boost or reveal estimate
signal      = signal * visible share + PSR refractor term + aliasing term * visible share
signal      = max(signal, held signal)              only near geometry about a pixel across
shadow edge = shadow edge term * visible share      stored apart, once per block
```

The visible share is 1 while `importanceDiscountNoiseless` is off.

The importance pass then sets each block's importance:

1. At a reveal, the importance is the disocclusion weight.
2. Otherwise, it is the reprojected signal plus the reprojected shadow edge term.
3. Next to a reveal, it is at least the disocclusion weight.
4. On unstable thin features, it is raised toward the boost weight, in
   proportion to the share of the block's pixels that are flagged.

### Temporal variance map

The importance changes the rates, and RR's output reacts to the rates. If the
TVM counted that reaction as noise, the importance would sustain itself, and
lines of raised rates would stay in place or spread. Most of the TVM's rules
keep RR's reactions out of the measurement:

- It measures the surface's own signal. It removes what composite renders at
  every pixel, such as emission, dense sky and fog. It divides out the
  transmittance of the layers in front, such as particles and ray portal rings.
- Only active frames update the noise. RR's output differs between the frames
  that sampled a pixel and the frames that reconstructed it.
- It compares each active frame with a snapshot that it refreshes about every
  8 frames, rather than with a moving average. A trend, such as RR converging,
  then adds to the noise only briefly. The update weight is divided by the
  pixel's rate, so the measurement takes about as long at any rate.
- After a rate change of more than 2x nearby, a pixel stops counting for 8
  frames while RR settles.
- A pixel drops its snapshot when its content moves while it is inactive. A
  moving active pixel counts only the change beyond the range of the snapshots
  around it. After the camera stops, every pixel counts as moving for 60 frames,
  while RR re-sharpens the image.
- Next to a depth edge, or a sharp step in noiseless content, a pixel takes its
  neighbors' noise rather than its own. Its change there is coverage, not
  noise.
- While RR converges on a revealed surface, the noise is not measured. The age
  boost covers that time.
- Near noiseless content, the noise is capped at that of the uncovered surface
  around it.

The history follows the motion vectors. It is read at the previous position,
from the taps at the expected depth, so surfaces do not blend across
silhouettes. It restarts where the full GBuffer finds a reveal, which is where
RR's history restarts too.

### Disocclusions

The lean pass and the full GBuffer run the same test. The lean pass runs it
coarsely, for this frame's importance pass. The full GBuffer runs it at every
pixel, to restart the TVM's history.

The test projects the surface into last frame's view. It finds a reveal when
last frame's depth lay in front of the surface at all 3x3 samples around the
surface's previous position. The tolerance grows with the surface's depth slope,
so surfaces seen at grazing angles do not trigger it. Reveals narrower than
about 2 pixels are left out, because RR fills them from their neighbors.
Content from outside last frame's view counts as revealed.

The depth it compares with is the farthest that each pixel saw over recent
frames, while the camera and the surface held still. A background seen through
small gaps, such as through two fences, shows on some jitter offsets only.
Without this memory, each frame that reaches it would read as a reveal.

### Reprojection and sky

The importance pass works per 2x2 block by default. Each block takes the motion
of the closest of the lean samples around it, so a silhouette moves with the
foreground. The pass blends last frame's signal from around the previous
position, and keeps only the samples at the expected depth.

The lean pass traces one pixel per block, so thin geometry can slip between its
samples. This has three consequences:

- A block counts as sky only when the lean samples around it all miss, and last
  frame's full guide also missed around it. Content entering the screen has no
  guide to confirm it, so it counts as revealed instead.
- A reveal at a neighboring lean sample raises the block too, which widens thin
  revealed strips.
- The traced pixel rotates every frame, so each pixel of a block is traced
  within 16 frames, or 4 frames for 2x2 blocks.

Without valid history, such as on the first frame, the importance is 0, and
every pixel takes the target rate.

### Importance blur

RR's output flickers where the sampling density changes sharply. That flicker
raises the importance that caused it, which can hold a band of raised rates in
place. The blur keeps density changes gradual.

- It is a separable Gaussian, with a standard deviation of half the radius. The
  horizontal pass sums each block's row, and the vertical pass sums those over
  the block's column.
- It blurs the importance and the shadow edge term together. While it is off, a
  separate blur blurs only the shadow edge term.
- It leaves out sky and unsampled blocks, which keep their markers. While
  `importanceDepthAwareSmoothing` is on, it also leaves out taps at another depth.
- It normalizes by the weight of the taps that both passes kept. Normalizing
  each pass on its own would streak thin geometry, such as fences, into L
  shapes.
- A revealed block keeps at least the disocclusion weight. Keeping its whole
  importance would leave thin geometry next to a reveal unblurred, which shows
  as bright dots along it during motion.
- It adds its change of the total importance to the sum that the rescale divides
  by, so the budget holds. See [Rescale](#rescale).

The thin geometry hold reads the importance before the blur, so the blur does
not spread what the hold keeps.

### Rescale

The importance pass sums the importance over the screen, and each block counts
once per pixel. It counts the sky pixels separately.

- The budget is the target rate times the number of pixels. Sky pixels take
  rate 0, and their share goes to the other pixels.
- The standard rescale sets each rate to the importance times a factor, plus the
  minimum rate. The factor makes the average rate meet the budget.
- Pixels that would exceed the maximum rate are clamped to it. Their leftover
  budget is spread evenly over the other pixels, by adding a constant to their
  importance.
- A pixel is active when a blue noise value falls below its rate.

The active pixels are stored compactly, with only a small margin over the
budget. Any pass that changes the importance after the sum must add its change
to the sum. Otherwise the active pixels can exceed the storage, and the tiles
that claim their storage last turn black, often at the screen's edge. The blur
adds its change.

### Per-block importance and half resolution

While `importancePerBlock` is on, the importance images hold one texel per 2x2
block, and the block's four pixels share its rate. The TVM then evaluates
several terms once per block: the shadow edge, the reveal estimate, the rate
change test and the noiseless neighborhood.

While `temporalVarianceMap.halfResolution` is also on, the TVM measures once per
block, at the block's first pixel that hits geometry. Its own histories hold one
texel per block, together with that pixel's depth. Next frame's history reads
test that depth rather than the block's first pixel's, which can be sky behind a
thin wire. It writes the outputs that other passes read to all four
pixels, so those passes do not depend on this option. Each pixel still keeps its
own depth memory for the disocclusion test. At a silhouette, the other three
pixels follow the history of the evaluated pixel's surface.

A change of `importancePerBlock` reallocates the importance images, and the
shadow edge history restarts. While half resolution is on, the TVM's history
restarts too.

### Pitfalls

- Keep the budget exact. See [Rescale](#rescale).
- Do not let the TVM count RR's reactions to the rates as noise. A new way in
  which the rates change RR's output needs a rule like the ones in
  [Temporal variance map](#temporal-variance-map). Otherwise the importance
  sustains itself.
- The lean pass and the full GBuffer must find the same guide surface. Where
  they differ, the importance pass sees a reveal every frame. Decals, which the
  lean pass skips, are one such case.
- The signal and shadow edge terms lag a frame. Only the motion and the reveals
  come from the current frame.
- The TVM does not update while `rtx.debugView.replaceCompositeOutput` is on.
  The debug view would then reach RR, and measuring it would steer the
  importance.
