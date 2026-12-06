#include <assert.h>
#include <stdio.h>
#include "../shared/fan_control.h"

static bool step(FanController &f, uint32_t t, float c, bool valid=true, bool open=false) {
  return f.update(t, c, valid, open, 30.0f, 25.0f, 3000);
}

int main() {
  FanController f;
  assert(!step(f, 0, 30));
  assert(!step(f, 2999, 30));
  assert(step(f, 3000, 30));
  assert(step(f, 3100, 27)); // Hysteresis preserves ON.
  assert(!step(f, 3200, 25));
  assert(!step(f, 3300, 27)); // Hysteresis preserves OFF.
  assert(!step(f, 4000, 31));
  assert(!step(f, 6500, 29)); // Breaking threshold resets the hold.
  assert(!step(f, 7000, 31));
  assert(!step(f, 9999, 31));
  assert(step(f, 10000, 31));
  assert(!step(f, 10001, 31, true, true)); // Lid overrides hot temperature.
  assert(!step(f, 10002, 31)); // Full hold required after lid closure.
  assert(step(f, 13002, 31));
  assert(!step(f, 13003, 31, false)); // Invalid/stale overrides ON.
  assert(!step(f, 14000, NAN));
  FanController wrap;
  const uint32_t start = UINT32_MAX - 1000;
  assert(!step(wrap, start, 31));
  assert(!step(wrap, start + 2999u, 31));
  assert(step(wrap, start + 3000u, 31)); // millis() wraparound.
  puts("Fan control: 19 boundary/safety checks passed");
}
