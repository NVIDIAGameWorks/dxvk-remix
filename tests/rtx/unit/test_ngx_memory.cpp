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

#include <iostream>
#include <memory>
#include <string>
#include <vector>

// The NGX wrapper declares its feature classes only when this header comes first, as in the runtime's precompiled header.
#include <nvsdk_ngx.h>

#include "../../test_utils.h"
#include "../../../src/dxvk/dxvk_device.h"
#include "test_device_guard.h"
#include "../../../src/dxvk/dxvk_instance.h"
#include "../../../src/dxvk/rtx_render/rtx_context.h"
#include "../../../src/dxvk/rtx_render/rtx_ngx_wrapper.h"

namespace dxvk {

  Logger Logger::s_instance("test_ngx_memory.log");

  namespace {

    // NGX keeps small one-time allocations, such as caches, after the first create of a feature.
    constexpr int64_t kTolerance = int64_t(64) << 20;
    // The first create under memory pressure grows a pool by up to about 120 MB.
    // The pool stays allocated, and a later release doesn't free it.
    constexpr int64_t kPressurePoolSize = int64_t(192) << 20;
    // The filler leaves this much of the budget free, which is too little for a 4K feature.
    constexpr int64_t kFillHeadroom = int64_t(64) << 20;
    constexpr uint32_t kCycles = 3;

    void require(bool condition, std::string message) {
      if (!condition) {
        throw DxvkError(std::move(message));
      }
    }

    // Records a failed check and continues, so one run shows every leak.
    std::vector<std::string> s_problems;

    void check(bool condition, const std::string& message) {
      if (!condition) {
        std::cout << "PROBLEM: " << message << std::endl;
        s_problems.push_back(message);
      }
    }

    std::string toMB(int64_t size) {
      return std::to_string(size / (int64_t(1) << 20)) + " MB";
    }

    enum class Feature {
      DLSS,
      RayReconstruction,
      NeuralRendering,
      FrameGeneration
    };

    const char* featureName(Feature feature) {
      switch (feature) {
      case Feature::DLSS: return "DLSS";
      case Feature::RayReconstruction: return "DLSS Ray Reconstruction";
      case Feature::NeuralRendering: return "DLSS Neural Rendering";
      case Feature::FrameGeneration: return "DLSS Frame Generation";
      }
      return "Unknown";
    }

    struct TestDevice {
      Rc<DxvkInstance> pInstance;
      Rc<DxvkDevice> pDevice;
      Rc<RtxContext> pContext;
      // The largest device-local heap, which holds video memory.
      uint32_t videoMemoryHeap = 0;
      // A memory type on that heap that is not host visible.
      uint32_t videoMemoryType = 0;

      NGXContext& ngx() {
        return pDevice->getCommon()->metaNGXContext();
      }

      // Returns the driver's usage of the video memory heap, which includes NGX's allocations.
      int64_t heapUsage() const {
        return int64_t(pDevice->adapter()->getMemoryHeapInfo().heaps[videoMemoryHeap].memoryAllocated);
      }

      // Returns DXVK's own allocations on the video memory heap, which NGX's are not part of.
      int64_t dxvkAllocated() const {
        return int64_t(pDevice->getCommon()->memoryManager().getMemoryStats(videoMemoryHeap).totalAllocated());
      }

      int64_t heapBudget() const {
        return int64_t(pDevice->adapter()->getMemoryHeapInfo().heaps[videoMemoryHeap].memoryBudget);
      }

      // Submits the recorded work and waits for it, so NGX's command-buffer work has finished before a measurement.
      void sync() {
        pContext->flushCommandList();
        pDevice->waitForIdle();
      }

      ~TestDevice() {
        // Discarding works even when setup threw before the first command list existed.
        if (pContext != nullptr) {
          pContext->discardRecording();
          pDevice->waitForIdle();
          pContext = nullptr;
        }

        // Nothing else may reference the device once its common objects are destroyed.
        if (pDevice != nullptr) {
          DeviceGuard deviceGuard(pDevice.ptr());
        }
      }
    };

