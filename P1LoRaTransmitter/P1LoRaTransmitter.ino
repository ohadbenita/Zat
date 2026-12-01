// Transmitter: ESP32-WROOM at the meter, powered from the P1 port.
// Reads DSMR telegrams from the IEC Kaifa three-phase meter on GPIO16 (UART inverted in the
// ESP32, as in the ESPHome project, so no extra parts), checks the CRC, and sends the latest
// valid reading through the DX-LR22 every TX_PERIOD_MS. WiFi and Bluetooth stay off unless
// station WiFi is enabled in the management UI.
#include <Arduino.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_arduino_version.h>

#if ESP_ARDUINO_VERSION < ESP_ARDUINO_VERSION_VAL(3, 3, 12)
#error "The authenticated management UI requires ESP32 Arduino core 3.3.12 or newer"
#endif

#include "config.h"
#include "lr22.h"
#include "lr22_esp32.h"
#include "management_logic.h"
#include "p1_packet.h"
#include "p1_telegram.h"

static LR22SerialPort lr22Port(Serial1, Serial);
static LR22 lr22(lr22Port);
static const LR22Setting LR22_SETTINGS[] = {LR22_COMMON_SETTINGS, {"DRSSI", "0", false}};

static P1TelegramParser parser;
static P1Reading latest;
static uint32_t latestMs = 0;
static uint32_t latestTelegram = 0;  // parser.telegramsOk() when `latest` was taken
static uint32_t sentTelegram = 0;    // telegram number in the last data packet
static uint32_t lastTxMs = 0;
static uint32_t lastStatusMs = 0;
static uint32_t lastCrcErrors = 0;
static uint16_t seq = 0;
static Preferences settings;
static DNSServer captiveDns;
static WebServer management(80);
static String adminPassword;
static String wifiSsid;
static String wifiPassword;
static String portalPassword;
static String csrfToken;
static uint32_t txPeriodMs = TX_PERIOD_MS;
static uint32_t p1StaleMs = P1_STALE_MS;
static uint32_t statusPeriodMs = STATUS_PERIOD_MS;
static uint32_t buttonDownSinceMs = 0;
static uint32_t portalIdleSinceMs = 0;
static bool wifiEnabled = false;
static bool portalActive = false;
static bool managementStarted = false;
static bool managementRoutesRegistered = false;
static bool wifiOffAfterResponse = false;
static bool bootButtonTracking = false;
static bool bootButtonTriggered = false;

static String newPortalPassword() {
  char password[13];
  for (int i = 0; i < 12; i++) password[i] = "0123456789abcdef"[esp_random() & 0x0f];
  password[12] = '\0';
  return String(password);
}

static bool isPortalClient() {
  const IPAddress ip = management.client().remoteIP();
  return portalActive && ip[0] == 192 && ip[1] == 168 && ip[2] == 4;
}

