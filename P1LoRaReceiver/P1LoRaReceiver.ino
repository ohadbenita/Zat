// Receiver: ESP32-WROOM + DX-LR22. Receives meter readings over LoRa and publishes them to
// MQTT with Home Assistant discovery. The entities keep the names of the ESPHome project
// (device "Electricity meter": sensor.electricity_meter_power, ..._energy_total, ...), so its
// homeassistant/configuration.yaml and dashboard.yaml work unchanged.
#include <Arduino.h>
#include <ArduinoOTA.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <stdarg.h>
#include <WiFi.h>
#include <WebServer.h>

#include "config.h"
#include "lr22.h"
#include "lr22_esp32.h"
#include "network_settings.h"
#include "p1_packet.h"
#include "runtime_settings.h"

static const char OTA_HOSTNAME[] = "p1lora-receiver";

static void logMessage(const char *level, const char *format, ...) {
  char message[384];
  va_list args;
  va_start(args, format);
  vsnprintf(message, sizeof(message), format, args);
  va_end(args);
  printZatLogTimestamp(Serial);
  Serial.printf(" [RX] %-4s %s\n", level, message);
}

#define LOG_INFO(...) logMessage("INFO", __VA_ARGS__)
#define LOG_WARN(...) logMessage("WARN", __VA_ARGS__)
#define LOG_ERROR(...) logMessage("ERROR", __VA_ARGS__)

// ---------------------------------------------------------------------------
// Entities
// ---------------------------------------------------------------------------
struct Entity {
  const char *key;         // topic suffix and unique_id suffix
  const char *name;        // HA entity name (same as the ESPHome project)
  int8_t field;            // P1Field, or -1 for computed / diagnostic values
  const char *unit;
  const char *deviceClass;
  const char *stateClass;
  uint8_t displayDecimals;
  bool diagnostic;         // diagnostic: stays available when the meter data is missing
};

static const Entity ENTITIES[] = {
    {"energy_t1", "Energy T1", F_ENERGY_T1, "kWh", "energy", "total_increasing", 3, false},
    {"energy_t2", "Energy T2", F_ENERGY_T2, "kWh", "energy", "total_increasing", 3, false},
    {"energy_t3", "Energy T3", F_ENERGY_T3, "kWh", "energy", "total_increasing", 3, false},
    {"export_t1", "Export T1", F_EXPORT_T1, "kWh", "energy", "total_increasing", 3, false},
    {"export_t2", "Export T2", F_EXPORT_T2, "kWh", "energy", "total_increasing", 3, false},
    {"export_t3", "Export T3", F_EXPORT_T3, "kWh", "energy", "total_increasing", 3, false},
    {"energy_total", "Energy Total", -1, "kWh", "energy", "total_increasing", 3, false},
    {"export_total", "Export Total", -1, "kWh", "energy", "total_increasing", 3, false},
    {"power", "Power", F_POWER, "kW", "power", "measurement", 3, false},
    {"power_export", "Power Export", F_POWER_EXPORT, "kW", "power", "measurement", 3, false},
    {"power_l1", "Power L1", F_POWER_L1, "kW", "power", "measurement", 3, false},
    {"power_l2", "Power L2", F_POWER_L2, "kW", "power", "measurement", 3, false},
    {"power_l3", "Power L3", F_POWER_L3, "kW", "power", "measurement", 3, false},
    {"voltage_l1", "Voltage L1", F_VOLTAGE_L1, "V", "voltage", "measurement", 1, false},
    {"voltage_l2", "Voltage L2", F_VOLTAGE_L2, "V", "voltage", "measurement", 1, false},
    {"voltage_l3", "Voltage L3", F_VOLTAGE_L3, "V", "voltage", "measurement", 1, false},
    {"current_l1", "Current L1", F_CURRENT_L1, "A", "current", "measurement", 1, false},
    {"current_l2", "Current L2", F_CURRENT_L2, "A", "current", "measurement", 1, false},
    {"current_l3", "Current L3", F_CURRENT_L3, "A", "current", "measurement", 1, false},
    {"tariff", "Active Tariff", F_TARIFF, nullptr, nullptr, nullptr, 0, false},
    {"rssi", "LoRa RSSI", -1, "dBm", "signal_strength", "measurement", 0, true},
    {"p1_crc_errors", "P1 CRC errors", -1, nullptr, nullptr, "total_increasing", 0, true},
    {"wifi_rssi", "WiFi RSSI", -1, "dBm", "signal_strength", "measurement", 0, true},
    {"ip_address", "IP Address", -1, nullptr, nullptr, nullptr, 0, true},
};

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
static WiFiClient wifiClient;
static PubSubClient mqtt(wifiClient);
static char base[32];       // p1lora/a101
static char nodeId[24];     // p1lora_a101

static LR22SerialPort lr22Port(Serial1, Serial, "RX");
static LR22 lr22(lr22Port);
// DRSSI on: the module appends one RSSI byte to every received packet
static const LR22Setting LR22_SETTINGS[] = {LR22_COMMON_SETTINGS, {"DRSSI", "1", false}};
static uint32_t lastPacketMs = 0;  // any valid packet
static uint32_t lastDataMs = 0;    // packet with meter data
static bool meterOnline = false;
static bool linkOn = false;
static bool discoveryDue = true;
static uint32_t lastMqttAttemptMs = 0;
static uint32_t lastAvailabilityMs = 0;
static uint32_t lastNetworkPublishMs = 0;
static uint32_t lastMqttConnectDurationMs = 0;
static uint32_t mqttOfflineSinceMs = 0;
static uint32_t wifiOfflineSinceMs = 0;
static uint32_t lastDiagnosticsMs = 0;
static uint32_t mqttConnectAttempts = 0;
static uint32_t mqttConnectFailures = 0;
static uint32_t mqttDisconnects = 0;
static uint32_t wifiDisconnects = 0;
static uint32_t lastNtpSyncCheckMs = 0;
static bool mqttOfflineTracking = false;
static bool wifiOfflineTracking = false;
static bool mqttWasConnected = false;
static bool ntpStarted = false;
static bool ntpSyncLogged = false;
static bool seenPacket = false;
static bool radioRecoveryAttempted = false;
static bool mqttRestartAttempted = false;
static bool wifiRestartAttempted = false;
static bool radioRestartAttempted = false;
static int lastMqttState = -1;
static char lastDiscoveryIp[16] = "";
static Preferences runtimePreferences;
static Preferences networkPreferences;
static WebServer configServer(80);
static DNSServer captiveDns;
static NetworkSettings networkSettings = {};
static bool runtimePreferencesReady = false;
static bool networkPreferencesReady = false;
static bool networkConfigured = false;
static bool configServerEnabled = false;
static bool provisioningMode = false;
static bool setupButtonTiming = false;
static uint32_t configCsrfToken = 0;
static uint16_t mqttSocketTimeoutSec = 5;
static uint16_t mqttRetryIntervalSec = 5;
static uint16_t mqttRestartAfterSec = 600;
static uint16_t wifiRestartAfterSec = 600;
static uint16_t radioRecoveryAfterSec = 300;
static bool disableWifiPowerSave = false;
// Availability topics are retained; republish them so HA recovers if the broker loses them
static const uint32_t AVAILABILITY_REPUBLISH_MS = 30000;
static const uint16_t RUNTIME_CONFIG_VERSION = 1;
static const size_t RUNTIME_CONFIG_SIZE = 10;
static const uint16_t MQTT_RESTART_MIN_SEC = 60;
static const uint16_t RADIO_RECOVERY_MIN_SEC = (LINK_TIMEOUT_MS + 999) / 1000;
static uint32_t packets = 0;
static uint32_t lostPackets = 0;
static int32_t lastSeq = -1;
static uint32_t setupButtonPressedMs = 0;

