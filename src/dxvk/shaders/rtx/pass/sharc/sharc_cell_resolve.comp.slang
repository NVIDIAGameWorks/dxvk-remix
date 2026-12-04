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

#include "sharc_cell_filter_binding_indices.h"
#include "rtx/pass/sharc/sharc_integrator_utilities.slangh"
#include "sharc_cell_filter_math.slangh"
#include "sharc_cell_filter_neighbors.slangh"
#include "rtx/pass/raytrace_args.h"

layout(binding = SHARC_CELL_FILTER_BINDING_CONSTANTS_INPUT)
ConstantBuffer<RaytraceArgs> cb;
layout(binding = SHARC_CELL_FILTER_BINDING_HASH_ENTRIES_INPUT_OUTPUT)
RWStructuredBuffer<uint64_t> SharcHashEntriesBuffer;
layout(binding = SHARC_CELL_FILTER_BINDING_ACCUMULATION_INPUT_OUTPUT)
RWStructuredBuffer<SharcAccumulationData> SharcAccumulationBuffer;
layout(binding = SHARC_CELL_FILTER_BINDING_RESOLVED_INPUT_OUTPUT)
RWStructuredBuffer<SharcPackedData> SharcResolvedBuffer;
layout(binding = SHARC_CELL_FILTER_BINDING_OBSERVATIONS_INPUT_OUTPUT)
RWStructuredBuffer<uint4> SharcCellObservations;
layout(binding = SHARC_CELL_FILTER_BINDING_GUIDANCE_INPUT_OUTPUT)
RWStructuredBuffer<uint4> SharcCellGuidance;
layout(binding = SHARC_CELL_FILTER_BINDING_HISTORY_INPUT)
StructuredBuffer<uint4> SharcCellHistory;
layout(binding = SHARC_CELL_FILTER_BINDING_FILTERED_OUTPUT)
RWStructuredBuffer<uint4> SharcCellFiltered;
layout(binding = SHARC_CELL_FILTER_BINDING_NEIGHBOR_MASK_INPUT_OUTPUT)
RWStructuredBuffer<uint8_t> SharcCellNeighborMask;
layout(binding = SHARC_CELL_FILTER_BINDING_STATE_INPUT_OUTPUT)
RWStructuredBuffer<uint8_t> SharcCellState;

// Per-slot facts that let unchanged cells skip their guidance and filtered entries. Zero means nothing is known,
// which is why the update pass clears the state of every cell it observes.
static const uint kStateFlags = Sharc::kCellThin | Sharc::kCellMixed | Sharc::kCellHistoryChanged;
// Guidance matches the slot key, its flags are in kStateFlags, and the slot has no observations.
static const uint kStateKnown = 8u;
// Both filtered buffers hold the same entry.
static const uint kStateSettled = 16u;
// The history entry is zero.
static const uint kStateHistoryZero = 32u;
// The history entry is valid for the slot key.
static const uint kStateHistoryValid = 64u;

uint2 splitKey(HashGridKey key)
{
  return uint2(uint(key), uint(key >> 32));
}

// Guidance must see the pre-resolve key; resolve never touches guidance or observations.
uint updateGuidance(uint index, HashGridKey key, uint state)
{
  if ((state & kStateKnown) != 0)
  {
    // Without observations, the update only clears the history-changed flag.
    if ((state & Sharc::kCellHistoryChanged) != 0)
    {
      state &= ~Sharc::kCellHistoryChanged;
      SharcCellGuidance[index].w = state & kStateFlags;
    }
    return state;
  }
  const uint4 previous = SharcCellGuidance[index];
  const uint4 observations = SharcCellObservations[index];
  const uint4 guidance = Sharc::updateCellGuidance(splitKey(key), previous, observations);
  if (any(guidance != previous))
  {
    SharcCellGuidance[index] = guidance;
  }
  // Observations only accumulate on occupied slots, so consuming them keeps the whole buffer clear.
  if (any(observations != uint4(0)))
  {
    SharcCellObservations[index] = uint4(0);
  }
  return (state & ~kStateFlags) | kStateKnown | guidance.w;
}

