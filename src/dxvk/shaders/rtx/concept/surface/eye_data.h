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

// The planar projection of an eye surface's textures, in the eyes buffer at Surface::eyeDataIndex.
// See RtEyeParams (rtx_materials.h) for how it is decoded from the game's draw call.
struct EyeData
{
  // Only the origin's position within the plane of basisU and basisV is meaningful.
  vec3 origin;
  // 0 for an ordinary eye, 1 for a corrected view-model eye and 2 for its portal-space clone.
  // A nonzero index selects cb.eyeArgs.corrections[correctionIndex - 1].
  uint correctionIndex;
  vec3 basisU;
  // Whether the previous members hold the eye's projection in the previous frame, in previous-frame world space.
  uint hasPreviousProjection;
  vec3 basisV;
  vec3 previousOrigin;
  vec3 previousBasisU;
  vec3 previousBasisV;
};

#ifdef __cplusplus
static_assert(sizeof(EyeData) == 80, "EyeData must match its scalar GPU layout");
#endif
