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

#include <cstdint>
#include <limits>
#include <vector>

namespace dxvk {
  struct ManagedTexture;

  constexpr uint32_t kTexStreamMaxMips = 16; // the most mips the policy tracks per texture (32k texels): a small record
  // The lastSampledSeconds of a texture never sampled: the time since it is infinite, so it counts as old
  constexpr double kTexStreamNeverSampled = -std::numeric_limits<double>::infinity();


  // The peak of a per-frame value over fixed windows, where a one-frame spike does not count.
  // It is the higher of this window's and the last window's highest confirmed sample.
  struct TexStreamPeak {
    uint32_t window;                     // the number of the window its samples are from: whole windows since start
    uint8_t  highest;                    // this window's highest sample
    uint8_t  highestConfirmed;           // this window's highest level that two samples reached: a spike is not one
    uint8_t  highestConfirmedLastWindow; // highestConfirmed of the last window with a sample
  };


  // One texture, by sampler feedback stamp.
  // All zero for a new or reloaded asset, but never sampled.
  // Level n is a texture's n-th smallest mip.
  // The fields read for every texture come first: a texture outside the budget touches only them.
  struct TexStreamTexture {
    // The runtime's, which the policy does not read
    const void*      asset;                // to notice a reload
    ManagedTexture*  managedTexture;
    uint8_t          uploadedOrQueuedMips; // the runtime's stored request if those mips are queued or uploaded, else 0

    // The frame's, from the runtime
    uint8_t          sampledNeedMips;      // the most of its own and its related textures' needs, 0 if not sampled
    bool             inScene;              // referenced by a live instance
    uint8_t          residentMips;
    bool             isLoading;
    bool             canDemote;            // false: always all mips, paid before the budget

    // The policy's output
    uint8_t          requestedMips;        // where the next update starts, 0 if out of the budget

    // The asset's, from the runtime
    uint8_t          mipLevels;            // at most kTexStreamMaxMips
    uint8_t          loaderMinMips;        // the loader always uploads at least this many mips
    uint8_t          priority;             // 0 = none, 1..255: higher keeps its mips longer
    uint32_t         maxExtent;            // the larger of width and height, in texels

    // The policy's state between frames
    double           lastSampledSeconds = kTexStreamNeverSampled; // the policy's clock at the last sample
    TexStreamPeak    raiseNeed;            // over short windows: levels are added up to it
    TexStreamPeak    keepNeed;             // over long windows: levels stay while it wants them
    TexStreamPeak    samplesLog2[kTexStreamMaxMips + 1]; // held samples per miplevel, in log2

    // The asset's mip sizes, from the runtime
    uint64_t         bytesForMips[kTexStreamMaxMips + 1]; // bytes of the n smallest mips, n = 0..mipLevels

    // The policy's working values within one update, for a texture in the budget
    uint8_t          maxCompetingMips;     // levels up to this compete for the budget
    uint8_t          levelCost[kTexStreamMaxMips + 1];

    // Amount of reads per miplevel (0 unused) for each texture; in shaders.
    // Cumulative, each miplevel contains amount from the coarser one.
    uint32_t         samplesUsingLevel[kTexStreamMaxMips + 1];
  };


  // A cut or a raise of one texture
  struct TexStreamChange {
    int      cost;       // the cost of its first changed level: the sort key
    uint32_t stamp;
    uint8_t  targetMips;
  };


  // Texture streaming budget policy: how many mips each streamed texture keeps in VRAM.
  // It depends only on its inputs and its own state, so the runtime and an offline replay run the same code.
  struct TextureStreaming {
    std::vector<TexStreamTexture> m_texturesByStamp; // the stamp is the texture's sampler feedback slot

    // For the HUD
    uint64_t m_vramDuringLoadsBytes = 0;             // per budget texture the larger of resident and requested mips
    uint64_t m_frameBudgetBytes = 0;                 // this frame's texture budget less the textures that cannot demote

    // The policy's state between frames
    double   m_lastTimeSeconds = std::numeric_limits<double>::infinity(); // timeSeconds of the last update, none yet
    double   m_clockSeconds = 0;                     // the policy's clock: the sum of the frame times
    uint32_t m_budgetWindow = 0;                     // the budget window of m_lowestBudgetThisWindow
    uint64_t m_lowestBudgetThisWindow = UINT64_MAX;  // UINT64_MAX = none yet
    uint64_t m_lowestBudgetLastWindow = UINT64_MAX;

    // The lists of one update, kept to reuse their memory
    std::vector<uint32_t>         m_budgetStamps; // the textures in the budget, in stamp order
    std::vector<TexStreamChange>  m_cuts;         // the cuts not made yet, costliest last
    std::vector<TexStreamChange>  m_raises;       // cheapest first

    // Writes each texture's requestedMips.
    // textureBudgetBytes: VRAM for all textures, the non-demotables paid first.
    // maxResolution: the texel limit of a texture's largest mip, 0 = no cap.
    // timeSeconds: a steady time, of which one frame counts at most 0.1 s.
    void update(uint64_t textureBudgetBytes, uint32_t maxResolution, double timeSeconds);
  };
}
