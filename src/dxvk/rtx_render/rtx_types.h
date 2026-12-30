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

#include "rtx_constants.h"
#include "rtx_utils.h"
#include "rtx_materials.h"
#include "rtx_hashing.h"
#include "rtx_camera.h"
#include "vulkan/vulkan_core.h"
#include "../../util/util_bounding_box.h"
#include "../../util/util_threadpool.h"
#include "../../util/util_spatial_map.h"

#include <inttypes.h>
#include <memory>
#include <optional>
#include <vector>
#include <unordered_set>
#include <future>

using remixapi_MaterialHandle = struct remixapi_MaterialHandle_T*;
using remixapi_MeshHandle = struct remixapi_MeshHandle_T*;
using remixapi_TextureHandle = struct remixapi_TextureHandle_T*;

namespace dxvk 
{
class RtCamera;
class RtInstance;
class DxvkOpacityMicromap;
struct RtLight;
class GraphInstance;
struct D3D9FixedFunctionVS;
struct D3D9FixedFunctionPS;
struct DrawCallState;
struct AssetReplacement;
struct ReplacementBucket;
struct ReplacementInstance;

using RasterBuffer = GeometryBuffer<Raster>;
using RaytraceBuffer = GeometryBuffer<Raytrace>;

// DLFG async compute overlap: max of 2 frames in flight
// (set to 1 to serialize graphics and async compute queues)
constexpr uint32_t kDLFGMaxGPUFramesInFlight = 2;

// A container for the runtime instance that maps to a prim in a replacement heirarchy.
class PrimInstance {
public:
  enum class Type : uint8_t {
    Instance,
    Light,
    Graph,
    None
  };
  // Use `Entity()` to create a nullptr Entity.
  PrimInstance() {}

  // Default copy/move/destructors are fine - this just contains typed weak pointers.
  PrimInstance(const PrimInstance&) = default;
  PrimInstance(PrimInstance&&) noexcept = default;
  PrimInstance& operator=(const PrimInstance&) = default;
  PrimInstance& operator=(PrimInstance&&) noexcept = default;
  ~PrimInstance() = default;

  // Instance constructor, getter
  explicit PrimInstance(RtInstance* instance);
  RtInstance* getInstance() const;

  // Light constructor, getter
  explicit PrimInstance(RtLight* light);
  RtLight* getLight() const;

  // Graph constructor, getter
  explicit PrimInstance(GraphInstance* graph);
  GraphInstance* getGraph() const;

  // Untyped utilities.
  PrimInstance(void* owner, Type type);

  Type getType() const;
  void* getUntyped() const;
  void setReplacementInstance(ReplacementInstance* replacementInstance, size_t replacementIndex);

private:
  union EntityPtr {
    void* untyped = nullptr;
    RtInstance* instance;
    RtLight* light;
    GraphInstance* graph;
  } m_ptr;
  Type m_type = Type::None;
};
std::ostream& operator << (std::ostream& os, PrimInstance::Type type);

struct ReplacementInstance {
  // Lifecycle note:
  // All ReplacementInstances are owned by DrawCallTracker and tracked via two-level hash
  // lookup (identity hash + tracking hash + proximity). PrimInstanceOwner stores a non-owning
  // pointer; DrawCallTracker::destroyReplacementInstance() handles destruction.

  static constexpr uint32_t kInvalidReplacementIndex = UINT32_MAX;

  // The placement a skinned draw's bones give its bounding box: the box's centre and the rotation and scale of the bones.
  // Two poses turned differently about the same centre differ only in the axes.
  struct Pose {
    Vector3 center = Vector3(0.f);
    Vector3 axes[3] = { Vector3(0.f), Vector3(0.f), Vector3(0.f) };

    // Ranks how far another pose is from this one.
    // The centre distance decides, and the axes only separate poses with equal centre distances.
    std::pair<float, float> rank(const Pose& other) const {
      return {
        lengthSqr(center - other.center),
        lengthSqr(axes[0] - other.axes[0]) + lengthSqr(axes[1] - other.axes[1]) + lengthSqr(axes[2] - other.axes[2])
      };
    }
  };

  // Bundled hash/position/transform parameters used to look up or create a
  // ReplacementInstance. Constructed by callers from whatever source they have
  // (DrawCallState, D3DLIGHT9, ExternalDrawState).
  struct LookupKey {
    XXH64_hash_t identityHash;
    // The hash to identify which spatial map to search for the replacementInstance.
    XXH64_hash_t spatialMapHash;
    XXH64_hash_t materialHash;
    XXH64_hash_t vertexPositionHash;
    Vector3 worldPos;
    Matrix4 transform;
    // Texture-coordinate projection from DrawCallTransforms. Surface state on the
    // preserve path is reused as-is, so any frame-to-frame drift in textureTransform
    // or texgenMode (e.g. terrain baker rewriting view→cascade space, or free-camera
    // view-space texgen) must be detected as a dirty-flag change to push the draw
    // back onto the dynamic path. Light/external lookups default to identity / None
    // so they don't churn dirty flags.
    Matrix4 textureTransform = Matrix4();
    TexGenMode texgenMode = TexGenMode::None;
    const void* sourceVertexBufferAddress = nullptr;
    // Holds the original draw call's combined asset hash under geometryAssetHashRule.
    // Capture prims (mesh_<HASH>), tags and replacement lookups all key on this hash.
    // Only the DrawCallState overload of findOrCreateReplacementInstance sets it.
    // It is declared last with a default, so positional aggregate initializers elsewhere stay valid.
    XXH64_hash_t originalMeshHash = kEmptyHash;
    // The pose of a skinned draw, for skinned draws that can share one transform.
    // Bones can carry the world placement, so a match's pose centre must be within the tracking distance.
    // Of the instances that match the draw equally well by transform and centroid, the nearest pose wins.
    std::optional<Pose> pose;
  };

  ReplacementInstance() = delete;

  ReplacementInstance(const LookupKey& key, uint32_t newId, uint32_t frameId);

  // Per-submission update routing. Lookup-drift bits (Transform, VertexPosHash,
  // MaterialHash, Other) reflect LookupKey changes; cleared on the first exact-match
  // lookup each frame. Dynamic-feature bits are set while processing a draw and
  // cleared on entry to the dynamic path.
  //
  // Note: distinct from boundingBoxDirty. That flag is a "pending work" signal
  // set externally and cleared by the consumer (recalculateBoundingBox).
  enum class DirtyFlag : uint32_t {
    // These bits indicate that something about the draw call has changed:
    Transform,
    VertexPosHash,
    MaterialHash,
    Other,           // Catch-all: texgen/texture-transform drift and other lookup changes
    
    // These bits indicate that something in the previous frame's update required the next frame to be dynamic.
    ParticleSystem,
    NewMeshRoot,
  };
  using DirtyFlags = Flags<DirtyFlag>;
  inline static const DirtyFlags kLookupDriftMask{
    DirtyFlag::Transform,
    DirtyFlag::VertexPosHash,
    DirtyFlag::MaterialHash,
    DirtyFlag::Other,
  };
  inline static const DirtyFlags kDynamicFeatureMask{
    DirtyFlag::ParticleSystem,
    DirtyFlag::NewMeshRoot,
  };
  inline static const DirtyFlags kAllDirtyFlags = kLookupDriftMask | kDynamicFeatureMask;

