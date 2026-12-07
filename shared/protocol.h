#pragma once
#include <stdint.h>
#include <stddef.h>

namespace ColdBox {
constexpr uint16_t DATA_MAGIC = 0xCB31;
constexpr uint16_t ACK_MAGIC = 0xCBAC;
constexpr uint8_t VERSION = 2;
constexpr uint8_t ACK_ACCEPTED = 0;
constexpr uint8_t ACK_BUSY = 1;
constexpr int16_t MISSING_CENTI = INT16_MIN;
constexpr uint8_t PRODUCT_OK = 1 << 0;
constexpr uint8_t AIR_OK = 1 << 1;
constexpr uint8_t LID_OPEN = 1 << 2;
constexpr uint8_t FAN_ON = 1 << 3;

// [E4 Reliable communication] Protocol v2 wire format: magic/version/project tag, bootId + seq for dedup, CRC16 at the end (48-byte Telemetry, 20-byte ACK).
struct __attribute__((packed)) Telemetry {
  uint16_t magic;
  uint8_t version;
  uint32_t projectTag;
  uint16_t nodeId;
  uint32_t bootId;
  uint32_t seq;
  uint32_t uptimeMs;
  uint32_t nodeDropped; // Cumulative Node-side losses, not Gateway acceptance.
  uint32_t sentUptimeMs; // Refreshed on every TX copy; original sample stays unchanged.
  int16_t productCenti;
  int16_t airCenti;
  uint16_t rhCenti;
  uint16_t gasRaw;
  uint32_t lidCount;
  uint32_t lidTotalMs;
  uint8_t flags;
  uint16_t crc;
};

// [E4 Reliable communication] ACK frame: ACCEPTED means stored or duplicate, BUSY means keep the sample and retry.
struct __attribute__((packed)) Ack {
  uint16_t magic;
  uint8_t version;
  uint32_t projectTag;
  uint16_t nodeId;
  uint32_t bootId;
  uint32_t seq;
  uint8_t status; // ACCEPTED: queued/duplicate; BUSY: retain and retry.
  uint16_t crc;
};

static_assert(sizeof(Telemetry) == 48 && sizeof(Ack) == 20, "Protocol v2 layout changed");
static_assert(sizeof(Telemetry) <= 250, "ESP-NOW payload too large");

// [E4 Reliable communication] CRC-16 (poly 0x1021) for packet integrity; seal() writes it and valid() checks it.
inline uint16_t crc16(const uint8_t *data, size_t size) {
  uint16_t crc = 0xffff;
  for (size_t i = 0; i < size; ++i) {
    crc ^= uint16_t(data[i]) << 8;
    for (uint8_t j = 0; j < 8; ++j)
      crc = (crc & 0x8000) ? uint16_t((crc << 1) ^ 0x1021) : uint16_t(crc << 1);
  }
  return crc;
}
template <typename T> inline void seal(T &p) {
  p.crc = crc16(reinterpret_cast<const uint8_t *>(&p), sizeof(p) - sizeof(p.crc));
}
template <typename T> inline bool valid(const T &p) {
  return crc16(reinterpret_cast<const uint8_t *>(&p), sizeof(p) - sizeof(p.crc)) == p.crc;
}
} // namespace ColdBox
