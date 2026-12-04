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
#include "sharc.slangh"
#include "sharc_cell_filter_math.slangh"
#include "sharc_cell_filter_neighbors.slangh"
#include "rtx/pass/raytrace_args.h"

layout(binding = SHARC_CELL_FILTER_BINDING_CONSTANTS_INPUT)
ConstantBuffer<RaytraceArgs> cb;
layout(binding = SHARC_CELL_FILTER_BINDING_HASH_ENTRIES_INPUT_OUTPUT)
StructuredBuffer<uint64_t> SharcHashEntriesBuffer;
layout(binding = SHARC_CELL_FILTER_BINDING_RESOLVED_INPUT_OUTPUT)
StructuredBuffer<SharcPackedData> SharcResolvedBuffer;
layout(binding = SHARC_CELL_FILTER_BINDING_GUIDANCE_INPUT_OUTPUT)
StructuredBuffer<uint4> SharcCellGuidance;
layout(binding = SHARC_CELL_FILTER_BINDING_HISTORY_INPUT)
StructuredBuffer<uint4> SharcCellHistory;
layout(binding = SHARC_CELL_FILTER_BINDING_FILTERED_OUTPUT)
RWStructuredBuffer<uint4> SharcCellFiltered;
layout(binding = SHARC_CELL_FILTER_BINDING_NEIGHBOR_MASK_INPUT_OUTPUT)
StructuredBuffer<uint8_t> SharcCellNeighborMask;
// The state bytes of SHARC_CELL_FILTER_SLOTS_PER_SCAN_THREAD slots per element.
layout(binding = SHARC_CELL_FILTER_BINDING_STATE_INPUT_OUTPUT)
StructuredBuffer<uint4> SharcCellState;

static const uint kNeighborCount = 6;
static const uint kProbeWindow = 8;
// Thirteen neighbor directions as two-bit (component + 1) fields, one word per axis.
// original directions:
//  static const int3 kNeighborDirections[13] = {
//   int3(2, 0, 0), int3(0, 2, 0), int3(0, 0, 2),
//   int3(1, 1, 0), int3(1, -1, 0), int3(1, 0, 1), int3(1, 0, -1),
//   int3(0, 1, 1), int3(0, 1, -1),
//   int3(1, 1, 1), int3(1, 1, -1), int3(1, -1, 1), int3(-1, 1, 1)
// };
static const uint3 kNeighborDirectionBits = uint3(0x0A96A97u, 0x22A949Du, 0x2888975u);
static const uint kNeighborValid = 1u;
static const uint kNeighborHistoryValid = 2u;

groupshared uint s_cellCount;
groupshared uint s_cells[SHARC_CELL_FILTER_SLOTS_PER_SCAN_GROUP];
// Per-thread neighbor contributions, consumed in neighbor order by the cell's accumulating thread.
groupshared float4 s_neighborSpatial[SHARC_CELL_FILTER_SCAN_BLOCK_SIZE];
groupshared uint4 s_neighborHistory[SHARC_CELL_FILTER_SCAN_BLOCK_SIZE];

uint2 splitKey(HashGridKey key)
{
  return uint2(uint(key), uint(key >> 32));
}

int3 neighborOffset(uint phase, uint neighborIndex)
{
  const uint direction = (phase + (neighborIndex / 2) * 4u) % 13u;
  const int3 offset = int3((kNeighborDirectionBits >> (2u * direction)) & 3u) - 1;
  return offset * ((neighborIndex & 1u) == 0 ? -1 : 1);
}

// Matches HashGridFind; keys are read-only here, so a whole window of slots can be loaded at once.
bool findNeighbor(HashGridKey key, out uint slot)
{
  slot = 0;
  const uint baseSlot = HashGridGetBaseSlot(key, cb.sharcArgs.entriesNum);
  uint emptySlots = 0;
  [unroll]
  for (uint windowOffset = 0; windowOffset < HASH_GRID_HASH_MAP_BUCKET_SIZE; windowOffset += kProbeWindow)
  {
    HashGridKey storedKeys[kProbeWindow];
    [unroll]
    for (uint i = 0; i < kProbeWindow; ++i)
    {
      storedKeys[i] = SharcHashEntriesBuffer[baseSlot + windowOffset + i];
    }
    [unroll]
    for (uint i = 0; i < kProbeWindow; ++i)
    {
#if HASH_GRID_LIMIT_EMPTY_SLOTS
      if (storedKeys[i] == HASH_GRID_INVALID_HASH_KEY)
      {
        if (emptySlots > HASH_GRID_LIMIT_EMPTY_SLOTS)
        {
          return false;
        }
        ++emptySlots;
      }
#endif
      if (storedKeys[i] == key)
      {
        slot = baseSlot + windowOffset + i;
        return true;
      }
    }
  }
  return false;
}