  ~ReplacementInstance();

  // Mark all prim entities for GC, drop the prim/root slots, reset cached
  // aggregate bounding boxes, and clear activeReplacements. Returns the RI to
  // the same shape it had immediately after construction.
  void clear();

  std::vector<PrimInstance> prims;
  PrimInstance root;

  // Reset the RI and re-initialize it with the given root, prim count, and a
  // reference to the replacement bucket that owns those prims (pass nullptr for
  // non-replacement contexts -- e.g. standalone draws or external mesh
  // submissions). The stored bucket is used by drawReplacements to detect when
  // the underlying replacement data has changed across frames.
  void setup(PrimInstance newRoot, size_t numPrims,
             std::shared_ptr<const ReplacementBucket> replacements);

  void promoteMeshRoot(size_t index) {
    if (root.getUntyped() == nullptr) {
      assert(prims[index].getInstance() != nullptr);
      root = prims[index];

      // Give a graph reset after root creation one dynamic submission before preserving.
      dirtyFlags.set(DirtyFlag::NewMeshRoot);
    }
  }

  // Frame-to-frame tracking fields (used by SceneManager two-level lookup)
  uint32_t id = 0;
  XXH64_hash_t identityHash = kEmptyHash;
  XXH64_hash_t spatialMapHash = kEmptyHash;
  XXH64_hash_t materialHash = kEmptyHash;
  // See LookupKey::originalMeshHash. It lets consumers report the game's identity for a replacement prim,
  // whose own BLAS carries the replacement geometry.
  XXH64_hash_t originalMeshHash = kEmptyHash;
  XXH64_hash_t legacyMaterialIdentityHash = kEmptyHash;
  XXH64_hash_t vertexPositionHash = kEmptyHash;
  Vector3 centroid = Vector3(0.f);
  Vector3 prevCentroid = Vector3(0.f);
  // See LookupKey::pose. Without one, the centroid.
  Pose pose;
  const void* sourceVertexBufferAddress = nullptr; // Address of DXVK buffer object mapped to source D3D9 VB (L2 match key)
  uint32_t frameCreated = 0;
  uint32_t frameLastSeen = UINT32_MAX;
  XXH64_hash_t spatialCacheTransformHash = kEmptyHash;

  // The replacement data this RI was set up with. Used to detect when replacements
  // change (async load, hot reload, variant toggle) and the RI needs reinitialization.
  // Anti-culled RIs keep this reference between submissions; recalculateBoundingBox
  // dereferences it, and the stale flag on it is checked by invalidateChangedReplacements.
  std::shared_ptr<const ReplacementBucket> activeReplacements;

  // Draw call properties that affect anti-culling GC decisions.
  // Set from the original DrawCallState each time the RI is matched.
  // Stored as raw bits because CategoryFlags is defined later in this file.
  uint32_t categoryFlags = 0;
  bool isSkinned = false;

  // When true, the aggregate object-space bounding boxes (geometryBoundingBox,
  // lightBoundingBox) will be recomputed from the replacement mesh/light data
  // on the next drawReplacements call. Defaults to true so the initial frame
  // computes the AABB. Set back to true by clear() or dirtyBoundingBox().
  bool boundingBoxDirty = true;

  void dirtyBoundingBox() { boundingBoxDirty = true; }

  // Recompute the aggregate object-space bounding boxes from the replacement data,
  // if boundingBoxDirty is set. Always updates objectToWorld (the game object may
  // move each frame). Clears boundingBoxDirty after computation.
  // originalGeometryBBox is the original draw call's geometry bbox, used for
  // includeOriginal replacements (pass nullptr when there is no original geometry,
  // e.g. light-only replacements in addLight).
  void recalculateBoundingBox(const Matrix4& newObjectToWorld,
                              const AxisAlignedBoundingBox* originalGeometryBBox = nullptr);

  // Anti-culling bounding boxes, both in the space defined by objectToWorld.
  // For mesh draw calls, this is the original draw call's object space.
  // For light replacements, this is the D3D9 light's local space.
  // objectToWorld transforms these to world space for the frustum check.
  // geometryBoundingBox covers mesh geometry (checked against main camera frustum).
  // lightBoundingBox covers light positions expanded by radius (checked against
  // the wider light anti-culling frustum). If either check passes, the RI is kept alive.
  AxisAlignedBoundingBox geometryBoundingBox;
  AxisAlignedBoundingBox lightBoundingBox;
  Matrix4 objectToWorld;

  // Cached copies of the texture-coordinate projection fields from the last
  // submission's LookupKey. Compared against the current key in computeDirtyFlags
  // so that view-dependent texgen (terrain baker, free-camera) and any other
  // textureTransform/texgenMode churn force the dynamic path, which refreshes
  // RtSurface state. See LookupKey for the dirty-flag rationale.
  Matrix4 textureTransform;
  TexGenMode texgenMode = TexGenMode::None;

  // Gates preserve vs dynamic dispatch and (future) split updaters. See DirtyFlag
  // and kLookupDriftMask / kDynamicFeatureMask for clear semantics.
  DirtyFlags dirtyFlags;
};

// Wrapper utility to share the code for handling replacementInstance ownership.
class PrimInstanceOwner {
public:
  PrimInstanceOwner() = default;
  // NOTE: primInstanceOwner is not safe to copy - the RtInstance, RtLight, etc that holds the PrimInstanceOwner
  //       would have a different address after copying, so the PrimInstanceOwner would point to the wrong object.
  PrimInstanceOwner(const PrimInstanceOwner& other) = delete;
  PrimInstanceOwner& operator=(const PrimInstanceOwner& other) = delete;

  ~PrimInstanceOwner() {
    // m_replacementInstance should always be properly cleaned up before the PrimInstanceOwner 
    // is destroyed. If this is hit, then whatever deleted the object holding the
    // primInstanceOwner needs to call setReplacementInstance(nullptr...) before doing that 
    // deletion.  If not, there will probably be use-after-free bugs later on.
    assert(m_replacementInstance == nullptr);
  }

  bool isRoot(const void* owner) const;
  void setReplacementInstance(ReplacementInstance* replacementInstance, size_t replacementIndex, void* owner, PrimInstance::Type type);
  ReplacementInstance* getReplacementInstance() const { return m_replacementInstance; }
  size_t getReplacementIndex() const { return m_replacementIndex; }
  bool isSubPrim() const {
    if (m_replacementInstance == nullptr) {
      return false;
    } else {
      return m_replacementIndex != ReplacementInstance::kInvalidReplacementIndex &&
        m_replacementInstance->root.getUntyped() != m_replacementInstance->prims[m_replacementIndex].getUntyped();
    }
  }
private:
  ReplacementInstance* m_replacementInstance = nullptr;
  size_t m_replacementIndex = ReplacementInstance::kInvalidReplacementIndex;
};

// NOTE: Needed to move this here in order to avoid
// circular includes.  This probably requires a 
// general cleanup.
struct SkinningData {
  std::vector<Matrix4> pBoneMatrices;
  uint32_t numBones = 0;
  uint32_t numBonesPerVertex = 0;
  XXH64_hash_t boneHash = 0;
  uint32_t minBoneIndex = 0; // This is the smallest index of all bones actually used by vertex data

