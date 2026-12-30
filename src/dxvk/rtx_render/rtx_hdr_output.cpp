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
#include <atomic>
#include <cmath>
#include <string>

#include "rtx_hdr_output.h"
#include "dxvk_device.h"
#include "rtx_imgui.h"
#include "../../dxgi/dxgi_include.h"

namespace dxvk {
  namespace {
    std::atomic<uint64_t> s_displayGeneration { 1 };

    // The ranges the peak and paper white settings are clamped to. The UI sliders span the same ranges.
    constexpr float kMinPeakWhiteNits = 48.0f;
    constexpr float kMaxPeakWhiteNits = 10000.0f;
    constexpr float kMinPaperWhiteNits = 48.0f;
    constexpr float kMaxPaperWhiteNits = 500.0f;

    HdrLuminance resolveHdrLuminance(float displayPeakWhiteNits) {
      const float manualPeak = DxvkHdrOutput::peakWhiteNits();
      const float peak = manualPeak > 0.0f ? std::clamp(manualPeak, kMinPeakWhiteNits, kMaxPeakWhiteNits) : displayPeakWhiteNits;
      const float paper = std::clamp(DxvkHdrOutput::paperWhiteNits(), kMinPaperWhiteNits, kMaxPaperWhiteNits);
      return { std::min(paper, peak), peak };
    }
  }

  struct DxvkHdrOutput::NativeDisplay {
    HMODULE module = nullptr;
    Com<IDXGIFactory1> factory;

    NativeDisplay() {
      wchar_t directory[MAX_PATH] = {};
      const UINT length = GetSystemDirectoryW(directory, MAX_PATH);
      if (length && length < MAX_PATH) {
        // The absolute path selects system DXGI even when DXVK's DXGI is loaded.
        const std::wstring path = std::wstring(directory) + L"\\dxgi.dll";
        module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      }
    }

    ~NativeDisplay() {
      factory = nullptr;
      if (module != nullptr) {
        FreeLibrary(module);
      }
    }

