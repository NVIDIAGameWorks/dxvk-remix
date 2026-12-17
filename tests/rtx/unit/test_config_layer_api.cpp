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

// Tests config variables through the exported API. Without a D3D device, config layer
// calls stop at the device check, so the tests also exercise the layer manager directly.

#include "../../../public/include/remix/remix_c.h"
#include "../../../public/include/remix/remix.h"

#include "../../../src/dxvk/dxvk_context.h"
#include "../../../src/dxvk/dxvk_device.h"
#include "../../../src/dxvk/dxvk_instance.h"
#include "../../../src/dxvk/imgui/dxvk_imgui.h"
#include "../../../src/dxvk/imgui/imgui_internal.h"
#include "../../../src/dxvk/rtx_render/rtx_option.h"
#include "../../../src/dxvk/rtx_render/rtx_option_layer.h"
#include "../../../src/dxvk/rtx_render/rtx_option_manager.h"
#include "../../../src/dxvk/rtx_render/rtx_options.h"
#include "../../../src/dxvk/rtx_render/rtx_remix_api_buffer.h"
#include "../../../src/util/util_env.h"

#include "../../test_utils.h"
#include "test_device_guard.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace dxvk {
  // Logger needed by shared code used in this unit test.
  Logger Logger::s_instance("test_config_layer_api.log");

namespace config_layer_api_test {

  #define TEST_ASSERT(condition, message) \
    do { \
      if (!(condition)) { \
        std::ostringstream oss; \
        oss << "FAILED: " << __FUNCTION__ << " line " << __LINE__ << ": " << message; \
        throw DxvkError(oss.str()); \
      } \
    } while (0)

  #define TEST_ASSERT_RESULT(expression, expected, message) \
    do { \
      const remixapi_ErrorCode actualResult = (expression); \
      if (actualResult != (expected)) { \
        std::ostringstream oss; \
        oss << "FAILED: " << __FUNCTION__ << " line " << __LINE__ << ": " << message \
            << " (expected " << static_cast<int>(expected) \
            << ", got " << static_cast<int>(actualResult) << ")"; \
        throw DxvkError(oss.str()); \
      } \
    } while (0)

  #define TEST_ASSERT_FLOAT_EQ(a, b, epsilon, message) \
    TEST_ASSERT(std::abs((a) - (b)) < (epsilon), message)

  remixapi_Interface g_exportedApi = {};

  // Defined after TestConfigLayerOptions, whose options it edits.
  void onResolveChainChange(DxvkDevice* device);

  class TestConfigLayerOptions {
  public:
    RTX_OPTION("rtx.test.configLayer", float, testFloat, 1.0f, "Test float option for config layer API");
    RTX_OPTION("rtx.test.configLayer", int32_t, testInt, 100, "Test int option for config layer API");

    enum class TestEnum { First = 0, Second = 3 };
    RTX_OPTION("rtx.test.configLayer", bool, testBool, true, "Test bool option for config reads");
    RTX_OPTION("rtx.test.configLayer", TestEnum, testEnum, TestEnum::Second, "Test enum option for config reads");
    RTX_OPTION("rtx.test.configLayer", Vector3, testVector, Vector3(1.0f, 2.5f, -3.0f), "Test vector option for config reads");
    RTX_OPTION("rtx.test.configLayer", float, testPrecision, 0.21405728f, "Test float option for config read precision");
    RTX_OPTION_FLAG("rtx.test.configLayer", int32_t, testNoSave, 0, RtxOptionFlags::NoSave, "Test NoSave option for config writes");
    RTX_OPTION("rtx.test.configLayer", int32_t, testEarly, 0, "Test int option for config writes before initialization");
    RTX_OPTION("rtx.test.configLayer", fast_unordered_set, testHashes, {}, "Test hash set option for config write ordering");
    RTX_OPTION("rtx.test.configLayer", std::vector<XXH64_hash_t>, testHashVector, {}, "Test ordered hash writes");
    RTX_OPTION("rtx.test.configLayer", int32_t, testThreaded, 0, "Test int option for config writes from another thread");
    RTX_OPTION("rtx.test.configLayer", int32_t, testMenuWrite, 0, "Test int option for config writes while the menus update");
    RTX_OPTION_ARGS("rtx.test.configLayer", int32_t, testResolveChain, 0, "Test int option whose onChange callback runs in every resolve pass",
                    args.onChangeCallback = &onResolveChainChange);
    RTX_OPTION("rtx.test.configLayer", int32_t, testResolveWrite, 0, "Test int option for config writes during option resolution");
  };

  // Runs in the onChange callback of the last resolve pass.
  std::function<void()> g_onLastResolvePass;

  // Each pass's callback changes the option again, so one change runs every resolve pass.
  void onResolveChainChange(DxvkDevice* device) {
    const int32_t pass = TestConfigLayerOptions::testResolveChain();
    if (pass < RtxOptionManager::kMaxResolves) {
      TestConfigLayerOptions::testResolveChain.setDeferred(pass + 1);
    } else if (g_onLastResolvePass) {
      g_onLastResolvePass();
    }
  }

  // Long enough for an API write that nothing holds up to finish.
  constexpr std::chrono::milliseconds kWriteWait { 200 };

  // Start the timeout only after the writer has checked that the menu or resolve pass holds the lock.
  std::future<DynamicOptionResult> writeOnAnotherThread(const std::string& key, const std::string& value) {
    std::promise<bool> lockHeld;
    auto checked = lockHeld.get_future();
    auto write = std::async(std::launch::async, [key, value, lockHeld = std::move(lockHeld)]() mutable {
      {
        std::unique_lock<std::mutex> lock(RtxOptionManager::getApiWriteMutex(), std::try_to_lock);
        lockHeld.set_value(!lock.owns_lock());
      }
      return RtxOptionManager::setValueFromString(key, value);
    });
    TEST_ASSERT(checked.get(), "The update should hold the API write mutex when the writer starts");
    return write;
  }

  std::string getTestPath(const char* filename) {
    return std::filesystem::absolute(filename).lexically_normal().string();
  }

  void cleanupTestFile(const std::string& path) {
    if (std::filesystem::exists(path)) {
      std::filesystem::remove(path);
    }
  }

  void writeConfig(const std::string& path, const std::string& contents) {
    std::ofstream conf(path);
    TEST_ASSERT(conf.is_open(), "Test config should be writable");
    conf << contents;
  }

  RtxOptionLayer* acquireTestLayer(
    const std::string& configPath,
    float priority,
    float blendThreshold) {
    const RtxOptionLayerKey layerKey = {
      clampDynamicLayerPriority(priority), configPath
    };
    return RtxOptionManager::acquireLayer(
      configPath, layerKey, 0.0f, blendThreshold,
      false, nullptr, false,
      ConfigFileLoadFailureBehavior::Fail);
  }

  void requestTestLayerBlending(
    RtxOptionLayer* layer,
    float strength,
    float blendThreshold) {
    layer->requestEnabled(true);
    layer->requestBlendStrength(strength);
    layer->requestBlendThreshold(blendThreshold);
  }

  void resolveFrame() {
    RtxOptionManager::applyPendingValues(nullptr, false);
  }

