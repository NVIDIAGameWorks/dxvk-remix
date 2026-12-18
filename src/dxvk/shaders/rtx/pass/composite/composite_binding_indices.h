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

#define COMPOSITE_THREAD_GROUP_WIDTH 16
#define COMPOSITE_THREAD_GROUP_HEIGHT 8

// Inputs

#define COMPOSITE_SHARED_FLAGS_INPUT                         0
#define COMPOSITE_SHARED_RADIANCE_RG_INPUT                   1
#define COMPOSITE_SHARED_RADIANCE_B_INPUT                    2

#define COMPOSITE_PRIMARY_ATTENUATION_INPUT                  3
#define COMPOSITE_PRIMARY_SPECULAR_ALBEDO_INPUT              4
#define COMPOSITE_PRIMARY_LINEAR_VIEW_Z_INPUT                5
#define COMPOSITE_PRIMARY_VIRTUAL_WORLD_SHADING_NORMAL_INPUT 6

#define COMPOSITE_SECONDARY_ATTENUATION_INPUT                7
#define COMPOSITE_SECONDARY_ALBEDO_INPUT                     8
#define COMPOSITE_SECONDARY_SPECULAR_ALBEDO_INPUT            9

#define COMPOSITE_PRIMARY_DIRECT_DIFFUSE_RADIANCE_HIT_DISTANCE_INPUT            10
#define COMPOSITE_PRIMARY_DIRECT_SPECULAR_RADIANCE_HIT_DISTANCE_INPUT           11
#define COMPOSITE_PRIMARY_INDIRECT_DIFFUSE_RADIANCE_HIT_DISTANCE_INPUT          12
#define COMPOSITE_PRIMARY_INDIRECT_SPECULAR_RADIANCE_HIT_DISTANCE_INPUT         13
#define COMPOSITE_SECONDARY_COMBINED_DIFFUSE_RADIANCE_HIT_DISTANCE_INPUT        14
#define COMPOSITE_SECONDARY_COMBINED_SPECULAR_RADIANCE_HIT_DISTANCE_INPUT       15

#define COMPOSITE_CONSTANTS_INPUT                                   16

#define COMPOSITE_BSDF_FACTOR_INPUT                                 17
#define COMPOSITE_BSDF_FACTOR2_INPUT                                18

#define COMPOSITE_VOLUME_FILTERED_RADIANCE_AGE_INPUT                20
#define COMPOSITE_VOLUME_FILTERED_RADIANCE_Y_INPUT                  21
#define COMPOSITE_VOLUME_FILTERED_RADIANCE_CO_CG_INPUT              22
#define COMPOSITE_ALPHA_GBUFFER_INPUT                               23

#define COMPOSITE_BLUE_NOISE_TEXTURE                                24
#define COMPOSITE_VALUE_NOISE_SAMPLER                               25
#define COMPOSITE_SKY_LIGHT_TEXTURE                                 26
#define COMPOSITE_ACTIVE_PIXEL_MASK_INPUT                           27
#define COMPOSITE_ACTIVE_LOCAL_PIXEL_COORDS_INPUT                   28

// These bindings map a pixel to its compacted slot under sparse rendering, for reads at pixels other than the thread's own.
#define COMPOSITE_COMPACTED_PIXEL_INDICES_INPUT                     29
#define COMPOSITE_TILE_ACTIVE_COUNTS_INPUT                          30

#define COMPOSITE_PIXEL_SAMPLING_RATE_INPUT                         31
#define COMPOSITE_PRIMARY_SURFACE_FLAGS_INPUT                       32
#define COMPOSITE_SKY_PROBE_TEXTURE                                 33
#define COMPOSITE_PRIMARY_SKY_ATTENUATION_INPUT                     34
#define COMPOSITE_PRIMARY_FOREGROUND_RADIANCE_INPUT                 35
#define COMPOSITE_PRIMARY_FOREGROUND_ATTENUATION_INPUT              36
#define COMPOSITE_SURFACE_MATERIAL_DATA_INPUT                       37

// Inputs/Outputs

#define COMPOSITE_PRIMARY_ALBEDO_INPUT_OUTPUT                       40
#define COMPOSITE_ACCUMULATED_FINAL_OUTPUT_INPUT_OUTPUT             41

// Outputs

#define COMPOSITE_FINAL_OUTPUT                                      51
#define COMPOSITE_LAST_FINAL_OUTPUT                                 52
#define COMPOSITE_ALPHA_BLEND_RADIANCE_OUTPUT                       53

#define COMPOSITE_DEBUG_VIEW_OUTPUT                                 54
#define COMPOSITE_RAY_RECONSTRUCTION_HIT_DISTANCE_OUTPUT            55
#define COMPOSITE_PRIMARY_COVERAGE_OUTPUT                           56
#define COMPOSITE_DLSS_NR_CONTROL_MASK_OUTPUT                       59
#define COMPOSITE_NOISELESS_LUMINANCE_OUTPUT                        60
#define COMPOSITE_COLOR_BEFORE_TRANSPARENCY_OUTPUT                  61
