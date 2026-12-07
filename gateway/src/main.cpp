#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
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
#include "../include/gateway_shock_model.h"
#include "protocol.h"

using namespace ColdBox;
static_assert(ESPNOW_CHANNEL >= 1 && ESPNOW_CHANNEL <= 13, "Invalid channel");
constexpr size_t MAX_NODES = 16;
constexpr size_t CLOUD_QUEUE_CAPACITY = 32;
constexpr uint32_t NODE_OFFLINE_MS = 5000;
constexpr uint32_t MQTT_RETRY_MS = 5000;
constexpr uint32_t CLOUD_PERIOD_MS = 1000;
constexpr char TB_CONNECT_TOPIC[] = "v1/gateway/connect";
constexpr char TB_TELEMETRY_TOPIC[] = "v1/gateway/telemetry";
constexpr char TB_SELF_TOPIC[] = "v1/devices/me/telemetry";

constexpr size_t SHOCK_WIN_SIZE = 25;
constexpr size_t SHOCK_STRIDE = 10;

struct RxFrame { uint8_t mac[6]; Telemetry p; };
struct NodeState {
  uint16_t id = 0;
  uint8_t mac[6] = {};
  Telemetry last = {};
  Telemetry pending[CLOUD_QUEUE_CAPACITY] = {};
  uint8_t pendingHead = 0;
  uint8_t pendingCount = 0;
  uint32_t cloudDrops = 0;
  uint32_t receivedMs = 0;
  uint32_t version = 0;
  uint32_t publishedVersion = 0;
  bool online = false;
  bool announced = false;

  float tempHistory[30] = {};
  uint8_t tempHistCount = 0;
  uint8_t tempHistIdx = 0;
  float gasSum = 0.0f;
  uint8_t gasSamples = 0;
  float gasBaseline = 0.0f;
  uint8_t currentRisk = 0;
  uint32_t lastInferUs = 0;
};
struct PublishWork {
  uint16_t id = 0;
  Telemetry reading = {};
  uint32_t version = 0;
  bool online = false;
  bool announced = false;
  bool fromQueue = false;
  uint8_t backlog = 0;
  uint32_t cloudDrops = 0;
  uint8_t risk = 0;
};
struct VehicleState {
  float tempC = NAN, rh = NAN;
  float peakG = 1.0f;
  uint32_t shockCount = 0;
  uint32_t lastShockInferUs = 0;
  uint8_t motionClass = 0; // 0: นิ่ง, 1: เคลื่อนไหวปกติ, 2: กระแทกแรง (Shock)
  bool dhtOk = false, mpuOk = false, shock = false;
};

// Ring Buffer : MPU-6050 50 Hz
struct ShockBuffer {
  float normBuf[SHOCK_WIN_SIZE] = {};
  float dynBuf[SHOCK_WIN_SIZE] = {};
  float jerkBuf[SHOCK_WIN_SIZE] = {};
  float gyroMagBuf[SHOCK_WIN_SIZE] = {};
  size_t count = 0;
  size_t writeIdx = 0;
  size_t strideCounter = 0;
  float prevNorm = 1.0f;
  bool inShockEvent = false;
};

NodeState nodes[MAX_NODES];
VehicleState vehicle;
ShockBuffer shockBuf;
QueueHandle_t rxQueue = nullptr;
SemaphoreHandle_t stateMutex = nullptr;
WiFiClientSecure secureClient;
PubSubClient tb(secureClient);
DHTesp vehicleDht;
uint32_t lastDht = 0, lastMpu = 0, lastVehicleLog = 0;
bool cloudConfigured = false;
bool mpuInitialized = false;

