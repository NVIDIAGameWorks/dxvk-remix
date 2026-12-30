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

#include <memory>
#include <mutex>

#include "dxvk_include.h"
#include "rtx_common_object.h"
#include "rtx_options.h"

namespace dxvk {

  struct HdrLuminance {
    float paperWhiteNits;
    float peakWhiteNits;
  };

  struct HdrRenderState {
    bool active = false;
    HdrLuminance luminance = { 203.0f, 1000.0f };

    float relativePeak() const {
      return active ? luminance.peakWhiteNits / luminance.paperWhiteNits : 1.0f;
    }
  };

  class DxvkHdrOutput : public CommonDeviceObject {
  public:
    explicit DxvkHdrOutput(DxvkDevice* device);
    ~DxvkHdrOutput();

    static void notifyDisplayChange();
    void updateDisplay(HWND window);
    bool available() const { return displayInfo().available; }
    bool active() const { return renderState().active; }
    HdrRenderState renderState() const;
    HdrLuminance resolveLuminance() const;
    bool needsUpdate(bool active, const HdrLuminance& luminance) const;
    void setActive(bool active, const HdrLuminance& luminance);
    VkColorSpaceKHR requestedColorSpace() const;
    void showImguiSettings();

    RTX_OPTION_ARGS("rtx.hdr", bool, enabled, false,
               "Enables HDR output when Windows HDR is active on the game's monitor. Applies to all tone mappers.",
               args.flags = RtxOptionFlags::UserSetting);
    RTX_OPTION_ARGS("rtx.hdr", float, paperWhiteNits, 203.0f, "Brightness of scene and UI white in nits, from 48 to 500. Never above peak white.", args.flags = RtxOptionFlags::UserSetting);
    RTX_OPTION_ARGS("rtx.hdr", float, peakWhiteNits, 0.0f, "Display peak brightness in nits, from 48 to 10000. 0 uses the peak the display reports.", args.flags = RtxOptionFlags::UserSetting);

  private:
    struct DisplayInfo {
      bool available = false;
      bool metadataValid = false;
      float peakWhiteNits = 1000.0f;
    };

    DisplayInfo displayInfo() const;

    struct NativeDisplay;
    std::unique_ptr<NativeDisplay> m_native;
    mutable std::mutex m_mutex;
    HMONITOR m_monitor = nullptr;
    uint64_t m_generation = 0;
    uint64_t m_nextRefresh = 0;
    DisplayInfo m_display;
    HdrRenderState m_render;
  };
}
