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
#pragma once

#include "../dxvk_context_state.h"

namespace dxvk {
  class RtxContext;

  class RtxSubtractiveBlend {
  public:
    bool begin(RtxContext& ctx);
    void end(RtxContext& ctx);

  private:
    struct Variant {
      Rc<DxvkShader> source;
      Rc<DxvkShader> shader;
      DxvkOmAttachmentBlend blend;
      bool multisampled;
    };
    Rc<DxvkShader> getShader(RtxContext& ctx, bool multisampled);
    bool fallback(const char* reason);

    std::vector<Variant> m_variants;
    Rc<DxvkBuffer> m_constants;
    Rc<DxvkImageView> m_target;
    Rc<DxvkImageView> m_storage;
    Rc<DxvkShader> m_shader;
    DxvkRenderTargets m_targets;
    DxvkRsInfo m_rasterizer;
    DxvkViewportState m_viewports;
    DxvkShaderResourceSlot m_imageSlot;
    DxvkShaderResourceSlot m_constantsSlot;
    bool m_warned = false;
    bool m_logged = false;
  };
}
