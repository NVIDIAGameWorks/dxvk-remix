/*
* Copyright (c) 2021-2026, NVIDIA CORPORATION. All rights reserved.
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
#include <optional>
#include <vector>
#include <set>
#include <unordered_set>
#include <unordered_map>
#include <variant>

#include "../dxvk_buffer.h"
#include "../dxvk_image.h"
#include "../dxvk_staging.h"
#include "../dxvk_bind_mask.h"
#include "../util/util_hashtable.h"

#include "rtx_globals.h"
#include "rtx_gpu_resident_scene.h"
#include "rtx_retained_buffer_table.h"
#include "rtx_types.h"
#include "rtx_common_object.h"
#include "rtx_camera_manager.h"
#include "rtx_draw_call_cache.h"
#include "rtx_draw_call_tracker.h"
#include "rtx_sparse_unique_cache.h"
#include "rtx_light_manager.h"
#include "rtx_instance_manager.h"
#include "rtx_accel_manager.h"
#include "rtx_blas_build_budget.h"
#include "rtx_ray_portal_manager.h"
#include "rtx_bindless_resource_manager.h"
#include "rtx_objectpicking.h"
#include "rtx_mod_manager.h"
#include "graph/rtx_graph_manager.h"
#include "rtx_particle_system.h"
#include "rtx_visible_set_exporter.h"
#include <d3d9types.h>

namespace dxvk 
{
class DxvkContext;
class DxvkDevice;
struct AssetReplacement;
struct AssetReplacer;
class OpacityMicromapManager;
class TerrainBaker;
class RtxSkyCompositor;

// The resource cache can be *searched* by other users
class ResourceCache {
public:
  bool find(const RtSurfaceMaterial& surf, uint32_t& outIdx) const { return m_surfaceMaterialCache.find(surf, outIdx); }
  const RtSurfaceMaterial& get(const uint32_t index) const { return m_surfaceMaterialCache.getObjectTable()[index]; }

protected:
  RetainedBufferTable<RaytraceBuffer> m_bufferCache;

  struct SurfaceMaterialHashFn {
    size_t operator() (const RtSurfaceMaterial& mat) const {
      return (size_t)mat.getHash();
    }
  };
  SparseUniqueCache<RtSurfaceMaterial, SurfaceMaterialHashFn> m_surfaceMaterialCache;
  SparseUniqueCache<RtSurfaceMaterial, SurfaceMaterialHashFn> m_surfaceMaterialExtensionCache;
  fast_unordered_cache<uint32_t> m_preCreationSurfaceMaterialMap;

  struct VolumeMaterialHashFn {
    size_t operator() (const RtVolumeMaterial& mat) const {
      return (size_t)mat.getHash();
    }
  };
  SparseUniqueCache<RtVolumeMaterial, VolumeMaterialHashFn> m_volumeMaterialCache;

  struct SamplerHashFn {
    size_t operator() (const Rc<DxvkSampler>& sampler) const {
      return (size_t) sampler->hash();
    }
  };

  struct SamplerKeyEqual {
    bool operator()(const Rc<DxvkSampler>& lhs, const Rc<DxvkSampler>& rhs) const {
      return lhs->info() == rhs->info();
    }
  };

  SparseUniqueCache<Rc<DxvkSampler>, SamplerHashFn, SamplerKeyEqual> m_samplerCache;
};

struct ExternalDrawState {
  DrawCallState drawCall {};
  remixapi_MeshHandle mesh {};
  CameraType::Enum cameraType {};
  CategoryFlags categories {};
  bool doubleSided {};
  std::optional<RtxParticleSystemDesc> optionalParticleDesc {};
  std::vector<Matrix4> gpuInstancingTransforms {};

  // Draw-instance identity for ReplacementInstance lookup. Excludes per-frame camera matrices
  // (worldToView / viewToProjection / objectToView) filled in submitExternalDraw after hashing.
  XXH64_hash_t computeExternalDrawIdentityHash() const;
};

// Scene manager is a super manager, it's the interface between rendering and world state
// along with managing the operation of other caches, scene manager also manages the cache
// directly for "SceneObject"'s - which are "unique meshes/geometry", which map 1-to-1 with
// BLAS entries in raytracing terminology.
class SceneManager : public CommonDeviceObject, public ResourceCache {
public:
  RTX_OPTION("rtx", bool, gpuResidentScene, false,
             "Experimental. Keeps Remix API materials, meshes and instances resident on the GPU and uploads only what changed each frame.\n"
             "D3D9 geometry is not ray traced while it is enabled, so it is meant for applications that render only through the Remix API.\n"
             "Requires an application restart to change. See documentation/GpuResidentScene.md.");
  RTX_OPTION_ARGS("rtx", uint32_t, gpuResidentSceneMaxSurfaceCount, 65535,
                  "Number of instance surface slots that the GPU-resident scene allocates up front. Each instance takes one slot for every surface of its mesh.\n"
                  "Each slot takes roughly 460 bytes of GPU memory and about twice that in system memory, whether it is used or not.\n"
                  "Requires an application restart to change. See documentation/GpuResidentScene.md.",
                  args.minValue = 1, args.maxValue = 2097151);
  RTX_OPTION_ARGS("rtx", uint32_t, gpuResidentSceneMaxMaterialCount, 65535,
                  "Number of material slots that the GPU-resident scene allocates up front.\n"
                  "Each slot takes 128 bytes of GPU memory and more than that in system memory, whether it is used or not.\n"
                  "Requires an application restart to change. See documentation/GpuResidentScene.md.",
                  args.minValue = 1, args.maxValue = 2097151);

  SceneManager(SceneManager const&) = delete;
  SceneManager& operator=(SceneManager const&) = delete;

  explicit SceneManager(DxvkDevice* device);
  ~SceneManager();

  void initialize(Rc<DxvkContext> ctx);
  void logStatistics();

  void onDestroy();

  // Returns nullptr unless rtx.gpuResidentScene was enabled when the scene manager was created.
  GpuResidentScene* tryGpuResidentScene() { return m_gpuResidentScene.get(); }

  // Remix API geometry and materials of the GPU-resident scene live outside the per-frame caches.
  bool prepareRemixApiGeometry(DxvkContext* ctx, RasterGeometry&& input, RaytraceGeometry& output);
  void releaseRemixApiGeometry(RaytraceGeometry& geometry);
  RtSurfaceMaterial createRemixApiSurfaceMaterial(const MaterialData& material,
                                                  uint32_t subsurfaceMaterialIndex,
                                                  std::optional<RtSubsurfaceMaterial>& subsurfaceMaterial);

  void submitDrawState(Rc<DxvkContext> ctx, const DrawCallState& input, const MaterialData* overrideMaterialData);
  void submitExternalDraw(const Rc<DxvkContext>& ctx, std::unique_ptr<ExternalDrawState> state);
  void setStartInMediumMaterial(const MaterialData& translucentMaterial);
  void clearStartInMediumMaterial();

  // Remove an externally created mesh and all associated replacement instances.
  // Note: this is only safe to call from the dxvk-cs thread.
  // When the last external mesh goes away, tears the scene down and releases unused
  // DXVK chunks (see REMIX-5845) because an API client may never present again.
  void destroyExternalMesh(const Rc<DxvkContext>& ctx, remixapi_MeshHandle handle);
  
  void setExternalStartInMediumMaterial(const MaterialData& translucentMaterial);
  void clearExternalStartInMediumMaterial();
  
  bool hasAnyMods() const;
  std::vector<Mod::State> getReplacementStates() const;

  RtxGlobals& getGlobals() { return m_globals; }

  Rc<DxvkBuffer> getSurfaceMaterialBuffer() const;
  Rc<DxvkBuffer> getSurfaceMaterialExtensionBuffer() const;
  Rc<DxvkBuffer> getVolumeMaterialBuffer() const;
  Rc<DxvkBuffer> getSurfaceBuffer() const;
  Rc<DxvkBuffer> getSurfaceMappingBuffer() const;
  Rc<DxvkBuffer> getEyeDataBuffer() const;
  Rc<DxvkBuffer> getCurrentFramePrimitiveIDPrefixSumBuffer() const;
  Rc<DxvkBuffer> getLastFramePrimitiveIDPrefixSumBuffer() const;
  Rc<DxvkBuffer> getBillboardsBuffer() const;
  uint32_t getSurfaceCount() const;
  bool hasRenderableScene() const;
  bool isPreviousFrameSceneAvailable() const;

  const std::vector<Rc<DxvkSampler>>& getSamplerTable() const { return m_samplerCache.getObjectTable(); }
  const std::vector<RaytraceBuffer>& getBufferTable() const { return m_bufferCache.getObjectTable(); }
  const std::vector<RtInstance*>& getInstanceTable() const { return m_instanceManager.getInstanceTable(); }
  
  const InstanceManager& getInstanceManager() const { return m_instanceManager; }
  const AccelManager& getAccelManager() const { return m_accelManager; }
  const BlasBuildBudget& getBlasBuildBudget() const { return m_blasBuildBudget; }
  const LightManager& getLightManager() const { return m_lightManager; }
  const GraphManager& getGraphManager() const { return m_graphManager; }
  const RayPortalManager& getRayPortalManager() const { return m_rayPortalManager; }
  const BindlessResourceManager& getBindlessResourceManager() const { return m_bindlessResourceManager; }
  OpacityMicromapManager* getOpacityMicromapManager() const { return m_opacityMicromapManager.get(); }
  LightManager& getLightManager() { return m_lightManager; }
  GraphManager& getGraphManager() { return m_graphManager; }
  std::unique_ptr<AssetReplacer>& getAssetReplacer() { return m_pReplacer; }
  TerrainBaker& getTerrainBaker() { return *m_terrainBaker.get(); }
  RtxSkyCompositor& getSkyCompositor() { return *m_skyCompositor; }

  // Scene utility functions
  void invalidateOpacityMicromapBindings() {
    m_accelManager.invalidateOpacityMicromapBindings();
    m_instanceManager.notifySceneChanged();
  }

  static Vector3 getSceneUp();
  static Vector3 getSceneForward();
  static Vector3 calculateSceneRight();

  // Reswizzles input vector to an output that has xy coordinates on scene's horizontal axes and z coordinate to be on the scene's vertical axis
  static Vector3 worldToSceneOrientedVector(const Vector3& worldVector); 

  static Vector3 sceneToWorldOrientedVector(const Vector3& sceneVector);

  void addLight(const D3DLIGHT9& light);

  const CameraManager& getCameraManager() const { return m_cameraManager; }
  CameraManager& getCameraManager() { return m_cameraManager; }
  const RtCamera& getCamera() const { return m_cameraManager.getMainCamera(); }
  RtCamera& getCamera() { return m_cameraManager.getMainCamera(); }

  const FogState& getFogState() const { return m_fog; }
  FogState& getFogState() { return m_fog; }
  const fast_unordered_cache<FogState>& getFogStates() const { return m_fogStates; }

  uint32_t getStartInMediumMaterialIndex() const;
  // Returns the index into the surface materials of the water that sludge opens into, see RtxWaterSim::Sludge.
  // Returns SURFACE_INDEX_INVALID while sludge is off.
  uint32_t getSludgeWaterMaterialIndex() const { return m_sludgeWaterMaterialIndex; }
  
  uint32_t getActivePOMCount() const;

  float getTotalMipBias();
  float getCalculatedUpscalingMipBias();

  // ISceneManager but not really
  void clear(Rc<DxvkContext> ctx, bool needWfi);
  // Requests a clear from an option callback.
  // The ending frame is not submitted yet and still uses the scene, so the clear has to flush it first.
  void requestClear();
  // Clears the scene after flushing the context and waiting for the GPU, if a clear was requested.
  // The context may be null only before anything has been rendered, and then the clear does not wait.
  void clearIfRequested(const Rc<DxvkContext>& ctx);
  // Unbinds the resources released by a clear() that had no context, such as the one during initialization.
  void releaseClearedBindings(DxvkContext& ctx) { m_accelManager.releaseClearedBindings(ctx); }
  // Clears only the ReplacementInstances whose buckets changed; unchanged RIs keep their
  // RtInstances, RtLights and graphs. Every consumer owns what it points at, so nothing
  // global needs clearing.
  void invalidateChangedReplacements(const AssetChanges& changes);
  void garbageCollection(const Rc<DxvkContext>& ctx);
  // Creates the GPU-resident scene's dirty materials, which must happen before the frame's texture upload.
  void prepareSceneResources();
  void prepareSceneData(Rc<RtxContext> ctx, class DxvkBarrierSet& execBarriers);

  void onFrameEnd(Rc<DxvkContext> ctx, bool raytracedThisFrame);

  // GameCapturer
  void triggerUsdCapture() const;
  bool isGameCapturerIdle() const;

  using SamplerIndex = uint32_t;

  void trackTexture(const TextureRef& inputTexture,
                    uint32_t& textureIndex,
                    bool hasTexcoords,
                    bool withFeedback = true,
                    uint16_t* inout_samplerFeedbackStamp = nullptr);
  [[nodiscard]] SamplerIndex trackSampler(Rc<DxvkSampler> sampler);

  std::optional<XXH64_hash_t> findLegacyTextureHashByObjectPickingValue(uint32_t objectPickingValue);
  std::vector<ObjectPickingValue> gatherObjectPickingValuesByTextureHash(XXH64_hash_t texHash);

  // Replacement material hash tracking
  void trackReplacementMaterialHash(XXH64_hash_t materialHash);
  bool isReplacementMaterialHashUsedThisFrame(XXH64_hash_t materialHash) const;
  uint32_t getReplacementMaterialHashUsageCount(XXH64_hash_t materialHash) const;
  void clearFrameReplacementMaterialHashes();

  // Mesh hash tracking
  void trackMeshHash(XXH64_hash_t meshHash);
  bool isMeshHashUsedThisFrame(XXH64_hash_t meshHash) const;
  uint32_t getMeshHashUsageCount(XXH64_hash_t meshHash) const;
  void clearFrameMeshHashes();

  Rc<DxvkSampler> patchSampler( const VkFilter filterMode,
                                const VkSamplerAddressMode addressModeU,
                                const VkSamplerAddressMode addressModeV,
                                const VkSamplerAddressMode addressModeW,
                                const VkClearColorValue borderColor);

  void requestTextureVramFree();
  void requestVramCompaction();
  void manageTextureVram();

  bool isThinOpaqueMaterialExist() const;
  bool isSssMaterialExist() const;

  bool isAntiCullingSupported() const { return m_isAntiCullingSupported; }

private:
  enum class ObjectCacheState
  {
    kUpdateInstance = 0,
    kUpdateBVH = 1,
    KBuildBVH = 2,
    kInvalid = -1
  };
  // Handles conversion of geometry data coming from a draw call, to the data used by the raytracing backend
  template<bool isNew>
  ObjectCacheState processGeometryInfo(Rc<DxvkContext> ctx, const DrawCallState& drawCallState, BlasEntry* pBlas);

  // Consumes a draw call state and updates the scene state accordingly
  RtInstance* processDrawCallState(const Rc<DxvkContext>& ctx, 
                                   const DrawCallState& blasInput, 
                                   const MaterialData& materialData,
                                   ReplacementInstance& replacementInstance,
                                   RtInstance* existingInstance = nullptr,
                                   const RtxParticleSystemDesc* pParticleSystemDesc = nullptr);

  // With cacheResult false, the material bypasses the per-frame surface material cache.
  // A non-null pOutSubsurfaceMaterial receives the subsurface material instead of the extension cache,
  // and the returned material refers to it through subsurfaceMaterialIndexOverride.
  // With hasTexcoordsOverride, textures are tracked even when the draw call has no texture coordinates.
  RtSurfaceMaterial createSurfaceMaterial(const MaterialData& renderMaterialData,
                                          const DrawCallState& drawCallState,
                                          uint32_t* out_indexInCache = nullptr,
                                          bool cacheResult = true,
                                          bool hasTexcoordsOverride = false,
                                          uint32_t subsurfaceMaterialIndexOverride = SURFACE_INDEX_INVALID,
                                          std::optional<RtSubsurfaceMaterial>* pOutSubsurfaceMaterial = nullptr);

  // Retain / release all resources associated with the surface material at the given cache index:
  // texture ref counts (via RtxTextureManager) and scene-wide feature counts (POM, SSS, thin-opaque).
  // Called when an instance's bound material changes or the instance is destroyed.
  void retainSurfaceMaterial(uint32_t matIdx);
  void releaseSurfaceMaterial(uint32_t matIdx);

  RtTranslucentSurfaceMaterial createTranslucentSurfaceMaterial(const TranslucentMaterialData& translucentMaterialData,
                                                                uint32_t samplerIndex,
                                                                bool hasTexcoords);
  Rc<DxvkSampler> getOrCreateExternalSampler();

  // Acquire/update stable buffer-cache slots for all geometry buffers in geo.
  // Called on the dynamic path (KBuildBVH / kUpdateBVH / kUpdateInstance) only.
  void updateBufferCache(BlasEntry* pBlas);

  // Propagate the BLAS's current geometry buffer indices/strides/formats to all
  // currently-linked instances.
  void syncLinkedInstances(BlasEntry* pBlas);

  // Release all buffer-cache slots held by geo. Called when a BlasEntry is GC'd.
  void unregisterGeometryBuffers(RaytraceGeometry& geo);

  // Release every BlasEntry's buffer slots and assert the active count reaches zero.
  // Called from clear() to detect registration/release imbalances before wiping the table.
  void verifyAndReleaseBufferCache();

  // Called whenever a new BLAS scene object is added to the cache
  ObjectCacheState onSceneObjectAdded(Rc<DxvkContext> ctx, const DrawCallState& drawCallState, BlasEntry* pBlas);
  // Called whenever a BLAS scene object is updated
  ObjectCacheState onSceneObjectUpdated(Rc<DxvkContext> ctx, const DrawCallState& drawCallState, BlasEntry* pBlas);
  // Called whenever a new instance has been added to the database
  void onInstanceAdded(RtInstance& instance);
  // Called whenever instance metadata is updated
  void onInstanceUpdated(RtInstance& instance, const DrawCallState& drawCall, const MaterialData* material, const bool hasTransformChanged, const bool hasVerticesdChanged, const bool isFirstUpdateThisFrame);
  // Called whenever an instance has been removed from the database
  void onInstanceDestroyed(RtInstance& instance);

  void drawReplacements(Rc<DxvkContext> ctx, const DrawCallState* input, const std::shared_ptr<const ReplacementBucket>& pReplacements, MaterialData& renderMaterialData, ReplacementInstance* replacementInstance);

  // The material that drawReplacements gives a replacement mesh, or nullptr if it keeps the one the previous meshes drew with.
  static const MaterialData* getReplacementMeshMaterial(const AssetReplacement& replacement);

  // Records with the BLAS build budget that the replacement geometry an instance draws has a BLAS in this frame.
  void markReplacementGeometryResident(RtInstance& instance);

  // Build the per-replacement DrawCallState used by both the dynamic (drawReplacements) and
  // preserve (syncPreservedReplacementMeshesState) paths so they always feed the same input
  // into the BlasEntry / processDrawCallState. Returns std::nullopt for replacement types
  // that don't drive a mesh draw (lights, graphs).
  // Static member so the friendship of SceneManager with DrawCallState carries through.
  static std::optional<DrawCallState> buildReplacementMeshDrawCallState(
      const DrawCallState& input,
      const AssetReplacement& replacement);

  // A drawn replacement registers its host VB and a BLAS build/refit acquires the VRAM copy of it.
  // Cached draw state keeps the host geometry, so AssetReplacements::garbageCollect() can demote the replacement.
  void registerReplacement(const DrawCallState& state, const std::shared_ptr<MeshReplacement>& replacement);
  // Returns the geometry with its vertex attributes in device local memory.
  // Returns nullptr when the draw is not a registered replacement or its promotion fails.
  std::shared_ptr<const RasterGeometry> promoteReplacement(const Rc<DxvkContext>& ctx, const DrawCallState& state);
  // Keyed by the replacement's geometry, which the replacement draw call state points at.
  // Cleared at the end of every frame.
  std::unordered_map<const RasterGeometry*, std::shared_ptr<MeshReplacement>> m_geo2replacement;

  // Minimal per-frame work for the preserve path (unchanged / anti-culled draws).
  // When pInput is set (preserve replacement draw path), also runs the ray-portal refresh
  // via processRayPortalData on the cached RtSurfaceMaterial.
  void preserveInstance(
      RtInstance& instance,
      const DrawCallState* pInput = nullptr);

  // Lights and graph prims for mesh replacements (drawReplacements / dynamic path).
  void processReplacementLights(const DrawCallState* input, const ReplacementBucket* pReplacements, ReplacementInstance* replacementInstance);
  void processReplacementGraphs(Rc<DxvkContext> ctx, const DrawCallState* input, const ReplacementBucket* pReplacements, ReplacementInstance* replacementInstance);

  // Preserve path: minimal work to keep replacement meshes, lights, and graphs alive (buffer cache, textures, light touch, bbox).
  void preserveReplacementInstance(
      Rc<DxvkContext> ctx,
      const DrawCallState& input,
      const std::shared_ptr<const ReplacementBucket>& pReplacements,
      ReplacementInstance* replacementInstance);

  void trackObjectPickingMeta(const DrawCallState& drawCallState, ObjectPickingValue objectPickingValue);

  // Refreshes BlasEntry::input and per-instance draw state on the preserve path (matches drawReplacements'
  // DrawCallState wiring).
  void syncPreservedReplacementMeshesState(
      const DrawCallState& input,
      const ReplacementBucket* pReplacements,
      ReplacementInstance* replacementInstance);

  void createEffectLight(Rc<DxvkContext> ctx, const DrawCallState& input, const RtInstance* instance);

  // Print all RtInstances for debugging
  void printAllRtInstances();
  
  MaterialData determineMaterialData(const MaterialData* overrideMaterialData, const DrawCallState& input);
  
  const uint32_t kInvalidMaterialCacheIndex = UINT32_MAX;
  bool m_enqueueDelayedClear = false;
  bool m_previousFrameSceneAvailable = false;

  RtxGlobals m_globals;

  // Hash/Cache's
  InstanceManager m_instanceManager;
  AccelManager m_accelManager;
  BlasBuildBudget m_blasBuildBudget {};
  LightManager m_lightManager;
  GraphManager m_graphManager;
  RayPortalManager m_rayPortalManager;
  BindlessResourceManager m_bindlessResourceManager;
  std::unique_ptr<OpacityMicromapManager> m_opacityMicromapManager;

  DrawCallCache m_drawCallCache;

  CameraManager m_cameraManager;

  VisibleSetExporter m_visibleSetExporter;

  std::unique_ptr<AssetReplacer> m_pReplacer;

  std::unique_ptr<TerrainBaker> m_terrainBaker;
  std::unique_ptr<RtxSkyCompositor> m_skyCompositor;

  std::unique_ptr<GpuResidentScene> m_gpuResidentScene;

  FogState m_fog;
  fast_unordered_cache<FogState> m_fogStates;
  std::mutex m_startInMediumMaterialMutex;
  std::optional<MaterialData> m_pendingStartInMediumMaterial;
  bool m_pendingClearStartInMediumMaterial = false;
  std::optional<MaterialData> m_persistentStartInMediumMaterial;
  uint32_t m_startInMediumMaterialIndex = SURFACE_INDEX_INVALID;
  uint32_t m_fogStartInMediumMaterialIndex_inCache = kInvalidMaterialCacheIndex;
  uint32_t m_externalStartInMediumMaterialIndex_inCache = kInvalidMaterialCacheIndex;
  uint32_t m_startInMediumMaterialIndex_inCache = kInvalidMaterialCacheIndex;
  uint32_t m_lastResolvedStartInMediumMaterialIndexInCache = kInvalidMaterialCacheIndex;
  uint32_t m_lastUploadedStartInMediumMaterialIndexInCache = kInvalidMaterialCacheIndex;
  // The water that sludge opens into, uploaded after the camera medium.
  uint32_t m_sludgeWaterMaterialIndex = SURFACE_INDEX_INVALID;
  uint32_t m_sludgeWaterMaterialIndex_inCache = kInvalidMaterialCacheIndex;
  uint32_t m_lastUploadedSludgeWaterMaterialIndexInCache = kInvalidMaterialCacheIndex;

  // TODO: Move the following resources and getters to RtResources class
  Rc<DxvkBuffer> m_surfaceMaterialBuffer;
  Rc<DxvkBuffer> m_surfaceMaterialExtensionBuffer;
  Rc<DxvkBuffer> m_volumeMaterialBuffer;

  // CPU-side buffers to avoid per-frame allocations and page-faults in fresh pages. For performance.
  // NOTE: not zeroed, like AccelManager's surface data: the GPU never reads padding, which release builds leave unwritten.
  std::vector<unsigned char> m_scratchSurfaceMaterialsGPUData;
  std::vector<unsigned char> m_scratchSurfaceMaterialExtensionsGPUData;
  std::vector<unsigned char> m_scratchVolumeMaterialsGPUData;

  uint32_t m_activePOMCount = 0;
  
  float m_uniqueObjectSearchDistance = 1.f;

  struct DrawCallMetaInfo {
    XXH64_hash_t legacyTextureHash { kEmptyHash };
    XXH64_hash_t legacyTextureHash2 { kEmptyHash };
  };
  struct DrawCallMeta {
    constexpr static inline uint8_t MaxTicks = 2;
    std::unordered_map<ObjectPickingValue, DrawCallMetaInfo> infos[MaxTicks] {};
    bool ready[MaxTicks] {};
    uint8_t ticker {};
    dxvk::mutex mutex {};
  } m_drawCallMeta {};

  // TODO: expand to many different
  Rc<DxvkSampler> m_externalSampler = nullptr;

  std::atomic_bool m_forceFreeTextureMemory = false;
  std::atomic_bool m_forceFreeUnusedDxvkAllocatorChunks = false;
  std::atomic_bool m_clearRequested = false;

  uint32_t m_thinOpaqueCount = 0;
  uint32_t m_sssCount = 0;

  bool m_isAntiCullingSupported = true;

  // Matches RtxTextureManager::m_textureCacheGeneration after a completed frame's texture
  // registrations. Updated once per frame in onFrameEnd (before manageTextureVram). Left
  // stale when manageTextureVram clears the cache so the next frame is all-dynamic.
  uint32_t m_textureCacheGenerationValidForPreserve = 0;

  // Replacement material hash tracking for current frame (hash -> count)
  std::unordered_map<XXH64_hash_t, uint32_t> m_currentFrameReplacementMaterialHashes;

  // Mesh hash tracking for current frame (hash -> count)
  std::unordered_map<XXH64_hash_t, uint32_t> m_currentFrameMeshHashes;

  // D3D9 lights converted this frame, keyed by a hash of the light
  struct ConvertedD3DLight {
    std::optional<RtLight> rtLight; // empty if the light could not be converted
    std::shared_ptr<const ReplacementBucket> pReplacements;
    // Per replacement: the merged and transformed light, empty if not a light
    std::vector<std::optional<RtLight>> replacementLights;
    AxisAlignedBoundingBox replacementBoundingBox;
  };
  fast_unordered_cache<ConvertedD3DLight> m_convertedD3DLights;

  DrawCallTracker m_drawCallTracker;
};

}  // namespace nvvk