static bool requireAdmin() {
  if (adminPassword.length() >= 12 && management.authenticate("admin", adminPassword.c_str())) {
    return true;
  }
  if (adminPassword.length() >= 12) {
    management.requestAuthentication(DIGEST_AUTH, "Zat transmitter");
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
  html += F("<style>:root{font-family:system-ui,-apple-system,'Segoe UI',sans-serif;color:#1d2b36;background:#f4f7f9;color-scheme:light}*{box-sizing:border-box}body{margin:0;padding:28px 16px}main{max-width:760px;margin:0 auto}.eyebrow{font-size:11px;font-weight:700;letter-spacing:.12em;color:#487a73;margin:0 0 8px}h1{font-size:27px;line-height:1.2;margin:0}.intro{margin:9px 0 0;color:#61717c;line-height:1.5}.card{background:#fff;border:1px solid #dbe3e7;border-radius:12px;padding:20px;margin:16px 0;box-shadow:0 4px 14px #18323d0a}h2{font-size:16px;margin:0 0 14px}.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(145px,1fr));gap:10px}.metric{padding:12px;background:#f7f9fa;border-radius:8px}.metric-label{display:block;color:#60717a;font-size:12px;margin-bottom:5px}.metric-value{display:block;font-size:18px;font-weight:650;overflow-wrap:anywhere}.hint{font-size:13px;line-height:1.5;color:#64737c;margin:10px 0 0}.field{display:block;font-size:14px;font-weight:600;margin:14px 0}.field small{display:block;font-size:12px;font-weight:400;color:#64737c;margin-top:5px}input{width:100%;max-width:360px;display:block;margin-top:6px;padding:10px 11px;border:1px solid #bdcbd0;border-radius:7px;background:white;color:inherit;font:inherit}input:focus{outline:2px solid #3a8d82;outline-offset:1px}.check{display:flex;align-items:center;gap:9px}.check input{width:16px;margin:0}button{border:0;border-radius:7px;padding:10px 15px;background:#256f68;color:white;font:inherit;font-weight:650;cursor:pointer}button:hover{background:#1b5a55}a{color:#17695f}@media(max-width:480px){body{padding:20px 12px}.card{padding:16px}h1{font-size:24px}}</style>");
}

static void setupPortalPage();

static void managementPage() {
  if (adminPassword.length() < 12) {
    if (isPortalClient()) setupPortalPage();
    else management.send(403, "text/plain", "Complete onboarding through the protected setup access point.");
    return;
  }
  if (!requireAdmin()) return;
  csrfToken = makeCsrfToken();
  const bool wifiConnected = WiFi.status() == WL_CONNECTED;
  String html = F("<!doctype html><html lang='en'><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'><title>Zat transmitter</title>");
  appendManagementStyles(html);
  html += F("<body><main><header><p class='eyebrow'>ZAT / TRANSMITTER</p><h1>Transmitter status</h1><p class='intro'>Meter input, LoRa transmission, and local network settings.</p></header><section class='card'><h2>Device status</h2><div class='grid'><div class='metric'><span class='metric-label'>Station Wi-Fi</span><strong class='metric-value'>");
  html += wifiConnected ? F("Connected") : (wifiEnabled ? F("Connecting") : F("Off"));
  html += F("</strong></div><div class='metric'><span class='metric-label'>Network IP</span><strong class='metric-value'>");
  html += wifiConnected ? WiFi.localIP().toString() : String(F("Not connected"));
  html += F("</strong></div><div class='metric'><span class='metric-label'>Last P1 telegram</span><strong class='metric-value'>");
  if (latestTelegram) {
    html += String((uint32_t)(millis() - latestMs) / 1000);
    html += F(" s ago");
  } else {
    html += F("never");
  }
  html += F("</strong></div><div class='metric'><span class='metric-label'>P1 CRC errors</span><strong class='metric-value'>");
  html += String(parser.crcErrors());
  html += F("</strong></div><div class='metric'><span class='metric-label'>TX sequence</span><strong class='metric-value'>");
  html += String(seq);
  html += F("</strong></div></div></section><section class='card'><h2>Operating settings</h2><p class='hint'>Station Wi-Fi is optional and stays off by default.</p><form method='post' action='/settings'><input type='hidden' name='csrf' value='");
  html += csrfToken;
  html += F("'><label class='field check'><input type='checkbox' name='wifiEnabled' value='1'");
  if (wifiEnabled) html += F(" checked");
  html += F("> Enable station Wi-Fi</label><label class='field'>Transmit period<input type='number' name='tx' min='1000' max='30000' value='");
  html += String(txPeriodMs);
  html += F("'><small>Milliseconds, 1,000–30,000.</small></label><label class='field'>P1 stale threshold<input type='number' name='stale' min='5000' max='300000' value='");
  html += String(p1StaleMs);
  html += F("'><small>Milliseconds, 5,000–300,000.</small></label><label class='field'>Status packet period<input type='number' name='status' min='10000' max='600000' value='");
  html += String(statusPeriodMs);
  html += F("'><small>Milliseconds, 10,000–600,000.</small></label><button>Save settings</button></form></section><p class='hint'><a href='/setup'>Wi-Fi setup</a> is available from the protected setup AP. Hold BOOT for 2 seconds to open it.</p></main></body></html>");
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

  uint32_t newTxPeriod = txPeriodMs, newStale = p1StaleMs, newStatus = statusPeriodMs;
  if (!parseUnsignedSetting(management.arg("tx").c_str(), 1000, 30000, newTxPeriod) ||
      !parseUnsignedSetting(management.arg("stale").c_str(), 5000, 300000, newStale) ||
      !parseUnsignedSetting(management.arg("status").c_str(), 10000, 600000, newStatus)) {
    management.send(400, "text/plain", "Timing values are outside the allowed ranges.");
    return;
  }
  const bool newWifiEnabled = management.hasArg("wifiEnabled");
  if (newWifiEnabled && wifiSsid.length() == 0) {
    management.send(400, "text/plain", "Set Wi-Fi credentials through the protected setup portal first.");
    return;
  }

  txPeriodMs = newTxPeriod;
  p1StaleMs = newStale;
  statusPeriodMs = newStatus;
  settings.putUInt("tx_period", txPeriodMs);
  settings.putUInt("p1_stale", p1StaleMs);
  settings.putUInt("status_period", statusPeriodMs);
  wifiEnabled = newWifiEnabled;
  settings.putBool("wifi_enabled", wifiEnabled);
  csrfToken = "";
  management.sendHeader("Location", "/", true);
  management.send(303, "text/plain", "Saved.");

  if (wifiEnabled && wifiSsid.length() > 0) {
    WiFi.mode(portalActive ? WIFI_AP_STA : WIFI_STA);
    WiFi.setHostname("zat-transmitter");
    WiFi.setAutoReconnect(true);
    WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());
  } else {
    wifiOffAfterResponse = true;
  }
}

