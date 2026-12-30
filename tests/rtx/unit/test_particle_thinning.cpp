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
* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
* THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
* LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
* FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
* DEALINGS IN THE SOFTWARE.
*/

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

#include "rtx_render/rtx_particle_thinning.h"

namespace {
  using namespace dxvk;

  void expect(bool condition, const char* message) {
    if (!condition) {
      throw std::runtime_error(message);
    }
  }

  void expectNear(float actual, float expected, const char* message) {
    const float tolerance = std::max(0.00000001f, std::abs(expected) * 0.00001f);
    if (!std::isfinite(actual) || std::abs(actual - expected) > tolerance) {
      std::cerr << message << ": expected " << expected << ", got " << actual << ".\n";
      throw std::runtime_error(message);
    }
  }

  void testCloseEmittersKeepFullDetail() {
    for (float projected : { 3.f, 4.f, 1000.f, std::numeric_limits<float>::infinity() }) {
      expectNear(calcParticleThinningSpawnFraction(projected, 3.f, 4.f), 1.f,
        "Particles at or above the thinning screen size must keep every birth");
    }
  }

  void testFractionAndScalePreserveCoverage() {
    for (float projected : { 0.75f, 1.f, 1.5f, 2.f, 2.9f }) {
      const float fraction = calcParticleThinningSpawnFraction(projected, 3.f, 4.f);
      const float scale = calcParticleThinningScale(fraction);
      expectNear(fraction * (projected * scale) * (projected * scale), projected * projected,
        "Fewer, larger particles must cover the same projected area");
      expectNear(projected * scale, 3.f, "Thinned particles must grow to the thinning screen size");
    }
  }

  void testMaxScaleBoundsGrowth() {
    const float fraction = calcParticleThinningSpawnFraction(0.1f, 3.f, 4.f);
    expectNear(fraction, 1.f / 16.f, "The maximum scale must bound the spawn reduction");
    expectNear(calcParticleThinningScale(fraction), 4.f, "Thinned particles must not grow past the maximum scale");
    expectNear(calcParticleThinningScale(calcParticleThinningSpawnFraction(0.f, 3.f, 1000.f)), kParticleThinningScaleLimit,
      "A maximum scale above the hard limit must clamp to it");
    for (float maxScale : { 1.f, 0.5f, 0.f, -1.f }) {
      expectNear(calcParticleThinningSpawnFraction(0.1f, 3.f, maxScale), 1.f, "A maximum scale of one or less must disable thinning");
      expect(!particleThinningEnabled(3.f, maxScale), "A maximum scale of one or less must report thinning as disabled");
    }
  }

  void testInvalidSettingsDisableThinning() {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    for (float screenSize : { 0.f, -1.f, nan, infinity }) {
      expectNear(calcParticleThinningSpawnFraction(0.5f, screenSize, 4.f), 1.f,
        "A zero or invalid thinning screen size must disable thinning");
      expect(!particleThinningEnabled(screenSize, 4.f), "A zero or invalid thinning screen size must report thinning as disabled");
    }
    expectNear(calcParticleThinningSpawnFraction(nan, 3.f, 4.f), 1.f, "An unmeasured particle must keep every birth");
    for (float maxScale : { nan, infinity, -infinity }) {
      expectNear(calcParticleThinningSpawnFraction(0.5f, 3.f, maxScale), 1.f, "A nonfinite maximum scale must disable thinning");
      expect(!particleThinningEnabled(3.f, maxScale), "A nonfinite maximum scale must report thinning as disabled");
    }
    expect(particleThinningEnabled(3.f, 4.f), "The default settings must enable thinning");
  }

  void testProjection() {
    // A 90-degree vertical field of view has a projection scale of one.
    expectNear(calcParticleProjectedSize(10.f, 1000.f, 1.f, 1.f, 0.f, 1080.f), 5.4f,
      "Perspective size must fall off with depth");
    expectNear(calcParticleProjectedSize(10.f, 2000.f, -1.f, -1.f, 0.f, 1080.f), 2.7f,
      "Flipped projection signs must not change the measured size");
    expectNear(calcParticleProjectedSize(10.f, 2000.f, 0.01f, 0.f, 1.f, 1080.f), 54.f,
      "Orthographic size must not depend on depth");
    expect(std::isinf(calcParticleProjectedSize(10.f, 0.f, 1.f, 1.f, 0.f, 1080.f)),
      "Emitter bounds that reach the camera plane must disable thinning");
    expect(std::isinf(calcParticleProjectedSize(10.f, std::numeric_limits<float>::quiet_NaN(), 1.f, 1.f, 0.f, 1080.f)),
      "An invalid depth must disable thinning");
  }
}

int main() {
  try {
    testCloseEmittersKeepFullDetail();
    testFractionAndScalePreserveCoverage();
    testMaxScaleBoundsGrowth();
    testInvalidSettingsDisableThinning();
    testProjection();
    std::cout << "Particle thinning fraction, coverage, bounds and projection checks passed.\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "Particle thinning test failed: " << error.what() << "\n";
    return -1;
  }
}
