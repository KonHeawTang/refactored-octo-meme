#include <assert.h>
#include <stdio.h>
#include "../shared/protocol.h"
#include "../shared/delivery.h"

static int checks = 0;
#define CHECK(expr) do { ++checks; assert(expr); } while (0)
struct Pending { ColdBox::Telemetry reading = {}; int64_t unixMs = 0; };

int main() {
  using namespace ColdBox;
  CHECK(sizeof(Telemetry) == 48 && sizeof(Ack) == 20 && VERSION == 2);
  const uint8_t reference[] = "123456789";
  CHECK(crc16(reference, 9) == 0x29b1);
  Telemetry original = {};
  original.magic = DATA_MAGIC; original.version = VERSION;
  original.bootId = 17; original.seq = 1; original.nodeId = 2;
  original.uptimeMs = 1000; original.sentUptimeMs = 1000;
  seal(original);
  CHECK(valid(original));
  Telemetry retry = original;
  retry.sentUptimeMs = 31000;
  seal(retry);
  CHECK(valid(retry) && retry.seq == original.seq && original.sentUptimeMs == 1000);
  retry.gasRaw ^= 1;
  CHECK(!valid(retry));
  Ack ack = {};
  ack.magic = ACK_MAGIC; ack.version = VERSION;
  ack.nodeId = 2; ack.bootId = 17; ack.seq = 1; ack.status = ACK_BUSY;
  seal(ack);
  CHECK(valid(ack) && ack.status == ACK_BUSY);
  ack.status = ACK_ACCEPTED;
  CHECK(!valid(ack)); // Status must be protected by CRC as well.
  seal(ack); CHECK(valid(ack));

  DeliveryQueue<Pending, 2> queue;
  Pending first; first.reading = original; first.unixMs = 1700000000000LL;
  Pending second = first; second.reading.seq = 2;
  Pending third = first; third.reading.seq = 3;
  CHECK(!queue.pop());
  CHECK(queue.push(first) && queue.push(second) && queue.full());
  CHECK(!queue.push(third));
  CHECK(queue.front().reading.seq == 1 && queue.size() == 2); // No eviction on BUSY.
  CHECK(!confirmDelivery(queue, 17, 1, false)); // No broker PUBACK: retain.
  CHECK(!confirmDelivery(queue, 18, 1, true)); // Wrong boot.
  CHECK(!confirmDelivery(queue, 17, 2, true)); // Wrong queue head.
  CHECK(queue.front().unixMs == first.unixMs); // Reconnect retry uses same timestamp.
  CHECK(confirmDelivery(queue, 17, 1, true));
  CHECK(queue.push(third)); // Space is available only after confirmed delivery.
  CHECK(queue.at(0).reading.seq == 2 && queue.at(1).reading.seq == 3);
  CHECK(!confirmDelivery(queue, 17, 1, true)); // Late/duplicate PUBACK cannot pop next.
  CHECK(confirmDelivery(queue, 17, 2, true));
  CHECK(confirmDelivery(queue, 17, 3, true) && queue.empty());

  SequenceTracker seen;
  CHECK(seen.classify(10, 1) == SequenceDecision::Fresh);
  seen.accept(10, 1);
  CHECK(seen.classify(10, 1) == SequenceDecision::Duplicate);
  CHECK(seen.classify(10, 2) == SequenceDecision::Fresh);
  // A BUSY response never advances the tracker until there is actual queue space.
  CHECK(seen.classify(10, 2) == SequenceDecision::Fresh);
  seen.accept(10, 2);
  CHECK(seen.classify(10, 1) == SequenceDecision::StaleSequence);
  seen.accept(10, 4);
  CHECK(seen.classify(10, 3) == SequenceDecision::StaleSequence); // Never falsely ACK skipped data.
  CHECK(seen.classify(11, 1) == SequenceDecision::Fresh);
  seen.accept(11, 1);
  CHECK(seen.classify(10, 999) == SequenceDecision::RetiredBoot);
  CHECK(seen.classify(11, 1) == SequenceDecision::Duplicate);

  EpochAnchor clock;
  CHECK(clock.toUnixMs(0) == 0);
  CHECK(!clock.initialize(0, 100));
  CHECK(clock.initialize(1700000040000LL, 40000));
  CHECK(!clock.initialize(1800000000000LL, 40001)); // Fixed boot anchor.
  CHECK(sampleMonotonicMs(40000, 1000, 31000) == 10000);
  CHECK(sampleMonotonicMs(45000, 1000, 36000) == 10000); // Retries preserve acquisition estimate.
  CHECK(clock.toUnixMs(10000) == 1700000010000LL);
  CHECK(sampleMonotonicMs(500, 1000, 11000) == -9500); // Sample predates Gateway boot.
  CHECK(clock.toUnixMs(-9500) == 1700000000000LL - 9500);
  const uint32_t sampled = UINT32_MAX - 999;
  CHECK(sampleMonotonicMs(10000, sampled, 1000) == 8000); // Node uptime wraps.
  printf("Delivery/CRC/dedup/timestamps: %d checks passed\n", checks);
}
