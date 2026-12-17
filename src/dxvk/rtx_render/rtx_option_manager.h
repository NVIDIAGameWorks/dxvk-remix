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

#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <algorithm>
#include <vector>

#include "../util/xxHash/xxhash.h"
#include "../util/util_export_macros.h"
#include "../util/util_fast_cache.h"
#include "rtx_option.h"  // For RtxOptionImpl static methods
#include "rtx_option_dynamic.h"

namespace dxvk {

  // Forward declarations
  class DxvkDevice;
  class Config;

  enum class ConfigFileLoadFailureBehavior {
    CreateEmptyLayer,
    Fail,
  };

  // Convert and clamp a dynamic RtxOptionLayer priority supplied as a float.
  inline uint32_t clampDynamicLayerPriority(float priorityValue) {
    if (!std::isfinite(priorityValue)) {
      return kMinDynamicRtxOptionLayerPriority;
    }

    const float roundedPriority = std::round(priorityValue);
    const float clampedPriority = std::clamp(
      roundedPriority,
      static_cast<float>(kMinDynamicRtxOptionLayerPriority),
      static_cast<float>(kMaxDynamicRtxOptionLayerPriority));
    return static_cast<uint32_t>(clampedPriority);
  }

  // Non-templated helper class for global RtxOption operations
  // Use this for static operations that don't depend on a specific option type
  // This is the central hub for:
  // - Global option registry management
  // - Dirty option tracking
  // - Bulk operations on all options
  // - Serialization (save/load)
  class RtxOptionManager {
  public:
    using RtxOptionMap = std::map<XXH64_hash_t, RtxOptionImpl*>;
    using RtxOptionLayerMap = std::map<RtxOptionLayerKey, std::unique_ptr<RtxOptionLayer>>;

    // ============================================================================
    // Global registry access
    // ============================================================================
    
    // Map of options that have pending value changes
    static fast_unordered_cache<RtxOptionImpl*>& getDirtyOptionMap();
    
    // Global registry of all option layers
    static RtxOptionLayerMap& getLayerRegistry();
    
    // Lookup a layer by its key
    static RtxOptionLayer* getLayer(const RtxOptionLayerKey& layerKey);

    // ============================================================================
    // Layer management
    // ============================================================================
    
    // System layers are created during RtxOptions bootstrap, before the CS thread exists.
    // After device creation, the layer registry and the layer request state belong to the CS thread.
    // s_layerMutex only guards the acquire and release bookkeeping.
    // A returned layer must be dereferenced only on the CS thread.
    // The Remix API reaches these functions through EmitCs, see "Runtime Control Through the Remix API" in documentation/RemixConfig.md.
    //
    // Lock order: the API write mutex, s_layerMutex, the update mutex, the registry write mutex,
    // and the registry snapshot mutex. A thread may take any of them, but only in this order.
    // Nothing else is taken while holding the value request queue, namespace registry or rejected-key mutexes.

    // Acquire a layer by config path and priority. Creates the layer if it doesn't exist.
    // Increments reference count. Each acquire must be matched with a release (for dynamic layers).
    // System layers (isSystemLayer=true) use reserved priorities and are never released.
    // Parameters:
    //   - configPath: Path to config file, or empty for programmatic layers
    //   - layerKey: Priority and name for the layer
    //   - blendStrength/blendThreshold: Blending parameters (default 1.0/0.1)
    //   - isSystemLayer: If true, validates priority is in system range; if false, clamps to dynamic range
    //   - config: Optional pre-loaded config (if null and configPath is set, loads from file)
    //   - initiallyEnabled: Enabled state of a newly created layer. A reused layer keeps its state.
    //   - fileLoadFailureBehavior: What happens when a manager-loaded config file is missing or cannot be read
    static RtxOptionLayer* acquireLayer(
      const std::string& configPath, const RtxOptionLayerKey& layerKey,
      float blendStrength = 1.0f, float blendThreshold = 0.1f,
      bool isSystemLayer = false, const Config* config = nullptr,
      bool initiallyEnabled = true,
      ConfigFileLoadFailureBehavior fileLoadFailureBehavior =
        ConfigFileLoadFailureBehavior::CreateEmptyLayer);
    
    // Release a previously acquired layer. Decrements the reference count.
    // When the count reaches zero, the layer is removed from the system.
    // Safe to call with nullptr (no-op).
    static void releaseLayer(const RtxOptionLayer* layer);

    // ============================================================================
    // Serialization
    // ============================================================================
    
    // Write all option values to config
    static void writeOptions(Config& options, const RtxOptionLayer* layer, bool changedOptionsOnly);
    
    // Generate markdown documentation for all options
    static bool writeMarkdownDocumentation(const char* outputMarkdownFilePath);
    
    // Load environment variable overrides for all options
    static void loadAllEnvironmentVariables();

    // ============================================================================
    // Bulk operations on all options
    // ============================================================================

    // Keeps Remix API writes out of code that reads or edits layer values without the update mutex.
    // applyPendingValues holds it while options resolve and onChange callbacks run, and the menus hold it while they update.
    // Code that holds it must not call setValueFromString. It is taken before s_layerMutex and the update mutex.
    // See documentation/RemixConfig.md, "RtxOptionManager".
    static std::mutex& getApiWriteMutex() { return s_apiWriteMutex; }

    static constexpr int32_t kMaxResolves = 4;

