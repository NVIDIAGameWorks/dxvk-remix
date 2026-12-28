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
#include <algorithm>
#include <assert.h>
#include <cstring>
#include <mutex>
#include <vector>

#include "rtx.h"
#include "rtx_context.h"
#include "rtx_opacity_micromap_manager.h"
#include "rtx_scene_manager.h"
#include "rtx_accel_manager.h"
#include "rtx_point_instancer_system.h"

#include "../d3d9/d3d9_state.h"
#include "../../util/util_global_time.h"
#include "rtx_matrix_helpers.h"
#include "rtx_skipping_writer.h"

#include "dxvk_scoped_annotation.h"
#include "rtx_options.h"

#include "rtx/pass/instance_definitions.h"
#include "rtx/concept/billboard.h"

#include "rtx/pass/common_binding_indices.h"

namespace dxvk {

  // Make this static and not a member of AccelManager to make it safe updating the count from ~PooledBlas()
  static int g_blasCount = 0;

  AccelManager::AccelManager(DxvkDevice* device)
    : CommonDeviceObject(device)
    , m_gpuCrashRecorder(
        device->config().enableGpuCrashState,
        device->config().enableGpuCrashStateBufferRetention)
    // Note: The scratch buffer's device address must be aligned to the minimum alignment required by the Vulkan runtime, otherwise
    //    // even if scratch allocation offsets are aligned they may add to a device address which will mess up this alignment (the alignment
    //    // requirement in Vulkan applies to the scratch buffer's device address, not just an offset as the name may imply). The lack of
    //    // this alignment override created issues on Intel GPUs where the min scratch alignment is 128 bytes but the underlying buffer was
    //    // only allocated with a 64 byte alignment.
    //    // Note: This could use the value of m_scratchAlignment, but this is duplicated to avoid potential future initialization order issues.
    , m_scratchAlignment(device->properties().khrDeviceAccelerationStructureProperties.minAccelerationStructureScratchOffsetAlignment) {
  }

  void AccelManager::clear(DxvkContext* ctx) {
    m_gpuCrashRecorder.clear();
    m_blasPool.clear();

    // Releases the BLASes of the cleared scene that compaction and the fast path hold.
    // Command lists still track the ones that submitted work uses.
    m_activeDynamicBlases.clear();
    // Drops the cleared scene's surfaces, so that a frame without instances does not trace the TLAS that references the released BLASes.
    // The surface buffer itself is released below, once the context no longer binds it.
    m_reorderedSurfaces.clear();
    m_pointInstancerBatches.clear();
    memset(m_pointInstancerSlotsPerType, 0, sizeof(m_pointInstancerSlotsPerType));
    m_compactionWrites.clear();
    for (const Rc<BlasCompactionQueries>& queries : m_compactionQueries) {
      queries->blases.clear();
    }
    m_compactionQueries.clear();
    m_retiredBlas.clear();
    m_uncompactedBlasBytes = 0;

    // Invalidate incremental rebuild cache
    m_cachedBuckets.clear();
    m_instanceBucketIndex.clear();
    m_cachedDynamicBlasEntries.clear();
    resetUniqueDynamicBlasGroups();
    m_lastProcessedGeneration = UINT64_MAX;
    m_ommBindPending = false;

    // The context may still bind these, so keep them until releaseClearedBindings() can unbind the matching slots.
    // Without a context, that happens once the render context calls it.
    if (m_vkInstanceBuffer != nullptr) {
      m_clearedBuffers.push_back(std::move(m_vkInstanceBuffer));
    }
    if (m_surfaceBuffer != nullptr) {
      m_clearedBuffers.push_back(std::move(m_surfaceBuffer));
    }
    m_device->getCommon()->metaPointInstancerSystem().clear(m_clearedBuffers);
    m_vkInstanceBuffer = nullptr;
    m_surfaceBuffer = nullptr;
    for (uint32_t type = 0; type < Tlas::Count; ++type) {
      Tlas& tlas = m_device->getCommon()->getResources().getTLAS(Tlas::Type(type));
      for (Rc<DxvkAccelStructure>* pAccelStructure : { &tlas.accelStructure, &tlas.previousAccelStructure }) {
        if (*pAccelStructure != nullptr) {
          m_clearedAccelStructures.push_back(std::move(*pAccelStructure));
        }
        *pAccelStructure = nullptr;
      }
    }

    if (ctx != nullptr) {
      releaseClearedBindings(*ctx);
    }
  }

  void AccelManager::releaseClearedBindings(DxvkContext& ctx) {
    if (m_clearedBuffers.empty() && m_clearedAccelStructures.empty()) {
      return;
    }

    const auto isClearedBuffer = [this](const DxvkBuffer* pBuffer) {
      return std::any_of(m_clearedBuffers.begin(), m_clearedBuffers.end(), [pBuffer](const Rc<DxvkBuffer>& cleared) { return cleared.ptr() == pBuffer; });
    };
    const auto isClearedAccelStructure = [this](const DxvkAccelStructure* pAccelStructure) {
      return std::any_of(m_clearedAccelStructures.begin(), m_clearedAccelStructures.end(),
                         [pAccelStructure](const Rc<DxvkAccelStructure>& cleared) { return cleared.ptr() == pAccelStructure; });
    };

    // Passes share slot numbers, so unbind only the slots that still hold a cleared object.
    // Command lists track their own references, so work in flight is not affected.
    for (uint32_t slot = 0; slot < MaxNumResourceSlots; ++slot) {
      const DxvkShaderResourceSlot& binding = ctx.getShaderResourceSlot(slot);
      if (binding.accelStructure != nullptr && isClearedAccelStructure(binding.accelStructure.ptr())) {
        ctx.bindAccelerationStructure(slot, nullptr);
      }
      if (binding.bufferSlice.defined() && isClearedBuffer(binding.bufferSlice.buffer().ptr())) {
        ctx.bindResourceBuffer(slot, DxvkBufferSlice());
      }
    }

    m_clearedBuffers.clear();
    m_clearedAccelStructures.clear();
  }

  void AccelManager::resetUniqueDynamicBlasGroups() {
    for (uint32_t i = 0; i < m_uniqueDynamicBlasCount; ++i) {
      m_uniqueDynamicBlas[i].blasEntry = nullptr;
      m_uniqueDynamicBlas[i].instances.clear();
    }
    m_uniqueDynamicBlasCount = 0;
    m_uniqueDynamicBlasIndex.clear();
  }

  void AccelManager::removeInstanceFromBucketCache(RtInstance* instance) {
    if (m_instanceBucketIndex.erase(instance) == 0) {
      return;
    }

    m_lastProcessedGeneration = UINT64_MAX;
  }

  void AccelManager::garbageCollection() {
    // Can be configured per game: 'rtx.numFramesToKeepBLAS'
    // Note: keep the BLAS for at least two frames so that they're alive for previous-frame TLAS access.
    const uint32_t numFramesToKeepBLAS = std::max(RtxOptions::enablePreviousTLAS() ? 2u : 1u, RtxOptions::numFramesToKeepBLAS());

    // Remove instances past their lifetime or marked for GC explicitly
    const uint32_t currentFrame = m_device->getCurrentFrameId();

    // Remove all pooled BLAS that haven't been used for a few frames
    for (uint32_t i = 0; i < m_blasPool.size();) {
      Rc<PooledBlas>& blas = m_blasPool[i];

      if (blas->frameLastTouched + numFramesToKeepBLAS < currentFrame) {
        // Put this BLAS to the end of the vector
        std::swap(blas, m_blasPool.back());
        // Remove the last element
        m_blasPool.pop_back();
        continue;
      }
      ++i;
    }

    m_device->getCommon()->metaPointInstancerSystem().garbageCollect();
  }

  PooledBlas::PooledBlas() {
    ++g_blasCount;
    buildInfo.geometryCount = 0;
    buildInfo.pGeometries = nullptr;
  }

  PooledBlas::~PooledBlas() {
    if (buildInfo.pGeometries) {
      delete[] buildInfo.pGeometries;
      buildInfo.pGeometries = nullptr;
    }
    accelerationStructureReference = 0;
    accelStructure = nullptr;
    setBoundOmms({});
    --g_blasCount;
  }

  void PooledBlas::setBoundOmms(std::vector<Rc<DxvkOpacityMicromap>>&& omms) {
    for (const Rc<DxvkOpacityMicromap>& omm : omms) {
      ++omm->blasPinCount;
    }
    for (const Rc<DxvkOpacityMicromap>& omm : m_boundOmms) {
      --omm->blasPinCount;
    }
    m_boundOmms = std::move(omms);
  }

  // Keep a copy of the build info to validate it for potential updateability
  static void copyAccelerationStructureBuildGeometryInfo(const VkAccelerationStructureBuildGeometryInfoKHR& srcInfo, VkAccelerationStructureBuildGeometryInfoKHR& dstInfo)
  {
    const VkAccelerationStructureGeometryKHR* pGeometries = dstInfo.pGeometries;
    if (srcInfo.pGeometries) {
      if (srcInfo.geometryCount != dstInfo.geometryCount) {
        if (pGeometries) {
          delete[] pGeometries;
        }
        pGeometries = new VkAccelerationStructureGeometryKHR[srcInfo.geometryCount];
      }
      std::memcpy((void*) pGeometries, srcInfo.pGeometries, srcInfo.geometryCount * sizeof(VkAccelerationStructureGeometryKHR));

      dstInfo = srcInfo;
      dstInfo.pGeometries = pGeometries;
    }
  }

  // Returns true when both geometries have no opacity micromap, or the same one with the same triangle index buffer.
  // The old descriptor stays valid because the BLAS pins its micromap for its lifetime.
  static bool isSameOpacityMicromapBinding(const void* pOldNext, const void* pNewNext) {
    if (pOldNext == nullptr && pNewNext == nullptr) {
      return true;
    }

    if (pOldNext == nullptr || pNewNext == nullptr || !AccelManager::DynamicBlasOptions::updateWithOpacityMicromap()) {
      return false;
    }

    const auto* pOld = static_cast<const VkAccelerationStructureTrianglesOpacityMicromapEXT*>(pOldNext);
    const auto* pNew = static_cast<const VkAccelerationStructureTrianglesOpacityMicromapEXT*>(pNewNext);

    return pOld->sType == VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_TRIANGLES_OPACITY_MICROMAP_EXT &&
           pNew->sType == VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_TRIANGLES_OPACITY_MICROMAP_EXT &&
           pOld->pNext == nullptr && pNew->pNext == nullptr &&
           pOld->micromap == pNew->micromap &&
           pOld->indexType == pNew->indexType &&
           pOld->indexBuffer.deviceAddress == pNew->indexBuffer.deviceAddress &&
           pOld->indexStride == pNew->indexStride &&
           pOld->baseTriangle == pNew->baseTriangle &&
           pOld->usageCountsCount == pNew->usageCountsCount &&
           pOld->pUsageCounts == pNew->pUsageCounts &&
           pOld->ppUsageCounts == pNew->ppUsageCounts;
  }

  uint32_t AccelManager::getBlasCount() {
    // Should never be negative, but just in case...
    return uint32_t(std::max(g_blasCount, 0));
  }

  bool AccelManager::BlasBucket::tryAddInstance(RtInstance* instance, VkDeviceAddress transformDeviceAddress) {
    const uint8_t geometryInstanceMask = instance->getVkInstance().mask;
    const uint32_t geometryCustomIndexFlags = instance->getVkInstance().instanceCustomIndex & ~uint32_t(CUSTOM_INDEX_SURFACE_MASK);
    const bool geometryUsesUnorderedApproximations = instance->usesUnorderedApproximations();
    const VkGeometryInstanceFlagsKHR geometryInstanceFlags = instance->getVkInstance().flags;
    const uint32_t geometryInstanceShaderBindingTableRecordOffset = instance->getVkInstance().instanceShaderBindingTableRecordOffset;

    if (!geometries.empty()) {
      if (instanceMask != geometryInstanceMask) {
        return false;
      }
      if (instanceShaderBindingTableRecordOffset != geometryInstanceShaderBindingTableRecordOffset) {
        return false;
      }
      if (customIndexFlags != geometryCustomIndexFlags) {
        return false;
      }
      if (instanceFlags != geometryInstanceFlags) {
        return false;
      }
      if (usesUnorderedApproximations != geometryUsesUnorderedApproximations) {
        return false;
      }
      if (hasSssInstances != instance->isSubsurface()) {
        return false;
      }
    }

    BlasEntry* blasEntry = instance->getBlas();

    // The BlasEntry's own geometries stay in object space: a dynamic BLAS of the same mesh is built from them.
    const size_t firstGeometry = geometries.size();
    geometries.insert(geometries.end(), blasEntry->buildGeometries.begin(), blasEntry->buildGeometries.end());
    for (size_t i = firstGeometry; i < geometries.size(); ++i) {
      geometries[i].geometry.triangles.transformData.deviceAddress = transformDeviceAddress;
    }
    ranges.insert(ranges.end(), blasEntry->buildRanges.begin(), blasEntry->buildRanges.end());

    for (auto& range : blasEntry->buildRanges) {
      originalInstances.push_back(instance);
      primitiveCounts.push_back(range.primitiveCount);
    }
    instanceBillboardIndices.insert(instanceBillboardIndices.end(), instance->billboardIndices.begin(), instance->billboardIndices.end());
    indexOffsets.insert(indexOffsets.end(), instance->indexOffsets.begin(), instance->indexOffsets.end());

    instanceShaderBindingTableRecordOffset = geometryInstanceShaderBindingTableRecordOffset;
    instanceMask = geometryInstanceMask;
    customIndexFlags = geometryCustomIndexFlags;
    instanceFlags = geometryInstanceFlags;
    usesUnorderedApproximations = geometryUsesUnorderedApproximations;
    hasSssInstances = instance->isSubsurface();
    return true;
  }

  // Returns whether the instance splits its geometry into one build geometry per billboard, so that each billboard binds its own opacity micromap.
  // ToDo: get rid of usesIndices requirement, it's not needed to build OMMs. It's only used by fillGeometryInfoFromBlasEntry.
  static bool usesSplitBillboardGeometry(const BlasEntry& blasEntry, const RtInstance& instance, const OpacityMicromapManager* opacityMicromapManager) {
    return blasEntry.modifiedGeometryData.usesIndices() &&
           opacityMicromapManager &&
           opacityMicromapManager->isActive() &&
           OpacityMicromapManager::usesOpacityMicromap(instance) &&
           OpacityMicromapManager::usesSplitBillboardOpacityMicromap(instance);
  }

  static void fillGeometryInfoFromBlasEntry(BlasEntry& blasEntry, RtInstance& instance, const OpacityMicromapManager* opacityMicromapManager) {
    ScopedCpuProfileZone();
    blasEntry.buildGeometries.clear();
    blasEntry.buildRanges.clear();
    blasEntry.buildGeometriesFrame = blasEntry.frameLastUpdated;
    instance.billboardIndices.clear();
    instance.indexOffsets.clear();
    instance.clearBillboardGeometryDirty();

    const bool usesIndices = blasEntry.modifiedGeometryData.usesIndices();

    // Associate each billboard with a unique geometry entry
    if (usesSplitBillboardGeometry(blasEntry, instance, opacityMicromapManager)) {

      VkAccelerationStructureGeometryKHR geometry = {};
      geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
      geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
      geometry.flags = instance.getGeometryFlags();

      VkAccelerationStructureGeometryTrianglesDataKHR& triangleData = geometry.geometry.triangles;
      triangleData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
      triangleData.indexData.deviceAddress = blasEntry.modifiedGeometryData.indexBuffer.getDeviceAddress();
      triangleData.indexType = blasEntry.modifiedGeometryData.indexBuffer.indexType();
      triangleData.vertexData.deviceAddress = blasEntry.modifiedGeometryData.positionBuffer.getDeviceAddress() + blasEntry.modifiedGeometryData.positionBuffer.offsetFromSlice();
      triangleData.vertexStride = blasEntry.modifiedGeometryData.positionBuffer.stride();
      triangleData.vertexFormat = blasEntry.modifiedGeometryData.positionBuffer.vertexFormat();
      triangleData.maxVertex = blasEntry.modifiedGeometryData.vertexCount - 1;

      assert((blasEntry.modifiedGeometryData.calculatePrimitiveCount() & 1) == 0);
      VkAccelerationStructureBuildRangeInfoKHR buildRange = {};
      buildRange.primitiveCount = 2;

      for (uint32_t billboardIndex = 0; billboardIndex < instance.getBillboardCount(); billboardIndex++) {
        const uint32_t kNumIndicesPerBillboardQuad = buildRange.primitiveCount * 3;
        buildRange.primitiveOffset = (billboardIndex * kNumIndicesPerBillboardQuad * blasEntry.modifiedGeometryData.indexBuffer.stride());
        blasEntry.buildGeometries.push_back(geometry);
        blasEntry.buildRanges.push_back(buildRange);
        instance.billboardIndices.push_back(billboardIndex);
        instance.indexOffsets.push_back(billboardIndex * kNumIndicesPerBillboardQuad);
      }
    } else {
      VkAccelerationStructureGeometryKHR geometry = {};

      geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
      geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
      geometry.flags = instance.getGeometryFlags();

      VkAccelerationStructureGeometryTrianglesDataKHR& triangleData = geometry.geometry.triangles;

      const bool usesIndices = blasEntry.modifiedGeometryData.usesIndices();

      triangleData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;

      if (usesIndices) {
        triangleData.indexData.deviceAddress = blasEntry.modifiedGeometryData.indexBuffer.getDeviceAddress();
        triangleData.indexType = blasEntry.modifiedGeometryData.indexBuffer.indexType();
      } else {
        triangleData.indexData.deviceAddress = 0;
        triangleData.indexType = VK_INDEX_TYPE_NONE_KHR;
      }

      triangleData.vertexData.deviceAddress = blasEntry.modifiedGeometryData.positionBuffer.getDeviceAddress() + blasEntry.modifiedGeometryData.positionBuffer.offsetFromSlice();
      triangleData.vertexStride = blasEntry.modifiedGeometryData.positionBuffer.stride();
      triangleData.vertexFormat = blasEntry.modifiedGeometryData.positionBuffer.vertexFormat();
      triangleData.maxVertex = blasEntry.modifiedGeometryData.vertexCount - 1;

      VkAccelerationStructureBuildRangeInfoKHR buildRange = {};
      buildRange.primitiveCount = blasEntry.modifiedGeometryData.calculatePrimitiveCount();
      buildRange.primitiveOffset = 0;

      blasEntry.buildGeometries.push_back(geometry);
      blasEntry.buildRanges.push_back(buildRange);
      instance.billboardIndices.push_back(0);
      instance.indexOffsets.push_back(0);
    }
  }
  int AccelManager::getCurrentFramePrimitiveIDPrefixSumBufferID() const {
    return m_device->getCurrentFrameId() & 0x1;
  }

