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

#include <algorithm>
#include <iostream>
#include <string>
#include <thread>

#include "../../test_utils.h"
#include "../../../src/dxvk/dxvk_device.h"
#include "test_device_guard.h"
#include "../../../src/dxvk/dxvk_instance.h"
#include "../../../src/dxvk/dxvk_memory_diagnostics.h"
#include "../../../src/dxvk/rtx_render/rtx_context.h"
#include "../../../src/dxvk/rtx_render/rtx_resources.h"

namespace dxvk {

  Logger Logger::s_instance("test_resize_memory.log");

  namespace {

    constexpr VkExtent3D kTargetExtent = { 1920, 1080, 1 };
    constexpr VkExtent3D kRenderExtent = { 960, 540, 1 };

    void require(bool condition, std::string message) {
      if (!condition) {
        throw DxvkError(std::move(message));
      }
    }

    struct MemoryUsage {
      VkDeviceSize frameBuffersUsed = 0;
      VkDeviceSize allocated = 0;
    };

    uint32_t countFrameBufferFallbacks() {
      const DxvkMemoryDiagnostics& diagnostics = DxvkMemoryDiagnostics::get();
      return diagnostics.getFallbackCount(DxvkMemoryStats::Category::RTXRenderTarget)
        + diagnostics.getFallbackCount(DxvkMemoryStats::Category::RTXBuffer);
    }

    struct TestDevice {
      Rc<DxvkInstance> pInstance;
      Rc<DxvkDevice> pDevice;
      Rc<RtxContext> pContext;
      // The largest device-local heap, which holds the frame buffers.
      uint32_t videoMemoryHeap = 0;

      Resources& resources() {
        return pDevice->getCommon()->getResources();
      }

      VkDeviceSize chunkSize() const {
        return VkDeviceSize(pInstance->options().deviceLocalMemoryChunkSizeMB) << 20;
      }

      MemoryUsage measure() const {
        const DxvkMemoryStats& stats = pDevice->getCommon()->memoryManager().getMemoryStats(videoMemoryHeap);
        MemoryUsage usage;
        usage.frameBuffersUsed = stats.usedByCategory(DxvkMemoryStats::Category::RTXRenderTarget)
                               + stats.usedByCategory(DxvkMemoryStats::Category::RTXBuffer);
        usage.allocated = stats.totalAllocated();
        return usage;
      }

      void resize(const VkExtent3D& renderExtent, const VkExtent3D& targetExtent) {
        resources().onResize(pContext.ptr(), renderExtent, targetExtent);
      }

      // Frees everything that only a command list still holds, and returns the memory still in use.
      MemoryUsage settle() {
        pContext->flushCommandList();
        pDevice->waitForIdleAndReleaseResources();
        return measure();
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

      testDevice.pDevice = pAdapter->createDevice(testDevice.pInstance, pAdapter->features());
      testDevice.pContext = testDevice.pDevice->createRtxContext();
      testDevice.pContext->beginRecording(testDevice.pDevice->createCommandList());
      return true;
    }

    // Records the highest memory use seen before each image or buffer is created on this thread.
    class PeakProbe {
    public:
      explicit PeakProbe(const TestDevice& testDevice)
      : m_testDevice(testDevice), m_pVkd(testDevice.pDevice->vkd()), m_pCreateImage(m_pVkd->vkCreateImage),
        m_pCreateBuffer(m_pVkd->vkCreateBuffer), m_threadId(std::this_thread::get_id()) {
        s_pActiveProbe = this;
        m_pVkd->vkCreateImage = createImage;
        m_pVkd->vkCreateBuffer = createBuffer;
      }

      ~PeakProbe() {
        m_pVkd->vkCreateImage = m_pCreateImage;
        m_pVkd->vkCreateBuffer = m_pCreateBuffer;
        s_pActiveProbe = nullptr;
      }

      // Includes the memory in use when the peak is read, which covers the last allocation.
      MemoryUsage peak() {
        sample();
        return m_peak;
      }

