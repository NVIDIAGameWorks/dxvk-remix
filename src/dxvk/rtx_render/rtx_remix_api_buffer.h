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
#include <cstring>
#include <string_view>

#include <remix/remix_c.h>

namespace dxvk {

  // Copies text and its terminator into a buffer the API caller supplies, and sets *inoutSize
  // to the size the text needs, including the terminator.
  // Returns SUCCESS without copying when out is null, so the caller can query the size.
  // Returns BUFFER_TOO_SMALL without writing to out when *inoutSize was smaller than that size.
  inline remixapi_ErrorCode copyTextToBuffer(std::string_view text, char* out, uint32_t* inoutSize) {
    if (text.size() >= UINT32_MAX) {
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    }
    const uint32_t capacity = out ? *inoutSize : 0;
    const uint32_t requiredSize = static_cast<uint32_t>(text.size() + 1);
    *inoutSize = requiredSize;
    if (out == nullptr) {
      return REMIXAPI_ERROR_CODE_SUCCESS;
    }
    if (capacity < requiredSize) {
      return REMIXAPI_ERROR_CODE_BUFFER_TOO_SMALL;
    }
    std::memcpy(out, text.data(), text.size());
    out[text.size()] = '\0';
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

}  // namespace dxvk
