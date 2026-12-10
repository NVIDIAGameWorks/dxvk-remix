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

#include "util_sentry.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <vector>
#include <windows.h>
#include <dbghelp.h>
#include <processsnapshot.h>

#include "log/log.h"
#include "util_aftermath.h"
#include "util_env.h"
#include "util_filesys.h"
#include "util_string.h"
#include "util_local_data.h"
#include "util_crash_report.h"
#include "util_sentry_database.h"

#ifndef REMIX_SENTRY_ENABLED
#define REMIX_SENTRY_ENABLED 1
#endif

// Sentry is disabled in debug builds, as the prebuilt Release Sentry/Crashpad will fail to link in debug builds;
#if REMIX_SENTRY_ENABLED

#define SENTRY_BUILD_STATIC 1
#include <sentry.h>

// When the build sets -Dremix_sentry_environment= (e.g. CI), that value is used. Otherwise undefined and we use "development" here.
#ifndef REMIX_SENTRY_ENVIRONMENT
#define REMIX_SENTRY_ENVIRONMENT "development"
#endif

#ifndef REMIX_SENTRY_FORCE_SMART_MINIDUMP
#define REMIX_SENTRY_FORCE_SMART_MINIDUMP 0
#endif

namespace dxvk {
namespace sentry {

  namespace {

    static const char* const SENTRY_DSN = "https://24ea109fd3c0225c42518a7b1ecd636a@o4505230501543936.ingest.us.sentry.io/4510796067176448";

    // Max time (ms) to wait for Sentry to upload a GPU crash report (a FATAL event plus the
    // multi-MB Aftermath dump attachment) before the crashed process is killed. sentry_flush()
    // returns as soon as the upload completes, so this is only an upper bound - but it must be
    // generous: the process exits immediately afterward, and any envelope not sent in time is left
    // in the offline cache, which the retry poll does not resend (it skips offline entries).
    static constexpr unsigned int kSentryFlushTimeoutMs = 30000;

    // The upload helper may need to send a multi-MB minidump plus log attachments.
    static constexpr unsigned int kSentryUploadHelperFlushTimeoutMs = 30000;

    // Max time (ms) sentry_close() may keep the process alive when it is shutting down.
    static constexpr uint64_t kSentryShutdownTimeoutMs = 4000;

    // User ID constants
    // Store the user ID in local data so it stays constant over time.
    static constexpr const char* kSentryUserIdKey = "sentryUserId";

    // sentry_close() is not idempotent; guard so we only call it once (we can get both WM_DESTROY and WM_ENDSESSION).
    static std::atomic<bool> s_shutdownDone{ false };
    static std::atomic<bool> s_sentryInitialized{ false };

    // When the "App Startup" transaction began, in microseconds since the Unix epoch.
    // Zero when there is none to send. Finishing a transaction sends it, so the transaction is
    // only created once it is known that it may be sent.
    static std::atomic<uint64_t> s_startupTimestampUs{ 0 };
    static std::mutex s_sentryMutex;
    static std::mutex s_gpuCrashQueueMutex;
    static std::string s_pendingGpuCrashPath;
    static AftermathCrashInfo s_pendingGpuCrashInfo;

    // Per-session correlation id, attached as the "session_id" tag on crash reports. Stored so it
    // can be restored after being temporarily removed while the usage-tracking transaction is sent
    // (crash reports must not be linkable to usage tracking).
    static constexpr const char* kSessionIdTag = "session_id";
    static std::string s_sessionId;

    bool isSentryActive() {
      return s_sentryInitialized.load(std::memory_order_acquire)
        && !s_shutdownDone.load(std::memory_order_acquire);
    }

    std::string pathToUtf8(const std::filesystem::path& path) {
      return str::fromws(path.wstring().c_str());
    }

    bool isAllowedSentryDatabasePath(const char* sentryDatabasePathUtf8) {
      if (sentryDatabasePathUtf8 == nullptr || sentryDatabasePathUtf8[0] == '\0') {
        return false;
      }
      const std::string pathStr(sentryDatabasePathUtf8);
      if (pathStr.find("..") != std::string::npos) {
        return false;
      }
      const std::filesystem::path path(str::tows(sentryDatabasePathUtf8));
      if (path.filename() != L".sentry-native") {
        return false;
      }
      return std::filesystem::exists(path);
    }

    bool isAutomationMode() {
      static const bool s_result = [] {
        const char* disableDialogs = std::getenv("RTX_AUTOMATION_DISABLE_BLOCKING_DIALOG_BOXES");
        return disableDialogs && std::string(disableDialogs) == "1";
      }();
      return s_result;
    }

    // Set options shared by initialize() and runUploadHelper(). Caller must call sentry_init(options);
    // string args must outlive that call.
    void setSentryOptionsCommon(sentry_options_t* options,
        const char* databasePathUtf8,
        const char* handlerPathUtf8) {
      sentry_options_set_database_path(options, databasePathUtf8);
      sentry_options_set_handler_path(options, handlerPathUtf8);
      // RTX_SENTRY_TEST_DSN lets tests redirect sentry to an unreachable endpoint so that
      // envelopes are cached on disk rather than sent, making post-test inspection possible.
      const char* testDsn = std::getenv("RTX_SENTRY_TEST_DSN");
      sentry_options_set_dsn(options, testDsn ? testDsn : SENTRY_DSN);

      // Metrics and structured logs default to ON in sentry-native >= 0.14. Remix crash reporting
      // is strictly opt-in crash data only, so disable both.
      sentry_options_set_enable_metrics(options, 0);
      sentry_options_set_enable_logs(options, 0);

      // Privacy hardening: disable everything that is not crash/usage data Remix explicitly sends.
      // auto_session_tracking: sends a session-health envelope on every launch/exit silently; Remix
      // never calls sentry_start_session(), so this tracking is unintentional.
      sentry_options_set_auto_session_tracking(options, 0);
      // attach_screenshot: off by default but explicit — a game screenshot may contain sensitive content.
      sentry_options_set_attach_screenshot(options, 0);
      // send_client_reports: SDK-internal discard-reason telemetry; not something Remix opted into.
      sentry_options_set_send_client_reports(options, 0);

      // Consent-aware offline caching (sentry-native >= 0.14 crashpad support): if a crash is
      // captured while consent is not yet granted, the report is cached as an envelope instead of
      // being discarded, and with http_retry it is sent automatically once consent is given. This
      // is what lets a user grant permission AFTER a crash and still have that crash uploaded.
      sentry_options_set_cache_keep(options, SENTRY_CACHE_KEEP_OFFLINE);
      sentry_options_set_http_retry(options, 1);
    }

    // Logging for the upload helper. Writes to crash-upload.log next to the other logs so
    // it survives game relaunches (bridge64.log is truncated on each launch).
    std::mutex s_uploadLogMutex;
    FILE* s_uploadLogFile = nullptr;

    void uploadHelperLogger(sentry_level_t level, const char* message, va_list args, void* userdata) {
      std::lock_guard<std::mutex> lock(s_uploadLogMutex);
      FILE* file = static_cast<FILE*>(userdata);
      if (file == nullptr) {
        return;
      }
      const char* levelStr = "info";
      switch (level) {
      case SENTRY_LEVEL_DEBUG:   levelStr = "debug"; break;
      case SENTRY_LEVEL_WARNING: levelStr = "warn"; break;
      case SENTRY_LEVEL_ERROR:   levelStr = "error"; break;
      case SENTRY_LEVEL_FATAL:   levelStr = "fatal"; break;
      default: break;
      }
      fprintf(file, "[sentry %s] ", levelStr);
      vfprintf(file, message, args);
      fprintf(file, "\n");
      fflush(file);
    }

    // Sentry has no public API to delete pending crash reports when the user declines/revokes
    // consent. sentry_user_consent_revoke() only disables uploads, and with offline caching enabled
    // a declined crash would otherwise sit on disk and get uploaded if consent is granted later. So
    // when the user clicks "No" we delete the crash data ourselves. removeCrashDataFromDatabase()
    // says what goes and what a running session keeps.
    void clearPendingCrashReports() {
      const auto sentryDbDir = util::RtxFileSys::path(util::RtxFileSys::Logs) / ".sentry-native";
      if (!removeCrashDataFromDatabase(sentryDbDir)) {
        const std::string msg = "Failed to remove some pending crash reports. You can manually delete the folder:\n\n" + sentryDbDir.string();
        MessageBoxW(nullptr, str::tows(msg.c_str()).c_str(), L"RTX Remix Crash Report", MB_OK | MB_ICONWARNING);
      }
    }

    void setContextList(const std::string& contextKey, const std::string& listKey, const std::vector<std::string>& values) {
      sentry_value_t list = sentry_value_new_list();
      for (const auto& s : values) {
        sentry_value_append(list, sentry_value_new_string(s.c_str()));
      }
      sentry_value_t context = sentry_value_new_object();
      sentry_value_set_by_key(context, listKey.c_str(), list);
      sentry_set_context(contextKey.c_str(), context);
    }

    std::string toLower(std::string s) {
      std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
      return s;
    }

    std::string generateRandomId() {
      // 64 bits keeps collision probability under 1% up to ~600 million users
      // (birthday problem: p ≈ n² / 2^65).
      std::random_device random;
      uint64_t value = (uint64_t(random()) << 32) | random();
      char buf[17];
      snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(value));
      return std::string(buf);
    }

    std::string getUserId() {
      static std::once_flag s_once;
      static std::string s_userId;
      std::call_once(s_once, []() {
        std::string storedId = LocalData::shared().get<std::string>(kSentryUserIdKey, std::string());
        if (!storedId.empty()) {
          s_userId = std::move(storedId);
          return;
        }
        s_userId = generateRandomId();
        LocalData::shared().set(kSentryUserIdKey, s_userId);
        LocalData::shared().save();
      });
      return s_userId;
    }

