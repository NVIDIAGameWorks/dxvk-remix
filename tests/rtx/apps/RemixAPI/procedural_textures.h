#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

// Generates the pixels of the textures that the RemixAPI texture test creates with CreateTextureFromMemory.
namespace procedural {

  // Converts a float to an IEEE 754 half float.
  // Values too small for a normal half float become zero, and values too large become infinity.
  inline uint16_t toHalf(float f) {
    uint32_t fbits;
    memcpy(&fbits, &f, 4);
    const uint32_t sign = (fbits >> 16) & 0x8000;
    const int32_t exp = ((fbits >> 23) & 0xFF) - 127;
    const uint32_t mantissa = fbits & 0x7FFFFF;
    if (exp > 15) {
      return static_cast<uint16_t>(sign | 0x7C00);
    }
    if (exp < -14) {
      return static_cast<uint16_t>(sign);
    }
    return static_cast<uint16_t>(sign | ((exp + 15) << 10) | (mantissa >> 13));
  }

  // Fills a 64x64 RGBA8 checkerboard of 8x8 squares.
  inline void generateCheckerboard(std::vector<uint8_t>& out, uint32_t& w, uint32_t& h) {
    w = 64;
    h = 64;
    out.resize(w * h * 4);
    for (uint32_t y = 0; y < h; y++) {
      for (uint32_t x = 0; x < w; x++) {
        const bool white = ((x / 8) + (y / 8)) % 2 == 0;
        const uint8_t c = white ? 255 : 40;
        const uint32_t i = (y * w + x) * 4;
        out[i + 0] = c;
        out[i + 1] = c;
        out[i + 2] = c;
        out[i + 3] = 255;
      }
    }
  }

  // Fills a 64x64 RGBA float texture with red, green, blue and white quadrants.
  // A format that lacks a channel or swaps two shows different quadrant colors.
  inline void generateColorQuadrants(std::vector<float>& out, uint32_t& w, uint32_t& h) {
    w = 64;
    h = 64;
    constexpr float kColors[4][3] = {
      { 1.0f, 0.0f, 0.0f },
      { 0.0f, 1.0f, 0.0f },
      { 0.0f, 0.0f, 1.0f },
      { 1.0f, 1.0f, 1.0f },
    };
    out.resize(w * h * 4);
    for (uint32_t y = 0; y < h; y++) {
      for (uint32_t x = 0; x < w; x++) {
        const float* color = kColors[(y / (h / 2)) * 2 + x / (w / 2)];
        const uint32_t i = (y * w + x) * 4;
        out[i + 0] = color[0];
        out[i + 1] = color[1];
        out[i + 2] = color[2];
        out[i + 3] = 1.0f;
      }
    }
  }

  // Fills a 128x128 RGBA8 normal map in the OpenGL convention.
  // A horizontal crease runs from 10% to 20% of the height, and a hemisphere bulge is centered at 60%.
  inline void generateBulgeNormalMap(std::vector<uint8_t>& out, uint32_t& w, uint32_t& h) {
    w = 128;
    h = 128;
    constexpr float kInvSqrt2 = 0.70710678f;
    constexpr float kBulgeRadius = 0.2f;
    out.resize(w * h * 4);

    for (uint32_t y = 0; y < h; y++) {
      const float vt = static_cast<float>(y) / h;

      // The crease tilts up in its upper half and down in its lower half.
      float rowNy = 0.0f;
      float rowNz = 1.0f;
      if (vt >= 0.10f && vt < 0.15f) {
        rowNy = kInvSqrt2;
        rowNz = kInvSqrt2;
      } else if (vt >= 0.15f && vt < 0.20f) {
        rowNy = -kInvSqrt2;
        rowNz = kInvSqrt2;
      }

      for (uint32_t x = 0; x < w; x++) {
        float nx = 0.0f;
        float ny = rowNy;
        float nz = rowNz;

        const float cu = (x + 0.5f) / w - 0.5f;
        const float cv = vt - 0.6f;
        const float d2 = (cu * cu + cv * cv) / (kBulgeRadius * kBulgeRadius);
        if (d2 < 1.0f) {
          const float bnx = cu / kBulgeRadius;
          const float bny = -cv / kBulgeRadius;
          const float bnz = sqrtf(1.0f - d2);
          const float len = sqrtf(bnx * bnx + bny * bny + bnz * bnz);
          nx = bnx / len;
          ny = bny / len;
          nz = bnz / len;
        }

        const uint32_t i = (y * w + x) * 4;
        out[i + 0] = static_cast<uint8_t>(nx * 127.5f + 127.5f);
        out[i + 1] = static_cast<uint8_t>(ny * 127.5f + 127.5f);
        out[i + 2] = static_cast<uint8_t>(nz * 127.5f + 127.5f);
        out[i + 3] = 255;
      }
    }
  }

