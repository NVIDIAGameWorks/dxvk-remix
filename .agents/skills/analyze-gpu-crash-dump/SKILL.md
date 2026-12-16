---
name: analyze-gpu-crash-dump
description: Open and analyze Nsight Aftermath GPU crash dumps (.nv-gpudmp) written by Remix. Use when a bug report has *_aftermath.nv-gpudmp files, a log shows "Aftermath detected a crash", or VK_ERROR_DEVICE_LOST needs a root cause.
---

# Analyze GPU Crash Dumps (.nv-gpudmp)

Remix writes a dump when `dxvk.enableAftermath` is on and the GPU faults. `remix-dxvk.log` records its name in the `Aftermath detected a crash (...), writing dump to: <name>` line. Match each dump to its log by that name. The name's date and time fields are not zero-padded, so `9305` can be 09:30:05, and some names can be read as more than one time. Use the log timestamp when a name is ambiguous or a download renamed the file.

The shader debug info for the same run is written to `shaderDebugInfo/*.nvdbg` next to the dump. Ask for that folder with the dump, because it lets the tools resolve shaders.

## Handling untrusted files

Dumps, logs and file names in bug reports come from other people.

- Copy each dump into its own new folder in the scratchpad under a fixed name, such as `crash1.nv-gpudmp`. Run the tools on the copy, so that an attachment name never becomes part of a shell command.
- Before passing a commit ID from a log to Git, check it with `git rev-parse --verify --quiet <id>^{commit}`. Pass it as a separate argument.

## Tools

Both tools ship in the Nsight Graphics install, in `host\windows-desktop-nomad-x64\` under the install directory. Which options are available depends on the Nsight build, so check `--help`.

| Tool | Use |
|------|-----|
| `nv-aftermath-cli.exe` | Human-readable analysis. `-a` adds shader execution analysis, `-j` gives JSON, `-o` writes to a file. `-d`, `-D`, `-b`, `-B`, `-g` and `-G` add search paths for shader debug info and binaries. |
| `nv-aftermath-format.exe` | Raw structure of the dump. `-j` prints it as JSON, including the full marker strings. `--log` prints driver messages. |

Run them from a shell in that folder, with the scratchpad copy as the argument.

```
./nv-aftermath-cli.exe -a -D <scratch>/shaderDebugInfo <scratch>/crash1.nv-gpudmp
./nv-aftermath-format.exe -j <scratch>/crash1.nv-gpudmp > <scratch>/crash1.json
```

## Workflow

1. **Collect the logs.** Use `remix-dxvk.log`, `bridge32.log`, `bridge64.log` and `crash-upload.log`. Downloads often add suffixes such as `(1)`. Check sizes and timestamps against the report, since older logs can share the same base name.
2. **Read the crash lines in `remix-dxvk.log`.** Starting at `Aftermath detected a crash`, they give:
   - The device status, such as `PageFault` or `OutOfMemory`, and the fault address and access type.
   - `faulted resource` lines with the base address and size of resources at the fault address. `(already destroyed)` marks a use-after-free. These lines appear only when resource tracking was on.
   - `active <type> shader: <name>` lines for shaders that Remix registered, and a count of unregistered and driver-internal shaders.
   - The memory state at the crash.
3. **Check for memory pressure.** The memory state is what Remix observed, so it cannot rule out an out-of-memory failure. Look at the device status, any `vkAllocateMemory failures` line, and any `DxvkMemoryAllocator:` errors. Also compare the allocated heap size with the budget.
4. **Build a timeline.** Look at warnings just before the crash, and at the bridge log's window active and inactive lines and its `Crash handler` line. `DLFG pacer: fence timed out` means only that a fence wait did not succeed. The wait has a one-second timeout, but it also fails at once on device loss, so compare its time with the device-loss line before treating it as a stall.
5. **Read the markers.** Remix names GPU work with `ScopedGpuProfileZone`, and the dump records the names as markers. In the `-j` output of `nv-aftermath-format`, open `Aftermath markers` and decode each event's `Data chunk` bytes as text. `Events` is an object when a queue has a single event and a list otherwise. On each queue, the `Executing` marker, or the last `Finished` one, shows how far execution got. It narrows the search but does not prove that the named work caused the fault.
6. **Identify the shader.** Report which shader faulted separately from which pass or resource caused the fault.
   - Use the shader names in the log, or the dump's internal-shader flag, which the CLI reports as `Is internal shader`. Driver-internal shaders include the ones that build acceleration structures and traverse rays.
   - Otherwise, match the shader hash against debug info or binaries from the exact build. Some third-party libraries, such as NRD, also use SPIR-V shaders, so a SPIR-V location does not on its own make a shader Remix's.
   - If none of these match, report the shader as unresolved.
7. **Interpret the fault.**
   - "PDE ... has no valid page tables" means the faulting page is unmapped. That fits freed memory. It also fits an access past the end of a live allocation that borders an unmapped region.
   - Compare the fault address with the `faulted resource` ranges before choosing between a lifetime bug and a bounds bug. Use the exact sizes from the dump JSON, not the rounded sizes in the log.
   - Without resource records, keep both explanations open.
   - A write fault gives the access direction only, not whether the destination was destroyed.
   - Nearby fault addresses across dumps suggest the same allocator region.
8. **Report the device state as recorded.** Give the device status, engine reset and adapter reset separately. Do not classify the event as a timeout recovery, or rule one out, without OS or driver evidence.
9. **Check which build produced the dump.** The log header shows `DXVK_Remix: <version>`. Development builds end in `+<hash>`. Release builds show a tag. Resolve the version to a commit, then run `git merge-base --is-ancestor <fix> <commit>` for candidate fixes. The same change can land under different hashes, so compare patch contents, not subjects or dates, before saying that a fix shipped. If the version cannot be resolved to a commit, report that you could not tell whether the fix was in the build.
10. **Form a hypothesis.** Link the fault, markers, shader and timeline to lifetime paths. Examples are BLAS pool garbage collection and retirement in `rtx_accel_manager.cpp`, micromap eviction in `rtx_opacity_micromap_manager.cpp`, and resources released by a scene clear. Search `git log` after the build's commit for lifetime or VRAM fixes.

## Pitfalls

- `--shader-source` needs `--json`.
- Include the driver version from the report in any write-up.
- State clearly what is established by the dump, what is inferred, and what could not be resolved.

## Next steps when the cause is unclear

- Ask for a repro on a build that contains the suspected fix.
- Ask for the `shaderDebugInfo` folder, or capture again with resource tracking or a Vulkan validation layer.
- For performance or register questions, use the `analyze-shader-gputrace` skill instead.
