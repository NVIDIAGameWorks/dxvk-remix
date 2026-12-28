/*
* Copyright (c) 2022, NVIDIA CORPORATION. All rights reserved.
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

#include <mutex>
#include <vector>
#include <tuple>
#include <unordered_set>
#include <unordered_map>
#include "../util/rc/util_rc_ptr.h"
#include "rtx_types.h"
#include "rtx_common_object.h"
#include "rtx_gpu_crash_recorder.h"
#include "rtx_staging.h"
#include "rtx_option.h"
#include "rtx_point_instancer_system.h"
#include "../util/util_vector.h"
#include "../util/util_matrix.h"
#include "../util/util_struct_hash.h"

#include "rtx/concept/surface/eye_data.h"

namespace dxvk 
{
class DxvkContext;
class DxvkDevice;
class ResourceCache;
class CameraManager;
class OpacityMicromapManager;

// AccelManager is responsible for maintaining the acceleration structures (BLAS and TLAS)
class AccelManager : public CommonDeviceObject {
  class BlasBucket {
  public:
    std::vector<VkAccelerationStructureGeometryKHR> geometries {};
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges {};
    std::vector<RtInstance*> originalInstances {};
    std::vector<uint32_t> primitiveCounts {};
    std::vector<uint32_t> instanceBillboardIndices {};  // Billboard index within an instance's billboard array
    std::vector<uint32_t> indexOffsets {};              // Index offsets within geometry
    uint8_t instanceMask = 0;
    uint32_t instanceShaderBindingTableRecordOffset = 0;
    uint32_t customIndexFlags = 0;
    VkGeometryInstanceFlagsKHR instanceFlags = 0;
    bool usesUnorderedApproximations = false;
    uint32_t reorderedSurfacesOffset = UINT32_MAX;
    bool hasOmmInstances = false;
    bool hasSssInstances = false;

    // OMM buffers bound into this bucket's geometries (see tryBindOpacityMicromap).
    // createBlasBuffersAndInstances moves them onto the assigned BLAS when it builds or updates that BLAS,
    // so they stay alive for as long as the BLAS is, independent of the OMM manager's cache lifetime.
    std::vector<Rc<DxvkOpacityMicromap>> boundOmmBuffers;

    // The PooledBlas assigned to this bucket by createBlasBuffersAndInstances.
    // Stored here so the per-bucket cache can capture it after buildBlases.
    PooledBlas* assignedBlas = nullptr;

    // Tries to add a geometry instance to the bucket. The addition is successful if either:
    //   a) the bucket is empty,
    //   b) the instance has the same mask etc. as all other instances in the bucket.
    // The instance's transform is set on the bucket's copies of its geometries only.
    bool tryAddInstance(RtInstance* instance, VkDeviceAddress transformDeviceAddress);
  };

  // Key for O(1) bucket lookup in the merged-BLAS path.
  // Two instances can share a merged BLAS bucket iff they have identical keys.
  struct BlasBucketKey {
    uint32_t instanceShaderBindingTableRecordOffset = 0;
    uint32_t customIndexFlags = 0;
    VkGeometryInstanceFlagsKHR instanceFlags = 0;
    uint8_t instanceMask = 0;
    bool usesUnorderedApproximations = false;
    bool isSubsurface = false;
    bool isChanging = false;

    bool operator==(const BlasBucketKey& other) const {
      return instanceMask == other.instanceMask &&
             instanceShaderBindingTableRecordOffset == other.instanceShaderBindingTableRecordOffset &&
             customIndexFlags == other.customIndexFlags &&
             instanceFlags == other.instanceFlags &&
             usesUnorderedApproximations == other.usesUnorderedApproximations &&
             isSubsurface == other.isSubsurface &&
             isChanging == other.isChanging;
    }
  };

  struct BlasBucketKeyHash {
    size_t operator()(const BlasBucketKey& k) const {
      return static_cast<size_t>(hashStructByMemory<BlasBucketKey,
          &BlasBucketKey::instanceShaderBindingTableRecordOffset,
          &BlasBucketKey::customIndexFlags,
          &BlasBucketKey::instanceFlags,
          &BlasBucketKey::instanceMask,
          &BlasBucketKey::usesUnorderedApproximations,
          &BlasBucketKey::isSubsurface,
          &BlasBucketKey::isChanging>(k));
    }
  };

  // Key of a BLAS of a geometry alone.
  // The instances of a geometry share one such BLAS for each set of geometry flags, since a BLAS bakes them in.
  struct UniqueBlasKey {
    BlasEntry* blasEntry = nullptr;
    VkGeometryFlagsKHR geometryFlags = 0;
    uint32_t padding = 0;

    bool operator==(const UniqueBlasKey& other) const {
      return blasEntry == other.blasEntry && geometryFlags == other.geometryFlags;
    }
  };

  struct UniqueBlasKeyHash {
    size_t operator()(const UniqueBlasKey& k) const {
      return static_cast<size_t>(hashStructByMemory<UniqueBlasKey,
          &UniqueBlasKey::blasEntry,
          &UniqueBlasKey::geometryFlags,
          &UniqueBlasKey::padding>(k));
    }
  };

  struct UniqueBlasInstances {
    BlasEntry* blasEntry = nullptr;
    VkGeometryFlagsKHR geometryFlags = 0;
    std::vector<RtInstance*> instances;
  };

public:
  AccelManager(AccelManager const&) = delete;
  AccelManager& operator=(AccelManager const&) = delete;

  explicit AccelManager(DxvkDevice* device);

  // Static BLASes: a mesh that gets a BLAS of its own and whose vertices do not change gets one built once for trace speed and then compacted.
  // Skinned meshes do not get one, since they need BLAS updates when they animate.
  struct StaticBlasOptions {
    RTX_OPTION("rtx.staticBlas", bool, enable, true, "Builds the ray tracing data of unchanging meshes that get a BLAS of their own, such as replacement meshes, meshes with several instances, or meshes over rtx.maxPrimsInMergedBLAS triangles, only once, and stores it compactly. This lowers memory use and avoids stutters when such meshes come into view. Has no effect while rtx.forceMergeAllMeshes is on.");
    RTX_OPTION("rtx.staticBlas", uint32_t, minStaticFrames, 60, "The number of frames a mesh must go without changes to its vertices before it gets its own compact ray tracing data. A replacement mesh whose vertices have not changed since it was created skips this wait. Values below 1 count as 1.");
    RTX_OPTION("rtx.staticBlas", uint32_t, compactionBudgetMB, 32, "The maximum size in MB of the ray tracing data that one frame compacts, counting its size before compaction. The rest is compacted in later frames. Data larger than this limit is compacted alone in a frame. 0 removes the limit.");
  };

  struct DynamicBlasOptions {
    RTX_OPTION("rtx.dynamicBlas", bool, updateWithOpacityMicromap, true, "Refits animated meshes that use an opacity micromap, such as skinned characters with alpha-tested textures, instead of rebuilding their ray tracing data every frame. This lowers the GPU cost of animated meshes. Turn it off if it causes GPU crashes or missing alpha cutouts on animated meshes.");
  };

  // Returns true when a BLAS built with oldInfo can be updated in place with newInfo instead of rebuilt.
  static bool validateUpdateMode(const VkAccelerationStructureBuildGeometryInfoKHR& oldInfo, const VkAccelerationStructureBuildGeometryInfoKHR& newInfo);

  // Merged BLASes: geometry that changed recently is merged apart from static geometry.
  // A merged BLAS is rebuilt whenever any of its geometry changes, so mixing the two would rebuild the static geometry with every change.
  struct MergedBlasOptions {
    RTX_OPTION_ARGS("rtx.mergedBlas", uint32_t, separateChangingFrames, 30, "Geometry that changed within this many frames, or that moves this frame, goes into merged BLASes of its own, so that its changes do not rebuild the merged BLASes of static geometry. 0 merges them together.",
                    args.minValue = static_cast<uint32_t>(0));
    RTX_OPTION_ARGS("rtx.mergedBlas", uint32_t, newGeometryChangingFrames, 1, "Geometry not updated since it was created counts as changing for this many frames instead of rtx.mergedBlas.separateChangingFrames, so that a new view, such as one after a camera cut, does not stay in the changing merged BLASes. 0 uses rtx.mergedBlas.separateChangingFrames.",
                    args.minValue = static_cast<uint32_t>(0));
  };

  // Returns a GPU buffer containing the surface data for active instances
  const Rc<DxvkBuffer> getSurfaceBuffer() const { return m_surfaceBuffer; }

  const Rc<DxvkBuffer> getSurfaceMappingBuffer() const { return m_surfaceMappingBuffer; }

  // Returns a GPU buffer containing the eye data of eye surfaces, see Surface::eyeDataIndex
  const Rc<DxvkBuffer> getEyeDataBuffer() const { return m_eyeDataBuffer; }

  const Rc<DxvkBuffer> getCurrentFramePrimitiveIDPrefixSumBuffer() const {
    return m_primitiveIDPrefixSumBuffer;
  }

  const Rc<DxvkBuffer> getLastFramePrimitiveIDPrefixSumBuffer() const {
    return m_primitiveIDPrefixSumBufferLastFrame;
  }

  const Rc<DxvkBuffer> getBillboardsBuffer() const { return m_billboardsBuffer; }

  // Clear all instances currently tracked by manager
  void clear(DxvkContext* ctx);

  // Unbinds every context slot that still holds a resource released by clear().
  void releaseClearedBindings(DxvkContext& ctx);

  // Clean up instances which are deemed as no longer required
  void garbageCollection();

  // Moves a BLAS entry's dynamic BLAS into the pool, after tracking it for the frames in flight that may still trace it.
  // Call this before destroying the entry.
  void retireDynamicBlas(const Rc<DxvkContext>& ctx, BlasEntry& blasEntry);

  // Keeps the pooled BLASes and the ones compaction replaced alive until the context's command list completes.
  // Frames in flight can trace TLASes that reference them without tracking them.
  void trackBlases(const Rc<DxvkContext>& ctx);

  // Prepares instance buffers for rendering by the GPU
  void prepareSceneData(Rc<DxvkContext> ctx, class DxvkBarrierSet& execBarriers, InstanceManager& instanceManager);

  // Uploads instances' surface data to the GPU
  void uploadSurfaceData(Rc<DxvkContext> ctx);

  // Merges the RtInstance's into a set of BLAS. Some of the BLAS will contain multiple geometries/instances,
  // and some other BLAS will be dedicated to instances with static geometries.
  void mergeInstancesIntoBlas(Rc<DxvkContext> ctx, class DxvkBarrierSet& execBarriers,
                              const std::vector<TextureRef>& textures, const CameraManager& cameraManager, 
                              InstanceManager& instanceManager, OpacityMicromapManager* opacityMicromapManager);

  // Dispatches GPU compute culling for all PointInstancer batches recorded during
  // mergeInstancesIntoBlas. Must be called after prepareSceneData (placeholders uploaded)
  // and before buildTlas.
  void dispatchPointInstancerCulling(Rc<DxvkContext> ctx, const CameraManager& cameraManager);

  void buildTlas(Rc<DxvkContext> ctx);

  void dumpCrashState(const char* reason) const { m_gpuCrashRecorder.dump(reason); }

  // Returns the number of live BLAS objects
  static uint32_t getBlasCount();

  // Returns the sizes of a first BLAS build over one triangle geometry, with the build flags it gets as a mesh with a BLAS of its own:
  // those of a static BLAS, or of an updatable one for skinned geometry.
  VkAccelerationStructureBuildSizesInfoKHR getFirstBuildSizes(uint32_t vertexCount, uint32_t triangleCount, bool skinned) const;

  // The video memory that compaction will still release: the BLASes of the last processed scene that wait for compaction,
  // and the originals that compaction replaced while earlier frames may still trace them. It comes back down as compaction runs.
  size_t getUncompactedBlasBytes() const;

  uint32_t getSurfaceCount() const { return m_reorderedSurfaces.size(); }
  const std::vector<RtInstance*>& getOrderedInstances() const { return m_reorderedSurfaces; }
  const std::vector<PointInstancerBatch>& getPointInstancerBatches() const { return m_pointInstancerBatches; }

  // Returns true if the last mergeInstancesIntoBlas call took the fast-skip
  // path (scene generation unchanged).  When true, m_reorderedSurfaces and
  // all BLAS/surface data are identical to the previous frame, so callers
  // can skip redundant GPU uploads (e.g. surface materials).
  bool wasSceneUnchangedThisFrame() const { return m_sceneUnchangedThisFrame; }

  void removeInstanceFromBucketCache(RtInstance* instance);
  void invalidateOpacityMicromapBindings() { m_ommBindPending = true; }

private:
  struct SurfaceInfo {
    uint32_t surfaceMaterialIndex;
    Vector3 worldPosition;
  };

  // Persistent containers to reduce frame to frame reallocations in ::buildParticleSurfaceMapping()
  struct {
    std::vector<AccelManager::SurfaceInfo> surfaceInfoLists[2];   // Two containers for subsequent frames, ping-pong framed to frame
    uint32_t currIndex = 0;
    uint32_t prevIndex = 1;
  } buildParticleSurfaceMappingFuncState;

  // An eye projection as uploaded, with the transform its instance had in that upload.
  struct UploadedEye {
    RtEyeParams params;
    Matrix4 objectToWorld;
  };

  // Persistent containers to reduce frame to frame reallocations in ::uploadSurfaceData()
  struct {
    std::vector<unsigned char> surfacesGPUData;
    std::vector<uint32_t> surfaceIndexMapping;
    std::vector<EyeData> eyeData;
    // The eye projections uploaded this frame and in the previous frame, keyed by RtInstance::getCacheIdentity().
    // The uploaded projection already carries the view-model correction and portal teleports of its instance.
    std::unordered_map<uint64_t, UploadedEye> uploadedEyes;
    std::unordered_map<uint64_t, UploadedEye> previousFrameUploadedEyes;
    uint32_t uploadedEyesFrame = kInvalidFrameIndex;
    uint32_t previousFrameSurfaceCount = 0; // Tracks last frame's surface count for mapping coverage
  } uploadSurfaceDataFuncState;

  void buildBlases(Rc<DxvkContext> ctx, DxvkBarrierSet& execBarriers,
                   const CameraManager& cameraManager, OpacityMicromapManager* opacityMicromapManager, const InstanceManager& instanceManager,
                   const std::vector<TextureRef>& textures, const std::vector<RtInstance*>& instances,
                   const std::vector<std::unique_ptr<BlasBucket>>& blasBuckets, 
                   std::vector<VkAccelerationStructureBuildGeometryInfoKHR>& blasToBuild,
                   std::vector<VkAccelerationStructureBuildRangeInfoKHR*>& blasRangesToBuild,
                   const std::vector<VkTransformMatrixKHR>& instanceTransforms,
                   size_t& currentScratchOffset);
  
  void addBlas(RtInstance* instance, const PooledBlas& blas, const Matrix4* instanceToObject);
  void addPointInstancerBlas(RtInstance* rtInstance, const PooledBlas& blas);

  void createBlasBuffersAndInstances(Rc<DxvkContext> ctx, 
                                     const std::vector<std::unique_ptr<BlasBucket>>& blasBuckets,
                                     std::vector<VkAccelerationStructureBuildGeometryInfoKHR>& blasToBuild,
                                     std::vector<VkAccelerationStructureBuildRangeInfoKHR*>& blasRangesToBuild,
                                     size_t& currentScratchOffset);
  template<Tlas::Type type>
  void internalBuildTlas(Rc<DxvkContext> ctx, size_t& totalScratchSize);

  void buildParticleSurfaceMapping(std::vector<uint32_t>& surfaceIndexMapping);

  std::vector<RtInstance*> m_reorderedSurfaces;
  std::vector<uint32_t> m_reorderedSurfacesFirstIndexOffset;
  std::vector<uint32_t> m_reorderedSurfacesPrimitiveIDPrefixSum;              // Exclusive prefix sum for this frame's surface primitive count array
  std::vector<uint32_t> m_reorderedSurfacesPrimitiveIDPrefixSumLastFrame;     // Exclusive prefix sum for last frame's surface primitive count array
  std::vector<VkAccelerationStructureInstanceKHR> m_mergedInstances[Tlas::Count];
  std::vector<Rc<PooledBlas>> m_blasPool;

  // GPU-driven PointInstancer culling batches, recorded per frame in mergeInstancesIntoBlas
  std::vector<PointInstancerBatch> m_pointInstancerBatches;

  // Number of VkAccelerationStructureInstanceKHR slots reserved for PointInstancer
  // instances in each TLAS type.  These slots are NOT stored in m_mergedInstances —
  // the GPU culling shader fills them directly in the instance buffer.
  uint32_t m_pointInstancerSlotsPerType[Tlas::Count] = {};

  // --- Incremental BLAS build caching ---
  // Scene generation from InstanceManager when the BLAS was last built.
  uint64_t m_lastProcessedGeneration = UINT64_MAX;
  bool m_sceneUnchangedThisFrame = false;
  // Set when newly built OMMs need to be bound to BLASes.  Forces all buckets
  // dirty on the next incremental rebuild so tryBindOpacityMicromap runs.
  bool m_ommBindPending = false;

  // Resources released by clear() that are kept until releaseClearedBindings() unbinds them from the context.
  std::vector<Rc<DxvkBuffer>> m_clearedBuffers;
  std::vector<Rc<DxvkAccelStructure>> m_clearedAccelStructures;

  // Number of non-billboard entries in m_mergedInstances per TLAS type.
  // prepareSceneData() truncates to this baseline before appending fresh billboard instances.
  uint32_t m_mergedInstancesBaselineCount[Tlas::Count] = {};

  // Tracks all dynamic BLAS references from the last full build so they can be
  // touched during the cached (skip) path to prevent GC from collecting them.
  std::vector<Rc<PooledBlas>> m_activeDynamicBlases;

  // --- Dynamics-only rebuild cached state ---
  // Per-bucket cache from the last build.  Each entry corresponds to one merged
  // BLAS bucket and stores all the data needed to restore its portion of
  // m_reorderedSurfaces and m_mergedInstances without re-running the bucket pipeline.
  struct CachedBucketState {
    // The instances that contributed geometry to this bucket (for dirty checking)
    std::vector<RtInstance*> instances;
    std::vector<uint64_t> instanceCacheIdentities;
    // Surface data for m_reorderedSurfaces
    std::vector<RtInstance*> surfaces;
    std::vector<uint32_t> indexOffsets;
    // The PooledBlas assigned to this bucket (kept alive via Rc)
    Rc<PooledBlas> assignedBlas;
    // TLAS instance template (surface offset must be adjusted each frame)
    VkAccelerationStructureInstanceKHR tlasInstance {};
    // Which TLAS type(s) this bucket was emitted to
    bool isUnordered = false;
    bool hasSssInstances = false;
  };
  std::vector<CachedBucketState> m_cachedBuckets;

  // Maps a merged instance pointer to its bucket index in m_cachedBuckets.
  // Allows O(1) "is this instance in a clean bucket?" check in the main loop.
  std::unordered_map<RtInstance*, uint32_t> m_instanceBucketIndex;

  // Set of BlasEntry* that went to the dynamic path on the last full rebuild.
  // Used for quick O(1) per-instance classification on the dynamics-only path.
  std::unordered_set<BlasEntry*> m_cachedDynamicBlasEntries;

  // Scratch containers for collecting dynamic BLAS groups during mergeInstancesIntoBlas().
  // The map is lookup-only; the vector preserves first-seen emission order.
  std::vector<UniqueBlasInstances> m_uniqueDynamicBlas;
  uint32_t m_uniqueDynamicBlasCount = 0;
  std::unordered_map<UniqueBlasKey, uint32_t, UniqueBlasKeyHash> m_uniqueDynamicBlasIndex;

  void resetUniqueDynamicBlasGroups();

  // Moves a BLAS into the pool, after tracking it for the frames in flight that may still trace it.
  void retireBlas(const Rc<DxvkContext>& ctx, Rc<PooledBlas>&& blas);
  // Retires the BLASes of the entry's geometry flags that no instance used in this frame's scene pass.
  void retireUnusedDynamicBlases(const Rc<DxvkContext>& ctx, BlasEntry& blasEntry, uint32_t currentFrame);

  // Returns whether the routing loop in mergeInstancesIntoBlas gives the instance's geometry a BLAS of its own, leaving static BLASes aside.
  bool requestsOwnBlas(const RtInstance& instance, const BlasEntry& blasEntry) const;
  // Decides BlasEntry::staticBlas for the geometries of the instances that mergeInstancesIntoBlas routes.
  // Returns whether any decision changed.
  bool decideStaticBlasRouting(const std::vector<RtInstance*>& instances, uint32_t currentFrame);
  // Returns whether the geometry gets a static BLAS in this scene pass.
  // A decision from an earlier pass is stale, so a pass that skips deciding leaves every geometry without one.
  bool isStaticBlas(const BlasEntry& blasEntry) const { return blasEntry.staticBlas && blasEntry.staticBlasPass == m_scenePass; }
  // Counts the scene passes, so that decideStaticBlasRouting can tell a geometry's first instance in a pass.
  // The GPU crash recorder keys its scene snapshot with it, since a pass can change BLASes without a scene change.
  uint32_t m_scenePass = 0;
  // Holds the geometries decideStaticBlasRouting visited in this pass, with their decision from the previous pass.
  std::vector<std::pair<BlasEntry*, bool>> m_routedBlasEntries;
  // Holds the frame when the next geometry has gone unchanged long enough for a static BLAS.
  // Going unchanged does not change the scene, so mergeInstancesIntoBlas forces a scene pass at that frame.
  uint32_t m_nextStaticBlasFrame = kInvalidFrameIndex;
  // Holds the static BLAS options of the last scene pass, and the merging options that decide which meshes get a BLAS of their own, so that changing one forces a pass.
  std::tuple<bool, uint32_t, uint32_t, bool, uint32_t> m_staticBlasSettings;

  Rc<DxvkBuffer> m_vkInstanceBuffer; // Note: Holds Vulkan AS Instances, not RtInstances
  Rc<DxvkBuffer> m_surfaceBuffer;
  Rc<DxvkBuffer> m_surfaceMappingBuffer;
  Rc<DxvkBuffer> m_eyeDataBuffer;
  Rc<DxvkBuffer> m_transformBuffer;
  Rc<DxvkBuffer> m_primitiveIDPrefixSumBuffer;
  Rc<DxvkBuffer> m_primitiveIDPrefixSumBufferLastFrame;

  int getCurrentFramePrimitiveIDPrefixSumBufferID() const;

  Rc<PooledBlas> m_intersectionBlas;
  Rc<DxvkBuffer> m_aabbBuffer;
  Rc<DxvkBuffer> m_billboardsBuffer;
  void createAndBuildIntersectionBlas(Rc<DxvkContext> ctx, class DxvkBarrierSet& execBarriers);
  
  Rc<DxvkBuffer> getScratchMemory(const size_t requiredScratchAllocSize);
  // Releases this frame's BLAS, TLAS and opacity micromap build scratch so the rest of the frame can reuse it.
  void releaseScratchMemory(Rc<DxvkContext> ctx);
  Rc<PooledBlas> createPooledBlas(size_t bufferSize, const char* name) const;

  // Holds one frame's compacted-size queries. The command list tracks it, so the pool lives until the GPU writes it.
  struct BlasCompactionQueries : public DxvkResource {
    Rc<vk::DeviceFn> vkd;
    VkQueryPool pool = VK_NULL_HANDLE;
    uint32_t frame = 0;
    std::vector<Rc<PooledBlas>> blases;
    ~BlasCompactionQueries() { vkd->vkDestroyQueryPool(vkd->device(), pool, nullptr); }
  };
  std::vector<Rc<PooledBlas>> m_compactionWrites;              // Holds this frame's builds for compaction until buildTlas queries their sizes.
  std::vector<Rc<BlasCompactionQueries>> m_compactionQueries;  // Holds earlier frames' queries until their command lists finish.
  std::vector<std::pair<Rc<DxvkAccelStructure>, uint32_t>> m_retiredBlas;  // Holds the originals of compacted BLASes, with the frame of the copy.
  size_t m_uncompactedBlasBytes = 0;  // The BLASes of the last processed scene that wait for compaction, see getUncompactedBlasBytes
  void onBlasBuild(PooledBlas& blas, VkBuildAccelerationStructureFlagsKHR flags);
  void queryCompactedSizes(Rc<DxvkContext> ctx);
  bool compactBlas(Rc<DxvkContext> ctx, PooledBlas& blas, size_t& copiedBytes);

  // The recorder currently lives here because it only captures acceleration
  // structure state. Move it higher if crash recording expands beyond AS data.
  RtxGpuCrashRecorder m_gpuCrashRecorder;
  VkDeviceSize m_scratchAlignment;
  Rc<DxvkBuffer> m_scratchBuffer;
};

}  // namespace dxvk

