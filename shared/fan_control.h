#pragma once
#include <stdint.h>
#include <math.h>

// Pure local control: no AI, radio, sensor I/O, or global state.
struct FanController {
  bool on = false;
  bool holding = false;
  uint32_t hotSince = 0;

  bool update(uint32_t now, float temp, bool freshValid, bool lidOpen,
              float onC, float offC, uint32_t holdMs) {
    if (lidOpen || !freshValid || !isfinite(temp)) {
      on = false;
      holding = false;
    } else if (on) {
      if (temp <= offC) { on = false; holding = false; }
    } else if (temp >= onC) {
      if (!holding) { hotSince = now; holding = true; }
      if ((uint32_t)(now - hotSince) >= holdMs) on = true;
    } else {
      holding = false;
    }
    return on;
  }
};
