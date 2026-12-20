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
#include <string>

#include "rtx_hdr_output.h"
#include "dxvk_device.h"
#include "rtx_imgui.h"
#include "../../dxgi/dxgi_include.h"

namespace dxvk {
  namespace {
    std::atomic<uint64_t> s_displayGeneration { 1 };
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
    m_available = found && description.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    m_metadataValid = metadataValid;
    m_displayPeakWhiteNits = metadataValid ? description.MaxLuminance : 1000.0f;
  }

  bool DxvkHdrOutput::available() const {
    std::lock_guard lock(m_mutex);
    return m_available;
  }

  bool DxvkHdrOutput::active() const {
    std::lock_guard lock(m_mutex);
    return m_active;
  }

  HdrLuminance DxvkHdrOutput::resolveLuminance() const {
    const float requestedPaper = requestedPaperWhiteNits();
    const float requestedPeak = peakWhiteNits();
    const bool overridePeak = overridePeakWhite();
    std::lock_guard lock(m_mutex);
    return resolveHdrLuminance(m_displayPeakWhiteNits, requestedPaper, requestedPeak, overridePeak);
  }

  float DxvkHdrOutput::getDisplayPeakWhiteNits() const {
    std::lock_guard lock(m_mutex);
    return m_displayPeakWhiteNits;
  }

  float DxvkHdrOutput::getPeakWhiteNits() const {
    return resolveLuminance().peakWhiteNits;
  }

  float DxvkHdrOutput::getPaperWhiteNits() const {
    return resolveLuminance().paperWhiteNits;
  }

  float DxvkHdrOutput::relativePeak() const {
    std::lock_guard lock(m_mutex);
    return m_active ? m_renderPeakWhiteNits / m_renderPaperWhiteNits : 1.0f;
  }

  bool DxvkHdrOutput::needsUpdate(bool active, const HdrLuminance& luminance) const {
    std::lock_guard lock(m_mutex);
    return active != m_active || luminance.peakWhiteNits != m_renderPeakWhiteNits || luminance.paperWhiteNits != m_renderPaperWhiteNits;
  }

  void DxvkHdrOutput::setActive(bool active, const HdrLuminance& luminance) {
    std::lock_guard lock(m_mutex);
    m_renderPaperWhiteNits = luminance.paperWhiteNits;
    m_renderPeakWhiteNits = luminance.peakWhiteNits;
    m_active = active;
    Logger::info(str::format("HDR output: ", active ? "active" : "inactive", "; peak white = ", m_renderPeakWhiteNits, " nits; paper white = ", m_renderPaperWhiteNits, " nits; DXGI peak = ", m_displayPeakWhiteNits, " nits"));
  }

  VkColorSpaceKHR DxvkHdrOutput::requestedColorSpace() const {
    return enabled() && available() ? VK_COLOR_SPACE_HDR10_ST2084_EXT : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
  }

  void DxvkHdrOutput::showImguiSettings() {
    if (!available()) {
      return;
    }
    RemixGui::Checkbox("HDR", &enabledObject());
    if (enabled()) {
      bool overridePeak = overridePeakWhite();
      bool metadataValid;
      {
        std::lock_guard lock(m_mutex);
        metadataValid = m_metadataValid;
      }

      {
        RemixGui::RtxOptionUxWrapper overrideWrapper(&overridePeakWhiteObject());
        if (RemixGui::Checkbox("Override peak white", &overridePeak)) {
          RemixGui::CheckRtxOptionPopups(&overridePeakWhiteObject());
          overridePeakWhiteObject().setDeferred(overridePeak);
          if (overridePeak && (!std::isfinite(peakWhiteNits()) || peakWhiteNits() <= 0.0f)) {
            peakWhiteNitsObject().setDeferred(std::clamp(getDisplayPeakWhiteNits(), kMinPeakWhiteNits, kMaxPeakWhiteNits));
          }
        }
      }

      // Without the override, the disabled slider shows the automatic peak: the DXGI peak, or 1000 nits without one.
      const char* peakFormat = overridePeak
        ? "%.0f nits"
        : (metadataValid ? "%.0f nits (DXGI detected)" : "%.0f nits (DXGI unavailable)");
      ImGui::BeginDisabled(!overridePeak);
      {
        RemixGui::RtxOptionUxWrapper wrapper(&peakWhiteNitsObject());
        float nits = getPeakWhiteNits();
        if (RemixGui::SliderFloat("Peak white", &nits, kMinPeakWhiteNits, kMaxPeakWhiteNits, peakFormat, ImGuiSliderFlags_AlwaysClamp)) {
          RemixGui::CheckRtxOptionPopups(&peakWhiteNitsObject());
          peakWhiteNitsObject().setDeferred(nits);
        }
      }
      ImGui::EndDisabled();
      {
        RemixGui::RtxOptionUxWrapper wrapper(&paperWhiteNitsObject());
        float nits = getPaperWhiteNits();
        if (RemixGui::SliderFloat("Paper white", &nits, kMinPaperWhiteNits, kMaxPaperWhiteNits, "%.0f nits", ImGuiSliderFlags_AlwaysClamp)) {
          RemixGui::CheckRtxOptionPopups(&paperWhiteNitsObject());
          paperWhiteNitsObject().setDeferred(nits);
        }
      }
    }
  }
}