// model 1 : node (ColdBox RF - 8 float features)
uint8_t updateAndPredictRisk(NodeState &n, const Telemetry &p) {
  if (!(p.flags & PRODUCT_OK) || !(p.flags & AIR_OK)) {
    return 1;
  }

  const float productTempC = p.productCenti / 100.0f;
  const float boxAirTempC = p.airCenti / 100.0f;
  const float boxRhPct = p.rhCenti / 100.0f;
  const float gasRaw = (float)p.gasRaw;

  if (n.gasSamples < 60) {
    n.gasSum += gasRaw;
    n.gasSamples++;
    n.gasBaseline = n.gasSum / n.gasSamples;
  }
  const float gasRatio = (n.gasBaseline > 1.0f) ? ((gasRaw - n.gasBaseline) / n.gasBaseline) : 0.0f;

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

  float features[8] = {
    productTempC,
    boxAirTempC,
    boxRhPct,
    gasRatio,
    tempRollingMean30s,
    tempDiff30s,
    (p.flags & LID_OPEN) ? 1.0f : 0.0f,
    p.lidTotalMs / 1000.0f
  };

  const int64_t t0 = esp_timer_get_time();
  const int32_t pred = coldbox_rf_predict(features, 8);
  n.lastInferUs = (uint32_t)(esp_timer_get_time() - t0);

  if (pred < 0) return 0;
  if (pred > 2) return 2;
  return (uint8_t)pred;
}

// model2 : Gateway (MPU-6050 50Hz - 7 float features)
bool initGatewayMpu() {
  Wire.beginTransmission(0x68);
  Wire.write(0x75);
  if (Wire.endTransmission(false) != 0 || Wire.requestFrom((uint8_t)0x68, (uint8_t)1) != 1) return false;
  const uint8_t who = Wire.read();
  if ((who & 0x7e) != 0x68) return false;

  Wire.beginTransmission(0x68);
  Wire.write(0x6B);
  Wire.write(0);
  if (Wire.endTransmission() != 0) return false;

  const uint8_t regs[] = {0x1A, 0x19, 0x1B, 0x1C};
  const uint8_t vals[] = {3, 4, 0x08, 0x10};
  for (int i = 0; i < 4; ++i) {
    Wire.beginTransmission(0x68);
    Wire.write(regs[i]);
    Wire.write(vals[i]);
    if (Wire.endTransmission() != 0) return false;
  }
  return true;
}

void pushMpuSampleAndPredict(float norm, float gyroMag, VehicleState &next) {
  const float dyn = fabsf(norm - 1.0f);
  const float jerk = (shockBuf.count == 0) ? 0.0f : fabsf(norm - shockBuf.prevNorm);
  shockBuf.prevNorm = norm;

  shockBuf.normBuf[shockBuf.writeIdx] = norm;
  shockBuf.dynBuf[shockBuf.writeIdx] = dyn;
  shockBuf.jerkBuf[shockBuf.writeIdx] = jerk;
  shockBuf.gyroMagBuf[shockBuf.writeIdx] = gyroMag;

  shockBuf.writeIdx = (shockBuf.writeIdx + 1) % SHOCK_WIN_SIZE;
  if (shockBuf.count < SHOCK_WIN_SIZE) shockBuf.count++;
  shockBuf.strideCounter++;

  if (shockBuf.count < SHOCK_WIN_SIZE || shockBuf.strideCounter < SHOCK_STRIDE) return;
  shockBuf.strideCounter = 0;

  float sumNorm = 0.0f, maxNorm = -1e9f, minNorm = 1e9f;
  float maxDyn = 0.0f, maxJerk = 0.0f, sumGyroSq = 0.0f;

  for (size_t i = 0; i < SHOCK_WIN_SIZE; ++i) {
    const float v = shockBuf.normBuf[i];
    sumNorm += v;
    if (v > maxNorm) maxNorm = v;
    if (v < minNorm) minNorm = v;
    if (shockBuf.dynBuf[i] > maxDyn) maxDyn = shockBuf.dynBuf[i];
    if (shockBuf.jerkBuf[i] > maxJerk) maxJerk = shockBuf.jerkBuf[i];
    sumGyroSq += shockBuf.gyroMagBuf[i] * shockBuf.gyroMagBuf[i];
  }

  const float normMean = sumNorm / SHOCK_WIN_SIZE;
  float varNorm = 0.0f;
  for (size_t i = 0; i < SHOCK_WIN_SIZE; ++i) {
    const float d = shockBuf.normBuf[i] - normMean;
    varNorm += d * d;
  }
  const float normStd = sqrtf(varNorm / SHOCK_WIN_SIZE);
  const float gyroRms = sqrtf(sumGyroSq / SHOCK_WIN_SIZE);

  float features[7] = {
    normMean,
    normStd,
    maxNorm,
    minNorm,
    maxDyn,
    maxJerk,
    gyroRms
  };

  const int64_t t0 = esp_timer_get_time();
  int32_t pred = gateway_shock_predict(features, 7);
  next.lastShockInferUs = (uint32_t)(esp_timer_get_time() - t0);

  if (pred < 0) pred = 0;
  if (pred > 2) pred = 2;
  next.motionClass = (uint8_t)pred;
  next.peakG = maxNorm;

  const bool isShock = (pred == 2);
  if (isShock && !shockBuf.inShockEvent) {
    ++next.shockCount;
    next.shock = true;
    Serial.printf("[SHOCK EVENT] count=%lu peak_g=%.2f infer_us=%lu\n",
                  (unsigned long)next.shockCount, next.peakG,
                  (unsigned long)next.lastShockInferUs);
  }
  shockBuf.inShockEvent = isShock;
}

