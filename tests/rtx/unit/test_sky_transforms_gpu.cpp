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
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "dxvk_adapter.h"
#include "dxvk_context.h"
#include "dxvk_device.h"
#include "test_device_guard.h"
#include "dxvk_instance.h"
#include "rtx_render/rtx_asset_replacer.h"
#include "rtx_render/rtx_context.h"
#include "rtx_render/rtx_light_manager.h"
#include "rtx_render/rtx_option_layer.h"
#include "rtx_render/rtx_options.h"
#include "rtx_render/rtx_scene_manager.h"
#include "rtx_render/rtx_sky_compositor.h"
#include "rtx_render/rtx_sky_utils.h"
#include "rtx/utility/f16_conversion.h"
#include "../../../src/util/log/log.h"
#include "../../../src/util/util_filesys.h"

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
  }

  Logger Logger::s_instance("test_sky_transforms_gpu.log");

  struct RtxSkyCompositorTestAccess {
    static void rasterizeDomeToTarget(
        RtxSkyCompositor& compositor,
        Rc<RtxContext>& context,
        const DomeLight& dome,
        const Rc<DxvkImageView>& output,
        const Matrix4& projectionToWorld,
        const Vector3& cameraPosition) {
      compositor.rasterizeDomeToTarget(
        context.ptr(),
        dome,
        output,
        projectionToWorld,
        cameraPosition);
    }

    static void rasterizeSkyProbeSkyMesh(
        RtxSkyCompositor& compositor,
        Rc<RtxContext>& context,
        const ExternalDrawState& skyDraw,
        const std::array<Rc<DxvkImageView>, 6>& targets) {
      compositor.rasterizeSkyProbeSkyMesh(
        context.ptr(),
        skyDraw,
        targets);
    }

  };
}

namespace {

constexpr uint32_t kLatLongWidth = 16;
constexpr uint32_t kLatLongHeight = 8;
constexpr uint32_t kChannelCount = 4;
constexpr uint32_t kHalfPixelBytes = kChannelCount * sizeof(uint16_t);
constexpr uint32_t kProjectedCubeSide = 64;

using Color = std::array<float, kChannelCount>;

enum CubeFace : uint32_t {
  East,
  West,
  North,
  South,
  Up,
  Down,
};

enum class SkyMeshEmissionMode {
  Disabled,
  Constant,
  Texture,
  TextureAdditive,
};

class SkyTransformGpuFixture {
public:
  SkyTransformGpuFixture() {
    m_instance = new dxvk::DxvkInstance();
    m_adapter = m_instance->enumAdapters(0);
    if (m_adapter == nullptr) {
      throw std::runtime_error("No Vulkan adapter is available");
    }

    m_device = m_adapter->createDevice(m_instance, m_adapter->features());
    m_deviceGuard = std::make_unique<DeviceGuard>(m_device.ptr());
    m_context = m_device->createRtxContext();
    m_context->beginRecording(m_device->createCommandList());
    createImages();
  }

