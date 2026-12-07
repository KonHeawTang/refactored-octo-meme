#pragma once
// [E5 Security] Template with placeholders only; the cloud stays disabled until real values are set in the git-ignored config.h.
// Copy to config.h. Do not commit credentials or private keys.
#define PROJECT_ID "coldbox-test"
#define PROJECT_TAG 0xC01DBA5Eu
#define WIFI_SSID "YOUR_2_4_GHZ_WIFI"
#define WIFI_PASSWORD "YOUR_WIFI_PASSWORD"
#define ESPNOW_CHANNEL 6
#define TB_MQTT_HOST "mqtt.example.com"
#define TB_MQTT_PORT 8883
#define TB_ACCESS_TOKEN "PASTE_GATEWAY_DEVICE_TOKEN"
static const char TB_CA_PEM[] = R"TBPEM(
-----BEGIN CERTIFICATE-----
PASTE_PUBLIC_CA_OR_SELF_SIGNED_CERT
-----END CERTIFICATE-----
)TBPEM";

#define SIMULATED_VEHICLE_SENSORS 1
#define VEHICLE_DHT_PIN 5
#define MPU_SDA_PIN 8
#define MPU_SCL_PIN 9

#define VEHICLE_DHT_MODEL DHTesp::DHT11
