#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <MQTT.h>
// [E5 Security] SNTP time sync, mbedTLS X.509 parsing and an event group support the certificate-verified TLS connection.
#include <sys/time.h>
#include <esp_sntp.h>
#include <mbedtls/x509_crt.h>
#include <freertos/event_groups.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <DHTesp.h>
#include <Wire.h>
#include <math.h>
#include <time.h>
#include "../include/settings.h"
// [E7 On-device AI] Pre-trained Random Forest models (scikit-learn exported to C headers) and feature code that run on the Gateway ESP32-S3.
#include "../include/coldbox_rf_model.h"
#include "../include/gateway_shock_model.h"
#include "../include/ai_features.h"
#include "protocol.h"
#include "rtos_tasks.h"
#include "delivery.h"
#include "cloud_security.h"
#ifndef VEHICLE_DHT_MODEL
#define VEHICLE_DHT_MODEL DHTesp::DHT11
#endif

using namespace ColdBox;
static_assert(ESPNOW_CHANNEL >= 1 && ESPNOW_CHANNEL <= 13, "Invalid channel");
constexpr size_t MAX_NODES = 16;
constexpr size_t CLOUD_QUEUE_CAPACITY = 64;
constexpr uint32_t NODE_OFFLINE_MS = 5000;
constexpr uint32_t MQTT_RETRY_MS = 5000;
constexpr uint32_t CLOUD_PERIOD_MS = 1000;
constexpr char TB_CONNECT_TOPIC[] = "v1/gateway/connect";
constexpr char TB_TELEMETRY_TOPIC[] = "v1/gateway/telemetry";
constexpr char TB_SELF_TOPIC[] = "v1/devices/me/telemetry";

// [E4 Reliable communication] Gateway-side types: received frame and the per-sample pending record kept until the cloud confirms delivery.
struct RxFrame { uint8_t mac[6]; Telemetry p; int64_t receivedMs; };
constexpr uint8_t RISK_UNKNOWN = 255;
struct PendingSample {
  Telemetry reading = {};
  uint8_t risk = RISK_UNKNOWN;
  bool aiReady = false;
  int64_t sampleMonoMs = 0, unixMs = 0;
  uint32_t receivedAtMs = 0;
};
struct AiWork { uint8_t slot; Telemetry reading; };
// [E7 On-device AI] Per-node feature history used to build the box-model input.
struct AiHistory {
  uint32_t bootId = 0;
  ColdBoxAI::NodeFeatureWindow window;
  uint32_t lastInferUs = 0;
};
// [E4 Reliable communication] Per-node state: delivery queue (64 samples), sequence tracker for dedup, BUSY and duplicate counters.
struct NodeState {
  uint16_t id = 0;
  uint8_t mac[6] = {};
  Telemetry last = {};
  DeliveryQueue<PendingSample, CLOUD_QUEUE_CAPACITY> pending;
  SequenceTracker sequence;
  uint32_t busyResponses = 0, duplicateCount = 0;
  uint32_t receivedMs = 0;
  bool online = false;
  bool announced = false;

  uint8_t currentRisk = RISK_UNKNOWN;
  uint32_t lastInferUs = 0;
  uint32_t aiDropped = 0;

};
struct PublishWork {
  uint16_t id = 0;
  Telemetry reading = {};
  bool announced = false;
  uint8_t backlog = 0;
  int64_t unixMs = 0;
  uint8_t risk = RISK_UNKNOWN;
};
struct VehicleState {
  float tempC = NAN, rh = NAN;
  uint32_t shockCount = 0;
  uint32_t mpuGeneration = 0, lastShockInferUs = 0;
  int64_t motionSampleUs = 0;
  float intervalPeakG = NAN;
  uint8_t motionClass = ColdBoxAI::UNKNOWN;
  bool motionReady = false;
  bool dhtOk = false, mpuOk = false, shock = false;
};

struct PendingVehicle {
  VehicleState reading;
  int64_t sampleMonoMs = 0, unixMs = 0;
  uint32_t seq = 0;
};
// [E4 Reliable communication] Vehicle snapshot backlog kept in RAM during cloud outages; the epoch anchor keeps original timestamps for replay.
DeliveryQueue<PendingVehicle, CLOUD_QUEUE_CAPACITY> vehiclePending;
uint32_t vehicleSeq = 0, vehicleDropped = 0;
EpochAnchor epochAnchor; // CloudTask-owned; sample Unix timestamps freeze at first send.
portMUX_TYPE rxStatsLock = portMUX_INITIALIZER_UNLOCKED;
uint32_t rxDropped = 0;

NodeState nodes[MAX_NODES];
VehicleState vehicle;
// [E1 RTOS] Queues, task handles and the state mutex shared by the Gateway tasks.
QueueHandle_t rxQueue = nullptr, aiQueue = nullptr, shockQueue = nullptr;
TaskHandle_t radioHandle = nullptr, vehicleHandle = nullptr;
TaskHandle_t aiHandle = nullptr, cloudHandle = nullptr, mpuHandle = nullptr;
uint32_t shockAiDropped = 0;
SemaphoreHandle_t stateMutex = nullptr;
// [E5 Security] TLS client used by the MQTT client (CA certificate verified in setup()).
WiFiClientSecure secureClient;
MQTTClient tb(1024);
DHTesp vehicleDht;
uint32_t lastDht = 0, lastVehicleLog = 0;
bool cloudConfigured = false;

// [E5 Security] Event bit set by the SNTP callback; TLS is blocked until time is confirmed.
EventGroupHandle_t cloudEvents = nullptr;
constexpr EventBits_t TIME_SYNCED = BIT0;

void onTimeSynchronized(struct timeval *value) {
  if (cloudEvents && value && value->tv_sec >= 1700000000)
    xEventGroupSetBits(cloudEvents, TIME_SYNCED);
}