  // Reads a value the way GetConfigVariableResolved does. The exported table reaches d3d9.dll, whose
  // configuration this device-less test never loads, so values are read at the manager.
  std::string readValue(const std::string& key) {
    std::string value;
    TEST_ASSERT(RtxOptionManager::getResolvedValueAsString(key, value) == DynamicOptionResult::Success,
                "Reading '" << key << "' should succeed");
    return value;
  }

  // Runs before the system layers exist, as a SetConfigVariable call before Startup does.
  void writeBeforeInitialization() {
    TEST_ASSERT(RtxOptionManager::setValueFromString("rtx.test.configLayer.testEarly", "7") == DynamicOptionResult::Success,
                "A write before initialization should be accepted");
    for (const char* pair : { "0x1, 0x2", "0x3, 0x4" }) {
      TEST_ASSERT(RtxOptionManager::setValueFromString("rtx.rayPortalModelTextureHashes", pair) == DynamicOptionResult::Success,
                  "A portal pair should be accepted before initialization");
    }
  }

  void initializeTestEnvironment() {
    RtxOptionLayer::initializeSystemLayers();
    RtxOptionImpl::setInitialized(true);
    RtxOptionManager::applyPendingValues(nullptr, true);

    remixapi_InitializeLibraryInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO;
    info.version = REMIXAPI_VERSION_MAKE(
      REMIXAPI_VERSION_MAJOR,
      REMIXAPI_VERSION_MINOR,
      REMIXAPI_VERSION_PATCH);
    TEST_ASSERT_RESULT(
      remixapi_InitializeLibrary(&info, &g_exportedApi),
      REMIXAPI_ERROR_CODE_SUCCESS,
      "remixapi_InitializeLibrary should return the public function table");
  }

  void testInterfaceRegistration() {
    std::cout << "Testing: Public interface registration..." << std::endl;

    TEST_ASSERT(g_exportedApi.AcquireConfigLayer != nullptr, "AcquireConfigLayer should be exported");
    TEST_ASSERT(g_exportedApi.SetConfigLayerBlending != nullptr, "SetConfigLayerBlending should be exported");
    TEST_ASSERT(g_exportedApi.ReleaseConfigLayer != nullptr, "ReleaseConfigLayer should be exported");
    TEST_ASSERT(g_exportedApi.SetConfigVariable != nullptr, "SetConfigVariable should be exported");
    TEST_ASSERT(g_exportedApi.GetConfigVariableResolved != nullptr, "GetConfigVariableResolved should be exported");

    std::cout << "  PASSED" << std::endl;
  }

  void testConfigVariableBoundary() {
    std::cout << "Testing: Exported config calls validate arguments and reads require loaded options..." << std::endl;

    char value[16] = {};
    remixapi_ConfigVariableResolvedInfo info = remixapi_ConfigVariableResolvedInfo_init();
    info.key = "rtx.test.configLayer.testInt";
    info.value = value;
    info.valueSize = sizeof(value);
    TEST_ASSERT_RESULT(
      g_exportedApi.GetConfigVariableResolved(nullptr),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "A null info should be rejected");

    remixapi_ConfigVariableResolvedInfo badInfo = info;
    badInfo.sType = REMIXAPI_STRUCT_TYPE_PRESENT_INFO;
    TEST_ASSERT_RESULT(
      g_exportedApi.GetConfigVariableResolved(&badInfo),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "A wrong sType should be rejected");
    badInfo = info;
    badInfo.key = nullptr;
    TEST_ASSERT_RESULT(
      g_exportedApi.GetConfigVariableResolved(&badInfo),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "A null key should be rejected");
    badInfo.key = "";
    TEST_ASSERT_RESULT(
      g_exportedApi.GetConfigVariableResolved(&badInfo),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "An empty key should be rejected");

    TEST_ASSERT_RESULT(g_exportedApi.SetConfigVariable(nullptr, "1"), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
                       "A null key should be rejected on write");
    TEST_ASSERT_RESULT(g_exportedApi.SetConfigVariable("", "1"), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
                       "An empty key should be rejected on write");
    TEST_ASSERT_RESULT(g_exportedApi.SetConfigVariable("rtx.showUI", nullptr), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
                       "A null value should be rejected");
    TEST_ASSERT_RESULT(g_exportedApi.SetConfigVariable("rtx.showUI", "invalid"), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
                       "An invalid value should be rejected before startup");
    TEST_ASSERT_RESULT(g_exportedApi.SetConfigVariable("rtx.test.unknownOption", "1"), REMIXAPI_ERROR_CODE_GENERAL_FAILURE,
                       "An unknown key should fail before startup");

    // The exported table reaches d3d9.dll, whose configuration this test never loads.
    TEST_ASSERT_RESULT(
      g_exportedApi.GetConfigVariableResolved(&info),
      REMIXAPI_ERROR_CODE_NOT_INITIALIZED,
      "A read before the library loads its configuration should report NOT_INITIALIZED");

    std::cout << "  PASSED" << std::endl;
  }

  // Fills the buffer with a sentinel and returns the copy result, so callers can check what was written.
  remixapi_ErrorCode copyIntoSentinel(std::string_view text, char (&buffer)[8], uint32_t capacity, uint32_t& size) {
    std::memset(buffer, '#', sizeof(buffer));
    size = capacity;
    return copyTextToBuffer(text, buffer, &size);
  }

  bool isSentinel(const char (&buffer)[8]) {
    return std::all_of(std::begin(buffer), std::end(buffer), [](char c) { return c == '#'; });
  }

  void testTextBufferContract() {
    std::cout << "Testing: Text getters report the size they need and copy only into a large enough buffer..." << std::endl;

    uint32_t size = 0;
    TEST_ASSERT_RESULT(copyTextToBuffer("abc", nullptr, &size), REMIXAPI_ERROR_CODE_SUCCESS,
                       "A null buffer should query the size");
    TEST_ASSERT(size == 4, "The size should include the terminator");

    char buffer[8];
    TEST_ASSERT_RESULT(copyIntoSentinel("abc", buffer, 0, size), REMIXAPI_ERROR_CODE_BUFFER_TOO_SMALL,
                       "A zero capacity should be too small");
    TEST_ASSERT(size == 4 && isSentinel(buffer), "A zero capacity should report the size and write nothing");
    TEST_ASSERT_RESULT(copyIntoSentinel("abc", buffer, 3, size), REMIXAPI_ERROR_CODE_BUFFER_TOO_SMALL,
                       "A capacity without room for the terminator should be too small");
    TEST_ASSERT(size == 4 && isSentinel(buffer), "A capacity one byte short should report the size and write nothing");

    TEST_ASSERT_RESULT(copyIntoSentinel("abc", buffer, 4, size), REMIXAPI_ERROR_CODE_SUCCESS,
                       "A capacity that fits the terminator exactly should succeed");
    TEST_ASSERT(size == 4 && std::memcmp(buffer, "abc", 4) == 0, "The text should be copied with its terminator");
    TEST_ASSERT(buffer[4] == '#', "Nothing should be written past the terminator");

    TEST_ASSERT_RESULT(copyIntoSentinel("", buffer, 0, size), REMIXAPI_ERROR_CODE_BUFFER_TOO_SMALL,
                       "An empty value should still need room for the terminator");
    TEST_ASSERT(size == 1 && isSentinel(buffer), "An empty value should report a size of one");
    TEST_ASSERT_RESULT(copyIntoSentinel("", buffer, 1, size), REMIXAPI_ERROR_CODE_SUCCESS,
                       "An empty value should fit in one byte");
    TEST_ASSERT(size == 1 && buffer[0] == '\0' && buffer[1] == '#', "An empty value should copy only the terminator");

    std::cout << "  PASSED" << std::endl;
  }