    bool userAllowsCrashReporting() {
      return isAutomationMode()
        || LocalData::app().get<bool>(kAllowCrashReportingKey, false);
    }

    bool promptGpuCrashConsent(bool memoryExhausted) {
      if (isAutomationMode()) {
        return true;
      }
      if (env::isRemixBridgeActive()) {
        // The bridge client shows the combined crash dialog when the server exits.
        return LocalData::app().get<bool>(kAllowCrashReportingKey, false);
      }
      const bool hasPermission = LocalData::app().get<bool>(kAllowCrashReportingKey, false);
      const std::wstring message = buildCrashReportMessage(CrashPromptKind::GpuImmediate, hasPermission, memoryExhausted);
      if (hasPermission) {
        MessageBoxW(nullptr, message.c_str(), kCrashReportDialogTitle, MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
        return true;
      }
      const int result = MessageBoxW(nullptr, message.c_str(), kCrashReportDialogTitle, MB_YESNO | MB_ICONQUESTION | MB_TOPMOST);
      if (result != IDYES) {
        return false;
      }
      LocalData::app().set(kAllowCrashReportingKey, true);
      LocalData::app().save();
      return true;
    }

    void syncConsentFromUserSettingsUnlocked() {
      if (LocalData::app().get<bool>(kAllowCrashReportingKey, false)) {
        sentry_user_consent_give();
      } else {
        sentry_user_consent_revoke();
      }
    }

    void finishStartupTransaction() {
      if (!s_sentryInitialized.load(std::memory_order_acquire)) {
        return;
      }

      // The timestamp is taken under the lock. A caller that finds none then knows that the
      // caller who took it has finished, so shutdown() does not go on while the first frame is
      // about to send the transaction, which would make the first frame drop it.
      std::lock_guard<std::mutex> lock(s_sentryMutex);
      const uint64_t startTimestampUs = s_startupTimestampUs.exchange(0, std::memory_order_acq_rel);
      if (startTimestampUs == 0) {
        return;
      }

      if (!s_sentryInitialized.load(std::memory_order_acquire) || s_shutdownDone.load(std::memory_order_acquire)) {
        return;
      }

      // The transaction is usage tracking. Permission for crash reports does not cover it.
      if (!LocalData::app().get<bool>(kAllowUsageReportingKey, false)) {
        return;
      }

      sentry_transaction_context_t* txCtx = sentry_transaction_context_new("App Startup", "app.lifecycle");
      sentry_transaction_context_set_sampled(txCtx, 1);
      sentry_transaction_t* tx = sentry_transaction_start_ts(txCtx, sentry_value_new_null(), startTimestampUs);

      const bool crashAllowed = userAllowsCrashReporting();
      if (crashAllowed) {
        sentry_user_consent_give();
      }

      // User ID is for usage tracing only; attach it just long enough to finish the transaction.
      const std::string userId = getUserId();
      if (!userId.empty()) {
        sentry_value_t user = sentry_value_new_user(userId.c_str(), nullptr, nullptr, nullptr);
        sentry_set_user(user);
      }

      // Crash reports must not be linkable to usage tracking, so drop the crash-only session_id tag
      // while this usage-tracking transaction is sent, then restore it for subsequent crash events.
      sentry_remove_tag(kSessionIdTag);
      sentry_transaction_finish(tx);
      sentry_remove_user();
      if (!s_sessionId.empty()) {
        sentry_set_tag(kSessionIdTag, s_sessionId.c_str());
      }

      if (!isAutomationMode()) {
        syncConsentFromUserSettingsUnlocked();
      }
    }

    // Readability guard, not a Sentry limit: its event size cap is far larger than any shader list.
    static constexpr size_t kMaxReportedObjects = 64;

    // Holds the parts of an Aftermath crash that are too structured to search on. The scalar,
    // searchable parts are set as tags by the caller instead.
    void setAftermathContext(sentry_scope_t* scope, const AftermathCrashInfo& crashInfo) {
      if (crashInfo.activeShaders.empty() && crashInfo.pageFaultResourceInfo.empty()
          && crashInfo.pageFaultAccessType.empty()
          && crashInfo.unregisteredShaderCount == 0 && crashInfo.driverInternalShaderCount == 0) {
        return;
      }

      sentry_value_t context = sentry_value_new_object();

      // Its distance from page_fault_resource.gpu_va separates an overrun of a live resource from
      // an access landing in freed space.
      if (!crashInfo.pageFaultAccessType.empty()) {
        sentry_value_set_by_key(context, "page_faulting_gpu_va",
            sentry_value_new_string(str::format("0x", std::hex, crashInfo.pageFaultingGpuVA).c_str()));
      }

      if (!crashInfo.activeShaders.empty()) {
        const size_t reportedCount = std::min(crashInfo.activeShaders.size(), kMaxReportedObjects);
        sentry_value_t list = sentry_value_new_list();
        for (size_t i = 0; i < reportedCount; ++i) {
          const auto& shader = crashInfo.activeShaders[i];
          sentry_value_t entry = sentry_value_new_object();
          sentry_value_set_by_key(entry, "type", sentry_value_new_string(shader.type.c_str()));
          sentry_value_set_by_key(entry, "name", sentry_value_new_string(shader.name.c_str()));
          sentry_value_append(list, entry);
        }
        sentry_value_set_by_key(context, "active_shaders", list);
        if (crashInfo.activeShaders.size() > reportedCount) {
          sentry_value_set_by_key(context, "active_shaders_omitted",
              sentry_value_new_int32(static_cast<int32_t>(crashInfo.activeShaders.size() - reportedCount)));
        }
      }

      if (crashInfo.unregisteredShaderCount > 0) {
        sentry_value_set_by_key(context, "unregistered_shaders",
            sentry_value_new_int32(static_cast<int32_t>(crashInfo.unregisteredShaderCount)));
      }
      if (crashInfo.driverInternalShaderCount > 0) {
        sentry_value_set_by_key(context, "driver_internal_shaders",
            sentry_value_new_int32(static_cast<int32_t>(crashInfo.driverInternalShaderCount)));
      }

      if (!crashInfo.pageFaultResourceInfo.empty()) {
        const size_t reportedCount = std::min(crashInfo.pageFaultResourceInfo.size(), kMaxReportedObjects);
        sentry_value_t resList = sentry_value_new_list();
        for (size_t i = 0; i < reportedCount; ++i) {
          const auto& res = crashInfo.pageFaultResourceInfo[i];
          sentry_value_t resourceValue = sentry_value_new_object();
          sentry_value_set_by_key(resourceValue, "gpu_va", sentry_value_new_string(str::format("0x", std::hex, res.gpuVa).c_str()));
          sentry_value_set_by_key(resourceValue, "size", sentry_value_new_string(str::formatBytes(static_cast<size_t>(res.size)).c_str()));
          sentry_value_set_by_key(resourceValue, "width", sentry_value_new_int32(static_cast<int32_t>(res.width)));
          sentry_value_set_by_key(resourceValue, "height", sentry_value_new_int32(static_cast<int32_t>(res.height)));
          sentry_value_set_by_key(resourceValue, "depth", sentry_value_new_int32(static_cast<int32_t>(res.depth)));
          sentry_value_set_by_key(resourceValue, "mip_levels", sentry_value_new_int32(static_cast<int32_t>(res.mipLevels)));
          sentry_value_set_by_key(resourceValue, "vk_format", sentry_value_new_int32(static_cast<int32_t>(res.format)));
          sentry_value_set_by_key(resourceValue, "is_buffer_heap", sentry_value_new_bool(res.isBufferHeap));
          sentry_value_set_by_key(resourceValue, "is_static_texture_heap", sentry_value_new_bool(res.isStaticTextureHeap));
          sentry_value_set_by_key(resourceValue, "is_render_target_or_depth_stencil_heap", sentry_value_new_bool(res.isRenderTargetOrDepthStencilViewHeap));
          sentry_value_set_by_key(resourceValue, "is_placed_resource", sentry_value_new_bool(res.isPlacedResource));
          sentry_value_set_by_key(resourceValue, "was_destroyed", sentry_value_new_bool(res.wasDestroyed));
          // Sentry has no unsigned integer type, and int32 goes negative past 2^31.
          sentry_value_set_by_key(resourceValue, "create_destroy_tick_count", sentry_value_new_double(static_cast<double>(res.createDestroyTickCount)));
          sentry_value_append(resList, resourceValue);
        }
        sentry_value_set_by_key(context, "page_fault_resources", resList);
      }

      sentry_scope_set_context(scope, "aftermath", context);
    }

    // consentGiven reflects whether crash-report upload is permitted right now. When false (e.g. a
    // bridge crash before the user has answered the bridge's consent popup) the event is still
    // captured, but require_user_consent keeps it in the offline cache instead of sending it; the
    // bridge upload helper sends it later once consent is granted.
    void captureGpuCrashReport(const char* dumpFilePathUtf8, const AftermathCrashInfo& crashInfo, bool consentGiven) {
      // The Aftermath dump is optional: it only exists when Aftermath is enabled and captured the
      // crash. Without it we still report the GPU crash (event + tags + attached logs), just without
      // the dump attachment.
      const bool hasDump = dumpFilePathUtf8 != nullptr && dumpFilePathUtf8[0] != '\0';
      const bool hasReason = !crashInfo.reason.empty();
      // Just the classification, e.g. "PageFault", so crashes sharing a root cause group into one
      // Sentry issue. The access type, resource and shader go into tags and context below.
      const std::string message = hasReason
          ? str::format("GPU crash (", crashInfo.reason, ")")
          : (hasDump ? "GPU crash (NVIDIA Aftermath)" : "GPU crash (no Aftermath dump)");
      sentry_value_t event = sentry_value_new_message_event(SENTRY_LEVEL_FATAL, "gpu", message.c_str());
      sentry_scope_t* scope = sentry_local_scope_new();
      // Sentry's ingest drops tag keys over 32 characters rather than truncating them.
      sentry_scope_set_tag(scope, "crash_type", "gpu");
      if (hasReason) {
        sentry_scope_set_tag(scope, "gpu_crash_reason", crashInfo.reason.c_str());
      }
      sentry_scope_set_tag(scope, "gpu_crash_adapter_reset", crashInfo.adapterReset ? "true" : "false");
      sentry_scope_set_tag(scope, "gpu_crash_engine_reset", crashInfo.engineReset ? "true" : "false");
      if (!crashInfo.pageFaultAccessType.empty()) {
        sentry_scope_set_tag(scope, "gpu_crash_fault_access", crashInfo.pageFaultAccessType.c_str());
        sentry_scope_set_tag(scope, "gpu_crash_fault_type", crashInfo.pageFaultType.c_str());
        sentry_scope_set_tag(scope, "gpu_crash_fault_engine", crashInfo.pageFaultEngine.c_str());
        sentry_scope_set_tag(scope, "gpu_crash_fault_client", crashInfo.pageFaultClient.c_str());
        if (!crashInfo.pageFaultResourceInfo.empty()) {
          bool wasDestroyed = false;
          for (const auto& res : crashInfo.pageFaultResourceInfo) {
            if (res.wasDestroyed) {
              wasDestroyed = true;
              break;
            }
          }
          sentry_scope_set_tag(scope, "gpu_crash_any_resource_destroyed", wasDestroyed ? "true" : "false");
        }
      }
      setAftermathContext(scope, crashInfo);
      if (hasDump) {
        const std::wstring pathW = str::tows(dumpFilePathUtf8);
        sentry_scope_attach_filew(scope, pathW.c_str());
      }
      const sentry_uuid_t eventId = sentry_capture_event_with_scope(event, scope);
      char eventIdStr[37] = {};
      sentry_uuid_as_string(&eventId, eventIdStr);
      Logger::info(str::format("Sentry GPU crash event id: ", eventIdStr, hasDump ? " (with dump)" : " (no dump)"));
      // Must fully upload here: the process is killed right after, and a GPU crash event is sent via
      // the SDK transport (not crashpad), so an unsent envelope would only land in the offline cache.
      const int flushResult = sentry_flush(kSentryFlushTimeoutMs);
      if (!consentGiven) {
        Logger::info("Sentry GPU crash: captured and cached (crash reporting not yet permitted; will upload if consent is granted)");
      } else if (flushResult == 0) {
        Logger::info("Sentry GPU crash: uploaded");
      } else {
        Logger::warn("Sentry GPU crash: upload flush timed out; left in offline cache for retry");
      }
    }

    // Crash reporting without the Crashpad handler.
    // See "Running without the crash handler" in documentation/SentryCrashReporting.md.

    static constexpr const wchar_t* kPendingCrashDirName = L"pending";
    static constexpr const wchar_t* kPendingDumpFileName = L"crash.dmp";
    static constexpr const wchar_t* kPendingDumpTempFileName = L"crash.dmp.tmp";
    static constexpr const wchar_t* kPendingLogFileName = L"remix-dxvk.log";
    static constexpr const wchar_t* kPendingScopeFileName = L"scope.txt";
    static constexpr const wchar_t* kPendingScopeTempFileName = L"scope.txt.tmp";
    static constexpr const wchar_t* kPendingLockFileName = L"session.lock";

    // Set on a held report whose session left no scope file.
    static constexpr const char* kScopeUncertainTag = "scope_uncertain";

    // Max time (ms) a crashing thread waits for its dump before the crash carries on.
    static constexpr DWORD kFallbackDumpTimeoutMs = 30000;

    // Max time (ms) a crashing thread waits to hear that the dump thread can use the heap.
    static constexpr DWORD kFallbackHeapProbeTimeoutMs = 1000;

    // Thread stacks and the module list are what symbolication needs.
    // Memory the stacks point to and the process environment can hold a host application's secrets.
    static constexpr MINIDUMP_TYPE kFallbackDumpType =
      static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);

