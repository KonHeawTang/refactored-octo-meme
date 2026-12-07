#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <driver/adc.h>
#include <driver/gpio.h>
#include <hal/gpio_ll.h>
#include <soc/gpio_struct.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <DHTesp.h>
#include <math.h>
#include "../include/settings.h"
#include "protocol.h"
#include "rtos_tasks.h"
#include "fan_control.h"
#include "lid_state.h"

using namespace ColdBox;
#ifndef LOG_RADIO_VERBOSE
#define LOG_RADIO_VERBOSE 0
#endif
#ifndef LDR_ADC_PIN
#define LDR_ADC_PIN 18
#endif
static_assert(LDR_ADC_PIN != LID_PIN, "Use a separate ADC pin to preserve the LDR interrupt input");
static_assert(NODE_ID > 0 && NODE_ID <= 65535, "NODE_ID must be 1..65535");
static_assert(ESPNOW_CHANNEL >= 1 && ESPNOW_CHANNEL <= 13, "Invalid channel");

constexpr uint32_t SAMPLE_MS = 1000;
constexpr uint32_t ACK_TIMEOUT_MS = 500;
constexpr uint32_t RETRY_PAUSE_MS = 5000;
constexpr uint32_t CHANNEL_DWELL_MS = 1400;
constexpr uint32_t LINK_LOST_MS = 4000;
constexpr uint8_t MAX_SCAN_CHANNEL = 11;
constexpr uint32_t DHT_MS = 2200;
constexpr size_t QUEUE_CAPACITY = 16;
const uint8_t gatewayMac[6] = GATEWAY_MAC;

OneWire oneWire(DS_PIN);
DallasTemperature productSensor(&oneWire);
DHTesp boxDht;
// [E2 Interrupt] Event queue: the LDR ISR pushes lid events, LidControlTask drains and debounces them.
QueueHandle_t lidEvents = nullptr;
// [E4 Reliable communication] ACK queue: the ESP-NOW receive callback hands ACKs to CommunicationTask.
QueueHandle_t ackEvents = nullptr;
// [E4 Reliable communication] Node ring buffer (16 samples) that keeps unacknowledged telemetry for retry.
Telemetry samples[QUEUE_CAPACITY] = {};
size_t head = 0, count = 0;
uint32_t bootId = 0, nextSeq = 0, dropped = 0;
uint32_t lastTx = 0, nextRetry = 0;
uint32_t lastAckMs = 0, lastChannelHopMs = 0;
uint8_t activeChannel = ESPNOW_CHANNEL;
bool linkSeen = false, gatewayBusy = false;
LidState lidState;
portMUX_TYPE lidIrqLock = portMUX_INITIALIZER_UNLOCKED;
volatile uint32_t lidIrqBursts = 0, lidIrqDrops = 0;
volatile bool lidRecoveryPending = false;
FanController fanController;
uint8_t sendAttempts = 0;
bool waitingAck = false, radioReady = false, lidOpen = false, fanOn = false;
float productC = NAN;
bool productOk = false;
uint32_t lastAckSeq = 0, txErrors = 0;
struct LidEvent { uint32_t atMs; uint8_t level; };

// Single-owner task state crosses cores only as queue copies.
struct SensorReading {
  float nearC = NAN, airC = NAN, rh = NAN;
  bool productOk = false, airOk = false;
  uint16_t gas = 0;
  int ldr = -1, dhtStatus = -1;
  char dhtMessage[24] = "not read";
  uint32_t atMs = 0;
};
struct LinkStatus {
  bool connected = false, busy = false;
  uint16_t queued = 0;
  uint32_t dropped = 0;
};
struct Report {
  SensorReading sensor;
  Telemetry sample;
  LinkStatus link;
  uint32_t producerDrops = 0;
  uint32_t irqBursts = 0, irqDrops = 0;
};
// [E1 RTOS] Inter-task queues and task handles: SensorTask -> LidControlTask -> CommunicationTask, plus LogTask.
QueueHandle_t sensorQueue = nullptr, outgoingQueue = nullptr;
QueueHandle_t linkQueue = nullptr, reportQueue = nullptr;
TaskHandle_t sensorHandle = nullptr, controlHandle = nullptr;
TaskHandle_t communicationHandle = nullptr, logHandle = nullptr;

