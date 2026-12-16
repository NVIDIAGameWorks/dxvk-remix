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
#include "rtx_debug_view.h"
#include "dxvk_device.h"
#include "dxvk_context.h"
#include "dxvk_objects.h"
#include "rtx/utility/shader_types.h"
#include "rtx/external/turbo_colormap.h"
#include "rtx/utility/debug_view_indices.h"
#include "rtx/pass/debug_view/debug_view_binding_indices.h"
#include "rtx/pass/debug_view/debug_view_postprocess_binding_indices.h"
#include "rtx/pass/debug_view/debug_view_waveform_render_binding_indices.h"
#include "rtx/pass/debug_view/debug_view_render_to_output_binding_indices.h"
#include "rtx/pass/debug_view/debug_view_args.h"
#include "rtx_render/rtx_shader_manager.h"
#include "rtx_imgui.h"
#include "dxvk_scoped_annotation.h"
#include "rtx_context.h"
#include "rtx_terrain_baker.h"
#include "rtx_neural_radiance_cache.h"
#include "rtx_nrd_context.h"

#include <rtx_shaders/debug_view.h>
#include <rtx_shaders/debug_view_using_optional_extensions.h>
#include <rtx_shaders/debug_view_postprocess.h>
#include <rtx_shaders/debug_view_waveform_render.h>
#include <rtx_shaders/debug_view_render_to_output.h>

#include "rtx_options.h"

namespace dxvk {
  static const bool s_disableAnimation = (env::getEnvVar("DXVK_DEBUG_VIEW_DISABLE_ANIMATION") == "1");

  static const auto colormap0 = turboColormap(0.0f);
  static const auto colormap25= turboColormap(0.25f);
  static const auto colormap50 = turboColormap(0.5f);
  static const auto colormap75 = turboColormap(0.75f);
  static const auto colormap100 = turboColormap(1.0f);

  struct DebugViewEntry {
    uint32_t key = UINT32_MAX;
    const char* name = nullptr;
    const char* tooltip = nullptr;
  };

