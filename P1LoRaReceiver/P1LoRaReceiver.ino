// Receiver: ESP32-WROOM + DX-LR22. Receives meter readings over LoRa and publishes them to
// MQTT with Home Assistant discovery. The entities keep the names of the ESPHome project
// (device "Electricity meter": sensor.electricity_meter_power, ..._energy_total, ...), so its
// homeassistant/configuration.yaml and dashboard.yaml work unchanged.
#include <Arduino.h>
#include <ArduinoOTA.h>
#include <DNSServer.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_arduino_version.h>
#include <esp_timer.h>

#if ESP_ARDUINO_VERSION < ESP_ARDUINO_VERSION_VAL(3, 3, 12)
#error "The authenticated management UI requires ESP32 Arduino core 3.3.12 or newer"
#endif

#include "config.h"
#include "lr22.h"
#include "lr22_esp32.h"
#include "management_logic.h"
#include "p1_packet.h"
#include "receiver_logic.h"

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
    {"wifi_rssi", "Wi-Fi RSSI", -1, "dBm", "signal_strength", "measurement", 0, true},
    {"p1_crc_errors", "P1 CRC errors", -1, nullptr, nullptr, "total_increasing", 0, true},
    {"uptime", "Uptime", -1, "s", "duration", "measurement", 0, true},
};

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
static WiFiClient wifiClient;
static PubSubClient mqtt(wifiClient);
static Preferences settings;
static DNSServer captiveDns;
static WebServer management(80);
static const char SETUP_AP_PASSWORD[] = "Zat-Setup-2026!";
static String wifiSsid;
static String wifiPassword;
static String adminPassword;
static String mqttHost;
static uint16_t mqttPort = 1883;
static String mqttUser;
static String mqttPassword;
static String otaHostname;
static String otaPassword;
static String csrfToken;
static char base[32];       // p1lora/a101
static char nodeId[24];     // p1lora_a101

static LR22SerialPort lr22Port(Serial1, Serial);
static LR22 lr22(lr22Port);
// DRSSI on: the module appends one RSSI byte to every received packet
static const LR22Setting LR22_SETTINGS[] = {LR22_COMMON_SETTINGS, {"DRSSI", "1", false}};
static ReceiverState receiverState;
static bool discoveryDue = true;
static uint32_t lastMqttAttemptMs = 0;
static uint32_t lastAvailabilityMs = 0;
static uint32_t lastWifiDiagMs = 0;
static uint32_t wifiDownSinceMs = 0;
static uint32_t mqttDownSinceMs = 0;
static uint32_t wifiLostSinceMs = 0;
static uint32_t portalIdleSinceMs = 0;
static uint32_t setupButtonSinceMs = 0;
static uint16_t wifiRebootMinutes = 5;
static uint16_t mqttRebootMinutes = 5;
static uint16_t mqttSensorGraceSeconds = 120;
static bool wifiDownTracking = false;
static bool mqttDownTracking = false;
static bool retainedSensorStatesCleared = false;
static bool portalActive = false;
static bool managementStarted = false;
static bool otaStarted = false;
static bool setupButtonTracking = false;
static bool setupButtonHandled = false;
// Availability topics are retained; republish them so HA recovers if the broker loses them
static const uint32_t AVAILABILITY_REPUBLISH_MS = 30000;
static uint32_t packets = 0;
static uint32_t lostPackets = 0;
static int32_t lastSeq = -1;

// ---------------------------------------------------------------------------
// MQTT helpers
// ---------------------------------------------------------------------------
static void topic(char *out, size_t size, const char *suffix) {
  snprintf(out, size, "%s/%s", base, suffix);
}

static void publish(const char *suffix, const char *payload) {
  char t[64];
  topic(t, sizeof(t), suffix);
  mqtt.publish(t, payload, true);  // retained availability state
}

static void publishSensorState(const char *suffix, const char *payload) {
  char t[64];
  topic(t, sizeof(t), suffix);
  mqtt.publish(t, payload, false);  // HA restores sensor history; expire_after needs live updates
}

static void clearRetainedSensorStatesIfReady() {
  if (retainedSensorStatesCleared || !receiverState.hasLatestReading || !mqtt.connected()) return;
  for (const Entity &e : ENTITIES) {
    char t[64];
    topic(t, sizeof(t), e.key);
    if (!mqtt.publish(t, "", true)) return;
  }
  char t[64];
  topic(t, sizeof(t), "link");
  if (!mqtt.publish(t, "", true)) return;
  topic(t, sizeof(t), "wifi");
  if (!mqtt.publish(t, "", true)) return;
  settings.putBool("ha_migrated", true);
  retainedSensorStatesCleared = true;
}

static void publishUptime() {
  char seconds[24];
  snprintf(seconds, sizeof(seconds), "%llu",
           (unsigned long long)(esp_timer_get_time() / 1000000ULL));
  publishSensorState("uptime", seconds);
}

