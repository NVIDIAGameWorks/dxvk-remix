/*
* Copyright (c) 2024, NVIDIA CORPORATION. All rights reserved.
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

#include "log/log.h"

#include <string>
#include <filesystem>
#include <cassert>
#include <array>
#include <optional>
#include <fstream>

namespace version {
  static constexpr uint64_t fileSysV = 1;
}

namespace dxvk::util {

bool createDirectories(const std::filesystem::path& path);
std::optional<std::ofstream> createDirectoriesAndOpenFile(const std::filesystem::path& filePath);

// Checks that a new file in the folder accepts data.
bool isDirWritable(const std::filesystem::path& dir);

class RtxFileSys {
public:
  enum Id {
    Mods,
    Captures,
    Logs,
    Remix,
    kNumIds
  };
private:
  using fspath = std::filesystem::path;
  template<typename... PathParts>
  static inline fspath join(PathParts... pathParts) {
    return std::filesystem::absolute((fspath(pathParts) / ...));
  }
  struct PathSpec {
    Id id;
    fspath defaultRelPath;
    std::string env;
  };
  // EDIT RTX FILESYSTEM PATHS HERE
  static inline const std::array<PathSpec,kNumIds> s_pathSpecs = {
    PathSpec{ Mods,     join(".", "rtx-remix", "mods"),     "DEFAULT_MODS_DIR"  },
    PathSpec{ Captures, join(".", "rtx-remix", "captures"), "DXVK_CAPTURE_PATH" },
    PathSpec{ Logs,     join(".", "rtx-remix", "logs"),     "DXVK_LOG_PATH"     },
    PathSpec{ Remix,    join(".", "rtx-remix"), "" }
  };

  static bool s_bInit;
  static fspath s_rootPath;
  using PathArray = std::array<fspath, kNumIds>;
  static PathArray s_paths;

  static void lazyInit();

public:
  static void init(const std::string rootPath);
  static bool isInitialized() {
    return s_bInit;
  }
  static inline const fspath& rootPath() {
    if (!isInitialized()) {
      lazyInit();
    }
    return s_rootPath;
  }
  static inline const fspath path(const Id id) {
    if (!isInitialized()) {
      lazyInit();
    }
    return s_paths[id];
  }
  static void print();
};

}