  // Stands in for the C getter in the wrapper tests. Each call reports the next scripted value,
  // so a value can grow between the wrapper's retries.
  struct ScriptedGetter {
    std::vector<std::string> values;
    size_t calls = 0;
  };
  ScriptedGetter g_scriptedGetter;

  remixapi_ErrorCode REMIXAPI_CALL scriptedGetConfigVariableResolved(remixapi_ConfigVariableResolvedInfo* info) {
    if (info->sType != REMIXAPI_STRUCT_TYPE_CONFIG_VARIABLE_RESOLVED_INFO || std::string_view(info->key) != "rtx.test.key") {
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    }
    const std::vector<std::string>& values = g_scriptedGetter.values;
    const std::string& value = values[std::min(g_scriptedGetter.calls, values.size() - 1)];
    ++g_scriptedGetter.calls;
    return copyTextToBuffer(value, info->value, &info->valueSize);
  }

  // Returns nullopt when the wrapper reports an error.
  std::optional<std::string> readThroughWrapper(std::vector<std::string> values) {
    g_scriptedGetter = { std::move(values), 0 };
    remix::Interface api;
    api.m_CInterface.GetConfigVariableResolved = scriptedGetConfigVariableResolved;
    remix::Result<std::string> result = api.GetConfigVariableResolved("rtx.test.key");
    if (!result) {
      return std::nullopt;
    }
    return result.value();
  }

  void testWrapperRetries() {
    std::cout << "Testing: The C++ wrapper retries until its buffer fits the value..." << std::endl;

    remix::Interface olderRuntime;
    TEST_ASSERT_RESULT(olderRuntime.GetConfigVariableResolved("rtx.test.key").status(), REMIXAPI_ERROR_CODE_NOT_INITIALIZED,
                       "A missing getter should report NOT_INITIALIZED");

    std::optional<std::string> result = readThroughWrapper({ "short" });
    TEST_ASSERT(result == "short" && g_scriptedGetter.calls == 1,
                "A value that fits the first buffer should take one call");

    result = readThroughWrapper({ "" });
    TEST_ASSERT(result == "", "An empty value should read as an empty string");

    const std::string longValue(100, 'x');
    result = readThroughWrapper({ longValue });
    TEST_ASSERT(result == longValue && g_scriptedGetter.calls == 2,
                "A value longer than the first buffer should take one retry");

    const std::string grownValue(200, 'y');
    result = readThroughWrapper({ longValue, grownValue });
    TEST_ASSERT(result == grownValue && g_scriptedGetter.calls == 3,
                "A value that grows between retries should be retried until it fits");

    std::cout << "  PASSED" << std::endl;
  }

  void testResolvedValueFormatting() {
    std::cout << "Testing: Option values read as conf-file text..." << std::endl;

    TEST_ASSERT(readValue("rtx.test.configLayer.testBool") == "True",
                "Booleans should read as True or False");
    TEST_ASSERT(readValue("rtx.test.configLayer.testEnum") == "3",
                "Enums should read as their integer value");
    TEST_ASSERT(readValue("rtx.test.configLayer.testVector") == "1, 2.5, -3",
                "Vectors should read as comma-separated components");
    TEST_ASSERT(readValue("rtx.test.configLayer.testPrecision") == "0.214057",
                "Floats should read with 6 significant digits");

    std::string value;
    TEST_ASSERT(RtxOptionManager::getResolvedValueAsString("rtx.test.configLayer.noSuchOption", value) == DynamicOptionResult::NotOwned,
                "A key that no option or namespace owns should be rejected");

    std::cout << "  PASSED" << std::endl;
  }

  void testResolvedValueAcrossLayers(const std::string& confPath) {
    std::cout << "Testing: Option values read as resolved across layers..." << std::endl;

    const std::string floatKey = "rtx.test.configLayer.testFloat";
    const std::string intKey = "rtx.test.configLayer.testInt";
    RtxOptionLayer* layer = acquireTestLayer(confPath, 5000.0f, 0.5f);
    TEST_ASSERT(layer != nullptr, "Manager acquire should return a layer");

    requestTestLayerBlending(layer, 1.0f, 0.5f);
    TEST_ASSERT(readValue(intKey) == "100", "A layer should not be readable before option resolution");
    resolveFrame();
    TEST_ASSERT(readValue(intKey) == "500", "A full-strength layer should set the integer");
    TEST_ASSERT(readValue(floatKey) == "5", "A full-strength layer should set the float");

    requestTestLayerBlending(layer, 0.5f, 0.5f);
    resolveFrame();
    TEST_ASSERT(readValue(floatKey) == "3", "The float should read its blended value");
    TEST_ASSERT(readValue(intKey) == "500", "The integer should stay on at the threshold");

    RtxOptionManager::releaseLayer(layer);
    resolveFrame();
    TEST_ASSERT(readValue(floatKey) == "1", "The float should read its default after release");
    TEST_ASSERT(readValue(intKey) == "100", "The integer should read its default after release");

    std::cout << "  PASSED" << std::endl;
  }

  void testResolvedValueDynamicNamespace() {
    std::cout << "Testing: Dynamic namespace keys read, and API writes read back after resolution..." << std::endl;

    DynamicOptionNamespace ns;
    ns.prefix = "rtx.test.configRead.";
    ns.type = OptionType::Float;
    ns.defaultValue = "1.50";
    ns.description = "Test namespace for config reads.";
    TEST_ASSERT(RtxOptionManager::registerDynamicNamespace(ns), "The test namespace should register");

    std::string value;
    TEST_ASSERT(readValue("rtx.test.configRead.unset") == "1.5",
                "A key no layer sets should read the namespace default as a resolved value would");
    TEST_ASSERT(RtxOptionImpl::getOptionByFullName("rtx.test.configRead.unset") == nullptr, "Reading a default should not create an option");
    TEST_ASSERT(RtxOptionManager::getResolvedValueAsString("rtx.test.configRead.bad-key", value) == DynamicOptionResult::InvalidArgument,
                "A malformed key in a namespace should be rejected");

    const std::string key = "rtx.test.configRead.set";
    TEST_ASSERT(RtxOptionManager::setValueFromString(key, "2.25") == DynamicOptionResult::Success,
                "A value in the namespace should be accepted");
    TEST_ASSERT(readValue(key) == "1.5", "A write should not be readable before option resolution");
    resolveFrame();
    TEST_ASSERT(readValue(key) == "2.25", "A write should be readable after option resolution");

    const std::string original = readValue(key);
    TEST_ASSERT(RtxOptionManager::setValueFromString(key, original) == DynamicOptionResult::Success,
                "A value read should be accepted as a write");
    resolveFrame();
    TEST_ASSERT(readValue(key) == original, "Writing a read value back should resolve to the same text");

    TEST_ASSERT(RtxOptionManager::clearDynamicValue(key, RtxOptionLayer::getUserLayer()) == DynamicOptionResult::Success,
                "The written value should be clearable");
    resolveFrame();
    TEST_ASSERT(readValue(key) == "1.5", "A cleared dynamic option should read the namespace default");

    std::cout << "  PASSED" << std::endl;
  }

