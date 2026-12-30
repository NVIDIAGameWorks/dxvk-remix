## Remix API Changelog

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Breaking
- The texture fields of `remixapi_MaterialInfo`, `remixapi_MaterialInfoOpaqueEXT`, `remixapi_MaterialInfoTranslucentEXT` and `remixapi_MaterialInfoOpaqueSubsurfaceEXT`, and `remixapi_LightInfoDomeEXT::colorTexture`, are `remixapi_TextureHandle` instead of file paths.
- remixapi_LightInfoDomeEXT.opacity and remixapi_LightInfoDomeEXT.blendType set how the dome is drawn over the sky behind it. A zeroed `opacity` makes the dome transparent. `CreateLight` rejects an `opacity` that is not finite and a `blendType` outside 0 to 10.
- remixapi_MeshInfoSurfaceTriangles.flags and remixapi_MeshInfoSurfaceTriangles.reserved. `reserved` must be 0.
- remixapi_HardcodedVertex.texcoordBounds replaces `_pad5` and `_pad6`. The vertex size stays 64 bytes.
- `CreateMesh` always returns a handle that Remix generates, also while `rtx.gpuResidentScene` is disabled. It ignores `remixapi_MeshInfo::hash`, which is deprecated, and returns `REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS` for a mesh without surfaces.
- `remixapi_InitializeLibrary` rejects clients built against 0.6.x.