  void computeHash() {
    if (numBones > 0) {
      assert(minBoneIndex >= 0);
      const Matrix4* firstBone = &pBoneMatrices[minBoneIndex];
      assert(numBones > minBoneIndex);
      boneHash = XXH3_64bits(firstBone, (numBones - minBoneIndex) * sizeof(Matrix4));
    } else {
      boneHash = 0;
    }
  }
};


// Stores the geometry data representing a raytracable object
// Valid until the object is destroyed.
struct RaytraceGeometry {
  // Cached hashes from draw call on last update
  GeometryHashes hashes;

  XXH64_hash_t lastBoneHash = 0;

  uint32_t vertexCount = 0;
  uint32_t indexCount = 0;
  VkCullModeFlags cullMode = VkCullModeFlags(0);
  VkFrontFace frontFace = VkFrontFace(0);

  RaytraceBuffer positionBuffer;
  RaytraceBuffer previousPositionBuffer;
  RaytraceBuffer normalBuffer;
  RaytraceBuffer texcoordBuffer;
  RaytraceBuffer color0Buffer;
  RaytraceBuffer texcoordBoundsBuffer;
  RaytraceBuffer indexBuffer;
  RaytraceBuffer particlePickingBuffer;
  uint16_t particlePickingPrimitivesPerParticle = 0;

  uint32_t positionBufferIndex = kSurfaceInvalidBufferIndex;
  uint32_t previousPositionBufferIndex = kSurfaceInvalidBufferIndex;
  uint32_t normalBufferIndex = kSurfaceInvalidBufferIndex;
  uint32_t texcoordBufferIndex = kSurfaceInvalidBufferIndex;
  uint32_t color0BufferIndex = kSurfaceInvalidBufferIndex;
  uint32_t texcoordBoundsBufferIndex = kSurfaceInvalidBufferIndex;
  uint32_t indexBufferIndex = kSurfaceInvalidBufferIndex;
  uint32_t particlePickingBufferIndex = kSurfaceInvalidBufferIndex;

  Rc<DxvkBuffer> historyBuffer[2] = {nullptr};
  Rc<DxvkBuffer> indexCacheBuffer = nullptr;

  // Set to true after the smooth normals compute pass has been applied to this geometry.
  // Used to avoid redundant recomputation on subsequent frames for static geometry.
  bool smoothNormalsApplied = false;

  bool usesIndices() const { 
    return indexBuffer.defined();
  }

  uint32_t calculatePrimitiveCount() const {
    return (usesIndices() ? indexCount : vertexCount) / 3;
  }
};

// Stores a snapshot of the geometry state for a draw call.
// WARNING: Usage is undefined after the drawcall this was 
//          generated from has finished executing on the GPU
struct RasterGeometry {
  GeometryHashes hashes;
  Future<GeometryHashes> futureGeometryHashes;

  // Actual vertex/index count (when applicable) as calculated by geo-engine
  uint32_t vertexCount = 0;
  uint32_t indexCount = 0;

  // Copy of the bones per vertex from SkinningState.
  // This allows replacements to have different values from the original.
  uint32_t numBonesPerVertex = 0;

  // rtx.bakeRigidReplacementSkinning: static replacement geometry that follows this bone of the draw, else -1.
  // The bone's matrix moves it in its instance transform.
  int32_t rigidBone = -1;

  // Hashed values
  VkPrimitiveTopology topology = VkPrimitiveTopology(0);
  VkCullModeFlags cullMode = VkCullModeFlags(0);
  VkFrontFace frontFace = VkFrontFace(0);

  // Used by replacements mostly, to force the cull bit to that set by the geometry data
  bool forceCullBit = false;

  // One emitter picking ID per generated particle, in triangle draw order.
  RasterBuffer particlePickingBuffer;
  uint16_t particlePickingPrimitivesPerParticle = 0;

  RasterBuffer positionBuffer;
  RasterBuffer normalBuffer;
  RasterBuffer texcoordBuffer;
  RasterBuffer color0Buffer;
  RasterBuffer texcoordBoundsBuffer;
  RasterBuffer indexBuffer;
  RasterBuffer blendWeightBuffer;
  RasterBuffer blendIndicesBuffer;

  // Address of DXVK buffer object mapped to source D3D9 VB (L2 match key) that is captured from drawCallState.Used in instance matching.
  const void* sourceVertexBufferAddress = nullptr;

  AxisAlignedBoundingBox boundingBox;
  Future<AxisAlignedBoundingBox> futureBoundingBox;

  remixapi_MaterialHandle externalMaterial = nullptr;

  template<uint32_t rule>
  const XXH64_hash_t getHashForRule() const {
    return hashes.getHashForRule<rule>();
  }

  const XXH64_hash_t getHashForRule(const HashRule& rule) const {
    return hashes.getHashForRule(rule);
  }

  const XXH64_hash_t getHashForRuleLegacy(const HashRule& rule) const {
    // Note: Only information relating to how the geometry is structured should be included here.
    XXH64_hash_t h = getHashForRule(rule);
    h = XXH64(&indexCount, sizeof(indexCount), h);
    h = XXH64(&vertexCount, sizeof(vertexCount), h);
    h = XXH64(&topology, sizeof(topology), h);
    const uint32_t vertexStride = positionBuffer.stride();
    h = XXH64(&vertexStride, sizeof(vertexStride), h);
    const VkIndexType indexType = indexBuffer.indexType();
    h = XXH64(&indexType, sizeof(indexType), h);
    return h;
  }
  
  uint32_t calculatePrimitiveCount() const;

  bool usesIndices() const {
    return indexBuffer.defined();
  }

  bool isVertexDataInterleaved() const {
    if (normalBuffer.defined() && (!positionBuffer.matches(normalBuffer) || positionBuffer.stride() != normalBuffer.stride()))
      return false;

    if (texcoordBuffer.defined() && (!positionBuffer.matches(texcoordBuffer) || positionBuffer.stride() != texcoordBuffer.stride()))
      return false;

    if (color0Buffer.defined() && (!positionBuffer.matches(color0Buffer) || positionBuffer.stride() != color0Buffer.stride()))
      return false;

    if (texcoordBoundsBuffer.defined() && (!positionBuffer.matches(texcoordBoundsBuffer) || positionBuffer.stride() != texcoordBoundsBuffer.stride())) {
      return false;
    }

    return true;
  }