static void publishWifiRssi() {
  if (WiFi.status() != WL_CONNECTED) return;
  char value[16];
  snprintf(value, sizeof(value), "%d", WiFi.RSSI());
  publishSensorState("wifi_rssi", value);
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
  char availMeter[64];
  topic(availMeter, sizeof(availMeter), "meter");

  static char payload[900];
  char cfgTopic[128], stateTopic[64];
  const char *device =
      "\"dev\":{\"ids\":[\"%s\"],\"name\":\"" HA_DEVICE_NAME
      "\",\"mf\":\"DIY\",\"mdl\":\"LoRa P1 reader (Kaifa 3-phase)\"}";
  char deviceJson[160];
  snprintf(deviceJson, sizeof(deviceJson), device, nodeId);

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
    if (e.diagnostic) n += snprintf(payload + n, sizeof(payload) - n, ",\"ent_cat\":\"diagnostic\"");
    else n += snprintf(payload + n, sizeof(payload) - n, ",\"avty_t\":\"%s\"", availMeter);
    n += snprintf(payload + n, sizeof(payload) - n, ",\"expire_after\":%u", mqttSensorGraceSeconds);
    snprintf(payload + n, sizeof(payload) - n, ",%s}", deviceJson);
    mqtt.publish(cfgTopic, payload, true);
  }

  // LoRa link: on while packets (data or status) arrive from the transmitter
  topic(stateTopic, sizeof(stateTopic), "link");
  snprintf(cfgTopic, sizeof(cfgTopic), HA_DISCOVERY_PREFIX "/binary_sensor/%s/link/config", nodeId);
  snprintf(payload, sizeof(payload),
           "{\"name\":\"LoRa link\",\"uniq_id\":\"%s_link\",\"stat_t\":\"%s\",\"dev_cla\":"
           "\"connectivity\",\"ent_cat\":\"diagnostic\",\"expire_after\":%u,%s}",
           nodeId, stateTopic, mqttSensorGraceSeconds, deviceJson);
  mqtt.publish(cfgTopic, payload, true);

  topic(stateTopic, sizeof(stateTopic), "wifi");
  snprintf(cfgTopic, sizeof(cfgTopic), HA_DISCOVERY_PREFIX "/binary_sensor/%s/wifi_link/config", nodeId);
  snprintf(payload, sizeof(payload),
           "{\"name\":\"Wi-Fi link\",\"uniq_id\":\"%s_wifi_link\",\"stat_t\":\"%s\","
           "\"dev_cla\":\"connectivity\",\"ent_cat\":\"diagnostic\",\"pl_on\":\"online\","
           "\"pl_off\":\"offline\",\"expire_after\":%u,%s}",
           nodeId, stateTopic, mqttSensorGraceSeconds, deviceJson);
  mqtt.publish(cfgTopic, payload, true);

  topic(stateTopic, sizeof(stateTopic), "bridge");
  snprintf(cfgTopic, sizeof(cfgTopic), HA_DISCOVERY_PREFIX "/binary_sensor/%s/mqtt_link/config", nodeId);
  snprintf(payload, sizeof(payload),
           "{\"name\":\"MQTT link\",\"uniq_id\":\"%s_mqtt_link\",\"stat_t\":\"%s\","
           "\"dev_cla\":\"connectivity\",\"ent_cat\":\"diagnostic\",\"pl_on\":\"online\","
           "\"pl_off\":\"offline\",\"expire_after\":%u,%s}",
           nodeId, stateTopic, mqttSensorGraceSeconds, deviceJson);
  mqtt.publish(cfgTopic, payload, true);

  publish("meter", receiverState.meterOnline ? "online" : "offline");
  publishSensorState("link", receiverState.linkOn ? "ON" : "OFF");
  publishSensorState("wifi", "online");
  publishUptime();
  publishWifiRssi();
  Serial.println(F("MQTT discovery published"));
}

static void onMqttMessage(char *t, byte *payload, unsigned int length) {
  // Home Assistant restarted: send discovery again
  if (strcmp(t, HA_DISCOVERY_PREFIX "/status") == 0 && length == 6 &&
      memcmp(payload, "online", 6) == 0) {
    discoveryDue = true;
  }
}

static void logWifiDiagnostics() {
  const String ip = WiFi.localIP().toString();
  const String gateway = WiFi.gatewayIP().toString();
  Serial.printf("WiFi status=%d RSSI=%d dBm IP=%s gateway=%s\n", (int)WiFi.status(),
                WiFi.RSSI(), ip.c_str(), gateway.c_str());
}

static bool isPortalClient() {
  const WiFiClient client = management.client();
  const IPAddress ip = client.remoteIP();
  return portalActive && client.localIP() == WiFi.softAPIP() && ip[0] == 192 && ip[1] == 168 &&
         ip[2] == 4;
}

static bool requireAdmin() {
  if (adminPassword.length() >= 12 && management.authenticate("admin", adminPassword.c_str())) {
    return true;
  }
  if (adminPassword.length() >= 12) {
    management.requestAuthentication(DIGEST_AUTH, "Zat receiver");
  } else {
    management.send(403, "text/plain", "Use the protected setup access point to complete onboarding.");
  }
  return false;
}