  void testSetValueRoutesNoSaveToDerived() {
    std::cout << "Testing: API writes to NoSave options land where the runtime's own writes do..." << std::endl;

    const std::string key = "rtx.test.configLayer.testNoSave";
    const RtxOptionImpl* option = RtxOptionImpl::getOptionByFullName(key);
    TEST_ASSERT(option != nullptr, "The NoSave test option should be registered");
    TEST_ASSERT(RtxOptionManager::setValueFromString(key, "2") == DynamicOptionResult::Success,
                "A NoSave option should accept a write");
    resolveFrame();
    TEST_ASSERT(option->hasValueInLayer(RtxOptionLayer::getDerivedLayer()), "A NoSave write should land in the Derived layer");
    TEST_ASSERT(!option->hasValueInLayer(RtxOptionLayer::getUserLayer()), "A NoSave write should not land in the User layer");
    TEST_ASSERT(readValue(key) == "2", "The API write should resolve");

    // The runtime's menus write under a User edit target, which NoSave also routes to the Derived layer.
    {
      RtxOptionLayerTarget target(RtxOptionEditTarget::User);
      TestConfigLayerOptions::testNoSave.setDeferred(0);
    }
    resolveFrame();
    TEST_ASSERT(readValue(key) == "0", "A later runtime write should replace the API write");

    TEST_ASSERT(RtxOptionManager::setValueFromString(key, "1") == DynamicOptionResult::Success,
                "A NoSave option should accept another write");
    resolveFrame();
    TEST_ASSERT(readValue(key) == "1", "A later API write should replace the runtime write");

    TestConfigLayerOptions::testNoSave.clearImmediately(RtxOptionLayer::getDerivedLayer());
    resolveFrame();

    std::cout << "  PASSED" << std::endl;
  }

  void testApiAndRuntimeWritesKeepOrder() {
    std::cout << "Testing: API writes and runtime writes to one layer apply in call order without an option update between them..." << std::endl;

    const std::string key = "rtx.test.configLayer.testNoSave";
    const RtxOptionImpl* option = RtxOptionImpl::getOptionByFullName(key);
    const RtxOptionLayer* derivedLayer = RtxOptionLayer::getDerivedLayer();

    TEST_ASSERT(RtxOptionManager::setValueFromString(key, "2") == DynamicOptionResult::Success, "A NoSave option should accept a write");
    TestConfigLayerOptions::testNoSave.setDeferred(3);
    resolveFrame();
    TEST_ASSERT(readValue(key) == "3", "A runtime write should replace an API write made before it");

    TestConfigLayerOptions::testNoSave.setDeferred(4);
    TEST_ASSERT(RtxOptionManager::setValueFromString(key, "5") == DynamicOptionResult::Success, "A NoSave option should accept another write");
    resolveFrame();
    TEST_ASSERT(readValue(key) == "5", "An API write should replace a runtime write made before it");

    TEST_ASSERT(RtxOptionManager::setValueFromString(key, "6") == DynamicOptionResult::Success, "A NoSave option should accept a third write");
    TestConfigLayerOptions::testNoSave.clearImmediately(derivedLayer);
    resolveFrame();
    TEST_ASSERT(!option->hasValueInLayer(derivedLayer), "A runtime clear should remove an API write made before it");
    TEST_ASSERT(readValue(key) == "0", "A cleared option should read its default");

    // A partial edit after an API write must keep the written value.
    const std::string hashKey = "rtx.test.configLayer.testHashes";
    const RtxOptionLayer* userLayer = RtxOptionLayer::getUserLayer();
    TEST_ASSERT(RtxOptionManager::setValueFromString(hashKey, "0x1111111111111111, 0x2222222222222222") == DynamicOptionResult::Success,
                "A hash set option should accept a write");
    TestConfigLayerOptions::testHashes.addHash(0x3333333333333333ull, userLayer);
    resolveFrame();
    TEST_ASSERT(TestConfigLayerOptions::testHashes.containsHash(0x1111111111111111ull) &&
                TestConfigLayerOptions::testHashes.containsHash(0x2222222222222222ull),
                "A runtime hash edit should keep the hashes of an API write made before it");
    TEST_ASSERT(TestConfigLayerOptions::testHashes.containsHash(0x3333333333333333ull),
                "A runtime hash edit should apply after an API write made before it");

    TestConfigLayerOptions::testHashes.removeHash(0x4, userLayer);
    const std::string vectorKey = "rtx.test.configLayer.testHashVector";
    for (const auto& hashListKey : { hashKey, vectorKey }) {
      TEST_ASSERT(RtxOptionManager::setValueFromString(hashListKey, "0x2, 0x1") == DynamicOptionResult::Success,
                  "The first list should be accepted");
      TEST_ASSERT(RtxOptionManager::setValueFromString(hashListKey, "0x2") == DynamicOptionResult::Success,
                  "The second list should be accepted");
      TEST_ASSERT(RtxOptionManager::setValueFromString(hashListKey, "0x3, invalid") == DynamicOptionResult::InvalidArgument,
                  "A bad second hash should reject the whole list");
    }
    resolveFrame();
    const GenericValue* pHashes = TestConfigLayerOptions::testHashesObject().getGenericValue(userLayer);
    TEST_ASSERT(pHashes && pHashes->hashSet->hasPositive(0x3333333333333333ull) && pHashes->hashSet->hasNegative(0x4),
                "API writes should keep the layer's existing additions and removals");
    TEST_ASSERT(pHashes->hashSet->hasPositive(0x1) && pHashes->hashSet->hasPositive(0x2) && !pHashes->hashSet->hasPositive(0x3),
                "API writes should accumulate hashes and reject partial edits");
    const std::vector<XXH64_hash_t> expected = { 0x2, 0x1, 0x2 };
    TEST_ASSERT(TestConfigLayerOptions::testHashVector() == expected, "Hash vectors should append in order and preserve duplicates");

    TestConfigLayerOptions::testHashVector.clearImmediately(userLayer);
    TestConfigLayerOptions::testHashes.clearImmediately(userLayer);
    resolveFrame();

    std::cout << "  PASSED" << std::endl;
  }

  void testWritesFromAnotherThreadResolve() {
    std::cout << "Testing: API writes from another thread resolve while option updates run..." << std::endl;

    static constexpr int kWrites = 2000;
    const std::string key = "rtx.test.configLayer.testThreaded";
    std::atomic<bool> done { false };
    std::thread worker([&key, &done] {
      for (int i = 1; i <= kWrites; ++i) {
        RtxOptionManager::setValueFromString(key, std::to_string(i));
      }
      done = true;
    });

    // Exercises writes that overlap option updates. It cannot prove race freedom.
    while (!done) {
      resolveFrame();
    }
    worker.join();
    resolveFrame();
    TEST_ASSERT(readValue(key) == std::to_string(kWrites), "The last write from another thread should resolve");

    TestConfigLayerOptions::testThreaded.clearImmediately(RtxOptionLayer::getUserLayer());
    resolveFrame();

    std::cout << "  PASSED" << std::endl;
  }