void addHistory(uint4 history, uint2 key, uint4 guidance, float weight,
  inout float3 radianceSum, inout float weightSum)
{
  if ((guidance.w & Sharc::kCellHistoryChanged) == 0 && Sharc::filteredCellValid(history, key))
  {
    radianceSum += Sharc::unpackFilteredCell(history) * weight;
    weightSum += weight;
  }
}

// Gathers the queued slots of this group's range of state bytes into s_cells.
uint gatherQueuedCells(uint threadIndex, uint localIndex)
{
  if (localIndex == 0)
  {
    s_cellCount = 0;
  }
  GroupMemoryBarrierWithGroupSync();
  const uint firstSlot = threadIndex * SHARC_CELL_FILTER_SLOTS_PER_SCAN_THREAD;
  uint4 queuedBits = uint4(0);
  if (firstSlot < cb.sharcArgs.entriesNum)
  {
    queuedBits = SharcCellState[threadIndex] & (SHARC_CELL_STATE_QUEUED * 0x01010101u);
  }
  const uint count = countbits(queuedBits.x) + countbits(queuedBits.y) + countbits(queuedBits.z) + countbits(queuedBits.w);
  if (count != 0)
  {
    uint offset;
    InterlockedAdd(s_cellCount, count, offset);
    [unroll]
    for (uint word = 0; word < 4; ++word)
    {
      uint bits = queuedBits[word];
      while (bits != 0)
      {
        s_cells[offset] = firstSlot + word * 4 + firstbitlow(bits) / 8;
        ++offset;
        bits &= bits - 1;
      }
    }
  }
  GroupMemoryBarrierWithGroupSync();
  return s_cellCount;
}

