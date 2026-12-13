#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>

namespace emss_audio {

// Lock-free callback gate. The high bit selects queued processing; the low bits
// count callbacks already admitted to the legacy direct path.
class AudioRouteGate {
public:
  bool TryBeginDirect() {
    uint64_t state = m_State.load(std::memory_order_acquire);
    while ((state & kQueueRouteBit) == 0) {
      if (m_State.compare_exchange_weak(state, state + 1,
            std::memory_order_acq_rel, std::memory_order_acquire)) {
        return true;
      }
    }
    return false;
  }

  void EndDirect() {
    bool becameIdle = false;
    {
      // Pair the state change with the wait mutex so a waiter cannot miss the
      // transition to zero between checking the predicate and sleeping.
      std::lock_guard<std::mutex> lock(m_DirectWaitMutex);
      const uint64_t previous = m_State.fetch_sub(1, std::memory_order_acq_rel);
      becameIdle = (previous & kDirectCountMask) == 1;
    }
    if (becameIdle) m_DirectChanged.notify_all();
  }

  void WaitForDirectIdle() {
    std::unique_lock<std::mutex> lock(m_DirectWaitMutex);
    m_DirectChanged.wait(lock, [this] { return DirectInFlight() == 0; });
  }

  bool WaitForDirectIdleUntil(std::chrono::steady_clock::time_point deadline) {
    std::unique_lock<std::mutex> lock(m_DirectWaitMutex);
    return m_DirectChanged.wait_until(lock, deadline, [this] {
      return DirectInFlight() == 0;
    });
  }

  void EnableQueueRoute() {
    m_State.fetch_or(kQueueRouteBit, std::memory_order_acq_rel);
  }

  void DisableQueueRoute() {
    m_State.fetch_and(kDirectCountMask, std::memory_order_acq_rel);
  }

  bool IsQueueRouteEnabled() const {
    return (m_State.load(std::memory_order_acquire) & kQueueRouteBit) != 0;
  }

  uint64_t DirectInFlight() const {
    return m_State.load(std::memory_order_acquire) & kDirectCountMask;
  }

private:
  static constexpr uint64_t kQueueRouteBit = uint64_t{1} << 63;
  static constexpr uint64_t kDirectCountMask = ~kQueueRouteBit;
  std::atomic<uint64_t> m_State{0};
  std::mutex m_DirectWaitMutex;
  std::condition_variable m_DirectChanged;
};

class AudioInputQueue {
public:
  using Clock = std::chrono::steady_clock;
  static constexpr size_t kSlotCount = 16;
  static constexpr size_t kMaxPacketSize = 4096;
  static constexpr uint64_t kMaxQueuedDurationUs = 100000;

  enum class Route {
    Direct,
    Starting,
    Active,
    Draining,
    Stopping,
    Failed
  };

  enum class SubmitResult {
    Direct,
    Queued,
    Dropped
  };

  enum class DrainWaitResult {
    Drained,
    Interrupted,
    TimedOut
  };

  enum class DirectWaitResult {
    Idle,
    Interrupted,
    TimedOut
  };

  struct Packet {
    size_t slotIndex = kSlotCount;
    const uint8_t* data = nullptr;
    int length = 0;
    uint64_t durationUs = 0;
    uint64_t sessionId = 0;
    uint64_t generation = 0;
  };

  struct Snapshot {
    uint64_t occupancyAverageUs = 0;
    uint64_t occupancyMaximumUs = 0;
    uint64_t droppedPackets = 0;
    uint64_t droppedStoppedPackets = 0;
    uint64_t droppedInvalidPackets = 0;
    uint64_t droppedCapacityPackets = 0;
    uint64_t evictedPendingPackets = 0;
    uint64_t droppedDrainTimeoutPackets = 0;
    uint64_t droppedShutdownPackets = 0;
    uint64_t droppedStartupAbortPackets = 0;
    uint64_t maximumMutexWaitUs = 0;
    uint64_t occupancySamples = 0;
    size_t pendingPackets = 0;
    size_t inUsePackets = 0;
    uint64_t queuedDurationUs = 0;
    Route route = Route::Direct;
  };

