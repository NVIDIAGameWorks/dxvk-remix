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

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// The C header refuses to compile for 32-bit targets, but the bridge client only needs its types.
#if _WIN64 != 1
#define REMIX_ALLOW_X86
#endif
#include <remix/remix_c.h>
#if _WIN64 != 1
#undef REMIX_ALLOW_X86
#endif

// Texture upload rules, shared by the runtime and the bridge client.
namespace remixapi_texture {

// Returns 0 for UNDEFINED and for a value that remixapi_ImageFormat does not define.
constexpr uint32_t bytesPerPixel(remixapi_ImageFormat format) {
  switch (format) {
  case REMIXAPI_IMAGE_FORMAT_UNDEFINED:     return 0;
  case REMIXAPI_IMAGE_FORMAT_R8_UNORM:      return 1;
  case REMIXAPI_IMAGE_FORMAT_RG8_UNORM:     return 2;
  case REMIXAPI_IMAGE_FORMAT_RGBA8_UNORM:
  case REMIXAPI_IMAGE_FORMAT_RGBA8_SRGB:
  case REMIXAPI_IMAGE_FORMAT_BGRA8_UNORM:
  case REMIXAPI_IMAGE_FORMAT_BGRA8_SRGB:
  case REMIXAPI_IMAGE_FORMAT_R32_SFLOAT:    return 4;
  case REMIXAPI_IMAGE_FORMAT_RGBA16_SFLOAT: return 8;
  case REMIXAPI_IMAGE_FORMAT_RGBA32_SFLOAT: return 16;
  }
  return 0;
}

// Returns zero for invalid dimensions, format, row pitch or source span.
template<typename T>
inline size_t packedSize(const T& info) {
  if (!info.width || !info.height) {
    return 0;
  }
  const uint64_t bytes = bytesPerPixel(info.format);
  const uint64_t pixelCount = static_cast<uint64_t>(info.width) * info.height;
  // The size must fit in 64 bits and in the caller's address space.
  if (bytes == 0 || pixelCount > SIZE_MAX / bytes) {
    return 0;
  }
  // A padded row must hold its pixels, and the caller's rows must fit in its address space.
  const uint64_t rowBytes = info.width * bytes;
  if (info.rowPitch != 0 && (info.rowPitch < rowBytes || info.height - 1 > (SIZE_MAX - rowBytes) / info.rowPitch)) {
    return 0;
  }
  return static_cast<size_t>(pixelCount * bytes);
}

// Returns the size in bytes of the tightly packed rows that CreateTextureFromMemory copies.
// Returns 0 when CreateTextureFromMemory rejects the info for a reason other than the device's limits.
// Does not check the pixel data pointer.
inline size_t pixelDataSize(const remixapi_TextureFromMemoryInfo& info) {
  if (info.sType != REMIXAPI_STRUCT_TYPE_TEXTURE_FROM_MEMORY_INFO || info.hash == 0) {
    return 0;
  }
  if (static_cast<uint32_t>(info.purpose) > static_cast<uint32_t>(REMIXAPI_TEXTURE_PURPOSE_HEIGHTMAP)) {
    return 0;
  }
  // The normal map conversion reads bytes 0 to 2 of each pixel as X, Y and Z.
  if ((info.purpose == REMIXAPI_TEXTURE_PURPOSE_NORMAL_DX || info.purpose == REMIXAPI_TEXTURE_PURPOSE_NORMAL_OGL) &&
      info.format != REMIXAPI_IMAGE_FORMAT_RGBA8_UNORM && info.format != REMIXAPI_IMAGE_FORMAT_RGBA8_SRGB) {
    return 0;
  }
  // The material shaders read an octahedral normal from the red and green channels.
  if (info.purpose == REMIXAPI_TEXTURE_PURPOSE_NORMAL_OTH &&
      (info.format == REMIXAPI_IMAGE_FORMAT_R8_UNORM || info.format == REMIXAPI_IMAGE_FORMAT_R32_SFLOAT)) {
    return 0;
  }
  return packedSize(info);
}

inline size_t pixelDataSize(const remixapi_TexturePatch& patch) {
  // The destination offsets must fit VkOffset3D and the packed copy must fit the runtime's vector.
  if (uint64_t(patch.dstX) + patch.width > INT32_MAX || uint64_t(patch.dstY) + patch.height > INT32_MAX) {
    return 0;
  }
  const size_t size = packedSize(patch);
  return size <= INT64_MAX ? size : 0;
}

inline bool validateBatch(const remixapi_TexturePatchInfo* pInfo) {
  if (!pInfo || pInfo->sType != REMIXAPI_STRUCT_TYPE_TEXTURE_PATCH_INFO || !pInfo->entryCount || !pInfo->entries) {
    return false;
  }
  for (uint32_t i = 0; i < pInfo->entryCount; i++) {
    const auto& entry = pInfo->entries[i];
    if (!entry.handle || !entry.patchCount || !entry.patches) {
      return false;
    }
    for (uint32_t j = 0; j < entry.patchCount; j++) {
      const auto& patch = entry.patches[j];
      if (!patch.pixelData || !pixelDataSize(patch)) {
        return false;
      }
    }
  }
  return true;
}

// Copies 'size' bytes of the tightly packed pixels, starting at 'packedOffset', from the rows of 'pixelData'.
// The info must pass pixelDataSize, and the range must lie within its result.
template<typename T>
inline void copyPackedPixels(const T& info, size_t packedOffset, size_t size, uint8_t* pDst) {
  const size_t rowBytes = static_cast<size_t>(info.width) * bytesPerPixel(info.format);
  if (info.rowPitch == 0 || info.rowPitch == rowBytes) {
    memcpy(pDst, info.pixelData + packedOffset, size);
    return;
  }
  while (size > 0) {
    const size_t column = packedOffset % rowBytes;
    const size_t count = size < rowBytes - column ? size : rowBytes - column;
    memcpy(pDst, info.pixelData + packedOffset / rowBytes * info.rowPitch + column, count);
    pDst += count;
    packedOffset += count;
    size -= count;
  }
}

}