static void setupPortalPage() {
  if (!isPortalClient()) {
    management.send(403, "text/plain", "Wi-Fi credentials can only be changed through the protected setup access point.");
    return;
  }
  csrfToken = makeCsrfToken();
  const bool onboarding = adminPassword.length() < 12;
  String html = F("<!doctype html><html lang='en'><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'><title>Zat transmitter setup</title>");
  appendManagementStyles(html);
  html += F("<body><main><header><p class='eyebrow'>ZAT / TRANSMITTER</p><h1>Transmitter setup</h1><p class='intro'>Wi-Fi is optional. Leave it off to preserve low-power operation.</p></header><section class='card'><form method='post' action='/setup'><input type='hidden' name='csrf' value='");
  html += csrfToken;
  html += F("'><label class='field'>Management password<input type='password' name='adminPassword' minlength='12' maxlength='64'");
  if (onboarding) html += F(" required");
  html += F(">");
  html += onboarding ? F("<small>Required; use 12–64 characters.</small>")
                     : F("<small>Use 12–64 characters. Leave blank to keep the current password.</small>");
  html += F("</label><label class='field'>Wi-Fi network name<input name='ssid' maxlength='32'></label><label class='field'>Wi-Fi password<input type='password' name='wifiPassword' maxlength='64'><small>Wi-Fi credentials are entered only through this protected setup AP.</small></label><label class='field check'><input type='checkbox' name='wifiEnabled' value='1'");
  if (wifiEnabled) html += F(" checked");
  html += F("> Enable station Wi-Fi</label><button>Save setup</button></form></section></main></body></html>");
  management.sendHeader("Cache-Control", "no-store");
  management.send(200, "text/html", html);
}

static void savePortalSettings() {
  if (!isPortalClient()) {
    management.send(403, "text/plain", "Use the protected setup access point.");
    return;
  }
  if (!validCsrf()) {
    management.send(403, "text/plain", "Refresh the setup page and retry.");
    return;
  }
  const bool onboarding = adminPassword.length() < 12;
  const bool newWifiEnabled = management.hasArg("wifiEnabled");
  const String newAdminPassword = management.arg("adminPassword");
  const String newSsid = management.arg("ssid");
  const String newWifiPassword = management.arg("wifiPassword");
  if ((onboarding && newAdminPassword.length() < 12) ||
      (newAdminPassword.length() > 0 && newAdminPassword.length() < 12) ||
      newAdminPassword.length() > 64 || newSsid.length() > 32 || newWifiPassword.length() > 64) {
    management.send(400, "text/plain", "Check the password and Wi-Fi field lengths.");
    return;
  }
  if (newWifiEnabled && wifiSsid.length() == 0 && newSsid.length() == 0) {
    management.send(400, "text/plain", "Set Wi-Fi credentials before enabling station Wi-Fi.");
    return;
  }
  if (newAdminPassword.length() > 0) {
    adminPassword = newAdminPassword;
    settings.putString("admin", adminPassword);
  }
  if (newSsid.length() > 0) {
    wifiSsid = newSsid;
    wifiPassword = newWifiPassword;
    settings.putString("ssid", wifiSsid);
    settings.putString("wifi", wifiPassword);
  }
  wifiEnabled = newWifiEnabled;
  settings.putBool("wifi_enabled", wifiEnabled);
  csrfToken = "";
  management.sendHeader("Location", "/", true);
  management.send(303, "text/plain", "Saved.");
  if (wifiEnabled && wifiSsid.length() > 0) {
    WiFi.mode(WIFI_AP_STA);
    WiFi.setHostname("zat-transmitter");
    WiFi.setAutoReconnect(true);
    WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());
    Serial.println(F("Management: station Wi-Fi enabled"));
  } else {
    wifiOffAfterResponse = true;
    Serial.println(F("Management: station Wi-Fi disabled"));
  }
}

