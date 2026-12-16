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

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <vector>

#include "dxvk_adapter.h"
#include "dxvk_context.h"
#include "dxvk_device.h"
#include "test_device_guard.h"
#include "dxvk_instance.h"
#include "rtx_render/rtx_camera.h"
#include "rtx_render/rtx_context.h"
#include "rtx_render/rtx_shader_manager.h"
#include "rtx/concept/camera/camera.h"
#include "camera_reprojection_test.h"
#include "../../../src/util/log/log.h"
#include "../../../src/util/util_filesys.h"

#include "camera_reprojection_test_spv.h"

namespace dxvk {
  namespace {
    struct RtxFileSysBootstrap {
      RtxFileSysBootstrap() {
        std::filesystem::create_directories("./rtx-remix/mods");
        std::filesystem::create_directories("./rtx-remix/captures");
        std::filesystem::create_directories("./rtx-remix/logs");
        util::RtxFileSys::init(".");
      }
    } s_rtxFileSysBootstrap;

    class CameraReprojectionTestShader : public ManagedShader {
      SHADER_SOURCE(CameraReprojectionTestShader, VK_SHADER_STAGE_COMPUTE_BIT, camera_reprojection_test_spv)

      BEGIN_PARAMETER()
        CONSTANT_BUFFER(CAMERA_REPROJECTION_TEST_CAMERA)
        STRUCTURED_BUFFER(CAMERA_REPROJECTION_TEST_INPUTS)
        RW_STRUCTURED_BUFFER(CAMERA_REPROJECTION_TEST_OUTPUTS)
      END_PARAMETER()
    };
  }

  Logger Logger::s_instance("test_camera_reprojection_gpu.log");
}

namespace {
  using namespace dxvk;

  #define TEST_ASSERT(condition, message) \
    do { \
      if (!(condition)) { \
        std::ostringstream oss; \
        oss << "FAILED: " << __FUNCTION__ << " line " << __LINE__ << ": " << message; \
        throw std::runtime_error(oss.str()); \
      } \
    } while (0)

  constexpr uint32_t kWidth = 1920;
  constexpr uint32_t kHeight = 1080;
  constexpr float kVerticalFov = 70.0f * 3.14159265358979f / 180.0f;
  constexpr float kNearPlane = 0.05f;
  constexpr float kFarPlane = 1000.0f;
  constexpr float kYaw = 0.6f;
  constexpr float kPitch = -0.35f;

  // Pixels away from the center, and the center, of a 1920x1080 frame.
  const int kPixels[][2] = { { 1500, 200 }, { 100, 900 }, { 960, 540 }, { 1910, 10 } };

  // A position near the origin, and one far from it. Both are fp32 values.
  const Vector3 kPositions[] = { Vector3(0.25f, 1.5f, -0.75f), Vector3(2500.25f, 157.5f, 2499.75f) };

  // A right-handed perspective projection that maps view space Z of -near and -far to depths of 0 and 1.
  Matrix4 perspective() {
    const float yScale = 1.0f / std::tan(kVerticalFov * 0.5f);
    const float xScale = yScale * static_cast<float>(kHeight) / static_cast<float>(kWidth);

    Matrix4 m;
    m[0][0] = xScale;
    m[1][1] = yScale;
    m[2][2] = kFarPlane / (kNearPlane - kFarPlane);
    m[2][3] = -1.0f;
    m[3][2] = kNearPlane * kFarPlane / (kNearPlane - kFarPlane);
    m[3][3] = 0.0f;
    return m;
  }

  // A camera turned about the vertical axis and tilted down.
  Matrix4 worldToViewAt(const Vector3& position) {
    Matrix4 yaw;
    yaw[0] = Vector4(std::cos(kYaw), 0.0f, -std::sin(kYaw), 0.0f);
    yaw[2] = Vector4(std::sin(kYaw), 0.0f, std::cos(kYaw), 0.0f);

    Matrix4 pitch;
    pitch[1] = Vector4(0.0f, std::cos(kPitch), std::sin(kPitch), 0.0f);
    pitch[2] = Vector4(0.0f, -std::sin(kPitch), std::cos(kPitch), 0.0f);

    return inverse(translationMatrix(position) * yaw * pitch);
  }

  void update(RtCamera& camera, uint32_t frameIdx, const Vector3& position) {
    const float aspectRatio = static_cast<float>(kWidth) / static_cast<float>(kHeight);
    camera.update(frameIdx, worldToViewAt(position), perspective(), kVerticalFov, aspectRatio, kNearPlane, kFarPlane, false);
  }

