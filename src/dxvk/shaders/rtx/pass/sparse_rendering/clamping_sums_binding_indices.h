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

#include "rtx/pass/common_binding_indices.h"

#define CLAMPING_SUMS_THREADGROUP_SIZE_WIDTH   16
#define CLAMPING_SUMS_THREADGROUP_SIZE_HEIGHT  16
#define CLAMPING_SUMS_THREADGROUP_SIZE \
  (CLAMPING_SUMS_THREADGROUP_SIZE_WIDTH * CLAMPING_SUMS_THREADGROUP_SIZE_HEIGHT)
#define CLAMPING_SUMS_MAX_WAVES_PER_THREADGROUP \
  ((CLAMPING_SUMS_THREADGROUP_SIZE + 31) / 32)

// Inputs

#define CLAMPING_SUMS_BINDING_IMPORTANCE_INPUT                           220
#define CLAMPING_SUMS_BINDING_SHADOW_EDGE_IMPORTANCE_INPUT               221

// Input-Outputs

#define CLAMPING_SUMS_BINDING_BUFFER_INPUT_OUTPUT                        222

// Outputs

#define CLAMPING_SUMS_BINDING_COMBINED_IMPORTANCE_OUTPUT                 223

#define CLAMPING_SUMS_MIN_BINDING CLAMPING_SUMS_BINDING_IMPORTANCE_INPUT

#if CLAMPING_SUMS_MIN_BINDING <= COMMON_MAX_BINDING
#error "Increase the base index of Clamping Sums bindings to avoid overlap with common bindings!"
#endif
