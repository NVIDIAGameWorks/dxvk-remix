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
        CONSTANT_BUFFER(POINT_INSTANCER_CULLING_BINDING_CONSTANTS)
        STRUCTURED_BUFFER(POINT_INSTANCER_CULLING_BINDING_TRANSFORMS_INPUT)
        RW_STRUCTURED_BUFFER(POINT_INSTANCER_CULLING_BINDING_INSTANCE_BUFFER)
        RW_STRUCTURED_BUFFER(POINT_INSTANCER_CULLING_BINDING_SURFACE_BUFFER)
      END_PARAMETER()
    };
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

    // Allocate constant buffer (once)
    if (m_cb.ptr() == nullptr) {
      DxvkBufferCreateInfo info;
      info.usage  = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      info.access = VK_ACCESS_TRANSFER_WRITE_BIT;
      info.size   = sizeof(PointInstancerCullingConstants);
      m_cb = dev->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                               DxvkMemoryStats::Category::RTXBuffer,
                               "RTX PointInstancer - Constant Buffer");
    }

    for (const PointInstancerBatch& batch : batches) {
      const uint32_t count = batch.instanceCount;
      if (count == 0) {
        continue;
      }

      // Keep source transforms resident on the GPU and upload only new arrays
      const Rc<DxvkBuffer>& transformsGpu = getTransformsBuffer(ctx, batch.transforms);
      const size_t transformsSize = count * sizeof(Matrix4);

      // Fill constant buffer
      // When culling is disabled, use FLT_MAX so every instance passes the distance test.
      const bool cullingEnabled = enable();
      PointInstancerCullingConstants constants {};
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

      const DxvkBufferSliceHandle cSlice = m_cb->allocSlice();
      ctx->invalidateBuffer(m_cb, cSlice);
      ctx->writeToBuffer(m_cb, 0, sizeof(PointInstancerCullingConstants), &constants);

      // Bind resources
      ctx->bindResourceBuffer(POINT_INSTANCER_CULLING_BINDING_CONSTANTS, DxvkBufferSlice(m_cb));
      ctx->bindResourceBuffer(POINT_INSTANCER_CULLING_BINDING_TRANSFORMS_INPUT,
                              DxvkBufferSlice(transformsGpu, 0, transformsSize));
      ctx->bindResourceBuffer(POINT_INSTANCER_CULLING_BINDING_INSTANCE_BUFFER, DxvkBufferSlice(instanceBuffer));
      ctx->bindResourceBuffer(POINT_INSTANCER_CULLING_BINDING_SURFACE_BUFFER, DxvkBufferSlice(surfaceBuffer));

      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, PointInstancerCullingShader::getShader());

      const VkExtent3D workgroups = util::computeBlockCount(
        VkExtent3D { count, 1, 1 },
        VkExtent3D { 64, 1, 1 });

      ctx->dispatch(workgroups.width, workgroups.height, workgroups.depth);
    }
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
      info.usage  = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      info.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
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
  }
}
