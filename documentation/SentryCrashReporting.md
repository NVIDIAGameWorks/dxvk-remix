# Sentry Crash Reporting

## 1. For Users

### What data is collected

When RTX Remix crashes, the following is captured and may be uploaded if you give permission:

- **Crash data**: Stack trace, thread state, memory snapshot (minidump), and similar information from the moment of the crash.
- **Log files**: If present, `remix-dxvk.log`, `bridge32.log`, and `bridge64.log` from your RTX Remix logs folder are attached to the report.
- **Extra context**: The runtime may attach breadcrumbs (recent actions), tags (e.g. GPU, game name), and other debugging data that developers have added in code.

Nothing is sent to the internet until you grant permission.

### When reports are uploaded

- **Only after you say Yes** to the crash report permission dialog, or if you have enabled "Allow crash data reporting" in the Permissions tab.
- A crash that happens **before** you have granted permission is kept locally and uploaded once you grant permission (e.g. by clicking Yes on the dialog, or enabling the Permissions-tab checkbox).
- If you say **No** on the post-crash dialog, the pending crash data is deleted from disk and never sent.
- Turning the Permissions-tab setting off stops future uploads.

### When you see the permission dialog

- **x86 games** (x86 game → bridge → x64 Remix): The bridge shows the dialog **immediately** after the x64 Remix process crashes; if you choose Yes, it uploads the report.
- **x64 games** (game loads dxvk-remix directly): The permission dialog appears on the **next** launch after a crash. If permission was already granted, it informs you that data was uploaded; otherwise it asks for permission.
- **x64 games without `crashpad_handler.exe`**: The permission dialog appears on the **next** launch after a crash, and it asks even if permission was already granted.

### Where data is stored before upload

- Crash data is stored **locally** under `rtx-remix/logs/.sentry-native/` (next to other Remix logs).
- Size is typically under 10 MB. Data there is removed after a successful upload, or when you decline to upload the crash.
- You can delete this folder while the game is not running; Remix will recreate it. Any pending reports not yet uploaded will be lost.

### How to control upload permission

- **First-use guide**: On first launch, RTX Remix shows a welcome popup with checkboxes for crash and performance data collection. Your choices are saved to `%LOCALAPPDATA%\NVIDIA\RTXRemix\user_settings\`.
- **Crash dialog**: After a crash, if you haven't granted permission, Remix asks whether you'd like to allow crash data uploads. Choosing **Yes** enables uploads; **No** clears pending data without uploading.
- **User menu (Permissions tab)**: Use the "Allow crash data reporting" checkbox to grant or revoke permission at any time.
- **File**: Permission is stored in `%LOCALAPPDATA%\NVIDIA\RTXRemix\user_settings\<hash>.conf`. Sentry's internal consent file (`.sentry-native/user-consent`) is kept in sync automatically.


---

## 2. For Remix Developers (Adding Data to Reports)

Use `#include "util_sentry.h"` and the `dxvk::sentry::` helpers when you want to add data that will be attached to the next crash (or to a non-fatal message). Choose the right API for how the data will be used in Sentry.

| Function | Use when |
|----------|----------|
| **addBreadcrumb(category, message, level)** | Recording a step the app took (e.g. "Loaded texture X", "Started frame"). Stored in a small ring buffer and attached to the **next** crash. Not sent by itself. Levels: -2=trace, -1=debug, 0=info, 1=warning, 2=error, 3=fatal. |
| **setTag(key, value)** | You need to **filter or group** by this value in Sentry (e.g. GPU vendor, game name, API). Keep keys and values short and stable; tags are indexed. |
| **setContext(key, value)** | You need **debugging detail** on the event page but don’t need to search by it (e.g. long device strings, config snippets). Not used as filters. |

**Examples**

- Breadcrumb: `sentry::addBreadcrumb("rendering", "Starting frame render");`
- Tag (filterable): `sentry::setTag("gpu_vendor", "NVIDIA");`
- Context (detail only): `sentry::setContext("graphics", "RTX 4090, Driver 535.98");`

`setUser` is not exposed; use tags or context for user-related metadata if needed.

### Integration identity