// [E5 Security] Parse the configured CA PEM as a real X.509 certificate before enabling the cloud connection.
bool validCaCertificate(const char *pem) {
  mbedtls_x509_crt parsed;
  mbedtls_x509_crt_init(&parsed);
  const int result = mbedtls_x509_crt_parse(&parsed,
      reinterpret_cast<const unsigned char *>(pem), strlen(pem) + 1);
  const bool valid = result == 0 && parsed.raw.p != nullptr;
  mbedtls_x509_crt_free(&parsed);
  return valid; // Trust, validity dates and hostname are checked during TLS handshake.
}

// [E7 On-device AI] Build the 8 box features from node telemetry and run the Random Forest (coldbox_rf_predict) on the ESP32; returns risk class 0-2.
uint8_t updateAndPredictRisk(AiHistory &n, const Telemetry &p) {
  n.lastInferUs = 0;
  if (!(p.flags & PRODUCT_OK) || !(p.flags & AIR_OK)) return RISK_UNKNOWN;
  float features[ColdBoxAI::NODE_FEATURE_COUNT];
  if (!n.window.push(p.productCenti / 100.0f, p.airCenti / 100.0f,
      p.rhCenti / 100.0f, p.gasRaw, (p.flags & LID_OPEN) != 0,
      p.lidTotalMs, p.uptimeMs, features)) return RISK_UNKNOWN;
  const int64_t started = esp_timer_get_time();
  const int32_t prediction = coldbox_rf_predict(features, ColdBoxAI::NODE_FEATURE_COUNT);
  n.lastInferUs = (uint32_t)(esp_timer_get_time() - started);
  return prediction >= 0 && prediction <= 2 ? (uint8_t)prediction : RISK_UNKNOWN;
}

const char *riskName(uint8_t risk) {
  return risk == 0 ? "Normal" : risk == 1 ? "Watch" : risk == 2 ? "High" : "Unavailable";
}

const char *motionName(uint8_t motion) {
  return motion == 0 ? "Still" : motion == 1 ? "Motion" : motion == 2 ? "Shock" : "Unavailable";
}

// [E4 Reliable communication] ESP-NOW receive callback: copy the frame into rxQueue and count overflow in rxDropped.
void onReceive(const uint8_t *mac, const uint8_t *data, int len) {
  if (!rxQueue || len != sizeof(Telemetry)) return;
  RxFrame f;
  memcpy(f.mac, mac, 6);
  memcpy(&f.p, data, sizeof(f.p));
  f.receivedMs = esp_timer_get_time() / 1000;
  if (xQueueSend(rxQueue, &f, 0) != pdTRUE) {
    portENTER_CRITICAL(&rxStatsLock); ++rxDropped; portEXIT_CRITICAL(&rxStatsLock);
  }
}

// [E4 Reliable communication] Reject packets with a wrong magic/version/project tag, bad CRC or out-of-range values.
bool validSample(const Telemetry &p) {
  if (p.magic != DATA_MAGIC || p.version != VERSION ||
      p.projectTag != PROJECT_TAG || !p.nodeId || !p.seq || !valid(p) ||
      p.gasRaw > 4095 || p.rhCenti > 10000 ||
      (uint32_t)(p.sentUptimeMs - p.uptimeMs) > 86400000u ||
      (p.flags & ~(PRODUCT_OK | AIR_OK | LID_OPEN | FAN_ON))) return false;
  if ((p.flags & PRODUCT_OK) && (p.productCenti < -4000 || p.productCenti > 8000))
    return false;
  if ((p.flags & AIR_OK) && (p.airCenti < -4000 || p.airCenti > 8000))
    return false;
  return true;
}

NodeState *findNode(uint16_t id) {
  for (auto &n : nodes) if (n.id == id) return &n;
  return nullptr;
}
NodeState *findFreeNode() {
  for (auto &n : nodes) if (!n.id) return &n;
  return nullptr;
}

// [E4 Reliable communication] Reply to the Node with a CRC-protected ACK (ACK_ACCEPTED or ACK_BUSY).
void sendAck(const uint8_t *mac, const Telemetry &p, uint8_t status) {
  if (!esp_now_is_peer_exist(mac)) {
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, mac, 6);
    peer.channel = 0; // Current gateway Wi-Fi channel.
    peer.ifidx = WIFI_IF_STA;
    if (esp_now_add_peer(&peer) != ESP_OK) {
      Serial.println("Could not add node MAC for ACK");
      return;
    }
  }
  Ack ack = {};
  ack.magic = ACK_MAGIC;
  ack.version = VERSION;
  ack.projectTag = PROJECT_TAG;
  ack.nodeId = p.nodeId;
  ack.bootId = p.bootId;
  ack.seq = p.seq;
  ack.status = status;
  seal(ack);
  esp_now_send(mac, reinterpret_cast<const uint8_t *>(&ack), sizeof(ack));
}

