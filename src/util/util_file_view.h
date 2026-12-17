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

#include <cstddef>
#include <cstdint>
#include <string>

namespace dxvk::util {

  // Maintains a read-only memory mapping of a whole file.
  // The mapping is released on close() or on destruction.
  class FileView {
  public:
    FileView() = default;
    ~FileView();

    FileView(const FileView&) = delete;
    FileView& operator=(const FileView&) = delete;

    FileView(FileView&& other) noexcept;
    FileView& operator=(FileView&& other) noexcept;

    // Maps the file.
    // Returns false and logs a warning on failure, leaving the view closed.
    // Any previously mapped file is released first.
    bool open(const std::string& filename);

    void close();

    bool isOpen() const { return m_pData != nullptr; }

    const uint8_t* data() const { return m_pData; }
    size_t size() const { return m_size; }

  private:
    void* m_hFile = nullptr;
    void* m_hMapping = nullptr;
    const uint8_t* m_pData = nullptr;
    size_t m_size = 0;
  };

}