  void testApiWritesWaitForMenus() {
    std::cout << "Testing: API writes wait while the menus update..." << std::endl;

    const std::unique_ptr<std::remove_pointer_t<HWND>, decltype(&DestroyWindow)> window(
      CreateWindowW(L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr), DestroyWindow);
    TEST_ASSERT(window, "Could not create the hidden menu window");

    env::setEnvVar("RTX_ASYNC_SHADER_PREWARMING", "0");
    const Rc<DxvkInstance> pInstance = new DxvkInstance;
    const auto pAdapter = pInstance->enumAdapters(0);
    TEST_ASSERT(pAdapter != nullptr, "No Vulkan adapter available for the menu test");
    RtxOptions::useNewGuiInputMethod.setImmediately(false);
    RtxOptions::Automation::disableBlockingDialogBoxes.setImmediately(true);
    RtxOptions::showUI.setImmediately(UIType::Basic);
    const auto pDevice = pAdapter->createDevice(pInstance, pAdapter->features());
    DeviceGuard deviceGuard(pDevice.ptr());

    // The ImGui backend holds a device reference until the renderer is destroyed.
    ImGUI gui(pDevice.ptr());
    const auto ctx = pDevice->createContext();
    ctx->beginRecording(pDevice->createCommandList());
    pDevice->getCommon()->setWindowHandle(window.get());
    ImGui::GetIO().IniFilename = nullptr;

    const std::string key = "rtx.test.configLayer.testMenuWrite";
    const RtxOptionImpl* option = RtxOptionImpl::getOptionByFullName(key);
    const RtxOptionLayer* userLayer = RtxOptionLayer::getUserLayer();
    std::future<DynamicOptionResult> write;
    auto duringMenu = [&] {
      write = writeOnAnotherThread(key, "3");
      TEST_ASSERT(write.wait_for(kWriteWait) == std::future_status::timeout, "An API write should wait while the menus update");
      std::lock_guard<std::mutex> lock(RtxOptionImpl::getUpdateMutex());
      TEST_ASSERT(!option->hasValueInLayer(userLayer), "An API write should not reach its layer while the menus update");
    };

    // ImGUI::update ends with ImGui::Render. A zero extent skips the draw after the menu update.
    ImGuiContextHook hook;
    hook.Type = ImGuiContextHookType_RenderPre;
    hook.UserData = &duringMenu;
    hook.Callback = [](ImGuiContext* pContext, ImGuiContextHook* pHook) {
      auto& onRender = *static_cast<decltype(duringMenu)*>(pHook->UserData);
      ImGui::RemoveContextHook(pContext, pHook->HookId);
      onRender();
    };
    ImGui::AddContextHook(ImGui::GetCurrentContext(), &hook);
    gui.render(ctx, { 0, 0 });
    ctx->discardRecording();
    TEST_ASSERT(write.valid(), "The renderer should run the menu update");
    TEST_ASSERT(write.get() == DynamicOptionResult::Success, "The API write should succeed once the menus finish");
    TEST_ASSERT(option->hasValueInLayer(userLayer), "The API write should reach its layer once the menus finish");
    resolveFrame();
    TEST_ASSERT(readValue(key) == "3", "The API write should resolve");

    TestConfigLayerOptions::testMenuWrite.clearImmediately(userLayer);
    resolveFrame();

    std::cout << "  PASSED" << std::endl;
  }

  void testApiWriteDuringLastResolvePass() {
    std::cout << "Testing: An API write made during the last resolve pass waits for the option update and resolves at the next one..." << std::endl;

    const std::string key = "rtx.test.configLayer.testResolveWrite";
    std::future<DynamicOptionResult> write;
    bool writeWaited = false;
    g_onLastResolvePass = [&key, &write, &writeWaited] {
      write = writeOnAnotherThread(key, "9");
      writeWaited = write.wait_for(kWriteWait) == std::future_status::timeout;
    };
    TestConfigLayerOptions::testResolveChain.setDeferred(1);
    resolveFrame();
    g_onLastResolvePass = nullptr;

    TEST_ASSERT(write.valid(), "The last resolve pass should run the chain's onChange callback");
    TEST_ASSERT(writeWaited, "An API write should wait until the option update finishes");
    TEST_ASSERT(write.get() == DynamicOptionResult::Success, "The API write should succeed after the option update");
    resolveFrame();
    TEST_ASSERT(readValue(key) == "9", "An API write made during the last resolve pass should resolve at the next option update");

    TestConfigLayerOptions::testResolveChain.clearImmediately(RtxOptionLayer::getDerivedLayer());
    TestConfigLayerOptions::testResolveWrite.clearImmediately(RtxOptionLayer::getUserLayer());
    resolveFrame();

    std::cout << "  PASSED" << std::endl;
  }

  void testSetValueRoundTrip() {
    std::cout << "Testing: A value read can be written back, and saved options are written to the User layer..." << std::endl;

    const std::string key = "rtx.test.configLayer.testPrecision";
    const RtxOptionImpl* option = RtxOptionImpl::getOptionByFullName(key);
    TEST_ASSERT(option != nullptr, "The precision test option should be registered");
    const std::string original = readValue(key);
    TEST_ASSERT(RtxOptionManager::setValueFromString(key, original) == DynamicOptionResult::Success,
                "A value read should be accepted as a write");
    TEST_ASSERT(option->hasValueInLayer(RtxOptionLayer::getUserLayer()), "A saved option's write should reach the User layer before option resolution");
    TEST_ASSERT(!option->hasValueInLayer(RtxOptionLayer::getDerivedLayer()), "A saved option's write should not land in the Derived layer");
    resolveFrame();
    TEST_ASSERT(readValue(key) == original, "Writing a read value back should resolve to the same text");

    TEST_ASSERT(RtxOptionManager::setValueFromString(key, "2.5") == DynamicOptionResult::Success,
                "A saved option should accept another write");
    TEST_ASSERT(readValue(key) == original, "A write should not be readable before option resolution");
    resolveFrame();
    TEST_ASSERT(readValue(key) == "2.5", "A write should be readable after option resolution");

    TestConfigLayerOptions::testPrecision.clearImmediately(RtxOptionLayer::getUserLayer());
    resolveFrame();

    std::cout << "  PASSED" << std::endl;
  }