  std::vector<uint16_t> runSkyMeshAcrossSeam(
      bool zUp,
      SkyMeshEmissionMode emissionMode = SkyMeshEmissionMode::Disabled,
      bool includeBaseDome = false) {
    const dxvk::RtxOptionLayer* testLayer =
      dxvk::RtxOptionLayer::getDerivedLayer();
    dxvk::RtxOptions::skyProbeSide.setImmediately(16, testLayer);
    dxvk::RtxOptions::skyBrightness.setImmediately(1.f, testLayer);
    dxvk::RtxOptions::zUp.setImmediately(zUp, testLayer);
    clearSkyProbe();

    struct Vertex {
      float position[3];
      float texcoord[2];
      uint32_t color;
    };
    constexpr uint32_t halfOpacityWhite = 0x80ffffff;
    std::array<Vertex, 6> vertices = {{
      {{ -5.f, -10.f, -5.f }, { 0.f, 0.f }, halfOpacityWhite},
      {{  5.f, -10.f, -5.f }, { 1.f, 0.f }, halfOpacityWhite},
      {{  5.f, -10.f,  5.f }, { 1.f, 1.f }, halfOpacityWhite},
      {{ -5.f, -10.f, -5.f }, { 0.f, 0.f }, halfOpacityWhite},
      {{  5.f, -10.f,  5.f }, { 1.f, 1.f }, halfOpacityWhite},
      {{ -5.f, -10.f,  5.f }, { 0.f, 1.f }, halfOpacityWhite},
    }};
    if (!zUp) {
      for (Vertex& vertex : vertices) {
        std::swap(vertex.position[1], vertex.position[2]);
      }
    }

    dxvk::DxvkBufferCreateInfo bufferInfo {};
    bufferInfo.size = sizeof(vertices);
    bufferInfo.usage =
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
      VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufferInfo.stages =
      VK_PIPELINE_STAGE_TRANSFER_BIT |
      VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
    bufferInfo.access =
      VK_ACCESS_TRANSFER_WRITE_BIT |
      VK_ACCESS_SHADER_READ_BIT;
    dxvk::Rc<dxvk::DxvkBuffer> vertexBuffer = m_device->createBuffer(
      bufferInfo,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
      dxvk::DxvkMemoryStats::Category::RTXBuffer,
      "Sky mesh unit test vertices");
    m_context->writeToBuffer(
      vertexBuffer,
      0,
      sizeof(vertices),
      vertices.data());
    const std::array<std::array<uint16_t, 4>, 2> triangleIndices {{
      {{ 0, 1, 2, 0 }},
      {{ 3, 4, 5, 0 }},
    }};
    std::array<dxvk::Rc<dxvk::DxvkBuffer>, 2> indexBuffers;
    bufferInfo.size = sizeof(triangleIndices[0]);
    for (size_t i = 0; i < indexBuffers.size(); i++) {
      indexBuffers[i] = m_device->createBuffer(
        bufferInfo,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        dxvk::DxvkMemoryStats::Category::RTXBuffer,
        "Sky mesh unit test indices");
      m_context->writeToBuffer(
        indexBuffers[i],
        0,
        sizeof(triangleIndices[i]),
        triangleIndices[i].data());
    }
    m_context->emitMemoryBarrier(
      0,
      VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
      VK_ACCESS_SHADER_READ_BIT);

    const dxvk::DxvkBufferSlice vertexSlice(vertexBuffer);
    dxvk::RasterGeometry geometry;
    geometry.vertexCount = static_cast<uint32_t>(vertices.size());
    geometry.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    geometry.positionBuffer = dxvk::RasterBuffer(
      vertexSlice,
      offsetof(Vertex, position),
      sizeof(Vertex),
      VK_FORMAT_R32G32B32_SFLOAT);
    geometry.texcoordBuffer = dxvk::RasterBuffer(
      vertexSlice,
      offsetof(Vertex, texcoord),
      sizeof(Vertex),
      VK_FORMAT_R32G32_SFLOAT);
    geometry.color0Buffer = dxvk::RasterBuffer(
      vertexSlice,
      offsetof(Vertex, color),
      sizeof(Vertex),
      VK_FORMAT_R8G8B8A8_UNORM);

    if (emissionMode != SkyMeshEmissionMode::Disabled) {
      dxvk::OpaqueMaterialData opaque;
      opaque.getAlbedoConstant() = dxvk::Vector3(1.f);
      opaque.getOpacityConstant() = 1.f;
      opaque.getEnableEmission() = true;
      if (emissionMode == SkyMeshEmissionMode::Texture ||
          emissionMode == SkyMeshEmissionMode::TextureAdditive) {
        opaque.getEmissiveColorTexture() = createRgba8Texture(
          std::array<uint8_t, 4> { 255, 255, 255, 255 });
        opaque.getEmissiveIntensity() = 8.f;
        opaque.getFilterMode() = lss::Mdl::Filter::Nearest;
        opaque.getWrapModeU() = lss::Mdl::WrapMode::Clamp;
        opaque.getWrapModeV() = lss::Mdl::WrapMode::Clamp;
      } else {
        opaque.getEmissiveColorConstant() =
          dxvk::Vector3(0.25f, 0.5f, 1.f);
        opaque.getEmissiveIntensity() = 4.f;
      }

      const auto materialHandle =
        reinterpret_cast<remixapi_MaterialHandle>(
          static_cast<uintptr_t>(
            emissionMode == SkyMeshEmissionMode::Constant
              ? 6
              : (emissionMode == SkyMeshEmissionMode::Texture ? 5 : 7)));
      m_context->getSceneManager().getAssetReplacer()->
        makeMaterialWithTexturePreload(
          *m_context,
          materialHandle,
          dxvk::MaterialData { opaque });
      geometry.externalMaterial = materialHandle;
    }

    const auto meshHandle = reinterpret_cast<remixapi_MeshHandle>(
      static_cast<uintptr_t>(
        emissionMode == SkyMeshEmissionMode::Disabled
          ? (zUp ? 3 : 4)
          : (emissionMode == SkyMeshEmissionMode::Constant
              ? 6
              : (emissionMode == SkyMeshEmissionMode::Texture ? 5 : 7))));
    std::vector<dxvk::RasterGeometry> geometries;
    geometries.push_back(std::move(geometry));
    m_context->getSceneManager().getAssetReplacer()->registerExternalMesh(
      meshHandle,
      std::move(geometries));

    dxvk::ExternalDrawState draw;
    draw.mesh = meshHandle;
    draw.doubleSided = true;
    draw.categories.set(dxvk::InstanceCategories::Sky);
    dxvk::DxvkBlendMode& blend =
      draw.drawCall.modifyMaterialData().blendMode;
    blend.enableBlending = VK_TRUE;
    blend.colorSrcFactor =
      emissionMode == SkyMeshEmissionMode::TextureAdditive
        ? VK_BLEND_FACTOR_ONE
        : VK_BLEND_FACTOR_SRC_ALPHA;
    blend.colorDstFactor =
      emissionMode == SkyMeshEmissionMode::TextureAdditive
        ? VK_BLEND_FACTOR_ONE
        : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.colorBlendOp = VK_BLEND_OP_ADD;
    blend.alphaSrcFactor =
      emissionMode == SkyMeshEmissionMode::TextureAdditive
        ? VK_BLEND_FACTOR_ZERO
        : VK_BLEND_FACTOR_ONE;
    blend.alphaDstFactor =
      emissionMode == SkyMeshEmissionMode::TextureAdditive
        ? VK_BLEND_FACTOR_ONE
        : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.alphaBlendOp = VK_BLEND_OP_ADD;
    blend.writeMask =
      VK_COLOR_COMPONENT_R_BIT |
      VK_COLOR_COMPONENT_G_BIT |
      VK_COLOR_COMPONENT_B_BIT |
      VK_COLOR_COMPONENT_A_BIT;
    if (includeBaseDome) {
      dxvk::DxvkRenderTargets renderTargets;
      renderTargets.color[0].view = m_latLongView;
      renderTargets.color[0].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      m_context->bindRenderTargets(renderTargets);

      dxvk::DomeLight baseDome {
        dxvk::Vector3(1.f),
        createDomeTexture(Color { 0.125f, 0.25f, 0.5f, 1.f }),
        dxvk::Matrix4(),
        1.f,
        BlendType::kAlpha,
      };
      const auto lightHandle =
        reinterpret_cast<remixapi_LightHandle>(static_cast<uintptr_t>(1));
      auto& sceneManager = m_context->getSceneManager();
      sceneManager.getLightManager().addExternalDomeLight(
        lightHandle,
        baseDome);
      m_context->commitExternalLightToRT(lightHandle);
      sceneManager.submitExternalDraw(
        m_context,
        std::make_unique<dxvk::ExternalDrawState>(draw));
      m_context->rasterizePendingExternalSkyDraws();
      sceneManager.getLightManager().removeExternalLight(lightHandle);
    } else {
      dxvk::RtxSkyCompositor compositor(m_device.ptr());
      const dxvk::RasterGeometry& registeredGeometry =
        m_context->getSceneManager().getAssetReplacer()->
          accessExternalMesh(meshHandle)->front();
      const std::array<dxvk::DxvkBufferSlice, 2> indexSlices {
        dxvk::DxvkBufferSlice(indexBuffers[0]),
        dxvk::DxvkBufferSlice(indexBuffers[1]),
      };
      std::vector<dxvk::SkyMeshDraw> skyDraws;
      for (const dxvk::DxvkBufferSlice& indexSlice : indexSlices) {
        dxvk::SkyMeshDraw& skyDraw = skyDraws.emplace_back();
        skyDraw.vertexBuffer = &vertexSlice;
        skyDraw.indexBuffer = &indexSlice;
        skyDraw.material = m_context->getSceneManager().getAssetReplacer()->
          accessExternalMaterial(registeredGeometry.externalMaterial);
        skyDraw.objectToWorld = draw.drawCall.getTransformData().objectToWorld;
        skyDraw.blendMode = blend;
        skyDraw.vertexCount = 3;
        skyDraw.vertexStride = sizeof(Vertex);
        skyDraw.indexStride = sizeof(uint16_t);
        skyDraw.positionOffset = offsetof(Vertex, position);
        skyDraw.texcoordOffset = offsetof(Vertex, texcoord);
        skyDraw.colorOffset = offsetof(Vertex, color);
        skyDraw.indexed = true;
        skyDraw.doubleSided = draw.doubleSided;
      }
      compositor.rasterizeSkyMeshes(m_context.ptr(), skyDraws);
    }
    dxvk::Rc<dxvk::DxvkContext> context(m_context.ptr());
    const dxvk::Rc<dxvk::DxvkImage> image =
      m_context->getResourceManager().getSkyProbe(context).image;
    if (image->info().format != VK_FORMAT_R16G16B16A16_SFLOAT) {
      throw std::runtime_error("Sky probe does not use the canonical HDR format");
    }
    return readImage(
      image,
      16,
      16,
      "Sky mesh cubemap unit test readback",
      6);
  }