void onReceive(const uint8_t *mac, const uint8_t *data, int len) {
  if (!rxQueue || len != sizeof(Telemetry)) return;
  RxFrame f;
  memcpy(f.mac, mac, 6);
  memcpy(&f.p, data, sizeof(f.p));
  xQueueSend(rxQueue, &f, 0);
}

bool validSample(const Telemetry &p) {
  if (p.magic != DATA_MAGIC || p.version != VERSION ||
      p.projectTag != PROJECT_TAG || !p.nodeId || !p.seq || !valid(p) ||
      p.gasRaw > 4095 || p.rhCenti > 10000 ||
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

void sendAck(const uint8_t *mac, const Telemetry &p) {
  if (!esp_now_is_peer_exist(mac)) {
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, mac, 6);
    peer.channel = 0;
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
        Serial.printf("Discovered node=%u MAC=%02X:%02X:%02X:%02X:%02X:%02X\n",
                      n->id, f.mac[0], f.mac[1], f.mac[2], f.mac[3],
                      f.mac[4], f.mac[5]);
      }
    }
    if (!n) {
      xSemaphoreGive(stateMutex);
      Serial.println("Node registry full");
      continue;
    }
    const bool duplicate = n->last.bootId == f.p.bootId &&
                           f.p.seq <= n->last.seq;
    uint8_t latestRisk = n->currentRisk;
    uint32_t latestInferUs = n->lastInferUs;
    if (!duplicate) {
      if (n->last.bootId != f.p.bootId) {
        n->tempHistCount = 0;
        n->tempHistIdx = 0;
        n->gasSum = 0.0f;
        n->gasSamples = 0;
        n->gasBaseline = 0.0f;
      }
      n->last = f.p;
      n->currentRisk = updateAndPredictRisk(*n, f.p);
      latestRisk = n->currentRisk;
      latestInferUs = n->lastInferUs;

      if (n->pendingCount == CLOUD_QUEUE_CAPACITY) {
        n->pendingHead = (n->pendingHead + 1) % CLOUD_QUEUE_CAPACITY;
        --n->pendingCount;
        ++n->cloudDrops;
        if (n->cloudDrops == 1 || n->cloudDrops % 16 == 0)
          Serial.printf("Cloud queue full node=%u dropped=%lu\n", n->id,
                        (unsigned long)n->cloudDrops);
      }
      n->pending[(n->pendingHead + n->pendingCount) % CLOUD_QUEUE_CAPACITY] = f.p;
      ++n->pendingCount;
      n->receivedMs = millis();
      n->online = true;
      ++n->version;
    } else if (f.p.seq == n->last.seq) {
      n->receivedMs = millis();
    }
    xSemaphoreGive(stateMutex);
    sendAck(f.mac, f.p);
    if (!duplicate && f.p.seq % 8 == 1)
      Serial.printf("RX node=%u seq=%lu near=%.2f fan=%d rf_risk=%u infer_us=%lu\n",
                    f.p.nodeId, (unsigned long)f.p.seq,
                    f.p.productCenti / 100.0f, !!(f.p.flags & FAN_ON),
                    latestRisk, (unsigned long)latestInferUs);
  }
}

