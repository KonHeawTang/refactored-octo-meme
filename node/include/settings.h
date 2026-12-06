#pragma once
// A clean clone builds safely with placeholders. Local config.h is never tracked.
#if __has_include("node/include/config.h")
#include "node/include/config.h"
#else
#include "config.example.h"
#endif

#ifndef FAN_T_ON_C
#define FAN_T_ON_C 30.0f
#endif
#ifndef FAN_T_OFF_C
#define FAN_T_OFF_C 25.0f
#endif
#ifndef FAN_HOLD_MS
#define FAN_HOLD_MS 3000u
#endif
#ifndef SENSOR_STALE_MS
#define SENSOR_STALE_MS 3000u
#endif
static_assert(FAN_T_OFF_C < FAN_T_ON_C, "Fan hysteresis requires OFF < ON");

#ifndef LID_DEBOUNCE_MS
#define LID_DEBOUNCE_MS 50u
#endif
static_assert(LID_DEBOUNCE_MS >= 10 && LID_DEBOUNCE_MS <= 1000, "Invalid lid debounce time");
