/*
* Copyright (c) 2024, NVIDIA CORPORATION. All rights reserved.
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
#include <unordered_map>

#include "util_matrix.h"
#include "util_vector.h"
#include "util_fast_cache.h"
#include "./log/log.h"

namespace dxvk {
  // A structure to allow for quickly returning data close to a specific position.
  // Multiple entries may share the same transform hash (e.g. distinct draw calls
  // at the same position). The cache uses a multimap so callers can iterate over
  // all colliding entries via a filter function.
  template<class T>
  class SpatialMap {
  private:
    struct Entry {
      const T* data;
      Vector3 centroid;
      XXH64_hash_t transformHash;
      Entry() : data(nullptr), centroid(0.f), transformHash(0) { }
      Entry(const T* data, const Vector3& centroid, XXH64_hash_t transformHash) : data(data), centroid(centroid), transformHash(transformHash) { }
      Entry(const Entry& other) : data(other.data), centroid(other.centroid), transformHash(other.transformHash) { }
    };
  public:
    SpatialMap(float cellSize) : m_cellSize(cellSize) {
      if (m_cellSize <= 0) {
        ONCE(Logger::err("Invalid cell size in SpatialMap. cellSize must be greater than 0."));
        m_cellSize = 1.f;
      }
    }

    SpatialMap& operator=(SpatialMap&& other) {
      m_cellSize = other.m_cellSize;
      m_cells = std::move(other.m_cells);
      m_cache = std::move(other.m_cache);
      return *this;
    }

    // Iterates all entries at the given transform and calls visitor(data) for each.
    // If the visitor returns true, iteration stops (early out).
    void forEachAtTransform(const Matrix4& transform, std::function<bool(const T*)> visitor) const {
      XXH64_hash_t transformHash = XXH64(&transform, sizeof(transform), 0);
      auto range = m_cache.equal_range(transformHash);
      for (auto iter = range.first; iter != range.second; ++iter) {
        if (visitor(iter->second.data)) {
          return;
        }
      }
    }

    // Returns the entry closest to `centroid` that passes the `filter` and is less than `sqrt(maxDistSqr)` units from `centroid`.
    // Of entries at the same distance, the one with the smallest `tieBreak` wins if it is given, else the first one found.
    const T* getNearestData(const Vector3& centroid, float maxDistSqr, float& nearestDistSqr, std::function<bool(const T*)> filter,
                            std::function<std::pair<float, float>(const T*)> tieBreak = nullptr) const {
      static const std::array kOffsets{
        Vector3i{0, 0, 0},
        Vector3i{0, 0, 1},
        Vector3i{0, 1, 0},
        Vector3i{0, 1, 1},
        Vector3i{1, 0, 0},
        Vector3i{1, 0, 1},
        Vector3i{1, 1, 0},
        Vector3i{1, 1, 1}
      };
      const Vector3 cellPosition = centroid / m_cellSize - Vector3(0.5f, 0.5f, 0.5f);
      const Vector3i floorPos(int(std::floor(cellPosition.x)), int(std::floor(cellPosition.y)), int(std::floor(cellPosition.z)));

      const T* nearestData = nullptr;
      nearestDistSqr = FLT_MAX;
      std::pair<float, float> nearestTieBreak { FLT_MAX, FLT_MAX };
      for (const Vector3i& offset : kOffsets) {
        auto cell = m_cells.find(floorPos + offset);
        if (cell == m_cells.end()) {
          continue;
        }
        for (const Entry& entry : cell->second) {
          if (!filter(entry.data)) {
            continue;
          }
          const float distSqr = lengthSqr(entry.centroid - centroid);
          if (tieBreak) {
            if (distSqr <= maxDistSqr && distSqr <= nearestDistSqr) {
              const std::pair<float, float> entryTieBreak = tieBreak(entry.data);
              if (distSqr < nearestDistSqr || entryTieBreak < nearestTieBreak) {
                nearestDistSqr = distSqr;
                nearestTieBreak = entryTieBreak;
                nearestData = entry.data;
              }
            }
            continue;
          }
          if (distSqr <= maxDistSqr && distSqr < nearestDistSqr) {
              nearestDistSqr = distSqr;
            if (nearestDistSqr == 0.0f) {
              return entry.data;
            }
            nearestData = entry.data;
          }
        }
      }
      return nearestData;
    }
    
    XXH64_hash_t insert(const Vector3& centroid, const Matrix4& transform, const T* data) {
      XXH64_hash_t transformHash = XXH64(&transform, sizeof(transform), 0);
      m_cache.emplace(std::piecewise_construct,
          std::forward_as_tuple(transformHash),
          std::forward_as_tuple(data, centroid, transformHash));
      m_cells[getCellPos(centroid)].emplace_back(data, centroid, transformHash);
      return transformHash;
    }

    void erase(const XXH64_hash_t& transformHash, const T* data) {
      auto range = m_cache.equal_range(transformHash);
      for (auto iter = range.first; iter != range.second; ++iter) {
        if (iter->second.data == data) {
          eraseFromCell(iter->second.centroid, transformHash, data);
          m_cache.erase(iter);
          return;
        }
      }
      ONCE(Logger::warn("Specified entry was missing in SpatialMap::erase()."));
    }

    XXH64_hash_t move(const XXH64_hash_t& oldTransformHash, const Vector3& centroid, const Matrix4& newTransform, const T* data) {
      XXH64_hash_t transformHash = XXH64(&newTransform, sizeof(newTransform), 0);

      if (oldTransformHash != transformHash) {
        erase(oldTransformHash, data);
        transformHash = insert(centroid, newTransform, data);
      }
      return transformHash;
    }

    void rebuild(float cellSize) {
      m_cellSize = cellSize;
      m_cells.clear();
      for (auto& pair : m_cache) {
        m_cells[getCellPos(pair.second.centroid)].emplace_back(pair.second);
      }
    }

    size_t size() const {
      return m_cache.size();
    }

  private:

    Vector3i getCellPos(const Vector3& position) const {
      const Vector3 scaledPos = position / m_cellSize;
      return Vector3i(int(std::floor(scaledPos.x)), int(std::floor(scaledPos.y)), int(std::floor(scaledPos.z))); 
    }

    void eraseFromCell(const Vector3& pos, XXH64_hash_t hash, const T* data) {
      auto cellIter = m_cells.find(getCellPos(pos));
      if (cellIter == m_cells.end()) {
        ONCE(Logger::err("Specified cell was already empty in SpatialMap::erase()."));
        assert(false);
        return;
      }

      std::vector<Entry>& cell = cellIter->second;
      for (auto iter = cell.begin(); iter != cell.end(); ++iter) {
        if (iter->transformHash == hash && iter->data == data) {
          if (cell.size() > 1) {
            std::swap(*iter, cell.back());
            cell.pop_back();
          } else {
            m_cells.erase(cellIter);
          }
          return;
        }
      }

      Logger::err("Couldn't find matching data in SpatialMap::erase().");
    }

    float m_cellSize;
    fast_spatial_cache<std::vector<Entry>> m_cells;
    fast_unordered_multimap<Entry> m_cache;
  };
}
