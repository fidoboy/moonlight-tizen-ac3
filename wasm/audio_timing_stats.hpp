#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>

// Statistics are deliberately bounded to 32-bit atomics for WebAssembly targets
// that do not provide native lock-free 64-bit atomic operations.
inline void SaturatingAtomicAdd(std::atomic<uint32_t>& counter, uint32_t increment) {
  uint32_t current = counter.load(std::memory_order_relaxed);
  while (current != std::numeric_limits<uint32_t>::max()) {
    const uint32_t remaining = std::numeric_limits<uint32_t>::max() - current;
    const uint32_t next = increment > remaining
      ? std::numeric_limits<uint32_t>::max()
      : current + increment;
    if (counter.compare_exchange_weak(
          current, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
      return;
    }
  }
}

