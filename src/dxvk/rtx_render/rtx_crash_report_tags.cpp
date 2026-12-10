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
#include <mutex>
#include <set>
#include <string>

#include "rtx_crash_report_tags.h"

#include "../../util/log/log.h"
#include "../../util/util_env.h"
#include "../../util/util_sentry.h"
#include "../../util/util_sentry_tags.h"
#include "../../util/util_string.h"

namespace dxvk {

  void CrashReportTags::onChange(DxvkDevice*) {
    // Sentry tags apply to the global scope, so the keys set here are tracked to remove the ones a later value drops.
    static std::mutex s_mutex;
    static std::set<std::string> s_appliedKeys;
    std::lock_guard<std::mutex> lock(s_mutex);

    // The getter returns a reference to the resolved string, so it is copied while the option update mutex is held.
    std::string value;
    {
      std::lock_guard<std::mutex> optionLock(RtxOptionImpl::getUpdateMutex());
      value = sentryTagsObject().getValueNoLock();
    }

    const sentry::IntegrationTags parsed = sentry::parseIntegrationTags(value);
    for (const std::string& error : parsed.errors) {
      Logger::warn(str::format("rtx.crashReporting.sentryTags: skipped an entry because ", error, "."));
    }

    std::set<std::string> appliedKeys;
    for (const auto& [key, value] : parsed.tags) {
      sentry::setTag(key, value);
      appliedKeys.insert(key);
    }
    if (appliedKeys.count("game") == 0) {
      sentry::setTag("game", env::getExeName());
    }
    for (const std::string& key : s_appliedKeys) {
      if (key != "game" && appliedKeys.count(key) == 0) {
        sentry::removeTag(key);
      }
    }
    s_appliedKeys = std::move(appliedKeys);
  }

}