// ---------------------------------------------------------------------------
// MQTT helpers
// ---------------------------------------------------------------------------
static void topic(char *out, size_t size, const char *suffix) {
  snprintf(out, size, "%s/%s", base, suffix);
}

static void publish(const char *suffix, const char *payload) {
  char t[64];
  topic(t, sizeof(t), suffix);
  mqtt.publish(t, payload, true);  // retained: HA gets the last values after a restart
}

// value / 10^decimals as text, without float rounding ("12345.678")
static void formatFixed(char *out, size_t size, uint32_t value, uint8_t decimals) {
  char digits[16];
  int n = snprintf(digits, sizeof(digits), "%lu", (unsigned long)value);
  // left-pad with zeros so there is at least one digit before the point
  char padded[24];
  int pad = decimals + 1 - n;
  if (pad < 0) pad = 0;
  memset(padded, '0', pad);
  memcpy(padded + pad, digits, n + 1);
  n += pad;
  if (decimals == 0) {
    snprintf(out, size, "%s", padded);
  } else {
    snprintf(out, size, "%.*s.%s", n - decimals, padded, padded + n - decimals);
  }
}

static void publishDiscovery() {
  char availBridge[64], availMeter[64];
  topic(availBridge, sizeof(availBridge), "bridge");
  topic(availMeter, sizeof(availMeter), "meter");

  static char payload[900];
  char cfgTopic[128], stateTopic[64];
  char ipAddress[16];
  snprintf(ipAddress, sizeof(ipAddress), "%s", WiFi.localIP().toString().c_str());
  char configUrl[64] = "";
  if (configServerEnabled) {
    snprintf(configUrl, sizeof(configUrl), ",\"configuration_url\":\"http://%s/\"", ipAddress);
  }
  const char *device =
      "\"dev\":{\"ids\":[\"%s\"],\"name\":\"" HA_DEVICE_NAME
      "\",\"mf\":\"DIY\",\"mdl\":\"LoRa P1 reader (Kaifa 3-phase)\"%s}";
  char deviceJson[224];
  snprintf(deviceJson, sizeof(deviceJson), device, nodeId, configUrl);

  for (const Entity &e : ENTITIES) {
    topic(stateTopic, sizeof(stateTopic), e.key);
    snprintf(cfgTopic, sizeof(cfgTopic), HA_DISCOVERY_PREFIX "/sensor/%s/%s/config", nodeId,
             e.key);
    int n = snprintf(payload, sizeof(payload),
                     "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\",\"stat_t\":\"%s\"", e.name, nodeId,
                     e.key, stateTopic);
    if (e.unit) n += snprintf(payload + n, sizeof(payload) - n, ",\"unit_of_meas\":\"%s\"", e.unit);
    if (e.deviceClass)
      n += snprintf(payload + n, sizeof(payload) - n, ",\"dev_cla\":\"%s\"", e.deviceClass);
    if (e.stateClass)
      n += snprintf(payload + n, sizeof(payload) - n, ",\"stat_cla\":\"%s\"", e.stateClass);
    if (e.field == F_TARIFF) n += snprintf(payload + n, sizeof(payload) - n, ",\"ic\":\"mdi:cash-clock\"");
    n += snprintf(payload + n, sizeof(payload) - n, ",\"sug_dsp_prc\":%u", e.displayDecimals);
    if (e.diagnostic) {
      n += snprintf(payload + n, sizeof(payload) - n,
                    ",\"ent_cat\":\"diagnostic\",\"avty_t\":\"%s\"", availBridge);
    } else {
      n += snprintf(payload + n, sizeof(payload) - n,
                    ",\"avty\":[{\"t\":\"%s\"},{\"t\":\"%s\"}],\"avty_mode\":\"all\"", availBridge,
                    availMeter);
    }
    snprintf(payload + n, sizeof(payload) - n, ",%s}", deviceJson);
    mqtt.publish(cfgTopic, payload, true);
  }

  // LoRa link: on while packets (data or status) arrive from the transmitter
  topic(stateTopic, sizeof(stateTopic), "link");
  snprintf(cfgTopic, sizeof(cfgTopic), HA_DISCOVERY_PREFIX "/binary_sensor/%s/link/config", nodeId);
  snprintf(payload, sizeof(payload),
           "{\"name\":\"LoRa link\",\"uniq_id\":\"%s_link\",\"stat_t\":\"%s\",\"dev_cla\":"
           "\"connectivity\",\"ent_cat\":\"diagnostic\",\"avty_t\":\"%s\",%s}",
           nodeId, stateTopic, availBridge, deviceJson);
  mqtt.publish(cfgTopic, payload, true);

  publish("meter", meterOnline ? "online" : "offline");
  publish("link", linkOn ? "ON" : "OFF");
  LOG_INFO("MQTT discovery published (%u entities)", (unsigned)(sizeof(ENTITIES) / sizeof(ENTITIES[0]) + 1));
}