// Filters the cells queued by sharc_cell_resolve, which already handled every other cell.
// Each cell uses SHARC_CELL_FILTER_THREADS_PER_CELL threads: one per neighbor, then one that accumulates.
[shader("compute")]
[numthreads(SHARC_CELL_FILTER_SCAN_BLOCK_SIZE, 1, 1)]
void main(uint3 threadId : SV_DispatchThreadID, uint3 localId : SV_GroupThreadID)
{
  const uint cellCount = gatherQueuedCells(threadId.x, localId.x);
  const uint neighborIndex = localId.x % SHARC_CELL_FILTER_THREADS_PER_CELL;
  const uint firstThread = localId.x - neighborIndex;
  const bool accumulates = neighborIndex == kNeighborCount;
  const bool feedback = cb.sharcArgs.cellFilterMode == 2;
  const uint maskTag = Sharc::cellNeighborMaskTag(cb.sharcArgs.cellFilterFrameIdx);

  for (uint batch = 0; batch < cellCount; batch += SHARC_CELL_FILTER_CELLS_PER_BATCH)
  {
    const uint cellIndex = batch + localId.x / SHARC_CELL_FILTER_THREADS_PER_CELL;
    const bool active = cellIndex < cellCount;

    uint index = 0;
    HashGridKey key = HASH_GRID_INVALID_HASH_KEY;
    uint4 guidance = uint4(0);
    SharcPackedData cellPacked = (SharcPackedData)0;
    uint4 cellHistory = uint4(0);
    if (active)
    {
      index = s_cells[cellIndex];
      key = SharcHashEntriesBuffer[index];
      guidance = SharcCellGuidance[index];
      if (accumulates)
      {
        cellPacked = SharcResolvedBuffer[index];
        if (feedback)
        {
          cellHistory = SharcCellHistory[index];
        }
      }
    }

    float4 spatial = float4(0.0f);
    uint4 history = uint4(0);
    if (active && neighborIndex < kNeighborCount)
    {
      const int3 offset = neighborOffset((cb.sharcArgs.cellFilterFrameIdx + index * 7u) % 13u, neighborIndex);
      HashGridKey nearbyKey;
      uint nearbyIndex;
      // A neighbor missing from the mask cannot pass the contribution test below.
      if (Sharc::cellNeighborKey(key, offset, nearbyKey) &&
          uint(SharcCellNeighborMask[Sharc::cellNeighborMaskIndex(nearbyKey)]) == maskTag &&
          findNeighbor(nearbyKey, nearbyIndex))
      {
        const uint2 nearbyPackedKey = splitKey(nearbyKey);
        const uint4 nearbyGuidance = SharcCellGuidance[nearbyIndex];
        const SharcVoxelData nearby = SharcUnpackVoxelData(SharcResolvedBuffer[nearbyIndex]);
        uint4 nearbyHistory = uint4(0);
        if (feedback)
        {
          nearbyHistory = SharcCellHistory[nearbyIndex];
        }
        if (Sharc::cellGuidanceValid(nearbyGuidance, nearbyPackedKey) && nearby.accumulatedSampleNum > SHARC_SAMPLE_NUM_THRESHOLD)
        {
          const float weight = Sharc::cellNeighborWeight(Sharc::unpackCellNormal(guidance.z), Sharc::unpackCellNormal(nearbyGuidance.z),
            float3(offset), cb.sharcArgs.cellFilterNormalCosine, nearby.accumulatedSampleNum, nearby.staleFrameNum);
          spatial = float4(nearby.accumulatedRadiance.radiance, weight);
          history.w = kNeighborValid;
          if ((nearbyGuidance.w & Sharc::kCellHistoryChanged) == 0 && Sharc::filteredCellValid(nearbyHistory, nearbyPackedKey))
          {
            history = uint4(asuint(Sharc::unpackFilteredCell(nearbyHistory)), kNeighborValid | kNeighborHistoryValid);
          }
        }
      }
    }
    s_neighborSpatial[localId.x] = spatial;
    s_neighborHistory[localId.x] = history;
    GroupMemoryBarrierWithGroupSync();

    if (active && accumulates)
    {
      const uint2 packedKey = splitKey(key);
      const SharcVoxelData cell = SharcUnpackVoxelData(cellPacked);
      const float3 center = cell.accumulatedRadiance.radiance;
      // Center dominance and normalized weights preserve constant radiance, even at coverage edges.
      const float centerWeight = 2.0f * Sharc::cellSampleConfidence(cell.accumulatedSampleNum, cell.staleFrameNum);
      float3 spatialSum = center * centerWeight;
      float spatialWeight = centerWeight;
      float3 historySum = float3(0.0f);
      float historyWeight = 0.0f;
      if (feedback)
      {
        addHistory(cellHistory, packedKey, guidance, centerWeight, historySum, historyWeight);
      }
      [unroll]
      for (uint n = 0; n < kNeighborCount; ++n)
      {
        const float4 nearbySpatial = s_neighborSpatial[firstThread + n];
        const uint4 nearbyHistory = s_neighborHistory[firstThread + n];
        if ((nearbyHistory.w & kNeighborValid) == 0)
        {
          continue;
        }
        spatialSum += nearbySpatial.xyz * nearbySpatial.w;
        spatialWeight += nearbySpatial.w;
        if (feedback && (nearbyHistory.w & kNeighborHistoryValid) != 0)
        {
          const float weight = nearbySpatial.w * cb.sharcArgs.cellFilterSpatialStrength;
          historySum += asfloat(nearbyHistory.xyz) * weight;
          historyWeight += weight;
        }
      }
      float3 radiance = Sharc::blendCellSpatial(center, spatialSum, spatialWeight, cb.sharcArgs.cellFilterSpatialStrength);
      if (feedback)
      {
        radiance = Sharc::blendCellFeedback(radiance, historySum, historyWeight, cb.sharcArgs.cellFilterFeedback);
      }
      SharcCellFiltered[index] = Sharc::packFilteredCell(packedKey, radiance);
    }
    GroupMemoryBarrierWithGroupSync();
  }
}