static String makeCsrfToken() {
  char token[17];
  snprintf(token, sizeof(token), "%08lx%08lx", (unsigned long)esp_random(),
           (unsigned long)esp_random());
  return String(token);
}

static bool validCsrf() {
  return csrfToken.length() == 16 && management.arg("csrf") == csrfToken;
}

static void appendManagementStyles(String &html) {
  html += F("<style>:root{font-family:system-ui,-apple-system,'Segoe UI',sans-serif;color:#1d2b36;background:#f4f7f9;color-scheme:light}*{box-sizing:border-box}body{margin:0;padding:28px 16px}main{max-width:760px;margin:0 auto}.eyebrow{font-size:11px;font-weight:700;letter-spacing:.12em;color:#487a73;margin:0 0 8px}h1{font-size:27px;line-height:1.2;margin:0}.intro{margin:9px 0 0;color:#61717c;line-height:1.5}.card{background:#fff;border:1px solid #dbe3e7;border-radius:12px;padding:20px;margin:16px 0;box-shadow:0 4px 14px #18323d0a}h2{font-size:16px;margin:0 0 14px}h3{font-size:14px;margin:22px 0 6px}.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(145px,1fr));gap:10px}.metric{padding:12px;background:#f7f9fa;border-radius:8px}.metric-label{display:block;color:#60717a;font-size:12px;margin-bottom:5px}.metric-value{display:block;font-size:18px;font-weight:650;overflow-wrap:anywhere}.hint{font-size:13px;line-height:1.5;color:#64737c;margin:10px 0 0}.field{display:block;font-size:14px;font-weight:600;margin:14px 0}.field small{display:block;font-size:12px;font-weight:400;color:#64737c;margin-top:5px}input{width:100%;max-width:360px;display:block;margin-top:6px;padding:10px 11px;border:1px solid #bdcbd0;border-radius:7px;background:white;color:inherit;font:inherit}input:focus{outline:2px solid #3a8d82;outline-offset:1px}.check{display:flex;align-items:center;gap:9px}.check input{width:16px;margin:0}button{border:0;border-radius:7px;padding:10px 15px;background:#256f68;color:white;font:inherit;font-weight:650;cursor:pointer}button:hover{background:#1b5a55}a{color:#17695f}@media(max-width:480px){body{padding:20px 12px}.card{padding:16px}h1{font-size:24px}}</style>");
}

static void appendHtmlEscaped(String &html, const String &value) {
  for (size_t i = 0; i < value.length(); i++) {
    switch (value[i]) {
      case '&': html += F("&amp;"); break;
      case '<': html += F("&lt;"); break;
      case '>': html += F("&gt;"); break;
      case '"': html += F("&quot;"); break;
      case '\'': html += F("&#39;"); break;
      default: html += value[i]; break;
    }
  }
}

static void appendConfigurationForm(String &html, bool onboarding) {
  html += F("<form method='post' action='/config'><input type='hidden' name='csrf' value='");
  html += csrfToken;
  html += F("'><h3>Wi-Fi</h3><label class='field'>Network name<input name='ssid' maxlength='32' value='");
  appendHtmlEscaped(html, wifiSsid);
  html += F("'><small>Leave blank to disable Wi-Fi. Changing networks keeps the saved password.</small></label><label class='field'>Wi-Fi password<input type='password' name='wifiPassword' maxlength='64' autocomplete='new-password'><small>Leave blank to keep it; use the checkbox to clear it.</small></label><label class='field check'><input type='checkbox' name='clearWifiPassword' value='1'>Clear saved Wi-Fi password</label>");
  html += F("<h3>MQTT broker</h3><label class='field'>Host or IP<input name='mqttHost' maxlength='253' value='");
  appendHtmlEscaped(html, mqttHost);
  html += F("'><small>Leave blank to disable MQTT.</small></label><label class='field'>Port<input type='number' name='mqttPort' min='1' max='65535' value='");
  html += String(mqttPort);
  html += F("'></label><label class='field'>Username<input name='mqttUser' maxlength='64' value='");
  appendHtmlEscaped(html, mqttUser);
  html += F("'><small>Leave blank for anonymous broker access.</small></label><label class='field'>Password<input type='password' name='mqttPassword' maxlength='64' autocomplete='new-password'><small>Leave blank to keep it; use the checkbox to clear it.</small></label><label class='field check'><input type='checkbox' name='clearMqttPassword' value='1'>Clear saved MQTT password</label>");
  html += F("<h3>Arduino OTA</h3><label class='field'>OTA hostname<input name='otaHostname' maxlength='32' value='");
  appendHtmlEscaped(html, otaHostname);
  html += F("'></label><label class='field'>OTA password<input type='password' name='otaPassword' minlength='12' maxlength='64' autocomplete='new-password'><small>Set 12–64 characters to enable OTA; leave blank to keep it.</small></label><label class='field check'><input type='checkbox' name='clearOtaPassword' value='1'>Clear password and disable OTA</label>");
  html += F("<h3>Management login</h3><label class='field'>Admin password<input type='password' name='adminPassword' minlength='12' maxlength='64' autocomplete='new-password'");
  if (onboarding) html += F(" required");
  html += onboarding ? F("><small>Required; use 12–64 characters.</small></label>")
                    : F("><small>Leave blank to keep the current password.</small></label>");
  html += F("<button>Save configuration</button></form>");
}

