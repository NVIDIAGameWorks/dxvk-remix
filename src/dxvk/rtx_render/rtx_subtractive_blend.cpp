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
// Subtractive blend emulation adapted from Luma-Framework by Filippo Tarpini.
// See documentation/licenses/Luma-LICENSE.md.
#include <algorithm>
#include <cstring>

#include "rtx_context.h"
#include "rtx_subtractive_blend.h"
#include "rtx_subtractive_blend_shader.h"

namespace dxvk {
  bool RtxSubtractiveBlend::fallback(const char* reason) {
    if (!m_warned) {
      Logger::warn(str::format("HDR subtractive UI: using hardware blending: ", reason));
      m_warned = true;
    }
    return false;
  }

  Rc<DxvkShader> RtxSubtractiveBlend::getShader(RtxContext& ctx, bool multisampled) {
    const auto& source = ctx.m_state.gp.shaders.fs;
    const auto blend = ctx.m_state.gp.state.omBlend[0];
    for (const auto& variant : m_variants) {
      if (variant.source == source && variant.multisampled == multisampled &&
          std::memcmp(&variant.blend, &blend, sizeof(blend)) == 0) {
        return variant.shader;
      }
    }
    Rc<DxvkShader> shader;
    if (source != nullptr) {
      auto code = createSubtractiveBlendCode(source->m_code.decompress(), blend.state(), multisampled);
      if (code.size()) {
        auto slots = source->m_slots;
        slots.emplace_back(kSubtractiveBlendImageSlot, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
          VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        slots.emplace_back(kSubtractiveBlendConstantsSlot, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
          VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_UNIFORM_READ_BIT);
        shader = new DxvkShader(VK_SHADER_STAGE_FRAGMENT_BIT, uint32_t(slots.size()), slots.data(),
          source->m_interface, code, source->m_options,
          DxvkShaderConstData(source->m_constData.sizeInBytes() / sizeof(uint32_t), source->m_constData.data()));
        shader->generateShaderKey(code);
        shader->setDebugName("HDR subtractive UI interlock");
      }
    }
    // Cache unsupported interfaces too, so the fallback does not rebuild every draw.
    m_variants.push_back({ source, shader, blend, multisampled });
    return shader;
  }

  bool RtxSubtractiveBlend::begin(RtxContext& ctx) {
    ScopedCpuProfileZone();
    const auto& features = ctx.m_device->features();
    const auto& state = ctx.m_state.gp.state;
    const auto target = ctx.m_state.om.renderTargets.color[0].view;
    const auto blend = state.omBlend[0].state();
    auto subtractive = [](VkBlendOp op) {
      return op == VK_BLEND_OP_SUBTRACT || op == VK_BLEND_OP_REVERSE_SUBTRACT;
    };
    if (target == nullptr || !blend.blendEnable ||
        !((subtractive(blend.colorBlendOp) && (blend.colorWriteMask & 7)) ||
          (subtractive(blend.alphaBlendOp) && (blend.colorWriteMask & 8)))) {
      return false;
    }
    if (!features.extFragmentShaderInterlock.fragmentShaderPixelInterlock ||
        !features.core.features.fragmentStoresAndAtomics ||
        target->info().format != VK_FORMAT_R16G16B16A16_SFLOAT ||
        !(target->image()->info().usage & VK_IMAGE_USAGE_STORAGE_BIT)) {
      return fallback("FP16 storage-image interlock is unavailable");
    }
    const bool multisampled = target->image()->info().sampleCount != VK_SAMPLE_COUNT_1_BIT;
    if (multisampled && (!features.extFragmentShaderInterlock.fragmentShaderSampleInterlock ||
        !features.core.features.shaderStorageImageMultisample || !features.core.features.sampleRateShading)) {
      return fallback("multisample interlock is unavailable");
    }
    for (uint32_t i = 1; i < MaxNumRenderTargets; ++i) {
      if (ctx.m_state.om.renderTargets.color[i].view != nullptr) {
        return fallback("multiple color targets");
      }
    }
    auto writesStencil = [](const DxvkDsStencilOp& op) {
      auto value = op.state();
      return value.writeMask && (value.failOp != VK_STENCIL_OP_KEEP ||
        value.passOp != VK_STENCIL_OP_KEEP || value.depthFailOp != VK_STENCIL_OP_KEEP);
    };
    // Early tests must not commit depth or stencil writes before an original shader discard.
    if ((state.ds.enableDepthTest() && state.ds.enableDepthWrite()) ||
        (state.ds.enableStencilTest() && (writesStencil(state.dsFront) || writesStencil(state.dsBack))) ||
        state.ms.enableAlphaToCoverage() || state.om.enableLogicOp()) {
      return fallback("late depth/stencil writes, alpha-to-coverage or logic operations");
    }
    auto shader = getShader(ctx, multisampled);
    if (shader == nullptr) {
      return fallback("fragment depth/sample-mask output or unsupported color interface");
    }
    if (m_constants == nullptr) {
      DxvkBufferCreateInfo info{};
      info.size = sizeof(DxvkBlendConstants);
      info.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
      info.stages = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
      info.access = VK_ACCESS_UNIFORM_READ_BIT;
      m_constants = ctx.m_device->createBuffer(info,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        DxvkMemoryStats::Category::AppBuffer, "HDR UI blend constants");
    }
    if (m_target != target) {
      auto info = target->info();
      info.usage = VK_IMAGE_USAGE_STORAGE_BIT;
      m_storage = ctx.m_device->createImageView(target->image(), info);
      m_target = target;
    }

    m_targets = ctx.m_state.om.renderTargets;
    m_shader = ctx.m_state.gp.shaders.fs;
    m_rasterizer = state.rs;
    m_viewports = ctx.m_state.vp;
    m_imageSlot = ctx.getShaderResourceSlot(kSubtractiveBlendImageSlot);
    m_constantsSlot = ctx.getShaderResourceSlot(kSubtractiveBlendConstantsSlot);
    auto slice = m_constants->allocSlice();
    std::memcpy(slice.mapPtr, &ctx.m_state.dyn.blendConstants, sizeof(DxvkBlendConstants));
    ctx.invalidateBuffer(m_constants, slice);
    ctx.bindResourceBuffer(kSubtractiveBlendConstantsSlot, DxvkBufferSlice(m_constants));

    auto targets = m_targets;
    targets.color[0] = {};
    ctx.bindRenderTargets(targets);
    ctx.bindResourceView(kSubtractiveBlendImageSlot, m_storage, nullptr);
    ctx.bindShader(VK_SHADER_STAGE_FRAGMENT_BIT, shader);
    ctx.m_state.gp.state.rs.setSampleCount(target->image()->info().sampleCount);
    ctx.m_flags.set(DxvkContextFlag::GpDirtyPipelineState);

    // An attachmentless framebuffer has no color extent to clip storage-image writes.
    auto scissors = m_viewports.scissorRects;
    const auto extent = target->mipLevelExtent(0);
    for (uint32_t i = 0; i < m_rasterizer.viewportCount(); ++i) {
      auto& rect = scissors[i];
      const int64_t right = std::min<int64_t>(extent.width, int64_t(rect.offset.x) + rect.extent.width);
      const int64_t bottom = std::min<int64_t>(extent.height, int64_t(rect.offset.y) + rect.extent.height);
      rect.offset.x = std::max(0, rect.offset.x);
      rect.offset.y = std::max(0, rect.offset.y);
      rect.extent.width = uint32_t(std::max<int64_t>(0, right - rect.offset.x));
      rect.extent.height = uint32_t(std::max<int64_t>(0, bottom - rect.offset.y));
    }
    ctx.setViewports(m_rasterizer.viewportCount(), m_viewports.viewports.data(), scissors.data());
    if (!m_logged) {
      Logger::info("HDR subtractive UI: ordered fragment interlock active (gamma FP16)");
      m_logged = true;
    }
    return true;
  }

  void RtxSubtractiveBlend::end(RtxContext& ctx) {
    ctx.bindShader(VK_SHADER_STAGE_FRAGMENT_BIT, m_shader);
    ctx.bindResourceView(kSubtractiveBlendImageSlot, m_imageSlot.imageView, m_imageSlot.bufferView);
    ctx.bindResourceBuffer(kSubtractiveBlendConstantsSlot, m_constantsSlot.bufferSlice);
    ctx.bindRenderTargets(m_targets);
    ctx.m_state.gp.state.rs = m_rasterizer;
    ctx.m_flags.set(DxvkContextFlag::GpDirtyPipelineState);
    ctx.setViewports(m_rasterizer.viewportCount(), m_viewports.viewports.data(), m_viewports.scissorRects.data());
    m_shader = nullptr;
    m_targets = {};
  }
}
