#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <MQTT.h>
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
#include "../include/coldbox_rf_model.h"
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
struct AiHistory {
  uint32_t bootId = 0;
  float tempHistory[30] = {};
  uint8_t tempHistCount = 0, tempHistIdx = 0;
  float gasSum = 0.0f;
  uint8_t gasSamples = 0;
  float gasBaseline = 0.0f;
  uint32_t lastInferUs = 0;
};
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
  bool dhtOk = false, mpuOk = false, shock = false;
};

struct PendingVehicle {
  VehicleState reading;
  int64_t sampleMonoMs = 0, unixMs = 0;
  uint32_t seq = 0;
};
DeliveryQueue<PendingVehicle, CLOUD_QUEUE_CAPACITY> vehiclePending;
uint32_t vehicleSeq = 0, vehicleDropped = 0;
EpochAnchor epochAnchor; // CloudTask-owned; sample Unix timestamps freeze at first send.
portMUX_TYPE rxStatsLock = portMUX_INITIALIZER_UNLOCKED;
uint32_t rxDropped = 0;

NodeState nodes[MAX_NODES];
VehicleState vehicle;
QueueHandle_t rxQueue = nullptr, aiQueue = nullptr;
TaskHandle_t radioHandle = nullptr, vehicleHandle = nullptr;
TaskHandle_t aiHandle = nullptr, cloudHandle = nullptr;
SemaphoreHandle_t stateMutex = nullptr;
WiFiClientSecure secureClient;
MQTTClient tb(1024);
DHTesp vehicleDht;
uint32_t lastDht = 0, lastMpu = 0, lastVehicleLog = 0;
bool lastShock = false;
bool cloudConfigured = false;

EventGroupHandle_t cloudEvents = nullptr;
constexpr EventBits_t TIME_SYNCED = BIT0;

void onTimeSynchronized(struct timeval *value) {
  if (cloudEvents && value && value->tv_sec >= 1700000000)
    xEventGroupSetBits(cloudEvents, TIME_SYNCED);
}

bool validCaCertificate(const char *pem) {
  mbedtls_x509_crt parsed;
  mbedtls_x509_crt_init(&parsed);
  const int result = mbedtls_x509_crt_parse(&parsed,
      reinterpret_cast<const unsigned char *>(pem), strlen(pem) + 1);
  const bool valid = result == 0 && parsed.raw.p != nullptr;
  mbedtls_x509_crt_free(&parsed);
  return valid; // Trust, validity dates and hostname are checked during TLS handshake.
}

uint8_t updateAndPredictRisk(AiHistory &n, const Telemetry &p) {
  n.lastInferUs = 0;
  if (!(p.flags & PRODUCT_OK) || !(p.flags & AIR_OK)) return RISK_UNKNOWN;

  const float productTempC = p.productCenti / 100.0f;
  const float boxAirTempC = p.airCenti / 100.0f;
  const float boxRhPct = p.rhCenti / 100.0f;
  const float gasRaw = (float)p.gasRaw;

  // เก็บค่าเฉลี่ย 60 วินาทีแรกเป็น baseline ของ MQ-135 ในกล่องนั้น
  if (n.gasSamples < 60) {
    n.gasSum += gasRaw;
    n.gasSamples++;
    n.gasBaseline = n.gasSum / n.gasSamples;
  }
  const float gasRatio = (n.gasBaseline > 1.0f) ? ((gasRaw - n.gasBaseline) / n.gasBaseline) : 0.0f;

  // อัปเดต Ring Buffer อุณหภูมิย้อนหลัง 30 วินาที
  float oldestTemp = (n.tempHistCount < 30) ? n.tempHistory[0] : n.tempHistory[n.tempHistIdx];
  if (n.tempHistCount == 0) oldestTemp = productTempC;

  n.tempHistory[n.tempHistIdx] = productTempC;
  n.tempHistIdx = (n.tempHistIdx + 1) % 30;
  if (n.tempHistCount < 30) n.tempHistCount++;

  float sumTemp = 0.0f;
  for (uint8_t i = 0; i < n.tempHistCount; ++i) {
    sumTemp += n.tempHistory[i];
  }
  const float tempRollingMean30s = sumTemp / n.tempHistCount;
  const float tempDiff30s = (n.tempHistCount == 30) ? (productTempC - oldestTemp) : 0.0f;

  // เรียงลำดับ Feature 8 ตัวในรูปแบบ int16_t ให้ตรงกับ coldbox_rf_model.h
  int16_t features[8] = {
    (int16_t)roundf(productTempC),
    (int16_t)roundf(boxAirTempC),
    (int16_t)roundf(boxRhPct),
    (int16_t)roundf(gasRatio),
    (int16_t)roundf(tempRollingMean30s),
    (int16_t)roundf(tempDiff30s),
    (int16_t)((p.flags & LID_OPEN) ? 1 : 0),
    (int16_t)(p.lidTotalMs / 1000)
  };

  const int64_t t0 = esp_timer_get_time();
  const int32_t pred = coldbox_rf_predict(features, 8);
  n.lastInferUs = (uint32_t)(esp_timer_get_time() - t0);

  if (pred < 0 || pred > 2) return RISK_UNKNOWN;
  return (uint8_t)pred;
}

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

