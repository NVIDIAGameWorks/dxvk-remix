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

#include <cstdint>
#include <iostream>

#include "../../test_utils.h"
#include "../../../src/dxvk/rtx_render/rtx_asset_replacer.h"

namespace dxvk {

  Logger Logger::s_instance("test_external_texture_refcount.log");

  namespace {

    void require(bool condition, const char* pMessage) {
      if (!condition) {
        throw DxvkError(pMessage);
      }
    }

    // Returns a texture that is valid without a GPU. Its key tells it apart.
    TextureRef makeTexture(size_t key) {
      Rc<ManagedTexture> managedTexture = new ManagedTexture();
      managedTexture->m_uniqueKey = key;
      return TextureRef(managedTexture);
    }

    size_t keyOf(const AssetReplacer& assets, remixapi_TextureHandle handle) {
      const TextureRef texture = assets.accessExternalTexture(handle);
      return texture.isValid() ? texture.getUniqueKey() : 0;
    }

    void testReferenceCount() {
      AssetReplacer assets;
      const auto handle = reinterpret_cast<remixapi_TextureHandle>(static_cast<uintptr_t>(7));

      assets.registerExternalTexture(handle, makeTexture(1));
      assets.registerExternalTexture(handle, makeTexture(2));
      require(keyOf(assets, handle) == 2, "A second create must replace the texture under the handle.");

      assets.destroyExternalTexture(handle);
      require(keyOf(assets, handle) == 2, "The texture must stay while a create is not destroyed.");

      // A failed reload counts a reference and keeps the texture.
      assets.registerExternalTexture(handle, {});
      assets.destroyExternalTexture(handle);
      require(keyOf(assets, handle) == 2, "A failed reload must keep the texture.");

      assets.destroyExternalTexture(handle);
      require(keyOf(assets, handle) == 0, "The last destroy must remove the texture.");

      assets.destroyExternalTexture(handle);

      // A failed first create counts a reference, so a later successful create of the repaired file counts two.
      assets.registerExternalTexture(handle, {});
      assets.registerExternalTexture(handle, makeTexture(3));
      assets.destroyExternalTexture(handle);
      require(keyOf(assets, handle) == 3, "The repaired texture must stay while its create is not destroyed.");
      assets.destroyExternalTexture(handle);
      require(keyOf(assets, handle) == 0, "The last destroy must remove the repaired texture.");
    }

    void testPurpose() {
      AssetReplacer assets;
      const auto handle = reinterpret_cast<remixapi_TextureHandle>(static_cast<uintptr_t>(9));
      constexpr auto kHeightmap = REMIXAPI_TEXTURE_PURPOSE_HEIGHTMAP;

      assets.registerExternalTexture(handle, makeTexture(1), kHeightmap);
      require(assets.accessExternalTexturePurpose(handle) == kHeightmap, "A texture from memory must keep its purpose.");

      assets.registerExternalTexture(handle, {});
      require(assets.accessExternalTexturePurpose(handle) == kHeightmap,
              "A failed load must keep the purpose of the texture it keeps.");

      assets.registerExternalTexture(handle, makeTexture(2));
      require(!assets.accessExternalTexturePurpose(handle).has_value(), "A file texture under the same handle must have no purpose.");

      assets.registerExternalTexture(handle, makeTexture(3), REMIXAPI_TEXTURE_PURPOSE_COLOR);
      for (int i = 0; i < 3; ++i) {
        assets.destroyExternalTexture(handle);
      }
      require(assets.accessExternalTexturePurpose(handle) == REMIXAPI_TEXTURE_PURPOSE_COLOR, "The last reference retains the new purpose.");
      assets.destroyExternalTexture(handle);
      require(!assets.accessExternalTexturePurpose(handle).has_value(), "The last destroy must remove the purpose.");
    }
  }
}

int main() {
  try {
    dxvk::testReferenceCount();
    dxvk::testPurpose();
  } catch (const dxvk::DxvkError& error) {
    std::cerr << "TEST FAILED: " << error.message() << std::endl;
    return -1;
  }

  std::cout << "All external texture reference count tests passed." << std::endl;
  return 0;
}
