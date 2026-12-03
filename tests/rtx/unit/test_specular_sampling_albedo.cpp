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
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>

// Uses Slang's CPU compute ABI to execute the production specular albedo estimates.
extern "C" void testSpecularSamplingAlbedo(void* pVaryingInput, void* pEntryPointParams, void* pGlobalParams);

int main() {
  constexpr size_t kRoughnessCount = 3;
  float results[kRoughnessCount][4] = {};
  struct {
    uint32_t startGroup[3];
    uint32_t endGroup[3];
  } dispatch = {{0, 0, 0}, {1, 1, 1}};
  struct {
    float (*pData)[4];
    size_t count;
  } uniforms = {results, kRoughnessCount};
  testSpecularSamplingAlbedo(&dispatch, nullptr, &uniforms);

  const char* names[kRoughnessCount] = {"smooth", "medium", "rough"};
  for (size_t test = 0; test < kRoughnessCount; ++test) {
    const float samplingAtZero = results[test][0];
    const float demodulationAtZero = results[test][1];
    const float samplingAtDielectric = results[test][2];
    const float demodulationAtDielectric = results[test][3];

    // Lobe selection must be able to sample the grazing reflection of a surface without base reflectivity.
    if (!std::isfinite(samplingAtZero) || samplingAtZero <= 0.0f) {
      std::cerr << names[test] << ": expected a positive sampling albedo at a base reflectivity of 0, got "
        << samplingAtZero << '\n';
      return -1;
    }
    // Demodulation keeps an albedo of 0 there.
    if (demodulationAtZero != 0.0f) {
      std::cerr << names[test] << ": expected a demodulation albedo of 0 at a base reflectivity of 0, got "
        << demodulationAtZero << '\n';
      return -1;
    }
    // The two estimates only differ at low base reflectivity.
    if (!std::isfinite(samplingAtDielectric) || samplingAtDielectric <= samplingAtZero ||
        !std::isfinite(demodulationAtDielectric) ||
        std::abs(samplingAtDielectric - demodulationAtDielectric) > 0.0001f) {
      std::cerr << names[test] << ": expected matching estimates above the one at a base reflectivity of 0, got "
        << samplingAtDielectric << " and " << demodulationAtDielectric << '\n';
      return -1;
    }
    std::cout << "PASS: " << names[test] << '\n';
  }
  return 0;
}
