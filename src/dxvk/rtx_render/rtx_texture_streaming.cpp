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

// Texture streaming budget policy.
// Mips count from the smallest: level n of a texture is its n-th smallest mip.
// Each level above a texture's min mips gets a cost; the usable budget takes the cheapest, up to the cutoff.
// A texture whose levels in the budget differ from its request is cut (costliest first) or raised (cheapest first).
#include "rtx_texture_streaming.h"
#include <algorithm>
#include <intrin.h>
#include <limits>

namespace dxvk {
  namespace {
    // By the time since a texture's last sample: the longer ago, the costlier its levels
    enum Recency : uint8_t {
      kVisible,   // in view: its raise need is current, so it may be raised
      kRecent,    // just behind the camera: it may turn back, so it may still be raised
      kOutOfView, // out of view: not raised, and cut ahead to free VRAM
      kOld,       // out of view for long, or never sampled: its levels go first
    };

    constexpr uint32_t kMaxLoadsInLoader = 16; // a resident texture changes only while fewer loads are queued

    constexpr double kRaiseWindowSeconds    = 1.75; // the raise need peaks over windows this long
    constexpr double kKeepWindowSeconds     = 28;   // the keep need and the held samples over windows this long
    constexpr double kBudgetWindowSeconds   = kRaiseWindowSeconds; // a frame budget rise counts once it lasted a window
    constexpr double kVisibleUntilSeconds   = kRaiseWindowSeconds; // sampled within a raise window
    constexpr double kRecentUntilSeconds    = 8.8;
    constexpr double kOutOfViewUntilSeconds = 60;

    // A cost penalty, in mip levels (4x the bytes).
    // The budget keeps the cheapest levels; of equal costs, the lower stamp's.
    constexpr int kPenaltyVisible     = 0;              // in view: the frame needs its levels
    constexpr int kPenaltyRecent      = 1;              // just behind the camera: the view may turn back to it
    constexpr int kPenaltyOutOfView   = 2;              // out of view for a while: less likely back than a recent one
    constexpr int kPenaltyOld         = 3;              // unseen for a minute, or never sampled: its levels go first
    constexpr int kPenaltyOutOfScene  = kPenaltyRecent; // no live instance uses it: as recent, one may come back
    constexpr int kPenaltyPrefetch    = 8;              // a prefetch's levels go before sampled ones
    constexpr int kPenaltyUnwanted    = 16;             // levels above what a texture wants go before both
    constexpr int kDiscountRequested  = 1;              // a level 2 mips cheaper takes a requested one

    constexpr int kMaxCost = std::numeric_limits<uint8_t>::max(); // levelCost stores a cost in a byte


    // Sums over the textures in one update.
    // setRequestedMips keeps the VRAM sums and loadsInLoader current.
    struct Totals {
      uint64_t nonDemotableBytes = 0;          // the resident mips of the textures that cannot demote
      uint64_t minMipsBytes = 0;               // the min mips of the textures in the budget
      uint64_t bytesByCost[kMaxCost + 1] = {};
      uint64_t vramDuringLoadsBytes = 0;       // per texture the larger of resident and requested mips
      uint64_t vramAfterLoadsBytes = 0;        // per texture the requested mips
      uint32_t loadsInLoader = 0;              // the queued loads, and one per resident texture changed
    };


    constexpr int calcPenaltyRecency(Recency recency) {
      switch (recency) {
      case kVisible: return kPenaltyVisible;
      case kRecent: return kPenaltyRecent;
      case kOutOfView: return kPenaltyOutOfView;
      case kOld:
      default: return kPenaltyOld;
      }
    }


    int log2Floor(uint64_t value) {
      unsigned long highestBit = 0;
      return _BitScanReverse64(&highestBit, value) ? int(highestBit) : 0;
    }


    constexpr double kMaxFrameSeconds = 0.1; // a frame counts at most this, so a hitch does not age textures
    // The time the clock advances by: the frame time.
    // The first update (the last time is infinite) and a step back in time count 0.
    double calcFrameSeconds(double timeSeconds, double lastTimeSeconds) {
      return std::clamp(timeSeconds - lastTimeSeconds, 0.0, kMaxFrameSeconds);
    }


    // The window a time falls in
    uint32_t calcWindow(double seconds, double windowSeconds) {
      return uint32_t(seconds / windowSeconds);
    }


