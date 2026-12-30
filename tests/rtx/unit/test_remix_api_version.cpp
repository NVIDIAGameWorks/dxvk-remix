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

#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#define REMIX_WINAPI_NO_INCLUDE
#define REMIX_WINAPI_NO_LIBRARY_LOADER

#include <remix/remix.h>

#include "../../test_utils.h"
#include "../../../src/util/util_remix_api_version.h"

namespace dxvk {

  Logger Logger::s_instance("test_remix_api_version.log");

  namespace {

    constexpr uint8_t kCanary = 0xCD;
    constexpr size_t kCanaryBytes = 64;

    void require(bool condition, const char* pMessage) {
      if (!condition) {
        throw DxvkError(pMessage);
      }
    }

    remixapi_ErrorCode initialize(uint64_t version, void* pOut) {
      remixapi_InitializeLibraryInfo info = {};
      info.sType = REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO;
      info.version = version;
      return remixapi_InitializeLibrary(&info, static_cast<remixapi_Interface*>(pOut));
    }

    // A client allocates only the interface it knows, so the bytes behind it must stay untouched.
    // The client's part starts zeroed, so a null first or last pointer means that the runtime did not write it.
    void testClientInterfaceSize(uint64_t version, size_t clientBytes, const char* pMessage) {
      std::vector<uint8_t> buffer(sizeof(remixapi_Interface) + kCanaryBytes, kCanary);
      std::memset(buffer.data(), 0, clientBytes);
      require(initialize(version, buffer.data()) == REMIXAPI_ERROR_CODE_SUCCESS, pMessage);

      for (size_t i = clientBytes; i < buffer.size(); ++i) {
        require(buffer[i] == kCanary, pMessage);
      }

      void* pFirst = nullptr;
      void* pLast = nullptr;
      std::memcpy(&pFirst, buffer.data(), sizeof(void*));
      std::memcpy(&pLast, buffer.data() + clientBytes - sizeof(void*), sizeof(void*));
      require(pFirst != nullptr && pLast != nullptr, pMessage);
    }

    void testRejectedVersion(uint64_t version, const char* pMessage) {
      std::vector<uint8_t> buffer(sizeof(remixapi_Interface) + kCanaryBytes, kCanary);
      require(initialize(version, buffer.data()) == REMIXAPI_ERROR_CODE_INCOMPATIBLE_VERSION, pMessage);

      for (const uint8_t byte : buffer) {
        require(byte == kCanary, pMessage);
      }
    }

    constexpr uint64_t kRuntimeVersion = REMIXAPI_VERSION_MAKE(REMIXAPI_VERSION_MAJOR, REMIXAPI_VERSION_MINOR, REMIXAPI_VERSION_PATCH);
    constexpr size_t kCurrentInterfaceBytes = sizeof(remixapi_Interface);
    constexpr size_t kPreConfigLayerInterfaceBytes = offsetof(remixapi_Interface, AcquireConfigLayer);
    constexpr size_t kPreTextureFromMemoryInterfaceBytes = offsetof(remixapi_Interface, CreateTextureFromMemory);
    constexpr size_t kPreUpdateInterfaceBytes = offsetof(remixapi_Interface, UpdateTextureFromMemory);
    constexpr size_t kPreResolvedConfigInterfaceBytes = offsetof(remixapi_Interface, GetConfigVariableResolved);

    void testCompatibilityRule() {
      using remixapi_version::isClientVersionCompatible;

      for (uint64_t clientPatch = 0; clientPatch < 13; ++clientPatch) {
        for (uint64_t runtimePatch = 0; runtimePatch < 13; ++runtimePatch) {
          require(isClientVersionCompatible(REMIXAPI_VERSION_MAKE(0, 6, clientPatch), REMIXAPI_VERSION_MAKE(0, 6, runtimePatch)),
                  "0.6.x clients work with any 0.6.x runtime");
          require(!isClientVersionCompatible(REMIXAPI_VERSION_MAKE(0, 5, clientPatch), REMIXAPI_VERSION_MAKE(0, 6, runtimePatch)),
                  "0.5.x clients are rejected by 0.6.x runtimes");
          require(!isClientVersionCompatible(REMIXAPI_VERSION_MAKE(0, 7, clientPatch), REMIXAPI_VERSION_MAKE(0, 6, runtimePatch)),
                  "0.7.x clients are rejected by 0.6.x runtimes");
          require(isClientVersionCompatible(REMIXAPI_VERSION_MAKE(1, 1, clientPatch), REMIXAPI_VERSION_MAKE(1, 2, runtimePatch)),
                  "1.1.x clients work with 1.2.x runtimes");
          require(!isClientVersionCompatible(REMIXAPI_VERSION_MAKE(1, 3, clientPatch), REMIXAPI_VERSION_MAKE(1, 2, runtimePatch)),
                  "1.3.x clients are rejected by 1.2.x runtimes");
          require(!isClientVersionCompatible(REMIXAPI_VERSION_MAKE(0, 6, clientPatch), REMIXAPI_VERSION_MAKE(1, 6, runtimePatch)),
                  "0.x clients are rejected by 1.x runtimes");
        }
      }
    }