  SubmitResult Submit(const uint8_t* data, int length, uint64_t durationUs,
                      uint64_t sessionId, uint64_t generation) {
    const auto waitStart = Clock::now();
    std::unique_lock<std::mutex> lock(m_Mutex);
    const auto lockAcquired = Clock::now();
    const uint64_t waitUs = ToMicroseconds(lockAcquired - waitStart);
    m_MaximumMutexWaitUs = std::max(m_MaximumMutexWaitUs, waitUs);

    if (m_Route == Route::Direct) {
      ++m_DirectInFlight;
      return SubmitResult::Direct;
    }
    if (m_Route == Route::Stopping || m_Route == Route::Failed) {
      RecordDropped(DropReason::Stopped);
      return SubmitResult::Dropped;
    }
    if (length < 0 || length > static_cast<int>(kMaxPacketSize) ||
        (length > 0 && data == nullptr) || durationUs > kMaxQueuedDurationUs) {
      RecordDropped(DropReason::Invalid);
      return SubmitResult::Dropped;
    }
    if (m_RejectIncoming) {
      RecordDropped(DropReason::Stopped);
      return SubmitResult::Dropped;
    }

    size_t freeSlot = FindFreeSlot();
    while (freeSlot == kSlotCount ||
           m_QueuedDurationUs + durationUs > kMaxQueuedDurationUs) {
      const size_t oldestPending = FindOldestPendingSlot();
      if (oldestPending == kSlotCount) {
        RecordDropped(DropReason::Capacity);
        RecordOccupancy();
        return SubmitResult::Dropped;
      }
      DiscardSlot(oldestPending, DropReason::Evicted);
      freeSlot = FindFreeSlot();
    }

    Slot& slot = m_Slots[freeSlot];
    if (length > 0) {
      std::memcpy(slot.data.data(), data, static_cast<size_t>(length));
    }
    slot.length = length;
    slot.durationUs = durationUs;
    slot.sessionId = sessionId;
    slot.generation = generation;
    slot.sequence = ++m_NextSequence;
    slot.state = SlotState::Pending;
    ++m_PendingPackets;
    UpdateOccupancyTime();
    m_QueuedDurationUs += durationUs;
    RecordOccupancy();
    lock.unlock();
    m_Changed.notify_all();
    return SubmitResult::Queued;
  }

  void EndDirect() {
    const auto waitStart = Clock::now();
    std::unique_lock<std::mutex> lock(m_Mutex);
    const uint64_t waitUs = ToMicroseconds(Clock::now() - waitStart);
    m_MaximumMutexWaitUs = std::max(m_MaximumMutexWaitUs, waitUs);
    if (m_DirectInFlight > 0) {
      --m_DirectInFlight;
    }
    lock.unlock();
    m_Changed.notify_all();
  }

  bool Acquire(Packet& packet) {
    std::unique_lock<std::mutex> lock(m_Mutex);
    m_Changed.wait(lock, [this] {
      return ((m_Route == Route::Active || m_Route == Route::Draining) &&
             m_PendingPackets > 0) ||
             m_Route == Route::Direct ||
             m_Route == Route::Stopping ||
             m_Route == Route::Failed;
    });

    if (m_Route == Route::Direct || m_Route == Route::Stopping ||
        m_Route == Route::Failed) {
      return false;
    }

    const size_t index = FindOldestPendingSlot();
    if (index == kSlotCount) {
      return false;
    }

    Slot& slot = m_Slots[index];
    slot.state = SlotState::InUse;
    --m_PendingPackets;
    ++m_InUsePackets;
    packet.slotIndex = index;
    packet.data = slot.data.data();
    packet.length = slot.length;
    packet.durationUs = slot.durationUs;
    packet.sessionId = slot.sessionId;
    packet.generation = slot.generation;
    RecordOccupancy();
    return true;
  }