    void addToPeak(TexStreamPeak& peak, uint32_t window, uint8_t sample) {
      if (window != peak.window) {
        TexStreamPeak next {};
        {
          next.window                     = window;
          next.highest                    = 0;
          next.highestConfirmed           = 0;
          next.highestConfirmedLastWindow = peak.highestConfirmed;
        }
        peak = next;
      }

      peak.highestConfirmed = std::max(peak.highestConfirmed, std::min(peak.highest, sample));
      peak.highest = std::max(peak.highest, sample);
    }


    uint8_t calcPeak(const TexStreamPeak& peak) {
      return std::max(peak.highestConfirmed, peak.highestConfirmedLastWindow);
    }


    bool neverSampled(const TexStreamTexture& texture) {
      return texture.lastSampledSeconds == kTexStreamNeverSampled;
    }


    // A texture in the scene that was never sampled: its mips are requested ahead of its first sample
    bool isPrefetch(const TexStreamTexture& texture) {
      return texture.inScene && neverSampled(texture);
    }


    // What a texture got before its first sample, a prefetch for one, stays until the keep window ends
    void keepRequestOnFirstSample(TexStreamTexture& texture, double nowSeconds) {
      if (neverSampled(texture)) {
        TexStreamPeak keepNeed {};
        {
          keepNeed.window                     = calcWindow(nowSeconds, kKeepWindowSeconds);
          keepNeed.highest                    = 0;
          keepNeed.highestConfirmed           = 0;
          keepNeed.highestConfirmedLastWindow = texture.requestedMips;
        }
        texture.keepNeed = keepNeed;
      }
    }


    constexpr double kForgetRaiseNeedAfterSeconds = 4 * kRaiseWindowSeconds; // without a sample
    void addSample(TexStreamTexture& texture, double nowSeconds) {
      keepRequestOnFirstSample(texture, nowSeconds);

      if (nowSeconds - texture.lastSampledSeconds > kForgetRaiseNeedAfterSeconds) {
        texture.raiseNeed = {};
      }

      texture.lastSampledSeconds = nowSeconds;
      addToPeak(texture.raiseNeed, calcWindow(nowSeconds, kRaiseWindowSeconds), texture.sampledNeedMips);
      addToPeak(texture.keepNeed, calcWindow(nowSeconds, kKeepWindowSeconds), texture.sampledNeedMips);
      // Hold each miplevel's samples, in log2, over long windows
      const uint32_t keepWindow = calcWindow(nowSeconds, kKeepWindowSeconds);
      for (uint32_t level = 1; level <= texture.mipLevels; level++) {
        addToPeak(texture.samplesLog2[level], keepWindow, uint8_t(log2Floor(texture.samplesUsingLevel[level])));
      }
    }


    // A texture never sampled is old: the time since its sample is infinite
    Recency calcRecency(const TexStreamTexture& texture, double nowSeconds) {
      const double secondsSinceSample = nowSeconds - texture.lastSampledSeconds;
      if (secondsSinceSample <= kVisibleUntilSeconds) {
        return kVisible;
      }
      if (secondsSinceSample <= kRecentUntilSeconds) {
        return kRecent;
      }
      if (secondsSinceSample <= kOutOfViewUntilSeconds) {
        return kOutOfView;
      }
      return kOld;
    }


    uint8_t calcMinMips(const TexStreamTexture& texture) {
      return uint8_t(std::clamp<uint32_t>(texture.loaderMinMips, 1, texture.mipLevels));
    }


    // The most mips whose largest level is at most maxTexels wide and high, at least 1 (maxTexels 0 = no limit)
    uint8_t calcMipsWithin(const TexStreamTexture& texture, uint32_t maxTexels) {
      uint32_t droppedMips = 0;
      while (maxTexels != 0 && droppedMips + 1 < texture.mipLevels && (texture.maxExtent >> droppedMips) > maxTexels) {
        droppedMips++;
      }
      return uint8_t(texture.mipLevels - droppedMips);
    }


    uint64_t calcLevelBytes(const TexStreamTexture& texture, uint32_t level) {
      return texture.bytesForMips[level] - texture.bytesForMips[level - 1];
    }


    uint64_t calcVramDuringLoadsBytes(const TexStreamTexture& texture, uint8_t requestedMips) {
      return texture.bytesForMips[std::max(texture.residentMips, requestedMips)];
    }