### Added
- remixapi_TextureHandle
- REMIXAPI_MESH_INFO_SURFACE_TRIANGLES_BIT_TEXCOORD_BOUNDS. When a surface sets it, each vertex's `texcoordBounds` holds a texture atlas region as half-floats. With `rtx.materials.enableUvBoundsLooping`, texture coordinates wrap within that region.
- remixapi_Interface.CreateTextureFromFile. The handle is the file's asset hash, so every call with the same path string returns the same handle.
- remixapi_Interface.DestroyTexture. It releases one `CreateTextureFromFile` call, and the last release removes the texture.
- The 32-bit bridge forwards both functions, and maps the texture handles in materials and dome lights. Like its other create calls, it does not wait for the runtime's result, so every call returns success and its own handle.
- remixapi_ConfigLayerHandle (0.7.1)
- remixapi_Interface.AcquireConfigLayer (0.7.1). It loads a conf file as an option layer that starts disabled. See [RemixConfig.md](RemixConfig.md#runtime-control-through-the-remix-api).
- remixapi_Interface.SetConfigLayerBlending (0.7.1)
- remixapi_Interface.ReleaseConfigLayer (0.7.1)
- The 32-bit bridge forwards the three functions above. `AcquireConfigLayer` waits for the runtime's result, and each successful call returns its own handle.
- remixapi_Interface.CreateTextureFromMemory, remixapi_TextureFromMemoryInfo, REMIXAPI_STRUCT_TYPE_TEXTURE_FROM_MEMORY_INFO, remixapi_ImageFormat, whose values match VkFormat, and remixapi_TexturePurpose: a texture from pixels in memory, whose rows may be padded, and whose handle is the caller's hash. Remix generates mips by default. Set `REMIXAPI_TEXTURE_FROM_MEMORY_BIT_NO_MIPMAPS` in `flags` to upload only the base level. Remix converts DirectX and OpenGL normal maps to the octahedral encoding and keeps the highest value of each 2x2 block in heightmap mips. Each successful call needs one `DestroyTexture` call. (0.7.2)
- The 32-bit bridge forwards CreateTextureFromMemory and sends the pixels in parts. It rejects the arguments that the runtime rejects, except for GPU size limits and format support. Only the bridge server logs those failures. (0.7.2)
- `remixapi_Interface.UpdateTextureFromMemory` applies ordered rectangles to existing memory textures and regenerates affected mips once per entry. The 32-bit bridge forwards the batch in parts. Added `remixapi_TexturePatch`, `remixapi_TextureBatchEntry`, `remixapi_TexturePatchInfo` and `REMIXAPI_STRUCT_TYPE_TEXTURE_PATCH_INFO`. (0.7.3)
- `remixapi_Interface.GetConfigVariableResolved` reads the effective option value as config text, including through the 32-bit bridge. Added `remixapi_ConfigVariableResolvedInfo`, `remixapi_ConfigVariableResolvedInfo_init`, `REMIXAPI_STRUCT_TYPE_CONFIG_VARIABLE_RESOLVED_INFO` and `REMIXAPI_ERROR_CODE_BUFFER_TOO_SMALL`. See [Reading Option Values](RemixConfig.md#reading-option-values). (0.7.4)
- remixapi_LightInfo.flags and remixapi_LightInfoFlagBit (0.7.5). REMIXAPI_LIGHT_INFO_FLAG_BIT_NO_PLAYER_MODEL_SHADOW and REMIXAPI_LIGHT_INFO_FLAG_BIT_NO_VIEW_MODEL_SHADOW stop the player model or the view model from casting shadows from the light. Both still receive its light. Other bits are reserved. The runtime and the 32-bit bridge read the field only from clients built with 0.7.5 or newer, and use 0 otherwise. Dome lights ignore it.
- `remixapi_WaterDisturbanceInfo` (0.7.6) adds `flags` and `sludgeClearStrength`. Set `REMIXAPI_WATER_DISTURBANCE_BIT_SLUDGE_CLEAR_ENABLED` to control sludge clearing independently of wave depth. With zero flags the disturbance behaves as before.
- `remixapi_InstanceInfoParticleSystemEXT::thinBelowScreenSize` and `maxThinningScale` set an emitter's particle thinning, including bridge transport. A zero `thinBelowScreenSize` disables thinning, as it is for zero-initialized structs and for clients built against earlier versions. The C++ wrapper in `remix.h` defaults to the runtime's thinning settings. `DrawInstance` rejects values that are negative or not finite. The 32-bit bridge returns success before the runtime checks them, and only the bridge server logs the rejection. See [Particle Thinning](particle-thinning.md). (0.7.7)

### Changed
- `SetConfigVariable` keeps pre-startup writes, routes `NoSave` options to Derived Settings and waits for menus and option resolution. Values that fail to parse return `REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS`. The 32-bit bridge still forwards writes without returning the runtime's result. (0.7.4)
- Dome lights and instances with the `Sky` category are drawn into the sky each frame as layers, in the order they were submitted. In a frame with any of them, they replace the sky that a Direct3D 9 game draws. With `rtx.gpuResidentScene`, the `Sky` instances are drawn together right after the first dome. See [RemixSDK.md](RemixSDK.md#resources).

### Migration from 0.6.x
- Load each texture with `CreateTextureFromFile` before the material or dome light that uses it, and pass the handle where the path was.
- Set `remixapi_LightInfoDomeEXT::opacity` to 1. The C++ wrapper in `remix.h` does this by default.
- Draw a mesh with the handle that `CreateMesh` returns, not with `remixapi_MeshInfo::hash`.
- Zero-initialize `remixapi_MeshInfoSurfaceTriangles`, or set `flags` and `reserved` to 0.

## [0.6.14]

### Fixed
- Clients built against 0.6.3 get `remixapi_Interface` in the 0.6.3 order, with `SetCameraMediumMaterial` after `SetupCamera`.

### Added
- `remixapi_InstanceInfoParticleSpawnMaskEXT` (struct type 33, API 0.6.13) controls optional emitter-material alpha/luminance birth masking, including bridge transport. Omitting it preserves unmasked spawning and existing public struct layouts. See [Particle Birth Masking](particle-spawn-masking.md).
- `remixapi_InstanceInfoParticleScreenSizeEXT` provides optional per-emitter screen-size bounds and opacity coverage compensation, including bridge transport.
- remixapi_Interface.SetWaterSim, remixapi_WaterSimInfo, REMIXAPI_STRUCT_TYPE_WATER_SIM_INFO: the state of the GPU water simulation (0.6.11)
- remixapi_Interface.AddWaterDisturbance, remixapi_WaterDisturbanceInfo, REMIXAPI_STRUCT_TYPE_WATER_DISTURBANCE_INFO: a dent in the simulated water (0.6.11)
- REMIXAPI_INSTANCE_CATEGORY_BIT_SLUDGE: sludge floating on top of the water surface (see rtx.sludgeTextures)
- remixapi_SceneInstanceHandle (0.6.12)
- remixapi_Interface.SceneInstanceAdd (0.6.12)
- remixapi_Interface.SceneInstanceUpdate (0.6.12)
- remixapi_Interface.SceneInstanceRemove (0.6.12)
- remixapi_Interface.UpdateMaterial (0.6.12)
- The four functions above require `rtx.gpuResidentScene`, and return `REMIXAPI_ERROR_CODE_GENERAL_FAILURE` while it is disabled. The 32-bit bridge forwards them, and returns success before the runtime has run them, so a bridged client finds a failure only in the bridge server log. See [GpuResidentScene.md](GpuResidentScene.md).
- `rtx.gpuResidentScene` (experimental, disabled by default). While it is enabled, `CreateMaterial` and `CreateMesh` return generated handles and ignore `hash`, `CreateMesh` rejects meshes without surfaces, and `DrawInstance` adds an instance for the current frame only.
- remixapi_SceneLightHandle (0.6.14)
- remixapi_Interface.SceneLightAdd (0.6.14)
- remixapi_Interface.SceneLightUpdate (0.6.14)
- remixapi_Interface.SceneLightRemove (0.6.14)
- The 32-bit bridge forwards the three functions above, and returns success before the runtime has run them, as it does for the `SceneInstance` functions.

### Changed
- `remixapi_InitializeLibrary` writes only the part of `remixapi_Interface` that the client's version knows.
- The bridge zero-initializes struct fields that it does not forward.
- The versioning rules for API changes are clarified in [RemixSDK.md](RemixSDK.md#extensibility).

## [0.6.8]

### Added

- `remixapi_InstanceInfoParticleSpawnDistributionEXT` (struct type 29), chained from `remixapi_InstanceInfo` alongside the particle-system extension, selects equal probability per triangle or probability proportional to surface area. Omitting it preserves the By Triangle default and existing public struct layouts. See [Particle Spawn Distribution](particle-spawn-distribution.md#api-and-serialization).

## [0.6.6]

### Added
- remixapi_MaterialInfoOpaqueEXT.textureScrollRate
- remixapi_MaterialInfoOpaqueEXT.textureScrollAngle
- remixapi_MaterialInfoOpaqueEXT.textureScale_hasvalue
- remixapi_MaterialInfoOpaqueEXT.textureScale_value
- remixapi_MaterialInfoOpaqueEXT.textureOffset
- remixapi_MaterialInfoOpaqueEXT.textureRotation
- remixapi_MaterialInfoTranslucentEXT.textureScrollRate
- remixapi_MaterialInfoTranslucentEXT.textureScrollAngle
- remixapi_MaterialInfoTranslucentEXT.textureScale_hasvalue
- remixapi_MaterialInfoTranslucentEXT.textureScale_value
- remixapi_MaterialInfoTranslucentEXT.textureOffset
- remixapi_MaterialInfoTranslucentEXT.textureRotation

## [0.6.5]

### Added
- remixapi_MaterialInfoOpaqueEXT.enableDlssControlMask
- remixapi_MaterialInfoOpaqueEXT.dlssControlMaskIntensity
- remixapi_MaterialInfoOpaqueEXT.dlssControlMaskToneStrength
- remixapi_MaterialInfoOpaqueEXT.dlssControlMaskStructuralStrength

## [0.4.2]

### Added
- MaterialInfoOpaqueEXT.displaceOut

### Changed
- renamed MaterialInfoOpaqueEXT.heightTextureStrength to MaterialInfoOpaqueEXT.displaceIn

### Fixed

### Removed


## [0.4.3]

### Added
- remixapi_MaterialInfoOpaqueSubsurfaceEXT.subsurfaceDiffusionProfile
- remixapi_MaterialInfoOpaqueSubsurfaceEXT.subsurfaceRadius
- remixapi_MaterialInfoOpaqueSubsurfaceEXT.subsurfaceRadiusScale
- remixapi_MaterialInfoOpaqueSubsurfaceEXT.subsurfaceMaxSampleRadius

### Changed

### Fixed

### Removed