  void Release(size_t slotIndex, bool discarded = false) {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (slotIndex >= kSlotCount ||
        m_Slots[slotIndex].state != SlotState::InUse) {
      return;
    }
    Slot& slot = m_Slots[slotIndex];
    UpdateOccupancyTime();
    m_QueuedDurationUs -= std::min(m_QueuedDurationUs, slot.durationUs);
    slot.state = SlotState::Free;
    slot.length = 0;
    slot.durationUs = 0;
    --m_InUsePackets;
    if (discarded) ++m_DroppedPackets;
    RecordOccupancy();
    m_Changed.notify_all();
  }

  void SetStarting() {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Route == Route::Direct) {
      m_RejectIncoming = false;
      m_Route = Route::Starting;
    }
    m_Changed.notify_all();
  }

  void Activate() {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Route == Route::Starting || m_Route == Route::Draining) {
      m_RejectIncoming = false;
      m_Route = Route::Active;
    }
    m_Changed.notify_all();
  }

  void BeginDraining() {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Route == Route::Active) {
      m_RejectIncoming = false;
      m_Route = Route::Draining;
    }
    m_Changed.notify_all();
  }

  bool Reactivate() {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Route != Route::Draining) {
      return false;
    }
    m_RejectIncoming = false;
    m_Route = Route::Active;
    m_Changed.notify_all();
    return true;
  }

  DrainWaitResult WaitForDrainUntil(Clock::time_point deadline) {
    std::unique_lock<std::mutex> lock(m_Mutex);
    const bool completed = m_Changed.wait_until(lock, deadline, [this] {
      return m_Route != Route::Draining ||
             (m_PendingPackets == 0 && m_InUsePackets == 0);
    });
    if (m_Route != Route::Draining) {
      return DrainWaitResult::Interrupted;
    }
    if (completed && m_PendingPackets == 0 && m_InUsePackets == 0) {
      return DrainWaitResult::Drained;
    }
    return DrainWaitResult::TimedOut;
  }

  void ExpireDrainAndDiscardPending() {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Route != Route::Draining) {
      return;
    }
    m_RejectIncoming = true;
    for (size_t i = 0; i < kSlotCount; ++i) {
      if (m_Slots[i].state == SlotState::Pending) {
        DiscardSlot(i, DropReason::DrainTimeout);
      }
    }
    RecordOccupancy();
    m_Changed.notify_all();
  }

  void WaitForNoInFlight() {
    std::unique_lock<std::mutex> lock(m_Mutex);
    m_Changed.wait(lock, [this] {
      return m_InUsePackets == 0 && m_DirectInFlight == 0;
    });
  }

  bool CutToDirect(const std::function<void()>& beforeRouteSwitch) {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Route != Route::Draining || m_PendingPackets != 0 ||
        m_InUsePackets != 0 || m_DirectInFlight != 0) {
      return false;
    }
    if (beforeRouteSwitch) {
      beforeRouteSwitch();
    }
    m_RejectIncoming = false;
    m_Route = Route::Direct;
    m_Changed.notify_all();
    return true;
  }

  void Stop(bool failed = false) {
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_Route = failed ? Route::Failed : Route::Stopping;
    m_RejectIncoming = true;
    for (size_t i = 0; i < kSlotCount; ++i) {
      if (m_Slots[i].state == SlotState::Pending) {
        DiscardSlot(i, DropReason::Shutdown);
      }
    }
    RecordOccupancy();
    m_Changed.notify_all();
  }

  void FailStartingAndReturnToDirect() {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Route != Route::Starting) return;
    for (size_t i = 0; i < kSlotCount; ++i) {
      if (m_Slots[i].state == SlotState::Pending) {
        DiscardSlot(i, DropReason::StartupAbort);
      }
    }
    m_RejectIncoming = false;
    m_Route = Route::Direct;
    RecordOccupancy();
    m_Changed.notify_all();
  }

  bool Reset() {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_InUsePackets != 0 || m_DirectInFlight != 0) return false;
    for (auto& slot : m_Slots) slot = Slot{};
    m_Route = Route::Direct;
    m_RejectIncoming = false;
    m_NextSequence = 0;
    m_QueuedDurationUs = 0;
    m_DroppedPackets = 0;
    m_DroppedStoppedPackets = 0;
    m_DroppedInvalidPackets = 0;
    m_DroppedCapacityPackets = 0;
    m_EvictedPendingPackets = 0;
    m_DroppedDrainTimeoutPackets = 0;
    m_DroppedShutdownPackets = 0;
    m_DroppedStartupAbortPackets = 0;
    m_OccupancyWeightedUs = 0;
    m_OccupancyElapsedUs = 0;
    m_LastOccupancyUpdate = Clock::now();
    m_OccupancySamples = 0;
    m_OccupancyMaximumUs = 0;
    m_MaximumMutexWaitUs = 0;
    m_PendingPackets = 0;
    m_Changed.notify_all();
    return true;
  }

  DirectWaitResult WaitForDirectIdleUntil(Clock::time_point deadline) {
    std::unique_lock<std::mutex> lock(m_Mutex);
    const bool completed = m_Changed.wait_until(lock, deadline, [this] {
      return m_DirectInFlight == 0 || m_Route == Route::Stopping ||
             m_Route == Route::Failed;
    });
    if (m_Route == Route::Stopping || m_Route == Route::Failed) {
      return DirectWaitResult::Interrupted;
    }
    if (completed && m_DirectInFlight == 0) {
      return DirectWaitResult::Idle;
    }
    return DirectWaitResult::TimedOut;
  }

  Route GetRoute() const {
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_Route;
  }

  Snapshot GetSnapshot() const {
    std::lock_guard<std::mutex> lock(m_Mutex);
    Snapshot snapshot;
    const uint64_t elapsedUs = ToMicroseconds(Clock::now() - m_LastOccupancyUpdate);
    const uint64_t totalElapsedUs = m_OccupancyElapsedUs + elapsedUs;
    const uint64_t weightedOccupancyUs = m_OccupancyWeightedUs +
      m_QueuedDurationUs * elapsedUs;
    snapshot.occupancyAverageUs = totalElapsedUs == 0 ? 0 :
      weightedOccupancyUs / totalElapsedUs;
    snapshot.occupancyMaximumUs = m_OccupancyMaximumUs;
    snapshot.droppedPackets = m_DroppedPackets;
    snapshot.droppedStoppedPackets = m_DroppedStoppedPackets;
    snapshot.droppedInvalidPackets = m_DroppedInvalidPackets;
    snapshot.droppedCapacityPackets = m_DroppedCapacityPackets;
    snapshot.evictedPendingPackets = m_EvictedPendingPackets;
    snapshot.droppedDrainTimeoutPackets = m_DroppedDrainTimeoutPackets;
    snapshot.droppedShutdownPackets = m_DroppedShutdownPackets;
    snapshot.droppedStartupAbortPackets = m_DroppedStartupAbortPackets;
    snapshot.maximumMutexWaitUs = m_MaximumMutexWaitUs;
    snapshot.occupancySamples = m_OccupancySamples;
    snapshot.pendingPackets = m_PendingPackets;
    snapshot.inUsePackets = m_InUsePackets;
    snapshot.queuedDurationUs = m_QueuedDurationUs;
    snapshot.route = m_Route;
    return snapshot;
  }