    constexpr int kPrefetchSkipsTopMips = 2;
    uint8_t calcWantedMips(const TexStreamTexture& texture, uint8_t minMips, uint8_t capMips) {
      if (isPrefetch(texture)) {
        return uint8_t(std::clamp<int>(texture.mipLevels - kPrefetchSkipsTopMips, minMips, capMips));
      }
      return std::clamp(std::max(calcPeak(texture.keepNeed), calcPeak(texture.raiseNeed)), minMips, capMips);
    }


    // A priority texture out of view costs as much as a recent one until it is old, so characters come back sharp
    int calcPenaltyRecencyWithPriority(const TexStreamTexture& texture, Recency recency) {
      if (texture.priority != 0 && recency == kOutOfView) {
        return calcPenaltyRecency(kRecent);
      }
      return calcPenaltyRecency(recency);
    }


    constexpr int kDiscountPriorityStep = 128; // a mip off per this much priority, rounded up
    int calcDiscountPriority(const TexStreamTexture& texture) {
      return (int(texture.priority) + kDiscountPriorityStep - 1) / kDiscountPriorityStep;
    }


    // Held samples of a miplevel, in log2
    int calcHeldSamplesLog2(const TexStreamTexture& texture, uint32_t keepWindow, uint32_t level) {
      const TexStreamPeak& peak = texture.samplesLog2[level];
      if (keepWindow == peak.window) {
        return calcPeak(peak);  // same window => use peak
      }
      if (keepWindow == peak.window + 1){
        return peak.highestConfirmed;  // next window => a confirmed peak
      }
      return 0; // texture went out of view long ago
    }


    int calcNetPenalty(const TexStreamTexture& texture, Recency recency) {
      int penalty = calcPenaltyRecencyWithPriority(texture, recency);
      penalty += texture.inScene ? 0 : kPenaltyOutOfScene;
      penalty += isPrefetch(texture) ? kPenaltyPrefetch : 0;
      penalty -= calcDiscountPriority(texture);
      return penalty;
    }


    uint8_t calcRaiseLimitMips(const TexStreamTexture& texture, Recency recency, uint8_t wantedMips, uint8_t minMips,
                               uint8_t capMips) {
      if (isPrefetch(texture)) {
        return wantedMips;
      }
      if (texture.inScene && recency <= kRecent) {
        return std::clamp(calcPeak(texture.raiseNeed), minMips, capMips);
      }
      return 0;
    }


    // Cost of a miplevel, in mips: its bytes per square root of its samples, plus penalties
    uint8_t calcLevelCost(const TexStreamTexture& texture, uint32_t level, int penalty, uint8_t wantedMips,
                          uint32_t keepWindow) {
      int bytesLog = log2Floor(calcLevelBytes(texture, level));
      int samplesLog = calcHeldSamplesLog2(texture, keepWindow, level);
      // log4(bytes / sqrt(samples)) is a heuristic:
      //     more 'bytes' higher cost
      //     divide by 'samples' to lower cost if many pixels sample
      //     sqrt is approximation for width*height
      //     log4 to loosely convert to miplevel domain
      int bytesPerRootSample = (2 * bytesLog - samplesLog) / 4;
      int unwanted = level > wantedMips ? kPenaltyUnwanted : 0;                // more than the texture wants
      int requested = level <= texture.requestedMips ? kDiscountRequested : 0; // already requested => keep it
      return uint8_t(std::clamp(bytesPerRootSample + penalty + unwanted - requested, 0, kMaxCost));
    }


    // The levels it has and those it may be raised to compete for the budget
    void calcLevelCosts(TexStreamTexture& texture, double nowSeconds, uint8_t minMips, uint8_t capMips,
                        uint64_t* bytesByCost) {
      const Recency recency = calcRecency(texture, nowSeconds);
      const uint8_t wantedMips = calcWantedMips(texture, minMips, capMips);

      const uint8_t raiseLimit = calcRaiseLimitMips(texture, recency, wantedMips, minMips, capMips);
      texture.maxCompetingMips = std::max(texture.requestedMips, raiseLimit);

      const int penalty = calcNetPenalty(texture, recency);
      const uint32_t keepWindow = calcWindow(nowSeconds, kKeepWindowSeconds);
      for (uint32_t level = minMips + 1u; level <= texture.maxCompetingMips; level++) {
        const uint8_t cost = calcLevelCost(texture, level, penalty, wantedMips, keepWindow);
        bytesByCost[cost] += calcLevelBytes(texture, level);
        texture.levelCost[level] = cost;
      }
    }


