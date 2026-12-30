/*
* Copyright (c) 2025, NVIDIA CORPORATION. All rights reserved.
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

#include "../util/util_error.h"

#include <bitset>
#include <cstddef>

#include "usd_include_begin.h"
#include <pxr/pxr.h>
#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/matrix4f.h>
#include <pxr/base/gf/vec2d.h>
#include <pxr/base/gf/vec2f.h>
#include <pxr/base/gf/vec2i.h>
#include <pxr/base/gf/vec3d.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/gf/vec3i.h>
#include <pxr/base/gf/vec4d.h>
#include <pxr/base/gf/vec4f.h>
#include <pxr/base/gf/vec4i.h>
#include <pxr/base/tf/token.h>
#include <pxr/base/vt/value.h>
#include <pxr/usd/usd/schemaRegistry.h>
#include "usd_include_end.h"
#include "../../public/include/remix/remix_c.h"
#include "../dxvk/rtx_render/rtx_particle_thinning.h"
#include "../dxvk/shaders/rtx/pass/particles/particle_system_enums.h"

#define LIST_PARTICLE_SCREEN_SIZE_PROPERTIES(FLOAT) \
  FLOAT(minScreenSize, 0.0f) \
  FLOAT(maxScreenSize, 0.0f) \
  FLOAT(screenSizeCoverage, 1.0f)

#define LIST_PARTICLE_THINNING_PROPERTIES(FLOAT) \
  FLOAT(thinBelowScreenSize, dxvk::kParticleThinningDefaultScreenSize) \
  FLOAT(maxThinningScale, dxvk::kParticleThinningDefaultMaxScale)

namespace lss {
  inline constexpr std::size_t kParticleSystemSchemaPropertyCount = 138;

  template<typename TDest, typename TSrc>
  inline TDest AssignFromPrimvar(const TSrc& src) {
    return static_cast<TDest>(src);
  }

  template<>
  inline remixapi_Float4D AssignFromPrimvar<remixapi_Float4D, pxr::GfVec4f>(const pxr::GfVec4f& src) {
    return { src[0], src[1], src[2], src[3] };
  }
  
  template<>
  inline remixapi_Float3D AssignFromPrimvar<remixapi_Float3D, pxr::GfVec3f>(const pxr::GfVec3f& src) {
    return { src[0], src[1], src[2] };
  }

  template<>
  inline remixapi_Float2D AssignFromPrimvar<remixapi_Float2D, pxr::GfVec2f>(const pxr::GfVec2f& src) {
    return { src[0], src[1] };
  }

  template<>
  inline ParticleBillboardType AssignFromPrimvar<ParticleBillboardType, pxr::TfToken>(const pxr::TfToken& token) {
    static const pxr::TfToken kFaceCamera_UpAxisLocked("FaceCamera_UpAxisLocked");
    static const pxr::TfToken kFaceCamera_Position("FaceCamera_Position");
    static const pxr::TfToken kFaceWorldUp("FaceWorldUp");
    if (token == kFaceCamera_UpAxisLocked) {
      return FaceCamera_UpAxisLocked;
    }
    if (token == kFaceCamera_Position) {
      return FaceCamera_Position;
    }
    if (token == kFaceWorldUp) {
      return FaceWorldUp;
    }
    return FaceCamera_Spherical;
  }

  template<>
  inline ParticleSpriteSheetMode AssignFromPrimvar<ParticleSpriteSheetMode, pxr::TfToken>(const pxr::TfToken& token) {
    static const pxr::TfToken kOverrideMaterial_Lifetime("OverrideMaterial_Lifetime");
    static const pxr::TfToken kOverrideMaterial_Random("OverrideMaterial_Random");
    if (token == kOverrideMaterial_Lifetime) {
      return OverrideMaterial_Lifetime;
    }
    if (token == kOverrideMaterial_Random) {
      return OverrideMaterial_Random;
    }
    return UseMaterialSpriteSheet;
  }

  template<>
  inline ParticleCollisionMode AssignFromPrimvar<ParticleCollisionMode, pxr::TfToken>(const pxr::TfToken& token) {
    static const pxr::TfToken kStop("Stop");
    static const pxr::TfToken kKill("Kill");
    if (token == kStop) {
      return ParticleCollisionMode::Stop;
    }
    if (token == kKill) {
      return ParticleCollisionMode::Kill;
    }
    return ParticleCollisionMode::Bounce;
  }

  template<>
  inline ParticleRandomFlipAxis AssignFromPrimvar<ParticleRandomFlipAxis, pxr::TfToken>(const pxr::TfToken& token) {
    static const pxr::TfToken kVertical("Vertical");
    static const pxr::TfToken kHorizontal("Horizontal");
    static const pxr::TfToken kBoth("Both");
    if (token == kVertical) {
      return ParticleRandomFlipAxis::Vertical;
    }
    if (token == kHorizontal) {
      return ParticleRandomFlipAxis::Horizontal;
    }
    if (token == kBoth) {
      return ParticleRandomFlipAxis::Both;
    }
    return ParticleRandomFlipAxis::None;
  }

  template<>
  inline ParticleSpawnMaskSource AssignFromPrimvar<ParticleSpawnMaskSource, pxr::TfToken>(const pxr::TfToken& token) {
    if (token == pxr::TfToken("Alpha")) {
      return ParticleSpawnMaskSource::Alpha;
    }
    if (token == pxr::TfToken("Luminance")) {
      return ParticleSpawnMaskSource::Luminance;
    }
    if (token == pxr::TfToken("AlphaTimesLuminance")) {
      return ParticleSpawnMaskSource::AlphaTimesLuminance;
    }
    return ParticleSpawnMaskSource::Off;
  }

  template<>
  inline ParticleSpawnMaskResponse AssignFromPrimvar<ParticleSpawnMaskResponse, pxr::TfToken>(const pxr::TfToken& token) {
    return token == pxr::TfToken("Cutout") ? ParticleSpawnMaskResponse::Cutout : ParticleSpawnMaskResponse::Grayscale;
  }

  template<>
  inline ParticleSpawnDistribution AssignFromPrimvar<ParticleSpawnDistribution, pxr::TfToken>(const pxr::TfToken& token) {
    static const pxr::TfToken kBySurfaceArea("BySurfaceArea");
    return token == kBySurfaceArea ? ParticleSpawnDistribution::BySurfaceArea : ParticleSpawnDistribution::ByTriangle;
  }

  template<typename T>
  static bool ConvertPrimvarValue(const pxr::VtValue& v, T& out) {
    using namespace pxr;

    if (v.IsEmpty()) {
      return false;
    }

    if constexpr (std::is_same_v<T, GfVec2f>) {
      if (v.IsHolding<GfVec2f>()) {
        out = v.UncheckedGet<GfVec2f>();
        return true;
      }
      if (v.IsHolding<float>()) {
        float s = v.UncheckedGet<float>();
        out = GfVec2f(s, s);
        return true;
      }
      return false;
    } else if constexpr (std::is_same_v<T, GfVec3f>) {
      if (v.IsHolding<GfVec3f>()) {
        out = v.UncheckedGet<GfVec3f>();
        return true;
      }
      if (v.IsHolding<float>()) {
        float s = v.UncheckedGet<float>();
        out = GfVec3f(s, s, s);
        return true;
      }
      return false;
    } else if constexpr (std::is_same_v<T, GfVec4f>) {
      if (v.IsHolding<GfVec4f>()) {
        out = v.UncheckedGet<GfVec4f>();
        return true;
      }
      if (v.IsHolding<float>()) {
        float s = v.UncheckedGet<float>();
        out = GfVec4f(s, s, s, s);
        return true;
      }
      return false;
    } else {
      if (!v.IsHolding<T>()) {
        return false;
      }
      out = v.UncheckedGet<T>();
      return true;
    }
  }

  #define _SafeGetParticlePrimvar(t, id, name, container)                                      \
    {                                                                                          \
      t temp{};                                                                                \
      bool result = _SafeGetPrimvar(sceneDelegate, id, pxr::TfToken("particle:" #name), temp); \
      if (result) {                                                                            \
        using DestType = std::remove_reference_t<decltype(container name)>;                    \
        DestType dst = lss::AssignFromPrimvar<DestType, t>(temp);                              \
        container name = dst;                                                                  \
      }                                                                                        \
      anyExists = anyExists || result;                                                         \
    } counter++
}
