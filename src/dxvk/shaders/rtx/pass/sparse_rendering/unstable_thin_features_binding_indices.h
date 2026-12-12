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

#define UNSTABLE_THIN_FEATURES_THREADGROUP_SIZE_WIDTH  16
#define UNSTABLE_THIN_FEATURES_THREADGROUP_SIZE_HEIGHT 16

// Inputs

#define UNSTABLE_THIN_FEATURES_BINDING_GUIDE_LINEAR_VIEW_Z_INPUT          270
#define UNSTABLE_THIN_FEATURES_BINDING_PREVIOUS_GUIDE_LINEAR_VIEW_Z_INPUT 271
#define UNSTABLE_THIN_FEATURES_BINDING_SCREEN_SPACE_MOTION_INPUT          272
#define UNSTABLE_THIN_FEATURES_BINDING_PREVIOUS_HOLD_INPUT                273
#define UNSTABLE_THIN_FEATURES_BINDING_SHARED_FLAGS_INPUT                 274

// Outputs

#define UNSTABLE_THIN_FEATURES_BINDING_HOLD_OUTPUT                        275

#define UNSTABLE_THIN_FEATURES_MIN_BINDING UNSTABLE_THIN_FEATURES_BINDING_GUIDE_LINEAR_VIEW_Z_INPUT

#if UNSTABLE_THIN_FEATURES_MIN_BINDING <= COMMON_MAX_BINDING
#error "Increase the base index of Unstable Thin Features bindings to avoid overlap with common bindings!"
#endif
