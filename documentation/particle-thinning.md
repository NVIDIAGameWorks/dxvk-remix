# Particle Thinning

## Authoring

Distant particle effects can cost as much to simulate, and to build ray tracing acceleration structures for, as nearby ones, even when they cover only a few pixels. Particle thinning makes an emitter spawn fewer, larger particles when it is far from every camera. On-screen density stays about the same, while the particle count drops by up to 16 times by default.

Particle thinning is on by default. Each particle system has two controls under **Visual** in Toolkit's Properties panel. Mesh and material emitters support the same attributes:

| Attribute | Default | Meaning |
| --- | --- | --- |
| `primvars:particle:thinBelowScreenSize` | 3 | Size in internal render pixels below which the emitter is thinned. Zero disables thinning for the system. |
| `primvars:particle:maxThinningScale` | 4 | Largest size multiplier thinning may apply to a particle. The spawn rate drops by at most the square of this value, so the default allows 16 times fewer particles. One disables thinning, and values above 32 act as 32. |

When the emitter's largest particle would appear smaller than `thinBelowScreenSize`, the emitter keeps the fraction `(size / thinBelowScreenSize)²` of its births. Each kept particle grows so that it appears about `thinBelowScreenSize` pixels wide, but by no more than `maxThinningScale`. Fewer, larger particles cover about the same screen area as the original ones.

Each particle keeps the size it spawned with. When the camera approaches or leaves an emitter, the change blends in over one particle lifetime instead of popping.

Two settings apply globally:

| Option | Default | Meaning |
| --- | --- | --- |
| `rtx.particles.enableThinning` | True | Turns particle thinning on or off for every particle system. |
| `rtx.particles.thinBelowScreenSizeScale` | 1 | Multiplies every system's `thinBelowScreenSize`. Higher values thin distant emitters sooner. |

Some effects should not be thinned. Set `thinBelowScreenSize` to 0 for effects whose look depends on the exact particle count or size, such as sparse sparks that must stay small.

Thinning does not apply to systems whose spawn rate is at least their maximum particle count. Those systems refill every particle each frame.

API clients set the same two values in the `thinBelowScreenSize` and `maxThinningScale` fields of `remixapi_InstanceInfoParticleSystemEXT`. The C++ wrapper `remix::InstanceInfoParticleSystemEXT` starts with the default values. A zero-initialized C struct has thinning disabled, and so do clients built against API versions before 0.7.7. `DrawInstance` returns `REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS` when either value is negative or not finite. Through the 32-bit bridge, `DrawInstance` returns success before the runtime checks the values, and only the bridge server logs the rejected draw.

The Toolkit viewport reads both attributes and sends them through these fields.

## Implementation

Thinning is decided on the CPU for each emitter draw, in `RtxParticleSystemManager::calcThinningSpawnFraction`. A particle system can have several emitters at different distances, and each emitter is measured separately.

1. `DrawCallState::calcPosedBoundingBox` gives the emitter's object-space bounds. A GPU-skinned emitter's bounds cover every bone. The eight corners are transformed to world space by both the current and the previous transform, because the spawn shader places births between them. Emitters without valid bounds keep full detail. Legacy draws get bounds because `RtxOptions::needsMeshBoundingBox` includes thinning, and API meshes get them when they are created.
2. Each camera touched in the current or previous frame measures the emitter. Portal cameras are set up after draw submission, so they count only from the previous frame. The nearest corner along the camera's view axis gives a view depth, which is clamped at zero. `calcParticleProjectedSize` projects the system's largest particle edge at that depth. It uses the camera's projection matrix and the internal render height. Orthographic cameras ignore the depth. The largest result over all cameras is used, so a portal or render-to-texture view that sees the emitter up close keeps it at full detail.
3. The screen-size bounds from [particle-screen-size.md](particle-screen-size.md) adjust the measured size. A maximum screen size also caps `thinBelowScreenSize`, so an enlarged particle stays within it.
4. `calcParticleThinningSpawnFraction` turns the size into a fraction of births, which is at least `1/maxThinningScale²`. `getNumberOfParticlesToSpawn` scales the Poisson spawn rate by it, in both continuous and burst modes.
5. `calcParticleThinningScale` gives the matching size multiplier `1/√fraction`. It travels in `GpuSpawnContext::thinningScale`.

The spawn shader writes each new particle's multiplier into a half-precision side buffer, indexed like the particle buffer. `GpuParticle` has no spare bits for it. The geometry shader multiplies the particle's animated size by it.

The geometry shader applies the multiplier after culling and after the screen-size bounds. Particles that were too small to draw stay hidden, so thinning never makes a previously invisible effect appear. A minimum screen size cannot absorb the enlargement, because the CPU measures the clamped size and the enlargement multiplies it.

A maximum screen size stays a final limit. `capParticleThinningScale` reduces a particle's multiplier so the enlarged particle never exceeds it. This matters when the camera approaches a particle after its birth. A capped particle covers less than the births it replaced, which is acceptable because the effect is then near enough to draw at full rate.

Thinning can leave an emitter without births for longer than a particle lifetime. A particle system is therefore retired by `lastEmitterDrawTimeMs`, the last time an emitter was drawn, rather than by its last spawn.

USD mods set the thinning settings through `rtx_mod_usd.cpp`. The Remix API sets them in `toRtParticleDesc` in `rtx_remix_api.cpp`. HdRemix maps invalid authored values to the runtime's fallbacks before sending them, because `DrawInstance` rejects them.

The thinning fields are the last fields of `remixapi_InstanceInfoParticleSystemEXT`, so a client built against an earlier version passes a struct that ends before them. The runtime and the 32-bit bridge client read them only from clients for which `remixapi_version::clientHasParticleThinning` is true. The bridge client copies only the part of the struct that the client's version knows, and leaves the rest zero.

The thinning settings are CPU-only members of `RtxParticleSystemDesc` and are not part of `calcHash`. Emitters that differ only in thinning settings share one particle system, and each emitter uses its own settings.

### Limitations

- The depth is measured to the emitter, not to each particle. Particles that travel far from their emitter toward a camera can appear larger than `thinBelowScreenSize`.
- Motion trail length is not part of the measured size, and thinning does not lengthen trails. Thinned trail emitters get fewer, wider streaks of the same length.

## Regression tests

`test_particle_thinning` covers the spawn fraction, the coverage-preserving size multiplier, the maximum scale, invalid settings and the projection. `test_particle_system_schema` checks that the schema defaults match the runtime defaults in `rtx_particle_thinning.h`. `test_pnext` checks the C++ wrapper's defaults against the same constants. The bridge's `test_remix_api_write` and `test_remix_api_read` round-trip the fields. HdRemix's `hdremix_particle_screen_size_test` covers the attribute reader and `DrawInstance` validation.