  void testSetValueRejectsInvalidValues() {
    std::cout << "Testing: API writes reject values that do not parse..." << std::endl;

    const std::pair<const char*, const char*> invalidWrites[] = {
      { "rtx.test.configLayer.testHashes", "0x1, invalid" },
      { "rtx.test.configLayer.testInt", "abc" },
      { "rtx.test.configLayer.testInt", "" },
      { "rtx.test.configLayer.testBool", "maybe" },
      { "rtx.test.configLayer.testVector", "1, x, 3" },
      { "rtx.test.configLayer.testFloat", "" },
    };
    for (const auto& [key, value] : invalidWrites) {
      TEST_ASSERT(RtxOptionManager::setValueFromString(key, value) == DynamicOptionResult::InvalidArgument,
                  "Writing '" << value << "' to " << key << " should be rejected");
    }
    TEST_ASSERT(RtxOptionManager::setValueFromString("rtx.test.configLayer.noSuchOption", "1") == DynamicOptionResult::NotOwned,
                "A write to a key that no option or namespace owns should be rejected");

    resolveFrame();
    for (const auto& [key, value] : invalidWrites) {
      TEST_ASSERT(!RtxOptionImpl::getOptionByFullName(key)->hasValueInLayer(RtxOptionLayer::getUserLayer()),
                  "A rejected write to " << key << " should not reach the User layer");
    }

    std::cout << "  PASSED" << std::endl;
  }

  void testValueWrittenBeforeInitialization() {
    std::cout << "Testing: API writes made before initialization apply once the layers exist..." << std::endl;

    const RtxOptionImpl* option = RtxOptionImpl::getOptionByFullName("rtx.test.configLayer.testEarly");
    TEST_ASSERT(option != nullptr, "The early test option should be registered");
    TEST_ASSERT(option->hasValueInLayer(RtxOptionLayer::getUserLayer()), "The early write should land in the User layer");
    TEST_ASSERT(readValue("rtx.test.configLayer.testEarly") == "7", "The early write should resolve");

    size_t index;
    TEST_ASSERT(RtxOptions::getRayPortalTextureIndex(0x1, index) && index == 0, "The first portal should keep slot 0");
    TEST_ASSERT(RtxOptions::getRayPortalTextureIndex(0x2, index) && index == 1, "The second portal should keep slot 1");
    TEST_ASSERT(!RtxOptions::getRayPortalTextureIndex(0x3, index) && !RtxOptions::getRayPortalTextureIndex(0x4, index),
                "A second startup write must not produce out-of-range portal indices");

    std::cout << "  PASSED" << std::endl;
  }

  void testSetValueRoutesNoSaveNamespaceToDerived() {
    std::cout << "Testing: API writes in a NoSave namespace land in the Derived layer..." << std::endl;

    DynamicOptionNamespace ns;
    ns.prefix = "rtx.test.configNoSave.";
    ns.type = OptionType::Int;
    ns.defaultValue = "0";
    ns.flags = RtxOptionFlags::NoSave;
    ns.description = "Test NoSave namespace for config writes.";
    TEST_ASSERT(RtxOptionManager::registerDynamicNamespace(ns), "The test namespace should register");

    const std::string key = "rtx.test.configNoSave.value";
    TEST_ASSERT(RtxOptionManager::setValueFromString(key, "4") == DynamicOptionResult::Success,
                "A key in the namespace should accept a write");
    resolveFrame();
    const RtxOptionImpl* option = RtxOptionImpl::getOptionByFullName(key);
    TEST_ASSERT(option != nullptr, "The write should create the option");
    TEST_ASSERT(option->hasValueInLayer(RtxOptionLayer::getDerivedLayer()), "The write should land in the Derived layer");
    TEST_ASSERT(!option->hasValueInLayer(RtxOptionLayer::getUserLayer()), "The write should not land in the User layer");
    TEST_ASSERT(readValue(key) == "4", "The write should resolve");

    std::cout << "  PASSED" << std::endl;
  }

  void testPublicApiValidationAndLifecycle(const std::string& confPath) {
    std::cout << "Testing: Public API validates arguments and requires a started Remix device..." << std::endl;

    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    remixapi_ConfigLayerHandle handle = nullptr;

    TEST_ASSERT_RESULT(
      g_exportedApi.AcquireConfigLayer(nullptr, 5000.0f, 0.5f, &handle),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "Acquire should reject a null path before checking device state");
    TEST_ASSERT_RESULT(
      g_exportedApi.AcquireConfigLayer("", 5000.0f, 0.5f, &handle),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "Acquire should reject an empty path before checking device state");
    TEST_ASSERT_RESULT(
      g_exportedApi.AcquireConfigLayer(confPath.c_str(), 5000.0f, 0.5f, nullptr),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "Acquire should reject a null output handle before checking device state");
    TEST_ASSERT_RESULT(
      g_exportedApi.AcquireConfigLayer(confPath.c_str(), nan, 0.5f, &handle),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "Acquire should reject a NaN priority before checking device state");
    TEST_ASSERT_RESULT(
      g_exportedApi.AcquireConfigLayer(confPath.c_str(), infinity, 0.5f, &handle),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "Acquire should reject an infinite priority before checking device state");
    TEST_ASSERT_RESULT(
      g_exportedApi.AcquireConfigLayer(confPath.c_str(), 5000.0f, nan, &handle),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "Acquire should reject a NaN threshold before checking device state");
    TEST_ASSERT_RESULT(
      g_exportedApi.AcquireConfigLayer(confPath.c_str(), 5000.0f, infinity, &handle),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "Acquire should reject an infinite threshold before checking device state");
    TEST_ASSERT_RESULT(
      g_exportedApi.AcquireConfigLayer(confPath.c_str(), 5000.0f, 0.5f, &handle),
      REMIXAPI_ERROR_CODE_REMIX_DEVICE_WAS_NOT_REGISTERED,
      "Acquire before Startup should report that no Remix device is registered");
    TEST_ASSERT_RESULT(
      g_exportedApi.AcquireConfigLayer(confPath.c_str(), 5.0f, 2.0f, &handle),
      REMIXAPI_ERROR_CODE_REMIX_DEVICE_WAS_NOT_REGISTERED,
      "Acquire should accept finite out-of-range values before checking device state");

    auto fakeHandle = reinterpret_cast<remixapi_ConfigLayerHandle>(uintptr_t{ 1 });
    TEST_ASSERT_RESULT(
      g_exportedApi.SetConfigLayerBlending(nullptr, 0.5f, 0.5f),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "Set should reject a null handle before checking device state");
    TEST_ASSERT_RESULT(
      g_exportedApi.SetConfigLayerBlending(fakeHandle, nan, 0.5f),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "Set should reject a NaN strength before checking device state");
    TEST_ASSERT_RESULT(
      g_exportedApi.SetConfigLayerBlending(fakeHandle, infinity, 0.5f),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "Set should reject an infinite strength before checking device state");
    TEST_ASSERT_RESULT(
      g_exportedApi.SetConfigLayerBlending(fakeHandle, 0.5f, nan),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "Set should reject a NaN threshold before checking device state");
    TEST_ASSERT_RESULT(
      g_exportedApi.SetConfigLayerBlending(fakeHandle, 0.5f, -infinity),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "Set should reject an infinite threshold before checking device state");
    TEST_ASSERT_RESULT(
      g_exportedApi.SetConfigLayerBlending(fakeHandle, 0.5f, 0.5f),
      REMIXAPI_ERROR_CODE_REMIX_DEVICE_WAS_NOT_REGISTERED,
      "Set before Startup should report that no Remix device is registered");
    TEST_ASSERT_RESULT(
      g_exportedApi.SetConfigLayerBlending(fakeHandle, 2.0f, -1.0f),
      REMIXAPI_ERROR_CODE_REMIX_DEVICE_WAS_NOT_REGISTERED,
      "Set should accept finite out-of-range values before checking device state");

    TEST_ASSERT_RESULT(
      g_exportedApi.ReleaseConfigLayer(nullptr),
      REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
      "Release should reject a null handle before checking device state");
    TEST_ASSERT_RESULT(
      g_exportedApi.ReleaseConfigLayer(fakeHandle),
      REMIXAPI_ERROR_CODE_REMIX_DEVICE_WAS_NOT_REGISTERED,
      "Release before Startup should report that no Remix device is registered");

    std::cout << "  PASSED" << std::endl;
  }