// [E4 Reliable communication] Validate, deduplicate (boot/seq), answer BUSY when the node queue is full, store the sample, send the ACK,
// then queue the sample for AITask ([E7 On-device AI]).
void processRadio() {
  RxFrame f;
  while (xQueueReceive(rxQueue, &f, 0) == pdTRUE) {
    if (!validSample(f.p)) {
      Serial.println("Rejected invalid ESP-NOW packet");
      continue;
    }
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    NodeState *n = findNode(f.p.nodeId);
    if (n && memcmp(n->mac, f.mac, 6)) {
      xSemaphoreGive(stateMutex);
      Serial.printf("Node ID %u already belongs to another MAC\n", f.p.nodeId);
      continue;
    }
    if (!n) {
      n = findFreeNode();
      if (n) {
        n->id = f.p.nodeId;
        memcpy(n->mac, f.mac, 6);
      }
    }
    if (!n) {
      xSemaphoreGive(stateMutex);
      Serial.println("Node registry full");
      continue;
    }
    const SequenceDecision decision = n->sequence.classify(f.p.bootId, f.p.seq);
    if (decision == SequenceDecision::RetiredBoot || decision == SequenceDecision::StaleSequence) {
      xSemaphoreGive(stateMutex);
      continue;
    }
    n->receivedMs = millis();
    n->online = true; // Includes duplicate/BUSY replies, which prove radio liveness.
    if (decision == SequenceDecision::Duplicate) {
      ++n->duplicateCount;
      xSemaphoreGive(stateMutex);
      sendAck(f.mac, f.p, ACK_ACCEPTED); // Lost ACK: never queue or infer twice.
      continue;
    }
    if (n->pending.full()) {
      ++n->busyResponses;
      xSemaphoreGive(stateMutex);
      sendAck(f.mac, f.p, ACK_BUSY); // Do not claim acceptance; do not evict stored data.
      continue;
    }
    PendingSample pending;
    pending.reading = f.p;
    pending.sampleMonoMs = sampleMonotonicMs(f.receivedMs, f.p.uptimeMs, f.p.sentUptimeMs);
    pending.receivedAtMs = millis();
    n->pending.push(pending);
    n->sequence.accept(f.p.bootId, f.p.seq);
    n->last = f.p;
    n->currentRisk = RISK_UNKNOWN;
    AiWork work = {};
    work.slot = (uint8_t)(n - nodes); work.reading = f.p;
    xSemaphoreGive(stateMutex);
    sendAck(f.mac, f.p, ACK_ACCEPTED);
    if (xQueueSend(aiQueue, &work, 0) != pdTRUE) {
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      NodeState &current = nodes[work.slot];
      ++current.aiDropped;
      for (size_t i = 0; i < current.pending.size(); ++i) {
        auto &entry = current.pending.at(i);
        if (entry.reading.bootId == f.p.bootId && entry.reading.seq == f.p.seq) entry.aiReady = true;
      }
      xSemaphoreGive(stateMutex);
    }
  }
}

void checkOffline(uint32_t now) {
  uint16_t offline[MAX_NODES];
  size_t count = 0;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  for (auto &n : nodes) {
    if (n.id && n.online && now - n.receivedMs > NODE_OFFLINE_MS) {
      n.online = false;
      offline[count++] = n.id;
    }
  }
  xSemaphoreGive(stateMutex);
  for (size_t i = 0; i < count; ++i) Serial.printf("node=%u offline\n", offline[i]);
}

// DHT and replay snapshots run separately from the 50 Hz MPU acquisition task.
void readVehicle(uint32_t now) {
  if (!lastDht || now - lastDht >= 2200) {
    lastDht = now;
    float temp = NAN, rh = NAN;
    bool ok = false;
#if SIMULATED_VEHICLE_SENSORS
    temp = 29.0f; rh = 65.0f; ok = true;
#else
    const TempAndHumidity air = vehicleDht.getTempAndHumidity();
    ok = isfinite(air.temperature) && isfinite(air.humidity) &&
         air.humidity >= 0 && air.humidity <= 100 && vehicleDht.getStatus() == DHTesp::ERROR_NONE;
    if (ok) { temp = air.temperature; rh = air.humidity; }
#endif
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    vehicle.tempC = temp; vehicle.rh = rh; vehicle.dhtOk = ok;
    xSemaphoreGive(stateMutex);
  }
  if (now - lastVehicleLog >= 5000) {
    lastVehicleLog = now;
    VehicleState copy;
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    copy = vehicle;
    xSemaphoreGive(stateMutex);
    Serial.printf("vehicle air=%.2f RH=%.1f motion=%s shock_count=%lu infer_us=%lu\n",
        copy.tempC, copy.rh, motionName(copy.motionReady ? copy.motionClass : ColdBoxAI::UNKNOWN),
        (unsigned long)copy.shockCount, (unsigned long)copy.lastShockInferUs);
  }
}

// [E7 On-device AI] MPU-6050 setup (+/-8 g, +/-500 dps, DLPF) matching the shock-model training data.
bool initGatewayMpu() {
  Wire.beginTransmission(0x68); Wire.write(0x75);
  if (Wire.endTransmission(false) != 0 || Wire.requestFrom((uint8_t)0x68, (uint8_t)1) != 1) return false;
  if ((Wire.read() & 0x7e) != 0x68) return false;
  Wire.beginTransmission(0x68); Wire.write(0x6B); Wire.write(0);
  if (Wire.endTransmission() != 0) return false;
  // Match collector: DLPF 44/42 Hz, 200 Hz internal output, polled at 50 Hz.
  const uint8_t regs[] = {0x1A, 0x19, 0x1B, 0x1C};
  const uint8_t vals[] = {3, 4, 0x08, 0x10}; // +/-500 dps and +/-8 g.
  for (size_t i = 0; i < 4; ++i) {
    Wire.beginTransmission(0x68); Wire.write(regs[i]); Wire.write(vals[i]);
    if (Wire.endTransmission() != 0) return false;
  }
  Wire.beginTransmission(0x68); Wire.write(0x1B);
  if (Wire.endTransmission(false) != 0 || Wire.requestFrom((uint8_t)0x68, (uint8_t)2) != 2) return false;
  const uint8_t gyro = Wire.read(), accel = Wire.read();
  return (gyro & 0x18) == 0x08 && (accel & 0x18) == 0x10;
}

