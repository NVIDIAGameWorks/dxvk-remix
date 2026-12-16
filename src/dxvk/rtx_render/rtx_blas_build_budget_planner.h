/*
* Copyright (c) 2026, NVIDIA CORPORATION. All rights reserved.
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

#include <algorithm>
#include <cstdint>
#include <unordered_set>
#include <vector>

#include "../dxvk_scoped_annotation.h"

namespace dxvk {
  // Decides which waiting replacement meshes build their ray tracing data in the next frame.
  // It depends only on its inputs, so that it can be tested without a device.
  namespace blas_budget {
    // Work that several requests can need, such as the first build of a geometry they share.
    // The first admitted request that needs it pays for it.
    struct Cost {
      uint64_t key = 0;        // Identifies the work
      uint64_t triangles = 0;
      uint64_t bytes = 0;      // New video memory: BLAS, build scratch or a geometry copy
    };

    struct Request {
      uint32_t id = 0;             // The caller's handle, returned in Plan::admitted
      uint32_t firstFrame = 0;     // The frame of the request's first draw
      std::vector<Cost> costs {};  // The work its draw needs that has not been done
      bool absent = false;         // Its replacement was not drawn in the frame that just ended
    };

    struct Admission {
      uint32_t id = 0;
      std::vector<Cost> paid {};  // The costs that this admission paid, without those an earlier admission of the plan paid
    };

    // The work that the admissions of one frame may add, and the video memory that they and the BLASes waiting for compaction may hold.
    struct Limits {
      double frameTriangles = 0.0;
      double frameBytes = 0.0;
      uint64_t uncompactedBytes = 0;              // Held by BLASes that wait for compaction
      uint64_t maxUncompactedBytes = UINT64_MAX;  // The most that these and the admissions may hold
    };

    // The ceiling on uncompacted memory for a GPU with this much memory.
    // Like the texture budget's limit, a row covers GPUs up to its size, plus 512 MiB for sizes between the rows.
    inline uint64_t uncompactedLimitBytes(uint64_t gpuMemoryBytes) {
      constexpr uint64_t MiB = 1ull << 20;
      constexpr struct { uint64_t gpuMemoryGib; uint64_t limitMib; } Rows[] = {
        { 6, 256 }, { 8, 512 }, { 12, 1024 }, { 16, 2048 }, { 24, 3072 },
      };
      for (const auto& row : Rows) {
        if (gpuMemoryBytes <= (row.gpuMemoryGib << 30) + 512 * MiB) {
          return row.limitMib * MiB;
        }
      }
      return gpuMemoryBytes / 8;
    }

    struct Plan {
      std::vector<Admission> admitted {};
    };

    // Admits requests drawn in the last frame before absent ones, each oldest first, then smaller first,
    // until the admitted work reaches the frame's triangle or memory limit. An absent replacement thus cannot hold the first place.
    // The request that reaches the limit is admitted too, so a plan admits at least one request.
    // A request that would take the memory waiting for compaction over its ceiling waits instead, unless nothing waits and nothing was admitted.
    // That memory comes back down as compaction runs, so the waiting requests always finish.
    // A request costs the work it needs that no earlier admission of the plan has paid for. Requests without cost are always admitted.
    inline Plan planAdmissions(const std::vector<Request>& requests, const Limits& limits) {
      ScopedCpuProfileZone();

      struct Candidate {
        const Request* request {};
        uint64_t triangles {};  // Of all its costs, for the order
      };
      std::vector<Candidate> candidates {};
      candidates.reserve(requests.size());
      for (const Request& request : requests) {
        uint64_t triangles = 0;
        for (const Cost& cost : request.costs) {
          triangles += cost.triangles;
        }
        candidates.push_back({ &request, triangles });
      }
      std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        if (a.request->absent != b.request->absent) {
          return !a.request->absent;
        }
        if (a.request->firstFrame != b.request->firstFrame) {
          return a.request->firstFrame < b.request->firstFrame;
        }
        if (a.triangles != b.triangles) {
          return a.triangles < b.triangles;
        }
        return a.request->id < b.request->id;
      });

      Plan plan {};
      std::unordered_set<uint64_t> paidKeys {};
      uint64_t admittedTriangles = 0;
      uint64_t admittedBytes = 0;
      bool limitReached = false;
      bool admittedCostly = false;
      for (const Candidate& candidate : candidates) {
        const Request& request = *candidate.request;
        uint64_t triangles = 0;
        uint64_t bytes = 0;
        for (const Cost& cost : request.costs) {
          if (paidKeys.count(cost.key) == 0) {
            triangles += cost.triangles;
            bytes += cost.bytes;
          }
        }
        // Once the admitted work reaches a limit, only requests without cost follow.
        const bool costly = triangles != 0 || bytes != 0;
        if (costly && limitReached) {
          continue;
        }
        // A mesh larger than the ceiling is admitted alone once nothing waits for compaction.
        if (costly) {
          const uint64_t held = limits.uncompactedBytes + admittedBytes;
          const bool fits = held <= limits.maxUncompactedBytes && bytes <= limits.maxUncompactedBytes - held;
          if (!fits && (limits.uncompactedBytes != 0 || admittedCostly)) {
            limitReached = true;
            continue;
          }
        }

        Admission admission { request.id };
        for (const Cost& cost : request.costs) {
          if (paidKeys.insert(cost.key).second) {
            admission.paid.push_back(cost);
          }
        }
        plan.admitted.push_back(std::move(admission));
        if (costly) {
          admittedTriangles += triangles;
          admittedBytes += bytes;
          admittedCostly = true;
          limitReached = double(admittedTriangles) >= limits.frameTriangles || double(admittedBytes) >= limits.frameBytes;
        }
      }
      return plan;
    }
  }
}
