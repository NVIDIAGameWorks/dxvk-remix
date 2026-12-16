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
#include "rtx_geometry_initializer.h"
#include "../../lssusd/usd_mesh_importer.h"
#include "rtx_io.h"
#include "../../util/util_atomic.h"
#include "../../util/util_once.h"

namespace dxvk {

  constexpr int32_t kEvictingTag = std::numeric_limits<int32_t>::min();

  // Holds a pin on a replacement mesh until the end of the enclosing scope.
  // Waits out an eviction that is in progress.
  class GeometryInitializer::ReplacementPin {
  public:
    explicit ReplacementPin(const ReplacementHandle& replacement)
    : m_replacement(replacement) {
      int32_t count = m_replacement->pinCount.load(std::memory_order_acquire);

      while (true) {
        if (count < 0) {
          std::this_thread::yield();
          count = m_replacement->pinCount.load(std::memory_order_acquire);
        } else if (m_replacement->pinCount.compare_exchange_weak(count, count + 1,
                                                                 std::memory_order_acq_rel,
                                                                 std::memory_order_acquire)) {
          break;
        }
      }
    }

    ~ReplacementPin() {
      m_replacement->pinCount.fetch_sub(1, std::memory_order_acq_rel);
    }

    ReplacementPin(const ReplacementPin&) = delete;
    ReplacementPin& operator=(const ReplacementPin&) = delete;

  private:
    ReplacementHandle m_replacement;
  };

  static bool RtxIoBufferDataUpdate(const Rc<AssetData>& assetData,
    const Rc<DxvkBuffer>& buffer, uint32_t offset, uint64_t& syncpoint) {
  #ifdef WITH_RTXIO
    const auto& info = assetData->info();

    RtxIo::Handle file;
    if (!RtxIo::get().openFile(info.filename, &file)) {
      Logger::warn(str::format("Unable to open RTX IO file ", info.filename));
      return 0;
    }

    uint64_t assetOffset;
    size_t assetSize;
    assetData->placement(0, 0, 0, assetOffset, assetSize);

    RtxIo::FileSource src { file, assetOffset, assetSize, info.compression != AssetCompression::None };
    RtxIo::BufferDest dst { buffer, offset, info.extent.width };

    syncpoint = RtxIo::get().enqueueRead(dst, src);

    return RtxIo::get().isSyncpointValid(syncpoint);
  #else
    Logger::err("Cannot schedule asset update. RTX IO build must be enabled.");
    return false;
  #endif
  }

  GeometryInitializer::GeometryInitializer(DxvkDevice* device)
  : CommonDeviceObject(device)
  , m_isUMA(device->isUnifiedMemoryArchitecture()) {
  }

  Rc<DxvkBuffer> GeometryInitializer::createBuffer(size_t size, bool isDeviceLocal) {
    DxvkBufferCreateInfo info;
    info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |VK_BUFFER_USAGE_TRANSFER_DST_BIT |
      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
      VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
      VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
    info.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    info.size = size;

    // Dynamic meshes should have their vertex data in device memory, static meshes should reside in host memory
    // and allow geometry streaming to handle host/device memory management
    VkMemoryPropertyFlags memoryType =
      isDeviceLocal ?
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT :
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    return m_device->createBuffer(
      info, memoryType, DxvkMemoryStats::Category::RTXReplacementGeometry, "Replacement Mesh Buffer");
  }

  bool GeometryInitializer::isDeviceLocal(const ReplacementHandle& replacement) {
    return replacement->isDynamicMesh && !RtxOptions::skinnedReplacementsInHostMemory();
  }

