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
#include <iostream>
#include <utility>

#include "../../test_utils.h"
#include "../../../src/dxvk/dxvk_device.h"
#include "../../../src/dxvk/dxvk_instance.h"
#include "../../../src/dxvk/rtx_render/rtx_shader_manager.h"
#include "test_device_guard.h"

namespace dxvk {

  Logger Logger::s_instance("test_shader_manager_sharing.log");

  namespace {

    void require(bool condition, const char* pMessage) {
      if (!condition) {
        throw DxvkError(pMessage);
      }
    }

    constexpr VkShaderStageFlagBits kCompute = VK_SHADER_STAGE_COMPUTE_BIT;

    // Compiled with glslangValidator -V from:
    //   #version 450
    //   layout(local_size_x = 257, local_size_y = 1, local_size_z = 1) in;
    //   void main() {}
    constexpr std::array<uint32_t, 74> kLocalSize257 = {
      0x07230203u, 0x00010000u, 0x0008000bu, 0x0000000bu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
      0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
      0x0005000fu, 0x00000005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00060010u, 0x00000004u, 0x00000011u,
      0x00000101u, 0x00000001u, 0x00000001u, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u,
      0x6e69616du, 0x00000000u, 0x00040047u, 0x0000000au, 0x0000000bu, 0x00000019u, 0x00020013u, 0x00000002u,
      0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u, 0x00000006u, 0x00000020u, 0x00000000u, 0x00040017u,
      0x00000007u, 0x00000006u, 0x00000003u, 0x0004002bu, 0x00000006u, 0x00000008u, 0x00000101u, 0x0004002bu,
      0x00000006u, 0x00000009u, 0x00000001u, 0x0006002cu, 0x00000007u, 0x0000000au, 0x00000008u, 0x00000009u,
      0x00000009u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u,
      0x000100fdu, 0x00010038u };

    // This is the same program with local_size_x = 64.
    constexpr std::array<uint32_t, 74> kLocalSize64 = {
      0x07230203u, 0x00010000u, 0x0008000bu, 0x0000000bu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
      0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
      0x0005000fu, 0x00000005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00060010u, 0x00000004u, 0x00000011u,
      0x00000040u, 0x00000001u, 0x00000001u, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u,
      0x6e69616du, 0x00000000u, 0x00040047u, 0x0000000au, 0x0000000bu, 0x00000019u, 0x00020013u, 0x00000002u,
      0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u, 0x00000006u, 0x00000020u, 0x00000000u, 0x00040017u,
      0x00000007u, 0x00000006u, 0x00000003u, 0x0004002bu, 0x00000006u, 0x00000008u, 0x00000040u, 0x0004002bu,
      0x00000006u, 0x00000009u, 0x00000001u, 0x0006002cu, 0x00000007u, 0x0000000au, 0x00000008u, 0x00000009u,
      0x00000009u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u,
      0x000100fdu, 0x00010038u };

    // This is the index of the LocalSize x operand in the programs above.
    constexpr size_t kLocalSizeXWord = 24;

    class PlainShader : public ManagedShader {
      BEGIN_PARAMETER()
      END_PARAMETER()
    };

    struct PushData {
      uint32_t value;
    };

    class PushConstantShader : public ManagedShader {
    public:
      PUSH_CONSTANTS(PushData)

      BEGIN_PARAMETER()
      END_PARAMETER()
    };

    template<typename T, size_t N>
    Rc<DxvkShader> getVariant(const std::array<uint32_t, N>& code, const char* pName) {
      return ShaderManager::getInstance()->getShaderVariant<T>(kCompute, sizeof(uint32_t) * N, code.data(), pName);
    }

    void testIdenticalVariantsShareOneShader() {
      const Rc<DxvkShader> first = getVariant<PlainShader>(kLocalSize257, "identical_first");
      const Rc<DxvkShader> second = getVariant<PlainShader>(kLocalSize257, "identical_second");

      require(first.ptr() == second.ptr(), "Variants with identical SPIR-V and layout did not share a shader");
      require(getVariant<PlainShader>(kLocalSize257, "identical_second").ptr() == second.ptr(),
              "A repeated lookup by name returned a different shader");
    }

    void testDifferentProgramsDoNotShare() {
      const Rc<DxvkShader> first = getVariant<PlainShader>(kLocalSize257, "program_257");
      const Rc<DxvkShader> second = getVariant<PlainShader>(kLocalSize64, "program_64");

      require(first.ptr() != second.ptr(), "Variants with different SPIR-V shared a shader");
    }

    void testDifferentLayoutsDoNotShare() {
      const Rc<DxvkShader> first = getVariant<PlainShader>(kLocalSize257, "layout_plain");
      const Rc<DxvkShader> second = getVariant<PushConstantShader>(kLocalSize257, "layout_push_constants");

      require(first.ptr() != second.ptr(), "Variants with different push constant sizes shared a shader");
    }

    // Changing LocalSize from (257, 1) to (1, 257) only moves a word boundary, so the compressed payloads match.
    // The key must still tell the programs apart.
    void testWordBoundaryDifferenceDoesNotShare() {
      std::array<uint32_t, 74> swapped = kLocalSize257;
      std::swap(swapped[kLocalSizeXWord], swapped[kLocalSizeXWord + 1]);

      const Rc<DxvkShader> first = getVariant<PlainShader>(kLocalSize257, "boundary_257_1");
      const Rc<DxvkShader> second = getVariant<PlainShader>(swapped, "boundary_1_257");

      require(!first->getShaderKey().eq(second->getShaderKey()), "Programs that differ only in word boundaries got the same key");
      require(first.ptr() != second.ptr(), "Programs that differ only in word boundaries shared a shader");
    }
  }
}

int main() {
  using namespace dxvk;

  try {
    const Rc<DxvkInstance> pInstance = new DxvkInstance;
    const Rc<DxvkAdapter> pAdapter = pInstance->enumAdapters(0);
    if (pAdapter == nullptr) {
      std::cout << "SKIPPED: No Vulkan adapter for shader manager tests." << std::endl;
      return 77;
    }
    const Rc<DxvkDevice> pDevice = pAdapter->createDevice(pInstance, pAdapter->features());
    DeviceGuard deviceGuard(pDevice.ptr());
    ShaderManager::getInstance()->setDevice(pDevice.ptr());

    testIdenticalVariantsShareOneShader();
    testDifferentProgramsDoNotShare();
    testDifferentLayoutsDoNotShare();
    testWordBoundaryDifferenceDoesNotShare();

    ShaderManager::destroyInstance();
  } catch (const DxvkError& error) {
    std::cerr << "TEST FAILED: " << error.message() << std::endl;
    return -1;
  } catch (const std::exception& error) {
    std::cerr << "TEST FAILED with exception: " << error.what() << std::endl;
    return -1;
  }

  std::cout << "All shader manager sharing tests passed." << std::endl;
  return 0;
}
