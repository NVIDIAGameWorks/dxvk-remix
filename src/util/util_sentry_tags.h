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

#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dxvk {
namespace sentry {

  // These keys are tags the runtime sets itself or names Sentry uses for event fields, so rtx.crashReporting.sentryTags cannot set them.
  // The game tag is not listed because integrations may override it.
  inline constexpr std::array<std::string_view, 21> kReservedTagKeys = {
    "session_id",
    "scope_uncertain",
    "game_arch",
    "app_folder",
    "vram",
    "ram",
    "vulkan_version",
    "windowed",
    "aftermath",
    "crash_type",
    "environment",
    "release",
    "dist",
    "level",
    "logger",
    "user",
    "transaction",
    "server_name",
    "os",
    "device",
    "runtime",
  };

  // These prefixes reserve the runtime's tag families, such as gpu_vendor, memory_fallback and has_steam_overlay.
  inline constexpr std::array<std::string_view, 3> kReservedTagKeyPrefixes = {
    "gpu",
    "memory_",
    "has_",
  };

  inline constexpr size_t kMaxIntegrationTags = 8;
  inline constexpr size_t kMaxIntegrationTagKeyLength = 32;
  inline constexpr size_t kMaxIntegrationTagValueLength = 64;

  struct IntegrationTags {
    std::vector<std::pair<std::string, std::string>> tags;
    std::vector<std::string> errors;
  };

  inline bool isReservedTagKey(std::string_view key) {
    for (const std::string_view reserved : kReservedTagKeys) {
      if (key == reserved) {
        return true;
      }
    }
    for (const std::string_view prefix : kReservedTagKeyPrefixes) {
      if (key.substr(0, prefix.size()) == prefix) {
        return true;
      }
    }
    return false;
  }

  inline bool isIntegrationTagKey(std::string_view key) {
    if (key.empty() || key.size() > kMaxIntegrationTagKeyLength) {
      return false;
    }
    for (const char c : key) {
      if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
        return false;
      }
    }
    return true;
  }

  inline bool isIntegrationTagValue(std::string_view value) {
    if (value.empty() || value.size() > kMaxIntegrationTagValueLength) {
      return false;
    }
    for (const char c : value) {
      const bool isAlnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
      if (!isAlnum && c != '.' && c != '_' && c != '-' && c != '+') {
        return false;
      }
    }
    return true;
  }

  inline std::string_view trimTagText(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
      text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
      text.remove_suffix(1);
    }
    return text;
  }

  // Parses "key=value;key=value" into at most kMaxIntegrationTags tags.
  // Rejected entries are skipped and described in errors.
  // A repeated key keeps its last value.
  inline IntegrationTags parseIntegrationTags(std::string_view text) {
    IntegrationTags result;
    while (!text.empty()) {
      const size_t separator = text.find(';');
      const std::string_view entry = trimTagText(text.substr(0, separator));
      text = separator == std::string_view::npos ? std::string_view {} : text.substr(separator + 1);
      if (entry.empty()) {
        continue;
      }

      const size_t equals = entry.find('=');
      if (equals == std::string_view::npos) {
        result.errors.push_back("'" + std::string(entry) + "' is not key=value");
        continue;
      }
      const std::string_view key = trimTagText(entry.substr(0, equals));
      const std::string_view value = trimTagText(entry.substr(equals + 1));
      if (!isIntegrationTagKey(key)) {
        result.errors.push_back("the key '" + std::string(key) + "' must be 1 to " + std::to_string(kMaxIntegrationTagKeyLength) + " characters from a-z, 0-9 and '_'");
        continue;
      }
      if (isReservedTagKey(key)) {
        result.errors.push_back("'" + std::string(key) + "' is reserved for the runtime");
        continue;
      }
      if (!isIntegrationTagValue(value)) {
        result.errors.push_back("the value of '" + std::string(key) + "' must be 1 to " + std::to_string(kMaxIntegrationTagValueLength) + " characters from A-Z, a-z, 0-9, '.', '_', '-' and '+'");
        continue;
      }

      bool replaced = false;
      for (auto& tag : result.tags) {
        if (tag.first == key) {
          tag.second = std::string(value);
          replaced = true;
        }
      }
      if (replaced) {
        continue;
      }
      if (result.tags.size() == kMaxIntegrationTags) {
        result.errors.push_back("'" + std::string(key) + "' exceeds the limit of " + std::to_string(kMaxIntegrationTags) + " tags");
        continue;
      }
      result.tags.emplace_back(std::string(key), std::string(value));
    }
    return result;
  }

}
}