static const char *mqttStateName(int state) {
  switch (state) {
    case MQTT_CONNECTION_TIMEOUT: return "response_timeout";
    case MQTT_CONNECTION_LOST: return "connection_lost";
    case MQTT_CONNECT_FAILED: return "tcp_connect_failed";
    case MQTT_DISCONNECTED: return "disconnected";
    case MQTT_CONNECTED: return "connected";
    case MQTT_CONNECT_BAD_PROTOCOL: return "bad_protocol";
    case MQTT_CONNECT_BAD_CLIENT_ID: return "bad_client_id";
    case MQTT_CONNECT_UNAVAILABLE: return "broker_unavailable";
    case MQTT_CONNECT_BAD_CREDENTIALS: return "bad_credentials";
    case MQTT_CONNECT_UNAUTHORIZED: return "unauthorized";
    default: return "unknown";
  }
}

static void onMqttMessage(char *t, byte *payload, unsigned int length) {
  // Home Assistant restarted: send discovery again
  if (strcmp(t, HA_DISCOVERY_PREFIX "/status") == 0 && length == 6 &&
      memcmp(payload, "online", 6) == 0) {
    discoveryDue = true;
  }
}

static uint16_t readU16(const uint8_t *bytes) {
  return (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8);
}

static bool loadNetworkSettings() {
  if (!networkPreferences.begin("zat_net", false)) return false;
  networkPreferencesReady = true;
  if (networkPreferences.getBytesLength("config") != sizeof(networkSettings) ||
      networkPreferences.getBytes("config", &networkSettings, sizeof(networkSettings)) !=
          sizeof(networkSettings) ||
      !validNetworkSettings(networkSettings)) return false;
  networkConfigured = true;
  return true;
}

static void loadRuntimeSettings() {
  if (!runtimePreferences.begin("zat_rx", false)) {
    LOG_WARN("Runtime settings unavailable; defaults active and recovery restarts disabled");
    return;
  }
  runtimePreferencesReady = true;
  uint8_t saved[RUNTIME_CONFIG_SIZE];
  if (runtimePreferences.getBytesLength("settings") == sizeof(saved) &&
      runtimePreferences.getBytes("settings", saved, sizeof(saved)) == sizeof(saved) &&
      saved[0] == RUNTIME_CONFIG_VERSION && saved[1] >= 3 && saved[1] <= 15 &&
      saved[2] >= 3 && saved[2] <= 60 && saved[9] <= 1) {
    const uint16_t savedMqttRestart = readU16(saved + 3);
    const uint16_t savedWifiRestart = readU16(saved + 5);
    const uint16_t savedRadioRecovery = readU16(saved + 7);
    const bool mqttRestartValid = savedMqttRestart == 0 ||
                                  (savedMqttRestart >= MQTT_RESTART_MIN_SEC &&
                                   savedMqttRestart <= 3600);
    const bool wifiRestartValid = savedWifiRestart == 0 ||
                                  (savedWifiRestart >= MQTT_RESTART_MIN_SEC &&
                                   savedWifiRestart <= 3600);
    const bool radioRecoveryValid = savedRadioRecovery == 0 ||
                                    (savedRadioRecovery >= RADIO_RECOVERY_MIN_SEC &&
                                     savedRadioRecovery <= 3600);
    if (mqttRestartValid && wifiRestartValid && radioRecoveryValid) {
      mqttSocketTimeoutSec = saved[1];
      mqttRetryIntervalSec = saved[2];
      mqttRestartAfterSec = savedMqttRestart;
      wifiRestartAfterSec = savedWifiRestart;
      radioRecoveryAfterSec = savedRadioRecovery;
      disableWifiPowerSave = saved[9] != 0;
    }
  }
  mqttRestartAttempted = runtimePreferences.getBool("mqtt_rst", false);
  wifiRestartAttempted = runtimePreferences.getBool("wifi_rst", false);
  radioRestartAttempted = runtimePreferences.getBool("radio_rst", false);
  LOG_INFO("Settings: MQTT timeout=%us retry=%us restart=%us; WiFi restart=%us power_save=%s; LoRa recovery=%us",
           mqttSocketTimeoutSec, mqttRetryIntervalSec, mqttRestartAfterSec,
           wifiRestartAfterSec, disableWifiPowerSave ? "off" : "on", radioRecoveryAfterSec);
}

static bool setupApClient() {
  const IPAddress remote = configServer.client().remoteIP();
  return remote[0] == 192 && remote[1] == 168 && remote[2] == 4;
}

static void appendHtmlEscaped(String &out, const String &value) {
  for (size_t i = 0; i < value.length(); i++) {
    switch (value[i]) {
      case '&': out += F("&amp;"); break;
      case '<': out += F("&lt;"); break;
      case '>': out += F("&gt;"); break;
      case '\"': out += F("&quot;"); break;
      case '\'': out += F("&#39;"); break;
      default: out += value[i]; break;
    }
  }
}

static void sendProvisioningPage(const char *message = nullptr) {
  configCsrfToken = esp_random();
  if (configCsrfToken == 0) configCsrfToken = 1;
  const int16_t networkCount = WiFi.scanNetworks();
  LOG_INFO("Wi-Fi setup scan found %d network(s)", networkCount > 0 ? networkCount : 0);
  String page = F("<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
                  "<title>Zat setup</title><style>body{font:16px system-ui;max-width:640px;margin:2em auto;padding:0 1em}"
                  "label{display:block;margin:1em 0}input{max-width:100%}button{padding:.6em 1em}</style></head><body>"
                  "<h1>Zat receiver setup</h1><p>Enter the 2.4 GHz Wi-Fi and MQTT broker settings."
                  " Values are saved on this receiver and are not compiled into firmware.</p>");
  if (message) {
    page += F("<p><strong>");
    page += message;
    page += F("</strong></p>");
  }
  page += F("<form method='post' action='/save'><input type='hidden' name='csrf' value='");
  page += String(configCsrfToken, HEX);
  page += F("'><label>Wi-Fi network <input name='wifi_ssid' list='wifi_networks' maxlength='32' required>"
            "<datalist id='wifi_networks'>");
  for (int16_t i = 0; i < networkCount; i++) {
    const String ssid = WiFi.SSID(i);
    if (ssid.length() == 0) continue;
    page += F("<option value='");
    appendHtmlEscaped(page, ssid);
    page += F("'>");
  }
  if (networkCount >= 0) WiFi.scanDelete();
  page += F("</datalist><small>Select a detected network or type a hidden SSID.</small></label>"
            "<label>Wi-Fi password <input type='password' name='wifi_password' maxlength='64'></label>"
            "<label>MQTT broker host or IPv4 address <input name='mqtt_host' maxlength='253' required></label>"
            "<label>MQTT broker port <input type='number' name='mqtt_port' min='1' max='65535' value='1883' required></label>"
            "<label>MQTT username (leave blank for anonymous access) <input name='mqtt_user' maxlength='128'></label>"
            "<label>MQTT password <input type='password' name='mqtt_password' maxlength='128'></label>"
            "<label>Web UI and OTA password (8–63 characters) <input type='password' name='admin_password' minlength='8' maxlength='63' required></label>"
            "<button type='submit'>Save and connect</button></form></body></html>");
  configServer.sendHeader("Cache-Control", "no-store");
  configServer.send(200, "text/html; charset=utf-8", page);
}