static String defaultOtaHostname() {
  char hostname[24];
  snprintf(hostname, sizeof(hostname), "zat-rx-%04x", NETWORK_ID);
  return String(hostname);
}

static void setupPage() {
  if (!isPortalClient()) {
    management.send(403, "text/plain", "Wi-Fi credentials can only be changed through the protected setup access point.");
    return;
  }
  keepCsrfToken(csrfToken, makeCsrfToken());
  String html = F("<!doctype html><html lang='en'><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'><title>Zat receiver setup</title>");
  appendManagementStyles(html);
  html += F("<body><main><header><p class='eyebrow'>ZAT / RECEIVER</p><h1>Receiver setup</h1><p class='intro'>Configure Wi-Fi, MQTT, OTA, and the management login.</p></header><section class='card'><h2>Device configuration</h2>");
  appendConfigurationForm(html, adminPassword.length() < 12);
  html += F("</section></main></body></html>");
  management.sendHeader("Cache-Control", "no-store");
  management.send(200, "text/html", html);
}

static void saveConfiguration() {
  const bool portalClient = isPortalClient();
  if (!portalClient && !requireAdmin()) return;
  if (!validCsrf()) {
    management.send(403, "text/plain", "Refresh the page and retry.");
    return;
  }
  const String newAdminPassword = management.arg("adminPassword");
  if ((newAdminPassword.length() > 0 && newAdminPassword.length() < 12) ||
      newAdminPassword.length() > 64 || (adminPassword.length() < 12 && newAdminPassword.length() < 12)) {
    management.send(400, "text/plain", "Management password must be 12 to 64 characters.");
    return;
  }
  const String newSsid = management.arg("ssid");
  const String enteredWifiPassword = management.arg("wifiPassword");
  const String newMqttHost = management.arg("mqttHost");
  const String newMqttUser = management.arg("mqttUser");
  const String enteredMqttPassword = management.arg("mqttPassword");
  String newOtaHostname = management.arg("otaHostname");
  const String enteredOtaPassword = management.arg("otaPassword");
  uint16_t newMqttPort;
  if (newSsid.length() > 32 || enteredWifiPassword.length() > 64 ||
      newMqttUser.length() > 64 || enteredMqttPassword.length() > 64 ||
      !validHost(newMqttHost.c_str(), 253) ||
      !parseMqttPort(management.arg("mqttPort").c_str(), newMqttPort)) {
    management.send(400, "text/plain", "Check Wi-Fi and MQTT fields and limits.");
    return;
  }
  if (newOtaHostname.length() == 0) newOtaHostname = defaultOtaHostname();
  if (!validOtaHostname(newOtaHostname.c_str()) || enteredOtaPassword.length() > 64 ||
      (enteredOtaPassword.length() > 0 && enteredOtaPassword.length() < 12)) {
    management.send(400, "text/plain", "OTA hostname is invalid or OTA password must be 12 to 64 characters.");
    return;
  }

  const bool ssidChanged = configValueChanged(wifiSsid, newSsid);
  const String newWifiPassword = passwordAfterEdit(
      wifiPassword, enteredWifiPassword, management.hasArg("clearWifiPassword"));

  bool configurationChanged = false;
  if (ssidChanged) {
    wifiSsid = newSsid;
    settings.putString("ssid", wifiSsid);
    configurationChanged = true;
  }
  if (configValueChanged(wifiPassword, newWifiPassword)) {
    wifiPassword = newWifiPassword;
    settings.putString("wifi", wifiPassword);
    configurationChanged = true;
  }
  if (newAdminPassword.length() > 0 && configValueChanged(adminPassword, newAdminPassword)) {
    adminPassword = newAdminPassword;
    settings.putString("admin", adminPassword);
    configurationChanged = true;
  }
  if (configValueChanged(mqttHost, newMqttHost)) {
    mqttHost = newMqttHost;
    settings.putString("mqtt_host", mqttHost);
    configurationChanged = true;
  }
  if (configValueChanged(mqttPort, newMqttPort)) {
    mqttPort = newMqttPort;
    settings.putUShort("mqtt_port", mqttPort);
    configurationChanged = true;
  }
  if (configValueChanged(mqttUser, newMqttUser)) {
    mqttUser = newMqttUser;
    settings.putString("mqtt_user", mqttUser);
    configurationChanged = true;
  }
  const String newMqttPassword = passwordAfterEdit(
      mqttPassword, enteredMqttPassword, management.hasArg("clearMqttPassword"));
  if (configValueChanged(mqttPassword, newMqttPassword)) {
    mqttPassword = newMqttPassword;
    settings.putString("mqtt_pass", mqttPassword);
    configurationChanged = true;
  }
  if (configValueChanged(otaHostname, newOtaHostname)) {
    otaHostname = newOtaHostname;
    settings.putString("ota_host", otaHostname);
    configurationChanged = true;
  }
  const String newOtaPassword = passwordAfterEdit(
      otaPassword, enteredOtaPassword, management.hasArg("clearOtaPassword"));
  if (configValueChanged(otaPassword, newOtaPassword)) {
    otaPassword = newOtaPassword;
    settings.putString("ota_pass", otaPassword);
    configurationChanged = true;
  }

  management.sendHeader("Cache-Control", "no-store");
  if (!configurationChanged) {
    management.sendHeader("Location", "/", true);
    management.send(303, "text/plain", "No configuration changes; settings unchanged.");
    return;
  }

  management.send(200, "text/html",
                  F("<!doctype html><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
                    "<meta http-equiv='refresh' content='15;url=/'><title>Zat receiver restarting</title>"
                    "<p>Configuration saved. The receiver is restarting; this page will reopen automatically.</p>"
                    "<p>If you changed Wi-Fi networks, reconnect to that network first.</p><a href='/'>Try now</a>"
                    "<script>async function reconnect(){try{const r=await fetch('/',{cache:'no-store'});"
                    "if(r.status===200||r.status===401){location.replace('/');return}}catch(e){}"
                    "setTimeout(reconnect,2000)}setTimeout(reconnect,3000)</script>"));
  delay(250);
  ESP.restart();
}