    // A texture that cannot demote requests all its mips.
    // Its resident mips are paid before the budget.
    void requestAllMips(Totals& totals, TexStreamTexture& texture) {
      totals.nonDemotableBytes += texture.bytesForMips[texture.residentMips];
      texture.requestedMips = texture.mipLevels;
    }


    bool hasNothingToStream(const TexStreamTexture& texture) {
      return (!texture.inScene && texture.residentMips == 0) || texture.mipLevels == 0;
    }


    // A new or reloaded texture has no request yet
    uint8_t calcLastRequestOrResidentMips(const TexStreamTexture& texture) {
      return texture.requestedMips != 0 ? texture.requestedMips : texture.residentMips;
    }


    void addToBudget(Totals& totals, TexStreamTexture& texture, double nowSeconds, uint32_t maxResolution) {
      const uint8_t minMips = calcMinMips(texture);
      const uint8_t capMips = std::max(calcMipsWithin(texture, maxResolution), minMips);
      texture.requestedMips = std::clamp(calcLastRequestOrResidentMips(texture), minMips, capMips);
      calcLevelCosts(texture, nowSeconds, minMips, capMips, totals.bytesByCost);

      totals.minMipsBytes += texture.bytesForMips[minMips];
      totals.vramDuringLoadsBytes += calcVramDuringLoadsBytes(texture, texture.requestedMips);
      totals.vramAfterLoadsBytes += texture.bytesForMips[texture.requestedMips];
      totals.loadsInLoader += texture.isLoading ? 1 : 0;
    }


    Totals addSamplesAndCalcLevelCosts(std::vector<TexStreamTexture>& textures, double nowSeconds,
                                       uint32_t maxResolution, std::vector<uint32_t>& budgetStamps) {
      Totals totals;
      budgetStamps.clear();
      for (uint32_t stamp = 0; stamp < textures.size(); stamp++) {
        TexStreamTexture& texture = textures[stamp];
        if (texture.sampledNeedMips != 0) {
          addSample(texture, nowSeconds);
        }

        if (!texture.canDemote) {
          requestAllMips(totals, texture);
        } else if (hasNothingToStream(texture)) {
          texture.requestedMips = 0;
        } else {
          addToBudget(totals, texture, nowSeconds, maxResolution);
          budgetStamps.push_back(stamp);
        }
      }
      return totals;
    }


    // The lowest frame budget of this and the last budget window: a drop counts at once, a rise after a window
    uint64_t updateLowestBudget(uint32_t& window, uint64_t& lowestThisWindow, uint64_t& lowestLastWindow,
                                double nowSeconds, uint64_t frameBudgetBytes) {
      if (calcWindow(nowSeconds, kBudgetWindowSeconds) != window) {
        window = calcWindow(nowSeconds, kBudgetWindowSeconds);
        lowestLastWindow = lowestThisWindow;
        lowestThisWindow = UINT64_MAX;
      }

      lowestThisWindow = std::min(lowestThisWindow, frameBudgetBytes);
      return std::min(lowestThisWindow, lowestLastWindow);
    }


    // The lowest cost whose levels do not all fit in bytesLeft.
    // bytesLeft then keeps what is left for that cost's levels.
    template <size_t N>
    int findCutoff(const uint64_t (&bytesByCost)[N], uint64_t& bytesLeft) {
      int cost = 0;
      while (cost < int(N) && bytesByCost[cost] <= bytesLeft) {
        bytesLeft -= bytesByCost[cost];
        cost++;
      }
      return cost;
    }


    // Costs rise with the level, so the first level that does not fit ends the count
    uint8_t calcMipsUpToCutoff(const TexStreamTexture& texture, int cutoffCost, uint64_t& bytesLeftAtCutoff) {
      uint8_t mips = calcMinMips(texture);
      while (mips < texture.maxCompetingMips) {
        const int cost = texture.levelCost[mips + 1];
        if (cost > cutoffCost) {
          break;
        }

        if (cost == cutoffCost) {
          const uint64_t bytes = calcLevelBytes(texture, mips + 1);
          if (bytes > bytesLeftAtCutoff) {
            break;
          }
          bytesLeftAtCutoff -= bytes;
        }
        mips++;
      }
      return mips;
    }