static void handleProvisioningPage() {
  if (!setupApClient()) {
    configServer.send(403, "text/plain", "Setup access is limited to the receiver's setup network.");
    return;
  }
  sendProvisioningPage();
}

static void handleProvisioningSave() {
  if (!setupApClient()) {
    configServer.send(403, "text/plain", "Setup access is limited to the receiver's setup network.");
    return;
  }
  if (configServer.arg("csrf") != String(configCsrfToken, HEX)) {
    configServer.send(403, "text/plain", "Invalid form token.");
    return;
  }

  const String ssid = configServer.arg("wifi_ssid");
  const String wifiPassword = configServer.arg("wifi_password");
  const String mqttHost = configServer.arg("mqtt_host");
  const String mqttUser = configServer.arg("mqtt_user");
  const String mqttPassword = configServer.arg("mqtt_password");
  const String adminPassword = configServer.arg("admin_password");
  uint16_t mqttPort = 0;
  const String mqttPortText = configServer.arg("mqtt_port");
  if (ssid.length() > 32 || wifiPassword.length() > 64 || mqttHost.length() > 253 ||
      mqttUser.length() > 128 || mqttPassword.length() > 128 || adminPassword.length() > 63 ||
      !parseBoundedUnsigned(mqttPortText.c_str(), 1, 65535, mqttPort)) {
    sendProvisioningPage("Invalid values. Settings were not changed.");
    return;
  }

  NetworkSettings submitted = {};
  submitted.version = NETWORK_SETTINGS_VERSION;
  ssid.toCharArray(submitted.wifiSsid, sizeof(submitted.wifiSsid));
  wifiPassword.toCharArray(submitted.wifiPassword, sizeof(submitted.wifiPassword));
  mqttHost.toCharArray(submitted.mqttHost, sizeof(submitted.mqttHost));
  submitted.mqttPort = mqttPort;
  mqttUser.toCharArray(submitted.mqttUser, sizeof(submitted.mqttUser));
  mqttPassword.toCharArray(submitted.mqttPassword, sizeof(submitted.mqttPassword));
  adminPassword.toCharArray(submitted.adminPassword, sizeof(submitted.adminPassword));
  if (!validNetworkSettings(submitted)) {
    sendProvisioningPage("Invalid values. Check the SSID, broker host, username and passwords.");
    return;
  }
  if (!networkPreferencesReady && !networkPreferences.begin("zat_net", false)) {
    configServer.send(500, "text/plain", "Could not open local settings storage.");
    return;
  }
  networkPreferencesReady = true;
  if (networkPreferences.putBytes("config", &submitted, sizeof(submitted)) != sizeof(submitted)) {
    LOG_ERROR("Could not save Wi-Fi and MQTT settings to NVS");
    configServer.send(500, "text/plain", "Could not save settings to local storage.");
    return;
  }

  configServer.sendHeader("Cache-Control", "no-store");
  configServer.send(200, "text/html; charset=utf-8",
                    "<p>Settings saved. The receiver is restarting and will join your Wi-Fi.</p>"
                    "<p>Reconnect to your normal Wi-Fi, then use the receiver IP shown in serial logs.</p>");
  LOG_INFO("Wi-Fi and MQTT settings saved; restarting receiver to connect");
  delay(500);
  ESP.restart();
}

static bool startProvisioningPortal() {
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1),
                    IPAddress(255, 255, 255, 0));
  static const char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789";
  char setupPassword[13];
  for (size_t i = 0; i < sizeof(setupPassword) - 1; i++) {
    setupPassword[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)];
  }
  setupPassword[sizeof(setupPassword) - 1] = '\0';
  if (!WiFi.softAP("Zat-Setup", setupPassword)) {
    LOG_ERROR("Could not start provisioning access point");
    return false;
  }
  provisioningMode = true;
  captiveDns.start(53, "*", WiFi.softAPIP());
  configServer.on("/", HTTP_GET, handleProvisioningPage);
  configServer.on("/save", HTTP_POST, handleProvisioningSave);
  configServer.onNotFound([]() {
    configServer.sendHeader("Location", "http://192.168.4.1/", true);
    configServer.send(302, "text/plain", "");
  });
  configServer.begin();
  configServerEnabled = true;
  LOG_WARN("No valid network settings; temporary WPA2 setup AP 'Zat-Setup' at http://192.168.4.1/");
  LOG_INFO("One-time setup AP key (valid until provisioning/restart): %s", setupPassword);
  return true;
}

static bool webClientIsLocal() {
  const IPAddress remote = configServer.client().remoteIP();
  const IPAddress local = WiFi.localIP();
  const IPAddress mask = WiFi.subnetMask();
  for (uint8_t i = 0; i < 4; i++) {
    if ((remote[i] & mask[i]) != (local[i] & mask[i])) return false;
  }
  return true;
}

static bool authorizeConfigRequest() {
  if (!networkConfigured || !runtimePreferencesReady) {
    configServer.send(503, "text/plain", "Web configuration is disabled.");
    return false;
  }
  if (!configServer.authenticate("admin", networkSettings.adminPassword)) {
    configServer.requestAuthentication(DIGEST_AUTH, "Zat receiver");
    return false;
  }
  if (!webClientIsLocal()) {
    configServer.send(403, "text/plain", "Local network access only.");
    return false;
  }
  return true;
}