int readLdrRaw() {
#if LDR_ADC_PIN == 18
  // GPIO18 is ADC2_CH7. Wi-Fi can deny ADC2; do not report failure as a real zero.
  int raw = 0;
  return adc2_get_raw(ADC2_CHANNEL_7, ADC_WIDTH_BIT_12, &raw) == ESP_OK ? raw : -1;
#else
  return analogRead(LDR_ADC_PIN);
#endif
}

void printSensorReport(const Report &r) {
  const auto &p = r.sample;
  Serial.printf("\n[Node %u%s] Near=%.2fC | Air=%.1fC | RH=%.1f%% | Gas=%u ADC | LDR raw=%d\n",
      NODE_ID, SIMULATED_SENSORS ? " SIM" : "", r.sensor.nearC,
      r.sensor.airC, r.sensor.rh, r.sensor.gas, r.sensor.ldr);
  Serial.printf("Lid=%s | Fan cmd=%s%s | Gateway=%s | Queue=%u/%u | Dropped=%lu\n",
      p.flags & LID_OPEN ? "OPEN" : "CLOSED", p.flags & FAN_ON ? "ON" : "OFF",
      FAN_OUTPUT_ENABLED ? "" : " (output disabled)",
      !radioReady ? "NOT READY" : r.link.connected ? (r.link.busy ? "BUSY" : "CONNECTED") : "SEARCHING",
      r.link.queued, (unsigned)QUEUE_CAPACITY,
      (unsigned long)(r.link.dropped + r.producerDrops));
  Serial.printf("Opened count=%lu | Open total=%lu.%03lus (since boot) | IRQ bursts=%lu dropped=%lu\n",
      (unsigned long)p.lidCount, (unsigned long)(p.lidTotalMs / 1000),
      (unsigned long)(p.lidTotalMs % 1000),
      (unsigned long)r.irqBursts, (unsigned long)r.irqDrops);
  if (!(p.flags & PRODUCT_OK)) Serial.println("! DS18B20: invalid or stale");
  if (!(p.flags & AIR_OK)) Serial.printf("! DHT: invalid/stale (last read: %s)\n", r.sensor.dhtMessage);
}

bool macUnset(const uint8_t *mac) {
  for (int i = 0; i < 6; ++i) if (mac[i]) return false;
  return true;
}

// [E2 Interrupt] LDR lid-sensor ISR (GPIO CHANGE): masks the pin and defers all work to LidControlTask through a queue.
void IRAM_ATTR lidIsr() {
  // Same ISR-safe masking approach used by the working USB collector.
  // Only LidControlTask rearms after deferred debounce; no Serial/ADC/network here.
  gpio_ll_intr_disable(&GPIO, (gpio_num_t)LID_PIN);
  const LidEvent event{(uint32_t)millis(), (uint8_t)digitalRead(LID_PIN)};
  BaseType_t wake = pdFALSE;
  const bool queued = lidEvents && xQueueSendFromISR(lidEvents, &event, &wake) == pdTRUE;
  portENTER_CRITICAL_ISR(&lidIrqLock);
  ++lidIrqBursts;
  if (!queued) { ++lidIrqDrops; lidRecoveryPending = true; }
  portEXIT_CRITICAL_ISR(&lidIrqLock);
  if (wake) portYIELD_FROM_ISR();
}

// [E4 Reliable communication] ESP-NOW receive callback: accepts only ACKs from the Gateway MAC and queues them.
void onReceive(const uint8_t *mac, const uint8_t *data, int len) {
  if (!ackEvents || memcmp(mac, gatewayMac, 6) || len != sizeof(Ack)) return;
  Ack ack;
  memcpy(&ack, data, sizeof(ack));
  xQueueSend(ackEvents, &ack, 0);
}

void setFan(bool on) {
  if (fanOn == on) return;
  fanOn = on;
  if (FAN_OUTPUT_ENABLED)
    digitalWrite(FAN_PIN, on ? FAN_ACTIVE_LEVEL : !FAN_ACTIVE_LEVEL);
}

