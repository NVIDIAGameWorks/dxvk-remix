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
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "rtx_constants.h"
#include "rtx_option.h"

namespace dxvk {
  class AccelManager;
  class DxvkDevice;
  struct DrawCallState;
  struct MeshReplacement;
  struct ReplacementBucket;

  // Limits the ray tracing data that replacement meshes add per frame.
  // A replacement whose geometry is loaded waits for admission and draws its original mesh until then. Skinned draws do not wait.
  // At the end of each ray-traced frame, waiting replacements are granted admission, those drawn in that frame first and each group oldest first,
  // until the admitted work reaches a triangle or video memory limit. The replacement that reaches it is admitted too.
  // Replacements also wait while they and the BLASes waiting for compaction would hold more than a ceiling set by the GPU's memory.
  // That memory comes back down as compaction runs, so the waiting replacements always finish.
  // A replacement drawn after that uses its grant: it copies its geometry to video memory, and the next scene pass builds its BLAS.
  // A grant that no draw uses lapses at the next plan, and its replacement keeps its place.
  class BlasBuildBudget {
  public:
    struct Options {
      RTX_OPTION_ENV("rtx.blasBuildBudget", bool, enable, true, "DXVK_BLAS_BUILD_BUDGET",
                     "Spreads the first BLAS builds of replacement meshes over several frames, so that many replacements coming into view at once do not build all their ray tracing data in one frame.\n"
                     "A replacement waiting for its turn draws its original mesh. Skinned replacements, such as view models and characters, do not wait.\n"
                     "When disabled, a replacement is drawn as soon as its geometry is loaded.");
      RTX_OPTION_ARGS("rtx.blasBuildBudget", float, maxMillionTrianglesPerSecond, 30.f,
                      "The rate, in million triangles per second of frame time, at which waiting replacement meshes are admitted.\n"
                      "The replacement that reaches a frame's share is admitted too, so a replacement larger than the share is admitted alone.",
                      args.minValue = 0.01f);
      RTX_OPTION_ARGS("rtx.blasBuildBudget", uint32_t, maxNewMemoryMBPerFrame, 512,
                      "The video memory in MB that the replacements admitted in one frame may add: their uncompacted BLASes, the build scratch and the copies of their geometry.\n"
                      "Halved when rtx.lowMemoryGpu is set. The replacement that reaches it is admitted too, so a replacement larger than this is admitted alone.",
                      args.minValue = 1);
      RTX_OPTION("rtx.blasBuildBudget", uint32_t, maxUncompactedMB, 0,
                 "The most video memory in MB that admitted replacements and the BLASes waiting for compaction may hold.\n"
                 "A replacement that would take them over it waits until compaction brings them back down; one larger than this is admitted once nothing waits for compaction.\n"
                 "0 sets it by the GPU's memory: 256 MB up to 6 GB, 512 MB up to 8 GB, 1 GB up to 12 GB, 2 GB up to 16 GB, 3 GB up to 24 GB, an eighth of the memory above.");
      RTX_OPTION_ARGS("rtx.blasBuildBudget", float, cameraCutMultiplier, 4.f,
                      "Multiplies both per-frame budgets for rtx.blasBuildBudget.cameraCutFrames frames after a camera cut, which clears the scene, so that replacements return sooner.",
                      args.minValue = 1.f);
      RTX_OPTION("rtx.blasBuildBudget", uint32_t, cameraCutFrames, 30,
                 "The number of frames after a camera cut during which rtx.blasBuildBudget.cameraCutMultiplier applies.");
    };

    struct Stats {
      uint32_t waiting = 0;            // Replacements waiting without a grant after the last plan
      uint32_t oldestWaitFrames = 0;   // The longest wait before the last plan
      uint32_t admitted = 0;           // Replacements the last plan granted admission
      uint64_t admittedTriangles = 0;
      uint64_t admittedBytes = 0;
      uint64_t uncompactedBytes = 0;     // Held by BLASes waiting for compaction at the last plan
      uint64_t maxUncompactedBytes = 0;  // The ceiling of the last plan, see Options::maxUncompactedMB
    };

    // Whether a draw of a ready replacement bucket may need admission: the budget is on and a geometry of the bucket has no BLAS.
    bool needsAdmission(const ReplacementBucket& bucket, uint32_t frame) const;

    // For a replacement bucket whose geometry is ready, returns whether it draws as a replacement in this frame.
    // If not, it draws its original mesh and waits for admission. The answer is the same for every draw of the bucket in one frame.
    // buildsGeometry[i] tells whether the draw builds the geometry of replacement i, which a mesh with an ignored material does not.
    bool admit(const std::shared_ptr<const ReplacementBucket>& bucket, const std::vector<bool>& buildsGeometry, const DrawCallState& draw, uint32_t frame);

    // Records that a draw built or kept a BLAS of the geometry in this frame.
    void markResident(MeshReplacement& geometry, uint32_t frame) const;

    // Decides which waiting replacements the next frames draw. Call at the end of every ray-traced frame, and only then:
    // frames without a scene pass build no BLASes, so their draws keep using the grants of the last plan.
    void planNextFrame(DxvkDevice& device, const AccelManager& accelManager, uint32_t frame, uint32_t lastCameraCutFrame);

    // A scene clear removes every BLAS, so every replacement needs admission again.
    void onSceneCleared();

    // The statistics of the last plan. Safe to call from the UI thread while the render thread plans.
    Stats getStats() const;

    void showImguiSettings() const;

  private:
    struct Request {
      // Held weakly, so that a bucket replaced by a reload is dropped instead of being confused with a new one at the same address
      std::weak_ptr<const ReplacementBucket> bucket {};
      uint32_t firstFrame = 0;
      uint32_t lastFrame = 0;
      // The last draw's SmoothNormals category, which decides the buffers a first build allocates
      bool smoothNormals = false;
      std::vector<bool> buildsGeometry {};  // The last draw's, see admit
    };

    // Whether a draw built or kept a BLAS of the geometry recently enough for it to exist, so drawing it costs no build.
    bool isResident(const MeshReplacement& geometry, uint32_t frame) const;

    // A request keeps its place while its replacement is drawn at least every RtxOptions::numFramesToKeepInstances frames,
    // so that a replacement drawn only every few frames still gets its turn.
    std::unordered_map<const ReplacementBucket*, Request> m_requests {};
    std::unordered_map<const ReplacementBucket*, std::weak_ptr<const ReplacementBucket>> m_grants {};  // Issued by the last plan
    // The replacements that used a grant in m_usedGrantsFrame, so that their other draws of that frame pass too
    std::unordered_set<const ReplacementBucket*> m_usedGrants {};
    uint32_t m_usedGrantsFrame = kInvalidFrameIndex;
    // Counts scene clears. A geometry last drawn in an earlier generation has lost its BLAS.
    uint32_t m_generation = 0;
    uint64_t m_gpuMemoryBytes = 0;  // The largest device-local heap, read at the first plan
    Stats m_stats {};  // Written by planNextFrame on the render thread
    // Copied from m_stats at the end of each plan, for readers on other threads
    mutable std::mutex m_publishedStatsMutex {};
    Stats m_publishedStats {};
  };
}