    void sortCheapestFirst(std::vector<TexStreamChange>& changes) {
      std::stable_sort(changes.begin(), changes.end(), [](const auto& a, const auto& b) { return a.cost < b.cost; });
    }


    // Cuts are taken from the back: of equal costs, the lowest stamp goes first
    void sortCostliestLast(std::vector<TexStreamChange>& changes) {
      std::stable_sort(changes.begin(), changes.end(), [](const auto& a, const auto& b) { return a.cost > b.cost; });
      std::reverse(changes.begin(), changes.end());
    }


    // The bytes left at the cutoff go to the textures in stamp order
    void listChanges(const std::vector<TexStreamTexture>& textures, const std::vector<uint32_t>& budgetStamps,
                     int cutoffCost, uint64_t bytesLeftAtCutoff, std::vector<TexStreamChange>& cuts,
                     std::vector<TexStreamChange>& raises) {
      cuts.clear();
      raises.clear();
      for (uint32_t stamp : budgetStamps) {
        const TexStreamTexture& texture = textures[stamp];
        const uint8_t mips = calcMipsUpToCutoff(texture, cutoffCost, bytesLeftAtCutoff);
        if (mips < texture.requestedMips) {
          cuts.push_back({ texture.levelCost[texture.requestedMips], stamp, mips });
        } else if (mips > texture.requestedMips) {
          raises.push_back({ texture.levelCost[texture.requestedMips + 1], stamp, mips });
        }
      }

      sortCheapestFirst(raises);
      sortCostliestLast(cuts);
    }


    void setRequestedMips(Totals& totals, TexStreamTexture& texture, uint8_t mips) {
      totals.vramDuringLoadsBytes -= calcVramDuringLoadsBytes(texture, texture.requestedMips);
      totals.vramAfterLoadsBytes -= texture.bytesForMips[texture.requestedMips];
      texture.requestedMips = mips;
      totals.vramDuringLoadsBytes += calcVramDuringLoadsBytes(texture, mips);
      totals.vramAfterLoadsBytes += texture.bytesForMips[mips];
      totals.loadsInLoader += texture.residentMips != 0 ? 1 : 0;
    }


    bool loaderHasRoom(const Totals& totals) {
      return totals.loadsInLoader < kMaxLoadsInLoader;
    }


    bool isFirstLoadOrLoaderHasRoom(const Totals& totals, const TexStreamTexture& texture) {
      return texture.residentMips == 0 || loaderHasRoom(totals);
    }


    bool fitsAfterLoads(const Totals& totals, uint64_t growthBytes, uint64_t usableBudgetBytes) {
      return totals.vramAfterLoadsBytes + growthBytes <= usableBudgetBytes;
    }


    bool fitsDuringLoads(const Totals& totals, uint64_t growthBytes, uint64_t usableBudgetBytes) {
      return totals.vramDuringLoadsBytes + growthBytes <= usableBudgetBytes;
    }


    void cutToFitAfterLoads(Totals& totals, std::vector<TexStreamTexture>& textures, std::vector<TexStreamChange>& cuts,
                            uint64_t usableBudgetBytes, uint64_t growthBytes = 0) {
      while (!cuts.empty() && loaderHasRoom(totals) && !fitsAfterLoads(totals, growthBytes, usableBudgetBytes)) {
        setRequestedMips(totals, textures[cuts.back().stamp], cuts.back().targetMips);
        cuts.pop_back();
      }
    }


    uint64_t calcVramGrowthBytes(const TexStreamTexture& texture, uint8_t raisedMips) {
      return calcVramDuringLoadsBytes(texture, raisedMips) - calcVramDuringLoadsBytes(texture, texture.requestedMips);
    }


    constexpr uint32_t kSpreadRaiseMaxTexels = 512; // while cuts land, many raises share the VRAM left up to this size
    void raisePartly(Totals& totals, TexStreamTexture& texture, uint8_t targetMips, uint64_t usableBudgetBytes) {
      const uint8_t mips = std::min(targetMips, calcMipsWithin(texture, kSpreadRaiseMaxTexels));
      if (mips > texture.requestedMips &&
          fitsDuringLoads(totals, calcVramGrowthBytes(texture, mips), usableBudgetBytes)) {
        setRequestedMips(totals, texture, mips);
      }
    }