  // Renders the camera from previousPosition, then from position.
  void initializeCamera(RtCamera& camera, const Vector3& previousPosition, const Vector3& position) {
    const uint32_t resolution[2] = { kWidth, kHeight };
    camera.setResolution(resolution, resolution);
    update(camera, 1, previousPosition);
    update(camera, 2, position);
    TEST_ASSERT(!camera.isCameraCut(), "The camera move should not be a camera cut");
  }

  struct Ndc {
    double x;
    double y;
  };

  Ndc pixelCenterNDC(int x, int y) {
    return Ndc { (x + 0.5) / kWidth * 2.0 - 1.0, 1.0 - (y + 0.5) / kHeight * 2.0 };
  }

  Ndc projectToNDC(const Matrix4d& worldToProjection, const Vector3d& position) {
    const Vector4d clip = worldToProjection * Vector4d(position.x, position.y, position.z, 1.0);
    return Ndc { clip.x / clip.w, clip.y / clip.w };
  }

  class CameraReprojectionGpuFixture {
  public:
    CameraReprojectionGpuFixture() {
      m_instance = new DxvkInstance();
      m_adapter = m_instance->enumAdapters(0);
      if (m_adapter == nullptr) {
        throw std::runtime_error("No Vulkan adapter is available");
      }

      m_device = m_adapter->createDevice(m_instance, m_adapter->features());
      m_deviceGuard = std::make_unique<DeviceGuard>(m_device.ptr());
      m_context = m_device->createRtxContext();
      m_context->beginRecording(m_device->createCommandList());
    }

    std::vector<CameraReprojectionTestOutput> run(const Camera& camera, const std::vector<CameraReprojectionTestInput>& inputs) {
      const VkMemoryPropertyFlags hostMemory =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

      const Rc<DxvkBuffer> cameraBuffer = createBuffer(sizeof(Camera), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_ACCESS_UNIFORM_READ_BIT, hostMemory, "Camera reprojection test camera");
      const Rc<DxvkBuffer> inputBuffer = createBuffer(inputs.size() * sizeof(CameraReprojectionTestInput), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_ACCESS_SHADER_READ_BIT, hostMemory, "Camera reprojection test inputs");
      const Rc<DxvkBuffer> outputBuffer = createBuffer(inputs.size() * sizeof(CameraReprojectionTestOutput), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT, hostMemory, "Camera reprojection test outputs");

      std::memcpy(cameraBuffer->mapPtr(0), &camera, sizeof(Camera));
      std::memcpy(inputBuffer->mapPtr(0), inputs.data(), inputs.size() * sizeof(CameraReprojectionTestInput));

      m_context->setPushConstantBank(DxvkPushConstantBank::RTX);
      m_context->bindResourceBuffer(CAMERA_REPROJECTION_TEST_CAMERA, DxvkBufferSlice(cameraBuffer));
      m_context->bindResourceBuffer(CAMERA_REPROJECTION_TEST_INPUTS, DxvkBufferSlice(inputBuffer));
      m_context->bindResourceBuffer(CAMERA_REPROJECTION_TEST_OUTPUTS, DxvkBufferSlice(outputBuffer));
      m_context->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, CameraReprojectionTestShader::getShader());
      m_context->dispatch((static_cast<uint32_t>(inputs.size()) + 63) / 64, 1, 1);
      m_context->emitMemoryBarrier(0, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
      m_context->flushCommandList();
      m_device->waitForIdle();

      const auto* mapped = static_cast<const CameraReprojectionTestOutput*>(outputBuffer->mapPtr(0));
      TEST_ASSERT(mapped != nullptr, "The output buffer should be mapped");
      return std::vector<CameraReprojectionTestOutput>(mapped, mapped + inputs.size());
    }

  private:
    Rc<DxvkBuffer> createBuffer(size_t size, VkBufferUsageFlags usage, VkAccessFlags access, VkMemoryPropertyFlags memory, const char* name) {
      DxvkBufferCreateInfo info {};
      info.size = size;
      info.usage = usage;
      info.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
      info.access = access;
      return m_device->createBuffer(info, memory, DxvkMemoryStats::Category::RTXBuffer, name);
    }

    Rc<DxvkInstance> m_instance;
    Rc<DxvkAdapter> m_adapter;
    Rc<DxvkDevice> m_device;
    // Declared after the device and before the context, so it shuts the device down once the context is released.
    std::unique_ptr<DeviceGuard> m_deviceGuard;
    Rc<RtxContext> m_context;
  };

  CameraReprojectionTestInput makeInput(int x, int y, float hitDistance, const Vector3& motion) {
    CameraReprojectionTestInput input {};
    input.pixelX = x;
    input.pixelY = y;
    input.hitDistance = hitDistance;
    input.motion = motion;
    return input;
  }

