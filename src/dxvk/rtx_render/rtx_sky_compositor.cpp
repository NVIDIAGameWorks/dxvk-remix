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
#include "rtx_sky_compositor.h"

#include <cstddef>
#include <cstring>

#include "dxvk_device.h"
#include "rtx_context.h"
#include "rtx_light_manager.h"
#include "rtx_options.h"
#include "rtx_scene_manager.h"
#include "rtx_shader_manager.h"
#include "rtx_sky_utils.h"

#include <rtx_shaders/sky_dome_raster_fragment.h>
#include <rtx_shaders/sky_dome_raster_vertex.h>
#include <rtx_shaders/sky_mesh_fragment.h>
#include <rtx_shaders/sky_mesh_projected_vertex.h>

#include "rtx/pass/sky_composite/sky_dome_raster.h"
#include "rtx/pass/sky_composite/sky_mesh.h"

namespace dxvk {

namespace {

class SkyDomeRasterVertexShader : public ManagedShader {
  SHADER_SOURCE(SkyDomeRasterVertexShader, VK_SHADER_STAGE_VERTEX_BIT, sky_dome_raster_vertex)

  PUSH_CONSTANTS(SkyDomeRasterArgs)

  BEGIN_PARAMETER()
  END_PARAMETER()

  INTERFACE_OUTPUT_SLOTS(0);
};

class SkyDomeRasterFragmentShader : public ManagedShader {
  SHADER_SOURCE(SkyDomeRasterFragmentShader, VK_SHADER_STAGE_FRAGMENT_BIT, sky_dome_raster_fragment)

  PUSH_CONSTANTS(SkyDomeRasterArgs)

  BEGIN_PARAMETER()
    SAMPLER2D(SKY_DOME_RASTER_SOURCE)
  END_PARAMETER()

  INTERFACE_INPUT_SLOTS(0);
  INTERFACE_OUTPUT_SLOTS(1);
};

class SkyMeshFragmentShader : public ManagedShader {
  SHADER_SOURCE(SkyMeshFragmentShader, VK_SHADER_STAGE_FRAGMENT_BIT, sky_mesh_fragment)

  PUSH_CONSTANTS(SkyMeshArgs)

  BEGIN_PARAMETER()
    SAMPLER2D(SKY_MESH_ALBEDO_TEXTURE)
    SAMPLER2D(SKY_MESH_EMISSIVE_TEXTURE)
  END_PARAMETER()

  INTERFACE_INPUT_SLOTS(2);
  INTERFACE_OUTPUT_SLOTS(1);
};

class SkyMeshProjectedVertexShader : public ManagedShader {
  SHADER_SOURCE(SkyMeshProjectedVertexShader, VK_SHADER_STAGE_VERTEX_BIT, sky_mesh_projected_vertex)

  PUSH_CONSTANTS(SkyMeshArgs)

  BEGIN_PARAMETER()
    STRUCTURED_BUFFER(SKY_MESH_VERTEX_BUFFER)
    STRUCTURED_BUFFER(SKY_MESH_INDEX_BUFFER)
    STRUCTURED_BUFFER(SKY_MESH_TRANSFORM_BUFFER)
  END_PARAMETER()