  bool GeometryInitializer::isDeviceLocalBuffer(const Rc<DxvkBuffer>& buffer) {
    return (buffer->getBufferHandle().memory.propertyFlags() & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
  }

  bool GeometryInitializer::getPromotionCopies(const ReplacementHandle& replacement, std::vector<const DxvkBuffer*>& copies) const {
    // Follows promoteToDeviceLocal.
    const Rc<DxvkBuffer>& vb = replacement->data.positionBuffer.buffer();
    const Rc<DxvkBuffer>& ib = replacement->data.indexBuffer.buffer();
    if (vb == nullptr || ib == nullptr) {
      return false;
    }
    if (!shouldUseDeviceLocal() || replacement->deviceLocalData != nullptr) {
      return true;
    }
    if (replacement->root != nullptr) {
      if (!getPromotionCopies(replacement->root, copies)) {
        return false;
      }
    } else if (!isDeviceLocalBuffer(vb)) {
      copies.push_back(vb.ptr());
    }
    if (!isDeviceLocalBuffer(ib)) {
      copies.push_back(ib.ptr());
    }
    return true;
  }

  Rc<DxvkBuffer> GeometryInitializer::createDeviceLocalCopy(const Rc<DxvkContext>& context, const Rc<DxvkBuffer>& source) {
    Rc<DxvkBuffer> copy;
    try {
      copy = m_device->createBuffer(source->info(), VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                    DxvkMemoryStats::Category::RTXReplacementGeometry, "Replacement Device Local Copy");
    } catch (const DxvkError& e) {
      ONCE(Logger::err(e.message()));
      return nullptr;
    }

    // The allocator falls back to host memory when device local memory runs out.
    if (copy == nullptr || !isDeviceLocalBuffer(copy)) {
      return nullptr;
    }

    context->copyBuffer(copy, 0, source, 0, source->info().size);

    return copy;
  }

  std::shared_ptr<const RasterGeometry> GeometryInitializer::promoteToDeviceLocal(const Rc<DxvkContext>& context,
                                                                                  const ReplacementHandle& replacement) {
    if (replacement == nullptr || !isReady(replacement)) {
      return nullptr;
    }

    const RasterGeometry& data = replacement->data;
    const Rc<DxvkBuffer>& vb = data.positionBuffer.buffer();
    const Rc<DxvkBuffer>& ib = data.indexBuffer.buffer();

    if (vb == nullptr || ib == nullptr) {
      return nullptr;
    }

    // The GPU reads host memory at full speed on UMA, so a copy would only double the footprint.
    if (!shouldUseDeviceLocal()) {
      return std::shared_ptr<const RasterGeometry>(replacement, &replacement->data);
    }

    if (replacement->deviceLocalData != nullptr) {
      return replacement->deviceLocalData;
    }

    const uint32_t frame = m_device->getCurrentFrameId();

    if (int32_t(replacement->deviceLocalRetryFrame - frame) > 0) {
      return nullptr;
    }

    Rc<DxvkBuffer> deviceLocalVb;

    if (replacement->root != nullptr) {
      auto rootDeviceLocalData = promoteToDeviceLocal(context, replacement->root);

      if (rootDeviceLocalData == nullptr) {
        return nullptr;
      }

      deviceLocalVb = rootDeviceLocalData->positionBuffer.buffer();
    } else {
      deviceLocalVb = isDeviceLocalBuffer(vb) ? vb : createDeviceLocalCopy(context, vb);
    }

    Rc<DxvkBuffer> deviceLocalIb;

    if (deviceLocalVb != nullptr) {
      deviceLocalIb = isDeviceLocalBuffer(ib) ? ib : createDeviceLocalCopy(context, ib);
    }

    // Retries back off exponentially while device local memory stays exhausted.
    if (deviceLocalIb == nullptr) {
      replacement->deviceLocalRetryFrame = frame + (60u << std::min(replacement->failedDeviceLocalAllocations, 6u));
      ++replacement->failedDeviceLocalAllocations;
      ONCE(Logger::warn("[RTX] A replacement mesh could not allocate a device local copy of its geometry, so it is read from host memory."));
      return nullptr;
    }

    replacement->failedDeviceLocalAllocations = 0;

    // A submesh's vertex copy belongs to its root, whose promotion emitted the barrier for it.
    const bool hasCopies = (replacement->root == nullptr && deviceLocalVb != vb) || deviceLocalIb != ib;

    // The copies may be read from a context submitted after this one, which does not see this context's barriers.
    if (hasCopies) {
      context->emitMemoryBarrier(0,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
          VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT);
    }

    // Clone the geometry
    auto geometry = std::make_shared<RasterGeometry>(data);

    // Replace the vertex buffer to device local buffer
    for (RasterBuffer* pAttribute : { &geometry->positionBuffer, &geometry->normalBuffer, &geometry->texcoordBuffer,
                                      &geometry->color0Buffer, &geometry->blendWeightBuffer, &geometry->blendIndicesBuffer }) {
      if (pAttribute->buffer() == vb) {
        *pAttribute = RasterBuffer(DxvkBufferSlice(deviceLocalVb, pAttribute->offset(), pAttribute->length()),
                                   pAttribute->offsetFromSlice(), pAttribute->stride(), pAttribute->vertexFormat());
      }
    }

    const RasterBuffer& indices = data.indexBuffer;
    geometry->indexBuffer = RasterBuffer(DxvkBufferSlice(deviceLocalIb, indices.offset(), indices.length()),
                                         indices.offsetFromSlice(), indices.stride(), indices.indexType());

    replacement->deviceLocalData = geometry;

    return geometry;
  }

  void GeometryInitializer::initGeometryBuffers(const ReplacementHandle& replacement,
                                                const Rc<DxvkBuffer>& sharedVb,
                                                bool isDeviceLocal) {
    auto& geometryData = replacement->data;

    const VertexDecl* vertexDecl;
    {
      std::lock_guard<dxvk::mutex> l(m_processMutex);
      auto it = m_vertexDecls.begin();
      std::advance(it, replacement->vertexDeclId);
      vertexDecl = &(*it);
    }

    const size_t vertexStride = vertexDecl->stride;
    const size_t vertexDataSize = geometryData.vertexCount * vertexStride;
    const size_t indexDataSize = geometryData.indexCount * sizeof(uint32_t);

    auto vb = sharedVb != nullptr ? sharedVb : createBuffer(vertexDataSize, isDeviceLocal);
    auto ib = createBuffer(indexDataSize, isDeviceLocal);

    const DxvkBufferSlice vertexSlice(vb);

    for (const auto& element : vertexDecl->decl) {
      switch (element.attribute) {
      case lss::UsdMeshImporter::VertexPositions:
        geometryData.positionBuffer = RasterBuffer(vertexSlice, element.offset, vertexStride, VK_FORMAT_R32G32B32_SFLOAT);
        break;
      case lss::UsdMeshImporter::Normals:
        geometryData.normalBuffer = RasterBuffer(vertexSlice, element.offset, vertexStride, VK_FORMAT_R32_UINT);
        break;
      case lss::UsdMeshImporter::Texcoords:
        geometryData.texcoordBuffer = RasterBuffer(vertexSlice, element.offset, vertexStride, VK_FORMAT_R32G32_SFLOAT);
        break;
      case lss::UsdMeshImporter::Colors:
        geometryData.color0Buffer = RasterBuffer(vertexSlice, element.offset, vertexStride, VK_FORMAT_B8G8R8A8_UNORM);
        break;
      case lss::UsdMeshImporter::BlendWeights:
        geometryData.blendWeightBuffer = RasterBuffer(vertexSlice, element.offset, vertexStride, VK_FORMAT_R32_SFLOAT);
        break;
      case lss::UsdMeshImporter::BlendIndices:
        geometryData.blendIndicesBuffer = RasterBuffer(vertexSlice, element.offset, vertexStride, VK_FORMAT_R8G8B8A8_USCALED);
        break;
      default:
        assert(false && "Invalid vertex attribute in UsdMod::Impl::processMesh");
        break;
      }
    }

    geometryData.indexBuffer = RasterBuffer(DxvkBufferSlice(ib), 0, sizeof(uint32_t), VK_INDEX_TYPE_UINT32);
  }

  Rc<DxvkContext>& GeometryInitializer::getContext() {
    if (m_context == nullptr) {
      auto context = m_device->createContext();
      context->beginRecording(m_device->createCommandList());
      m_context = std::move(context);
    }

    return m_context;
  }

  void GeometryInitializer::uploadGeometryData(const ReplacementHandle& replacement, bool uploadVertexData, bool isDeviceLocal) {
    auto vb = replacement->data.positionBuffer.buffer();
    auto ib = replacement->data.indexBuffer.buffer();

    if (vb == nullptr || ib == nullptr) {
      Logger::err("Vertex and index buffers must exist before deferred geometry upload.");
      replacement->isDataUpdateFailed = true;
      return;
    }

    if (replacement->asset == nullptr) {
      Logger::err("Unable to do deferred geometry upload without an asset.");
      replacement->isDataUpdateFailed = true;
      return;
    }

    auto vertexDataAsset = replacement->asset->vertexDataAsset();
    auto indexDataAsset = replacement->asset->indexDataAsset();

    if (vertexDataAsset->info().extent.width != vb->info().size) {
      Logger::err("Asset vertex data size must match vertex buffer slice size.");
      replacement->isDataUpdateFailed = true;
      return;
    }

    if (indexDataAsset->info().extent.width != ib->info().size) {
      Logger::err("Asset index data size must match index buffer slice size.");
      replacement->isDataUpdateFailed = true;
      return;
    }

    if (RtxIo::enabled()) {
      if (uploadVertexData) {
        uint64_t vbSyncpoint;
        if (!RtxIoBufferDataUpdate(vertexDataAsset, vb, 0, vbSyncpoint)) {
          // Update failed. Mark it
          replacement->isDataUpdateFailed = true;
          return;
        }
      }

      uint64_t ibSyncpoint;
      if (!RtxIoBufferDataUpdate(indexDataAsset, ib, 0, ibSyncpoint)) {
        // Update failed. Mark it
        replacement->isDataUpdateFailed = true;
        return;
      }

      replacement->completionSyncpoint = ibSyncpoint;
      dxvk::atomic_max(m_completionSyncpoint, replacement->completionSyncpoint);
    } else {
      if (uploadVertexData) {
        auto pVertexData = vertexDataAsset->data(0, 0);
        if (!isDeviceLocal) {
          memcpy(vb->mapPtr(0), pVertexData, vertexDataAsset->info().extent.width);
        } else {
          std::lock_guard<dxvk::mutex> l(m_contextMutex);
          getContext()->uploadBuffer(vb, pVertexData, vertexDataAsset->info().extent.width);
          m_lastUsedBuffer = vb;
        }

        vertexDataAsset->evictCache(0, 0);
      }

      auto pIndexData = indexDataAsset->data(0, 0);
      if (!isDeviceLocal) {
        memcpy(ib->mapPtr(0), pIndexData, indexDataAsset->info().extent.width);
      } else {
        std::lock_guard<dxvk::mutex> l(m_contextMutex);
        getContext()->uploadBuffer(ib, pIndexData, indexDataAsset->info().extent.width);
        m_lastUsedBuffer = ib;
      }

      indexDataAsset->evictCache(0, 0);
    }
  }

  Rc<DxvkBuffer> GeometryInitializer::uploadGeometryData(const Rc<DxvkContext>& context,
                                                         const ReplacementHandle& replacement,
                                                         const lss::UsdMeshImporter* processedMesh,
                                                         uint32_t submesh, bool isDeviceLocal) {
    Rc<DxvkBuffer> lastDeviceLocalUpload;

    if (replacement->root == nullptr) {
      // Only upload vertex data for root mesh
      auto vb = replacement->data.positionBuffer.buffer();

      if (!isDeviceLocal) {
        processedMesh->CopyVertexData(vb->mapPtr(0), vb->info().size);
      } else {
        std::vector<uint8_t> tmp(vb->info().size);
        processedMesh->CopyVertexData(tmp.data(), tmp.size());

        context->uploadBuffer(vb, tmp.data(), tmp.size());
        lastDeviceLocalUpload = vb;
      }
    }

    auto ib = replacement->data.indexBuffer.buffer();

    if (!isDeviceLocal) {
      processedMesh->CopySubmeshIndexData(submesh, ib->mapPtr(0), ib->info().size);
    } else {
      std::vector<uint8_t> tmp(ib->info().size);
      processedMesh->CopySubmeshIndexData(submesh, tmp.data(), tmp.size());

      context->uploadBuffer(ib, tmp.data(), tmp.size());
      lastDeviceLocalUpload = ib;
    }

    return lastDeviceLocalUpload;
  }

  void GeometryInitializer::shutdown() {
    {
      std::lock_guard<dxvk::mutex> l(m_processMutex);
      m_shutdown = true;
    }

    m_processCond.notify_all();

    if (m_worker.joinable()) {
      m_worker.join();
    }

    ensureGPUCompletion();

    {
      std::lock_guard<dxvk::mutex> l(m_processMutex);

      // Work the worker never got to goes back to pending, so a later start() can pick it up
      // again instead of leaving those replacements stuck as scheduled forever.
      for (const auto& replacement : m_replacementsToProcess) {
        GeometryState expected = GeometryState::Scheduled;
        replacement->state.compare_exchange_strong(expected, GeometryState::Pending,
                                                   std::memory_order_acq_rel,
                                                   std::memory_order_relaxed);
      }

      m_replacementsToProcess.clear();
    }

    m_completionSyncpoint = 0;
    m_shutdown = false;
  }

  void GeometryInitializer::scheduleInitialize(const ReplacementHandle& replacement) {
    if (replacement->asset == nullptr || replacement->isDataUpdateFailed) {
      return;
    }

    GeometryState expected = GeometryState::Pending;

    // Anything past Pending is either queued already or has its buffers, so there is nothing
    // left to schedule. This also keeps the render thread off the queue lock once a
    // replacement has been handed over.
    if (!replacement->state.compare_exchange_strong(expected, GeometryState::Scheduled,
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_relaxed)) {
      return;
    }

    std::lock_guard<dxvk::mutex> l(m_processMutex);

    if (!m_isRunning) {
      return;
    }

    m_replacementsToProcess.emplace(replacement);
    m_processCond.notify_one();
  }

  Rc<DxvkBuffer> GeometryInitializer::initialize(const Rc<DxvkContext>& context,
                                                 const std::vector<ReplacementHandle>& replacements,
                                                 const lss::UsdMeshImporter* meshImporter) {
    Rc<DxvkBuffer> lastDeviceLocalUpload;

    if (replacements.empty()) {
      return lastDeviceLocalUpload;
    }

    for (uint32_t n = 0; n < replacements.size(); n++) {
      if (auto& replacement = replacements[n]) {
        Rc<DxvkBuffer> sharedVb;
        if (replacement->root != nullptr) {
          sharedVb = replacement->root->data.positionBuffer.buffer();
        }

        const bool deviceLocal = isDeviceLocal(replacement) && shouldUseDeviceLocal();
        initGeometryBuffers(replacement, sharedVb, deviceLocal);

        auto uploaded = uploadGeometryData(context, replacement, meshImporter, n, deviceLocal);
        if (uploaded != nullptr) {
          lastDeviceLocalUpload = std::move(uploaded);
        }

        // Release so a thread that observes the state also sees the buffers.
        replacement->state.store(GeometryState::Uploading, std::memory_order_release);
      }
    }

    return lastDeviceLocalUpload;
  }

  bool GeometryInitializer::isUploadComplete(const ReplacementHandle& replacement) {
#ifdef WITH_RTXIO
    if (RtxIo::enabled() && replacement->completionSyncpoint) {
      return RtxIo::get().isComplete(replacement->completionSyncpoint);
    }
#endif

    auto& geometryData = replacement->data;

    auto isVbComplete = geometryData.positionBuffer.buffer() != nullptr &&
      !geometryData.positionBuffer.buffer()->isInUse(DxvkAccess::Write);
    auto isIbComplete = geometryData.indexBuffer.buffer() != nullptr &&
      !geometryData.indexBuffer.buffer()->isInUse(DxvkAccess::Write);

    return isVbComplete && isIbComplete;
  }

  bool GeometryInitializer::submitPendingWork() {
    ScopedCpuProfileZone();

#ifdef WITH_RTXIO
    if (RtxIo::enabled()) {
      RtxIo::get().flush(true);
    }
#endif

    Rc<DxvkContext> context;
    {
      std::lock_guard<dxvk::mutex> l(m_contextMutex);

      // Try to retire the last used buffer
      if (m_lastUsedBuffer != nullptr && !m_lastUsedBuffer->isInUse(DxvkAccess::Write)) {
        m_lastUsedBuffer = nullptr;
      }

      context = std::move(m_context);
    }

    if (context == nullptr) {
      return false;
    }

    // Not flushCommandList(), which begins recording another command list. That list would
    // never be submitted once this context is released, and its command buffer would never
    // return to the device's recycle list.
    m_device->submitCommandList(context->endRecording(), VK_NULL_HANDLE, VK_NULL_HANDLE);

    return true;
  }

  void GeometryInitializer::flush() {
    submitPendingWork();
  }

  void GeometryInitializer::ensureGPUCompletion() {
    submitPendingWork();

#ifdef WITH_RTXIO
    auto& rtxio = RtxIo::get();
    if (rtxio.enabled() && !rtxio.isComplete(m_completionSyncpoint)) {
      // Flush synchronously to ensure full completion
      if (!rtxio.flush(false)) {
        throw DxvkError("RTX IO flush failed");
      }
    }
#endif

    Rc<DxvkBuffer> lastUsedBuffer;
    {
      std::lock_guard<dxvk::mutex> _(m_contextMutex);
      lastUsedBuffer = std::move(m_lastUsedBuffer);
    }

    if (lastUsedBuffer != nullptr) {
      m_device->waitForResource(lastUsedBuffer, DxvkAccess::Write);
    }
  }

  void GeometryInitializer::drain() {
    if (m_shutdown) {
      return;
    }

    while (m_isRunning) {
      {
        std::unique_lock<dxvk::mutex> l(m_processMutex);

        if (m_replacementsToProcess.empty() || !m_isRunning) {
          break;
        }
        // Wake it up if it is sleeping
        m_processCond.notify_one();
      }
      std::this_thread::sleep_for(kWakeupIntervalMs);
    }

    ensureGPUCompletion();
  }

  void GeometryInitializer::workerJob() {
    bool hasProcessedItem = false;
    uint32_t lastSubmitFrame = m_device->getCurrentFrameId();

    while (!m_shutdown) {
      ReplacementHandle item;
      {
        std::unique_lock<dxvk::mutex> l(m_processMutex);

        // Skipping the wait after an item to submit uploads right away.
        if (!hasProcessedItem) {
          m_processCond.wait_for(l, kWakeupIntervalMs, [this]() {
            // proceed if non-empty, or if teardown has been requested
            return !m_replacementsToProcess.empty() || m_shutdown.load();
          });
        }

        if (m_shutdown.load()) {
          break;
        }

        if (!m_replacementsToProcess.empty()) {
          item = *m_replacementsToProcess.begin();
        }
      }

      hasProcessedItem = item != nullptr;
      bool result = false;

      try {
        const uint32_t frame = m_device->getCurrentFrameId();

        // Submitting at least once per frame to keep GPU jobs from piling up.
        if (item == nullptr || frame != lastSubmitFrame) {
          flush();
          lastSubmitFrame = frame;
        }

        if (item == nullptr) {
          continue;
        }

        result = processReplacement(item);
      } catch (DxvkError e) {
        Logger::err(e.message());
      } catch (...) {
        Logger::err("Geometry initializer caught an unknown exception.");
      };

      if (result) {
        publishReplacement(item);
      } else {
        if (item) {
          item->isDataUpdateFailed = true;
          resetData(item);
        }

        std::lock_guard<dxvk::mutex> l(m_processMutex);
        m_replacementsToProcess.erase(item);
      }
    }

    std::lock_guard<dxvk::mutex> l(m_processMutex);
    m_replacementsToProcess.clear();

    m_isRunning = false;
  }

  void GeometryInitializer::publishReplacement(const ReplacementHandle& replacement) {
    std::lock_guard<dxvk::mutex> l(m_processMutex);
    m_replacementsToProcess.erase(replacement);

    // Release so the render thread sees the buffers once it observes the state.
    replacement->state.store(GeometryState::Uploading, std::memory_order_release);
  }

  bool GeometryInitializer::processReplacement(const ReplacementHandle& replacement) {
    if (hasGeometryBuffers(replacement)) {
      // Already initialized, which happens when a submesh pulled its root forward in the queue.
      return true;
    }

    ScopedCpuProfileZone();

    Rc<DxvkBuffer> sharedVb;

    if (replacement->root != nullptr) {
      const auto& root = replacement->root;

      // Keeps the root data from being evicted while this submesh reads its vertex buffer.
      ReplacementPin pin(root);

      if (!root->isDataUpdateFailed) {
        // Submeshes share the root submesh's vertex buffer, so the root has to be initialized
        // first. It may still be waiting in the queue when one of its submeshes is picked up.
        if (!hasGeometryBuffers(root) && root->asset != nullptr) {
          if (processReplacement(root)) {
            publishReplacement(root);
          } else {
            resetData(root);

            std::lock_guard<dxvk::mutex> l(m_processMutex);
            m_replacementsToProcess.erase(root);
          }
        }
      }

      sharedVb = root->data.positionBuffer.buffer();
    }

    const bool deviceLocal = replacement->isDynamicMesh && shouldUseDeviceLocal();
    initGeometryBuffers(replacement, sharedVb, deviceLocal);
    uploadGeometryData(replacement, sharedVb == nullptr, deviceLocal);

    // Update failed. Teardown.
    if (replacement->isDataUpdateFailed) {
      return false;
    }

    return true;
  }

  bool GeometryInitializer::releaseData(const ReplacementHandle& replacement) {
    if (!replacement) {
      return true;
    }

    // The worker thread never touches the device local copy, so demotion needs no pin.
    if (isPromoted(replacement)) {
      replacement->deviceLocalData = nullptr;
      return true;
    }

    int32_t expected = 0;

    if (!replacement->pinCount.compare_exchange_strong(expected, kEvictingTag,
                                                       std::memory_order_acq_rel,
                                                       std::memory_order_relaxed)) {
      return false;
    }

    resetData(replacement);
    replacement->pinCount.store(0, std::memory_order_release);

    return true;
  }

  void GeometryInitializer::resetData(const ReplacementHandle& replacement) {
    replacement->state.store(GeometryState::Pending, std::memory_order_release);

    replacement->data.positionBuffer = RasterBuffer();
    replacement->data.normalBuffer = RasterBuffer();
    replacement->data.texcoordBuffer = RasterBuffer();
    replacement->data.color0Buffer = RasterBuffer();
    replacement->data.blendWeightBuffer = RasterBuffer();
    replacement->data.blendIndicesBuffer = RasterBuffer();

    replacement->data.indexBuffer = RasterBuffer();
  }

  uint16_t GeometryInitializer::registerVertexDecl(
    const std::vector<lss::UsdMeshImporter::VertexDeclaration>& vertexDecl, size_t stride) {
    XXH64_hash_t hash = XXH3_64bits_withSeed(
      vertexDecl.data(),
      vertexDecl.size() * sizeof(vertexDecl[0]),
      stride);

    uint16_t id = 0;

    std::lock_guard<dxvk::mutex> l(m_processMutex);

    for (auto& decl : m_vertexDecls) {
      if (decl.hash == hash) {
        return id;
      }
      ++id;
    }

    VertexDecl decl{ hash, vertexDecl, stride };
    m_vertexDecls.emplace_back(std::move(decl));

    return id;
  }
} // namespace dxvk