    // Raises cheapest first, each after the cuts that make it fit after loads.
    // The first raise that does not fit during loads ends this.
    // Returns its index: it and the rest are spread.
    size_t raiseInFull(Totals& totals, std::vector<TexStreamTexture>& textures,
                       const std::vector<TexStreamChange>& raises, std::vector<TexStreamChange>& cuts,
                       uint64_t usableBudgetBytes) {
      for (size_t i = 0; i < raises.size(); i++) {
        TexStreamTexture& texture = textures[raises[i].stamp];
        if (!isFirstLoadOrLoaderHasRoom(totals, texture)) {
          continue;
        }

        const uint64_t growthBytes = calcVramGrowthBytes(texture, raises[i].targetMips);
        cutToFitAfterLoads(totals, textures, cuts, usableBudgetBytes, growthBytes);
        if (!fitsDuringLoads(totals, growthBytes, usableBudgetBytes)) {
          return i;
        }
        setRequestedMips(totals, texture, raises[i].targetMips);
      }
      return raises.size();
    }


    void spreadRaisesWhileCutsLand(Totals& totals, std::vector<TexStreamTexture>& textures,
                                   const std::vector<TexStreamChange>& raises, size_t firstSpreadRaise,
                                   uint64_t usableBudgetBytes) {
      for (size_t i = firstSpreadRaise; i < raises.size(); i++) {
        TexStreamTexture& texture = textures[raises[i].stamp];
        if (isFirstLoadOrLoaderHasRoom(totals, texture)) {
          raisePartly(totals, texture, raises[i].targetMips, usableBudgetBytes);
        }
      }
    }


    constexpr int kCutAheadMinMipsOverCutoff = 1; // only levels at least this much costlier than the cutoff
    // Frees VRAM ahead of later raises.
    // Textures seen more recently are left alone: they may come back.
    void cutOutOfViewAhead(Totals& totals, std::vector<TexStreamTexture>& textures, std::vector<TexStreamChange>& cuts,
                           int cutoffCost, double nowSeconds) {
      const int minCutAheadCost = cutoffCost + kCutAheadMinMipsOverCutoff;
      while (!cuts.empty() && loaderHasRoom(totals) && cuts.back().cost >= minCutAheadCost) {
        const TexStreamChange& cut = cuts.back();
        if (calcRecency(textures[cut.stamp], nowSeconds) >= kOutOfView) {
          setRequestedMips(totals, textures[cut.stamp], cut.targetMips);
        }
        cuts.pop_back();
      }
    }
  }


  void TextureStreaming::update(uint64_t textureBudgetBytes, uint32_t maxResolution, double timeSeconds) {
    m_clockSeconds += calcFrameSeconds(timeSeconds, m_lastTimeSeconds);
    m_lastTimeSeconds = timeSeconds;
    const double nowSeconds = m_clockSeconds;

    Totals totals = addSamplesAndCalcLevelCosts(m_texturesByStamp, nowSeconds, maxResolution, m_budgetStamps);

    m_frameBudgetBytes = textureBudgetBytes - std::min(textureBudgetBytes, totals.nonDemotableBytes);
    const uint64_t usableBudgetBytes = updateLowestBudget(m_budgetWindow, m_lowestBudgetThisWindow,
                                                          m_lowestBudgetLastWindow, nowSeconds, m_frameBudgetBytes);

    const uint64_t bytesAboveMinMips = usableBudgetBytes - std::min(usableBudgetBytes, totals.minMipsBytes);
    uint64_t bytesLeftAtCutoff = bytesAboveMinMips;
    const int cutoffCost = findCutoff(totals.bytesByCost, bytesLeftAtCutoff);
    listChanges(m_texturesByStamp, m_budgetStamps, cutoffCost, bytesLeftAtCutoff, m_cuts, m_raises);

    cutToFitAfterLoads(totals, m_texturesByStamp, m_cuts, usableBudgetBytes);
    const size_t firstSpreadRaise = raiseInFull(totals, m_texturesByStamp, m_raises, m_cuts, usableBudgetBytes);
    spreadRaisesWhileCutsLand(totals, m_texturesByStamp, m_raises, firstSpreadRaise, usableBudgetBytes);
    cutOutOfViewAhead(totals, m_texturesByStamp, m_cuts, cutoffCost, nowSeconds);

    m_vramDuringLoadsBytes = totals.vramDuringLoadsBytes;
  }
}
