#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <driver/adc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <DHTesp.h>
#include <math.h>
#include "../include/settings.h"
#include "protocol.h"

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
constexpr uint32_t FAN_HOLD_MS = 3000;
constexpr uint32_t LID_DEBOUNCE_MS = 100;
constexpr size_t QUEUE_CAPACITY = 16;
const uint8_t gatewayMac[6] = GATEWAY_MAC;

OneWire oneWire(DS_PIN);
DallasTemperature productSensor(&oneWire);
DHTesp boxDht;
QueueHandle_t lidEvents = nullptr;
QueueHandle_t ackEvents = nullptr;
Telemetry samples[QUEUE_CAPACITY] = {};
size_t head = 0, count = 0;
uint32_t bootId = 0, nextSeq = 0, dropped = 0;
uint32_t lastSample = 0, lastDht = 0, lastTx = 0, nextRetry = 0;
uint32_t lastRadioWarning = 0;
uint32_t lastAckMs = 0, lastChannelHopMs = 0;
uint8_t activeChannel = ESPNOW_CHANNEL;
bool linkSeen = false;
uint32_t lidEdge = 0, lidOpened = 0, lidTotal = 0, lidCount = 0;
uint32_t warmSince = 0;
uint8_t sendAttempts = 0;
bool waitingAck = false, radioReady = false, lidOpen = false, fanOn = false;
float productC = NAN, airC = NAN, rh = NAN;
bool productOk = false, airOk = false;
float rawProductC = NAN, rawAirC = NAN, rawRh = NAN;
int rawDhtStatus = -1;
uint16_t gasRaw = 0;
int ldrRaw = -1;
uint32_t lastAckSeq = 0, txErrors = 0;
struct LidEvent { uint32_t atMs; uint8_t level; };
bool lidDebouncePending = false;

int readLdrRaw() {
#if LDR_ADC_PIN == 18
  // GPIO18 is ADC2_CH7. Wi-Fi can deny ADC2; do not report failure as a real zero.
  int raw = 0;
  return adc2_get_raw(ADC2_CHANNEL_7, ADC_WIDTH_BIT_12, &raw) == ESP_OK ? raw : -1;
#else
  return analogRead(LDR_ADC_PIN);
#endif
}

void printSensorReport() {
  const uint32_t now = millis();
  const bool connected = radioReady && linkSeen && now - lastAckMs < LINK_LOST_MS;
  Serial.printf("\n[Node %u%s] Near=%.2fC | Air=%.1fC | RH=%.1f%% | Gas=%u ADC | LDR raw=%d\n",
                NODE_ID, SIMULATED_SENSORS ? " SIM" : "", rawProductC, rawAirC, rawRh, gasRaw, ldrRaw);
  Serial.printf("Lid=%s | Fan cmd=%s%s | Gateway=%s | Queue=%u/%u | Dropped=%lu\n",
                lidOpen ? "OPEN" : "CLOSED", fanOn ? "ON" : "OFF",
                FAN_OUTPUT_ENABLED ? "" : " (output disabled)",
                !radioReady ? "NOT READY" : connected ? "CONNECTED" : "SEARCHING",
                (unsigned)count, (unsigned)QUEUE_CAPACITY, (unsigned long)dropped);
  const uint32_t totalOpenMs = lidTotal + (lidOpen ? now - lidOpened : 0);
  Serial.printf("Opened count=%lu | Open total=%lu.%03lus (since boot)\n",
                (unsigned long)lidCount, (unsigned long)(totalOpenMs / 1000),
                (unsigned long)(totalOpenMs % 1000));
  if (!productOk) Serial.println("! DS18B20: read failed or outside allowed range");
  if (!airOk) Serial.printf("! DHT: %s\n",
      rawDhtStatus < 0 ? "not read" : boxDht.getStatusString());
}

bool macUnset(const uint8_t *mac) {
  for (int i = 0; i < 6; ++i) if (mac[i]) return false;
  return true;
}

void IRAM_ATTR lidIsr() {
  const LidEvent event{(uint32_t)millis(), (uint8_t)digitalRead(LID_PIN)};
  BaseType_t wake = pdFALSE;
  if (lidEvents) xQueueSendFromISR(lidEvents, &event, &wake);
  if (wake) portYIELD_FROM_ISR();
}

