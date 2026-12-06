#pragma once
// Copy to config.h. Match PROJECT_TAG. Node auto-scans channels 1..11.
#define NODE_ID 1
#define PROJECT_TAG 0xC01DBA5Eu
#define GATEWAY_MAC {0, 0, 0, 0, 0, 0}
#define ESPNOW_CHANNEL 6

// Set to 1 for a two-board radio/cloud test before wiring sensors.
#define SIMULATED_SENSORS 1
#define DS_PIN 7
#define DHT_PIN 5
#define LID_PIN 6
#define LDR_ADC_PIN 18 // Same junction as GPIO6; external 10k to 3.3V, LDR to GND. ADC2 may fail while Wi-Fi is active.
#define GAS_PIN 1
#define FAN_PIN 17
#define LID_OPEN_LEVEL LOW
#define FAN_OUTPUT_ENABLED 0
#define FAN_ACTIVE_LEVEL LOW

// Prototype room-temperature fan rule; adapt to the product before cold-chain use.
#define FAN_T_ON_C 30.0f
#define FAN_T_OFF_C 25.0f
#define FAN_HOLD_MS 3000u
#define SENSOR_STALE_MS 3000u

#define LID_DEBOUNCE_MS 50u