  INTERFACE_OUTPUT_SLOTS(2);
};

PREWARM_SHADER_PIPELINE(SkyDomeRasterVertexShader);
PREWARM_SHADER_PIPELINE(SkyDomeRasterFragmentShader);
PREWARM_SHADER_PIPELINE(SkyMeshFragmentShader);
PREWARM_SHADER_PIPELINE(SkyMeshProjectedVertexShader);

void setupSkyRasterTarget(
    RtxContext* ctx,
    const Rc<DxvkImageView>& colorView,
    VkPrimitiveTopology topology) {
  DxvkInputAssemblyState inputAssembly;
  inputAssembly.primitiveTopology = topology;
  inputAssembly.primitiveRestart = VK_FALSE;
  inputAssembly.patchVertexCount =
    topology == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST ? 3 : 0;
  ctx->setInputAssemblyState(inputAssembly);
  ctx->setInputLayout(0, nullptr, 0, nullptr);

  DxvkMultisampleState multisample;
  multisample.sampleMask = 0xffffffff;
  multisample.enableAlphaToCoverage = VK_FALSE;
  ctx->setMultisampleState(multisample);

  DxvkDepthStencilState depthStencil;
  depthStencil.enableDepthTest = false;
  depthStencil.enableDepthWrite = false;
  depthStencil.enableStencilTest = VK_FALSE;
  depthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
  ctx->setDepthStencilState(depthStencil);

  DxvkLogicOpState logicOp;
  logicOp.enableLogicOp = VK_FALSE;
  logicOp.logicOp = VK_LOGIC_OP_NO_OP;
  ctx->setLogicOpState(logicOp);

  const VkExtent3D extent = colorView->mipLevelExtent(0);
  VkViewport viewport {
    0.f,
    static_cast<float>(extent.height),
    static_cast<float>(extent.width),
    -static_cast<float>(extent.height),
    0.f,
    1.f
  };
  VkRect2D scissor { { 0, 0 }, { extent.width, extent.height } };
  ctx->setViewports(1, &viewport, &scissor);

  DxvkRenderTargets targets;
  targets.color[0].view = colorView;
  targets.color[0].layout = VK_IMAGE_LAYOUT_GENERAL;
  ctx->bindRenderTargets(targets);
}

const RtCamera& selectSkyCamera(RtxContext* ctx) {
  const CameraManager& cameraManager = ctx->getSceneManager().getCameraManager();
  return cameraManager.getCamera(
    cameraManager.isCameraValid(CameraType::Sky)
      ? CameraType::Sky
      : CameraType::Main);
}

}

RtxSkyCompositor::RtxSkyCompositor(DxvkDevice* device)
  : CommonDeviceObject(device) {
}

void RtxSkyCompositor::rasterizeDome(
    RtxContext* ctx,
    const DomeLight& dome) {
  ScopedGpuProfileZone(ctx, "Sky Dome Raster");
  const RtCamera& camera = ctx->getSceneManager().getCamera();
  const Vector3 cameraPosition = camera.getPosition();
  rasterizeDomeToTarget(
    ctx,
    dome,
    ctx->acquireSkyMatteRenderTargetView(),
    camera.getViewToWorld() * camera.getProjectionToViewJittered(),
    cameraPosition);

  const auto skyProbeTargets = ctx->acquireSkyProbeRenderTargetViews();
  for (uint32_t face = 0; face < skyProbeTargets.size(); face++) {
    rasterizeDomeToTarget(
      ctx,
      dome,
      skyProbeTargets[face],
      inverse(makeViewMatrixForCubePlane(face, cameraPosition)),
      cameraPosition);
  }
}

void RtxSkyCompositor::rasterizeDomeToTarget(
    RtxContext* ctx,
    const DomeLight& dome,
    const Rc<DxvkImageView>& output,
    const Matrix4& projectionToWorld,
    const Vector3& cameraPosition) {
  Rc<DxvkImageView> source = dome.texture.getImageView();
  if (source == nullptr) {
    return;
  }

  const VkExtent3D outputExtent = output->mipLevelExtent(0);
  setupSkyRasterTarget(
    ctx,
    output,
    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);

  DxvkRasterizerState rasterizer;
  rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
  rasterizer.cullMode = VK_CULL_MODE_NONE;
  rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
  rasterizer.depthClipEnable = VK_TRUE;
  rasterizer.depthBiasEnable = VK_FALSE;
  rasterizer.conservativeMode =
    VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT;
  rasterizer.sampleCount = VK_SAMPLE_COUNT_1_BIT;
  ctx->setRasterizerState(rasterizer);

  ctx->bindShader(
    VK_SHADER_STAGE_VERTEX_BIT,
    SkyDomeRasterVertexShader::getShader());
  ctx->bindShader(
    VK_SHADER_STAGE_FRAGMENT_BIT,
    SkyDomeRasterFragmentShader::getShader());
  ctx->bindShader(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, nullptr);
  ctx->bindShader(VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, nullptr);
  ctx->bindShader(VK_SHADER_STAGE_GEOMETRY_BIT, nullptr);

  Resources& resources = ctx->getResourceManager();
  Rc<DxvkSampler> sampler = resources.getSampler(
    VK_FILTER_LINEAR,
    VK_SAMPLER_MIPMAP_MODE_NEAREST,
    VK_SAMPLER_ADDRESS_MODE_REPEAT,
    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
  ctx->bindResourceView(SKY_DOME_RASTER_SOURCE, source, nullptr);
  ctx->bindResourceSampler(SKY_DOME_RASTER_SOURCE, sampler);
  ctx->setPushConstantBank(DxvkPushConstantBank::RTX);

  const Vector3 lightSpaceCameraPosition =
    (dome.worldToLight * Vector4(cameraPosition, 1.f)).xyz();

  SkyDomeRasterArgs args {};
  args.projectionToLight = dome.worldToLight * projectionToWorld;
  args.lightSpaceCameraPosition = float4(
    lightSpaceCameraPosition.x,
    lightSpaceCameraPosition.y,
    lightSpaceCameraPosition.z,
    0.f);
  args.radianceAndOpacity = float4(
    dome.radiance.x,
    dome.radiance.y,
    dome.radiance.z,
    dome.opacity);
  args.extentBlendAndPass = uint4(
    outputExtent.width,
    outputExtent.height,
    static_cast<uint32_t>(dome.blendType),
    0u);

  DxvkBlendMode attenuateDestination;
  attenuateDestination.enableBlending = VK_TRUE;
  attenuateDestination.colorSrcFactor = VK_BLEND_FACTOR_ZERO;
  attenuateDestination.colorDstFactor =
    VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
  attenuateDestination.colorBlendOp = VK_BLEND_OP_ADD;
  attenuateDestination.alphaSrcFactor = VK_BLEND_FACTOR_ZERO;
  attenuateDestination.alphaDstFactor =
    VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  attenuateDestination.alphaBlendOp = VK_BLEND_OP_ADD;
  attenuateDestination.writeMask =
    VK_COLOR_COMPONENT_R_BIT |
    VK_COLOR_COMPONENT_G_BIT |
    VK_COLOR_COMPONENT_B_BIT |
    VK_COLOR_COMPONENT_A_BIT;
  ctx->setBlendMode(0, attenuateDestination);
  ctx->pushConstants(0, sizeof(args), &args);
  ctx->draw(3, 1, 0, 0);

  DxvkBlendMode addSource = attenuateDestination;
  addSource.colorSrcFactor = VK_BLEND_FACTOR_ONE;
  addSource.colorDstFactor = VK_BLEND_FACTOR_ONE;
  addSource.alphaSrcFactor = VK_BLEND_FACTOR_ONE;
  addSource.alphaDstFactor = VK_BLEND_FACTOR_ONE;
  args.extentBlendAndPass.w = 1u;
  ctx->setBlendMode(0, addSource);
  ctx->pushConstants(0, sizeof(args), &args);
  ctx->draw(3, 1, 0, 0);

  ctx->bindRenderTargets(DxvkRenderTargets());
}

void RtxSkyCompositor::createTransformBuffer(
    RtxContext* ctx,
    const std::vector<Matrix4>& transforms) {
  const VkDeviceSize size = std::max<VkDeviceSize>(sizeof(Matrix4), transforms.size() * sizeof(Matrix4));
  if (m_transformBuffer == nullptr || m_transformBuffer->info().size < size) {
    DxvkBufferCreateInfo info;
    info.size = size;
    info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.stages =
      VK_PIPELINE_STAGE_TRANSFER_BIT |
      VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
    info.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    m_transformBuffer = m_device->createBuffer(
      info,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
      DxvkMemoryStats::Category::RTXBuffer,
      "API sky composite transforms");
  }

  if (!transforms.empty()) {
    ctx->writeToBuffer(m_transformBuffer, 0, transforms.size() * sizeof(Matrix4), transforms.data());
    ctx->emitMemoryBarrier(
      0,
      VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
      VK_ACCESS_SHADER_READ_BIT);
  }
}

std::vector<SkyMeshDraw> RtxSkyCompositor::makeSkyMeshDraws(
  RtxContext* ctx,
  const ExternalDrawState& skyDraw) {
  const auto& assets = ctx->getSceneManager().getAssetReplacer();
  const auto geometriesRef = assets->accessExternalMesh(skyDraw.mesh);
  const auto& geometries = *geometriesRef;
  const DrawCallTransforms& transforms = skyDraw.drawCall.getTransformData();
  const LegacyMaterialData& alphaState = skyDraw.drawCall.getMaterialData();
  std::vector<SkyMeshDraw> skyDraws;
  skyDraws.reserve(geometries.size());
  for (const RasterGeometry& geometry : geometries) {
    SkyMeshDraw& draw = skyDraws.emplace_back();
    draw.vertexBuffer = &geometry.positionBuffer;
    draw.indexBuffer = geometry.indexBuffer.defined()
      ? &geometry.indexBuffer
      : &geometry.positionBuffer;
    draw.material = assets->accessExternalMaterial(geometry.externalMaterial);
    draw.instancesToObject = transforms.instancesToObject.get();
    draw.objectToWorld = transforms.objectToWorld;
    draw.blendMode = alphaState.blendMode;
    draw.vertexCount = geometry.indexBuffer.defined()
      ? geometry.indexCount
      : geometry.vertexCount;
    draw.vertexStride = geometry.positionBuffer.stride();
    draw.indexStride = geometry.indexBuffer.defined()
      ? geometry.indexBuffer.stride()
      : 4;
    draw.positionOffset = geometry.positionBuffer.offsetFromSlice();
    draw.texcoordOffset = geometry.texcoordBuffer.offsetFromSlice();
    draw.colorOffset = geometry.color0Buffer.offsetFromSlice();
    draw.alphaTestCompareOp = alphaState.alphaTestCompareOp;
    draw.alphaTestReferenceValue = alphaState.alphaTestReferenceValue;
    draw.indexed = geometry.indexBuffer.defined();
    draw.alphaTestEnabled = alphaState.alphaTestEnabled;
    draw.doubleSided = skyDraw.doubleSided;
  }
  return skyDraws;
}

void RtxSkyCompositor::rasterizePrimarySkyMesh(
    RtxContext* ctx,
    const ExternalDrawState& skyDraw) {
  const std::vector<SkyMeshDraw> skyDraws = makeSkyMeshDraws(ctx, skyDraw);
  rasterizeSkyMeshesToTarget(ctx, skyDraws.data(), skyDraws.size());
}

void RtxSkyCompositor::rasterizeSkyProbeSkyMesh(
    RtxContext* ctx,
    const ExternalDrawState& skyDraw) {
  rasterizeSkyProbeSkyMesh(
    ctx,
    skyDraw,
    ctx->acquireSkyProbeRenderTargetViews());
}

void RtxSkyCompositor::rasterizeSkyMeshes(
    RtxContext* ctx,
    const std::vector<SkyMeshDraw>& skyDraws) {
  if (skyDraws.empty()) {
    return;
  }
  rasterizeSkyMeshesToTarget(ctx, skyDraws.data(), skyDraws.size());
  rasterizeSkyProbeSkyMeshes(
    ctx,
    skyDraws.data(),
    skyDraws.size(),
    ctx->acquireSkyProbeRenderTargetViews());
}

void RtxSkyCompositor::rasterizeSkyProbeSkyMesh(
    RtxContext* ctx,
    const ExternalDrawState& skyDraw,
    const std::array<Rc<DxvkImageView>, 6>& targets) {
  const std::vector<SkyMeshDraw> skyDraws = makeSkyMeshDraws(ctx, skyDraw);
  rasterizeSkyProbeSkyMeshes(ctx, skyDraws.data(), skyDraws.size(), targets);
}

void RtxSkyCompositor::rasterizeSkyProbeSkyMeshes(
    RtxContext* ctx,
    const SkyMeshDraw* skyDraws,
    size_t skyDrawCount,
    const std::array<Rc<DxvkImageView>, 6>& targets) {
  const RtCamera& camera = selectSkyCamera(ctx);
  const Matrix4 projection =
    makeProjectionMatrixForCube(camera.getViewToProjection());
  const Vector3 cameraPosition = camera.getPosition();

  for (uint32_t face = 0; face < targets.size(); face++) {
    const Matrix4 worldToProjection =
      projection *
      makeViewMatrixForCubePlane(face, cameraPosition);
    rasterizeSkyMeshesToTarget(
      ctx,
      skyDraws,
      skyDrawCount,
      targets[face],
      &worldToProjection);
  }
}

void RtxSkyCompositor::rasterizeSkyMeshesToTarget(
    RtxContext* ctx,
    const SkyMeshDraw* skyDraws,
    size_t skyDrawCount,
    const Rc<DxvkImageView>& projectedTarget,
    const Matrix4* projectedWorldToProjection) {
  if (skyDrawCount == 0) {
    return;
  }

  ScopedGpuProfileZone(ctx, "Sky Mesh Raster");

  std::vector<Matrix4> transforms;
  std::vector<uint32_t> transformOffsets;
  std::vector<uint32_t> transformCounts;
  transformOffsets.reserve(skyDrawCount);
  transformCounts.reserve(skyDrawCount);
  const RtCamera& camera = selectSkyCamera(ctx);
  const Matrix4 worldToProjection(
    projectedWorldToProjection != nullptr
      ? Matrix4(*projectedWorldToProjection)
      : Matrix4(
          camera.getViewToProjectionJittered() *
          camera.getWorldToView()));

  for (size_t drawIndex = 0; drawIndex < skyDrawCount; drawIndex++) {
    const SkyMeshDraw& draw = skyDraws[drawIndex];
    transformOffsets.push_back(static_cast<uint32_t>(transforms.size()));
    if (draw.instancesToObject != nullptr && !draw.instancesToObject->empty()) {
      transformCounts.push_back(static_cast<uint32_t>(draw.instancesToObject->size()));
      for (const Matrix4& instanceToObject : *draw.instancesToObject) {
        const Matrix4 objectToWorld = draw.objectToWorld * instanceToObject;
        transforms.push_back(worldToProjection * objectToWorld);
      }
    } else {
      transformCounts.push_back(1);
      transforms.push_back(worldToProjection * draw.objectToWorld);
    }
  }
  createTransformBuffer(ctx, transforms);

  Rc<DxvkImageView> colorView = projectedTarget != nullptr
    ? projectedTarget
    : ctx->acquireSkyMatteRenderTargetView();

  setupSkyRasterTarget(
    ctx,
    colorView,
    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);

  ctx->bindShader(
    VK_SHADER_STAGE_VERTEX_BIT,
    SkyMeshProjectedVertexShader::getShader());
  ctx->bindShader(VK_SHADER_STAGE_FRAGMENT_BIT, SkyMeshFragmentShader::getShader());
  ctx->bindShader(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, nullptr);
  ctx->bindShader(VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, nullptr);
  ctx->bindShader(VK_SHADER_STAGE_GEOMETRY_BIT, nullptr);
  ctx->bindResourceBuffer(SKY_MESH_TRANSFORM_BUFFER, DxvkBufferSlice(m_transformBuffer));
  ctx->setPushConstantBank(DxvkPushConstantBank::RTX);

  Resources& resources = ctx->getResourceManager();

  for (size_t drawIndex = 0; drawIndex < skyDrawCount; drawIndex++) {
    const SkyMeshDraw& draw = skyDraws[drawIndex];
    if (draw.vertexBuffer == nullptr || !draw.vertexBuffer->defined()
        || draw.indexBuffer == nullptr || !draw.indexBuffer->defined()) {
      continue;
    }
    ctx->setBlendMode(0, draw.blendMode);

    DxvkRasterizerState rasterizer;
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.depthClipEnable = VK_TRUE;
    rasterizer.depthBiasEnable = VK_FALSE;
    rasterizer.conservativeMode = VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT;
    rasterizer.sampleCount = VK_SAMPLE_COUNT_1_BIT;
    ctx->setRasterizerState(rasterizer);

    Vector4 albedoOpacity(1.f);
    Rc<DxvkImageView> albedoView = resources.getWhiteTexture(ctx);
    Vector4 emissiveColorAndIntensity(0.f);
    Rc<DxvkImageView> emissiveView = resources.getWhiteTexture(ctx);
    VkFilter filter = VK_FILTER_LINEAR;
    VkSamplerAddressMode addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    VkSamplerAddressMode addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    if (draw.material != nullptr && draw.material->getType() == MaterialDataType::Opaque) {
      const OpaqueMaterialData& opaque = draw.material->getOpaqueMaterialData();
      filter = lss::Mdl::Filter::mdlToVk(opaque.getFilterMode());
      addressModeU = lss::Mdl::WrapMode::mdlToVk(opaque.getWrapModeU());
      addressModeV = lss::Mdl::WrapMode::mdlToVk(opaque.getWrapModeV());
      albedoOpacity.xyz() = opaque.getAlbedoConstant();
      albedoOpacity.w = opaque.getOpacityConstant();
      if (opaque.getAlbedoOpacityTexture().getImageView() != nullptr) {
        albedoView = opaque.getAlbedoOpacityTexture().getImageView();
      }
      if (opaque.getEnableEmission()) {
        emissiveColorAndIntensity.xyz() = opaque.getEmissiveColorConstant();
        emissiveColorAndIntensity.w = opaque.getEmissiveIntensity();
        if (opaque.getEmissiveColorTexture().getImageView() != nullptr) {
          emissiveView = opaque.getEmissiveColorTexture().getImageView();
          emissiveColorAndIntensity.xyz() = Vector3(1.f);
        }
      }
    }
    Rc<DxvkSampler> materialSampler = resources.getSampler(
      filter,
      filter == VK_FILTER_NEAREST
        ? VK_SAMPLER_MIPMAP_MODE_NEAREST
        : VK_SAMPLER_MIPMAP_MODE_LINEAR,
      addressModeU,
      addressModeV,
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);

    ctx->bindResourceBuffer(SKY_MESH_VERTEX_BUFFER, *draw.vertexBuffer);
    ctx->bindResourceBuffer(SKY_MESH_INDEX_BUFFER, *draw.indexBuffer);
    ctx->bindResourceView(SKY_MESH_ALBEDO_TEXTURE, albedoView, nullptr);
    ctx->bindResourceSampler(SKY_MESH_ALBEDO_TEXTURE, materialSampler);
    ctx->bindResourceView(SKY_MESH_EMISSIVE_TEXTURE, emissiveView, nullptr);
    ctx->bindResourceSampler(SKY_MESH_EMISSIVE_TEXTURE, materialSampler);

    SkyMeshArgs args {};
    args.albedoOpacity = float4(
      albedoOpacity.x,
      albedoOpacity.y,
      albedoOpacity.z,
      albedoOpacity.w);
    args.emissiveColorAndIntensity = float4(
      emissiveColorAndIntensity.x,
      emissiveColorAndIntensity.y,
      emissiveColorAndIntensity.z,
      emissiveColorAndIntensity.w);
    args.drawParameters = uint4(
      transformOffsets[drawIndex],
      draw.indexed ? 1u : 0u,
      draw.alphaTestEnabled ? 1u : 0u,
      static_cast<uint32_t>(draw.alphaTestCompareOp));
    const float alphaTestReference =
      static_cast<float>(draw.alphaTestReferenceValue) / 255.f;
    uint32_t alphaTestReferenceBits;
    std::memcpy(
      &alphaTestReferenceBits,
      &alphaTestReference,
      sizeof(alphaTestReferenceBits));
    args.vertexParameters = uint4(
      alphaTestReferenceBits,
      draw.vertexStride,
      draw.positionOffset,
      draw.texcoordOffset);
    const bool premultiplyColorByAlpha =
      draw.blendMode.enableBlending &&
      draw.blendMode.colorSrcFactor == VK_BLEND_FACTOR_ONE;
    args.colorOffsetAndFlags = uint4(
      draw.colorOffset,
      premultiplyColorByAlpha ? 1u : 0u,
      draw.indexStride,
      0u);

    ctx->pushConstants(0, sizeof(args), &args);
    ctx->draw(draw.vertexCount, transformCounts[drawIndex], 0, 0);
  }

  ctx->bindRenderTargets(DxvkRenderTargets());
}

}