  static const std::vector<DebugViewEntry> debugViewEntries = {
        {DEBUG_VIEW_PRIMITIVE_INDEX, "Primitive Index"},
        {DEBUG_VIEW_PRIMITIVE_INDEX_HASH, "Primitive Index Hash"},
        {DEBUG_VIEW_GEOMETRY_HASH, "Geometry Hash"},
        {DEBUG_VIEW_CUSTOM_INDEX, "Custom Index"},
        {DEBUG_VIEW_BARYCENTRICS, "Barycentric Coordinates"},
        {DEBUG_VIEW_IS_FRONT_HIT, "Is Front Hit"},
        {DEBUG_VIEW_IS_STATIC, "Is Static"},
        {DEBUG_VIEW_PRESERVE_PATH, "Preserve path (preserved instances)"},
        {DEBUG_VIEW_IS_OPAQUE, "Is Opaque"},
        {DEBUG_VIEW_IS_THIN_OPAQUE, "Is Thin Opaque"},
        {DEBUG_VIEW_IS_SUBSURFACE_SCATTERING, "Is Subsurface Scattering (SSS)"},
        {DEBUG_VIEW_IS_DIRECTION_ALTERED, "Is Direction Altered"},
        {DEBUG_VIEW_IS_EMISSIVE_BLEND, "Is Emissive Blend"},
        {DEBUG_VIEW_IS_EMISSIVE, "Is Emissive"},
        {DEBUG_VIEW_IS_PARTICLE, "Is Particle"},
        {DEBUG_VIEW_VIEW_DIRECTION, "View Direction"},
        {DEBUG_VIEW_CONE_RADIUS, "Cone Radius"},

        {DEBUG_VIEW_POSITION, "Position"},
        {DEBUG_VIEW_TEXCOORDS, "Texture Coordinates"},
        {DEBUG_VIEW_TEXCOORDS_GRADIENT_X, "Texture Coordinates Gradient X"},
        {DEBUG_VIEW_TEXCOORDS_GRADIENT_Y, "Texture Coordinates Gradient Y"},
        {DEBUG_VIEW_TEXCOORD_BOUNDS_LOCAL_UV, "Texture Coordinate Bounds Local UV",
                                               "Visualizes UVs relative to their texture-coordinate bounds.\n"
                                               "Red is local U, green is local V. Missing or disabled bounds fall back to whole-texture UVs."},
        {DEBUG_VIEW_HAS_TEXCOORD_BOUNDS, "Has Texture Coordinate Bounds",
                                          "Green indicates surfaces with texture-coordinate bounds; red indicates surfaces without bounds."},
        {DEBUG_VIEW_TEXCOORD_BOUNDS_HASH, "Texture Coordinate Bounds Hash",
                                           "Visualizes the active texture-coordinate bounds as a stable hash color."},
        {DEBUG_VIEW_TEXCOORD_GENERATION_MODE, "Texture Coordinates Generation Mode"},
        {DEBUG_VIEW_EYE_REGIONS, "Eye Regions (whites/cornea/iris)",
                                "Colors the regions eye shading distinguishes, blended over the diffuse albedo:\n"
                                "Red: iris (rtx.eye.irisRadius) - the albedo/iris texture blend region\n"
                                "Blue: cornea (rtx.eye.irisRadius + 0.04) - eyeCalcNormalFrame's normal-bump region\n"
                                "Green: whites - outside both of the above\n"
                                "White dot: the computed eye center (where the projected UV is exactly 0.5, 0.5)\n"
                                "Unblended diffuse albedo: not classified as an eye\n"
                                "Parameterize via:\n"
                                "Debug Knob [0]: region color overlay opacity, 0-1 [Default: 0.5]"},
        {DEBUG_VIEW_VIRTUAL_MOTION_VECTOR, "Virtual Motion Vector"},
        {DEBUG_VIEW_SCREEN_SPACE_MOTION_VECTOR, "Screen-Space Motion Vector"},
        {DEBUG_VIEW_TRIANGLE_NORMAL, "Triangle Normal"},
        {DEBUG_VIEW_INTERPOLATED_VERTEX_NORMAL, "Interpolated Vertex Normal"},
        {DEBUG_VIEW_GEOMETRY_NORMAL, "Geometry Normal"},
        {DEBUG_VIEW_GEOMETRY_TANGENT, "Geometry Tangent"},
        {DEBUG_VIEW_GEOMETRY_BITANGENT, "Geometry Bitangent"},
        {DEBUG_VIEW_SHADING_NORMAL, "Shading Normal"},
        {DEBUG_VIEW_VIRTUAL_SHADING_NORMAL, "Virtual Shading Normal"},
        {DEBUG_VIEW_VERTEX_COLOR, "Vertex Color"},
        {DEBUG_VIEW_VERTEX_ALPHA, "Vertex Alpha"},
        {DEBUG_VIEW_PORTAL_SPACE, "Portal Space"},

        {DEBUG_VIEW_MATERIAL_TYPE, "Material Type"},
        {DEBUG_VIEW_ALBEDO, "Diffuse Albedo"},
        {DEBUG_VIEW_RAW_ALBEDO, "Diffuse Raw Albedo"},
        {DEBUG_VIEW_OPAQUE_RAW_ALBEDO_RESOLUTION_CHECKERS, "Opaque Material Raw Albedo + Texture Resolution Checkers",
                                                    "Parameterize via:\n"
                                                    "Debug Knob [0]: num texels per checker box [Default: 64]\n"
                                                    "Debug Knob [1]: checkers overlay strength [Default: 0.5]"},
        {DEBUG_VIEW_OPAQUE_NORMAL_RESOLUTION_CHECKERS, "Opaque Material Normal + Texture Resolution Checkers",
                                                    "Parameterize via:\n"
                                                    "Debug Knob [0]: num texels per checker box [Default: 64]\n"
                                                    "Debug Knob [1]: checkers overlay strength [Default: 0.5]"},
        {DEBUG_VIEW_OPAQUE_ROUGHNESS_RESOLUTION_CHECKERS, "Opaque Material Roughness + Texture Resolution Checkers",
                                                    "Parameterize via:\n"
                                                    "Debug Knob [0]: num texels per checker box [Default: 64]\n"
                                                    "Debug Knob [1]: checkers overlay strength [Default: 0.5]"},
        {DEBUG_VIEW_ROUGHNESS, "Isotropic Roughness"},
        {DEBUG_VIEW_INDIRECT_FIRST_HIT_PERCEPTUAL_ROUGHNESS, "Indirect First Hit Perceptual Roughness"},
        {DEBUG_VIEW_PRIMARY_PERCEPTUAL_ROUGHNESS, "Primary Perceptual Roughness"},
        {DEBUG_VIEW_ANISOTROPY, "Anisotropy"},
        {DEBUG_VIEW_ANISOTROPIC_ROUGHNESS, "Anisotropic Roughness"},
        {DEBUG_VIEW_OPACITY, "Opacity"},
        {DEBUG_VIEW_EMISSIVE_RADIANCE, "Emissive Radiance"},
        {DEBUG_VIEW_EMISSIVE_TRIANGLE_INTENSITY, "Emissive Triangle Intensity"},
        {DEBUG_VIEW_SURFACE_AREA, "Surface Area"},
        {DEBUG_VIEW_THIN_FILM_THICKNESS, "Thin Film Thickness"},
        {DEBUG_VIEW_EMISSIVE_PARTICLE, "Emissive Particle"},

        {DEBUG_VIEW_IS_BAKED_TERRAIN, "Terrain: Is Baked Terrain"},
        {DEBUG_VIEW_TERRAIN_MAP, "Terrain: Cascade Map",
                                "Parameterize via:\n"
                                "Debug Knob [0]: (rounded down) which texture type to show: \n"
                                "0: AlbedoOpacity, 1: Normal, 2: Tangent, 3: Height,\n"
                                "4: Roughness, 5: Metallic, 6: Emissive"},
        {DEBUG_VIEW_TERRAIN_MAP_OPACITY, "Terrain: Cascade Map Opacity",
                                "Parameterize via:\n"
                                "Debug Knob [0]: (rounded down) which texture type to show: \n"
                                "0: AlbedoOpacity, 1: Normal, 2: Tangent, 3: Height,\n"
                                "4: Roughness, 5: Metallic, 6: Emissive"},
        {DEBUG_VIEW_CASCADE_LEVEL, "Terrain: Cascade Level"},

        {DEBUG_VIEW_VIRTUAL_HIT_DISTANCE, "Virtual Hit Distance"},
        {DEBUG_VIEW_PRIMARY_DEPTH, "Primary Depth"},

        {DEBUG_VIEW_SHARED_BIAS_CURRENT_COLOR_MASK, "DLSS Bias Color Mask"},

        {DEBUG_VIEW_IS_OUTSIDE_AABB, "Is Outside Axis Aligned Bounding Box",
                                    "Legend: Black - inside, Combination of Red|Green|Blue - outside x|y|z axis\n"
                                    "The Bounding Box is centered around the camera.\n"
                                    "Parameterize via:\n"
                                    "\tDebug Knob [0].xyz: {width, depth, height} of the Bounding Box"},
    
        {DEBUG_VIEW_WHITE_NOISE, "White Noise"},
        {DEBUG_VIEW_BLUE_NOISE, "Blue Noise"},
        {DEBUG_VIEW_VALUE_NOISE, "Value Noise"},
        {DEBUG_VIEW_FRACTAL_VALUE_NOISE, "Fractal Value Noise"},
        {DEBUG_VIEW_SIMPLEX_NOISE, "Simplex Noise"},
        {DEBUG_VIEW_FRACTAL_SIMPLEX_NOISE, "Fractal Simplex Noise"},

        {DEBUG_VIEW_PIXEL_CHECKERBOARD, "Pixel Checkerboard"},
        {DEBUG_VIEW_VOLUME_RADIANCE_DEPTH_LAYERS, "Volume Radiance Depth Layers",
                                                    "Parameterize via:\n"
                                                    "Debug Knob [0]: Value selects mode: 1) average irradiance, 2) luminance DC component, 3) luminance linear coefficients, 4) chrominance values"},
        {DEBUG_VIEW_SURFACE_VOLUME_RADIANCE, "Surface Volume Radiance"},
        {DEBUG_VIEW_VOLUME_RESERVOIR_DEPTH_LAYERS, "Volume Reservoir Depth Layers"},
        {DEBUG_VIEW_VOLUME_PREINTEGRATION, "Volume Preintegration Result"},

        {DEBUG_VIEW_COMPOSITE_OUTPUT, "Composite Output"},

        {DEBUG_VIEW_LOCAL_TONEMAPPER_LUMINANCE_OUTPUT, "Local Tonemapper Luminance Output"},
        {DEBUG_VIEW_LOCAL_TONEMAPPER_EXPOSURE_OUTPUT, "Local Tonemapper Blend Weight"},
        {DEBUG_VIEW_LOCAL_TONEMAPPER_BLEND_OUTPUT, "Local Tonemapper Assembled Exposure"},
        {DEBUG_VIEW_LOCAL_TONEMAPPER_FINAL_COMBINE_OUTPUT, "Local Tonemapper Final Multiplier"},

        {DEBUG_VIEW_POST_TONEMAP_OUTPUT, "Final Output"},
        {DEBUG_VIEW_PRE_TONEMAP_OUTPUT, "Final Output (Pre Tonemap)"},
        {DEBUG_VIEW_EXPOSURE_HISTOGRAM, "Exposure Histogram"},

        {DEBUG_VIEW_VIEW_MODEL, "View Model: Final Output"},
        {DEBUG_VIEW_RESTIR_GI_INITIAL_SAMPLE, "ReSTIR GI Initial Sample"},
        {DEBUG_VIEW_RESTIR_GI_TEMPORAL_REUSE, "ReSTIR GI Temporal Reprojection"},
        {DEBUG_VIEW_RESTIR_GI_SPATIAL_REUSE, "ReSTIR GI Spatial Reuse"},
        {DEBUG_VIEW_RESTIR_GI_FINAL_SHADING, "ReSTIR GI Final Shading MIS Weight"},
        {DEBUG_VIEW_RESTIR_GI_VIRTUAL_HIT_T, "ReSTIR GI Virtual Hit Distance"},
        {DEBUG_VIEW_RESTIR_GI_VISIBILITY_INVALID_SAMPLES, "ReSTIR GI Visibility Invalid Samples"},

        {DEBUG_VIEW_NEE_CACHE_LIGHT_HISTOGRAM, "NEE Cache Light Histogram"},
        {DEBUG_VIEW_NEE_CACHE_HISTOGRAM, "NEE Cache Triangle Histogram"},
        {DEBUG_VIEW_NEE_CACHE_HASH_MAP, "NEE Cache Hash Map"},
        {DEBUG_VIEW_NEE_CACHE_ACCUMULATE_MAP, "NEE Cache Accumulate Map"},
        {DEBUG_VIEW_NEE_CACHE_SAMPLE_RADIANCE, "NEE Cache Sample Radiance"},
        {DEBUG_VIEW_NEE_CACHE_TASK, "NEE Cache Task"},
        {DEBUG_VIEW_NEE_CACHE_TRIANGLE_CANDIDATE, "NEE Cache Triangle Candidate"},

        {DEBUG_VIEW_RTXDI_GRADIENTS, "RTXDI Gradients"},
        {DEBUG_VIEW_RTXDI_CONFIDENCE, "RTXDI Confidence"},

        {DEBUG_VIEW_STOCHASTIC_ALPHA_BLEND_COLOR, "Stochastic Alpha Blend Color"},
        {DEBUG_VIEW_STOCHASTIC_ALPHA_BLEND_NORMAL, "Stochastic Alpha Blend Normal"},
        {DEBUG_VIEW_STOCHASTIC_ALPHA_BLEND_GEOMETRY_HASH, "Stochastic Alpha Blend Geometry Hash"},
        {DEBUG_VIEW_STOCHASTIC_ALPHA_BLEND_BACKGROUND_TRANSPARENCY, "Stochastic Alpha Blend Background Transparency"},

        {DEBUG_VIEW_RAY_RECONSTRUCTION_DIFFUSE_ALBEDO, "DLSS-RR Diffuse Albedo"},
        {DEBUG_VIEW_RAY_RECONSTRUCTION_SPECULAR_ALBEDO, "DLSS-RR Specular Albedo"},
        {DEBUG_VIEW_RAY_RECONSTRUCTION_HIT_DISTANCE, "DLSS-RR Hit Distance"},
        {DEBUG_VIEW_RAY_RECONSTRUCTION_PRIMARY_DEPTH, "DLSS-RR Depth"},
        {DEBUG_VIEW_RAY_RECONSTRUCTION_PRIMARY_WORLD_SHADING_NORMAL, "DLSS-RR Normal"},
        {DEBUG_VIEW_RAY_RECONSTRUCTION_PRIMARY_SCREEN_SPACE_MOTION_VECTOR, "DLSS-RR Motion Vector"},
        {DEBUG_VIEW_RAY_RECONSTRUCTION_PRIMARY_DISOCCLUSION_MASK, "DLSS-RR Disocclusion Mask"},
        {DEBUG_VIEW_RAY_RECONSTRUCTION_INPUT_COLOR, "DLSS-RR Input Color"},
        {DEBUG_VIEW_PSR_TRANSMISSION_GUIDE_PERCEPTUAL_ROUGHNESS, "PSR: Transmission Guide Perceptual Roughness"},

        {DEBUG_VIEW_GBUFFER_LEAN_DEPTH, "Sparse: Lean GBuffer Depth"},
        {DEBUG_VIEW_GBUFFER_LEAN_SCREEN_SPACE_MOTION_VECTOR, "Sparse: Lean GBuffer Motion Vector"},
        {DEBUG_VIEW_GBUFFER_LEAN_LINEAR_VIEW_Z, "Sparse: Lean GBuffer Linear View Z"},
        {DEBUG_VIEW_GBUFFER_LEAN_SHARED_FLAGS, "Sparse: Lean GBuffer Shared Flags (R=Primary, G=PSRR, B=PSTR)"},

        {DEBUG_VIEW_GEOMETRY_FLAGS_FIRST_SAMPLED_LOBE_IS_SPECULAR, "Geometry Flags: First Sampled Lobe Is Specular"},
        {DEBUG_VIEW_INTEGRATE_INDIRECT_FIRST_RAY_THROUGHPUT, "Indirect First Ray Throughput"},
        {DEBUG_VIEW_INTEGRATE_INDIRECT_FIRST_SAMPLED_LOBE_PDF, "Indirect First Sampled Lobe Pdf"},
        {DEBUG_VIEW_INTEGRATE_INDIRECT_FIRST_SAMPLED_SOLID_ANGLE_PDF, "Indirect First Sampled Solid Angle Pdf"},

        {DEBUG_VIEW_PRIMARY_RAY_INTERACTIONS, "Primary Ray Interactions"},
        {DEBUG_VIEW_SECONDARY_RAY_INTERACTIONS, "Secondary Ray Interactions"},
        {DEBUG_VIEW_PRIMARY_RAY_BOUNCES, "Primary Ray Bounces"},
        {DEBUG_VIEW_SECONDARY_RAY_BOUNCES, "Secondary Ray Bounces"},
        {DEBUG_VIEW_PRIMARY_UNORDERED_INTERACTIONS, "Primary Unordered Ray Interactions"},
        {DEBUG_VIEW_SECONDARY_UNORDERED_INTERACTIONS, "Secondary Unordered Ray Interactions"},

        {DEBUG_VIEW_PRIMARY_RAY_AND_UNORDERED_INTERACTIONS, "Primary Ray Interactions (+Unordered)"},
        {DEBUG_VIEW_SECONDARY_RAY_AND_UNORDERED_INTERACTIONS, "Secondary Ray Interactions (+Unordered)"},

        {DEBUG_VIEW_PSR_PRIMARY_SECONDARY_SURFACE_MASK, "PSR Primary Secondary Surface Mask"},
        {DEBUG_VIEW_PSR_SELECTED_INTEGRATION_SURFACE_PDF, "PSR Selected Integration Surface PDF"},

        {DEBUG_VIEW_PRIMARY_ALTERNATE_DISOCCLUSION_THRESHOLD, "Primary Alternate Disocclusion Threshold"},

        {DEBUG_VIEW_PRIMARY_DECAL_ALBEDO,                  "Primary Decal Albedo" },

        {DEBUG_VIEW_PRIMARY_SPECULAR_ALBEDO,               "Primary Specular Albedo"},
        {DEBUG_VIEW_SECONDARY_SPECULAR_ALBEDO,               "Secondary Specular Albedo"},
        {DEBUG_VIEW_SECONDARY_ALBEDO,                      "Secondary Diffuse Albedo"},
        {DEBUG_VIEW_PRIMARY_BASE_REFLECTIVITY_RAW,         "Primary Base Reflectivity (Raw)"},
        {DEBUG_VIEW_PRIMARY_BASE_REFLECTIVITY_ADJUSTED,    "Primary Base Reflectivity (Adjusted)"},
        {DEBUG_VIEW_SECONDARY_BASE_REFLECTIVITY_RAW,       "Secondary Base Reflectivity (Raw)"},
        {DEBUG_VIEW_SECONDARY_BASE_REFLECTIVITY_ADJUSTED,  "Secondary Base Reflectivity (Adjusted)"},
        {DEBUG_VIEW_SECONDARY_PERCEPTUAL_ROUGHNESS, "Secondary Perceptual Roughness" },

        {DEBUG_VIEW_NOISY_PRIMARY_DIRECT_DIFFUSE_RADIANCE,               "Primary Direct Diffuse: Noisy Color"},
        {DEBUG_VIEW_NOISY_PRIMARY_DIRECT_DIFFUSE_HIT_T,                  "Primary Direct Diffuse: Noisy HitT"},
        {DEBUG_VIEW_DEMODULATED_NOISY_PRIMARY_DIRECT_DIFFUSE_RADIANCE,   "Primary Direct Diffuse: Demodulated Noisy Color"},
        {DEBUG_VIEW_DENOISED_PRIMARY_DIRECT_DIFFUSE_RADIANCE,            "Primary Direct Diffuse: Denoised Color"},
        {DEBUG_VIEW_DENOISED_PRIMARY_DIRECT_DIFFUSE_HIT_T,               "Primary Direct Diffuse: Denoised HitT (ReBLUR) | Variance (ReLAX)"},
        {DEBUG_VIEW_NRD_NORMALIZED_PRIMARY_DIRECT_DIFFUSE_HIT_T,         "Primary Direct Diffuse: NRD Normalized  HitT"},

        {DEBUG_VIEW_NOISY_PRIMARY_DIRECT_SPECULAR_RADIANCE,              "Primary Direct Specular: Noisy Color"},
        {DEBUG_VIEW_NOISY_PRIMARY_DIRECT_SPECULAR_HIT_T,                 "Primary Direct Specular: Noisy HitT"},
        {DEBUG_VIEW_DEMODULATED_NOISY_PRIMARY_DIRECT_SPECULAR_RADIANCE,  "Primary Direct Specular: Demodulated Noisy Color"},
        {DEBUG_VIEW_DENOISED_PRIMARY_DIRECT_SPECULAR_RADIANCE,           "Primary Direct Specular: Denoised Color"},
        {DEBUG_VIEW_DENOISED_PRIMARY_DIRECT_SPECULAR_HIT_T,              "Primary Direct Specular: Denoised HitT (ReBLUR) | Variance (ReLAX)"},
        {DEBUG_VIEW_NRD_NORMALIZED_PRIMARY_DIRECT_SPECULAR_HIT_T,        "Primary Direct Specular: NRD Normalized  HitT"},

        {DEBUG_VIEW_NOISY_PRIMARY_INDIRECT_DIFFUSE_RADIANCE,               "Primary Indirect Diffuse: Noisy Color"},
        {DEBUG_VIEW_NOISY_PRIMARY_INDIRECT_DIFFUSE_HIT_T,                  "Primary Indirect Diffuse: Noisy HitT"},
        {DEBUG_VIEW_DEMODULATED_NOISY_PRIMARY_INDIRECT_DIFFUSE_RADIANCE,   "Primary Indirect Diffuse: Demodulated Noisy Color"},
        {DEBUG_VIEW_DENOISED_PRIMARY_INDIRECT_DIFFUSE_RADIANCE,            "Primary Indirect Diffuse: Denoised Color"},
        {DEBUG_VIEW_DENOISED_PRIMARY_INDIRECT_DIFFUSE_HIT_T,               "Primary Indirect Diffuse: Denoised HitT (ReBLUR) | Variance (ReLAX)"},
        {DEBUG_VIEW_NRD_NORMALIZED_PRIMARY_INDIRECT_DIFFUSE_HIT_T,         "Primary Indirect Diffuse: NRD Normalized  HitT"},

        {DEBUG_VIEW_NOISY_PRIMARY_INDIRECT_SPECULAR_RADIANCE,              "Primary Indirect Specular: Noisy Color"},
        {DEBUG_VIEW_NOISY_PRIMARY_INDIRECT_SPECULAR_HIT_T,                 "Primary Indirect Specular: Noisy HitT"},
        {DEBUG_VIEW_DEMODULATED_NOISY_PRIMARY_INDIRECT_SPECULAR_RADIANCE,  "Primary Indirect Specular: Demodulated Noisy Color"},
        {DEBUG_VIEW_DENOISED_PRIMARY_INDIRECT_SPECULAR_RADIANCE,           "Primary Indirect Specular: Denoised Color"},
        {DEBUG_VIEW_DENOISED_PRIMARY_INDIRECT_SPECULAR_HIT_T,              "Primary Indirect Specular: Denoised HitT (ReBLUR) | Variance (ReLAX)"},
        {DEBUG_VIEW_NRD_NORMALIZED_PRIMARY_INDIRECT_SPECULAR_HIT_T,        "Primary Indirect Specular: NRD Normalized  HitT"},

        {DEBUG_VIEW_NOISY_SECONDARY_DIRECT_DIFFUSE_RADIANCE,               "Secondary Direct Diffuse: Noisy Color"},
        {DEBUG_VIEW_NOISY_SECONDARY_INDIRECT_DIFFUSE_RADIANCE,             "Secondary Indirect Diffuse: Noisy Color"},
        {DEBUG_VIEW_NOISY_SECONDARY_COMBINED_DIFFUSE_RADIANCE,             "Secondary Combined Diffuse: Noisy Color"},
        {DEBUG_VIEW_NOISY_DEMODULATED_SECONDARY_COMBINED_DIFFUSE_RADIANCE, "Secondary Combined Diffuse: Demodulated Noisy Color"},
        {DEBUG_VIEW_DENOISED_SECONDARY_COMBINED_DIFFUSE_RADIANCE,          "Secondary Combined Diffuse: Denoised Color"},
        {DEBUG_VIEW_NOISY_SECONDARY_DIRECT_SPECULAR_RADIANCE,              "Secondary Direct Specular: Noisy Color"},
        {DEBUG_VIEW_NOISY_SECONDARY_INDIRECT_SPECULAR_RADIANCE,            "Secondary Indirect Specular: Noisy Color"},
        {DEBUG_VIEW_NOISY_SECONDARY_COMBINED_SPECULAR_RADIANCE,            "Secondary Combined Specular: Noisy Color"},
        {DEBUG_VIEW_NOISY_DEMODULATED_SECONDARY_COMBINED_SPECULAR_RADIANCE,"Secondary Combined Specular: Demodulated Noisy Color"},
        {DEBUG_VIEW_DENOISED_SECONDARY_COMBINED_SPECULAR_RADIANCE,         "Secondary Combined Specular: Denoised Color"},

        {DEBUG_VIEW_NOISY_PATHRACED_RAW_INDIRECT_RADIANCE,                 "Pathtraced Indirect (raw): Noisy Color" },
        {DEBUG_VIEW_NOISY_PRIMARY_DIRECT_RADIANCE,                         "Primary Direct: Noisy Color" },
        {DEBUG_VIEW_NOISY_PRIMARY_INDIRECT_RADIANCE,                       "Primary Indirect: Noisy Color" },
        {DEBUG_VIEW_NOISY_PRIMARY_RADIANCE,                                "Primary: Noisy Color" },
        {DEBUG_VIEW_NOISY_SECONDARY_DIRECT_RADIANCE,                       "Secondary Direct: Noisy Color" },
        {DEBUG_VIEW_NOISY_SECONDARY_INDIRECT_RADIANCE,                     "Secondary Indirect: Noisy Color" },
        {DEBUG_VIEW_NOISY_SECONDARY_RADIANCE,                              "Secondary: Noisy Color" },
        {DEBUG_VIEW_NOISY_RADIANCE,                                        "Primary + Secondary: Noisy Color" },

        {DEBUG_VIEW_INSTRUMENTATION_THREAD_DIVERGENCE,                     "Thread Divergence(Debug Knob.x)"},
        {DEBUG_VIEW_NAN,                                                   "Inf/NaN Check"},
        {DEBUG_SURFACE_LOBE_CONSISTENCY,                                   "Surface/Lobe Consistency Check"},
        {DEBUG_VIEW_SCROLLING_LINE,                                        "Scrolling Line"},
        {DEBUG_VIEW_POM_ITERATIONS,                                        "POM Iterations"},
        {DEBUG_VIEW_POM_DIRECT_HIT_POS,                                    "POM Direct Hit Position (Tangent Space)"},
        {DEBUG_VIEW_HEIGHT_MAP,                                            "Height Map Value",
                                                                            "Valid values will be greyscale."
                                                                            "\nColored pixels indicate errors happened"
                                                                            "\nwhen passing POM state between passes."},
        {DEBUG_VIEW_RAYTRACED_RENDER_TARGET_GEOMETRY,                      "Raytraced Render Target Geometry" },
        {DEBUG_VIEW_RAYTRACED_RENDER_TARGET_DIRECT,                        "Hit Raytraced Render Target in Direct"},
        {DEBUG_VIEW_RAYTRACED_RENDER_TARGET_INDIRECT,                      "Hit Raytraced Render Target in Indirect"},
        {DEBUG_VIEW_NRC_UPDATE_PIXEL,                               "NRC Update Pixel"},
        {DEBUG_VIEW_NRC_RESOLVED_RADIANCE,                          "NRC Resolved Radiance"},
        {DEBUG_VIEW_NRC_UPDATE_IS_UNBIASED,                         "NRC Update: Is Unbiased" },
        {DEBUG_VIEW_NRC_UPDATE_NUMBER_OF_BOUNCES,                   "NRC Update: Number of Bounces"},
        {DEBUG_VIEW_NRC_UPDATE_NUMBER_OF_PATH_SEGMENTS,             "NRC Update: Number of Path Segments (i.e. Primary + Indirect, Bounces + Misses)"},
        {DEBUG_VIEW_NRC_UPDATE_NUMBER_OF_INDIRECT_PATH_SEGMENTS,    "NRC Update: Number of Indirect Path Segments (i.e. Bounces + Misses)" },
        {DEBUG_VIEW_NRC_QUERY_NUMBER_OF_BOUNCES,                    "NRC Query: Number of Bounces"},
        {DEBUG_VIEW_NRC_QUERY_NUMBER_OF_PATH_SEGMENTS,              "NRC Query: Number of Path Segments (i.e. Primary + Indirect, Bounces + Misses)" },
        {DEBUG_VIEW_NRC_QUERY_NUMBER_OF_INDIRECT_PATH_SEGMENTS,     "NRC Query: Number of Indirect Path Segments (i.e. Bounces + Misses)"},
        {DEBUG_VIEW_NRC_UPDATE_RADIANCE,        "NRC Training Radiance along a Path",
                                                "Parameterize via ROUND(Debug Knob [0]):\n"
                                                "  -2: Max: Take max incomming radiance seen at a bounce\n"
                                                "  -1: Sum: Sum all incomming radiance seen across all bounces\n"
                                                "  [0, N): Bounce: Show incomming radiance seen at a given bounce" },
        {DEBUG_VIEW_NRC_UPDATE_THROUGHPUT,      "NRC Training Throughput along a Path",
                                                "Parameterize via ROUND(Debug Knob [0]):\n"
                                                "  -2: Max: Take max incomming throughput seen at a bounce\n"
                                                "  -1: Sum: Sum all incomming throughput seen across all bounces\n"
                                                "  [0, N): Bounce: Show incomming throughput seen at a given bounce" },
        {DEBUG_VIEW_NRC_UPDATE_RADIANCE_MULTIPLIED_BY_THROUGHPUT, "NRC Training Radiance multiplied by Throughput along a Path",
                                                "Parameterize via ROUND(Debug Knob [0]):\n"
                                                "  -2: Max: Take max incomming radiance * throughput seen at a bounce\n"
                                                "  -1: Sum: Sum all incomming radiance * throughput seen across all bounces\n"
                                                "  [0, N): Bounce: Show incomming radiance * throughput seen at a given bounce" },
        {DEBUG_VIEW_NRC_IS_OUTSIDE_SCENE_AABB, "Is Primary or Secondary Hit Outside NRC's Axis Aligned Bounding Box",
                                               "Legend: Black - inside, Red - outside"},

        {DEBUG_VIEW_SHARC_PRIMARY_HIT_CACHE_VIEW, "SHARC View at Primary Hit",
                                                  "Queries cached radiance at primary hits for inspection; normal rendering queries secondary hits." },
        {DEBUG_VIEW_SHARC_HASH_GRID_COLORED_HASH, "SHARC Query Colored Hash",
                                                  "Colors primary hits by spatial hash to reveal cache-cell boundaries." },
        {DEBUG_VIEW_SHARC_HASH_GRID_OCCUPANCY, "SHARC Occupancy",
                                               "Displays cache entries as blocks. Green: occupied, Black: empty, Orange: responsive." },
        {DEBUG_VIEW_SHARC_UPDATE_NUMBER_OF_BOUNCES, "SHARC Update: Number of Bounces",
                                                     "White is zero; RGB channels encode the low three bits of the final bounce count." },
        {DEBUG_VIEW_SHARC_QUERY_NUMBER_OF_BOUNCES, "SHARC Query: Number of Bounces",
                                                    "White is zero; RGB channels encode the low three bits of the final bounce count." },
        {DEBUG_VIEW_SHARC_QUERIED_RADIANCE, "SHARC Queried Radiance",
                                            "Shows cached radiance multiplied by path throughput where a query terminates the path." },
        {DEBUG_VIEW_SHARC_QUERIED_THROUGHPUT, "SHARC Queried Throughput",
                                              "Shows path throughput where a cache query succeeds." },
        {DEBUG_VIEW_SHARC_UPDATE_RADIANCE, "SHARC Update Radiance",
                                           "Shows radiance submitted at the bounce selected by ROUND(Debug Knob [0])." },
        {DEBUG_VIEW_SHARC_UPDATE_THROUGHPUT, "SHARC Update Throughput",
                                             "Shows throughput submitted at the bounce selected by ROUND(Debug Knob [0])." },
        {DEBUG_VIEW_SHARC_BITS_OCCUPANCY_SAMPLE_NUM, "SHARC Sample Count Bits Occupancy",
                                                      "Resolved FP16 sample-count range occupancy at primary hits.\n"
                                                      "Black: no entry, Green: < 12.5%, Yellow: < 50%, Red: >= 50%." },
        {DEBUG_VIEW_SHARC_BITS_OCCUPANCY_RADIANCE, "SHARC Radiance Bits Occupancy",
                                                    "Largest resolved FP16 radiance-component occupancy at primary hits.\n"
                                                    "Black: no entry, Green: < 12.5%, Yellow: < 50%, Red: >= 50%." },

        {DEBUG_VIEW_SSS_DIFFUSION_PROFILE_SAMPLING,       "SSS Diffusion Profile Sampling" },
        {DEBUG_VIEW_NRD_INSTANCE_0_VALIDATION_LAYER,      "NRD Instance 0 Validation Layer", "Requires NRD and \"NRD/Common Settings/Validation Layer\" enabled" },
        {DEBUG_VIEW_NRD_INSTANCE_1_VALIDATION_LAYER,      "NRD Instance 1 Validation Layer", "Requires NRD and \"NRD/Common Settings/Validation Layer\" enabled" },
        {DEBUG_VIEW_NRD_INSTANCE_2_VALIDATION_LAYER,      "NRD Instance 2 Validation Layer", "Requires NRD and \"NRD/Common Settings/Validation Layer\" enabled" },

        {DEBUG_VIEW_PREV_WORLD_POSITION_AND_TBN,  "Encoded previous world position and TBN texture",
                                                  "Parameterize via ROUND(Debug Knob [0]):\n"
                                                  "  0: World Position\n"
                                                  "  1: World Normal\n"
                                                  "  2: World Tangent\n"
                                                  "  3: World Bitangent" },
        {DEBUG_VIEW_SPARSE_RENDERING_PIXEL_SAMPLING_RATE,        "Sparse Rendering Final Sampling Probability",
                                                                 "Shows the per-pixel final sampling probability." },
        {DEBUG_VIEW_SPARSE_RENDERING_ACTIVE_PIXELS_MASK,         "Sparse Rendering Active Pixel Mask",
                                                                 "Shows the actual stochastic active pixels selected this frame." },
        {DEBUG_VIEW_SPARSE_RENDERING_ACTIVE_PIXELS_OUTPUT_SCALE, "Sparse Rendering Active Pixel Output Scale",
                                                                 "Shows 1 / sampling probability on pixels selected by the active pixel mask." },
        {DEBUG_VIEW_SPARSE_RENDERING_ACTIVE_THREADS,             "Sparse Rendering Active Threads",
                                                                 "Outputs 1 for pixels whose composite thread was active (or a primary miss)." },
        {DEBUG_VIEW_SPARSE_RENDERING_IMPORTANCE,                 "Sparse Rendering Importance",
                                                                 "Shows the per-pixel importance before it is rescaled to sampling rates.\n"
                                                                 "In Importance mode it combines last frame's signal and shadow edges, reprojected and then blurred,\n"
                                                                 "see importanceBlurRadius and importanceShadowEdgeBlurRadius.\n"
                                                                 "Compare with Final Sampling Probability, which is this map after the rescale and the min/max clamps." },
        {DEBUG_VIEW_SPARSE_RENDERING_TEMPORAL_VARIANCE,          "Sparse Rendering Temporal Variance",
                                                                 "Shows the temporal standard deviation of CIE L* of the post-RR image, scaled by 1/10, so 10 L* of noise is white.\n"
                                                                 "The map is updated after DLSS-RR and read by the next frame's importance pass.\n"
                                                                 "It exists only in Importance mode, so it is black in the other modes." },
        {DEBUG_VIEW_SPARSE_RENDERING_TEMPORAL_AVERAGE,           "Sparse Rendering Temporal Average",
                                                                 "Shows the temporal average of CIE L* of the post-RR image, scaled by 1/100.\n"
                                                                 "With rtx.sparseRendering.temporalVarianceMap.useSuccessiveDifferences set, it is the snapshot of an active frame's L* instead.\n"
                                                                 "It exists only in Importance mode, so it is black in the other modes." },
        {DEBUG_VIEW_SPARSE_RENDERING_SIGNAL_IMPORTANCE,          "Sparse Rendering Signal Importance",
                                                                 "Shows the signal importance combined with the shadow edge term, before their blurs.\n"
                                                                 "They are evaluated after DLSS-RR from that frame's data. The next frame reprojects and then blurs them.\n"
                                                                 "It exists only in Importance mode, so it is black in the other modes." },
        {DEBUG_VIEW_SPARSE_RENDERING_DISOCCLUSION,               "Sparse Rendering Disocclusion",
                                                                 "Shows where the lean pass found the surface hidden or off screen last frame, at quarter resolution.\n"
                                                                 "It exists only in Importance mode, so it is black in the other modes." },
        {DEBUG_VIEW_SPARSE_RENDERING_TEMPORAL_HISTORY_AGE,       "Sparse Rendering Temporal History Age",
                                                                 "Shows the frames since the temporal variance history restarted, scaled by 1/16, so a just-reset pixel is black.\n"
                                                                 "Importance gets the disocclusion age boost while it is below importanceDisocclusionAgeFrames.\n"
                                                                 "It exists only in Importance mode, so it is black in the other modes." },
        {DEBUG_VIEW_SPARSE_RENDERING_DISOCCLUSION_DENSE,         "Sparse Rendering Disocclusion (Full Resolution)",
                                                                 "Shows where the full GBuffer found the surface hidden or off screen last frame.\n"
                                                                 "The temporal variance map restarts its history there.\n"
                                                                 "It exists only in Importance mode with rtx.sparseRendering.temporalVarianceMap.useDisocclusion set, so it is black otherwise." },
        {DEBUG_VIEW_SPARSE_RENDERING_SIGNAL_TERMS,               "Sparse Rendering Signal Terms (R=Variance, G=Age, B=Residual)",
                                                                 "Shows the temporal variance, history age and temporal residual terms of the signal importance,\n"
                                                                 "before the visible surface share scales them. Pixels that cannot gain from samples show black.\n"
                                                                 "Green shows the reveal estimate where it takes the age term's place, see importanceRevealEstimateWeight.\n"
                                                                 "Written by the temporal variance map pass, so only in Importance mode." },
        {DEBUG_VIEW_SPARSE_RENDERING_SPECULAR_VARIANCE_SCALE,    "Sparse Rendering Specular Variance Scale",
                                                                 "Shows the factor the temporal variance term is scaled by on smooth and reflective surfaces.\n"
                                                                 "1 means no scaling. Written by the temporal variance map pass, so only in Importance mode." },
        {DEBUG_VIEW_SPARSE_RENDERING_VISIBLE_SURFACE_SHARE,      "Sparse Rendering Visible Surface Share",
                                                                 "Shows how visible the primary surface is through what covers it, which scales the signal: layer transmittance^(1/3)\n"
                                                                 "times the smoothed share of the post-RR luminance that the surface contributes, to the power 2/3,\n"
                                                                 "at least rtx.sparseRendering.importanceMinSurfaceVisibility.\n"
                                                                 "1 when rtx.sparseRendering.importanceDiscountNoiseless is off. Written by the temporal variance map pass." },
        {DEBUG_VIEW_SPARSE_RENDERING_NOISELESS_SHARE,            "Sparse Rendering Noiseless Share (This Frame, R=Share, G=Spill, B=Cap)",
                                                                 "Red shows this frame's share of the post-RR luminance that does not depend on sampling, before the smoothing.\n"
                                                                 "Green shows the share that noiseless content within six pixels could spill onto the pixel.\n"
                                                                 "Both show their threshold for a surface under no layer at half intensity, 5% and 0.5%.\n"
                                                                 "Blue shows the weight of the variance cap near noiseless content, which fades in around those thresholds.\n"
                                                                 "Flicker here at emitter and layer edges is misregistration between the render resolution inputs and the post-RR image." },
        {DEBUG_VIEW_SPARSE_RENDERING_LAYER_TRANSMITTANCE,        "Sparse Rendering Layer Transmittance",
                                                                 "Shows the transmittance of the layers in front of the primary surface, such as particles and ray portal rings,\n"
                                                                 "as the temporal variance map reads it at the pixel center. 1 when rtx.sparseRendering.importanceDiscountNoiseless is off." },
        {DEBUG_VIEW_SPARSE_RENDERING_SURFACE_LIGHTNESS,          "Sparse Rendering Surface Lightness",
                                                                 "Shows the CIE L* that the temporal variance map tracks this frame, scaled by 1/100.\n"
                                                                 "With rtx.sparseRendering.importanceDiscountNoiseless on, it is the primary surface's signal with the layers stripped." },
        {DEBUG_VIEW_SPARSE_RENDERING_HISTORY_STATUS,             "Sparse Rendering History Status",
                                                                 "Shows how the temporal variance map read its history this frame.\n"
                                                                 "Green: matching taps blended. Yellow: no tap matched, all blended, as for a surface moving in depth.\n"
                                                                 "Red: no tap matched across a depth step, so the statistics restarted and the age was kept.\n"
                                                                 "Blue: the history reset at a disocclusion, off the previous screen or after an option change." },
        {DEBUG_VIEW_SPARSE_RENDERING_RATE_CONTRAST,              "Sparse Rendering Rate Contrast",
                                                                 "Shows each pixel's sampling rate relative to the average of its 5x5 neighborhood, halved.\n"
                                                                 "Mid grey means an even sampling density, white twice the neighborhood's, black none.\n"
                                                                 "Sharp steps in density are where Ray Reconstruction's output tends to flicker." },
        {DEBUG_VIEW_SPARSE_RENDERING_FRAME_DIFFERENCE,           "Sparse Rendering Frame Difference",
                                                                 "Shows the change in L* from the value the temporal variance map stored, scaled by 1/10, so 10 L* is white,\n"
                                                                 "before any rule decides whether it enters the variance. See Sparse Rendering Variance Update." },
        {DEBUG_VIEW_SPARSE_RENDERING_VARIANCE_UPDATE,            "Sparse Rendering Variance Update",
                                                                 "Shows which rule decided each pixel's variance update this frame.\n"
                                                                 "Red: the change entered the variance. Orange: it did, and the pixel refreshed its snapshot. Grey: inactive, nothing changed.\n"
                                                                 "Yellow: first active frame since a restart, the value was only stored.\n"
                                                                 "Blue: next to a depth or sharp noiseless step, the variance blended toward its neighborhood's.\n"
                                                                 "Cyan: near noiseless content, the cap to the variance of the uncovered surface around it lowered the variance by at least a tenth. Green: converging after a disocclusion, it decayed.\n"
                                                                 "Magenta: no history tap matched, the statistics restarted. White: the history reset.\n"
                                                                 "Pink: a change far beyond the measured variance restarted the settle fade. Purple: a smaller rise stepped it back.\n"
                                                                 "Teal: the sampling rate around the pixel changed by more than a factor of two within the last few frames,\n"
                                                                 "so the change was skipped and the snapshot refreshed.\n"
                                                                 "Brown: a strong change that a nearby pixel measured last frame restarted or stepped back the fade, see propagateSurprises." },
        {DEBUG_VIEW_SPARSE_RENDERING_SETTLE_FACTOR,              "Sparse Rendering Settle Factor",
                                                                 "Shows the share of the variance and residual terms that each pixel keeps, 1 in white.\n"
                                                                 "It fades toward rtx.sparseRendering.importanceSettleMinFactor while a region stays quiet. Written by the temporal variance map pass." },
        {DEBUG_VIEW_SPARSE_RENDERING_SHADOW_EDGE,                "Sparse Rendering Shadow Edge",
                                                                 "Shows the shadow edge importance as the importance pass reprojected it, after its Gaussian blur,\n"
                                                                 "on the same scale as Signal Importance.\n"
                                                                 "Its radius is importanceShadowEdgeBlurRadius. It stays unblurred while importanceBlurRadius is above 0.\n"
                                                                 "The maximum is importanceShadowEdgeWeight." },
        {DEBUG_VIEW_SPARSE_RENDERING_DIRECT_ILLUMINANCE,         "Sparse Rendering Direct Illuminance",
                                                                 "Shows the L* of the direct illuminance accumulated before Ray Reconstruction, scaled by 1/100, which the shadow edge term compares.\n"
                                                                 "It turns from red to grey as a pixel gathers the 16 active samples after which it is fully trusted.\n"
                                                                 "Written by the temporal variance map pass while the shadow edge term or the reveal estimate is on." },
        {DEBUG_VIEW_SPARSE_RENDERING_REPROJECTED_SIGNAL,         "Sparse Rendering Reprojected Signal",
                                                                 "Shows last frame's signal importance as the importance pass reprojects it, before the reveal rate, the blurs and the rescale.\n"
                                                                 "Revealed pixels have no history and show black." },
        {DEBUG_VIEW_SPARSE_RENDERING_THIN_GEOMETRY_TERMS,        "Sparse Rendering Thin Geometry Terms (R=Aliasing, G=Held, B=Hold Frames)",
                                                                 "Shows the aliasing term and the held signal where it raised the signal, on the scale of Sparse Rendering Signal Importance,\n"
                                                                 "and the share of importanceThinGeometryHoldFrames that the pixel still holds for.\n"
                                                                 "Written by the temporal variance map pass while importanceAliasingWeight or importanceThinGeometryWeight is above 0." },
        {DEBUG_VIEW_SPARSE_RENDERING_UNSTABLE_THIN_FEATURES,     "Sparse Rendering Unstable Thin Features",
                                                                 "Shows the pixels whose importance rtx.sparseRendering.importanceUnstableThinBoostWeight raises in Importance mode.\n"
                                                                 "White: found this frame. Green: held from an earlier frame, fading as the hold runs out.\n"
                                                                 "Written by the unstable thin feature pass while that weight is above 0." },
        {DEBUG_VIEW_SPARSE_RENDERING_SHARED_FLAGS,               "Sparse Rendering Shared Flags (R=Primary, G=PSRR, B=PSTR)",
                                                                 "Shows the full GBuffer's flags at every pixel: the primary selected integration surface, reflection PSR and transmission PSR.\n"
                                                                 "Written by the temporal variance map pass in Importance mode." },
        {DEBUG_VIEW_SPARSE_RENDERING_PSR_REFRACTOR_FACTOR,       "Sparse Rendering PSR Refractor Factor",
                                                                 "Shows the fraction of the PSR refractor weight at each pixel before block averaging. White receives the full weight." },
        {DEBUG_VIEW_SPARSE_RENDERING_IMPORTANCE_SOURCES,         "Sparse Rendering Importance Sources",
                                                                 "Colors each pixel by the term that adds the most to its importance, and brightens it with their total,\n"
                                                                 "which is full at 0.25.\n"
                                                                 "Red: temporal variance, importanceTemporalVarianceWeight.\n"
                                                                 "Blue: temporal residual, importanceTemporalResidualWeight.\n"
                                                                 "Green: age boost after a history restart, importanceDisocclusionAgeWeight.\n"
                                                                 "Cyan: reveal estimate, which replaces the age boost, importanceRevealEstimateWeight.\n"
                                                                 "Yellow: shadow edge, importanceShadowEdgeWeight.\n"
                                                                 "Magenta: aliasing on thin geometry, importanceAliasingWeight.\n"
                                                                 "Orange: thin geometry hold, importanceThinGeometryHoldFrames.\n"
                                                                 "Purple: PSR refractor, importancePsrRefractorWeight.\n"
                                                                 "White: disocclusion at this frame's reveals, importanceDisocclusionWeight.\n"
                                                                 "Pink: unstable thin feature boost, as much as it raises the other terms, importanceUnstableThinBoostWeight.\n"
                                                                 "Written by the temporal variance map pass, so only in Importance mode." },

        {DEBUG_VIEW_SHADOW_TERMINATOR_OFFSET, "Shadow Terminator Offset"},
      };