static void managementPage() {
  if (adminPassword.length() < 12) {
    if (isPortalClient()) setupPage();
    else management.send(403, "text/plain", "Complete onboarding through the protected setup access point.");
    return;
  }
  if (!requireAdmin()) return;
  keepCsrfToken(csrfToken, makeCsrfToken());
  const bool wifiConnected = WiFi.status() == WL_CONNECTED;
  String html = F("<!doctype html><html lang='en'><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'><title>Zat receiver</title>");
  appendManagementStyles(html);
  html += F("<body><main><header><p class='eyebrow'>ZAT / RECEIVER</p><h1>Receiver status</h1><p class='intro'>Connection health, LoRa activity, and recovery settings.</p></header><section class='card'><h2>Connections</h2><div class='grid'><div class='metric'><span class='metric-label'>Wi-Fi</span><strong class='metric-value'>");
  html += wifiConnected ? F("Connected") : F("Disconnected");
  html += F("</strong></div><div class='metric'><span class='metric-label'>MQTT</span><strong class='metric-value'>");
  if (mqttHost.length() == 0) html += F("Not configured");
  else html += mqtt.connected() ? F("Connected") : F("Disconnected");
  html += F("</strong></div><div class='metric'><span class='metric-label'>Wi-Fi signal</span><strong class='metric-value'>");
  if (wifiConnected) {
    html += String(WiFi.RSSI());
    html += F(" dBm");
  } else {
    html += F("—");
  }
  html += F("</strong></div><div class='metric'><span class='metric-label'>Network IP</span><strong class='metric-value'>");
  html += wifiConnected ? WiFi.localIP().toString() : String(F("Not connected"));
  char uptimeText[32];
  formatUptime(uptimeText, sizeof(uptimeText), esp_timer_get_time() / 1000000ULL);
  html += F("</strong></div></div><p class='hint'>Uptime: ");
  html += uptimeText;
  html += F("</p></section><section class='card'><h2>LoRa activity</h2><div class='grid'><div class='metric'><span class='metric-label'>Packets received</span><strong class='metric-value'>");
  html += String(packets);
  html += F("</strong></div><div class='metric'><span class='metric-label'>Packets lost</span><strong class='metric-value'>");
  html += String(lostPackets);
  html += F("</strong></div><div class='metric'><span class='metric-label'>Last LoRa RSSI</span><strong class='metric-value'>");
  if (receiverState.hasLastRssi) {
    html += String(receiverState.lastRssiDbm);
    html += F(" dBm");
  } else {
    html += F("—");
  }
  html += F("</strong></div></div><p class='hint'>Last packet: ");
  if (receiverState.lastPacketMs) {
    html += String((uint32_t)(millis() - receiverState.lastPacketMs) / 1000);
    html += F(" s ago");
  } else {
    html += F("never");
  }
  html += F("</p></section><section class='card'><h2>Device configuration</h2><p class='hint'>Only changed fields are saved. Passwords are never shown. Form submissions use HTTP without TLS; use only on a trusted network. Saving changes restarts the receiver.</p>");
  appendConfigurationForm(html, false);
  html += F("</section><section class='card'><h2>Connection recovery</h2><p class='hint'>Restart the receiver after a sustained Wi-Fi or configured MQTT outage. Set a timer to 0 to disable it.</p><form method='post' action='/settings'><input type='hidden' name='csrf' value='");
  html += csrfToken;
  html += F("'><label class='field'>Wi-Fi outage<input type='number' name='wifi' min='0' max='120' value='");
  html += String(wifiRebootMinutes);
  html += F("'><small>Minutes before restart; 0 disables this timer.</small></label><label class='field'>MQTT outage<input type='number' name='mqtt' min='0' max='120' value='");
  html += String(mqttRebootMinutes);
  html += F("'><small>Minutes before restart; 0 disables this timer.</small></label><label class='field'>MQTT sensor grace period<input type='number' name='grace' min='10' max='600' value='");
  html += String(mqttSensorGraceSeconds);
  html += F("'><small>Keep Home Assistant values through short MQTT gaps; stale values expire after this many seconds (10–600).</small></label><button>Save settings</button></form></section><p class='hint'>If the receiver is offline, hold BOOT for 2 seconds to open the setup portal.</p></main></body></html>");
  management.sendHeader("Cache-Control", "no-store");
  management.sendHeader("X-Content-Type-Options", "nosniff");
  management.sendHeader("Referrer-Policy", "no-referrer");
  management.send(200, "text/html", html);
}

