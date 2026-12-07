#pragma once
#include <stdint.h>
#include <stddef.h>

// [E4 Reliable communication] Bounded RAM delivery queue: when full it rejects new data (backpressure) and never evicts an acknowledged sample.
// External synchronization is required when accessed by multiple RTOS tasks.
// Full means reject new data, never evict a previously acknowledged sample.
template <typename T, size_t Capacity> struct DeliveryQueue {
  static_assert(Capacity > 0, "Queue must have capacity");
  T entries[Capacity] = {};
  size_t head = 0, count = 0;
  bool full() const { return count == Capacity; }
  bool empty() const { return count == 0; }
  size_t size() const { return count; }
  bool push(const T &item) {
    if (full()) return false;
    entries[(head + count) % Capacity] = item;
    ++count;
    return true;
  }
  T &front() { return entries[head]; }
  T &at(size_t index) { return entries[(head + index) % Capacity]; }
  bool pop() {
    if (empty()) return false;
    head = (head + 1) % Capacity;
    --count;
    return true;
  }
};

// [E4 Reliable communication] Remove the head sample only after the matching broker PUBACK.
template <typename Queue>
bool confirmDelivery(Queue &queue, uint32_t boot, uint32_t seq, bool brokerAck) {
  if (!brokerAck || queue.empty()) return false;
  const auto &p = queue.front().reading;
  if (p.bootId != boot || p.seq != seq) return false;
  return queue.pop();
}

// [E4 Reliable communication] Duplicate, stale-sequence and old-boot detection from bootId + seq.
enum class SequenceDecision { Fresh, Duplicate, StaleSequence, RetiredBoot };
struct SequenceTracker {
  bool initialized = false;
  uint32_t boot = 0, lastSeq = 0, retired[4] = {};
  uint8_t retiredCount = 0, nextRetired = 0;
  SequenceDecision classify(uint32_t candidateBoot, uint32_t seq) const {
    if (!initialized) return SequenceDecision::Fresh;
    if (candidateBoot == boot) {
      if (seq == lastSeq) return SequenceDecision::Duplicate;
      // Node uses stop-and-wait. Older frames may include skipped/lost samples;
      // do not falsely ACK a sequence we cannot prove was accepted.
      return seq < lastSeq ? SequenceDecision::StaleSequence : SequenceDecision::Fresh;
    }
    for (uint8_t i = 0; i < retiredCount; ++i)
      if (candidateBoot == retired[i]) return SequenceDecision::RetiredBoot;
    return SequenceDecision::Fresh;
  }
  void accept(uint32_t candidateBoot, uint32_t seq) {
    if (initialized && boot != candidateBoot) {
      retired[nextRetired] = boot;
      nextRetired = (nextRetired + 1) % 4;
      if (retiredCount < 4) ++retiredCount;
    }
    initialized = true;
    boot = candidateBoot;
    lastSeq = seq;
  }
};

// [E4 Reliable communication] Timestamp reconstruction so a replayed sample keeps its original sampling time.
// Receipt time minus time spent waiting on Node, including retries and wraparound.
inline int64_t sampleMonotonicMs(int64_t receivedMs, uint32_t sampledMs, uint32_t sentMs) {
  return receivedMs - (uint32_t)(sentMs - sampledMs);
}
struct EpochAnchor {
  bool ready = false;
  int64_t epochMs = 0, monotonicMs = 0;
  bool initialize(int64_t epoch, int64_t mono) {
    if (ready || epoch < 1700000000000LL) return false;
    epochMs = epoch; monotonicMs = mono; ready = true;
    return true;
  }
  int64_t toUnixMs(int64_t mono) const {
    return ready ? epochMs + (mono - monotonicMs) : 0;
  }
};