    void testWaterDisturbanceVersions() {
      constexpr uint64_t currentVersion = REMIXAPI_VERSION_MAKE(0, 7, 6);
      remixapi_Interface api = {};

      remixapi_WaterDisturbanceInfo info = {};
      info.sType = REMIXAPI_STRUCT_TYPE_WATER_DISTURBANCE_INFO;
      info.radius = 1.0f;
      const auto accepted = REMIXAPI_ERROR_CODE_REMIX_DEVICE_WAS_NOT_REGISTERED;
      const auto invalid = REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;

      constexpr remixapi_WaterDisturbanceFlags explicitClear = REMIXAPI_WATER_DISTURBANCE_BIT_SLUDGE_CLEAR_ENABLED;
      constexpr remixapi_WaterDisturbanceFlags unknown = 0x2u;
      const float inf = std::numeric_limits<float>::infinity();
      const float nan = std::numeric_limits<float>::quiet_NaN();

      for (uint64_t patch : { 3u, 4u, 5u }) {
        const uint64_t legacyVersion = REMIXAPI_VERSION_MAKE(0, 7, patch);
        require(initialize(legacyVersion, &api) == REMIXAPI_ERROR_CODE_SUCCESS, "legacy water interface initializes");
        info.flags = explicitClear;
        info.sludgeClearStrength = nan;
        for (float wave : { -1.0f, 0.0f, 1.0f }) {
          info.strength = wave;
          require(api.AddWaterDisturbance(&info) == accepted, "legacy ignores poisoned padding");
        }
        for (float wave : { -inf, inf, nan }) {
          info.strength = wave;
          require(api.AddWaterDisturbance(&info) == invalid, "legacy rejects nonfinite wave strength");
        }
      }

      require(initialize(currentVersion, &api) == REMIXAPI_ERROR_CODE_SUCCESS, "current water interface initializes");
      for (auto flags : { 0u, unknown, explicitClear, explicitClear | unknown }) {
        info.flags = flags;
        info.sludgeClearStrength = 1.0f;
        for (float wave : { -inf, inf, nan }) {
          info.strength = wave;
          require(api.AddWaterDisturbance(&info) == invalid, "current rejects nonfinite wave strength");
        }

        for (float wave : { -1.0f, 0.0f, 1.0f }) {
          info.strength = wave;
          for (float clear : { 0.0f, 1.0f }) {
            info.sludgeClearStrength = clear;
            require(api.AddWaterDisturbance(&info) == accepted, "independent finite strengths are accepted");
          }
          for (float clear : { -1.0f, -inf, inf, nan }) {
            info.sludgeClearStrength = clear;
            require(api.AddWaterDisturbance(&info) == ((flags & explicitClear) ? invalid : accepted),
                    "invalid clear strength is rejected only when explicit clearing is enabled");
          }
        }
      }
    }

    // Each interface must keep its own version, whichever client initialized last.
    void testMixedVersionClients() {
      remixapi_Interface legacyApi = {};
      remixapi_Interface currentApi = {};

      remixapi_WaterDisturbanceInfo info = {};
      info.sType = REMIXAPI_STRUCT_TYPE_WATER_DISTURBANCE_INFO;
      info.radius = 1.0f;
      info.strength = 1.0f;
      info.flags = REMIXAPI_WATER_DISTURBANCE_BIT_SLUDGE_CLEAR_ENABLED;
      info.sludgeClearStrength = std::numeric_limits<float>::quiet_NaN();
      const auto accepted = REMIXAPI_ERROR_CODE_REMIX_DEVICE_WAS_NOT_REGISTERED;
      const auto invalid = REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;

      for (bool legacyFirst : { true, false }) {
        if (legacyFirst) {
          require(initialize(REMIXAPI_VERSION_MAKE(0, 7, 5), &legacyApi) == REMIXAPI_ERROR_CODE_SUCCESS, "legacy client initializes");
          require(initialize(kRuntimeVersion, &currentApi) == REMIXAPI_ERROR_CODE_SUCCESS, "current client initializes");
        } else {
          require(initialize(kRuntimeVersion, &currentApi) == REMIXAPI_ERROR_CODE_SUCCESS, "current client initializes");
          require(initialize(REMIXAPI_VERSION_MAKE(0, 7, 5), &legacyApi) == REMIXAPI_ERROR_CODE_SUCCESS, "legacy client initializes");
        }
        require(legacyApi.AddWaterDisturbance(&info) == accepted, "a legacy client's padding is ignored after any initialization");
        require(currentApi.AddWaterDisturbance(&info) == invalid, "a current client's fields are read after any initialization");
      }
    }

