/*
* Copyright (c) 2023, NVIDIA CORPORATION. All rights reserved.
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

#include <algorithm>
#include <unordered_map>
#include <vector>
#include <windows.h>

#include "dxvk_include.h"
#include "dxvk_shader.h"

#include "../spirv/spirv_code_buffer.h"
#include "../spirv/spirv_compression.h"

#if defined(RTX_USE_PACKAGED_SHADERS)
#include "rtx_shader_package.h"
#endif

// Note: Define Shader Classes within an unnamed namespace to avoid violating One Definition Rule 
//  where multiple Shader Classes with same names could be defined across different cpp causing
//  definition aliasing.

// Helper macros for managed shader
// Defining RTX_TEST_SHADER_SOURCE_FORCE_EMBED embeds the shader code even in packaged builds.
// It is meant for unit test shaders, which are not part of the shader package.
#if defined(RTX_USE_PACKAGED_SHADERS) && !defined(RTX_TEST_SHADER_SOURCE_FORCE_EMBED)
#define PLACE_SHADER_CODE(code) \
  static const uint32_t* getStaticCodeData() { return nullptr; } \
  static size_t getStaticCodeSize() { return 0; }
#else
#define PLACE_SHADER_CODE(code) \
  static const uint32_t* getStaticCodeData() { return code; } \
  static size_t getStaticCodeSize() { return sizeof(code); }
#endif

#define SHADER_SOURCE(className, stage, code) \
public: \
  PLACE_SHADER_CODE(code) \
  static const char* getName() { return #code; } \
  static const VkShaderStageFlagBits getStage() { return stage; } \
  static Rc<DxvkShader> getShader() { \
    return ShaderManager::getInstance()->getShader<className>(); \
   } \
  struct Ctor { Ctor() { if (getStage() == VK_SHADER_STAGE_COMPUTE_BIT) AutoShaderPipelinePrewarmer::registerComputeShaderForPrewarm([]{ return className::getShader(); }); }}; \
  static Ctor ctor;

#define PREWARM_SHADER_PIPELINE(className) \
  className::Ctor className::ctor

#if defined(RTX_USE_PACKAGED_SHADERS) && !defined(RTX_TEST_SHADER_SOURCE_FORCE_EMBED)
#define GET_SHADER_VARIANT(stage, className, code) \
  ShaderManager::getInstance()->getShaderVariant<className>(stage, 0, nullptr, #code)
#else
#define GET_SHADER_VARIANT(stage, className, code) \
  ShaderManager::getInstance()->getShaderVariant<className>(stage, sizeof(code), code, #code)
#endif

#define BINDLESS_ENABLED() static const bool requiresGlobalExtraLayout() { return true; }

#define BEGIN_PARAMETER() \
private: \
  inline static std::vector<dxvk::DxvkResourceSlot> resourceSlotList = {

#define END_PARAMETER() }; \
public: \
  static std::vector<dxvk::DxvkResourceSlot> getResourceSlots() { return resourceSlotList; }

// Slang: RaytracingAccelerationStructure
// GLSL: accelerationStructureEXT 
#define ACCELERATION_STRUCTURE(binding)     { binding, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR },

// Slang: StructuredBuffer<...>
// GLSL: readonly buffer {...};
#define STRUCTURED_BUFFER(binding)          { binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER },

// Slang: RWStructuredBuffer<...>
// GLSL: buffer {...};
#define RW_STRUCTURED_BUFFER(binding)       { binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_IMAGE_VIEW_TYPE_MAX_ENUM, VK_ACCESS_SHADER_WRITE_BIT },

// Slang: Texture2DArray
// GLSL: uniform texture2DArray
#define TEXTURE2DARRAY(binding)             { binding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_IMAGE_VIEW_TYPE_2D_ARRAY },

// Slang: ConstantBuffer<...>
// GLSL: uniform { ... }
#define CONSTANT_BUFFER(binding)            { binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER },

// Slang: RWTexture3D<...> (note: there's no readonly qualifier in Slang)
// GLSL: readonly image3D
#define RW_TEXTURE3D_READONLY(binding)      { binding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_VIEW_TYPE_3D },

// Slang: RWTexture3D<...>
// GLSL: image3D
#define RW_TEXTURE3D(binding)               { binding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_VIEW_TYPE_3D, VK_ACCESS_SHADER_WRITE_BIT },

// Slang: RWTexture2D<...> (note: there's no readonly qualifier in Slang)
// GLSL: readonly image2D
#define RW_TEXTURE2D_READONLY(binding)      { binding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_VIEW_TYPE_2D },

// Slang: RWTexture2D<...>
// GLSL: image2D
#define RW_TEXTURE2D(binding)               { binding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_WRITE_BIT },

// Slang: RWTexture2DArray<...>
// GLSL: image2DArray
#define RW_TEXTURE2DARRAY(binding)          { binding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_ACCESS_SHADER_WRITE_BIT },

// Slang: RWTexture1D<...>
// GLSL: readonly image1D
#define RW_TEXTURE1D_READONLY(binding)      { binding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_VIEW_TYPE_1D },

// Slang: RWTexture1D<...>
// GLSL: image1D
#define RW_TEXTURE1D(binding)                 { binding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_VIEW_TYPE_1D, VK_ACCESS_SHADER_WRITE_BIT },

// Slang: Sampler3D<...> (combined texture-sampler)
// GLSL: uniform sampler3D
#define SAMPLER3D(binding)                  { binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_3D },

// Slang: Sampler2D<...> (combined texture-sampler)
// GLSL: uniform sampler2D
#define SAMPLER2D(binding)                  { binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D },

// Slang: Sampler2DArray<...> (combined texture-sampler)
// GLSL: uniform sampler2DArray
#define SAMPLER2DARRAY(binding)             { binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D_ARRAY },

// Slang: Sampler1D<...> (combined texture-sampler)
// GLSL: uniform sampler1D
#define SAMPLER1D(binding)                  { binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_1D },

// Slang: SamplerCube<...> (combined texture-sampler)
// GLSL: uniform samplerCube
#define SAMPLERCUBE(binding)                { binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_CUBE },

// Slang: SamplerState (just the sampler)
// GLSL: uniform sampler
#define SAMPLER(binding)                    { binding, VK_DESCRIPTOR_TYPE_SAMPLER },

// Slang: Texture3D<...> (just the texture)
// GLSL: uniform texture3D
#define TEXTURE3D(binding)                  { binding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_IMAGE_VIEW_TYPE_3D },

// Slang: Texture2D<...> (just the texture)
// GLSL: uniform texture2D
#define TEXTURE2D(binding)                  { binding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_IMAGE_VIEW_TYPE_2D },

#define INTERFACE_INPUT_SLOTS(n)            static const uint32_t getInterfaceInputSlots() { return n; }
#define INTERFACE_OUTPUT_SLOTS(n)           static const uint32_t getInterfaceOutputSlots() { return n; }

#define PUSH_CONSTANTS(data) \
static const uint32_t getPushBufferSize() { return sizeof(data); }

namespace dxvk {

  class DxvkDevice;
  class RtxContext;

  class ManagedShader {
  public:
    static const bool requiresGlobalExtraLayout() { return false; }
    static const uint32_t getPushBufferSize() { return 0; }
    static const uint32_t getInterfaceInputSlots() { return 0; }
    static const uint32_t getInterfaceOutputSlots() { return 0; }
  };

  // This is a helper for pre-warming pipelines with the driver.
  // Shaders are registered statically during init time, and the list is then processed in RtxInitializer
  // Currently only compute shaders are supported (as they are single shader pipelines).  RT and graphics shaders 
  // require a matching/building at instance time.
  // Generally this isn't a problem, without the prewarmer shaders will still execute as normal, but they may incur a hitch
  // when compiled on the hot path (i.e. inline with draw calls).
  class AutoShaderPipelinePrewarmer {
    inline static dxvk::mutex s_listMutex;
    inline static std::vector<std::function<Rc<DxvkShader>()>> s_shaderGetters;
    inline static bool s_prewarmed = false;

  public:
    static void registerComputeShaderForPrewarm(std::function<Rc<DxvkShader>()> getShader) {
      std::lock_guard lock(s_listMutex);

      if (s_prewarmed) {
        Logger::debug("Attempted to prewarm shader after prewarming was complete.");
        return;
      }

      s_shaderGetters.push_back(getShader);
    }

    static void prewarmComputePipelines(DxvkPipelineManager& pipelineManager) {
      std::lock_guard lock(s_listMutex);

      for (auto& shaderGetter : s_shaderGetters) {
        // Note: This is not just a get operation, it will also create the shader if it does not already exist and schedule a pipeline for compilation
        // which is why it can be used for prewarming like this.
        Rc<DxvkShader> shader = shaderGetter();

        // Currently automatic prewarm only applies to compute shaders
        if (shader->stage() != VK_SHADER_STAGE_COMPUTE_BIT) {
          Logger::warn(str::format("Attempted to prewarm shader (name=", shader->debugName(), ", stage=", shader->stage(), ") when currently only automatic prewarming for compute shaders is supported."));
        }
      }

      s_shaderGetters.clear();
      s_prewarmed = true;
    }
  };

  class ShaderManager {
  public:
    enum class ShaderReloadPhase {
      Idle,
      SPIRVRecompilation,
      ShaderRecreation,
    };

    enum class ShaderReloadStatus {
      Unknown,
      Failure,
      Success,
    };

    ShaderManager(const ShaderManager& other) = delete;
    ShaderManager(ShaderManager&& other) noexcept = delete;
    ShaderManager& operator=(const ShaderManager& other) = delete;
    ShaderManager& operator=(ShaderManager&& other) noexcept = delete;

    static ShaderManager* getInstance();
    static void destroyInstance();

    void setDevice(DxvkDevice* device) {
      m_device = device;
    }

    void addGlobalExtraLayout(const VkDescriptorSetLayout extraLayout) {
      m_extraLayouts.push_back(extraLayout);
    }

    template<typename T>
    Rc<DxvkShader> getShader() {
      return getShaderVariant<T>(T::getStage(), T::getStaticCodeSize(), T::getStaticCodeData(), T::getName());
    }

    template<typename T>
    Rc<DxvkShader> getShaderVariant(VkShaderStageFlagBits stage, size_t codeSize, const uint32_t* staticCode, const char* name) {
      std::string shaderName = name;
      
      m_shaderMapLock.lock();

      auto pShaderPair = m_shaderMap.find(shaderName);
      if (pShaderPair == m_shaderMap.end()) {
        m_shaderMapLock.unlock();

        // Create a new shader
        ShaderInfo info;
        info.m_name = name;
        info.m_shaderType = stage;
        info.m_pushBufferSize = T::getPushBufferSize();
        info.m_requiresExtraLayout = T::requiresGlobalExtraLayout();
        info.m_slots = T::getResourceSlots();
        info.m_staticCode = getSpirvCode(name, codeSize, staticCode);
        info.m_interfaceInputs = T::getInterfaceInputSlots();
        info.m_interfaceOutputs = T::getInterfaceOutputSlots();

#ifdef REMIX_SHADER_DEBUG_INFO_PATH
        loadDebugSpirv(info);
#endif

        Rc<DxvkShader> shader = createShader(info);
        // The shader keeps its own copy of the code, and a reload reads fresh code from disk.
        info.m_staticCode = SpirvCodeBuffer();

        std::lock_guard lock(m_shaderMapLock);
        // Another thread may have added the same variant while this one was creating it. The shader that is in the map is
        // the one to use, because pipelines are matched by the identity of their shaders and a second copy would make a duplicate pipeline.
        pShaderPair = m_shaderMap.find(shaderName);
        if (pShaderPair == m_shaderMap.end()) {
          info.m_shader.push_back(findOrRegisterShader(shader, info));
          m_shaderMap[shaderName] = info;
          pShaderPair = m_shaderMap.find(shaderName);
        }

        Rc<DxvkShader> mappedShader = pShaderPair->second.m_shader.back();
        return mappedShader;
      } else {
        Rc<DxvkShader> mappedShader = pShaderPair->second.m_shader.back();
        m_shaderMapLock.unlock();
        return mappedShader;
      }
    }

#ifdef REMIX_DEVELOPMENT
    // Updates the Shader Manager, should be called every frame.
    void update();

    // Requests shaders to be reloaded via the runtime shader recompilation system. This call may block on SPIR-V shader compilation if rtx.shader.asyncSpirVRecompilation
    // is set to false. Note that in either case some blocking will occur either on this call or on update when the driver compiles the SPIR-V to ISA.
    // This function should not be called if getShaderReloadPhase returns a non-Idle phase as this indicates shader reloading is already in progress.
    // See getLastShaderReloadStatus for information about the reloading process after this function has been called, though do note results may take some time to
    // become available if asynchronous SPIR-V compilation is used.
    void requestReloadShaders();
    // Gets the current phase of the runtime shader recompilation system.
    ShaderReloadPhase getShaderReloadPhase() const;
    // Gets the status of the last shader reload request. Unknown generally indicates no reload request has started or one is in progress, whereas Success/Failure indicate
    // if the reload was successful or not.
    ShaderReloadStatus getLastShaderReloadStatus() const;
#endif

  private:

    struct ShaderInfo {
      std::vector<Rc<DxvkShader>> m_shader;
      std::vector<dxvk::DxvkResourceSlot> m_slots;
      SpirvCodeBuffer m_staticCode;
      const char* m_name;
      uint32_t m_pushBufferSize;
      bool m_requiresExtraLayout;
      VkShaderStageFlagBits m_shaderType;
      uint32_t m_interfaceInputs;
      uint32_t m_interfaceOutputs;
    };

    // Records a shared shader and the layout that variants reusing it must match.
    struct SharedShader {
      Rc<DxvkShader> m_shader;
      std::vector<dxvk::DxvkResourceSlot> m_slots;
      uint32_t m_pushBufferSize;
      bool m_requiresExtraLayout;
      uint32_t m_interfaceInputs;
      uint32_t m_interfaceOutputs;
    };

    ShaderManager();
    ~ShaderManager();

    // Returns the static code when it is available.
    // Returns the code of the shader with the given name from rtx_shaders.pkg when the static code is a nullptr.
    // Returns an empty buffer when the package or the shader is missing.
    SpirvCodeBuffer getSpirvCode(const char* name, size_t codeSize, const uint32_t* staticCode);

    // Must be called with m_shaderMapLock held.
    // Returns the shared shader with the given key and the same layout as info.
    // Returns nullptr when there is none.
    Rc<DxvkShader> findSharedShader(const DxvkShaderKey& key, const ShaderInfo& info) const {
      const auto sameSlot = [](const dxvk::DxvkResourceSlot& a, const dxvk::DxvkResourceSlot& b) {
        return a.slot == b.slot && a.type == b.type && a.view == b.view && a.access == b.access && a.count == b.count && a.flags == b.flags;
      };

      const auto [first, last] = m_sharedShaders.equal_range(key.hash());
      for (auto it = first; it != last; ++it) {
        const SharedShader& shared = it->second;
        if (shared.m_shader->getShaderKey().eq(key) &&
            shared.m_pushBufferSize == info.m_pushBufferSize &&
            shared.m_requiresExtraLayout == info.m_requiresExtraLayout &&
            shared.m_interfaceInputs == info.m_interfaceInputs &&
            shared.m_interfaceOutputs == info.m_interfaceOutputs &&
            std::equal(shared.m_slots.begin(), shared.m_slots.end(), info.m_slots.begin(), info.m_slots.end(), sameSlot)) {
          return shared.m_shader;
        }
      }

      return nullptr;
    }

    // Variants with identical SPIR-V and layout share one shader, so they all use its prewarmed pipeline.
    // Must be called with m_shaderMapLock held.
    // Returns the shared shader that matches info.
    // Returns shader, after registering it with the device, when there is none.
    Rc<DxvkShader> findOrRegisterShader(const Rc<DxvkShader>& shader, const ShaderInfo& info) {
      Rc<DxvkShader> sharedShader = findSharedShader(shader->getShaderKey(), info);
      if (sharedShader != nullptr) {
        return sharedShader;
      }

      m_device->registerShader(shader, true);
      m_sharedShaders.emplace(shader->getShaderKey().hash(), SharedShader { shader, info.m_slots, info.m_pushBufferSize, info.m_requiresExtraLayout, info.m_interfaceInputs, info.m_interfaceOutputs });
      return shader;
    }

    // Returns a shader that is not registered with the device yet. See findOrRegisterShader.
    Rc<DxvkShader> createShader(const ShaderInfo& info) {
      DxvkShaderOptions options;

      if (info.m_requiresExtraLayout) {
        options.extraLayouts = m_extraLayouts;
      }

      Rc<DxvkShader> shader = new DxvkShader(info.m_shaderType,
        info.m_slots.size(), info.m_slots.data(), { info.m_interfaceInputs, info.m_interfaceOutputs, 0u, info.m_pushBufferSize }, info.m_staticCode,
        options, DxvkShaderConstData());

      shader->setDebugName(info.m_name);
      shader->generateShaderKey(info.m_staticCode);

      return shader;
    }

#ifdef REMIX_SHADER_DEBUG_INFO_PATH
    // Replaces the embedded SPIR-V with the build's debug info version when that file exists.
    // See the enable_shader_debug_info Meson option.
    static void loadDebugSpirv(ShaderInfo& info);
#endif

#ifdef REMIX_DEVELOPMENT
    // Allocates a change notification to watch the shader directory for changes. This function can be called even if
    // the change notification is already allocated and no new allocation will be done. Returns true if the allocation
    // was successful or the change notification was already allocated, false otherwise.
    bool allocateShaderChangeNotification();
    // Frees the change notification. This function can be called even if the change notification is already freed.
    void freeShaderChangeNotification();
    // Returns true if the shadersChanged parameter was written to, false if an error occured.
    // If shadersChanged was written to, a value of true indicates one or more files in the shader directory have changed since the last time it was checked, false otherwise.
    bool checkShaderChangeNotification(bool& shadersChanged);

    // Dispatches a process to recompile shaders to SPIR-V binaries. Returns true if the process was created successfully, false otherwise.
    bool dispatchSpirVRecompilation();
    // Tries to get the results from a currently active SPIR-V recompilation process, meaning this function must only be called when getShaderReloadPhase
    // is in the SPIR-V recompilation phase. If blockUntilCompletion is set to true, this function will block until the process completes and a result
    // is available. The completed parameter will be set to true if the process is complete (always will be the case when blocking) and indicate that a
    // result has been written to the result parameter. The result parameter when written to will indicate if the process returned a successful exit code
    // or not, a success indicating that SPIR-V binaries should be ready to process. Returns true if the query succeeded, false otherwise. Note that neither
    // completed nor result will be written to if an error occured and false is returned.
    bool tryGetSpirVRecompilationResults(bool blockUntilCompletion, bool& completed, bool& result);
    // Logs the standard output and error information from the SPIR-V compilation process.
    void logSpirVRecompilationOutput() const;
    // Frees handles associated with the SPIR-V recompilation process. This must only be called when getShaderReloadPhase is in the SPIR-V recompilation phase,
    // and ideally only after the process has exited (or been terminated).
    void freeSpirVRecompilationHandles();
    // Abruptly terminates the SPIR-V recompilation process. This should only be used in error conditions or when the result of the recompilation is no
    // longer important.
    void terminateSpirVRecompilation();

    // Re-creates shaders in the Shader manager based on SPIR-V binaries written to disk by the SPIR-V recompilation process.
    void recreateShaders();

    // Tries to finalize the shader reloading process after a request to reload shaders has been submitted via requestReloadShaders. Can either be blocking or
    // non-blocking depending on the blockUntilComplete parameter. If non-blocking this call may not do anything if work is not yet ready to be finalized.
    // After the shader reloading is finalized however, new recreated shaders should be ready to use if no errors have occured.
    void tryFinalizeReloadShaders(bool blockUntilComplete);
#endif

    static ShaderManager* s_instance;

    // General State

    DxvkDevice* m_device;

    std::vector<VkDescriptorSetLayout> m_extraLayouts;

    std::unordered_map<std::string, ShaderInfo> m_shaderMap;
    // Maps shader key hashes to shared shaders. Access it only with m_shaderMapLock held.
    std::unordered_multimap<size_t, SharedShader> m_sharedShaders;
    dxvk::mutex m_shaderMapLock;

#if defined(RTX_USE_PACKAGED_SHADERS)
    ShaderPackage m_shaderPackage;
#endif

    // Runtime Shader Recompilation State

#ifdef REMIX_DEVELOPMENT
    bool m_recompileShadersOnLaunch;
    HANDLE m_shaderChangeNotificationObject{ NULL };

    // The current phase of the runtime shader recompilation system.
    ShaderReloadPhase m_shaderReloadPhase{ ShaderReloadPhase::Idle };
    // The status of the last shader reload, if any. Will be set to unknown if no reload has occured or if one is in progress.
    ShaderReloadStatus m_lastShaderReloadStatus{ ShaderReloadStatus::Unknown };
    HANDLE m_spirVRecompilationOutputReadPipe;
    HANDLE m_spirVRecompilationOutputWritePipe;
    PROCESS_INFORMATION m_spirVRecompilationDispatchInformation;
#endif
  };
}