void checkOffline(uint32_t now) {
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  for (auto &n : nodes) {
    if (n.id && n.online && now - n.receivedMs > NODE_OFFLINE_MS) {
      n.online = false;
      ++n.version;
      Serial.printf("node=%u offline\n", n.id);
    }
  }
  xSemaphoreGive(stateMutex);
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
    next.tempC = next.dhtOk ? air.temperature : NAN;
    next.rh = next.dhtOk ? air.humidity : NAN;
#endif
  }

  if (now - lastMpu >= 20) {
    lastMpu = now;
#if SIMULATED_VEHICLE_SENSORS
    next.mpuOk = true;
    pushMpuSampleAndPredict(1.0f, 0.0f, next);
#else
    if (!mpuInitialized) mpuInitialized = initGatewayMpu();
    Wire.beginTransmission(0x68);
    Wire.write(0x3B);
    next.mpuOk = mpuInitialized &&
                 Wire.endTransmission(false) == 0 &&
                 Wire.requestFrom((uint8_t)0x68, (uint8_t)14) == 14;
    if (next.mpuOk) {
      int16_t raw[7];
      for (int i = 0; i < 7; ++i) {
        const uint8_t hi = Wire.read(), lo = Wire.read();
        raw[i] = (int16_t)((hi << 8) | lo);
      }
      // ±8g -> 4096 LSB/g | ±500 dps -> 65.5 LSB/dps
      const float ax = raw[0] / 4096.0f;
      const float ay = raw[1] / 4096.0f;
      const float az = raw[2] / 4096.0f;
      const float norm = sqrtf(ax * ax + ay * ay + az * az);

      const float gx = raw[4] / 65.5f;
      const float gy = raw[5] / 65.5f;
      const float gz = raw[6] / 65.5f;
      const float gyroMag = sqrtf(gx * gx + gy * gy + gz * gz);

      pushMpuSampleAndPredict(norm, gyroMag, next);
    } else {
      mpuInitialized = false;
    }
#endif
  }

  xSemaphoreTake(stateMutex, portMAX_DELAY);
  vehicle = next;
  xSemaphoreGive(stateMutex);

  if (now - lastVehicleLog >= 5000) {
    lastVehicleLog = now;
    Serial.printf("vehicle air=%.2f RH=%.1f motion=%u peak_g=%.2f shock_cnt=%lu\n",
                  next.tempC, next.rh, next.motionClass, next.peakG,
                  (unsigned long)next.shockCount);
  }
}

void numberOrNull(char *out, size_t size, bool ok, float value, int decimals) {
  if (ok) snprintf(out, size, "%.*f", decimals, value);
  else snprintf(out, size, "null");
}

