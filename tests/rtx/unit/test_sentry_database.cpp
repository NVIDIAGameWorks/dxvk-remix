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

#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <io.h>
#include <iostream>
#include <string>
#include <sys/locking.h>
#include <sys/stat.h>
#include <windows.h>

#include "../../test_utils.h"
#include "../../../src/util/util_sentry_database.h"

namespace {
  namespace fs = std::filesystem;

  void check(bool condition, const char* message) {
    if (!condition) {
      throw dxvk::DxvkError(message);
    }
  }

  // A Sentry database folder under the temp folder.
  struct TestDatabase {
    fs::path root;
    fs::path db;

    explicit TestDatabase(const char* name) {
      root = fs::temp_directory_path() / ("remix_test_sentry_database_" + std::to_string(GetCurrentProcessId()) + "_" + name);
      fs::remove_all(root);
      db = root / ".sentry-native";
      fs::create_directories(db);
    }

    ~TestDatabase() {
      std::error_code ec;
      fs::remove_all(root, ec);
    }
  };

  void writeFile(const fs::path& path) {
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file << "x";
    file.close();
    check(!file.fail(), "the test's file must be written");
  }

  // Takes a run's lock with the calls that sentry-native makes on Windows.
  int lockLikeTheSdk(const fs::path& lockPath) {
    const int fd = _wopen(lockPath.c_str(), _O_RDWR | _O_CREAT | _O_TRUNC, _S_IREAD | _S_IWRITE);
    check(fd >= 0, "the lock file must open");
    check(_locking(fd, _LK_NBLCK, 1) == 0, "the lock must be taken");
    return fd;
  }

  void unlockLikeTheSdk(int fd) {
    _locking(fd, _LK_UNLCK, 1);
    _close(fd);
  }

  void testRemovesWhatEndedSessionsLeft() {
    const TestDatabase test("ended");
    writeFile(test.db / "reports" / "one.dmp");
    writeFile(test.db / "attachments" / "one" / "remix-dxvk.log");
    writeFile(test.db / "cache" / "one.envelope");
    writeFile(test.db / "ended.run" / "__sentry-event");
    writeFile(test.db / "ended.run.lock");
    writeFile(test.db / "unlocked.run" / "__sentry-event");
    writeFile(test.db / "leftover.run.lock");
    writeFile(test.db / "settings.dat");
    writeFile(test.db / "user-consent");
    writeFile(test.db / "installation_id");

    check(dxvk::sentry::removeCrashDataFromDatabase(test.db), "removing free files must succeed");

    check(fs::is_empty(test.db / "reports") && fs::is_empty(test.db / "attachments"), "the handler's folders must be there and empty");
    check(!fs::exists(test.db / "cache"), "the envelope cache must be gone");
    check(!fs::exists(test.db / "ended.run") && !fs::exists(test.db / "ended.run.lock"), "a run whose lock is free must be removed with its lock");
    check(!fs::exists(test.db / "unlocked.run"), "a run without a lock must be removed");
    check(!fs::exists(test.db / "leftover.run.lock"), "a free lock without a folder must be removed");
    check(fs::exists(test.db / "settings.dat") && fs::exists(test.db / "user-consent") && fs::exists(test.db / "installation_id"),
          "the identity and consent files must stay");
  }

  void testCreatesTheHandlerFoldersWhenMissing() {
    const TestDatabase test("missing");

    check(dxvk::sentry::removeCrashDataFromDatabase(test.db), "creating the folders must succeed");

    check(fs::is_directory(test.db / "reports") && fs::is_directory(test.db / "attachments"), "the handler's folders must be created");
  }

  void testKeepsARunThatIsInUse() {
    const TestDatabase test("live");
    writeFile(test.db / "live.run" / "__sentry-event");
    writeFile(test.db / "ended.run" / "__sentry-event");
    writeFile(test.db / "ended.run.lock");
    const int liveLock = lockLikeTheSdk(test.db / "live.run.lock");
    // The SDK takes the lock of a new run before it creates the run's folder.
    const int startingLock = lockLikeTheSdk(test.db / "starting.run.lock");

    const bool isComplete = dxvk::sentry::removeCrashDataFromDatabase(test.db);

    const bool isLiveRunKept = fs::exists(test.db / "live.run" / "__sentry-event") && fs::exists(test.db / "live.run.lock");
    const bool isStartingLockKept = fs::exists(test.db / "starting.run.lock");
    unlockLikeTheSdk(liveLock);
    unlockLikeTheSdk(startingLock);

    check(isComplete, "a run in use must not count as a failure");
    check(isLiveRunKept, "a run whose lock is held must keep its folder and its lock");
    check(isStartingLockKept, "a held lock without a folder must stay");
    check(!fs::exists(test.db / "ended.run") && !fs::exists(test.db / "ended.run.lock"), "a run whose lock is free must still be removed");
  }

  void testReportsWhatCouldNotBeRemoved() {
    const TestDatabase test("open");
    writeFile(test.db / "reports" / "open.dmp");
    const HANDLE openDump = CreateFileW((test.db / "reports" / "open.dmp").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    check(openDump != INVALID_HANDLE_VALUE, "the dump must open");

    const bool isComplete = dxvk::sentry::removeCrashDataFromDatabase(test.db);

    const bool isOpenDumpKept = fs::exists(test.db / "reports" / "open.dmp");
    CloseHandle(openDump);

    check(!isComplete, "a dump that is open elsewhere must be reported");
    check(isOpenDumpKept, "a dump that is open elsewhere cannot be removed");
  }

  void testMissingDatabase() {
    const TestDatabase test("none");
    const fs::path missing = test.root / "no-database";

    check(dxvk::sentry::removeCrashDataFromDatabase(missing), "a missing database must report nothing");
    check(!fs::exists(missing), "a missing database must not be created");
  }
}

int main() {
  try {
    testRemovesWhatEndedSessionsLeft();
    testCreatesTheHandlerFoldersWhenMissing();
    testKeepsARunThatIsInUse();
    testReportsWhatCouldNotBeRemoved();
    testMissingDatabase();
    std::cout << "All passed\n";
  } catch (const dxvk::DxvkError& error) {
    std::cerr << error.message() << std::endl;
    return -1;
  } catch (const std::exception& error) {
    std::cerr << error.what() << std::endl;
    return -1;
  }

  return 0;
}
