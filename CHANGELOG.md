# Changelog

## [Unreleased]

### Added

- Add optional surface-area particle spawn distribution and uniform sampling within triangles, including reliable lookup for replacement materials.
- Add optional emitter-material alpha and luminance birth masks with grayscale probability or threshold cutout, including Toolkit schema and Remix API/bridge support.
- Add optional environment light sampling to volumetric lighting (`rtx.volumetrics.environmentLightSamplingEnabled`), so fog and particles lit through the froxel radiance cache receive light from the dome light or sky above the horizon, or from every direction with `rtx.volumetrics.environmentLightSamplingDistribution`.
- Add Remix API texture handles: `CreateTextureFromFile` loads an image file and returns a reference-counted handle, released with `DestroyTexture`. Materials and dome lights take these handles, including through the 32-bit bridge.
- Add Remix API UV bounds, which wrap texture coordinates inside a per-vertex atlas region, enabled with `rtx.materials.enableUvBoundsLooping`.
- Add Remix API sky layers: dome lights and `Sky`-category instances are composited into the sky as layers, with per-dome `opacity` and `blendType`.
- Add Remix API config layers: `AcquireConfigLayer` loads a conf file as an option layer, `SetConfigLayerBlending` blends it in, and `ReleaseConfigLayer` removes it, including through the 32-bit bridge.
- Add `GetConfigVariableResolved` to read the current value of an option after layer blending, including through the 32-bit bridge.

### Changed

- `SetConfigVariable` keeps writes made before startup, rejects values that fail to parse and lets the menus change runtime-only options after an API write. The bridge still sends writes one way.
- Raise the Remix API to 0.7.0, a breaking change. Material and dome texture fields take texture handles instead of paths, `CreateMesh` generates the mesh handle and ignores `MeshInfo::hash`, and dome lights need `opacity` set to 1 to stay visible. See `documentation/RemixApiChangelog.md` for migration steps.

### Fixed

- Fix environment variables of 260 or more characters reading as empty, which made the runtime silently ignore long `DXVK_RTX_CONFIG_FILE` config path lists.