    // The snapshot holds a copy-on-write clone of the address space and the thread contexts.
    // Its bookkeeping comes from VirtualAlloc, so taking it needs nothing from the process heap.
    static constexpr PSS_CAPTURE_FLAGS kFallbackSnapshotFlags =
      static_cast<PSS_CAPTURE_FLAGS>(PSS_CAPTURE_VA_CLONE | PSS_CAPTURE_THREADS | PSS_CAPTURE_THREAD_CONTEXT
                                     | PSS_CREATE_BREAKAWAY | PSS_CREATE_BREAKAWAY_OPTIONAL
                                     | PSS_CREATE_USE_VM_ALLOCATIONS | PSS_CREATE_RELEASE_SECTION);

    // The crash filter does not allocate, and the dump thread only inside the dump writer,
    // so install prepares all they use.
    struct FallbackCrashHandler {
      static constexpr size_t kMaxPathLength = 1024;

      wchar_t sessionDir[kMaxPathLength] = {};
      wchar_t dumpTempPath[kMaxPathLength] = {};
      wchar_t dumpPath[kMaxPathLength] = {};
      wchar_t logSourcePath[kMaxPathLength] = {};
      wchar_t logCopyPath[kMaxPathLength] = {};

      HANDLE dumpThread = nullptr;
      DWORD dumpThreadId = 0;
      HANDLE dumpRequested = nullptr;
      HANDLE heapAvailable = nullptr;
      HANDLE dumpFinished = nullptr;
      HANDLE sessionLock = INVALID_HANDLE_VALUE;
      LPTOP_LEVEL_EXCEPTION_FILTER previousFilter = nullptr;
      PVOID heapCorruptionHandler = nullptr;

      // The filter copies the exception here. The crashing thread's own copy can go away while
      // the dump thread still reads it, once the filter has stopped waiting.
      EXCEPTION_RECORD exceptionRecord = {};
      CONTEXT exceptionContext = {};
      EXCEPTION_POINTERS exceptionPointers = {};
      DWORD crashedThreadId = 0;

      std::atomic<bool> installed{ false };
      std::atomic<bool> crashed{ false };
      std::atomic<bool> stopping{ false };

      // The filter counts itself in activeFilters before it reads tearingDown, and teardown sets
      // tearingDown before it reads activeFilters. One of the two therefore always sees the other.
      std::atomic<int> activeFilters{ 0 };
      std::atomic<bool> tearingDown{ false };
    };

    static FallbackCrashHandler s_fallback;

    // The current session's release, tags and contexts. They are kept so a crash report sent on
    // the next launch can describe this session, and so this session's scope can be put back
    // after it sent the report of an earlier one.
    static std::mutex s_sessionScopeMutex;
    static std::string s_sessionRelease;
    static std::map<std::string, std::string> s_sessionTags;
    static std::map<std::string, std::string> s_sessionContexts;

    struct SavedScope {
      // False when the session left no scope file, for example because security software
      // blocked it.
      bool found = false;
      std::string release;
      std::map<std::string, std::string> tags;
      std::map<std::string, std::string> contexts;
    };

    struct PendingCrash {
      std::filesystem::path dir;
      std::string sessionId;

      // The open lock file of the report's folder. Another instance cannot handle the report
      // while this one holds it.
      HANDLE claim = INVALID_HANDLE_VALUE;

      // The open dump and, when the session left them, its log and its scope file. See
      // openEntry(): the files that were checked stay in place for as long as these are open.
      HANDLE dump = INVALID_HANDLE_VALUE;
      HANDLE log = INVALID_HANDLE_VALUE;
      HANDLE scope = INVALID_HANDLE_VALUE;
    };

    // Max time (ms) a launch waits for the upload of an earlier session's crash report.
    static constexpr uint64_t kPendingCrashFlushTimeoutMs = 5000;

    // Reports that were queued but whose upload was not finished in time. Guarded by s_sentryMutex.
    static std::vector<PendingCrash> s_queuedCrashes;

    // Starts Sentry with the Crashpad backend when its handler is there and starts.
    // Starts it without a backend otherwise, because the Crashpad backend cannot start without its
    // handler and a backend that fails to start fails sentry_init() as a whole.
    // Returns false when Sentry started neither way.
    // sentry_init() takes ownership of the options, so createOptions is called for each attempt.
    template<typename CreateOptions>
    bool startSentry(const std::filesystem::path& handlerPath, const CreateOptions& createOptions, bool& useHandler) {
      std::error_code ec;
      useHandler = std::filesystem::is_regular_file(handlerPath, ec);

      const auto start = [&]() {
        sentry_options_t* options = createOptions();
        if (!useHandler) {
          sentry_options_set_backend(options, nullptr);
        }
        return sentry_init(options) == 0;
      };

      if (start()) {
        return true;
      }
      if (!useHandler) {
        return false;
      }

      // The handler exists but did not start, for example because security software blocked it.
      useHandler = false;
      return start();
    }

    std::filesystem::path getSentryDatabaseDir() {
      return util::RtxFileSys::path(util::RtxFileSys::Logs) / ".sentry-native";
    }

    // A host can set a relative log folder and change its working directory afterwards.
    // A path that is kept for later is therefore made absolute first.
    std::filesystem::path toAbsolutePath(const std::filesystem::path& path) {
      std::error_code ec;
      const auto absolutePath = std::filesystem::absolute(path, ec);
      return ec ? path : absolutePath;
    }

    enum class EntryKind {
      Missing,
      File,
      Folder,
      // A junction, a symbolic link or another reparse point, or a file that has a second name.
      Link,
      // The entry could not be opened or looked at.
      Unknown,
    };