  // Note: this does a linear search through the debug view vector so do not use it in performance critical code
  const DebugViewEntry* getDebugViewEntry(uint32_t debugViewIdx) {
    for (const auto& entry : debugViewEntries) {
      if (entry.key == debugViewIdx) {
        return &entry;
      }
    }
    return nullptr;
  }

  const char* getDebugViewName(uint32_t debugViewIdx) {
    const DebugViewEntry* entry = getDebugViewEntry(debugViewIdx);
    return entry != nullptr ? entry->name : "Unknown Debug View";
  }

  class CompositeDebugViewClass {
  public:
    CompositeDebugViewClass() = delete;
    CompositeDebugViewClass(
      const char* name,
      uint32_t numColumns,
      std::vector<uint32_t>&& debugViewIndices)
      : m_numColumns(numColumns)
      , m_debugViewIndices(std::move(debugViewIndices)) {
      
      std::string description;

      if (m_debugViewIndices.size() > 0) {
        description = getDebugViewName(m_debugViewIndices[0]);

        // Add the rest of the debug view names to the description.
        // Split them into multiple rows based on the number of columns per row
        for (uint32_t i = 1; i < m_debugViewIndices.size(); i++) {
          const char* delimiter = ((i % m_numColumns) == 0) ? "\n" : "  |  ";

          description.append(delimiter);
          description.append(getDebugViewName(m_debugViewIndices[i]));
        }
      }

      m_name = new char[strlen(name) + 1];
      std::strcpy(m_name, name);

      // Locally managed string memory to ensure the pointer stays valid across object copies that can occur
      // due to CompositeDebugViewClass objects being stored in a map
      m_description = new char[description.size() + 1];
      std::strcpy(m_description, description.c_str());
    }

