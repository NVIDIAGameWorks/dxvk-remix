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

#if defined(RTX_USE_PACKAGED_SHADERS)

#include "../spirv/spirv_code_buffer.h"
#include "rtx_asset_package.h"
#include "rtx_option.h"
#include "../../util/util_file_view.h"

namespace dxvk {

  class ShaderPackage {
  public:
    ShaderPackage() = default;
    ~ShaderPackage();

    ShaderPackage(const ShaderPackage&) = delete;
    ShaderPackage& operator=(const ShaderPackage&) = delete;

    bool init();

    SpirvCodeBuffer getSpirvCode(const char* name) const;

  private:
    std::filesystem::path findShaderPackage(const char* name);
    bool loadShaderPackage(const char* name);

    bool isChecksumValid(const uint8_t* pData, size_t size) const;
    bool findEmbeddedPackage(const char* name, const uint8_t*& pData, size_t& size);
    void releaseResourceModule();

    // Resource-only module that holds the embedded package, if it was not found in the current module.
    // Uncompressed package data points into it, so it stays loaded until destruction or until the data is copied.
    void* m_pResourceModule = nullptr;

    // Package file view, used directly when the package is not compressed.
    util::FileView m_packageFileView;
    // Decompressed package data, used when the package is compressed.
    std::vector<uint8_t> m_packageData;
    Rc<AssetPackage> m_shaderPackage;
    dxvk::mutex m_shaderPackageLock;

    RTX_OPTION_ENV("rtx.shaderPackage", bool, noChecksum, false,
                   "RTX_SHADER_PACK_NO_CHECKSUM", "Disable shader package checksum check.");
    RTX_OPTION_ENV("rtx.shaderPackage", std::string, path, "",
                   "RTX_SHADER_PACK_PATH", "Shader package path. The search order is: Remix runtime folder, rtx-remix folder, this path.");

    bool m_initialized = false;
  };

}

#endif
