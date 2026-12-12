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
#pragma once

#include "rtx/utility/shader_types.h"
#include "rtx/utility/cpu_gpu_compat.h"

#define IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH 16
#define IMPORTANCE_BLUR_THREADGROUP_SIZE_HEIGHT 16
#define IMPORTANCE_BLUR_THREADGROUP_SIZE (IMPORTANCE_BLUR_THREADGROUP_SIZE_WIDTH * IMPORTANCE_BLUR_THREADGROUP_SIZE_HEIGHT)
#define IMPORTANCE_BLUR_MAX_WAVES_PER_THREADGROUP ((IMPORTANCE_BLUR_THREADGROUP_SIZE + 31) / 32)
#define IMPORTANCE_BLUR_MAX_RADIUS 64

// Inputs
#define IMPORTANCE_BLUR_BINDING_IMPORTANCE_INPUT 220
#define IMPORTANCE_BLUR_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT 221
#define IMPORTANCE_BLUR_BINDING_IMPORTANCE_DEPTH_INPUT 222
#define IMPORTANCE_BLUR_BINDING_REVEAL_MASK_INPUT 223
#define IMPORTANCE_BLUR_BINDING_SCRATCH_INPUT 224

// Input-Outputs
#define IMPORTANCE_BLUR_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT_OUTPUT 225
#define IMPORTANCE_BLUR_BINDING_REDUCTION_BUFFER_INPUT_OUTPUT 226

// Outputs
#define IMPORTANCE_BLUR_BINDING_SCRATCH_OUTPUT 227
#define IMPORTANCE_BLUR_BINDING_IMPORTANCE_OUTPUT 228

struct ImportanceBlurArgs {
  uvec2 resolution;
  // Holds the resolution in pixels, from which the pixel count of a block follows. See calculateBlurBlockPixelCount.
  uvec2 pixelResolution;
  // Holds the radius in texels, which covers the radius in pixels.
  uint radius;
  // Scales a tap's squared offset in texels into the exponent of a Gaussian whose standard deviation is half the radius in pixels.
  float exponentScale;
  uint blockShift;
  uint useDepthAwareSmoothing;
  // Holds the disocclusion weight while the reveal mask is bound, and 0 otherwise. See keepRevealImportance.
  float revealImportance;
  // Holds 1 when the Gaussian passes blur the importance, and 0 when they blur only the shadow edge importance.
  uint blursImportance;
  // Holds 1 when the blurred importance includes the shadow edge term. See loadCombinedImportance.
  uint includesShadowEdges;
  uint pad0;
};

#ifdef __cplusplus
static_assert(sizeof(ImportanceBlurArgs) == 48);
#endif

#include "rtx/utility/cpu_gpu_compat_undef.h"