An integration can add its own tags with `rtx.crashReporting.sentryTags`, written as `key=value` pairs separated by semicolons:

`rtx.crashReporting.sentryTags = game=rtx-remix-minecraft;version=0.1.1;commit=d5f4a4b;mc_version=1.21.1;loader=fabric`

- `game` replaces the executable name (`java.exe` for Minecraft). Without it, `game` stays the executable name.
- Up to 8 tags. Keys are 1 to 32 characters from `a-z 0-9 _`. Values are 1 to 64 characters from `A-Z a-z 0-9 . _ - +`.
- Keys the runtime sets itself and the Sentry event-field names in `kReservedTagKeys` and `kReservedTagKeyPrefixes` (`src/util/util_sentry_tags.h`) are reserved. Rejected entries are skipped and logged.

Set the option in `rtx.conf`, or with `SetConfigVariable` once the runtime has started: after `remixapi_Startup` returns, or through the bridge once `remixapi_InitializeLibrary` succeeds, which needs the game to have called `Direct3DCreate9` or `Direct3DCreate9Ex`. An earlier call is dropped, because the option layers are created when the runtime starts.

A `SetConfigVariable` change takes effect when options are next resolved, at the end of the current frame. An empty value through `SetConfigVariable` leaves the current tags in place, because the config parser ignores empty strings. Save Settings does not write the option to `user.conf`, so it cannot copy one build's tags into it. A value already in `user.conf` is kept and still overrides `rtx.conf`.

`CrashReportTags::onChange()` sets the tags when `RtxOptions::Create()` forces the initial callbacks and again whenever the option changes. A value from `rtx.conf` also reaches the App Startup transaction. A `SetConfigVariable` value reaches it only when options resolve before the first present, which does not happen when the runtime shuts down first or the GPU has no ray tracing support. Keys dropped from a later value are removed from the scope. The Sentry `environment` stays the compile-time value.

When the runtime sets a new tag, add its key to `kReservedTagKeys` in `src/util/util_sentry_tags.h`, unless it matches a prefix in `kReservedTagKeyPrefixes`. Otherwise an integration can override it.

---

## 3. Integration Reference (Engineers / Modifying the System)

**Where the integration lives and what does what**

- **`src/util/util_local_data.cpp` and `.h`** — The single source of truth for data-collection permission, exposed as `LocalData::app()`. `allowCrashReporting` and `allowUsageTracking` are stored in `%LOCALAPPDATA%\NVIDIA\RTXRemix\user_settings\<hash>.conf` (the key names are defined as `sentry::kAllowCrashReportingKey` / `kAllowUsageReportingKey` in `util_sentry.h`). Sentry's internal consent state is synced from these via `sentry::syncConsentFromUserSettings()`.

- **`src/dxvk/imgui/dxvk_imgui_first_use_guide.cpp`** — Welcome popup with permission checkboxes. Calls `sentry::syncConsentFromUserSettings()` after saving settings changes.

- **`src/util/util_sentry.cpp` and `.h`** — All Sentry behavior lives here: init (database under the RTX Remix logs dir, handler next to the calling module), the shared options (`setSentryOptionsCommon`: DSN, offline caching, metrics/logs disabled — see below), consent dialog, declining (deleting crash data via `clearPendingCrashReports()`), shutdown, and `runUploadHelper`. The file operations of declining are in `util_sentry_database.h` (`removeCrashDataFromDatabase()`), which uses nothing of the SDK, so `test_sentry_database` can test them. The DSN is in this file. No other module links Sentry or contains Sentry config.

- **`src/d3d9/d3d9_main.cpp`** — Entry points only. The `ONCE` block in `CreateD3D9()` calls `sentry::initialize()` and `showCrashReportDialogIfNeeded()` (so the consent prompt can appear even if the game crashes every launch). `showCrashReportDialogIfNeeded()` returns silently when running under the bridge (`env::isRemixBridgeActive()`), because the bridge client owns that dialog — this avoids a double prompt. When the game is exiting or the session is ending, **`src/d3d9/d3d9_swapchain.cpp`** calls `sentry::shutdown()` from **D3D9WindowProc** on **WM_DESTROY** (normal window close) or **WM_ENDSESSION** (logoff/system shutdown; Windows does not send WM_DESTROY in that case). The export `RtxSentryRunUploadHelper` is a thin wrapper that calls `sentry::runUploadHelper`; it exists so the bridge upload-only helper can trigger upload without linking Sentry.