  bool areFormatsGpuFriendly() const {
    assert(positionBuffer.defined());

    if (positionBuffer.vertexFormat() != VK_FORMAT_R32G32B32_SFLOAT && positionBuffer.vertexFormat() != VK_FORMAT_R32G32B32A32_SFLOAT)
      return false;

    if (normalBuffer.defined() && (normalBuffer.vertexFormat() != VK_FORMAT_R32G32B32_SFLOAT && normalBuffer.vertexFormat() != VK_FORMAT_R32G32B32A32_SFLOAT && normalBuffer.vertexFormat() != VK_FORMAT_R32_UINT))
      return false;

    if (texcoordBuffer.defined() && (texcoordBuffer.vertexFormat() != VK_FORMAT_R32G32_SFLOAT && texcoordBuffer.vertexFormat() != VK_FORMAT_R32G32B32_SFLOAT && texcoordBuffer.vertexFormat() != VK_FORMAT_R32G32B32A32_SFLOAT))
      return false;

    if (color0Buffer.defined() && (color0Buffer.vertexFormat() != VK_FORMAT_B8G8R8A8_UNORM))
      return false;

    if (texcoordBoundsBuffer.defined() && (texcoordBoundsBuffer.vertexFormat() != VK_FORMAT_R16G16B16A16_SFLOAT)) {
      return false;
    }

    return true;
  }

  bool isTopologyRaytraceReady() const {
    // Unsupported BVH builder topology
    if (topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)
      return false;

    // Unsupported BVH builder topology
    if (topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN)
      return false;

    // No index buffer so must create one (BVH builder does support this mode, our RT code does not)
    if (indexCount == 0)
      return false;

    return true;
  }

  const void printDebugInfo(const char* name = "", uint32_t numTrisToPrint = 0) const {
    Logger::warn(str::format(
      "GeometryData ", name, " address: ", this,
      " vertexCount: ", vertexCount,
      " indexCount: ", indexCount,
      " topology: ", topology,
      " cullMode: ", cullMode,
      " frontFace: ", frontFace,
      " currentVertexHash: 0x", hashes[HashComponents::VertexPosition],
      " drawIndexHash: 0x", hashes[HashComponents::Indices], std::dec));

    // Print Triangles:
    if (numTrisToPrint > 0) {
      uint16_t* indexPtr = (uint16_t*) indexBuffer.mapPtr();
      for (uint32_t i = 0; i < indexCount && i < numTrisToPrint * 3; i += 3) {
        Vector3* position1 = (Vector3*) ((uint8_t*) positionBuffer.mapPtr() + positionBuffer.stride() * indexPtr[i]);
        Vector3* position2 = (Vector3*) ((uint8_t*) positionBuffer.mapPtr() + positionBuffer.stride() * indexPtr[i + 1]);
        Vector3* position3 = (Vector3*) ((uint8_t*) positionBuffer.mapPtr() + positionBuffer.stride() * indexPtr[i + 2]);
        Logger::warn(str::format(
          "[", std::setw(5), indexPtr[i], ", ", std::setw(5), indexPtr[i + 1], ", ", std::setw(5), indexPtr[i + 2], "] : ", std::setprecision(6),
          "(", std::setw(9), position1->x, ", ", std::setw(9), position1->y, ", ", std::setw(9), position1->z, "),   ",
          "(", std::setw(9), position2->x, ", ", std::setw(9), position2->y, ", ", std::setw(9), position2->z, "),   ",
          "(", std::setw(9), position3->x, ", ", std::setw(9), position3->y, ", ", std::setw(9), position3->z, "), "));
      }
    }
  }
};

struct GeometryBufferData {
  uint16_t* indexData;
  size_t indexStride;

  float* positionData;
  size_t positionStride;

  float* texcoordData;
  size_t texcoordStride;

  float* normalData;
  size_t normalStride;

  uint32_t* vertexColorData;
  size_t vertexColorStride;

  uint32_t* texcoordBoundsData;
  size_t texcoordBoundsStride;

  GeometryBufferData(const RasterGeometry& geometryData) {
    if (geometryData.indexBuffer.defined()) {
      constexpr size_t indexSize = sizeof(uint16_t);
      indexStride = geometryData.indexBuffer.stride() / indexSize;
      indexData = (uint16_t*) geometryData.indexBuffer.mapPtr();
    } else {
      indexStride = 0;
      indexData = nullptr;
    }

    if (geometryData.positionBuffer.defined()) {
      constexpr size_t positionSubElementSize = sizeof(float);
      positionStride = geometryData.positionBuffer.stride() / positionSubElementSize;
      positionData = (float*) geometryData.positionBuffer.mapPtr((size_t) geometryData.positionBuffer.offsetFromSlice());
    } else {
      positionStride = 0;
      positionData = nullptr;
    }

    texcoordStride = 0;
    texcoordData = nullptr;
    // Only float32 texcoord formats can be safely read as Vector2 on the CPU.
    // R16G16_SFLOAT and other non-float32 formats are converted to R32G32_SFLOAT by the GPU interleaver;
    // treat them as absent here to avoid mis-reading packed half-float data as float2.
    if (geometryData.texcoordBuffer.defined()) {
      const VkFormat texFmt = geometryData.texcoordBuffer.vertexFormat();
      if (texFmt == VK_FORMAT_R32G32_SFLOAT || texFmt == VK_FORMAT_R32G32B32_SFLOAT || texFmt == VK_FORMAT_R32G32B32A32_SFLOAT) {
        constexpr size_t texcoordSubElementSize = sizeof(float);
        texcoordStride = geometryData.texcoordBuffer.stride() / texcoordSubElementSize;
        texcoordData = (float*) geometryData.texcoordBuffer.mapPtr((size_t) geometryData.texcoordBuffer.offsetFromSlice());
      }
    }

    if (geometryData.normalBuffer.defined()) {
      constexpr size_t normalSubElementSize = sizeof(std::uint32_t);
      normalStride = geometryData.normalBuffer.stride() / normalSubElementSize;
      normalData = (float*) geometryData.normalBuffer.mapPtr((size_t) geometryData.normalBuffer.offsetFromSlice());
    } else {
      normalStride = 0;
      normalData = nullptr;
    }

    if (geometryData.color0Buffer.defined()) {
      constexpr size_t colorSubElementSize = sizeof(std::uint32_t);
      vertexColorStride = geometryData.color0Buffer.stride() / colorSubElementSize;
      vertexColorData = (uint32_t*) geometryData.color0Buffer.mapPtr((size_t) geometryData.color0Buffer.offsetFromSlice());
    } else {
      vertexColorStride = 0;
      vertexColorData = nullptr;
    }

    if (geometryData.texcoordBoundsBuffer.defined()) {
      constexpr size_t texcoordBoundsSubElementSize = sizeof(std::uint32_t);
      texcoordBoundsStride = geometryData.texcoordBoundsBuffer.stride() / texcoordBoundsSubElementSize;
      texcoordBoundsData = (uint32_t*) geometryData.texcoordBoundsBuffer.mapPtr((size_t) geometryData.texcoordBoundsBuffer.offsetFromSlice());
    } else {
      texcoordBoundsStride = 0;
      texcoordBoundsData = nullptr;
    }
  }

  uint16_t getIndex(uint32_t i) const {
    return indexData[i * indexStride];
  }

  uint32_t getIndex32(uint32_t i) const {
    return (uint32_t)indexData[i * indexStride];
  }

  Vector3& getPosition(uint32_t index) const {
    return *(Vector3*) (positionData + index * positionStride);
  }

