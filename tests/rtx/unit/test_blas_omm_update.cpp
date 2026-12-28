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
#include <cstdint>
#include <iostream>

#include "../../test_utils.h"
#include "../../../src/dxvk/rtx_render/rtx_accel_manager.h"
#include "../../../src/dxvk/rtx_render/rtx_option.h"
#include "../../../src/dxvk/rtx_render/rtx_option_layer.h"

namespace dxvk {
  Logger Logger::s_instance("test_blas_omm_update.log");

  namespace {
    void check(bool condition, const char* message) {
      if (!condition) {
        throw DxvkError(message);
      }
    }

    // A dynamic BLAS build of one triangle geometry, with an optional opacity micromap binding.
    struct BuildInfo {
      VkAccelerationStructureTrianglesOpacityMicromapEXT omm {};
      VkAccelerationStructureGeometryKHR geometry {};
      VkAccelerationStructureBuildGeometryInfoKHR info {};

      BuildInfo(uintptr_t micromap, VkDeviceAddress indexAddress = 0x1000) {
        geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        geometry.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
        geometry.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        geometry.geometry.triangles.vertexStride = 12;
        geometry.geometry.triangles.maxVertex = 99;
        geometry.geometry.triangles.indexType = VK_INDEX_TYPE_UINT32;

        if (micromap != 0) {
          omm.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_TRIANGLES_OPACITY_MICROMAP_EXT;
          omm.micromap = VkMicromapEXT(micromap);
          omm.indexType = VK_INDEX_TYPE_UINT32;
          omm.indexBuffer.deviceAddress = indexAddress;
          omm.indexStride = 4;
          geometry.geometry.triangles.pNext = &omm;
        }

        info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
        info.geometryCount = 1;
        info.pGeometries = &geometry;
      }

      // The addresses of the members are stored in the info, so a copy would point into the original.
      BuildInfo(const BuildInfo&) = delete;
      BuildInfo& operator=(const BuildInfo&) = delete;
    };

    bool canUpdate(const BuildInfo& oldBuild, const BuildInfo& newBuild) {
      return AccelManager::validateUpdateMode(oldBuild.info, newBuild.info);
    }

    void setUpdateWithOpacityMicromap(bool value) {
      AccelManager::DynamicBlasOptions::updateWithOpacityMicromapObject().setImmediately(value, RtxOptionLayer::getEnvironmentLayer());
    }

    void testGeometryWithoutMicromapUpdates() {
      check(canUpdate(BuildInfo(0), BuildInfo(0)), "geometry without a micromap must update in place");
    }

    void testStableBindingUpdates() {
      setUpdateWithOpacityMicromap(true);
      check(canUpdate(BuildInfo(1), BuildInfo(1)), "an unchanged micromap binding must update in place");
    }

    void testChangedMicromapRebuilds() {
      setUpdateWithOpacityMicromap(true);
      check(!canUpdate(BuildInfo(1), BuildInfo(2)), "a replaced micromap must rebuild");
    }

    void testChangedTriangleIndicesRebuild() {
      setUpdateWithOpacityMicromap(true);
      check(!canUpdate(BuildInfo(1, 0x1000), BuildInfo(1, 0x2000)), "a micromap with a different triangle index buffer must rebuild");
    }

    void testBindingOrUnbindingRebuilds() {
      setUpdateWithOpacityMicromap(true);
      check(!canUpdate(BuildInfo(0), BuildInfo(1)), "binding a micromap must rebuild");
      check(!canUpdate(BuildInfo(1), BuildInfo(0)), "unbinding a micromap must rebuild");
    }

    void testOptionOffRebuilds() {
      setUpdateWithOpacityMicromap(false);
      check(!canUpdate(BuildInfo(1), BuildInfo(1)), "a micromap binding must rebuild while the option is off");
      check(canUpdate(BuildInfo(0), BuildInfo(0)), "geometry without a micromap must still update while the option is off");
      setUpdateWithOpacityMicromap(true);
    }

    void testUnrelatedGeometryChangeRebuilds() {
      setUpdateWithOpacityMicromap(true);
      BuildInfo oldBuild(1);
      BuildInfo newBuild(1);
      newBuild.geometry.geometry.triangles.maxVertex = 199;
      check(!canUpdate(oldBuild, newBuild), "a vertex count change must rebuild even with an unchanged micromap");

      BuildInfo noUpdate(1);
      noUpdate.info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
      check(!canUpdate(noUpdate, BuildInfo(1)), "a BLAS built without the update flag must rebuild");
    }
  }
}

int main() {
  dxvk::RtxOptionLayer::initializeSystemLayers();
  dxvk::RtxOptionImpl::setInitialized(true);

  try {
    dxvk::testGeometryWithoutMicromapUpdates();
    dxvk::testStableBindingUpdates();
    dxvk::testChangedMicromapRebuilds();
    dxvk::testChangedTriangleIndicesRebuild();
    dxvk::testBindingOrUnbindingRebuilds();
    dxvk::testOptionOffRebuilds();
    dxvk::testUnrelatedGeometryChangeRebuilds();
    std::cout << "All passed\n";
  } catch (const dxvk::DxvkError& error) {
    std::cerr << error.message() << std::endl;
    return 1;
  }

  return 0;
}
