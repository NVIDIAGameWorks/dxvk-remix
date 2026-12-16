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

#pragma once

#include <memory>
#include <mutex>
#include <queue>
#include <unordered_map>
#include <vector>

#include "../../util/thread.h"
#include "../../util/rc/util_rc_ptr.h"
#include "../../util/sync/sync_signal.h"
#include "rtx_sparse_unique_cache.h"
#include "rtx_common_object.h"
#include "rtx_texture_streaming.h"

namespace dxvk {
  class DxvkContext;
  struct ManagedTexture;
  struct AsyncRunner;
  struct AsyncRunner_RTXIO;

  struct SamplerFeedback {
    dxvk::mutex                     m_idToTexture_mutex{};
    std::vector<Rc<ManagedTexture>> m_idToTexture{};
    std::unique_ptr<uint16_t[]>     m_related;         // by stamp, the related stamps its feedback also reaches
    std::unique_ptr<uint32_t[]>     m_levelSums;       // by stamp and feedback level, see decodeLevelSums

    // Variables needed for optimization
    std::atomic_uint16_t  m_idToTexture_count{ 0 };

    bool shareSampledNeed(uint16_t sampledStamp, uint16_t relatedStamp);
    uint32_t decodeLevelSums(const uint32_t* feedbackBuffer);
  };

  class RtxTextureManager : public CommonDeviceObject {
  public:
    explicit RtxTextureManager(DxvkDevice* device);
    ~RtxTextureManager() = default;

    RtxTextureManager(const RtxTextureManager&) = delete;
    RtxTextureManager(RtxTextureManager&&) noexcept = delete;
    RtxTextureManager& operator=(const RtxTextureManager&) = delete;
    RtxTextureManager& operator=(RtxTextureManager&&) noexcept = delete;

    void startAsync();

    // Joins the async runner threads, which read and write texture data and hold device resources.
    void onDestroy() override;

    /**
      * \return Linearized table of textures in the texture cache.
      */
    const std::vector<TextureRef>& getTextureTable() const {
      return m_textureCache.getObjectTable();
    }

    /**
      * \return Count of replacement ManagedTextures currently retained by at least one live
      *         instance.  Updated at 0->1 and 1->0 ref-count transitions so this is O(1).
      */
    uint32_t getActiveReplacementTextures() const {
      return m_retainedCount.load(std::memory_order_relaxed);
    }

    /**
      * \brief Preloads a texture asset with the specified color space and context.
      * \param [in] assetData Asset data to preload.
      * \param [in] colorSpace Color space of the texture.
      * \param [in] forceLoad Force the asset to be loaded, even if it's already been loaded.
      * \return Pointer to the loaded texture resource.
    */
    Rc<ManagedTexture> preloadTextureAsset(const Rc<AssetData>& assetData, ColorSpace colorSpace, bool forceLoad);

    // Returns true when the adapter can upload and sample a texture asset of the format.
    static bool isFormatSupported(const DxvkAdapter& adapter, VkFormat format);

    /**
      * \brief Adds a texture to the resource manager.
      * \param [in] inputTexture The texture to be added.
      * \param [in] associatedFeedbackStamp A sampler feedback stamp from which to inherit a sampled mip count (written on GPU).
      * \param [in] withFeedback False for a pass no shader reports sampler feedback for (sky, particle birth masks):
      *             until the next streaming update the texture is in the scene and needs all its mips.
      * \param [out] textureIndexOut Index of the added texture in resource table.
      */
    void addTexture(const TextureRef&  inputTexture, uint16_t associatedFeedbackStamp, bool withFeedback, uint32_t& textureIndexOut);

    /**
      * \brief Submit staging-to-device texture uploads, that are currently ready from async thread.
      */
    void submitTexturesToDeviceLocal(DxvkContext* ctx, DxvkBarrierSet& execBarriers, DxvkBarrierSet& execAcquires);

    /**
      * \brief Clears texture cache when scene is absent.
      */
    void clear();

    // Incremented whenever clear() empties m_textureCache. SceneManager compares this
    // against m_textureCacheGenerationValidForPreserve to gate the preserve draw path.
    uint32_t getTextureCacheGeneration() const {
      return m_textureCacheGeneration;
    }

    void prepareSamplerFeedback(DxvkContext* ctx);
    void copySamplerFeedbackToHost(DxvkContext* ctx);

    /**
      * \brief Runs the texture streaming policy on a frame's sampler feedback and applies its mip requests.
      * \param [in] feedbackBuffer The previous frame's sampler feedback, or null without one.
      */
    void updateStreaming(const uint32_t* feedbackBuffer);

    /**
      * \brief Returns a unique hash key for the resource manager.
      * \return A unique hash key.
      */
    static XXH64_hash_t getUniqueKey();

    inline static bool getShowProgress() {
      return showProgress();
    }

    // Ref counting for texture lifetime: increment when a surface material is bound to an instance,
    // decrement when the instance is destroyed or its material changes. GC evicts textures at zero.
    void retainTexture(uint32_t textureIndex);
    void releaseTexture(uint32_t textureIndex);

    // Called from SceneManager::clear() after all instances have been destroyed. Asserts that
    // every ManagedTexture ref count is zero, meaning instance lifecycle drove all retains
    // to release. A non-zero count means a retain/release is mismatched somewhere.
    void assertAllRefCountsZero();

    // Do not use. This is here temporarily for WAR for REMIX-1557
    void releaseTexture(TextureRef& textureRef) {
      m_textureCache.free(textureRef);
    }

    void requestHotReload(const Rc<ManagedTexture>& tex);
    void processAllHotReloadRequests();

  private:
    void scheduleTextureLoad(const Rc<ManagedTexture>& texture, bool async, bool forceUnload = false);
    void updateSamplerFeedback(const Rc<ManagedTexture>& tex, uint16_t associatedFeedbackStamp);

  private:
    struct TextureHashFn {
      size_t operator() (const TextureRef& tex) const {
        return tex.getUniqueKey();
      }
    };
    struct TextureEquality {
      bool operator()(const TextureRef& lhs, const TextureRef& rhs) const {
        return lhs.getUniqueKey() == rhs.getUniqueKey();
      }
    };
    SparseUniqueCache<TextureRef, TextureHashFn, TextureEquality> m_textureCache;
    uint32_t m_textureCacheGeneration = 0;
    std::atomic<uint32_t> m_retainedCount { 0 }; // replacement textures (ManagedTexture) with m_refCount > 0

    AsyncRunner*       m_asyncThread;
    AsyncRunner_RTXIO* m_asyncThread_rtxio;

    fast_unordered_cache<Rc<ManagedTexture>> m_assetHashToTextures;
    dxvk::mutex m_assetHashToTextures_mutex;

    SamplerFeedback m_sf = {};
    uint32_t m_feedbackReadFrame = 0; // the frame after the last sampler feedback copy to the host: it reads the copy
    TextureStreaming m_streaming;
    bool m_streamingWithFeedback = true; // the sampler feedback option the policy's records were made with

    RTX_OPTION("rtx.texturemanager", bool, showProgress, false, "Show texture loading progress in the HUD.");

    struct RcManagedTextureHash {
      std::size_t operator()(const Rc<ManagedTexture>& w) const noexcept { return std::hash<void*>{}(w.ptr()); }
    };

    dxvk::mutex m_hotreloadMutex{};
    std::unordered_set<Rc<ManagedTexture>, RcManagedTextureHash> m_hotreloadRequests{};
  };

} // namespace dxvk