    bool query(HMONITOR monitor, DXGI_OUTPUT_DESC1& description) {
      if (module == nullptr) {
        return false;
      }
      if (factory == nullptr || !factory->IsCurrent()) {
        factory = nullptr;
        const auto createFactory = reinterpret_cast<HRESULT (WINAPI*)(REFIID, void**)>(GetProcAddress(module, "CreateDXGIFactory1"));
        if (createFactory == nullptr || FAILED(createFactory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
          return false;
        }
      }
      for (UINT adapterIndex = 0; ; adapterIndex++) {
        Com<IDXGIAdapter1> adapter;
        const HRESULT adapterResult = factory->EnumAdapters1(adapterIndex, &adapter);
        if (adapterResult == DXGI_ERROR_NOT_FOUND) {
          break;
        }
        if (FAILED(adapterResult)) {
          return false;
        }
        for (UINT outputIndex = 0; ; outputIndex++) {
          Com<IDXGIOutput> output;
          const HRESULT outputResult = adapter->EnumOutputs(outputIndex, &output);
          if (outputResult == DXGI_ERROR_NOT_FOUND) {
            break;
          }
          if (FAILED(outputResult)) {
            break;
          }
          DXGI_OUTPUT_DESC basic = {};
          if (FAILED(output->GetDesc(&basic)) || basic.Monitor != monitor) {
            continue;
          }
          Com<IDXGIOutput6> output6;
          return SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(&output6)))
              && SUCCEEDED(output6->GetDesc1(&description));
        }
      }
      return false;
    }
  };

  DxvkHdrOutput::DxvkHdrOutput(DxvkDevice* device)
  : CommonDeviceObject(device), m_native(std::make_unique<NativeDisplay>()) { }

  DxvkHdrOutput::~DxvkHdrOutput() = default;

  void DxvkHdrOutput::notifyDisplayChange() {
    s_displayGeneration.fetch_add(1, std::memory_order_relaxed);
  }

  void DxvkHdrOutput::updateDisplay(HWND window) {
    const HMONITOR monitor = window != nullptr ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) : nullptr;
    const uint64_t generation = s_displayGeneration.load(std::memory_order_relaxed);
    const uint64_t now = GetTickCount64();
    {
      std::lock_guard lock(m_mutex);
      if (monitor == m_monitor && generation == m_generation && now < m_nextRefresh) {
        return;
      }
      m_monitor = monitor;
      m_generation = generation;
      // The periodic refresh also picks up profile and brightness changes that send no window notification.
      m_nextRefresh = now + 1000;
    }

    // The DXGI enumeration can take a while, and the render thread takes the mutex every frame.
    DXGI_OUTPUT_DESC1 description = {};
    const bool found = monitor != nullptr && m_native->query(monitor, description);
    const bool metadataValid = found && std::isfinite(description.MaxLuminance)
                                     && description.MaxLuminance >= 80.0f && description.MaxLuminance <= 10000.0f;

    std::lock_guard lock(m_mutex);
    m_display.available = found && description.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    m_display.metadataValid = metadataValid;
    m_display.peakWhiteNits = metadataValid ? description.MaxLuminance : 1000.0f;
  }

  DxvkHdrOutput::DisplayInfo DxvkHdrOutput::displayInfo() const {
    std::lock_guard lock(m_mutex);
    return m_display;
  }

  HdrRenderState DxvkHdrOutput::renderState() const {
    std::lock_guard lock(m_mutex);
    return m_render;
  }

  HdrLuminance DxvkHdrOutput::resolveLuminance() const {
    return resolveHdrLuminance(displayInfo().peakWhiteNits);
  }

  bool DxvkHdrOutput::needsUpdate(bool active, const HdrLuminance& luminance) const {
    const auto current = renderState();
    return active != current.active || luminance.peakWhiteNits != current.luminance.peakWhiteNits || luminance.paperWhiteNits != current.luminance.paperWhiteNits;
  }

  void DxvkHdrOutput::setActive(bool active, const HdrLuminance& luminance) {
    float displayPeak;
    {
      std::lock_guard lock(m_mutex);
      m_render = { active, luminance };
      displayPeak = m_display.peakWhiteNits;
    }
    Logger::info(str::format("HDR output: ", active ? "active" : "inactive", "; peak white = ", luminance.peakWhiteNits, " nits; paper white = ", luminance.paperWhiteNits, " nits; DXGI peak = ", displayPeak, " nits"));
  }

  VkColorSpaceKHR DxvkHdrOutput::requestedColorSpace() const {
    return enabled() && available() ? VK_COLOR_SPACE_HDR10_ST2084_EXT : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
  }

  void DxvkHdrOutput::showImguiSettings() {
    const auto display = displayInfo();
    if (!display.available) {
      return;
    }
    RemixGui::Checkbox("HDR", &enabledObject());
    if (enabled()) {
      bool overridePeak = peakWhiteNits() > 0.0f;
      HdrLuminance luminance = resolveHdrLuminance(display.peakWhiteNits);
      // The peak white slider below owns the option's reset button.
      if (RemixGui::Checkbox("Override peak white", &overridePeak)) {
        RemixGui::CheckRtxOptionPopups(&peakWhiteNitsObject());
        peakWhiteNitsObject().setDeferred(overridePeak ? luminance.peakWhiteNits : 0.0f);
      }

      // Without the override, the disabled slider shows the automatic peak: the DXGI peak, or 1000 nits without one.
      const char* peakFormat = overridePeak
        ? "%.0f nits"
        : (display.metadataValid ? "%.0f nits (DXGI detected)" : "%.0f nits (DXGI unavailable)");
      ImGui::BeginDisabled(!overridePeak);
      {
        RemixGui::RtxOptionUxWrapper wrapper(&peakWhiteNitsObject());
        if (RemixGui::SliderFloat("Peak white", &luminance.peakWhiteNits, kMinPeakWhiteNits, kMaxPeakWhiteNits, peakFormat, ImGuiSliderFlags_AlwaysClamp)) {
          RemixGui::CheckRtxOptionPopups(&peakWhiteNitsObject());
          peakWhiteNitsObject().setDeferred(luminance.peakWhiteNits);
        }
      }
      ImGui::EndDisabled();
      {
        RemixGui::RtxOptionUxWrapper wrapper(&paperWhiteNitsObject());
        if (RemixGui::SliderFloat("Paper white", &luminance.paperWhiteNits, kMinPaperWhiteNits, kMaxPaperWhiteNits, "%.0f nits", ImGuiSliderFlags_AlwaysClamp)) {
          RemixGui::CheckRtxOptionPopups(&paperWhiteNitsObject());
          paperWhiteNitsObject().setDeferred(luminance.paperWhiteNits);
        }
      }
    }
  }
}
