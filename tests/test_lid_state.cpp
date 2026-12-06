#include <assert.h>
#include <stdio.h>
#include "../shared/lid_state.h"

static int checks = 0;
#define CHECK(expr) do { ++checks; assert(expr); } while (0)

int main() {
  LidState lid;
  lid.initialize(0, 1, 0); // Closed, active LOW.
  CHECK(!lid.open && lid.opens == 0);
  CHECK(!lid.advance(100, 0, 50)); // No IRQ: polling must not invent an event.
  CHECK(!lid.open && lid.opens == 0);
  lid.begin(100, 0);
  CHECK(!lid.advance(149, 0, 50));
  CHECK(lid.advance(150, 0, 50));
  CHECK(lid.open && lid.opens == 1 && !lid.pending);
  CHECK(lid.openTotalMs(1150) == 1000);
  // Close with bounce: only the final level held for a full interval counts.
  lid.begin(1200, 1);
  CHECK(!lid.advance(1220, 0, 50));
  CHECK(!lid.advance(1240, 1, 50));
  CHECK(!lid.advance(1289, 1, 50));
  CHECK(lid.advance(1290, 1, 50));
  CHECK(!lid.open && lid.opens == 1);
  CHECK(lid.openTotalMs(5000) == 1140);
  // A short pulse returns to closed without incrementing opens.
  lid.begin(2000, 0);
  CHECK(!lid.advance(2020, 1, 50));
  CHECK(lid.advance(2070, 1, 50));
  CHECK(!lid.open && lid.opens == 1);
  // Same-level IRQ/rearm race does not duplicate the last transition.
  lid.begin(2100, 1);
  CHECK(lid.advance(2150, 1, 50));
  CHECK(lid.opens == 1);
  lid.begin(2200, 0);
  CHECK(lid.advance(2250, 0, 50));
  CHECK(lid.opens == 2);
  CHECK(lid.openTotalMs(2350) == 1240);
  // Restart while open: measure observed open time, but no synthetic opening.
  lid.initialize(3000, 0, 0);
  CHECK(lid.open && lid.opens == 0);
  CHECK(lid.openTotalMs(4000) == 1000);
  lid.begin(4100, 1);
  CHECK(lid.advance(4150, 1, 50));
  CHECK(!lid.open && lid.opens == 0 && lid.openTotalMs(5000) == 1150);
  // Active-HIGH configuration and timestamp wraparound are also supported.
  const uint32_t nearWrap = UINT32_MAX - 20;
  lid.initialize(nearWrap - 1, 0, 1);
  lid.begin(nearWrap, 1);
  CHECK(!lid.advance(nearWrap + 49u, 1, 50));
  CHECK(lid.advance(nearWrap + 50u, 1, 50));
  CHECK(lid.open && lid.opens == 1);
  CHECK(lid.openTotalMs(nearWrap + 150u) == 100);
  printf("Lid debounce/count/timing: %d checks passed\n", checks);
}