static void sendConfigPage(const char *message = nullptr) {
  configCsrfToken = esp_random();
  if (configCsrfToken == 0) configCsrfToken = 1;
  String page = F("<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
                  "<title>Zat receiver</title><style>body{font:16px system-ui;max-width:640px;margin:2em auto;padding:0 1em}"
                  "label{display:block;margin:1em 0}input[type=number]{width:7em}button{padding:.6em 1em}</style></head><body>"
                  "<h1>Zat receiver</h1><h2>Status</h2><ul>");
  page += F("<li>Wi-Fi: ");
  page += WiFi.status() == WL_CONNECTED ? F("connected") : F("disconnected");
  if (WiFi.status() == WL_CONNECTED) {
    page += F(" (RSSI ");
    page += String(WiFi.RSSI());
    page += F(" dBm, IP ");
    page += WiFi.localIP().toString();
    page += ')';
  }
  page += F("</li><li>MQTT: ");
  page += mqtt.connected() ? F("connected") : F("disconnected");
  page += F("; last connect ");
  page += String(lastMqttConnectDurationMs);
  page += F(" ms, state ");
  page += String(lastMqttState);
  page += F("</li><li>LoRa packets ");
  page += String(packets);
  page += F(" received, ");
  page += String(lostPackets);
  page += F(" sequence gaps; last packet ");
  page += seenPacket ? String((millis() - lastPacketMs) / 1000) + F(" s ago") : String(F("not yet received"));
  page += F("</li></ul>");
  page += F("<p>To change Wi-Fi or MQTT settings, hold the receiver's BOOT button for 5 seconds while it is running. This clears saved network settings and opens local setup again.</p>");
  if (message) {
    page += F("<p><strong>");
    page += message;
    page += F("</strong></p>");
  }
  page += F("<h2>Runtime settings</h2><form method='post' action='/save'><input type='hidden' name='csrf' value='");
  page += String(configCsrfToken, HEX);
  page += F("'>"
            "<label>MQTT reply timeout (seconds, 3-15) <input type='number' name='mqtt_timeout' min='3' max='15' value='");
  page += String(mqttSocketTimeoutSec);
  page += F("' required></label><label>MQTT retry interval (seconds, 3-60) <input type='number' name='mqtt_retry' min='3' max='60' value='");
  page += String(mqttRetryIntervalSec);
  page += F("' required></label><label>Restart after MQTT outage (seconds; 0 disables, minimum 60) <input type='number' name='mqtt_restart' min='0' max='3600' value='");
  page += String(mqttRestartAfterSec);
  page += F("' required></label><label>Restart after Wi-Fi outage (seconds; 0 disables, minimum 60) <input type='number' name='wifi_restart' min='0' max='3600' value='");
  page += String(wifiRestartAfterSec);
  page += F("' required></label><label>Reconfigure LR22 after no packets (seconds; 0 disables, minimum ");
  page += String(RADIO_RECOVERY_MIN_SEC);
  page += F(") <input type='number' name='radio_recovery' min='0' max='3600' value='");
  page += String(radioRecoveryAfterSec);
  page += F("' required></label><label><input type='checkbox' name='disable_wifi_power_save' value='1'");
  if (disableWifiPowerSave) page += F(" checked");
  page += F("> Disable Wi-Fi power save</label><button type='submit'>Save</button></form></body></html>");
  configServer.sendHeader("Cache-Control", "no-store");
  configServer.send(200, "text/html; charset=utf-8", page);
}

static void handleConfigPage() {
  if (authorizeConfigRequest()) sendConfigPage();
}

static void handleConfigSave() {
  if (!authorizeConfigRequest()) return;
  if (configServer.arg("csrf") != String(configCsrfToken, HEX)) {
    configServer.send(403, "text/plain", "Invalid form token.");
    return;
  }
  uint16_t newMqttTimeout, newMqttRetry, newMqttRestart, newWifiRestart, newRadioRecovery;
  const String mqttTimeoutArg = configServer.arg("mqtt_timeout");
  const String mqttRetryArg = configServer.arg("mqtt_retry");
  const String mqttRestartArg = configServer.arg("mqtt_restart");
  const String wifiRestartArg = configServer.arg("wifi_restart");
  const String radioRecoveryArg = configServer.arg("radio_recovery");
  if (!parseBoundedUnsigned(mqttTimeoutArg.c_str(), 3, 15, newMqttTimeout) ||
      !parseBoundedUnsigned(mqttRetryArg.c_str(), 3, 60, newMqttRetry) ||
      !parseBoundedUnsigned(mqttRestartArg.c_str(), 0, 3600, newMqttRestart) ||
      !parseBoundedUnsigned(wifiRestartArg.c_str(), 0, 3600, newWifiRestart) ||
      !parseBoundedUnsigned(radioRecoveryArg.c_str(), 0, 3600, newRadioRecovery) ||
      (newMqttRestart != 0 && newMqttRestart < MQTT_RESTART_MIN_SEC) ||
      (newWifiRestart != 0 && newWifiRestart < MQTT_RESTART_MIN_SEC) ||
      (newRadioRecovery != 0 && newRadioRecovery < RADIO_RECOVERY_MIN_SEC)) {
    configServer.send(400, "text/plain", "Invalid settings; existing values were kept.");
    return;
  }

  const bool newDisableWifiPowerSave = configServer.hasArg("disable_wifi_power_save");
  const uint8_t saved[RUNTIME_CONFIG_SIZE] = {
      RUNTIME_CONFIG_VERSION,
      (uint8_t)newMqttTimeout,
      (uint8_t)newMqttRetry,
      (uint8_t)(newMqttRestart & 0xFF),
      (uint8_t)(newMqttRestart >> 8),
      (uint8_t)(newWifiRestart & 0xFF),
      (uint8_t)(newWifiRestart >> 8),
      (uint8_t)(newRadioRecovery & 0xFF),
      (uint8_t)(newRadioRecovery >> 8),
      (uint8_t)(newDisableWifiPowerSave ? 1 : 0),
  };
  if (runtimePreferences.putBytes("settings", saved, sizeof(saved)) != sizeof(saved)) {
    LOG_ERROR("Could not save runtime settings to NVS");
    configServer.send(500, "text/plain", "Could not save settings to NVS.");
    return;
  }

  mqttSocketTimeoutSec = newMqttTimeout;
  mqttRetryIntervalSec = newMqttRetry;
  mqttRestartAfterSec = newMqttRestart;
  wifiRestartAfterSec = newWifiRestart;
  radioRecoveryAfterSec = newRadioRecovery;
  disableWifiPowerSave = newDisableWifiPowerSave;
  radioRecoveryAttempted = false;
  mqtt.setSocketTimeout(mqttSocketTimeoutSec);
  const bool wifiPowerSaveApplied = WiFi.setSleep(!disableWifiPowerSave);
  LOG_INFO("Settings saved: MQTT timeout=%us retry=%us restart=%us; WiFi restart=%us power_save=%s; LoRa recovery=%us",
           mqttSocketTimeoutSec, mqttRetryIntervalSec, mqttRestartAfterSec,
           wifiRestartAfterSec, disableWifiPowerSave ? "off" : "on", radioRecoveryAfterSec);
  if (!wifiPowerSaveApplied) LOG_WARN("WiFi power-save setting will be retried at next boot");
  sendConfigPage(wifiPowerSaveApplied ? "Settings saved and applied." :
                                       "Settings saved; Wi-Fi power setting will retry on next boot.");
}