  uint32_t additionalAccelerationStructureFlags() {
    return RtxOptions::lowMemoryGpu() ? VK_BUILD_ACCELERATION_STRUCTURE_LOW_MEMORY_BIT_KHR : 0;
  }

  void AccelManager::createAndBuildIntersectionBlas(Rc<DxvkContext> ctx, DxvkBarrierSet& execBarriers) {
    if (m_intersectionBlas.ptr()) {
      return;
    }

    VkAccelerationStructureGeometryKHR geometry {};
    geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    geometry.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
    geometry.geometry.aabbs.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
    geometry.geometry.aabbs.stride = sizeof(VkAabbPositionsKHR);

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo;
    buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    buildInfo.pNext = nullptr;
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    buildInfo.flags = additionalAccelerationStructureFlags();
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.srcAccelerationStructure = VK_NULL_HANDLE;
    buildInfo.dstAccelerationStructure = VK_NULL_HANDLE;
    buildInfo.geometryCount = 1;
    buildInfo.pGeometries = &geometry;
    buildInfo.ppGeometries = nullptr;

    uint32_t maxPrimitiveCount = 1;
    VkAccelerationStructureBuildSizesInfoKHR sizeInfo {};
    sizeInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    m_device->vkd()->vkGetAccelerationStructureBuildSizesKHR(m_device->handle(), VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &buildInfo, &maxPrimitiveCount, &sizeInfo);

    m_intersectionBlas = createPooledBlas(sizeInfo.accelerationStructureSize, "BLAS Intersection");
    
    buildInfo.dstAccelerationStructure = m_intersectionBlas->accelStructure->getAccelStructure();

    VkAabbPositionsKHR aabbPositions = { -1.f, -1.f, -1.f, 1.f, 1.f, 1.f };

    DxvkBufferCreateInfo info;
    info.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
    info.access = VK_ACCESS_TRANSFER_WRITE_BIT;
    info.size = sizeof(aabbPositions);

    m_aabbBuffer = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXAccelerationStructure, "AABB Buffer");
    // Note: don't use ctx->updateBuffer() because that will place the command on the InitBuffer, not ExecBuffer.
    ctx->getCommandList()->cmdUpdateBuffer(DxvkCmdBuffer::ExecBuffer, m_aabbBuffer->getBufferRaw(), m_aabbBuffer->getSliceHandle().offset, sizeof(aabbPositions), &aabbPositions);
    
    execBarriers.accessBuffer(
      m_aabbBuffer->getSliceHandle(),
      VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
      VK_ACCESS_SHADER_READ_BIT);

    // No other build may have allocated the scratch buffer this frame, so allocate it before the barrier uses it.
    const size_t requiredScratchAllocSize = sizeInfo.buildScratchSize + m_scratchAlignment;
    const Rc<DxvkBuffer> scratchBuffer = getScratchMemory(requiredScratchAllocSize);

    execBarriers.accessBuffer(
      scratchBuffer->getSliceHandle(),
      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
      VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_NV,
      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
      VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_NV);

    execBarriers.recordCommands(ctx->getCommandList());
    ctx->getCommandList()->trackResource<DxvkAccess::Write>(scratchBuffer);

    geometry.geometry.aabbs.data.deviceAddress = m_aabbBuffer->getDeviceAddress();

    buildInfo.scratchData.deviceAddress = scratchBuffer->getDeviceAddress();
    assert(buildInfo.scratchData.deviceAddress % m_scratchAlignment == 0); // Note: Required by the Vulkan specification.

    VkAccelerationStructureBuildRangeInfoKHR buildRange {};
    buildRange.primitiveCount = 1;
    const VkAccelerationStructureBuildRangeInfoKHR* pBuildRange = &buildRange;

    ctx->getCommandList()->vkCmdBuildAccelerationStructuresKHR(1, &buildInfo, &pBuildRange);

    execBarriers.accessBuffer(
      scratchBuffer->getSliceHandle(),
      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
      VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_NV,
      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
      VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_NV);