void readVehicle(uint32_t now) {
  VehicleState next;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  next = vehicle;
  xSemaphoreGive(stateMutex);
  if (!lastDht || now - lastDht >= 2200) {
    lastDht = now;
#if SIMULATED_VEHICLE_SENSORS
    next.tempC = 29.0f;
    next.rh = 65.0f;
    next.dhtOk = true;
#else
    const TempAndHumidity air = vehicleDht.getTempAndHumidity();
    const int dhtStatus = vehicleDht.getStatus();
    next.dhtOk = isfinite(air.temperature) && isfinite(air.humidity) &&
                 air.humidity >= 0 && air.humidity <= 100 &&
                 dhtStatus == DHTesp::ERROR_NONE;
    Serial.printf("[Vehicle DHT] pin=%d raw_temp_c=%.4f raw_rh_pct=%.4f status=%d (%s) valid=%d\n",
                  VEHICLE_DHT_PIN, air.temperature, air.humidity, dhtStatus,
                  vehicleDht.getStatusString(), next.dhtOk);
    next.tempC = next.dhtOk ? air.temperature : NAN;
    next.rh = next.dhtOk ? air.humidity : NAN;
#endif
  }
  if (now - lastMpu >= 200) {
    lastMpu = now;
#if SIMULATED_VEHICLE_SENSORS
    next.mpuOk = true;
#else
    Wire.beginTransmission(0x68);
    Wire.write(0x3B);
    next.mpuOk = Wire.endTransmission(false) == 0 &&
                 Wire.requestFrom((uint8_t)0x68, (uint8_t)6) == 6;
    if (next.mpuOk) {
      const int16_t x = (Wire.read() << 8) | Wire.read();
      const int16_t y = (Wire.read() << 8) | Wire.read();
      const int16_t z = (Wire.read() << 8) | Wire.read();
      const float g = sqrtf((float)x*x + (float)y*y + (float)z*z) / 16384.0f;
      const bool shock = fabsf(g - 1.0f) > 0.8f;
      if (shock && !lastShock) { ++next.shockCount; next.shock = true; }
      lastShock = shock;
    }
#endif
  }
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  next.shock = vehicle.shock || next.shockCount != vehicle.shockCount;
  vehicle = next;
  xSemaphoreGive(stateMutex);
  if (now - lastVehicleLog >= 5000) {
    lastVehicleLog = now;
    Serial.printf("vehicle air=%.2f RH=%.1f Wi-Fi=%d channel=%u\n",
                  next.tempC, next.rh, WiFi.status() == WL_CONNECTED,
                  WiFi.channel());
  }
}

void numberOrNull(char *out, size_t size, bool ok, float value, int decimals) {
  if (ok) snprintf(out, size, "%.*f", decimals, value);
  else snprintf(out, size, "null");
}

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

bool publishVehicle(const PendingVehicle &sample) {
  char temp[24], rh[24], payload[512];
  const auto &copy = sample.reading;
  numberOrNull(temp, sizeof(temp), copy.dhtOk, copy.tempC, 2);
  numberOrNull(rh, sizeof(rh), copy.dhtOk, copy.rh, 1);
  const int len = snprintf(payload, sizeof(payload),
      "{\"ts\":%lld,\"values\":{\"vehicle_seq\":%lu,\"vehicle_temp_c\":%s,\"vehicle_rh_pct\":%s,"
      "\"vehicle_shock\":%s,\"vehicle_shock_count\":%lu,"
      "\"vehicle_dht_ok\":%s,\"vehicle_mpu_ok\":%s}}",
      (long long)sample.unixMs, (unsigned long)sample.seq, temp, rh,
      copy.shock ? "true" : "false", (unsigned long)copy.shockCount,
      copy.dhtOk ? "true" : "false", copy.mpuOk ? "true" : "false");
  return len > 0 && len < (int)sizeof(payload) && publishConfirmed(TB_SELF_TOPIC, payload);
}