void onReceive(const uint8_t *mac, const uint8_t *data, int len) {
  if (!ackEvents || memcmp(mac, gatewayMac, 6) || len != sizeof(Ack)) return;
  Ack ack;
  memcpy(&ack, data, sizeof(ack));
  xQueueSend(ackEvents, &ack, 0);
}

void setFan(bool on) {
  if (fanOn == on) return;
  fanOn = on;
  Serial.printf("FAN %s\n", on ? "ON" : "OFF");
  if (FAN_OUTPUT_ENABLED)
    digitalWrite(FAN_PIN, on ? FAN_ACTIVE_LEVEL : !FAN_ACTIVE_LEVEL);
}

void processLid() {
  LidEvent event;
  while (xQueueReceive(lidEvents, &event, 0) == pdTRUE) {
    lidEdge = event.atMs;
    lidDebouncePending = true;
  }
  const uint32_t now = millis();
  // Settle after the LAST edge; dropping edges during debounce can leave a stale lid state.
  if (lidDebouncePending && now - lidEdge >= LID_DEBOUNCE_MS) {
    lidDebouncePending = false;
    const uint8_t level = digitalRead(LID_PIN);
    const bool open = level == LID_OPEN_LEVEL;
    if (open == lidOpen) return;
    lidOpen = open;
    if (open) {
      ++lidCount;
      lidOpened = now;
      warmSince = 0;
      setFan(false);
    } else lidTotal += now - lidOpened;
  }
}

void controlFan(uint32_t now) {
  if (lidOpen || !productOk) {
    warmSince = 0;
    setFan(false);
  } else if (fanOn) {
    if (productC <= 5.0f) setFan(false);
  } else if (productC >= 6.0f) {
    if (!warmSince) warmSince = now;
    if (now - warmSince >= FAN_HOLD_MS) setFan(true);
  } else warmSince = 0;
}

int16_t centi(float value) {
  return isfinite(value) ? (int16_t)lroundf(value * 100.0f) : MISSING_CENTI;
}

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

void sampleSensors(uint32_t now) {
#if SIMULATED_SENSORS
  const uint32_t phase = (now / 1000) % 45;
  productC = phase < 15 ? 4.5f : phase < 30 ? 7.0f : 4.0f;
  airC = productC + 1.0f;
  rh = 70.0f;
  rawProductC = productC;
  rawAirC = airC;
  rawRh = rh;
  lastDht = now;
  productOk = airOk = true;
#else
  productSensor.requestTemperatures();
  const float temp = productSensor.getTempCByIndex(0);
  rawProductC = temp;
  productOk = isfinite(temp) && temp > -55.0f && temp <= 80.0f;
  if (productOk) productC = temp;
  else productC = NAN;
  if (!lastDht || now - lastDht >= DHT_MS) {
    lastDht = now;
    const TempAndHumidity air = boxDht.getTempAndHumidity();
    const int dhtStatus = boxDht.getStatus();
    rawAirC = air.temperature;
    rawRh = air.humidity;
    rawDhtStatus = dhtStatus;
    airOk = isfinite(air.temperature) && isfinite(air.humidity) &&
            air.humidity >= 0 && air.humidity <= 100 &&
            dhtStatus == DHTesp::ERROR_NONE;
    airC = airOk ? air.temperature : NAN;
    rh = airOk ? air.humidity : NAN;
  }
#endif
  gasRaw = SIMULATED_SENSORS ? 650 : analogRead(GAS_PIN);
  ldrRaw = readLdrRaw();
  controlFan(millis());
  if (!radioReady) {
    printSensorReport();
    return;
  }
  Telemetry p = {};
  p.magic = DATA_MAGIC;
  p.version = VERSION;
  p.projectTag = PROJECT_TAG;
  p.nodeId = NODE_ID;
  p.bootId = bootId;
  p.seq = ++nextSeq;
  p.uptimeMs = millis();
  p.productCenti = productOk ? centi(productC) : MISSING_CENTI;
  p.airCenti = airOk ? centi(airC) : MISSING_CENTI;
  p.rhCenti = airOk ? (uint16_t)lroundf(rh * 100.0f) : 0;
  p.gasRaw = gasRaw;
  p.lidCount = lidCount;
  p.lidTotalMs = lidTotal + (lidOpen ? millis() - lidOpened : 0);
  p.flags = (productOk ? PRODUCT_OK : 0) | (airOk ? AIR_OK : 0) |
            (lidOpen ? LID_OPEN : 0) | (fanOn ? FAN_ON : 0);
  seal(p);
  enqueue(p);
  printSensorReport();
}