- **`bridge/src/client/d3d9_lss.cpp`** — When the Remix process exits unexpectedly, the client shows the crash dialog (`promptCrashReportAndApplyChoice()`). It reads `allowCrashReporting` from the UserSettings file in `%LOCALAPPDATA%` (same path logic as the runtime: xxHash of the canonical game root path, via `dxvk::perGameConfigFileName()`). If the user already had permission, it informs them and triggers upload. If not, it asks for permission. On Yes, it records consent (`Config::setUserSetting`) and launches the server with `--sentry-upload-only`. On No, it deletes the pending crash data (`clearPendingCrashData()` — reports, attachments, offline cache, and `.run` dirs). The runtime's `clearPendingCrashReports()` deletes the same data, but it runs inside a session that can still crash, so it keeps the `reports` and `attachments` folders themselves and every run that is in use. The bridge's copy removes those as well.

- **`bridge/src/server/main.cpp`** — At startup it checks for `--sentry-upload-only`; if present it skips full runtime init, loads d3d9, calls the `RtxSentryRunUploadHelper` export, and exits. The bridge does not link Sentry; all config is in d3d9.

**Consent flow (runtime vs bridge)**

`UserSettings` (stored in `%LOCALAPPDATA%`) is the canonical source of permission. Both the runtime and the bridge read this file directly (the per-game filename is `xxHash(canonical game root path).conf`, computed by the header-only `dxvk::perGameConfigFileName()`). Sentry's internal consent is synced from UserSettings at runtime init so that Sentry's upload gate stays consistent.

When running with the bridge, the bridge process can immediately detect crashes and show a dialog. When running without the bridge, there is no process left after a crash, so the dialog is shown on the next launch.

The bridge popup is implemented in `bridge/src/client/d3d9_lss.cpp` (`promptCrashReportAndApplyChoice()`). The runtime popup is implemented in `src/util/util_sentry.cpp` (`showCrashReportDialogIfNeeded()`), invoked from `d3d9_main.cpp` on the next init (and suppressed under the bridge).

**Consent-aware offline caching (why deferred consent works)**

This is the mechanism that lets a user grant permission *after* a crash and still have that crash uploaded. It is configured in `setSentryOptionsCommon()`:

- `sentry_options_set_cache_keep(options, SENTRY_CACHE_KEEP_OFFLINE)` and `sentry_options_set_http_retry(options, 1)`.

With these, a crash captured while consent is absent is not discarded: the crashpad backend converts the completed report into a Sentry envelope in `.sentry-native/cache/`, and the retry module sends it once consent is given (`sentry_user_consent_give()`, which the upload helper calls). This requires **sentry-native ≥ 0.14** with the crashpad-backend consent-caching support; the repo ships **0.15.3** (see `packman-external.xml`). Before this, crashpad marked such reports "completed/skipped" and they were lost — no amount of enabling uploads afterward could recover them.

The upload-only helper (`runUploadHelper`) writes a diagnostic log to `rtx-remix/logs/crash-upload.log`. It uses Sentry's own logger at `INFO` level (not `DEBUG`), which keeps high-level breadcrumbs while omitting the ingest URL (it carries the DSN key).

### Running without the crash handler

`initialize()` starts Sentry without the Crashpad backend when `crashpad_handler.exe` is not beside `d3d9.dll`, and when the handler is there but fails to start. It does so with `sentry_options_set_backend(options, NULL)`, because the Crashpad backend cannot start without its handler and a backend that fails to start fails `sentry_init()` as a whole. The log then reads `crash reporting initialized without the crash handler`. `runUploadHelper()` starts Sentry the same way, through the shared `startSentry()`.

What still works in this mode:

- GPU crash reports and the "App Startup" transaction, under the bridge as well. Both go through the SDK's own transport and never involve the handler. The transaction is usage tracking: it is only created, at the first frame or at shutdown, when `allowUsageTracking` is set, because finishing a transaction sends it. Permission for crash reports alone sends none.
- CPU crash reports of a host that loads `d3d9.dll` directly, with the limits below. `installFallbackCrashHandler()` installs a top-level exception filter that hands the crash to a dump thread. The thread writes a minidump from a snapshot of the process and a copy of `remix-dxvk.log` into `.sentry-native/pending/<session id>/`, and the filter then calls the filter that was installed before it.
- The next-launch dialog. `showCrashReportDialogIfNeeded()` treats a `pending` folder with a `crash.dmp` as a crash of an earlier run and asks with `CrashPromptKind::CpuNextLaunchUnsent`. Yes sends the dump through `sentry_capture_minidumpw()` and waits up to 5 seconds for the upload attempt to finish.

Under the Remix x86-to-x64 bridge, the fallback is not installed and held reports are not sent, because the bridge client owns crash handling for the server process. A bridge deployment without the handler therefore sends no CPU crash reports.

What such a report leaves out, compared with one from the handler:

- Heap corruption (`0xC0000374`) that the heap reports while it holds its lock, such as a block whose neighbour's header was overwritten. Corruption that it reports before it takes the lock, such as a block freed twice, is reported. The heap-lock rule below says why.
- Fast-fail exits such as `abort()`. Windows does not pass these to any handler in the process. Crashpad catches them with a Windows Error Reporting module that needs the handler process.
- Crashes after `sentry::shutdown()`. The dump thread is stopped there, and the filter from then on only calls the filter that was installed before it.
- Crashes of a player who never launches again.
- Memory beyond the thread stacks. The dump type is fixed to stacks, thread information and the module list, so it holds neither memory the stacks point to nor the process environment.
- The Vulkan layer and extension lists. `scope.txt` saves the release, the tags and the string contexts of the session, and the report is sent with those in place of the next session's.

Rules to keep when changing this code:

- The filter runs in a crashed process, so it must not allocate or take locks. Everything it and the dump thread need of their own is prepared in `FallbackCrashHandler` at install time.
- The dump is written from a process snapshot (`PssCaptureSnapshot`), never from the live process. `MiniDumpWriteDump` on the live process suspends every other thread, the crashing one included, and then takes the heap lock and the loader lock. When a suspended thread holds one of them the process freezes for good, because the thread whose wait would end it is suspended too. A snapshot suspends nothing, so every lock the dump needs is released by a thread that keeps running, or is held by the crashing thread, whose wait then runs out. When no snapshot can be taken there is no dump.
- A thread that crashes inside the heap still holds the heap lock, and the dump writer allocates. The dump thread therefore takes and releases the heap lock before anything else and then signals `heapAvailable`. A crashing thread waits one second for that signal and only then for the dump, so a crash that the dump thread cannot describe carries on after a second, not after thirty.
- The dump thread can fault while it writes. It does not wait for its own dump then.
- Windows ends the process on heap corruption without calling the top-level filter, so `fallbackHeapCorruptionHandler` is registered as a vectored handler as well. It acts on `STATUS_HEAP_CORRUPTION` alone and passes every other exception on, because a vectored handler also sees the exceptions that a host handles itself. It follows the same rules as the filter.
- The filter copies the exception record and the context into `FallbackCrashHandler` before it wakes the dump thread. The filter stops waiting after 30 seconds, and the crashing thread's own copy can go away while the dump thread still reads it.
- `d3d9.dll` is pinned when the filter is installed, so it stays loaded for the rest of the process. A filter invocation can be underway when the host unloads the module, and nothing can wait for one that has not started to run yet.
- `removeFallbackCrashHandler()` releases the events only when no filter is inside and no crash was handed to the dump thread. The filter counts itself in `activeFilters` before it reads `tearingDown`, and teardown sets `tearingDown` before it reads `activeFilters`, so one of the two always sees the other. A filter that enters after teardown has begun uses none of the events. Otherwise the events and the session folder stay for the rest of the process, because the dump thread may still be writing and a crashing thread may still wait for it. Only an idle thread is stopped and joined.
- `removeFallbackCrashHandler()` leaves the top-level filter registered. Windows only tells which filter is current by replacing it, and putting the earlier one back could drop a filter that another module registers in that moment. The module is pinned, and after teardown the filter only calls the filter that was installed before it.
- The session folder, the log path and the folder that is scanned for held reports are made absolute before they are kept. `DXVK_LOG_PATH` can be relative, and a host can change its working directory after start-up.
- The dump and `scope.txt` are each written under a temporary name and renamed when complete. The next launch never sends a partial dump, and a crash during a tag update leaves the previous complete `scope.txt`.
- The log is copied at crash time, because `Logger::initRtxLog()` truncates it on the next launch before Sentry starts.
- `session.lock` is opened without sharing and deleted by Windows when its owner closes it or ends. A running session holds the lock of its own folder. A launch that handles an earlier session's report opens that folder's lock first and holds it until the report is deleted or given up, so two instances never handle the same report.
- A report is deleted file by file while its lock is held, and the lock is closed before the folder is removed.
- Another user of the machine may be able to write to the log folder, and a link in place of a report's folder or file would lead what is read, sent or deleted there somewhere else. A held report is therefore only handled when `pending` and the report's folder are plain folders, the folder is named after a session id, the dump is a plain file, and the log and `scope.txt` are each a plain file or missing. `openEntry()` opens the entry itself, without following a junction, a symbolic link or another reparse point, and the handle stays open. Windows does not rename, remove or replace an entry that is open or a folder above it, and nobody else can write to a file that is held this way. The scan holds `pending` open, holds a report's folder open while it opens the lock, and holds the dump, the log and `scope.txt` open from the check until the report is deleted or given up. The paths that Sentry is given therefore still lead to the files that were checked, however long the dialog is open. The lock is opened without following a link as well. A file that has a second name (a hard link) is treated as a link, because its content can belong to something outside the report and holding it open would keep others from writing to it there.
- A held report with an entry that is a link, or that cannot be opened, is neither sent nor deleted. A warning is logged and a later launch looks again. A folder without a dump is cleaned up as that of a session that ended without a crash, which removes a link and not what it points to.
- A session that starts without the handler holds `pending` and its new folder open in the same way while it makes its lock. It writes the dump, the log copy and `scope.txt` under names that it makes new, so nothing is written through a link, and a rename onto a link replaces the link. An entry that already carries the log copy's name is deleted before the copy is made, so a file that was put there is not taken for the session's log. An entry that cannot be deleted stays, and the next launch treats it as it would any other entry under that name.
- A report is only sent or deleted from `showCrashReportDialogIfNeeded()`, after the consent check. The dialog is a Yes/No question even with permission, because the report has not left the machine. Yes sends every held report and grants permission, and No deletes every held report and leaves an earlier permission in place. With permission and more than one held report, the question gives their number. With permission, No leaves Sentry's own folders alone, because they hold reports of earlier launches that still wait to be sent. When Windows cannot show the Yes/No dialog, nothing is sent or deleted and `sentry_clear_crashed_last_run()` is not called, so a later launch asks again, about held reports and about a crash that the handler recorded alike.
- A launch that has the handler looks for held reports as well. The handler can come back, for example once security software lets it through, and the reports of the launches without it would otherwise stay on disk. `sentry_capture_minidumpw()` reads the global scope, so that scope carries the crashed session's id, release, tags and log while a held report is captured. A crash that Crashpad catches in that moment is reported with them.
- A report without a `scope.txt` is sent with the tag `scope_uncertain`. It carries the release and the tags of the launch that sends it, which can be a different version from the one that crashed. The launch's scope is put back after each report, so this also holds for a report that is sent after another one.
- A report that Sentry could not capture is kept. `sentry_capture_minidumpw()` returns a nil id then, and only captured reports are deleted.
- A queued report exists only in memory until the upload attempt finishes, and a process that crashes on every launch may not live that long. The `pending` folder is therefore deleted only after `sentry_flush()` succeeds, or after `sentry_close()` has persisted the queue. A report can be sent twice when the process dies between an upload and that point, which is preferred over losing it. The SDK does not tell whether a single report arrived or was written to its cache, so a report whose upload fails and that the SDK then fails to cache is lost.
- When the handler exists but fails to start, Crashpad's exception filter stays installed underneath the fallback filter. The fallback dump is written first, and Crashpad's filter then ends the process.