// [E1 RTOS] MpuSampleTask (core 1, priority 2): 50 Hz MPU-6050 acquisition.
// [E7 On-device AI] Builds 25-sample feature windows and sends them to shockQueue.
void mpuTask(void *) {
  // This task exclusively owns Wire and the raw-sample ring buffer.
  static ColdBoxAI::ShockFeatureWindow window;
  TickType_t wake = xTaskGetTickCount();
#if !SIMULATED_VEHICLE_SENSORS
  bool initialized = false;
  uint32_t lastInit = 0;
  Wire.begin(MPU_SDA_PIN, MPU_SCL_PIN, 400000);
  Wire.setTimeOut(10);
#endif
  for (;;) {
    bool ok = false;
    float norm = NAN, gyroMagnitude = NAN;
#if SIMULATED_VEHICLE_SENSORS
    ok = true; norm = 1.0f; gyroMagnitude = 0.0f;
#else
    if (!initialized && (!lastInit || millis() - lastInit >= 1000)) {
      lastInit = millis(); initialized = initGatewayMpu();
    }
    if (initialized) {
      Wire.beginTransmission(0x68); Wire.write(0x3B);
      ok = Wire.endTransmission(false) == 0 && Wire.requestFrom((uint8_t)0x68, (uint8_t)14) == 14;
      if (ok) {
        int16_t raw[7];
        for (size_t i = 0; i < 7; ++i) {
          const uint8_t hi = Wire.read(), lo = Wire.read(); raw[i] = (int16_t)((hi << 8) | lo);
        }
        for (size_t i = 0; i < 7; ++i) if (i != 3 && (raw[i] >= 32760 || raw[i] <= -32760)) ok = false;
        const float ax = raw[0] / 4096.0f, ay = raw[1] / 4096.0f, az = raw[2] / 4096.0f;
        const float gx = raw[4] / 65.5f, gy = raw[5] / 65.5f, gz = raw[6] / 65.5f;
        norm = sqrtf(ax*ax + ay*ay + az*az); gyroMagnitude = sqrtf(gx*gx + gy*gy + gz*gz);
      }
      if (!ok) initialized = false;
    }
#endif
    ColdBoxAI::ShockFeatures work;
    bool ready = false;
    if (ok) ready = window.push(norm, gyroMagnitude, esp_timer_get_time(), work);
    else window.reset();
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    if (vehicle.mpuGeneration != window.generation() || !ok) {
      vehicle.motionReady = false; vehicle.motionClass = ColdBoxAI::UNKNOWN;
    }
    vehicle.mpuGeneration = window.generation(); vehicle.mpuOk = ok;
    xSemaphoreGive(stateMutex);
    if (ready && xQueueSend(shockQueue, &work, 0) != pdTRUE) {
      // Do not bridge dropped feature windows into one apparently continuous event.
      window.reset();
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      ++shockAiDropped; vehicle.mpuGeneration = window.generation();
      vehicle.motionReady = false; vehicle.motionClass = ColdBoxAI::UNKNOWN;
      xSemaphoreGive(stateMutex);
    }
    // Never take a burst of catch-up samples after a missed acquisition deadline.
    if ((TickType_t)(xTaskGetTickCount() - wake) >= pdMS_TO_TICKS(20)) wake = xTaskGetTickCount();
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(20));
  }
}

// [E7 On-device AI] Run the shock/motion Random Forest (gateway_shock_predict) on the ESP32 and count Shock events.
void processShockAI() {
  static ColdBoxAI::ShockEventLatch events;
  ColdBoxAI::ShockFeatures work;
  if (xQueueReceive(shockQueue, &work, 0) != pdTRUE) return;
  const int64_t started = esp_timer_get_time();
  const int32_t result = gateway_shock_predict(work.values, ColdBoxAI::SHOCK_FEATURE_COUNT);
  const uint32_t elapsed = (uint32_t)(esp_timer_get_time() - started);
  const bool valid = result >= 0 && result <= 2;
  bool event = false;
  uint32_t count = 0;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  // Reject results from a disconnected/reinitialized sensor or a stale AI queue.
  if (vehicle.mpuOk && vehicle.mpuGeneration == work.generation &&
      esp_timer_get_time() - work.sampleUs <= 250000) {
    vehicle.motionReady = valid;
    vehicle.motionClass = valid ? (uint8_t)result : ColdBoxAI::UNKNOWN;
    vehicle.motionSampleUs = work.sampleUs; vehicle.lastShockInferUs = elapsed;
    if (valid) {
      vehicle.intervalPeakG = isfinite(vehicle.intervalPeakG) ? fmaxf(vehicle.intervalPeakG, work.values[2]) : work.values[2];
      event = events.update((uint8_t)result, work.generation);
      if (event) { ++vehicle.shockCount; vehicle.shock = true; }
    } else events.update(ColdBoxAI::UNKNOWN, work.generation);
    count = vehicle.shockCount;
  }
  xSemaphoreGive(stateMutex);
  if (event) Serial.printf("[SHOCK] count=%lu peak_g=%.2f infer_us=%lu\n",
      (unsigned long)count, work.values[2], (unsigned long)elapsed);
}

void numberOrNull(char *out, size_t size, bool ok, float value, int decimals) {
  if (ok) snprintf(out, size, "%.*f", decimals, value);
  else snprintf(out, size, "null");
}

// [E4 Reliable communication] MQTT QoS 1 publish that waits for the broker PUBACK; on failure the sample is kept and sent again later.
// [E5 Security] The publish goes through the certificate-verified TLS client.
bool publishConfirmed(const char *topic, const char *payload) {
  // Arduino-MQTT/lwmqtt waits for the matching PUBACK at QoS 1.
  // This can block CloudTask, never NodeDataTask or a shared-state mutex.
  const bool ok = tb.publish(topic, payload, false, 1);
  if (!ok) {
    Serial.printf("MQTT publish failed error=%d; sample retained\n", (int)tb.lastError());
    tb.disconnect();
    secureClient.stop();
  }
  return ok;
}

