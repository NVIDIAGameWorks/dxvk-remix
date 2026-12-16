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
#include "rtx_blas_build_budget.h"

#include <algorithm>

#include "rtx_accel_manager.h"
#include "rtx_asset_replacer.h"
#include "rtx_blas_build_budget_planner.h"
#include "rtx_geometry_initializer.h"
#include "rtx_geometry_utils.h"
#include "rtx_imgui.h"
#include "rtx_options.h"
#include "../dxvk_device.h"
#include "../dxvk_scoped_annotation.h"
#include "../util/util_global_time.h"

namespace dxvk {

  bool BlasBuildBudget::isResident(const MeshReplacement& geometry, uint32_t frame) const {
    // SceneManager::garbageCollection keeps a BLAS entry numFramesToKeepGeometryData frames after its last touch,
    // and a clear removes all of them. Draws and preserved instances mark the geometry when they touch its BLAS.
    return geometry.lastFrameWithBlas != kInvalidFrameIndex &&
           geometry.blasGeneration == m_generation &&
           frame - geometry.lastFrameWithBlas <= RtxOptions::numFramesToKeepGeometryData() + 1;
  }

  void BlasBuildBudget::markResident(MeshReplacement& geometry, uint32_t frame) const {
    geometry.lastFrameWithBlas = frame;
    geometry.blasGeneration = m_generation;
  }

  bool BlasBuildBudget::needsAdmission(const ReplacementBucket& bucket, uint32_t frame) const {
    if (!Options::enable()) {
      return false;
    }
    for (const AssetReplacement& replacement : bucket.replacements) {
      if (replacement.geometry != nullptr && !isResident(*replacement.geometry, frame)) {
        return true;
      }
    }
    return false;
  }

  bool BlasBuildBudget::admit(const std::shared_ptr<const ReplacementBucket>& bucket, const std::vector<bool>& buildsGeometry,
                              const DrawCallState& draw, uint32_t frame) {
    bool buildsAny = false;
    for (size_t i = 0; i < bucket->replacements.size() && i < buildsGeometry.size(); ++i) {
      const std::shared_ptr<MeshReplacement>& geometry = bucket->replacements[i].geometry;
      if (buildsGeometry[i] && geometry != nullptr && !isResident(*geometry, frame)) {
        buildsAny = true;
        break;
      }
    }
    // A draw whose meshes all have a BLAS, or are not built, needs no admission, nor does another draw of a replacement that used its grant.
    if (!buildsAny || (m_usedGrantsFrame == frame && m_usedGrants.count(bucket.get()) != 0)) {
      return true;
    }

    const auto grant = m_grants.find(bucket.get());
    if (grant == m_grants.end() || grant->second.lock() != bucket) {
      auto [request, inserted] = m_requests.try_emplace(bucket.get());
      if (inserted || request->second.bucket.expired()) {
        request->second = { bucket, frame, frame };
      }
      request->second.lastFrame = frame;
      request->second.smoothNormals = draw.getCategoryFlags().test(InstanceCategories::SmoothNormals);
      request->second.buildsGeometry = buildsGeometry;
      return false;
    }

    m_grants.erase(grant);
    m_requests.erase(bucket.get());
    if (m_usedGrantsFrame != frame) {
      m_usedGrants.clear();
      m_usedGrantsFrame = frame;
    }
    m_usedGrants.insert(bucket.get());
    return true;
  }

  void BlasBuildBudget::onSceneCleared() {
    ++m_generation;
    m_requests.clear();
    m_grants.clear();
    m_usedGrants.clear();
  }

