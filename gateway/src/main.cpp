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
#include "protocol.h"
#include "rtos_tasks.h"
#ifndef VEHICLE_DHT_MODEL
#define VEHICLE_DHT_MODEL DHTesp::DHT11
#endif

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

struct RxFrame { uint8_t mac[6]; Telemetry p; };
constexpr uint8_t RISK_UNKNOWN = 255;
struct PendingSample {
  Telemetry reading = {};
  uint8_t risk = RISK_UNKNOWN;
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
  PendingSample pending[CLOUD_QUEUE_CAPACITY] = {};
  uint8_t pendingHead = 0;
  uint8_t pendingCount = 0;
  uint32_t cloudDrops = 0;
  uint32_t receivedMs = 0;
  uint32_t version = 0;
  uint32_t publishedVersion = 0;
  bool online = false;
  bool announced = false;

  uint8_t currentRisk = RISK_UNKNOWN;
  uint32_t lastInferUs = 0;
  uint32_t aiDropped = 0;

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
  uint8_t risk = RISK_UNKNOWN;
};
struct VehicleState {
  float tempC = NAN, rh = NAN;
  uint32_t shockCount = 0;
  bool dhtOk = false, mpuOk = false, shock = false;
};

NodeState nodes[MAX_NODES];
VehicleState vehicle;
QueueHandle_t rxQueue = nullptr, aiQueue = nullptr;
TaskHandle_t radioHandle = nullptr, vehicleHandle = nullptr;
TaskHandle_t aiHandle = nullptr, cloudHandle = nullptr;
SemaphoreHandle_t stateMutex = nullptr;
WiFiClientSecure secureClient;
PubSubClient tb(secureClient);
DHTesp vehicleDht;
uint32_t lastDht = 0, lastMpu = 0, lastVehicleLog = 0;
bool lastShock = false;
bool cloudConfigured = false;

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
    const bool duplicate = n->last.bootId == f.p.bootId &&
                           f.p.seq <= n->last.seq;
    AiWork work = {};
    if (!duplicate) {
      n->last = f.p;
      n->currentRisk = RISK_UNKNOWN;
      work.slot = (uint8_t)(n - nodes);
      work.reading = f.p;
      if (n->pendingCount == CLOUD_QUEUE_CAPACITY) {
        n->pendingHead = (n->pendingHead + 1) % CLOUD_QUEUE_CAPACITY;
        --n->pendingCount;
        ++n->cloudDrops;
      }
      PendingSample pending;
      pending.reading = f.p;
      n->pending[(n->pendingHead + n->pendingCount) % CLOUD_QUEUE_CAPACITY] = pending;
      ++n->pendingCount;
      n->receivedMs = millis();
      n->online = true;
      ++n->version;
    } else if (f.p.seq == n->last.seq) {
      n->receivedMs = millis();
    }
    xSemaphoreGive(stateMutex);
    sendAck(f.mac, f.p);
    // ACK is sent first; a busy AI task cannot delay retransmission handling.
    if (!duplicate && xQueueSend(aiQueue, &work, 0) != pdTRUE) {
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      ++nodes[work.slot].aiDropped;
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
      ++n.version;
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

bool publishNode(const PublishWork &n) {
  char name[64], connectPayload[100], payload[640];
  snprintf(name, sizeof(name), "coldbox-%s-node-%u", PROJECT_ID, n.id);
  if (!n.announced) {
    snprintf(connectPayload, sizeof(connectPayload), "{\"device\":\"%s\"}", name);
    if (!tb.publish(TB_CONNECT_TOPIC, connectPayload)) return false;
  }
  char near[24], air[24], rh[24], risk[12];
  if (n.risk <= 2) snprintf(risk, sizeof(risk), "%u", n.risk);
  else snprintf(risk, sizeof(risk), "null");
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
    "\"sample_uptime_ms\":%lu,\"sensor_ok\":%s,\"risk\":%s,"
    "\"risk_source\":\"%s\",\"fan_on\":%s,\"online\":%s,"
    "\"cloud_backlog\":%u,\"cloud_dropped\":%lu}]}",
    name, (unsigned long)p.seq, near, air, rh, p.gasRaw,
    p.flags & LID_OPEN ? "true" : "false", (unsigned long)p.lidCount,
    (unsigned long)p.lidTotalMs, (unsigned long)p.uptimeMs,
    (p.flags & (PRODUCT_OK | AIR_OK)) == (PRODUCT_OK | AIR_OK) ? "true" : "false",
    risk, n.risk <= 2 ? "rf_mcu" : "rf_unavailable", p.flags & FAN_ON ? "true" : "false",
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
  char temp[24], rh[24], payload[240];
  numberOrNull(temp, sizeof(temp), copy.dhtOk, copy.tempC, 2);
  numberOrNull(rh, sizeof(rh), copy.dhtOk, copy.rh, 1);
  snprintf(payload, sizeof(payload),
    "{\"vehicle_temp_c\":%s,\"vehicle_rh_pct\":%s,"
    "\"vehicle_shock\":%s,\"vehicle_shock_count\":%lu,"
    "\"vehicle_dht_ok\":%s,\"vehicle_mpu_ok\":%s}",
    temp, rh, copy.shock ? "true" : "false", (unsigned long)copy.shockCount,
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
                work.fromQueue = n.pendingCount > 0;
                work.reading = work.fromQueue ? n.pending[n.pendingHead].reading : n.last;
                work.risk = work.fromQueue ? n.pending[n.pendingHead].risk : n.currentRisk;
              }
              xSemaphoreGive(stateMutex);
              if (!work.id) break;
              if (!publishNode(work)) break;
              xSemaphoreTake(stateMutex, portMAX_DELAY);
              NodeState &current = nodes[i];
              if (current.id == work.id) {
                current.announced = true;
                if (work.fromQueue && current.pendingCount) {
                  const Telemetry &front = current.pending[current.pendingHead].reading;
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
  for (;;) {
    readVehicle(millis());
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(20));
  }
}

void aiTask(void *) {
  // Only this task owns model history; inference never holds stateMutex.
  static AiHistory history[MAX_NODES];
  uint32_t lastStats = millis();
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
      for (uint8_t i = 0; i < n.pendingCount; ++i) {
        PendingSample &entry = n.pending[(n.pendingHead + i) % CLOUD_QUEUE_CAPACITY];
        if (entry.reading.bootId == work.reading.bootId && entry.reading.seq == work.reading.seq)
          entry.risk = risk;
      }
      if (n.last.bootId == work.reading.bootId && n.last.seq == work.reading.seq) {
        n.currentRisk = risk;
        n.lastInferUs = h.lastInferUs;
        ++n.version;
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
  stateMutex = xSemaphoreCreateMutex();
  rxQueue = xQueueCreate(32, sizeof(RxFrame));
  aiQueue = xQueueCreate(32, sizeof(AiWork));
  if (!stateMutex || !rxQueue || !aiQueue) { Serial.println("Queue/mutex allocation failed"); return; }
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
    secureClient.setCACert(TB_CA_PEM);
    secureClient.setHandshakeTimeout(20);
    tb.setServer(TB_MQTT_HOST, TB_MQTT_PORT);
    tb.setBufferSize(1024);
    tb.setKeepAlive(30);
    tb.setSocketTimeout(5);
  } else Serial.println("ThingsBoard disabled until config.h is filled");
  startTaskChecked(radioTask, "NodeDataTask", 4096, 3, &radioHandle, 0);
  startTaskChecked(vehicleTask, "VehicleSensorTask", 4096, 2, &vehicleHandle, 1);
  startTaskChecked(aiTask, "AITask", 8192, 1, &aiHandle, 1);
  startTaskChecked(cloudTask, "CloudTask", 8192, 1, &cloudHandle, 0);
}

void loop() { vTaskDelay(pdMS_TO_TICKS(1000)); }
