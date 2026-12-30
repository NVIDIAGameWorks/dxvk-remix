/*
* Copyright (c) 2023, NVIDIA CORPORATION. All rights reserved.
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

#define RTX_REMIX_PNEXT_CHECK_STRUCTS

#include "../../../src/dxvk/rtx_render/rtx_remix_pnext.h"
#include "../../../src/dxvk/rtx_render/rtx_particle_thinning.h"

// Note: including C++ wrapper to check consistency with C API
#include <remix/remix.h>

#include "../../test_utils.h"

#ifdef _MSC_VER
#define STRINGIFY_HELPER(x) #x
#define STRINGIFY(x) STRINGIFY_HELPER(x)
#define ERROR_INTRO __FUNCTION__ "(" STRINGIFY(__LINE__) "): "
#else
#define ERROR_INTRO ""
#endif

namespace dxvk {
  // Note: Logger needed by some shared code used in this Unit Test.
  Logger Logger::s_instance("test_pnext.log");
}

namespace pnext_test_app {
  using namespace pnext::detail;

  void test_find() {
    auto ext = remixapi_MaterialInfoOpaqueEXT {};
    {
      ext.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
      ext.pNext = nullptr;
    }
    auto info = remixapi_MaterialInfo {};
    {
      info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
      info.pNext = &ext;
    }

    if (auto f = pnext::find< remixapi_MaterialInfo >(&info)) {
      if (f != &info) {
        throw dxvk::DxvkError { ERROR_INTRO
          "Result of pnext::find< remixapi_MaterialInfoOpaqueEXT >( remixapi_MaterialInfo{..} )"
          "must match the address of \'info\' variable" };
      }
    } else {
      throw dxvk::DxvkError { ERROR_INTRO
        "pnext::find< remixapi_MaterialInfo >( remixapi_MaterialInfo{..} ) failed" };
    }

    if (auto f = pnext::find< remixapi_MaterialInfoOpaqueEXT >(&info)) {
      if (f != &ext) {
        throw dxvk::DxvkError { ERROR_INTRO
          "Result of pnext::find< remixapi_MaterialInfoOpaqueEXT >( remixapi_MaterialInfo{..} )"
          "must match the address of \'ext\' variable" };
      }
    } else {
      throw dxvk::DxvkError { ERROR_INTRO
        "pnext::find< remixapi_MaterialInfoOpaqueEXT >( remixapi_MaterialInfo{..} ) must return non-null" };
    }

    // must be un-compilable and output a short compilation error
    {
      // pnext::find< remixapi_LightInfo >(&info);
      // pnext::find< remixapi_LightInfoSphereEXT >(&info);
    }
  }

  void test_const() {
    auto ext = remixapi_MaterialInfoOpaqueEXT {};
    {
      ext.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
      ext.pNext = nullptr;
    }
    auto info = remixapi_MaterialInfo {};
    {
      info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
      info.pNext = &ext;
    }
    const auto constInfo = remixapi_MaterialInfo { info };

    {
      auto pNext = getPNext(&info);
      static_assert(!std::is_const_v< std::remove_pointer_t< decltype(pNext) > >);

      auto constPNext = getPNext(&constInfo);
      static_assert(std::is_const_v< std::remove_pointer_t< decltype(constPNext) > >);
    }
    {
      auto f = pnext::find< remixapi_MaterialInfoOpaqueEXT >(&info);
      if (f != &ext) {
        throw dxvk::DxvkError{ ERROR_INTRO
          "Result of pnext::find< remixapi_MaterialInfoOpaqueEXT >( remixapi_MaterialInfo{..} )"
          "must match the address of \'ext\' variable" };
      }

      static_assert(!std::is_const_v< std::remove_pointer_t< decltype(f) > >);
    }
    {
      auto cf = pnext::find< remixapi_MaterialInfoOpaqueEXT >(&constInfo);
      if (cf != &ext) {
        throw dxvk::DxvkError { ERROR_INTRO
          "Result of pnext::find< remixapi_MaterialInfoOpaqueEXT >( remixapi_MaterialInfo{..} )"
          "must match the address of \'ext\' variable" };
      }

      static_assert(std::is_const_v< std::remove_pointer_t< decltype(cf) > >);
    }
  }

  void test_particlePickingChainOrder() {
    auto info = remixapi_InstanceInfo {};
    info.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;

    auto meshPicking = remix::InstanceInfoObjectPickingEXT {};
    meshPicking.objectPickingValue = 0x00abcdefu;
    auto particlePicking = remix::InstanceInfoParticleObjectPickingEXT {};
    if (particlePicking.sType != REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_PARTICLE_OBJECT_PICKING_EXT ||
        particlePicking.pNext != nullptr || particlePicking.objectPickingValue != 0) {
      throw dxvk::DxvkError { ERROR_INTRO "Particle picking wrapper has invalid defaults" };
    }

    for (const uint32_t particleValue : { 0u, 0x80000000u, 0xfeabcdefu, 0xffffffffu }) {
      particlePicking.objectPickingValue = particleValue;
      for (const bool particleFirst : { false, true }) {
        info.pNext = particleFirst ? static_cast<void*>(&particlePicking) : static_cast<void*>(&meshPicking);
        particlePicking.pNext = particleFirst ? &meshPicking : nullptr;
        meshPicking.pNext = particleFirst ? nullptr : &particlePicking;

        const auto* meshResult = pnext::find<remixapi_InstanceInfoObjectPickingEXT>(&info);
        const auto* particleResult = pnext::find<remixapi_InstanceInfoParticleObjectPickingEXT>(&info);
        if (meshResult != &meshPicking || particleResult != &particlePicking ||
            meshResult->objectPickingValue != 0x00abcdefu || particleResult->objectPickingValue != particleValue) {
          throw dxvk::DxvkError { ERROR_INTRO "Mesh and particle picking extensions must coexist in either chain order" };
        }

        const auto& constInfo = info;
        auto constResult = pnext::find<remixapi_InstanceInfoParticleObjectPickingEXT>(&constInfo);
        static_assert(std::is_const_v<std::remove_pointer_t<decltype(constResult)>>);
        if (constResult != &particlePicking) {
          throw dxvk::DxvkError { ERROR_INTRO "Const instance chain must retain the particle picking extension" };
        }
      }
    }
  }

  void test_particlePickingOptional() {
    auto info = remixapi_InstanceInfo {};
    info.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    if (pnext::find<remixapi_InstanceInfoParticleObjectPickingEXT>(&info) != nullptr) {
      throw dxvk::DxvkError { ERROR_INTRO "Instances without extensions must not have a particle picking override" };
    }

    auto meshPicking = remix::InstanceInfoObjectPickingEXT {};
    meshPicking.objectPickingValue = 83;
    info.pNext = &meshPicking;
    if (pnext::find<remixapi_InstanceInfoParticleObjectPickingEXT>(&info) != nullptr ||
        pnext::find<remixapi_InstanceInfoObjectPickingEXT>(&info) != &meshPicking || meshPicking.objectPickingValue != 83) {
      throw dxvk::DxvkError { ERROR_INTRO "Legacy picking chains must work without a particle picking override" };
    }

    auto particlePicking = remix::InstanceInfoParticleObjectPickingEXT {};
    particlePicking.objectPickingValue = 0x80000001u;
    info.pNext = &particlePicking;
    if (pnext::find<remixapi_InstanceInfoParticleObjectPickingEXT>(&info) != &particlePicking ||
        pnext::find<remixapi_InstanceInfoObjectPickingEXT>(&info) != nullptr) {
      throw dxvk::DxvkError { ERROR_INTRO "Particle picking must not require or synthesize an ordinary picking extension" };
    }
  }

  void test_getPNext() {
    auto ext = remixapi_LightInfoDistantEXT {};
    {
      ext.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT;
      ext.pNext = nullptr;
    }
    auto info = remixapi_LightInfo {};
    {
      info.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
      info.pNext = &ext;
    }

    if (info.pNext != &ext) {
      throw dxvk::DxvkError { ERROR_INTRO "Unexpected pNext mismatch: info.pNext != &ext" };
    }
    if (getPNext(&info) != info.pNext || getPNext(&ext) != ext.pNext) {
      throw dxvk::DxvkError { ERROR_INTRO "getPNext test fail: result is not equal to .pNext" };
    }
  }

  void test_memberDetection() {
    struct BadType_0 {
      int   sType_none;
      void* pNext;
    };
    struct BadType_1 {
      int   sType;
      void* pNext_none;
    };
    struct BadType_2 {
      int   sType;
    };
    struct BadType_3 {
      void* pNext;
    };
    struct BadType_4 {
      std::underlying_type_t< remixapi_StructType > sType;
      void* pNext;
    };
    struct BadType_5 {
      remixapi_StructType sType;
      uint64_t pNext;
    };
    static_assert(!helper::HasSTypePNext< BadType_0 >);
    static_assert(!helper::HasSTypePNext< BadType_1 >);
    static_assert(!helper::HasSTypePNext< BadType_2 >);
    static_assert(!helper::HasSTypePNext< BadType_3 >);
    static_assert(!helper::HasSTypePNext< BadType_4 >);
    static_assert(!helper::HasSTypePNext< BadType_5 >);

    struct GoodType {
      remixapi_StructType sType;
      void* pNext;
    };
    static_assert(helper::HasSTypePNext< GoodType >);
  }

  remixapi_ErrorCode emulated(const remixapi_Rect2D* pixelRegion,
                              PFN_remixapi_pick_RequestObjectPickingUserCallback callback,
                              void* callbackUserData) {
    callback(nullptr, 0, callbackUserData);
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  void test_wrapper() {
    auto d = remix::Interface {};
    const remixapi_LightInfo light = {};
    static_assert(std::is_same_v<decltype(d.SceneLightAdd(light)), remix::Result<remixapi_SceneLightHandle>>);
    static_assert(std::is_same_v<decltype(d.SceneLightUpdate(nullptr, light)), remix::Result<void>>);
    static_assert(std::is_same_v<decltype(d.SceneLightRemove(nullptr)), remix::Result<void>>);
    if (d.SceneLightAdd(light).status() != REMIXAPI_ERROR_CODE_NOT_INITIALIZED ||
        d.SceneLightUpdate(nullptr, light).status() != REMIXAPI_ERROR_CODE_NOT_INITIALIZED ||
        d.SceneLightRemove(nullptr).status() != REMIXAPI_ERROR_CODE_NOT_INITIALIZED) {
      throw dxvk::DxvkError { ERROR_INTRO "Retained-light wrappers must report missing C entry points" };
    }
    {
      // define C interface to emulate
      d.m_CInterface.pick_RequestObjectPicking = emulated;
    }

    int testvalue = 0;

    // call C++ function
    d.pick_RequestObjectPicking(
      remix::Rect2D {},
      [&testvalue](remix::Span<uint32_t> objectPickingValues) {
        testvalue = 42;
      });

    if (testvalue != 42) {
      throw dxvk::DxvkError { ERROR_INTRO "C++ wrapper test fail: pick_RequestObjectPicking doesn't call lambda callback" };
    }
  }

  template<typename T>
  void test_materialTextureTransforms() {
    auto material = T {};
    if (material.textureScrollRate != 0.f || material.textureScrollAngle != 0.f || material.textureScale_hasvalue ||
        material.textureScale_value.x != 1.f || material.textureScale_value.y != 1.f ||
        material.textureOffset.x != 0.f || material.textureOffset.y != 0.f ||
        material.textureRotation != 0.f) {
      throw dxvk::DxvkError { ERROR_INTRO "Material wrapper must default to an identity texture transform" };
    }
  }

  void test_particleSpawnDistribution() {
    remixapi_InstanceInfo instance = remix::InstanceInfo {};
    auto particles = remix::InstanceInfoParticleSystemEXT {};
    auto distribution = remix::InstanceInfoParticleSpawnDistributionEXT {};
    if (distribution.sType != REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_PARTICLE_SPAWN_DISTRIBUTION_EXT
        || distribution.pNext != nullptr
        || distribution.spawnDistribution != REMIXAPI_PARTICLE_SPAWN_DISTRIBUTION_BY_TRIANGLE) {
      throw dxvk::DxvkError { ERROR_INTRO "Particle spawn distribution wrapper must default to ByTriangle" };
    }
    if (pnext::find<remixapi_InstanceInfoParticleSpawnDistributionEXT>(&instance) != nullptr) {
      throw dxvk::DxvkError { ERROR_INTRO "An absent distribution extension must remain absent" };
    }

    distribution.spawnDistribution = REMIXAPI_PARTICLE_SPAWN_DISTRIBUTION_BY_SURFACE_AREA;
    particles.pNext = &distribution;
    instance.pNext = &particles;
    const auto* found = pnext::find<remixapi_InstanceInfoParticleSpawnDistributionEXT>(&instance);
    if (found != &distribution
        || found->spawnDistribution != REMIXAPI_PARTICLE_SPAWN_DISTRIBUTION_BY_SURFACE_AREA
        || pnext::find<remixapi_InstanceInfoParticleSystemEXT>(&instance) != &particles) {
      throw dxvk::DxvkError { ERROR_INTRO "Particle distribution must coexist with the particle system extension" };
    }
  }

  void test_particleScreenSize() {
    remixapi_InstanceInfo instance = remix::InstanceInfo {};
    auto particles = remix::InstanceInfoParticleSystemEXT {};
    auto screenSize = remix::InstanceInfoParticleScreenSizeEXT {};
    if (screenSize.sType != REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_PARTICLE_SCREEN_SIZE_EXT
        || screenSize.pNext != nullptr || screenSize.minScreenSize != 0.f
        || screenSize.maxScreenSize != 0.f || screenSize.screenSizeCoverage != 1.f) {
      throw dxvk::DxvkError { ERROR_INTRO "Particle screen-size wrapper must default to disabled bounds and full compensation" };
    }
    if (pnext::find<remixapi_InstanceInfoParticleScreenSizeEXT>(&instance) != nullptr) {
      throw dxvk::DxvkError { ERROR_INTRO "An absent screen-size extension must remain absent" };
    }

    screenSize.minScreenSize = 0.8f;
    screenSize.maxScreenSize = 1.2f;
    screenSize.screenSizeCoverage = 0.25f;
    auto distribution = remix::InstanceInfoParticleSpawnDistributionEXT {};
    screenSize.pNext = &distribution;
    particles.pNext = &screenSize;
    instance.pNext = &particles;
    const auto* found = pnext::find<remixapi_InstanceInfoParticleScreenSizeEXT>(&instance);
    if (pnext::find<remixapi_InstanceInfoParticleSpawnDistributionEXT>(&instance) != &distribution
        || found != &screenSize || found->minScreenSize != 0.8f || found->maxScreenSize != 1.2f
        || found->screenSizeCoverage != 0.25f
        || pnext::find<remixapi_InstanceInfoParticleSystemEXT>(&instance) != &particles) {
      throw dxvk::DxvkError { ERROR_INTRO "Particle screen-size extension must coexist with the particle system extension" };
    }

    particles.pNext = &distribution;
    screenSize.pNext = &particles;
    instance.pNext = &screenSize;
    if (pnext::find<remixapi_InstanceInfoParticleSpawnDistributionEXT>(&instance) != &distribution
        || pnext::find<remixapi_InstanceInfoParticleScreenSizeEXT>(&instance) != &screenSize
        || pnext::find<remixapi_InstanceInfoParticleSystemEXT>(&instance) != &particles) {
      throw dxvk::DxvkError { ERROR_INTRO "Particle screen-size lookup must support either chain order" };
    }
  }

  void test_particleThinning() {
    const auto particles = remix::InstanceInfoParticleSystemEXT {};
    if (particles.thinBelowScreenSize != dxvk::kParticleThinningDefaultScreenSize
        || particles.maxThinningScale != dxvk::kParticleThinningDefaultMaxScale) {
      throw dxvk::DxvkError { ERROR_INTRO "Particle system wrapper must default to the runtime's thinning settings" };
    }
  }

  namespace test_apiVersionOrdering {
    static_assert(REMIXAPI_VERSION_MAKE(0, 0, 0) < REMIXAPI_VERSION_MAKE(1, 0, 0));
    static_assert(REMIXAPI_VERSION_MAKE(0, 0, 0) < REMIXAPI_VERSION_MAKE(0, 1, 0));
    static_assert(REMIXAPI_VERSION_MAKE(0, 0, 0) < REMIXAPI_VERSION_MAKE(0, 0, 1));

    static_assert(REMIXAPI_VERSION_MAKE(1, 0, 0) < REMIXAPI_VERSION_MAKE(1, 2, 3));
    static_assert(REMIXAPI_VERSION_MAKE(1, 0, 1) < REMIXAPI_VERSION_MAKE(2, 0, 0));
    static_assert(REMIXAPI_VERSION_MAKE(1, 2, 3) < REMIXAPI_VERSION_MAKE(2, 0, 0));
    static_assert(REMIXAPI_VERSION_MAKE(0, 4, 1) < REMIXAPI_VERSION_MAKE(0, 4, 2));
  }
}

int main() {
  try {
    pnext_test_app::test_find();
    pnext_test_app::test_const();
    pnext_test_app::test_particlePickingChainOrder();
    pnext_test_app::test_particlePickingOptional();
    pnext_test_app::test_getPNext();
    pnext_test_app::test_memberDetection();
    pnext_test_app::test_wrapper();
    pnext_test_app::test_particleSpawnDistribution();
    pnext_test_app::test_particleScreenSize();
    pnext_test_app::test_particleThinning();
    pnext_test_app::test_materialTextureTransforms<remix::MaterialInfoOpaqueEXT>();
    pnext_test_app::test_materialTextureTransforms<remix::MaterialInfoTranslucentEXT>();
  }
  catch (const dxvk::DxvkError& error) {
    std::cerr << error.message() << std::endl;
    throw;
  }

  return 0;
}