  void testAcquireStartsWithNoEffect(const std::string& confPath) {
    std::cout << "Testing: A generic layer can start disabled with no effect..." << std::endl;

    RtxOptionLayer* layer = acquireTestLayer(confPath, 5000.0f, 0.0f);
    TEST_ASSERT(layer != nullptr, "Manager acquire should return a layer");
    TEST_ASSERT(layer->isValid(), "Layer should contain the parsed options");
    TEST_ASSERT_FLOAT_EQ(layer->getBlendStrength(), 0.0f, 0.0001f, "Initial strength should be 0");
    TEST_ASSERT_FLOAT_EQ(layer->getBlendStrengthThreshold(), 0.0f, 0.0001f, "Initial threshold should match acquire");
    TEST_ASSERT(!layer->isEnabled(), "A newly acquired layer should start disabled");

    resolveFrame();
    TEST_ASSERT_FLOAT_EQ(TestConfigLayerOptions::testFloat(), 1.0f, 0.0001f,
                         "Float option should stay at its default at strength 0");
    TEST_ASSERT(TestConfigLayerOptions::testInt() == 100,
                "Integer option should stay at its default while the layer is disabled");

    RtxOptionManager::releaseLayer(layer);
    resolveFrame();

    std::cout << "  PASSED" << std::endl;
  }

  void testBlendingResolvesAndPersists(const std::string& confPath) {
    std::cout << "Testing: Strength and threshold requests resolve and persist..." << std::endl;

    RtxOptionLayer* layer = acquireTestLayer(confPath, 5000.0f, 0.8f);
    TEST_ASSERT(layer != nullptr, "Manager acquire should return a layer");

    requestTestLayerBlending(layer, 0.25f, 0.6f);
    requestTestLayerBlending(layer, 0.75f, 0.4f);

    TEST_ASSERT_FLOAT_EQ(layer->getBlendStrength(), 0.0f, 0.0001f,
                         "Strength should not change before option resolution");
    TEST_ASSERT_FLOAT_EQ(layer->getBlendStrengthThreshold(), 0.8f, 0.0001f,
                         "Threshold should not change before option resolution");

    resolveFrame();
    TEST_ASSERT_FLOAT_EQ(layer->getBlendStrength(), 0.75f, 0.0001f,
                         "The maximum strength request should win");
    TEST_ASSERT_FLOAT_EQ(layer->getBlendStrengthThreshold(), 0.4f, 0.0001f,
                         "The minimum threshold request should win");
    TEST_ASSERT_FLOAT_EQ(TestConfigLayerOptions::testFloat(), 4.0f, 0.0001f,
                         "Float option should interpolate by strength");
    TEST_ASSERT(TestConfigLayerOptions::testInt() == 500,
                "Integer option should switch when strength reaches the threshold");

    resolveFrame();
    TEST_ASSERT_FLOAT_EQ(layer->getBlendStrength(), 0.75f, 0.0001f,
                         "Strength should persist without another request");
    TEST_ASSERT_FLOAT_EQ(layer->getBlendStrengthThreshold(), 0.4f, 0.0001f,
                         "Threshold should persist without another request");

    requestTestLayerBlending(layer, 0.25f, 0.5f);
    resolveFrame();
    TEST_ASSERT_FLOAT_EQ(TestConfigLayerOptions::testFloat(), 2.0f, 0.0001f,
                         "Float option should use the new strength");
    TEST_ASSERT(TestConfigLayerOptions::testInt() == 100,
                "Integer option should turn off below the new threshold");

    RtxOptionManager::releaseLayer(layer);
    resolveFrame();

    std::cout << "  PASSED" << std::endl;
  }

  void testAcquireRefCountingAndRelease(const std::string& confPath) {
    std::cout << "Testing: Repeated acquire is reference counted..." << std::endl;

    RtxOptionLayer* layer1 = acquireTestLayer(confPath, 5000.0f, 0.5f);
    RtxOptionLayer* layer2 = acquireTestLayer(confPath, 5000.0f, 0.9f);
    TEST_ASSERT(layer1 != nullptr, "First manager acquire should return a layer");
    TEST_ASSERT(layer1 == layer2, "The same priority and path should return the same layer");

    requestTestLayerBlending(layer1, 1.0f, 0.5f);
    resolveFrame();
    TEST_ASSERT_FLOAT_EQ(TestConfigLayerOptions::testFloat(), 5.0f, 0.0001f,
                         "Layer should apply at full strength");

    RtxOptionManager::releaseLayer(layer1);
    resolveFrame();
    const RtxOptionLayerKey layerKey = { clampDynamicLayerPriority(5000.0f), confPath };
    TEST_ASSERT(RtxOptionManager::getLayer(layerKey) == layer2,
                "Layer should remain registered while one reference remains");
    TEST_ASSERT_FLOAT_EQ(TestConfigLayerOptions::testFloat(), 5.0f, 0.0001f,
                         "Layer should remain effective while referenced");

    RtxOptionManager::releaseLayer(layer2);
    TEST_ASSERT(RtxOptionManager::getLayer(layerKey) == nullptr,
                "Final release should unregister the layer");
    resolveFrame();
    TEST_ASSERT_FLOAT_EQ(TestConfigLayerOptions::testFloat(), 1.0f, 0.0001f,
                         "Float option should return to its default after final release");
    TEST_ASSERT(TestConfigLayerOptions::testInt() == 100,
                "Integer option should return to its default after final release");

    std::cout << "  PASSED" << std::endl;
  }

  void testRepeatAcquireUsesCachedLayer() {
    std::cout << "Testing: Repeated acquire uses the cached layer without re-reading the file..." << std::endl;

    const std::string path = getTestPath("test_config_layer_api_cached.conf");
    cleanupTestFile(path);
    writeConfig(path, "rtx.test.configLayer.testFloat = 6.0\n");

    RtxOptionLayer* layer1 = acquireTestLayer(path, 5000.0f, 0.5f);
    TEST_ASSERT(layer1 != nullptr, "Initial manager acquire should return a layer");
    cleanupTestFile(path);
    const RtxOptionLayerKey layerKey = { clampDynamicLayerPriority(5000.0f), path };
    RtxOptionLayer* layer2 = RtxOptionManager::acquireLayer(
      path, layerKey, 0.0f, 0.9f, false, nullptr, false,
      ConfigFileLoadFailureBehavior::Fail);
    TEST_ASSERT(layer2 != nullptr, "Repeated manager acquire should return a layer");
    TEST_ASSERT(layer1 == layer2, "Repeated acquire should return the cached layer");

    RtxOptionManager::releaseLayer(layer1);
    RtxOptionManager::releaseLayer(layer2);
    resolveFrame();

    RtxOptionLayer* layer3 = RtxOptionManager::acquireLayer(
      path, layerKey, 0.0f, 0.9f, false, nullptr, false,
      ConfigFileLoadFailureBehavior::Fail);
    TEST_ASSERT(layer3 == nullptr,
                "A new strict acquire should fail after the cached layer is released");
    TEST_ASSERT(RtxOptionManager::getLayer(layerKey) == nullptr,
                "A failed strict acquire should not register a layer");

    std::cout << "  PASSED" << std::endl;
  }