    private:
      void sample() {
        if (std::this_thread::get_id() != m_threadId) {
          return;
        }
        const MemoryUsage usage = m_testDevice.measure();
        m_peak.frameBuffersUsed = std::max(m_peak.frameBuffersUsed, usage.frameBuffersUsed);
        m_peak.allocated = std::max(m_peak.allocated, usage.allocated);
      }

      static VKAPI_ATTR VkResult VKAPI_CALL createImage(VkDevice device, const VkImageCreateInfo* pInfo,
                                                        const VkAllocationCallbacks* pCallbacks, VkImage* pImage) {
        s_pActiveProbe->sample();
        return s_pActiveProbe->m_pCreateImage(device, pInfo, pCallbacks, pImage);
      }

      static VKAPI_ATTR VkResult VKAPI_CALL createBuffer(VkDevice device, const VkBufferCreateInfo* pInfo,
                                                         const VkAllocationCallbacks* pCallbacks, VkBuffer* pBuffer) {
        s_pActiveProbe->sample();
        return s_pActiveProbe->m_pCreateBuffer(device, pInfo, pCallbacks, pBuffer);
      }

      inline static PeakProbe* s_pActiveProbe = nullptr;
      const TestDevice& m_testDevice;
      Rc<vk::DeviceFn> m_pVkd;
      PFN_vkCreateImage m_pCreateImage;
      PFN_vkCreateBuffer m_pCreateBuffer;
      std::thread::id m_threadId;
      MemoryUsage m_peak;
    };

    std::string toMB(VkDeviceSize size) {
      return std::to_string(size >> 20) + " MB";
    }

    // Resizes, and checks that the old frame buffers were freed before the new ones were allocated.
    // Returns the memory in use after the resize.
    MemoryUsage resizeWithoutOverlap(TestDevice& testDevice, const VkExtent3D& renderExtent, const VkExtent3D& targetExtent, const char* pLabel) {
      // The current command list holds the frame buffers, as the previous frame's list does in a game.
      const MemoryUsage before = testDevice.measure();
      MemoryUsage peak;
      {
        PeakProbe probe(testDevice);
        testDevice.resize(renderExtent, targetExtent);
        peak = probe.peak();
      }

      // Old frame buffers that a command list still held would be freed here, so they are not counted as part of the new set.
      const MemoryUsage after = testDevice.settle();

      std::cout << pLabel << ": frame buffers " << toMB(before.frameBuffersUsed) << " -> " << toMB(after.frameBuffersUsed)
                << " (peak " << toMB(peak.frameBuffersUsed) << "), allocated " << toMB(before.allocated) << " -> "
                << toMB(after.allocated) << " (peak " << toMB(peak.allocated) << ")" << std::endl;

      // The frame buffers are freed before any new one is created, so the peak never holds both sets.
      require(peak.frameBuffersUsed <= std::max(before.frameBuffersUsed, after.frameBuffersUsed),
              std::string(pLabel) + ": the old and new frame buffers were in memory at the same time");

      // Chunks are allocated whole, so the allocated peak may pass the larger set by part of one chunk.
      require(peak.allocated <= std::max(before.allocated, after.allocated) + testDevice.chunkSize(),
              std::string(pLabel) + ": memory for the old frame buffers was not returned before the new ones were allocated");
      return after;
    }