  Vector2& getTexCoord(uint32_t index) const {
    return *(Vector2*) (texcoordData + index * texcoordStride);
  }

  uint32_t& getVertexColor(uint32_t index) const {
    return vertexColorData[index * vertexColorStride];
  }

  uint32_t* getTexcoordBounds(uint32_t index) const {
    return &texcoordBoundsData[index * texcoordBoundsStride];
  }
};


struct DrawCallTransforms {
  Matrix4 objectToWorld = Matrix4();
  Matrix4 objectToView = Matrix4();
  Matrix4 worldToView = Matrix4();
  Matrix4 viewToProjection = Matrix4();
  Matrix4 textureTransform = Matrix4();
  bool enableClipPlane = false;
  Vector4 clipPlane{ 0.f };
  TexGenMode texgenMode = TexGenMode::None;
  std::shared_ptr<const std::vector<Matrix4>> instancesToObject;
  // Set for a rigid replacement baked with its bone B, where objectToWorld is O * B.
  // Skinning turns normals by B, then the instance turns them by the inverse transpose of O.
  // The instance gets the same from this matrix, the inverse transpose of O times B, instead of the inverse transpose of O * B.
  std::optional<Matrix3> normalObjectToWorld;

  void sanitize() {
    if (objectToWorld[3][3] == 0.f) objectToWorld[3][3] = 1.f;
    if (objectToView[3][3] == 0.f) objectToView[3][3] = 1.f;
    if (worldToView[3][3] == 0.f) worldToView[3][3] = 1.f;
  }

  Matrix4 calcFirstInstanceObjectToWorld() const {
    if (instancesToObject && !instancesToObject->empty()) {
      return objectToWorld * (*instancesToObject)[0];
    } else {
      return objectToWorld;
    }
  }
};

struct FogState {
  uint32_t mode = D3DFOG_NONE;
  Vector3 color = Vector3();
  float scale = 0.f;
  float end = 0.f;
  float density = 0.f;

  XXH64_hash_t getHash() const {
    return XXH3_64bits(this, sizeof(FogState));
  }
};

enum class InstanceCategories : uint32_t {
  WorldUI,
  WorldMatte,
  Sky,
  Ignore,
  IgnoreLights,
  IgnoreAntiCulling,
  IgnoreMotionBlur,
  IgnoreOpacityMicromap,
  IgnoreAlphaChannel,
  Hidden,
  Particle,
  Beam,
  DecalStatic,
  DecalDynamic,
  DecalSingleOffset,
  DecalNoOffset,
  AlphaBlendToCutout,
  Terrain,
  AnimatedWater,
  ThirdPersonPlayerModel,
  ThirdPersonPlayerBody,
  IgnoreBakedLighting,
  ParticleEmitter,
  SmoothNormals,
  HairCards,
  Sludge,

  Count,
};

using CategoryFlags = Flags<InstanceCategories>;

// A capture saves a category as TRUE, FALSE or EMPTY (no override, nothing written into a capture).
// This function checks if we need to explicitly save 'FALSE' when the instance category is not set in a mask.
// Otherwise, it's saved as 'EMPTY'.
inline bool isCategoryCapturedWhenFalse(InstanceCategories category) {
  #ifdef _MSC_VER
    #pragma warning(push)
    #pragma warning(error: 4062) // compile error if enum is not explicitly handled
  #endif
  switch (category) {
  case InstanceCategories::WorldUI:
  case InstanceCategories::WorldMatte:
  case InstanceCategories::Sky:
  case InstanceCategories::Ignore:
  case InstanceCategories::IgnoreLights:
  case InstanceCategories::IgnoreAntiCulling:
  case InstanceCategories::IgnoreMotionBlur:
  case InstanceCategories::IgnoreOpacityMicromap:
  case InstanceCategories::IgnoreAlphaChannel:
  case InstanceCategories::Hidden:
  case InstanceCategories::Particle:
  case InstanceCategories::Beam:
  case InstanceCategories::DecalStatic:
  case InstanceCategories::DecalDynamic:
  case InstanceCategories::DecalSingleOffset:
  case InstanceCategories::DecalNoOffset:
  case InstanceCategories::AlphaBlendToCutout:
  case InstanceCategories::Terrain:
  case InstanceCategories::AnimatedWater:
  case InstanceCategories::ThirdPersonPlayerModel:
  case InstanceCategories::ThirdPersonPlayerBody:
  case InstanceCategories::IgnoreBakedLighting:
  case InstanceCategories::ParticleEmitter:
  case InstanceCategories::SmoothNormals:
    return true; // Category is saved as 'FALSE' if not set
  case InstanceCategories::HairCards:
  case InstanceCategories::Sludge:
  case InstanceCategories::Count:
    return false; // Category is saved as 'EMPTY' if not set. Add new categories here, so existing captures stay unchanged.
  }
  assert( 0 && "isCategoryCapturedWhenFalse: invalid category value" );
  return false;
  #ifdef _MSC_VER
    #pragma warning(pop)
  #endif
}


#define DECAL_CATEGORY_FLAGS InstanceCategories::DecalStatic, InstanceCategories::DecalDynamic, InstanceCategories::DecalSingleOffset, InstanceCategories::DecalNoOffset

struct DrawCallState {
  DrawCallState() = default;
  DrawCallState(const DrawCallState& _input) = default;
  DrawCallState& operator=(const DrawCallState& drawCallState) = default;

  // Note: This uses the original material for the hash, not the replaced material
  const XXH64_hash_t getHash(const HashRule& rule) const {
    return getGeometryData().getHashForRule(rule) ^ materialData.getHash();
  }

  [[deprecated("(REMIX-656): Remove this once we can transition content to new hash")]]
  const XXH64_hash_t getHashLegacy(const HashRule& rule) const {
    return getGeometryData().getHashForRuleLegacy(rule) ^ materialData.getHash();
  }

  const RasterGeometry& getGeometryData() const {
    return nullptr == overrides.geometryData ? geometryData : *overrides.geometryData;
  }

  RasterGeometry& modifyGeometryData() {
    assert(nullptr == overrides.geometryData && "Refusing to modify overridden geometry data!");
    return geometryData;
  }

  const LegacyMaterialData& getMaterialData() const {
    return materialData;
  }

  LegacyMaterialData& modifyMaterialData() {
    return materialData;
  }

  const DrawCallTransforms& getTransformData() const {
    return transformData;
  }

  DrawCallTransforms& modifyTransformData() {
    return transformData;
  }

  const SkinningData& getSkinningState() const {
    return skinningData;
  }

  // Refreshes cached bone matrices only. Geometry, material and hash fields must stay stable for pairing.
  SkinningData& getSkinningStateMutable() {
    return skinningData;
  }

  // Returns the object-space bounds of the draw's vertices after skinning.
  // A GPU-skinned draw's bind-pose box is widened to cover every bone.
  AxisAlignedBoundingBox calcPosedBoundingBox() const;

  const FogState& getFogState() const {
    return fogState;
  }

  const CategoryFlags getCategoryFlags() const {
    return categories;
  }

