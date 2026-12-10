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

// Tests the argument checks of the exported config layer API,
// and the layer manager operations that the API runs on the CS thread.
// The test creates no D3D device, so its API calls stop at the device check.

#include "../../../public/include/remix/remix_c.h"

#include "../../../src/dxvk/rtx_render/rtx_option.h"
#include "../../../src/dxvk/rtx_render/rtx_option_layer.h"
#include "../../../src/dxvk/rtx_render/rtx_option_manager.h"

#include "../../test_utils.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>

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

  class TestConfigLayerOptions {
  public:
    RTX_OPTION("rtx.test.configLayer", float, testFloat, 1.0f, "Test float option for config layer API");
    RTX_OPTION("rtx.test.configLayer", int32_t, testInt, 100, "Test int option for config layer API");
  };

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
