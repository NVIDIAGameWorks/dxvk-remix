/*
* Copyright (c) 2025, NVIDIA CORPORATION. All rights reserved.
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


#include "../dxvk_format.h"
#include "../dxvk_include.h"

#include "rtx_resources.h"
#include "rtx_particle_spawn_cache.h"
#include "rtx/pass/particles/particle_system_binding_indices.h"
#include <random>
#include <unordered_map>

namespace dxvk {
  class RtxContext;
  class RtInstance;

  /**
    * A particle system implementation that can handle multiple materials,
    * each material storing its own subset of simulated particles.
    *
    * The RtxParticleSystem class is responsible for:
    * - Managing buffers for particle data on the GPU.
    * - Spawning new particles for given materials.
    * - Simulating particle movement and behavior (possibly involving turbulence, gravity, etc.).
    * - Rendering the particle geometry (vertex and index buffers).
    */
  class RtxParticleSystemManager : public CommonDeviceObject {
    friend struct ParticleSystemLookupTestAccess;

    struct SpawnContext {
      uint32_t numberOfParticles;
      uint32_t instanceId;
      uint64_t instanceIdentity;
      XXH64_hash_t particleSystemHash;
      vec4 spawnMaskConstant;
      bool spawnMaskSupported = false;
      bool spawnMaskHasTexture = false;
      uint32_t spawnMaskTextureIndex = BINDING_INDEX_INVALID;
      uint32_t particleOffset;
      uint32_t particleMapOffset;
      uint32_t emitterObjectPickingValue;
      float thinningScale = 1.f;
    };

    static const RtInstance* resolveSpawnInstance(const SpawnContext& spawn, const std::vector<RtInstance*>& instances,
      std::unordered_map<uint64_t, const RtInstance*>& identities, bool& identitiesBuilt);

    class ConservativeCounter : public RcObject {
      const uint32_t m_framesInFlight;
      const uint32_t m_upperBound;

      uint32_t m_frameLastCounted = kInvalidFrameIndex;

      Rc<DxvkBuffer> m_countGpu;
      Rc<DxvkBuffer> m_countsHost; // copy target to access counts on the CPU - buffer contains entire "frames in flight" data (offset)

      ConservativeCounter() = delete;

    public:
      int cachedTotal = 0;

      ConservativeCounter(DxvkContext* ctx, const uint32_t framesInFlight, const uint32_t upperBound);

      const Rc<DxvkBuffer>& getGpuCountBuffer() const { return m_countGpu; }

      uint32_t preSimulation(DxvkContext* ctx, uint32_t newAdditions, uint32_t frameIdx);
      void postSimulation(DxvkContext* ctx, uint32_t frameIdx);
    };

    struct ParticleSystem {
    private:
      Rc<DxvkBuffer> m_particles;
      // Holds each particle's half-precision thinning size multiplier, written when it spawns.
      Rc<DxvkBuffer> m_thinningScales;
      Rc<DxvkBuffer> m_spawnContextParticleMapBuffer;
      Rc<DxvkBuffer> m_vb;
      Rc<DxvkBuffer> m_ib;
      Rc<DxvkBuffer> m_objectPicking;
      // Stores picking IDs in the draw order of the vertex snapshot taken in submitDrawState().
      Rc<DxvkBuffer> m_objectPickingSnapshot;
      // Is set while the picking buffers have just been created by not populated by the geometry pass
      bool m_populateObjectPickingSnapshot = false;
      Rc<ConservativeCounter> m_count;
      Resources::Resource m_animationState;

      XXH64_hash_t m_cachedHash = kEmptyHash;
      // Container identity uses the original material; rendering identity can use a replacement.
      const XXH64_hash_t m_lookupHash;

    public:
      const MaterialData materialData;
      const LegacyMaterialData legacyMaterialData;
      const CategoryFlags categories;
      const bool isExternalDraw;

      uint64_t lastSpawnTimeMs;
      // Keeps the system alive while an emitter is drawn, even when thinning leaves it no births for a while.
      uint64_t lastEmitterDrawTimeMs;

      GpuParticleSystem context;

      // CPU-only animation data (extracted from RtxParticleSystemDesc for texture generation)
      struct AnimationData {
        std::vector<vec4> minColor;
        std::vector<vec4> maxColor;
        std::vector<vec2> minSize;
        std::vector<vec2> maxSize;
        std::vector<vec3> maxVelocity;
        std::vector<float> minRotationSpeed;
        std::vector<float> maxRotationSpeed;
      } animationData;

      std::vector<uint16_t> spawnContextParticleMap;
      std::vector<uint32_t> areaSpawnContexts;

      std::mt19937 generator;

      uint32_t generationIdx = 0;

      // Longest edge any particle reaches during its life, in authored centimeters.
      float maxParticleSize = 0.f;

      ParticleSystem() = delete;
      ParticleSystem(const RtxParticleSystemDesc& desc, const MaterialData& matData, const LegacyMaterialData& legacyMatData, const CategoryFlags& cats, const bool isExternal, const uint32_t seed);

      XXH64_hash_t getHash() const {
        return m_cachedHash;
      }

      XXH64_hash_t getLookupHash() const {
        return m_lookupHash;
      }

      const Rc<ConservativeCounter>& getCounter() const {
        return m_count;
      }

      const Rc<DxvkBuffer>& getParticlesBuffer() const {
        return m_particles;
      }

      const Rc<DxvkBuffer>& getThinningScalesBuffer() const {
        return m_thinningScales;
      }

      const Rc<DxvkBuffer>& getSpawnContextMappingBuffer() const {
        return m_spawnContextParticleMapBuffer;
      }

      const Rc<DxvkBuffer>& getVertexBuffer() const {
        return m_vb;
      }

      const Rc<DxvkBuffer>& getIndexBuffer() const {
        return m_ib;
      }

      const Rc<DxvkBuffer>& getObjectPickingBuffer() const {
        return m_objectPicking;
      }

      const Rc<DxvkBuffer>& getObjectPickingSnapshotBuffer() const {
        return m_objectPickingSnapshot;
      }

      const Rc<DxvkImageView>& getAnimationDataTexture() const {
        return m_animationState.view;
      }

      const uint32_t getGeneration() const {
        return generationIdx;
      }

      uint32_t getVerticesPerParticle() const {
        return context.desc.enableMotionTrail ? 8 : 4;
      }

      uint32_t getIndicesPerParticle() const {
        return context.desc.enableMotionTrail ? 18 : 6;
      }

      uint32_t getMaxVertexCount() const {
        return context.desc.maxNumParticles * getVerticesPerParticle();
      }

      uint32_t getMaxIndexCount() const {
        return context.desc.maxNumParticles * getIndicesPerParticle();
      }

      void allocStaticBuffers(DxvkContext* pCtx);
      void prepareObjectPickingBuffer(DxvkContext* pCtx, bool enabled);
      void snapshotObjectPickingBuffer(DxvkContext* pCtx, uint32_t numParticles);

    private:
      void populateObjectPickingSnapshot(DxvkContext* pCtx);
    };

    Rc<DxvkBuffer> m_cb;

    fast_unordered_cache<std::shared_ptr<ParticleSystem>> m_particleSystems;
    Rc<DxvkBuffer> m_spawnContextsBuffer;
    Rc<DxvkBuffer> m_spawnDistributionConstants;

    struct SpawnDistribution {
      Rc<DxvkBuffer> buffer;
      const BlasEntry* geometry = nullptr;
      VkDescriptorBufferInfo positions = {};
      VkDescriptorBufferInfo indices = {};
      ParticleSpawnAreaMetric metric = {};
      uint32_t geometryCreated = kInvalidFrameIndex;
      uint32_t geometryUpdated = kInvalidFrameIndex;
      uint32_t triangleCount = 0;
      uint32_t positionOffset = 0;
      uint16_t positionStride = 0;
      uint16_t indices32bit = 0;
      uint32_t frameLastUsed = 0;
    };

    std::unordered_map<uint64_t, SpawnDistribution> m_spawnDistributionCache;
    std::vector<Rc<DxvkBuffer>> m_spawnDistributions;

    // Monotonically increases as new particle systems are created.  Never decrements.
    uint32_t m_particleSystemCounter = 0;

    std::vector<SpawnContext> m_spawnContexts;
    bool m_initialized = false;

    RTX_OPTION("rtx.particles", bool, enable, true, "Enables particle simulation and rendering.");
    RTX_OPTION("rtx.particles", bool, enableSpawning, true, "Controls whether or not any particle system can currently spawn new particles.");
    RTX_OPTION("rtx.particles", float, timeScale, 1.f, "Time modifier, can be used to slow/speed up time.");
    RTX_OPTION("rtx.particles", bool, enableThinning, true, "Thins out emitters that are far from every camera, spawning fewer, larger particles while keeping a similar on-screen density. This lowers the simulation and acceleration structure cost of distant effects. Each particle system sets its own threshold with particle:thinBelowScreenSize. See documentation/particle-thinning.md.");
    RTX_OPTION_ARGS("rtx.particles", float, thinBelowScreenSizeScale, 1.f, "Multiplies every particle system's thinBelowScreenSize. Higher values thin distant emitters sooner, which improves performance but makes distant effects coarser. 0 disables particle thinning.", args.minValue = 0.f);

    RTX_OPTION("rtx.particles", bool, enableDiscontinuityGuard, false, "ON: when an emitter's one-frame motion deviates from a moving average of its recent velocity (swap / teleport / loop restart), collapse the spawn prev transform to the current one to kill the spawn ghost trail. This may fix bugs where particles seems to blur across large distances for one frame. Option may be removed when instance tracking becomes more reliable.");
    RTX_OPTION_ARGS("rtx.particles", float, discontinuityFactor, 3.0f, "Multiplier on an emitter's recent velocity (plus the floor) above which a one-frame deviation is treated as a discontinuity (swap / teleport), collapsing the spawn context's prev transform to the current one. Higher = more tolerant before snapping. Only used when rtx.particles.enableDiscontinuityGuard is ON.", args.minValue = 1.0f);
    RTX_OPTION_ARGS("rtx.particles", float, discontinuityFloor, 1.0f, "Minimum per-frame motion added to the emitter's recent speed when forming the discontinuity threshold. Suppresses false snaps from jitter on a near-stationary emitter. This value is multiplied by rtx.sceneScale (rendering units of 1cm per game unit, default 1). Only used when rtx.particles.enableDiscontinuityGuard is ON.", args.minValue = 0.0f);

    RTX_OPTION("rtx.particles.globalPreset", int, spawnRatePerSecond, 100, "Number of particles (per system) to spawn per second on average.");
    RTX_OPTION("rtx.particles.globalPreset", float, spawnBurstDuration, 0.f, "Number of seconds between particle spawning bursts.  For a value of 0, we assume continuous spawning, for all values greater than 0 we expect particles to be spawned in bursts.  This value will still respect the spawn rate per second parameter and the max particle parameter.");
    RTX_OPTION("rtx.particles.globalPreset", int, numberOfParticlesPerMaterial, 10000, "Maximum number of particles to simulate per material simultaneously.  There is a performance consideration, lower numbers are more performant.  Ideal is to tune this number for your specific needs.");

    RTX_OPTION("rtx.particles.globalPreset", float, minParticleLife, 1.f, "Minimum lifetime (in seconds) to give to a particle when spawned.");
    RTX_OPTION("rtx.particles.globalPreset", float, maxParticleLife, 1.f, "Maximum lifetime (in seconds) to give to a particle when spawned.");

    static void maxSpeedOnChange(DxvkDevice* device);
    RTX_OPTION_ARGS("rtx.particles.globalPreset", float, maxSpeed, -1.f, "*DEPRECATED* this setting has been removed in favor of maxSpawnVelocity and maxTargetVelocity.", args.onChangeCallback = &maxSpeedOnChange, args.flags = RtxOptionFlags::NoSave);

    RTX_OPTION("rtx.particles.globalPreset", Vector2, minSpawnSize, Vector2(10.f), "Minimum size (in centimeters) to give to a particle when spawned.");
    RTX_OPTION("rtx.particles.globalPreset", Vector2, maxSpawnSize, Vector2(10.f), "Maximum size (in centimeters) to give to a particle when spawned.");
    RTX_OPTION("rtx.particles.globalPreset", float, minSpawnRotationSpeed, 0.f, "Minimum rotation speed (in revolutions per second) to give to a particle when spawned.");
    RTX_OPTION("rtx.particles.globalPreset", float, maxSpawnRotationSpeed, 0.f, "Maximum rotation speed (in revolutions per second) to give to a particle when spawned.");
    RTX_OPTION("rtx.particles.globalPreset", Vector4, minSpawnColor, Vector4(1.f), "Minimum range of the color to tint a particle with when spawned.");
    RTX_OPTION("rtx.particles.globalPreset", Vector4, maxSpawnColor, Vector4(1.f), "Minimum range of the color to tint a particle with when spawned.");

    RTX_OPTION("rtx.particles.globalPreset", Vector2, minTargetSize, Vector2(0.f), "Minimum size (in centimeters) picked from a range, to be used as the target animation state, at the end of the particles life.");
    RTX_OPTION("rtx.particles.globalPreset", Vector2, maxTargetSize, Vector2(0.f), "Maximum size (in centimeters) picked from a range, to be used as the target animation state, at the end of the particles life.");
    RTX_OPTION("rtx.particles.globalPreset", float, minTargetRotationSpeed, 0.f, "Minimum rotation speed (in revolutions per second) picked from a range, to be used as the target animation state, at the end of the particles life.  Only used if alignParticlesToVelocity is false.");
    RTX_OPTION("rtx.particles.globalPreset", float, maxTargetRotationSpeed, 0.f, "Maximum rotation speed (in revolutions per second) picked from a range, to be used as the target animation state, at the end of the particles life.  Only used if alignParticlesToVelocity is false.");
    RTX_OPTION("rtx.particles.globalPreset", Vector4, minTargetColor, Vector4(1.f, 1.f, 1.f, 0.f), "Minimum RGBA color picked from a range, to be used as the target animation state, at the end of the particles life.");
    RTX_OPTION("rtx.particles.globalPreset", Vector4, maxTargetColor, Vector4(1.f, 1.f, 1.f, 0.f), "Maximum RGBA color picked from a range, to be used as the target animation state, at the end of the particles life.");

    RTX_OPTION("rtx.particles.globalPreset", float, initialVelocityFromMotion, 0.f, "Multiplier for initial velocity applied at spawn time, based on the spawning objects current velocity.");
    RTX_OPTION("rtx.particles.globalPreset", float, initialVelocityFromNormal, 0.f, "Initial speed to apply on spawn (centimeters per sec) along the normal vector of the spawning triangle.");
    RTX_OPTION("rtx.particles.globalPreset", float, initialVelocityConeAngleDegrees, 0.f, "Specifies the half angle, in degrees, of the random emission cone  around the triangles surface normal when spawning a new particle.  A value in the range of 0 to 180 degrees is expected.");
    RTX_OPTION("rtx.particles.globalPreset", float, gravityForce, 0.f, "Net influence of gravity acting on each particle (centimeters per second squared).");
    RTX_OPTION("rtx.particles.globalPreset", Vector3, maxSpawnVelocity, Vector3(-1.f), "Maximum velocity of a particle in world space (in centimeters per second) to be used at spawn time.  Negative values imply unlimited.");
    RTX_OPTION("rtx.particles.globalPreset", Vector3, maxTargetVelocity, Vector3(-1.f), "Maximum velocity of a particle in world space (in centimeters per second) at a particles end of life.  Negative values imply unlimited.");
    RTX_OPTION("rtx.particles.globalPreset", bool, useSpawnTexcoords, false, "Use the texture coordinates of the emitter mesh when spawning particles.");
    RTX_OPTION("rtx.particles.globalPreset", uint32_t, spawnMaskSource, 0, "Birth mask. 0: Off, 1: Source alpha, 2: Linear luminance, 3: Alpha times linear luminance. Rejected births reduce the emission rate.");
    RTX_OPTION("rtx.particles.globalPreset", uint32_t, spawnMaskResponse, 0, "Birth mask response. 0: Grayscale probability, 1: Cutout threshold.");
    RTX_OPTION_ARGS("rtx.particles.globalPreset", float, spawnMaskThreshold, 0.5f, "Normalized birth mask cutoff for the Cutout response.", args.minValue = 0.f, args.maxValue = 1.f);
    RTX_OPTION("rtx.particles.globalPreset", ParticleSpawnDistribution, spawnDistribution, ParticleSpawnDistribution::ByTriangle, "Emitter triangle selection. 0: Equal probability per triangle. 1: Probability proportional to current world-space surface area.");
    RTX_OPTION("rtx.particles.globalPreset", bool, alignParticlesToVelocity, false, "Rotates the particles such that they are always aligned with their direction of travel, in this mode we ignore rotation speed.");
    RTX_OPTION("rtx.particles.globalPreset", bool, enableCollisionDetection, false, "Enables particle collisions with the world.");
    RTX_OPTION("rtx.particles.globalPreset", float, collisionRestitution, .5, "The fraction of velocity retained after a collision with scene geometry. 1.0 = perfectly elastic (no speed loss), 0.0 = completely inelastic (velocity zeroed). Values outside [0,1] will be clamped to this range.");
    RTX_OPTION("rtx.particles.globalPreset", float, collisionThickness, 5.f, "The maximum penetration depth (in centimeters) at which a particle will still collide with geometry.  Particles that penetrate deeper than this value are considered to have passed through thin objects and will not collide.");
    RTX_OPTION("rtx.particles.globalPreset", bool, useTurbulence, false, "Enable turbulence simulation.");
    RTX_OPTION("rtx.particles.globalPreset", float, turbulenceForce, 5.f, "How much turbulence influences the velocity of a particle as an external force (represented in centimeters per second squared).");
    RTX_OPTION("rtx.particles.globalPreset", float, turbulenceFrequency, .05f, "Frequency (rate of change) of the turbulence forces. Lower values change slowly; higher values change rapidly.  This is specified in centimeters.");
    RTX_OPTION("rtx.particles.globalPreset", bool, enableMotionTrail, false, "Elongates the particle with respect to velocity, texture edges are preserved, with only the center being stretched which provides a motion blur like effect on the particles themselves.  This will automatically align particles rotation with their individual velocity (similar to rtx.particles.globalPreset.alignParticlesToVelocity) and so rotation parameters are no longer taken into account when this setting is enabled.");
    RTX_OPTION("rtx.particles.globalPreset", float, motionTrailMultiplier, 1.f, "When enableMotionTrail is set to enabled, this value can be used to increase (or decrease) the length of the tail artificially, which is determined by the velocity.  A value of 1 (the default) will ensure each particle is the exact size of the motion over the previous frame.  Values greater than 1 will increase that size linearly.  Likewise for smaller than 1.  0 and below is an invalid value.");
    RTX_OPTION("rtx.particles.globalPreset", ParticleBillboardType, billboardType, ParticleBillboardType::FaceCamera_Spherical, "Billboard type to use for the global particle preset.");
    RTX_OPTION("rtx.particles.globalPreset", ParticleSpriteSheetMode, spriteSheetMode, ParticleSpriteSheetMode::UseMaterialSpriteSheet, "Sprite sheet mode to use for generating particle UVs.  Options are, 0: Prefer material sprite sheet parameters - 1: Animate spritesheet with respect to the lifetime of the particle - 2: Pick a random sprite from the sheet per particle to use as the texture.");
    RTX_OPTION("rtx.particles.globalPreset", Vector3, attractorPosition, Vector3(0.f, 0.f, 0.f), "The position in world space of the 'attractor' - which can be used to make particles be drawn to and even orbit a particular location.");
    RTX_OPTION("rtx.particles.globalPreset", float, attractorForce, 0.f, "How strongly should the particles be attracted to the the attractor position.  A value of 0 defines no attraction what soever, the unit is centimeters per second per second.");
    RTX_OPTION("rtx.particles.globalPreset", float, attractorRadius, 0.f, "Tunable falloff for the attractor - outside of this radius the attractor has no effect.");
    RTX_OPTION("rtx.particles.globalPreset", ParticleCollisionMode, collisionMode, ParticleCollisionMode::Bounce, "Selects the collision mode for the particle - which controls behaviour on collision (if enabled). 0: Bounce on collision.  1: Stop all motion on collision.  2: Kill particle on collision.");
    RTX_OPTION("rtx.particles.globalPreset", float, dragCoefficient, 0.f, "Slows particles down over time, like air-resistance.  This parameter must be greater than 0.  0 means particles wont slow down due to drag, for values larger than this particles will slow over time without any external force being applied.");
    RTX_OPTION("rtx.particles.globalPreset", bool, restrictVelocityX, false, "Restricts particle velocity in the X axis.");
    RTX_OPTION("rtx.particles.globalPreset", bool, restrictVelocityY, false, "Restricts particle velocity in the Y axis.");
    RTX_OPTION("rtx.particles.globalPreset", bool, restrictVelocityZ, false, "Restricts particle velocity in the Z axis.");
    RTX_OPTION("rtx.particles.globalPreset", ParticleRandomFlipAxis, randomFlipAxis, ParticleRandomFlipAxis::None, "Allows the particle to be flipped randomly on spawn based on the selection here.  Controlled per axis (or both).  This feature helps hide repetition when reusing a single particle texture multiple times.");
    RTX_OPTION("rtx.particles.globalPreset", float, initialRotationDeviationDegrees, 0.f, "Range of degrees to rotate each particle by on spawn.");


    void setupConstants(RtxContext* ctx, ParticleSystemConstants& constants);

    void allocStaticBuffers(DxvkContext* ctx);
    void writeSpawnContextsToGpu(RtxContext* ctx);
    Rc<DxvkBuffer> prepareSpawnDistribution(RtxContext* ctx, const RtInstance& instance, const GpuSpawnContext& spawnContext);

    // Returns the spawn prev transform, collapsing it to currTransform on a motion discontinuity.
    Matrix4 resolveSpawnPrevTransform(const RtInstance& instance, const Matrix4& currTransform, const Matrix4& prevTransform, uint32_t currentFrameId);

    void prepareForNextFrame();

    bool fetchParticleSystem(DxvkContext* ctx, const DrawCallState& drawCallState, RtxParticleSystemDesc desc, const MaterialData& renderMaterialData, ParticleSystem** materialSystem);

    // Returns the fraction of an emitter's births to keep, from its distance to the frame's cameras.
    float calcThinningSpawnFraction(const RtxParticleSystemDesc& desc, const ParticleSystem& particleSystem, const RtInstance& instance) const;

    static uint32_t getNumberOfParticlesToSpawn(ParticleSystem* materialSystem, const DrawCallState& drawCallState, float spawnFraction);

  public:
    RtxParticleSystemManager(DxvkDevice* device);
    ~RtxParticleSystemManager() = default;

    /**
      * Displays ImGui settings for this particle system.
      */
    static void showImguiSettings();

    /**
      * Creates a valid descriptor for a particle system using the global settings.
      */
    static RtxParticleSystemDesc createGlobalParticleSystemDesc();

    /**
      * Spawns particles for a given instance
      * typically called once per draw call. This method:
      * - Retrieves or creates the MaterialSystem for the drawCallState.
      * - Determines how many particles to spawn.
      * - Schedules the spawn (particles are actually allocated during simulation).
      *
      * \param ctx                Command list to perform any potential allocation clears with.
      * \param desc               Description for the particle system.
      * \param instance           Emitter whose stable identity survives scene compaction.
      * \param drawCallState      The current draw call state referencing material info.
      * \param renderMaterialData The material preference to apply to particle system
      */
    void spawnParticles(DxvkContext* ctx, const RtxParticleSystemDesc& desc, const RtInstance& instance, const DrawCallState& drawCallState, const MaterialData& overrideMaterial);

    /**
      * Issues the draw state (vertex buffer, index buffer) for rendering particles
      * onto the provided RtxContext.
      *
      * \param ctx The RtxContext in which to set draw state.
      */
    void submitDrawState(RtxContext* ctx) const;

    /**
      * Performs the particle simulation steps:
      * - Writes current spawn contexts to GPU.
      * - Issues compute passes for updating particle positions, applying forces, and
      *   culling expired particles.
      * - Increments generation and cleans up for the next frame.
      *
      * \param ctx           The RtxContext for issuing GPU commands.
      */
    void simulate(RtxContext* ctx);
  };
}
