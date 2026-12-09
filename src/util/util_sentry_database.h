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

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <vector>
#include <windows.h>

// File operations on the Sentry database folder (.sentry-native). Nothing here uses the Sentry SDK, so unit tests can include this header.

namespace dxvk {
namespace sentry {

  // Removes the crash data in a Sentry database folder: the Crashpad reports and their attachments, the offline envelope cache, and the folder and
  // lock of every run that is not in use. The files that hold the identity and the consent (settings.dat, user-consent, installation_id) stay.
  //
  // What a session that is running needs stays as well: the reports and attachments folders themselves, and every run that is in use. Such a run
  // is that of the calling session, or that of another instance that uses the same database.
  //
  // Returns false when crash data that had to go is still there, or when one of the two folders could not be put back.
  inline bool removeCrashDataFromDatabase(const std::filesystem::path& sentryDbDir) {
    std::error_code ec;
    if (!std::filesystem::exists(sentryDbDir, ec)) {
      return true;
    }
    bool isComplete = true;
    const auto noteFailure = [&isComplete, &ec]() {
      if (ec) {
        isComplete = false;
        ec.clear();
      }
    };

    // The handler writes a crash of a running session into these two folders, and it only creates them when it starts, so they are put back.
    for (const wchar_t* name : { L"reports", L"attachments" }) {
      std::filesystem::remove_all(sentryDbDir / name, ec);
      noteFailure();
      std::filesystem::create_directory(sentryDbDir / name, ec);
      noteFailure();
    }
    std::filesystem::remove_all(sentryDbDir / L"cache", ec);
    noteFailure();

    std::vector<std::filesystem::path> runDirs;
    std::vector<std::filesystem::path> runLocks;
    for (auto it = std::filesystem::directory_iterator(sentryDbDir, ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
      const std::filesystem::path& path = it->path();
      if (path.extension() == L".run") {
        runDirs.push_back(path);
      } else if (path.extension() == L".lock" && path.stem().extension() == L".run") {
        runLocks.push_back(path);
      }
    }
    noteFailure();

    // <id>.run.lock belongs to the folder <id>.run. The SDK keeps the lock of a run open while the run is in use, and Windows does not delete a
    // file that is open that way. The folder of such a run holds the scope that the handler attaches to a crash of that session, so it stays.
    std::vector<std::filesystem::path> runsInUse;
    for (const auto& runLock : runLocks) {
      if (DeleteFileW(runLock.c_str())) {
        continue;
      }
      const DWORD error = GetLastError();
      if (error == ERROR_SHARING_VIOLATION) {
        runsInUse.push_back(std::filesystem::path(runLock).replace_extension());
      } else if (error != ERROR_FILE_NOT_FOUND) {
        isComplete = false;
      }
    }
    for (const auto& runDir : runDirs) {
      if (std::find(runsInUse.begin(), runsInUse.end(), runDir) == runsInUse.end()) {
        std::filesystem::remove_all(runDir, ec);
        noteFailure();
      }
    }

    return isComplete;
  }

} // namespace sentry
} // namespace dxvk
