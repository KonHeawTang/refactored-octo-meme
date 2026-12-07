#pragma once
#include <stdint.h>

// [E2 Interrupt] Deferred lid debounce and counting state machine, driven by IRQ events (no pin polling while idle).
// Called by LidControlTask only. An IRQ starts a debounce window;
// advance() never discovers transitions when no event is pending.
struct LidState {
  bool open = false, pending = false;
  uint8_t candidate = 0, openLevel = 0;
  uint32_t stableSince = 0, openedAt = 0, totalMs = 0, opens = 0;

  void initialize(uint32_t now, uint8_t level, uint8_t activeOpenLevel) {
    openLevel = activeOpenLevel;
    candidate = level;
    open = level == openLevel;
    pending = false;
    openedAt = now;
    stableSince = now;
    totalMs = 0;
    opens = 0; // Boot state is an observation, not an opening event.
  }

  void begin(uint32_t at, uint8_t level) {
    pending = true;
    candidate = level;
    stableSince = at;
  }

  // Returns true once a pending level has settled (even if state is unchanged).
  bool advance(uint32_t now, uint8_t level, uint32_t debounceMs) {
    if (!pending) return false;
    if (level != candidate) {
      candidate = level;
      stableSince = now;
    }
    if ((uint32_t)(now - stableSince) < debounceMs) return false;
    pending = false;
    const bool nextOpen = candidate == openLevel;
    if (nextOpen != open) {
      open = nextOpen;
      if (open) { ++opens; openedAt = now; }
      else totalMs += (uint32_t)(now - openedAt);
    }
    return true;
  }

  uint32_t openTotalMs(uint32_t now) const {
    return totalMs + (open ? (uint32_t)(now - openedAt) : 0);
  }
};
