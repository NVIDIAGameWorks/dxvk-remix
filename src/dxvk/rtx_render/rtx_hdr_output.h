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

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>

#include "dxvk_include.h"
#include "rtx_common_object.h"
#include "rtx_options.h"

namespace dxvk {

  // The ranges the peak and paper white settings are clamped to. The UI sliders span the same ranges.
  constexpr float kMinPeakWhiteNits = 48.0f;
  constexpr float kMaxPeakWhiteNits = 4000.0f;
  constexpr float kMinPaperWhiteNits = 48.0f;
  constexpr float kMaxPaperWhiteNits = 500.0f;

  struct HdrLuminance {
    float paperWhiteNits;
    float peakWhiteNits;
  };

  // Resolves the nits the frame is rendered for. The manual peak needs the override and a valid value, otherwise the
  // display's own peak is used. Paper white never exceeds the peak.
  inline HdrLuminance resolveHdrLuminance(float displayPeakWhiteNits, float requestedPaperWhiteNits, float requestedPeakWhiteNits, bool overridePeakWhite) {
    const float detectedPeak = std::isfinite(displayPeakWhiteNits) && displayPeakWhiteNits >= 80.0f && displayPeakWhiteNits <= 10000.0f ? displayPeakWhiteNits : 1000.0f;
    const bool hasUserPeak = std::isfinite(requestedPeakWhiteNits) && requestedPeakWhiteNits > 0.0f;
    const float peak = overridePeakWhite && hasUserPeak ? std::clamp(requestedPeakWhiteNits, kMinPeakWhiteNits, kMaxPeakWhiteNits) : detectedPeak;
    const float paper = std::clamp(std::isfinite(requestedPaperWhiteNits) ? requestedPaperWhiteNits : 203.0f, kMinPaperWhiteNits, kMaxPaperWhiteNits);
    return { std::min(paper, peak), peak };
  }

  class DxvkHdrOutput : public CommonDeviceObject {
  public:
    explicit DxvkHdrOutput(DxvkDevice* device);
    ~DxvkHdrOutput();

    static void notifyDisplayChange();
    void updateDisplay(HWND window);
    bool available() const;
    bool active() const;
    float getDisplayPeakWhiteNits() const;
    float getPeakWhiteNits() const;
    float getPaperWhiteNits() const;
    float relativePeak() const;
    HdrLuminance resolveLuminance() const;
    bool needsUpdate(bool active, const HdrLuminance& luminance) const;
    void setActive(bool active, const HdrLuminance& luminance);
    VkColorSpaceKHR requestedColorSpace() const;
    void showImguiSettings();

    RTX_OPTION_ARGS("rtx.hdr", bool, enabled, false,
               "Enables HDR output when Windows HDR is active on the game's monitor. Applies to all tone mappers.",
               args.flags = RtxOptionFlags::UserSetting);
    RTX_OPTION_ARGS("rtx.hdr", float, paperWhiteNits, 0.0f, "Scene and UI paper white in nits. Range 48 to 500, limited to effective peak white. Zero reads the legacy paperWhite configuration (203 nits by default).", args.flags = RtxOptionFlags::UserSetting);
    RTX_OPTION_ARGS("rtx.hdr", float, peakWhiteNits, 0.0f, "Manual peak-white candidate in nits. Applies only when overridePeakWhite is enabled and this value is positive and finite; then clamped to 48 to 4000 nits. Otherwise uses DXGI metadata.", args.flags = RtxOptionFlags::UserSetting);
    RTX_OPTION_ARGS("rtx.hdr", bool, overridePeakWhite, false, "Enables manual peak white only together with a positive, finite peakWhiteNits value. Either missing condition uses detected DXGI metadata.", args.flags = RtxOptionFlags::UserSetting);
    RTX_OPTION("rtx.hdr", float, paperWhite, 2.5375f, "Legacy paper white in 80-nit units, used only when paperWhiteNits is zero. Effective paper white is limited to 48 to 500 nits and the effective peak.");

  private:
    static float requestedPaperWhiteNits() {
      const float nits = paperWhiteNits();
      return std::isfinite(nits) && nits > 0.0f ? nits : paperWhite() * 80.0f;
    }
    struct NativeDisplay;
    std::unique_ptr<NativeDisplay> m_native;
    mutable std::mutex m_mutex;
    HMONITOR m_monitor = nullptr;
    uint64_t m_generation = 0;
    uint64_t m_nextRefresh = 0;
    bool m_available = false;
    bool m_active = false;
    bool m_metadataValid = false;
    float m_displayPeakWhiteNits = 1000.0f;
    float m_renderPeakWhiteNits = 1000.0f;
    float m_renderPaperWhiteNits = 203.0f;
  };
}
