#include <assert.h>
#include <stdio.h>
#include <string>
#include "../shared/cloud_security.h"

static int checks = 0;
#define CHECK(expr) do { ++checks; assert(expr); } while (0)
static const char *pem = "-----BEGIN CERTIFICATE-----\nDUMMY\n-----END CERTIFICATE-----\n";
static CloudConfigError check(const char *host="mqtt.local", int port=8883,
    const char *token="unit-test-token", const char *cert=pem) {
  return validateCloudConfig("trial-1", "lab", "", host, port, token, cert);
}
int main() {
  CHECK(check() == CloudConfigError::None); // PEM syntax only, not an X.509 assertion.
  CHECK(safeProjectId("coldbox_test-2"));
  CHECK(!safeProjectId(""));
  CHECK(!safeProjectId("box\"injection"));
  CHECK(!safeProjectId(std::string(33, 'a').c_str()));
  CHECK(safeMqttHost("localhost"));
  CHECK(safeMqttHost("192.168.1.2"));
  for (const char *host : {"", "mqtt.example.com", "https://mqtt.local", "a..b", "a.",
                            ".a", "-bad.local", "bad-.local", "a/b", "a b"})
    CHECK(check(host) == CloudConfigError::Host);
  CHECK(check(std::string(64, 'a').c_str()) == CloudConfigError::Host);
  CHECK(check("mqtt.local", 0) == CloudConfigError::Port);
  CHECK(check("mqtt.local", 65536) == CloudConfigError::Port);
  CHECK(check("mqtt.local", 8884) == CloudConfigError::None); // Custom TLS ports allowed.
  for (const char *token : {"", "PASTE_GATEWAY_DEVICE_TOKEN", "has space", "line\nbreak"})
    CHECK(check("mqtt.local", 8883, token) == CloudConfigError::Token);
  CHECK(check("mqtt.local", 8883, std::string(257, 'x').c_str()) == CloudConfigError::Token);
  CHECK(check("mqtt.local", 8883, "x", "") == CloudConfigError::Certificate);
  CHECK(check("mqtt.local", 8883, "x", "-----BEGIN CERTIFICATE-----") == CloudConfigError::Certificate);
  std::string withKey = std::string(pem) + "PRIVATE KEY";
  CHECK(check("mqtt.local", 8883, "x", withKey.c_str()) == CloudConfigError::Certificate);
  CHECK(validateCloudConfig("box", "YOUR_2_4_GHZ_WIFI", "", "mqtt.local", 8883, "x", pem)
        == CloudConfigError::Wifi);
  CHECK(validateCloudConfig("box", "lab", "YOUR_WIFI_PASSWORD", "mqtt.local", 8883, "x", pem)
        == CloudConfigError::Wifi);
  CHECK(!cloudTimeReady(false, 1800000000000LL)); // An old valid wall clock alone is insufficient.
  CHECK(!cloudTimeReady(true, 0));
  CHECK(cloudTimeReady(true, 1700000000000LL));
  CHECK(std::string(cloudConfigReason(CloudConfigError::Token)).find("unit-test-token") == std::string::npos);
  printf("Cloud configuration/time policy: %d checks passed\n", checks);
}
