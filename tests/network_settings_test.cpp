#include <assert.h>
#include <string.h>

#include "../P1LoRaReceiver/network_settings.h"

int main() {
  NetworkSettings settings = {};
  settings.version = NETWORK_SETTINGS_VERSION;
  strcpy(settings.wifiSsid, "home-wifi");
  strcpy(settings.wifiPassword, "wifi-password");
  strcpy(settings.mqttHost, "172.16.0.9");
  settings.mqttPort = 1883;
  strcpy(settings.mqttUser, "zat");
  strcpy(settings.mqttPassword, "broker-password");
  strcpy(settings.adminPassword, "admin-pass");
  assert(validNetworkSettings(settings));

  settings.mqttHost[0] = '\0';
  assert(!validNetworkSettings(settings));
  strcpy(settings.mqttHost, "mqtt;attacker.local");
  assert(!validNetworkSettings(settings));
  memset(settings.mqttHost, 'a', 64);
  settings.mqttHost[64] = '\0';
  assert(!validNetworkSettings(settings));
  strcpy(settings.mqttHost, "broker.local");
  settings.mqttPort = 0;
  assert(!validNetworkSettings(settings));
  settings.mqttPort = 1883;
  settings.adminPassword[7] = '\0';
  assert(!validNetworkSettings(settings));
  strcpy(settings.adminPassword, "admin-pass");
  settings.mqttUser[0] = '\0';
  assert(!validNetworkSettings(settings));
  settings.mqttPassword[0] = '\0';
  assert(validNetworkSettings(settings));

  memset(settings.mqttPassword, 'p', sizeof(settings.mqttPassword));
  settings.mqttPassword[sizeof(settings.mqttPassword) - 1] = '\0';
  settings.mqttUser[0] = 'u';
  settings.mqttUser[1] = '\0';
  assert(validNetworkSettings(settings));
  settings.mqttPassword[sizeof(settings.mqttPassword) - 1] = 'p';
  assert(!validNetworkSettings(settings));
}