  // Fills a 128x128 R8 heightmap with a horizontal ridge from 80% to 90% of the height, which peaks at 85%.
  inline void generateRidgeHeightmap(std::vector<uint8_t>& out, uint32_t& w, uint32_t& h) {
    w = 128;
    h = 128;
    out.resize(w * h);
    for (uint32_t y = 0; y < h; y++) {
      const float vt = static_cast<float>(y) / h;
      uint8_t height = 0;
      if (vt >= 0.80f && vt < 0.85f) {
        const float t = (vt - 0.80f) / 0.05f;
        height = static_cast<uint8_t>(t * 255.0f);
      } else if (vt >= 0.85f && vt < 0.90f) {
        const float t = 1.0f - (vt - 0.85f) / 0.05f;
        height = static_cast<uint8_t>(t * 255.0f);
      }
      for (uint32_t x = 0; x < w; x++) {
        out[y * w + x] = height;
      }
    }
  }

  // Fills a 1024x512 RGBA16F equirectangular sky with a sun disc and its glow.
  inline void generateHdrSky(std::vector<uint16_t>& out, uint32_t& w, uint32_t& h) {
    w = 1024;
    h = 512;
    constexpr float kSunU = 0.15f;
    constexpr float kSunV = 0.18f;
    constexpr float kSunRadius = 0.012f;
    constexpr float kSunLuminance = 1200.0f;
    constexpr float kPi = 3.14159265f;

    out.resize(w * h * 4);
    for (uint32_t y = 0; y < h; y++) {
      const float v = static_cast<float>(y) / static_cast<float>(h - 1);
      const float elevation = (1.0f - v) * kPi;

      const float skyR = 0.05f + 0.4f * v * v;
      const float skyG = 0.1f + 0.3f * v;
      const float skyB = 0.6f * (1.0f - v * v) + 0.15f * v;

      for (uint32_t x = 0; x < w; x++) {
        const float u = static_cast<float>(x) / static_cast<float>(w - 1);
        float dU = u - kSunU;
        const float dV = v - kSunV;
        // The sky wraps around horizontally.
        if (dU > 0.5f) {
          dU -= 1.0f;
        } else if (dU < -0.5f) {
          dU += 1.0f;
        }
        const float sinEl = sinf(elevation);
        const float angDist = sqrtf((dU * sinEl) * (dU * sinEl) + dV * dV);

        float r = skyR;
        float g = skyG;
        float b = skyB;
        if (angDist < kSunRadius) {
          r = kSunLuminance;
          g = kSunLuminance * 0.95f;
          b = kSunLuminance * 0.8f;
        } else {
          const float d = angDist - kSunRadius;
          const float glow = std::exp(-d * 40.0f) * 8.0f + std::exp(-d * 8.0f) * 1.5f;
          r += glow;
          g += glow * 0.8f;
          b += glow * 0.4f;
        }

        const uint32_t i = (y * w + x) * 4;
        out[i + 0] = toHalf(r);
        out[i + 1] = toHalf(g);
        out[i + 2] = toHalf(b);
        out[i + 3] = toHalf(1.0f);
      }
    }
  }

}
