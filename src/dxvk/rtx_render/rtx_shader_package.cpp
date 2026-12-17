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

#if defined(RTX_USE_PACKAGED_SHADERS)

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

#include <windows.h>

#define LZMA_API_STATIC
#include <lzma.h>

#include "rtx_shader_package.h"
#include "../util/util_env.h"
#include "../util/util_filesys.h"
#include "../util/util_file_view.h"
#include <rtx_shaders.h>

// Enable to embed shader names into the SPIR-V code 
// so that the shader dumps can be easily identified.
#define SPIRV_EMBED_NAME (false)

namespace dxvk {

  static constexpr size_t kPlaneCount = sizeof(uint32_t);

  static bool decompressLzma(const uint8_t* pCompressed, size_t compressedSize, std::vector<uint8_t>& data) {
    lzma_stream stream = LZMA_STREAM_INIT;
    if (lzma_stream_decoder(&stream, UINT64_MAX, 0) != LZMA_OK) {
      Logger::err("Unable to initialize the LZMA decoder");
      return false;
    }

    if (data.empty()) {
      data.resize(std::max<size_t>(compressedSize * 4, 4096));
    }

    stream.next_in = pCompressed;
    stream.avail_in = compressedSize;
    stream.next_out = data.data();
    stream.avail_out = data.size();

    lzma_ret ret;
    while ((ret = lzma_code(&stream, LZMA_FINISH)) == LZMA_OK) {
      if (stream.avail_out == 0) {
      const size_t used = data.size();
        data.resize(used * 2);
        stream.next_out = data.data() + used;
        stream.avail_out = data.size() - used;
      }
    }

    data.resize(stream.total_out);
    lzma_end(&stream);

    if (ret != LZMA_STREAM_END) {
      Logger::err(str::format("LZMA decompression failed (error ", static_cast<int>(ret), ")"));
      return false;
    }

    return true;
  }

  // Reads the package resource from the module.
  // Returns false when the module has no such resource.
  static bool readPackageResource(HMODULE hModule, const char* resourceName,
                                  const uint8_t*& pData, size_t& size) {
    HRSRC hResource = FindResourceA(hModule, resourceName, RT_RCDATA);
    if (hResource == nullptr) {
      return false;
    }

    HGLOBAL hGlobal = LoadResource(hModule, hResource);
    if (hGlobal == nullptr) {
      return false;
    }

    const void* pResource = LockResource(hGlobal);
    const DWORD resourceSize = SizeofResource(hModule, hResource);
    if (pResource == nullptr || resourceSize == 0) {
      return false;
    }

    pData = static_cast<const uint8_t*>(pResource);
    size = resourceSize;
    return true;
  }

  // Returns d3d9*.dll files in the directory, sorted by name.
  static std::vector<std::filesystem::path> listD3d9Dlls(const std::filesystem::path& directory) {
    std::vector<std::filesystem::path> dlls;

    std::error_code ec;
    for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
      std::string fileName = it->path().filename().string();
      std::transform(fileName.begin(), fileName.end(), fileName.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

      if (fileName.find("d3d9") == 0 && fileName.compare(fileName.size() - 4, 4, ".dll") == 0) {
        dlls.push_back(it->path());
      }
    }

    std::sort(dlls.begin(), dlls.end());
    return dlls;
  }

  void ShaderPackage::releaseResourceModule() {
    if (m_pResourceModule != nullptr) {
      FreeLibrary(static_cast<HMODULE>(m_pResourceModule));
      m_pResourceModule = nullptr;
    }
  }

  // Returns true when the checksum matches the built package, or when the check is disabled.
  bool ShaderPackage::isChecksumValid(const uint8_t* pData, size_t size) const {
    return noChecksum() || lzma_crc32(pData, size, 0) == kShaderPackageCrc32;
  }

  // Finds and loads embedded shader package and gets its address and size.
  // Returns false on failures or when the module has no such resource.
  // On non-x64 platforms attempts to search in the d3d9*.dll files next to the module and in the parent .trex folder.
  // Every Remix build uses the same resource name, so candidates whose checksum does not match are skipped.
  // The resource is named after the uppercased package file name, as declared in rtx_shaders.rc.in.
  bool ShaderPackage::findEmbeddedPackage(const char* name, const uint8_t*& pData, size_t& size) {
    HMODULE hModule = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&readPackageResource), &hModule)
        && readPackageResource(hModule, name, pData, size)) {
      if (isChecksumValid(pData, size)) {
        return true;
      }

      Logger::warn("Embedded shader package in the current module is corrupted.");
      pData = nullptr;
      size = 0;
    }