  std::vector<uint16_t> runPrimaryDomeAlphaBlend() {
    VkImageSubresourceRange range {};
    range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    range.levelCount = 1;
    range.layerCount = 1;
    m_context->clearColorImage(
      m_latLongImage,
      VkClearColorValue { 0.f, 0.f, 1.f, 1.f },
      range);

    dxvk::DomeLight dome {
      dxvk::Vector3(1.f, 0.f, 0.f),
      createRgba8Texture(
        std::array<uint8_t, 4> { 255, 0, 0, 128 }),
      dxvk::Matrix4(),
      0.5f,
      BlendType::kAlpha,
    };
    dxvk::RtxSkyCompositor compositor(m_device.ptr());
    const auto& camera = m_context->getSceneManager().getCamera();
    dxvk::RtxSkyCompositorTestAccess::rasterizeDomeToTarget(
      compositor,
      m_context,
      dome,
      m_latLongView,
      camera.getViewToWorld() * camera.getProjectionToViewJittered(),
      camera.getPosition());
    return readImage(
      m_latLongImage,
      kLatLongWidth,
      kLatLongHeight,
      "Primary dome alpha blend readback");
  }

  std::vector<uint16_t> runSkyMeshChromaticWheel() {
    constexpr uint32_t segmentCount = 24;
    struct Vertex {
      float position[3];
      float texcoord[2];
      uint32_t color;
    };

    auto packColor = [](float red, float green, float blue, float alpha) {
      const auto channel = [](float value) {
        return static_cast<uint32_t>(
          std::round(std::clamp(value, 0.f, 1.f) * 255.f));
      };
      return
        (channel(alpha) << 24) |
        (channel(red) << 16) |
        (channel(green) << 8) |
        channel(blue);
    };
    auto wheelColor = [&](float angle, float alpha) {
      return packColor(
        0.5f + 0.5f * std::cos(angle),
        0.5f + 0.5f * std::cos(angle - 2.f * dxvk::kPi / 3.f),
        0.5f + 0.5f * std::cos(angle + 2.f * dxvk::kPi / 3.f),
        alpha);
    };

    std::vector<Vertex> vertices;
    vertices.reserve(1 + segmentCount * 2);
    vertices.push_back(
      Vertex { { 10.f, 0.f, 0.f }, { 0.5f, 0.5f }, 0xffffffff });
    for (uint32_t ring = 0; ring < 2; ring++) {
      const float radius = ring == 0 ? 4.f : 8.f;
      const float alpha = ring == 0 ? 1.f : 0.f;
      for (uint32_t segment = 0; segment < segmentCount; segment++) {
        const float angle =
          2.f * dxvk::kPi * static_cast<float>(segment) /
          static_cast<float>(segmentCount);
        vertices.push_back(Vertex {
          {
            10.f,
            radius * std::sin(angle),
            radius * std::cos(angle),
          },
          { 0.5f, 0.5f },
          wheelColor(angle, alpha),
        });
      }
    }

    std::vector<uint32_t> indices;
    indices.reserve(segmentCount * 9);
    constexpr uint32_t innerStart = 1;
    constexpr uint32_t outerStart = 1 + segmentCount;
    for (uint32_t segment = 0; segment < segmentCount; segment++) {
      const uint32_t next = (segment + 1) % segmentCount;
      indices.insert(
        indices.end(),
        {
          0,
          innerStart + segment,
          innerStart + next,
          innerStart + segment,
          outerStart + segment,
          outerStart + next,
          innerStart + segment,
          outerStart + next,
          innerStart + next,
        });
    }

    auto createBuffer = [&](VkDeviceSize size, const char* name) {
      dxvk::DxvkBufferCreateInfo info {};
      info.size = size;
      info.usage =
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      info.stages =
        VK_PIPELINE_STAGE_TRANSFER_BIT |
        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
      info.access =
        VK_ACCESS_TRANSFER_WRITE_BIT |
        VK_ACCESS_SHADER_READ_BIT;
      return m_device->createBuffer(
        info,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        dxvk::DxvkMemoryStats::Category::RTXBuffer,
        name);
    };

    dxvk::Rc<dxvk::DxvkBuffer> vertexBuffer =
      createBuffer(
        vertices.size() * sizeof(Vertex),
        "Projected sky wheel vertices");
    dxvk::Rc<dxvk::DxvkBuffer> indexBuffer =
      createBuffer(
        indices.size() * sizeof(uint32_t),
        "Projected sky wheel indices");
    m_context->writeToBuffer(
      vertexBuffer,
      0,
      vertices.size() * sizeof(Vertex),
      vertices.data());
    m_context->writeToBuffer(
      indexBuffer,
      0,
      indices.size() * sizeof(uint32_t),
      indices.data());
    m_context->emitMemoryBarrier(
      0,
      VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
      VK_ACCESS_SHADER_READ_BIT);

    const dxvk::DxvkBufferSlice vertexSlice(vertexBuffer);
    const dxvk::DxvkBufferSlice indexSlice(indexBuffer);
    dxvk::RasterGeometry geometry;
    geometry.vertexCount = static_cast<uint32_t>(vertices.size());
    geometry.indexCount = static_cast<uint32_t>(indices.size());
    geometry.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    geometry.positionBuffer = dxvk::RasterBuffer(
      vertexSlice,
      offsetof(Vertex, position),
      sizeof(Vertex),
      VK_FORMAT_R32G32B32_SFLOAT);
    geometry.texcoordBuffer = dxvk::RasterBuffer(
      vertexSlice,
      offsetof(Vertex, texcoord),
      sizeof(Vertex),
      VK_FORMAT_R32G32_SFLOAT);
    geometry.color0Buffer = dxvk::RasterBuffer(
      vertexSlice,
      offsetof(Vertex, color),
      sizeof(Vertex),
      VK_FORMAT_R8G8B8A8_UNORM);
    geometry.indexBuffer = dxvk::RasterBuffer(
      indexSlice,
      0,
      sizeof(uint32_t),
      VK_INDEX_TYPE_UINT32);

    const auto meshHandle = reinterpret_cast<remixapi_MeshHandle>(8);
    std::vector<dxvk::RasterGeometry> geometries;
    geometries.push_back(std::move(geometry));
    m_context->getSceneManager().getAssetReplacer()->registerExternalMesh(
      meshHandle,
      std::move(geometries));

    dxvk::ExternalDrawState draw;
    draw.mesh = meshHandle;
    draw.doubleSided = true;
    dxvk::DxvkBlendMode& blend =
      draw.drawCall.modifyMaterialData().blendMode;
    blend.enableBlending = VK_TRUE;
    blend.colorSrcFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    blend.colorDstFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.colorBlendOp = VK_BLEND_OP_ADD;
    blend.alphaSrcFactor = VK_BLEND_FACTOR_ONE;
    blend.alphaDstFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.alphaBlendOp = VK_BLEND_OP_ADD;
    blend.writeMask =
      VK_COLOR_COMPONENT_R_BIT |
      VK_COLOR_COMPONENT_G_BIT |
      VK_COLOR_COMPONENT_B_BIT |
      VK_COLOR_COMPONENT_A_BIT;

    VkImageSubresourceRange range {};
    range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    range.levelCount = 1;
    range.layerCount = 6;
    m_context->clearColorImage(
      m_projectedCubeImage,
      VkClearColorValue { 0.f, 0.f, 0.f, 0.f },
      range);

    dxvk::RtxSkyCompositor compositor(m_device.ptr());
    dxvk::RtxSkyCompositorTestAccess::rasterizeSkyProbeSkyMesh(
      compositor,
      m_context,
      draw,
      m_projectedCubeViews);
    return readImage(
      m_projectedCubeImage,
      kProjectedCubeSide,
      kProjectedCubeSide,
      "Projected sky wheel cubemap readback",
      6);
  }

