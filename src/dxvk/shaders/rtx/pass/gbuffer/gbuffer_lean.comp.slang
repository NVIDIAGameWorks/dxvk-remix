/*
* Copyright (c) 2026, NVIDIA CORPORATION. All rights reserved.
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

//!variant-matrix gbuffer_lean
//!> axis lean -
//!> axis lean noportal SURFACE_MATERIAL_RESOLVE_TYPE_ACTIVE_MASK=SURFACE_MATERIAL_RESOLVE_TYPE_OPAQUE_TRANSLUCENT
//!> order lean
//!end-variants

// This is the lean GBuffer pass of sparse rendering.
// It runs the same resolver as gbuffer_rayquery at quarter resolution ahead of compaction,
// and it writes only the depth, motion, disocclusion and flags that the importance heuristic reads.
// It writes them for RR's guide surface: the first hit, unless a transmission replaces it, as in the full pass.
//
// This pass has its own entry point and is not a value on gbuffer_rayquery's feature axis,
// because none of that matrix's other axes apply.
// It resolves the transmission PSR continuation itself, so there is no PSR pass.
// It skips the reflection continuation, because a reflection never replaces RR's guide surface.
// It produces depth and motion rather than radiance, so there is no NRC path.
// It skips the unordered resolve entirely, which is the only thing WBOIT changes.

// The noportal variant compiles out portal crossing, whose code costs registers even where it never fires.
// It runs whenever the scene has no ray portals.
#define GBUFFER_FEATURE_LEAN 1
#define GBUFFER_FEATURE_DLSSRR 1
#define GBUFFER_FEATURE_OBJECT_PICKING 0
#define GBUFFER_FEATURE_RAYTRACED_RENDER_TARGET 0
#define GBUFFER_FEATURE_STOCHASTIC_ALPHA 0
#define GBUFFER_FEATURE_PSR_REPLACEMENT 1
#define GBUFFER_FEATURE_INLINE_PSR_SAMPLING 1

#define RAY_TRACING_PRIMARY_RAY

// These defines must match gbuffer_rayquery. They change how the opaque material unpacks,
// so without them this pass resolves a different surface than the full pass.
#define RESOLVE_OPACITY_LIGHTING_APPROXIMATION 1
#define OPAQUE_MATERIAL_USE_THIN_FILM 1
#define OPAQUE_MATERIAL_USE_POM 1
#define WATER_SIM_SAMPLE 1

// This pass writes only geometry, and a fully opaque hit ends the resolve whatever its material holds.
#define RESOLVE_FULLY_OPAQUE_GEOMETRY_ONLY 1

#include "rtx/concept/surface_material/surface_material_hitgroup.h"

#include "rtx/pass/common_binding_indices.h"
#include "rtx/pass/common_bindings.slangh"
#include "rtx/pass/gbuffer/gbuffer_binding_indices.h"
#include "rtx/pass/gbuffer/gbuffer_bindings.slangh"
#include "rtx/algorithm/geometry_resolver_state.slangh"

#include "rtx/concept/camera/camera.slangh"
#include "rtx/algorithm/geometry_resolver.slangh"

[shader("compute")]
[numthreads(16, 8, 1)]
void main(uint2 dispatchThreadId : SV_DispatchThreadID)
{
  // This pass covers every pixel, so it does not launch from the active-pixel list.
  // Each thread samples one pixel of its block. See leanTracePixelCoordinate.
  const uint blockShift = cb.sparseRenderingArgs.leanBlockShift;
  const uint2 launchExtent = (uvec2(cb.camera.resolution) + (1u << blockShift) - 1u) >> blockShift;

  if (any(dispatchThreadId >= launchExtent))
  {
    return;
  }

  const uint2 pixelCoordinate = leanTracePixelCoordinate(dispatchThreadId);
  g_leanPixelCoordinate = u16vec2(pixelCoordinate);

  // The continuation runs in the thread that resolved the primary ray, so its payload stays in registers.
  geometryResolver(ivec2(pixelCoordinate));
  geometryPSRResolverPass(ivec2(pixelCoordinate), /* isTransmissionPSR = */ true);
}