bool publishNode(const PublishWork &n) {
  char name[64], connectPayload[100], payload[640];
  snprintf(name, sizeof(name), "coldbox-%s-node-%u", PROJECT_ID, n.id);
  if (!n.announced) {
    snprintf(connectPayload, sizeof(connectPayload), "{\"device\":\"%s\"}", name);
    if (!tb.publish(TB_CONNECT_TOPIC, connectPayload)) return false;
  }
  char near[24], air[24], rh[24];
  const Telemetry &p = n.reading;
  numberOrNull(near, sizeof(near), p.flags & PRODUCT_OK,
               p.productCenti / 100.0f, 2);
  numberOrNull(air, sizeof(air), p.flags & AIR_OK,
               p.airCenti / 100.0f, 2);
  numberOrNull(rh, sizeof(rh), p.flags & AIR_OK,
               p.rhCenti / 100.0f, 1);
  const int length = snprintf(payload, sizeof(payload),
    "{\"%s\":[{\"seq\":%lu,\"product_near_temp_c\":%s,"
    "\"box_air_temp_c\":%s,\"box_rh_pct\":%s,\"gas_raw\":%u,"
    "\"lid_open\":%s,\"lid_open_count\":%lu,\"lid_open_total_ms\":%lu,"
    "\"sample_uptime_ms\":%lu,\"sensor_ok\":%s,\"risk\":%u,"
    "\"risk_source\":\"rf_mcu\",\"fan_on\":%s,\"online\":%s,"
    "\"cloud_backlog\":%u,\"cloud_dropped\":%lu}]}",
    name, (unsigned long)p.seq, near, air, rh, p.gasRaw,
    p.flags & LID_OPEN ? "true" : "false", (unsigned long)p.lidCount,
    (unsigned long)p.lidTotalMs, (unsigned long)p.uptimeMs,
    (p.flags & (PRODUCT_OK | AIR_OK)) == (PRODUCT_OK | AIR_OK) ? "true" : "false",
    n.risk, p.flags & FAN_ON ? "true" : "false",
    n.online ? "true" : "false", n.backlog,
    (unsigned long)n.cloudDrops);
  if (length <= 0 || length >= (int)sizeof(payload)) return false;
  return tb.publish(TB_TELEMETRY_TOPIC, payload);
}

void publishVehicle() {
  VehicleState copy;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  copy = vehicle;
  xSemaphoreGive(stateMutex);
  char temp[24], rh[24], payload[320];
  numberOrNull(temp, sizeof(temp), copy.dhtOk, copy.tempC, 2);
  numberOrNull(rh, sizeof(rh), copy.dhtOk, copy.rh, 1);
  snprintf(payload, sizeof(payload),
    "{\"vehicle_temp_c\":%s,\"vehicle_rh_pct\":%s,"
    "\"vehicle_shock\":%s,\"vehicle_shock_count\":%lu,"
    "\"vehicle_motion_class\":%u,\"vehicle_peak_g\":%.3f,"
    "\"vehicle_shock_source\":\"rf_mcu\","
    "\"vehicle_dht_ok\":%s,\"vehicle_mpu_ok\":%s}",
    temp, rh, copy.shock ? "true" : "false", (unsigned long)copy.shockCount,
    copy.motionClass, copy.peakG,
    copy.dhtOk ? "true" : "false", copy.mpuOk ? "true" : "false");
  if (tb.publish(TB_SELF_TOPIC, payload) && copy.shock) {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    if (vehicle.shockCount == copy.shockCount) vehicle.shock = false;
    xSemaphoreGive(stateMutex);
  }
}

