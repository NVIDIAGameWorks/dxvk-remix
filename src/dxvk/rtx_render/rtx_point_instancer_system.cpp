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
#include "rtx_point_instancer_system.h"

#include "dxvk_device.h"
#include "rtx_render/rtx_shader_manager.h"
#include "dxvk_scoped_annotation.h"
#include "dxvk_context.h"
#include "rtx_context.h"
#include "rtx_imgui.h"
#include "rtx_nee_cache.h"

#include <rtx_shaders/point_instancer_culling.h>

namespace dxvk {

  namespace {
    class PointInstancerCullingShader : public ManagedShader {
      SHADER_SOURCE(PointInstancerCullingShader, VK_SHADER_STAGE_COMPUTE_BIT, point_instancer_culling)

      BEGIN_PARAMETER()
        STRUCTURED_BUFFER(POINT_INSTANCER_CULLING_BINDING_CONSTANTS)
        STRUCTURED_BUFFER(POINT_INSTANCER_CULLING_BINDING_TRANSFORMS_INPUT)
        RW_STRUCTURED_BUFFER(POINT_INSTANCER_CULLING_BINDING_INSTANCE_BUFFER)
        RW_STRUCTURED_BUFFER(POINT_INSTANCER_CULLING_BINDING_SURFACE_BUFFER)
        STRUCTURED_BUFFER(POINT_INSTANCER_CULLING_BINDING_WORKGROUP_BATCHES)
      END_PARAMETER()
    };

    PREWARM_SHADER_PIPELINE(PointInstancerCullingShader);

    // Grows the buffer in 512 KB steps to fit the size; it never shrinks. True for a new buffer.
    bool fitBuffer(const Rc<DxvkDevice>& device, Rc<DxvkBuffer>& buffer, size_t size, const char* name) {
      if (buffer.ptr() != nullptr && buffer->info().size >= size) {
        return false;
      }
      DxvkBufferCreateInfo info;
      {
        info.usage  = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        info.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
        info.size   = align(size, 512 * 1024);
      }
      buffer = device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, name);
      return true;
    }