  CategoryFlags& modifyCategoryFlags() {
    return categories;
  }

  VkCullModeFlags getCullMode() const {
    return VK_CULL_MODE_FLAG_BITS_MAX_ENUM == overrides.cullMode ? getGeometryData().cullMode : overrides.cullMode;
  }

  bool finalizePendingFutures(const RtCamera* pLastCamera);

  bool hasTextureCoordinates() const {
    return getGeometryData().texcoordBuffer.defined() || getTransformData().texgenMode != TexGenMode::None;
  }
  bool isEye() const;

  bool stencilEnabled = false;

  // Camera type associated with the draw call
  CameraType::Enum cameraType = CameraType::Unknown;

  // Uses programmamble VS/PS
  bool usesVertexShader = false, usesPixelShader = false;

  // Contains valid values only if usesVertex/PixelShader is set
  DxsoProgramInfo programmableVertexShaderInfo;
  DxsoProgramInfo programmablePixelShaderInfo;

  float minZ = 0.0f;
  float maxZ = 1.0f;

  bool zWriteEnable = false;
  bool zEnable = false;

  uint32_t drawCallID = 0;
  std::optional<uint32_t> particleObjectPickingValue;

  uint32_t getParticleObjectPickingValue() const {
    return particleObjectPickingValue.value_or(drawCallID);
  }

  // Set for draws submitted through the Remix API rather than by the game.
  bool isExternalDraw = false;

  // Set for the meshes of a mesh replacement, whose vertices come from the mod rather than the game.
  bool isReplacementMesh = false;

  bool isDrawingToRaytracedRenderTarget = false;
  bool isUsingRaytracedRenderTarget = false;
  bool isRaytracedRenderTargetScreenSpace = false; // Rays teleport to the render target camera, instead of being projected with UV

  void setRaytracedRenderTarget(const Rc<DxvkImage>& pImage) {
    raytracedRenderTargetImage = pImage;
    raytracedRenderTargetDescriptorHash = pImage != nullptr ? pImage->getDescriptorHash() : kEmptyHash;
    isUsingRaytracedRenderTarget = pImage != nullptr;
    isRaytracedRenderTargetScreenSpace = false;
  }

  XXH64_hash_t getCapturedMaterialHash(XXH64_hash_t legacyMaterialHash) const {
    return isUsingRaytracedRenderTarget && raytracedRenderTargetDescriptorHash != kEmptyHash
      ? raytracedRenderTargetDescriptorHash : legacyMaterialHash;
  }

  template<typename LookupMaterial>
  std::shared_ptr<MaterialData> findMaterialReplacement(LookupMaterial&& lookupMaterial) const {
    auto pMaterial = lookupMaterial(getMaterialData().getHash());
    if (pMaterial == nullptr && isUsingRaytracedRenderTarget && raytracedRenderTargetDescriptorHash != kEmptyHash) {
      pMaterial = lookupMaterial(raytracedRenderTargetDescriptorHash);
    }
    return pMaterial;
  }

  bool isCameraMaterialDirty(const std::unordered_set<XXH64_hash_t>& dirtyMaterialHashes) const {
    return isUsingRaytracedRenderTarget && raytracedRenderTargetDescriptorHash != kEmptyHash &&
      dirtyMaterialHashes.count(raytracedRenderTargetDescriptorHash) != 0;
  }

  bool isRaytracedRenderTargetTexture(const TextureRef& texture) const {
    const auto* pImageView = texture.getImageView();
    return isUsingRaytracedRenderTarget && raytracedRenderTargetImage != nullptr &&
      pImageView != nullptr && pImageView->image() == raytracedRenderTargetImage;
  }

  // Retain the categorized resource independently of the primary albedo/opacity input.
  Rc<DxvkImage> raytracedRenderTargetImage;
  XXH64_hash_t raytracedRenderTargetDescriptorHash = kEmptyHash;

  // Set when the Sky category was assigned by skyAutoDetect heuristic
  // (as opposed to explicit methods like skyBoxTextures/skyBoxGeometries/skyMinZThreshold).
  // Used by tryHandleSky to optionally bypass cubemap rasterization for autoDetected sky,
  // since it may be world geometry that should go through reprojection instead.
  bool skyAutoDetected = false;

  void setupCategoriesForTexture();
  void setupCategoriesForGeometry();
  void setupCategoriesForHeuristics(uint32_t prevFrameSeenCamerasCount,
                                    std::vector<Vector3>& seenCameraPositions);

  template<typename... InstanceCategories>
  bool testCategoryFlags(InstanceCategories... cat) const { return categories.any(cat...); }

  void printDebugInfo(const char* name = "") const {
#ifdef REMIX_DEVELOPMENT
    Logger::warn(str::format(
      "DrawCallState ", name, "\n",
      "  address: ", this, "\n",
      "  drawCallID: ", drawCallID, "\n",
      "  cameraType: ", static_cast<int>(cameraType), "\n",
      "  usesVertexShader: ", usesVertexShader, "\n",
      "  usesPixelShader: ", usesPixelShader, "\n",
      "  stencilEnabled: ", stencilEnabled, "\n",
      "  zWriteEnable: ", zWriteEnable, "\n",
      "  zEnable: ", zEnable, "\n",
      "  minZ: ", minZ, "\n",
      "  maxZ: ", maxZ, "\n",
      "  isDrawingToRaytracedRenderTarget: ", isDrawingToRaytracedRenderTarget, "\n",
      "  isUsingRaytracedRenderTarget: ", isUsingRaytracedRenderTarget, "\n",
      "  categoryFlags: ", categories.raw(), "\n",
      "  hasTextureCoordinates: ", hasTextureCoordinates(), "\n",
      "  materialHash: 0x", std::hex, materialData.getHash(), std::dec));
    
    // Print geometry info
    Logger::warn("=== Geometry Info ===");
    Logger::warn(str::format(
      "  vertexCount: ", geometryData.vertexCount, "\n",
      "  indexCount: ", geometryData.indexCount, "\n",
      "  numBonesPerVertex: ", geometryData.numBonesPerVertex, "\n",
      "  topology: ", static_cast<int>(geometryData.topology), "\n",
      "  cullMode: ", static_cast<int>(geometryData.cullMode), "\n",
      "  frontFace: ", static_cast<int>(geometryData.frontFace), "\n",
      "  forceCullBit: ", geometryData.forceCullBit, "\n",
      "  externalMaterial: ", (geometryData.externalMaterial != nullptr ? "valid" : "null")));
    
    // Print transform info
    Logger::warn("=== Transform Info ===");
    Logger::warn(str::format(
      "  enableClipPlane: ", transformData.enableClipPlane, "\n",
      "  clipPlane: (", transformData.clipPlane.x, ", ", transformData.clipPlane.y, ", ", transformData.clipPlane.z, ", ", transformData.clipPlane.w, ")"));
    
    // Print skinning info
    Logger::warn("=== Skinning Info ===");
    Logger::warn(str::format(
      "  numBones: ", skinningData.numBones, "\n",
      "  numBonesPerVertex: ", skinningData.numBonesPerVertex, "\n",
      "  minBoneIndex: ", skinningData.minBoneIndex, "\n",
      "  boneHash: 0x", std::hex, skinningData.boneHash, std::dec));
    
    // Print fog info
    Logger::warn("=== Fog Info ===");
    Logger::warn(str::format(
      "  fogMode: ", fogState.mode, "\n",
      "  fogColor: (", fogState.color.x, ", ", fogState.color.y, ", ", fogState.color.z, ")\n",
      "  fogScale: ", fogState.scale, "\n",
      "  fogEnd: ", fogState.end, "\n",
      "  fogDensity: ", fogState.density));
    
    // Print material info
    Logger::warn("=== Material Info ===");
    materialData.printDebugInfo("(from DrawCallState)");
#endif
  }