  void BlasBuildBudget::planNextFrame(DxvkDevice& device, const AccelManager& accelManager, uint32_t frame, uint32_t lastCameraCutFrame) {
    ScopedCpuProfileZone();
    // The grants of the previous plan that no draw used lapse, and their requests keep their place.
    m_grants.clear();
    m_stats.admitted = 0;
    m_stats.admittedTriangles = 0;
    m_stats.admittedBytes = 0;
    m_stats.oldestWaitFrames = 0;

    const uint32_t keepFrames = std::max(1u, RtxOptions::numFramesToKeepInstances());
    for (auto request = m_requests.begin(); request != m_requests.end();) {
      const std::shared_ptr<const ReplacementBucket> bucket = request->second.bucket.lock();
      if (bucket == nullptr || bucket->stale || frame - request->second.lastFrame > keepFrames) {
        request = m_requests.erase(request);
      } else {
        ++request;
      }
    }

    // A request costs the first build of each geometry that has no BLAS, and the copies to video memory it makes.
    // These are keyed by the geometry and the buffer, so that work several requests share is paid for once, by the first one admitted.
    GeometryInitializer& geometryInitializer = device.getCommon()->getGeometryInitializer();
    std::vector<blas_budget::Request> requests {};
    std::vector<const ReplacementBucket*> buckets {};
    std::vector<const DxvkBuffer*> promotionCopies {};
    requests.reserve(m_requests.size());
    buckets.reserve(m_requests.size());
    const auto addCost = [](blas_budget::Request& planned, const void* work, uint64_t triangles, uint64_t bytes) {
      const uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(work));
      for (const blas_budget::Cost& cost : planned.costs) {
        if (cost.key == key) {
          return;
        }
      }
      planned.costs.push_back({ key, triangles, bytes });
    };
    for (const auto& [key, request] : m_requests) {
      const std::shared_ptr<const ReplacementBucket> bucket = request.bucket.lock();
      // Asset garbage collection can release the geometry of a replacement that is not drawn.
      // Its next draw loads the geometry again, and the request waits until then.
      const bool ready = std::all_of(bucket->replacements.begin(), bucket->replacements.end(), [](const AssetReplacement& replacement) {
        return replacement.geometry == nullptr || GeometryInitializer::isReady(replacement.geometry);
      });
      if (!ready) {
        continue;
      }
      blas_budget::Request planned {};
      planned.id = uint32_t(requests.size());
      planned.firstFrame = request.firstFrame;
      planned.absent = request.lastFrame != frame;
      for (size_t i = 0; i < bucket->replacements.size(); ++i) {
        const std::shared_ptr<MeshReplacement>& geometry = bucket->replacements[i].geometry;
        const bool builds = i < request.buildsGeometry.size() && request.buildsGeometry[i];
        if (!builds || geometry == nullptr || isResident(*geometry, frame)) {
          continue;
        }
        const RasterGeometry& data = geometry->data;
        const uint32_t triangles = (data.indexCount != 0 ? data.indexCount : data.vertexCount) / 3;
        if (geometry->blasBuildBytes == 0) {
          const VkAccelerationStructureBuildSizesInfoKHR sizes = accelManager.getFirstBuildSizes(data.vertexCount, triangles, geometry->isDynamicMesh);
          geometry->blasBuildBytes = sizes.accelerationStructureSize + sizes.buildScratchSize;
        }
        // The geometry copies and buffers that the first build allocates, as SceneManager::processGeometryInfo decides them.
        // The promoted copy has the layout of the original. Submeshes share their root's vertex buffer, which is copied once.
        const bool forceNormals = request.smoothNormals && !data.normalBuffer.defined();
        const RtxGeometryUtils::BlasInputLayout layout = RtxGeometryUtils::getBlasInputLayout(data, data, forceNormals);
        promotionCopies.clear();
        const bool readsPromotedGeometry = geometryInitializer.getPromotionCopies(geometry, promotionCopies);
        addCost(planned, geometry.get(), triangles,
                geometry->blasBuildBytes + RtxGeometryUtils::getFirstBuildBufferBytes(data, layout, readsPromotedGeometry));
        for (const DxvkBuffer* buffer : promotionCopies) {
          addCost(planned, buffer, 0, buffer->info().size);
        }
      }
      requests.push_back(std::move(planned));
      buckets.push_back(key);
      m_stats.oldestWaitFrames = std::max(m_stats.oldestWaitFrames, frame - request.firstFrame);
    }

