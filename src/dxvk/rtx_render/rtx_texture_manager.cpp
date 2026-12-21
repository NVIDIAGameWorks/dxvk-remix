/*
* Copyright (c) 2022-2023, NVIDIA CORPORATION. All rights reserved.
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

#include "dxvk_device.h"
#include "rtx_texture_manager.h"
#include "../../util/thread.h"
#include "../../util/rc/util_rc_ptr.h"
#include "../../util/util_global_time.h"
#include "dxvk_context.h"
#include "dxvk_scoped_annotation.h"
#include <chrono>
#include "MathLib/MathLib.h" // _mm_prefetch on x64 and, through sse2neon, on ARM64

#include "rtx_asset_data_manager.h"
#include "rtx_bindless_resource_manager.h"
#include "rtx_file_watch.h"
#include "rtx_texture.h"
#include "rtx_io.h"
#include "rtx_staging_ring.h"


namespace dxvk {


  size_t g_streamedTextures_budgetBytes = 0;
  size_t g_streamedTextures_usedBytes   = 0;

  constexpr size_t Megabytes = 1024 * 1024;

  static size_t calcTextureMemoryBudget_Megabytes(DxvkDevice* device);

  static size_t stagingBufferSize_Bytes() {
    return std::max(32, RtxOptions::TextureManager::stagingBufferSizeMiB()) * 1024 * 1024;
  }


#define SAMPLER_FEEDBACK_RELATED_PER_TEX 8


  namespace {

    // A staging buffer slice that holds the data of a single mip.
    struct ReadyToCopyMip {
      DxvkBufferSlice srcBuffer;
      VkExtent3D      mipExtent;
      uint32_t        mipLevel;
    };

    // A range of mips to copy to the 'dstTexture'.
    // So that the Vulkan thread would only call 'vkCmdCopyBufferToImage'.
    struct ReadyToCopy {
      Rc<ManagedTexture>          dstTexture;
      std::vector<ReadyToCopyMip> mips; // TODO: fixed size instead of dynamic std::vector
      uint16_t                    mip_begin;
      uint16_t                    mip_end;
      RtxStagingRing*             stagingbuf;
      // A texture whose data could not be read is already marked failed, and is never copied.
      bool                        failed = false;
    };

    // A range of mips to copy to the 'dstTexture'.
    // A specialization for RTXIO.
    struct ReadyToCopy_RTXIO {
      Rc<ManagedTexture>  dstTexture;
      Rc<DxvkImageView>   rtxioDst;
      uint16_t            mip_begin;
      uint16_t            mip_end;
      uint64_t            completionSyncpt;
      // A failed load is never published, and only holds rtxioDst until its enqueued reads complete.
      bool                failed;
    };


    // Size in bytes required to upload a range of mips for the given asset.
    size_t calcSizeForAsset(
      const AssetData& asset,
      const uint32_t mipLevels_begin,
      const uint32_t mipLevels_end /* non-inclusive */ ) {
      const DxvkFormatInfo* formatInfo = imageFormatInfo(asset.info().format);

      size_t resultSize = 0;
      for (uint32_t level = mipLevels_begin; level < mipLevels_end; ++level) {
        const VkExtent3D levelExtent = util::computeMipLevelExtent(asset.info().extent, level);

        // Align image extent to a full block. This is necessary in
        // case the image size is not a multiple of the block size.
        VkExtent3D elementCount = util::computeBlockCount(levelExtent, formatInfo->blockSize);
        elementCount.depth *= asset.info().numLayers;

        // Allocate staging buffer memory for the image data. The
        // pixels or blocks will be tightly packed within the buffer.
        resultSize += dxvk::align(
          formatInfo->elementSize * util::flattenImageExtent(elementCount),
          CACHE_LINE_SIZE);
      }
      return resultSize;
    }


    // Fill staging buffer with the data from an asset.
    std::vector<ReadyToCopyMip> dmaCopyDataToStaging(
      const DxvkBufferSlice& stagingDst,
      AssetData& asset,
      const uint32_t mipLevels_begin,
      const uint32_t mipLevels_end /* non-inclusive */) {

      assert(mipLevels_begin < mipLevels_end);
      assert(stagingDst.length() >= calcSizeForAsset(asset, mipLevels_begin, mipLevels_end));

      auto readyMips = std::vector<ReadyToCopyMip>{};
      readyMips.reserve(mipLevels_end - mipLevels_begin);

      // Upload data through a staging buffer. Special care needs to
      // be taken when dealing with compressed image formats: Rather
      // than copying pixels, we'll be copying blocks of pixels.
      const DxvkFormatInfo* formatInfo = imageFormatInfo(asset.info().format);

      size_t levelByteOffset = 0;
      for (uint32_t level = mipLevels_begin; level < mipLevels_end; ++level) {
        const void* levelData = asset.data(0, level);
        if (levelData == nullptr) {
          // Thrown so that the upload fails, instead of marking a texture that received no pixels as resident
          throw DxvkError("Texture mip data is unavailable.");
        }

        const VkExtent3D levelExtent = util::computeMipLevelExtent(asset.info().extent, level);

        // Align image extent to a full block. This is necessary in
        // case the image size is not a multiple of the block size.
        VkExtent3D elementCount = util::computeBlockCount(levelExtent, formatInfo->blockSize);
        elementCount.depth *= asset.info().numLayers;

        const uint32_t pitchPerRow   = elementCount.width * formatInfo->elementSize;
        const uint32_t pitchPerLayer = pitchPerRow * elementCount.height;

        // Allocate staging buffer memory for the image data. The
        // pixels or blocks will be tightly packed within the buffer.
        auto levelByteSize = dxvk::align(
          formatInfo->elementSize * util::flattenImageExtent(elementCount),
          CACHE_LINE_SIZE);

        assert(levelByteOffset % CACHE_LINE_SIZE == 0);
        auto dstSlice = stagingDst.subSlice(levelByteOffset, levelByteSize);


        util::packImageData(
         dstSlice.mapPtr(0),
          levelData,
          elementCount,
          formatInfo->elementSize,
          pitchPerRow,
          pitchPerLayer);
        levelByteOffset += levelByteSize;

        readyMips.push_back(ReadyToCopyMip{
          /* .srcBuffer = */ dstSlice,
          /* .mipExtent = */ levelExtent,
          /* .mipLevel  = */ level - mipLevels_begin,
        });
      }

      return readyMips;
    }


    template<
      typename Allocator,
      std::enable_if_t<std::is_same_v<Allocator, RtxStagingRing> || 
                       std::is_same_v<Allocator, DxvkStagingBuffer>, int> = 0
    >
    ReadyToCopy makeStagingForTextureAsset(Allocator& allocator, const Rc<ManagedTexture>& tex) {
      ScopedCpuProfileZone();

      const auto [mip_begin, mip_end] = tex->calcRequiredMips_BeginEnd();

      DxvkBufferSlice stagingDst = allocator.alloc(
        CACHE_LINE_SIZE, 
        calcSizeForAsset(*tex->m_assetData, mip_begin, mip_end)
      );
      if (!stagingDst.defined()) {
        return {};
      }

      auto ready = ReadyToCopy{
        /* .dstTexture = */ tex,
        /* .mips       = */ {},
        /* .mip_begin  = */ mip_begin,
        /* .mip_end    = */ mip_end,
        /* .stagingbuf = */ (RtxStagingRing*)(std::is_same_v<Allocator, RtxStagingRing> ? (void*)&allocator : nullptr),
      };

      // Only this texture fails, so that the textures queued behind it are still uploaded.
      const auto failTexture = [&](const char* reason) {
        tex->m_state = ManagedTexture::State::kFailed;

        // Nothing will be submitted from the slice, so its temporary reference is released here.
        if (ready.stagingbuf != nullptr) {
          ready.stagingbuf->onSliceSubmitToCmd();
        }
        ready.failed = true;
        Logger::err(str::format("Unable to read texture data: ", tex->m_assetData->info().filename, ". ", reason));
      };

      try {
        ready.mips = dmaCopyDataToStaging(stagingDst, *tex->m_assetData, mip_begin, mip_end);
      } catch (const DxvkError& e) {
        failTexture(e.message().c_str());
      } catch (const std::exception& e) {
        failTexture(e.what());
      }

      // Evict all but the tail.
      // This also runs for a failed texture, so the mips read before the failure are not kept.
      for (uint32_t level = mip_begin;
        level < std::clamp<uint32_t>(mip_end, 0, tex->m_assetData->info().tailStartLevel()); ++level) {
        tex->m_assetData->evictCache(0, level);
      }

      // Release asset source to keep the number of open file low
      tex->m_assetData->releaseSource();
      return ready;
    }


    const char* makeDebugTextureName(const char* filename) {
      if (filename) {
        const char* lastSlash     = strrchr(filename, '/');
        const char* lastBackslash = strrchr(filename, '\\');
        const char* lastSeparator = (lastSlash > lastBackslash) ? lastSlash : lastBackslash;
        if (lastSeparator) {
          assert(*(lastSeparator + 1) != '\0');
          return lastSeparator + 1;
        }
      }
      return filename;
    }


    Rc<DxvkImageView> allocDeviceImage(
      DxvkDevice* device,
      const Rc<AssetData>& asset,
      DxvkImageCreateInfo desc,
      const uint32_t mipLevels_begin,
      const uint32_t mipLevels_end // non-inclusive
    ) {
      assert(mipLevels_begin < mipLevels_end);
      const uint32_t mipLevels = mipLevels_end - mipLevels_begin;

      desc.extent = util::computeMipLevelExtent(asset->info().extent, mipLevels_begin);
      desc.mipLevels = mipLevels;
      desc.layout = VK_IMAGE_LAYOUT_UNDEFINED;

#ifndef NDEBUG
      const char* debugName = makeDebugTextureName(asset->info().filename);
#else
      const char* debugName = "material texture";
#endif

      Rc<DxvkImage> imgAlloc = device->createImage(
        desc,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        DxvkMemoryStats::Category::RTXMaterialTexture,
        debugName);

      DxvkImageViewCreateInfo viewInfo{};
      {
        viewInfo.type = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        viewInfo.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.minLevel = 0;
        viewInfo.numLevels = mipLevels;
        viewInfo.minLayer = 0;
        viewInfo.numLayers = desc.numLayers;
        viewInfo.format = desc.format;
      }
      return device->createImageView(imgAlloc, viewInfo);
    }


    void copyStagingToDevice(DxvkContext* ctx,
                             DxvkBarrierSet& execBarriers,
                             DxvkBarrierSet& execAcquires,
                             const ReadyToCopy& ready) {
      Rc<DxvkCommandList> cmd = ctx->getCommandList();

      const Rc<DxvkImage>& image = ready.dstTexture->m_currentMipView->image();

      if (image->info().layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        ctx->changeImageLayout(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      }

      for (const ReadyToCopyMip& level : ready.mips) {

        const auto subresources = VkImageSubresourceLayers{
          VK_IMAGE_ASPECT_COLOR_BIT,
          level.mipLevel,
          0,
          image->info().numLayers,
        };
        assert(image->info().numLayers == ready.dstTexture->m_assetData->info().numLayers); // paranoia

        const auto stagingHandle = level.srcBuffer.getSliceHandle();

        // from DxvkContext::updateImage

        // Prepare the image layout. If the given extent covers
        // the entire image, we may discard its previous contents.
        auto subresourceRange = vk::makeSubresourceRange(subresources);
        {
          subresourceRange.aspectMask = image->formatInfo()->aspectMask;
        }

        ctx->prepareImage(execBarriers, image, subresourceRange);

        if (execBarriers.isImageDirty(image, subresourceRange, DxvkAccess::Write)) {
          execBarriers.recordCommands(cmd);
        }

        // Initialize the image if the entire subresource is covered
        VkImageLayout imageLayoutInitial = image->info().layout;
        VkImageLayout imageLayoutTransfer = image->pickLayout(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

        if (image->isFullSubresource(subresources, level.mipExtent)) {
          imageLayoutInitial = VK_IMAGE_LAYOUT_UNDEFINED;
        }

        if (imageLayoutTransfer != imageLayoutInitial) {
          execAcquires.accessImage(
            image,
            subresourceRange,
            imageLayoutInitial,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0,
            imageLayoutTransfer,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT);
        }

        execAcquires.recordCommands(cmd);

        // Copy contents of the staging buffer into the image.
        // Since our source data is tightly packed, we do not
        // need to specify any strides.
        VkBufferImageCopy region;
        {
          region.bufferOffset = stagingHandle.offset;
          region.bufferRowLength = 0;
          region.bufferImageHeight = 0;
          region.imageSubresource = subresources;
          region.imageOffset = { 0, 0, 0 };
          region.imageExtent = level.mipExtent;
        }

        cmd->cmdCopyBufferToImage(
          DxvkCmdBuffer::ExecBuffer,
          stagingHandle.handle,
          image->handle(),
          imageLayoutTransfer,
          1,
          &region);

        // Transition image back into its optimal layout
        execBarriers.accessImage(
          image,
          subresourceRange,
          imageLayoutTransfer,
          VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_ACCESS_TRANSFER_WRITE_BIT,
          image->info().layout,
          image->info().stages,
          image->info().access);

        cmd->trackResource<DxvkAccess::Read>(level.srcBuffer.buffer());
      }

      cmd->trackResource<DxvkAccess::Write>(ready.dstTexture->m_currentMipView);
    }


    void flushRtxIo(bool async) {
#ifdef WITH_RTXIO
      if (RtxIo::enabled()) {
        RtxIo::get().flush(async);
      }
#endif
    }


    template<typename T, typename Predicate>
    void erase_ifv(std::vector<T>& target, Predicate eraseIfTrue) {
      auto it = std::remove_if(target.begin(), target.end(), eraseIfTrue);
      auto r = target.end() - it;
      target.erase(it, target.end());
    }

    
    struct RcHasher { size_t operator()(const Rc<ManagedTexture>& s) const { return (size_t)s.ptr(); } };

  } // unnamed namespace


  // AsyncRunner begin


  // Spawns a low-priority thread that loads files, allocates the staging memory for them with a fixed-size allocator,
  // and returns ready-to-copy mip-chains to the Vulkan thread.
  // Enforces strong limits on allocator and amount of textures sent to Vulkan thread, to avoid stutter.
  struct AsyncRunner {

    static constexpr uint32_t MAX_TEXTURE_UPLOADS_PER_FRAME = 32;

    explicit AsyncRunner(const Rc<DxvkDevice>& device)
      : m_ringbuf{ device, stagingBufferSize_Bytes() }
      , m_synchronousAlloc{ device, 4 * Megabytes }
      , m_requiresShutdown{ false }
      , m_thread{ dxvk::thread{ [this] { this->asyncLoop(); } } }
    {
      m_thread.set_priority(ThreadPriority::Lowest);
    }

    ~AsyncRunner() {
      if (!m_requiresShutdown.load()) {
        {
          // Both worker waits re-check m_requiresShutdown under their own mutex, so the flag is
          // published under both: a store made outside a wait mutex can land between a false
          // predicate and the worker sleeping, and the notify would then be dropped. The
          // ready-upload wait is otherwise only released by the render thread
          // (submitTexturesToDeviceLocal), which no longer runs during teardown.
          auto lProcess = std::unique_lock{ m_texturesToProcess_mutex };
          auto lReady = std::unique_lock{ m_readyTextures_mutex };
          m_requiresShutdown.store(true);
        }
        m_texturesToProcess_cond.notify_all();
        m_readyTextures_cond.notify_all();
      }
      if (m_thread.joinable()) {
        m_thread.join();
      }
    }

    AsyncRunner(const AsyncRunner&) = delete;
    AsyncRunner(AsyncRunner&&) noexcept = delete;
    AsyncRunner& operator=(const AsyncRunner&) = delete;
    AsyncRunner& operator=(AsyncRunner&&) noexcept = delete;

    void queueAdd(const Rc<ManagedTexture>& tex, bool allowAsync);
    std::vector<ReadyToCopy> retrieveReadyToUploadTextures();

    dxvk::mutex m_assetInfoMutex{};

  private:
    void asyncLoop(); // boilerplate

  private:
    // has a limited budget, returns nothing if fails
    RtxStagingRing            m_ringbuf;

    // assumed to have an unlimited budget, never fails
    DxvkStagingBuffer         m_synchronousAlloc;

    std::atomic<bool>         m_requiresShutdown;
    dxvk::thread              m_thread;

    dxvk::mutex               m_texturesToProcess_mutex;
    dxvk::condition_variable  m_texturesToProcess_cond;
    std::unordered_set<Rc<ManagedTexture>, RcHasher> m_texturesToProcess; // TODO: remove set?

    dxvk::mutex               m_readyTextures_mutex;
    dxvk::condition_variable  m_readyTextures_cond;
    std::vector<ReadyToCopy>  m_readyTextures;
  };


  void AsyncRunner::queueAdd(const Rc<ManagedTexture>& tex, bool async) {
    assert(tex->m_state == ManagedTexture::State::kQueuedForUpload);
    if (async) {
      assert(!m_requiresShutdown.load());
      auto l = std::unique_lock{ m_texturesToProcess_mutex };
      m_texturesToProcess.emplace(tex);
      m_texturesToProcess_cond.notify_one();
    } else {
      auto l = std::unique_lock{ m_readyTextures_mutex };
      // In CI, we need to overwrite existing ready requests, never wait even a frame for textures that are kQueuedForUpload
      if (!RtxOptions::asyncAssetLoading() && tex->m_state == ManagedTexture::State::kQueuedForUpload) {
        erase_ifv(m_readyTextures, [&tex](const ReadyToCopy& r) { return r.dstTexture == tex; });
        tex->m_state = ManagedTexture::State::kVidMem;
      }
      try {
        m_readyTextures.push_back(makeStagingForTextureAsset(m_synchronousAlloc, tex));
        assert(m_readyTextures.back().dstTexture.ptr());
      } catch (...) {
        tex->m_state = ManagedTexture::State::kFailed;
      }
    }
  }


  std::vector<ReadyToCopy> AsyncRunner::retrieveReadyToUploadTextures() {
    auto l = std::unique_lock{ m_readyTextures_mutex };

    std::vector<ReadyToCopy> c = std::move(m_readyTextures);
    m_readyTextures_cond.notify_one();
    return c;
  }


  void AsyncRunner::asyncLoop() {
    env::setThreadName("rtx-texture-async");
    try {
      while (true) {
        if (m_requiresShutdown.load()) {
          break;
        }

        Rc<ManagedTexture> itemToProcess{};
        {
          auto l = std::unique_lock{ m_texturesToProcess_mutex };

          m_texturesToProcess_cond.wait(l, [this]() {
            // proceed if non-empty, or if teardown has been requested
            return !m_texturesToProcess.empty() || m_requiresShutdown.load();
          });

          if (m_requiresShutdown.load()) {
            break;
          }

          if (!m_texturesToProcess.empty()) {
            itemToProcess = std::move(*m_texturesToProcess.begin());
            m_texturesToProcess.erase(m_texturesToProcess.begin());
          }
        }

        if (!itemToProcess.ptr()) {
          continue;
        }

        // wait a bit, to not over-commit texture uploads in a single frame
        {
          auto l = std::unique_lock{ m_readyTextures_mutex };
          m_readyTextures_cond.wait(l, [this]() {
            return m_readyTextures.size() < MAX_TEXTURE_UPLOADS_PER_FRAME || m_requiresShutdown.load();
          });
        }

        // Released by teardown rather than by the render thread draining uploads: drop the
        // item, nothing will ever consume it.
        if (m_requiresShutdown.load()) {
          break;
        }

        ReadyToCopy ready;
        try {
          {
            // we need to lock, as 'makeStagingForTextureAsset' need to access 'ManagedTexture::m_assetData'
            // which may be modified by other threads (e.g. file hot reload)
            auto lockAssetInfo = std::unique_lock{ m_assetInfoMutex };

            // NOTE: using a ring buffer to alloc staging memory;
            //       it has a high chance of alloc fail -- until other threads return
            //       memory back to the ring buffer (i.e. after finishing staging->vidmem copy)
            ready = makeStagingForTextureAsset(m_ringbuf, itemToProcess);
          }

          while (!ready.dstTexture.ptr()) {
            // Ring memory is only recycled once submitted copies retire, which needs the
            // render thread; during teardown that never happens, so bail out instead of
            // spinning forever and wedging the join in ~AsyncRunner.
            if (m_requiresShutdown.load()) {
              return;
            }
            // alloc failed, retry after wait
            this_thread::yield();

            // repeat
            auto lockAssetInfo = std::unique_lock{ m_assetInfoMutex };
            ready = makeStagingForTextureAsset(m_ringbuf, itemToProcess);
          }

          auto l = std::unique_lock{ m_readyTextures_mutex };
          m_readyTextures.push_back(std::move(ready));
        } catch (...) {
          itemToProcess->m_state = ManagedTexture::State::kFailed;
          if (ready.dstTexture.ptr() != nullptr && !ready.failed) {
            // The slice was not queued, so its temporary reference is released here.
            ready.stagingbuf->onSliceSubmitToCmd();
          }
        }
      }
    } catch (const DxvkError& e) {
      Logger::err(str::format("Exception on rtx-texture-async thread!"));
      Logger::err(e.message());
    }
  }


  // AsyncRunner end


  // AsyncRunner_RTXIO begin

  
#ifdef WITH_RTXIO
  // Spawns a separate thread that sends requests to RTXIO library,
  // needed to avoid situations when RTXIO blocks the Vulkan thread (calling thread).
  struct AsyncRunner_RTXIO {
    AsyncRunner_RTXIO(const AsyncRunner_RTXIO&) = delete;
    AsyncRunner_RTXIO(AsyncRunner_RTXIO&&) noexcept = delete;
    AsyncRunner_RTXIO& operator=(const AsyncRunner_RTXIO&) = delete;
    AsyncRunner_RTXIO& operator=(AsyncRunner_RTXIO&&) noexcept = delete;

    
    explicit AsyncRunner_RTXIO(const Rc<DxvkDevice>& device)
      : m_device{ device }
      , m_requiresShutdown{ false }
      , m_thread{ dxvk::thread{ [this] { this->asyncLoop(); } } }
      , m_texturesToProcess_count{ 0 }
      , m_requiresSyncFlush{ false }
    {
      m_thread.set_priority(ThreadPriority::Lowest);
    }


    ~AsyncRunner_RTXIO() {
      if (!m_requiresShutdown.load()) {
        {
          // Published under the mutex of the worker's only wait, so the notify below cannot be
          // dropped by a store that lands after the wait predicate was evaluated.
          auto l = std::unique_lock{ m_texturesToProcess_mutex };
          m_requiresShutdown.store(true);
        }
        m_texturesToProcess_cond.notify_all();
      }
      if (m_thread.joinable()) {
        m_thread.join();
      }
    }


    void syncPoint(bool blockUntilQueueIsEmpty) {
      if (blockUntilQueueIsEmpty) {
        while (m_texturesToProcess_count.load() != 0) {
          _mm_pause();
        }
      }

      if (blockUntilQueueIsEmpty || m_requiresSyncFlush) {
        // If there is any non-async request in flight,
        // dispatch the RTX IO job synchronously
        flushRtxIo(false);
        m_requiresSyncFlush = false;
      }
    }


    void queueAdd(const Rc<ManagedTexture>& tex, bool async) {
      assert(!m_requiresShutdown.load());
      assert(tex->m_state == ManagedTexture::State::kQueuedForUpload);
      if (!async) {
        m_requiresSyncFlush = true;
      }
      auto l = std::unique_lock{ m_texturesToProcess_mutex };
      m_texturesToProcess.emplace(tex);
      m_texturesToProcess_count = uint32_t(m_texturesToProcess.size());
      m_texturesToProcess_cond.notify_one();
    }


    void asyncLoop() {
      env::setThreadName("rtx-texture-async-rtxio");
      try {
        while (true) {
          if (m_requiresShutdown.load()) {
            break;
          }
          if (!RtxIo::enabled()) {
            break;
          }

          Rc<ManagedTexture> itemToProcess{};
          {
            auto l = std::unique_lock{ m_texturesToProcess_mutex };

            while (m_texturesToProcess.empty() && !m_requiresShutdown.load()) {
              m_texturesToProcess_cond.wait(l);

              l.unlock();
              flushRtxIo(true);
              l.lock();
            }

            if (m_requiresShutdown.load()) {
              break;
            }

            if (!m_texturesToProcess.empty()) {
              itemToProcess = std::move(*m_texturesToProcess.begin());
              m_texturesToProcess.erase(m_texturesToProcess.begin());
              m_texturesToProcess_count = uint32_t(m_texturesToProcess.size());
            }
          }

          const auto [mip_begin, mip_end] = itemToProcess->calcRequiredMips_BeginEnd();
          auto rtxioDst = allocDeviceImage(m_device.ptr(),
                                           itemToProcess->m_assetData,
                                           itemToProcess->imageCreateInfo(),
                                           mip_begin,
                                           mip_end);
          uint64_t completionSyncpt = 0;
          const bool loaded = loadTextureRtxIo(itemToProcess, rtxioDst, mip_begin, mip_end, completionSyncpt);

          if (!loaded) {
            Logger::err(str::format("RTX IO failed to load texture: ", itemToProcess->m_assetData->info().filename));
            itemToProcess->m_state = ManagedTexture::State::kFailed;
          }

          {
            auto l = std::unique_lock{ m_waitingList_mutex };
            m_waitingList.push_back(ReadyToCopy_RTXIO{
              /* .dstTexture       = */ itemToProcess,
              /* .rtxioDst         = */ rtxioDst,
              /* .mip_begin        = */ mip_begin,
              /* .mip_end          = */ mip_end,
              /* .completionSyncpt = */ completionSyncpt,
              /* .failed           = */ !loaded,
            });
          }
        }
      } catch (const DxvkError& e) {
        Logger::err(str::format("Exception on rtx-texture-async-rtxio thread!"));
        Logger::err(e.message());
      }
    }


    bool finalizeReadyRtxioTextures(DxvkContext* ctx) {
      auto l_canBeRemovedFromWaiting = [ctx](ReadyToCopy_RTXIO& ready) -> bool {
        // RTX IO writes rtxioDst until completionSyncpt, so the item keeps it referenced until then.
        if (!RtxIo::get().isComplete(ready.completionSyncpt)) {
          return false;
        }
        Rc<ManagedTexture>& tex = ready.dstTexture;
        if (ready.failed || tex->m_state != ManagedTexture::State::kQueuedForUpload) {
          return true;
        }
        if (ctx) {
          if (ready.rtxioDst->image()->info().layout == VK_IMAGE_LAYOUT_UNDEFINED) {
            ctx->changeImageLayout(ready.rtxioDst->image(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
          }
        }
        tex->m_currentMipView   = ready.rtxioDst;
        tex->m_currentMip_begin = ready.mip_begin;
        tex->m_currentMip_end   = ready.mip_end;
        tex->m_state = ManagedTexture::State::kVidMem;
        return true;
      };

      assert(dxvk::this_thread::get_id() != m_thread.get_id());
      if (!RtxIo::enabled()) {
        return false;
      }

      {
        auto l = std::unique_lock{ m_waitingList_mutex };

        // A later syncpoint bounds a read whose own syncpoint could not be queried,
        // so the item is not kept waiting forever.
        for (ReadyToCopy_RTXIO& ready : m_waitingList) {
          if (ready.completionSyncpt == RtxIo::kUnknownSyncpt) {
            ready.completionSyncpt = RtxIo::get().queryNextSyncpt();
          }
        }

        auto newend = std::remove_if(m_waitingList.begin(),
                                     m_waitingList.end(),
                                     l_canBeRemovedFromWaiting);
        const bool anyPromoted = (newend != m_waitingList.end());
        m_waitingList.erase(newend, m_waitingList.end());

        if (!m_waitingList.empty()) {
          // if anything is being waited, flushRtxIo on m_thread
          m_texturesToProcess_cond.notify_one();
        }
        return anyPromoted;
      }
    }

  private:
    Rc<DxvkDevice>                  m_device;
    std::atomic<bool>               m_requiresShutdown;
    dxvk::thread                    m_thread;

    dxvk::mutex                     m_texturesToProcess_mutex;
    dxvk::condition_variable        m_texturesToProcess_cond;
    std::unordered_set<Rc<ManagedTexture>, RcHasher> m_texturesToProcess; // TODO: remove set?
    std::atomic<uint32_t>           m_texturesToProcess_count;

    dxvk::mutex                     m_waitingList_mutex;
    std::vector<ReadyToCopy_RTXIO>  m_waitingList;

    bool m_requiresSyncFlush; // read-write only from a client thread
  };
#endif


  // AsyncRunner_RTXIO end


  namespace {
    static_assert(SAMPLER_FEEDBACK_REFERENCE_SIZE_LOG2 + 1 >= kTexStreamMaxMips, "each tracked mip has a level");

    // Note: The shader measures a sample in texels of a reference-size texture, not of the sampled one.
    // The albedo's sample also serves its related textures of other sizes => each converts it to its own mips here.

    // The feedback level of a texture's largest mip: log2 of the reference size minus log2 of its own
    int calcFeedbackLevelOfLargestMip(const TexStreamTexture& record) {
      const int extentLog2 = 31 - int(bit::lzcnt(record.maxExtent | 1u)); // rounded down
      return SAMPLER_FEEDBACK_REFERENCE_SIZE_LOG2 - extentLog2;
    }

    // Samples per miplevel, and the need, from a stamp's sample sums per feedback level.
    // Note: Level n is the n smallest mips: level 1 is the smallest mip, level mipLevels the largest (mip 0).
    uint8_t describeSamples(TexStreamTexture& record, const uint32_t* levelSums) {
      memset(record.samplesUsingLevel, 0, sizeof(record.samplesUsingLevel));

      const int lastLevel = SAMPLER_FEEDBACK_LEVEL_COUNT - 1;
      const uint32_t allSamples = levelSums[lastLevel]; // the sums add up from the finest level: the last has them all
      if (allSamples == 0) {
        return 0; // not sampled
      }

      const int largestMipLevel = calcFeedbackLevelOfLargestMip(record);
      uint8_t sampledNeedMips = 0;
      for (uint32_t level = 1; level <= record.mipLevels; level++) {
        const int mip = record.mipLevels - level;                            // 0 = the largest mip
        const int feedbackLevel = std::min(largestMipLevel + mip, lastLevel); // a smaller mip is a coarser level
        const uint32_t samplesAtOrFiner = feedbackLevel >= 0 ? levelSums[feedbackLevel] : 0; // none past the reference
        const uint32_t samples = level == 1 ? allSamples : samplesAtOrFiner; // the smallest mip serves all samples
        record.samplesUsingLevel[level] = samples;
        if (samples != 0) {
          sampledNeedMips = uint8_t(level); // the need: the largest level with a sample
        }
      }
      return sampledNeedMips;
    }

    // A texture's streaming priority: 0 = none, 1..255 keep its mips longer.
    // There is no source yet: a priority list (USD) or a heuristic plugs in here.
    uint8_t texturePriority(const ManagedTexture& /* texture */) {
      return 0;
    }

    // A record for a new or reloaded asset: its size, its mip limits and the bytes of its mips.
    // The rest is zero: a fresh policy state.
    TexStreamTexture describeAsset(const ManagedTexture& texture) {
      const AssetInfo& info = texture.m_assetData->info();
      TexStreamTexture record = {};
      {
        record.asset = texture.m_assetData.ptr();
        record.maxExtent = std::max(info.extent.width, info.extent.height);
        record.mipLevels = uint8_t(std::min(info.mipLevels, kTexStreamMaxMips));
        record.loaderMinMips = uint8_t(std::min<uint32_t>(texture.m_assetMininumLevelsToUpload, record.mipLevels));
        record.priority = texturePriority(texture);

        // Each step adds the next larger mip to the bytes of the smaller ones
        for (uint32_t mips = 1; mips <= record.mipLevels; mips++) {
          const uint32_t mipIndex = info.mipLevels - mips;
          record.bytesForMips[mips] =
            record.bytesForMips[mips - 1] + calcSizeForAsset(*texture.m_assetData, mipIndex, mipIndex + 1);
        }
      }
      return record;
    }

    // The runtime's stored request if those mips are queued or uploaded, else 0: requestMips would not change them
    uint8_t uploadedOrQueuedMips(const ManagedTexture& texture) {
      const uint8_t storedMips = texture.m_requestedMips;
      const ManagedTexture::State state = texture.m_state;
      const bool queued = state == ManagedTexture::State::kQueuedForUpload;
      const bool uploaded = state == ManagedTexture::State::kVidMem && texture.hasUploadedMips(storedMips, true);
      return queued || uploaded ? storedMips : 0;
    }

    uint32_t residentMips(const ManagedTexture& texture) {
      return texture.m_currentMipView.ptr() ? texture.m_currentMip_end - texture.m_currentMip_begin : 0;
    }

    // A record's inputs of this frame: its texture's state in the runtime, its sampled need and its samples per level
    void describeFrame(TexStreamTexture& record, ManagedTexture& texture, const uint32_t* levelSums,
                       bool feedbackEnabled, uint32_t frameId) {
      // A pass without sampler feedback tracks its textures every frame it draws them
      const bool inSceneNoFeedback = texture.m_lastUsedWithoutFeedbackFrame == frameId;
      if (inSceneNoFeedback) {
        feedbackEnabled = false;
      }

      record.managedTexture = &texture;
      record.uploadedOrQueuedMips = uploadedOrQueuedMips(texture);
      record.inScene = texture.m_refCount > 0 || inSceneNoFeedback;

      const uint8_t sampledNeedMips = describeSamples(record, levelSums);

      // Without sampler feedback, a texture in the scene needs all its mips: only the budget decides
      if (feedbackEnabled) {
        record.sampledNeedMips = sampledNeedMips;
      } else {
        record.sampledNeedMips = record.inScene ? record.mipLevels : 0;
      }

      record.residentMips = uint8_t(std::min<uint32_t>(residentMips(texture), record.mipLevels));
      record.isLoading = texture.m_state == ManagedTexture::State::kQueuedForUpload;

      // A texture can be made non-demotable after it was first seen.
      // A failed load keeps its old view, and only a hot reload retries it: the policy leaves it alone.
      record.canDemote = texture.m_canDemote && texture.m_state != ManagedTexture::State::kFailed;
    }

    // requestMips stores a request of at least 1 mip
    bool requestNotUploadedOrQueued(const TexStreamTexture& record) {
      const uint8_t newStoredMips = uint8_t(std::clamp<uint32_t>(record.requestedMips, 1, MAX_MIPS));
      return record.asset && record.canDemote && record.uploadedOrQueuedMips != newStoredMips;
    }

    constexpr uint32_t kLowMemoryMaxResolution = 2048; // the cap on a low-memory GPU (rtx.lowMemoryGpu)
    uint32_t resolutionCap() {
      const uint32_t option = uint32_t(std::max(RtxOptions::TextureManager::maxResolution(), 0));
      if (option == 0 && RtxOptions::lowMemoryGpu()) {
        return kLowMemoryMaxResolution;
      }
      return option;
    }
  } // unnamed namespace


  constexpr VkDeviceSize MiBPerGiB = 1024;

  RtxTextureManager::RtxTextureManager(DxvkDevice* pDevice)
    : CommonDeviceObject(pDevice)
    , m_asyncThread{}
    , m_asyncThread_rtxio{}
  {
    m_sf.m_related = std::make_unique<uint16_t[]>(SAMPLER_FEEDBACK_MAX_TEXTURE_COUNT * SAMPLER_FEEDBACK_RELATED_PER_TEX);
    m_sf.m_levelSums = std::make_unique<uint32_t[]>(SAMPLER_FEEDBACK_MAX_TEXTURE_COUNT * SAMPLER_FEEDBACK_LEVEL_COUNT);

    // SAMPLER_FEEDBACK_INVALID must be 0xFFFF (all-0xFF bytes) for memset to fill
    // each uint16_t slot with the correct sentinel value.
    static_assert(SAMPLER_FEEDBACK_INVALID == UINT16_MAX, "SAMPLER_FEEDBACK_INVALID must be 0xFFFF for memset fill to be correct");
    memset(m_sf.m_related.get(), 0xFF, SAMPLER_FEEDBACK_MAX_TEXTURE_COUNT * SAMPLER_FEEDBACK_RELATED_PER_TEX * sizeof(m_sf.m_related[0]));

    FileWatch::get().setTextureManager(this);
  }

  void RtxTextureManager::startAsync() {
    if (RtxIo::enabled()) {
      m_asyncThread_rtxio = new AsyncRunner_RTXIO{ m_device };
    } else {
      m_asyncThread = new AsyncRunner{ m_device };
    }
  }

  void RtxTextureManager::onDestroy() {
    FileWatch::get().clearTextureManager(this);

    delete m_asyncThread;
    m_asyncThread = nullptr;

    delete m_asyncThread_rtxio;
    m_asyncThread_rtxio = nullptr;
  }

  static ManagedTexture::State processManagedTextureState(ManagedTexture* tex) {
    assert(tex != nullptr);
    if (tex->m_state == ManagedTexture::State::kFailed) {
      tex->requestMips(0);
      return ManagedTexture::State::kFailed;
    }
    return tex->m_state;
  }

  void RtxTextureManager::scheduleTextureLoad(const Rc<ManagedTexture>& texture, bool async, bool forceUnload) {
    if (!texture.ptr()) {
      return;
    }

    const auto managedState = processManagedTextureState(texture.ptr());
    if (managedState == ManagedTexture::State::kQueuedForUpload) {
      // Texture is in the async thread processing queue, leave it
      return;
    }
    // A failed texture keeps its previous view. Only a forced load (hot reload) retries it.
    if (managedState == ManagedTexture::State::kFailed && !forceUnload) {
      return;
    }
    // If not forced, we can early-out if mip count is already satisfied
    if (!forceUnload) {
      if (managedState == ManagedTexture::State::kVidMem) {
        // If uploaded to GPU, check if requested amount of mips is the same
        if (texture->hasUploadedMips(texture->m_requestedMips, true)) {
          return;
        }
      }
    }

    if (RtxOptions::alwaysWaitForAsyncTextures()) {
      async = false;
    }

    texture->m_state = ManagedTexture::State::kQueuedForUpload;
    if (m_asyncThread) {
      m_asyncThread->queueAdd(texture, async);
    } else if (m_asyncThread_rtxio) {
      m_asyncThread_rtxio->queueAdd(texture, async);
    } else {
      assert(0);
    }
  }

  void RtxTextureManager::submitTexturesToDeviceLocal(DxvkContext* ctx,
                                                      DxvkBarrierSet& execBarriers,
                                                      DxvkBarrierSet& execAcquires) {
    ScopedCpuProfileZoneN("Textures: upload to device");

    if (m_asyncThread) {
      for (const ReadyToCopy& ready : m_asyncThread->retrieveReadyToUploadTextures()) {
        const Rc<ManagedTexture>& tex = ready.dstTexture;
        if (ready.failed) {
          continue;
        }

        tex->m_currentMipView = allocDeviceImage(m_device,
                                                 tex->m_assetData,
                                                 tex->imageCreateInfo(),
                                                 ready.mip_begin,
                                                 ready.mip_end);
        tex->m_currentMip_begin = ready.mip_begin;
        tex->m_currentMip_end   = ready.mip_end;

        copyStagingToDevice(ctx, execBarriers, execAcquires, ready);
        if (ready.stagingbuf) {
          ready.stagingbuf->onSliceSubmitToCmd();
        }

        tex->m_state = ManagedTexture::State::kVidMem;
      }
    } else if (m_asyncThread_rtxio) {
      m_asyncThread_rtxio->syncPoint(RtxOptions::alwaysWaitForAsyncTextures());
      m_asyncThread_rtxio->finalizeReadyRtxioTextures(ctx);
    }
  }

  void RtxTextureManager::addTexture(const TextureRef& inputTexture, uint16_t associatedFeedbackStamp, bool withFeedback, uint32_t& textureIndexOut) {
    if (!inputTexture.isValid()) {
      return;
    }

    textureIndexOut = m_textureCache.track(inputTexture);

    constexpr uint32_t kInvalidSurfaceTextureIndex = 0xFFFFu;
    if (textureIndexOut == kInvalidSurfaceTextureIndex || textureIndexOut >= m_textureCache.getTotalCount()) {
      return;
    }
    const TextureRef& texRef = m_textureCache.at(textureIndexOut);
    if (!texRef.isValid()) {
      return;
    }
    const Rc<ManagedTexture>& tex = texRef.getManagedTexture();
    if (tex == nullptr) {
      return;
    }

    if (RtxOptions::TextureManager::neverDowngradeTextures()) {
      tex->m_canDemote = false;
      tex->requestMips(MAX_MIPS);
      scheduleTextureLoad(tex, false);
      return;
    }
    if (!withFeedback) {
      tex->m_lastUsedWithoutFeedbackFrame = m_device->getCurrentFrameId();
      return;
    }
    updateSamplerFeedback(tex, associatedFeedbackStamp);
  }

  void RtxTextureManager::updateSamplerFeedback(const Rc<ManagedTexture>& tex, uint16_t associatedFeedbackStamp) {
    m_sf.shareSampledNeed(
      RtxOptions::TextureManager::samplerFeedbackEnable() ? associatedFeedbackStamp : SAMPLER_FEEDBACK_INVALID,
      tex->m_samplerFeedbackStamp
    );
  }

  void RtxTextureManager::assertAllRefCountsZero() {
    auto ls = std::unique_lock{ m_sf.m_idToTexture_mutex };
    for (const auto& tex : m_sf.m_idToTexture) {
      if (tex != nullptr && tex->m_refCount != 0) {
        Logger::err(str::format("[RTX] assertAllRefCountsZero: texture stamp ", tex->m_samplerFeedbackStamp,
          " has ref count ", tex->m_refCount, " after all instances destroyed (retain/release mismatch)"));
        assert(false && "assertAllRefCountsZero: non-zero ref count after instance destruction");
        tex->m_refCount = 0;
      }
    }

    const uint32_t remaining = m_retainedCount.load(std::memory_order_relaxed);
    if (remaining != 0) {
      Logger::err(str::format("[RTX] assertAllRefCountsZero: m_retainedCount is ", remaining,
        " after all per-texture ref counts were zeroed (0<->1 transition tracking is broken)"));
      assert(false && "assertAllRefCountsZero: m_retainedCount inconsistent with per-texture ref counts");
      m_retainedCount.store(0, std::memory_order_relaxed);
    }
  }

  void RtxTextureManager::retainTexture(uint32_t textureIndex) {
    // forEachTextureIndex on RtSurfaceMaterial yields kSurfaceMaterialInvalidTextureIndex
    // (0xFFFFu) for unset texture slots, and in-range indices can point to TextureRefs whose
    // ManagedTexture is still null (loading in progress). Both cases are silent no-ops.
    if (textureIndex >= m_textureCache.getTotalCount()) {
      if (textureIndex != kSurfaceMaterialInvalidTextureIndex) {
        Logger::err(str::format("[RTX] retainTexture: index ", textureIndex,
          " out of range (cache size ", m_textureCache.getTotalCount(),
          "; texture cache is inconsistent with surface material cache"));
        assert(false && "retainTexture: index out of range");
      }
      return;
    }
    const Rc<ManagedTexture>& tex = m_textureCache.at(textureIndex).getManagedTexture();
    if (tex == nullptr) {
      return;
    }
    if (tex->m_refCount < 0) {
      Logger::err(str::format("[RTX] retainTexture: index ", textureIndex,
        " has negative ref count ", tex->m_refCount,
        "; resetting to 0 so subsequent retains are counted correctly"));
      assert(false && "retainTexture: negative ref count from prior underflow");
      tex->m_refCount = 0;
    }
    if (tex->m_refCount++ == 0) {
      m_retainedCount.fetch_add(1, std::memory_order_relaxed);
    }
  }

  void RtxTextureManager::releaseTexture(uint32_t textureIndex) {
    // Out-of-bounds is silently expected after SceneManager::clear() clears the texture
    // cache before all instance destroy events fire; in that case the release is a no-op.
    if (textureIndex >= m_textureCache.getTotalCount()) {
      return;
    }
    const Rc<ManagedTexture>& tex = m_textureCache.at(textureIndex).getManagedTexture();
    if (tex == nullptr) {
      return;
    }
    if (tex->m_refCount <= 0) {
      Logger::err(str::format("[RTX] releaseTexture: ref count underflow at index ", textureIndex,
        " (count is ", tex->m_refCount, "; mismatched retainTexture/releaseTexture calls)"));
      assert(false && "releaseTexture: ref count underflow");
      return;
    }
    if (--tex->m_refCount == 0) {
      m_retainedCount.fetch_sub(1, std::memory_order_relaxed);
    }
  }

  void RtxTextureManager::clear() {
    ScopedCpuProfileZone();

    // Reset sampler feedback relationships so they are rebuilt from scratch by the next
    // dynamic frame rather than carrying over stale groupings from the old scene.
    // SAMPLER_FEEDBACK_INVALID must be 0xFFFF (all-0xFF bytes) for memset to fill
    // each uint16_t slot with the correct sentinel value.
    static_assert(SAMPLER_FEEDBACK_INVALID == UINT16_MAX, "SAMPLER_FEEDBACK_INVALID must be 0xFFFF for memset fill to be correct");
    memset(m_sf.m_related.get(), 0xFF, SAMPLER_FEEDBACK_MAX_TEXTURE_COUNT * SAMPLER_FEEDBACK_RELATED_PER_TEX * sizeof(m_sf.m_related[0]));

    m_textureCache.clear();
    ++m_textureCacheGeneration;
  }

  void RtxTextureManager::requestHotReload(const Rc<ManagedTexture>& tex) {
    if (!RtxOptions::TextureManager::hotReload()) {
      return;
    }
    if (!m_asyncThread) {
      ONCE(Logger::err("filewatch: hot reload is not available with RTX IO. Only raw native filesystem is supported."));
      return;
    }
    if (!tex.ptr()) {
      return;
    }
    auto lockRequestsList = std::unique_lock{ m_hotreloadMutex };
    m_hotreloadRequests.insert(tex);
  }

  namespace {
    struct FileReadLock {
      explicit FileReadLock(const char* filepath) {
        m_handle = CreateFileA(
          filepath, //
          GENERIC_READ,
          FILE_SHARE_READ, // others can read
          nullptr,
          OPEN_EXISTING,
          FILE_ATTRIBUTE_NORMAL,
          nullptr
        );
      }
      ~FileReadLock() {
        if (m_handle && m_handle != INVALID_HANDLE_VALUE) {
          CloseHandle(m_handle);
        }
      }
      bool otherProcessIsWriting() const {
        return !m_handle || m_handle == INVALID_HANDLE_VALUE;
      }
    private:
      HANDLE m_handle{};
    };
  }

  void RtxTextureManager::processAllHotReloadRequests() {
    if (!RtxOptions::TextureManager::hotReload()) {
      return;
    }
    if (!m_asyncThread) {
      return;
    }
    auto lockRequestsList = std::unique_lock{ m_hotreloadMutex };
    if (m_hotreloadRequests.empty()) {
      return;
    }

    // stall async texture streaming thread while this thread
    // is patching up the file header information ('ManagedTexture::m_assetData')
    auto lockAssetInfo = std::unique_lock{ m_asyncThread->m_assetInfoMutex };

    // iterate destructively
    for (auto it = m_hotreloadRequests.begin(); it != m_hotreloadRequests.end();) {
      const Rc<ManagedTexture>& tex = *it;

      const char* filepath = tex->m_assetData->info().filename;
      if (!filepath || filepath[0] == '\0') {
        it = m_hotreloadRequests.erase(it); // pop request
        continue;
      }

      // try lock the file for reading, to ensure that other processes are not writing into it
      FileReadLock fileReadLock = FileReadLock{ filepath };
      if (fileReadLock.otherProcessIsWriting()) {
        // skip and try to check request in the next frame,
        // i.e. wait for full file write from other process
        // NOTE: this keeps the request in 'm_hotreloadRequests'
        ++it;
        continue;
      }

      // NOTE: FileReadLock opened a file FILE_SHARE_READ, so asset manager's 'fopen' call should succeed
      auto newAssetData = AssetDataManager::get().findAsset(filepath, true);
      if (!newAssetData.ptr()) {
        // file doesn't exist
        it = m_hotreloadRequests.erase(it); // pop request
        continue;
      }

      // replace information about the file
      tex->setAssetData(newAssetData);
      tex->requestMips(0);
      constexpr bool forceUnload = true; // do not check current mip count
      scheduleTextureLoad(tex, false, forceUnload );

      it = m_hotreloadRequests.erase(it); // pop request
    }
  }

  void RtxTextureManager::prepareSamplerFeedback(DxvkContext* ctx) {
    if (!RtxOptions::TextureManager::samplerFeedbackEnable()) {
      return; // the buffer is not read, so it is neither cleared nor seeded
    }

    auto& res = ctx->getCommonObjects()->getResources().getRaytracingOutput().m_downscaled;

    // reset device-local sampler feedback buffer
    const auto bytesToClear = m_sf.m_idToTexture_count.load() * SAMPLER_FEEDBACK_LEVEL_COUNT * sizeof(uint32_t);

    // Note: Only clear the buffer when a non-zero clear size is requested (as Vulkan
    // does not allow for zero-sized clears).
    if (bytesToClear != 0) {
      ctx->clearBuffer(
        res.samplerFeedbackDevice,
        0, 
        bytesToClear,
        0  // to count the samples at each level during the rendering
      );
    }
  }

  void RtxTextureManager::copySamplerFeedbackToHost(DxvkContext* ctx) {
    auto& res = ctx->getCommonObjects()->getResources().getRaytracingOutput().m_downscaled;

    const auto frameid = m_device->getCurrentFrameId();

    const auto curframe = frameid % std::size(res.samplerFeedbackReadback);
    const auto prevframe = (frameid + (std::size(res.samplerFeedbackReadback) - 1)) % std::size(res.samplerFeedbackReadback);
    const auto bytesToCopy = m_sf.m_idToTexture_count.load() * SAMPLER_FEEDBACK_LEVEL_COUNT * sizeof(uint32_t);
    // The previous slot holds the previous frame's feedback only if that frame copied it (a menu frame copies nothing)
    const bool feedbackCopied = RtxOptions::TextureManager::samplerFeedbackEnable() && m_feedbackReadFrame == frameid;

    // Note: Only copy the buffer when a non-zero copy size is requested (as Vulkan
    // does not allow for zero-sized copies).
    if (bytesToCopy != 0 && RtxOptions::TextureManager::samplerFeedbackEnable()) {
      ctx->copyBuffer(
        res.samplerFeedbackReadback[curframe],
        0,
        res.samplerFeedbackDevice,
        0,
        bytesToCopy);
      m_feedbackReadFrame = frameid + 1;
    }

    const uint32_t* feedbackBuffer = (const uint32_t*)res.samplerFeedbackReadback[prevframe]->mapPtr(0);
    updateStreaming(feedbackCopied ? feedbackBuffer : nullptr);
  }

  bool SamplerFeedback::shareSampledNeed(uint16_t sampledStamp, uint16_t relatedStamp) {
    assert(relatedStamp != SAMPLER_FEEDBACK_INVALID);
    if (sampledStamp == SAMPLER_FEEDBACK_INVALID) {
      return false;
    }
    if (sampledStamp == relatedStamp) {
      return true;
    }
    uint16_t* relatedStamps = &m_related[ptrdiff_t{ sampledStamp } * SAMPLER_FEEDBACK_RELATED_PER_TEX];
    for (uint8_t i = 0; i < SAMPLER_FEEDBACK_RELATED_PER_TEX; i++) {
      if (relatedStamps[i] == relatedStamp) {
        return true;
      }
      if (relatedStamps[i] == SAMPLER_FEEDBACK_INVALID) {
        relatedStamps[i] = relatedStamp;
        return true;
      }
    }
    return false;
  }

  uint32_t SamplerFeedback::decodeLevelSums(const uint32_t* feedbackBuffer) {
    uint32_t textureCount;
    {
      auto lock = std::unique_lock{ m_idToTexture_mutex };

      textureCount = uint32_t(m_idToTexture.size());
      if (textureCount == 0) {
        return 0;
      }
    }

    memset(m_levelSums.get(), 0, textureCount * SAMPLER_FEEDBACK_LEVEL_COUNT * sizeof(m_levelSums[0]));
    // No feedback buffer (sampler feedback off, or no copy in the previous frame): no samples
    if (feedbackBuffer == nullptr) {
      return textureCount;
    }
    // Merge sums into a stamp: per feedback level, the larger sum wins
    auto mergeLevelSums = [&](uint32_t stamp, const uint32_t* levelSums) {
      uint32_t* merged = &m_levelSums[stamp * SAMPLER_FEEDBACK_LEVEL_COUNT];
      for (uint32_t level = 0; level < SAMPLER_FEEDBACK_LEVEL_COUNT; level++) {
        merged[level] = std::max(merged[level], levelSums[level]);
      }
    };

    // A sampled stamp's need also goes to its related stamps, at most SAMPLER_FEEDBACK_RELATED_PER_TEX.
    // Sampler feedback is taken on an albedo texture, and its roughness, emissive and other textures need as much.
    for (uint32_t stamp = 0; stamp < textureCount; stamp++) {
      uint16_t* relatedStamps = &m_related[stamp * SAMPLER_FEEDBACK_RELATED_PER_TEX];

      // Sums of its samples from the finest feedback level: each sum counts the samples at its level or finer
      const uint32_t* levelSamples = &feedbackBuffer[size_t(stamp) * SAMPLER_FEEDBACK_LEVEL_COUNT];
      uint32_t levelSums[SAMPLER_FEEDBACK_LEVEL_COUNT] = {};
      uint32_t sampleSum = 0;
      for (uint32_t level = 0; level < SAMPLER_FEEDBACK_LEVEL_COUNT; level++) {
        sampleSum += levelSamples[level];
        levelSums[level] = sampleSum;
      }
      if (sampleSum == 0) {
        continue;
      }
      mergeLevelSums(stamp, levelSums);

      // The related stamps get this stamp's own sums, not those it got from others: not transitive
      for (uint8_t i = 0; i < SAMPLER_FEEDBACK_RELATED_PER_TEX; i++) {
        uint16_t relatedStamp = relatedStamps[i];
        if (relatedStamp == SAMPLER_FEEDBACK_INVALID) {
          break;
        }
        mergeLevelSums(relatedStamp, levelSums);
      }
    }

    return textureCount;
  }

  static void loadCacheLinesAhead(const std::vector<Rc<ManagedTexture>>& textures, uint32_t stamp, uint32_t textureCount) {
    constexpr uint32_t kCacheAheadStamps = 8; // the gather is bound by CPU cache misses into scattered textures
    const uint32_t aheadStamp = stamp + kCacheAheadStamps;
    if (aheadStamp >= textureCount) {
      return;
    }

    static_assert(sizeof(ManagedTexture) <= 2 * CACHE_LINE_SIZE, "the gather reads a ManagedTexture from its first two cache lines");
    if (const char* bytes = reinterpret_cast<const char*>(textures[aheadStamp].ptr())) {
      _mm_prefetch(bytes, _MM_HINT_T0);
      _mm_prefetch(bytes + 64, _MM_HINT_T0);
    }
  }

  void RtxTextureManager::updateStreaming(const uint32_t* feedbackBuffer) {
    ScopedCpuProfileZone();

    const uint32_t textureCount = m_sf.decodeLevelSums(feedbackBuffer);

    // Turning sampler feedback on or off starts the policy's records over: one mode's needs do not carry into the other
    const bool feedbackEnabled = RtxOptions::TextureManager::samplerFeedbackEnable();
    if (feedbackEnabled != m_streamingWithFeedback) {
      m_streamingWithFeedback = feedbackEnabled;
      m_streaming.m_texturesByStamp.clear();
    }

    const uint32_t frameId = m_device->getCurrentFrameId();

    m_streaming.m_texturesByStamp.resize(textureCount);
    {
      auto lock = std::unique_lock{ m_sf.m_idToTexture_mutex };
      for (uint32_t stamp = 0; stamp < textureCount; stamp++) {
        loadCacheLinesAhead(m_sf.m_idToTexture, stamp, textureCount);
        ManagedTexture* texture = m_sf.m_idToTexture[stamp].ptr();
        const AssetData* asset = texture ? texture->m_assetData.ptr() : nullptr;
        TexStreamTexture& record = m_streaming.m_texturesByStamp[stamp];
        // A new or reloaded asset starts a fresh record
        if (record.asset != asset) {
          record = asset ? describeAsset(*texture) : TexStreamTexture {};
        }
        if (asset) {
          describeFrame(record, *texture, &m_sf.m_levelSums[stamp * SAMPLER_FEEDBACK_LEVEL_COUNT],
                        feedbackEnabled, frameId);
        }
      }
    }

    const uint64_t textureBudgetBytes = calcTextureMemoryBudget_Megabytes(m_device) * Megabytes;
    // The policy counts its windows in the global time: it follows a fixed or frozen frame time when one is set
    m_streaming.update(textureBudgetBytes, resolutionCap(), GlobalTime::get().absoluteTimeSeconds());

    for (const TexStreamTexture& record : m_streaming.m_texturesByStamp) {
      if (requestNotUploadedOrQueued(record)) {
        record.managedTexture->requestMips(record.requestedMips);
        scheduleTextureLoad(record.managedTexture, true);
      }
    }

    g_streamedTextures_budgetBytes = m_streaming.m_frameBudgetBytes;
    g_streamedTextures_usedBytes   = m_streaming.m_vramDuringLoadsBytes;
  }

  XXH64_hash_t RtxTextureManager::getUniqueKey() {
    static uint64_t ID;
    XXH64_hash_t key;

    do {
#ifdef _DEBUG
      assert(ID + 1 > ID && "Texture hash key id rollover detected!");
#endif
      ++ID;
      key = XXH3_64bits(&ID, sizeof(ID));
    } while (key == kInvalidTextureKey);

    return key;
  }

  bool warnIfTextureSuboptimal(const AssetData& assetData) {
    const auto& extent = assetData.info().extent;

    // Large textures that have only a single mip level are considered suboptimal since they
    // may cause high pressure on memory and/or cause hitches when loaded at runtime.
    const bool result = (assetData.info().mipLevels == 1) && (extent.width * extent.height >= 512 * 512);
    if (result) {
      Logger::warn(str::format("A suboptimal replacement texture detected: ",
                                    assetData.info().filename,
                                    "! Please make sure all replacement textures have mip-maps."));
    }
    return result;
  }

  // TODO: handle large textures that exceed STAGING_BUDGET (e.g. 8k textures),
  //       at the moment, if this function returns true, the texture will not be considered for texture streaming
  bool WAR_doesAssetFitIntoFixedAllocator(const AssetData& assetData) {
    size_t byteSize = calcSizeForAsset(assetData, 0, assetData.info().mipLevels);
    if (byteSize <= stagingBufferSize_Bytes()) {
      return true;
    }
    Logger::err(str::format(
      "Texture (",
      assetData.info().extent.width,
      "x",
      assetData.info().extent.height,
      ") doesn't fit into STAGING memory for streaming (TEXTURE=",
      byteSize / Megabytes,
      "MB, but STAGING=",
      stagingBufferSize_Bytes() / Megabytes,
      "MB)"
      ". Forcing synchronous upload, disabling texture streaming on: ",
      assetData.info().filename));
    return false;
  }

  bool RtxTextureManager::isFormatSupported(const DxvkAdapter& adapter, VkFormat format) {
    const VkFormatProperties properties = adapter.formatProperties(format);
    return (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0 &&
           (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_DST_BIT) != 0;
  }

  Rc<ManagedTexture> RtxTextureManager::preloadTextureAsset(const Rc<AssetData>& assetData,
                                                            ColorSpace colorSpace,
                                                            bool forceLoad) {

    const XXH64_hash_t hash = assetData->hash();

    {
      auto l = std::unique_lock{ m_assetHashToTextures_mutex };

      auto it = m_assetHashToTextures.find(hash);
      if (it != m_assetHashToTextures.end()) {
        // Is this truly the same asset?
        if (it->second->m_assetData->info().matches(assetData->info())) {
          return it->second;
        }

        // Else, clear out the old
        m_assetHashToTextures.erase(it);
      }
    }

    {
      if (!isFormatSupported(*m_device->adapter(), assetData->info().format)) {
        std::ostringstream formatStr;
        formatStr << assetData->info().format;

        Logger::err(str::format(
          "Ignoring replacement texture with unsupported format [", formatStr.str(), "]: ",
          assetData->info().filename));
        return {};
      }
    }

    warnIfTextureSuboptimal(*assetData);
    if (m_asyncThread && !WAR_doesAssetFitIntoFixedAllocator(*assetData)) {
      forceLoad = true;
    }

    Rc<ManagedTexture> texture = TextureUtils::createTexture(assetData, colorSpace);
    if (forceLoad) {
      texture->m_canDemote = false;
      texture->requestMips(MAX_MIPS);
      scheduleTextureLoad(texture, false);
    } else {
      texture->m_canDemote = true;
      texture->requestMips(1);
      scheduleTextureLoad(texture, false);
    }

    if (texture->m_state == ManagedTexture::State::kFailed) {
      return {};
    }

    {
      auto ls = std::unique_lock{ m_sf.m_idToTexture_mutex };

      if (m_sf.m_idToTexture.size() < SAMPLER_FEEDBACK_MAX_TEXTURE_COUNT) {
        texture->m_samplerFeedbackStamp = m_sf.m_idToTexture_count.fetch_add(1);
        m_sf.m_idToTexture.push_back(texture);
      } else {
        assert(0);
        Logger::err("Sampler feedback stamp overflow!");
        texture->m_samplerFeedbackStamp = SAMPLER_FEEDBACK_INVALID;
      }
    }

    {
      FileWatch::get().watchTexture(this, texture);

      auto l = std::unique_lock{ m_assetHashToTextures_mutex };
      return m_assetHashToTextures.emplace(hash, texture).first->second;
    }
  }

  // Texture budget limit for a GPU memory size.
  // The rest is for other applications, Remix's other resources at up to 4K output, and a margin.
  static size_t calcTextureMemoryLimit_Megabytes(VkDeviceSize gpuMemoryMib) {
    // A row covers GPUs up to its size, plus 512 MiB for sizes between the rows.
    constexpr struct { VkDeviceSize gpuMemoryGib; size_t limitMib; } Limits[] = {
      { 6, 512 }, { 8, 1024 }, { 10, 2048 }, { 12, 3072 }, { 16, 4096 }, { 24, 6144 },
    };
    for (const auto& limit : Limits) {
      if (gpuMemoryMib <= limit.gpuMemoryGib * MiBPerGiB + 512) {
        return limit.limitMib;
      }
    }
    return size_t(gpuMemoryMib / 4);
  }

  static size_t calcTextureMemoryBudget_Megabytes(DxvkDevice* device) {
    constexpr int MinBudgetMib = 32;

    if (RtxOptions::TextureManager::fixedBudgetEnable()) {
      return std::max(RtxOptions::TextureManager::fixedBudgetMiB(), MinBudgetMib);
    }


    // How much VRAM is free to use
    VkDeviceSize availableMemorySizeMib = 0;
    VkDeviceSize gpuMemoryMib = 0; // the largest device-local heap: a BAR heap is smaller
    const VkPhysicalDeviceMemoryProperties memory = device->adapter()->memoryProperties();
    const DxvkAdapterMemoryInfo memHeapInfo = device->adapter()->getMemoryHeapInfo();
    for (uint32_t i = 0; i < memory.memoryHeapCount; i++) {
      bool isDeviceLocal = memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
      if (!isDeviceLocal) {
        continue;
      }
      gpuMemoryMib = std::max(gpuMemoryMib, memory.memoryHeaps[i].size >> 20);

      VkDeviceSize remixFreeMemMib =
        (device->getMemoryStats(i).totalAllocated() >> 20) -
        (device->getMemoryStats(i).totalUsed() >> 20);

      VkDeviceSize memBudgetMib = memHeapInfo.heaps[i].memoryBudget >> 20;
      VkDeviceSize memUsedMib = (memHeapInfo.heaps[i].memoryAllocated >> 20) - remixFreeMemMib;

      if (memBudgetMib > memUsedMib) {
        availableMemorySizeMib = std::max(memBudgetMib - memUsedMib, availableMemorySizeMib);
      }
    }
    if (!device->getCommon()->getResources().isResourceReady()) {
      // Reserve space for various non-texture GPU resources (buffers, etc)

      const auto adaptiveResolutionReservedGPUMemoryMiB =
        static_cast<std::int32_t>(RtxOptions::adaptiveResolutionReservedGPUMemoryGiB() * MiBPerGiB);

      // Note: int32_t used for clamping behavior on underflow.
      availableMemorySizeMib = std::max(static_cast<std::int32_t>(availableMemorySizeMib) - adaptiveResolutionReservedGPUMemoryMiB, 0);
    }


    // How much VRAM is already allocated for existing textures
    VkDeviceSize currentUsageMib = 0;
    for (uint32_t i = 0; i < device->adapter()->memoryProperties().memoryHeapCount; i++) {
      bool isDeviceLocal = device->adapter()->memoryProperties().memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
      if (isDeviceLocal) {
        currentUsageMib += device->getMemoryStats(i).usedByCategory(DxvkMemoryStats::Category::RTXMaterialTexture) >> 20;
      }
    }


    // NOTE: the percentage needs to be a portion of the WHOLE range, not only the available mem
    VkDeviceSize wholeTextureBudgetMib = availableMemorySizeMib + currentUsageMib;


    float percentage = std::clamp(RtxOptions::TextureManager::budgetPercentageOfAvailableVram(), 0, 100) / 100.f;
    size_t budgetMib = size_t(wholeTextureBudgetMib * percentage);
    if (RtxOptions::TextureManager::limitBudgetByGpuMemory()) {
      budgetMib = std::min(budgetMib, calcTextureMemoryLimit_Megabytes(gpuMemoryMib));
    }
    return std::max(budgetMib, size_t(MinBudgetMib));
  }
}
