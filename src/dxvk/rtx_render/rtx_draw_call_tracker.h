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
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "rtx_types.h"
#include "../util/util_spatial_map.h"

namespace dxvk {

class DxvkDevice;
class RtCamera;
class RayPortalManager;

// Tracks draw calls across frames by mapping each draw call to a ReplacementInstance.
// Uses a two-level hash lookup (identity hash for L1, tracking hash + spatial proximity
// for L2) to match the current frame's draw calls against previous frames.
class DrawCallTracker {
public:
  DrawCallTracker(DxvkDevice* device);
  ~DrawCallTracker() = default;

  DrawCallTracker(const DrawCallTracker&) = delete;
  DrawCallTracker& operator=(const DrawCallTracker&) = delete;

  // Removes replacement instances whose spatialMapHash matches (same bucket key as
  // m_assetSpatialMaps). Used when a draw source tied to that bucket is invalidated.
  void removeReplacementInstancesWithSpatialMapHash(XXH64_hash_t spatialMapHash);

  // Find or create a ReplacementInstance from a DrawCallState.
  // L1 identity includes legacy material hash from DrawCallState plus the hash of
  // overrideMaterialData when non-null (terrain bake, particles, etc.); full merged
  // render MaterialData is not required for tracking.
  // Portal-aware matching for ViewModel draw calls is performed using the RayPortalManager.
  ReplacementInstance* findOrCreateReplacementInstance(
    const ReplacementInstance::LookupKey& key);

  // Wrapper for the above function that constructs the LookupKey from the DrawCallState.
  // pRigidBones lists the bones that move parts of the draw's replacement in their instance transforms (ReplacementBucket::rigidBones).
  // When it is not null, a skinned draw's bones decide between instances that match it equally well, such as ones sharing its objectToWorld.
  ReplacementInstance* findOrCreateReplacementInstance(
      const DrawCallState& drawCallState,
      const RayPortalManager& rayPortalManager,
      const MaterialData* overrideMaterialData,
      const std::vector<uint32_t>* pRigidBones);

  // Look up an existing ReplacementInstance by L1 identity hash only. Returns
  // nullptr if no RI exists for this key. Unlike findOrCreateReplacementInstance,
  // this never allocates and never runs the L2 spatial search -- intended
  // for "is there stale state to clean up?" probes that must not pollute the
  // tracker with empty RIs (e.g. game lights when their replacement was just
  // toggled off).
  // outMatchKind is always set to how the instance was resolved.
  ReplacementInstance* findReplacementInstanceByIdentity(XXH64_hash_t identityHash);

  // Garbage collect expired ReplacementInstances. Object anti-culling keeps mesh RIs alive
  // if their bounding box intersects the camera frustum. Light content uses the camera's
  // light anti-culling frustum (wider FOV) and extended lifetime.
  void garbageCollectReplacementInstances(
      RtCamera& camera,
      bool isAntiCullingSupported);

  // Repairs draw-order-dependent instance-identity swaps within clusters of interchangeable
  // instances (same source mesh / spatial-map hash). Must be called once per frame after all draw calls have
  // been submitted and before the previous-frame temporal state is consumed.
  void repairClusteredInstanceHistory(uint32_t currentFrameId);

  void clear();

  // Rebuild all spatial maps with a new cell size.
  // Call when uniqueObjectDistance changes.
  void rebuildSpatialMaps(float cellSize);

  const std::vector<std::unique_ptr<ReplacementInstance>>& getReplacementInstances() const {
    return m_replacementInstances;
  }

  // Compute a hash that uniquely identifies a draw call for L1 matching.
  // When overrideMaterialData is non-null, its hash is mixed in (e.g. terrain bake, particle material).
  static XXH64_hash_t computeIdentityHash(
      const DrawCallState& drawCallState,
      const MaterialData* overrideMaterialData = nullptr);

private:
  // Cleans up a ReplacementInstance's map/index entries and prims. Does NOT remove
  // the entry from m_replacementInstances -- callers must handle that separately.
  void destroyReplacementInstance(ReplacementInstance* replacementInstance);

  DxvkDevice* m_device;

  std::unordered_map<XXH64_hash_t, ReplacementInstance*> m_identityHashMap;

  using ReplacementSpatialMap = SpatialMap<ReplacementInstance>;
  std::unordered_map<XXH64_hash_t, ReplacementSpatialMap> m_assetSpatialMaps;

  // Combines a (spatialMapHash, sourceVertexBufferAddress) pair into the m_instanceClusterBucketStats key.
  static XXH64_hash_t computeInstanceClusterBucketKey(XXH64_hash_t spatialMapHash, const void* sourceVertexBufferAddress) {
    const uint64_t vertexBufferBits = reinterpret_cast<uint64_t>(sourceVertexBufferAddress);
    return XXH64(&vertexBufferBits, sizeof(vertexBufferBits), spatialMapHash);
  }

  // Per (spatialMapHash, sourceVertexBufferAddress) bucket cluster, persisted across frames.
  // This is used to detect clusters that have been altered and requires rematching of previous-frame state.
  struct InstanceClusterBucketStats {
    uint32_t frameLastUpdated = 0;
    uint32_t currentCount = 0;
    uint32_t previousCount = 0;
    uint32_t instanceDeleteCount = 0;
    bool instanceDestroyedCurrentFrame = false;
  };
  std::unordered_map<XXH64_hash_t, InstanceClusterBucketStats> m_instanceClusterBucketStats;

  void updateInstanceClusterCount(XXH64_hash_t spatialMapHash,
                                  const void* sourceVertexBufferAddress,
                                  bool isInstanceRemoved);

  // Attempts to match a newly created ReplacementInstance through ray portals.
  // If a match is found, destroys the new RI and returns the reassociated match.
  // Returns nullptr if no portal match is found.
  ReplacementInstance* tryPortalMatch(
      ReplacementInstance* newInstance,
      const ReplacementInstance::LookupKey& key,
      const RayPortalManager& rayPortalManager);

  // Erases an entry from a spatial map bucket and removes the bucket if empty.
  void eraseFromSpatialMap(
      std::unordered_map<XXH64_hash_t, ReplacementSpatialMap>& mapOfMaps,
      XXH64_hash_t bucketKey,
      XXH64_hash_t transformHash,
      const ReplacementInstance* data);

  // Reassociates an existing ReplacementInstance with a new draw call identity.
  // Updates position fields and optionally moves within spatial maps.
  // moveInAssetMap: if non-null, the RI is moved within this asset spatial map.
  ReplacementInstance* reassociateMatch(
      ReplacementInstance* match,
      const ReplacementInstance::LookupKey& key,
      ReplacementSpatialMap* moveInAssetMap);

  // Resolves the global current/previous position assignment for a single cluster of
  // interchangeable instances and reassigns previous-frame temporal state accordingly.
  void repairCluster(std::vector<ReplacementInstance*>& cluster, uint32_t currentFrameId);

  std::unordered_map<XXH64_hash_t,
      std::unordered_map<const void*, std::vector<ReplacementInstance*>>> m_movedInstanceClusters;

  std::vector<std::unique_ptr<ReplacementInstance>> m_replacementInstances;
  uint32_t m_nextReplacementInstanceId = 0;

};

}  // namespace dxvk