static void startConfigServer() {
  if (!networkConfigured || !runtimePreferencesReady) {
    LOG_WARN("Web UI disabled (network settings or NVS unavailable)");
    return;
  }
  configServer.on("/", HTTP_GET, handleConfigPage);
  configServer.on("/save", HTTP_POST, handleConfigSave);
  configServer.onNotFound([]() { configServer.send(404, "text/plain", "Not found."); });
  configServer.begin();
  configServerEnabled = true;
  LOG_INFO("Web UI ready on port 80 (Digest auth, same subnet; use IP from WiFi-connected log)");
}

static void serviceSetupButton() {
  if (!networkConfigured || !networkPreferencesReady || provisioningMode) return;
  if (digitalRead(0) != LOW) {
    setupButtonTiming = false;
    return;
  }
  if (!setupButtonTiming) {
    setupButtonTiming = true;
    setupButtonPressedMs = millis();
    return;
  }
  if (millis() - setupButtonPressedMs < 5000UL) return;
  LOG_WARN("BOOT held for 5 seconds; clearing saved Wi-Fi and MQTT settings for reconfiguration");
  if (!networkPreferences.clear()) {
    LOG_ERROR("Could not clear saved network settings; leaving current connection intact");
    setupButtonTiming = false;
    return;
  }
  delay(100);
  ESP.restart();
}

static void publishNetworkDiagnostics() {
  if (!mqtt.connected() || WiFi.status() != WL_CONNECTED ||
      (lastNetworkPublishMs != 0 && millis() - lastNetworkPublishMs < 30000UL)) return;
  lastNetworkPublishMs = millis();
  char rssi[12];
  snprintf(rssi, sizeof(rssi), "%d", WiFi.RSSI());
  publish("wifi_rssi", rssi);
  const String ipAddress = WiFi.localIP().toString();
  publish("ip_address", ipAddress.c_str());
}

static void serviceNetwork() {
  if (WiFi.status() != WL_CONNECTED) {
    mqttOfflineTracking = false;
    return;  // WiFi reconnects by itself
  }
  if (!mqtt.connected() && mqttWasConnected) {
    mqttWasConnected = false;
    mqttDisconnects++;
    lastMqttState = mqtt.state();
    LOG_WARN("MQTT disconnected: %s (%d); total disconnects=%lu", mqttStateName(lastMqttState),
             lastMqttState, (unsigned long)mqttDisconnects);
  }
  if (!mqtt.connected()) {
    if (!mqttOfflineTracking) {
      mqttOfflineSinceMs = millis();
      mqttOfflineTracking = true;
    }
    if (millis() - lastMqttAttemptMs < (uint32_t)mqttRetryIntervalSec * 1000UL &&
        lastMqttAttemptMs != 0) return;
    lastMqttAttemptMs = millis();
    mqttConnectAttempts++;
    char will[64];
    topic(will, sizeof(will), "bridge");
    const uint32_t connectStartedMs = millis();
    LOG_INFO("MQTT connect attempt #%lu to %s:%u (WiFi RSSI %d dBm)",
             (unsigned long)mqttConnectAttempts, networkSettings.mqttHost,
             networkSettings.mqttPort, WiFi.RSSI());
    const bool connected = networkSettings.mqttUser[0]
                               ? mqtt.connect(nodeId, networkSettings.mqttUser,
                                              networkSettings.mqttPassword, will, 0, true, "offline")
                               : mqtt.connect(nodeId, will, 0, true, "offline");
    if (connected) {
      mqttWasConnected = true;
      lastMqttConnectDurationMs = millis() - connectStartedMs;
      lastMqttState = mqtt.state();
      mqttOfflineTracking = false;
      LOG_INFO("MQTT connected in %lu ms", (unsigned long)lastMqttConnectDurationMs);
      if (mqttRestartAttempted && runtimePreferences.putBool("mqtt_rst", false) == 1) {
        mqttRestartAttempted = false;
      }
      publish("bridge", "online");
      mqtt.subscribe(HA_DISCOVERY_PREFIX "/status");
      discoveryDue = true;
      lastNetworkPublishMs = 0;
    } else {
      lastMqttConnectDurationMs = millis() - connectStartedMs;
      lastMqttState = mqtt.state();
      mqttConnectFailures++;
      LOG_WARN("MQTT connection failed: %s (%d) after %lu ms; WiFi RSSI %d dBm; retry in %u s",
               mqttStateName(lastMqttState), lastMqttState,
               (unsigned long)lastMqttConnectDurationMs, WiFi.RSSI(), mqttRetryIntervalSec);
      return;
    }
  }
  mqtt.loop();
  if (mqttWasConnected && !mqtt.connected()) {
    mqttWasConnected = false;
    mqttDisconnects++;
    lastMqttState = mqtt.state();
    LOG_WARN("MQTT disconnected: %s (%d); total disconnects=%lu", mqttStateName(lastMqttState),
             lastMqttState, (unsigned long)mqttDisconnects);
  }
  const String ipAddress = WiFi.localIP().toString();
  if (strcmp(lastDiscoveryIp, ipAddress.c_str()) != 0) {
    discoveryDue = true;
    lastNetworkPublishMs = 0;
  }
  publishNetworkDiagnostics();
  if (discoveryDue) {
    discoveryDue = false;
    publishDiscovery();
    snprintf(lastDiscoveryIp, sizeof(lastDiscoveryIp), "%s", ipAddress.c_str());
    lastAvailabilityMs = millis();
  } else if (millis() - lastAvailabilityMs >= AVAILABILITY_REPUBLISH_MS) {
    lastAvailabilityMs = millis();
    publish("bridge", "online");
    publish("meter", meterOnline ? "online" : "offline");
    publish("link", linkOn ? "ON" : "OFF");
  }
}