    ~CompositeDebugViewClass() {
      if (m_name) {
        delete[] m_name;
        m_name = nullptr;
      }
      if (m_description) {
        delete[] m_description;
        m_description = nullptr;
      }
    }

    // Copy constructor
    CompositeDebugViewClass(const CompositeDebugViewClass& other)
      : m_name(other.m_name)
      , m_numColumns(other.m_numColumns)
      , m_debugViewIndices(other.m_debugViewIndices)
      , m_description(other.m_description) {
      // Unordered_map requires a copy constructor with a const reference,
      // but we do need to invalidate other's pointer to avoid double free
      const_cast<CompositeDebugViewClass&>(other).m_name = nullptr;
      const_cast<CompositeDebugViewClass&>(other).m_description = nullptr;
    }

    const char* getName() const {
      return m_name;
    }
    
    const char* getDescription() const {
      return m_description;
    }
    
    uint32_t getNumColumns() const {
      return m_numColumns;
    }

    const std::vector<uint32_t>& getDebugViewIndices() const {
      return m_debugViewIndices;
    }

  private:
    char* m_name;
    uint32_t m_numColumns;
    std::vector<uint32_t> m_debugViewIndices;
    char* m_description;
  };

  // Macro listing of all composite debug views.
  // Format: CompositeDebugView enum, name, number of colums (debug views) per row, debug view indices
  #define LIST_EXPLICIT_COMPOSITE_DEBUG_VIEWS(X) \
    X(CompositeDebugView::FinalRenderWithMaterialProperties, "Final Render + Material Properties", 3, \
      DEBUG_VIEW_POST_TONEMAP_OUTPUT, DEBUG_VIEW_ALBEDO, DEBUG_VIEW_SHADING_NORMAL, \
      DEBUG_VIEW_PRIMARY_PERCEPTUAL_ROUGHNESS, DEBUG_VIEW_EMISSIVE_RADIANCE, DEBUG_VIEW_HEIGHT_MAP) \
    X(CompositeDebugView::OpaqueMaterialTextureResolutionCheckers, "Opaque Material Texture Resolution Checkers", 2, \
      DEBUG_VIEW_OPAQUE_RAW_ALBEDO_RESOLUTION_CHECKERS, DEBUG_VIEW_OPAQUE_NORMAL_RESOLUTION_CHECKERS, \
      DEBUG_VIEW_OPAQUE_ROUGHNESS_RESOLUTION_CHECKERS)

  // Macro to create a map entry for composite debug views
  #define MAP_ENTRY_COMPOSITE_DEBUG_VIEW(idx, name, numColumns, debugViewIndex0, /* remaining debug view indices */ ...) \
    std::make_pair(static_cast<uint32_t>(idx), CompositeDebugViewClass(name, numColumns, std::vector<uint32_t>{debugViewIndex0, __VA_ARGS__ })),

  // Map of composite debug views
  std::unordered_map<uint32_t /* CompositeDebugView::enum*/, CompositeDebugViewClass> s_compositeDebugViewsMap = {
    LIST_EXPLICIT_COMPOSITE_DEBUG_VIEWS(MAP_ENTRY_COMPOSITE_DEBUG_VIEW)
  };

  // ComboBox entries for ImGui
  RemixGui::ComboWithKey<CompositeDebugView> compositeDebugViewCombo = RemixGui::ComboWithKey<CompositeDebugView>(
    "Composite Debug View",
    // Note: Combo entries are initialized in initCompositeDebugViews()
    RemixGui::ComboWithKey<CompositeDebugView>::ComboEntries {});

  // Creates 4x4 composite debug views enumerating all debug views listed in debugViewEntries
  void DebugView::initCompositeDebugViews() {
    static bool s_initialized = false;
    if (s_initialized) {
      return;
    }
    s_initialized = true;

    // Initialize implicit commposite debug views
    {
      const uint32_t kNumColumns = Composite::numColumnsInRuntimeValuesSets();
      const uint32_t kNumDebugViewsPerCompositeView = kNumColumns * kNumColumns;

      uint32_t debugViewIdx = 0;
      uint32_t compositeDebugViewIdx = static_cast<uint32_t>(CompositeDebugView::RuntimeValuesSet0);

      while (debugViewIdx < debugViewEntries.size()) {
        std::string name = "Runtime Values Set " + std::to_string(debugViewIdx / kNumDebugViewsPerCompositeView);

        // Create a composite debug view with the specified name and number of columns
        std::vector<uint32_t> debugViewIndices;
        for (uint32_t i = 0; i < kNumDebugViewsPerCompositeView && debugViewIdx < debugViewEntries.size(); ++i, ++debugViewIdx) {
          debugViewIndices.push_back(debugViewEntries[debugViewIdx].key);
        }

        s_compositeDebugViewsMap.emplace(compositeDebugViewIdx, CompositeDebugViewClass(name.c_str(), kNumColumns, std::move(debugViewIndices)));

        compositeDebugViewIdx++;
      }
    }

    // Populate compositeDebugViewCombo for ImGUI.
    // Note: This has to be done after s_compositeDebugViewsMap is finalized above,
    // since combos reference name objects in s_compositeDebugViewsMap
    {
      for (auto& compositeDebugView : s_compositeDebugViewsMap) {
        RemixGui::ComboWithKey<CompositeDebugView>::ComboEntry comboEntry = { static_cast<CompositeDebugView>(compositeDebugView.first), compositeDebugView.second.getName() };
        compositeDebugViewCombo.addComboEntry(comboEntry);
      }
    }

    // Initialize tooltips for composite debug view combo entries.
    // Set the tooltip for the composite debug view combo box using the description from the map
    for (const auto& compositeDebugView : s_compositeDebugViewsMap) {
      auto* comboEntry = compositeDebugViewCombo.getComboEntry(static_cast<CompositeDebugView>(compositeDebugView.first));
      comboEntry->tooltip = compositeDebugView.second.getDescription();
    }
  }

  RemixGui::ComboWithKey<DebugViewDisplayType> displayTypeCombo = RemixGui::ComboWithKey<DebugViewDisplayType>(
  "Display Type",
  RemixGui::ComboWithKey<DebugViewDisplayType>::ComboEntries{ {
      {DebugViewDisplayType::Standard, "Standard"},
      {DebugViewDisplayType::BGRExclusiveColor, "BGR Exclusive Color"},
      {DebugViewDisplayType::EV100, "Exposure Value (EV100)"},
      {DebugViewDisplayType::HDRWaveform, "HDR Waveform"},
  } });

  RemixGui::ComboWithKey<DebugViewSamplerType> samplerTypeCombo = RemixGui::ComboWithKey<DebugViewSamplerType>(
  "Sampler Type",
  RemixGui::ComboWithKey<DebugViewSamplerType>::ComboEntries { {
      {DebugViewSamplerType::Nearest, "Nearest"},
      {DebugViewSamplerType::NormalizedNearest, "Normalized Nearest"},
      {DebugViewSamplerType::NormalizedLinear, "Normalized Linear"},
  } });

  RemixGui::ComboWithKey<PseudoColorMode> pseudoColorModeCombo = RemixGui::ComboWithKey<PseudoColorMode>(
  "Pseudo Color Mode",
  RemixGui::ComboWithKey<PseudoColorMode>::ComboEntries{ {
      {PseudoColorMode::Disabled, "Disabled"},
      {PseudoColorMode::Luminance, "RGB Luminance"},
      {PseudoColorMode::Red, "Red"},
      {PseudoColorMode::Green, "Green"},
      {PseudoColorMode::Blue, "Blue"},
      {PseudoColorMode::Alpha, "Alpha"},
  } });

  RemixGui::ComboWithKey<DebugViewOutputStatisticsMode> outputStatisticsCombo = RemixGui::ComboWithKey<DebugViewOutputStatisticsMode>(
    "Output Statistics Mode",
    RemixGui::ComboWithKey<DebugViewOutputStatisticsMode>::ComboEntries { {
        {DebugViewOutputStatisticsMode::Mean, "Mean"},
        {DebugViewOutputStatisticsMode::Sum, "Sum"},
    } });

  // Defined within an unnamed namespace to ensure unique definition across binary
  namespace {
    class DebugViewShader : public ManagedShader {
      BEGIN_PARAMETER()
        CONSTANT_BUFFER(DEBUG_VIEW_BINDING_CONSTANTS_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_DENOISED_PRIMARY_DIRECT_DIFFUSE_RADIANCE_HIT_T_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_DENOISED_PRIMARY_DIRECT_SPECULAR_RADIANCE_HIT_T_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_DENOISED_SECONDARY_COMBINED_DIFFUSE_RADIANCE_HIT_T_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_DENOISED_SECONDARY_COMBINED_SPECULAR_RADIANCE_HIT_T_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_SHARED_FLAGS_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_PRIMARY_LINEAR_VIEW_Z_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_PRIMARY_VIRTUAL_WORLD_SHADING_NORMAL_PERCEPTUAL_ROUGHNESS_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_PRIMARY_SCREEN_SPACE_MOTION_VECTOR_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_RTXDI_CONFIDENCE_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_RENDER_OUTPUT_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_INSTRUMENTATION_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_TERRAIN_INPUT)
        TEXTURE3D(DEBUG_VIEW_BINDING_VOLUME_RESERVOIRS_INPUT)
        SAMPLER3D(DEBUG_VIEW_BINDING_VOLUME_AGE_INPUT)
        SAMPLER3D(DEBUG_VIEW_BINDING_VOLUME_RADIANCE_Y_INPUT)
        SAMPLER3D(DEBUG_VIEW_BINDING_VOLUME_RADIANCE_COCG_INPUT)
        SAMPLER3D(DEBUG_VIEW_BINDING_VALUE_NOISE_SAMPLER)
        TEXTURE2DARRAY(DEBUG_VIEW_BINDING_BLUE_NOISE_TEXTURE)
        TEXTURE2D(DEBUG_VIEW_BINDING_DEBUG_VIEW_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_NRD_VALIDATION_LAYER_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_COMPOSITE_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_ALTERNATE_DISOCCLUSION_THRESHOLD_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_PREV_WORLD_POSITION_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_SHARED_TERMINATOR_FIX_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_SPARSE_COMPACTED_PIXEL_INDICES_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_SPARSE_TILE_ACTIVE_COUNTS_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_SPARSE_TEMPORAL_VARIANCE_AND_AVERAGE_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_SPARSE_IMPORTANCE_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_SPARSE_SIGNAL_IMPORTANCE_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_SPARSE_DISOCCLUSION_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_SPARSE_DISOCCLUSION_DENSE_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_SPARSE_SHADOW_EDGE_INPUT)
        TEXTURE2D(DEBUG_VIEW_BINDING_SPARSE_SHADOW_EDGE_IMPORTANCE_INPUT)

        RW_TEXTURE2D(DEBUG_VIEW_BINDING_ACCUMULATED_DEBUG_VIEW_INPUT_OUTPUT)

        RW_STRUCTURED_BUFFER(DEBUG_VIEW_BINDING_STATISTICS_BUFFER_OUTPUT)

        SAMPLER(DEBUG_VIEW_BINDING_NEAREST_SAMPLER)
        SAMPLER(DEBUG_VIEW_BINDING_LINEAR_SAMPLER)
      END_PARAMETER()
    };

    class DebugViewPostprocessShader : public ManagedShader {
      SHADER_SOURCE(DebugViewPostprocessShader, VK_SHADER_STAGE_COMPUTE_BIT, debug_view_postprocess)
      
      BEGIN_PARAMETER()
        CONSTANT_BUFFER(DEBUG_VIEW_POSTPROCESS_BINDING_CONSTANTS_INPUT)
        TEXTURE2D(DEBUG_VIEW_POSTPROCESS_BINDING_DEBUG_VIEW_INPUT)

        RW_TEXTURE2D(DEBUG_VIEW_POSTPROCESS_BINDING_HDR_WAVEFORM_RED_OUTPUT)
        RW_TEXTURE2D(DEBUG_VIEW_POSTPROCESS_BINDING_HDR_WAVEFORM_GREEN_OUTPUT)
        RW_TEXTURE2D(DEBUG_VIEW_POSTPROCESS_BINDING_HDR_WAVEFORM_BLUE_OUTPUT)
        RW_TEXTURE2D(DEBUG_VIEW_POSTPROCESS_BINDING_DEBUG_VIEW_OUTPUT)
      END_PARAMETER()
    };

    class DebugViewWaveformRenderShader : public ManagedShader {
      SHADER_SOURCE(DebugViewWaveformRenderShader, VK_SHADER_STAGE_COMPUTE_BIT, debug_view_waveform_render)

