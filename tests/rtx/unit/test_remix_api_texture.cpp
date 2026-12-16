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

#include <cmath>
#include <cstdint>
#include <vector>

#include "../../test_utils.h"
#include "../../../src/dxvk/dxvk_image.h"
#include "../../../src/util/util_pack.h"
#include "../../../src/util/util_remix_api_texture.h"

namespace dxvk {

  Logger Logger::s_instance("test_remix_api_texture.log");

  namespace {

    void require(bool condition, const char* pMessage) {
      if (!condition) {
        throw DxvkError(pMessage);
      }
    }

    remixapi_TextureFromMemoryInfo makeInfo(uint32_t width, uint32_t height, remixapi_ImageFormat format, remixapi_TexturePurpose purpose) {
      remixapi_TextureFromMemoryInfo info = {};
      {
        info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_FROM_MEMORY_INFO;
        info.hash = 1;
        info.width = width;
        info.height = height;
        info.format = format;
        info.purpose = purpose;
      }
      return info;
    }

    // Mirrors unsignedOctahedralToHemisphereDirection in packing.slangh, which the material shaders use to decode normal maps.
    Vector3 decodeNormal(const Vector2& p) {
      const float sx = p.x * 2.0f - 1.0f;
      const float sy = p.y * 2.0f - 1.0f;
      const float x = (sx + sy) * 0.5f;
      const float y = (sx - sy) * 0.5f;
      return normalize(Vector3(x, y, 1.0f - std::abs(x) - std::abs(y)));
    }

  }

  void testPixelDataSize() {
    using remixapi_texture::pixelDataSize;

    remixapi_TextureFromMemoryInfo info = makeInfo(4, 2, REMIXAPI_IMAGE_FORMAT_RGBA16_SFLOAT, REMIXAPI_TEXTURE_PURPOSE_COLOR);
    require(pixelDataSize(info) == 4 * 2 * 8, "rows are tightly packed");

    info.hash = 0;
    require(pixelDataSize(info) == 0, "a zero hash is rejected");

    info = makeInfo(4, 2, REMIXAPI_IMAGE_FORMAT_RGBA8_UNORM, REMIXAPI_TEXTURE_PURPOSE_COLOR);
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    require(pixelDataSize(info) == 0, "a wrong sType is rejected");

    info = makeInfo(0, 2, REMIXAPI_IMAGE_FORMAT_RGBA8_UNORM, REMIXAPI_TEXTURE_PURPOSE_COLOR);
    require(pixelDataSize(info) == 0, "a zero width is rejected");

    info = makeInfo(4, 2, REMIXAPI_IMAGE_FORMAT_UNDEFINED, REMIXAPI_TEXTURE_PURPOSE_COLOR);
    require(pixelDataSize(info) == 0, "an undefined format is rejected");

    info = makeInfo(4, 2, static_cast<remixapi_ImageFormat>(REMIXAPI_IMAGE_FORMAT_RGBA32_SFLOAT + 1), REMIXAPI_TEXTURE_PURPOSE_COLOR);
    require(pixelDataSize(info) == 0, "an unknown format is rejected");

    info = makeInfo(4, 2, REMIXAPI_IMAGE_FORMAT_RGBA8_UNORM, static_cast<remixapi_TexturePurpose>(REMIXAPI_TEXTURE_PURPOSE_HEIGHTMAP + 1));
    require(pixelDataSize(info) == 0, "an unknown purpose is rejected");

    info = makeInfo(4, 2, REMIXAPI_IMAGE_FORMAT_BGRA8_UNORM, REMIXAPI_TEXTURE_PURPOSE_NORMAL_DX);
    require(pixelDataSize(info) == 0, "a converted normal map must be RGBA8");

    info = makeInfo(4, 2, REMIXAPI_IMAGE_FORMAT_RGBA8_SRGB, REMIXAPI_TEXTURE_PURPOSE_NORMAL_OGL);
    require(pixelDataSize(info) == 4 * 2 * 4, "an RGBA8 normal map is accepted");

    info = makeInfo(4, 2, REMIXAPI_IMAGE_FORMAT_R8_UNORM, REMIXAPI_TEXTURE_PURPOSE_NORMAL_OTH);
    require(pixelDataSize(info) == 0, "an octahedral normal map in R8 is rejected");

    info = makeInfo(4, 2, REMIXAPI_IMAGE_FORMAT_R32_SFLOAT, REMIXAPI_TEXTURE_PURPOSE_NORMAL_OTH);
    require(pixelDataSize(info) == 0, "an octahedral normal map in R32 is rejected");

    info = makeInfo(4, 2, REMIXAPI_IMAGE_FORMAT_RG8_UNORM, REMIXAPI_TEXTURE_PURPOSE_NORMAL_OTH);
    require(pixelDataSize(info) == 4 * 2 * 2, "an octahedral normal map in RG8 is accepted");

    info = makeInfo(UINT32_MAX, UINT32_MAX, REMIXAPI_IMAGE_FORMAT_RGBA32_SFLOAT, REMIXAPI_TEXTURE_PURPOSE_DATA);
    require(pixelDataSize(info) == 0, "a size that overflows is rejected");

    info = makeInfo(4, 2, REMIXAPI_IMAGE_FORMAT_RGBA8_UNORM, REMIXAPI_TEXTURE_PURPOSE_COLOR);
    info.rowPitch = 4 * 4 - 1;
    require(pixelDataSize(info) == 0, "a pitch smaller than a row is rejected");

    info.rowPitch = 4 * 4;
    require(pixelDataSize(info) == 4 * 2 * 4, "a pitch of one row is accepted");

    info.rowPitch = 4 * 4 + 3;
    require(pixelDataSize(info) == 4 * 2 * 4, "a padded pitch returns the packed size");
  }