    int testResizeFreesBeforeAllocating() {
      TestDevice testDevice;
      if (!createTestDevice(testDevice)) {
        std::cout << "SKIPPED: No Vulkan adapter." << std::endl;
        return 77;
      }

      testDevice.resize(kRenderExtent, kTargetExtent);

      // A live object-picking image is recreated at the new size, so the GBuffer keeps writing object IDs.
      Resources::RaytracingOutput& output = testDevice.resources().getRaytracingOutput();
      Rc<DxvkContext> pContext = testDevice.pContext.ptr();
      output.m_downscaled.primaryObjectPicking = Resources::createObjectPickingImage(pContext, kRenderExtent);

      const MemoryUsage initial = testDevice.measure();
      require(initial.frameBuffersUsed != 0, "The first resize allocated no frame buffers");

      // A DLSS mode change only changes the render resolution.
      const VkExtent3D higherRenderExtent = { 1280, 720, 1 };
      // Frame begin allocates the UV-bounds image, so a resize must free it and leave it empty.
      output.m_downscaled.sharedTextureCoordBounds =
        Resources::createImageResource(pContext, "shared texture coordinate bounds", kRenderExtent, VK_FORMAT_R16G16B16A16_SFLOAT);
      resizeWithoutOverlap(testDevice, higherRenderExtent, kTargetExtent, "Render resolution change");
      require(output.m_downscaled.sharedTextureCoordBounds.image == nullptr && output.m_downscaled.sharedTextureCoordBounds.view == nullptr,
              "The UV-bounds image survived the render resolution change");
      require(output.m_downscaled.primaryObjectPicking.isValid() && output.m_downscaled.primaryObjectPicking.image->info().extent == higherRenderExtent,
              "The object-picking image was not recreated at the new render resolution");

      // A window resize changes both resolutions.
      resizeWithoutOverlap(testDevice, { 1280, 720, 1 }, { 2560, 1440, 1 }, "Output resolution change");

      // Returning to the first resolutions returns the memory the larger sets used.
      const MemoryUsage returned = resizeWithoutOverlap(testDevice, kRenderExtent, kTargetExtent, "Return to the first resolutions");
      require(returned.frameBuffersUsed == initial.frameBuffersUsed, "Frame-buffer memory did not return to its first level");
      require(returned.allocated <= initial.allocated + testDevice.chunkSize(), "Allocated memory did not return to its first level");
      return 0;
    }

    // A GPU that holds one set of frame buffers, but not two, keeps every resize in video memory.
    int testResizeFitsUnderHeapCap() {
      TestDevice testDevice;
      if (!createTestDevice(testDevice)) {
        std::cout << "SKIPPED: No Vulkan adapter." << std::endl;
        return 77;
      }

      const MemoryUsage empty = testDevice.measure();
      testDevice.resize(kRenderExtent, kTargetExtent);
      const MemoryUsage initial = testDevice.measure();
      require(countFrameBufferFallbacks() == 0, "The frame buffers fell back to system memory before the heap was capped");

      // Leaves room for half a second set of frame buffers.
      const VkDeviceSize setSize = initial.allocated - empty.allocated;
      const uint32_t capMB = uint32_t((initial.allocated + setSize / 2) >> 20);
      std::cout << "Heap capped at " << capMB << " MB, with " << toMB(setSize) << " of frame buffers allocated" << std::endl;

      using FaultInjection = DxvkMemoryDiagnostics::FaultInjection;
      const RtxOptionLayer* pLayer = RtxOptionLayer::getEnvironmentLayer();
      FaultInjection::deviceLocalHeapLimitMBObject().setImmediately(capMB, pLayer);

      // A slightly different resolution needs a set of the same size.
      testDevice.resize({ 960, 544, 1 }, kTargetExtent);
      require(countFrameBufferFallbacks() == 0, "Frame buffers fell back to system memory while the old set was still allocated");

      testDevice.resize(kRenderExtent, kTargetExtent);
      require(countFrameBufferFallbacks() == 0, "Frame buffers fell back to system memory when returning to the first resolution");

      FaultInjection::deviceLocalHeapLimitMBObject().setImmediately(0, pLayer);
      return 0;
    }
  }
}

int main(int argc, char** ppArgv) {
  try {
    // The heap cap and the fallback count are process-wide, so each case runs in its own process.
    if (argc == 2 && std::string(ppArgv[1]) == "--heap-cap") {
      return dxvk::testResizeFitsUnderHeapCap();
    }
    dxvk::require(argc == 1, "Unknown test arguments");
    return dxvk::testResizeFreesBeforeAllocating();
  } catch (const dxvk::DxvkError& error) {
    std::cerr << "TEST FAILED: " << error.message() << std::endl;
    return -1;
  } catch (const std::exception& error) {
    std::cerr << "TEST FAILED with exception: " << error.what() << std::endl;
    return -1;
  }
}