      BEGIN_PARAMETER()
        CONSTANT_BUFFER(DEBUG_VIEW_WAVEFORM_RENDER_BINDING_CONSTANTS_INPUT)
        TEXTURE2D(DEBUG_VIEW_WAVEFORM_RENDER_BINDING_HDR_WAVEFORM_RED_INPUT)
        TEXTURE2D(DEBUG_VIEW_WAVEFORM_RENDER_BINDING_HDR_WAVEFORM_GREEN_INPUT)
        TEXTURE2D(DEBUG_VIEW_WAVEFORM_RENDER_BINDING_HDR_WAVEFORM_BLUE_INPUT)

        RW_TEXTURE2D(DEBUG_VIEW_WAVEFORM_RENDER_BINDING_OUTPUT)
      END_PARAMETER()
    };

    class DebugViewRenderToOutputShader : public ManagedShader {
      SHADER_SOURCE(DebugViewRenderToOutputShader, VK_SHADER_STAGE_COMPUTE_BIT, debug_view_render_to_output)
      
      BEGIN_PARAMETER()
        CONSTANT_BUFFER(DEBUG_VIEW_RENDER_TO_OUTPUT_BINDING_CONSTANTS_INPUT)
        TEXTURE2D(DEBUG_VIEW_RENDER_TO_OUTPUT_BINDING_DEBUG_VIEW_INPUT)

        RW_TEXTURE2D(DEBUG_VIEW_RENDER_TO_OUTPUT_BINDING_RENDER_OUTPUT_INPUT_OUTPUT)
      END_PARAMETER()
    };

  }

  DebugView::DebugView(dxvk::DxvkDevice* device)
    : RtxPass(device)
    , m_vkd(device->vkd())
    , m_device(device)
    , m_lastDebugViewIdx(DEBUG_VIEW_PRIMITIVE_INDEX)
    , m_startTime(std::chrono::system_clock::now()){
    initSettings(device->instance()->config());

    initCompositeDebugViews();
  }

  void DebugView::prewarmShaders(DxvkPipelineManager& pipelineManager) const {
    if (debugViewIdx() == DEBUG_VIEW_DISABLED) {
      return;
    }

    getDebugViewShader();
    DebugViewPostprocessShader::getShader();
    DebugViewWaveformRenderShader::getShader();
    DebugViewRenderToOutputShader::getShader();
  }

  bool DebugView::areDebugViewStatisticsSupported() const {
    return m_device->features().extShaderAtomicFloat.shaderBufferFloat32AtomicAdd;
  }

  void DebugView::initSettings(const dxvk::Config& config) {
    // Note: Set the last debug view index only if the debug view index was specified to be enabled to something (not disabled).
    if (debugViewIdx() != DEBUG_VIEW_DISABLED) {
      m_lastDebugViewIdx = debugViewIdx();
    }

    // Note: Set the last composite debug view index only if the debug view index was specified to be enabled to something (not disabled).
    if (static_cast<CompositeDebugView>(Composite::compositeViewIdx()) != CompositeDebugView::Disabled) {
      m_composite.lastCompositeViewIdx = static_cast<CompositeDebugView>(Composite::compositeViewIdx());
    }

    const uint32_t bufferLength = kMaxFramesInFlight;

    DxvkBufferCreateInfo gpuBufferInfo;
    gpuBufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    gpuBufferInfo.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_TRANSFER_BIT;
    gpuBufferInfo.access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    gpuBufferInfo.size = bufferLength * sizeof(m_outputStatistics);
    m_statisticsBufferGpu = m_device->createBuffer(gpuBufferInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, "Debug View Statistics GPU");

    DxvkBufferCreateInfo statisticsBufferInfo;
    statisticsBufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    statisticsBufferInfo.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
    statisticsBufferInfo.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
    statisticsBufferInfo.size = bufferLength * sizeof(m_outputStatistics);
    m_statisticsBuffer = m_device->createBuffer(statisticsBufferInfo, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, DxvkMemoryStats::Category::RTXBuffer, "Debug View Statistics");

    if (areDebugViewStatisticsSupported()) {
      // Zero init the readback buffer
      vec4* gpuMappedVec4 = reinterpret_cast<vec4*>(m_statisticsBuffer->mapPtr(0));
      for (uint32_t i = 0; i < kMaxFramesInFlight; i++) {
        gpuMappedVec4[i] = vec4(0.f, 0.f, 0.f, 0.f);
      }
    }
  }

  void getDebugViewCombo(std::string searchWord, uint32_t& lastView) {
    // turn search word into lower case
    auto toLowerCase = [](std::string& word) {
      std::transform(word.begin(), word.end(), word.begin(),
                     [](unsigned char c) { return std::tolower(c); });
    };
    toLowerCase(searchWord);
    bool filterWords = searchWord.length() > 0;

    // Hide unmatched options
    std::vector<std::pair<const char* /*name*/, const char* /*tooltip*/>> items;
    items.reserve(debugViewEntries.size());
    int itemIndex = -1;
    for (int i = 0; i < debugViewEntries.size(); i++) {
      if (debugViewEntries[i].key == lastView) {
        itemIndex = items.size();
      }

      if (filterWords) {
        std::string name(debugViewEntries[i].name);
        toLowerCase(name);

        if (debugViewEntries[i].key == lastView || name.find(searchWord) != std::string::npos) {
          items.emplace_back(debugViewEntries[i].name, debugViewEntries[i].tooltip);
        }
      } else {
        items.emplace_back(debugViewEntries[i].name, debugViewEntries[i].tooltip);
      }
    }

    ImGui::Text("Debug Views");

    const int indent = 50;
    ImGui::PushItemWidth(ImGui::GetWindowWidth() - indent);
    ImGui::PushID("Debug Views");
    RemixGui::ListBox("", &itemIndex, items.data(), items.size(), 10);
    ImGui::PopID();
    ImGui::PopItemWidth();

    for (int i = 0; i < debugViewEntries.size(); i++) {
      if (itemIndex != -1 && debugViewEntries[i].name == items[itemIndex].first) {
        lastView = debugViewEntries[i].key;
      }
    }
  }

  void DebugView::processOutputStatistics(
    Rc<RtxContext>& ctx,
    const Resources::RaytracingOutput& rtOutput) {
    
    if (m_showOutputStatistics) {
      const uint32_t frameIdx = ctx->getDevice()->getCurrentFrameId();

      // Read from the oldest element as it is guaranteed to be written out to by the GPU by now
      VkDeviceSize offset = ((frameIdx + 1) % kMaxFramesInFlight) * sizeof(m_outputStatistics);
      vec4* gpuMappedVec4 = reinterpret_cast<vec4*>(m_statisticsBuffer->mapPtr(offset));

      m_outputStatistics = *gpuMappedVec4;
    }

    // Normalize the retrieved values in case the input was supersampled due to resolution mismatch
    // between debug and the resolution of underlying data embedded in it

    Vector4& outputStatistics = reinterpret_cast<Vector4&>(m_outputStatistics);
    NeuralRadianceCache& nrc = ctx->getCommonObjects()->metaNeuralRadianceCache();

    switch (debugViewIdx()) {
      default:
        break;
      case DEBUG_VIEW_NRC_RESOLVE:
        if (m_outputStatisticsMode == DebugViewOutputStatisticsMode::Sum
            && nrc.isUpdateResolveModeActive()) {
          // NRC resolve loads training pixels numerous times for all query pixels,
          // so we need to divide by number of query pixels per training pixel to get the sum
          outputStatistics /=
            static_cast<float>(nrc.getNumQueryPixelsPerTrainingPixel().x * nrc.getNumQueryPixelsPerTrainingPixel().y);
        }
        break;
      case DEBUG_VIEW_NRC_UPDATE_RADIANCE:
      case DEBUG_VIEW_NRC_UPDATE_THROUGHPUT:
      case DEBUG_VIEW_NRC_UPDATE_RADIANCE_MULTIPLIED_BY_THROUGHPUT:
      case DEBUG_VIEW_NRC_UPDATE_NUMBER_OF_BOUNCES:
      case DEBUG_VIEW_NRC_UPDATE_NUMBER_OF_PATH_SEGMENTS:
        [[fallthrough]];
      case DEBUG_VIEW_NRC_UPDATE_NUMBER_OF_INDIRECT_PATH_SEGMENTS:
        outputStatistics *=
          static_cast<float>(nrc.getNumQueryPixelsPerTrainingPixel().x * nrc.getNumQueryPixelsPerTrainingPixel().y);
        break;
    }

    if (m_outputStatisticsMode == DebugViewOutputStatisticsMode::Mean) {
      const VkExtent3D& debugViewExtent = m_debugView.view->imageInfo().extent;
      outputStatistics *=
        1.f / static_cast<float>(debugViewExtent.width * debugViewExtent.height);
    }
  }

  void DebugView::showOutputStatistics() {

    if (areDebugViewStatisticsSupported()) {
      RemixGui::Checkbox("Show Output Statistics", &m_showOutputStatistics);
    }

    if (m_showOutputStatistics) {
      ImGui::Indent();

      RemixGui::Checkbox("Print Output Statistics", &m_printOutputStatistics);
      
      outputStatisticsCombo.getKey(&m_outputStatisticsMode);

      // Fixed-width format prevents UI flickering when values change magnitude between frames
      char statisticsBuf[128];
      snprintf(statisticsBuf, sizeof(statisticsBuf), "RGBA % 12.6f, % 12.6f, % 12.6f, % 12.6f",
        m_outputStatistics.x, m_outputStatistics.y, m_outputStatistics.z, m_outputStatistics.w);
      
      ImGui::TextUnformatted(statisticsBuf);

      if (m_printOutputStatistics) {
        Logger::info(std::string("Debug View Statistics: ") + statisticsBuf);
      }

      ImGui::Unindent();
    }
  }

  bool DebugView::getOverlayOnTopOfRenderOutput() const {
    return overlayOnTopOfRenderOutput();
  }

  const Rc<DxvkImageView>& DebugView::getDebugOutput() {
    return m_debugView.view;
  }

  const Rc<DxvkImageView>& DebugView::getFinalDebugOutput() {
    return static_cast<CompositeDebugView>(m_composite.compositeViewIdx()) != CompositeDebugView::Disabled
      ? m_composite.compositeView.view
      : m_debugView.view;
  }

  const Rc<DxvkImageView>& DebugView::getInstrumentation() {
    return m_instrumentation.view;
  }

