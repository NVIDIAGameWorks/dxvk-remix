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

// Bindings

// Inputs

#define DEBUG_VIEW_BINDING_CONSTANTS_INPUT                                                 1

#define DEBUG_VIEW_BINDING_DENOISED_PRIMARY_DIRECT_DIFFUSE_RADIANCE_HIT_T_INPUT            3
#define DEBUG_VIEW_BINDING_DENOISED_PRIMARY_DIRECT_SPECULAR_RADIANCE_HIT_T_INPUT           4
#define DEBUG_VIEW_BINDING_DENOISED_SECONDARY_COMBINED_DIFFUSE_RADIANCE_HIT_T_INPUT        5
#define DEBUG_VIEW_BINDING_DENOISED_SECONDARY_COMBINED_SPECULAR_RADIANCE_HIT_T_INPUT       6
#define DEBUG_VIEW_BINDING_SHARED_FLAGS_INPUT                                              7
#define DEBUG_VIEW_BINDING_PRIMARY_LINEAR_VIEW_Z_INPUT                                     8
#define DEBUG_VIEW_BINDING_PRIMARY_VIRTUAL_WORLD_SHADING_NORMAL_PERCEPTUAL_ROUGHNESS_INPUT 9

#define DEBUG_VIEW_BINDING_PRIMARY_SCREEN_SPACE_MOTION_VECTOR_INPUT                        11
#define DEBUG_VIEW_BINDING_RTXDI_CONFIDENCE_INPUT                                          12
#define DEBUG_VIEW_BINDING_RENDER_OUTPUT_INPUT                                             13

#define DEBUG_VIEW_BINDING_INSTRUMENTATION_INPUT                                           15
#define DEBUG_VIEW_BINDING_TERRAIN_INPUT                                                   17

#define DEBUG_VIEW_BINDING_VOLUME_RESERVOIRS_INPUT                                         19
#define DEBUG_VIEW_BINDING_VOLUME_AGE_INPUT                                                20
#define DEBUG_VIEW_BINDING_VOLUME_RADIANCE_Y_INPUT                                         21
#define DEBUG_VIEW_BINDING_VOLUME_RADIANCE_COCG_INPUT                                      22
#define DEBUG_VIEW_BINDING_VALUE_NOISE_SAMPLER                                             23
#define DEBUG_VIEW_BINDING_BLUE_NOISE_TEXTURE                                              24

#define DEBUG_VIEW_BINDING_DEBUG_VIEW_INPUT                                                28

#define DEBUG_VIEW_BINDING_NRD_VALIDATION_LAYER_INPUT                                      30
#define DEBUG_VIEW_BINDING_COMPOSITE_INPUT                                                 31

#define DEBUG_VIEW_BINDING_ALTERNATE_DISOCCLUSION_THRESHOLD_INPUT                          32

#define DEBUG_VIEW_BINDING_PREV_WORLD_POSITION_INPUT                                       33
#define DEBUG_VIEW_BINDING_SHARED_TERMINATOR_FIX_INPUT                                     34

// These bindings map a pixel to the compacted coordinate that sparse rendering wrote its GBuffer outputs at.
#define DEBUG_VIEW_BINDING_SPARSE_COMPACTED_PIXEL_INDICES_INPUT                            35
#define DEBUG_VIEW_BINDING_SPARSE_TILE_ACTIVE_COUNTS_INPUT                                 36

// These bindings hold the sparse rendering temporal variance map (variance, average), the per-pixel importance,
// the signal importance, the quarter and full resolution disocclusion masks, and the shadow edge maps.
#define DEBUG_VIEW_BINDING_SPARSE_TEMPORAL_VARIANCE_AND_AVERAGE_INPUT                       37
#define DEBUG_VIEW_BINDING_SPARSE_IMPORTANCE_INPUT                                          38
#define DEBUG_VIEW_BINDING_SPARSE_SIGNAL_IMPORTANCE_INPUT                                   39
#define DEBUG_VIEW_BINDING_SPARSE_DISOCCLUSION_INPUT                                        40
#define DEBUG_VIEW_BINDING_SPARSE_DISOCCLUSION_DENSE_INPUT                                  41
#define DEBUG_VIEW_BINDING_SPARSE_SHADOW_EDGE_INPUT                                         42
#define DEBUG_VIEW_BINDING_SPARSE_SHADOW_EDGE_IMPORTANCE_INPUT                              43

// Inputs / Outputs

#define DEBUG_VIEW_BINDING_ACCUMULATED_DEBUG_VIEW_INPUT_OUTPUT                             60 

// Outputs

#define DEBUG_VIEW_BINDING_STATISTICS_BUFFER_OUTPUT                                        90

// Samplers

#define DEBUG_VIEW_BINDING_NEAREST_SAMPLER                                                 300
#define DEBUG_VIEW_BINDING_LINEAR_SAMPLER                                                  301