void storeFiltered(uint index, uint4 value)
{
  if (any(SharcCellFiltered[index] != value))
  {
    SharcCellFiltered[index] = value;
  }
}

// Writes the filtered value of cells that need no neighbors and returns the next state, which describes this
// frame's output as the next frame's history and queues the cells sharc_cell_filter must filter.
uint triageCell(uint index, uint state)
{
  const uint known = kStateKnown | (state & kStateFlags);
  const HashGridKey key = SharcHashEntriesBuffer[index];
  if (key == HASH_GRID_INVALID_HASH_KEY)
  {
    return 0;
  }
  const uint flags = state & (Sharc::kCellThin | Sharc::kCellMixed);
  if (flags == 0)
  {
    // The output keeps its entry.
    if ((state & kStateSettled) != 0)
    {
      return known | (state & (kStateSettled | kStateHistoryZero | kStateHistoryValid));
    }
    return known;
  }
  const SharcVoxelData cell = SharcGetVoxelData(SharcResolvedBuffer, index);
  if (flags != Sharc::kCellThin || cell.accumulatedSampleNum <= SHARC_SAMPLE_NUM_THRESHOLD)
  {
    if ((state & (kStateSettled | kStateHistoryZero)) != (kStateSettled | kStateHistoryZero))
    {
      storeFiltered(index, uint4(0));
    }
    return known | kStateHistoryZero | ((state & kStateHistoryZero) != 0 ? kStateSettled : 0u);
  }
  // Concurrent writers of one entry all store the same tag.
  SharcCellNeighborMask[Sharc::cellNeighborMaskIndex(key)] = uint8_t(Sharc::cellNeighborMaskTag(cb.sharcArgs.cellFilterFrameIdx));
  // Refresh stale cells in sixteen phases; new samples and changed guidance refresh immediately.
  if (cb.sharcArgs.cellFilterMode == 2 && cell.staleFrameNum != 0 &&
      ((index + cb.sharcArgs.cellFilterFrameIdx) & 15u) != 0 && (state & Sharc::kCellHistoryChanged) == 0 &&
      (state & kStateHistoryZero) == 0)
  {
    bool historyValid = true;
    if ((state & (kStateSettled | kStateHistoryValid)) != (kStateSettled | kStateHistoryValid))
    {
      const uint4 history = SharcCellHistory[index];
      historyValid = (state & kStateHistoryValid) != 0 || Sharc::filteredCellValid(history, splitKey(key));
      if (historyValid)
      {
        storeFiltered(index, history);
      }
    }
    if (historyValid)
    {
      return known | kStateSettled | kStateHistoryValid;
    }
  }
  return known | kStateHistoryValid | SHARC_CELL_STATE_QUEUED;
}

// Fuses guidance update, SHaRC resolve and the per-cell filter decisions; sharc_cell_filter handles the queued cells.
[shader("compute")]
[numthreads(SHARC_CELL_FILTER_BLOCK_SIZE, 1, 1)]
void main(uint3 threadId : SV_DispatchThreadID)
{
  const uint index = threadId.x;
  HashGridKey key = HASH_GRID_INVALID_HASH_KEY;
  uint storedState = 0;
  uint state = 0;
  if (index < cb.sharcArgs.entriesNum)
  {
    key = SharcHashEntriesBuffer[index];
    if (key != HASH_GRID_INVALID_HASH_KEY)
    {
      storedState = SharcCellState[index];
      state = updateGuidance(index, key, storedState);
    }
  }

  SharcResolveEntry(index, Sharc::createSharcParametersForKey(cb.sharcArgs, key),
    Sharc::createSharcResolveParameters(cb.sharcArgs, cb.frameIdx));

  // Empty slots always have a zero state.
  if (key != HASH_GRID_INVALID_HASH_KEY)
  {
    const uint nextState = triageCell(index, state);
    if (nextState != storedState)
    {
      SharcCellState[index] = uint8_t(nextState);
    }
  }
}
