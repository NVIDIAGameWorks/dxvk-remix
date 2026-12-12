/*
* Copyright (c) 2024-2026, NVIDIA CORPORATION. All rights reserved.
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

#include <atomic>
#include <random>

#include "rtx_option.h"
#include "rtx_resources.h"
#include "../util/util_export_macros.h"

namespace nrc {
  struct ContextSettings;
}

namespace dxvk {
  class RtxContext;
  class DxvkDevice;
  class NrcContext;
  class DxvkPipelineManager;

  // Manages resources for and interactions with Neural Radiance Cache (NRC) context
  class NeuralRadianceCache : public RtxPass {
  public:

    enum class QualityPreset : uint32_t {
      Medium = 0,
      High,
      Ultra,

      Count
    };

    struct NrcOptions {
      friend class NeuralRadianceCache;
      friend class ImGUI;

      RTX_OPTION("rtx.neuralRadianceCache", bool, learnIrradiance, true, "");
      RTX_OPTION_ENV("rtx.neuralRadianceCache", bool, includeDirectLighting, true, "RTX_NRC_INCLUDE_DIRECT_LIGHTING", "");
      RTX_OPTION("rtx.neuralRadianceCache", bool, boostEmissives, true,
                 "Preserves emissive lighting on indirect bounces where NRC would otherwise terminate the path before evaluating it.\n"
                 "When Include Direct Lighting is enabled, NRC terminates paths immediately on cache hit, skipping emissive evaluation.\n"
                 "The cache cannot accurately represent sharp emissive features, so this option defers termination\n"
                 "until after MIS-weighted emissive accumulation. May cause minor double-counting in rare cases.");
      RTX_OPTION("rtx.neuralRadianceCache", bool, resetHistory, false, "");
      RTX_OPTION("rtx.neuralRadianceCache", bool, allowRussianRouletteOnUpdate, false, "");
      RTX_OPTION_ARGS("rtx.neuralRadianceCache", uint32_t, targetNumTrainingIterations, 4,
                 "This controls the target number of training iterations to perform each frame,\n"
                 "which in turn determines the ideal number of training records that\n"
                 "the training/update path tracing pass is expected to generate.\n"
                 "Each training batch contains 16K training records derived from path segments\n"
                 "in the the NRC update path tracing pass. For example, 4 training iterations results in 64K training records.\n"
                 "Higher number results in more responsive NRC cache at the cost of increased workload.\n",
                 args.flags = RtxOptionFlags::UserSetting);
      public: static void onMaxNumTrainingIterationsChanged(DxvkDevice* device);
      RTX_OPTION_ARGS("rtx.neuralRadianceCache", uint32_t, maxNumTrainingIterations, 16,
                 "This controls the max number of training iterations to perform in a frame.\n"
                 "When the pathtracer generates more training records than the ideal number of training records\n"
                 "based on \"targetNumTrainingIterations\", this parameter allows NRC SDK to use those records\n"
                 "to speed up the training at an increased cost instead of throwing the records away.\n"
                 "Generally the pathtracer will try to reach the ideal number training records,\n"
                 "but in cases when its calibrating the workload during \"numFramesToSmoothOutTrainingDimensions\" frames it can overshoot it.\n"
                 "This can happen when the cache resets on a level load or camera cut. In such cases it is preferrable to speed the training up\n"
                 "to make the indirect lighting inference more accurate faster.",
                args.onChangeCallback = &onMaxNumTrainingIterationsChanged);
      RTX_OPTION("rtx.neuralRadianceCache", float, averageTrainingBouncesPerPath, 2.15,
                 "Average number of bounces per path used to calculate max training dimensions.\n"
                 "Lower values result in higher max training dimensions and higher memory requirements by NRC.\n"
                 "Lower values boost training dimensions to allows for more training records to get generated in scenes with very few / 1-2 bounces\n"
                 "(i.e. most of the view being into the sky with small geometric footprint on-screen).\n");
      RTX_OPTION("rtx.neuralRadianceCache", int, trainingMaxPathBouncesBiasInQualityPresets, 0,
                 "This is a value added to the default \"trainingMaxPathBounces\" set by NRC quality presets.\n"
                 "Set to negative value to lower the max number of training bounces and to a higher value to increase it in each quality preset.");
      RTX_OPTION("rtx.neuralRadianceCache", uint32_t, numFramesToSmoothOutTrainingDimensions, 16, "");
      RTX_OPTION("rtx.neuralRadianceCache", bool, trainCache, true, "");
      static void onEnableDebugResolveModeChanged(DxvkDevice* device);
      RTX_OPTION_ARGS("rtx.neuralRadianceCache", bool, enableDebugResolveMode, false, "", args.environment="RTX_NRC_ENABLE_DEBUG_RESOLVE_MODE", args.onChangeCallback = &onEnableDebugResolveModeChanged);
      static void onDebugResolveModeChanged(DxvkDevice* device);
      inline static bool s_nrcPrevDebugResolveIsEnabled = false;
      inline static bool s_nrcDebugBufferIsRequired { false };
      RTX_OPTION_ARGS("rtx.neuralRadianceCache", NrcResolveMode, debugResolveMode, NrcResolveMode::AddQueryResultToOutput, "Debug Visualization Mode.", args.environment="RTX_NRC_DEBUG_RESOLVE_MODE", args.onChangeCallback = &onDebugResolveModeChanged);
      RTX_OPTION("rtx.neuralRadianceCache", uint32_t, jitterSequenceLength, 128,
                 "Halton sequence length to use for jittering training path to pixel mapping every frame.\n"
                 "The sequence length governs how often the jitter distribution repeats. Setting this to 0 disables jittering."
                 "Training paths are mapped to a subset of pixels every frame, generally there is 1 training path per 100 pixels.\n"
                 "The value to use should be same or slightly higher than the number of pixels per training path so that all pixels get cycled through over a smaller time window.");
      RTX_OPTION_ARGS("rtx.neuralRadianceCache", uint8_t, trainingMaxPathBounces, 15,
                "The maximum number of indirect bounces the path will be allowed to complete during NRC Update path tracing pass. Must be < 16.\n"
                "NRC requires this value to be fairly high (8+) for best lighting signal reconstruction.\n"
                "This value can be lower in games with darker surfaces and higher in games with albedos close to 1\n"
                "and/or to reconstruct lighting phenomena requiring many bounces.\n"
                "Setting this parameter to a higher has no to minor performance and moderate memory requirements (~10MiB per bounce) impact.",
                args.flags = RtxOptionFlags::UserSetting);
      RTX_OPTION("rtx.neuralRadianceCache", bool, clearBuffersOnFrameStart, false, "Clears buffers for NRC before they are written to by the the Pathtracer.");
      RTX_OPTION("rtx.neuralRadianceCache", bool, resolveAddPathTracedRadiance, true, "");
      RTX_OPTION("rtx.neuralRadianceCache", bool, resolveAddNrcQueriedRadiance, true, "");
      RTX_OPTION("rtx.neuralRadianceCache", bool, enableNrcResolver, false, "Enables NRC radiance resolve by NRC's resolver. Disable to use Remix's resolver.");
      RTX_OPTION_FLAG("rtx.neuralRadianceCache", float, smallestResolvableFeatureSizeMeters, 0.01f, RtxOptionFlags::UserSetting, "");
      RTX_OPTION("rtx.neuralRadianceCache", bool, skipDeltaVertices, true, "");
      RTX_OPTION("rtx.neuralRadianceCache", float, sceneBoundsWidthMeters, 200.f, 
                 "Minimum width of a 3D axis-aligned bounding box in meters that will cover any in-game scene.\n"
                 "The width must be large enough to cover any scene and its geometry to ensure NRC cache coverage.\n"
                 "The width must be large enough to contain any geometry that can be loaded during gameplay at any point.\n"
                 "Note, \"rtx.neuralRadianceCache.resetSceneBoundsOnCameraCut\" controls whether the bounding box coverage resets on camera cuts.\n"
                 "Note, larger values will result in increased memory and performance costs of NRC cache.");

      RTX_OPTION("rtx.neuralRadianceCache", bool, resetSceneBoundsOnCameraCut, true,
                 "Resets scene bounds used by NRC Cache when a camera cut occurs.\n"
                 "This is strongly recommended to leave enabled as otherwise the scene bounds would have to cover all geometry\n"
                 "across all camera cuts (i.e. when loading into a new level), which can be prohibitively expensive requiring\n"
                 "very large scene bounding box to cover geometry that can be loaded in from any level.\n");
      RTX_OPTION("rtx.neuralRadianceCache", float, sceneBoundsResetDistanceThreshold, 0.75f,
                 "Resets and recenters the NRC scene bounds when the camera moves this many scene-bounds half extents\n"
                 "away from the current scene-bounds center. For example, 0.75 with a 200-meter half extent resets after 150 meters.\n"
                 "Resets can cause a couple of frames of shimmering while NRC catches up, so tune this threshold together with\n"
                 "the scene-bounds width to avoid frequent resets during gameplay.\n"
                 "0: Disables distance-based scene-bounds resets.");
      RTX_OPTION("rtx.neuralRadianceCache", bool, wrapPositionsToSceneBounds, false,
                 "Wraps every path-vertex position into the scene bounds (modulo the box extent) before it is encoded for the cache,\n"
                 "so the bounds never move and camera travel never resets the cache.\n"
                 "Intended for open worlds that stream geometry around the camera. The box must be wider than twice the largest\n"
                 "distance between any two simultaneously loaded surfaces, otherwise distant surfaces alias onto each other.\n"
                 "Disables the camera-cut and distance-based scene-bounds resets.");
      RTX_OPTION_FLAG("rtx.neuralRadianceCache", bool, queryForThinOpaquePrimaryView, false, RtxOptionFlags::UserSetting,
                 "Queries NRC at directly visible thin-opaque surfaces independently of secondary-ray thin-opaque simplification.\n"
                 "Requires Include Direct Lighting to be disabled.\n"
                 "Primary direct lighting remains path traced; NRC replaces only indirect lighting.\n"
                 "NRC training paths continue to evaluate full thin-opaque transport.");
      RTX_OPTION_FLAG("rtx.neuralRadianceCache", float, terminationHeuristicThreshold, 0.1f, RtxOptionFlags::UserSetting, "");
      RTX_OPTION("rtx.neuralRadianceCache", float, trainingTerminationHeuristicThreshold, 0.25f, "");
      RTX_OPTION("rtx.neuralRadianceCache", float, proportionPrimarySegmentsToTrainOn, 0.02f, "");
      RTX_OPTION("rtx.neuralRadianceCache", float, proportionTertiaryPlusSegmentsToTrainOn, 1.f, "");
      RTX_OPTION("rtx.neuralRadianceCache", float, proportionUnbiasedToSelfTrain, 1.f, "");
      RTX_OPTION("rtx.neuralRadianceCache", float, proportionUnbiased, 0.06f, "");
      RTX_OPTION("rtx.neuralRadianceCache", float, selfTrainingAttenuation, 1.f, "");
      RTX_OPTION("rtx.neuralRadianceCache", bool, enableCalculateTrainingLoss, false, "Enables calculation of a training loss. Imposes a performance penalty.");
      RTX_OPTION("rtx.neuralRadianceCache", bool, enableAdaptiveTrainingDimensions, true, "Enables adaptive training dimensions that scale based off pathtracer's execution behavior on a given scene.");

      static void onQualityPresetChanged(DxvkDevice* device);
      RTX_OPTION_ARGS("rtx.neuralRadianceCache", QualityPreset, qualityPreset, QualityPreset::Ultra,
                      "Quality Preset: Medium (0), High (1), Ultra (2).\n"
                      "Adjusts quality of RTX Neural Radiance Cache (NRC):\n"
                      "  - How quickly path-tracer terminates paths into NRC cache. It terminates quicker on lower presets.\n"
                      "  - Granularity of the cache - i.e. the smallest resolvable feature size. The cache is less precise on lower presets.\n"
                      "  - Responsiveness of the cache. The cache is more responsive to dynamic lighting changes on higher presets.\n"
                      "Lower quality presets result in faster path-tracing with fewer bounces that may result in lower quality indirect lighting.\n"
                      "Higher quality presets result in more responsive and detailed indirect lighting.",
                      args.environment = "RTX_NRC_QUALITY_PRESET",
                      args.onChangeCallback = &onQualityPresetChanged,
                      args.flags = RtxOptionFlags::UserSetting);
      inline static QualityPreset s_prevQualityPreset = QualityPreset::Count;

      RTX_OPTION("rtx.neuralRadianceCache", float, luminanceClampMultiplier, 0.f,
                 "Luminance based clamp multiplier to use for clamping radiance passed to NRC during training.\n"
                 "0: disables clamping.\n"
                 "The clamp value is calculated as \"luminanceClampMultiplier\" * \"maxExpectedAverageRadianceValue\".");
      RTX_OPTION("rtx.neuralRadianceCache", float, maxExpectedAverageRadianceValue, 2.5f, 
                 "NRC works better when the radiance values it sees internally are in a 'friendly' range for it.\n"
                 "Applications often have quite different scales for their radiance units,\n"
                 "so we need to be able to scale these units in order to get that nice NRC - friendly range.\n"
                 "Set the value to an average radiance that you see in your bright scene (e.g.outdoors in daylight).");
    };

    enum class ResourceType : uint8_t {
      QueryPathInfo = 0,
      TrainingPathInfo,
      TrainingPathVertices,
      QueryRadianceParams,
      Counters,

      Count
    };

    NeuralRadianceCache(DxvkDevice* device);
    ~NeuralRadianceCache();

    // Returns if NRC is supported
    static bool checkIsSupported(const DxvkDevice* device);

    // Hides RtxPass::isActive() so the pass reports inactive for the rest of a frame in which its NRC context failed.
    // This is a stopgap specific to NRC. Other passes should not copy it, since RtxPass::isActive() is not virtual.
    bool isActive() const { return RtxPass::isActive() && !m_hasContextFailed; }

    void prewarmShaders(DxvkPipelineManager& pipelineManager) const;

    // Runs after GBuffer and sparse-pixel compaction, before direct integration consumes GBuffer aliases.
    void dispatchPrimaryQueries(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput);

    // To be called after both query and training PT passes completed to get a resolved radiance output
    void dispatchTrainingAndResolve(RtxContext& ctx,  const Resources::RaytracingOutput& rtOutput);

    // Invoked after the command list has been submitted.
    // The command queue must be the same one that was used to execute all the previous command lists
    void onFrameEnd(Resources::RaytracingOutput& rtOutput);

    void showImguiSettings(DxvkContext& ctx);

    // Updates NRC constants in raytraceArgs. 
    // This must be called after onFrameBegin() in a frame
    void setRaytraceArgs(RaytraceArgs& constants);

    DxvkBufferSlice getBufferSlice(RtxContext& ctx, ResourceType resourceType);

    VkExtent3D calcRaytracingResolution() const;

    void bindGBufferPathTracingResources(RtxContext& ctx);
    void bindIntegrateIndirectPathTracingResources(RtxContext& ctx);

    const Resources::Resource& getTrainingQueryReservoir() const { return m_trainingQueryReservoir; }

    const Vector2& getNumQueryPixelsPerTrainingPixel() const;
    bool isUpdateResolveModeActive() const;

    void setQualityPreset(QualityPreset nrcQualityPreset);

    bool isResettingHistory();

    /// Returns the number of NRC training records processed in a recent frame.
    /// The value is read back from GPU with a kMaxFramesInFlight (4) frame
    /// delay via a staging buffer.  Transitions from 0 to >0 when the NRC
    /// CUDA context and JIT-compiled kernels are ready -- i.e., the "cold
    /// start" phase is complete and training data is flowing.
    /// Exposed to Python via HdRemix GetRenderStats()["nrcTrainingRecordCount"].
    uint32_t getNumberOfTrainingRecords() const {
      return m_numberOfTrainingRecords.load(std::memory_order_relaxed);
    }

    bool isActiveForStats() const {
      return m_isActiveForStats.load(std::memory_order_relaxed);
    }

  private:
    // Overrides for inherited RtxPass methods
    virtual void onFrameBegin(Rc<DxvkContext>& ctx, const FrameBeginContext& frameBeginCtx) override;
    virtual bool onActivation(Rc<DxvkContext>& ctx) override;
    virtual void onDeactivation() override;
    virtual void releaseDownscaledResource() override;
    virtual void createDownscaledResource(Rc<DxvkContext>& ctx, const VkExtent3D& downscaledExtent) override;
    virtual void releaseTargetResource() override;
    virtual void createTargetResource(Rc<DxvkContext>& ctx, const VkExtent3D& targetExtent) override;

    bool isEnabled() const override;
    bool initialize(DxvkDevice& device);
    // Marks the NRC context as failed, so the pass reports inactive for the rest of the frame, and selects the fallback mode.
    void handleContextFailure(const DxvkDevice* device);
    // Switches to SHaRC, or to ReSTIR GI without SHaRC support, on the next frame.
    static void selectFallbackMode(const DxvkDevice* device);
    void releaseResources();
    void dispatchResolve(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput);
    void copyNumberOfTrainingRecords(RtxContext& ctx);
    void readAndResetNumberOfTrainingRecords();
    void calculateActiveTrainingDimensions(float frameTimeMilliseconds, bool forceReset);
    // Raises training dimensions so a training cell stays small enough for the resampling reservoir to address a
    // query pixel within it by offset.
    void clampTrainingDimensionsToReservoirOffsetRange(nrc_uint2& trainingDimensions) const;
    // Returns the dimensions that NRC sizes its query buffers by and indexes query paths with.
    // Returns the compacted storage extent while the query paths are compacted, which saves video memory and SDK time.
    // Returns the render dimensions otherwise.
    nrc_uint2 calculateQueryDimensions(
      const Resources& resources, const nrc_uint2& renderDimensions, bool queryPathsAreCompacted) const;

    uint32_t calculateNumTrainingIterations();
    uint8_t calculateTrainingMaxPathBounces() const;

    uint32_t calculateTargetNumTrainingRecords() const;

    // Delaying definition to cpp so that nrc header does not need to be included in this scope
    std::unique_ptr<nrc::ContextSettings> m_nrcCtxSettings;

    Rc<NrcContext>         m_nrcCtx;
    Rc<DxvkBuffer>         m_numberOfTrainingRecordsStaging;   // CPU visible buffer keeping a track of number of NRC training records

    // Resources for integrated surface radiance for training path rays in GBuffer pass.
    // These are reloaded on path continuation in indirect pass since NRC library interaction
    // is initiated at that point
    Resources::Resource    m_trainingGBufferSurfaceRadianceRG;
    Resources::Resource    m_trainingGBufferSurfaceRadianceB;

    Resources::Resource    m_trainingQueryReservoir;

    // Query path data 0 is only allocated when include direct lighting is disabled.
    Resources::Resource           m_queryPathData0;
    Resources::Resource           m_queryPathData1;
    Resources::AliasedResource    m_trainingPathData1;

    nrc_uint2              m_activeTrainingDimensions = nrc_uint2 { UINT32_MAX, UINT32_MAX };
    // Holds the render dimensions that NRC launches over and maps training cells to.
    // ContextSettings::frameDimensions can be smaller, see calculateQueryDimensions.
    nrc_uint2              m_renderDimensions = nrc_uint2 { 0, 0 };
    std::atomic<bool>       m_isActiveForStats = false;
    std::atomic<uint32_t>   m_numberOfTrainingRecords = 0;   // Number of training records reported by NRC - reported with kMaxFramesInFlight frame delay
    float                  m_smoothedNumberOfTrainingRecords = 0.f;
    uint32_t               m_smoothingResetFrameIdx = UINT32_MAX;

    uint32_t               m_numFramesAccumulatedForResolveMode = 0;
    bool                   m_initSceneBounds = true;

    bool                   m_resetHistory = false;
    bool                   m_hasContextFailed = false;
    VkDeviceSize           m_nrcVideoMemoryUsage = 0;

    float                  m_trainingLoss = 0.f;

    Vector2                m_numQueryPixelsPerTrainingPixel = Vector2 { 0.f, 0.f };
    bool                   m_enableDebugBuffers = false;
    bool                   m_delayedEnableCustomNetworkConfig;

    Vector3                m_sceneBoundsMin = Vector3 { FLT_MAX, FLT_MAX, FLT_MAX };
    Vector3                m_sceneBoundsMax = Vector3 { -FLT_MAX, -FLT_MAX, -FLT_MAX };

    // Each training iteration processes 16K training records
    static constexpr uint32_t     kNumTrainingRecordsPerIteration = 16 * 1024;
   };
} // namespace dxvk

// d3d9.dll export consumed by HdRemix.dll (see GetRenderStats() in
// nv-private/hdremix/renderDelegate.cpp).  Loaded via GetProcAddress; not
// part of remixapi_Interface and not gated by REMIXAPI_VERSION_*.
//
// Queries Neural Radiance Cache status and training progress.
//   outTrainingRecords  if non-null, receives the number of NRC training
//                       records processed (lags GPU by kMaxFramesInFlight=4
//                       frames).  Transitions from 0 to >0 once the CUDA
//                       context + JIT'd kernels are ready.
// Returns:
//   -1 = no Remix device registered, 0 = NRC not active, 1 = NRC active.
extern "C" REMIXAPI int remixinternal_GetNrcStatus(uint32_t* outTrainingRecords);