  std::vector<uint16_t> runSkyProbeDirectionalDome() {
    return runSkyProbeDome(
      createDirectionalDomeTexture(),
      dxvk::Vector3(1.f),
      1.f,
      BlendType::kAlpha,
      Color { 0.f, 0.f, 0.f, 0.f });
  }

  std::vector<uint16_t> runSkyProbeDomeBlend(
      BlendType blendType,
      float opacity) {
    return runSkyProbeDome(
      createDomeTexture(Color { 0.5f, 0.25f, 1.f, 0.5f }),
      dxvk::Vector3(2.f, 1.f, 0.5f),
      opacity,
      blendType,
      Color { 0.25f, 0.5f, 0.75f, 1.f });
  }

  std::vector<uint16_t> runApiOnlySkyAcrossFrames() {
    const dxvk::RtxOptionLayer* testLayer =
      dxvk::RtxOptionLayer::getDerivedLayer();
    dxvk::RtxOptions::skyProbeSide.setImmediately(16, testLayer);

    dxvk::DxvkRenderTargets renderTargets;
    renderTargets.color[0].view = m_latLongView;
    renderTargets.color[0].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    m_context->bindRenderTargets(renderTargets);

    dxvk::DomeLight dome {
      dxvk::Vector3(1.f),
      createDomeTexture(Color { 1.f, 0.f, 0.f, 0.5f }),
      dxvk::Matrix4(),
      1.f,
      BlendType::kAlpha,
    };
    const auto lightHandle =
      reinterpret_cast<remixapi_LightHandle>(static_cast<uintptr_t>(2));
    auto& sceneManager = m_context->getSceneManager();
    auto& lightManager = sceneManager.getLightManager();
    lightManager.addExternalDomeLight(lightHandle, dome);
    m_context->commitExternalLightToRT(lightHandle);
    m_context->rasterizePendingExternalSkyDraws();
    m_device->incrementPresentCount();
    m_context->commitExternalLightToRT(lightHandle);
    m_context->rasterizePendingExternalSkyDraws();
    lightManager.removeExternalLight(lightHandle);

    dxvk::Rc<dxvk::DxvkContext> context(m_context.ptr());
    return readImage(
      m_context->getResourceManager().getSkyProbe(context).image,
      16,
      16,
      "API-only sky frame clear readback",
      6);
  }

  // A game sky draw requests the sky images in the game's format, before the API sky layers of the frame.
  void runGameSkyReplacedByApiSky() {
    const dxvk::RtxOptionLayer* testLayer =
      dxvk::RtxOptionLayer::getDerivedLayer();
    dxvk::RtxOptions::skyProbeSide.setImmediately(16, testLayer);

    dxvk::Rc<dxvk::DxvkContext> context(m_context.ptr());
    dxvk::Resources& resources = m_context->getResourceManager();
    constexpr VkFormat gameSkyFormat = VK_FORMAT_B8G8R8A8_SRGB;
    const dxvk::Rc<dxvk::DxvkImage> gameSkyProbe =
      resources.getSkyProbe(context, gameSkyFormat).image;
    const dxvk::Rc<dxvk::DxvkImage> gameSkyMatte =
      resources.getSkyMatte(context, gameSkyFormat).image;

    dxvk::DomeLight dome {
      dxvk::Vector3(1.f),
      createDomeTexture(Color { 1.f, 0.f, 0.f, 1.f }),
      dxvk::Matrix4(),
      1.f,
      BlendType::kAlpha,
    };
    const auto lightHandle =
      reinterpret_cast<remixapi_LightHandle>(static_cast<uintptr_t>(3));
    auto& lightManager = m_context->getSceneManager().getLightManager();
    lightManager.addExternalDomeLight(lightHandle, dome);
    m_context->commitExternalLightToRT(lightHandle);
    m_context->rasterizePendingExternalSkyDraws();
    lightManager.removeExternalLight(lightHandle);

    if (resources.getSkyProbe(context).image->info().format != VK_FORMAT_R16G16B16A16_SFLOAT
        || resources.getSkyMatte(context).image->info().format != VK_FORMAT_R16G16B16A16_SFLOAT) {
      throw std::runtime_error("API sky layers did not replace the game sky images");
    }
    if (resources.getSkyProbe(context, gameSkyFormat).image != gameSkyProbe
        || resources.getSkyMatte(context, gameSkyFormat).image != gameSkyMatte) {
      throw std::runtime_error("Game sky images were recreated after API sky layers");
    }
  }

private:
  void clearSkyProbe() {
    dxvk::Rc<dxvk::DxvkContext> context(m_context.ptr());
    const dxvk::Resources::Resource skyProbe =
      m_context->getResourceManager().getSkyProbe(
        context,
        VK_FORMAT_R16G16B16A16_SFLOAT);
    VkImageSubresourceRange range {};
    range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    range.levelCount = 1;
    range.layerCount = 6;
    m_context->clearColorImage(
      skyProbe.image,
      VkClearColorValue { 0.f, 0.f, 0.f, 0.f },
      range);
  }

  dxvk::TextureRef createRgba8Texture(
      const std::array<uint8_t, 4>& color) {
    constexpr uint32_t width = 2;
    constexpr uint32_t height = 2;
    dxvk::DxvkImageCreateInfo info {};
    info.type = VK_IMAGE_TYPE_2D;
    info.format = VK_FORMAT_R8G8B8A8_UNORM;
    info.sampleCount = VK_SAMPLE_COUNT_1_BIT;
    info.extent = { width, height, 1 };
    info.numLayers = 1;
    info.mipLevels = 1;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.stages =
      VK_PIPELINE_STAGE_TRANSFER_BIT |
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    info.access =
      VK_ACCESS_TRANSFER_WRITE_BIT |
      VK_ACCESS_SHADER_READ_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.layout = VK_IMAGE_LAYOUT_GENERAL;
    dxvk::Rc<dxvk::DxvkImage> image = m_device->createImage(
      info,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
      dxvk::DxvkMemoryStats::Category::RTXRenderTarget,
      "Sky mesh emissive unit test texture");
    m_context->changeImageLayout(image, VK_IMAGE_LAYOUT_GENERAL);

    std::array<std::array<uint8_t, 4>, width * height> pixels;
    pixels.fill(color);
    const VkImageSubresourceLayers subresource {
      VK_IMAGE_ASPECT_COLOR_BIT,
      0,
      0,
      1,
    };
    m_context->updateImage(
      image,
      subresource,
      VkOffset3D { 0, 0, 0 },
      VkExtent3D { width, height, 1 },
      pixels.data(),
      width * sizeof(color),
      width * height * sizeof(color));

    dxvk::DxvkImageViewCreateInfo viewInfo {};
    viewInfo.type = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = info.format;
    viewInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    viewInfo.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.numLevels = 1;
    viewInfo.numLayers = 1;
    return dxvk::TextureRef(m_device->createImageView(image, viewInfo));
  }