  void overrideGeometryData(std::shared_ptr<const RasterGeometry> overriddenGeometryData) {
    overrides.geometryData = std::move(overriddenGeometryData);
  }

  void overrideCullMode(VkCullModeFlags overriddenCullMode) {
    overrides.cullMode = overriddenCullMode;
  }

  bool isGeometryOverriden() const {
    return overrides.geometryData != nullptr;
  }

private:
  friend struct D3D9Rtx;
  friend struct RemixAPIPrivateAccessor;

  bool finalizeGeometryHashes();
  void finalizeGeometryBoundingBox();
  void finalizeSkinningData(const RtCamera* pLastCamera);

  // NOTE: 'setCategory' can only add a category, it will not unset a bit
  void setCategory(InstanceCategories category, bool set);
  void removeCategory(InstanceCategories category);

  RasterGeometry geometryData;

  // Note: This represents the original material from the D3D9 side, which will always be a LegacyMaterialData
  // whereas the replacement material data used for rendering will be a full MaterialData.
  LegacyMaterialData materialData;

  DrawCallTransforms transformData;

  // Note: Set these pointers to nullptr when not used
  SkinningData skinningData;
  Future<SkinningData> futureSkinningData;

  FogState fogState;

  CategoryFlags categories = 0;

  // Overridden geometry (replaced or external) and states.
  // geometryData is an aliased shared pointer, and keeps the source MeshReplacement
  // alive until the DrawCallState is released.
  struct {
    std::shared_ptr<const RasterGeometry> geometryData;
    VkCullModeFlags cullMode = VK_CULL_MODE_FLAG_BITS_MAX_ENUM;
  } overrides;
};

 // A BLAS and its data buffer that can be pooled and used for various geometries
struct PooledBlas : public RcObject {
  Rc<DxvkAccelStructure> accelStructure;
  uint64_t accelerationStructureReference = 0;

  // Frame when this BLAS was last used in a TLAS
  uint32_t frameLastTouched = kInvalidFrameIndex;

  // Hash of a bound opacity micromap
  // Note: only used for tracking of OMMs for BLASes that belong to one geometry
  XXH64_hash_t opacityMicromapSourceHash = kEmptyHash;
  // Attachment presence from the actual last build, including dynamic BLASes returned to the pool.
  bool hasOmmAttachments = false;

  // Keep a copy of the build info so we can validate BLAS update compatibility
  VkAccelerationStructureBuildGeometryInfoKHR buildInfo = {};
  std::vector<uint32_t> primitiveCounts {};

  // Hash of the index topology that was last built into this BLAS.
  // Vulkan updates may change vertex positions, but not index values.
  XXH64_hash_t topologyHash = kEmptyHash;

  // Content hash of the geometry data that was last built into this BLAS.
  // When the merged BLAS content (geometry addresses + primitive counts) is
  // unchanged, the GPU build can be skipped entirely.
  XXH64_hash_t contentHash = kEmptyHash;

  // The frame of the last build, and the compacted size the GPU reported for it. The size is 0 until the report arrives.
  uint32_t frameLastBuilt = kInvalidFrameIndex;
  VkDeviceSize compactedSize = 0;
  // Set by a build that allows compaction, until the BLAS is compacted or compaction is known not to happen.
  bool awaitingCompaction = false;

  explicit PooledBlas();
  ~PooledBlas();

  // Returns the micromaps bound into this BLAS's build geometry (see OpacityMicromapManager::bindOpacityMicromap).
  const std::vector<Rc<DxvkOpacityMicromap>>& getBoundOmms() const { return m_boundOmms; }

  // Replaces the bound micromaps and updates their BLAS pin counts.
  void setBoundOmms(std::vector<Rc<DxvkOpacityMicromap>>&& omms);

private:
  // Strong references that keep the bound micromaps alive for as long as this BLAS is.
  std::vector<Rc<DxvkOpacityMicromap>> m_boundOmms;
};

// Information about a geometry, such as vertex buffers, and possibly a BLAS of its own for that geometry
struct BlasEntry {
  // input contains legacy or replacements (the data can be on CPU or GPU)
  //  - Data on CPU is guaranteed to be alive during draw call's submission.
  //  - Data can be made alive on CPU for longer with an explicit ref hold on it
  //  - For shader based games the data may contain various unsupported formats a game might deliver the data in. 
  //    That is converted and optimized in RtxGeometryUtils::interleaveGeometry. 
  //    Fixed function games always use supported buffer formats/encodings etc...
  DrawCallState input; 
  // modifiedGeometryData contains the same geometry as "input" but it (may) have been transformed (i.e.interleaved vertex data, 
  // converted to optimal vertex formats [we prefer float32], will always be a triangle list and could be skinned)
  // - Data is on GPU 
  // - Data is not directly mappable on CPU
  RaytraceGeometry modifiedGeometryData;

  // Frame when this geometry was seen for the first time
  uint32_t frameCreated = kInvalidFrameIndex;

  // Frame when this geometry was last used in a TLAS
  uint32_t frameLastTouched = kInvalidFrameIndex;

  // Frame when the vertex data of this geometry was last updated, used to detect static geometries
  uint32_t frameLastUpdated = kInvalidFrameIndex;

  // A BLAS of this geometry alone, when it is not merged with others.
  // This also holds a static BLAS, despite the name.
  struct DynamicBlas {
    Rc<PooledBlas> blas = nullptr;
    // Holds the geometry flags that the BLAS bakes in.
    VkGeometryFlagsKHR geometryFlags = 0;
    // Holds the frameLastUpdated that the BLAS was last built or updated with.
    // A geometry can change while all its instances are hidden, and this tells that its BLAS misses the change.
    uint32_t geometryFrame = kInvalidFrameIndex;
  };
  // Holds a BLAS for each set of geometry flags that the instances of this geometry use.
  std::vector<DynamicBlas> dynamicBlases;