// ---------------------------------------------------------------------------
// Packets
// ---------------------------------------------------------------------------
static void publishReading(const P1Packet &packet) {
  char value[24];
  const P1Reading &r = packet.reading;

  for (const Entity &e : ENTITIES) {
    if (e.field < 0 || !r.has(e.field)) continue;
    formatFixed(value, sizeof(value), r.value[e.field], P1_FIELDS[e.field].decimals);
    publish(e.key, value);
  }
  if (r.has(F_ENERGY_T1) && r.has(F_ENERGY_T2) && r.has(F_ENERGY_T3)) {
    formatFixed(value, sizeof(value),
                r.value[F_ENERGY_T1] + r.value[F_ENERGY_T2] + r.value[F_ENERGY_T3], 3);
    publish("energy_total", value);
  }
  if (r.has(F_EXPORT_T1) && r.has(F_EXPORT_T2) && r.has(F_EXPORT_T3)) {
    formatFixed(value, sizeof(value),
                r.value[F_EXPORT_T1] + r.value[F_EXPORT_T2] + r.value[F_EXPORT_T3], 3);
    publish("export_total", value);
  }
}

static void handlePacket(const P1Packet &packet, int rssi) {
  if (packet.networkId != NETWORK_ID) {
    LOG_INFO("Ignoring packet from another network (0x%04X)", packet.networkId);
    return;
  }

  packets++;
  seenPacket = true;
  radioRecoveryAttempted = false;
  if (radioRestartAttempted && runtimePreferences.putBool("radio_rst", false) == 1) {
    radioRestartAttempted = false;
  }
  if (lastSeq >= 0) {
    const uint16_t gap = (uint16_t)(packet.seq - (uint16_t)lastSeq);
    if (gap > 1 && gap < 1000) lostPackets += gap - 1;  // larger jump = transmitter restarted
  }
  lastSeq = packet.seq;
  lastPacketMs = millis();

  LOG_INFO("RX seq=%u fields=0x%05lX RSSI=%d received=%lu lost=%lu", packet.seq,
           (unsigned long)packet.reading.present, rssi, (unsigned long)packets,
           (unsigned long)lostPackets);
  if (!mqtt.connected()) return;

  char value[16];
  if (rssi != 0) {
    snprintf(value, sizeof(value), "%d", rssi);
    publish("rssi", value);
  }
  snprintf(value, sizeof(value), "%u", packet.crcErrors);
  publish("p1_crc_errors", value);
  if (!linkOn) {
    linkOn = true;
    publish("link", "ON");
  }

  if (packet.reading.present == 0) return;  // status packet: transmitter alive, no P1 data
  lastDataMs = lastPacketMs;
  publishReading(packet);
  if (!meterOnline) {
    meterOnline = true;
    publish("meter", "online");
  }
}

// One burst from the LR22 normally holds one packet + its RSSI byte; after a long MQTT
// reconnect it can hold several.
static void serviceRadio() {
  uint8_t frame[256];
  size_t length;
  if (!lr22.pollFrame(frame, sizeof(frame), length)) return;
  size_t offset = 0;
  bool any = false;
  while (offset + P1_PACKET_SIZE <= length) {
    P1Packet packet;
    const int found = p1PacketFind(frame + offset, length - offset, packet);
    if (found < 0) break;
    const size_t end = offset + (size_t)found + P1_PACKET_SIZE;
    // RSSI byte right after the packet: dBm = -(255 - byte)
    const int rssi = end < length ? -(255 - (int)frame[end]) : 0;
    handlePacket(packet, rssi);
    any = true;
    offset = end + (end < length ? 1 : 0);
  }
  if (!any) {
    LOG_WARN("Received %u bytes with no valid packet", (unsigned)length);
  }
}

static void checkTimeouts() {
  const uint32_t now = millis();
  if (meterOnline && now - lastDataMs > METER_TIMEOUT_MS) {
    meterOnline = false;
    LOG_WARN("No meter data; meter entities unavailable");
    if (mqtt.connected()) publish("meter", "offline");
  }
  if (linkOn && now - lastPacketMs > LINK_TIMEOUT_MS) {
    linkOn = false;
    LOG_WARN("LoRa link lost");
    if (mqtt.connected()) publish("link", "OFF");
  }
}

static void checkRadioRecovery() {
  if (!seenPacket || radioRecoveryAfterSec == 0 || radioRecoveryAttempted ||
      millis() - lastPacketMs < (uint32_t)radioRecoveryAfterSec * 1000UL) return;

  radioRecoveryAttempted = true;
  LOG_WARN("No LoRa packets for %u s; reconfiguring LR22 once", radioRecoveryAfterSec);
  if (lr22.configure(LR22_SETTINGS, sizeof(LR22_SETTINGS) / sizeof(LR22_SETTINGS[0]))) {
    LOG_INFO("LR22 recovery: module answered (%u setting(s) changed)", lr22.changedCount());
    return;
  }

  LOG_WARN("LR22 recovery: module did not answer");
  if (runtimePreferencesReady && !radioRestartAttempted) {
    radioRestartAttempted = true;
    if (runtimePreferences.putBool("radio_rst", true) == 1) {
      LOG_WARN("Restarting receiver once after LR22 recovery failed");
      delay(100);
      ESP.restart();
    }
    LOG_ERROR("Receiver restart skipped; could not persist the one-shot guard");
  }
}