**Privacy: metrics and structured logs are disabled**

sentry-native enables metrics and structured logs by default (since 0.14). Remix crash reporting is strictly opt-in crash data only, so `setSentryOptionsCommon()` disables both: `sentry_options_set_enable_metrics(options, 0)` and `sentry_options_set_enable_logs(options, 0)`.

**Correlating a user's logs with a Sentry crash**

`initialize()` generates a per-session UUID, logs it once to `remix-dxvk.log` as `Sentry session id`, and attaches it as the Sentry tag `session_id`. `remix-dxvk.log` is also attached to the crash report. So given a user's log (e.g. from a GitHub issue), search Sentry for `session_id:<id>` to find the exact crash event.

**Build and deployment (non-obvious)**

- **Sentry is not included in debug builds.** The prebuilt Sentry/Crashpad libraries are Release-only and fail to link in debug; the build turns Sentry off when `buildtype` is `debug` (`external-build/meson.build`).

- **`RTX_AUTOMATION_DISABLE_BLOCKING_DIALOG_BOXES=1`** is used in CI so that all blocking dialog boxes (crash report consent, first-use guide, etc.) are suppressed and crash reporting consent is granted automatically.

- **`crashpad_handler.exe` and `crashpad_wer.dll` belong next to the dxvk-remix `d3d9.dll`.** Sentry is configured with the handler path relative to the module that contains the Sentry code (d3d9), so the handler has to be in the same directory as d3d9. The main build installs them there; the bridge build copies them into the server output (e.g. `.trex`) so that when the server loads d3d9 for upload-only, the handler is next to it. [Running without the crash handler](#running-without-the-crash-handler) covers a deployment that leaves the handler out.

- **A host that calls RTX Remix on a thread of a managed runtime has to hand faults to the top-level exception filter itself.** Crashpad's filter and the fallback filter of [Running without the crash handler](#running-without-the-crash-handler) are both top-level exception filters, which Windows only calls for an exception that no handler on the thread's stack took. A managed runtime can take a fault on its own threads first. HotSpot does on Windows x64: it writes `hs_err_pid*.log` and ends the process, and no crash report is made. Such a host therefore wraps each call into the runtime in a `__try` block whose filter calls the current top-level filter for a fatal fault and then returns `EXCEPTION_CONTINUE_SEARCH`. `SetUnhandledExceptionFilter` returns the filter it replaces, so setting it twice reads the current one. The two calls are not one step, so this belongs in the handling of a fatal fault and nowhere else. The filter leaves faults inside the managed runtime's own module alone, because the runtime raises and handles some on purpose. Crashpad's filter does not return. The fallback filter does, and the managed runtime then reports the fault as it always has. Heap corruption and fast-fail exits do not depend on this, because neither is delivered to the handlers on the thread's stack.

### File layout (conceptual)

```text
<game or .trex>/
  d3d9.dll
  d3d9_x64.dll
  crashpad_handler.exe
  crashpad_wer.dll

<rtx-remix>/logs/
  remix-dxvk.log, bridge32.log, bridge64.log   (attached if present)
  crash-upload.log                             (upload-only helper diagnostics)
  .sentry-native/                              (crash DB)
    settings.dat, user-consent, installation_id  (identity/consent; preserved on decline)
    reports/, attachments/, cache/               (crash data; deleted on decline/after upload)
    pending/<session id>/                        (crashes without the handler; deleted on decline/after upload)
      crash.dmp, remix-dxvk.log, scope.txt, session.lock
```

---

## References

- [Sentry Native SDK](https://docs.sentry.io/platforms/native/)
- [Crashpad Backend](https://docs.sentry.io/platforms/native/configuration/backends/crashpad/)
- [Sentry Native API](https://docs.sentry.io/platforms/native/usage/)