  void testCopyPackedPixels() {
    // Three rows of three RG8 pixels, each followed by one byte of padding.
    remixapi_TextureFromMemoryInfo info = makeInfo(3, 3, REMIXAPI_IMAGE_FORMAT_RG8_UNORM, REMIXAPI_TEXTURE_PURPOSE_COLOR);
    info.rowPitch = 7;
    std::vector<uint8_t> source(7 * 3, 0xFF);
    for (uint32_t i = 0; i < 18; i++) {
      source[i / 6 * 7 + i % 6] = static_cast<uint8_t>(i);
    }
    info.pixelData = source.data();
    require(remixapi_texture::pixelDataSize(info) == 18, "the packed size has no padding");

    // A range that starts and ends inside rows copies only their pixels.
    std::vector<uint8_t> packed(18, 0xEE);
    remixapi_texture::copyPackedPixels(info, 0, 4, packed.data());
    remixapi_texture::copyPackedPixels(info, 4, 14, packed.data() + 4);
    for (uint32_t i = 0; i < 18; i++) {
      require(packed[i] == i, "padded rows are packed");
    }

    info.rowPitch = 0;
    info.pixelData = packed.data();
    std::vector<uint8_t> copy(18);
    remixapi_texture::copyPackedPixels(info, 0, 18, copy.data());
    require(copy == packed, "rows without padding are copied as they are");
  }

  void testPatchBatch() {
    using remixapi_texture::validateBatch;

    const uint8_t pixels[] = { 1, 2, 0xff, 3, 4 };
    remixapi_TexturePatch patch = { 2, 3, 2, 2, pixels, 3, REMIXAPI_IMAGE_FORMAT_R8_UNORM };
    const auto handle = reinterpret_cast<remixapi_TextureHandle>(uintptr_t(1));
    remixapi_TextureBatchEntry entries[] = { { handle, 1, &patch }, { handle, 1, &patch } };
    remixapi_TexturePatchInfo info = { REMIXAPI_STRUCT_TYPE_TEXTURE_PATCH_INFO, nullptr, 2, entries };
    require(validateBatch(&info), "a handle can appear in several entries");
    uint8_t packed[3] = {};
    remixapi_texture::copyPackedPixels(patch, 1, sizeof(packed), packed);
    require(packed[0] == 2 && packed[1] == 3 && packed[2] == 4, "a patch part crosses padding");

    info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_FROM_MEMORY_INFO;
    require(!validateBatch(&info), "a patch batch needs its own type");
    info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_PATCH_INFO;
    entries[1].handle = nullptr;
    require(!validateBatch(&info), "an invalid last entry rejects the batch");
    entries[1].handle = handle;
    entries[1].patchCount = 0;
    require(!validateBatch(&info), "an entry needs at least one patch");
    entries[1].patchCount = 1;
    patch.rowPitch = 0;
    require(validateBatch(&info), "a zero pitch means tightly packed");
    patch.rowPitch = 1;
    require(!validateBatch(&info), "a nonzero pitch must hold a row");
    patch.rowPitch = 0;
    patch.dstX = UINT32_MAX;
    require(!validateBatch(&info), "the destination must not wrap");
    patch.dstX = 0;
    patch.pixelData = nullptr;
    require(!validateBatch(&info), "a patch needs pixels");
    patch.pixelData = pixels;
    patch.format = static_cast<remixapi_ImageFormat>(REMIXAPI_IMAGE_FORMAT_RGBA32_SFLOAT + 1);
    require(!validateBatch(&info), "a patch needs a known format");
    patch = { 0, 0, INT32_MAX, INT32_MAX, pixels, 0, REMIXAPI_IMAGE_FORMAT_RGBA32_SFLOAT };
    require(!validateBatch(&info), "the packed patch size must not overflow");
  }