// [E2 Interrupt] Deferred debounce in LidControlTask: drain ISR events, confirm a stable level (LID_DEBOUNCE_MS), count openings, turn the fan OFF and re-arm the IRQ.
void processLid() {
  LidEvent event;
  while (xQueueReceive(lidEvents, &event, 0) == pdTRUE)
    lidState.begin(event.atMs, event.level);

  // Queue-full recovery is explicitly triggered by an IRQ, not idle pin polling.
  portENTER_CRITICAL(&lidIrqLock);
  const bool recover = lidRecoveryPending;
  lidRecoveryPending = false;
  portEXIT_CRITICAL(&lidIrqLock);
  if (recover) lidState.begin(millis(), (uint8_t)digitalRead(LID_PIN));
  if (!lidState.pending) return;

  const uint32_t now = millis();
  if (lidState.advance(now, (uint8_t)digitalRead(LID_PIN), LID_DEBOUNCE_MS)) {
    lidOpen = lidState.open;
    if (lidOpen) setFan(false);
    gpio_intr_enable((gpio_num_t)LID_PIN);
    // A transition during read/rearm must not leave the confirmed state stale.
    const uint8_t afterRearm = digitalRead(LID_PIN);
    if (afterRearm != lidState.candidate) {
      gpio_intr_disable((gpio_num_t)LID_PIN);
      lidState.begin(millis(), afterRearm);
    }
  }
}

void controlFan(uint32_t now) {
  setFan(fanController.update(now, productC, productOk, lidOpen,
      FAN_T_ON_C, FAN_T_OFF_C, FAN_HOLD_MS));
}

int16_t centi(float value) {
  return isfinite(value) ? (int16_t)lroundf(value * 100.0f) : MISSING_CENTI;
}

// [E4 Reliable communication] Ring-buffer insert; when full, the oldest unacknowledged sample is dropped and counted.
void enqueue(const Telemetry &sample) {
  if (count == QUEUE_CAPACITY) {
    head = (head + 1) % QUEUE_CAPACITY;
    --count;
    ++dropped;
    waitingAck = false;
    sendAttempts = 0;
    nextRetry = 0;
  }
  samples[(head + count) % QUEUE_CAPACITY] = sample;
  ++count;
}

// [E1 RTOS] SensorTask (core 1, priority 1): reads DS18B20/DHT/MQ-135/LDR about once per second and publishes the latest reading through a length-1 queue.
void sensorTask(void *) {
  SensorReading r;
  uint32_t dhtAt = 0;
  TickType_t wake = xTaskGetTickCount();
  for (;;) {
    const uint32_t now = millis();
#if SIMULATED_SENSORS
    const uint32_t phase = (now / 1000) % 45;
    r.nearC = phase < 15 ? 24.0f : phase < 30 ? 32.0f : 24.0f;
    r.airC = r.nearC + 1.0f;
    r.rh = 70.0f;
    r.productOk = r.airOk = true;
#else
    // This may wait for conversion; it never blocks control or radio tasks.
    productSensor.requestTemperatures();
    r.nearC = productSensor.getTempCByIndex(0);
    r.productOk = isfinite(r.nearC) && r.nearC > -55.0f && r.nearC <= 80.0f;
    if (!dhtAt || now - dhtAt >= DHT_MS) {
      dhtAt = now;
      const TempAndHumidity air = boxDht.getTempAndHumidity();
      r.dhtStatus = boxDht.getStatus();
      snprintf(r.dhtMessage, sizeof(r.dhtMessage), "%s", boxDht.getStatusString());
      r.airC = air.temperature;
      r.rh = air.humidity;
      r.airOk = isfinite(r.airC) && isfinite(r.rh) && r.rh >= 0 && r.rh <= 100 &&
                r.dhtStatus == DHTesp::ERROR_NONE;
    }
#endif
    r.gas = SIMULATED_SENSORS ? 650 : analogRead(GAS_PIN);
    r.ldr = readLdrRaw();
    r.atMs = millis();
    xQueueOverwrite(sensorQueue, &r); // Latest reading wins; never block sensing.
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(SAMPLE_MS));
  }
}

