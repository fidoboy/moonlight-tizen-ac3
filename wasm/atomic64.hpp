#pragma once

#include <atomic>

// 64-bit value shared between threads without WebAssembly i64 atomics.
//
// std::atomic<uint64_t>/std::atomic<double> compile to i64.atomic.* opcodes.
// The V8 in Tizen 5.5 (Chromium 69) does not implement those on 32-bit ARM
// and crashes the renderer while compiling the module, which kills the app
// during "Starting background services...". This wrapper keeps the
// std::atomic member API used by the callers but guards the value with an
// atomic_flag spinlock, which lowers to 8/32-bit atomics only. The guarded
// sections are a few instructions long, so contention is negligible.
template <typename T>
class Atomic64 {
public:
  constexpr Atomic64(T value = T()) noexcept : m_Value(value) {}
  Atomic64(const Atomic64&) = delete;
  Atomic64& operator=(const Atomic64&) = delete;

  T load(std::memory_order = std::memory_order_seq_cst) const noexcept {
    Guard guard(m_Lock);
    return m_Value;
  }

  void store(T value, std::memory_order = std::memory_order_seq_cst) noexcept {
    Guard guard(m_Lock);
    m_Value = value;
  }

  T exchange(T value, std::memory_order = std::memory_order_seq_cst) noexcept {
    Guard guard(m_Lock);
    T previous = m_Value;
    m_Value = value;
    return previous;
  }

  T fetch_add(T delta, std::memory_order = std::memory_order_seq_cst) noexcept {
    Guard guard(m_Lock);
    T previous = m_Value;
    m_Value = previous + delta;
    return previous;
  }

  operator T() const noexcept { return load(); }

private:
  class Guard {
  public:
    explicit Guard(std::atomic_flag& lock) noexcept : m_Lock(lock) {
      while (m_Lock.test_and_set(std::memory_order_acquire)) {
      }
    }
    ~Guard() { m_Lock.clear(std::memory_order_release); }

  private:
    std::atomic_flag& m_Lock;
  };

  mutable std::atomic_flag m_Lock = ATOMIC_FLAG_INIT;
  T m_Value;
};