  void testOpacityMicromapUpdates() {
    OpacityMicromapSource unused;
    require(!unused.markPatched(), "patching an unused image leaves geometry alone");
    require(unused.isPatched(), "an image patched before its first bake is ineligible");

    OpacityMicromapSource bound;
    bound.markBound();
    bound.markBound();
    require(!bound.isPatched(), "unchanged images can share a micromap");
    require(bound.markPatched(), "the first patch must invalidate existing bindings");
    require(bound.isPatched(), "an old micromap cannot be rebound after an update");
    require(!bound.markPatched(), "later patches need no further geometry refresh");
  }

  void testNormalEncoding() {
    const Vector3 normals[] = {
      Vector3(0.0f, 0.0f, 1.0f),
      Vector3(1.0f, 0.0f, 1.0f),
      Vector3(-1.0f, 0.0f, 1.0f),
      Vector3(0.0f, 1.0f, 1.0f),
      Vector3(0.0f, -1.0f, 1.0f),
      Vector3(-0.3f, 0.8f, 0.5f),
      Vector3(1.0f, 1.0f, 0.1f),
      Vector3(1.0f, 0.0f, 0.0f),
    };
    for (const Vector3& normal : normals) {
      const Vector3 direction = normalize(normal);
      const Vector2 encoded = hemisphereDirectionToUnsignedOctahedral(direction);
      require(dot(decodeNormal(encoded), direction) > 0.99999f, "a normal keeps its direction through the encoding");

      // The runtime stores the encoding in RG8.
      const Vector2 stored(packUnorm<8, uint8_t>(encoded.x) / 255.0f, packUnorm<8, uint8_t>(encoded.y) / 255.0f);
      require(dot(decodeNormal(stored), direction) > 0.999f, "a normal keeps its direction in RG8");
    }

    // The RGBA8 texel (0, 111, 127) decodes to this normal.
    // Dividing x and y by the sum before adding them would round its u just below 0.
    const Vector2 edge = hemisphereDirectionToUnsignedOctahedral(Vector3(-1.0f, 111.0f / 255.0f * 2.0f - 1.0f, 127.0f / 255.0f * 2.0f - 1.0f));
    require(edge.x >= 0.0f && edge.x <= 1.0f && edge.y >= 0.0f && edge.y <= 1.0f, "an encoded normal stays in [0, 1]");

    const Vector3 below = normalize(Vector3(1.0f, 0.0f, -1.0f));
    require(dot(decodeNormal(hemisphereDirectionToUnsignedOctahedral(below)), Vector3(1.0f, 0.0f, 0.0f)) > 0.99999f, "a normal below the surface lies on the horizon");
  }

}

int main() {
  try {
    dxvk::testPixelDataSize();
    dxvk::testCopyPackedPixels();
    dxvk::testPatchBatch();
    dxvk::testOpacityMicromapUpdates();
    dxvk::testNormalEncoding();
  } catch (const dxvk::DxvkError& error) {
    std::cerr << "TEST FAILED: " << error.message() << std::endl;
    return -1;
  } catch (const std::exception& error) {
    std::cerr << "TEST FAILED with exception: " << error.what() << std::endl;
    return -1;
  }

  std::cout << "All Remix API texture tests passed." << std::endl;
  return 0;
}
