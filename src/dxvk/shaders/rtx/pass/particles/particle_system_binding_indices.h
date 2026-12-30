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

#include "rtx/pass/common_binding_indices.h"
#include "rtx/utility/shader_types.h"
#include "particle_system_common.h"

#ifndef __cplusplus
// Defined in noise.slangh, which also requires the blue-noise binding.
float randomFloat(uint2 x);

enum class ParticleRandomSample : uint {
  SpawnTime,
  Lifetime,
  InitialRotation,
  Color,
  RotationSpeed,
  Size,
  SpriteFrame,
  TextureFlip,
};

// Give each property a stable sample derived from the particle's stored seed.
float sampleParticleRandom(float seed, ParticleRandomSample sample) {
  return randomFloat(uint2(floatBitsToUint(seed), uint(sample)));
}
#endif

const static float kMinimumParticleLife = 1.f / 30; // assume this so we dont have spawned particles that live shorter than a frame

struct GpuParticle {
  vec3 position;
  uint enBaseColor;

  vec3 velocity;
  float randSeed;

  f16vec4 uvMinMax;
  half rotation;
  half timeToLive;
  uint emitterObjectPickingValue;

  const static uint16_t kDeadTimeToLiveSentinel = 0x7C00;
  const static uint16_t kRejectedSpawnRotationSentinel = 0x7E00;

#ifdef __cplusplus
  // This ensures that `timeToLive` is initialized with the correct value.
  static const uint kBufferClearValue = (kDeadTimeToLiveSentinel << 16) | kDeadTimeToLiveSentinel;
#else
  [mutating]
  void reset(GpuParticleSystem system, float3 worldPosition, float3 worldVelocity, f16vec4 _uvMinMax, vec4 color, float seed) {
    randSeed = seed;
    const float rotationSample = sampleParticleRandom(seed, ParticleRandomSample::InitialRotation);
    rotation = half((rotationSample * 2.0f - 1.0f) * radians(system.desc.initialRotationDeviationDegrees));
    timeToLive = initialTimeToLive(system);
    enBaseColor = float4x32ToUnorm4x8(color);
    position = worldPosition;
    velocity = worldVelocity;
    uvMinMax = _uvMinMax;
  }

  [mutating]
  void setDead() {
    timeToLive = reinterpret<half>(kDeadTimeToLiveSentinel);
  }

  bool isDead() {
    return timeToLive == reinterpret<half>(kDeadTimeToLiveSentinel);
  }

  // Rejected slots retain their normal age for conservative ring retirement.
  [mutating]
  void rejectSpawn() {
    rotation = reinterpret<half>(kRejectedSpawnRotationSentinel);
  }

  bool isSpawnRejected() {
    return reinterpret<uint16_t>(rotation) == kRejectedSpawnRotationSentinel;
  }

  bool isSleeping() {
    return timeToLive <= 0 || isSpawnRejected();
  }

  float16_t initialTimeToLive(GpuParticleSystem system) {
    const float lifetimeSample = sampleParticleRandom(randSeed, ParticleRandomSample::Lifetime);
    return max(kMinimumParticleLife, system.varyTimeToLive(lifetimeSample));
  }

  float computeDataRow(ParticleAnimationDataRows initial, float rowFraction) {
    return (float(initial) + rowFraction + 0.5f) / float(ParticleAnimationDataRows::Count);
  }

  float4 color(GpuParticleSystem system, Sampler2D<float4> data) {
    const float colorSample = sampleParticleRandom(randSeed, ParticleRandomSample::Color);
    return unorm4x8ToFloat4x32(enBaseColor) * data.SampleLevel(float2(normalizedLife(system), computeDataRow(ParticleAnimationDataRows::MinColor, colorSample)), 0);
  }

  float16_t rotationSpeed(GpuParticleSystem system, Sampler2D<float4> data) {
    const float speedSample = sampleParticleRandom(randSeed, ParticleRandomSample::RotationSpeed);
    return data.SampleLevel(float2(normalizedLife(system), computeDataRow(ParticleAnimationDataRows::MinRotationSpeed, speedSample)), 0).x;
  }

  float2 size(GpuParticleSystem system, Sampler2D<float4> data) {
    const float sizeSample = sampleParticleRandom(randSeed, ParticleRandomSample::Size);
    return data.SampleLevel(float2(normalizedLife(system), computeDataRow(ParticleAnimationDataRows::MinSize, sizeSample)), 0).xy;
  }

  float16_t3 maxVelocity(GpuParticleSystem system, Sampler2D<float4> data) {
    return data.SampleLevel(float2(normalizedLife(system), computeDataRow(ParticleAnimationDataRows::MaxVelocity, 0.f)), 0).xyz;
  }

  // Gradually moves from 1 when born to 0 when dead over lifetime
  float16_t normalizedLife(GpuParticleSystem system) {
    return timeToLive / initialTimeToLive(system);
  }
#endif
};

struct ParticleVertex {
  vec3 position;
  uint color;
  vec2 texcoord;
};

// Draw order of the last geometry pass
struct ParticleSystemPopulateObjectPickingArgs {
  uint particleCount;
  uint particleTailOffset;
  uint maxNumParticles;
};


#define PARTICLE_SYSTEM_BINDING_CONSTANTS                              50
#define PARTICLE_SYSTEM_BINDING_SPAWN_CONTEXT_PARTICLE_MAPPING_INPUT   51
#define PARTICLE_SYSTEM_BINDING_SPAWN_CONTEXTS_INPUT                   52
#define PARTICLE_SYSTEM_BINDING_PREV_WORLD_POSITION_INPUT              53
#define PARTICLE_SYSTEM_BINDING_PREV_PRIMARY_SCREEN_SPACE_MOTION_INPUT 54
#define PARTICLE_SYSTEM_BINDING_PARTICLES_BUFFER_INPUT                 55
#define PARTICLE_SYSTEM_BINDING_ANIMATION_DATA_INPUT                   56
#define PARTICLE_SYSTEM_BINDING_SPAWN_DISTRIBUTION_INPUT               57
#define PARTICLE_SYSTEM_BINDING_THINNING_SCALES_INPUT                  58

#define PARTICLE_SYSTEM_BINDING_PARTICLES_BUFFER_INPUT_OUTPUT  60
#define PARTICLE_SYSTEM_BINDING_VERTEX_BUFFER_OUTPUT           61
#define PARTICLE_SYSTEM_BINDING_COUNTER_OUTPUT                 62
#define PARTICLE_SYSTEM_BINDING_SPAWN_DISTRIBUTION_OUTPUT        63
#define PARTICLE_SYSTEM_BINDING_OBJECT_PICKING_OUTPUT          64
#define PARTICLE_SYSTEM_BINDING_THINNING_SCALES_OUTPUT         65

#define PARTICLE_SYSTEM_MIN_BINDING                           PARTICLE_SYSTEM_BINDING_CONSTANTS

#if PARTICLE_SYSTEM_MIN_BINDING <= COMMON_MAX_BINDING
#error "Increase the base index of dust particles bindings to avoid overlap with common bindings!"
#endif
