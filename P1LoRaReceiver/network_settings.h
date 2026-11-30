#pragma once

#include <stddef.h>
#include <stdint.h>

static const uint8_t NETWORK_SETTINGS_VERSION = 1;

struct NetworkSettings {
  uint8_t version;
  char wifiSsid[33];
  char wifiPassword[65];
  char mqttHost[254];
  uint16_t mqttPort;
  char mqttUser[129];
  char mqttPassword[129];
  char adminPassword[64];
};

static inline size_t boundedStringLength(const char *value, size_t capacity) {
  for (size_t i = 0; i < capacity; i++) {
    if (value[i] == '\0') return i;
  }
  return capacity;
}

static inline bool validNetworkSettings(const NetworkSettings &settings) {
  if (settings.version != NETWORK_SETTINGS_VERSION || settings.mqttPort == 0) return false;
  const size_t ssidLength = boundedStringLength(settings.wifiSsid, sizeof(settings.wifiSsid));
  const size_t wifiPasswordLength = boundedStringLength(settings.wifiPassword, sizeof(settings.wifiPassword));
  const size_t hostLength = boundedStringLength(settings.mqttHost, sizeof(settings.mqttHost));
  const size_t userLength = boundedStringLength(settings.mqttUser, sizeof(settings.mqttUser));
  const size_t mqttPasswordLength = boundedStringLength(settings.mqttPassword, sizeof(settings.mqttPassword));
  const size_t adminPasswordLength = boundedStringLength(settings.adminPassword, sizeof(settings.adminPassword));
  if (ssidLength == 0 || ssidLength > 32 || wifiPasswordLength > 64 || hostLength == 0 ||
      hostLength > 253 || userLength > 128 || mqttPasswordLength > 128 ||
      adminPasswordLength < 8 || adminPasswordLength > 63 ||
      (userLength == 0 && mqttPasswordLength != 0)) return false;

  size_t labelLength = 0;
  for (size_t i = 0; i < hostLength; i++) {
    const char c = settings.mqttHost[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
      labelLength++;
    } else if (c == '-' && labelLength > 0 && i + 1 < hostLength &&
               settings.mqttHost[i + 1] != '.' && labelLength < 63) {
      // Hyphens are allowed inside a hostname label.
      labelLength++;
    } else if (c == '.' && labelLength > 0 && labelLength <= 63 && i + 1 < hostLength) {
      labelLength = 0;
    } else {
      return false;
    }
  }
  return labelLength > 0 && labelLength <= 63;
}