bool ensureAnnounced(uint16_t id, bool announced) {
  if (announced) return true;
  char payload[128];
  const int len = snprintf(payload, sizeof(payload), "{\"device\":\"coldbox-%s-node-%u\"}", PROJECT_ID, id);
  return len > 0 && len < (int)sizeof(payload) && publishConfirmed(TB_CONNECT_TOPIC, payload);
}

// [E4 Reliable communication] Node telemetry payload with the original sample timestamp; also carries the on-device AI risk ([E7 On-device AI]).
bool publishNode(const PublishWork &n) {
  if (!ensureAnnounced(n.id, n.announced)) return false;
  char near[24], air[24], rh[24], risk[12], payload[896];
  if (n.risk <= 2) snprintf(risk, sizeof(risk), "%u", n.risk);
  else snprintf(risk, sizeof(risk), "null");
  const Telemetry &p = n.reading;
  numberOrNull(near, sizeof(near), p.flags & PRODUCT_OK, p.productCenti / 100.0f, 2);
  numberOrNull(air, sizeof(air), p.flags & AIR_OK, p.airCenti / 100.0f, 2);
  numberOrNull(rh, sizeof(rh), p.flags & AIR_OK, p.rhCenti / 100.0f, 1);
  const int len = snprintf(payload, sizeof(payload),
      "{\"coldbox-%s-node-%u\":[{\"ts\":%lld,\"values\":{"
      "\"boot_id\":%lu,\"seq\":%lu,\"sample_uptime_ms\":%lu,\"node_dropped_total\":%lu,"
      "\"product_near_temp_c\":%s,\"box_air_temp_c\":%s,\"box_rh_pct\":%s,"
      "\"gas_raw\":%u,\"lid_open\":%s,\"lid_open_count\":%lu,\"lid_open_total_ms\":%lu,"
      "\"fan_on\":%s,\"sensor_ok\":%s,\"risk\":%s,\"risk_source\":\"%s\","
      "\"timestamp_estimated\":true}}]}",
      PROJECT_ID, n.id, (long long)n.unixMs, (unsigned long)p.bootId,
      (unsigned long)p.seq, (unsigned long)p.uptimeMs, (unsigned long)p.nodeDropped, near, air, rh, p.gasRaw,
      p.flags & LID_OPEN ? "true" : "false", (unsigned long)p.lidCount,
      (unsigned long)p.lidTotalMs, p.flags & FAN_ON ? "true" : "false",
      (p.flags & (PRODUCT_OK | AIR_OK)) == (PRODUCT_OK | AIR_OK) ? "true" : "false",
      risk, n.risk <= 2 ? "rf_mcu" : "rf_unavailable");
  return len > 0 && len < (int)sizeof(payload) && publishConfirmed(TB_TELEMETRY_TOPIC, payload);
}

bool publishNodeStatus(size_t slot) {
  uint16_t id = 0;
  uint32_t age = 0, busy = 0, duplicates = 0, aiDrops = 0;
  size_t backlog = 0;
  bool online = false, announced = false;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  const auto &n = nodes[slot];
  id = n.id; online = n.online; announced = n.announced;
  age = millis() - n.receivedMs;
  backlog = n.pending.size(); busy = n.busyResponses;
  duplicates = n.duplicateCount; aiDrops = n.aiDropped;
  xSemaphoreGive(stateMutex);
  if (!id) return true;
  if (!ensureAnnounced(id, announced)) return false;
  char payload[512];
  const int len = snprintf(payload, sizeof(payload),
      "{\"coldbox-%s-node-%u\":[{\"ts\":%lld,\"values\":{\"online\":%s,"
      "\"last_rx_age_ms\":%lu,\"cloud_backlog\":%u,\"cloud_dropped\":0,"
      "\"gateway_busy_count\":%lu,\"duplicate_count\":%lu,\"ai_queue_dropped\":%lu}}]}",
      PROJECT_ID, id, (long long)epochAnchor.toUnixMs(esp_timer_get_time() / 1000),
      online ? "true" : "false", (unsigned long)age, (unsigned)backlog,
      (unsigned long)busy, (unsigned long)duplicates, (unsigned long)aiDrops);
  if (len <= 0 || len >= (int)sizeof(payload) || !publishConfirmed(TB_TELEMETRY_TOPIC, payload)) return false;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  nodes[slot].announced = true;
  xSemaphoreGive(stateMutex);
  return true;
}

// [E7 On-device AI] Vehicle payload with the shock-model motion class, shock count and peak g.
bool publishVehicle(const PendingVehicle &sample) {
  char temp[24], rh[24], motion[12], peak[24], payload[768];
  const auto &copy = sample.reading;
  numberOrNull(temp, sizeof(temp), copy.dhtOk, copy.tempC, 2);
  numberOrNull(rh, sizeof(rh), copy.dhtOk, copy.rh, 1);
  numberOrNull(peak, sizeof(peak), isfinite(copy.intervalPeakG), copy.intervalPeakG, 3);
  if (copy.motionReady) snprintf(motion, sizeof(motion), "%u", copy.motionClass);
  else snprintf(motion, sizeof(motion), "null");
  const int len = snprintf(payload, sizeof(payload),
      "{\"ts\":%lld,\"values\":{\"vehicle_seq\":%lu,\"vehicle_temp_c\":%s,\"vehicle_rh_pct\":%s,"
      "\"vehicle_shock\":%s,\"vehicle_shock_count\":%lu,"
      "\"vehicle_motion_class\":%s,\"vehicle_motion_valid\":%s,\"vehicle_peak_g\":%s,"
      "\"vehicle_shock_source\":\"%s\",\"vehicle_shock_infer_us\":%lu,"
      "\"vehicle_dht_ok\":%s,\"vehicle_mpu_ok\":%s}}",
      (long long)sample.unixMs, (unsigned long)sample.seq, temp, rh,
      copy.shock ? "true" : "false", (unsigned long)copy.shockCount, motion,
      copy.motionReady ? "true" : "false", peak, copy.motionReady ? "rf_mcu" : "rf_unavailable",
      (unsigned long)copy.lastShockInferUs,
      copy.dhtOk ? "true" : "false", copy.mpuOk ? "true" : "false");
  return len > 0 && len < (int)sizeof(payload) && publishConfirmed(TB_SELF_TOPIC, payload);
}

