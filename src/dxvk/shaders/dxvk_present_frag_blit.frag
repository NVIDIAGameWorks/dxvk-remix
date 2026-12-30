#version 450
// NV-DXVK start: Shared HDR presentation encoding
#extension GL_GOOGLE_include_directive: require
// NV-DXVK end

layout(constant_id = 1) const bool s_gamma_bound = true;

layout(binding = 0) uniform sampler2D s_image;
layout(binding = 1) uniform sampler1D s_gamma;

layout(location = 0) in  vec2 i_coord;
layout(location = 0) out vec4 o_color;

layout(push_constant)
uniform present_info_t {
  ivec2 src_offset;
  uvec2 src_extent;
  // NV-DXVK start: HDR output
  uint  outputMode;
  float paper_white_nits;
  // NV-DXVK end
};

// NV-DXVK start: HDR output
#include "dxvk_present_hdr.h"
// NV-DXVK end

void main() {
  vec2 coord = vec2(src_offset) + vec2(src_extent) * i_coord;
  o_color = textureLod(s_image, coord, 0.0f);

  // NV-DXVK start: HDR output
  if (outputMode != 0u) {
    o_color = vec4(encodeHdrOutput(o_color.rgb, outputMode, paper_white_nits, gl_FragCoord.xy), 1.0f);
    return;
  }
  // NV-DXVK end

  if (s_gamma_bound) {
    o_color = vec4(
      texture(s_gamma, o_color.r).r,
      texture(s_gamma, o_color.g).g,
      texture(s_gamma, o_color.b).b,
      o_color.a);
  }
}