  // Is true when this geometry gets a static BLAS under rtx.staticBlas: a BLAS of its own, built once for trace speed and compacted. Skinned geometries do not get one.
  // AccelManager decides it once per scene pass for all instances of the geometry, so that they all take the same route.
  // It only holds for the scene pass in staticBlasPass, so use AccelManager::isStaticBlas to read it.
  bool staticBlas = false;
  // Holds the scene pass that last decided staticBlas.
  uint32_t staticBlasPass = 0;
  // Records whether that pass changed staticBlas.
  bool staticBlasChanged = false;
  // Records whether, in that pass, an instance of this geometry gets a BLAS of its own without a static BLAS (AccelManager::requestsOwnBlas).
  // Only such a geometry, or one that had a static BLAS in the previous pass, can get a static BLAS.
  bool staticBlasOwnRequested = false;
  // Holds the scene pass in which an instance of this geometry splits it into one build geometry per billboard, to bind opacity micromaps per billboard.
  // A BLAS of its own holds one build geometry, so in that pass all instances of the geometry are merged, whatever their geometry flags.
  uint32_t splitLayoutPass = 0;

  std::vector<VkAccelerationStructureGeometryKHR> buildGeometries;
  std::vector<VkAccelerationStructureBuildRangeInfoKHR> buildRanges;
  // Holds the frameLastUpdated that buildGeometries and buildRanges were filled with.
  uint32_t buildGeometriesFrame = kInvalidFrameIndex;

  BlasEntry() = default;

  BlasEntry(const DrawCallState& input_);

  // Returns the BLAS for these geometry flags.
  // Adds one without a BLAS when there is none.
  DynamicBlas& getDynamicBlas(VkGeometryFlagsKHR geometryFlags) {
    for (DynamicBlas& dynamicBlas : dynamicBlases) {
      if (dynamicBlas.geometryFlags == geometryFlags) {
        return dynamicBlas;
      }
    }
    DynamicBlas& dynamicBlas = dynamicBlases.emplace_back();
    dynamicBlas.geometryFlags = geometryFlags;
    return dynamicBlas;
  }

  void cacheMaterial(const LegacyMaterialData& newMaterial) {
    if (input.getMaterialData().getHash() != newMaterial.getHash()) {
      m_materials.emplace(newMaterial.getHash(), newMaterial);
    }
  }

  const LegacyMaterialData& getMaterialData(XXH64_hash_t matHash) const {
    if (input.getMaterialData().getHash() == matHash) {
      return input.getMaterialData();
    }
    auto iter = m_materials.find(matHash);
    if (iter != m_materials.end()) {
      return iter->second;
    }
    assert(false); // tried to get a material that the BlasEntry doesn't know about.
    return input.getMaterialData();
  }

  void clearMaterialCache() {
    m_materials.clear();
  }

  void linkInstance(RtInstance* instance) {
    m_linkedInstances.insert(instance);
  }

  void unlinkInstance(RtInstance* instance);

  const std::unordered_set<RtInstance*>& getLinkedInstances() const { return m_linkedInstances; }

  void printDebugInfo(const char* name = "") const {
#ifdef REMIX_DEVELOPMENT
    Logger::warn(str::format(
      "BlasEntry ", name, "\n",
      "  address: ", this, "\n",
      "  frameCreated: ", frameCreated, "\n",
      "  frameLastTouched: ", frameLastTouched, "\n",
      "  frameLastUpdated: ", frameLastUpdated, "\n",
      "  vertexCount: ", modifiedGeometryData.vertexCount, "\n",
      "  indexCount: ", modifiedGeometryData.indexCount, "\n",
      "  linkedInstances: ", m_linkedInstances.size(), "\n",
      "  cachedMaterials: ", m_materials.size(), "\n",
      "  buildGeometries: ", buildGeometries.size(), "\n",
      "  buildRanges: ", buildRanges.size(), "\n",
      "  dynamicBlases: ", dynamicBlases.size()));
    
    // Print main material info
    Logger::warn("=== Main Material Info ===");
    input.getMaterialData().printDebugInfo("(main)");
    
    // Print cached materials info
    if (!m_materials.empty()) {
      Logger::warn("=== Cached Materials Info ===");
      for (const auto& [hash, material] : m_materials) {
        Logger::warn(str::format("Cached Material Hash: 0x", std::hex, hash, std::dec));
        material.printDebugInfo("(cached)");
      }
    }
#endif
  }

private:
  // Hash set instead of vector: unlink path used to be O(N) (std::find then
  // swap-and-pop), which became a hot spot when many same-geometry transient
  // instances share one BlasEntry — end-of-frame GC of N instances ran in
  // O(N²). Switching to a hash set makes unlink O(1) average. Insertion
  // ordering doesn't matter for any current consumer (size / empty are the
  // only read operations on this container).
  std::unordered_set<RtInstance*> m_linkedInstances;
  std::unordered_map<XXH64_hash_t, LegacyMaterialData> m_materials;
};

// Top-level acceleration structure
struct Tlas {
  enum Type : size_t {
    Opaque,
    Unordered,
    SSS,

    Count
  };

  VkBuildAccelerationStructureFlagsKHR flags = 0;
  Rc<DxvkAccelStructure> accelStructure = nullptr;
  Rc<DxvkAccelStructure> previousAccelStructure = nullptr;
};

enum class RtxGeometryStatus {
  Ignored,
  RayTraced,
  Rasterized
};

struct DxvkRaytracingInstanceState {
  Rc<DxvkBuffer> vsFixedFunctionCB;
  Rc<DxvkBuffer> psSharedStateCB;
  Rc<DxvkBuffer> vertexCaptureCB;
};

enum class RtxFramePassStage {
  FrameBegin,
  Volumetrics,
  SparseRendering,
  VolumeIntegrateRestirInitial,
  VolumeIntegrateRestirVisible,
  VolumeIntegrateRestirTemporal,
  VolumeIntegrateRestirSpatialResampling,
  VolumeIntegrateRaytracing,
  GBufferPrimaryRays,
  PSR,
  RTXDI_InitialTemporalReuse,
  RTXDI_SpatialReuse,
  NEE_Cache,
  DirectIntegration,
  RTXDI_ComputeGradients,
  IndirectIntegrationUpdate,
  IndirectIntegration,
  NEE_Integration,
  NRC,
  SHaRCUpdate,
  RTXDI_FilterGradients,
  RTXDI_ComputeConfidence,
  ReSTIR_GI_TemporalReuse,
  ReSTIR_GI_SpatialReuse,
  ReSTIR_GI_FinalShading,
  Demodulate,
  NRD,
  CompositionAlphaBlend,
  Composition,
  DLSS,
  DLSSRR,
  DLSSNR,
  NIS,
  XeSS,
  TAA,
  DustParticles,
  Bloom,
  PostFX,
  AutoExposure_Histogram,
  AutoExposure_Exposure,
  ToneMapping,
  FrameEnd
};

enum class RtxTextureExtentType {
  DownScaledExtent,
  TargetExtent,
  Custom
};

// Category of texture format base on the doc: https://registry.khronos.org/vulkan/specs/1.3-extensions/html/chap46.html#formats-compatibility-classes
// Note: We currently only categorize the uncompressed color textures
enum class RtxTextureFormatCompatibilityCategory : uint32_t {
  Color_Format_8_Bits,
  Color_Format_16_Bits,
  Color_Format_32_Bits,
  Color_Format_64_Bits,
  Color_Format_128_Bits,
  Color_Format_256_Bits,

  Count,
  InvalidFormatCompatibilityCategory = UINT32_MAX
};

} // namespace dxvk