static void startManagement() {
  if (managementStarted) return;
  if (!managementRoutesRegistered) {
    management.on("/", HTTP_GET, managementPage);
    management.on("/setup", HTTP_GET, setupPortalPage);
    management.on("/setup", HTTP_POST, savePortalSettings);
    management.on("/settings", HTTP_POST, saveManagementSettings);
    management.onNotFound([]() {
      management.sendHeader("Location", "/", true);
      management.send(302, "text/plain", "Open the Zat management page.");
    });
    managementRoutesRegistered = true;
  }
  management.begin();
  managementStarted = true;
}

static void startPortal() {
  if (portalActive) return;
  char ssid[32];
  snprintf(ssid, sizeof(ssid), "Zat-TX-%04X", NETWORK_ID);
  portalPassword = newPortalPassword();
  WiFi.mode(WIFI_AP_STA);
  if (!WiFi.softAP(ssid, portalPassword.c_str())) {
    Serial.println(F("Could not start setup AP"));
    WiFi.mode(wifiEnabled ? WIFI_STA : WIFI_OFF);
    return;
  }
  portalActive = true;
  portalIdleSinceMs = 0;
  captiveDns.start(53, "*", WiFi.softAPIP());
  startManagement();
  if (wifiEnabled && wifiSsid.length() > 0) WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());
  Serial.printf("Setup AP %s password=%s; hold BOOT for 2 seconds to reopen\n", ssid,
                portalPassword.c_str());
}

static void stopWifi() {
  if (managementStarted) management.stop();
  managementStarted = false;
  captiveDns.stop();
  portalActive = false;
  WiFi.mode(WIFI_OFF);
  wifiOffAfterResponse = false;
}

static void serviceManagement() {
  const uint32_t now = millis();
  if (digitalRead(0) == LOW) {
    if (!bootButtonTracking) {
      bootButtonTracking = true;
      buttonDownSinceMs = now;
      bootButtonTriggered = false;
    } else if (!bootButtonTriggered && now - buttonDownSinceMs >= 2000) {
      bootButtonTriggered = true;
      startPortal();
    }
  } else {
    bootButtonTracking = false;
    bootButtonTriggered = false;
  }

  if (!wifiEnabled && !portalActive) return;
  if (!managementStarted) startManagement();
  if (portalActive) captiveDns.processNextRequest();
  management.handleClient();
  if (wifiOffAfterResponse) {
    delay(100);
    stopWifi();
    return;
  }
  if (portalActive && WiFi.softAPgetStationNum() == 0) {
    if (portalIdleSinceMs == 0) portalIdleSinceMs = now;
    const uint32_t idleLimit = wifiEnabled && WiFi.status() == WL_CONNECTED ? 60000UL : 300000UL;
    if (now - portalIdleSinceMs >= idleLimit) {
      captiveDns.stop();
      WiFi.softAPdisconnect(true);
      portalActive = false;
      portalIdleSinceMs = 0;
      if (!wifiEnabled) stopWifi();
      else WiFi.mode(WIFI_STA);
    }
  } else if (portalActive) {
    portalIdleSinceMs = 0;
  }
}

static void sendPacket(const P1Reading &reading) {
  P1Packet packet;
  packet.networkId = NETWORK_ID;
  packet.seq = ++seq;
  packet.crcErrors = (uint16_t)parser.crcErrors();
  packet.reading = reading;

  uint8_t buf[P1_PACKET_SIZE];
  p1PacketEncode(packet, buf);
  lastTxMs = millis();
  const bool ok = lr22.send(buf, sizeof(buf));
  Serial.printf("TX seq=%u %s%s\n", seq, reading.present ? "data" : "status (no P1 data)",
                ok ? "" : " FAILED: LR22 busy");
}

#if TEST_MODE
// Mock meter reading with plausible, changing values so the receiver/HA side can be verified.
static P1Reading mockReading(uint16_t n) {
  P1Reading r;
  r.present = (1UL << P1_FIELD_COUNT) - 1;
  const uint32_t power = 800 + (n % 20) * 100;  // 800..2700 W, ramps and repeats
  r.value[F_ENERGY_T1] = 12345678UL + n * 10;   // Wh
  r.value[F_ENERGY_T2] = 8765432UL;
  r.value[F_ENERGY_T3] = 0;
  r.value[F_EXPORT_T1] = 2345678UL;
  r.value[F_EXPORT_T2] = 1234567UL;
  r.value[F_EXPORT_T3] = 0;
  r.value[F_TARIFF] = 1;
  r.value[F_POWER] = power;
  r.value[F_POWER_EXPORT] = 0;
  for (int i = 0; i < 3; i++) {
    r.value[F_POWER_L1 + i] = power / 3;
    r.value[F_VOLTAGE_L1 + i] = 2300 + i * 5;  // 0.1 V -> 230.0 V..231.0 V
    r.value[F_CURRENT_L1 + i] = power / 3 * 100 / 230;  // 0.01 A
  }
  return r;
}
#endif