  void DebugView::showImguiSettings() {
    // Dealias same widget names from the rest of RTX
    ImGui::PushID("Debug View");

    const ImGuiSliderFlags sliderFlags = ImGuiSliderFlags_AlwaysClamp;

    // Note: Ensure the enable checkbox state matches what the debug index was set to externally (for example when loaded from settings).
    bool enableCompositeDebugView = static_cast<CompositeDebugView>(Composite::compositeViewIdx()) != CompositeDebugView::Disabled;
    bool enableDebugView = debugViewIdx() != DEBUG_VIEW_DISABLED || enableCompositeDebugView;

    // Note: Ensure the last debug view index wasn't incorrectly set to the disabled index somehow.
    assert(m_lastDebugViewIdx != DEBUG_VIEW_DISABLED);
    assert(m_composite.lastCompositeViewIdx != CompositeDebugView::Disabled);

    if (ImGui::Button("Cache Current Image")) {
      m_cacheCurrentImage = true;
    }

    RemixGui::Checkbox("Show Cached Image", &m_showCachedImage);

    bool changed = RemixGui::Checkbox("Enable Debug View", &enableDebugView);
    if (changed) {
      RemixGui::CheckRtxOptionPopups(&debugViewIdxObject());
    }

    if (enableDebugView) {
      // Debug view is required for composite debug views, so put the enablement behind it
      bool compositeChanged = RemixGui::Checkbox("Enable Composite Debug View", &enableCompositeDebugView);
      if (compositeChanged) {
        RemixGui::CheckRtxOptionPopups(&Composite::compositeViewIdxObject());
      }

      if (!enableCompositeDebugView) {
        static char codewordBuf[32] = "";
        ImGui::InputText("Search Debug Views", codewordBuf, IM_ARRAYSIZE(codewordBuf)-1, ImGuiInputTextFlags_EnterReturnsTrue);
        codewordBuf[31] = '\0';
        std::string searchWord(codewordBuf);
        // Note: Write to the last debug view index to prevent from being overridden when disabled and re-enabled.
        getDebugViewCombo(searchWord, m_lastDebugViewIdx);

        if (m_lastDebugViewIdx != debugViewIdx()) {
          m_accumulation.resetNumAccumulatedFrames();  
        }

        debugViewIdx.setDeferred(m_lastDebugViewIdx);
      }
    } else {
      debugViewIdx.setDeferred(DEBUG_VIEW_DISABLED);
      Composite::compositeViewIdx.setDeferred(static_cast<uint32_t>(CompositeDebugView::Disabled));
      enableCompositeDebugView = false;
    }

    if (enableCompositeDebugView) {
      // Note: Write to the last composite debug view index to prevent it from being overridden when disabled and re-enabled.
      compositeDebugViewCombo.getKey(&m_composite.lastCompositeViewIdx);

      Composite::compositeViewIdx.setDeferred(static_cast<uint32_t>(m_composite.lastCompositeViewIdx));
    } else {
      Composite::compositeViewIdx.setDeferred(static_cast<uint32_t>(CompositeDebugView::Disabled));
    }

    showOutputStatistics();

    RemixGui::Checkbox("Accumulation", &Accumulation::enableObject());

    if (Accumulation::enable()) {
      m_accumulation.showImguiSettings(
        Accumulation::numberOfFramesToAccumulateObject(), Accumulation::blendModeObject(), Accumulation::resetOnCameraTransformChangeObject());
    }

    RemixGui::DragFloat4("Debug Knob", (float*)&m_debugKnob, 0.1f, -1000.f, 1000.f, "%.3f", sliderFlags);

    displayTypeCombo.getKey(&displayTypeObject());
    samplerTypeCombo.getKey(&samplerTypeObject());

    RemixGui::Checkbox("Replace Composite Output", &replaceCompositeOutputObject());
    RemixGui::Checkbox("Overlay on top of Rendered Output", &overlayOnTopOfRenderOutputObject());
    if (overlayOnTopOfRenderOutput()) {
      ImGui::Indent();
      RemixGui::DragFloat("Overlay Opacity", &overlayOpacityObject(), 0.01f, 0.f, 1.f, "%.3f", sliderFlags);
      ImGui::Unindent();
    }

    if (ImGui::CollapsingHeader("Display Settings", ImGuiTreeNodeFlags_CollapsingHeader)) {
      ImGui::Indent();

      ImGui::Text("Common:");

      RemixGui::Checkbox("Show First Hit Surface", &showFirstGBufferHitObject());

      // NaN/Inf Colorization

      RemixGui::Checkbox("Color NaN Red/Inf Blue", &m_enableInfNanView);

      if (m_enableInfNanView) {
        RemixGui::InputInt("Color Code Pixel Radius", &m_colorCodeRadius);
      }

      // Input Quantization

      RemixGui::Checkbox("Quantize Input", &enableInputQuantizationObject());

      if (enableInputQuantization()) {
        RemixGui::InputFloat("Inverse Quantization Step Size", &inverseQuantizationStepSizeObject(), 0.1f, 1.0f);
        ImGui::Text("Effective Quantized Step Size: 1.0 / %f", inverseQuantizationStepSize());
      }

      if (displayType() == DebugViewDisplayType::Standard) {
        ImGui::Text("Standard:");

        RemixGui::Checkbox("Alpha Channel", &m_enableAlphaChannel);
        RemixGui::Checkbox("Gamma Correction", &enableGammaCorrectionObject());
        pseudoColorModeCombo.getKey(&pseudoColorModeObject());

        RemixGui::DragFloat("Scale", &m_scale, 0.01f, 0.0f, FLT_MAX, "%.3f", sliderFlags);
        RemixGui::InputFloat("Min Value", &minValueObject(), std::max(0.01f, 0.02f * std::abs(minValue())), std::max(0.1f, 0.1f * std::abs(minValue())));
        RemixGui::InputFloat("Max Value", &maxValueObject(), std::max(0.01f, 0.02f * std::abs(maxValue())), std::max(0.1f, 0.1f * std::abs(maxValue())));

        // Color legend
        if (pseudoColorMode() != PseudoColorMode::Disabled) {
          ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4 { 0.25f, 0.25f, 0.25f, 1.0f });
          ImGui::BeginChildFrame(ImGui::GetID("Pseudo Color Legend"), ImVec2(500, 20), ImGuiWindowFlags_NoScrollbar);
          ImGui::TextColored(ImVec4 { colormap0.x, colormap0.y, colormap0.z, 1.0f }, "%g", minValue());
          ImGui::SameLine();
          ImGui::TextColored(ImVec4 { colormap25.x, colormap25.y, colormap25.z, 1.0f }, "%g", lerp(static_cast<float>(minValue()), static_cast<float>(maxValue()), 0.25));
          ImGui::SameLine();
          ImGui::TextColored(ImVec4 { colormap50.x, colormap50.y, colormap50.z, 1.0f }, "%g", lerp(static_cast<float>(minValue()), static_cast<float>(maxValue()), 0.5));
          ImGui::SameLine();
          ImGui::TextColored(ImVec4 { colormap75.x, colormap75.y, colormap75.z, 1.0f }, "%g", lerp(static_cast<float>(minValue()), static_cast<float>(maxValue()), 0.75));
          ImGui::SameLine();
          ImGui::TextColored(ImVec4 { colormap100.x, colormap100.y, colormap100.z, 1.0f }, "%g", static_cast<float>(maxValue()));
          ImGui::EndChildFrame();
          ImGui::PopStyleColor();
        }
      } else if (displayType() == DebugViewDisplayType::BGRExclusiveColor) {
        ImGui::Text("BGR Exclusive Color:");

        RemixGui::InputFloat("Max Value", &maxValueObject(), std::max(0.01f, 0.02f * std::abs(maxValue())), std::max(0.1f, 0.1f * std::abs(maxValue())));
      } else if (displayType() == DebugViewDisplayType::EV100) {
        ImGui::Text("Exposure Value (EV100):");

        RemixGui::InputInt("Min Value (EV100)", &evMinValueObject());
        RemixGui::InputInt("Max Value (EV100)", &evMaxValueObject());

        // Color legend
        {
          ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4 { 0.25f, 0.25f, 0.25f, 1.0f });
          ImGui::BeginChildFrame(ImGui::GetID("Exposure value legend"), ImVec2(500, 45), ImGuiWindowFlags_NoScrollbar);

          // Note: Somewhat lazy visual indicator to show which colors represent which EV values. A proper labeled gradient would be better,
          // or an actual spot meter that reads back from the GPU, but for now this is fine (should match the colors the GPU produces).
          ImGui::TextColored(ImVec4 { colormap0.x, colormap0.y, colormap0.z, 1.0f }, "%+d.0 EV", evMinValue());
          ImGui::SameLine();
          ImGui::TextColored(ImVec4 { colormap25.x, colormap25.y, colormap25.z, 1.0f }, "%+.2f EV", lerp(static_cast<float>(evMinValue()), static_cast<float>(evMaxValue()), 0.25));
          ImGui::SameLine();
          ImGui::TextColored(ImVec4 { colormap50.x, colormap50.y, colormap50.z, 1.0f }, "%+.1f EV", lerp(static_cast<float>(evMinValue()), static_cast<float>(evMaxValue()), 0.5));
          ImGui::SameLine();
          ImGui::TextColored(ImVec4 { colormap75.x, colormap75.y, colormap75.z, 1.0f }, "%+.2f EV", lerp(static_cast<float>(evMinValue()), static_cast<float>(evMaxValue()), 0.75));
          ImGui::SameLine();
          ImGui::TextColored(ImVec4 { colormap100.x, colormap100.y, colormap100.z, 1.0f }, "%+d.0 EV", evMaxValue());

          auto evToLuminanceValue = [&](float evValue) {
            // Given evValue = log2(luminance * type(100.0f / 12.5f))
            return static_cast<float>(pow(2, evValue) / (100 / 12.5));
          };
          ImGui::TextColored(ImVec4 { colormap0.x, colormap0.y, colormap0.z, 1.0f }, "%g", evToLuminanceValue(static_cast<float>(evMinValue())));
          ImGui::SameLine();
          ImGui::TextColored(ImVec4 { colormap25.x, colormap25.y, colormap25.z, 1.0f }, "%g", evToLuminanceValue(lerp(static_cast<float>(evMinValue()), static_cast<float>(evMaxValue()), 0.25)));
          ImGui::SameLine();
          ImGui::TextColored(ImVec4 { colormap50.x, colormap50.y, colormap50.z, 1.0f }, "%g", evToLuminanceValue(lerp(static_cast<float>(evMinValue()), static_cast<float>(evMaxValue()), 0.5)));
          ImGui::SameLine();
          ImGui::TextColored(ImVec4 { colormap75.x, colormap75.y, colormap75.z, 1.0f }, "%g", evToLuminanceValue(lerp(static_cast<float>(evMinValue()), static_cast<float>(evMaxValue()), 0.75)));
          ImGui::SameLine();
          ImGui::TextColored(ImVec4 { colormap100.x, colormap100.y, colormap100.z, 1.0f }, "%g", evToLuminanceValue(static_cast<float>(evMaxValue())));

          ImGui::EndChildFrame();
          ImGui::PopStyleColor();
        }
      } else if (displayType() == DebugViewDisplayType::HDRWaveform) {
        ImGui::Text("HDR Waveform:");

        RemixGui::Checkbox("Luminance Mode", &m_enableLuminanceMode);

        RemixGui::InputInt("Min Value (Log10)", &m_log10MinValue);
        RemixGui::InputInt("Max Value (Log10)", &m_log10MaxValue);

        m_log10MaxValue = std::max(m_log10MaxValue, m_log10MinValue);

        RemixGui::InputFloat("Histogram Normalization Scale", &m_hdrWaveformHistogramNormalizationScale, 0.02f, 0.1f);

        int hdrWaveformScaleFactor = static_cast<int>(m_hdrWaveformResolutionScaleFactor);
        RemixGui::InputInt("Display Resolution Scale", &hdrWaveformScaleFactor);

        // Note: Clamped to 2 due to maximum texture allocation supporting up to this much.
        m_hdrWaveformResolutionScaleFactor = static_cast<uint32_t>(std::max(hdrWaveformScaleFactor, 2));

        int hdrWaveformPosition[2] = { static_cast<int>(m_hdrWaveformPosition.x),  static_cast<int>(m_hdrWaveformPosition.y) };
        RemixGui::InputInt2("Display Position", hdrWaveformPosition);

        m_hdrWaveformPosition.x = static_cast<uint32_t>(std::max(hdrWaveformPosition[0], 0));
        m_hdrWaveformPosition.y = static_cast<uint32_t>(std::max(hdrWaveformPosition[1], 0));
      }

