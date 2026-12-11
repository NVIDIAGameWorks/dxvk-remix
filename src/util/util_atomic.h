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

#include <atomic>

namespace dxvk {

  /**
   * \brief Copyable atomic
   *
   * Behaves like std::atomic, but can be copied, which lets a struct holding one stay
   * copyable. Copies are not atomic with respect to each other, so this is only meant for
   * state that is copied while no other thread is touching the source.
   */
  template<typename T>
  class CopyableAtomic : public std::atomic<T> {
  public:
    using std::atomic<T>::atomic;
    using std::atomic<T>::operator =;

    CopyableAtomic() = default;

    CopyableAtomic(const CopyableAtomic& other)
    : std::atomic<T>(other.load(std::memory_order_relaxed)) {
    }

    CopyableAtomic& operator = (const CopyableAtomic& other) {
      this->store(other.load(std::memory_order_relaxed), std::memory_order_relaxed);
      return *this;
    }
  };

  template<typename T>
  void atomic_max(std::atomic<T>& atom, T val) {
    T current = atom.load(std::memory_order_relaxed);
    while (current < val && !atom.compare_exchange_weak(current, val,
      std::memory_order_relaxed, std::memory_order_relaxed)) {
        // `current` is automatically updated by compare_exchange_weak if it fails
      }
  }

} // namespace dxvk