static void checkMqttRecovery() {
  if (!runtimePreferencesReady || mqttRestartAfterSec == 0 ||
      WiFi.status() != WL_CONNECTED || mqtt.connected() || mqttRestartAttempted) return;
  if (!mqttOfflineTracking) {
    mqttOfflineSinceMs = millis();
    mqttOfflineTracking = true;
    return;
  }
  if (millis() - mqttOfflineSinceMs < (uint32_t)mqttRestartAfterSec * 1000UL) return;

  mqttRestartAttempted = true;
  if (runtimePreferences.putBool("mqtt_rst", true) == 1) {
    LOG_WARN("MQTT offline for %u s; restarting receiver once until MQTT reconnects",
             mqttRestartAfterSec);
    delay(100);
    ESP.restart();
  }
  LOG_ERROR("Receiver restart skipped; could not persist the one-shot guard");
}

static void checkWifiRecovery() {
  if (WiFi.status() == WL_CONNECTED) {
    wifiOfflineTracking = false;
    if (wifiRestartAttempted && runtimePreferencesReady &&
        runtimePreferences.putBool("wifi_rst", false) == 1) {
      wifiRestartAttempted = false;
    }
    return;
  }
  if (!runtimePreferencesReady || wifiRestartAfterSec == 0 || wifiRestartAttempted) return;
  if (!wifiOfflineTracking) {
    wifiOfflineSinceMs = millis();
    wifiOfflineTracking = true;
    return;
  }
  if (millis() - wifiOfflineSinceMs < (uint32_t)wifiRestartAfterSec * 1000UL) return;

  wifiRestartAttempted = true;
  if (runtimePreferences.putBool("wifi_rst", true) == 1) {
    LOG_WARN("Wi-Fi disconnected for %u s; restarting receiver once until Wi-Fi returns",
             wifiRestartAfterSec);
    delay(100);
    ESP.restart();
  }
  LOG_ERROR("Receiver restart skipped; could not persist the one-shot guard");
}

static void logDiagnostics() {
  if (millis() - lastDiagnosticsMs < 30000UL) return;
  lastDiagnosticsMs = millis();
  const bool wifiConnected = WiFi.status() == WL_CONNECTED;
  LOG_INFO("Status WiFi=%s RSSI=%d dBm WiFi drops=%lu MQTT=%s state=%s(%d) connect=%lu ms attempts=%lu failures=%lu drops=%lu LoRa=%s age=%lu s rx=%lu lost=%lu",
           wifiConnected ? "up" : "down", wifiConnected ? WiFi.RSSI() : 0,
           (unsigned long)wifiDisconnects, mqtt.connected() ? "up" : "down",
           mqttStateName(lastMqttState), lastMqttState,
           (unsigned long)lastMqttConnectDurationMs, (unsigned long)mqttConnectAttempts,
           (unsigned long)mqttConnectFailures, (unsigned long)mqttDisconnects,
           seenPacket ? "seen" : "none",
           seenPacket ? (unsigned long)((millis() - lastPacketMs) / 1000) : 0,
           (unsigned long)packets, (unsigned long)lostPackets);
}

static void checkNtpSync() {
  if (!ntpStarted || ntpSyncLogged || millis() - lastNtpSyncCheckMs < 1000UL) return;
  lastNtpSyncCheckMs = millis();
  time_t now;
  time(&now);
  if (now >= 1704067200) {
    ntpSyncLogged = true;
    LOG_INFO("NTP time synchronized; local timestamps active");
  }
}

// ---------------------------------------------------------------------------

void setup() {
  Serial.begin(LOG_BAUD);
  pinMode(0, INPUT_PULLUP);  // DevKit BOOT button: hold while running to re-enter network setup
  loadRuntimeSettings();
  const bool haveNetworkSettings = loadNetworkSettings();
  snprintf(base, sizeof(base), MQTT_BASE_TOPIC "/%04x", NETWORK_ID);
  snprintf(nodeId, sizeof(nodeId), MQTT_BASE_TOPIC "_%04x", NETWORK_ID);
  LOG_INFO("LoRa P1 receiver (DX-LR22), network 0x%04X, topics %s/...", NETWORK_ID, base);

  Serial1.setRxBufferSize(1024);
  lr22Port.begin();
  delay(500);  // module start-up
  if (lr22.configure(LR22_SETTINGS, sizeof(LR22_SETTINGS) / sizeof(LR22_SETTINGS[0]))) {
    LOG_INFO("LR22 ready (%u setting(s) changed)", lr22.changedCount());
  } else {
    LOG_WARN("LR22 not answering; listening anyway with its current settings");
  }

  if (!haveNetworkSettings) {
    if (!startProvisioningPortal()) {
      delay(5000);
      ESP.restart();
    }
    return;
  }

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(!disableWifiPowerSave);
  WiFi.setHostname(OTA_HOSTNAME);
  WiFi.setAutoReconnect(true);
  LOG_INFO("Connecting to configured Wi-Fi network");
  WiFi.begin(networkSettings.wifiSsid, networkSettings.wifiPassword);

  mqtt.setServer(networkSettings.mqttHost, networkSettings.mqttPort);
  mqtt.setBufferSize(1024);  // discovery payloads are ~600 bytes
  mqtt.setSocketTimeout(mqttSocketTimeoutSec);
  mqtt.setCallback(onMqttMessage);

  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(networkSettings.adminPassword);
  ArduinoOTA.begin();
  startConfigServer();
}

void loop() {
  if (provisioningMode) {
    captiveDns.processNextRequest();
    configServer.handleClient();
    serviceRadio();
    logDiagnostics();
    delay(2);
    return;
  }

  static bool wasConnected = false;
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected != wasConnected) {
    wasConnected = connected;
    if (connected) {
      configTzTime(LOCAL_TIMEZONE, NTP_SERVER, "time.cloudflare.com");
      ntpStarted = true;
      LOG_INFO("Started NTP sync using %s; local timezone rule=%s", NTP_SERVER, LOCAL_TIMEZONE);
      LOG_INFO("Wi-Fi connected IP=%s RSSI=%d dBm", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    } else {
      wifiDisconnects++;
      LOG_WARN("Wi-Fi disconnected; total disconnects=%lu", (unsigned long)wifiDisconnects);
    }
  }

  ArduinoOTA.handle();
  serviceRadio();
  if (configServerEnabled) configServer.handleClient();
  serviceNetwork();
  serviceSetupButton();
  checkTimeouts();
  checkWifiRecovery();
  checkRadioRecovery();
  checkMqttRecovery();
  logDiagnostics();
  checkNtpSync();
  delay(2);
}
