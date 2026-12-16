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
#include <cstdio>
#include <cstring>
#include <exception>
#include <new>
#include <unordered_map>
#include <vector>

#include "log/log.h"
#include "../../../src/util/util_remix_api_texture.h"

namespace bridge_util {
  // Consume even a rejected part to keep the data queue in sync.
  template<typename Read>
  bool pullTexturePart(Read read, size_t partOffset, size_t partSize, size_t receivedBytes, std::vector<uint8_t>* pPixels) {
    const size_t partEnd = partOffset + partSize;
    const bool valid = pPixels && partSize > 0 && partOffset == receivedBytes && partEnd <= pPixels->size();
    for (size_t offset = partOffset; offset < partEnd;) {
      void* pChunk = nullptr;
      const size_t chunkSize = read(&pChunk);
      if (pChunk == nullptr || chunkSize == 0 || chunkSize > partEnd - offset) {
        return false;
      }
      if (valid) {
        memcpy(pPixels->data() + offset, pChunk, chunkSize);
      }
      offset += chunkSize;
    }
    return valid;
  }

  struct PendingTextureBatch {
    std::vector<remixapi_TextureBatchEntry> entries;
    std::vector<remixapi_TexturePatch> patches;
    std::vector<std::vector<uint8_t>> pixels;
    size_t receivedBytes = 0;
  };
  using PendingTextureBatches = std::unordered_map<uint32_t, PendingTextureBatch>;

  template<typename Read>
  void pullTextureUpdate(Read read, uint32_t currentUID, PendingTextureBatches& batches,
                         const std::unordered_map<uint32_t, remixapi_TextureHandle>& textureHandles,
                         PFN_remixapi_UpdateTextureFromMemory pUpdateTexture) {
    const uint32_t batchId = read();
    const uint32_t firstInEntry = read();
    const uint32_t lastInBatch = read();
    const uint32_t uid = read();
    remixapi_TexturePatch patch = {};
    patch.dstX = read();
    patch.dstY = read();
    patch.width = read();
    patch.height = read();
    patch.format = static_cast<remixapi_ImageFormat>(read());
    const size_t partOffset = read();
    const size_t partSize = read();

    const auto discardBatch = [&](const char* pReason) {
      batches.erase(batchId);
      try {
        Logger::err(format_string("[RemixApi_UpdateTextureFromMemory] Batch %u: %s", batchId, pReason));
      } catch (const std::bad_alloc&) {
        std::fprintf(stderr, "Texture batch %u: %s\n", batchId, pReason);
      }
    };

    // Only the first command can start a batch. Drain later parts if the batch was discarded.
    auto batchIt = batches.end();
    try {
      batchIt = batchId == currentUID ? batches.try_emplace(batchId).first : batches.find(batchId);
      if (batchIt != batches.end() && partOffset == 0 && batchIt->second.receivedBytes == 0) {
        auto& batch = batchIt->second;
        if (firstInEntry) {
          batch.entries.push_back({ reinterpret_cast<remixapi_TextureHandle>(uintptr_t(uid)), 0, nullptr });
        }
        batch.patches.push_back(patch);
        batch.pixels.emplace_back(remixapi_texture::pixelDataSize(patch));
      }
    } catch (const std::exception&) {
      discardBatch("Failed to allocate the texture update.");
      batchIt = batches.end();
    }
    if (batchIt == batches.end()) {
      pullTexturePart(read, partOffset, partSize, 0, nullptr);
      return;
    }

    auto& batch = batchIt->second;
    auto* pPixels = batch.pixels.empty() ? nullptr : &batch.pixels.back();
    if (!pullTexturePart(read, partOffset, partSize, batch.receivedBytes, pPixels) || batch.entries.empty()) {
      discardBatch("Invalid patch upload.");
      return;
    }
    batch.receivedBytes += partSize;
    if (batch.receivedBytes < pPixels->size()) {
      return;
    }
    batch.receivedBytes = 0;
    ++batch.entries.back().patchCount;
    if (!lastInBatch) {
      return;
    }

    // Only point into the patch array once it has stopped growing.
    for (size_t i = 0; i < batch.patches.size(); ++i) {
      batch.patches[i].pixelData = batch.pixels[i].data();
    }
    const auto* pPatch = batch.patches.data();
    uint32_t entryCount = 0;
    for (size_t entryIndex = 0; entryIndex < batch.entries.size(); ++entryIndex) {
      auto& entry = batch.entries[entryIndex];
      const auto clientHandle = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(entry.handle));
      const auto it = textureHandles.find(clientHandle);
      entry.patches = pPatch;
      pPatch += entry.patchCount;
      if (it != textureHandles.end() && it->second) {
        entry.handle = it->second;
        batch.entries[entryCount++] = entry;
      } else {
        Logger::err(format_string("[RemixApi_UpdateTextureFromMemory] Skipped entry[%zu] with unmapped client texture handle 0x%x.",
                                  entryIndex, clientHandle));
      }
    }
    const remixapi_TexturePatchInfo info = { REMIXAPI_STRUCT_TYPE_TEXTURE_PATCH_INFO, nullptr, entryCount, batch.entries.data() };
    if (entryCount && (!pUpdateTexture || pUpdateTexture(&info) != REMIXAPI_ERROR_CODE_SUCCESS)) {
      discardBatch("Remix API call failed!");
      return;
    }
    batches.erase(batchIt);
  }
}
