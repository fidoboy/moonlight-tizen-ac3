#include "wasm/audio_input_queue.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <future>
#include <thread>
#include <vector>

using Queue = emss_audio::AudioInputQueue;
using namespace std::chrono_literals;

static void TestDirectRouteGateBypassesQueueUntilEnabled() {
  emss_audio::AudioRouteGate gate;
  int queueSubmitCalls = 0;
  if (!gate.TryBeginDirect()) ++queueSubmitCalls;
  assert(queueSubmitCalls == 0);
  assert(gate.DirectInFlight() == 1);
  assert(!gate.IsQueueRouteEnabled());

  gate.EnableQueueRoute();
  assert(gate.IsQueueRouteEnabled());
  assert(!gate.TryBeginDirect());

  // Aborting STARTING reopens the direct route without losing the callback
  // that was already admitted before the route cut.
  gate.DisableQueueRoute();
  assert(!gate.IsQueueRouteEnabled());
  assert(gate.DirectInFlight() == 1);
  assert(gate.TryBeginDirect());
  gate.EndDirect();
  gate.EndDirect();
  assert(gate.DirectInFlight() == 0);
}

static void TestShutdownWithoutCoordinatorClosesDirectGateAndWaitsForCallbacks() {
  emss_audio::AudioRouteGate gate;

  // Model an EMSS session that never requested upmix: a callback is already
  // executing on the direct route when cleanup begins, with no coordinator.
  assert(gate.TryBeginDirect());
  assert(gate.DirectInFlight() == 1);

  gate.EnableQueueRoute();
  assert(gate.IsQueueRouteEnabled());
  assert(!gate.TryBeginDirect());

  auto cleanupWait = std::async(std::launch::async, [&gate] {
    gate.WaitForDirectIdle();
    return true;
  });
  assert(cleanupWait.wait_for(10ms) == std::future_status::timeout);

  // Cleanup may release decoder/transcoder resources only after this callback
  // leaves the direct path and drops its in-flight reference.
  gate.EndDirect();
  assert(cleanupWait.wait_for(100ms) == std::future_status::ready);
  assert(cleanupWait.get());
  assert(gate.DirectInFlight() == 0);
  assert(!gate.TryBeginDirect());
}

static void TestFifoAcrossActivationAndDrain() {
  Queue queue;
  queue.SetStarting();

  const std::array<uint8_t, 1> first{{1}}, second{{2}}, third{{3}}, direct{{4}};
  assert(queue.Submit(first.data(), 1, 10000, 7, 2) == Queue::SubmitResult::Queued);
  assert(queue.Submit(second.data(), 1, 10000, 7, 2) == Queue::SubmitResult::Queued);
  queue.Activate();

  Queue::Packet packet;
  assert(queue.Acquire(packet));
  assert(packet.data[0] == 1);
  queue.Release(packet.slotIndex);

  queue.BeginDraining();
  assert(queue.Submit(third.data(), 1, 10000, 7, 2) == Queue::SubmitResult::Queued);

  assert(queue.Acquire(packet));
  assert(packet.data[0] == 2);
  queue.Release(packet.slotIndex);
  assert(queue.Acquire(packet));
  assert(packet.data[0] == 3);
  queue.Release(packet.slotIndex);

  assert(queue.WaitForDrainUntil(Queue::Clock::now() + 50ms) ==
         Queue::DrainWaitResult::Drained);
  bool switched = false;
  assert(queue.CutToDirect([&switched] { switched = true; }));
  assert(switched);
  assert(queue.Submit(direct.data(), 1, 10000, 7, 2) == Queue::SubmitResult::Direct);
  queue.EndDirect();

  const Queue::Snapshot snapshot = queue.GetSnapshot();
  assert(snapshot.pendingPackets == 0);
  assert(snapshot.inUsePackets == 0);
  assert(snapshot.droppedPackets == 0);
}