    // Opens the entry itself, without following a link, and returns what it is. Another user of
    // the machine may be able to write to the log folder, and a link in place of a report's
    // folder or file would lead what is read, sent and deleted there somewhere else.
    //
    // The handle is only set when the entry is of the wanted kind, and the caller closes it.
    // While it is open, Windows does not rename, remove or replace the entry or a folder above
    // it, and nobody else can write to a file that is held this way. A path that led to the
    // entry when it was opened therefore leads to the same entry until the handle is closed.
    //
    // A file with a second name (a hard link) counts as a link. Its content can belong to
    // something outside the report, and holding it would keep others from writing to it there.
    EntryKind openEntry(const std::filesystem::path& path, EntryKind wanted, HANDLE& handle) {
      handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
      if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) ? EntryKind::Missing : EntryKind::Unknown;
      }

      EntryKind kind = EntryKind::Unknown;
      BY_HANDLE_FILE_INFORMATION info = {};
      if (GetFileInformationByHandle(handle, &info)) {
        if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
          kind = EntryKind::Link;
        } else if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
          kind = EntryKind::Folder;
        } else {
          kind = info.nNumberOfLinks > 1 ? EntryKind::Link : EntryKind::File;
        }
      }
      if (kind != wanted) {
        CloseHandle(handle);
        handle = INVALID_HANDLE_VALUE;
      }
      return kind;
    }

    // A session id is a UUID in the form that sentry_uuid_as_string() writes.
    // Returns false for a folder name that is not one.
    bool parseSessionId(const std::wstring& name, std::string& sessionId) {
      if (name.size() != 36) {
        return false;
      }
      sessionId.clear();
      for (size_t i = 0; i < name.size(); ++i) {
        const wchar_t c = name[i];
        const bool isHexDigit = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
        const bool isSeparator = i == 8 || i == 13 || i == 18 || i == 23;
        if (isSeparator ? c != L'-' : !isHexDigit) {
          return false;
        }
        sessionId.push_back(static_cast<char>(c));
      }
      return true;
    }

    // Returns the log files that are attached to reports about the current session.
    std::vector<std::filesystem::path> findSessionLogs() {
      const auto logsDir = util::RtxFileSys::path(util::RtxFileSys::Logs);
      std::vector<std::filesystem::path> logs;
      for (const char* fileName : { "remix-dxvk.log", "bridge32.log", "bridge64.log" }) {
        const auto logPath = logsDir / fileName;
        std::error_code ec;
        if (std::filesystem::exists(logPath, ec)) {
          logs.push_back(logPath);
        }
      }
      return logs;
    }

    void setStringContext(const std::string& key, const std::string& value) {
      sentry_value_t context = sentry_value_new_object();
      sentry_value_set_by_key(context, "value", sentry_value_new_string(value.c_str()));
      sentry_set_context(key.c_str(), context);
    }

    // The scope file holds one record per line, with tab-separated fields.
    std::string escapeScopeField(const std::string& field) {
      std::string escaped;
      escaped.reserve(field.size());
      for (const char c : field) {
        switch (c) {
        case '\\': escaped += "\\\\"; break;
        case '\t': escaped += "\\t"; break;
        case '\n': escaped += "\\n"; break;
        case '\r': escaped += "\\r"; break;
        default:   escaped += c; break;
        }
      }
      return escaped;
    }

    std::string unescapeScopeField(std::string_view field) {
      std::string unescaped;
      unescaped.reserve(field.size());
      for (size_t i = 0; i < field.size(); ++i) {
        if (field[i] != '\\' || i + 1 == field.size()) {
          unescaped += field[i];
          continue;
        }
        switch (field[++i]) {
        case 't':  unescaped += '\t'; break;
        case 'n':  unescaped += '\n'; break;
        case 'r':  unescaped += '\r'; break;
        default:   unescaped += field[i]; break;
        }
      }
      return unescaped;
    }

    // The caller must hold s_sessionScopeMutex.
    void saveSessionScope() {
      if (!s_fallback.installed.load(std::memory_order_acquire)) {
        return;
      }
      const std::filesystem::path sessionDir(s_fallback.sessionDir);
      const auto tempPath = sessionDir / kPendingScopeTempFileName;

      std::string text = "release\t" + escapeScopeField(s_sessionRelease) + '\n';
      for (const auto& [key, value] : s_sessionTags) {
        text += "tag\t" + escapeScopeField(key) + '\t' + escapeScopeField(value) + '\n';
      }
      for (const auto& [key, value] : s_sessionContexts) {
        text += "context\t" + escapeScopeField(key) + '\t' + escapeScopeField(value) + '\n';
      }

      // CREATE_NEW fails when anything carries the name, so the text is not written through a
      // link. Deleting a link deletes the link and not what it points to.
      DeleteFileW(tempPath.c_str());
      const HANDLE file = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (file == INVALID_HANDLE_VALUE) {
        return;
      }
      DWORD written = 0;
      const bool isWritten = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size();
      CloseHandle(file);
      if (!isWritten) {
        DeleteFileW(tempPath.c_str());
        return;
      }

      // A crash during the write above leaves the previous complete file in place.
      MoveFileExW(tempPath.c_str(), (sessionDir / kPendingScopeFileName).c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    void recordSessionTag(const std::string& key, const std::string& value) {
      std::lock_guard<std::mutex> lock(s_sessionScopeMutex);
      const auto existing = s_sessionTags.find(key);
      if (existing != s_sessionTags.end() && existing->second == value) {
        return;
      }
      s_sessionTags[key] = value;
      saveSessionScope();
    }

    void forgetSessionTag(const std::string& key) {
      std::lock_guard<std::mutex> lock(s_sessionScopeMutex);
      if (s_sessionTags.erase(key) == 0) {
        return;
      }
      saveSessionScope();
    }

    void recordSessionContext(const std::string& key, const std::string& value) {
      std::lock_guard<std::mutex> lock(s_sessionScopeMutex);
      const auto existing = s_sessionContexts.find(key);
      if (existing != s_sessionContexts.end() && existing->second == value) {
        return;
      }
      s_sessionContexts[key] = value;
      saveSessionScope();
    }

    SavedScope loadSavedScope(const std::filesystem::path& scopeFilePath) {
      SavedScope scope;
      std::ifstream file(scopeFilePath, std::ios::binary);
      scope.found = file.is_open();
      std::string line;
      while (std::getline(file, line)) {
        std::vector<std::string> fields;
        size_t fieldStart = 0;
        while (true) {
          const size_t fieldEnd = line.find('\t', fieldStart);
          fields.push_back(unescapeScopeField(std::string_view(line).substr(fieldStart, fieldEnd - fieldStart)));
          if (fieldEnd == std::string::npos) {
            break;
          }
          fieldStart = fieldEnd + 1;
        }
        if (fields.size() == 2 && fields[0] == "release") {
          scope.release = fields[1];
        } else if (fields.size() == 3 && fields[0] == "tag") {
          scope.tags[fields[1]] = fields[2];
        } else if (fields.size() == 3 && fields[0] == "context") {
          scope.contexts[fields[1]] = fields[2];
        }
      }
      return scope;
    }

    BOOL CALLBACK fallbackDumpCallback(PVOID, const PMINIDUMP_CALLBACK_INPUT pInput, PMINIDUMP_CALLBACK_OUTPUT pOutput) {
      if (pInput->CallbackType == IsProcessSnapshotCallback) {
        // Tells the dump writer that the process handle is a snapshot.
        pOutput->Status = S_FALSE;
      }
      return TRUE;
    }

    void freeFallbackSnapshot(HPSS snapshot) {
      // The clone is a process without threads. It is ended through a handle of our own, in case
      // freeing the snapshot leaves it behind.
      HANDLE cloneProcess = nullptr;
      PSS_VA_CLONE_INFORMATION cloneInfo = {};
      if (PssQuerySnapshot(snapshot, PSS_QUERY_VA_CLONE_INFORMATION, &cloneInfo, sizeof(cloneInfo)) == ERROR_SUCCESS) {
        DuplicateHandle(GetCurrentProcess(), cloneInfo.VaCloneHandle, GetCurrentProcess(), &cloneProcess, 0, FALSE, DUPLICATE_SAME_ACCESS);
      }
      PssFreeSnapshot(GetCurrentProcess(), snapshot);
      if (cloneProcess != nullptr) {
        TerminateProcess(cloneProcess, 0);
        CloseHandle(cloneProcess);
      }
    }

    void writeFallbackDump() {
      CreateDirectoryW(s_fallback.sessionDir, nullptr);

      // A dump of the live process suspends every other thread, the crashing one included, and
      // then takes the heap and loader locks. A suspended thread that holds one of them would
      // freeze the process for good, with nothing left running to time out. A dump of a snapshot
      // suspends nothing, so without a snapshot there is no dump.
      HPSS snapshot = nullptr;
      if (PssCaptureSnapshot(GetCurrentProcess(), kFallbackSnapshotFlags, CONTEXT_ALL, &snapshot) != ERROR_SUCCESS) {
        return;
      }

      // CREATE_NEW fails when anything carries the name, so the dump is not written through a link.
      const HANDLE dumpFile = CreateFileW(s_fallback.dumpTempPath, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (dumpFile == INVALID_HANDLE_VALUE) {
        freeFallbackSnapshot(snapshot);
        return;
      }

      MINIDUMP_EXCEPTION_INFORMATION exceptionInfo = {};
      exceptionInfo.ThreadId = s_fallback.crashedThreadId;
      exceptionInfo.ExceptionPointers = &s_fallback.exceptionPointers;
      exceptionInfo.ClientPointers = FALSE;

      MINIDUMP_CALLBACK_INFORMATION callbackInfo = {};
      callbackInfo.CallbackRoutine = fallbackDumpCallback;

      const BOOL dumpWritten = MiniDumpWriteDump(static_cast<HANDLE>(snapshot), GetCurrentProcessId(), dumpFile, kFallbackDumpType, &exceptionInfo, nullptr, &callbackInfo);
      CloseHandle(dumpFile);
      freeFallbackSnapshot(snapshot);

      if (!dumpWritten) {
        DeleteFileW(s_fallback.dumpTempPath);
        return;
      }

      // The next launch only looks for the final name, so it never sends a partial dump.
      MoveFileExW(s_fallback.dumpTempPath, s_fallback.dumpPath, MOVEFILE_REPLACE_EXISTING);

      // The next launch truncates the log before Sentry starts.
      // An entry that already carries the copy's name is removed first, so a file that was put
      // there is not taken for this session's log. The copy then fails when anything carries
      // the name again, so it is not written through a link.
      DeleteFileW(s_fallback.logCopyPath);
      CopyFileW(s_fallback.logSourcePath, s_fallback.logCopyPath, TRUE);
    }

    // Runs on its own thread because a dump cannot describe the thread that writes it.
    DWORD WINAPI runFallbackDumpThread(LPVOID) {
      WaitForSingleObject(s_fallback.dumpRequested, INFINITE);
      if (!s_fallback.stopping.load(std::memory_order_acquire)) {
        // The dump writer allocates. A thread that crashed inside the heap still holds the heap
        // lock while it waits for this thread, and this thread then never gets past this point.
        // The crashing thread only waits for the dump once it hears that the lock could be had.
        if (HeapLock(GetProcessHeap())) {
          HeapUnlock(GetProcessHeap());
        }
        SetEvent(s_fallback.heapAvailable);

        writeFallbackDump();
      }
      SetEvent(s_fallback.dumpFinished);
      return 0;
    }

    // Hands a crash to the dump thread and waits for the dump.
    void requestFallbackDump(EXCEPTION_POINTERS* pExceptionPointers) {
      // A filter that enters after teardown has begun uses none of the events, because teardown
      // may already have closed them.
      s_fallback.activeFilters.fetch_add(1);
      if (!s_fallback.tearingDown.load()) {
        if (!s_fallback.crashed.exchange(true)) {
          s_fallback.exceptionRecord = *pExceptionPointers->ExceptionRecord;
          s_fallback.exceptionContext = *pExceptionPointers->ContextRecord;

          // The copy leaves out what these refer to in the crashing thread:
          // a chained exception record, and the extended register state behind the context.
          s_fallback.exceptionRecord.ExceptionRecord = nullptr;
#if defined(CONTEXT_XSTATE)
          // CONTEXT_XSTATE shares the architecture bit with CONTEXT_CONTROL, which has to stay set.
          s_fallback.exceptionContext.ContextFlags &= ~(CONTEXT_XSTATE & ~CONTEXT_CONTROL);
#endif

          s_fallback.exceptionPointers.ExceptionRecord = &s_fallback.exceptionRecord;
          s_fallback.exceptionPointers.ContextRecord = &s_fallback.exceptionContext;
          s_fallback.crashedThreadId = GetCurrentThreadId();
          SetEvent(s_fallback.dumpRequested);
        }

        // A second crashing thread waits as well, so the process does not exit under the dump.
        // The dump thread itself can fault while it writes, and must not wait for its own dump.
        // No thread waits for a dump that the dump thread cannot write.
        if (GetCurrentThreadId() != s_fallback.dumpThreadId
            && WaitForSingleObject(s_fallback.heapAvailable, kFallbackHeapProbeTimeoutMs) == WAIT_OBJECT_0) {
          WaitForSingleObject(s_fallback.dumpFinished, kFallbackDumpTimeoutMs);
        }
      }
      s_fallback.activeFilters.fetch_sub(1);
    }

    LONG WINAPI fallbackCrashFilter(EXCEPTION_POINTERS* pExceptionPointers) {
      requestFallbackDump(pExceptionPointers);

      const LPTOP_LEVEL_EXCEPTION_FILTER previousFilter = s_fallback.previousFilter;
      return previousFilter != nullptr
        ? previousFilter(pExceptionPointers)
        : EXCEPTION_CONTINUE_SEARCH;
    }

    // Windows ends the process on heap corruption without calling the top-level filter.
    // Only a vectored handler sees the exception before that.
    LONG WINAPI fallbackHeapCorruptionHandler(EXCEPTION_POINTERS* pExceptionPointers) {
      if (pExceptionPointers->ExceptionRecord->ExceptionCode == STATUS_HEAP_CORRUPTION) {
        requestFallbackDump(pExceptionPointers);
      }
      return EXCEPTION_CONTINUE_SEARCH;
    }

    bool copyToPathBuffer(const std::filesystem::path& path, wchar_t (&buffer)[FallbackCrashHandler::kMaxPathLength]) {
      const std::wstring& pathString = path.native();
      if (pathString.size() >= FallbackCrashHandler::kMaxPathLength) {
        return false;
      }
      std::copy(pathString.begin(), pathString.end(), buffer);
      buffer[pathString.size()] = L'\0';
      return true;
    }

    void installFallbackCrashHandler() {
      const auto sessionDir = toAbsolutePath(getSentryDatabaseDir() / kPendingCrashDirName) / s_sessionId;
      const auto logSourcePath = toAbsolutePath(util::RtxFileSys::path(util::RtxFileSys::Logs) / kPendingLogFileName);

      if (!copyToPathBuffer(sessionDir, s_fallback.sessionDir)
          || !copyToPathBuffer(sessionDir / kPendingDumpTempFileName, s_fallback.dumpTempPath)
          || !copyToPathBuffer(sessionDir / kPendingDumpFileName, s_fallback.dumpPath)
          || !copyToPathBuffer(logSourcePath, s_fallback.logSourcePath)
          || !copyToPathBuffer(sessionDir / kPendingLogFileName, s_fallback.logCopyPath)) {
        Logger::warn("Sentry: the crash report path is too long, crashes will not be reported");
        return;
      }

      // Both folders are held open while the lock is made, so that it is made in the folders
      // that were checked. A link in place of either would lead the dump somewhere else.
      const auto pendingDir = sessionDir.parent_path();
      std::error_code ec;
      std::filesystem::create_directories(pendingDir, ec);
      HANDLE pendingDirHandle = INVALID_HANDLE_VALUE;
      HANDLE sessionDirHandle = INVALID_HANDLE_VALUE;
      if (openEntry(pendingDir, EntryKind::Folder, pendingDirHandle) == EntryKind::Folder) {
        std::filesystem::create_directory(sessionDir, ec);
        openEntry(sessionDir, EntryKind::Folder, sessionDirHandle);
      }
      if (sessionDirHandle == INVALID_HANDLE_VALUE) {
        if (pendingDirHandle != INVALID_HANDLE_VALUE) {
          CloseHandle(pendingDirHandle);
        }
        Logger::warn("Sentry: failed to create the crash report folder as a plain folder, crashes will not be reported");
        return;
      }

      // The lock tells another running instance that this folder is in use.
      // Windows deletes it when the process ends, however it ends.
      // CREATE_NEW fails when anything carries the lock's name, a link included.
      s_fallback.sessionLock = CreateFileW((sessionDir / kPendingLockFileName).c_str(), GENERIC_WRITE, 0, nullptr,
                                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);

      // The open lock keeps both folders in place from here on.
      CloseHandle(sessionDirHandle);
      CloseHandle(pendingDirHandle);

      // Another instance that scanned in between can have claimed the folder as a leftover one.
      // It owns the folder then, so this session must neither write into it nor delete it.
      if (s_fallback.sessionLock == INVALID_HANDLE_VALUE) {
        Logger::warn("Sentry: failed to lock the crash report folder, CPU crash reporting without the handler is disabled");
        return;
      }

      s_fallback.dumpRequested = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      s_fallback.heapAvailable = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      s_fallback.dumpFinished = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      if (s_fallback.dumpRequested != nullptr && s_fallback.heapAvailable != nullptr && s_fallback.dumpFinished != nullptr) {
        s_fallback.dumpThread = CreateThread(nullptr, 0, runFallbackDumpThread, nullptr, 0, &s_fallback.dumpThreadId);
      }

      // A filter invocation can be underway when the host unloads this module, and teardown cannot
      // wait for one that has not counted itself yet. The module stays loaded from here on.
      HMODULE module = nullptr;
      const bool modulePinned = s_fallback.dumpThread != nullptr
        && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                              reinterpret_cast<LPCWSTR>(&fallbackCrashFilter), &module);

      if (!modulePinned) {
        Logger::warn("Sentry: failed to set up the crash dump thread, crashes will not be reported");
        if (s_fallback.dumpThread != nullptr) {
          s_fallback.stopping.store(true, std::memory_order_release);
          SetEvent(s_fallback.dumpRequested);
          WaitForSingleObject(s_fallback.dumpThread, INFINITE);
          CloseHandle(s_fallback.dumpThread);
        }
        if (s_fallback.dumpRequested != nullptr) {
          CloseHandle(s_fallback.dumpRequested);
        }
        if (s_fallback.heapAvailable != nullptr) {
          CloseHandle(s_fallback.heapAvailable);
        }
        if (s_fallback.dumpFinished != nullptr) {
          CloseHandle(s_fallback.dumpFinished);
        }
        CloseHandle(s_fallback.sessionLock);
        std::filesystem::remove_all(sessionDir, ec);
        return;
      }

      s_fallback.previousFilter = SetUnhandledExceptionFilter(fallbackCrashFilter);
      s_fallback.heapCorruptionHandler = AddVectoredExceptionHandler(1, fallbackHeapCorruptionHandler);
      s_fallback.installed.store(true, std::memory_order_release);

      std::lock_guard<std::mutex> lock(s_sessionScopeMutex);
      saveSessionScope();
    }

    void removeFallbackCrashHandler() {
      if (!s_fallback.installed.exchange(false)) {
        return;
      }

      // The top-level filter stays registered. Another module can have registered its own since,
      // and Windows only tells which filter is current by replacing it, which would drop a filter
      // that is registered in that moment. The module is pinned, and once tearingDown is set the
      // filter does nothing but call the filter that was there before it.
      if (s_fallback.heapCorruptionHandler != nullptr) {
        RemoveVectoredExceptionHandler(s_fallback.heapCorruptionHandler);
        s_fallback.heapCorruptionHandler = nullptr;
      }

      // A filter that is inside, or a crash that was handed to the dump thread, still uses the
      // events and the session folder. They then stay for the rest of the process.
      // See activeFilters for why no filter can slip past this check.
      s_fallback.tearingDown.store(true);
      if (s_fallback.activeFilters.load() != 0 || s_fallback.crashed.load()) {
        return;
      }

      // The dump thread is idle. Without it, nothing signals the events any more.
      s_fallback.stopping.store(true, std::memory_order_release);
      SetEvent(s_fallback.dumpRequested);
      if (WaitForSingleObject(s_fallback.dumpThread, kFallbackDumpTimeoutMs) != WAIT_OBJECT_0) {
        return;
      }

      CloseHandle(s_fallback.dumpThread);
      CloseHandle(s_fallback.dumpRequested);
      CloseHandle(s_fallback.heapAvailable);
      CloseHandle(s_fallback.dumpFinished);

      CloseHandle(s_fallback.sessionLock);

      // A session that ends without a crash leaves nothing for the next launch.
      // Removing the parent folder only succeeds once no session folder is left in it.
      const std::filesystem::path sessionDir(s_fallback.sessionDir);
      std::error_code ec;
      std::filesystem::remove_all(sessionDir, ec);
      std::filesystem::remove(sessionDir.parent_path(), ec);
    }

    void closeReportFiles(const PendingCrash& crash) {
      for (const HANDLE file : { crash.dump, crash.log, crash.scope }) {
        if (file != INVALID_HANDLE_VALUE) {
          CloseHandle(file);
        }
      }
    }

    // Gives up a report without deleting it, so a later launch can handle it.
    void releasePendingCrash(const PendingCrash& crash) {
      closeReportFiles(crash);
      if (crash.claim != INVALID_HANDLE_VALUE) {
        CloseHandle(crash.claim);
      }
    }

    void releasePendingCrashes(const std::vector<PendingCrash>& crashes) {
      for (const auto& crash : crashes) {
        releasePendingCrash(crash);
      }
    }

    // Deletes a report's files while its claim is still held, then gives up the claim.
    // Removing a folder only succeeds once nothing is left in it.
    void removePendingCrash(const PendingCrash& crash) {
      // A file cannot be deleted while it is held open. Removing a link removes the link and
      // not what it points to, so a file that is swapped for one from here on does no harm.
      closeReportFiles(crash);
      std::error_code ec;
      for (const wchar_t* fileName : { kPendingDumpFileName, kPendingDumpTempFileName, kPendingLogFileName,
                                       kPendingScopeFileName, kPendingScopeTempFileName }) {
        std::filesystem::remove(crash.dir / fileName, ec);
      }
      if (crash.claim != INVALID_HANDLE_VALUE) {
        CloseHandle(crash.claim);
      }
      std::filesystem::remove(crash.dir, ec);
      std::filesystem::remove(crash.dir.parent_path(), ec);
    }

    void removePendingCrashes(const std::vector<PendingCrash>& crashes) {
      for (const auto& crash : crashes) {
        removePendingCrash(crash);
      }
    }

    // Claims and returns the earlier sessions that left a crash dump behind.
    // Removes the folders of earlier sessions that ended without one.
    std::vector<PendingCrash> findPendingCrashes() {
      std::vector<PendingCrash> crashes;
      std::vector<PendingCrash> endedSessions;

      // A claimed report is deleted later, possibly as late as shutdown.
      const auto pendingDir = toAbsolutePath(getSentryDatabaseDir() / kPendingCrashDirName);

      // The folder is held open for the scan. See openEntry().
      HANDLE pendingDirHandle = INVALID_HANDLE_VALUE;
      if (openEntry(pendingDir, EntryKind::Folder, pendingDirHandle) != EntryKind::Folder) {
        return crashes;
      }

      std::error_code ec;
      for (auto it = std::filesystem::directory_iterator(pendingDir, ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        PendingCrash crash;
        crash.dir = it->path();

        // Only a folder that a session made for itself is touched. It is named after the session.
        if (!parseSessionId(crash.dir.filename().native(), crash.sessionId) || crash.sessionId == s_sessionId) {
          continue;
        }

        // The session's folder is held open while the lock is opened, so that the lock is
        // opened in the folder that was checked.
        HANDLE sessionDirHandle = INVALID_HANDLE_VALUE;
        if (openEntry(crash.dir, EntryKind::Folder, sessionDirHandle) != EntryKind::Folder) {
          continue;
        }

        // Opening the lock without sharing fails while a running session owns the folder,
        // and while another instance is handling its report. A link under the lock's name is
        // opened itself and not followed.
        crash.claim = CreateFileW((crash.dir / kPendingLockFileName).c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);

        // The open lock keeps the session's folder in place from here on.
        CloseHandle(sessionDirHandle);
        if (crash.claim == INVALID_HANDLE_VALUE) {
          continue;
        }

        // The report's files stay open until the report is given up or deleted.
        const EntryKind dumpKind = openEntry(crash.dir / kPendingDumpFileName, EntryKind::File, crash.dump);
        if (dumpKind == EntryKind::Missing) {
          // The session ended without a crash.
          endedSessions.push_back(crash);
          continue;
        }
        const auto isFileOrMissing = [](EntryKind kind) {
          return kind == EntryKind::File || kind == EntryKind::Missing;
        };
        if (dumpKind != EntryKind::File
            || !isFileOrMissing(openEntry(crash.dir / kPendingLogFileName, EntryKind::File, crash.log))
            || !isFileOrMissing(openEntry(crash.dir / kPendingScopeFileName, EntryKind::File, crash.scope))) {
          // A link is not followed, and a file that cannot be opened now may open later.
          // Nothing of the report is sent or deleted.
          Logger::warn(str::format("Sentry: the crash report of session ", crash.sessionId,
                                   " has an entry that is not a plain file or cannot be opened, it is kept for a later launch"));
          releasePendingCrash(crash);
          continue;
        }
        crashes.push_back(crash);
      }

      // The claims keep the folder in place for the reports that are returned, and removing
      // the folder of the last ended session removes this one as well.
      CloseHandle(pendingDirHandle);
      removePendingCrashes(endedSessions);
      return crashes;
    }

    // Queues one crash report with the scope of the session that crashed.
    // Returns false when Sentry could not capture it.
    // The caller must hold s_sentryMutex and have user consent.
    bool sendPendingCrash(const PendingCrash& crash) {
      // The report's files have been held open since they were checked, so the paths below
      // still lead to them, however long the dialog was open.
      const SavedScope crashedScope = crash.scope != INVALID_HANDLE_VALUE
        ? loadSavedScope(crash.dir / kPendingScopeFileName)
        : SavedScope();

      for (const auto& [key, value] : crashedScope.tags) {
        sentry_set_tag(key.c_str(), value.c_str());
      }
      for (const auto& [key, value] : crashedScope.contexts) {
        setStringContext(key, value);
      }
      sentry_set_tag(kSessionIdTag, crash.sessionId.c_str());
      if (!crashedScope.release.empty()) {
        sentry_set_release(crashedScope.release.c_str());
      }
      if (!crashedScope.found) {
        // The report then carries the release and the tags of this launch, which can be a
        // different version from the one that crashed.
        sentry_set_tag(kScopeUncertainTag, "true");
      }

      sentry_clear_attachments();
      if (crash.log != INVALID_HANDLE_VALUE) {
        sentry_attach_filew((crash.dir / kPendingLogFileName).c_str());
      }

      // A nil id means that nothing was queued.
      const sentry_uuid_t eventId = sentry_capture_minidumpw((crash.dir / kPendingDumpFileName).c_str());
      const bool captured = !sentry_uuid_is_nil(&eventId);
      if (captured) {
        char eventIdStr[37] = {};
        sentry_uuid_as_string(&eventId, eventIdStr);
        Logger::info(str::format("Sentry: queued the crash report of session ", crash.sessionId, " as event ", eventIdStr));
      } else {
        Logger::warn(str::format("Sentry: failed to capture the crash report of session ", crash.sessionId, ", it is kept for the next launch"));
      }

      // The capture has read the files, and the scope returns to the current session.
      sentry_clear_attachments();
      sentry_remove_tag(kScopeUncertainTag);
      for (const auto& [key, value] : crashedScope.tags) {
        sentry_remove_tag(key.c_str());
      }
      for (const auto& [key, value] : crashedScope.contexts) {
        sentry_remove_context(key.c_str());
      }
      return captured;
    }

    // Puts the current session's scope back after the report of an earlier one was captured.
    // The caller must hold s_sentryMutex.
    void restoreSessionScope() {
      {
        std::lock_guard<std::mutex> scopeLock(s_sessionScopeMutex);
        for (const auto& [key, value] : s_sessionTags) {
          sentry_set_tag(key.c_str(), value.c_str());
        }
        for (const auto& [key, value] : s_sessionContexts) {
          setStringContext(key, value);
        }
        sentry_set_tag(kSessionIdTag, s_sessionId.c_str());
        sentry_set_release(s_sessionRelease.c_str());
      }
      for (const auto& logPath : findSessionLogs()) {
        sentry_attach_filew(logPath.c_str());
      }
    }

    // Takes over the claims of the given reports.
    void sendPendingCrashes(const std::vector<PendingCrash>& crashes) {
      if (crashes.empty()) {
        return;
      }

      std::lock_guard<std::mutex> lock(s_sentryMutex);

      // Only a report that Sentry captured may be deleted. The others stay for the next launch.
      // The scope is put back after each report, so a report without a saved scope starts from
      // this launch's scope and not from what the report before it left.
      std::vector<PendingCrash> capturedCrashes;
      for (const auto& crash : crashes) {
        if (sendPendingCrash(crash)) {
          capturedCrashes.push_back(crash);
        } else {
          releasePendingCrash(crash);
        }
        restoreSessionScope();
      }

      if (capturedCrashes.empty()) {
        return;
      }

      // A queued report only exists in memory, and a process that crashes on every launch may
      // not live long enough to upload it. A finished flush means it was sent or cached on disk.
      // Otherwise the dump stays until shutdown() has closed Sentry, which persists the queue.
      if (sentry_flush(kPendingCrashFlushTimeoutMs) == 0) {
        removePendingCrashes(capturedCrashes);
      } else {
        s_queuedCrashes = capturedCrashes;
      }
    }

  }  // namespace

  void initialize(const char* version) {
    if (s_sentryInitialized.load(std::memory_order_acquire)) {
      return;
    }

    const auto dllDir = std::filesystem::path(env::getDllDirectory());
    if (dllDir.empty()) {
      Logger::warn("Sentry: failed to get DLL directory for handler path");
      return;
    }

    const std::string sentryDbPathUtf8 = pathToUtf8(getSentryDatabaseDir());
    const auto handlerPath = dllDir / "crashpad_handler.exe";
    const std::string handlerPathUtf8 = pathToUtf8(handlerPath);

    const auto createOptions = [&]() {
      sentry_options_t* options = sentry_options_new();
      setSentryOptionsCommon(options, sentryDbPathUtf8.c_str(), handlerPathUtf8.c_str());
      sentry_options_set_release(options, version);
      sentry_options_set_environment(options, REMIX_SENTRY_ENVIRONMENT);
      // We must use Sentry's built-in consent gate rather than disabling it and checking
      // LocalData ourselves. With require_user_consent = 0, sentry_init() uploads any
      // pending crash reports immediately — before we could check LocalData or show a
      // dialog. The consent gate lets Sentry capture crashes locally regardless, and only
      // upload when we explicitly call sentry_user_consent_give() after confirming the
      // user's permission via LocalData.
      sentry_options_set_require_user_consent(options, 1);
      sentry_options_set_shutdown_timeout(options, kSentryShutdownTimeoutMs);

      // Sentry has no symbols for development builds, so a dump beyond the call stack buys nothing
      // there. SMART adds the heap memory referenced from the stack and registers. There is no meson
      // option for this; define REMIX_SENTRY_FORCE_SMART_MINIDUMP=1 in the compiler flags to force it.
      constexpr bool kIsDevelopmentEnvironment = std::string_view(REMIX_SENTRY_ENVIRONMENT) == "development";
      constexpr bool kForceSmartMinidump = REMIX_SENTRY_FORCE_SMART_MINIDUMP != 0;
      sentry_options_set_minidump_mode(options,
          (kIsDevelopmentEnvironment && !kForceSmartMinidump) ? SENTRY_MINIDUMP_MODE_STACK_ONLY
                                                              : SENTRY_MINIDUMP_MODE_SMART);

      // Attachments are read at crash time by the Crashpad handler (not at init), so the logs
      // from the session that crashed are what get uploaded. Content is read when the report is
      // built; any unwritten log buffer at crash time may be missing from the attachment.
      for (const auto& logPath : findSessionLogs()) {
        sentry_options_add_attachmentw(options, logPath.c_str());
      }
      return options;
    };

    bool useHandler = false;
    if (!startSentry(handlerPath, createOptions, useHandler)) {
      Logger::warn("Sentry: failed to initialize crash reporting");
      return;
    }
    s_sentryInitialized.store(true, std::memory_order_release);
    Logger::info(useHandler
      ? "Sentry: crash reporting initialized"
      : "Sentry: crash reporting initialized without the crash handler, crashes are reported on the next launch");

    std::lock_guard<std::mutex> lock(s_sentryMutex);

    {
      std::lock_guard<std::mutex> scopeLock(s_sessionScopeMutex);
      s_sessionRelease = version;
    }

    // The "App Startup" transaction measures time-to-first-frame. The transaction is
    // lightweight (no log file attachments) and is finished from onFirstFrame(). Tags set on the
    // global scope (app_folder, gpu, game, etc.) are merged in at finish time.
    const std::string appFolder = std::filesystem::path(env::getExePath()).parent_path().filename().string();
    sentry_set_tag("app_folder", appFolder.c_str());
    recordSessionTag("app_folder", appFolder);

    // Per-session correlation id: logged once here to remix-dxvk.log AND attached as a searchable
    // Sentry tag. If a user shares their log (e.g. on a GitHub issue), search Sentry for
    // "session_id:<id>" to find the matching crash report. It must be logged at startup because the
    // id cannot be reliably written from inside a crash. The tag is stripped while the usage-tracking
    // transaction is sent (see finishStartupTransaction) so crash reports are not linkable to it.
    sentry_uuid_t sessionUuid = sentry_uuid_new_v4();
    char sessionIdStr[37] = {};
    sentry_uuid_as_string(&sessionUuid, sessionIdStr);
    s_sessionId = sessionIdStr;
    sentry_set_tag(kSessionIdTag, sessionIdStr);
    Logger::info(str::format("Sentry session id (Use this to search for uploaded crash reports): ", sessionIdStr));

    // Under the bridge, the bridge client owns crash handling for the server process.
    if (!useHandler && !env::isRemixBridgeActive()) {
      installFallbackCrashHandler();
    }

    // The "App Startup" transaction counts from here. See finishStartupTransaction().
    const auto sinceEpoch = std::chrono::system_clock::now().time_since_epoch();
    s_startupTimestampUs.store(
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(sinceEpoch).count()),
      std::memory_order_release);

    if (isAutomationMode()) {
      sentry_user_consent_give();
    } else {
      syncConsentFromUserSettingsUnlocked();
    }
  }

  bool showCrashReportDialogIfNeeded() {
    if (!isSentryActive()) {
      return false;
    }
    // Sentry only knows about a crash that its backend recorded.
    // Without the handler, a crash leaves a dump for a later launch to find instead. A launch
    // that has the handler looks as well, because the handler can come back, for example once
    // security software lets it through.
    const bool backendCrashed = sentry_get_crashed_last_run() == 1;
    const std::vector<PendingCrash> pendingCrashes = findPendingCrashes();
    if (!backendCrashed && pendingCrashes.empty()) {
      return false;
    }

    // Sentry reports the backend's crash on every launch until its marker is cleared. The marker
    // is cleared once the crash has been dealt with, so that the next launch does not ask again.
    const auto clearBackendCrash = [backendCrashed]() {
      if (backendCrashed) {
        sentry_clear_crashed_last_run();
      }
    };

    // Under the bridge, the bridge client owns the post-crash dialog and upload: it detects the
    // server crash immediately when the server process exits and prompts there. Clear the
    // crashed-last-run flag and stay silent so the user is not prompted a second time on the
    // next launch.
    if (env::isRemixBridgeActive()) {
      clearBackendCrash();
      releasePendingCrashes(pendingCrashes);
      return false;
    }

    if (isAutomationMode()) {
      clearBackendCrash();
      sendPendingCrashes(pendingCrashes);
      return true;
    }

    const bool hasPermission = LocalData::app().get<bool>(kAllowCrashReportingKey, false);

    // With permission, the backend uploads its report at crash time, so the dialog only informs.
    // A pending report has not left the machine yet, so the user can still have it deleted.
    const bool hasUnsentReport = !pendingCrashes.empty();
    const std::wstring message = buildCrashReportMessage(
      hasUnsentReport ? CrashPromptKind::CpuNextLaunchUnsent : CrashPromptKind::CpuNextLaunch, hasPermission,
      false, static_cast<uint32_t>(pendingCrashes.size()));

    if (hasPermission && !hasUnsentReport) {
      MessageBoxW(nullptr, message.c_str(), kCrashReportDialogTitle, MB_OK | MB_ICONINFORMATION);
      clearBackendCrash();
      return true;
    }

    const int result = MessageBoxW(nullptr, message.c_str(), kCrashReportDialogTitle, MB_YESNO | MB_ICONQUESTION);

    if (result != IDYES && result != IDNO) {
      // Windows could not show the dialog, so nobody answered it. Nothing is sent or deleted,
      // and the backend's crash marker stays, so a later launch asks again.
      Logger::warn("Sentry: failed to show the crash report dialog, nothing is sent or deleted and a later launch asks again");
      releasePendingCrashes(pendingCrashes);
      return hasPermission;
    }
    clearBackendCrash();

    if (result == IDYES) {
      if (!hasPermission) {
        LocalData::app().set(kAllowCrashReportingKey, true);
        LocalData::app().save();
        sentry_user_consent_give();
      }
      sendPendingCrashes(pendingCrashes);
      return true;
    }

    // Sentry's own folders are only emptied when permission was never given. They then hold the
    // report that its backend recorded, which the user has just declined. With permission, the
    // backend sent that report when the crash happened, and the folders hold reports of earlier
    // launches that still wait to be sent.
    if (backendCrashed && !hasPermission) {
      clearPendingCrashReports();
    }
    removePendingCrashes(pendingCrashes);

    // Deleting the pending reports leaves a permission that was given earlier in place.
    return hasPermission;
  }

  void onFirstFrame() {
    if (!isSentryActive()) {
      return;
    }
    finishStartupTransaction();
  }

  void shutdown() {
    if (s_shutdownDone.load(std::memory_order_acquire)) {
      return;
    }
    // Finish the startup transaction before marking shutdown (covers exit before first present).
    finishStartupTransaction();
    if (s_shutdownDone.exchange(true)) {
      return;
    }
    if (s_sentryInitialized.exchange(false, std::memory_order_acq_rel)) {
      std::lock_guard<std::mutex> lock(s_sentryMutex);
      sentry_close();
      removePendingCrashes(s_queuedCrashes);
      s_queuedCrashes.clear();
    }
    removeFallbackCrashHandler();
  }

  void syncConsentFromUserSettings() {
    if (!isSentryActive()) {
      return;
    }
    std::lock_guard<std::mutex> lock(s_sentryMutex);
    syncConsentFromUserSettingsUnlocked();
  }

  void addBreadcrumb(const std::string& category, const std::string& message, int level) {
    if (!isSentryActive()) {
      return;
    }
    sentry_value_t crumb = sentry_value_new_breadcrumb(nullptr, message.c_str());
    sentry_value_set_by_key(crumb, "category", sentry_value_new_string(category.c_str()));
    sentry_value_set_by_key(crumb, "level", sentry_value_new_int32(level));
    sentry_add_breadcrumb(crumb);
  }

  void setTag(const std::string& key, const std::string& value) {
    if (!isSentryActive()) {
      return;
    }
    sentry_set_tag(key.c_str(), value.c_str());
    recordSessionTag(key, value);
  }

  void removeTag(const std::string& key) {
    if (!isSentryActive()) {
      return;
    }
    sentry_remove_tag(key.c_str());
    forgetSessionTag(key);
  }

  void setContext(const std::string& key, const std::string& value) {
    if (!isSentryActive()) {
      return;
    }
    setStringContext(key, value);
    recordSessionContext(key, value);
  }


  void setVulkanLayersAndExtensionsContext(const std::vector<std::string>& layerNames,
                                          const std::vector<std::string>& extensionNames) {
    if (!isSentryActive()) {
      return;
    }
    setContextList("vulkan_instance_layers", "layers", layerNames);
    setContextList("vulkan_instance_extensions", "extensions", extensionNames);

    bool hasSteam = false;
    bool hasAny = false;
    constexpr const char* steamOverlayKeyword = "steam_overlay";
    constexpr const char* anyOverlayKeywords[] = {
        "overlay", "reshade", "capture", "renderdoc"
    };

    for (const auto& name : layerNames) {
      const std::string nameLower = toLower(name);
      if (nameLower.find(steamOverlayKeyword) != std::string::npos) {
        hasSteam = true;
        break;
      }
      for (const char* kw : anyOverlayKeywords) {
        if (nameLower.find(kw) != std::string::npos) {
          hasAny = true;
          break;
        }
      }
    }
    if (!hasAny) {
      for (const auto& name : extensionNames) {
        const std::string nameLower = toLower(name);
        for (const char* kw : anyOverlayKeywords) {
          if (nameLower.find(kw) != std::string::npos) {
            hasAny = true;
            break;
          }
        }
        if (hasAny) {
          break;
        }
      }
    }

    setTag("has_steam_overlay", hasSteam ? "true" : "false");
    setTag("has_any_overlay", (hasSteam || hasAny) ? "true" : "false");
  }

  void runUploadHelper(const char* sentryDatabasePathUtf8, const char* crashType) {
    if (!isAllowedSentryDatabasePath(sentryDatabasePathUtf8)) {
      Logger::warn("Sentry: rejected upload request with invalid database path");
      return;
    }
    // This runs in the short-lived "--sentry-upload-only" helper process, which the bridge
    // launches only after the user has consented to uploading. Its job is to send any crash reports
    // held in the offline cache (see setSentryOptionsCommon: cache_keep + http_retry). Granting
    // consent below is what triggers sending reports cached while consent was absent.
    const std::filesystem::path sentryDbDir(sentryDatabasePathUtf8);

    const auto dllDir = std::filesystem::path(env::getDllDirectory());
    if (dllDir.empty()) {
      Logger::warn("Sentry: failed to get DLL directory for handler path");
      return;
    }

    // Dedicated log for the helper, so a headless upload can be diagnosed after the fact. Uses a
    // fresh file each run (survives game relaunches, unlike bridge64.log which is truncated).
    const std::filesystem::path uploadLogPath = sentryDbDir.parent_path() / "crash-upload.log";
    s_uploadLogFile = _wfopen(uploadLogPath.wstring().c_str(), L"w");

    if (s_uploadLogFile != nullptr) {
      // Timestamped header + crash type so each upload session is distinguishable (this file is
      // recreated each run, but a header still helps when it is copied/collected out of context).
      SYSTEMTIME st = {};
      GetLocalTime(&st);
      fprintf(s_uploadLogFile, "--- crash-upload: type=%s, time=%04d-%02d-%02d %02d:%02d:%02d ---\n",
              (crashType != nullptr && crashType[0] != '\0') ? crashType : "unknown",
              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
      // Record the cached crash envelopes we are about to send. Their filenames embed the Sentry
      // event id (e.g. <timestamp>-00-<event-uuid>.envelope), correlating this upload to a specific
      // crash so a report on the Sentry side can be traced back to a user's local log.
      std::error_code ec;
      const std::filesystem::path cacheDir = sentryDbDir / "cache";
      for (auto it = std::filesystem::directory_iterator(cacheDir, ec);
           !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (it->path().extension() == ".envelope") {
          fprintf(s_uploadLogFile, "--- pending crash envelope: %s ---\n",
                  it->path().filename().string().c_str());
        }
      }
      fflush(s_uploadLogFile);
    }

    const auto handlerPath = dllDir / "crashpad_handler.exe";
    const std::string handlerPathUtf8 = pathToUtf8(handlerPath);

    const auto createOptions = [&]() {
      sentry_options_t* options = sentry_options_new();
      setSentryOptionsCommon(options, sentryDatabasePathUtf8, handlerPathUtf8.c_str());
      if (s_uploadLogFile != nullptr) {
        sentry_options_set_debug(options, 1);
        sentry_options_set_logger(options, uploadHelperLogger, s_uploadLogFile);
        // Log at INFO and above only: this keeps the high-level upload breadcrumbs while dropping the
        // verbose DEBUG lines, which also avoids logging the ingest URL (it carries the DSN key).
        sentry_options_set_logger_level(options, SENTRY_LEVEL_INFO);
      }
      sentry_options_set_require_user_consent(options, 1);
      return options;
    };

    // The runtime can have cached a GPU crash report without the handler, so the helper has to
    // start without it as well.
    bool useHandler = false;
    if (startSentry(handlerPath, createOptions, useHandler)) {
      std::lock_guard<std::mutex> lock(s_sentryMutex);
      // Granting consent schedules sending any envelopes cached while consent was revoked (this
      // relies on http_retry being enabled in setSentryOptionsCommon).
      sentry_user_consent_give();
      sentry_flush(kSentryUploadHelperFlushTimeoutMs);
      sentry_close();
    } else {
      Logger::warn("Sentry: upload helper sentry_init() failed");
    }

    if (s_uploadLogFile != nullptr) {
      fclose(s_uploadLogFile);
      s_uploadLogFile = nullptr;
    }
  }

  void queueGpuCrashReport(const char* dumpFilePathUtf8, const AftermathCrashInfo& crashInfo) {
    const bool hasDump = dumpFilePathUtf8 != nullptr && dumpFilePathUtf8[0] != '\0'
                      && std::filesystem::exists(dumpFilePathUtf8);
    std::lock_guard<std::mutex> lock(s_gpuCrashQueueMutex);
    s_pendingGpuCrashPath = hasDump ? dumpFilePathUtf8 : "";
    s_pendingGpuCrashInfo = crashInfo;
  }

  void processPendingGpuCrashReports(bool memoryExhausted) {
    if (!isSentryActive()) {
      return;
    }

    // The dump path may be empty: Aftermath produces it, so if Aftermath is disabled or failed there
    // is no dump. We still report the GPU crash, just without the dump attachment.
    std::string dumpPath;
    AftermathCrashInfo crashInfo;
    {
      std::lock_guard<std::mutex> lock(s_gpuCrashQueueMutex);
      dumpPath = std::move(s_pendingGpuCrashPath);
      crashInfo = std::move(s_pendingGpuCrashInfo);
      s_pendingGpuCrashPath.clear();
      s_pendingGpuCrashInfo = AftermathCrashInfo();
    }
    if (!dumpPath.empty() && !std::filesystem::exists(dumpPath)) {
      dumpPath.clear();
    }

    {
      std::lock_guard<std::mutex> lock(s_sentryMutex);
      if (isSentryActive()) {
        // Under the bridge, the bridge client shows the post-crash consent dialog and its upload
        // helper sends the report once consent is granted (or clears it on "No"). So we must capture
        // the GPU event even without current consent - require_user_consent gates the actual send and
        // caches the event until consent is given, mirroring how crashpad captures CPU crashes
        // unconditionally. Without the bridge there is no later upload opportunity, so we only capture
        // if the user consents at the dialog promptGpuCrashConsent() shows here.
        const bool bridgeActive = env::isRemixBridgeActive();
        const bool consentGranted = promptGpuCrashConsent(memoryExhausted);
        if (consentGranted || bridgeActive) {
          if (consentGranted) {
            sentry_user_consent_give();
          }
          captureGpuCrashReport(dumpPath.empty() ? nullptr : dumpPath.c_str(), crashInfo, consentGranted);
        }
      }
    }
  }

} // namespace sentry
} // namespace dxvk

#else

// Sentry disabled (e.g. debug build): no-op implementations so callers link without Sentry libs.

namespace dxvk {
namespace sentry {

  void initialize(const char*) {}

  bool showCrashReportDialogIfNeeded() {
    return false;
  }

  void shutdown() {}

  void syncConsentFromUserSettings() {}

  void addBreadcrumb(const std::string&, const std::string&, int) {}

  void setTag(const std::string&, const std::string&) {}

  void removeTag(const std::string&) {}

  void setContext(const std::string&, const std::string&) {}

  void setVulkanLayersAndExtensionsContext(const std::vector<std::string>&, const std::vector<std::string>&) {}

  void onFirstFrame() {}

  void runUploadHelper(const char*, const char*) {}

  void queueGpuCrashReport(const char*, const AftermathCrashInfo&) {}

  void processPendingGpuCrashReports(bool) {}

} // namespace sentry
} // namespace dxvk

#endif