  // Checks the linear view Z the GBuffer writes, and the hit distance the decal pass recovers from it.
  void testLinearViewZRoundTrip(CameraReprojectionGpuFixture& fixture) {
    std::cout << "Testing: linear view Z is signed and sized as the absolute hit, and the decal pass recovers the distance..." << std::endl;

    const float hitDistances[] = { 0.06f, 3.7f, 150.0f };
    std::vector<float> linearViewZs[2];
    std::vector<float> recoveredDistances[2];

    for (int positionIndex = 0; positionIndex < 2; positionIndex++) {
      RtCamera camera;
      initializeCamera(camera, kPositions[positionIndex], kPositions[positionIndex]);

      std::vector<CameraReprojectionTestInput> inputs;
      for (const auto& pixel : kPixels) {
        for (float hitDistance : hitDistances) {
          inputs.push_back(makeInput(pixel[0], pixel[1], hitDistance, Vector3(0.0f)));
        }
      }

      const std::vector<CameraReprojectionTestOutput> outputs = fixture.run(camera.getShaderConstants(false), inputs);

      const Matrix4d& worldToView = camera.getWorldToView(false);
      const Matrix4d worldToProjection = camera.getViewToProjection() * worldToView;
      const Vector3d origin = camera.getViewToWorld(false)[3].xyz();

      for (size_t i = 0; i < inputs.size(); i++) {
        const CameraReprojectionTestInput& input = inputs[i];
        const CameraReprojectionTestOutput& output = outputs[i];
        const double hitDistance = input.hitDistance;
        const Vector3d direction(output.direction.x, output.direction.y, output.direction.z);
        const Vector3d hitPosition = origin + direction * hitDistance;

        // The direction is the pixel's own: the absolute hit projects back onto the pixel center.
        const Ndc ndc = projectToNDC(worldToProjection, hitPosition);
        const Ndc expectedNDC = pixelCenterNDC(input.pixelX, input.pixelY);
        TEST_ASSERT(std::abs(ndc.x - expectedNDC.x) < 1e-5 && std::abs(ndc.y - expectedNDC.y) < 1e-5,
                    "Pixel (" << input.pixelX << ", " << input.pixelY << ") direction projects to (" << ndc.x << ", " << ndc.y << ")");

        const double expectedLinearViewZ = (worldToView * Vector4d(hitPosition.x, hitPosition.y, hitPosition.z, 1.0)).z;
        TEST_ASSERT(output.linearViewZ < 0.0f, "A right-handed camera should write a negative linear view Z, got " << output.linearViewZ);
        TEST_ASSERT(std::abs(output.linearViewZ - expectedLinearViewZ) <= 4e-6 * hitDistance,
                    "Linear view Z " << output.linearViewZ << " should match the absolute hit's " << expectedLinearViewZ
                    << " at position " << positionIndex << ", pixel (" << input.pixelX << ", " << input.pixelY << "), distance " << hitDistance);
        TEST_ASSERT(std::abs(output.recoveredHitDistance - hitDistance) <= 4e-6 * hitDistance,
                    "The decal pass should recover distance " << hitDistance << ", got " << output.recoveredHitDistance);

        linearViewZs[positionIndex].push_back(output.linearViewZ);
        recoveredDistances[positionIndex].push_back(output.recoveredHitDistance);
      }
    }

    // Moving the scene and camera together keeps every value.
    for (size_t i = 0; i < linearViewZs[0].size(); i++) {
      TEST_ASSERT(std::abs(linearViewZs[0][i] - linearViewZs[1][i]) <= 4e-6 * std::abs(linearViewZs[0][i]),
                  "Linear view Z should not depend on the distance from the origin: " << linearViewZs[0][i] << " vs " << linearViewZs[1][i]);
      TEST_ASSERT(std::abs(recoveredDistances[0][i] - recoveredDistances[1][i]) <= 4e-6 * recoveredDistances[0][i],
                  "The recovered distance should not depend on the distance from the origin");
    }

    std::cout << "  PASSED" << std::endl;
  }