static void saveManagementSettings() {
  if (!requireAdmin()) return;
  if (!validCsrf()) {
    management.send(403, "text/plain", "Refresh the management page and retry.");
    return;
  }
  uint16_t wifiMinutes, mqttMinutes, graceSeconds;
  if (!parseTimeoutMinutes(management.arg("wifi").c_str(), wifiMinutes) ||
      !parseTimeoutMinutes(management.arg("mqtt").c_str(), mqttMinutes) ||
      !parseSensorGraceSeconds(management.arg("grace").c_str(), graceSeconds)) {
    management.send(400, "text/plain", "Reboot timers must be 0–120 minutes; MQTT sensor grace must be 10–600 seconds.");
    return;
  }
  const bool graceChanged = mqttSensorGraceSeconds != graceSeconds;
  wifiRebootMinutes = wifiMinutes;
  mqttRebootMinutes = mqttMinutes;
  mqttSensorGraceSeconds = graceSeconds;
  settings.putUShort("wifi_reboot", wifiMinutes);
  settings.putUShort("mqtt_reboot", mqttMinutes);
  settings.putUShort("mqtt_grace", graceSeconds);
  if (graceChanged) discoveryDue = true;
  management.sendHeader("Location", "/", true);
  management.send(303, "text/plain", "Saved.");
}

static void startManagement() {
  management.on("/", HTTP_GET, managementPage);
  management.on("/setup", HTTP_GET, setupPage);
  management.on("/config", HTTP_POST, saveConfiguration);
  management.on("/settings", HTTP_POST, saveManagementSettings);
  management.onNotFound([]() {
    management.sendHeader("Location", "/", true);
    management.send(302, "text/plain", "Open the Zat management page.");
  });
  management.begin();
  managementStarted = true;
}

static void startCaptivePortal() {
  if (portalActive) return;
  char ssid[32];
  snprintf(ssid, sizeof(ssid), "Zat-RX-%04X", NETWORK_ID);
  WiFi.mode(WIFI_AP_STA);
  if (WiFi.softAP(ssid, SETUP_AP_PASSWORD)) {
    portalActive = true;
    captiveDns.start(53, "*", WiFi.softAPIP());
    Serial.printf("Setup AP %s started\n", ssid);
  } else {
    Serial.println(F("Could not start setup AP"));
  }
}

static void serviceManagement() {
  const uint32_t now = millis();
  if (digitalRead(0) == LOW) {
    if (!setupButtonTracking) {
      setupButtonTracking = true;
      setupButtonSinceMs = now;
      setupButtonHandled = false;
    } else if (!setupButtonHandled && now - setupButtonSinceMs >= 2000) {
      setupButtonHandled = true;
      startCaptivePortal();
    }
  } else {
    setupButtonTracking = false;
    setupButtonHandled = false;
  }
  if (!managementStarted) startManagement();
  if (portalActive) captiveDns.processNextRequest();
  management.handleClient();
  if (portalActive && adminPassword.length() >= 12 && WiFi.status() == WL_CONNECTED) {
    if (WiFi.softAPgetStationNum() == 0) {
      if (portalIdleSinceMs == 0) portalIdleSinceMs = millis();
      if (millis() - portalIdleSinceMs >= 60000) {
        captiveDns.stop();
        WiFi.softAPdisconnect(true);
        WiFi.mode(WIFI_STA);
        portalActive = false;
        portalIdleSinceMs = 0;
      }
    } else {
      portalIdleSinceMs = 0;
    }
  }
}

static void checkNetworkWatchdogs() {
  const uint32_t now = millis();
  if (wifiSsid.length() == 0) {
    wifiDownTracking = false;
    mqttDownTracking = false;
    wifiDownSinceMs = 0;
    mqttDownSinceMs = 0;
    return;
  }
  const bool wifiConnected = WiFi.status() == WL_CONNECTED;
  const bool mqttConfigured = mqttHost.length() > 0;
  if (wifiConnected) {
    wifiDownTracking = false;
    mqttDownTracking = mqttConfigured && !mqtt.connected();
    if (mqttDownTracking && mqttDownSinceMs == 0) mqttDownSinceMs = now;
    if (!mqttDownTracking) mqttDownSinceMs = 0;
  } else {
    mqttDownTracking = false;
    mqttDownSinceMs = 0;
    if (!wifiDownTracking) wifiDownSinceMs = now;
    wifiDownTracking = true;
  }
  if (portalActive &&
      (adminPassword.length() < 12 || WiFi.softAPgetStationNum() > 0)) return;
  if (wifiDownTracking && timeoutElapsed(now, wifiDownSinceMs, (uint32_t)wifiRebootMinutes * 60000UL)) {
    Serial.println(F("Wi-Fi unavailable past reboot timeout; restarting"));
    delay(50);
    ESP.restart();
  }
  if (mqttDownTracking && timeoutElapsed(now, mqttDownSinceMs, (uint32_t)mqttRebootMinutes * 60000UL)) {
    Serial.println(F("MQTT unavailable past reboot timeout; restarting"));
    delay(50);
    ESP.restart();
  }
}

