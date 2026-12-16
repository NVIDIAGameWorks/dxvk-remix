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
#pragma once
#include <memory>
#include <mutex>
#include <unordered_set>
#include <chrono>

#include "dxvk_context.h"
#include "../../util/thread.h"

#include "rtx_types.h"
#include "rtx_asset_data.h"
#include "rtx_asset_replacer.h"
#include "rtx_common_object.h"
#include "rtx_option.h"
#include "../../lssusd/usd_mesh_importer.h"

namespace dxvk {

  class GeometryInitializer: public CommonDeviceObject {
    class ReplacementPin;
    static constexpr auto kWakeupIntervalMs = std::chrono::milliseconds(20);
  public:
    using ReplacementHandle = std::shared_ptr<MeshReplacement>;

    explicit GeometryInitializer(DxvkDevice* device);

    void onDestroy() override {
      try {
        shutdown();
      } catch(...) {
      }
    }

    void start() {
      if (m_worker.joinable()) {
        return;
      }

      m_isRunning = true;
      m_worker = dxvk::thread([this] { workerJob(); });
    }

    void shutdown();

    // Schedule replacement geometry initialization.
    void scheduleInitialize(const ReplacementHandle& replacement);
    // Dispatch pending jobs to GPU.
    void flush();
    // Dispatch pending jobs to GPU and ensure full completion.
    void ensureGPUCompletion();
    // Fully drains the submission queue and ensures GPU completion.
    void drain();

    // Check if replacement geometry is ready to be consumed.
    static bool isReady(const ReplacementHandle& replacement) {
      const GeometryState state = replacement->state.load(std::memory_order_acquire);

      if (state == GeometryState::Ready) {
        return true;
      }

      // Nothing to probe until the worker has built the buffers.
      if (state != GeometryState::Uploading) {
        return false;
      }

      if (!isUploadComplete(replacement)) {
        return false;
      }

      // Latching the result keeps the probe off the per-frame path once the upload has landed.
      replacement->state.store(GeometryState::Ready, std::memory_order_release);

      return true;
    }

    // Check if replacement geometry is scheduled for initialization.
    static bool isScheduled(const ReplacementHandle& replacement) {
      return replacement->state.load(std::memory_order_acquire) == GeometryState::Scheduled;
    }

    // Releases replacement geometry data.
    // Demotes a promoted replacement back to host memory and keeps its host data.
    // Returns false and keeps the data when a submesh is pinning the replacement's vertex buffer.
    static bool releaseData(const ReplacementHandle& replacement);

    // Copies the host resident vertex and index buffers of a replacement to device local memory, recording the copies into the context.
    // Submeshes share one copy of their root's vertex buffer and get their own copy of their index buffer.
    // Returns the geometry in device local memory.
    // Returns the replacement's own data on UMA GPUs, without copying it.
    // Returns nullptr when the geometry is not ready or the allocation fails.
    std::shared_ptr<const RasterGeometry> promoteToDeviceLocal(const Rc<DxvkContext>& context,
                                                               const ReplacementHandle& replacement);

    // Check if the replacement holds a device local copy of its data.
    static bool isPromoted(const ReplacementHandle& replacement) {
      return replacement->deviceLocalData != nullptr;
    }

    static bool isDeviceLocalBuffer(const Rc<DxvkBuffer>& buffer);

    // Whether promoteToDeviceLocal returns geometry for a ready replacement, and the buffers it copies to do so:
    // its index buffer and its vertex buffer, or its root's buffers for a submesh, unless they are device local already.
    // It copies nothing when a copy exists, or on UMA GPUs, which read the geometry in place.
    bool getPromotionCopies(const ReplacementHandle& replacement, std::vector<const DxvkBuffer*>& copies) const;

    RTX_OPTION("rtx.assetReplacement", bool, forceDeviceLocalGeometryOnUMA, false,
               "Keeps replacement geometry in device local memory on GPUs with unified memory, such as integrated GPUs, the same way as on discrete GPUs. "
               "By default such GPUs read the geometry from host memory, which saves the memory of a second copy. "
               "Geometry that is already loaded keeps its memory until it is reloaded.");