      ImGui::Unindent();
    }

    RemixGui::Checkbox("Enable GPU Printing On Press CTRL", &gpuPrint.enableObject());

    if (RemixGui::CollapsingHeader("GPU Print")) {
      RemixGui::Checkbox("Use Mouse Position", &gpuPrint.useMousePositionObject());
      if (!gpuPrint.useMousePosition()) {
        RemixGui::DragInt2("Pixel Position", &gpuPrint.pixelIndexObject(), 0.1f, 0, INT32_MAX, "%d", sliderFlags);
      }
    }

    ImGui::PopID();
  }

  void DebugView::createConstantsBuffer() {
    DxvkBufferCreateInfo info;
    info.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
    info.access = VK_ACCESS_TRANSFER_WRITE_BIT;
    info.size = sizeof(DebugViewArgs);
    m_debugViewConstants = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, "Debug View Constants Buffer");
  }

  uint32_t DebugView::getDebugViewIndex() const {
    return debugViewIdx();
  }

  uint32_t DebugView::getCompositeDebugViewIndex() const {
    return m_composite.compositeViewIdx();
  }

  void DebugView::setDebugViewIndex(uint32_t debugViewIndex) {
    debugViewIdx.setDeferred(debugViewIndex);
    if (debugViewIndex != DEBUG_VIEW_DISABLED) {
      m_lastDebugViewIdx = debugViewIndex;
    }
  }


  Rc<DxvkBuffer> DebugView::getDebugViewConstantsBuffer() {
    if (m_debugViewConstants == nullptr) {
      createConstantsBuffer();
    }
    assert(m_debugViewConstants != nullptr);
    return m_debugViewConstants;
  }

  void DebugView::updateCompositeView(Rc<DxvkContext>& ctx) {
    if (static_cast<CompositeDebugView>(Composite::compositeViewIdx()) == CompositeDebugView::Disabled) {
      return;
    }

    // Set active debug view index when composite view is active
    if (static_cast<CompositeDebugView>(Composite::compositeViewIdx()) != CompositeDebugView::Disabled) {

      auto iter = s_compositeDebugViewsMap.find(Composite::compositeViewIdx());
      if (iter == s_compositeDebugViewsMap.end()) {
        ONCE(Logger::err(str::format("[RTX DebugView] Composite view index ", Composite::compositeViewIdx(), " not found")));
        return;
      }

      const std::vector<uint32_t>& debugViewIndices = iter->second.getDebugViewIndices();

      if (!debugViewIndices.empty()) {
        // Set the index for the next frame, since the RtxOption won't be updated until the end of the current frame.
        uint32_t nextFrameIndex = ctx->getDevice()->getCurrentFrameId() + 1;
        debugViewIdx.setDeferred(debugViewIndices[nextFrameIndex % debugViewIndices.size()]);
      } else {
        debugViewIdx.setDeferred(DEBUG_VIEW_DISABLED);
      }
    }
  }

  void DebugView::onFrameBegin(
    Rc<DxvkContext>& ctx,
    const FrameBeginContext& frameBeginCtx) {
    ScopedCpuProfileZone();

    RtxPass::onFrameBegin(ctx, frameBeginCtx);

    if (!isActive()) {
      return;
    }

    // Update composite view
    updateCompositeView(ctx);

    // Accumulation per-frame setup
    {
      RtxContext& rtxCtx = dynamic_cast<RtxContext&>(*ctx.ptr());
      m_accumulation.onFrameBegin(
        rtxCtx, Accumulation::enable(), Accumulation::numberOfFramesToAccumulate(),
        Accumulation::resetOnCameraTransformChange());
    }

    // Clear debug view resources
    {
      VkClearColorValue clearColor;

      if (debugViewIdx() == DEBUG_VIEW_NAN) {
        // Start each pixel with a valid value
        clearColor = { 1.f, 0.f, 0.f, 0.f };
      } else {
        clearColor = { 0.f, 0.f, 0.f, 0.f };
      }

      VkImageSubresourceRange subRange = {};
      subRange.layerCount = 1;
      subRange.levelCount = 1;
      subRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

      ctx->clearColorImage(m_debugView.image, clearColor, subRange);

      if (debugViewIdx() == DEBUG_VIEW_INSTRUMENTATION_THREAD_DIVERGENCE) {
        ctx->clearColorImage(m_instrumentation.image, clearColor, subRange);
      }
    }
  }

  DebugViewArgs DebugView::getCommonDebugViewArgs(
    RtxContext& ctx,
    const Resources::RaytracingOutput& rtOutput,
    DxvkObjects& common) {
    const VkExtent3D debugViewResolution = m_debugView.view->imageInfo().extent;    

    auto currTime = std::chrono::system_clock::now();
    std::chrono::duration<float> elapsedSec = currTime - m_startTime;
    const uint32_t frameIdx = ctx.getDevice()->getCurrentFrameId();

    DebugViewArgs debugViewArgs = {};

    debugViewArgs.debugViewIdx = debugViewIdx();
    debugViewArgs.sparseRenderingArgs = rtOutput.m_raytraceArgs.sparseRenderingArgs;
    debugViewArgs.colorCodeRadius = std::clamp(m_colorCodeRadius, 0, 8);

    debugViewArgs.enableInputQuantization = enableInputQuantization();
    debugViewArgs.quantizationStepSize = 1.0f / inverseQuantizationStepSize();
    debugViewArgs.quantizationInverseStepSize = inverseQuantizationStepSize();
    
    if (s_disableAnimation) {
      debugViewArgs.animationTimeSec = 0;
    } else {
      debugViewArgs.animationTimeSec = elapsedSec.count();
    }

    debugViewArgs.frameIdx = ctx.getDevice()->getCurrentFrameId();

    debugViewArgs.displayType = displayType();
    debugViewArgs.enableInfNanViewFlag = m_enableInfNanView;
    debugViewArgs.debugViewResolution.x = debugViewResolution.width;
    debugViewArgs.debugViewResolution.y = debugViewResolution.height;

    debugViewArgs.debugKnob = m_debugKnob;
    debugViewArgs.camera = rtOutput.m_raytraceArgs.camera;
    debugViewArgs.volumeArgs = rtOutput.m_raytraceArgs.volumeArgs;

    if (displayType() == DebugViewDisplayType::Standard) {
      debugViewArgs.pseudoColorMode = pseudoColorMode();
      debugViewArgs.enableAlphaChannelFlag = m_enableAlphaChannel;
      debugViewArgs.enableGammaCorrectionFlag = enableGammaCorrection();

      debugViewArgs.minValue = minValue();
      debugViewArgs.maxValue = maxValue();
      debugViewArgs.scale = m_scale;
    } else if (displayType() == DebugViewDisplayType::EV100) {
      assert(evMaxValue() >= evMinValue());

      debugViewArgs.evMinValue = evMinValue();
      debugViewArgs.evRange = evMaxValue() - evMinValue();
    } else if (displayType() == DebugViewDisplayType::HDRWaveform) {
      debugViewArgs.enableLuminanceModeFlag = m_enableLuminanceMode;

      assert(m_log10MaxValue >= m_log10MinValue);

      debugViewArgs.log10MinValue = m_log10MinValue;
      debugViewArgs.log10Range = m_log10MaxValue - m_log10MinValue;
      debugViewArgs.hdrWaveformResolution.x = debugViewResolution.width / m_hdrWaveformResolutionScaleFactor;
      debugViewArgs.hdrWaveformResolution.y = debugViewResolution.height / m_hdrWaveformResolutionScaleFactor;
      debugViewArgs.hdrWaveformPosition.x = m_hdrWaveformPosition.x;
      debugViewArgs.hdrWaveformPosition.y = m_hdrWaveformPosition.y;
      debugViewArgs.hdrWaveformResolutionScaleFactor = m_hdrWaveformResolutionScaleFactor;
      debugViewArgs.hdrWaveformHistogramNormalizationScale = m_hdrWaveformHistogramNormalizationScale;
    }

    debugViewArgs.samplerType = samplerType();

    debugViewArgs.isRTXDIConfidenceValid = ctx.getResourceManager().areRtxdiGradientResourcesAllocated() &&
                                           rtOutput.getCurrentRtxdiConfidence().matchesWriteFrameIdx(frameIdx);

    RayPortalManager::SceneData portalData = common.getSceneManager().getRayPortalManager().getRayPortalInfoSceneData();
    debugViewArgs.numActiveRayPortals = portalData.numActiveRayPortals;
    memcpy(&debugViewArgs.rayPortalHitInfos[0], &portalData.rayPortalHitInfos, sizeof(portalData.rayPortalHitInfos));
    memcpy(&debugViewArgs.rayPortalHitInfos[maxRayPortalCount], &portalData.previousRayPortalHitInfos, sizeof(portalData.previousRayPortalHitInfos));


    // Todo: Add cases for secondary denoiser.
    if (RtxOptions::denoiseDirectAndIndirectLightingSeparately()) {
      switch (debugViewIdx()) {
      case DEBUG_VIEW_DENOISED_PRIMARY_DIRECT_DIFFUSE_RADIANCE:
      case DEBUG_VIEW_DENOISED_PRIMARY_DIRECT_SPECULAR_RADIANCE:
      case DEBUG_VIEW_DENOISED_PRIMARY_DIRECT_DIFFUSE_HIT_T:
      case DEBUG_VIEW_DENOISED_PRIMARY_DIRECT_SPECULAR_HIT_T:
        debugViewArgs.nrd = common.metaPrimaryDirectLightDenoiser().getNrdArgs();
        break;
      case DEBUG_VIEW_DENOISED_PRIMARY_INDIRECT_DIFFUSE_RADIANCE:
      case DEBUG_VIEW_DENOISED_PRIMARY_INDIRECT_SPECULAR_RADIANCE:
      case DEBUG_VIEW_DENOISED_PRIMARY_INDIRECT_DIFFUSE_HIT_T:
      case DEBUG_VIEW_DENOISED_PRIMARY_INDIRECT_SPECULAR_HIT_T:
        debugViewArgs.nrd = common.metaPrimaryIndirectLightDenoiser().getNrdArgs();
        break;
      default: break;
      }
    } else {
      debugViewArgs.nrd = common.metaPrimaryCombinedLightDenoiser().getNrdArgs();
    }

    // Fill in accumulation args
    m_accumulation.initAccumulationArgs(Accumulation::blendMode(), debugViewArgs.accumulationArgs);

    debugViewArgs.writeToCompositeOutput = shouldRunDispatchPostCompositePass();

    // Statistics params
    debugViewArgs.calculateStatistics = m_showOutputStatistics;
    debugViewArgs.statisticsMode = m_outputStatisticsMode;
    debugViewArgs.rcpNumOutputPixels = 1.f /
      (debugViewArgs.debugViewResolution.x * debugViewArgs.debugViewResolution.y);

    debugViewArgs.nrcArgs = rtOutput.m_raytraceArgs.nrcArgs;
    debugViewArgs.sharcArgs = rtOutput.m_raytraceArgs.sharcArgs;

    debugViewArgs.overlayOnTopOfRenderOutput = overlayOnTopOfRenderOutput();
    debugViewArgs.overlayOpacity = std::clamp(overlayOpacity(), 0.f, 1.f);

    const VkExtent3D renderToOutputExtent =
      debugViewArgs.writeToCompositeOutput
      ? rtOutput.m_downscaled.compositeOutput.imageInfo().extent
      : rtOutput.m_finalOutput.imageInfo().extent;

    debugViewArgs.renderToOutputResolution = uvec2 { renderToOutputExtent.width, renderToOutputExtent.height };
    debugViewArgs.renderToOutputToDebugViewResolution = vec2 {
      debugViewArgs.debugViewResolution.x / static_cast<float>(debugViewArgs.renderToOutputResolution.x),
      debugViewArgs.debugViewResolution.y / static_cast<float>(debugViewArgs.renderToOutputResolution.y)
    };
    return debugViewArgs;
  }

  bool DebugView::shouldRunDispatchPostCompositePass() const {
    return replaceCompositeOutput() || (debugViewIdx() == DEBUG_VIEW_DISABLED && RtxOptions::useDenoiserReferenceMode());
  }

  Rc<DxvkShader> DebugView::getDebugViewShader() const {
    const bool areOptionalExtensionsSupported = m_device->extensions().extShaderAtomicFloat;

    if (areOptionalExtensionsSupported) {
      return GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, DebugViewShader, debug_view_using_optional_extensions);
    } else {
      return GET_SHADER_VARIANT(VK_SHADER_STAGE_COMPUTE_BIT, DebugViewShader, debug_view);
    }
  }

  // Input: m_debugView
  // Output: m_accumulatedFrameDebugView
  void DebugView::dispatchDebugViewInternal(
    Rc<RtxContext> ctx,
    Rc<DxvkSampler> nearestSampler,
    Rc<DxvkSampler> linearSampler,
    DebugViewArgs& debugViewArgs,
    Rc<DxvkBuffer>& debugViewConstantBuffer,
    const Resources::RaytracingOutput& rtOutput,
    DxvkObjects& common) {
    ScopedGpuProfileZone(ctx, "Debug View");

    // Process output statistics now before we schedule a debug view dispatch that updates them.
    // We also do it here since it needs access to the rtOutput
    processOutputStatistics(ctx, rtOutput);

    // Inputs 

    ctx->bindResourceBuffer(DEBUG_VIEW_BINDING_CONSTANTS_INPUT, DxvkBufferSlice(debugViewConstantBuffer, 0, debugViewConstantBuffer->info().size));

    const RtxGlobalVolumetrics& globalVolumetrics = ctx->getCommonObjects()->metaGlobalVolumetrics();
    ctx->bindResourceView(DEBUG_VIEW_BINDING_DENOISED_PRIMARY_DIRECT_DIFFUSE_RADIANCE_HIT_T_INPUT, rtOutput.m_downscaled.primaryDirectDiffuseRadiance.view(Resources::AccessType::Read), nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_DENOISED_PRIMARY_DIRECT_SPECULAR_RADIANCE_HIT_T_INPUT, rtOutput.m_downscaled.primaryDirectSpecularRadiance.view(Resources::AccessType::Read), nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_DENOISED_SECONDARY_COMBINED_DIFFUSE_RADIANCE_HIT_T_INPUT, rtOutput.m_downscaled.secondaryCombinedDiffuseRadiance.view(Resources::AccessType::Read), nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_DENOISED_SECONDARY_COMBINED_SPECULAR_RADIANCE_HIT_T_INPUT, rtOutput.m_downscaled.secondaryCombinedSpecularRadiance.view(Resources::AccessType::Read), nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_SHARED_FLAGS_INPUT, rtOutput.m_downscaled.sharedFlags.view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_PRIMARY_LINEAR_VIEW_Z_INPUT, rtOutput.m_downscaled.primaryLinearViewZ.view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_PRIMARY_VIRTUAL_WORLD_SHADING_NORMAL_PERCEPTUAL_ROUGHNESS_INPUT, rtOutput.m_downscaled.primaryVirtualWorldShadingNormalPerceptualRoughness.view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_PRIMARY_SCREEN_SPACE_MOTION_VECTOR_INPUT, rtOutput.m_downscaled.primaryScreenSpaceMotionVector.view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_RTXDI_CONFIDENCE_INPUT,
      ctx->getResourceManager().areRtxdiGradientResourcesAllocated()
        ? rtOutput.getCurrentRtxdiConfidence().view(Resources::AccessType::Read, debugViewArgs.isRTXDIConfidenceValid)
        : nullptr, nullptr);
    Rc<DxvkImageView> renderOutput =
      shouldRunDispatchPostCompositePass()
      ? rtOutput.m_downscaled.compositeOutput.view(Resources::AccessType::Read)
      : rtOutput.m_finalOutput.view(Resources::AccessType::Read);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_RENDER_OUTPUT_INPUT, renderOutput, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_INSTRUMENTATION_INPUT, m_instrumentation.view, nullptr);
    
    const ReplacementMaterialTextureType::Enum terrainTextureType = static_cast<ReplacementMaterialTextureType::Enum>(
      clamp<uint32_t>(static_cast<uint32_t>(m_debugKnob.x),
                      ReplacementMaterialTextureType::AlbedoOpacity,
                      ReplacementMaterialTextureType::Count - 1));
    Resources::Resource terrain = common.getSceneManager().getTerrainBaker().getTerrainTexture(terrainTextureType);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_TERRAIN_INPUT, terrain.view, nullptr);

    ctx->bindResourceView(DEBUG_VIEW_BINDING_VOLUME_RESERVOIRS_INPUT, globalVolumetrics.getPreviousVolumeReservoirs().view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_VOLUME_AGE_INPUT, globalVolumetrics.getCurrentVolumeAccumulatedRadianceAge().view, nullptr);
    ctx->bindResourceSampler(DEBUG_VIEW_BINDING_VOLUME_AGE_INPUT, linearSampler);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_VOLUME_RADIANCE_Y_INPUT, globalVolumetrics.getCurrentVolumeAccumulatedRadianceY().view, nullptr);
    ctx->bindResourceSampler(DEBUG_VIEW_BINDING_VOLUME_RADIANCE_Y_INPUT, linearSampler);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_VOLUME_RADIANCE_COCG_INPUT, globalVolumetrics.getCurrentVolumeAccumulatedRadianceCoCg().view, nullptr);
    ctx->bindResourceSampler(DEBUG_VIEW_BINDING_VOLUME_RADIANCE_COCG_INPUT, linearSampler);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_VALUE_NOISE_SAMPLER, common.getResources().getValueNoiseLut(ctx), nullptr);
    Rc<DxvkSampler> valueNoiseSampler = common.getResources().getSampler(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    ctx->bindResourceSampler(DEBUG_VIEW_BINDING_VALUE_NOISE_SAMPLER, valueNoiseSampler);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_BLUE_NOISE_TEXTURE, common.getResources().getBlueNoiseTexture(ctx), nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_DEBUG_VIEW_INPUT, m_debugView.view, nullptr);

    // NRD Validation Layer bindings
    {
      DxvkDenoise& denoiser0 = RtxOptions::denoiseDirectAndIndirectLightingSeparately() 
        ? ctx->getCommonObjects()->metaPrimaryDirectLightDenoiser() 
        : ctx->getCommonObjects()->metaPrimaryCombinedLightDenoiser();
      DxvkDenoise& denoiser1 = ctx->getCommonObjects()->metaPrimaryIndirectLightDenoiser();
      DxvkDenoise& denoiser2 = ctx->getCommonObjects()->metaSecondaryCombinedLightDenoiser();

      switch (debugViewIdx()) {
      case DEBUG_VIEW_NRD_INSTANCE_0_VALIDATION_LAYER:
        ctx->bindResourceView(DEBUG_VIEW_BINDING_NRD_VALIDATION_LAYER_INPUT, denoiser0.getNrdContext().getValidationTexture().view, nullptr);
        break;
      case DEBUG_VIEW_NRD_INSTANCE_1_VALIDATION_LAYER:
        ctx->bindResourceView(DEBUG_VIEW_BINDING_NRD_VALIDATION_LAYER_INPUT, denoiser1.getNrdContext().getValidationTexture().view, nullptr);
        break;
      case DEBUG_VIEW_NRD_INSTANCE_2_VALIDATION_LAYER:
        ctx->bindResourceView(DEBUG_VIEW_BINDING_NRD_VALIDATION_LAYER_INPUT, denoiser2.getNrdContext().getValidationTexture().view, nullptr);
        break;
      default:
        ctx->bindResourceView(DEBUG_VIEW_BINDING_NRD_VALIDATION_LAYER_INPUT, m_debugView.view, nullptr);
        break;
      }
    }
    
    const uint32_t frameIdx = ctx->getDevice()->getCurrentFrameId();
    
    ctx->bindResourceView(DEBUG_VIEW_BINDING_COMPOSITE_INPUT, rtOutput.m_downscaled.compositeOutput.view(Resources::AccessType::Read), nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_ALTERNATE_DISOCCLUSION_THRESHOLD_INPUT, rtOutput.m_downscaled.primaryDisocclusionThresholdMix.view, nullptr);

    ctx->bindResourceView(DEBUG_VIEW_BINDING_PREV_WORLD_POSITION_INPUT,
                           rtOutput.getPreviousPrimaryWorldPositionWorldTriangleNormal().view(Resources::AccessType::Read,
                                                                                              rtOutput.getPreviousPrimaryWorldPositionWorldTriangleNormal().matchesWriteFrameIdx(frameIdx - 1)), nullptr);

    ctx->bindResourceView(DEBUG_VIEW_BINDING_SHARED_TERMINATOR_FIX_INPUT, rtOutput.getCurrentSharedTerminatorFix().view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_SPARSE_COMPACTED_PIXEL_INDICES_INPUT, rtOutput.m_sparseRenderingCompactedPixelIndices.view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_SPARSE_TILE_ACTIVE_COUNTS_INPUT, rtOutput.m_sparseRenderingTileActiveCounts.view, nullptr);
    // The temporal variance map is updated after DLSS-RR and only in Importance mode.
    ctx->bindResourceView(DEBUG_VIEW_BINDING_SPARSE_TEMPORAL_VARIANCE_AND_AVERAGE_INPUT, rtOutput.getCurrentSparseRenderingVarianceAndAverage().view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_SPARSE_IMPORTANCE_INPUT, rtOutput.getSparseRenderingRateImportance().view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_SPARSE_SIGNAL_IMPORTANCE_INPUT, rtOutput.m_sparseRenderingSignalImportance.view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_SPARSE_DISOCCLUSION_INPUT, rtOutput.m_sparseRenderingDisocclusion.view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_SPARSE_DISOCCLUSION_DENSE_INPUT, rtOutput.m_sparseRenderingDisocclusionDense.view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_SPARSE_SHADOW_EDGE_INPUT, rtOutput.m_sparseRenderingShadowEdge.view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_BINDING_SPARSE_SHADOW_EDGE_IMPORTANCE_INPUT, rtOutput.m_sparseRenderingShadowEdgeImportance.view, nullptr);

    // Inputs / Outputs

    ctx->bindResourceView(DEBUG_VIEW_BINDING_ACCUMULATED_DEBUG_VIEW_INPUT_OUTPUT, m_accumulatedFrameDebugView.view, nullptr);

    // Outputs

    VkDeviceSize statisticsBufferOffset = (frameIdx % kMaxFramesInFlight) * sizeof(m_outputStatistics);
    ctx->clearBuffer(m_statisticsBufferGpu, statisticsBufferOffset, sizeof(m_outputStatistics), 0);
    ctx->bindResourceBuffer(DEBUG_VIEW_BINDING_STATISTICS_BUFFER_OUTPUT, DxvkBufferSlice(m_statisticsBufferGpu, statisticsBufferOffset, sizeof(m_outputStatistics)));

    // Samplers

    ctx->bindResourceSampler(DEBUG_VIEW_BINDING_NEAREST_SAMPLER, nearestSampler);
    ctx->bindResourceSampler(DEBUG_VIEW_BINDING_LINEAR_SAMPLER, linearSampler);

    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, getDebugViewShader());

    const VkExtent3D outputExtent = VkExtent3D { debugViewArgs.debugViewResolution.x, debugViewArgs.debugViewResolution.y, 1 };
    const VkExtent3D workgroups = util::computeBlockCount(outputExtent, VkExtent3D { DEBUG_VIEW_THREAD_GROUP_SIZE_WIDTH, DEBUG_VIEW_THREAD_GROUP_SIZE_HEIGHT, 1 });
    ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);

    ctx->copyBuffer(m_statisticsBuffer, statisticsBufferOffset, m_statisticsBufferGpu, statisticsBufferOffset, sizeof(m_outputStatistics));

    // Dispatch postprocess pass
    dispatchPostprocess(ctx, debugViewArgs, debugViewConstantBuffer, rtOutput);
  }

  // Input: m_accumulatedFrameDebugView
  // Output: m_debugView
  void DebugView::dispatchPostprocess(
    Rc<RtxContext> ctx,
    DebugViewArgs& debugViewArgs,
    Rc<DxvkBuffer>& debugViewConstantBuffer,
    const Resources::RaytracingOutput& rtOutput) {
    ScopedGpuProfileZone(ctx, "Debug View Postprocess");

    // Inputs 

    ctx->bindResourceBuffer(DEBUG_VIEW_POSTPROCESS_BINDING_CONSTANTS_INPUT, DxvkBufferSlice(debugViewConstantBuffer, 0, debugViewConstantBuffer->info().size));

    ctx->bindResourceView(DEBUG_VIEW_POSTPROCESS_BINDING_DEBUG_VIEW_INPUT, m_accumulatedFrameDebugView.view, nullptr);

    // Outputs

    ctx->bindResourceView(DEBUG_VIEW_POSTPROCESS_BINDING_HDR_WAVEFORM_RED_OUTPUT, m_hdrWaveformRed.view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_POSTPROCESS_BINDING_HDR_WAVEFORM_GREEN_OUTPUT, m_hdrWaveformGreen.view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_POSTPROCESS_BINDING_HDR_WAVEFORM_BLUE_OUTPUT, m_hdrWaveformBlue.view, nullptr);
    ctx->bindResourceView(DEBUG_VIEW_POSTPROCESS_BINDING_DEBUG_VIEW_OUTPUT, m_debugView.view, nullptr);

    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, DebugViewPostprocessShader::getShader());

    const VkExtent3D outputExtent = VkExtent3D { debugViewArgs.debugViewResolution.x, debugViewArgs.debugViewResolution.y, 1 };
    const VkExtent3D workgroups = util::computeBlockCount(outputExtent, VkExtent3D { 16, 8, 1 });
    ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
  }

  // Input: m_debugView
  // Output: rtOutput.m_downscaled.compositeOutput or rtOutput.m_finalOutput
  void DebugView::dispatchRenderToOutput(
    Rc<RtxContext> ctx,
    DebugViewArgs& debugViewArgs,
    Rc<DxvkBuffer>& debugViewConstantBuffer,
    const Resources::RaytracingOutput& rtOutput) {
    ScopedGpuProfileZone(ctx, "Debug View Render to Output");

    const Resources::AliasedResource& renderOutput = 
      debugViewArgs.writeToCompositeOutput
      ? rtOutput.m_downscaled.compositeOutput
      : rtOutput.m_finalOutput;

    // Inputs 

    ctx->bindResourceBuffer(DEBUG_VIEW_RENDER_TO_OUTPUT_BINDING_CONSTANTS_INPUT, DxvkBufferSlice(debugViewConstantBuffer, 0, debugViewConstantBuffer->info().size));

    ctx->bindResourceView(DEBUG_VIEW_RENDER_TO_OUTPUT_BINDING_DEBUG_VIEW_INPUT, m_debugView.view, nullptr);

    // Inputs / Outputs

    ctx->bindResourceView(DEBUG_VIEW_RENDER_TO_OUTPUT_BINDING_RENDER_OUTPUT_INPUT_OUTPUT, renderOutput.view(Resources::AccessType::ReadWrite), nullptr);

    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, DebugViewRenderToOutputShader::getShader());

    const VkExtent3D outputExtent = renderOutput.imageInfo().extent;
    const VkExtent3D workgroups = util::computeBlockCount(outputExtent, VkExtent3D { 16, 8, 1 });
    ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
  }

  // Output: rtOutput.m_finalOutput
  void DebugView::dispatch(
    Rc<RtxContext> ctx,
    Rc<DxvkSampler> nearestSampler,
    Rc<DxvkSampler> linearSampler,
    Rc<DxvkImage>& outputImage,
    const Resources::RaytracingOutput& rtOutput,
    DxvkObjects& common) {

    if (m_showCachedImage) {
      if (m_cachedImage.image.ptr()) {
        outputImage = m_cachedImage.image;
      }
    } else if (debugViewIdx() != DEBUG_VIEW_DISABLED &&
               !shouldRunDispatchPostCompositePass()) {
      // Dispatch a debug view pass

      DebugViewArgs&& debugViewArgs = getCommonDebugViewArgs(*ctx.ptr(), rtOutput, common);

      Rc<DxvkBuffer> cb = getDebugViewConstantsBuffer();
      ctx->writeToBuffer(cb, 0, sizeof(DebugViewArgs), &debugViewArgs);
      ctx->getCommandList()->trackResource<DxvkAccess::Read>(cb);

      // Clear HDR Waveform textures when in use before they are accumulated into
      if (displayType() == DebugViewDisplayType::HDRWaveform) {
        VkClearColorValue clearColor;
        clearColor.uint32[0] = clearColor.uint32[1] = clearColor.uint32[2] = clearColor.uint32[3] = 0;

        VkImageSubresourceRange subRange = {};
        subRange.layerCount = 1;
        subRange.levelCount = 1;
        subRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

        ctx->clearColorImage(m_hdrWaveformRed.image, clearColor, subRange);
        ctx->clearColorImage(m_hdrWaveformGreen.image, clearColor, subRange);
        ctx->clearColorImage(m_hdrWaveformBlue.image, clearColor, subRange);
      }

      // Dispatch Debug View 
      dispatchDebugViewInternal(ctx, nearestSampler, linearSampler, debugViewArgs, cb, rtOutput, common);
      
      // Display HDR Waveform
      if (displayType() == DebugViewDisplayType::HDRWaveform) {
        ScopedGpuProfileZone(ctx, "HDR Waveform Render");

        // Inputs

        ctx->bindResourceBuffer(DEBUG_VIEW_WAVEFORM_RENDER_BINDING_CONSTANTS_INPUT, DxvkBufferSlice(cb, 0, cb->info().size));
        ctx->bindResourceView(DEBUG_VIEW_WAVEFORM_RENDER_BINDING_HDR_WAVEFORM_RED_INPUT, m_hdrWaveformRed.view, nullptr);
        ctx->bindResourceView(DEBUG_VIEW_WAVEFORM_RENDER_BINDING_HDR_WAVEFORM_GREEN_INPUT, m_hdrWaveformGreen.view, nullptr);
        ctx->bindResourceView(DEBUG_VIEW_WAVEFORM_RENDER_BINDING_HDR_WAVEFORM_BLUE_INPUT, m_hdrWaveformBlue.view, nullptr);

        // Outputs

        ctx->bindResourceView(DEBUG_VIEW_WAVEFORM_RENDER_BINDING_OUTPUT, m_debugView.view, nullptr);

        ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, DebugViewWaveformRenderShader::getShader());

        VkExtent3D waveformResolution = VkExtent3D {
          debugViewArgs.debugViewResolution.x,
          debugViewArgs.debugViewResolution.y,
          1 };

        waveformResolution.width /= m_hdrWaveformResolutionScaleFactor;
        waveformResolution.height /= m_hdrWaveformResolutionScaleFactor;

        VkExtent3D workgroups = util::computeBlockCount(waveformResolution, VkExtent3D { 16, 8, 1 });
        ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
      }

      // Write debugView into output image
      dispatchRenderToOutput(ctx, debugViewArgs, cb, rtOutput);

      // Generate a composite image
      generateCompositeImage(ctx, outputImage);
    }

    // Cache current output image
    if (m_cacheCurrentImage) {
      Rc<DxvkImage> srcImage = rtOutput.m_finalOutput.resource(Resources::AccessType::Read).image;

      if (!m_cachedImage.image.ptr() ||
          m_cachedImage.image->info().extent.width != srcImage->info().extent.width ||
          m_cachedImage.image->info().extent.height != srcImage->info().extent.height ||
          m_cachedImage.image->info().format != srcImage->info().format) {
        Rc<DxvkContext> dxvkContext = ctx;
        m_cachedImage = Resources::createImageResource(dxvkContext, "debug view cache", srcImage->info().extent, srcImage->info().format);
      }

      const VkImageSubresourceLayers srcSubresourceLayers = { srcImage->formatInfo()->aspectMask, 0, 0, 1 };
      const VkImageSubresourceLayers dstSubresourceLayers = { m_cachedImage.image->formatInfo()->aspectMask, 0, 0, 1 };

      ctx->copyImage(
        m_cachedImage.image, dstSubresourceLayers, VkOffset3D { 0, 0, 0 },
        srcImage, srcSubresourceLayers, VkOffset3D { 0, 0, 0 },
        srcImage->info().extent);

      m_cacheCurrentImage = false;
    }

    // End frame from Debug View's perspective
    m_accumulation.onFrameEnd();
  }

  void DebugView::dispatchAfterCompositionPass(
    Rc<RtxContext> ctx,
    Rc<DxvkSampler> nearestSampler,
    Rc<DxvkSampler> linearSampler,
    const Resources::RaytracingOutput& rtOutput,
    DxvkObjects& common) {

    if (!shouldRunDispatchPostCompositePass()) {
      return;
    }

    DebugViewArgs&& debugViewArgs = getCommonDebugViewArgs(*ctx.ptr(), rtOutput, common);

    if (RtxOptions::useDenoiserReferenceMode() && debugViewArgs.debugViewIdx == DEBUG_VIEW_DISABLED) {
      debugViewArgs.debugViewIdx = DEBUG_VIEW_COMPOSITE_OUTPUT;
    }

    Rc<DxvkBuffer> cb = getDebugViewConstantsBuffer();
    ctx->writeToBuffer(cb, 0, sizeof(DebugViewArgs), &debugViewArgs);
    ctx->getCommandList()->trackResource<DxvkAccess::Read>(cb);

    // Dispatch Debug View 
    dispatchDebugViewInternal(ctx, nearestSampler, linearSampler, debugViewArgs, cb, rtOutput, common);

    // Write debugView into output image
    dispatchRenderToOutput(ctx, debugViewArgs, cb, rtOutput);

    Rc<DxvkImage> outputImage = rtOutput.m_downscaled.compositeOutput.resource(Resources::AccessType::Read).image;
    generateCompositeImage(ctx, outputImage);

    // Output image needs to be the one of the compositeOutput, so blit the debug view's composite into it
    if (outputImage.ptr() != rtOutput.m_downscaled.compositeOutput.resource(Resources::AccessType::Read).image.ptr()) {
      RtxContext::blitImageHelper(ctx, outputImage, rtOutput.m_downscaled.compositeOutput.resource(Resources::AccessType::Write).image, VkFilter::VK_FILTER_NEAREST);
    }
  }

  // Input: m_debugView
  // Output: outputImage
  void DebugView::generateCompositeImage(Rc<DxvkContext> ctx,
                                         Rc<DxvkImage>& outputImage) {
    static CompositeDebugView sCompositeIdxUsedPreviousFrame = CompositeDebugView::Disabled;

    // Blit the debug view image into the composite image 
    if (static_cast<CompositeDebugView>(Composite::compositeViewIdx()) != CompositeDebugView::Disabled) {

      // Ensure composite resource is valid
      if (!m_composite.compositeView.image.ptr() ||
            m_composite.compositeView.image->info().extent.width != outputImage->info().extent.width ||
            m_composite.compositeView.image->info().extent.height != outputImage->info().extent.height ||
            m_composite.compositeView.image->info().format != outputImage->info().format) {
        m_composite.compositeView = Resources::createImageResource(ctx, "composite debug view", outputImage->info().extent, outputImage->info().format);
      }

      // Lookup src & dest image properties
      DxvkImageCreateInfo srcDesc = outputImage->info();
      DxvkImageCreateInfo dstDesc = m_composite.compositeView.image->info();
      const VkExtent3D& srcExtent = srcDesc.extent;
      const VkExtent3D& dstExtent = dstDesc.extent;
      const VkImageSubresourceLayers srcSubresourceLayers = { imageFormatInfo(srcDesc.format)->aspectMask, 0, 0, 1 };
      const VkImageSubresourceLayers dstSubresourceLayers = { imageFormatInfo(dstDesc.format)->aspectMask, 0, 0, 1 };

      auto iter = s_compositeDebugViewsMap.find(Composite::compositeViewIdx());
      if (iter == s_compositeDebugViewsMap.end()) {
        ONCE(Logger::err(str::format("[RTX DebugView] Composite view index ", Composite::compositeViewIdx(), " not found")));
        return;
      }

      CompositeDebugViewClass& compositeView = iter->second;

      // Calculate composite grid dimensions & current grid index 
      const uint32_t numImages = compositeView.getDebugViewIndices().size();
      uvec2 compositeGridDims;
      // Take the min so that if there isn't enough debug views to show they are shown larger
      compositeGridDims.x = std::min(compositeView.getNumColumns(), numImages);
      compositeGridDims.y = static_cast<uint32_t>(ceilf(static_cast<float>(numImages) / compositeGridDims.x));

      uint32_t frameIndex = ctx->getDevice()->getCurrentFrameId();
      uint32_t compositeIndex = frameIndex % compositeView.getDebugViewIndices().size();
      uvec2 compositeGridIndex;
      compositeGridIndex.y = compositeIndex / compositeGridDims.x;
      compositeGridIndex.x = compositeIndex - compositeGridIndex.y * compositeGridDims.x;

      VkExtent2D gridICellImageDims = {
        dstExtent.width / compositeGridDims.x,
        dstExtent.height / compositeGridDims.y
      };

      // Blit region extents
      VkImageBlit region = {};
      region.srcSubresource = srcSubresourceLayers;
      region.srcOffsets[0] = VkOffset3D { 0,0,0 };
      region.srcOffsets[1] = VkOffset3D { int32_t(srcExtent.width), int32_t(srcExtent.height), int32_t(srcExtent.depth) };
      region.dstSubresource = dstSubresourceLayers;
      region.dstOffsets[0] = {
        int32_t(compositeGridIndex.x * gridICellImageDims.width),
        int32_t(compositeGridIndex.y * gridICellImageDims.height),
        0 };
      region.dstOffsets[1] = {
        int32_t(region.dstOffsets[0].x + gridICellImageDims.width),
        int32_t(region.dstOffsets[0].y + gridICellImageDims.height),
        int32_t(dstExtent.depth) };

      // Clear the composite on first use for a given composite view type
      if (static_cast<CompositeDebugView>(Composite::compositeViewIdx()) != sCompositeIdxUsedPreviousFrame) {
        VkClearColorValue clearColor = { 0.f, 0.f, 0.f, 0.f };

        VkImageSubresourceRange subRange = {};
        subRange.layerCount = 1;
        subRange.levelCount = 1;
        subRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

        ctx->clearColorImage(m_composite.compositeView.image, clearColor, subRange);
      }

      VkComponentMapping identityMap = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };

      // Blit debug view image to the composite image
      // Using nearest filter as linear interpolation may produce invalid values for some debug view data (i.e. geometry hash)
      ctx->blitImage(m_composite.compositeView.image, identityMap, outputImage, identityMap, region, VK_FILTER_NEAREST);

      // Set the generated composite image as the output image
      outputImage = m_composite.compositeView.image;

    } else if (m_composite.compositeView.image.ptr()) {
      // Composite view is not used, release the resource
      m_composite.compositeView.reset();
    }

    sCompositeIdxUsedPreviousFrame = static_cast<CompositeDebugView>(Composite::compositeViewIdx());
  }

  void DebugView::createDownscaledResource(Rc<DxvkContext>& ctx, const VkExtent3D& downscaledExtent) {
    // Debug
    m_debugView = Resources::createImageResource(ctx, "debug view", downscaledExtent, VK_FORMAT_R32G32B32A32_SFLOAT);
    m_accumulatedFrameDebugView = Resources::createImageResource(ctx, "accumulated frame debug view", downscaledExtent, VK_FORMAT_R32G32B32A32_SFLOAT);
    
    // Note: Only allocate half resolution for HDR waveform buffers, this is the default view size
    // and while it is wasteful if the resolution scale is higher, this is probably fine.
    m_hdrWaveformRed = Resources::createImageResource(ctx, "debug hdr waveform red", { (downscaledExtent.width + 2) / 2, (downscaledExtent.height + 2) / 2, 1 }, VK_FORMAT_R32_UINT);
    m_hdrWaveformBlue = Resources::createImageResource(ctx, "debug hdr waveform green", { (downscaledExtent.width + 2) / 2, (downscaledExtent.height + 2) / 2, 1 }, VK_FORMAT_R32_UINT);
    m_hdrWaveformGreen = Resources::createImageResource(ctx, "debug hdr waveform blue", { (downscaledExtent.width + 2) / 2, (downscaledExtent.height + 2) / 2, 1 }, VK_FORMAT_R32_UINT);

    // Instrumentation
    m_instrumentation = Resources::createImageResource(ctx, "debug instrumentation", downscaledExtent, VK_FORMAT_R32_UINT);

    m_accumulation.resetNumAccumulatedFrames();
  }

  void DebugView::releaseDownscaledResource() {
    m_debugView.reset();
    m_accumulatedFrameDebugView.reset();
    m_hdrWaveformRed.reset();
    m_hdrWaveformBlue.reset();
    m_hdrWaveformGreen.reset();
    m_instrumentation.reset();
  }

  bool DebugView::isEnabled() const {
    return debugViewIdx() != DEBUG_VIEW_DISABLED || 
      static_cast<CompositeDebugView>(m_composite.compositeViewIdx()) != CompositeDebugView::Disabled ||
      m_showCachedImage || m_cacheCurrentImage ||
      RtxOptions::useDenoiserReferenceMode();
  }

  void DebugView::maxValueOnChange(DxvkDevice* device) {
    // If the max value is negative, we want the min value to be further away from 0 than the max value
    const float factor = maxValue() > 0 ? 0.99999f : 1.00001f;
    minValueObject().setMaxValue(maxValue() * factor);
  }

  void DebugView::minValueOnChange(DxvkDevice* device) {
    // If the min value is negative, we want the max value to be closer to 0 than the min value
    const float factor = minValue() > 0 ? 1.00001f : 0.99999f;
    maxValueObject().setMinValue(minValue() * factor);
  }

  void DebugView::evMinValueOnChange(DxvkDevice* device) {
    // Adjust valid range on evMax to prevent inverted values
    evMaxValueObject().setMinValue(evMinValue());
  }

  void DebugView::evMaxValueOnChange(DxvkDevice* device) {
    // Adjust valid range on evMin to prevent inverted values
    evMinValueObject().setMaxValue(evMaxValue());
  } 
} // namespace dxvk