  dxvk::TextureRef createDomeTexture(const Color& color) {
    constexpr uint32_t width = 8;
    constexpr uint32_t height = 4;
    return createDomeTexture(
      width,
      height,
      std::vector<Color>(width * height, color));
  }

  dxvk::TextureRef createDirectionalDomeTexture() {
    constexpr uint32_t width = 128;
    constexpr uint32_t height = 64;
    std::vector<Color> pixels(width * height);
    for (uint32_t y = 0; y < height; y++) {
      const float v =
        (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
      const float latitude = (0.5f - v) * dxvk::kPi;
      const float cosLatitude = std::cos(latitude);
      for (uint32_t x = 0; x < width; x++) {
        const float u =
          (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
        const float longitude = (u - 0.5f) * 2.f * dxvk::kPi;
        const Color directionColor {
          0.5f + 0.5f * cosLatitude * std::sin(longitude),
          0.5f + 0.5f * cosLatitude * std::cos(longitude),
          0.5f + 0.5f * std::sin(latitude),
          1.f,
        };
        pixels[y * width + x] = directionColor;
      }
    }
    return createDomeTexture(width, height, pixels);
  }

  dxvk::TextureRef createDomeTexture(
      uint32_t width,
      uint32_t height,
      const std::vector<Color>& pixels) {
    if (pixels.size() != width * height) {
      throw std::runtime_error(
        "Sky dome test texture has an unexpected pixel count");
    }

    dxvk::DxvkImageCreateInfo info {};
    info.type = VK_IMAGE_TYPE_2D;
    info.format = VK_FORMAT_R32G32B32A32_SFLOAT;
    info.sampleCount = VK_SAMPLE_COUNT_1_BIT;
    info.extent = { width, height, 1 };
    info.numLayers = 1;
    info.mipLevels = 1;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.stages =
      VK_PIPELINE_STAGE_TRANSFER_BIT |
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    info.access =
      VK_ACCESS_TRANSFER_WRITE_BIT |
      VK_ACCESS_SHADER_READ_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.layout = VK_IMAGE_LAYOUT_GENERAL;
    dxvk::Rc<dxvk::DxvkImage> image = m_device->createImage(
      info,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
      dxvk::DxvkMemoryStats::Category::RTXRenderTarget,
      "Sky dome layer unit test texture");
    m_context->changeImageLayout(image, VK_IMAGE_LAYOUT_GENERAL);

    const VkImageSubresourceLayers subresource {
      VK_IMAGE_ASPECT_COLOR_BIT,
      0,
      0,
      1,
    };
    m_context->updateImage(
      image,
      subresource,
      VkOffset3D { 0, 0, 0 },
      VkExtent3D { width, height, 1 },
      pixels.data(),
      width * sizeof(Color),
      width * height * sizeof(Color));

    dxvk::DxvkImageViewCreateInfo viewInfo {};
    viewInfo.type = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = info.format;
    viewInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    viewInfo.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.numLevels = 1;
    viewInfo.numLayers = 1;
    return dxvk::TextureRef(m_device->createImageView(image, viewInfo));
  }

  std::vector<uint16_t> runSkyProbeDome(
      const dxvk::TextureRef& texture,
      const dxvk::Vector3& radiance,
      float opacity,
      BlendType blendType,
      const Color& clearColor) {
    VkImageSubresourceRange range {};
    range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    range.levelCount = 1;
    range.layerCount = 6;
    m_context->clearColorImage(
      m_projectedCubeImage,
      VkClearColorValue {
        clearColor[0],
        clearColor[1],
        clearColor[2],
        clearColor[3]
      },
      range);

    dxvk::DomeLight dome {
      radiance,
      texture,
      dxvk::Matrix4(),
      opacity,
      blendType,
    };
    dxvk::RtxSkyCompositor compositor(m_device.ptr());
    const dxvk::Vector3 cameraPosition = m_context->getSceneManager().getCamera().getPosition();
    for (uint32_t face = 0; face < m_projectedCubeViews.size(); face++) {
      dxvk::RtxSkyCompositorTestAccess::rasterizeDomeToTarget(
        compositor,
        m_context,
        dome,
        m_projectedCubeViews[face],
        dxvk::inverse(dxvk::makeViewMatrixForCubePlane(face, cameraPosition)),
        cameraPosition);
    }
    return readImage(
      m_projectedCubeImage,
      kProjectedCubeSide,
      kProjectedCubeSide,
      "Projected sky dome cubemap readback",
      6);
  }

  std::vector<uint16_t> readImage(
      const dxvk::Rc<dxvk::DxvkImage>& image,
      uint32_t width,
      uint32_t height,
      const char* name,
      uint32_t layerCount = 1) {
    dxvk::DxvkBufferCreateInfo readbackInfo {};
    readbackInfo.size =
      width * height * layerCount * kHalfPixelBytes;
    readbackInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    readbackInfo.stages =
      VK_PIPELINE_STAGE_TRANSFER_BIT |
      VK_PIPELINE_STAGE_HOST_BIT;
    readbackInfo.access =
      VK_ACCESS_TRANSFER_WRITE_BIT |
      VK_ACCESS_HOST_READ_BIT;

    const VkMemoryPropertyFlags memoryFlags =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
      VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    dxvk::Rc<dxvk::DxvkBuffer> readback = m_device->createBuffer(
      readbackInfo,
      memoryFlags,
      dxvk::DxvkMemoryStats::Category::RTXBuffer,
      name);

    const VkImageSubresourceLayers subresource {
      VK_IMAGE_ASPECT_COLOR_BIT,
      0,
      0,
      layerCount,
    };
    m_context->copyImageToBuffer(
      readback,
      0,
      kHalfPixelBytes,
      0,
      image,
      subresource,
      VkOffset3D { 0, 0, 0 },
      VkExtent3D { width, height, 1 });
    m_context->emitMemoryBarrier(
      0,
      VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_PIPELINE_STAGE_HOST_BIT,
      VK_ACCESS_HOST_READ_BIT);
    m_context->flushCommandList();
    m_device->waitForIdle();

    const auto* mapped = static_cast<const uint16_t*>(readback->mapPtr(0));
    if (mapped == nullptr) {
      throw std::runtime_error(std::string(name) + " is not mapped");
    }
    const size_t valueCount = readbackInfo.size / sizeof(uint16_t);
    return std::vector<uint16_t>(mapped, mapped + valueCount);
  }

  void createImages() {
    dxvk::DxvkImageCreateInfo latLongInfo {};
    latLongInfo.type = VK_IMAGE_TYPE_2D;
    latLongInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    latLongInfo.flags = 0;
    latLongInfo.sampleCount = VK_SAMPLE_COUNT_1_BIT;
    latLongInfo.extent = { kLatLongWidth, kLatLongHeight, 1 };
    latLongInfo.numLayers = 1;
    latLongInfo.mipLevels = 1;
    latLongInfo.usage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
      VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    latLongInfo.stages =
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
      VK_PIPELINE_STAGE_TRANSFER_BIT;
    latLongInfo.access =
      VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
      VK_ACCESS_TRANSFER_READ_BIT;
    latLongInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    latLongInfo.layout = VK_IMAGE_LAYOUT_GENERAL;
    m_latLongImage = m_device->createImage(
      latLongInfo,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
      dxvk::DxvkMemoryStats::Category::RTXRenderTarget,
      "Sky transform unit test lat-long");
    m_context->changeImageLayout(m_latLongImage, VK_IMAGE_LAYOUT_GENERAL);

    dxvk::DxvkImageViewCreateInfo latLongViewInfo {};
    latLongViewInfo.type = VK_IMAGE_VIEW_TYPE_2D;
    latLongViewInfo.format = latLongInfo.format;
    latLongViewInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    latLongViewInfo.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    latLongViewInfo.minLevel = 0;
    latLongViewInfo.numLevels = 1;
    latLongViewInfo.minLayer = 0;
    latLongViewInfo.numLayers = 1;
    m_latLongView = m_device->createImageView(m_latLongImage, latLongViewInfo);

    dxvk::DxvkImageCreateInfo projectedCubeInfo {};
    projectedCubeInfo.type = VK_IMAGE_TYPE_2D;
    projectedCubeInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    projectedCubeInfo.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    projectedCubeInfo.sampleCount = VK_SAMPLE_COUNT_1_BIT;
    projectedCubeInfo.extent = {
      kProjectedCubeSide,
      kProjectedCubeSide,
      1
    };
    projectedCubeInfo.numLayers = 6;
    projectedCubeInfo.mipLevels = 1;
    projectedCubeInfo.usage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
      VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
      VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    projectedCubeInfo.stages =
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
      VK_PIPELINE_STAGE_TRANSFER_BIT;
    projectedCubeInfo.access =
      VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
      VK_ACCESS_TRANSFER_READ_BIT |
      VK_ACCESS_TRANSFER_WRITE_BIT;
    projectedCubeInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    projectedCubeInfo.layout = VK_IMAGE_LAYOUT_GENERAL;
    m_projectedCubeImage = m_device->createImage(
      projectedCubeInfo,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
      dxvk::DxvkMemoryStats::Category::RTXRenderTarget,
      "Projected sky unit test cube");
    m_context->changeImageLayout(
      m_projectedCubeImage,
      VK_IMAGE_LAYOUT_GENERAL);

    dxvk::DxvkImageViewCreateInfo projectedFaceViewInfo {};
    projectedFaceViewInfo.type = VK_IMAGE_VIEW_TYPE_2D;
    projectedFaceViewInfo.format = projectedCubeInfo.format;
    projectedFaceViewInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    projectedFaceViewInfo.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    projectedFaceViewInfo.numLevels = 1;
    projectedFaceViewInfo.numLayers = 1;
    for (uint32_t face = 0; face < m_projectedCubeViews.size(); face++) {
      projectedFaceViewInfo.minLayer = face;
      m_projectedCubeViews[face] =
        m_device->createImageView(
          m_projectedCubeImage,
          projectedFaceViewInfo);
    }
  }

  dxvk::Rc<dxvk::DxvkInstance> m_instance;
  dxvk::Rc<dxvk::DxvkAdapter> m_adapter;
  dxvk::Rc<dxvk::DxvkDevice> m_device;
  // Declared after the device and before the context, so it shuts the device down once the context is released.
  std::unique_ptr<DeviceGuard> m_deviceGuard;
  dxvk::Rc<dxvk::RtxContext> m_context;
  dxvk::Rc<dxvk::DxvkImage> m_latLongImage;
  dxvk::Rc<dxvk::DxvkImageView> m_latLongView;
  dxvk::Rc<dxvk::DxvkImage> m_projectedCubeImage;
  std::array<dxvk::Rc<dxvk::DxvkImageView>, 6> m_projectedCubeViews;
};

Color readCubePixel(
    const std::vector<uint16_t>& image,
    uint32_t face,
    uint32_t x,
    uint32_t y,
    uint32_t side = kProjectedCubeSide) {
  const size_t offset =
    ((face * side + y) * side + x) *
    kChannelCount;
  return {
    f16tof32(image[offset + 0]),
    f16tof32(image[offset + 1]),
    f16tof32(image[offset + 2]),
    f16tof32(image[offset + 3]),
  };
}

void testPrimaryDomeAlphaBlend(SkyTransformGpuFixture& fixture) {
  const std::vector<uint16_t> image =
    fixture.runPrimaryDomeAlphaBlend();
  constexpr float sourceAlpha = 128.f / 255.f;
  constexpr float opacity = 0.5f;
  constexpr Color expected {
    sourceAlpha * opacity,
    0.f,
    1.f - sourceAlpha * opacity,
    1.f,
  };
  constexpr float tolerance = 0.01f;
  for (size_t pixel = 0; pixel < image.size() / kChannelCount; pixel++) {
    for (uint32_t channel = 0; channel < kChannelCount; channel++) {
      const float actual =
        f16tof32(image[pixel * kChannelCount + channel]);
      if (std::abs(actual - expected[channel]) > tolerance) {
        throw std::runtime_error(
          "Primary dome alpha blend mismatch at pixel " +
          std::to_string(pixel) + ", channel " +
          std::to_string(channel) + ": expected " +
          std::to_string(expected[channel]) + ", got " +
          std::to_string(actual));
      }
    }
  }
}

void testSkyMeshChromaticWheelCubemap(SkyTransformGpuFixture& fixture) {
  const std::vector<uint16_t> image =
    fixture.runSkyMeshChromaticWheel();

  float maxAlphaOutsideEast = 0.f;
  for (uint32_t face = West; face <= Down; face++) {
    for (uint32_t y = 0; y < kProjectedCubeSide; y++) {
      for (uint32_t x = 0; x < kProjectedCubeSide; x++) {
        maxAlphaOutsideEast = std::max(
          maxAlphaOutsideEast,
          readCubePixel(image, face, x, y)[3]);
      }
    }
  }
  if (maxAlphaOutsideEast > 0.01f) {
    throw std::runtime_error(
      "Projected sky wheel leaked onto a non-East cubemap face");
  }

  const uint32_t center = kProjectedCubeSide / 2;
  const Color centerPixel = readCubePixel(image, East, center, center);
  if (centerPixel[3] < 0.98f) {
    throw std::runtime_error(
      "Projected sky wheel center is not opaque");
  }

  const Color innerPixel =
    readCubePixel(image, East, center + 9, center);
  const Color fadeInnerPixel =
    readCubePixel(image, East, center + 15, center);
  const Color fadePixel =
    readCubePixel(image, East, center + 19, center);
  const Color outsidePixel =
    readCubePixel(image, East, center + 29, center);
  if (innerPixel[3] < 0.95f) {
    throw std::runtime_error(
      "Projected sky wheel inner ring lost flat opacity");
  }
  if (fadeInnerPixel[3] <= fadePixel[3] ||
      fadeInnerPixel[3] > 0.95f ||
      fadePixel[3] < 0.2f ||
      fadePixel[3] > 0.8f) {
    throw std::runtime_error(
      "Projected sky wheel outer ring does not fade");
  }
  for (uint32_t channel = 0; channel < 3; channel++) {
    const float fadeInnerColor =
      fadeInnerPixel[channel] / fadeInnerPixel[3];
    const float fadeColor = fadePixel[channel] / fadePixel[3];
    if (std::abs(fadeColor - fadeInnerColor) > 0.15f) {
      throw std::runtime_error(
        "Projected sky wheel changed hue through its opacity fade");
    }
  }
  if (outsidePixel[3] > 0.01f) {
    throw std::runtime_error(
      "Projected sky wheel extends beyond its transparent edge");
  }

  std::array<float, 3> maximumOpaqueDominance {};
  uint32_t opaquePixels = 0;
  uint32_t translucentPixels = 0;
  for (uint32_t y = 0; y < kProjectedCubeSide; y++) {
    for (uint32_t x = 0; x < kProjectedCubeSide; x++) {
      const Color pixel = readCubePixel(image, East, x, y);
      if (pixel[3] > 0.95f) {
        opaquePixels++;
        for (uint32_t channel = 0; channel < 3; channel++) {
          const float otherMaximum = std::max(
            pixel[(channel + 1) % 3],
            pixel[(channel + 2) % 3]);
          maximumOpaqueDominance[channel] = std::max(
            maximumOpaqueDominance[channel],
            pixel[channel] - otherMaximum);
        }
      } else if (pixel[3] > 0.05f) {
        translucentPixels++;
      }
    }
  }
  if (opaquePixels < 300 || translucentPixels < 500) {
    throw std::runtime_error(
      "Projected sky wheel did not rasterize both opacity regions");
  }
  if (*std::min_element(
        maximumOpaqueDominance.begin(),
        maximumOpaqueDominance.end()) < 0.5f) {
    throw std::runtime_error(
      "Projected sky wheel does not contain the full color wheel");
  }
}

void testSkyProbeDirectionalDome(SkyTransformGpuFixture& fixture) {
  constexpr float tolerance = 0.04f;
  const std::vector<uint16_t> image =
    fixture.runSkyProbeDirectionalDome();
  const std::array<dxvk::Vector3, 6> targets {{
    dxvk::Vector3 { +1.f,  0.f,  0.f },
    dxvk::Vector3 { -1.f,  0.f,  0.f },
    dxvk::Vector3 {  0.f, +1.f,  0.f },
    dxvk::Vector3 {  0.f, -1.f,  0.f },
    dxvk::Vector3 {  0.f,  0.f, +1.f },
    dxvk::Vector3 {  0.f,  0.f, -1.f },
  }};
  const std::array<dxvk::Vector3, 6> ups {{
    dxvk::Vector3 { 0.f, +1.f,  0.f },
    dxvk::Vector3 { 0.f, +1.f,  0.f },
    dxvk::Vector3 { 0.f,  0.f, -1.f },
    dxvk::Vector3 { 0.f,  0.f, +1.f },
    dxvk::Vector3 { 0.f, +1.f,  0.f },
    dxvk::Vector3 { 0.f, +1.f,  0.f },
  }};

  for (uint32_t face = 0; face < targets.size(); face++) {
    const dxvk::Vector3 axisX = cross(ups[face], targets[face]);
    const dxvk::Vector3 axisY = cross(targets[face], axisX);
    for (uint32_t y = 0; y < kProjectedCubeSide; y++) {
      for (uint32_t x = 0; x < kProjectedCubeSide; x++) {
        const float ndcX =
          2.f * (static_cast<float>(x) + 0.5f) /
          static_cast<float>(kProjectedCubeSide) - 1.f;
        const float ndcY =
          1.f - 2.f * (static_cast<float>(y) + 0.5f) /
          static_cast<float>(kProjectedCubeSide);
        const dxvk::Vector3 direction = normalize(
          axisX * ndcX + axisY * ndcY + targets[face]);
        const Color actual = readCubePixel(image, face, x, y);
        for (uint32_t channel = 0; channel < 3; channel++) {
          const float expected = 0.5f + 0.5f * direction[channel];
          if (std::abs(actual[channel] - expected) > tolerance) {
            throw std::runtime_error(
              "Projected sky dome direction mismatch on face " +
              std::to_string(face) + " at (" +
              std::to_string(x) + ", " + std::to_string(y) + ")");
          }
        }
        if (actual[3] < 0.99f) {
          throw std::runtime_error(
            "Projected sky dome lost opacity on face " +
            std::to_string(face));
        }
      }
    }
  }
}

void testSkyProbeDomeBlendModes(SkyTransformGpuFixture& fixture) {
  constexpr std::array<BlendType, 11> blendTypes {{
    BlendType::kAlpha,
    BlendType::kAlphaEmissive,
    BlendType::kReverseAlphaEmissive,
    BlendType::kColor,
    BlendType::kColorEmissive,
    BlendType::kReverseColorEmissive,
    BlendType::kEmissive,
    BlendType::kMultiplicative,
    BlendType::kDoubleMultiplicative,
    BlendType::kReverseAlpha,
    BlendType::kReverseColor,
  }};
  constexpr std::array<float, 3> opacities {{ 0.f, 0.5f, 1.f }};
  constexpr Color source { 1.f, 0.25f, 0.5f, 0.5f };
  constexpr Color destination { 0.25f, 0.5f, 0.75f, 1.f };
  constexpr float tolerance = 0.01f;

  const auto sourceTerm = [&](BlendType blendType, uint32_t channel) {
    switch (blendType) {
      case BlendType::kAlpha:
      case BlendType::kAlphaEmissive:
        return source[channel] * source[3];
      case BlendType::kReverseAlphaEmissive:
      case BlendType::kReverseAlpha:
        return source[channel] * (1.f - source[3]);
      case BlendType::kColor:
      case BlendType::kColorEmissive:
        return source[channel] * source[channel];
      case BlendType::kReverseColorEmissive:
      case BlendType::kReverseColor:
        return source[channel] * (1.f - source[channel]);
      case BlendType::kEmissive:
        return source[channel];
      case BlendType::kMultiplicative:
      case BlendType::kDoubleMultiplicative:
        return 0.f;
      default:
        throw std::runtime_error("Unexpected sky dome blend type");
    }
  };
  const auto destinationFactor = [&](BlendType blendType, uint32_t channel) {
    switch (blendType) {
      case BlendType::kColor:
        return 1.f - source[channel];
      case BlendType::kMultiplicative:
        return source[channel];
      case BlendType::kDoubleMultiplicative:
        return 2.f * source[channel];
      case BlendType::kReverseAlpha:
        return source[3];
      case BlendType::kReverseColor:
        return source[channel];
      case BlendType::kAlpha:
        return 1.f - source[3];
      default:
        return 1.f;
    }
  };

  for (BlendType blendType : blendTypes) {
    for (float opacity : opacities) {
      Color expected {};
      for (uint32_t channel = 0; channel < 3; channel++) {
        expected[channel] =
          destination[channel] *
            (1.f - opacity * (1.f - destinationFactor(blendType, channel))) +
          opacity * sourceTerm(blendType, channel);
      }
      const float sourceAlpha = source[3] * opacity;
      expected[3] =
        destination[3] * (1.f - sourceAlpha) + sourceAlpha;

      const std::vector<uint16_t> image =
        fixture.runSkyProbeDomeBlend(blendType, opacity);
      for (size_t pixel = 0; pixel < image.size() / kChannelCount; pixel++) {
        for (uint32_t channel = 0; channel < kChannelCount; channel++) {
          const float actual =
            f16tof32(image[pixel * kChannelCount + channel]);
          if (std::abs(actual - expected[channel]) > tolerance) {
            throw std::runtime_error(
              "Projected sky dome blend mismatch for mode " +
              std::to_string(static_cast<uint32_t>(blendType)) +
              ", opacity " + std::to_string(opacity) +
              ", channel " + std::to_string(channel));
          }
        }
      }
    }
  }
}

void testOrderedSkyComposition(SkyTransformGpuFixture& fixture) {
  const std::vector<uint16_t> image = fixture.runSkyMeshAcrossSeam(
    true,
    SkyMeshEmissionMode::Disabled,
    true);
  constexpr Color base { 0.125f, 0.25f, 0.5f, 1.f };
  constexpr float tolerance = 0.02f;

  uint32_t basePixels = 0;
  uint32_t overlayPixels = 0;
  std::array<float, 3> minimum;
  minimum.fill(std::numeric_limits<float>::max());
  std::array<float, 3> maximum {};
  for (size_t pixel = 0; pixel < image.size() / kChannelCount; pixel++) {
    bool matchesBase = true;
    bool isOverlay = true;
    for (uint32_t channel = 0; channel < 3; channel++) {
      const float actual =
        f16tof32(image[pixel * kChannelCount + channel]);
      minimum[channel] = std::min(minimum[channel], actual);
      maximum[channel] = std::max(maximum[channel], actual);
      matchesBase &=
        std::abs(actual - base[channel]) <= tolerance;
      isOverlay &= actual > base[channel] + 0.05f;
    }
    basePixels += matchesBase;
    overlayPixels += isOverlay;
    if (f16tof32(image[pixel * kChannelCount + 3]) < 0.99f) {
      throw std::runtime_error(
        "Ordered sky cubemap lost opaque base coverage");
    }
  }
  if (basePixels == 0 || overlayPixels == 0) {
    throw std::runtime_error(
      "Ordered sky cubemap does not preserve dome-then-mesh composition order: base=" +
      std::to_string(basePixels) + ", overlay=" +
      std::to_string(overlayPixels) + ", range=(" +
      std::to_string(minimum[0]) + "-" + std::to_string(maximum[0]) +
      ", " + std::to_string(minimum[1]) + "-" +
      std::to_string(maximum[1]) + ", " +
      std::to_string(minimum[2]) + "-" +
      std::to_string(maximum[2]) + ")");
  }
}

void testApiOnlySkyFrameClear(SkyTransformGpuFixture& fixture) {
  const std::vector<uint16_t> image =
    fixture.runApiOnlySkyAcrossFrames();
  constexpr Color expected { 0.5f, 0.f, 0.f, 0.5f };
  constexpr float tolerance = 0.01f;
  for (size_t pixel = 0; pixel < image.size() / kChannelCount; pixel++) {
    for (uint32_t channel = 0; channel < kChannelCount; channel++) {
      const float actual =
        f16tof32(image[pixel * kChannelCount + channel]);
      if (std::abs(actual - expected[channel]) > tolerance) {
        throw std::runtime_error(
          "API-only sky accumulated across frames at pixel " +
          std::to_string(pixel) + ", channel " +
          std::to_string(channel));
      }
    }
  }
}

void testSkyMeshSphericalRasterization(SkyTransformGpuFixture& fixture) {
  for (bool zUp : { true, false }) {
    const std::vector<uint16_t> image =
      fixture.runSkyMeshAcrossSeam(zUp);

    constexpr float expectedOpacity = 128.f / 255.f;
    constexpr float tolerance = 0.03f;
    const uint32_t targetFace = zUp ? South : Down;
    const Color center = readCubePixel(image, targetFace, 8, 8, 16);
    for (uint32_t channel = 0; channel < 3; channel++) {
      if (std::abs(center[channel] - expectedOpacity) > tolerance) {
        throw std::runtime_error(
          std::string(zUp ? "Z-up" : "Y-up") +
          " sky mesh cubemap projection mismatch on channel " +
          std::to_string(channel));
      }
    }

    const Color background = readCubePixel(
      image,
      zUp ? North : Up,
      8,
      8,
      16);
    for (float channel : background) {
      if (std::abs(channel) > tolerance) {
        throw std::runtime_error(
          "Sky mesh rasterized onto the opposite cubemap face");
      }
    }
  }
}

void testSkyMeshHdrRadiance(SkyTransformGpuFixture& fixture) {
  constexpr float opacity = 128.f / 255.f;
  constexpr float tolerance = 0.04f;
  const std::array cases = {
    std::pair {
      SkyMeshEmissionMode::Constant,
      Color { 2.f * opacity, 3.f * opacity, 5.f * opacity, opacity },
    },
    std::pair {
      SkyMeshEmissionMode::Texture,
      Color { 9.f * opacity, 9.f * opacity, 9.f * opacity, opacity },
    },
    std::pair {
      SkyMeshEmissionMode::TextureAdditive,
      Color { 9.f * opacity, 9.f * opacity, 9.f * opacity, 0.f },
    },
  };

  for (const auto& [mode, expected] : cases) {
    const std::vector<uint16_t> image =
      fixture.runSkyMeshAcrossSeam(true, mode);
    const Color actual = readCubePixel(image, South, 8, 8, 16);
    for (uint32_t channel = 0; channel < 3; channel++) {
      if (std::abs(actual[channel] - expected[channel]) > tolerance) {
        throw std::runtime_error(
          "Sky mesh cubemap HDR composition mismatch for mode " +
          std::to_string(static_cast<uint32_t>(mode)) + ", channel " +
          std::to_string(channel) + ": expected " +
          std::to_string(expected[channel]) + ", got " +
          std::to_string(actual[channel]));
      }
    }
  }
}

}

int main() {
  try {
    std::cout << "Begin sky transform GPU tests" << std::endl;
    SkyTransformGpuFixture fixture;
    testPrimaryDomeAlphaBlend(fixture);
    testSkyMeshChromaticWheelCubemap(fixture);
    testSkyProbeDirectionalDome(fixture);
    testSkyProbeDomeBlendModes(fixture);
    testOrderedSkyComposition(fixture);
    testApiOnlySkyFrameClear(fixture);
    fixture.runGameSkyReplacedByApiSky();
    testSkyMeshSphericalRasterization(fixture);
    testSkyMeshHdrRadiance(fixture);
    std::cout << "All sky transform GPU tests passed" << std::endl;
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << std::endl;
    return 1;
  }
}