void setup() {
  Serial.begin(LOG_BAUD);
  pinMode(0, INPUT_PULLUP);  // BOOT button opens the password-protected setup portal
  settings.begin("zat-tx", false);
  adminPassword = settings.getString("admin", "");
  wifiSsid = settings.getString("ssid", "");
  wifiPassword = settings.getString("wifi", "");
  wifiEnabled = settings.getBool("wifi_enabled", false);
  const uint32_t savedTxPeriod = settings.getUInt("tx_period", TX_PERIOD_MS);
  const uint32_t savedP1Stale = settings.getUInt("p1_stale", P1_STALE_MS);
  const uint32_t savedStatusPeriod = settings.getUInt("status_period", STATUS_PERIOD_MS);
  if (savedTxPeriod >= 1000 && savedTxPeriod <= 30000) txPeriodMs = savedTxPeriod;
  if (savedP1Stale >= 5000 && savedP1Stale <= 300000) p1StaleMs = savedP1Stale;
  if (savedStatusPeriod >= 10000 && savedStatusPeriod <= 600000) statusPeriodMs = savedStatusPeriod;

  WiFi.mode(WIFI_OFF);
  btStop();

  // P1: 115200 8N1, inverted; a whole telegram (~1 KB) fits in the buffer
  Serial2.setRxBufferSize(2048);
  Serial2.begin(P1_BAUD, SERIAL_8N1, PIN_P1_RX, -1, true);

  Serial.printf("\nLoRa P1 transmitter (DX-LR22), network 0x%04X\n", NETWORK_ID);
  lr22Port.begin();
  delay(500);  // module start-up
  if (lr22.configure(LR22_SETTINGS, sizeof(LR22_SETTINGS) / sizeof(LR22_SETTINGS[0]))) {
    Serial.printf("LR22 ready (%u setting(s) changed)\n", lr22.changedCount());
  } else {
    Serial.println("LR22 not answering; sending anyway with its current settings");
  }
  while (Serial1.available()) Serial1.read();
  if (wifiEnabled && wifiSsid.length() > 0) {
    WiFi.mode(WIFI_STA);
    WiFi.setHostname("zat-transmitter");
    WiFi.setAutoReconnect(true);
    WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());
    startManagement();
  }
}

void loop() {
#if TEST_MODE
  while (Serial1.available()) Serial1.read();
  serviceManagement();
  if (millis() - lastTxMs >= txPeriodMs || lastTxMs == 0) {
    const P1Reading mock = mockReading(seq);
    Serial.printf("TEST MODE: mock P=%luW T1=%luWh\n", (unsigned long)mock.value[F_POWER],
                  (unsigned long)mock.value[F_ENERGY_T1]);
    sendPacket(mock);
  }
  delay(1);
  return;
#endif
  while (Serial2.available()) {
    if (parser.feed((char)Serial2.read())) {
      latest = parser.reading();
      latestMs = millis();
      latestTelegram = parser.telegramsOk();
      Serial.printf("P1 ok #%lu fields=0x%05lX P=%luW T1=%luWh\n",
                    (unsigned long)latestTelegram, (unsigned long)latest.present,
                    (unsigned long)latest.value[F_POWER],
                    (unsigned long)latest.value[F_ENERGY_T1]);
    }
  }
  if (parser.crcErrors() != lastCrcErrors) {
    lastCrcErrors = parser.crcErrors();
    Serial.printf("P1 telegram dropped: bad CRC (total %lu)\n", (unsigned long)lastCrcErrors);
  }

  // Nothing is expected from the receiver; discard anything the module outputs.
  while (Serial1.available()) Serial1.read();

  serviceManagement();
  const uint32_t now = millis();
  if (now - lastTxMs < txPeriodMs) {
    delay(1);
    return;
  }
  const bool fresh = latestTelegram != 0 && now - latestMs < p1StaleMs;
  if (fresh && latestTelegram != sentTelegram) {
    sentTelegram = latestTelegram;
    sendPacket(latest);
  } else if (!fresh && (lastStatusMs == 0 || now - lastStatusMs >= statusPeriodMs)) {
    lastStatusMs = now;
    sendPacket(P1Reading());  // alive, but no P1 data
  }
}