static void publishReading(const P1Packet &packet);

static void serviceNetwork() {
  if (WiFi.status() != WL_CONNECTED || mqttHost.length() == 0) return;  // Wi-Fi reconnects by itself
  if (!mqtt.connected()) {
    if (millis() - lastMqttAttemptMs < 5000 && lastMqttAttemptMs != 0) return;
    lastMqttAttemptMs = millis();
    char will[64];
    topic(will, sizeof(will), "bridge");
    Serial.print(F("MQTT connecting... "));
    const bool connected = mqttUser.length() == 0 && mqttPassword.length() == 0
                               ? mqtt.connect(nodeId, will, 0, true, "offline")
                               : mqtt.connect(nodeId, mqttUser.c_str(), mqttPassword.c_str(), will,
                                              0, true, "offline");
    if (connected) {
      Serial.println(F("ok"));
      clearRetainedSensorStatesIfReady();
      publish("bridge", "online");
      publishSensorState("wifi", "online");
      mqtt.subscribe(HA_DISCOVERY_PREFIX "/status");
      discoveryDue = true;
    } else {
      Serial.print(F("failed, state "));
      Serial.println(mqtt.state());
      logWifiDiagnostics();
      return;
    }
  }
  mqtt.loop();
  if (discoveryDue) {
    discoveryDue = false;
    publishDiscovery();
    if (receiverState.meterOnline && receiverState.hasLatestReading) {
      if (receiverState.hasLastRssi) {
        char value[16];
        snprintf(value, sizeof(value), "%d", receiverState.lastRssiDbm);
        publishSensorState("rssi", value);
      }
      char crcErrors[16];
      snprintf(crcErrors, sizeof(crcErrors), "%u", receiverState.lastCrcErrors);
      publishSensorState("p1_crc_errors", crcErrors);
      publishReading(receiverState.latestReading);
    }
    lastAvailabilityMs = millis();
  } else if (millis() - lastAvailabilityMs >= AVAILABILITY_REPUBLISH_MS) {
    lastAvailabilityMs = millis();
    publish("bridge", "online");
    publishSensorState("wifi", "online");
    publish("meter", receiverState.meterOnline ? "online" : "offline");
    publishSensorState("link", receiverState.linkOn ? "ON" : "OFF");
    publishUptime();
    publishWifiRssi();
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
    publishSensorState(e.key, value);
  }
  if (r.has(F_ENERGY_T1) && r.has(F_ENERGY_T2) && r.has(F_ENERGY_T3)) {
    formatFixed(value, sizeof(value),
                r.value[F_ENERGY_T1] + r.value[F_ENERGY_T2] + r.value[F_ENERGY_T3], 3);
    publishSensorState("energy_total", value);
  }
  if (r.has(F_EXPORT_T1) && r.has(F_EXPORT_T2) && r.has(F_EXPORT_T3)) {
    formatFixed(value, sizeof(value),
                r.value[F_EXPORT_T1] + r.value[F_EXPORT_T2] + r.value[F_EXPORT_T3], 3);
    publishSensorState("export_total", value);
  }
}

static void handlePacket(const P1Packet &packet, int rssi) {
  if (packet.networkId != NETWORK_ID) {
    Serial.printf("RX from another network (0x%04X), ignored\n", packet.networkId);
    return;
  }

  packets++;
  if (lastSeq >= 0) {
    const uint16_t gap = (uint16_t)(packet.seq - (uint16_t)lastSeq);
    if (gap > 1 && gap < 1000) lostPackets += gap - 1;  // larger jump = transmitter restarted
  }
  lastSeq = packet.seq;
  const bool linkWasOn = receiverState.linkOn;
  const bool meterWasOnline = receiverState.meterOnline;
  receiverState.recordPacket(packet, rssi, millis());

  Serial.printf("RX seq=%u fields=0x%05lX RSSI=%d received=%lu lost=%lu\n", packet.seq,
                (unsigned long)packet.reading.present, rssi, (unsigned long)packets,
                (unsigned long)lostPackets);
  if (!mqtt.connected()) return;
  clearRetainedSensorStatesIfReady();

  char value[16];
  if (rssi != 0) {
    snprintf(value, sizeof(value), "%d", rssi);
    publishSensorState("rssi", value);
  }
  snprintf(value, sizeof(value), "%u", packet.crcErrors);
  publishSensorState("p1_crc_errors", value);
  if (!linkWasOn) {
    publishSensorState("link", "ON");
  }

  if (packet.reading.present == 0) return;  // status packet: transmitter alive, no P1 data
  publishReading(packet);
  if (!meterWasOnline) {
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
    Serial.printf("RX %u bytes, no valid packet\n", (unsigned)length);
  }
}