static void TestFullPoolNeverReusesInUseSlot() {
  Queue queue;
  queue.SetStarting();
  queue.Activate();

  std::array<std::array<uint8_t, 1>, 11> payloads{};
  for (size_t i = 0; i < 10; ++i) {
    payloads[i][0] = static_cast<uint8_t>(i + 1);
    assert(queue.Submit(payloads[i].data(), 1, 10000, 9, 4) ==
           Queue::SubmitResult::Queued);
  }

  Queue::Packet inUse;
  assert(queue.Acquire(inUse));
  assert(inUse.data[0] == 1);

  payloads[10][0] = 11;
  assert(queue.Submit(payloads[10].data(), 1, 10000, 9, 4) ==
         Queue::SubmitResult::Queued);
  // The consumer-owned slot remains valid while the producer evicts the
  // oldest pending slot to make room for a new packet.
  assert(inUse.data[0] == 1);
  const Queue::Snapshot fullSnapshot = queue.GetSnapshot();
  assert(fullSnapshot.droppedPackets == 1);
  assert(fullSnapshot.evictedPendingPackets == 1);

  queue.Release(inUse.slotIndex);
  Queue::Packet next;
  assert(queue.Acquire(next));
  assert(next.data[0] == 3);
  queue.Release(next.slotIndex);
  queue.Stop();
  queue.WaitForNoInFlight();
}

static void TestDrainTimeoutDiscardsPendingButWaitsForConsumer() {
  Queue queue;
  queue.SetStarting();
  queue.Activate();

  const std::array<uint8_t, 1> first{{1}}, second{{2}};
  assert(queue.Submit(first.data(), 1, 10000, 3, 8) == Queue::SubmitResult::Queued);
  assert(queue.Submit(second.data(), 1, 10000, 3, 8) == Queue::SubmitResult::Queued);

  Queue::Packet inUse;
  assert(queue.Acquire(inUse));
  queue.BeginDraining();

  const auto drainResult = queue.WaitForDrainUntil(Queue::Clock::now() + 500ms);
  assert(drainResult == Queue::DrainWaitResult::TimedOut);
  queue.ExpireDrainAndDiscardPending();

  Queue::Snapshot snapshot = queue.GetSnapshot();
  assert(snapshot.pendingPackets == 0);
  assert(snapshot.inUsePackets == 1);
  assert(snapshot.droppedPackets == 1);
  assert(snapshot.droppedDrainTimeoutPackets == 1);
  assert(!queue.CutToDirect({}));

  // The in-use slot cannot be reclaimed at the deadline. The route cut is
  // allowed only after the worker releases it.
  queue.Release(inUse.slotIndex);
  assert(queue.WaitForDrainUntil(Queue::Clock::now() + 50ms) ==
         Queue::DrainWaitResult::Drained);
  assert(queue.CutToDirect({}));
}

static void TestFailedStopWithFullQueueAndPendingRequest() {
  Queue queue;
  queue.SetStarting();
  queue.Activate();

  std::array<uint8_t, 1> payload{{1}};
  for (int i = 0; i < 10; ++i) {
    payload[0] = static_cast<uint8_t>(i);
    assert(queue.Submit(payload.data(), 1, 10000, 11, 12) ==
           Queue::SubmitResult::Queued);
  }

  Queue::Packet inUse;
  assert(queue.Acquire(inUse));

  emss_audio::RequestToken request;
  assert(request.Begin(41));
  queue.Stop(true);
  assert(request.Exchange() == 41);
  assert(request.Exchange() == -1);
  queue.Release(inUse.slotIndex);
  queue.WaitForNoInFlight();

  const Queue::Snapshot snapshot = queue.GetSnapshot();
  assert(snapshot.route == Queue::Route::Failed);
  assert(snapshot.pendingPackets == 0);
  assert(snapshot.inUsePackets == 0);
  assert(snapshot.droppedPackets == 9);
  assert(snapshot.droppedShutdownPackets == 9);

  Queue::Packet none;
  assert(!queue.Acquire(none));
}