void cloudTask(void *) {
  uint32_t lastAttempt = 0, lastPublish = 0, lastVehiclePublish = 0;
  uint32_t lastChannelWarning = 0;
  bool clockStarted = false;
  for (;;) {
    const uint32_t now = millis();
    if (WiFi.status() != WL_CONNECTED) {
      if (now - lastAttempt >= MQTT_RETRY_MS) {
        lastAttempt = now;
        WiFi.reconnect();
      }
    } else {
      if (!clockStarted) {
        configTime(0, 0, "pool.ntp.org", "time.google.com");
        clockStarted = true;
      }
      if (WiFi.channel() != ESPNOW_CHANNEL &&
          now - lastChannelWarning >= MQTT_RETRY_MS) {
        lastChannelWarning = now;
        Serial.printf("Wi-Fi channel=%u, Node expects %u; fix AP channel\n",
                      WiFi.channel(), ESPNOW_CHANNEL);
      }
      if (cloudConfigured && !tb.connected() &&
          time(nullptr) > 1700000000 &&
          now - lastAttempt >= MQTT_RETRY_MS) {
        lastAttempt = now;
        char clientId[40];
        snprintf(clientId, sizeof(clientId), "cb-gw-%08lx", (unsigned long)esp_random());
        if (tb.connect(clientId, TB_ACCESS_TOKEN, nullptr)) {
          Serial.println("TB connected");
          xSemaphoreTake(stateMutex, portMAX_DELAY);
          for (auto &n : nodes) n.announced = false;
          xSemaphoreGive(stateMutex);
        } else {
          char error[100] = {};
          const int code = secureClient.lastError(error, sizeof(error));
          Serial.printf("TB MQTT state=%d TLS code=%d %s\n", tb.state(), code, error);
        }
      }
      if (tb.connected()) {
        tb.loop();
        if (now - lastPublish >= CLOUD_PERIOD_MS) {
          lastPublish = now;
          for (size_t i = 0; i < MAX_NODES && tb.connected(); ++i) {
            for (uint8_t burst = 0; burst < 2 && tb.connected(); ++burst) {
              PublishWork work;
              xSemaphoreTake(stateMutex, portMAX_DELAY);
              NodeState &n = nodes[i];
              if (n.id && (n.pendingCount || !n.announced ||
                           n.version != n.publishedVersion)) {
                work.id = n.id;
                work.version = n.version;
                work.online = n.online;
                work.announced = n.announced;
                work.backlog = n.pendingCount;
                work.cloudDrops = n.cloudDrops;
                work.risk = n.currentRisk;
                work.fromQueue = n.pendingCount > 0;
                work.reading = work.fromQueue ? n.pending[n.pendingHead] : n.last;
              }
              xSemaphoreGive(stateMutex);
              if (!work.id) break;
              if (!publishNode(work)) break;
              xSemaphoreTake(stateMutex, portMAX_DELAY);
              NodeState ¤t = nodes[i];
              if (current.id == work.id) {
                current.announced = true;
                if (work.fromQueue && current.pendingCount) {
                  const Telemetry &front = current.pending[current.pendingHead];
                  if (front.bootId == work.reading.bootId &&
                      front.seq == work.reading.seq) {
                    current.pendingHead = (current.pendingHead + 1) % CLOUD_QUEUE_CAPACITY;
                    --current.pendingCount;
                  }
                }
                if (!current.pendingCount && current.version == work.version)
                  current.publishedVersion = work.version;
              }
              xSemaphoreGive(stateMutex);
              Serial.printf("TB telemetry node=%u seq=%lu backlog=%u\n",
                            work.id, (unsigned long)work.reading.seq,
                            work.backlog);
            }
          }
        }
        if (now - lastVehiclePublish >= 1000) {
          lastVehiclePublish = now;
          publishVehicle();
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(25));
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  stateMutex = xSemaphoreCreateMutex();
  rxQueue = xQueueCreate(32, sizeof(RxFrame));
  if (!stateMutex || !rxQueue) { Serial.println("Queue/mutex allocation failed"); return; }
  cloudConfigured = strcmp(WIFI_SSID, "YOUR_2_4_GHZ_WIFI") != 0 &&
                    strcmp(TB_ACCESS_TOKEN, "PASTE_GATEWAY_DEVICE_TOKEN") != 0 &&
                    strstr(TB_CA_PEM, "-----BEGIN CERTIFICATE-----") &&
                    !strstr(TB_CA_PEM, "PASTE_PUBLIC_");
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
  vehicleDht.setup(VEHICLE_DHT_PIN, DHTesp::DHT22);
  Wire.begin(MPU_SDA_PIN, MPU_SCL_PIN, 400000);
  mpuInitialized = initGatewayMpu();
  Serial.printf("MPU-6050 50Hz +-8g init=%d\n", mpuInitialized);
#endif
  if (cloudConfigured) {
    secureClient.setCACert(TB_CA_PEM);
    secureClient.setHandshakeTimeout(20);
    tb.setServer(TB_MQTT_HOST, TB_MQTT_PORT);
    tb.setBufferSize(1024);
    tb.setKeepAlive(30);
    tb.setSocketTimeout(5);
  } else Serial.println("ThingsBoard disabled until config.h is filled");
  xTaskCreatePinnedToCore(cloudTask, "CloudTask", 8192, nullptr, 1, nullptr, 0);
}

void loop() {
  if (!rxQueue) { delay(1000); return; }
  processRadio();
  const uint32_t now = millis();
  checkOffline(now);
  readVehicle(now);
  delay(2);
}