    static void setLastUsedFrame(const ReplacementHandle& replacement, uint32_t frame) {
      if (auto pReplacement = replacement.get()) {
        if (pReplacement->lastFrameUsed < frame) {
          pReplacement->lastFrameUsed = frame;
        }
        if (pReplacement->root && pReplacement->root->lastFrameUsed < frame) {
          pReplacement->root->lastFrameUsed = frame;
        }
      }
    }

    // Initialize replacement geometry synchronously in-place from mesh importer.
    // Returns the last buffer whose upload was recorded into the context.
    Rc<DxvkBuffer> initialize(const Rc<DxvkContext>& context,
                              const std::vector<ReplacementHandle>& replacements,
                              const lss::UsdMeshImporter* meshImporter);

    // Register a vertex declaration and get its id.
    uint16_t registerVertexDecl(
      const std::vector<lss::UsdMeshImporter::VertexDeclaration>& vertexDecl, size_t stride);

    // Returns whether replacement geometry may be placed in or copied to device local memory.
    // Returns false on UMA GPUs, unless rtx.assetReplacement.forceDeviceLocalGeometryOnUMA is set.
    bool shouldUseDeviceLocal() const {
      return !m_isUMA || forceDeviceLocalGeometryOnUMA();
    }

    // Creates a buffer for replacement geometry, usable as ray tracing build input.
    Rc<DxvkBuffer> createBuffer(size_t size, bool isDeviceLocal);

  private:
    void workerJob();

    // Releases the buffers unconditionally, ignoring pins.
    static void resetData(const ReplacementHandle& replacement);

    // Initializes and uploads one replacement, pulling in its root submesh first when the root
    // still owes the shared vertex buffer.
    // Returns false on error.
    bool processReplacement(const ReplacementHandle& replacement);
    // Removes the replacement from the queue and makes it available to the render thread.
    void publishReplacement(const ReplacementHandle& replacement);

    // Returns true once the replacement's geometry buffers exist, whether or not their
    // upload has completed.
    bool hasGeometryBuffers(const ReplacementHandle& replacement) const {
      const GeometryState state = replacement->state.load(std::memory_order_acquire);
      return state == GeometryState::Uploading || state == GeometryState::Ready;
    }

    // Probes whether the replacement's geometry upload has landed. Costly enough that
    // isReady() only calls it while the upload is outstanding.
    static bool isUploadComplete(const ReplacementHandle& replacement);

    // Submits the worker's recorded commands and releases its context.
    // Returns true when a command list was submitted.
    bool submitPendingWork();

    // Returns true when the replacement's geometry buffers are created in device local memory.
    static bool isDeviceLocal(const ReplacementHandle& replacement);

    // Returns nullptr when device local memory cannot be allocated.
    Rc<DxvkBuffer> createDeviceLocalCopy(const Rc<DxvkContext>& context, const Rc<DxvkBuffer>& source);
    void initGeometryBuffers(const ReplacementHandle& replacement,
                             const Rc<DxvkBuffer>& sharedVb,
                             bool isDeviceLocal);
    void uploadGeometryData(const ReplacementHandle& replacement, bool uploadVertexData, bool isDeviceLocal);
    Rc<DxvkBuffer> uploadGeometryData(const Rc<DxvkContext>& context,
                                      const ReplacementHandle& replacement,
                                      const lss::UsdMeshImporter* processedMesh,
                                      uint32_t submesh, bool isDeviceLocal);
    Rc<DxvkContext>& getContext();

    Rc<DxvkContext>           m_context;
    Rc<DxvkBuffer>            m_lastUsedBuffer;
    mutable dxvk::mutex       m_contextMutex;

    mutable dxvk::mutex       m_processMutex;
    dxvk::condition_variable  m_processCond;
    dxvk::thread              m_worker;
    std::atomic_bool          m_shutdown = false;
    std::atomic_bool          m_isRunning = false;
    const bool                m_isUMA;

    std::atomic_uint64_t      m_completionSyncpoint = 0;

    std::unordered_set<ReplacementHandle> m_replacementsToProcess;

    struct VertexDecl {
      XXH64_hash_t hash;
      std::vector<lss::UsdMeshImporter::VertexDeclaration> decl;
      size_t stride;
    };

    std::list<VertexDecl> m_vertexDecls;
  };

} // namespace dxvk
