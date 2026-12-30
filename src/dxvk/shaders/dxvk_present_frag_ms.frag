#version 450
// NV-DXVK start: Shared HDR presentation encoding
#extension GL_GOOGLE_include_directive: require
// NV-DXVK end

layout(constant_id = 1) const bool s_gamma_bound = true;
layout(constant_id = 1225) const uint c_samples = 0;

layout(binding = 0) uniform sampler2DMS s_image;
layout(binding = 1) uniform sampler1D s_gamma;

layout(location = 0) out vec4 o_color;

layout(push_constant)
uniform present_info_t {
  ivec2 src_offset;
  ivec2 dst_offset;
  // NV-DXVK start: HDR output
  uint  outputMode;
  float paper_white_nits;
  // NV-DXVK end
};

// NV-DXVK start: HDR output
#include "dxvk_present_hdr.h"
// NV-DXVK end

void main() {
  ivec2 coord = ivec2(gl_FragCoord.xy) + src_offset - dst_offset;
  o_color = texelFetch(s_image, coord, 0);
  
  for (uint i = 1; i < c_samples; i++)
    o_color += texelFetch(s_image, coord, int(i));

  o_color /= float(c_samples);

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