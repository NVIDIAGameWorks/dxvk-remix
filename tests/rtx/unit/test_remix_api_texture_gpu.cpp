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

#include <algorithm>
#include <array>
#include <cstdio>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

#include <remix/remix_c.h>

#include "../../../src/d3d9/d3d9_device.h"
#include "dxvk_context.h"
#include "dxvk_util.h"
#include "rtx_render/rtx_asset_replacer.h"
#include "rtx_render/rtx_scene_manager.h"

namespace dxvk {
  Logger Logger::s_instance("test_remix_api_texture_gpu.log");
}

namespace {
  using namespace dxvk;

  remixapi_Interface g_api = {};
  constexpr uint32_t kSide = 5;
  constexpr uint32_t kLast = kSide - 1;
  constexpr auto kColor = REMIXAPI_IMAGE_FORMAT_RGBA8_UNORM;
  constexpr auto kHeight = REMIXAPI_IMAGE_FORMAT_R8_UNORM;

  void require(bool condition, const char* pMessage) {
    if (!condition) {
      throw std::runtime_error(pMessage);
    }
  }

  remixapi_TextureHandle create(const uint8_t* pPixels, remixapi_ImageFormat format, remixapi_TexturePurpose purpose,
                                remixapi_TextureFromMemoryFlags flags = 0) {
    static uint64_t nextHash = 1;
    const remixapi_TextureFromMemoryInfo info = {
      REMIXAPI_STRUCT_TYPE_TEXTURE_FROM_MEMORY_INFO, nullptr, nextHash++, pPixels, kSide, kSide, format, purpose, 0, flags
    };
    remixapi_TextureHandle handle = nullptr;
    require(g_api.CreateTextureFromMemory(&info, &handle) == REMIXAPI_ERROR_CODE_SUCCESS, "CreateTextureFromMemory failed");
    return handle;
  }

  // Wait for the API commands before accessing the registry and copying the images from another context.
  void waitForUploads(IDirect3DDevice9Ex* pDevice) {
    Com<IDirect3DQuery9> query;
    require(SUCCEEDED(pDevice->CreateQuery(D3DQUERYTYPE_EVENT, &query)), "CreateQuery failed");
    require(SUCCEEDED(query->Issue(D3DISSUE_END)), "Issue failed");
    HRESULT result;
    do {
      result = query->GetData(nullptr, 0, D3DGETDATA_FLUSH);
    } while (result == S_FALSE);
    require(result == S_OK, "GetData failed");
  }