    // Apply all pending set() calls, synchronize dirty option layers, and invoke onChange callbacks
    // Call at end of frame in dxvk-cs thread
    // forceOnChange causes callbacks for all dirty options, even if the resolved value is unchanged
    // Must not be called while holding the API write mutex, s_layerMutex or the update mutex.
    static void applyPendingValues(DxvkDevice* device, bool forceOnChange);

    // Log all effective (resolved) RtxOption values
    static void logEffectiveValues();

    // Mark all options with onChange callbacks as dirty
    // Call once during initialization after all option layers are loaded
    static void markOptionsWithCallbacksDirty();

    // Remove all redundant values from a layer
    // A value is redundant if lower priority layers would resolve to the same value
    static size_t removeRedundantLayerValues(const RtxOptionLayer* layer);

    // When an RtxOption that is used during draw call translation is changed, this flag is set to true.
    // This flag is cleared at the start of SceneManager::onFrameEnd before processing any dirty options.
    // Call this only from the dxvk-cs thread.
    static bool isDrawcallTranslationInvalid();
    // Call this only from the dxvk-cs thread.
    static void clearDrawcallTranslationInvalid();

    // ============================================================================
    // Dynamic options (see documentation/RemixConfig.md, "Dynamic Option Namespaces")
    // ============================================================================

    // Registers a namespace and synchronously creates and resolves options for its keys in enabled layers.
    // Any thread, any time. Must not be called while holding s_layerMutex or the update mutex.
    static bool registerDynamicNamespace(const DynamicOptionNamespace& ns);

    // Validates and queues a value or removal for the next applyPendingValues. Without an explicit layer, the
    // target follows the namespace flags and the calling thread's RtxOptionLayerTarget, like RtxOption setters.
    // Requests are dropped if their layer is reloaded, cleared, disabled or replaced before they apply.
    // Must not be called while holding s_layerMutex or the update mutex.
    static DynamicOptionResult setDynamicValue(const std::string& key, const std::string& value, const RtxOptionLayer* layer = nullptr);
    static DynamicOptionResult clearDynamicValue(const std::string& key, const RtxOptionLayer* layer = nullptr);

    // Copies the resolved value of a dynamic option.
    // withOpinionsOnly: return nullopt unless some layer other than the default layer has a value.
    static std::optional<DynamicOptionValue> getDynamicValue(const std::string& key, bool withOpinionsOnly = false);

    // Copies the resolved value as conf-file text, using the namespace default for an unset key.
    // Logs nothing, so callers may poll it.
    // Returns NotOwned for a key that no option or namespace owns.
    // Returns InvalidArgument for a malformed namespace key.
    // Any thread. Must not be called while holding the update mutex.
    static DynamicOptionResult getResolvedValueAsString(const std::string& key, std::string& outValue);

    // Validates conf-file text for any option and writes it, for remixapi SetConfigVariable.
    // The value goes to the User Settings layer, or for an option or namespace flagged NoSave,
    // to the Derived Settings layer, where the runtime writes its own changes to it.
    // A static option's layer takes the value immediately, as with RtxOption setters, and it resolves at the next applyPendingValues.
    // Dynamic writes and all writes before the first update are queued for the next applyPendingValues.
    // Queued values are dropped if their layer is reloaded, cleared, disabled or replaced before they apply.
    // Waits while another thread holds the API write mutex.
    // Returns NotOwned for a key that no option or namespace owns.
    // Returns InvalidArgument for a malformed namespace key, or a value that does not parse.
    // Any thread. Must not be called while holding the API write mutex, s_layerMutex or the update mutex.
    static DynamicOptionResult setValueFromString(const std::string& key, const std::string& value);

    // Copies all dynamic options whose full name starts with prefix, sorted by full name.
    // withOpinionsOnly: skip options that have no value outside the default layer.
    static std::vector<DynamicOptionEntry> enumerateDynamicOptions(const std::string& prefix, bool withOpinionsOnly);

    // Creates options for keys of registered namespaces present in the layer's config.
    // Takes only leaf locks, so it is safe under whichever lock the layer's caller holds.
    static void discoverDynamicOptions(const RtxOptionLayer& layer);

  private:
    static std::mutex s_apiWriteMutex;
    static std::mutex s_layerMutex;
    static bool s_drawcallTranslationInvalid;
    
    // Remove a layer from the registry and all options (internal use only)
    static bool unregisterLayer(const RtxOptionLayer* layer);

    // Applies queued value requests. The caller holds the API write, layer and update mutexes.
    static void applyValueRequests();

    // Parses conf-file text into the option's value in the layer. Caller holds the update mutex.
    static void applyValueText(RtxOptionImpl& option, const RtxOptionLayer& layer, const std::string& key, const std::string& text);

    static DynamicOptionResult queueDynamicRequest(const std::string& key, const std::string* value, const RtxOptionLayer* layer);

    // True if any layer other than the default layer has a value. Caller holds the update mutex.
    static bool hasOpinion(const RtxOptionImpl& option);

    // Returns the option for key, creating an unpublished one in created if needed; nullptr on an
    // invalid suffix or hash collision. Caller holds the registry write mutex.
    static RtxOptionImpl* findOrCreateDynamicOptionLocked(const DynamicOptionNamespace& ns, const std::string& key,
                                                          std::vector<RtxOptionImpl*>& created);
  };

}  // namespace dxvk

// Export function for unit testing
extern "C" REMIXAPI bool writeMarkdownDocumentation(const char* outputMarkdownFilePath);
