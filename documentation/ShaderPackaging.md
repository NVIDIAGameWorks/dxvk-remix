# Shader Packaging

Release builds of Remix load their SPIR-V shaders from a single shader package, `rtx_shaders.dat`, instead of compiling them into the DLL as C arrays. By default the package is compressed and embedded into the Remix DLL as a Win32 resource, so nothing extra has to be shipped. Builds can also ship the package as a separate file which can be shared across all supported platforms.

## For Modders and Distributors

### What to Ship

With the default build options, the shaders live inside the Remix implementation DLL: `d3d9.dll`, `d3d9_x64.dll` or `d3d9_a64ec.dll`, depending on the package layout described in [Remix Runtime Binaries](RemixRuntimeBinaries.md). There is no separate file.

A build made with `-Dembed_shader_package=false` ships `rtx_shaders.dat` next to the implementation DLL instead. The DLL and the package must come from the same build. Remix checks the package against a checksum compiled into the DLL, and it refuses packages from other builds.

### Where Remix Looks for the Package

Remix uses the first valid package it finds:

1. The resource embedded in its own DLL.
2. On ARM64 and ARM64EC builds only, the resource embedded in any `d3d9*.dll` in the same folder, then in any `d3d9*.dll` in the `.trex` folder next to that folder.
3. The `rtx_shaders.dat` file in the folder of the Remix DLL.
4. The `rtx_shaders.dat` file in the `rtx-remix` folder, which also holds `mods`, `captures` and `logs`.
5. The `rtx_shaders.dat` file in the folder set by `rtx.shaderPackage.path`.

A candidate whose checksum does not match is skipped with a warning in the log. When no package is found, the log reports `Fatal: shader package initialization failed.`, and Remix may not be able to create its shaders.

### Options

| Option | Environment variable | Description |
|--------|----------------------|-------------|
| `rtx.shaderPackage.path` | `RTX_SHADER_PACK_PATH` | A folder to search for `rtx_shaders.dat`. It is searched last. |
| `rtx.shaderPackage.noChecksum` | `RTX_SHADER_PACK_NO_CHECKSUM` | Skips the checksum check. Use it only for debugging, because a mismatched package can load the wrong shaders or crash. |

### Extracting or Stripping an Embedded Package

`scripts-common/shader_package_resource.py` extracts the embedded package from a DLL, and optionally strips it from the DLL.

```
python scripts-common/shader_package_resource.py <dll> [-o OUTPUT] [-s] [--no-extract]
```

- By default the package is written as `rtx_shaders.dat` next to the DLL, where Remix finds it in step 3 above. Running the script with `-s` therefore turns a DLL with an embedded package into a DLL plus a separate package file.
- `-s` (`--strip`) removes the package from the DLL in place.
- `--no-extract` together with `-s` only strips the package.
- The extracted file is identical to the `rtx_shaders.dat` of the build. The script prints its CRC32, which can be compared to `kShaderPackageCrc32` in the generated `rtx_shaders.h`.

Warning: stripping rewrites the DLL and invalidates its Authenticode signature, so strip before signing.

Step 2 of the search lets one package serve several architectures. For example, `d3d9_a64ec.dll` can be stripped when `d3d9_x64.dll` next to it carries the package, and `.trex_arm64/d3d9.dll` can be stripped when `.trex/d3d9.dll` carries it. This only works when both builds produced byte-identical packages, which the checksum check verifies. Run the script without `-s` on both DLLs and compare the printed CRC32 values first.

## Build Options

| Meson option | Default | Description |
|--------------|---------|-------------|
| `package_shaders` | `true` | Loads shaders from a package instead of compiling them into the DLL. |
| `embed_shader_package` | `true` | Embeds the package into the implementation DLL as a resource. When disabled, the package is installed next to the DLL as `rtx_shaders.dat`. |
| `compress_packaged_shaders` | `true` | Compresses the package. |
| `minify_shaders` | `basic` | Runs `spirv-opt` on every shader. `basic` strips debug info and canonicalizes IDs for better compression. `full` also runs the optimization passes in `scripts-common/spirv-opt.cfg` which are collected from `spirv-opt` `-O` and modified for better stability. |

All four options are ignored when the build type starts with `debug`. Both `debug` and `debugoptimized` builds therefore compile the shaders into the DLL as C arrays.

## Technical Details

### Build Pipeline

The `rtx_shaders` custom target in `src/dxvk/meson.build` runs `scripts-common/compile_shaders.py`. With packaging enabled, the script:

1. Compiles each shader to `.spv` and runs `spirv-opt` with the minification flags.
2. Writes an empty header for each shader, so that the `#include` lines in the C++ sources still resolve.
3. Packs all `.spv` files with `external/rtxio/bin/x64/RtxIoResourcePackager.exe` into an RTX IO asset package. Each asset is named after its `.spv` file, and blobs are stored uncompressed (`-c 0`).
4. Compresses the package with `external/shader_blob_compress`, when compression is enabled and the tool exists. Otherwise the uncompressed package is the final file.
5. Writes `rtx_shaders.h` with `kShaderPackageName`, the uncompressed size `kShaderPackageSize`, and `kShaderPackageCrc32`, the CRC32 of the final file. The header is only rewritten when its contents change, which avoids needless C++ rebuilds.

The target is `build_always_stale`, and the script decides itself what to rebuild. It records the header mode in `rtx_shaders/.header_mode` and the compression mode in `rtx_shaders.dat.mode`. When either mode changes, it deletes the outputs that do not carry over.

### Compression Format

The compressed package is a solid `.xz` stream of the package bytes, split into four byte planes. Plane `b` holds byte `3 - b` of each 32-bit word, so the first plane holds the most significant bytes. Grouping the bytes this way makes the SPIR-V words compress better. `ShaderPackage::loadShaderPackage` decompresses with liblzma and transposes the planes back.

The runtime treats the package as compressed when its size differs from `kShaderPackageSize`.

### Embedding

`src/dxvk/rtx_shaders.rc.in` declares the package as an `RCDATA` resource named after the uppercased file name, `RTX_SHADERS.DAT`. The compiled resource is linked into the implementation DLL only, never into the x64 shim. A separate package file is installed with `scripts-common/install_file_in_dir.bat` instead.

### Runtime Loading

`ShaderManager`'s constructor calls `ShaderPackage::init` once. A failure is logged but does not abort, so that unit tests without shaders can still run.

In packaged builds `SHADER_SOURCE` and `GET_SHADER_VARIANT` pass no static code. `ShaderManager::getSpirvCode` then looks up `<name>.spv` in the package, where `name` is the identifier of the shader's code array.

An uncompressed package is read in place from the resource or from a memory-mapped file. When the resource comes from another DLL, that DLL stays loaded as a data file. A compressed package is decompressed into memory once, and the resource DLL or file mapping is released right away.

### Interaction With Other Shader Sources

- `enable_shader_debug_info` builds compile an extra set of shaders with debug info into `src/dxvk/rtx_shaders_debug`. Those are never packaged. `ShaderManager::loadDebugSpirv` replaces the packaged code with them per shader.
- Runtime shader recompilation writes loose `.spv` files and does not touch the package.
- Unit tests that link `dxvk` statically have no embedded resource. `tests/rtx/unit/meson.build` copies `rtx_shaders.dat` next to the test executables, where step 3 finds it.
- Test shaders that are not part of the package define `RTX_TEST_SHADER_SOURCE_FORCE_EMBED`, which keeps their code compiled in.