#if !defined(_M_X64) || defined(_M_ARM64EC)
    const std::filesystem::path moduleDirectory = env::getDllDirectory();
    const std::filesystem::path searchDirectories[] = {
      moduleDirectory,
      moduleDirectory.parent_path() / ".trex"
    };

    for (const auto& directory : searchDirectories) {
      for (const auto& dllPath : listD3d9Dlls(directory)) {
        HMODULE hDll = LoadLibraryExW(dllPath.c_str(), nullptr,
                                      LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
        if (hDll == nullptr) {
          continue;
        }

        if (readPackageResource(hDll, name, pData, size)) {
          if (isChecksumValid(pData, size)) {
            Logger::info(str::format("Embedded shader package was found in ", dllPath.string()));
            m_pResourceModule = hDll;
            return true;
          }

          Logger::warn(str::format("Skipping the embedded shader package in ",
                                   dllPath.string(), " due to a checksum mismatch."));
          pData = nullptr;
          size = 0;
        }

        FreeLibrary(hDll);
      }
    }
#endif

    return false;
  }

  std::filesystem::path ShaderPackage::findShaderPackage(const char* name) {
    const std::string paths[] = {
      env::getDllDirectory(),
      util::RtxFileSys::path(util::RtxFileSys::Remix).string(),
      path()
    };

    for (const auto& path : paths) {
      if (path.empty()) {
        continue;
      }

      auto rootPath = std::filesystem::path(path);
      auto packagePath = rootPath / name;

      std::error_code ec;
      if (std::filesystem::exists(packagePath, ec)) {
        return packagePath;
      }

      Logger::info(str::format("Shader package was not found at ", packagePath.string()));

#ifndef _M_X64
      // now try the x64 parent path
      packagePath = rootPath.parent_path() / ".trex" / name;

      if (std::filesystem::exists(packagePath, ec)) {
        return packagePath;
      }

      Logger::info(str::format("Shader package was not found at ", packagePath.string()));
#endif
    }

    Logger::err(str::format("Fatal: shader package ", name, " was not found"));

    return "";
  }

  bool ShaderPackage::loadShaderPackage(const char* name) {
    if (m_shaderPackage != nullptr) {
      return true;
    }

    const uint8_t* pPackageData = nullptr;
    size_t packageSize = 0;
    std::string packageSource;

    if (findEmbeddedPackage(name, pPackageData, packageSize)) {
      packageSource = "the embedded resource";
    } else {
      Logger::info("Embedded shader package was not found, falling back to the package file.");
    }

    if (pPackageData == nullptr) {
      const auto packagePath = findShaderPackage(name);

      if (packagePath.empty()) {
        return false;
      }

      if (!m_packageFileView.open(packagePath.string())) {
        Logger::err(str::format("Fatal: unable to open the shader package ", packagePath.string()));
        return false;
      }

      pPackageData = m_packageFileView.data();
      packageSize = m_packageFileView.size();
      packageSource = packagePath.string();

      if (!isChecksumValid(pPackageData, packageSize)) {
        Logger::err(str::format("Fatal: shader package ", packageSource, " is corrupted."));
        m_packageFileView.close();
        return false;
      }
    }

    if (kShaderPackageSize != packageSize) {
      // The package was compressed
      std::vector<uint8_t> packageDataUncompressed(kShaderPackageSize);
      if (!decompressLzma(pPackageData, packageSize, packageDataUncompressed)) {
        m_packageFileView.close();
        releaseResourceModule();
        return false;
      }

      const size_t dwordCount = packageDataUncompressed.size() / kPlaneCount;
      m_packageData.resize(packageDataUncompressed.size());

      for (size_t i = 0; i < dwordCount; ++i) {
        for (size_t b = 0; b < kPlaneCount; ++b) {
          m_packageData[i * kPlaneCount + kPlaneCount - b - 1] = packageDataUncompressed[b * dwordCount + i];
        }
      }

      // The decompressed copy is used from now on.
      m_packageFileView.close();
      releaseResourceModule();
      pPackageData = m_packageData.data();
      packageSize = m_packageData.size();
    }

    Rc<AssetPackage> package = new AssetPackage(pPackageData, packageSize);

    if (!package->initialize()) {
      Logger::err(str::format("Fatal: unable to initialize the shader package from ", packageSource));
      m_packageFileView.close();
      m_packageData.clear();
      releaseResourceModule();
      return false;
    }

    m_shaderPackage = std::move(package);

    Logger::info(str::format("Shader package has been loaded from ", packageSource));

    return true;
  }

  ShaderPackage::~ShaderPackage() {
    m_shaderPackage = nullptr;
    releaseResourceModule();
  }

  bool ShaderPackage::init() {
    std::lock_guard lock(m_shaderPackageLock);

    if (m_initialized) {
      return m_shaderPackage != nullptr;
    }

    loadShaderPackage(kShaderPackageName);

    m_initialized = true;

    return m_shaderPackage != nullptr;
  }

  SpirvCodeBuffer ShaderPackage::getSpirvCode(const char* name) const {
    if (m_shaderPackage == nullptr) {
      return SpirvCodeBuffer();
    }

    const uint32_t assetIdx = m_shaderPackage->findAsset(std::string(name) + ".spv");
    const auto* assetDesc = m_shaderPackage->getAssetDesc(assetIdx);
    const auto* blobDesc = assetDesc != nullptr ? m_shaderPackage->getDataBlobDesc(assetDesc->baseBlobIdx) : nullptr;

    if (blobDesc == nullptr) {
      Logger::err(str::format("Fatal: shader ", name, " was not found in the shader package."));
      return SpirvCodeBuffer();
    }

    if (blobDesc->compression != 0 || blobDesc->size % sizeof(uint32_t) != 0) {
      Logger::err(str::format("Fatal: shader ", name, " is stored in an unsupported format in the shader package."));
      return SpirvCodeBuffer();
    }

#if SPIRV_EMBED_NAME
    const size_t tagSize = 2 + (strlen(name) + 1 + 3) / 4;
#else
    const size_t tagSize = 0;
#endif

    SpirvCodeBuffer code(blobDesc->size / sizeof(uint32_t) + tagSize);

    if (m_shaderPackage->readDataBlob(assetDesc->baseBlobIdx, code.data(), blobDesc->size) != blobDesc->size) {
      Logger::err(str::format("Fatal: unable to read shader ", name, " from the shader package."));
      return SpirvCodeBuffer();
    }

#if SPIRV_EMBED_NAME
    uint32_t* codeEnd = code.data() + blobDesc->size / sizeof(uint32_t);
    uint32_t opString = 0x7 + (tagSize << 16);
    memcpy(codeEnd, &opString, 4);
    memcpy(codeEnd + 1, code.data() + 3, 4);
    memcpy(codeEnd + 2, name, strlen(name) + 1);
    (*(code.data() + 3))++;
#endif

    return code;
  }

}

#endif