  void testMissingConfigFileBehavior() {
    std::cout << "Testing: Missing config behavior is selectable without rejecting valid empty files..." << std::endl;

    const std::string path = getTestPath("test_config_layer_api_missing.conf");
    cleanupTestFile(path);
    const RtxOptionLayerKey layerKey = { clampDynamicLayerPriority(5000.0f), path };

    RtxOptionLayer* strictLayer = RtxOptionManager::acquireLayer(
      path, layerKey, 0.0f, 0.5f, false, nullptr, false,
      ConfigFileLoadFailureBehavior::Fail);
    TEST_ASSERT(strictLayer == nullptr, "Strict acquire should reject a missing config file");
    TEST_ASSERT(RtxOptionManager::getLayer(layerKey) == nullptr,
                "Strict failure should leave the registry unchanged");

    RtxOptionLayer* permissiveLayer = RtxOptionManager::acquireLayer(
      path, layerKey, 0.0f, 0.5f, false, nullptr, false);
    TEST_ASSERT(permissiveLayer != nullptr,
                "The default manager behavior should create an empty layer for a missing file");
    TEST_ASSERT(!permissiveLayer->isValid(), "A permissive missing-file layer should contain no options");

    RtxOptionManager::releaseLayer(permissiveLayer);
    resolveFrame();
    TEST_ASSERT(RtxOptionManager::getLayer(layerKey) == nullptr,
                "Releasing the permissive layer should remove it from the registry");

    std::cout << "  PASSED" << std::endl;
  }

  void testPriorityClamping() {
    std::cout << "Testing: Dynamic priorities are rounded and clamped..." << std::endl;

    TEST_ASSERT(clampDynamicLayerPriority(5.0f) == kMinDynamicRtxOptionLayerPriority,
                "Low priority should clamp to the dynamic minimum");
    TEST_ASSERT(clampDynamicLayerPriority(1.0e30f) == kMaxDynamicRtxOptionLayerPriority,
                "High priority should clamp to the dynamic maximum");
    TEST_ASSERT(clampDynamicLayerPriority(5000.6f) == 5001,
                "In-range priority should round to the nearest integer");
    TEST_ASSERT(clampDynamicLayerPriority(std::numeric_limits<float>::quiet_NaN()) ==
                  kMinDynamicRtxOptionLayerPriority,
                "Non-finite priority should use the dynamic minimum defensively");

    std::cout << "  PASSED" << std::endl;
  }

  void testEmptyConfAndReacquireAfterEdit() {
    std::cout << "Testing: Comments-only confs are no-op layers and can be re-acquired after edits..." << std::endl;

    const std::string path = getTestPath("test_config_layer_api_edited.conf");
    cleanupTestFile(path);
    writeConfig(path, "# stub conf: options arrive later\n");

    RtxOptionLayer* layer = acquireTestLayer(path, 5000.0f, 0.5f);
    TEST_ASSERT(layer != nullptr, "Comments-only config should create a no-op layer");
    TEST_ASSERT(!layer->isValid(), "Comments-only layer should contain no options");
    requestTestLayerBlending(layer, 1.0f, 0.5f);
    resolveFrame();
    TEST_ASSERT_FLOAT_EQ(TestConfigLayerOptions::testFloat(), 1.0f, 0.0001f,
                         "No-op layer should not change options");

    RtxOptionManager::releaseLayer(layer);
    resolveFrame();

    writeConfig(path, "rtx.test.configLayer.testFloat = 7.0\n");
    layer = acquireTestLayer(path, 5000.0f, 0.5f);
    TEST_ASSERT(layer != nullptr, "Edited config should create a layer");
    TEST_ASSERT(layer->isValid(), "Re-acquired layer should contain the new option");
    requestTestLayerBlending(layer, 1.0f, 0.5f);
    resolveFrame();
    TEST_ASSERT_FLOAT_EQ(TestConfigLayerOptions::testFloat(), 7.0f, 0.0001f,
                         "Re-acquired layer should apply the edited value");

    RtxOptionManager::releaseLayer(layer);
    resolveFrame();
    cleanupTestFile(path);

    std::cout << "  PASSED" << std::endl;
  }

  void runAllTests() {
    std::cout << "\n=== Running Config Layer API Tests ===" << std::endl;

    const std::string confPath = getTestPath("test_config_layer_api.conf");
    cleanupTestFile(confPath);
    writeConfig(
      confPath,
      "rtx.test.configLayer.testFloat = 5.0\n"
      "rtx.test.configLayer.testInt = 500\n");

    try {
      writeBeforeInitialization();
      initializeTestEnvironment();
      testInterfaceRegistration();
      testPublicApiValidationAndLifecycle(confPath);
      testAcquireStartsWithNoEffect(confPath);
      testBlendingResolvesAndPersists(confPath);
      testAcquireRefCountingAndRelease(confPath);
      testRepeatAcquireUsesCachedLayer();
      testMissingConfigFileBehavior();
      testPriorityClamping();
      testEmptyConfAndReacquireAfterEdit();
      testConfigVariableBoundary();
      testTextBufferContract();
      testWrapperRetries();
      testResolvedValueFormatting();
      testResolvedValueAcrossLayers(confPath);
      testResolvedValueDynamicNamespace();
      testSetValueRoutesNoSaveToDerived();
      testApiAndRuntimeWritesKeepOrder();
      testWritesFromAnotherThreadResolve();
      testApiWriteDuringLastResolvePass();
      testSetValueRoundTrip();
      testSetValueRejectsInvalidValues();
      testValueWrittenBeforeInitialization();
      testSetValueRoutesNoSaveNamespaceToDerived();

      cleanupTestFile(confPath);
      std::cout << "\n=== All Config Layer API Tests PASSED ===" << std::endl;
    } catch (...) {
      cleanupTestFile(confPath);
      cleanupTestFile(getTestPath("test_config_layer_api_cached.conf"));
      cleanupTestFile(getTestPath("test_config_layer_api_missing.conf"));
      cleanupTestFile(getTestPath("test_config_layer_api_edited.conf"));
      throw;
    }
  }

} // namespace config_layer_api_test

} // namespace dxvk

int main(int argc, char** argv) {
  try {
    if (argc == 2 && std::string_view(argv[1]) == "--menu") {
      dxvk::config_layer_api_test::testApiWritesWaitForMenus();
      return 0;
    }
    dxvk::config_layer_api_test::runAllTests();
    return 0;
  } catch (const dxvk::DxvkError& e) {
    std::cerr << "Test failed with error: " << e.message() << std::endl;
    return -1;
  } catch (const std::exception& e) {
    std::cerr << "Test failed with exception: " << e.what() << std::endl;
    return -1;
  }
}