    execBarriers.recordCommands(ctx->getCommandList());
    ctx->getCommandList()->trackResource<DxvkAccess::Read>(scratchBuffer);
  }

  Rc<DxvkBuffer> AccelManager::getScratchMemory(const size_t requiredScratchAllocSize) {
    if (m_scratchBuffer == nullptr || m_scratchBuffer->info().size < requiredScratchAllocSize) {
      DxvkBufferCreateInfo bufferCreateInfo {};
      bufferCreateInfo.size = requiredScratchAllocSize;
      bufferCreateInfo.access = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
      bufferCreateInfo.stages = VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
      bufferCreateInfo.usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
      m_scratchBuffer = m_device->createBuffer(bufferCreateInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXAccelerationStructure, "BVH Scratch");
    }

    return m_scratchBuffer;
  }

  Rc<PooledBlas> AccelManager::createPooledBlas(size_t bufferSize, const char* name) const {
    auto newBlas = new PooledBlas();

    DxvkBufferCreateInfo bufferCreateInfo {};
    bufferCreateInfo.size = bufferSize;
    bufferCreateInfo.access = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    bufferCreateInfo.stages = VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    bufferCreateInfo.usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    newBlas->accelStructure = m_device->createAccelStructure(bufferCreateInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, name);

    newBlas->accelerationStructureReference = newBlas->accelStructure->getAccelDeviceAddress();

    return newBlas;
  }

  // Force Merge All Meshes is a debugging override, so it also keeps meshes out of static BLASes.
  static bool isStaticBlasEnabled() {
    return AccelManager::StaticBlasOptions::enable() && !RtxOptions::forceMergeAllMeshes();
  }

  VkAccelerationStructureBuildSizesInfoKHR AccelManager::getFirstBuildSizes(uint32_t vertexCount, uint32_t triangleCount, bool skinned) const {
    VkAccelerationStructureGeometryKHR geometry {};
    {
      geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
      geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
      geometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
      geometry.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
      geometry.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
      geometry.geometry.triangles.vertexStride = sizeof(float) * 3;
      geometry.geometry.triangles.maxVertex = vertexCount > 0 ? vertexCount - 1 : 0;
      geometry.geometry.triangles.indexType = VK_INDEX_TYPE_UINT32;
    }

    // Matches the flags mergeInstancesIntoBlas gives a first build.
    const bool compact = !skinned && isStaticBlasEnabled();
    VkAccelerationStructureBuildGeometryInfoKHR buildInfo {};
    {
      buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
      buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
      buildInfo.flags = (compact ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR
                                 : VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR) |
                        additionalAccelerationStructureFlags();
      buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
      buildInfo.geometryCount = 1;
      buildInfo.pGeometries = &geometry;
    }

    VkAccelerationStructureBuildSizesInfoKHR sizes {};
    {
      sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    }
    m_device->vkd()->vkGetAccelerationStructureBuildSizesKHR(m_device->handle(), VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                                             &buildInfo, &triangleCount, &sizes);
    return sizes;
  }

  size_t AccelManager::getUncompactedBlasBytes() const {
    size_t bytes = m_uncompactedBlasBytes;
    for (const auto& retired : m_retiredBlas) {
      bytes += retired.first->info().size;
    }
    return bytes;
  }

  bool AccelManager::requestsOwnBlas(const RtInstance& instance, const BlasEntry& blasEntry) const {
    const uint32_t minPrimsInDynamicBLAS = std::max(RtxOptions::minPrimsInDynamicBLAS(), 100u);
    const uint32_t maxPrimsForMergedBLAS = RtxOptions::maxPrimsInMergedBLAS();
    const uint32_t blasPrims = blasEntry.modifiedGeometryData.calculatePrimitiveCount();

    // Static geometry moved by a bone every frame (RasterGeometry::rigidBone) gets its own BLAS, built once.
    // In a merged BLAS, its new transform every frame would rebuild that BLAS.
    const bool movedByBone = blasEntry.input.getGeometryData().rigidBone >= 0;

    // A BLAS built for compaction belongs to a static BLAS, which isStaticBlas routes, so it is dropped when the geometry loses it.
    const bool keepDynamicBlas = std::any_of(blasEntry.dynamicBlases.begin(), blasEntry.dynamicBlases.end(), [](const BlasEntry::DynamicBlas& dynamicBlas) {
      return dynamicBlas.blas != nullptr && !(dynamicBlas.blas->buildInfo.flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR);
    });

    // A replacement mesh gets a BLAS of its own that TLAS instances place.
    // Merged BLASes would copy it once per instance.
    const bool ownReplacement = blasEntry.input.isReplacementMesh;

    // Figure out if this blas should be a dynamic one
    const bool requestDynamicBlas = ownReplacement ||
                                    movedByBone ||
                                    instance.surface.instancesToObject != nullptr ||    // Point instancer geometry is replicated many times in a scene, we want to reuse the BLAS memory for these objects
                                    blasEntry.input.getSkinningState().numBones != 0 || // Skinned meshes are always desirable to give a dynamic BLAS, since we'll want to make use of BVH update for performance reasons
                                    blasEntry.getLinkedInstances().size() > 1  ||       // Meshes that are used in instances multiple times should benefit from BLAS reuse
                                    keepDynamicBlas ||                                  // If we already have a dynamic BLAS, keep using it.
                                    blasPrims > maxPrimsForMergedBLAS ||                // Avoid large meshes ending up in the merged BLAS which is built every frame.  # prims is proportional to build cost.
                                    RtxOptions::minimizeBlasMerging();                  // Option to attempt putting as many objects into dynamic BLAS as possible.

    const bool forceMergedBlas = (blasEntry.splitLayoutPass == m_scenePass ||                                    // An instance splits this geometry into one build geometry per billboard, which only merged BLASes hold
                                  (!RtxOptions::minimizeBlasMerging() && !movedByBone && !ownReplacement && blasPrims < minPrimsInDynamicBLAS) ||   // Avoid creating lots of small dynamic BLAS
                                  RtxOptions::forceMergeAllMeshes()) &&                                         // Setting to force all meshes into the merged BLAS
                                    instance.surface.instancesToObject == nullptr;                              // Never merge point instancer geometry

    return requestDynamicBlas && !forceMergedBlas;
  }

  bool AccelManager::decideStaticBlasRouting(const std::vector<RtInstance*>& instances, const uint32_t currentFrame) {
    ++m_scenePass;
    m_routedBlasEntries.clear();
    m_nextStaticBlasFrame = kInvalidFrameIndex;
    const bool enabled = isStaticBlasEnabled();
    // Disabled static BLASes leave every decision stale, so isStaticBlas returns false without visiting the instances.
    // Geometries that had one are not in cached buckets, so no bucket needs re-routing.
    if (!enabled) {
      return false;
    }
    // A mesh must go at least one frame unchanged, so that one changing every frame never gets a static BLAS.
    const uint32_t minStaticFrames = std::max(StaticBlasOptions::minStaticFrames(), 1u);

    // Skips the instances that the routing loop in mergeInstancesIntoBlas skips before it checks the bucket cache.
    // Instances in clean cached buckets count too, since they must take the same route as the rest of their geometry.
    for (RtInstance* instance : instances) {
      if (instance->isHidden() || instance->isMarkedForGC() || instance->getVkInstance().mask == 0) {
        continue;
      }
      BlasEntry* blasEntry = instance->getBlas();
      assert(blasEntry);

      // A billboard instance can split its geometry for opacity micromaps, which a static BLAS does not support.
      const bool instanceQualifies = instance->getBillboardCount() == 0;
      if (blasEntry->staticBlasPass != m_scenePass) {
        // A decision from before the previous pass is stale, since a pass with static BLASes disabled does not decide.
        const bool previous = blasEntry->staticBlas && blasEntry->staticBlasPass + 1 == m_scenePass;
        blasEntry->staticBlasPass = m_scenePass;
        m_routedBlasEntries.emplace_back(blasEntry, previous);
        blasEntry->staticBlas = true;
        blasEntry->staticBlasOwnRequested = false;
      }
      blasEntry->staticBlas = blasEntry->staticBlas && instanceQualifies;
      blasEntry->staticBlasOwnRequested = blasEntry->staticBlasOwnRequested || requestsOwnBlas(*instance, *blasEntry);
    }

    // A mesh must get a BLAS of its own anyway, must not be skinned, and must go unchanged for a while.
    // A mesh that would be merged stays merged, whatever its size: rtx.maxPrimsInMergedBLAS decides which meshes are too large to merge.
    // A static mesh stays static while it does not change, even when nothing else gives it a BLAS of its own any more,
    // for example when it is down to one instance, since merging it would discard its compacted BLAS.
    // A skinned mesh keeps an updateable BLAS, since a compacted BLAS cannot be updated when the mesh animates.
    // A replacement whose vertices never changed goes static at once, so that it does not get a fast-build BLAS first.
    bool anyChanged = false;
    for (const auto& [blasEntry, previous] : m_routedBlasEntries) {
      const uint32_t unchangedFrames = currentFrame - blasEntry->frameLastUpdated;
      const bool isReplacement = blasEntry->input.isReplacementMesh;
      const bool eligible = blasEntry->staticBlas && (blasEntry->staticBlasOwnRequested || previous) && blasEntry->input.getSkinningState().numBones == 0;
      const bool neverUpdated = isReplacement && blasEntry->frameLastUpdated == blasEntry->frameCreated;
      blasEntry->staticBlas = eligible && (unchangedFrames >= minStaticFrames || neverUpdated);
      if (eligible && !blasEntry->staticBlas) {
        // Saturates, so that a wrapping frame counter cannot schedule a pass in the past.
        const uint64_t staticFrame = uint64_t(currentFrame) + (minStaticFrames - unchangedFrames);
        m_nextStaticBlasFrame = std::min(m_nextStaticBlasFrame, uint32_t(std::min<uint64_t>(staticFrame, kInvalidFrameIndex - 1)));
      }
      blasEntry->staticBlasChanged = blasEntry->staticBlas != previous;
      anyChanged = anyChanged || blasEntry->staticBlasChanged;
    }
    return anyChanged;
  }

  void AccelManager::onBlasBuild(PooledBlas& blas, VkBuildAccelerationStructureFlagsKHR flags) {
    // A new build has no compacted size yet, so a build that allows compaction is queued for a size query.
    blas.frameLastBuilt = m_device->getCurrentFrameId();
    blas.compactedSize = 0;
    blas.awaitingCompaction = (flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR) != 0;
    if (blas.awaitingCompaction) {
      m_compactionWrites.push_back(&blas);
    }
  }

  void AccelManager::queryCompactedSizes(Rc<DxvkContext> ctx) {
    // Reads the sizes queried in earlier frames once their command list has finished.
    while (!m_compactionQueries.empty() && !m_compactionQueries.front()->isInUse()) {
      BlasCompactionQueries& queries = *m_compactionQueries.front();
      std::vector<uint64_t> sizes(queries.blases.size());
      const bool read = queries.vkd->vkGetQueryPoolResults(queries.vkd->device(), queries.pool, 0, uint32_t(sizes.size()), sizes.size() * sizeof(uint64_t),
                                                           sizes.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
      for (size_t i = 0; i < sizes.size(); ++i) {
        // A size is stale when its BLAS was rebuilt after the query, which queued it again.
        PooledBlas& blas = *queries.blases[i];
        if (blas.frameLastBuilt <= queries.frame) {
          blas.compactedSize = read ? sizes[i] : 0;
          // A BLAS without a size, or one that compaction would not shrink, stays as it is.
          blas.awaitingCompaction = blas.compactedSize != 0 && blas.compactedSize < blas.accelStructure->info().size;
        }
      }
      if (read) {
        // Forces the next frame to process the scene even when nothing changed, so that it compacts these BLASes.
        m_lastProcessedGeneration = UINT64_MAX;
      }
      // Releases the BLASes here, not on the thread where the command list later drops the queries.
      queries.blases.clear();
      m_compactionQueries.erase(m_compactionQueries.begin());
    }

    // Queries the sizes of this frame's builds, which the barrier in buildTlas has finished.
    if (m_compactionWrites.empty()) {
      return;
    }
    Rc<BlasCompactionQueries> queries = new BlasCompactionQueries();
    queries->vkd = m_device->vkd();
    queries->frame = m_device->getCurrentFrameId();
    queries->blases.swap(m_compactionWrites);
    VkQueryPoolCreateInfo poolInfo { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
    poolInfo.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
    poolInfo.queryCount = uint32_t(queries->blases.size());
    VkQueryPool pool = VK_NULL_HANDLE;
    const VkResult result = queries->vkd->vkCreateQueryPool(queries->vkd->device(), &poolInfo, nullptr, &pool);
    if (result != VK_SUCCESS) {
      // The BLASes stay uncompacted, since they get no compacted size.
      ONCE(Logger::warn(str::format("Failed to create BLAS compaction query pool: ", result)));
      for (const Rc<PooledBlas>& blas : queries->blases) {
        blas->awaitingCompaction = false;
      }
      return;
    }
    queries->pool = pool;
    std::vector<VkAccelerationStructureKHR> handles;
    for (const Rc<PooledBlas>& blas : queries->blases) {
      handles.push_back(blas->accelStructure->getAccelStructure());
    }
    ctx->getCommandList()->cmdResetQueryPool(queries->pool, 0, poolInfo.queryCount);
    ctx->vkCmdWriteAccelerationStructuresPropertiesKHR(poolInfo.queryCount, handles.data(), VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, queries->pool, 0);
    ctx->getCommandList()->trackResource<DxvkAccess::Write>(queries);
    m_compactionQueries.push_back(std::move(queries));
  }

  bool AccelManager::compactBlas(Rc<DxvkContext> ctx, PooledBlas& blas, size_t& copiedBytes) {
    // Compacts a BLAS once its compacted size is known and the frame's budget allows.
    // The first copy of a frame may exceed the budget, so that a BLAS larger than the budget still gets compacted.
    const size_t size = blas.accelStructure->info().size;
    if (blas.compactedSize == 0 || blas.compactedSize >= size) {
      return false;
    }
    const size_t budget = size_t(StaticBlasOptions::compactionBudgetMB()) << 20;
    if (budget != 0 && copiedBytes != 0 && copiedBytes + size > budget) {
      // Forces the next frame to process the scene even when nothing changed, so that it compacts this BLAS.
      m_lastProcessedGeneration = UINT64_MAX;
      return false;
    }
    copiedBytes += size;

    // The PooledBlas switches to the copy, and buildTlas keeps the original alive while earlier frames may still trace it.
    const Rc<PooledBlas> compacted = createPooledBlas(blas.compactedSize, "BLAS Compacted");
    VkCopyAccelerationStructureInfoKHR copyInfo { VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR };
    copyInfo.src = blas.accelStructure->getAccelStructure();
    copyInfo.dst = compacted->accelStructure->getAccelStructure();
    copyInfo.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
    ctx->vkCmdCopyAccelerationStructureKHR(&copyInfo);
    ctx->getCommandList()->trackResource<DxvkAccess::Read>(blas.accelStructure);
    ctx->getCommandList()->trackResource<DxvkAccess::Write>(compacted->accelStructure);
    m_retiredBlas.emplace_back(std::move(blas.accelStructure), m_device->getCurrentFrameId());
    blas.accelStructure = compacted->accelStructure;
    blas.accelerationStructureReference = compacted->accelerationStructureReference;
    blas.awaitingCompaction = false;
    return true;
  }

  static void trackBlasBuildResources(const Rc<DxvkContext>& ctx, DxvkBarrierSet& execBarriers, const BlasEntry* blasEntry) {
    auto& positionBuffer = blasEntry->modifiedGeometryData.positionBuffer.buffer();

    execBarriers.accessBuffer(
      positionBuffer->getSliceHandle(),
      positionBuffer->info().stages,
      positionBuffer->info().access,
      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
      VK_ACCESS_SHADER_READ_BIT);

    auto& indexBuffer = blasEntry->modifiedGeometryData.indexBuffer.buffer();

    execBarriers.accessBuffer(
      indexBuffer->getSliceHandle(),
      indexBuffer->info().stages,
      indexBuffer->info().access,
      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
      VK_ACCESS_SHADER_READ_BIT);

    auto& cb = ctx->getCommandList();

    cb->trackResource<DxvkAccess::Read>(indexBuffer);
    cb->trackResource<DxvkAccess::Read>(positionBuffer);

    execBarriers.recordCommands(cb);
  }

  // Tracks the micromaps a BLAS was built with, so they outlive every command list that uses the BLAS.
  static void trackBoundOmms(const Rc<DxvkContext>& ctx, const PooledBlas& blas) {
    for (const Rc<DxvkOpacityMicromap>& omm : blas.getBoundOmms()) {
      ctx->getCommandList()->trackResource<DxvkAccess::Read>(omm);
    }
  }

  void AccelManager::mergeInstancesIntoBlas(Rc<DxvkContext> ctx, 
                                            DxvkBarrierSet& execBarriers, 
                                            const std::vector<TextureRef>& textures,
                                            const CameraManager& cameraManager,
                                            InstanceManager& instanceManager,
                                            OpacityMicromapManager* opacityMicromapManager) {
    ScopedGpuProfileZone(ctx, "buildBLAS");

    auto& instances = instanceManager.getInstanceTable();
    const uint32_t currentFrame = m_device->getCurrentFrameId();

    // --- Full-skip fast path ---
    // If no scene changes occurred since the last build, we can reuse all cached
    // BLAS/TLAS data and skip the expensive per-instance iteration, bucket merging,
    // and GPU BLAS builds.  Per-surface GPU data (transforms, previous-frame buffer
    // indices, surface mapping) still needs uploading because fields like
    // previousPositionBufferIndex and prevObjectToWorld are updated by draw-call
    // processing every frame without bumping m_sceneGeneration.
    {
      // A static BLAS decision can change without a scene change, when a geometry has gone unchanged long enough or an option changed.
      // The merging options count too, since only a mesh that gets a BLAS of its own can get a static one.
      const std::tuple<bool, uint32_t, uint32_t, bool, uint32_t> staticBlasSettings {
        isStaticBlasEnabled(), RtxOptions::minPrimsInDynamicBLAS(), RtxOptions::maxPrimsInMergedBLAS(), RtxOptions::minimizeBlasMerging(),
        StaticBlasOptions::minStaticFrames() };
      if (currentFrame >= m_nextStaticBlasFrame || staticBlasSettings != m_staticBlasSettings) {
        m_staticBlasSettings = staticBlasSettings;
        m_lastProcessedGeneration = UINT64_MAX;
      }

      const uint64_t currentGeneration = instanceManager.getSceneGeneration();
      const bool sceneUnchanged = (currentGeneration == m_lastProcessedGeneration);

      if (sceneUnchanged && !m_ommBindPending && !m_reorderedSurfaces.empty()) {
        m_sceneUnchangedThisFrame = true;
        // Touch only the merged BLASes the cached scene uses.
        // Replaced BLASes then age out of the pool, and release the micromaps they hold.
        for (CachedBucketState& cachedBucket : m_cachedBuckets) {
          if (cachedBucket.assignedBlas.ptr()) {
            cachedBucket.assignedBlas->frameLastTouched = currentFrame;
            if (opacityMicromapManager) {
              opacityMicromapManager->markUsed(cachedBucket.assignedBlas->getBoundOmms());
            }
          }
        }
        // Touch dynamic BLAS, and track them because this path skips the dynamic BLAS loop that tracks them.
        for (auto& dynBlas : m_activeDynamicBlases) {
          dynBlas->frameLastTouched = currentFrame;
          ctx->getCommandList()->trackResource<DxvkAccess::Read>(dynBlas->accelStructure);
          trackBoundOmms(ctx, *dynBlas);
          if (opacityMicromapManager) {
            opacityMicromapManager->markUsed(dynBlas->getBoundOmms());
          }
        }
        // Reassign surface indices (cleared by InstanceManager::resetSurfaceIndices at frame end)
        for (uint32_t i = 0; i < m_reorderedSurfaces.size(); ++i) {
          m_reorderedSurfaces[i]->setSurfaceIndex(i);
        }
        // uploadSurfaceData assigns a point instancer its first slot and maps its previous surface index, as on a full pass.
        for (const PointInstancerBatch& batch : m_pointInstancerBatches) {
          m_reorderedSurfaces[batch.baseSurfaceIndex]->setSurfaceIndex(SURFACE_INDEX_INVALID);
        }
        // OMM still needs per-frame management
        if (opacityMicromapManager) {
          opacityMicromapManager->onFrameStart(ctx);
          // If OMM options changed, force a full BLAS rebuild
          if (opacityMicromapManager->consumeNeedsBlasRebuild()) {
            m_ommBindPending = true;
            instanceManager.notifySceneChanged();
          }
          // Process deferred OMM candidates even when the scene is static
          opacityMicromapManager->processOmmCandidates(instanceManager, textures);
        }
        // Advance the prefix-sum last-frame snapshot so temporal lookups stay current
        m_reorderedSurfacesPrimitiveIDPrefixSumLastFrame = m_reorderedSurfacesPrimitiveIDPrefixSum;
        // Upload per-surface GPU data (surface buffer, mapping buffer, prefix sums)
        uploadSurfaceData(ctx);
        // Continue building OMMs even when the scene is static — surface data must be
        // uploaded first since the GPU baking pass reads it.
        if (opacityMicromapManager && opacityMicromapManager->isActive()) {
          opacityMicromapManager->buildOpacityMicromaps(ctx, textures, cameraManager.getLastCameraCutFrameId());
          opacityMicromapManager->onBlasBuild(ctx);
          opacityMicromapManager->onFinishedBuilding();
        }
        // If new OMMs were built this frame, force a full scene rebuild next frame
        // so tryBindOpacityMicromap runs on all instances and the BLASes pick up the new OMMs.
        if (opacityMicromapManager && opacityMicromapManager->hasNewlyBuiltOmms()) {
          m_ommBindPending = true;
          instanceManager.notifySceneChanged();
        }
        return;
      }

      // Scene has changed — record state and proceed to incremental rebuild
      m_lastProcessedGeneration = currentGeneration;
      m_sceneUnchangedThisFrame = false;
    }

    // --- Per-bucket dirty detection ---
    // Build a validity set of current instances for removal detection, then scan
    // each cached bucket.  A bucket is dirty if any of its instances was removed,
    // had a transform / material / geometry change, or if the BlasEntry was updated
    // this frame.  Otherwise the bucket is clean and can be fully restored from cache.
    const bool hasValidBucketCache = !m_cachedBuckets.empty();
    std::vector<bool> bucketDirty;
    bool anyBucketDirty = false;

    if (hasValidBucketCache) {
      // When newly built OMMs need binding, force all buckets dirty so that
      // tryBindOpacityMicromap runs on every instance's BLAS rebuild.
      if (m_ommBindPending) {
        bucketDirty.resize(m_cachedBuckets.size(), true);
        anyBucketDirty = true;
        m_ommBindPending = false;
      } else {
        std::unordered_set<RtInstance*> currentInstanceSet(instances.begin(), instances.end());
        bucketDirty.resize(m_cachedBuckets.size(), false);

        for (uint32_t bi = 0; bi < m_cachedBuckets.size(); ++bi) {
          const auto& cachedBucket = m_cachedBuckets[bi];

          if (cachedBucket.instances.size() != cachedBucket.instanceCacheIdentities.size()) {
            bucketDirty[bi] = true;
            anyBucketDirty = true;
            continue;
          }

          for (size_t ii = 0; ii < cachedBucket.instances.size(); ++ii) {
            RtInstance* inst = cachedBucket.instances[ii];

            // Validity check MUST come first: if the cached instance is no longer
            // in the live set (per-instance GC, or any path that bypasses the
            // bucket-vector cleanup), the pointer is dangling and must not be
            // dereferenced. Mark the bucket dirty so it gets rebuilt without
            // touching the stale entry.
            if (currentInstanceSet.find(inst) == currentInstanceSet.end()) {
              bucketDirty[bi] = true;
              anyBucketDirty = true;
              break;
            }

            if (inst->getCacheIdentity() != cachedBucket.instanceCacheIdentities[ii] || inst->isHidden() || inst->isMarkedForGC()) {
              bucketDirty[bi] = true;
              anyBucketDirty = true;
              break;
            }

            const uint32_t customIndexFlags = inst->getVkInstance().instanceCustomIndex & ~uint32_t(CUSTOM_INDEX_SURFACE_MASK);
            const bool bucketKeyChanged =
              inst->getVkInstance().mask != cachedBucket.tlasInstance.mask ||
              inst->getVkInstance().instanceShaderBindingTableRecordOffset != cachedBucket.tlasInstance.instanceShaderBindingTableRecordOffset ||
              inst->getVkInstance().flags != cachedBucket.tlasInstance.flags ||
              customIndexFlags != cachedBucket.tlasInstance.instanceCustomIndex ||
              inst->usesUnorderedApproximations() != cachedBucket.isUnordered ||
              inst->isSubsurface() != cachedBucket.hasSssInstances;

            if (inst->isBlasDirty() ||
                inst->getBlas()->frameLastUpdated == currentFrame ||
                bucketKeyChanged) {
              bucketDirty[bi] = true;
              anyBucketDirty = true;
              break;
            }
          }
        }
      }
    } else {
      // With no cached buckets, every bucket is built from scratch below, so
      // pending OMM binding invalidation is naturally consumed by the full pass.
      m_ommBindPending = false;
    }

    // Instances of one geometry must take the same route, so a changed decision also re-routes those in clean cached buckets.
    const bool staticBlasRoutingChanged = decideStaticBlasRouting(instances, currentFrame);
    if (staticBlasRoutingChanged && hasValidBucketCache) {
      for (uint32_t bi = 0; bi < m_cachedBuckets.size(); ++bi) {
        if (bucketDirty[bi]) {
          continue;
        }
        for (RtInstance* inst : m_cachedBuckets[bi].instances) {
          const BlasEntry* blasEntry = inst->getBlas();
          if (blasEntry->staticBlasPass == m_scenePass && blasEntry->staticBlasChanged) {
            bucketDirty[bi] = true;
            anyBucketDirty = true;
            break;
          }
        }
      }
    }

    // Allocate the transform buffer
    DxvkBufferCreateInfo info;
    info.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
    info.access = VK_ACCESS_TRANSFER_WRITE_BIT;

    info.size = align(instances.size() * sizeof(VkTransformMatrixKHR), kBufferAlignment);

    if (m_transformBuffer == nullptr || info.size > m_transformBuffer->info().size) {
      // TODO: allocate with some spare space to make reallocations less frequent
      m_transformBuffer = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXAccelerationStructure, "Transform Buffer");
      Logger::debug("DxvkRaytrace: Vulkan Transform Buffer Realloc");
    }

    std::vector<VkTransformMatrixKHR> instanceTransforms;
    instanceTransforms.reserve(instances.size());

    std::vector<VkAccelerationStructureBuildGeometryInfoKHR> blasToBuild;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR*> blasRangesToBuild;

    blasToBuild.reserve(instances.size());
    blasRangesToBuild.reserve(instances.size());

    m_reorderedSurfaces.clear();
    m_reorderedSurfacesFirstIndexOffset.clear();
    m_pointInstancerBatches.clear();
    m_activeDynamicBlases.clear();
    memset(m_pointInstancerSlotsPerType, 0, sizeof(m_pointInstancerSlotsPerType));
    for (auto& mergedInst : m_mergedInstances) {
      mergedInst.clear();
    }

    if (instances.size() > CUSTOM_INDEX_SURFACE_MASK) {
      ONCE(Logger::err(str::format("DxvkRaytrace: instance count (", instances.size(),
        ") exceeds the maximum surface index (", CUSTOM_INDEX_SURFACE_MASK,
        ") representable in ", SURFACE_INDEX_BIT_COUNT, "-bit instanceCustomIndex field. "
        "Surfaces beyond the limit will alias index 0.")));
    }

    if (opacityMicromapManager) {
      opacityMicromapManager->onFrameStart(ctx);
      // If OMM options changed in a way that requires BLAS rebuilds (e.g. binding
      // toggled off/on), force all buckets dirty next iteration.
      if (opacityMicromapManager->consumeNeedsBlasRebuild()) {
        m_ommBindPending = true;
      }

      // usesOpacityMicromap() depends on candidate processing for the current
      // OMM generation. Run it before BLAS routing so OMM binding decisions are
      // made with current-frame eligibility.
      if (opacityMicromapManager->isActive()) {
        opacityMicromapManager->processOmmCandidates(instanceManager, textures);
      }
    }

    // A BLAS of its own holds one build geometry, but an instance that binds opacity micromaps per billboard splits its geometry into one per billboard.
    // The instances share the build geometries of their BlasEntry, so all instances of such a geometry are merged, whatever their geometry flags.
    // This is decided before routing, so that the order of the instances does not matter.
    // Instances in clean cached buckets count too, since they must take the same route as the rest of their geometry.
    for (RtInstance* instance : instances) {
      if (instance->isHidden() || instance->isMarkedForGC() || instance->getVkInstance().mask == 0 || instance->getBillboardCount() == 0) {
        continue;
      }
      BlasEntry* blasEntry = instance->getBlas();
      if (usesSplitBillboardGeometry(*blasEntry, *instance, opacityMicromapManager)) {
        blasEntry->splitLayoutPass = m_scenePass;
      }
    }

    std::vector<std::unique_ptr<BlasBucket>> blasBuckets;
    blasBuckets.reserve(instances.size());

    size_t totalScratchMemory = 0;

    // NOTE: Would like to use the BLAS Linked instances here, but that misses viewmodel and virtual instances.
    // Keep emission order deterministic by storing dynamic BLAS groups in first-seen instance order.
    resetUniqueDynamicBlasGroups();
    if (m_uniqueDynamicBlas.capacity() < instances.size()) {
      m_uniqueDynamicBlas.reserve(instances.size());
    }
    if (m_uniqueDynamicBlasIndex.bucket_count() < instances.size()) {
      m_uniqueDynamicBlasIndex.reserve(instances.size());
    }

    // Hash map for O(1) bucket lookup instead of O(buckets) linear search per instance
    std::unordered_map<BlasBucketKey, BlasBucket*, BlasBucketKeyHash> bucketMap;

    for (RtInstance* instance : instances) {
      if (instance->isHidden()) {
        continue;
      }

      // Skip instances that are pending GC — their m_linkedBlas may be dangling
      // (e.g. persistent renderer-created clones whose source BLAS was freed).
      if (instance->isMarkedForGC()) {
        continue;
      }

      // If the instance has zero mask, do not build BLAS for it: no ray can intersect this instance.
      if (instance->getVkInstance().mask == 0) {
        
        bool needsOpacityMicromap = instance->isViewModelReference() && opacityMicromapManager;
        bool hasBillboards = instance->getBillboardCount() > 0;

        // OMM requests and billboards need a valid surface.
        // Particles on the player model generate valid billboards but their geometric instance mask is set to 0.
        if (needsOpacityMicromap || hasBillboards) {
          instance->setSurfaceIndex(m_reorderedSurfaces.size());

          m_reorderedSurfaces.push_back(instance);
          m_reorderedSurfacesFirstIndexOffset.push_back(0);
        }

        continue;
      }

      // Find the blas entry for this instance early so we can check the dynamic/merged cache.
      BlasEntry* blasEntry = instance->getBlas();
      assert(blasEntry);

      // On the incremental path, skip instances that belong to a clean cached bucket.
      // Their surfaces and TLAS instances will be restored from cache after the loop.
      if (hasValidBucketCache) {
        auto bucketIdxIt = m_instanceBucketIndex.find(instance);
        if (bucketIdxIt != m_instanceBucketIndex.end() &&
            bucketIdxIt->second < bucketDirty.size() &&
            !bucketDirty[bucketIdxIt->second]) {
          // This instance is in a clean cached bucket — skip all per-instance work
          instance->clearBlasDirty();
          continue;
        }
      }

      // Optimization: skip fillGeometryInfoFromBlasEntry when the BlasEntry geometry
      // has not changed since the last build.  The cached buildGeometries/buildRanges
      // on the BlasEntry and the cached billboardIndices/indexOffsets on the instance
      // are still valid from the previous frame.
      // A geometry can change while all its instances are hidden, so the cached info is also refilled when it predates the last change.
      const bool blasGeometryChanged = blasEntry->frameLastUpdated == currentFrame || blasEntry->buildGeometriesFrame != blasEntry->frameLastUpdated;
      const bool billboardGeometryChanged = instance->isBillboardGeometryDirty();
      const bool usesSplitBillboardOmmGeometry = usesSplitBillboardGeometry(*blasEntry, *instance, opacityMicromapManager);
      const uint32_t expectedGeometryCount = usesSplitBillboardOmmGeometry ? instance->getBillboardCount() : 1u;
      const bool hasCachedGeometryInfo =
        blasEntry->buildGeometries.size() == expectedGeometryCount &&
        blasEntry->buildRanges.size() == expectedGeometryCount &&
        instance->billboardIndices.size() == expectedGeometryCount &&
        instance->indexOffsets.size() == expectedGeometryCount;
      // The cached geometry info holds the flags of the instance that filled it, so an instance with other flags refills it.
      // Merged buckets copy it for each instance, and a BLAS of its own bakes it in.
      const bool geometryFlagsDiffer = !blasEntry->buildGeometries.empty() && blasEntry->buildGeometries[0].flags != instance->getGeometryFlags();
      if (blasGeometryChanged || billboardGeometryChanged || !hasCachedGeometryInfo || geometryFlagsDiffer) {
        fillGeometryInfoFromBlasEntry(*blasEntry, *instance, opacityMicromapManager);
      }

      // A mesh that does not change gets a static BLAS, a single-geometry BLAS of its own.
      // decideStaticBlasRouting decides this per geometry, so that all its instances take the same route.
      if (requestsOwnBlas(*instance, *blasEntry) || isStaticBlas(*blasEntry)) {
        // Since this loop is iterating over instances, and instances can share BLAS, we will build these later after identifying unique ones.
        const UniqueBlasKey uniqueBlasKey = { blasEntry, instance->getGeometryFlags() };
        auto uniqueBlasIter = m_uniqueDynamicBlasIndex.find(uniqueBlasKey);
        if (uniqueBlasIter == m_uniqueDynamicBlasIndex.end()) {
          const uint32_t uniqueBlasIdx = m_uniqueDynamicBlasCount++;
          uniqueBlasIter = m_uniqueDynamicBlasIndex.emplace(uniqueBlasKey, uniqueBlasIdx).first;

          if (uniqueBlasIdx == m_uniqueDynamicBlas.size()) {
            m_uniqueDynamicBlas.push_back({});
          }

          m_uniqueDynamicBlas[uniqueBlasIdx].blasEntry = blasEntry;
          m_uniqueDynamicBlas[uniqueBlasIdx].geometryFlags = uniqueBlasKey.geometryFlags;
        }

        m_uniqueDynamicBlas[uniqueBlasIter->second].instances.push_back(instance);
      } else {
        // Make sure we don't double up on blas entries, this should only happen if theres a bug
        // TODO (REMIX-3996) will break the assumptions we make here about all instances in a BlasEntry having the same instancesToObject array
        assert(m_uniqueDynamicBlasIndex.find({ blasEntry, instance->getGeometryFlags() }) == m_uniqueDynamicBlasIndex.end());

        // Move the BLASes used by this geometry to the common pool.
        // This also ensures the dynamic blas resource that's still being used by previous TLAS is properly tracked for the next frame
        retireDynamicBlas(ctx, *blasEntry);

        // Calculate the device address for the current instance's transform and write the transform data
        // TODO: only do this for non-identity transforms
        VkDeviceAddress transformDeviceAddress = m_transformBuffer->getDeviceAddress() + instanceTransforms.size() * sizeof(VkTransformMatrixKHR);
        instanceTransforms.push_back(instance->getVkInstance().transform);

        // Try to merge the instance into a compatible bucket using O(1) hash lookup
        BlasBucketKey bucketKey = {};
        bucketKey.instanceMask = instance->getVkInstance().mask;
        bucketKey.instanceShaderBindingTableRecordOffset = instance->getVkInstance().instanceShaderBindingTableRecordOffset;
        bucketKey.customIndexFlags = instance->getVkInstance().instanceCustomIndex & ~uint32_t(CUSTOM_INDEX_SURFACE_MASK);
        bucketKey.instanceFlags = instance->getVkInstance().flags;
        bucketKey.usesUnorderedApproximations = instance->usesUnorderedApproximations();
        bucketKey.isSubsurface = instance->isSubsurface();

        // Geometry that changed recently, or that moves this frame, gets merged BLASes of its own, so that its changes do not rebuild those of static geometry.
        // Geometry not updated since it was created leaves them sooner, so that the view after a camera cut does not stay in them.
        const bool neverUpdated = blasEntry->frameLastUpdated == blasEntry->frameCreated;
        const uint32_t changingFrames = neverUpdated && MergedBlasOptions::newGeometryChangingFrames() > 0
          ? MergedBlasOptions::newGeometryChangingFrames()
          : MergedBlasOptions::separateChangingFrames();
        // rtx.forceMergeAllMeshes asks for as few BLASes as possible, so it does not separate them.
        bucketKey.isChanging = !RtxOptions::forceMergeAllMeshes() && MergedBlasOptions::separateChangingFrames() > 0 &&
                               (instance->isBlasDirty() || currentFrame - blasEntry->frameLastUpdated < changingFrames);

        bool merged = false;
        auto bucketIt = bucketMap.find(bucketKey);
        if (bucketIt != bucketMap.end()) {
          merged = bucketIt->second->tryAddInstance(instance, transformDeviceAddress);
        }

        // The instance couldn't be merged into any bucket - make a new one
        if (!merged) {
          auto newBucket = std::make_unique<BlasBucket>();
          merged = newBucket->tryAddInstance(instance, transformDeviceAddress);
          assert(merged);

          bucketMap[bucketKey] = newBucket.get();
          blasBuckets.push_back(std::move(newBucket));
        }

        // Track the lifetime and states of the source geometry buffers
        trackBlasBuildResources(ctx, execBarriers, blasEntry);
      }
    }

    // The total size of the BLASes this frame compacted, checked against rtx.staticBlas.compactionBudgetMB.
    size_t compactedBytes = 0;
    // The size of the BLASes of this scene that wait for compaction, which the BLAS build budget limits.
    size_t uncompactedBytes = 0;

    // Build/Update the dynamic BLAS
    for (uint32_t uniqueBlasIdx = 0; uniqueBlasIdx < m_uniqueDynamicBlasCount; ++uniqueBlasIdx) {
      const UniqueBlasInstances& uniqueBlasEntry = m_uniqueDynamicBlas[uniqueBlasIdx];
      BlasEntry* blasEntry = uniqueBlasEntry.blasEntry;
      if (uniqueBlasEntry.instances.size() == 0) {
        continue;
      }
      assert(blasEntry->buildGeometries.size() == 1); // dynamic BLAS should always have this
      assert(blasEntry->buildRanges.size() == 1); // dynamic BLAS should always have this

      // The cached geometry info holds the flags of the instance that filled it last.
      // These instances share the BLAS of their geometry flags.
      blasEntry->buildGeometries[0].flags = uniqueBlasEntry.geometryFlags;
      BlasEntry::DynamicBlas& dynamicBlas = blasEntry->getDynamicBlas(uniqueBlasEntry.geometryFlags);

      bool forceRebuild = false;
      XXH64_hash_t boundOpacityMicromapHash = kEmptyHash;
      Rc<DxvkOpacityMicromap> boundOmmBuffer;
      if (opacityMicromapManager) {
        // A BLAS bakes in one opacity micromap, so all instances that share the BLAS must bind the same one.
        // Binding checks each instance's eligibility, so instances with the same micromap hash can still differ.
        // Note: since opacity micromaps for this frame are scheduled later
        //       this will only pickup Opacity Micromaps built in previous frames
        boundOpacityMicromapHash = opacityMicromapManager->tryBindOpacityMicromap(ctx, *uniqueBlasEntry.instances[0], 0, blasEntry->buildGeometries[0], instanceManager, &boundOmmBuffer);
        for (uint32_t i = 1; i < uniqueBlasEntry.instances.size() && boundOmmBuffer.ptr(); i++) {
          VkAccelerationStructureGeometryKHR instanceGeometry = blasEntry->buildGeometries[0];
          Rc<DxvkOpacityMicromap> instanceOmmBuffer;
          opacityMicromapManager->tryBindOpacityMicromap(ctx, *uniqueBlasEntry.instances[i], 0, instanceGeometry, instanceManager, &instanceOmmBuffer);
          if (instanceOmmBuffer.ptr() != boundOmmBuffer.ptr()) {
            boundOpacityMicromapHash = kEmptyHash;
            boundOmmBuffer = nullptr;
            blasEntry->buildGeometries[0].geometry.triangles.pNext = nullptr;
          }
        }

        if (dynamicBlas.blas.ptr()) {
          // A previously built BLAS needs to be rebuild if a corresponding Opacity Micromap availability has changed
          forceRebuild = boundOpacityMicromapHash != dynamicBlas.blas->opacityMicromapSourceHash;
        }
      } else {
        // No OMM manager — clear any stale OMM binding from cached geometry data
        blasEntry->buildGeometries[0].geometry.triangles.pNext = nullptr;
      }

      // Rebuild when the bound micromap object is not the one pinned on the BLAS.
      // A cache item can be recreated with the same source hash.
      if (dynamicBlas.blas.ptr()) {
        const std::vector<Rc<DxvkOpacityMicromap>>& pinnedOmms = dynamicBlas.blas->getBoundOmms();
        const DxvkOpacityMicromap* pPinnedOmm = pinnedOmms.empty() ? nullptr : pinnedOmms.front().ptr();
        if (boundOmmBuffer.ptr() != pPinnedOmm) {
          forceRebuild = true;
        }
      }

      VkAccelerationStructureBuildGeometryInfoKHR buildInfo {};
      buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
      buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
      // A static BLAS is built for trace speed and compaction, instead of fast builds and refits.
      const bool compact = isStaticBlas(*blasEntry) && blasEntry->input.getSkinningState().numBones == 0;
      buildInfo.flags = (compact ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR
                                 : VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR) |
                        additionalAccelerationStructureFlags();
      buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
      buildInfo.geometryCount = 1;
      buildInfo.pGeometries = blasEntry->buildGeometries.data();

      // Calculate the build sizes for this bucket
      VkAccelerationStructureBuildSizesInfoKHR sizeInfo {};
      sizeInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
      m_device->vkd()->vkGetAccelerationStructureBuildSizesKHR(m_device->handle(), VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                                               &buildInfo, &blasEntry->buildRanges[0].primitiveCount, &sizeInfo);

      // Try to reuse our dynamic BLAS if it exists
      Rc<PooledBlas>& selectedBlas = dynamicBlas.blas;

      // Rebuild a BLAS whose flags changed, or whose size matches neither a fresh build nor its compacted copy.
      bool build = forceRebuild || !selectedBlas.ptr() || selectedBlas->buildInfo.flags != buildInfo.flags ||
                   (selectedBlas->accelStructure->info().size != sizeInfo.accelerationStructureSize &&
                    selectedBlas->accelStructure->info().size != selectedBlas->compactedSize);

      // Validate that the selected blas is compatible with the current build info for update purposes
      bool update = blasEntry->frameLastUpdated == currentFrame;
      if (update && !build && !validateUpdateMode(selectedBlas->buildInfo, buildInfo)) {
        // If an update is requested but the BLAS is not compatible with the current build info then force a rebuild
        update = false;
        build = true;
      }

      // A geometry can change while all its instances are hidden, which leaves its BLAS without that change.
      if (!update && selectedBlas.ptr() && dynamicBlas.geometryFrame != blasEntry->frameLastUpdated) {
        build = true;
      }

      // There is no such BLAS - create one
      if (build) {
        if (selectedBlas.ptr()) {
          // Move the BLAS used by this geometry to the common pool.
          // This also ensures the dynamic blas resource that's still being used by previous TLAS is properly tracked for the next frame
          m_blasPool.push_back(std::move(selectedBlas));
        }
        selectedBlas = createPooledBlas(sizeInfo.accelerationStructureSize, "BLAS Dynamic");

        // Pin the bound micromap for as long as this BLAS is alive.
        // Pins change only on a new BLAS, because a changed binding forces a rebuild and UPDATE keeps only an identical binding.
        selectedBlas->opacityMicromapSourceHash = boundOpacityMicromapHash;
        if (boundOmmBuffer.ptr()) {
          selectedBlas->setBoundOmms({ std::move(boundOmmBuffer) });
        }
      }

      assert(selectedBlas.ptr());
      selectedBlas->frameLastTouched = currentFrame;

      if (update || build) {
        if (update && !build) {
          buildInfo.srcAccelerationStructure = selectedBlas->accelStructure->getAccelStructure();
          buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
        }
        // Use the selected BLAS for the build
        buildInfo.dstAccelerationStructure = selectedBlas->accelStructure->getAccelStructure();
        dynamicBlas.geometryFrame = blasEntry->frameLastUpdated;

        // Allocate a scratch buffer slice, sized for the mode of this build
        const VkDeviceSize scratchSize = buildInfo.mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR ? sizeInfo.updateScratchSize : sizeInfo.buildScratchSize;
        const size_t requiredScratchAllocSize = align(scratchSize + m_scratchAlignment, m_scratchAlignment);
        buildInfo.scratchData.deviceAddress = totalScratchMemory;
        totalScratchMemory += requiredScratchAllocSize;

        assert(buildInfo.scratchData.deviceAddress % m_scratchAlignment == 0); // Note: Required by the Vulkan specification.

        // Track the lifetime of the BLAS buffers
        ctx->getCommandList()->trackResource<DxvkAccess::Write>(selectedBlas->accelStructure);
        trackBoundOmms(ctx, *selectedBlas);

        // Put the BLAS into the build queue.
        // The build reads the BLAS's copy of the geometry, since a BLAS of other geometry flags changes the cached one before the builds run.
        copyAccelerationStructureBuildGeometryInfo(buildInfo, selectedBlas->buildInfo);
        blasToBuild.push_back(selectedBlas->buildInfo);
        blasRangesToBuild.push_back(&blasEntry->buildRanges[0]);

        selectedBlas->hasOmmAttachments = boundOpacityMicromapHash != kEmptyHash;
        onBlasBuild(*selectedBlas, buildInfo.flags);
      }

      // Compacts before adding the instances, so that they reference the compacted copy.
      compactBlas(ctx, *selectedBlas, compactedBytes);
      if (selectedBlas->awaitingCompaction) {
        uncompactedBytes += selectedBlas->accelStructure->info().size;
      }

      for (RtInstance* rtInstance : uniqueBlasEntry.instances) {
        // Append an instance of this merged BLAS to the merged instance list
        if (rtInstance->surface.instancesToObject == nullptr) {
          addBlas(rtInstance, *selectedBlas, nullptr);
        } else {
          addPointInstancerBlas(rtInstance, *selectedBlas);
        }
      }

      ctx->getCommandList()->trackResource<DxvkAccess::Read>(selectedBlas->accelStructure);
      trackBoundOmms(ctx, *selectedBlas);

      // Record this dynamic BLAS so the full-skip cache path can touch it to prevent GC
      m_activeDynamicBlases.push_back(selectedBlas);

      // Track the lifetime and states of the source geometry buffers
      trackBlasBuildResources(ctx, execBarriers, blasEntry);
    }
    m_uncompactedBlasBytes = uncompactedBytes;

    // A geometry keeps a BLAS for each set of geometry flags of its instances, so one whose instances stopped using some flags
    // would keep that BLAS, and the micromaps it pins, for as long as the geometry lives. Those go to the pool.
    for (uint32_t uniqueBlasIdx = 0; uniqueBlasIdx < m_uniqueDynamicBlasCount; ++uniqueBlasIdx) {
      const UniqueBlasInstances& uniqueBlasEntry = m_uniqueDynamicBlas[uniqueBlasIdx];
      if (uniqueBlasEntry.instances.size() != 0 && uniqueBlasEntry.blasEntry->dynamicBlases.size() > 1) {
        retireUnusedDynamicBlases(ctx, *uniqueBlasEntry.blasEntry, currentFrame);
      }
    }

    // Copy the instance transform data to the device (only needed on full rebuild path;
    // dynamics-only path doesn't populate instanceTransforms for merged instances)
    if (instanceTransforms.size() > 0) {
      ctx->writeToBuffer(m_transformBuffer, 0, instanceTransforms.size() * sizeof(VkTransformMatrixKHR), instanceTransforms.data());

      ctx->getCommandList()->trackResource<DxvkAccess::Write>(m_transformBuffer);
      ctx->getCommandList()->trackResource<DxvkAccess::Read>(m_transformBuffer);

      // Place a barrier on the transform buffer
      DxvkBufferSliceHandle transformBufferSlice;
      transformBufferSlice.handle = m_transformBuffer->getBufferRaw();
      execBarriers.accessBuffer(
        transformBufferSlice,
        m_transformBuffer->info().stages,
        m_transformBuffer->info().access,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
        VK_ACCESS_SHADER_READ_BIT);
    }

    // --- Restore clean cached buckets and collect surfaces ---
    // Clean cached buckets: restore surfaces + TLAS instances directly, touch BLAS.
    // Dirty/new buckets: their surfaces were already added by the main loop via
    // the bucket pipeline; their TLAS instances will be emitted by createBlasBuffersAndInstances.
    if (hasValidBucketCache) {
      for (uint32_t bi = 0; bi < m_cachedBuckets.size(); ++bi) {
        if (bucketDirty[bi]) {
          continue; // Dirty bucket — its instances went through the normal pipeline above
        }
        auto& cached = m_cachedBuckets[bi];

        // Restore surfaces from this clean bucket
        const uint32_t surfaceOffset = static_cast<uint32_t>(m_reorderedSurfaces.size());
        m_reorderedSurfaces.insert(m_reorderedSurfaces.end(),
                                   cached.surfaces.begin(), cached.surfaces.end());
        m_reorderedSurfacesFirstIndexOffset.insert(m_reorderedSurfacesFirstIndexOffset.end(),
                                                   cached.indexOffsets.begin(), cached.indexOffsets.end());

        // Touch the BLAS so GC doesn't collect it, and mark its micromaps used, since this path does not rebind them
        cached.assignedBlas->frameLastTouched = currentFrame;
        if (opacityMicromapManager) {
          opacityMicromapManager->markUsed(cached.assignedBlas->getBoundOmms());
        }

        // Emit TLAS instance with updated surface offset
        auto tlasInst = cached.tlasInstance;
        tlasInst.instanceCustomIndex =
          (tlasInst.instanceCustomIndex & ~uint32_t(CUSTOM_INDEX_SURFACE_MASK)) |
          (surfaceOffset & uint32_t(CUSTOM_INDEX_SURFACE_MASK));

        if (cached.isUnordered && RtxOptions::enableSeparateUnorderedApproximations()) {
          m_mergedInstances[Tlas::Unordered].push_back(tlasInst);
        } else {
          m_mergedInstances[Tlas::Opaque].push_back(tlasInst);
          if (cached.hasSssInstances) {
            m_mergedInstances[Tlas::SSS].push_back(tlasInst);
          }
        }
      }
    }

    // Collect surfaces from newly-built (dirty) buckets
    for (const auto& blasBucket : blasBuckets) {
      blasBucket->reorderedSurfacesOffset = static_cast<uint32_t>(m_reorderedSurfaces.size());
      m_reorderedSurfaces.insert(m_reorderedSurfaces.end(), blasBucket->originalInstances.begin(), blasBucket->originalInstances.end());
      m_reorderedSurfacesFirstIndexOffset.insert(m_reorderedSurfacesFirstIndexOffset.end(), blasBucket->indexOffsets.begin(), blasBucket->indexOffsets.end());
    }

    // Build prefix sum array
    // Collect primitive count for each surface object
    // Because we use exclusive prefix sum here, we add one more element to record the scene's total primitive count
    m_reorderedSurfacesPrimitiveIDPrefixSumLastFrame = m_reorderedSurfacesPrimitiveIDPrefixSum;
    m_reorderedSurfacesPrimitiveIDPrefixSum.resize(m_reorderedSurfaces.size() + 1);
    m_reorderedSurfacesPrimitiveIDPrefixSum[0] = 0;
    for (uint32_t i = 0; i < m_reorderedSurfaces.size(); i++) {
      auto surface = m_reorderedSurfaces[i];
      int primitiveCount = 0;
      for (const auto& buildRange: surface->getBlas()->buildRanges) {
        primitiveCount += buildRange.primitiveCount;
      }
      m_reorderedSurfacesPrimitiveIDPrefixSum[i + 1] = primitiveCount;
    }

    // Calculate exclusive prefix sum
    uint totalPrimitiveIDOffset = 0;
    for (uint32_t i = 0; i < m_reorderedSurfacesPrimitiveIDPrefixSum.size(); i++) {
      uint primitiveCount = m_reorderedSurfacesPrimitiveIDPrefixSum[i];
      m_reorderedSurfacesPrimitiveIDPrefixSum[i] += totalPrimitiveIDOffset;
      totalPrimitiveIDOffset += primitiveCount;
    }

    // Validate total primitive count against the engine-wide PRIMITIVE_INDEX_BIT_COUNT limit.
    if (totalPrimitiveIDOffset > PRIMITIVE_INDEX_MAX_VALUE) {
      ONCE(Logger::err(str::format("DxvkRaytrace: total primitive count (", totalPrimitiveIDOffset,
        ") exceeds the maximum primitive index (", PRIMITIVE_INDEX_MAX_VALUE,
        ") representable in ", PRIMITIVE_INDEX_BIT_COUNT, " bits. "
        "Downstream systems (NEE cache, prefix-sum lookups) may produce incorrect results.")));
    }

    buildBlases(ctx, execBarriers, cameraManager, opacityMicromapManager, instanceManager, 
                textures, instances, blasBuckets, blasToBuild, blasRangesToBuild,
                instanceTransforms, totalScratchMemory);

    // If new OMMs were built this frame, force a full scene rebuild next frame
    // so tryBindOpacityMicromap runs on all instances and the BLASes pick up the new OMMs.
    if (opacityMicromapManager && opacityMicromapManager->hasNewlyBuiltOmms()) {
      m_ommBindPending = true;
      instanceManager.notifySceneChanged();
    }

    // Save baseline counts (before billboards are appended in prepareSceneData).
    // The full-skip cache path and prepareSceneData both use these to avoid
    // duplicate billboard entries across frames.
    for (int t = 0; t < Tlas::Count; ++t) {
      m_mergedInstancesBaselineCount[t] = m_mergedInstances[t].size();
    }

    // --- Cache per-bucket state for future incremental rebuilds ---
    // Rebuild the cached bucket list: keep clean buckets as-is, replace dirty
    // buckets with fresh data from this frame's blasBuckets.
    {
      // Start with clean buckets from the previous cache
      std::vector<CachedBucketState> newCachedBuckets;
      m_instanceBucketIndex.clear();

      if (hasValidBucketCache) {
        for (uint32_t bi = 0; bi < m_cachedBuckets.size(); ++bi) {
          if (!bucketDirty[bi]) {
            const uint32_t newIdx = static_cast<uint32_t>(newCachedBuckets.size());
            // Map instances to the new bucket index
            for (RtInstance* inst : m_cachedBuckets[bi].instances) {
              m_instanceBucketIndex[inst] = newIdx;
            }
            newCachedBuckets.push_back(std::move(m_cachedBuckets[bi]));
          }
        }
      }

      // Add newly-built dirty buckets from this frame.  The PooledBlas was
      // recorded on each bucket by createBlasBuffersAndInstances.
      for (const auto& bucket : blasBuckets) {
        CachedBucketState cached;

        // Deduplicate instances list (billboard instances may repeat per build-geometry)
        for (RtInstance* inst : bucket->originalInstances) {
          if (cached.instances.empty() || cached.instances.back() != inst) {
            cached.instances.push_back(inst);
            cached.instanceCacheIdentities.push_back(inst->getCacheIdentity());
          }
        }
        cached.surfaces = bucket->originalInstances;
        cached.indexOffsets = bucket->indexOffsets;
        cached.isUnordered = bucket->usesUnorderedApproximations;
        cached.hasSssInstances = bucket->hasSssInstances;

        // Capture the assigned BLAS (stored on bucket by createBlasBuffersAndInstances)
        if (bucket->assignedBlas) {
          for (auto& pooledBlas : m_blasPool) {
            if (pooledBlas.ptr() == bucket->assignedBlas) {
              cached.assignedBlas = pooledBlas;
              break;
            }
          }
        }

        // Build TLAS instance template (surface offset will be adjusted when restored)
        cached.tlasInstance = {};
        if (cached.assignedBlas.ptr()) {
          cached.tlasInstance.accelerationStructureReference = cached.assignedBlas->accelerationStructureReference;
        }
        cached.tlasInstance.flags = bucket->instanceFlags;
        cached.tlasInstance.instanceShaderBindingTableRecordOffset = bucket->instanceShaderBindingTableRecordOffset;
        cached.tlasInstance.mask = bucket->instanceMask;
        cached.tlasInstance.instanceCustomIndex = bucket->customIndexFlags;
        static float identityTransform[3][4] = {
          { 1.f, 0.f, 0.f, 0.f },
          { 0.f, 1.f, 0.f, 0.f },
          { 0.f, 0.f, 1.f, 0.f }
        };
        memcpy(&cached.tlasInstance.transform, identityTransform, sizeof(VkTransformMatrixKHR));

        const uint32_t newIdx = static_cast<uint32_t>(newCachedBuckets.size());
        for (RtInstance* inst : cached.instances) {
          m_instanceBucketIndex[inst] = newIdx;
          inst->clearBlasDirty();
        }
        newCachedBuckets.push_back(std::move(cached));
      }

      m_cachedBuckets = std::move(newCachedBuckets);

      // Update the dynamic BlasEntry set for the full-skip path
      m_cachedDynamicBlasEntries.clear();
      for (uint32_t uniqueBlasIdx = 0; uniqueBlasIdx < m_uniqueDynamicBlasCount; ++uniqueBlasIdx) {
        const UniqueBlasInstances& uniqueBlasEntry = m_uniqueDynamicBlas[uniqueBlasIdx];
        m_cachedDynamicBlasEntries.insert(uniqueBlasEntry.blasEntry);
      }
    }
  }

  void AccelManager::addBlas(RtInstance* instance, const PooledBlas& blas, const Matrix4* instanceToObject) {
    // Create an instance for this BLAS
    VkAccelerationStructureInstanceKHR blasInstance = instance->getVkInstance();
    blasInstance.accelerationStructureReference = blas.accelerationStructureReference;
    blasInstance.instanceCustomIndex =
      (blasInstance.instanceCustomIndex & ~uint32_t(CUSTOM_INDEX_SURFACE_MASK)) |
      uint32_t(m_reorderedSurfaces.size()) & uint32_t(CUSTOM_INDEX_SURFACE_MASK);

    if (instanceToObject) {
      // The D3D matrix on input, needs to be transposed before feeding to the VK API (left/right handed conversion)
      // NOTE: VkTransformMatrixKHR is 4x3 matrix, and Matrix4 is 4x4
      const Matrix4 transform = transpose(instance->surface.objectToWorld * (*instanceToObject));
      memcpy(&blasInstance.transform, &transform, sizeof(VkTransformMatrixKHR));
    }

    // Get the instance's flags and apply the objectToWorldMirrored flag.
    if (instance->isObjectToWorldMirrored()) {
      blasInstance.flags ^= VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR;
    }

    if (instance->usesUnorderedApproximations() && RtxOptions::enableSeparateUnorderedApproximations()) {
      m_mergedInstances[Tlas::Unordered].push_back(blasInstance);
    } else {
      m_mergedInstances[Tlas::Opaque].push_back(blasInstance);
      if (instance->isSubsurface()) {
        m_mergedInstances[Tlas::SSS].push_back(blasInstance);
      }
    }

    // Append the instance to the reordered surface list
    // Note: this happens *after* the instance is appended, because the size of m_reorderedSurfaces is used above
    m_reorderedSurfaces.push_back(instance);
    m_reorderedSurfacesFirstIndexOffset.push_back(0);
  }

  void AccelManager::createBlasBuffersAndInstances(Rc<DxvkContext> ctx, 
                                                   const std::vector<std::unique_ptr<BlasBucket>>& blasBuckets,
                                                   std::vector<VkAccelerationStructureBuildGeometryInfoKHR>& blasToBuild,
                                                   std::vector<VkAccelerationStructureBuildRangeInfoKHR*>& blasRangesToBuild,
                                                   size_t& totalScratchMemory) {

    const uint32_t currentFrame = m_device->getCurrentFrameId();

    struct BucketGeometryContentHashData {
      XXH64_hash_t vertexHash;
      XXH64_hash_t indexHash;
      XXH64_hash_t boneHash;
      VkTransformMatrixKHR transform;
      uint32_t primitiveCount;
      uint32_t pad;
    };
    std::vector<BucketGeometryContentHashData> contentHashData;

    // Create or find a matching BLAS for each bucket, then build it
    for (const auto& bucket : blasBuckets) {
      // Fill out the build info
      VkAccelerationStructureBuildGeometryInfoKHR buildInfo {};
      buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
      buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
      buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR | additionalAccelerationStructureFlags();
      buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
      buildInfo.geometryCount = bucket->geometries.size();
      buildInfo.pGeometries = bucket->geometries.data();

      // Calculate the build sizes for this bucket
      VkAccelerationStructureBuildSizesInfoKHR sizeInfo {};
      sizeInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
      m_device->vkd()->vkGetAccelerationStructureBuildSizesKHR(m_device->handle(), VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                                               &buildInfo, bucket->primitiveCounts.data(), &sizeInfo);

      // Try to find an existing BLAS that is minimally sufficient to fit this bucket of geometries
      PooledBlas* selectedBlas = nullptr;
      for (const auto& blas : m_blasPool) {
        size_t bufferSize = blas->accelStructure->info().size;
        uint32_t paddedLastTouched = blas->frameLastTouched + 1 + (RtxOptions::enablePreviousTLAS() ? 1u : 0u); /* note: +2 because frameLastTouched is unsigned and init'd with UINT32_MAX, and keep the BLAS'es for one extra frame for previous TLAS access */
        if (bufferSize >= sizeInfo.accelerationStructureSize &&
            (!selectedBlas || bufferSize < selectedBlas->accelStructure->info().size) &&
            paddedLastTouched <= currentFrame) {
          selectedBlas = blas.ptr();
        }
      }

      struct TopologyHashData {
        XXH64_hash_t previousHash;
        XXH64_hash_t indexHash;
        uint32_t primitiveOffset;
        uint32_t firstVertex;
      };

      XXH64_hash_t newTopologyHash = kEmptyHash;
      for (uint32_t geometryIndex = 0; geometryIndex < bucket->geometries.size(); ++geometryIndex) {
        const BlasEntry* blasEntry = bucket->originalInstances[geometryIndex]->getBlas();
        const TopologyHashData topologyHashData {
          newTopologyHash,
          blasEntry->modifiedGeometryData.hashes[HashComponents::Indices],
          bucket->ranges[geometryIndex].primitiveOffset,
          bucket->ranges[geometryIndex].firstVertex,
        };
        newTopologyHash = hashStructByMemory<TopologyHashData,
            &TopologyHashData::previousHash,
            &TopologyHashData::indexHash,
            &TopologyHashData::primitiveOffset,
            &TopologyHashData::firstVertex>(topologyHashData);
      }

      // Must ensure that if we are updating an existing blas, rather than rebuilding, the blas is compatible with our new build info
      // Cannot update a blas that contains OMM instances, this leads to sporadic device lost errors
      if (!bucket->hasOmmInstances && selectedBlas && !selectedBlas->hasOmmAttachments &&
          selectedBlas->topologyHash == newTopologyHash &&
          validateUpdateMode(selectedBlas->buildInfo, buildInfo) &&
          selectedBlas->primitiveCounts == bucket->primitiveCounts) {
        buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
      }

      // There is no such BLAS - create one and put it into the pool
      if (!selectedBlas) {
        auto newBlas = createPooledBlas(sizeInfo.accelerationStructureSize, "BLAS Merged");

        selectedBlas = newBlas.ptr();

        m_blasPool.push_back(std::move(newBlas));
      }
      assert(selectedBlas);
      selectedBlas->frameLastTouched = currentFrame;
      selectedBlas->topologyHash = newTopologyHash;

      // Record the assigned BLAS on the bucket so the per-bucket cache can capture it
      bucket->assignedBlas = selectedBlas;

      // Compute a content hash for this bucket's geometry to detect when the
      // merged BLAS can skip its GPU build entirely.  Uses the existing
      // content-based geometry hashes (vertex position, index, bone) from
      // the BlasEntry rather than device addresses, since double-buffered
      // vertex buffers can reuse the same address with different data.
      XXH64_hash_t newContentHash = kEmptyHash;
      {
        contentHashData.resize(bucket->geometries.size());
        if (!contentHashData.empty()) {
          std::memset(contentHashData.data(), 0, contentHashData.size() * sizeof(contentHashData[0]));
        }

        for (uint32_t gi = 0; gi < bucket->geometries.size(); ++gi) {
          const RtInstance* inst = bucket->originalInstances[gi];
          const BlasEntry* blasEntry = inst->getBlas();
          const auto& geoHashes = blasEntry->modifiedGeometryData.hashes;
          BucketGeometryContentHashData& hashData = contentHashData[gi];

          hashData.vertexHash = geoHashes[HashComponents::VertexPosition];
          hashData.indexHash = geoHashes[HashComponents::Indices];
          hashData.boneHash = blasEntry->modifiedGeometryData.lastBoneHash;
          hashData.transform = inst->getVkInstance().transform;
          hashData.primitiveCount = bucket->primitiveCounts[gi];
        }

        // Geometry order is part of the merged BLAS layout and affects primitive
        // to surface mapping, so include the bucket order in the content hash.
        if (!contentHashData.empty()) {
          newContentHash = hashStructArrayByMemory<BucketGeometryContentHashData,
              &BucketGeometryContentHashData::vertexHash,
              &BucketGeometryContentHashData::indexHash,
              &BucketGeometryContentHashData::boneHash,
              &BucketGeometryContentHashData::transform,
              &BucketGeometryContentHashData::primitiveCount,
              &BucketGeometryContentHashData::pad>(contentHashData.data(), contentHashData.size());
        }
      }

      const bool canSkipBuild = (buildInfo.mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR) &&
                                 (selectedBlas->contentHash == newContentHash) &&
                                 (newContentHash != kEmptyHash);
      selectedBlas->contentHash = newContentHash;

      if (!canSkipBuild) {
        // Use the selected BLAS for the build
        buildInfo.dstAccelerationStructure = selectedBlas->accelStructure->getAccelStructure();

        if (buildInfo.mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR) {
          // Set the src to the dst if we're updating
          buildInfo.srcAccelerationStructure = buildInfo.dstAccelerationStructure;
        }

        copyAccelerationStructureBuildGeometryInfo(buildInfo, selectedBlas->buildInfo);
        selectedBlas->primitiveCounts = bucket->primitiveCounts;
        selectedBlas->hasOmmAttachments = bucket->hasOmmInstances;

        // Pin the micromaps bound into this build for as long as this BLAS is alive.
        selectedBlas->setBoundOmms(std::move(bucket->boundOmmBuffers));

        // Allocate a scratch buffer slice, sized for the mode of this build
        const VkDeviceSize scratchSize = buildInfo.mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR ? sizeInfo.updateScratchSize : sizeInfo.buildScratchSize;
        const size_t requiredScratchAllocSize = align(scratchSize + m_scratchAlignment, m_scratchAlignment);
        buildInfo.scratchData.deviceAddress = totalScratchMemory;
        totalScratchMemory += requiredScratchAllocSize;

        assert(buildInfo.scratchData.deviceAddress % m_scratchAlignment == 0); // Note: Required by the Vulkan specification.

        // Track the lifetime of the BLAS buffers
        ctx->getCommandList()->trackResource<DxvkAccess::Write>(selectedBlas->accelStructure);
        trackBoundOmms(ctx, *selectedBlas);

        // Put the merged BLAS into the build queue
        blasToBuild.push_back(buildInfo);
        blasRangesToBuild.push_back(bucket->ranges.data());
      } else {
        // BLAS content is unchanged — skip the GPU build but still track the resource for read
        ctx->getCommandList()->trackResource<DxvkAccess::Read>(selectedBlas->accelStructure);
        trackBoundOmms(ctx, *selectedBlas);
      }

      static float identityTransform[3][4] = {
        { 1.f, 0.f, 0.f, 0.f },
        { 0.f, 1.f, 0.f, 0.f },
        { 0.f, 0.f, 1.f, 0.f }
      };

      // Append an instance of this merged BLAS to the merged instance list
      VkAccelerationStructureInstanceKHR instance {};
      instance.accelerationStructureReference = selectedBlas->accelerationStructureReference;
      instance.flags = bucket->instanceFlags;
      instance.instanceShaderBindingTableRecordOffset = bucket->instanceShaderBindingTableRecordOffset;
      instance.mask = bucket->instanceMask;
      instance.instanceCustomIndex =
        (bucket->customIndexFlags & ~uint32_t(CUSTOM_INDEX_SURFACE_MASK)) |
        (bucket->reorderedSurfacesOffset & uint32_t(CUSTOM_INDEX_SURFACE_MASK));
      memcpy(static_cast<void*>(&instance.transform.matrix[0][0]), &identityTransform[0][0], sizeof(VkTransformMatrixKHR));

      if (bucket->usesUnorderedApproximations && RtxOptions::enableSeparateUnorderedApproximations()) {
        m_mergedInstances[Tlas::Unordered].push_back(instance);
      } else {
        m_mergedInstances[Tlas::Opaque].push_back(instance);
        if (bucket->hasSssInstances) {
          m_mergedInstances[Tlas::SSS].push_back(instance);
        }
      }
    }
  }

  void AccelManager::prepareSceneData(Rc<DxvkContext> ctx, DxvkBarrierSet& execBarriers, InstanceManager& instanceManager) {
    ScopedCpuProfileZone();

    // Truncate merged instances back to the baseline (removing any billboard
    // instances that were appended in a previous frame's prepareSceneData call).
    // This is necessary so that billboard entries are not accumulated
    // across frames; fresh billboards are appended below.
    for (int t = 0; t < Tlas::Count; ++t) {
      if (m_mergedInstances[t].size() > m_mergedInstancesBaselineCount[t]) {
        m_mergedInstances[t].resize(m_mergedInstancesBaselineCount[t]);
      }
    }

    bool haveInstances = false;
    for (const auto& instances : m_mergedInstances) {
      if (!instances.empty()) {
        haveInstances = true;
        break;
      }
    }

    if (!haveInstances && m_pointInstancerBatches.empty() && instanceManager.getBillboards().empty()) {
      return;
    }

    createAndBuildIntersectionBlas(ctx, execBarriers);

    // Prepare billboard data and instances
    std::vector<MemoryBillboard> memoryBillboards;
    uint32_t numActiveBillboards = 0;

    // Check the enablement here - because the instance manager needs to run the billboard analysis all the time
    if (RtxOptions::enableBillboardOrientationCorrection()) {
      memoryBillboards.resize(instanceManager.getBillboards().size());
      uint32_t index = 0;

      for (const auto& billboard : instanceManager.getBillboards()) {
        if (billboard.instanceMask == 0 || !billboard.allowAsIntersectionPrimitive) {
          continue;
        }

        // Shader data
        MemoryBillboard& memory = memoryBillboards[index];
        memory.center = billboard.center;
        memory.surfaceIndexAndMaterialType =
          (billboard.instance->getSurfaceIndex() & CUSTOM_INDEX_SURFACE_MASK) |
          (((billboard.instance->getVkInstance().instanceCustomIndex >> CUSTOM_INDEX_MATERIAL_TYPE_BIT) & surfaceMaterialTypeMask) << CUSTOM_INDEX_MATERIAL_TYPE_BIT);
        assert(billboard.instance->getSurfaceIndex() <= SURFACE_INDEX_MAX_VALUE && "Billboard surfaceIndex exceeds SURFACE_INDEX_MAX_VALUE");
        memory.inverseHalfWidth = 2.f / billboard.width;
        memory.inverseHalfHeight = 2.f / billboard.height;
        memory.xAxis = billboard.xAxis;
        memory.yAxis = billboard.yAxis;
        memory.xAxisUV = billboard.xAxisUV;
        memory.yAxisUV = billboard.yAxisUV;
        memory.centerUV = billboard.centerUV;
        memory.vertexColor = billboard.vertexColor;
        memory.flags = 0;
        if (billboard.isBeam) {
          memory.flags |= billboardFlagIsBeam;
        }
        if (billboard.isCameraFacing) {
          memory.flags |= billboardFlagIsCameraFacing;
        }

        // TLAS instance
        VkAccelerationStructureInstanceKHR instance {};
        instance.accelerationStructureReference = m_intersectionBlas->accelerationStructureReference;
        instance.flags = 0;
        instance.instanceShaderBindingTableRecordOffset = 0;
        instance.mask = billboard.instanceMask;
        instance.instanceCustomIndex = index;

        Matrix4 transform;
        if (billboard.isBeam) {
          // Scale and orient the primitive so that its local X and Y axes match the billboard's X and Y axes,
          // and the Z axis is (obviously) orthogonal to those. Note that the beam is cylindrical, so its 'width'
          // applies to both the X and Z axes.
          transform[0] = Vector4(billboard.xAxis * billboard.width * 0.5f, 0.f);
          transform[1] = Vector4(billboard.yAxis * billboard.height * 0.5f, 0.f);
          transform[2] = Vector4(normalize(cross(billboard.xAxis, billboard.yAxis)) * billboard.width * 0.5f, 0.f);
        }
        else {
          // Note: to be fully conservative, the size of the intersection primitive should be equal to the diagonal
          // of the original particle, not its largest side. But the particle textures are usually round, so
          // the reduced size works well in practice and results in fewer unnecessary ray interactions.
          const float radius = std::max(billboard.width, billboard.height) * 0.5f;
          transform[0][0] = transform[1][1] = transform[2][2] = radius;
        }
        transform[3] = Vector4(billboard.center, 1.f);
        transform = transpose(transform);
        memcpy(instance.transform.matrix, &transform, sizeof(VkTransformMatrixKHR));

        m_mergedInstances[Tlas::Unordered].push_back(instance);
        billboard.instance->markTracedThroughBillboards();

        ++index;
      }

      numActiveBillboards = index;
    }

    // Allocate the instance buffer and copy its contents from host to device memory
    // STORAGE_BUFFER_BIT is required for the PointInstancer GPU culling compute shader
    // which writes VkAccelerationStructureInstanceKHR entries directly into this buffer.
    DxvkBufferCreateInfo info;
    info.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
               | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR
               | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    info.access = VK_ACCESS_TRANSFER_WRITE_BIT;
    info.size = 0;

    // Vk instance buffer: normal instances + reserved PointInstancer slots per type
    for (int t = 0; t < Tlas::Count; ++t) {
      info.size += m_mergedInstances[t].size() + m_pointInstancerSlotsPerType[t];
    }
    info.size = align(info.size * sizeof(VkAccelerationStructureInstanceKHR), kBufferAlignment);

    if ((m_vkInstanceBuffer == nullptr || info.size > m_vkInstanceBuffer->info().size) && info.size != 0) {
      m_vkInstanceBuffer = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXAccelerationStructure, "Instance Buffer");
      Logger::debug("DxvkRaytrace: Vulkan AS Instance Realloc");
    }

    // Write only the CPU-populated (normal) instance data.  PointInstancer
    // regions are left for the GPU culling shader to fill directly.
    size_t offset = 0;
    for (int t = 0; t < Tlas::Count; ++t) {
      if (!m_mergedInstances[t].empty()) {
        const size_t size = m_mergedInstances[t].size() * sizeof(VkAccelerationStructureInstanceKHR);
        ctx->writeToBuffer(m_vkInstanceBuffer, offset, size, m_mergedInstances[t].data());
      }
      // Advance past both normal and PointInstancer regions for this TLAS type
      offset += (m_mergedInstances[t].size() + m_pointInstancerSlotsPerType[t]) * sizeof(VkAccelerationStructureInstanceKHR);
    }

    // Vk billboard buffer
    if (numActiveBillboards) {
      info.size = align(numActiveBillboards * sizeof(MemoryBillboard), kBufferAlignment);
      if (info.size > 0 && (m_billboardsBuffer == nullptr || info.size > m_billboardsBuffer->info().size)) {
        m_billboardsBuffer = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXAccelerationStructure, "Billboards Buffer");
      }

      // Write billboard data
      ctx->writeToBuffer(m_billboardsBuffer, 0, numActiveBillboards * sizeof(MemoryBillboard), memoryBillboards.data());
    }
  }

  void AccelManager::dispatchPointInstancerCulling(Rc<DxvkContext> ctx, const CameraManager& cameraManager) {
    if (m_pointInstancerBatches.empty() || m_vkInstanceBuffer == nullptr) {
      return;
    }

    // Compute the byte offset for each TLAS type within m_vkInstanceBuffer.
    // Layout per type: [normal instances][PointInstancer instances]
    size_t typeBaseOffset[Tlas::Count] = {};
    for (size_t n = 1; n < Tlas::Count; ++n) {
      typeBaseOffset[n] = typeBaseOffset[n - 1]
                        + (m_mergedInstances[n - 1].size() + m_pointInstancerSlotsPerType[n - 1])
                        * sizeof(VkAccelerationStructureInstanceKHR);
    }

    // Resolve each batch's instanceBufferByteOffset.
    // PointInstancer slots sit after the normal instances within each type's region.
    for (auto& batch : m_pointInstancerBatches) {
      batch.instanceBufferByteOffset = static_cast<uint32_t>(
        typeBaseOffset[batch.tlasType]
        + m_mergedInstances[batch.tlasType].size() * sizeof(VkAccelerationStructureInstanceKHR)
        + batch.firstIndexInType * sizeof(VkAccelerationStructureInstanceKHR));

      // Match the CPU template even when a cached batch outlives its transform history
      batch.prevObjectToWorld = m_reorderedSurfaces[batch.baseSurfaceIndex]->surface.prevObjectToWorld;
    }

    // Dispatch the GPU culling compute shader via PointInstancerSystem
    RtxPointInstancerSystem& system = m_device->getCommon()->metaPointInstancerSystem();
    const Vector3 cameraPos = cameraManager.getMainCamera().getPosition();

    system.dispatchCulling(ctx, m_vkInstanceBuffer, m_surfaceBuffer, m_pointInstancerBatches, cameraPos);
  }

  void AccelManager::buildParticleSurfaceMapping(std::vector<uint32_t>& surfaceIndexMapping) {
    // Simplify syntax for accessing the persistent containers
    auto& surfaceInfoLists = buildParticleSurfaceMappingFuncState.surfaceInfoLists;
    uint32_t& currIndex = buildParticleSurfaceMappingFuncState.currIndex;
    uint32_t& prevIndex = buildParticleSurfaceMappingFuncState.prevIndex;

    // Build surface index mapping for particle objects.
    surfaceInfoLists[currIndex].resize(m_reorderedSurfaces.size());
    std::unordered_map<uint32_t, std::vector<int>> curMaterialHashToSurfaceMap;
    for (uint32_t surfaceIndex = 0; surfaceIndex < m_reorderedSurfaces.size(); surfaceIndex++) {
      RtInstance& surface = *m_reorderedSurfaces[surfaceIndex];

      // Only record objects that use unordered approximations.
      // In some cases, objects with unorder resolve flag will generate a set of billboards, each one occupies one "Surface" entry
      // in the shaders' surface array. These entries has identical information except the "firstIndex" member.
      // See "fillGeometryInfoFromBlasEntry()" for more details in generating indexOffsets.
      // See "uploadSurfaceData()" for how the "firstIndex" is fed to the shaders surface array.
      if (surface.usesUnorderedApproximations() && m_reorderedSurfacesFirstIndexOffset[surfaceIndex] == 0) {
        const RasterGeometry& geometryData = surface.getBlas()->input.getGeometryData();

        // Need to find the closest object with the same material, so use material ID as hash value, and record bounding box's center.
        surfaceInfoLists[currIndex][surfaceIndex] = { 
          surface.surface.surfaceMaterialIndex,
          geometryData.boundingBox.getTransformedCentroid(surface.getTransform()) };

        if (surface.getBlas()->buildRanges.size() > 0 && surface.getBlas()->buildGeometries.size() > 0) {
          curMaterialHashToSurfaceMap[surface.surface.surfaceMaterialIndex].push_back(surfaceIndex);
        }
      } else {
        surfaceInfoLists[currIndex][surfaceIndex].surfaceMaterialIndex = kSurfaceInvalidSurfaceMaterialIndex;
      }
    }

    // Fix missed surface mapping by searching among objects with the same hash value, and choose the closest one.
    for (int i = 0; i < surfaceIndexMapping.size(); i++) {
      // Skip objects that have surface mapping
      if (surfaceIndexMapping[i] != SURFACE_INDEX_INVALID) {
        continue;
      }

      if (i >= surfaceInfoLists[prevIndex].size()) {
        continue;
      }

      // Skip objects with different materials
      auto lastInfo = surfaceInfoLists[prevIndex][i];
      auto pCandidateList = curMaterialHashToSurfaceMap.find(lastInfo.surfaceMaterialIndex);
      if (pCandidateList == curMaterialHashToSurfaceMap.end()) {
        continue;
      }

      auto& candidateList = pCandidateList->second;
      float minDistanceSq = FLT_MAX;
      int bestSurfaceID = -1;

      // Iterate through the candidate list and find the closest one
      for (int ithCandidate = 0; ithCandidate < candidateList.size(); ithCandidate++) {
        int curSurfaceID = candidateList[ithCandidate];
        RtInstance& surface = *m_reorderedSurfaces[curSurfaceID];
        if (surface.getBlas()->buildGeometries.size() == 0) {
          continue;
        }

        // Calculate bounding box centers' distance
        const RasterGeometry& geometryData = surface.getBlas()->input.getGeometryData();
        Vector3 center = geometryData.boundingBox.getTransformedCentroid(surface.getTransform());
        float distanceSq = lengthSqr(center - lastInfo.worldPosition);
        if (distanceSq < minDistanceSq) {
          minDistanceSq = distanceSq;
          bestSurfaceID = curSurfaceID;
        }
      }

      // Use the closest surface
      if (bestSurfaceID != -1) {
        surfaceIndexMapping[i] = bestSurfaceID;
      }
    }
    // Make current previous
    std::swap(currIndex, prevIndex);
  }

  // Returns whether an instance's previous transform is the one uploaded with it in the previous frame.
  // A view-model correction is recomputed from camera matrices, so a few ULPs of difference are allowed.
  static bool continuesUploadedTransform(const Matrix4& previousObjectToWorld, const Matrix4& uploadedObjectToWorld) {
    constexpr float kRelativeTolerance = 1e-6f;
    for (uint32_t column = 0; column < 4; ++column) {
      for (uint32_t row = 0; row < 4; ++row) {
        const float previous = previousObjectToWorld[column][row];
        const float uploaded = uploadedObjectToWorld[column][row];
        if (!(std::abs(previous - uploaded) <= kRelativeTolerance * std::max({ 1.f, std::abs(previous), std::abs(uploaded) }))) {
          return false;
        }
      }
    }
    return true;
  }

  void AccelManager::uploadSurfaceData(Rc<DxvkContext> ctx) {
    ScopedCpuProfileZone();

    // Rotate the eye projections at the first upload of a frame. Only those of the frame just before are a previous frame.
    auto& uploadedEyes = uploadSurfaceDataFuncState.uploadedEyes;
    auto& previousFrameUploadedEyes = uploadSurfaceDataFuncState.previousFrameUploadedEyes;
    const uint32_t currentFrame = m_device->getCurrentFrameId();
    if (uploadSurfaceDataFuncState.uploadedEyesFrame != currentFrame) {
      if (uploadSurfaceDataFuncState.uploadedEyesFrame + 1 == currentFrame) {
        std::swap(uploadedEyes, previousFrameUploadedEyes);
      } else {
        previousFrameUploadedEyes.clear();
      }
      uploadSurfaceDataFuncState.uploadedEyesFrame = currentFrame;
    }
    uploadedEyes.clear();

    if (m_reorderedSurfaces.empty()) {
      return;
    }

    // Simplify syntax for accessing the persistent containers
    auto& surfacesGPUData = uploadSurfaceDataFuncState.surfacesGPUData;
    auto& surfaceIndexMapping = uploadSurfaceDataFuncState.surfaceIndexMapping;
    auto& eyeData = uploadSurfaceDataFuncState.eyeData;
    eyeData.clear();

    // Eye history is only collected while the shaders use it, so turning it on again starts without history.
    const bool collectEyeHistory = RtxOptions::Eye::enable() && RtxOptions::Eye::enableMotionVectors();

    // Surface buffer
    const auto surfacesGPUSize = m_reorderedSurfaces.size() * kSurfaceGPUSize;

    // Allocate the instance buffer and copy its contents from host to device memory
    // STORAGE_BUFFER_BIT is required for the GPU PointInstancer culling shader
    // which writes per-instance surface data (transforms) directly into this buffer.
    DxvkBufferCreateInfo info;
    info.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    info.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    info.size = align(surfacesGPUSize, kBufferAlignment);
    if (m_surfaceBuffer == nullptr || info.size > m_surfaceBuffer->info().size) {
      m_surfaceBuffer = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXAccelerationStructure, "Surface Buffer");
    }

    uint32_t maxPreviousSurfaceIndex = 0;

    // Write surface data
    std::size_t dataOffset = 0;
    surfacesGPUData.resize(surfacesGPUSize);
    const uint64_t timeUs = GlobalTime::get().absoluteTimeUs();

    for (uint32_t i = 0; i < m_reorderedSurfaces.size(); ++i) {
      const auto& currentInstance = *m_reorderedSurfaces[i];
      RtSurface& currentSurface = m_reorderedSurfaces[i]->surface;

      // For PointInstancer entries beyond the first, do nothing.  The GPU culling shader will 
      // patch per-instance transforms and set per-instance customInstanceIndex later.
      if (currentSurface.instancesToObject != nullptr &&  currentSurface.surfaceIndexOfFirstInstance != SIZE_MAX && i > currentSurface.surfaceIndexOfFirstInstance) {
        dataOffset += kSurfaceGPUSize;
      } else {
        // Split instance geometry need to have their first index offset set in their corresponding surface instances
        currentSurface.firstIndex += m_reorderedSurfacesFirstIndexOffset[i];
        uint32_t eyeDataIndex = eyeDataIndexInvalid;
        if (currentSurface.eyeParams) {
          eyeDataIndex = static_cast<uint32_t>(eyeData.size());
          assert(eyeDataIndex < eyeDataIndexInvalid);
          const RtEyeParams& eyeParams = *currentSurface.eyeParams;
          // The entry starts zeroed, without a previous projection.
          EyeData& eye = eyeData.emplace_back();
          eye.origin = eyeParams.eyeballOrigin;
          eye.correctionIndex = eyeParams.eyeViewModelMode;
          eye.basisU = eyeParams.eyeRightU;
          eye.basisV = eyeParams.eyeUpV;

          if (collectEyeHistory) {
            // An instance keeps its cache identity for its lifetime. Without an eye in the previous frame there is no eye motion.
            const uint64_t cacheIdentity = currentInstance.getCacheIdentity();
            uploadedEyes[cacheIdentity] = UploadedEye { eyeParams, currentSurface.objectToWorld };
            const auto previous = previousFrameUploadedEyes.find(cacheIdentity);

            // A teleport or a repaired instance history moves the previous transform away from the uploaded one.
            // The saved projection is then in another space, so the eye gets no eye motion.
            if (previous != previousFrameUploadedEyes.end() &&
                continuesUploadedTransform(currentSurface.prevObjectToWorld, previous->second.objectToWorld)) {
              const RtEyeParams& prevEyeParams = previous->second.params;
              eye.hasPreviousProjection = true;
              eye.previousOrigin = prevEyeParams.eyeballOrigin;
              eye.previousBasisU = prevEyeParams.eyeRightU;
              eye.previousBasisV = prevEyeParams.eyeUpV;
            }
          }
        }
        // The material table is laid out per surface, so the material index equals the surface index
        currentSurface.writeGPUData(surfacesGPUData.data(), dataOffset, i, timeUs, i, eyeDataIndex);
        currentSurface.firstIndex -= m_reorderedSurfacesFirstIndexOffset[i];
      }

      // Find the size of the surface mapping buffer
      // Skip SURFACE_INDEX_INVALID (new instances with no previous-frame data) to avoid
      // oversizing the mapping vector 
      const uint32_t prevIdx = currentInstance.getPreviousSurfaceIndex();
      if (prevIdx != SURFACE_INDEX_INVALID) {
        maxPreviousSurfaceIndex = std::max(maxPreviousSurfaceIndex, prevIdx);
      }
    }

    // The GPU's SharedSurfaceIndex texture may reference any surface index from the
    // previous frame.  Ensure the mapping covers at least the previous frame's surface
    // count so those GPU lookups read SURFACE_INDEX_INVALID rather than stale buffer data.
    auto& previousFrameSurfaceCount = uploadSurfaceDataFuncState.previousFrameSurfaceCount;
    if (previousFrameSurfaceCount > 0) {
      maxPreviousSurfaceIndex = std::max(maxPreviousSurfaceIndex, previousFrameSurfaceCount - 1);
    }
    previousFrameSurfaceCount = static_cast<uint32_t>(m_reorderedSurfaces.size());

    assert(dataOffset == surfacesGPUSize);
    assert(surfacesGPUData.size() == surfacesGPUSize);

    // PointInstancer copies are written by the GPU culling pass, so leave them out
    {
      SkippingWriter writer = SkippingWriter(*ctx, m_surfaceBuffer, surfacesGPUData.data());
      for (const PointInstancerBatch& batch : m_pointInstancerBatches) {
        writer.writeThenSkipGap((batch.baseSurfaceIndex + 1) * kSurfaceGPUSize, (batch.baseSurfaceIndex + batch.instanceCount) * kSurfaceGPUSize);
      }
      writer.writeUntil(surfacesGPUData.size());
    }

    // Eye data, indexed by Surface::eyeDataIndex. The buffer is created with the first eye.
    if (!eyeData.empty()) {
      info.size = align(eyeData.size() * sizeof(EyeData), kBufferAlignment);
      if (m_eyeDataBuffer == nullptr || info.size > m_eyeDataBuffer->info().size) {
        m_eyeDataBuffer = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXAccelerationStructure, "Eye Data Buffer");
      }
      ctx->writeToBuffer(m_eyeDataBuffer, 0, eyeData.size() * sizeof(EyeData), eyeData.data());
    }

    // Allocate and initialize the surface mapping buffer
    surfaceIndexMapping.resize(maxPreviousSurfaceIndex + 1);
    std::fill(surfaceIndexMapping.begin(), surfaceIndexMapping.end(), SURFACE_INDEX_INVALID);
    
    // Assign surface indices to instances that don't have one yet (i.e. those that
    // entered m_reorderedSurfaces via addBlas or bucket insertion rather than the
    // early setSurfaceIndex path for zero-mask OMM/billboard instances).
    // Also populate the previous-->current frame surface index mapping.
    for (uint32_t surfaceIndex = 0; surfaceIndex < m_reorderedSurfaces.size(); surfaceIndex++) {
      RtInstance& surface = *m_reorderedSurfaces[surfaceIndex];

      if (surface.getSurfaceIndex() == SURFACE_INDEX_INVALID) {
        surface.setSurfaceIndex(surfaceIndex);

        // For PointInstancers, all instances share a single surface entry
        if (surface.surface.instancesToObject) {
          assert(surfaceIndex == surface.surface.surfaceIndexOfFirstInstance);
          if (surface.getPreviousSurfaceIndex() != SURFACE_INDEX_INVALID) {
            surfaceIndexMapping[surface.getPreviousSurfaceIndex()] = surfaceIndex;
          }
          surface.setPreviousSurfaceIndex(surfaceIndex);
        }
      }

      if (surface.getBillboardCount() == 0 && !surface.surface.instancesToObject) {
        if (surface.getPreviousSurfaceIndex() != SURFACE_INDEX_INVALID) {
          surfaceIndexMapping[surface.getPreviousSurfaceIndex()] = surfaceIndex;
        }
        surface.setPreviousSurfaceIndex(surfaceIndex);
      }
    }

    if (RtxOptions::trackParticleObjects()) {
      buildParticleSurfaceMapping(surfaceIndexMapping);
    }

    // Create and upload the primitive id prefix sum buffer
    info.access = VK_ACCESS_TRANSFER_WRITE_BIT;
    auto updatePrefixSumBuffer = [&info, this, ctx](std::vector<uint32_t>& prefixSumList, Rc<DxvkBuffer>& prefixSumBuffer) {
      info.size = std::max(prefixSumList.size(), 1llu) * sizeof(prefixSumList[0]);

      if (prefixSumBuffer == nullptr || info.size > prefixSumBuffer->info().size) {
        prefixSumBuffer = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXAccelerationStructure, "Prefixsum Buffer");
      }

      if (prefixSumList.size() > 0) {
        ctx->writeToBuffer(prefixSumBuffer, 0, prefixSumList.size() * sizeof(prefixSumList[0]), prefixSumList.data());
      }
    };

    updatePrefixSumBuffer(m_reorderedSurfacesPrimitiveIDPrefixSum, m_primitiveIDPrefixSumBuffer);
    updatePrefixSumBuffer(m_reorderedSurfacesPrimitiveIDPrefixSumLastFrame, m_primitiveIDPrefixSumBufferLastFrame);

    // Create and upload the surface mapping buffer
    if (!surfaceIndexMapping.empty()) {
      info.size = align(surfaceIndexMapping.size() * sizeof(int), kBufferAlignment);
      if (m_surfaceMappingBuffer == nullptr || info.size > m_surfaceMappingBuffer->info().size) {
        m_surfaceMappingBuffer = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXAccelerationStructure, "Surface Mapping Buffer");
      }

      ctx->writeToBuffer(m_surfaceMappingBuffer, 0, surfaceIndexMapping.size() * sizeof(surfaceIndexMapping[0]), surfaceIndexMapping.data());
    }
  }

  void AccelManager::buildBlases(Rc<DxvkContext> ctx,
                                 DxvkBarrierSet& execBarriers,
                                 const CameraManager& cameraManager,
                                 OpacityMicromapManager* opacityMicromapManager,
                                 const InstanceManager& instanceManager,
                                 const std::vector<TextureRef>& textures,
                                 const std::vector<RtInstance*>& instances,
                                 const std::vector<std::unique_ptr<BlasBucket>>& blasBuckets,
                                 std::vector<VkAccelerationStructureBuildGeometryInfoKHR>& blasToBuild,
                                 std::vector<VkAccelerationStructureBuildRangeInfoKHR*>& blasRangesToBuild,
                                 const std::vector<VkTransformMatrixKHR>& instanceTransforms,
                                 size_t& totalScratchMemory) {
    ScopedGpuProfileZone(ctx, "buildBLAS");
    // Upload surfaces before opacity micromap generation which reads the surface data on the GPU
    uploadSurfaceData(ctx);

    // Clear any stale OMM bindings from cached geometry data.  This must happen
    // unconditionally because buildGeometries are cached across frames and the
    // bucket copies them via tryAddInstance — a stale pNext from a previous bind
    // would otherwise survive even when OMMs are completely disabled.
    for (auto& blasBucket : blasBuckets) {
      for (auto& geo : blasBucket->geometries) {
        geo.geometry.triangles.pNext = nullptr;
      }
    }

    // Build and bind opacity micromaps.
    // Baking reads the surface buffer, which a cleared scene does not have until a frame adds a surface.
    if (opacityMicromapManager && opacityMicromapManager->isActive() && m_surfaceBuffer != nullptr) {
      opacityMicromapManager->buildOpacityMicromaps(ctx, textures, cameraManager.getLastCameraCutFrameId());

      // Bind opacity micromaps
      for (auto& blasBucket : blasBuckets) {
        blasBucket->boundOmmBuffers.clear();
        for (uint32_t i = 0; i < blasBucket->geometries.size(); i++) {
          Rc<DxvkOpacityMicromap> boundOmmBuffer;
          auto ommSourceHash = opacityMicromapManager->tryBindOpacityMicromap(ctx, *blasBucket->originalInstances[i], blasBucket->instanceBillboardIndices[i],
                                                         blasBucket->geometries[i], instanceManager, &boundOmmBuffer);
          if (ommSourceHash != kEmptyHash) {
            blasBucket->hasOmmInstances = true;
          }
          if (boundOmmBuffer.ptr()) {
            blasBucket->boundOmmBuffers.emplace_back(std::move(boundOmmBuffer));
          }
        }
      }

      opacityMicromapManager->onBlasBuild(ctx);
    }

    // Blas buffers must be created after opacity micromaps were generated to calculate correct acceleration structure sizes
    createBlasBuffersAndInstances(ctx, blasBuckets, blasToBuild, blasRangesToBuild, totalScratchMemory);

    // Make sure we have enough scratch memory for this build job
    if (totalScratchMemory > 0) {
      m_scratchBuffer = getScratchMemory(align(totalScratchMemory, m_scratchAlignment));

      execBarriers.accessBuffer(
       m_scratchBuffer->getSliceHandle(),
       VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
       VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_NV,
       VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
       VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_NV);

      ctx->getCommandList()->trackResource<DxvkAccess::Write>(m_scratchBuffer);
    }

    // Execute all barriers generated to this point as part of:
    //  o mergeInstancesIntoBlas()
    //  o Opacity micromap generation above
    execBarriers.recordCommands(ctx->getCommandList());

    // Build the BLASes
    if (!blasToBuild.empty()) {
      // Now apply the buffer offset to the scratch address we calculated earlier
      for (auto& desc : blasToBuild) {
        desc.scratchData.deviceAddress += m_scratchBuffer->getDeviceAddress();
      }
      assert(blasToBuild.size() == blasRangesToBuild.size());
      m_gpuCrashRecorder.recordBlasBuilds(
        m_device->getCurrentFrameId(),
        blasToBuild,
        blasRangesToBuild,
        m_transformBuffer != nullptr ? m_transformBuffer->getDeviceAddress() : 0,
        instanceTransforms);
      ctx->vkCmdBuildAccelerationStructuresKHR(blasToBuild.size(), blasToBuild.data(), blasRangesToBuild.data());

      execBarriers.accessBuffer(
       m_scratchBuffer->getSliceHandle(),
       VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
       VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_NV,
       VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
       VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_NV);

      ctx->getCommandList()->trackResource<DxvkAccess::Read>(m_scratchBuffer);
    }
  }

  void AccelManager::releaseScratchMemory(Rc<DxvkContext> ctx) {
    m_scratchBuffer = nullptr;

    OpacityMicromapManager* opacityMicromapManager = ctx->getCommonObjects()->getSceneManager().getOpacityMicromapManager();
    if (opacityMicromapManager) {
      opacityMicromapManager->onFinishedBuilding();
    }
  }

  void AccelManager::retireBlas(const Rc<DxvkContext>& ctx, Rc<PooledBlas>&& blas) {
    // The pool's garbage collection can drop it in the same frame, so tracking keeps it alive for the frames in flight.
    ctx->getCommandList()->trackResource<DxvkAccess::Read>(blas->accelStructure);
    trackBoundOmms(ctx, *blas);
    m_blasPool.push_back(std::move(blas));
  }

  void AccelManager::retireDynamicBlas(const Rc<DxvkContext>& ctx, BlasEntry& blasEntry) {
    for (BlasEntry::DynamicBlas& dynamicBlas : blasEntry.dynamicBlases) {
      if (dynamicBlas.blas != nullptr) {
        retireBlas(ctx, std::move(dynamicBlas.blas));
      }
    }
    blasEntry.dynamicBlases.clear();
  }

  void AccelManager::retireUnusedDynamicBlases(const Rc<DxvkContext>& ctx, BlasEntry& blasEntry, uint32_t currentFrame) {
    // The dynamic BLAS loop touches the BLAS of every set of geometry flags that an instance uses.
    size_t keptCount = 0;
    for (size_t i = 0; i < blasEntry.dynamicBlases.size(); ++i) {
      BlasEntry::DynamicBlas& dynamicBlas = blasEntry.dynamicBlases[i];
      if (dynamicBlas.blas != nullptr && dynamicBlas.blas->frameLastTouched == currentFrame) {
        if (keptCount != i) {
          blasEntry.dynamicBlases[keptCount] = std::move(dynamicBlas);
        }
        ++keptCount;
      } else if (dynamicBlas.blas != nullptr) {
        retireBlas(ctx, std::move(dynamicBlas.blas));
      }
    }
    blasEntry.dynamicBlases.resize(keptCount);
  }

  void AccelManager::trackBlases(const Rc<DxvkContext>& ctx) {
    for (auto&& blas : m_blasPool) {
      ctx->getCommandList()->trackResource<DxvkAccess::Read>(blas->accelStructure);
      trackBoundOmms(ctx, *blas);
    }

    // Keeps the BLASes that compaction replaced alive for two frames, since earlier TLASes still reference them.
    const uint32_t currentFrame = m_device->getCurrentFrameId();
    m_retiredBlas.erase(std::remove_if(m_retiredBlas.begin(), m_retiredBlas.end(), [&](const auto& retired) { return currentFrame > retired.second + 2; }),
                        m_retiredBlas.end());
    for (const auto& retired : m_retiredBlas) {
      ctx->getCommandList()->trackResource<DxvkAccess::Read>(retired.first);
    }
  }

  void AccelManager::buildTlas(Rc<DxvkContext> ctx) {
    // BLAS and opacity micromap builds can run on frames without TLAS instances.
    if (m_vkInstanceBuffer == nullptr) {
      releaseScratchMemory(ctx);
      // The size query below does not run, so this frame's builds are not queried and stay uncompacted.
      for (const Rc<PooledBlas>& blas : m_compactionWrites) {
        blas->awaitingCompaction = false;
      }
      m_compactionWrites.clear();
      return;
    }

    m_gpuCrashRecorder.recordScene(
      m_device->getCurrentFrameId(),
      m_scenePass,
      m_reorderedSurfaces,
      m_blasPool,
      m_activeDynamicBlases);

    ScopedGpuProfileZone(ctx, "buildTLAS");

    // Four barriers in one:
    // Accel build bit - to protect BLAS reads and scratch reuse by the TLAS build
    // Transfer bit - to protect from updateBuffer in prepareSceneData
    // Compute bit - to protect from GPU PointInstancer culling writes to instance, surface, and material buffers
    // RT shader read - make compute writes to surface/material buffers visible to ray tracing passes
    ctx->emitMemoryBarrier(0,
      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_SHADER_READ_BIT);

    // The barrier above finishes this frame's BLAS builds, so their compacted sizes can be queried.
    queryCompactedSizes(ctx);

    trackBlases(ctx);

    size_t totalScratchSize = 0;
    internalBuildTlas<Tlas::Opaque>(ctx, totalScratchSize);
    internalBuildTlas<Tlas::Unordered>(ctx, totalScratchSize);
    // Only build TLAS for SSS when necessary
    const bool isBuildSssTlas = RtxOptions::SubsurfaceScattering::enableDiffusionProfile() && (m_mergedInstances[Tlas::SSS].size() + m_pointInstancerSlotsPerType[Tlas::SSS]) > 0;
    if (isBuildSssTlas) {
      internalBuildTlas<Tlas::SSS>(ctx, totalScratchSize);
    }

    ctx->emitMemoryBarrier(0,
      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
      VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
      VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);

    releaseScratchMemory(ctx);
  }

  template<Tlas::Type type>
  void AccelManager::internalBuildTlas(Rc<DxvkContext> ctx, size_t& totalScratchSize) {
    static constexpr const char* names[] = { "TLAS_Opaque", "TLAS_NonOpaque", "TLAS_SSS" };
    ScopedGpuProfileZone(ctx, names[type]);
    // The TLAS is built from scratch every frame and never updated, so it does not allow updates.
    const VkBuildAccelerationStructureFlagsKHR flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR | additionalAccelerationStructureFlags();

    const auto& vkd = m_device->vkd();

    // Create VkAccelerationStructureGeometryInstancesDataKHR
    // This wraps a device pointer to the above uploaded instances.
    VkAccelerationStructureGeometryInstancesDataKHR instancesVk { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR };
    instancesVk.arrayOfPointers = VK_FALSE;
    instancesVk.data.deviceAddress = m_vkInstanceBuffer->getDeviceAddress();

    // Rewind address to tlas start (normal + PointInstancer slots per preceding type)
    VkDeviceSize instanceBufferOffset = 0;
    for (size_t n = 0; n < type; ++n) {
      instanceBufferOffset += (m_mergedInstances[n].size() + m_pointInstancerSlotsPerType[n]) * sizeof(VkAccelerationStructureInstanceKHR);
    }
    instancesVk.data.deviceAddress += instanceBufferOffset;

    // Put the above into a VkAccelerationStructureGeometryKHR. We need to put the
    // instances struct in a union and label it as instance data.
    VkAccelerationStructureGeometryKHR topASGeometry { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
    topASGeometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    topASGeometry.geometry.instances = instancesVk;

    // Find sizes
    VkAccelerationStructureBuildGeometryInfoKHR buildInfo { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
    buildInfo.flags = flags;
    buildInfo.geometryCount = 1;
    buildInfo.pGeometries = &topASGeometry;
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;

    const uint32_t numInstances = uint32_t(m_mergedInstances[type].size() + m_pointInstancerSlotsPerType[type]);
    VkAccelerationStructureBuildSizesInfoKHR sizeInfo { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
    vkd->vkGetAccelerationStructureBuildSizesKHR(vkd->device(), VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &buildInfo, &numInstances, &sizeInfo);

    // Create TLAS
    Tlas& tlas = m_device->getCommon()->getResources().getTLAS(type);

    if (type == Tlas::Opaque) {
      std::swap(tlas.accelStructure, tlas.previousAccelStructure);
    }

    if (tlas.accelStructure == nullptr || sizeInfo.accelerationStructureSize > tlas.accelStructure->info().size) {
      ScopedGpuProfileZone(ctx, "buildTLAS_createAccelStructure");
      DxvkBufferCreateInfo info;
      info.usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
      info.stages = VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
      info.access = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
      info.size = sizeInfo.accelerationStructureSize;

      tlas.accelStructure = m_device->createAccelStructure(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, names[type]);

      Logger::debug(str::format("DxvkRaytrace: TLAS Realloc"));
    }

    // Allocate the scratch memory, we share the same buffer between all TLAS types, so just ensure we handle the offsetting correctly here.
    const size_t requiredScratchAllocSize = align(sizeInfo.buildScratchSize + m_scratchAlignment, m_scratchAlignment);
    buildInfo.scratchData.deviceAddress = getScratchMemory(totalScratchSize + requiredScratchAllocSize)->getDeviceAddress() + totalScratchSize;
    totalScratchSize += requiredScratchAllocSize;

    // Update build information
    buildInfo.srcAccelerationStructure = nullptr;
    buildInfo.dstAccelerationStructure = tlas.accelStructure->getAccelStructure();

    assert(buildInfo.scratchData.deviceAddress % m_scratchAlignment == 0); // Note: Required by the Vulkan specification.

    // Build Offsets info: n instances
    VkAccelerationStructureBuildRangeInfoKHR        buildOffsetInfo { numInstances, 0, 0, 0 };
    const VkAccelerationStructureBuildRangeInfoKHR* pBuildOffsetInfo = &buildOffsetInfo;

    // Build the TLAS
    m_gpuCrashRecorder.recordTlasBuild(
      m_device->getCurrentFrameId(),
      type,
      buildInfo,
      buildOffsetInfo,
      m_mergedInstances[type],
      m_pointInstancerSlotsPerType[type],
      instancesVk.data.deviceAddress,
      instanceBufferOffset,
      tlas.accelStructure);
    ctx->getCommandList()->vkCmdBuildAccelerationStructuresKHR(1, &buildInfo, &pBuildOffsetInfo);

    ctx->getCommandList()->trackResource<DxvkAccess::Write>(tlas.accelStructure);
    ctx->getCommandList()->trackResource<DxvkAccess::Write>(m_scratchBuffer);
  }

  // Check if the existing build geometry info for this blas is compatible with the new one for the purpose of updating rather than rebuilding
  bool AccelManager::validateUpdateMode(const VkAccelerationStructureBuildGeometryInfoKHR& oldInfo, const VkAccelerationStructureBuildGeometryInfoKHR& newInfo) {
    if (!(oldInfo.flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR)) {
      return false;
    }

    if (oldInfo.type != newInfo.type || oldInfo.flags != newInfo.flags || oldInfo.geometryCount != newInfo.geometryCount) {
      return false;
    }

    for (uint32_t i = 0; i < oldInfo.geometryCount; ++i) {
      const VkAccelerationStructureGeometryKHR* oldGeom = oldInfo.pGeometries ? &oldInfo.pGeometries[i] : oldInfo.ppGeometries[i];
      const VkAccelerationStructureGeometryKHR* newGeom = newInfo.pGeometries ? &newInfo.pGeometries[i] : newInfo.ppGeometries[i];

      if (oldGeom->geometryType != newGeom->geometryType || oldGeom->flags != newGeom->flags) {
        return false;
      }

      // Per validation layers we need to check attributes of geometry types
      switch (oldGeom->geometryType) {
      case VK_GEOMETRY_TYPE_TRIANGLES_KHR:
      {
        const auto& oldTriangles = oldGeom->geometry.triangles;
        const auto& newTriangles = newGeom->geometry.triangles;
        if (oldTriangles.vertexFormat != newTriangles.vertexFormat ||
            oldTriangles.indexType != newTriangles.indexType ||
            oldTriangles.maxVertex != newTriangles.maxVertex ||
            oldTriangles.vertexStride != newTriangles.vertexStride) {
          return false;
        }

        // An update can keep an opacity micromap only when the binding is identical.
        // Binding or unbinding one requires a full build.
        if (!isSameOpacityMicromapBinding(oldTriangles.pNext, newTriangles.pNext)) {
          return false;
        }
        break;
      }
      case VK_GEOMETRY_TYPE_AABBS_KHR:
      {
        const auto& oldAabbs = oldGeom->geometry.aabbs;
        const auto& newAabbs = newGeom->geometry.aabbs;
        if (oldAabbs.stride != newAabbs.stride) {
          return false;
        }
        break;
      }
      case VK_GEOMETRY_TYPE_INSTANCES_KHR:
      {
        const auto& oldInstances = oldGeom->geometry.instances;
        const auto& newInstances = newGeom->geometry.instances;
        if (oldInstances.arrayOfPointers != newInstances.arrayOfPointers) {
          return false;
        }
        break;
      }
      default:
        return false;
      }
    }
    return true;
  }

  void AccelManager::addPointInstancerBlas(RtInstance* rtInstance, const PooledBlas& blas) {
    // This RtInstance is a PointInstancer — GPU-driven culling path.
    // Reserve N surface slots (one per instance) so each gets its own
    // surface/material ID in customInstanceIndex.  Only the first slot is
    // fully populated on the CPU; the GPU culling shader copies the template
    // surface data and patches per-instance transforms for the rest.
    const auto& transforms = rtInstance->surface.instancesToObject;
    uint32_t instanceCount = static_cast<uint32_t>(transforms->size());

    // Reserve N surface entries — same RtInstance* for each, but each gets
    // a unique surfaceIndex.  The first entry is the "template" that
    // uploadSurfaceData writes fully; entries 1..N-1 are copies.
    const uint32_t surfaceIndex = static_cast<uint32_t>(m_reorderedSurfaces.size());

    // Clamp instance count so the last reserved surface index stays within the 21-bit limit.
    // Exceeding SURFACE_INDEX_MAX_VALUE would cause the GPU culling shader to write
    // truncated customInstanceIndex values, leading to surface/material aliasing or OOB access.
    if (surfaceIndex + instanceCount - 1 > SURFACE_INDEX_MAX_VALUE) {
      const uint32_t maxAllowed = (surfaceIndex <= SURFACE_INDEX_MAX_VALUE) ? (SURFACE_INDEX_MAX_VALUE - surfaceIndex + 1) : 0;
      ONCE(Logger::err(str::format("DxvkRaytrace: PointInstancer needs ", instanceCount, " surface slots starting at ", surfaceIndex, " but only ", maxAllowed,
                                   " fit within SURFACE_INDEX_MAX_VALUE (", SURFACE_INDEX_MAX_VALUE, "). Clamping to ", maxAllowed, " instances.")));
      instanceCount = maxAllowed;
      if (instanceCount == 0) {
        return;
      }
    }

    rtInstance->surface.surfaceIndexOfFirstInstance = surfaceIndex;
    m_reorderedSurfaces.insert(m_reorderedSurfaces.end(), instanceCount, rtInstance);
    m_reorderedSurfacesFirstIndexOffset.insert(m_reorderedSurfacesFirstIndexOffset.end(), instanceCount, 0);

    // Determine TLAS type
    const bool isUnordered = rtInstance->usesUnorderedApproximations() &&
      RtxOptions::enableSeparateUnorderedApproximations();
    const auto primaryType = isUnordered ? Tlas::Unordered : Tlas::Opaque;

    // Reserve N slots for the GPU shader to fill — nothing pushed to m_mergedInstances
    const uint32_t firstIndexInType = m_pointInstancerSlotsPerType[primaryType];
    m_pointInstancerSlotsPerType[primaryType] += instanceCount;

    // Build upper bits for instanceCustomIndex
    const uint32_t upperBits = rtInstance->getVkInstance().instanceCustomIndex & ~uint32_t(CUSTOM_INDEX_SURFACE_MASK);
    VkGeometryInstanceFlagsKHR flags = rtInstance->getVkInstance().flags;
    if (rtInstance->isObjectToWorldMirrored()) {
      flags ^= VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR;
    }

    // Record batch for GPU dispatch
    PointInstancerBatch batch {};
    batch.transforms = transforms;
    batch.objectToWorld = rtInstance->surface.objectToWorld;
    batch.prevObjectToWorld = rtInstance->surface.prevObjectToWorld;
    batch.instanceCount = instanceCount;
    batch.baseSurfaceIndex = surfaceIndex;
    batch.customIndexFlags = upperBits;
    batch.instanceMask = rtInstance->getVkInstance().mask;
    batch.sbtOffsetAndFlags = (rtInstance->getVkInstance().instanceShaderBindingTableRecordOffset & 0x00FFFFFFu) | (static_cast<uint32_t>(flags) << 24);
    batch.blasReference = blas.accelerationStructureReference;
    batch.firstIndexInType = firstIndexInType;
    batch.tlasType = primaryType;
    batch.instanceBufferByteOffset = 0; // resolved before dispatch
    m_pointInstancerBatches.push_back(batch);

    // Also reserve SSS TLAS slots if needed
    if (!isUnordered && rtInstance->isSubsurface()) {
      PointInstancerBatch sssBatch = batch;
      sssBatch.firstIndexInType = m_pointInstancerSlotsPerType[Tlas::SSS];
      sssBatch.tlasType = Tlas::SSS;
      m_pointInstancerSlotsPerType[Tlas::SSS] += instanceCount;
      m_pointInstancerBatches.push_back(sssBatch);
    }
  }

}  // namespace dxvk
