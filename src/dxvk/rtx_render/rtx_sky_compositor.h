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

#include <array>
#include <vector>

#include "../dxvk_buffer.h"
#include "../dxvk_constant_state.h"
#include "../../util/util_matrix.h"

#include "rtx_common_object.h"

namespace dxvk {

class RtxContext;
struct DomeLight;
struct ExternalDrawState;
struct MaterialData;
struct RtxSkyCompositorTestAccess;

struct SkyMeshDraw {
  Matrix4 objectToWorld;
  DxvkBlendMode blendMode {
    VK_FALSE,
    VK_BLEND_FACTOR_ONE,
    VK_BLEND_FACTOR_ZERO,
    VK_BLEND_OP_ADD,
    VK_BLEND_FACTOR_ONE,
    VK_BLEND_FACTOR_ZERO,
    VK_BLEND_OP_ADD,
    VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
  };
  const DxvkBufferSlice* vertexBuffer = nullptr;
  const DxvkBufferSlice* indexBuffer = nullptr;
  const MaterialData* material = nullptr;
  const std::vector<Matrix4>* instancesToObject = nullptr;
  uint32_t vertexCount = 0;
  uint32_t vertexStride = 0;
  uint32_t indexStride = 4;
  uint32_t positionOffset = 0;
  uint32_t texcoordOffset = 0;
  uint32_t colorOffset = 0;
  VkCompareOp alphaTestCompareOp = VK_COMPARE_OP_ALWAYS;
  uint8_t alphaTestReferenceValue = 0;
  bool indexed = false;
  bool alphaTestEnabled = false;
  bool doubleSided = false;
};

class RtxSkyCompositor : public CommonDeviceObject {
public:
  explicit RtxSkyCompositor(DxvkDevice* device);

  void rasterizePrimarySkyMesh(
    RtxContext* ctx,
    const ExternalDrawState& skyDraw);
  void rasterizeSkyProbeSkyMesh(
    RtxContext* ctx,
    const ExternalDrawState& skyDraw);
  void rasterizeSkyMeshes(
    RtxContext* ctx,
    const std::vector<SkyMeshDraw>& skyDraws);
  void rasterizeDome(
    RtxContext* ctx,
    const DomeLight& dome);

private:
  friend struct RtxSkyCompositorTestAccess;

  std::vector<SkyMeshDraw> makeSkyMeshDraws(
    RtxContext* ctx,
    const ExternalDrawState& skyDraw);
  void createTransformBuffer(RtxContext* ctx, const std::vector<Matrix4>& transforms);
  void rasterizeSkyMeshesToTarget(
    RtxContext* ctx,
    const SkyMeshDraw* skyDraws,
    size_t skyDrawCount,
    const Rc<DxvkImageView>& projectedTarget = nullptr,
    const Matrix4* worldToProjection = nullptr);
  void rasterizeSkyProbeSkyMesh(
    RtxContext* ctx,
    const ExternalDrawState& skyDraw,
    const std::array<Rc<DxvkImageView>, 6>& targets);
  void rasterizeSkyProbeSkyMeshes(
    RtxContext* ctx,
    const SkyMeshDraw* skyDraws,
    size_t skyDrawCount,
    const std::array<Rc<DxvkImageView>, 6>& targets);
  void rasterizeDomeToTarget(
    RtxContext* ctx,
    const DomeLight& dome,
    const Rc<DxvkImageView>& output,
    const Matrix4& projectionToWorld,
    const Vector3& cameraPosition);

  Rc<DxvkBuffer> m_transformBuffer;
};

}
