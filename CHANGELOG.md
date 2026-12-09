# Changelog

## [Unreleased]

### Added

- Add optional surface-area particle spawn distribution and uniform sampling within triangles, including reliable lookup for replacement materials.
- Add optional emitter-material alpha and luminance birth masks with grayscale probability or threshold cutout, including Toolkit schema and Remix API/bridge support.
- Add optional environment light sampling to volumetric lighting (`rtx.volumetrics.environmentLightSamplingEnabled`), so fog and particles lit through the froxel radiance cache receive light from the dome light or sky above the horizon, or from every direction with `rtx.volumetrics.environmentLightSamplingDistribution`.

### Fixed

- Fix environment variables of 260 or more characters reading as empty, which made the runtime silently ignore long `DXVK_RTX_CONFIG_FILE` config path lists.