    // Returns false when no adapter is available.
    bool createTestDevice(TestDevice& testDevice) {
      testDevice.pInstance = new DxvkInstance;
      const Rc<DxvkAdapter> pAdapter = testDevice.pInstance->enumAdapters(0);
      if (pAdapter == nullptr) {
        return false;
      }

      const VkPhysicalDeviceMemoryProperties properties = pAdapter->memoryProperties();
      VkDeviceSize largestHeapSize = 0;
      for (uint32_t heap = 0; heap < properties.memoryHeapCount; heap++) {
        if ((properties.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && properties.memoryHeaps[heap].size > largestHeapSize) {
          largestHeapSize = properties.memoryHeaps[heap].size;
          testDevice.videoMemoryHeap = heap;
        }
      }
      for (uint32_t type = 0; type < properties.memoryTypeCount; type++) {
        const VkMemoryType& memoryType = properties.memoryTypes[type];
        if (memoryType.heapIndex == testDevice.videoMemoryHeap && !(memoryType.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
          testDevice.videoMemoryType = type;
          break;
        }
      }

      testDevice.pDevice = pAdapter->createDevice(testDevice.pInstance, pAdapter->features());
      testDevice.pContext = testDevice.pDevice->createRtxContext();
      testDevice.pContext->beginRecording(testDevice.pDevice->createCommandList());
      testDevice.ngx().waitForInitialization();
      return true;
    }

    bool isSupported(TestDevice& testDevice, Feature feature) {
      NGXContext& ngx = testDevice.ngx();
      switch (feature) {
      case Feature::DLSS: return ngx.supportsDLSS();
      case Feature::RayReconstruction: return ngx.supportsRayReconstruction();
      case Feature::NeuralRendering: return ngx.supportsDlssNeuralRendering();
      case Feature::FrameGeneration: return ngx.supportsDLFG();
      }
      return false;
    }

    // Creates the feature through the runtime's wrapper.
    // Upscalers render at the full output size when fullResolution is set, and at a third of it otherwise.
    // Returns no context when the creation fails.
    std::unique_ptr<NGXFeatureContext> createFeature(TestDevice& testDevice, Feature feature, uint32_t width, uint32_t height, bool fullResolution) {
      NGXContext& ngx = testDevice.ngx();
      Rc<DxvkContext> pContext = testDevice.pContext.ptr();
      uint32_t displaySize[2] = { width, height };
      uint32_t renderSize[2] = { fullResolution ? width : width / 3, fullResolution ? height : height / 3 };
      const NVSDK_NGX_PerfQuality_Value quality = fullResolution
        ? NVSDK_NGX_PerfQuality_Value_DLAA
        : NVSDK_NGX_PerfQuality_Value_UltraPerformance;

      bool created = false;
      std::unique_ptr<NGXFeatureContext> pFeature;

      switch (feature) {
      case Feature::DLSS: {
        std::unique_ptr<NGXDLSSContext> pDlss = ngx.createDLSSContext();
        created = pDlss != nullptr && pDlss->initialize(pContext, renderSize, displaySize, true, false, true, false,
                                                        NVSDK_NGX_DLSS_Hint_Render_Preset_Default, quality);
        pFeature = std::move(pDlss);
        break;
      }
      case Feature::RayReconstruction: {
        std::unique_ptr<NGXRayReconstructionContext> pRayReconstruction = ngx.createRayReconstructionContext();
        created = pRayReconstruction != nullptr && pRayReconstruction->initialize(pContext, renderSize, displaySize, true, false, true, false,
                                                                                  NVSDK_NGX_RayReconstruction_Hint_Render_Preset_Default, quality);
        pFeature = std::move(pRayReconstruction);
        break;
      }
      case Feature::NeuralRendering: {
        std::unique_ptr<NGXNeuralRenderingContext> pNeuralRendering = ngx.createDlssNeuralRenderingContext();
        if (pNeuralRendering != nullptr) {
          pNeuralRendering->initialize(pContext, displaySize, false);
          created = pNeuralRendering->isNeuralRenderingInitialized();
        }
        pFeature = std::move(pNeuralRendering);
        break;
      }
      case Feature::FrameGeneration: {
        std::unique_ptr<NGXDLFGContext> pFrameGeneration = ngx.createDLFGContext();
        created = pFrameGeneration != nullptr
          && pFrameGeneration->initialize(pContext, pContext->getCommandList()->getCmdBuffer(DxvkCmdBuffer::ExecBuffer),
                                          displaySize, VK_FORMAT_B8G8R8A8_UNORM, false);
        pFeature = std::move(pFrameGeneration);
        break;
      }
      }

      testDevice.sync();
      return created ? std::move(pFeature) : nullptr;
    }

    // Destroys the feature context, which releases the NGX feature, and waits for the GPU.
    void releaseFeature(TestDevice& testDevice, std::unique_ptr<NGXFeatureContext>& pFeature) {
      pFeature.reset();
      testDevice.sync();
    }

    // Holds plain video memory allocations that leave too little of the budget for a large feature.
    class VideoMemoryFiller {
    public:
      explicit VideoMemoryFiller(TestDevice& testDevice) : m_testDevice(testDevice) { }

      ~VideoMemoryFiller() {
        release();
      }

      // Allocates until the heap usage is within the headroom of the budget.
      void fill(int64_t headroom) {
        const Rc<vk::DeviceFn> pVkd = m_testDevice.pDevice->vkd();
        int64_t blockSize = int64_t(256) << 20;

        while (blockSize >= (int64_t(16) << 20)) {
          const int64_t free = m_testDevice.heapBudget() - m_testDevice.heapUsage();
          if (free <= headroom) {
            break;
          }
          if (free - blockSize < headroom) {
            blockSize /= 2;
            continue;
          }

          VkMemoryAllocateInfo info = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
          info.allocationSize = VkDeviceSize(blockSize);
          info.memoryTypeIndex = m_testDevice.videoMemoryType;
          VkDeviceMemory memory = VK_NULL_HANDLE;
          if (pVkd->vkAllocateMemory(pVkd->device(), &info, nullptr, &memory) != VK_SUCCESS) {
            blockSize /= 2;
            continue;
          }
          m_blocks.push_back(memory);
        }
      }

      void release() {
        const Rc<vk::DeviceFn> pVkd = m_testDevice.pDevice->vkd();
        for (VkDeviceMemory memory : m_blocks) {
          pVkd->vkFreeMemory(pVkd->device(), memory, nullptr);
        }
        m_blocks.clear();
      }

    private:
      TestDevice& m_testDevice;
      std::vector<VkDeviceMemory> m_blocks;
    };

    // Creates and releases the feature at 1080p, and checks that the release returns the memory to within the allowance of the baseline.
    // Returns the heap usage after the release.
    int64_t checkCreateAndRelease(TestDevice& testDevice, Feature feature, int64_t baseline, int64_t allowance, const std::string& label) {
      const int64_t before = testDevice.heapUsage();
      std::unique_ptr<NGXFeatureContext> pFeature = createFeature(testDevice, feature, 1920, 1080, false);
      require(pFeature != nullptr, label + ": the feature could not be created at 1080p");
      const int64_t created = testDevice.heapUsage();
      releaseFeature(testDevice, pFeature);
      const int64_t released = testDevice.heapUsage();

      std::cout << label << ": created +" << toMB(created - before) << ", released to " << toMB(released - baseline)
                << " above the baseline" << std::endl;
      check(released <= baseline + allowance, label + ": memory did not return to the baseline after the release");
      return released;
    }

    // Checks that NGX frees a feature's memory after it is released, both normally and after a create that failed for lack of video memory.
    int testFeature(Feature feature) {
      TestDevice testDevice;
      if (!createTestDevice(testDevice)) {
        std::cout << "SKIPPED: No Vulkan adapter." << std::endl;
        return 77;
      }
      if (!isSupported(testDevice, feature)) {
        std::cout << "SKIPPED: " << featureName(feature) << " is not supported." << std::endl;
        return 77;
      }

      // The first create loads the feature and its caches, so the baseline is taken after it.
      std::unique_ptr<NGXFeatureContext> pWarmUp = createFeature(testDevice, feature, 1920, 1080, false);
      require(pWarmUp != nullptr, "The feature could not be created at 1080p");
      releaseFeature(testDevice, pWarmUp);
      const int64_t baseline = testDevice.heapUsage();
      std::cout << featureName(feature) << ": budget " << toMB(testDevice.heapBudget()) << ", baseline " << toMB(baseline) << std::endl;

      for (uint32_t cycle = 0; cycle < kCycles; cycle++) {
        checkCreateAndRelease(testDevice, feature, baseline, kTolerance, "Cycle " + std::to_string(cycle));
      }

      // Each round makes a 4K create fail for lack of video memory, as a mode change on a full GPU does, then creates the feature normally.
      bool failureForced = false;
      for (uint32_t round = 0; round < kCycles; round++) {
        // The driver reports the filler's usage unreliably, so usage is compared only while it is freed.
        const int64_t beforeFill = testDevice.heapUsage();
        const int64_t dxvkBeforeFill = testDevice.dxvkAllocated();
        VideoMemoryFiller filler(testDevice);
        filler.fill(kFillHeadroom);

        std::unique_ptr<NGXFeatureContext> pFeature = createFeature(testDevice, feature, 3840, 2160, true);
        const bool failed = pFeature == nullptr;
        releaseFeature(testDevice, pFeature);
        filler.release();

        const int64_t afterRound = testDevice.heapUsage();
        const std::string label = "Round " + std::to_string(round);
        std::cout << label << ": the 4K create " << (failed ? "failed" : "succeeded") << ", and " << toMB(afterRound - beforeFill)
                  << " stayed allocated after it, " << toMB(testDevice.dxvkAllocated() - dxvkBeforeFill) << " of it by DXVK" << std::endl;

        failureForced = failureForced || failed;
        const int64_t released = checkCreateAndRelease(testDevice, feature, baseline, kTolerance + kPressurePoolSize, label);

        // The pressure pool stays allocated, so memory that the next release frees is what NGX held from the 4K create.
        std::cout << label << ": the next release freed " << toMB(afterRound - released) << " that the 4K create held" << std::endl;
        check(afterRound - released <= kTolerance, label + ": NGX held memory from the 4K create until the next release");
      }

      if (!failureForced) {
        std::cout << "Note: the 4K create succeeded with video memory full, so no failure was tested." << std::endl;
      }

      if (!s_problems.empty()) {
        std::cerr << "TEST FAILED: " << s_problems.size() << " problems, the first: " << s_problems.front() << std::endl;
        return -1;
      }
      return 0;
    }
  }
}

int main(int argc, char** ppArgv) {
  try {
    // NGX state is process-wide, so each feature runs in its own process.
    dxvk::require(argc == 2, "Pass the feature to test: dlss, rr, nr or fg");
    const std::string name = ppArgv[1];
    if (name == "dlss") {
      return dxvk::testFeature(dxvk::Feature::DLSS);
    }
    if (name == "rr") {
      return dxvk::testFeature(dxvk::Feature::RayReconstruction);
    }
    if (name == "nr") {
      return dxvk::testFeature(dxvk::Feature::NeuralRendering);
    }
    if (name == "fg") {
      return dxvk::testFeature(dxvk::Feature::FrameGeneration);
    }
    dxvk::require(false, "Unknown feature: " + name);
  } catch (const dxvk::DxvkError& error) {
    std::cerr << "TEST FAILED: " << error.message() << std::endl;
    return -1;
  } catch (const std::exception& error) {
    std::cerr << "TEST FAILED with exception: " << error.what() << std::endl;
    return -1;
  }
  return -1;
}
