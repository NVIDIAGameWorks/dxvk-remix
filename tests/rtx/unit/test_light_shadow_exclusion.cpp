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

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <vector>

#include "../../../src/dxvk/rtx_render/rtx_lights.h"

namespace dxvk {
  Logger Logger::s_instance("test_light_shadow_exclusion.log");
}

namespace {
  using namespace dxvk;

  constexpr uint32_t kTypeBitsMask = lightTypeMask << 29;
  constexpr uint32_t kShapingBit = 1u << 0;

  void require(bool condition, const char* message) {
    if (!condition) {
      throw std::runtime_error(message);
    }
  }

  uint32_t readFlags(const RtLight& light) {
    std::array<unsigned char, kLightGPUSize> data {};
    std::size_t offset = 0;
    light.writeGPUData(data.data(), offset);
    require(offset == kLightGPUSize, "A light must write exactly one GPU light record");

    uint32_t flags;
    memcpy(&flags, data.data() + kLightGPUSize - sizeof(flags), sizeof(flags));
    return flags;
  }

  std::vector<RtLight> makeOneLightOfEachType() {
    const Vector3 radiance(1.0f, 2.0f, 3.0f);
    const Vector3 xAxis(1.0f, 0.0f, 0.0f);
    const Vector3 yAxis(0.0f, 1.0f, 0.0f);
    const Vector3 zAxis(0.0f, 0.0f, 1.0f);
    const RtLightShaping shaping = *RtLightShaping::tryCreate(true, zAxis, 0.5f, 0.1f, 1.0f);

    std::vector<RtLight> lights;
    lights.emplace_back(*RtSphereLight::tryCreate(Vector3(0.0f), radiance, 1.0f, shaping));
    lights.emplace_back(*RtRectLight::tryCreate(Vector3(0.0f), Vector2(1.0f, 2.0f), xAxis, yAxis, zAxis, radiance, shaping));
    lights.emplace_back(*RtDiskLight::tryCreate(Vector3(0.0f), Vector2(1.0f, 2.0f), xAxis, yAxis, zAxis, radiance, shaping));
    lights.emplace_back(*RtCylinderLight::tryCreate(Vector3(0.0f), 1.0f, xAxis, 2.0f, radiance));
    lights.emplace_back(*RtDistantLight::tryCreate(zAxis, 0.01f, radiance));
    return lights;
  }

  void testGpuFlagsCarryMaskWithoutDisturbingOtherBits() {
    static_assert(((OBJECT_MASK_ALL_PLAYER_MODEL | OBJECT_MASK_ALL_VIEWMODEL) & ~lightFlagShadowExcludedRayMaskBits) == 0,
                  "The excluded ray mask must fit into its bits of the light flags word");
    static_assert(lightFlagShadowExcludedRayMaskOffset + 8 <= 29, "The excluded ray mask must not overlap the light type bits");

    for (const RtLight& original : makeOneLightOfEachType()) {
      const uint32_t baseFlags = readFlags(original);
      require(((baseFlags >> lightFlagShadowExcludedRayMaskOffset) & lightFlagShadowExcludedRayMaskBits) == 0,
              "A light without exclusions must leave the excluded ray mask bits zero");

      RtLight excluding(original);
      excluding.setShadowExcludedRayMask(OBJECT_MASK_ALL_PLAYER_MODEL | OBJECT_MASK_ALL_VIEWMODEL);
      const uint32_t flags = readFlags(excluding);

      require(((flags >> lightFlagShadowExcludedRayMaskOffset) & lightFlagShadowExcludedRayMaskBits) == (OBJECT_MASK_ALL_PLAYER_MODEL | OBJECT_MASK_ALL_VIEWMODEL),
              "The flags word must carry the excluded ray mask");
      require((flags & kTypeBitsMask) == (baseFlags & kTypeBitsMask), "The excluded ray mask must not change the light type bits");
      require((flags & kShapingBit) == (baseFlags & kShapingBit), "The excluded ray mask must not change the shaping bit");

      const RtLight copy(excluding);
      require(copy.getShadowExcludedRayMask() == (OBJECT_MASK_ALL_PLAYER_MODEL | OBJECT_MASK_ALL_VIEWMODEL), "Copying a light must keep its excluded ray mask");
      RtLight assigned(original);
      assigned = excluding;
      require(readFlags(assigned) == flags, "Assigning a light must keep its excluded ray mask");
    }
  }
}

int main() {
  try {
    testGpuFlagsCarryMaskWithoutDisturbingOtherBits();
  } catch (const std::exception& error) {
    std::cerr << "test_light_shadow_exclusion failed: " << error.what() << std::endl;
    return 1;
  }
  std::cout << "test_light_shadow_exclusion passed" << std::endl;
  return 0;
}