  std::vector<uint8_t> readMip(const Rc<DxvkContext>& context, const Rc<DxvkImage>& image, uint32_t level) {
    const auto extent = image->mipLevelExtent(level);
    DxvkBufferCreateInfo info = {};
    info.size = extent.width * extent.height * image->formatInfo()->elementSize;
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
    info.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
    const auto device = context->getDevice();
    const auto buffer = device->createBuffer(info, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                             DxvkMemoryStats::Category::RTXBuffer, "Remix API texture readback");
    context->copyImageToBuffer(buffer, 0, 0, 0, image, { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 }, {}, extent);
    context->emitMemoryBarrier(0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    context->flushCommandList();
    device->waitForIdle();
    const auto* pData = static_cast<const uint8_t*>(buffer->mapPtr(0));
    require(pData != nullptr, "Readback buffer is not mapped");
    return { pData, pData + info.size };
  }

  // Compare every texel, including the ones outside each patch, with a fresh full upload.
  void compare(const Rc<DxvkContext>& context, remixapi_TextureHandle patched, remixapi_TextureHandle reference,
               const char* pName, uint32_t levels = util::computeMipLevelCount({ kSide, kSide, 1 })) {
    auto& assets = context->getCommonObjects()->getSceneManager().getAssetReplacer();
    const auto actual = assets->accessExternalTexture(patched);
    const auto expected = assets->accessExternalTexture(reference);
    require(!actual.isImageEmpty() && !expected.isImageEmpty(), "Texture missing after upload");
    const auto& image = actual.getImageView()->image();
    const auto& full = expected.getImageView()->image();
    require(image->info().mipLevels == levels && full->info().mipLevels == levels, "Unexpected mip count");
    require((image->info().stages & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) != 0, "Memory texture barriers must cover fragment shader reads");
    for (uint32_t i = 0; i < levels; ++i) {
      const auto data = readMip(context, image, i);
      if (data != readMip(context, full, i)) {
        throw std::runtime_error(std::string(pName) + " differs from a full upload at mip " + std::to_string(i));
      }
      if (image->info().format == VK_FORMAT_R8_UNORM && i == levels - 1) {
        require(data[0] == 255, "Heightmap lost the maximum from the last texel");
      }
    }
  }

  void testUpdates(IDirect3DDevice9Ex* pDevice) {
    std::array<uint8_t, kSide * kSide * 4> color;
    std::array<uint8_t, kSide * kSide> height;
    std::iota(color.begin(), color.end(), uint8_t { 1 });
    std::iota(height.begin(), height.end(), uint8_t { 1 });
    const auto rgba = create(color.data(), kColor, REMIXAPI_TEXTURE_PURPOSE_COLOR);
    const auto single = create(color.data(), kColor, REMIXAPI_TEXTURE_PURPOSE_COLOR, REMIXAPI_TEXTURE_FROM_MEMORY_BIT_NO_MIPMAPS);
    const auto maxHeight = create(height.data(), kHeight, REMIXAPI_TEXTURE_PURPOSE_HEIGHTMAP);
    const auto oct = create(color.data(), kColor, REMIXAPI_TEXTURE_PURPOSE_NORMAL_OTH);
    const auto dx = create(color.data(), kColor, REMIXAPI_TEXTURE_PURPOSE_NORMAL_DX);
    const auto originalDx = create(color.data(), kColor, REMIXAPI_TEXTURE_PURPOSE_NORMAL_DX);
    const auto ogl = create(color.data(), kColor, REMIXAPI_TEXTURE_PURPOSE_NORMAL_OGL);
    const auto originalOgl = create(color.data(), kColor, REMIXAPI_TEXTURE_PURPOSE_NORMAL_OGL);

    std::array<uint8_t, 9> rows = { 90, 91, 92, 93, 0, 94, 95, 96, 97 };
    std::array<uint8_t, 4> last = { 255, 253, 251, 249 };
    remixapi_TexturePatch overlap[] = {
      { 0, 0, 1, 2, rows.data(), 5, kColor },
      { 0, 0, 1, 1, last.data(), 0, kColor }
    };
    const remixapi_TexturePatch colorCorner = { kLast, kLast, 1, 1, last.data(), 0, kColor };
    const remixapi_TexturePatch heightCorner = { kLast, kLast, 1, 1, last.data(), 0, kHeight };
    const remixapi_TexturePatch rejected[] = {
      { 2, 2, 1, 1, last.data(), 0, REMIXAPI_IMAGE_FORMAT_RG8_UNORM },
      { kSide, 0, 1, 1, last.data(), 0, kColor }
    };

    // Simulate a previously bound cutout without requiring micromap support on the test device.
    waitForUploads(pDevice);
    const auto device = static_cast<D3D9DeviceEx*>(pDevice)->GetDXVKDevice();
    auto& scene = device->getCommon()->getSceneManager();
    const auto texture = scene.getAssetReplacer()->accessExternalTexture(rgba);
    require(!texture.isImageEmpty(), "Missing opacity texture");
    auto& source = texture.getImageView()->image()->getOpacityMicromapSource();
    source.markBound();
    const auto generation = scene.getInstanceManager().getSceneGeneration();
    const remixapi_TextureBatchEntry invalid = { rgba, std::size(rejected), rejected };
    const remixapi_TexturePatchInfo invalidInfo = { REMIXAPI_STRUCT_TYPE_TEXTURE_PATCH_INFO, nullptr, 1, &invalid };
    require(g_api.UpdateTextureFromMemory(&invalidInfo) == REMIXAPI_ERROR_CODE_SUCCESS, "Failed to submit incompatible patches");
    waitForUploads(pDevice);
    require(!source.isPatched() && scene.getInstanceManager().getSceneGeneration() == generation, "Skipped patches invalidated geometry");

    const remixapi_TextureBatchEntry entries[] = {
      { rgba, std::size(overlap), overlap },
      { single, 1, &colorCorner },
      { oct, 1, &colorCorner },
      { maxHeight, 1, &heightCorner },
      { dx, 1, rejected },
      { ogl, 1, rejected },
      invalid,
      { rgba, 1, &colorCorner }
    };
    const remixapi_TexturePatchInfo info = { REMIXAPI_STRUCT_TYPE_TEXTURE_PATCH_INFO, nullptr, std::size(entries), entries };
    require(g_api.UpdateTextureFromMemory(nullptr) == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "Accepted null patch info");
    overlap[0].rowPitch = 3;
    require(g_api.UpdateTextureFromMemory(&info) == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "Accepted a truncated row");
    overlap[0].rowPitch = 5;
    require(g_api.UpdateTextureFromMemory(&info) == REMIXAPI_ERROR_CODE_SUCCESS, "Batch update failed");

    // The corner contributes to mip 1 even though 5 / 2 truncates to 2.
    height.back() = last[0];
    std::copy(last.begin(), last.end(), color.end() - last.size());
    const auto fullOct = create(color.data(), kColor, REMIXAPI_TEXTURE_PURPOSE_NORMAL_OTH);
    const auto fullSingle = create(color.data(), kColor, REMIXAPI_TEXTURE_PURPOSE_COLOR, REMIXAPI_TEXTURE_FROM_MEMORY_BIT_NO_MIPMAPS);
    std::copy(last.begin(), last.end(), color.begin());
    std::copy_n(rows.begin() + 5, 4, color.begin() + kSide * 4);
    const auto fullColor = create(color.data(), kColor, REMIXAPI_TEXTURE_PURPOSE_COLOR);
    const auto fullHeight = create(height.data(), kHeight, REMIXAPI_TEXTURE_PURPOSE_HEIGHTMAP);
    rows.fill(0);
    last.fill(0);

    waitForUploads(pDevice);
    require(source.isPatched() && scene.getInstanceManager().getSceneGeneration() == generation + 1, "Repeated updates must invalidate the old binding once");
    const auto context = device->createContext();
    context->beginRecording(device->createCommandList());
    compare(context, rgba, fullColor, "RGBA8");
    compare(context, maxHeight, fullHeight, "HEIGHTMAP");
    compare(context, single, fullSingle, "NO_MIPMAPS", 1);
    compare(context, oct, fullOct, "NORMAL_OTH");
    compare(context, dx, originalDx, "NORMAL_DX");
    compare(context, ogl, originalOgl, "NORMAL_OGL");
    for (const auto handle : { rgba, single, maxHeight, oct, fullOct, dx, ogl, originalDx, originalOgl, fullSingle, fullColor, fullHeight }) {
      require(g_api.DestroyTexture(handle) == REMIXAPI_ERROR_CODE_SUCCESS, "DestroyTexture failed");
    }
  }
}

int main() {
  const HWND window = CreateWindowW(L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  int result = -1;
  try {
    require(window != nullptr, "Could not create a hidden window");
    remixapi_InitializeLibraryInfo init = {};
    init.sType = REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO;
    init.version = REMIXAPI_VERSION_MAKE(REMIXAPI_VERSION_MAJOR, REMIXAPI_VERSION_MINOR, REMIXAPI_VERSION_PATCH);
    require(remixapi_InitializeLibrary(&init, &g_api) == REMIXAPI_ERROR_CODE_SUCCESS, "InitializeLibrary failed");
    require(g_api.UpdateTextureFromMemory != nullptr, "UpdateTextureFromMemory missing");
    IDirect3D9Ex* pD3D = nullptr;
    require(g_api.dxvk_CreateD3D9(false, &pD3D) == REMIXAPI_ERROR_CODE_SUCCESS, "dxvk_CreateD3D9 failed");
    D3DPRESENT_PARAMETERS params = {};
    params.Windowed = TRUE;
    params.SwapEffect = D3DSWAPEFFECT_DISCARD;
    params.hDeviceWindow = window;
    IDirect3DDevice9Ex* pDevice = nullptr;
    require(SUCCEEDED(pD3D->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING,
                                         &params, nullptr, &pDevice)), "CreateDeviceEx failed");
    require(g_api.dxvk_RegisterD3D9Device(pDevice) == REMIXAPI_ERROR_CODE_SUCCESS, "dxvk_RegisterD3D9Device failed");
    testUpdates(pDevice);
    std::puts("Remix API texture GPU tests passed.");
    result = 0;
  } catch (const dxvk::DxvkError& error) {
    std::fprintf(stderr, "FAILED: %s\n", error.message().c_str());
  } catch (const std::exception& error) {
    std::fprintf(stderr, "FAILED: %s\n", error.what());
  }
  if (g_api.Shutdown) {
    g_api.Shutdown();
  }
  DestroyWindow(window);
  return result;
}