// [E1 RTOS] LidControlTask (core 1, priority 3): fan control every 10 ms and a 1 s telemetry sample.
// [E2 Interrupt] processLid() below consumes the ISR events and confirms the lid state.
void lidControlTask(void *) {
  SensorReading latest;
  bool haveReading = false;
  uint32_t lastReport = millis(), producerDrops = 0;
  TickType_t wake = xTaskGetTickCount();
  for (;;) {
    processLid();
    SensorReading incoming;
    if (xQueueReceive(sensorQueue, &incoming, 0) == pdTRUE) {
      latest = incoming;
      haveReading = true;
    }
    const uint32_t now = millis();
    const bool fresh = haveReading && now - latest.atMs <= SENSOR_STALE_MS;
    productC = latest.nearC;
    productOk = fresh && latest.productOk;
    controlFan(now);
    if (now - lastReport >= SAMPLE_MS) {
      lastReport = now;
      Telemetry p = {};
      p.magic = DATA_MAGIC; p.version = VERSION; p.projectTag = PROJECT_TAG;
      p.nodeId = NODE_ID; p.bootId = bootId; p.seq = ++nextSeq;
      p.uptimeMs = now; p.sentUptimeMs = now; p.nodeDropped = producerDrops;
      p.productCenti = productOk ? centi(latest.nearC) : MISSING_CENTI;
      p.airCenti = fresh && latest.airOk ? centi(latest.airC) : MISSING_CENTI;
      p.rhCenti = fresh && latest.airOk ? (uint16_t)lroundf(latest.rh * 100.0f) : 0;
      p.gasRaw = latest.gas;
      p.lidCount = lidState.opens;
      p.lidTotalMs = lidState.openTotalMs(now);
      p.flags = (productOk ? PRODUCT_OK : 0) | (fresh && latest.airOk ? AIR_OK : 0) |
                (lidOpen ? LID_OPEN : 0) | (fanOn ? FAN_ON : 0);
      seal(p);
      if (radioReady && xQueueSend(outgoingQueue, &p, 0) != pdTRUE) ++producerDrops;
      Report report;
      report.sensor = latest; report.sample = p; report.producerDrops = producerDrops;
      portENTER_CRITICAL(&lidIrqLock);
      report.irqBursts = lidIrqBursts; report.irqDrops = lidIrqDrops;
      portEXIT_CRITICAL(&lidIrqLock);
      xQueuePeek(linkQueue, &report.link, 0);
      xQueueOverwrite(reportQueue, &report);
    }
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(10));
  }
}

// [E1 RTOS] LogTask (core 0, priority 1): serial reports and a 30 s stack high-water-mark log.
void logTask(void *) {
  Report r;
  uint32_t lastStats = millis();
  for (;;) {
    if (xQueueReceive(reportQueue, &r, portMAX_DELAY) == pdTRUE) printSensorReport(r);
    if (millis() - lastStats >= 30000) {
      lastStats = millis();
      logTaskStack("SensorTask", sensorHandle);
      logTaskStack("LidControlTask", controlHandle);
      logTaskStack("CommunicationTask", communicationHandle);
      logTaskStack("LogTask", logHandle);
    }
  }
}

// [E4 Reliable communication] Remove the acknowledged head sample from the ring buffer and reset the retry state.
void popHead() {
  if (!count) return;
  head = (head + 1) % QUEUE_CAPACITY;
  --count;
  waitingAck = false;
  sendAttempts = 0;
  nextRetry = 0;
}