bool publishGatewayStatus() {
  size_t backlog = 0, active = 0;
  uint32_t drops = 0, rxDrops = 0;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  backlog = vehiclePending.size(); drops = vehicleDropped;
  for (const auto &n : nodes) if (n.id) ++active;
  xSemaphoreGive(stateMutex);
  portENTER_CRITICAL(&rxStatsLock); rxDrops = rxDropped; portEXIT_CRITICAL(&rxStatsLock);
  char payload[320];
  const int len = snprintf(payload, sizeof(payload),
      "{\"ts\":%lld,\"values\":{\"vehicle_backlog\":%u,\"vehicle_dropped\":%lu,"
      "\"rx_queue_dropped\":%lu,\"registered_nodes\":%u,\"protocol_version\":%u}}",
      (long long)epochAnchor.toUnixMs(esp_timer_get_time() / 1000), (unsigned)backlog,
      (unsigned long)drops, (unsigned long)rxDrops, (unsigned)active, VERSION);
  return len > 0 && len < (int)sizeof(payload) && publishConfirmed(TB_SELF_TOPIC, payload);
}

void cloudTask(void *) {
  uint32_t lastAttempt = 0, lastPublish = 0, lastTimeWarning = 0;
  bool clockStarted = false;
  for (;;) {
    const uint32_t now = millis();
    if (WiFi.status() != WL_CONNECTED) {
      if (now - lastAttempt >= MQTT_RETRY_MS) { lastAttempt = now; WiFi.reconnect(); }
    } else {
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

void radioTask(void *) {
  for (;;) {
    // Queue wait is interruptible by packet arrival; processRadio owns RX draining.
    RxFrame frame;
    if (xQueuePeek(rxQueue, &frame, pdMS_TO_TICKS(10)) == pdTRUE) processRadio();
    checkOffline(millis());
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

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
      sample.reading = vehicle; sample.seq = ++vehicleSeq;
      if (!vehiclePending.push(sample)) ++vehicleDropped;
      else vehicle.shock = false; // Latch is cleared only after entering the replay queue.
      xSemaphoreGive(stateMutex);
    }
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(20));
  }
}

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

void aiTask(void *) {
  // Only this task owns model history; inference never holds stateMutex.
  static AiHistory history[MAX_NODES];
  uint32_t lastStats = millis(), lastDeliveryLog = millis();
  for (;;) {
    AiWork work;
    if (xQueueReceive(aiQueue, &work, pdMS_TO_TICKS(1000)) == pdTRUE) {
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
        Serial.printf("RX node=%u seq=%lu near=%.2f fan=%d rf_risk=%u infer_us=%lu"
            " | Lid=%s | Opened count=%lu | Open total=%lu.%03lus (node since boot)\n",
            p.nodeId, (unsigned long)p.seq, p.productCenti / 100.0f,
            !!(p.flags & FAN_ON), (unsigned)risk, (unsigned long)h.lastInferUs,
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
  stateMutex = xSemaphoreCreateMutex();
  rxQueue = xQueueCreate(32, sizeof(RxFrame));
  aiQueue = xQueueCreate(32, sizeof(AiWork));
  if (!stateMutex || !rxQueue || !aiQueue) { Serial.println("Queue/mutex allocation failed"); return; }
  cloudEvents = xEventGroupCreate();
  if (!cloudEvents) abort();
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
  Wire.begin(MPU_SDA_PIN, MPU_SCL_PIN);
  Wire.beginTransmission(0x68);
  Wire.write(0x6B);
  Wire.write(0);
  Serial.printf("MPU-6050 wake result=%u\n", Wire.endTransmission());
#endif
  Serial.printf("Vehicle sensors: %s; DHT model=%d\n",
      SIMULATED_VEHICLE_SENSORS ? "SIMULATED" : "REAL", (int)VEHICLE_DHT_MODEL);
  if (cloudConfigured) {
    // Hostname is passed to WiFiClientSecure by MQTTClient; SDK verifies SAN/CN.
    // Never replace this with setInsecure() or a plaintext WiFiClient fallback.
    secureClient.setCACert(TB_CA_PEM);
    secureClient.setHandshakeTimeout(20);
    tb.begin(TB_MQTT_HOST, TB_MQTT_PORT, secureClient);
    tb.setOptions(30, true, 5000);
  } else Serial.println("[E5] Cloud disabled; ESP-NOW/local tasks remain active");
  startTaskChecked(radioTask, "NodeDataTask", 4096, 3, &radioHandle, 0);
  startTaskChecked(vehicleTask, "VehicleSensorTask", 4096, 2, &vehicleHandle, 1);
  startTaskChecked(aiTask, "AITask", 8192, 1, &aiHandle, 1);
  startTaskChecked(cloudTask, "CloudTask", 8192, 1, &cloudHandle, 0);
}

void loop() { vTaskDelay(pdMS_TO_TICKS(1000)); }
