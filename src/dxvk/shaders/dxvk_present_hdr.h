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
#ifndef DXVK_PRESENT_HDR_H
#define DXVK_PRESENT_HDR_H

// Decodes the gamma 2.2 working buffer, where 1.0 is paperWhiteNits.
// HDR10 uses BT.2020/PQ with 10-bit dithering.
vec3 encodeHdrOutput(vec3 color, uint outputMode, float paperWhiteNits, vec2 pixelPosition) {
  vec3 linear709 = sign(color) * pow(abs(color), vec3(2.2f));
  vec3 linear2020 = max(vec3(
    dot(vec3(0.6274038960f, 0.3292830384f, 0.0433130657f), linear709),
    dot(vec3(0.0690972894f, 0.9195403951f, 0.0113623156f), linear709),
    dot(vec3(0.0163914388f, 0.0880133078f, 0.8955952532f), linear709)), vec3(0.0f));

  const float m1 = 2610.0f / 16384.0f;
  const float m2 = 128.0f * (2523.0f / 4096.0f);
  const float c1 = 3424.0f / 4096.0f;
  const float c2 = 32.0f * (2413.0f / 4096.0f);
  const float c3 = 32.0f * (2392.0f / 4096.0f);
  vec3 y = pow(linear2020 * (paperWhiteNits / 10000.0f), vec3(m1));
  vec3 pq = pow((c1 + c2 * y) / (1.0f + c3 * y), vec3(m2));

  float noise = fract(sin(dot(pixelPosition, vec2(12.9898f, 78.233f))) * 43758.5453f) - 0.5f;
  return clamp(pq + noise / 1023.0f, 0.0f, 1.0f);
}

#endif
