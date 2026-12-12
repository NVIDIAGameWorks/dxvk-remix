/*
* Copyright (c) 2023-2026, NVIDIA CORPORATION. All rights reserved.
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

#include "../dxvk_include.h"
#include "rtx_resources.h"
#include "dxvk_image.h"

namespace dxvk {

  class NGXDLSSContext;
  class DxvkCommandList;
  class DxvkBarrierSet;
  class DxvkContext;

  enum class DLSSProfile : uint32_t {
    UltraPerf = 0,
    MaxPerf,
    Balanced,
    MaxQuality,
    Auto,
    FullResolution,
    Invalid
  };

  enum class PathTracerPreset : int {
    Default,
    RayReconstruction,
  };

  const char* dlssProfileToString(DLSSProfile dlssProfile);

  class DxvkDLSS : public CommonDeviceObject, public RtxPass {
  public:
    enum class MotionVectorScale : uint32_t {
      Absolute,   ///< Motion vectors are provided in absolute screen space length (pixels).
      Relative,   ///< Motion vectors are provided in relative screen space length (pixels divided by screen width/height).
    };

    // Note: Values must match NVSDK_NGX_DLSS_Hint_Render_Preset in nvsdk_ngx_defs.h.
    // Presets A/B/C/D were removed in the SDK, E/F are deprecated, and G/H/I/N/O are unused,
    // so only the valid presets are exposed here. Default lets DLSS pick the best preset per quality mode.
    enum class DLSSPreset : uint32_t {
      Default = 0,
      J = 10,
      K = 11,
      L = 12,
      M = 13,
    };

    explicit DxvkDLSS(DxvkDevice* device);
    ~DxvkDLSS();
    // Note: using template to make this compilable when DLSS SDK types are not available.
    template<typename NVSDK_NGX_T>
    static NVSDK_NGX_T profileToQuality(DLSSProfile profile);

    bool supportsDLSS() const;
    bool isSupportChecked() const;

    void setSetting(const uint32_t displaySize[2], const DLSSProfile profile, uint32_t outRenderSize[2]);
    // Gets the profile DLSS is currently using (the actual profile, not the settings-based one
    // which may be Auto for example).
    DLSSProfile getCurrentProfile() const;
    // Gets the input (the potentially lower resolution) size to be provided to DLSS.
    void getInputSize(uint32_t& width, uint32_t& height) const;
    // Gets the output (the potentially upscaled higher resolution) size to be provided to DLSS.
    void getOutputSize(uint32_t& width, uint32_t& height) const;

    void dispatch(
      Rc<RtxContext> ctx,
      DxvkBarrierSet& barriers,
      const Resources::RaytracingOutput& rtOutput,
      bool resetHistory = false);

    void showImguiSettings();

    void onDestroy();

    virtual void release();

    RTX_OPTION_ARGS("rtx.dlss", DLSSPreset, preset, DLSSPreset::Default,
                    "Render preset for DLSS Super Resolution. Default = 0 (DLSS picks the best preset), J = 10, K = 11, L = 12, M = 13.",
                    args.flags = RtxOptionFlags::UserSetting);

  protected:
    virtual bool isEnabled() const override;

    // The NGX feature is sized for the old resolutions, so it is freed before the new resources are allocated.
    void releaseOnResize() override { release(); }

    static DLSSProfile getAutoProfile(uint32_t displayWidth, uint32_t displayHeight);

    void initializeDLSS(Rc<DxvkContext> pRenderContext);

    // Lowers the DLSS mode to Ultra Performance from the next frame, and tells the user which feature failed.
    // Switches the upscaler to TAA-U instead when the feature failed at Ultra Performance.
    void handleFeatureFailure(const char* pFeatureName) const;

    // Stretches the composite into the final output, for a frame that has no NGX feature to write it.
    static void writeFallbackOutput(Rc<RtxContext>& ctx, const Resources::RaytracingOutput& rtOutput);

    bool useDlssAutoExposure() const;

    // Options
    DLSSProfile                 mProfile = DLSSProfile::Invalid;
    DLSSProfile                 mActualProfile = DLSSProfile::Invalid;
    MotionVectorScale           mMotionVectorScale = MotionVectorScale::Absolute;
    bool                        mIsHDR = true;
    float                       mPreExposure = 1.f;
    bool                        mAutoExposure = false;
    bool                        mInverseDepth = false;

    bool                        mRecreate = true;
    DLSSPreset                  m_prevPreset = DLSSPreset::Default;
    uint32_t                    mInputSize[2] = {};            ///< Input size in pixels.
    uint32_t                    mDLSSOutputSize[2] = {};       ///< DLSS output size in pixels.

    bool                        mBiasCurrentColorEnabled = false;
    std::unique_ptr < NGXDLSSContext > m_dlssContext;
  };
}  // namespace dxvk