void popHead() {
  if (!count) return;
  head = (head + 1) % QUEUE_CAPACITY;
  --count;
  waitingAck = false;
  sendAttempts = 0;
  nextRetry = 0;
}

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

void communication(uint32_t now) {
  Ack ack;
  while (xQueueReceive(ackEvents, &ack, 0) == pdTRUE) {
    if (!count || ack.magic != ACK_MAGIC || ack.version != VERSION ||
        ack.projectTag != PROJECT_TAG || ack.nodeId != NODE_ID ||
        ack.bootId != bootId || !valid(ack)) continue;
    const uint32_t seq = samples[head].seq;
    if (ack.seq != seq) continue;
    lastAckSeq = seq;
    if (LOG_RADIO_VERBOSE) Serial.printf("ACK seq=%lu remaining=%u\n", (unsigned long)seq,
                  (unsigned)(count - 1));
    if (!linkSeen) Serial.printf("Gateway found on channel=%u\n", activeChannel);
    linkSeen = true;
    lastAckMs = now;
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
  const Telemetry &p = samples[head];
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

void setup() {
  Serial.begin(115200);
  delay(500);
  pinMode(LID_PIN, INPUT); // External 10k pull-up: 3.3V -> 10k -> junction -> LDR -> GND.
  pinMode(LDR_ADC_PIN, INPUT);
  analogReadResolution(12);
  analogSetPinAttenuation(LDR_ADC_PIN, ADC_11db);
  pinMode(FAN_PIN, OUTPUT);
  digitalWrite(FAN_PIN, !FAN_ACTIVE_LEVEL);
  lidOpen = digitalRead(LID_PIN) == LID_OPEN_LEVEL;
  if (lidOpen) { lidCount = 1; lidOpened = millis(); }
  lidEvents = xQueueCreate(8, sizeof(LidEvent));
  ackEvents = xQueueCreate(8, sizeof(Ack));
  if (!lidEvents || !ackEvents) { Serial.println("Queue allocation failed"); return; }
  attachInterrupt(digitalPinToInterrupt(LID_PIN), lidIsr, CHANGE);
#if !SIMULATED_SENSORS
  productSensor.begin();
  productSensor.setResolution(11);
  Serial.printf("DS18B20 devices=%d\n", productSensor.getDeviceCount());
  boxDht.setup(DHT_PIN, DHTesp::DHT11);
  analogSetPinAttenuation(GAS_PIN, ADC_11db);
#endif
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  WiFi.setSleep(false);
  Serial.printf("Node %u STA MAC=%s\n", NODE_ID, WiFi.macAddress().c_str());
  if (macUnset(gatewayMac)) {
    Serial.println("Set GATEWAY_MAC in include/config.h, then reflash.");
    return;
  }
  if (esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE) != ESP_OK ||
      esp_now_init() != ESP_OK) { Serial.println("ESP-NOW init failed"); return; }
  esp_now_register_recv_cb(onReceive);
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, gatewayMac, 6);
  peer.channel = 0; // Send on the Node's current channel while scanning.
  peer.ifidx = WIFI_IF_STA;
  if (esp_now_add_peer(&peer) != ESP_OK) {
    Serial.println("Gateway peer add failed"); return;
  }
  bootId = esp_random();
  radioReady = true;
  lastSample = millis();
  lastChannelHopMs = lastSample;
  Serial.printf("Node ready; starting channel=%u auto-scan=1..%u simulated=%d\n",
                activeChannel, MAX_SCAN_CHANNEL,
                SIMULATED_SENSORS);
}

void loop() {
  if (!lidEvents) { delay(1000); return; }
  processLid();
  const uint32_t now = millis();
  if (now - lastSample >= SAMPLE_MS) {
    lastSample = now;
    sampleSensors(now);
  }
  if (radioReady) communication(millis());
  delay(5);
}