// [E4 Reliable communication] Link-loss detection and ESP-NOW channel scan; the same unacknowledged sample is resent on the new channel.
void scanForGateway(uint32_t now) {
  if (linkSeen && now - lastAckMs < LINK_LOST_MS) return;
  if (linkSeen) {
    linkSeen = false;
    Serial.println("ACK lost; searching ESP-NOW channels");
  }
  if (now - lastChannelHopMs < CHANNEL_DWELL_MS ||
      (waitingAck && now - lastTx < ACK_TIMEOUT_MS)) return;
  lastChannelHopMs = now;
  const uint8_t next = activeChannel >= MAX_SCAN_CHANNEL ? 1 : activeChannel + 1;
  const esp_err_t result = esp_wifi_set_channel(next, WIFI_SECOND_CHAN_NONE);
  if (result != ESP_OK) {
    Serial.printf("Channel %u unavailable, error=%d\n", next, (int)result);
    return;
  }
  activeChannel = next;
  // Keep the same unacknowledged sample; send it again on the new channel.
  waitingAck = false;
  sendAttempts = 0;
  nextRetry = 0;
  if (LOG_RADIO_VERBOSE) Serial.printf("Searching gateway on channel=%u\n", activeChannel);
}

// [E4 Reliable communication] Stop-and-wait delivery: match ACK (node/boot/seq/CRC), handle BUSY, retransmit up to 4 attempts with a 500 ms ACK timeout, then pause 5 s.
void communication(uint32_t now) {
  Ack ack;
  while (xQueueReceive(ackEvents, &ack, 0) == pdTRUE) {
    if (!count || ack.magic != ACK_MAGIC || ack.version != VERSION ||
        ack.projectTag != PROJECT_TAG || ack.nodeId != NODE_ID ||
        ack.bootId != bootId || ack.status > ACK_BUSY || !valid(ack)) continue;
    const uint32_t seq = samples[head].seq;
    if (ack.seq != seq) continue;
    if (!linkSeen) Serial.printf("Gateway found on channel=%u\n", activeChannel);
    linkSeen = true;
    lastAckMs = now;
    gatewayBusy = ack.status == ACK_BUSY;
    if (gatewayBusy) {
      // A response proves radio connectivity, but NOT acceptance of this sample.
      waitingAck = false;
      sendAttempts = 0;
      nextRetry = now + 1000;
      continue;
    }
    lastAckSeq = seq;
    if (LOG_RADIO_VERBOSE) Serial.printf("ACK seq=%lu remaining=%u\n", (unsigned long)seq,
                  (unsigned)(count - 1));
    popHead();
  }
  scanForGateway(now);
  if (!count || (nextRetry && (int32_t)(now - nextRetry) < 0)) return;
  if (waitingAck && now - lastTx < ACK_TIMEOUT_MS) return;
  if (sendAttempts >= 4) {
    waitingAck = false;
    sendAttempts = 0;
    nextRetry = now + RETRY_PAUSE_MS;
    if (LOG_RADIO_VERBOSE) Serial.printf("No ACK seq=%lu; retry later\n", (unsigned long)samples[head].seq);
    return;
  }
  Telemetry p = samples[head];
  p.sentUptimeMs = millis();
  p.nodeDropped += dropped;
  seal(p);
  const esp_err_t result = esp_now_send(gatewayMac,
      reinterpret_cast<const uint8_t *>(&p), sizeof(p));
  ++sendAttempts;
  lastTx = now;
  waitingAck = true;
  nextRetry = 0;
  if (result != ESP_OK) ++txErrors;
  if (LOG_RADIO_VERBOSE && (sendAttempts == 1 || result != ESP_OK))
    Serial.printf("TX seq=%lu ch=%u attempt=%u result=%d\n", (unsigned long)p.seq,
                  activeChannel, sendAttempts, (int)result);
}