  // Checks that geometry attached to a moving camera keeps its pixel. Its motion equals the camera's delta.
  // This fails if the two-sum in cameraSumCancellingTerms loses its NoContraction decorations.
  void testCameraAttachedHitHasNoMotion(CameraReprojectionGpuFixture& fixture) {
    std::cout << "Testing: a hit moving with the camera has no screen-space motion..." << std::endl;

    const Vector3 steps[] = { Vector3(1.0f, 0.0f, 0.0f), Vector3(256.0f, 0.0f, 0.0f), Vector3(-37.5f, 12.25f, 200.125f), Vector3(0.0f, 0.0f, -299.0f) };
    const float hitDistances[] = { 0.06f, 0.3f, 1.0f };
    float worstMotion = 0.0f;

    for (const Vector3& position : kPositions) {
      for (const Vector3& step : steps) {
        RtCamera camera;
        initializeCamera(camera, position, position + step);

        const Vector3 motion { camera.getPreviousPositionDelta(false) };

        std::vector<CameraReprojectionTestInput> inputs;
        for (const auto& pixel : kPixels) {
          for (float hitDistance : hitDistances) {
            inputs.push_back(makeInput(pixel[0], pixel[1], hitDistance, motion));
          }
        }

        const std::vector<CameraReprojectionTestOutput> outputs = fixture.run(camera.getShaderConstants(false), inputs);

        for (size_t i = 0; i < inputs.size(); i++) {
          const float pixelMotion = std::sqrt(outputs[i].screenSpaceMotion.x * outputs[i].screenSpaceMotion.x +
                                              outputs[i].screenSpaceMotion.y * outputs[i].screenSpaceMotion.y);
          worstMotion = std::max(worstMotion, pixelMotion);
          TEST_ASSERT(pixelMotion < 1e-3f,
                      "Motion of " << pixelMotion << " px for step (" << step.x << ", " << step.y << ", " << step.z
                      << ") at (" << position.x << ", " << position.y << ", " << position.z << "), pixel ("
                      << inputs[i].pixelX << ", " << inputs[i].pixelY << "), distance " << inputs[i].hitDistance);
        }
      }
    }

    std::cout << "  PASSED (largest motion " << worstMotion << " px)" << std::endl;
  }

  // A control for the test above: a static hit seen from a moving camera moves as a double-precision reprojection says.
  void testStaticHitMatchesReference(CameraReprojectionGpuFixture& fixture) {
    std::cout << "Testing: a static hit seen from a moving camera matches a double-precision reprojection..." << std::endl;

    const Vector3 steps[] = { Vector3(0.25f, 0.0f, 0.0f), Vector3(0.0f, 0.125f, -1.5f) };
    const float hitDistances[] = { 2.0f, 40.0f };
    float worstError = 0.0f;

    for (const Vector3& position : kPositions) {
      for (const Vector3& step : steps) {
        RtCamera camera;
        initializeCamera(camera, position, position + step);

        std::vector<CameraReprojectionTestInput> inputs;
        for (const auto& pixel : kPixels) {
          for (float hitDistance : hitDistances) {
            inputs.push_back(makeInput(pixel[0], pixel[1], hitDistance, Vector3(0.0f)));
          }
        }

        const std::vector<CameraReprojectionTestOutput> outputs = fixture.run(camera.getShaderConstants(false), inputs);

        // The previous ray origin is the current one moved by the delta.
        const Vector3d origin = camera.getViewToWorld(false)[3].xyz();
        const Matrix4d prevWorldToProjection =
          camera.getPreviousViewToProjection() * camera.getPreviousTranslatedWorldToView(false) * translationMatrix(-(origin + camera.getPreviousPositionDelta(false)));

        for (size_t i = 0; i < inputs.size(); i++) {
          const Vector3d direction(outputs[i].direction.x, outputs[i].direction.y, outputs[i].direction.z);
          const Ndc prevNDC = projectToNDC(prevWorldToProjection, origin + direction * static_cast<double>(inputs[i].hitDistance));
          const Ndc ndc = pixelCenterNDC(inputs[i].pixelX, inputs[i].pixelY);
          const double expectedX = (prevNDC.x - ndc.x) * 0.5 * kWidth;
          const double expectedY = (prevNDC.y - ndc.y) * -0.5 * kHeight;
          const float error = static_cast<float>(std::max(std::abs(outputs[i].screenSpaceMotion.x - expectedX), std::abs(outputs[i].screenSpaceMotion.y - expectedY)));
          worstError = std::max(worstError, error);
          TEST_ASSERT(std::abs(expectedX) + std::abs(expectedY) > 0.1, "The control should move the hit on screen");
          TEST_ASSERT(error < 1e-2f, "Motion (" << outputs[i].screenSpaceMotion.x << ", " << outputs[i].screenSpaceMotion.y
                      << ") should match the reference (" << expectedX << ", " << expectedY << ")");
        }
      }
    }

    std::cout << "  PASSED (largest error " << worstError << " px)" << std::endl;
  }
}

int main() {
  try {
    std::cout << "Begin camera reprojection GPU tests" << std::endl;
    CameraReprojectionGpuFixture fixture;
    testLinearViewZRoundTrip(fixture);
    testCameraAttachedHitHasNoMotion(fixture);
    testStaticHitMatchesReference(fixture);
    std::cout << "All camera reprojection GPU tests passed" << std::endl;
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << std::endl;
    return 1;
  }
}
