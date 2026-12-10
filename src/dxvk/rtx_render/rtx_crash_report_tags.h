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

#include "rtx_option.h"

namespace dxvk {

  class DxvkDevice;

  // Lets an integration identify itself in crash reports. See documentation/SentryCrashReporting.md.
  class CrashReportTags {
  private:
    // Sets the integration tags from the current option value, with the game tag defaulting to the executable name.
    // RtxOptions::Create() also runs it once for the initial value.
    static void onChange(DxvkDevice* device);

    RTX_OPTION_ARGS("rtx.crashReporting", std::string, sentryTags, "",
      "Extra tags reported in crash reports and usage tracking, written as key=value pairs separated by semicolons, such as game=my-game;version=1.0.\n"
      "Up to 8 tags. Keys are 1 to 32 characters from a-z, 0-9 and '_'. Values are 1 to 64 characters from A-Z, a-z, 0-9, '.', '_', '-' and '+'.\n"
      "The game tag replaces the executable name. Other keys the runtime sets are reserved. Rejected entries are skipped and logged.",
      args.flags = RtxOptionFlags::NoSave,
      args.onChangeCallback = &onChange);
  };

}