// [E1 RTOS] CommunicationTask (core 0, priority 2): moves samples from the outgoing queue into the ring buffer and runs communication().
// [E4 Reliable communication] Sends with ACK/retry and publishes link status.
void communicationTask(void *) {
  TickType_t wake = xTaskGetTickCount();
  for (;;) {
    Telemetry p;
    while (xQueueReceive(outgoingQueue, &p, 0) == pdTRUE) enqueue(p);
    if (radioReady) communication(millis());
    LinkStatus link;
    link.connected = radioReady && linkSeen && millis() - lastAckMs < LINK_LOST_MS;
    link.busy = gatewayBusy;
    link.queued = count; link.dropped = dropped;
    xQueueOverwrite(linkQueue, &link);
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(10));
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.printf("Protocol v%u: data=%uB ack=%uB\n", VERSION, (unsigned)sizeof(Telemetry), (unsigned)sizeof(Ack));
  pinMode(LID_PIN, INPUT); // External 10k pull-up: 3.3V -> 10k -> junction -> LDR -> GND.
  pinMode(LDR_ADC_PIN, INPUT);
  analogReadResolution(12);
  analogSetPinAttenuation(LDR_ADC_PIN, ADC_11db);
  digitalWrite(FAN_PIN, !FAN_ACTIVE_LEVEL);
  pinMode(FAN_PIN, OUTPUT);
  // [E1 RTOS] Create the inter-task queues; allocation failure aborts.
  lidEvents = xQueueCreate(8, sizeof(LidEvent));
  ackEvents = xQueueCreate(8, sizeof(Ack));
  sensorQueue = xQueueCreate(1, sizeof(SensorReading));
  outgoingQueue = xQueueCreate(4, sizeof(Telemetry));
  linkQueue = xQueueCreate(1, sizeof(LinkStatus));
  reportQueue = xQueueCreate(1, sizeof(Report));
  if (!lidEvents || !ackEvents || !sensorQueue || !outgoingQueue || !linkQueue || !reportQueue)
    abort();
#if !SIMULATED_SENSORS
  productSensor.begin();
  productSensor.setResolution(11);
  Serial.printf("DS18B20 devices=%d\n", productSensor.getDeviceCount());
  boxDht.setup(DHT_PIN, DHTesp::DHT11);
  analogSetPinAttenuation(GAS_PIN, ADC_11db);
#endif
  bootId = esp_random();
  if (WiFi.mode(WIFI_STA)) {
    WiFi.disconnect();
    WiFi.setSleep(false);
    Serial.printf("Node %u STA MAC=%s\n", NODE_ID, WiFi.macAddress().c_str());
    if (!macUnset(gatewayMac) &&
        esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE) == ESP_OK &&
        esp_now_init() == ESP_OK) {
      esp_now_peer_info_t peer = {};
      memcpy(peer.peer_addr, gatewayMac, 6);
      peer.channel = 0;
      peer.ifidx = WIFI_IF_STA;
      if (esp_now_add_peer(&peer) == ESP_OK) {
        esp_now_register_recv_cb(onReceive);
        radioReady = true;
      }
    }
  }
  if (!radioReady) Serial.println("Radio unavailable: local sensing/fan remain active");
  lastChannelHopMs = millis();
  Serial.printf("Fan thresholds: ON >= %.1fC for %lums; OFF <= %.1fC; stale > %lums\n",
      FAN_T_ON_C, (unsigned long)FAN_HOLD_MS, FAN_T_OFF_C, (unsigned long)SENSOR_STALE_MS);
  lidState.initialize(millis(), (uint8_t)digitalRead(LID_PIN), LID_OPEN_LEVEL);
  lidOpen = lidState.open;
  // [E2 Interrupt] Install the LDR interrupt (GPIO CHANGE), then re-read the pin so a change during attach is not missed.
  attachInterrupt(digitalPinToInterrupt(LID_PIN), lidIsr, CHANGE);
  // Cover a state change between the initial read and interrupt installation.
  const uint8_t afterAttach = digitalRead(LID_PIN);
  if (afterAttach != lidState.candidate) {
    gpio_intr_disable((gpio_num_t)LID_PIN);
    lidState.begin(millis(), afterAttach);
  }
  Serial.printf("LDR: GPIO%d CHANGE IRQ, stable=%lums, boot-open is not counted\n",
      LID_PIN, (unsigned long)LID_DEBOUNCE_MS);
  // [E1 RTOS] Start the four Node tasks with explicit core, priority and stack size.
  startTaskChecked(sensorTask, "SensorTask", 4096, 1, &sensorHandle, 1);
  startTaskChecked(lidControlTask, "LidControlTask", 4096, 3, &controlHandle, 1);
  startTaskChecked(communicationTask, "CommunicationTask", 4096, 2, &communicationHandle, 0);
  startTaskChecked(logTask, "LogTask", 4096, 1, &logHandle, 0);
}

void loop() { vTaskDelay(pdMS_TO_TICKS(1000)); }