bool publishGatewayStatus() {
  size_t backlog = 0, active = 0;
  uint32_t drops = 0, rxDrops = 0, shockDrops = 0;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  backlog = vehiclePending.size(); drops = vehicleDropped; shockDrops = shockAiDropped;
  for (const auto &n : nodes) if (n.id) ++active;
  xSemaphoreGive(stateMutex);
  portENTER_CRITICAL(&rxStatsLock); rxDrops = rxDropped; portEXIT_CRITICAL(&rxStatsLock);
  char payload[320];
  const int len = snprintf(payload, sizeof(payload),
      "{\"ts\":%lld,\"values\":{\"vehicle_backlog\":%u,\"vehicle_dropped\":%lu,"
      "\"rx_queue_dropped\":%lu,\"registered_nodes\":%u,\"protocol_version\":%u,\"shock_ai_queue_dropped\":%lu}}",
      (long long)epochAnchor.toUnixMs(esp_timer_get_time() / 1000), (unsigned)backlog,
      (unsigned long)drops, (unsigned long)rxDrops, (unsigned)active, VERSION, (unsigned long)shockDrops);
  return len > 0 && len < (int)sizeof(payload) && publishConfirmed(TB_SELF_TOPIC, payload);
}

// [E1 RTOS] CloudTask (core 0, priority 1, 8 KB stack): Wi-Fi/SNTP/MQTT reconnect and publishing; never holds the state mutex while waiting for the network.
void cloudTask(void *) {
  uint32_t lastAttempt = 0, lastPublish = 0, lastTimeWarning = 0;
  bool clockStarted = false;
  for (;;) {
    const uint32_t now = millis();
    if (WiFi.status() != WL_CONNECTED) {
      if (now - lastAttempt >= MQTT_RETRY_MS) { lastAttempt = now; WiFi.reconnect(); }
    } else {
      // [E5 Security] Start SNTP; TLS is allowed only after SNTP is confirmed so certificate dates can be validated.
      if (!clockStarted) { configTime(0, 0, "pool.ntp.org", "time.google.com"); clockStarted = true; }
      timeval wall = {};
      gettimeofday(&wall, nullptr);
      const int64_t unixNowMs = (int64_t)wall.tv_sec * 1000 + wall.tv_usec / 1000;
      const bool timeReady = cloudTimeReady((xEventGroupGetBits(cloudEvents) & TIME_SYNCED) != 0, unixNowMs);
      if (!timeReady) {
        if (tb.connected()) { tb.disconnect(); secureClient.stop(); }
        if (cloudConfigured && now - lastTimeWarning >= 15000) {
          lastTimeWarning = now;
          Serial.println("[E5] Waiting for SNTP: TLS blocked; local collection continues");
        }
      } else if (epochAnchor.initialize(unixNowMs, esp_timer_get_time() / 1000)) {
        Serial.println("[E5] SNTP confirmed; certificate time checks enabled");
      }
      // [E5 Security] Connect MQTT over the verified TLS client with the access token; failures log error codes only (credentials redacted).
      if (cloudConfigured && timeReady && !tb.connected() && now - lastAttempt >= MQTT_RETRY_MS) {
        lastAttempt = now;
        char clientId[40];
        snprintf(clientId, sizeof(clientId), "cb-gw-%08lx", (unsigned long)esp_random());
        if (tb.connect(clientId, TB_ACCESS_TOKEN, "")) {
          Serial.println("TB connected; MQTT QoS1 / broker PUBACK required");
          xSemaphoreTake(stateMutex, portMAX_DELAY);
          for (auto &n : nodes) n.announced = false;
          xSemaphoreGive(stateMutex);
        } else {
          char tlsText[96] = {}; // SDK requires a non-null buffer; contents are never logged.
          const int tlsError = secureClient.lastError(tlsText, sizeof(tlsText));
          const int code = (int)tb.returnCode();
          const char *stage = tlsError < 0 ? "TLS/transport" : (code == 4 || code == 5) ? "MQTT authentication" : "MQTT/transport";
          Serial.printf("[E5] %s failed: tls=%d mqtt=%d connack=%d (credentials redacted)\n",
              stage, tlsError, (int)tb.lastError(), code);
        }
      }
      // [E4 Reliable communication] Replay loop: publish the head of each node queue and the vehicle queue, and pop only after the broker PUBACK (confirmDelivery).
      if (tb.connected()) {
        tb.loop();
        if (now - lastPublish >= CLOUD_PERIOD_MS) {
          lastPublish = now;
          for (size_t slot = 0; slot < MAX_NODES && tb.connected(); ++slot) {
            for (unsigned burst = 0; burst < 2 && tb.connected(); ++burst) {
              PublishWork work;
              xSemaphoreTake(stateMutex, portMAX_DELAY);
              NodeState &n = nodes[slot];
              if (n.id && !n.pending.empty()) {
                auto &front = n.pending.front();
                // Give asynchronous AI a bounded opportunity, never stop radio reception.
                if (front.aiReady || millis() - front.receivedAtMs >= 500) {
                  if (!front.unixMs) front.unixMs = epochAnchor.toUnixMs(front.sampleMonoMs);
                  work.id = n.id; work.reading = front.reading; work.unixMs = front.unixMs;
                  work.risk = front.risk; work.announced = n.announced;
                  work.backlog = n.pending.size();
                }
              }
              xSemaphoreGive(stateMutex);
              if (!work.id || !publishNode(work)) break;
              xSemaphoreTake(stateMutex, portMAX_DELAY);
              NodeState &current = nodes[slot];
              confirmDelivery(current.pending, work.reading.bootId, work.reading.seq, true);
              current.announced = true;
              xSemaphoreGive(stateMutex);
              Serial.printf("TB PUBACK node=%u seq=%lu ts=%lld backlog_before=%u\n", work.id,
                  (unsigned long)work.reading.seq, (long long)work.unixMs, work.backlog);
            }
            if (tb.connected() && !publishNodeStatus(slot)) break;
          }
          for (unsigned burst = 0; burst < 2 && tb.connected(); ++burst) {
            PendingVehicle sample;
            bool available = false;
            xSemaphoreTake(stateMutex, portMAX_DELAY);
            if (!vehiclePending.empty()) {
              auto &front = vehiclePending.front();
              if (!front.unixMs) front.unixMs = epochAnchor.toUnixMs(front.sampleMonoMs);
              sample = front; available = true;
            }
            xSemaphoreGive(stateMutex);
            if (!available || !publishVehicle(sample)) break;
            xSemaphoreTake(stateMutex, portMAX_DELAY);
            if (!vehiclePending.empty() && vehiclePending.front().seq == sample.seq) vehiclePending.pop();
            xSemaphoreGive(stateMutex);
          }
          if (tb.connected()) publishGatewayStatus();
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(25));
  }
}

// [E1 RTOS] NodeDataTask (core 0, priority 3): receives ESP-NOW frames and sends ACKs without waiting for cloud or AI.
// [E4 Reliable communication] Drains rxQueue through processRadio().
void radioTask(void *) {
  for (;;) {
    // Queue wait is interruptible by packet arrival; processRadio owns RX draining.
    RxFrame frame;
    if (xQueuePeek(rxQueue, &frame, pdMS_TO_TICKS(10)) == pdTRUE) processRadio();
    checkOffline(millis());
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

// [E1 RTOS] VehicleSensorTask (core 1, priority 1): DHT11 every 2.2 s and a 1 s vehicle snapshot.
// [E4 Reliable communication] Snapshots are buffered in vehiclePending until the cloud accepts them.
void vehicleTask(void *) {
  TickType_t wake = xTaskGetTickCount();
  uint32_t lastSample = millis();
  for (;;) {
    readVehicle(millis());
    if (millis() - lastSample >= 1000) {
      lastSample = millis();
      PendingVehicle sample;
      sample.sampleMonoMs = esp_timer_get_time() / 1000;
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      if (!vehicle.mpuOk || esp_timer_get_time() - vehicle.motionSampleUs > 250000) {
        vehicle.motionReady = false; vehicle.motionClass = ColdBoxAI::UNKNOWN;
      }
      sample.reading = vehicle; sample.seq = ++vehicleSeq;
      if (!vehiclePending.push(sample)) ++vehicleDropped;
      else {
        // Retain events/maximum peak across MQTT outages until accepted by replay.
        vehicle.shock = false; vehicle.intervalPeakG = NAN;
      }
      xSemaphoreGive(stateMutex);
    }
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(20));
  }
}

// [E4 Reliable communication] Periodic delivery-health log: backlog, BUSY count, drops and minimum free heap.
void logDeliveryHealth() {
  size_t nodeBacklog = 0, vehicleBacklog = 0;
  uint32_t busy = 0, vehicleLosses = 0, rxLosses = 0;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  for (const auto &n : nodes) { nodeBacklog += n.pending.size(); busy += n.busyResponses; }
  vehicleBacklog = vehiclePending.size(); vehicleLosses = vehicleDropped;
  xSemaphoreGive(stateMutex);
  portENTER_CRITICAL(&rxStatsLock); rxLosses = rxDropped; portEXIT_CRITICAL(&rxStatsLock);
  Serial.printf("[E4] node_backlog=%u vehicle_backlog=%u busy=%lu vehicle_drop=%lu rx_drop=%lu heap_min=%uB\n",
      (unsigned)nodeBacklog, (unsigned)vehicleBacklog, (unsigned long)busy,
      (unsigned long)vehicleLosses, (unsigned long)rxLosses, (unsigned)ESP.getMinFreeHeap());
}

// [E1 RTOS] AITask (core 1, priority 1, 8 KB stack): runs inference outside the state mutex.
// [E7 On-device AI] Hosts both Random Forest models (box risk and vehicle shock/motion).
void aiTask(void *) {
  // Only this task owns model history; inference never holds stateMutex.
  static AiHistory history[MAX_NODES];
  uint32_t lastStats = millis(), lastDeliveryLog = millis();
  for (;;) {
    processShockAI();
    AiWork work;
    if (xQueueReceive(aiQueue, &work, pdMS_TO_TICKS(10)) == pdTRUE) {
      AiHistory &h = history[work.slot];
      if (h.bootId != work.reading.bootId) {
        h = AiHistory{};
        h.bootId = work.reading.bootId;
      }
      const uint8_t risk = updateAndPredictRisk(h, work.reading);
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      NodeState &n = nodes[work.slot];
      // Match by sample identity, including boot. Old AI results never replace new ones.
      for (size_t i = 0; i < n.pending.size(); ++i) {
        PendingSample &entry = n.pending.at(i);
        if (entry.reading.bootId == work.reading.bootId && entry.reading.seq == work.reading.seq) {
          entry.risk = risk;
          entry.aiReady = true;
        }
      }
      if (n.last.bootId == work.reading.bootId && n.last.seq == work.reading.seq) {
        n.currentRisk = risk;
        n.lastInferUs = h.lastInferUs;
      }
      xSemaphoreGive(stateMutex);
      const Telemetry &p = work.reading;
      if (p.seq % 8 == 1)
        Serial.printf("RX node=%u seq=%lu near=%.2f fan=%d rf_risk=%s infer_us=%lu"
            " | Lid=%s | Opened count=%lu | Open total=%lu.%03lus (node since boot)\n",
            p.nodeId, (unsigned long)p.seq, p.productCenti / 100.0f,
            !!(p.flags & FAN_ON), riskName(risk), (unsigned long)h.lastInferUs,
            p.flags & LID_OPEN ? "OPEN" : "CLOSED", (unsigned long)p.lidCount,
            (unsigned long)(p.lidTotalMs / 1000), (unsigned long)(p.lidTotalMs % 1000));
    }
    if (millis() - lastDeliveryLog >= 5000) {
      lastDeliveryLog = millis();
      logDeliveryHealth();
    }
    if (millis() - lastStats >= 30000) {
      lastStats = millis();
      logTaskStack("NodeDataTask", radioHandle);
      logTaskStack("VehicleSensorTask", vehicleHandle);
      logTaskStack("MpuSampleTask", mpuHandle);
      logTaskStack("AITask", aiHandle);
      logTaskStack("CloudTask", cloudHandle);
    }
    // Bound catch-up batches so sensor work and idle/WDT get CPU time too.
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.printf("Protocol v%u: data=%uB ack=%uB\n", VERSION, (unsigned)sizeof(Telemetry), (unsigned)sizeof(Ack));
  // [E1 RTOS] Create the mutex and the queues shared by the Gateway tasks (RX 32, AI 32, shock 8).
  stateMutex = xSemaphoreCreateMutex();
  rxQueue = xQueueCreate(32, sizeof(RxFrame));
  aiQueue = xQueueCreate(32, sizeof(AiWork));
  shockQueue = xQueueCreate(8, sizeof(ColdBoxAI::ShockFeatures));
  if (!stateMutex || !rxQueue || !aiQueue || !shockQueue) { Serial.println("Queue/mutex allocation failed"); return; }
  cloudEvents = xEventGroupCreate();
  if (!cloudEvents) abort();
  // [E5 Security] Validate the cloud settings (host, token, CA PEM) and parse the CA certificate; on failure only the cloud is disabled.
  const CloudConfigError configError = validateCloudConfig(PROJECT_ID, WIFI_SSID, WIFI_PASSWORD,
      TB_MQTT_HOST, TB_MQTT_PORT, TB_ACCESS_TOKEN, TB_CA_PEM);
  cloudConfigured = configError == CloudConfigError::None;
  if (!cloudConfigured) Serial.printf("[E5] Cloud blocked: %s\n", cloudConfigReason(configError));
  else if (!validCaCertificate(TB_CA_PEM)) {
    cloudConfigured = false;
    Serial.println("[E5] Cloud blocked: CA PEM failed X.509 parsing");
  }
  sntp_set_time_sync_notification_cb(onTimeSynchronized);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  Serial.printf("Gateway STA MAC=%s\n", WiFi.macAddress().c_str());
  if (strcmp(WIFI_SSID, "YOUR_2_4_GHZ_WIFI") != 0) {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    const uint32_t started = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - started < 15000) delay(100);
  }
  if (WiFi.status() == WL_CONNECTED)
    Serial.printf("Wi-Fi connected channel=%u\n", WiFi.channel());
  else {
    esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);
    Serial.printf("Wi-Fi offline, ESP-NOW fallback channel=%u\n", ESPNOW_CHANNEL);
  }
  if (WiFi.channel() != ESPNOW_CHANNEL)
    Serial.printf("CHANNEL MISMATCH: set both boards and AP to channel %u\n",
                  WiFi.channel());
  if (esp_now_init() != ESP_OK) Serial.println("ESP-NOW init failed");
  else {
    esp_now_register_recv_cb(onReceive);
    Serial.println("ESP-NOW receiver ready; node IDs discovered automatically");
  }
#if !SIMULATED_VEHICLE_SENSORS
  vehicleDht.setup(VEHICLE_DHT_PIN, VEHICLE_DHT_MODEL);
  // MPU initialization/recovery and all Wire access belong to MpuSampleTask.
#endif
  Serial.printf("Vehicle sensors: %s; DHT model=%d\n",
      SIMULATED_VEHICLE_SENSORS ? "SIMULATED" : "REAL", (int)VEHICLE_DHT_MODEL);
  // [E5 Security] Enable TLS with CA certificate and hostname verification, then start the MQTT client.
  if (cloudConfigured) {
    // Hostname is passed to WiFiClientSecure by MQTTClient; SDK verifies SAN/CN.
    // Never replace this with setInsecure() or a plaintext WiFiClient fallback.
    secureClient.setCACert(TB_CA_PEM);
    secureClient.setHandshakeTimeout(20);
    tb.begin(TB_MQTT_HOST, TB_MQTT_PORT, secureClient);
    tb.setOptions(30, true, 5000);
  } else Serial.println("[E5] Cloud disabled; ESP-NOW/local tasks remain active");
  // [E1 RTOS] Start the five Gateway tasks with explicit core, priority and stack size.
  startTaskChecked(radioTask, "NodeDataTask", 4096, 3, &radioHandle, 0);
  startTaskChecked(mpuTask, "MpuSampleTask", 4096, 2, &mpuHandle, 1);
  startTaskChecked(vehicleTask, "VehicleSensorTask", 4096, 1, &vehicleHandle, 1);
  Serial.println("[E7] Friend models 786d927: box=25 trees/8 floats; motion=20 trees/7 floats; Gateway only");
  startTaskChecked(aiTask, "AITask", 8192, 1, &aiHandle, 1);
  startTaskChecked(cloudTask, "CloudTask", 8192, 1, &cloudHandle, 0);
}

void loop() { vTaskDelay(pdMS_TO_TICKS(1000)); }