private:
  enum class SlotState { Free, Pending, InUse };

  struct Slot {
    std::array<uint8_t, kMaxPacketSize> data{};
    int length = 0;
    uint64_t durationUs = 0;
    uint64_t sessionId = 0;
    uint64_t generation = 0;
    uint64_t sequence = 0;
    SlotState state = SlotState::Free;
  };

  static uint64_t ToMicroseconds(Clock::duration duration) {
    return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(duration).count());
  }

  size_t FindFreeSlot() const {
    for (size_t i = 0; i < kSlotCount; ++i) {
      if (m_Slots[i].state == SlotState::Free) {
        return i;
      }
    }
    return kSlotCount;
  }

  size_t FindOldestPendingSlot() const {
    size_t oldest = kSlotCount;
    uint64_t oldestSequence = UINT64_MAX;
    for (size_t i = 0; i < kSlotCount; ++i) {
      if (m_Slots[i].state == SlotState::Pending &&
          m_Slots[i].sequence < oldestSequence) {
        oldest = i;
        oldestSequence = m_Slots[i].sequence;
      }
    }
    return oldest;
  }

  enum class DropReason {
    Stopped,
    Invalid,
    Capacity,
    Evicted,
    DrainTimeout,
    Shutdown,
    StartupAbort
  };

  void RecordDropped(DropReason reason) {
    ++m_DroppedPackets;
    switch (reason) {
      case DropReason::Stopped: ++m_DroppedStoppedPackets; break;
      case DropReason::Invalid: ++m_DroppedInvalidPackets; break;
      case DropReason::Capacity: ++m_DroppedCapacityPackets; break;
      case DropReason::Evicted: ++m_EvictedPendingPackets; break;
      case DropReason::DrainTimeout: ++m_DroppedDrainTimeoutPackets; break;
      case DropReason::Shutdown: ++m_DroppedShutdownPackets; break;
      case DropReason::StartupAbort: ++m_DroppedStartupAbortPackets; break;
    }
  }

  void DiscardSlot(size_t index, DropReason reason) {
    Slot& slot = m_Slots[index];
    if (slot.state != SlotState::Pending) {
      return;
    }
    UpdateOccupancyTime();
    m_QueuedDurationUs -= std::min(m_QueuedDurationUs, slot.durationUs);
    slot.state = SlotState::Free;
    slot.length = 0;
    slot.durationUs = 0;
    --m_PendingPackets;
    RecordDropped(reason);
  }

  void UpdateOccupancyTime() {
    const auto now = Clock::now();
    const uint64_t elapsedUs = ToMicroseconds(now - m_LastOccupancyUpdate);
    m_OccupancyWeightedUs += m_QueuedDurationUs * elapsedUs;
    m_OccupancyElapsedUs += elapsedUs;
    m_LastOccupancyUpdate = now;
  }

  void RecordOccupancy() {
    ++m_OccupancySamples;
    m_OccupancyMaximumUs = std::max(m_OccupancyMaximumUs, m_QueuedDurationUs);
  }

  mutable std::mutex m_Mutex;
  std::condition_variable m_Changed;
  std::array<Slot, kSlotCount> m_Slots{};
  Route m_Route = Route::Direct;
  bool m_RejectIncoming = false;
  uint64_t m_NextSequence = 0;
  uint64_t m_QueuedDurationUs = 0;
  uint64_t m_DroppedPackets = 0;
  uint64_t m_DroppedStoppedPackets = 0;
  uint64_t m_DroppedInvalidPackets = 0;
  uint64_t m_DroppedCapacityPackets = 0;
  uint64_t m_EvictedPendingPackets = 0;
  uint64_t m_DroppedDrainTimeoutPackets = 0;
  uint64_t m_DroppedShutdownPackets = 0;
  uint64_t m_DroppedStartupAbortPackets = 0;
  uint64_t m_OccupancyWeightedUs = 0;
  uint64_t m_OccupancyElapsedUs = 0;
  Clock::time_point m_LastOccupancyUpdate = Clock::now();
  uint64_t m_OccupancySamples = 0;
  uint64_t m_OccupancyMaximumUs = 0;
  uint64_t m_MaximumMutexWaitUs = 0;
  size_t m_PendingPackets = 0;
  size_t m_InUsePackets = 0;
  size_t m_DirectInFlight = 0;
};

class RequestToken {
public:
  bool Begin(int callbackId) {
    if (callbackId <= 0) {
      return false;
    }
    int expected = -1;
    return m_CallbackId.compare_exchange_strong(
      expected, callbackId, std::memory_order_acq_rel);
  }

  int Exchange() {
    return m_CallbackId.exchange(-1, std::memory_order_acq_rel);
  }

  int Load() const {
    return m_CallbackId.load(std::memory_order_acquire);
  }

private:
  std::atomic<int> m_CallbackId{-1};
};

} // namespace emss_audio