static void TestConcurrentRequestCompletionIsExactlyOnce() {
  emss_audio::RequestToken request;
  assert(request.Begin(101));

  std::atomic<int> completed{0};
  std::vector<std::thread> contenders;
  for (int i = 0; i < 12; ++i) {
    contenders.emplace_back([&] {
      if (request.Exchange() == 101) {
        completed.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (auto& contender : contenders) contender.join();
  assert(completed.load(std::memory_order_relaxed) == 1);
  assert(request.Load() == -1);

  assert(request.Begin(202));
  assert(request.Exchange() == 202);
  assert(request.Exchange() == -1);
}


static void TestDirectIdleWaitTimesOutAndCompletes() {
  Queue queue;
  const std::array<uint8_t, 1> payload{{1}};
  assert(queue.Submit(payload.data(), 1, 10000, 1, 2) ==
         Queue::SubmitResult::Direct);

  const auto timeout = queue.WaitForDirectIdleUntil(Queue::Clock::now() + 5ms);
  assert(timeout == Queue::DirectWaitResult::TimedOut);

  queue.EndDirect();
  assert(queue.WaitForDirectIdleUntil(Queue::Clock::now() + 50ms) ==
         Queue::DirectWaitResult::Idle);
}

static void TestDirectIdleWaitIsInterruptedByStop() {
  Queue queue;
  const std::array<uint8_t, 1> payload{{1}};
  assert(queue.Submit(payload.data(), 1, 10000, 1, 2) ==
         Queue::SubmitResult::Direct);

  auto waiter = std::async(std::launch::async, [&queue] {
    return queue.WaitForDirectIdleUntil(Queue::Clock::now() + 2s);
  });
  assert(waiter.wait_for(10ms) == std::future_status::timeout);
  queue.Stop();
  assert(waiter.wait_for(100ms) == std::future_status::ready);
  assert(waiter.get() == Queue::DirectWaitResult::Interrupted);

  queue.EndDirect();
  queue.WaitForNoInFlight();
}

static void TestInterruptedTransitionResolvesRequestExactlyOnce() {
  Queue queue;
  queue.SetStarting();
  emss_audio::RequestToken request;
  assert(request.Begin(303));

  auto waiter = std::async(std::launch::async, [&queue] {
    return queue.WaitForDirectIdleUntil(Queue::Clock::now() + 2s);
  });
  queue.Stop(true);
  assert(waiter.get() == Queue::DirectWaitResult::Interrupted);

  const int callbackId = request.Exchange();
  assert(callbackId == 303);
  assert(request.Exchange() == -1);
}


static void TestCoordinatorStartTimeoutStopsWorkerAndRejectsOnce() {
  Queue queue;
  const std::array<uint8_t, 1> directPayload{{1}}, queuedPayload{{2}};
  assert(queue.Submit(directPayload.data(), 1, 10000, 1, 2) ==
         Queue::SubmitResult::Direct);
  queue.SetStarting();
  assert(queue.Submit(queuedPayload.data(), 1, 10000, 1, 2) ==
         Queue::SubmitResult::Queued);

  emss_audio::RequestToken request;
  assert(request.Begin(404));
  std::atomic<int> workerExits{0};
  std::thread worker([&] {
    Queue::Packet packet;
    while (queue.Acquire(packet)) {
      queue.Release(packet.slotIndex);
    }
    workerExits.fetch_add(1, std::memory_order_relaxed);
  });

  const auto waitResult =
    queue.WaitForDirectIdleUntil(Queue::Clock::now() + 5ms);
  assert(waitResult == Queue::DirectWaitResult::TimedOut);
  queue.FailStartingAndReturnToDirect();
  worker.join();
  assert(workerExits.load(std::memory_order_relaxed) == 1);
  assert(request.Exchange() == 404);
  assert(request.Exchange() == -1);

  queue.EndDirect();
  const Queue::Snapshot aborted = queue.GetSnapshot();
  assert(queue.GetRoute() == Queue::Route::Direct);
  assert(aborted.droppedStartupAbortPackets == 1);
}

static void TestCoordinatorCloseInterruptsWaitAndJoinsWorker() {
  Queue queue;
  const std::array<uint8_t, 1> directPayload{{1}};
  assert(queue.Submit(directPayload.data(), 1, 10000, 1, 2) ==
         Queue::SubmitResult::Direct);
  queue.SetStarting();

  emss_audio::RequestToken request;
  assert(request.Begin(505));
  std::atomic<int> workerExits{0};
  std::thread worker([&] {
    Queue::Packet packet;
    while (queue.Acquire(packet)) {
      queue.Release(packet.slotIndex);
    }
    workerExits.fetch_add(1, std::memory_order_relaxed);
  });

  auto controlWait = std::async(std::launch::async, [&queue] {
    return queue.WaitForDirectIdleUntil(Queue::Clock::now() + 2s);
  });
  assert(controlWait.wait_for(10ms) == std::future_status::timeout);

  queue.Stop();
  assert(controlWait.wait_for(100ms) == std::future_status::ready);
  assert(controlWait.get() == Queue::DirectWaitResult::Interrupted);
  worker.join();
  assert(workerExits.load(std::memory_order_relaxed) == 1);
  assert(request.Exchange() == 505);
  assert(request.Exchange() == -1);

  // The coordinator must not wait for an external direct callback to release
  // its in-flight reference before its own worker/control threads can exit.
  queue.EndDirect();
  queue.WaitForNoInFlight();
}


static void TestInvalidAndCapacityDropsAreClassified() {
  Queue queue;
  queue.SetStarting();
  const std::array<uint8_t, 1> payload{{1}};
  assert(queue.Submit(nullptr, 1, 10000, 1, 2) == Queue::SubmitResult::Dropped);
  queue.Activate();

  std::array<Queue::Packet, Queue::kSlotCount> inUse{};
  for (size_t i = 0; i < Queue::kSlotCount; ++i) {
    assert(queue.Submit(payload.data(), 1, 1000, 1, 2) ==
           Queue::SubmitResult::Queued);
  }
  for (size_t i = 0; i < Queue::kSlotCount; ++i) {
    assert(queue.Acquire(inUse[i]));
  }
  assert(queue.Submit(payload.data(), 1, 1000, 1, 2) ==
         Queue::SubmitResult::Dropped);

  const Queue::Snapshot snapshot = queue.GetSnapshot();
  assert(snapshot.droppedInvalidPackets == 1);
  assert(snapshot.droppedCapacityPackets == 1);
  queue.Stop();
  for (const auto& packet : inUse) queue.Release(packet.slotIndex);
  queue.WaitForNoInFlight();
}


static void TestExpiredDrainResolvesRequestWithWorkerSlotInUse() {
  Queue queue;
  queue.SetStarting();
  queue.Activate();

  const std::array<uint8_t, 1> first{{1}}, next{{2}};
  assert(queue.Submit(first.data(), 1, 10000, 1, 2) ==
         Queue::SubmitResult::Queued);
  Queue::Packet inUse;
  assert(queue.Acquire(inUse));
  queue.BeginDraining();

  emss_audio::RequestToken request;
  assert(request.Begin(606));
  assert(queue.WaitForDrainUntil(Queue::Clock::now() + 5ms) ==
         Queue::DrainWaitResult::TimedOut);
  queue.ExpireDrainAndDiscardPending();

  const Queue::Snapshot expired = queue.GetSnapshot();
  assert(expired.pendingPackets == 0);
  assert(expired.inUsePackets == 1);
  assert(expired.droppedDrainTimeoutPackets == 0);
  assert(queue.Reactivate());
  assert(queue.GetRoute() == Queue::Route::Active);

  // The disable transition is rejected exactly once without waiting for the
  // worker-owned slot; the active route can continue accepting packets.
  assert(request.Exchange() == 606);
  assert(request.Exchange() == -1);
  assert(queue.Submit(next.data(), 1, 10000, 1, 2) ==
         Queue::SubmitResult::Queued);

  queue.Release(inUse.slotIndex);
  Queue::Packet queued;
  assert(queue.Acquire(queued));
  assert(queued.data[0] == 2);
  queue.Release(queued.slotIndex);
  queue.Stop();
  queue.WaitForNoInFlight();
}

int main() {
  TestDirectRouteGateBypassesQueueUntilEnabled();
  TestShutdownWithoutCoordinatorClosesDirectGateAndWaitsForCallbacks();
  TestFifoAcrossActivationAndDrain();
  TestFullPoolNeverReusesInUseSlot();
  TestDrainTimeoutDiscardsPendingButWaitsForConsumer();
  TestFailedStopWithFullQueueAndPendingRequest();
  TestConcurrentRequestCompletionIsExactlyOnce();
  TestDirectIdleWaitTimesOutAndCompletes();
  TestDirectIdleWaitIsInterruptedByStop();
  TestInterruptedTransitionResolvesRequestExactlyOnce();
  TestCoordinatorStartTimeoutStopsWorkerAndRejectsOnce();
  TestCoordinatorCloseInterruptsWaitAndJoinsWorker();
  TestInvalidAndCapacityDropsAreClassified();
  TestExpiredDrainResolvesRequestWithWorkerSlotInUse();
  return 0;
}
