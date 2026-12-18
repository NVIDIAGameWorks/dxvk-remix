/*
* Copyright (c) 2022-2026, NVIDIA CORPORATION. All rights reserved.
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
#include "rtx/pass/sparse_rendering/sparse_rendering.h"
#ifdef __cplusplus
#include "rtx/concept/camera/camera.h"
#else
#include "rtx/concept/camera/camera.slangh"
#endif

// Inputs
#define RAY_RECONSTRUCTION_CONSTANTS_INPUT                    0

#define RAY_RECONSTRUCTION_PRIMARY_ATTENUATION_INPUT          4
#define RAY_RECONSTRUCTION_PRIMARY_VIRTUAL_WORLD_SHADING_NORMAL_INPUT 5
#define RAY_RECONSTRUCTION_PRIMARY_FOREGROUND_ATTENUATION_INPUT 6
#define RAY_RECONSTRUCTION_PRIMARY_DISOCCLUSION_MASK_INPUT    7

#define RAY_RECONSTRUCTION_SECONDARY_ALBEDO_INPUT             10
#define RAY_RECONSTRUCTION_SECONDARY_SPECULAR_ALBEDO_INPUT    11
#define RAY_RECONSTRUCTION_SECONDARY_ATTENUATION_INPUT        12
#define RAY_RECONSTRUCTION_SECONDARY_VIRTUAL_WORLD_SHADING_NORMAL_INPUT 13

#define RAY_RECONSTRUCTION_SHARED_FLAGS_INPUT                 20
#define RAY_RECONSTRUCTION_NORMALS_DLSSRR_INPUT               22
#define RAY_RECONSTRUCTION_DEPTHS_INPUT                       23
#define RAY_RECONSTRUCTION_MOTION_VECTOR_INPUT                24
#define RAY_RECONSTRUCTION_INPUT_COLOR_INPUT                  25

// Input/Outputs
#define RAY_RECONSTRUCTION_PRIMARY_ALBEDO_INPUT_OUTPUT          40
#define RAY_RECONSTRUCTION_PRIMARY_SPECULAR_ALBEDO_INPUT_OUTPUT 41

// Outputs
#define RAY_RECONSTRUCTION_DEBUG_VIEW_OUTPUT                    52
#define RAY_RECONSTRUCTION_PRIMARY_DISOCCLUSION_MASK_OUTPUT     53

// Constant buffers
struct RayReconstructionArgs {
  Camera camera;

  SparseRenderingArgs sparseRenderingArgs;

  vec4 debugKnob;

  uint enableDemodulateRoughness;
  float upscalerRoughnessDemodulationMultiplier;
  float upscalerRoughnessDemodulationOffset;
  uint debugView;

  uint combineSpecularAlbedo;
  uint frameIdx;
  float rcpSquaredDisocclusionMaskBlurGaussianWeightSigma;
  uint enableDisocclusionMaskBlur;

  uint disocclusionMaskBlurRadius;
  uint enableReSTIRGI;
  // Write the color before transparency guide buffer for RR
  uint writeColorBeforeTransparencyGuide;
  uint pad1;
};
