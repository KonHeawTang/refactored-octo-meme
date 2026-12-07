#pragma once
#include <stdint.h>
#include <string.h>

// [E5 Security] Cloud configuration checks: placeholders, host syntax, token format and PEM sanity (private keys are rejected).
enum class CloudConfigError { None, Project, Wifi, Host, Port, Token, Certificate };

inline bool safeProjectId(const char *value) {
  if (!value || !*value || strlen(value) > 32) return false;
  for (const char *p = value; *p; ++p)
    if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
          (*p >= '0' && *p <= '9') || *p == '-' || *p == '_')) return false;
  return true;
}

inline bool safeMqttHost(const char *host) {
  if (!host || !*host || strlen(host) > 253 || strcmp(host, "mqtt.example.com") == 0) return false;
  unsigned label = 0;
  char previous = '.';
  for (const char *p = host; *p; ++p) {
    if (*p == '.') {
      if (!label || previous == '-') return false;
      label = 0;
    } else {
      const bool alnum = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                         (*p >= '0' && *p <= '9');
      if ((!alnum && *p != '-') || (!label && *p == '-') || ++label > 63) return false;
    }
    previous = *p;
  }
  return label > 0 && previous != '-';
}

inline CloudConfigError validateCloudConfig(const char *project, const char *ssid,
    const char *password, const char *host, int port, const char *token, const char *pem) {
  if (!safeProjectId(project)) return CloudConfigError::Project;
  if (!ssid || !*ssid || strlen(ssid) > 32 || strcmp(ssid, "YOUR_2_4_GHZ_WIFI") == 0 ||
      !password || strlen(password) > 64 || strcmp(password, "YOUR_WIFI_PASSWORD") == 0)
    return CloudConfigError::Wifi;
  if (!safeMqttHost(host)) return CloudConfigError::Host;
  if (port < 1 || port > 65535) return CloudConfigError::Port;
  if (!token || !*token || strlen(token) > 256 || strcmp(token, "PASTE_GATEWAY_DEVICE_TOKEN") == 0)
    return CloudConfigError::Token;
  for (const char *p = token; *p; ++p)
    if ((unsigned char)*p <= 32 || (unsigned char)*p >= 127) return CloudConfigError::Token;
  if (!pem || !strstr(pem, "-----BEGIN CERTIFICATE-----") ||
      !strstr(pem, "-----END CERTIFICATE-----") || strstr(pem, "PASTE_PUBLIC_") ||
      strstr(pem, "PRIVATE KEY")) return CloudConfigError::Certificate;
  return CloudConfigError::None; // Actual X.509 parsing and peer verification are separate.
}

inline const char *cloudConfigReason(CloudConfigError error) {
  switch (error) {
    case CloudConfigError::None: return "ready";
    case CloudConfigError::Project: return "PROJECT_ID must be 1..32 letters/digits/_/-";
    case CloudConfigError::Wifi: return "Wi-Fi configuration is missing or invalid";
    case CloudConfigError::Host: return "MQTT hostname is missing, invalid or a placeholder";
    case CloudConfigError::Port: return "MQTT port must be 1..65535 (TLS endpoint)";
    case CloudConfigError::Token: return "MQTT access token is missing or invalid";
    default: return "CA certificate PEM is missing or invalid; never supply a private key";
  }
}

// [E5 Security] TLS is allowed only after SNTP confirmation and a plausible Unix time.
inline bool cloudTimeReady(bool sntpConfirmed, int64_t epochMs) {
  return sntpConfirmed && epochMs >= 1700000000000LL;
}
