#include "../wasm/audio_timing_stats.hpp"

#include <cassert>
#include <cstdint>
#include <limits>
#include <thread>
#include <vector>

int main() {
  std::atomic<uint32_t> counter{std::numeric_limits<uint32_t>::max() - 2};
  SaturatingAtomicAdd(counter, 10);
  assert(counter.load(std::memory_order_relaxed) == std::numeric_limits<uint32_t>::max());
  SaturatingAtomicAdd(counter, 1);
  assert(counter.load(std::memory_order_relaxed) == std::numeric_limits<uint32_t>::max());

  std::atomic<uint32_t> concurrentCounter{0};
  writers.clear();
  for (uint32_t thread = 0; thread < 4; ++thread) {
    writers.emplace_back([&concurrentCounter] {
      for (uint32_t i = 0; i < 10000; ++i) {
        SaturatingAtomicAdd(concurrentCounter, 1);
      }
    });
  }
  for (auto& writer : writers) writer.join();
  assert(concurrentCounter.load(std::memory_order_relaxed) == 40000);

  return 0;
}