    // A long frame would otherwise admit a burst, which is what the budget prevents.
    const float frameTime = std::clamp(GlobalTime::get().deltaTime(), 1.f / 240.f, 1.f / 20.f);
    const bool afterCameraCut = lastCameraCutFrame != kInvalidFrameIndex && frame - lastCameraCutFrame < Options::cameraCutFrames();
    const double multiplier = afterCameraCut ? Options::cameraCutMultiplier() : 1.0;
    // Halved in bytes, so that the 1 MB minimum stays above zero with rtx.lowMemoryGpu.
    const uint64_t frameBytes = (uint64_t(Options::maxNewMemoryMBPerFrame()) << 20) >> (RtxOptions::lowMemoryGpu() ? 1 : 0);

    if (m_gpuMemoryBytes == 0) {
      // The largest device-local heap, which also sets the texture budget's limit.
      const VkPhysicalDeviceMemoryProperties memory = device.adapter()->memoryProperties();
      for (uint32_t heap = 0; heap < memory.memoryHeapCount; ++heap) {
        if (memory.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
          m_gpuMemoryBytes = std::max<uint64_t>(m_gpuMemoryBytes, memory.memoryHeaps[heap].size);
        }
      }
    }

    blas_budget::Limits limits {};
    limits.frameTriangles = double(Options::maxMillionTrianglesPerSecond()) * 1e6 * frameTime * multiplier;
    limits.frameBytes = double(frameBytes) * multiplier;
    limits.uncompactedBytes = accelManager.getUncompactedBlasBytes();
    limits.maxUncompactedBytes = Options::maxUncompactedMB() != 0 ? uint64_t(Options::maxUncompactedMB()) << 20
                                                                  : blas_budget::uncompactedLimitBytes(m_gpuMemoryBytes);
    m_stats.uncompactedBytes = limits.uncompactedBytes;
    m_stats.maxUncompactedBytes = limits.maxUncompactedBytes;
    const blas_budget::Plan plan = blas_budget::planAdmissions(requests, limits);

    // A request stays until a draw uses its grant.
    for (const blas_budget::Admission& admission : plan.admitted) {
      const ReplacementBucket* key = buckets[admission.id];
      ++m_stats.admitted;
      for (const blas_budget::Cost& cost : admission.paid) {
        m_stats.admittedTriangles += cost.triangles;
        m_stats.admittedBytes += cost.bytes;
      }
      m_grants.emplace(key, m_requests.at(key).bucket);
    }
    m_stats.waiting = uint32_t(m_requests.size() - m_grants.size());

    std::lock_guard lock { m_publishedStatsMutex };
    m_publishedStats = m_stats;
  }

  BlasBuildBudget::Stats BlasBuildBudget::getStats() const {
    std::lock_guard lock { m_publishedStatsMutex };
    return m_publishedStats;
  }

  void BlasBuildBudget::showImguiSettings() const {
    RemixGui::Checkbox("Replacement BLAS Build Budget", &Options::enableObject());
    if (!Options::enable()) {
      return;
    }
    ImGui::Indent();
    RemixGui::DragFloat("Max Triangles per Second (Million)", &Options::maxMillionTrianglesPerSecondObject(), 0.5f, 0.01f, 100000.f, "%.1f");
    RemixGui::DragInt("Max New Memory per Frame (MB)", &Options::maxNewMemoryMBPerFrameObject(), 1.f, 1, 65536);
    RemixGui::DragInt("Max Uncompacted Memory (MB, 0 = by GPU)", &Options::maxUncompactedMBObject(), 1.f, 0, 65536);
    RemixGui::DragFloat("Camera Cut Budget Multiplier", &Options::cameraCutMultiplierObject(), 0.1f, 1.f, 100.f, "%.1f");
    RemixGui::DragInt("Camera Cut Budget Frames", &Options::cameraCutFramesObject(), 1.f, 0, 1000);
    const Stats stats = getStats();
    ImGui::Text("Waiting replacements: %u (longest wait %u frames)", stats.waiting, stats.oldestWaitFrames);
    ImGui::Text("Last admission: %u replacements, %.2fM triangles, %.0f MB", stats.admitted,
                double(stats.admittedTriangles) * 1e-6, double(stats.admittedBytes) / double(1 << 20));
    ImGui::Text("Waiting for compaction: %.0f of %.0f MB", double(stats.uncompactedBytes) / double(1 << 20),
                double(stats.maxUncompactedBytes) / double(1 << 20));
    ImGui::Unindent();
  }
}