    void testClientLightInfoFlags() {
      using remixapi_version::clientLightInfoFlags;

      remixapi_LightInfo info = {};
      info.flags = REMIXAPI_LIGHT_INFO_FLAG_BIT_NO_PLAYER_MODEL_SHADOW | REMIXAPI_LIGHT_INFO_FLAG_BIT_NO_VIEW_MODEL_SHADOW;
      require(clientLightInfoFlags(info, REMIXAPI_VERSION_MAKE(0, 7, 4)) == 0, "a 0.7.4 client's light flags are padding and read as 0");
      require(clientLightInfoFlags(info, REMIXAPI_VERSION_MAKE(0, 7, 5)) == info.flags, "a 0.7.5 client's light flags are read");
      require(clientLightInfoFlags(info, kRuntimeVersion) == info.flags, "a current client's light flags are read");
    }

    void testClientParticleThinning() {
      using remixapi_version::clientHasParticleThinning;

      require(!clientHasParticleThinning(REMIXAPI_VERSION_MAKE(0, 7, 6)), "a 0.7.6 client's particle struct ends before the thinning fields");
      require(clientHasParticleThinning(REMIXAPI_VERSION_MAKE(0, 7, 7)), "a 0.7.7 client's thinning fields are read");
      require(clientHasParticleThinning(kRuntimeVersion), "a current client's thinning fields are read");
    }

    void testClientInterfaceSizes() {
      using remixapi_version::clientInterfaceSize;

      for (uint64_t patch = 0; patch <= REMIXAPI_VERSION_PATCH; ++patch) {
        const uint64_t version = REMIXAPI_VERSION_MAKE(0, 7, patch);
        const size_t expected = patch < 1 ? kPreConfigLayerInterfaceBytes
                              : patch < 2 ? kPreTextureFromMemoryInterfaceBytes
                              : patch < 3 ? kPreUpdateInterfaceBytes
                              : patch < 4 ? kPreResolvedConfigInterfaceBytes
                              : kCurrentInterfaceBytes;
        require(clientInterfaceSize(version) == expected, "clientInterfaceSize matches the client's patch");
      }
    }

  }

  void testVersions() {
    testCompatibilityRule();
    testClientInterfaceSizes();
    testWaterDisturbanceVersions();
    testMixedVersionClients();
    testClientLightInfoFlags();
    testClientParticleThinning();

    testClientInterfaceSize(REMIXAPI_VERSION_MAKE(0, 7, 0), kPreConfigLayerInterfaceBytes, "0.7.0 client keeps its canary");
    testClientInterfaceSize(REMIXAPI_VERSION_MAKE(0, 7, 1), kPreTextureFromMemoryInterfaceBytes, "0.7.1 client keeps its canary");
    testClientInterfaceSize(REMIXAPI_VERSION_MAKE(0, 7, 2), kPreUpdateInterfaceBytes, "0.7.2 client keeps its canary");
    testClientInterfaceSize(REMIXAPI_VERSION_MAKE(0, 7, 3), kPreResolvedConfigInterfaceBytes, "0.7.3 client keeps its canary");
    testClientInterfaceSize(REMIXAPI_VERSION_MAKE(0, 7, 4), kCurrentInterfaceBytes, "0.7.4 client keeps its canary");
    testClientInterfaceSize(REMIXAPI_VERSION_MAKE(0, 7, 5), kCurrentInterfaceBytes, "0.7.5 client keeps its canary");
    testClientInterfaceSize(kRuntimeVersion, kCurrentInterfaceBytes, "client at the runtime's version");
    testClientInterfaceSize(kRuntimeVersion + 1, kCurrentInterfaceBytes, "client with a newer patch");

    remix::Interface api = {};
    require(api.UpdateTextureFromMemory({}).status() == REMIXAPI_ERROR_CODE_NOT_INITIALIZED, "an older runtime has no update function");
    require(initialize(kRuntimeVersion, &api.m_CInterface) == REMIXAPI_ERROR_CODE_SUCCESS, "the current C++ client initializes");
    require(api.UpdateTextureFromMemory({}).status() == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "the wrapper forwards a malformed batch");

    testRejectedVersion(REMIXAPI_VERSION_MAKE(0, REMIXAPI_VERSION_MINOR + 1, 0), "next minor is rejected");
    testRejectedVersion(REMIXAPI_VERSION_MAKE(0, REMIXAPI_VERSION_MINOR - 1, 0), "older minor is rejected");
    testRejectedVersion(REMIXAPI_VERSION_MAKE(0, 6, 14), "0.6.x is rejected");
  }

}

int main() {
  try {
    dxvk::testVersions();
  } catch (const dxvk::DxvkError& error) {
    std::cerr << "TEST FAILED: " << error.message() << std::endl;
    return -1;
  } catch (const std::exception& error) {
    std::cerr << "TEST FAILED with exception: " << error.what() << std::endl;
    return -1;
  }

  std::cout << "All Remix API version tests passed." << std::endl;
  return 0;
}