static void checkTimeouts() {
  const uint32_t now = millis();
  if (receiverState.meterOnline && now - receiverState.lastDataMs > METER_TIMEOUT_MS) {
    receiverState.meterOnline = false;
    Serial.println(F("No meter data: entities unavailable"));
    if (mqtt.connected()) publish("meter", "offline");
  }
  if (receiverState.linkOn && now - receiverState.lastPacketMs > LINK_TIMEOUT_MS) {
    receiverState.linkOn = false;
    Serial.println(F("LoRa link lost"));
    if (mqtt.connected()) publishSensorState("link", "OFF");
  }
}

// ---------------------------------------------------------------------------

void setup() {
  Serial.begin(LOG_BAUD);
  pinMode(0, INPUT_PULLUP);
  settings.begin("zat-rx", false);
  wifiSsid = settings.getString("ssid", "");
  wifiPassword = settings.getString("wifi", "");
  adminPassword = settings.getString("admin", "");
  mqttHost = settings.getString("mqtt_host", "");
  mqttPort = settings.getUShort("mqtt_port", 1883);
  mqttUser = settings.getString("mqtt_user", "");
  mqttPassword = settings.getString("mqtt_pass", "");
  otaHostname = settings.getString("ota_host", defaultOtaHostname());
  if (otaHostname.length() == 0) otaHostname = defaultOtaHostname();
  otaPassword = settings.getString("ota_pass", "");
  if (mqttPort == 0) mqttPort = 1883;
  wifiRebootMinutes = settings.getUShort("wifi_reboot", 5);
  mqttRebootMinutes = settings.getUShort("mqtt_reboot", 5);
  mqttSensorGraceSeconds = settings.getUShort("mqtt_grace", 120);
  retainedSensorStatesCleared = settings.getBool("ha_migrated", false);
  if (wifiRebootMinutes > 120) wifiRebootMinutes = 5;
  if (mqttRebootMinutes > 120) mqttRebootMinutes = 5;
  if (mqttSensorGraceSeconds < 10 || mqttSensorGraceSeconds > 600) mqttSensorGraceSeconds = 120;
  snprintf(base, sizeof(base), MQTT_BASE_TOPIC "/%04x", NETWORK_ID);
  snprintf(nodeId, sizeof(nodeId), MQTT_BASE_TOPIC "_%04x", NETWORK_ID);
  Serial.printf("\nLoRa P1 receiver (DX-LR22), network 0x%04X, topics %s/...\n", NETWORK_ID,
                base);

  Serial1.setRxBufferSize(1024);
  lr22Port.begin();
  delay(500);  // module start-up
  if (lr22.configure(LR22_SETTINGS, sizeof(LR22_SETTINGS) / sizeof(LR22_SETTINGS[0]))) {
    Serial.printf("LR22 ready (%u setting(s) changed)\n", lr22.changedCount());
  } else {
    Serial.println("LR22 not answering; listening anyway with its current settings");
  }

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(otaHostname.c_str());
  WiFi.setAutoReconnect(true);
  if (wifiSsid.length() > 0) WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());

  mqtt.setServer(mqttHost.c_str(), mqttPort);
  // Bound TCP connection setup separately from PubSubClient's CONNACK read timeout.
  wifiClient.setConnectionTimeout(2000);
  mqtt.setSocketTimeout(2);
  mqtt.setBufferSize(1024);  // discovery payloads are ~600 bytes
  mqtt.setCallback(onMqttMessage);

  if (otaPassword.length() >= 12) {
    ArduinoOTA.setHostname(otaHostname.c_str());
    ArduinoOTA.setPassword(otaPassword.c_str());
    ArduinoOTA.begin();
    otaStarted = true;
  } else {
    Serial.println(F("Arduino OTA disabled until a password is set in management UI"));
  }
  startManagement();
  if (adminPassword.length() < 12 || wifiSsid.length() == 0) startCaptivePortal();
}

void loop() {
  static bool wasConnected = false;
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected != wasConnected) {
    wasConnected = connected;
    if (connected) {
      Serial.print(F("WiFi connected, IP "));
      Serial.println(WiFi.localIP());
      logWifiDiagnostics();
    } else {
      Serial.println(F("WiFi disconnected"));
      if (mqtt.connected()) publishSensorState("wifi", "offline");
    }
  }
  if (connected) {
    wifiLostSinceMs = 0;
  } else {
    if (wifiLostSinceMs == 0) wifiLostSinceMs = millis();
    if (!portalActive && millis() - wifiLostSinceMs >= 30000) startCaptivePortal();
  }
  if (connected && millis() - lastWifiDiagMs >= 30000) {
    lastWifiDiagMs = millis();
    logWifiDiagnostics();
  }

  if (otaStarted) ArduinoOTA.handle();
  serviceRadio();
  serviceManagement();
  checkTimeouts();
  serviceNetwork();
  checkNetworkWatchdogs();
  delay(2);
}