    // True when the batches with instances no longer use the gathered arrays, one by one in order
    bool arraysChanged(const std::vector<RtxPointInstancerSystem::UploadedArray>& uploadedArrays,
                       const std::vector<PointInstancerBatch>& batches) {
      size_t index = 0;
      for (const PointInstancerBatch& batch : batches) {
        if (batch.instanceCount > 0) {
          if (index >= uploadedArrays.size() || !uploadedArrays[index].matchesLoosely(batch)) {
            return true;
          }
          index++;
        }
      }
      return index != uploadedArrays.size();
    }
  }

  RtxPointInstancerSystem::RtxPointInstancerSystem(DxvkDevice* device)
    : CommonDeviceObject(device) { }

  void RtxPointInstancerSystem::showImguiSettings() {
    if (RemixGui::CollapsingHeader("Point Instancer Culling")) {
      ImGui::PushID("rtx_point_instancer");
      ImGui::Dummy({ 0, 2 });
      ImGui::Indent();

      RemixGui::Checkbox("Enable Culling", &enableObject());
      ImGui::BeginDisabled(!enable());

      RemixGui::DragFloat("Culling Radius", &cullingRadiusObject(), 10.f, fadeStartRadius(), 100000.f, "%.0f");
      RemixGui::DragFloat("Fade Start Radius", &fadeStartRadiusObject(), 10.f, 0.f, cullingRadius(), "%.0f");

      ImGui::EndDisabled();
      ImGui::Unindent();
      ImGui::PopID();
    }
  }

  void RtxPointInstancerSystem::dispatchCulling(
      Rc<DxvkContext> ctx,
      const Rc<DxvkBuffer>& instanceBuffer,
      const Rc<DxvkBuffer>& surfaceBuffer,
      const std::vector<PointInstancerBatch>& batches,
      const Vector3& cameraPosition) {
    ScopedGpuProfileZone(ctx, "PointInstancerCulling");

    if (batches.empty()) {
      return;
    }

    const Rc<DxvkDevice>& dev = ctx->getDevice();

    // One dispatch culls all batches: each batch owns consecutive workgroups, and a table gives each workgroup its batch
    std::vector<PointInstancerCullingConstants> records;
    records.reserve(batches.size());
    uint32_t transformCount = 0;
    uint32_t workgroupCount = 0;
    for (const PointInstancerBatch& batch : batches) {
      const uint32_t count = batch.instanceCount;
      if (count == 0) {
        continue;
      }

      // Fill constant buffer
      // When culling is disabled, use FLT_MAX so every instance passes the distance test.
      const bool cullingEnabled = enable();
      PointInstancerCullingConstants& constants = records.emplace_back();
      memcpy(&constants.objectToWorld, &batch.objectToWorld, sizeof(mat4));
      memcpy(&constants.prevObjectToWorld, &batch.prevObjectToWorld, sizeof(mat4));
      constants.cameraPosition    = { cameraPosition.x, cameraPosition.y, cameraPosition.z };
      constants.cullingRadius     = cullingEnabled ? cullingRadius() : FLT_MAX;
      constants.totalInstanceCount = count;
      constants.baseSurfaceIndex  = batch.baseSurfaceIndex;
      constants.fadeStartRadius   = cullingEnabled ? fadeStartRadius() : 0.f;
      constants.customIndexFlags  = batch.customIndexFlags;
      constants.instanceMask      = batch.instanceMask;
      constants.sbtOffsetAndFlags = batch.sbtOffsetAndFlags;
      constants.blasRefLo         = static_cast<uint32_t>(batch.blasReference & 0xFFFFFFFFull);
      constants.blasRefHi         = static_cast<uint32_t>(batch.blasReference >> 32);
      constants.instanceBufferOffset = batch.instanceBufferByteOffset;
      // Primary batch has already written these surfaces
      constants.flags = batch.tlasType == Tlas::SSS ? POINT_INSTANCER_CULLING_FLAG_SKIP_SURFACE_WRITES : 0;
      // If NEE isn't updating then it's not remapping surface ids so it could try and read culled surfaces and result in TDRs
      if (!NeeCachePass::enableUpdate()) {
        constants.flags |= POINT_INSTANCER_CULLING_FLAG_WRITE_CULLED_SURFACES;
      }
      constants.firstTransform    = transformCount;
      constants.firstWorkgroup    = workgroupCount;

      transformCount += count;
      workgroupCount += util::ceilDivide(count, POINT_INSTANCER_CULLING_THREAD_GROUP_SIZE);
    }

    if (records.empty()) {
      return;
    }

    // Over the device's workgroup limit: the culling shader can't fill the reserved TLAS slots,
    // so zero them instead, which makes those instances inactive in the TLAS build.
    const uint32_t maxWorkgroups = dev->properties().core.properties.limits.maxComputeWorkGroupCount[0];
    if (workgroupCount > maxWorkgroups) {
      ONCE(Logger::err(str::format("[RTX] PointInstancer culling skipped: ", workgroupCount, " workgroups exceed maxComputeWorkGroupCount (", maxWorkgroups, ").")));
      for (const PointInstancerCullingConstants& constants : records) {
        ctx->clearBuffer(instanceBuffer, constants.instanceBufferOffset, constants.totalInstanceCount * sizeof(VkAccelerationStructureInstanceKHR), 0);
      }
      return;
    }

    // Gather each batch's resident transforms into one buffer, and fill its workgroups' table entries
    const size_t batchesSize = records.size() * sizeof(PointInstancerCullingConstants);
    bool newBuffers = fitBuffer(dev, m_packedTransformsGpu, transformCount * sizeof(Matrix4), "RTX PointInstancer - Packed Transforms");
    newBuffers |= fitBuffer(dev, m_workgroupBatchesGpu, workgroupCount * sizeof(uint32_t), "RTX PointInstancer - Workgroup Batches");
    fitBuffer(dev, m_batchesGpu, batchesSize, "RTX PointInstancer - Batches");
    // Note: both depend only on the arrays and their counts, so frames with the same arrays skip the gather
    const bool gather = newBuffers || arraysChanged(m_uploadedArrays, batches);
    if (gather) {
      m_uploadedArrays.clear();
    }
    uint32_t index = 0;
    for (const PointInstancerBatch& batch : batches) {
      if (batch.instanceCount == 0) {
        continue;
      }
      const PointInstancerCullingConstants& constants = records[index];

      // Keep source transforms resident on the GPU and upload only new arrays
      // Note: called on every frame, so the garbage collection sees the resident buffer as used
      const Rc<DxvkBuffer>& transformsGpu = getTransformsBuffer(ctx, batch.transforms);
      if (gather) {
        ctx->copyBuffer(m_packedTransformsGpu, constants.firstTransform * sizeof(Matrix4), transformsGpu, 0, constants.totalInstanceCount * sizeof(Matrix4));
        ctx->clearBuffer(m_workgroupBatchesGpu, constants.firstWorkgroup * sizeof(uint32_t),
                         util::ceilDivide(constants.totalInstanceCount, POINT_INSTANCER_CULLING_THREAD_GROUP_SIZE) * sizeof(uint32_t), index);
        m_uploadedArrays.push_back({ batch.transforms, batch.instanceCount });
      }
      index++;
    }
    ctx->writeToBuffer(m_batchesGpu, 0, batchesSize, records.data());

    // Bind resources
    ctx->bindResourceBuffer(POINT_INSTANCER_CULLING_BINDING_CONSTANTS, DxvkBufferSlice(m_batchesGpu, 0, batchesSize));
    ctx->bindResourceBuffer(POINT_INSTANCER_CULLING_BINDING_WORKGROUP_BATCHES,
                            DxvkBufferSlice(m_workgroupBatchesGpu, 0, workgroupCount * sizeof(uint32_t)));
    ctx->bindResourceBuffer(POINT_INSTANCER_CULLING_BINDING_TRANSFORMS_INPUT,
                            DxvkBufferSlice(m_packedTransformsGpu, 0, transformCount * sizeof(Matrix4)));
    ctx->bindResourceBuffer(POINT_INSTANCER_CULLING_BINDING_INSTANCE_BUFFER, DxvkBufferSlice(instanceBuffer));
    ctx->bindResourceBuffer(POINT_INSTANCER_CULLING_BINDING_SURFACE_BUFFER, DxvkBufferSlice(surfaceBuffer));

    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, PointInstancerCullingShader::getShader());

    ctx->dispatch(workgroupCount, 1, 1);
  }

  const Rc<DxvkBuffer>& RtxPointInstancerSystem::getTransformsBuffer(
      const Rc<DxvkContext>& ctx,
      const std::shared_ptr<const std::vector<Matrix4>>& transforms) {
    CachedTransforms& entry = m_transformCache[transforms.get()];
    entry.lastUsedFrame = m_device->getCurrentFrameId();

    if (entry.buffer.ptr() != nullptr && entry.source.lock() == transforms) {
      return entry.buffer;
    }

    // Upload the whole array so that batches with fewer instances can share it
    const size_t transformsSize = transforms->size() * sizeof(Matrix4);

    if (entry.buffer.ptr() == nullptr || entry.buffer->info().size < transformsSize) {
      entry.buffer = findFreeTransformsBuffer(transformsSize);
    }

    if (entry.buffer.ptr() == nullptr) {
      DxvkBufferCreateInfo info;
      info.usage  = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
      info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      info.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
      info.size   = align(transformsSize, 256);
      entry.buffer = ctx->getDevice()->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, "RTX PointInstancer - Transforms Input");
    }

    ctx->writeToBuffer(entry.buffer, 0, transformsSize, transforms->data());
    entry.source = transforms;
    return entry.buffer;
  }

  Rc<DxvkBuffer> RtxPointInstancerSystem::findFreeTransformsBuffer(size_t size) {
    // Find the smallest free buffer that fits
    size_t best = m_freeTransformBuffers.size();
    for (size_t i = 0; i < m_freeTransformBuffers.size(); ++i) {
      const VkDeviceSize bufferSize = m_freeTransformBuffers[i]->info().size;
      if (bufferSize >= size && (best == m_freeTransformBuffers.size() || bufferSize < m_freeTransformBuffers[best]->info().size)) {
        best = i;
      }
    }

    if (best == m_freeTransformBuffers.size()) {
      return nullptr;
    }

    std::swap(m_freeTransformBuffers[best], m_freeTransformBuffers.back());
    Rc<DxvkBuffer> buffer = std::move(m_freeTransformBuffers.back());
    m_freeTransformBuffers.pop_back();
    return buffer;
  }

  void RtxPointInstancerSystem::garbageCollect() {
    const uint32_t currentFrame = m_device->getCurrentFrameId();

    m_freeTransformBuffers.clear();

    for (auto it = m_transformCache.begin(); it != m_transformCache.end();) {
      CachedTransforms& entry = it->second;

      if (entry.source.expired() || entry.lastUsedFrame + kTransformCacheMaxIdleFrames < currentFrame) {
        if (entry.buffer.ptr() != nullptr && m_freeTransformBuffers.size() < kMaxFreeTransformBuffers) {
          m_freeTransformBuffers.push_back(std::move(entry.buffer));
        }
        it = m_transformCache.erase(it);
      } else {
        ++it;
      }
    }
  }

  void RtxPointInstancerSystem::clear(std::vector<Rc<DxvkBuffer>>& clearedBuffers) {
    for (auto& [pSource, entry] : m_transformCache) {
      if (entry.buffer != nullptr) {
        clearedBuffers.push_back(std::move(entry.buffer));
      }
    }
    m_transformCache.clear();

    for (Rc<DxvkBuffer>& buffer : m_freeTransformBuffers) {
      clearedBuffers.push_back(std::move(buffer));
    }
    m_freeTransformBuffers.clear();

    for (Rc<DxvkBuffer>* buffer : { &m_batchesGpu, &m_workgroupBatchesGpu, &m_packedTransformsGpu }) {
      if (*buffer != nullptr) {
        clearedBuffers.push_back(std::move(*buffer));
      }
    }
  }
}
