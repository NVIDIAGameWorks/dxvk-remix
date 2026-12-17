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
#include "util_file_view.h"

#include "log/log.h"
#include "util_once.h"
#include "util_string.h"

#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace dxvk::util {

  FileView::~FileView() {
    close();
  }

  FileView::FileView(FileView&& other) noexcept
    : m_hFile(std::exchange(other.m_hFile, nullptr))
    , m_hMapping(std::exchange(other.m_hMapping, nullptr))
    , m_pData(std::exchange(other.m_pData, nullptr))
    , m_size(std::exchange(other.m_size, 0)) { }

  FileView& FileView::operator=(FileView&& other) noexcept {
    if (this != &other) {
      close();
      m_hFile = std::exchange(other.m_hFile, nullptr);
      m_hMapping = std::exchange(other.m_hMapping, nullptr);
      m_pData = std::exchange(other.m_pData, nullptr);
      m_size = std::exchange(other.m_size, 0);
    }
    return *this;
  }

  bool FileView::open(const std::string& filename) {
    close();

    // The share mode is FILE_SHARE_READ so that other CreateFile calls in this process
    // and in other processes can still open the file for reading.
    // See the table in https://learn.microsoft.com/en-us/windows/win32/fileio/creating-and-opening-files
    HANDLE hFile = CreateFileA(filename.c_str(),
                               GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
      ONCE(Logger::warn(str::format("CreateFile fail (error=", GetLastError(), "): ", filename)));
      return false;
    }

    LARGE_INTEGER fileSize = {};
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart <= 0) {
      ONCE(Logger::warn(str::format("Unable to get a size of the file or the file is empty (error=", GetLastError(), "): ", filename)));
      CloseHandle(hFile);
      return false;
    }

    HANDLE hMapping = CreateFileMappingA(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (hMapping == nullptr) {
      ONCE(Logger::warn(str::format("CreateFileMapping fail (error=", GetLastError(), "): ", filename)));
      CloseHandle(hFile);
      return false;
    }

    LPVOID pBaseAddress = MapViewOfFile(hMapping, FILE_MAP_READ, 0, 0, 0);
    if (pBaseAddress == nullptr) {
      ONCE(Logger::warn(str::format("MapViewOfFile fail (error=", GetLastError(), "): ", filename)));
      CloseHandle(hMapping);
      CloseHandle(hFile);
      return false;
    }

    m_hFile = hFile;
    m_hMapping = hMapping;
    m_pData = static_cast<const uint8_t*>(pBaseAddress);
    m_size = static_cast<size_t>(fileSize.QuadPart);

    return true;
  }

  void FileView::close() {
    if (m_pData != nullptr) {
      UnmapViewOfFile(m_pData);
    }
    if (m_hMapping != nullptr) {
      CloseHandle(m_hMapping);
    }
    if (m_hFile != nullptr) {
      CloseHandle(m_hFile);
    }
    m_hFile = nullptr;
    m_hMapping = nullptr;
    m_pData = nullptr;
    m_size = 0;
  }

}
