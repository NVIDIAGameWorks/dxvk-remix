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
#include <iostream>
#include <string>

#include "../../test_utils.h"
#include "../../../src/util/util_sentry_tags.h"

namespace {
  void check(bool condition, const char* message) {
    if (!condition) {
      throw dxvk::DxvkError(message);
    }
  }

  void testParsesTags() {
    const auto parsed = dxvk::sentry::parseIntegrationTags(" game=rtx-remix-minecraft ; version=0.1.1;commit=d5f4a4b-dirty;mc_version=1.21.1;loader=fabric;");
    check(parsed.errors.empty(), "valid tags must parse without errors");
    check(parsed.tags.size() == 5, "every valid tag must be kept");
    check(parsed.tags[0].first == "game" && parsed.tags[0].second == "rtx-remix-minecraft", "the game tag must be accepted and whitespace trimmed");
    check(parsed.tags[2].second == "d5f4a4b-dirty", "a dirty commit suffix must be accepted");
  }

  void testRejectsInvalidEntries() {
    const std::string tooLong(dxvk::sentry::kMaxIntegrationTagValueLength + 1, 'a');
    const std::string longKey(dxvk::sentry::kMaxIntegrationTagKeyLength + 1, 'k');
    const auto parsed = dxvk::sentry::parseIntegrationTags(
      "Loader=fabric;loader;mc_version=;loader=fab ric;version=" + tooLong + ";" + longKey + "=1;loader=forge");
    check(parsed.errors.size() == 6, "each invalid entry must report one error");
    check(parsed.tags.size() == 1 && parsed.tags[0].second == "forge", "valid entries must survive invalid neighbours");
  }

  void testRejectsReservedKeys() {
    const auto parsed = dxvk::sentry::parseIntegrationTags(
      "session_id=1;scope_uncertain=true;game_arch=x86;gpu_vendor=x;gpu=x;memory_fallback=1;has_steam_overlay=1;environment=prod;release=1;user=me;crash_type=gpu;logger=x");
    check(parsed.tags.empty(), "reserved keys must not be set");
    check(parsed.errors.size() == 12, "each reserved key must report one error");
  }

  void testLimitsTagCount() {
    const auto parsed = dxvk::sentry::parseIntegrationTags("a=1;b=1;c=1;d=1;e=1;f=1;g=1;h=1;i=1;a=2");
    check(parsed.tags.size() == dxvk::sentry::kMaxIntegrationTags, "tags beyond the limit must be skipped");
    check(parsed.errors.size() == 1, "the tag beyond the limit must report one error");
    check(parsed.tags[0].second == "2", "a repeated key within the limit must still update");
  }

  void testLastValueWins() {
    const auto parsed = dxvk::sentry::parseIntegrationTags("loader=fabric;loader=neoforge");
    check(parsed.tags.size() == 1 && parsed.tags[0].second == "neoforge", "a repeated key must keep its last value");
  }

  void testEmptyText() {
    const auto parsed = dxvk::sentry::parseIntegrationTags("");
    check(parsed.tags.empty() && parsed.errors.empty(), "empty text must produce no tags and no errors");
  }
}

int main() {
  try {
    testParsesTags();
    testRejectsInvalidEntries();
    testRejectsReservedKeys();
    testLimitsTagCount();
    testLastValueWins();
    testEmptyText();
    std::cout << "All passed\n";
  } catch (const dxvk::DxvkError& error) {
    std::cerr << error.message() << std::endl;
    return 1;
  }

  return 0;
}
