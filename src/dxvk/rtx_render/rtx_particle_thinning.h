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
#pragma once

#include <algorithm>
#include <cmath>
#include <limits>

// See documentation/particle-thinning.md for how these values drive spawning and geometry.
namespace dxvk {
  inline constexpr float kParticleThinningDefaultScreenSize = 3.f;
  inline constexpr float kParticleThinningDefaultMaxScale = 4.f;

  // Bounds the spawn reduction at 1/kParticleThinningScaleLimit² of the births.
  inline constexpr float kParticleThinningScaleLimit = 32.f;

  // Returns the projected size in pixels of a camera-facing particle edge worldSize long, at a view depth of depth.
  // The projection terms come from the camera's view-to-projection matrix, so orthographic cameras ignore depth.
  // Returns infinity when the size cannot be measured, which disables thinning.
  inline float calcParticleProjectedSize(float worldSize, float depth, float projectionScaleY,
                                         float depthToW, float constantW, float renderHeight) {
    const float w = std::abs(depthToW) * depth + constantW;
    const float projectedSize = worldSize * 0.5f * renderHeight * std::abs(projectionScaleY) / w;
    if (!(w > 0.f) || !std::isfinite(projectedSize)) {
      return std::numeric_limits<float>::infinity();
    }
    return projectedSize;
  }

  inline bool particleThinningEnabled(float thinBelowScreenSize, float maxThinningScale) {
    return std::isfinite(thinBelowScreenSize) && thinBelowScreenSize > 0.f
      && std::isfinite(maxThinningScale) && maxThinningScale > 1.f;
  }

  // Returns the fraction of births an emitter keeps when its largest particle projects to projectedSize pixels.
  // Returns 1 when the settings disable thinning or the particle is at least thinBelowScreenSize pixels.
  inline float calcParticleThinningSpawnFraction(float projectedSize, float thinBelowScreenSize, float maxThinningScale) {
    if (!particleThinningEnabled(thinBelowScreenSize, maxThinningScale) || !(projectedSize < thinBelowScreenSize)) {
      return 1.f;
    }
    const float maxScale = std::min(maxThinningScale, kParticleThinningScaleLimit);
    const float ratio = std::max(projectedSize, 0.f) / thinBelowScreenSize;
    return std::max(ratio * ratio, 1.f / (maxScale * maxScale));
  }

  // Returns the size multiplier that keeps the projected coverage of the remaining births.
  inline float calcParticleThinningScale(float spawnFraction) {
    return 1.f / std::sqrt(spawnFraction);
  }
}
