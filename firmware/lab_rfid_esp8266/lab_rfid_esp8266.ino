/*
 * Lab Equipment RFID System - NodeMCU ESP8266 firmware
 *
 * Libraries (Library Manager):
 *   - MFRC522 (by GithubCommunity / miguelbalboa)
 *   - LiquidCrystal_I2C (Frank de Brabander)
 *   - ArduinoJson v7.x (Benoit Blanchon)
 * Built-in ESP8266 core 3.x libraries:
 *   - ESP8266WiFi, ESP8266HTTPClient, ESP8266WebServer, EEPROM, SPI, Wire
 * Board: "NodeMCU 1.0 (ESP-12E Module)"
 *
 * Wiring
 *   LCD SDA -> D2          LCD SCL -> D1
 *   RC522 SDA/SS -> D0     SCK -> D5   MISO -> D6   MOSI -> D7   RST -> D4
 *   Red LED   : D8 -> resistor -> LED -> GND          (active HIGH, D8/GPIO15 LOW at boot)
 *   Green LED : 3.3V -> resistor -> LED -> D3         (active LOW,  D3/GPIO0 HIGH at boot)
 *   Button    : A0 -> other side GND, 10k pull-up 3.3V -> A0
 *               (NodeMCU's on-board A0 divider makes 3.3V read ~1023, pressed ~0)
 *
 * Button map (momentary pushbutton, multi-click window ~450 ms)
 *   1 press      : cycle info screens (mode > RSSI > ESP IP > server IP > SSID > main)
 *   2 presses    : toggle PREVIEW MODE / WORKING MODE
 *   3 presses    : diagnostics (Wi-Fi/server & RFID/mode)
 *   4 presses    : open Wi-Fi & Server Setup Portal (AP: "LabRFID-Setup" -> 192.168.4.1)
 *                  (also triggered by holding the button while powering on)
 *   Long (2 s)   : leave info/diagnostics/Wi-Fi setup, return to main screen
 *
 * LED meaning
 *   Both OFF idle | Red ON student verified | Green ON equipment verified
 *   Red+Green blink x3 : transaction saved by backend
 *   Red blink          : student verification failed
 *   Green blink        : equipment verification failed
 *   Both blink rapidly : communication / system error
 */

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266WebServer.h>
#include <WiFiClient.h>
#include <EEPROM.h>
#include <SPI.h>
#include <Wire.h>
#include <MFRC522.h>
#include <LiquidCrystal_I2C.h>
#include <ArduinoJson.h>

// ====================== DEFAULT CONFIGURATION ======================
// Used on first boot before custom credentials are saved via the Setup Portal
const char* DEFAULT_WIFI_SSID     = "Devansh";
const char* DEFAULT_WIFI_PASSWORD = "12345678990";
const char* DEFAULT_SERVER_HOST   = "192.168.29.194";
const uint16_t DEFAULT_SERVER_PORT = 5000;

const char* PATH_COMMANDS  = "/api/device/commands";
const char* PATH_SCAN      = "/api/device/scan";

// Must match .env DEVICE_ID and DEVICE_API_TOKEN on the Flask server
const char* DEVICE_ID      = "LAB_DEVICE_01";
const char* DEVICE_TOKEN   = "ChangeThisDeviceToken";

const char* SETUP_AP_SSID  = "LabRFID-Setup";
const uint8_t LCD_ADDR     = 0x27;  // try 0x3F if the LCD stays blank

// Local table used in PREVIEW MODE (no server needed)
struct KnownCard { const char* uid; const char* name; };
const KnownCard KNOWN_CARDS[] = {
  {"EA187D05", "Student S1"},
  {"D6BF7C05", "Student S2"},
  {"0A1A8F04", "Equipment E1"},
  {"0C1E9504", "Equipment E2"},
};
const size_t KNOWN_COUNT = sizeof(KNOWN_CARDS) / sizeof(KNOWN_CARDS[0]);
// ================================================================

// Pins
#define PIN_SS     D0
#define PIN_RST    D4
#define PIN_RED    D8
#define PIN_GREEN  D3
#define PIN_BTN    A0

// Timing
const uint32_t DEBOUNCE_MS        = 30;
const uint32_t MULTI_CLICK_MS     = 550;
const uint32_t LONG_PRESS_MS      = 2000;
const uint32_t HTTP_TIMEOUT_MS    = 3500;
const uint32_t POLL_INTERVAL_MS   = 1500;
const uint32_t WIFI_CHECK_MS      = 5000;
const uint32_t INFO_TIMEOUT_MS    = 8000;
const uint32_t DIAG_TIMEOUT_MS    = 15000;
const uint32_t DIAG_PAGE_MS       = 2500;
const uint32_t SAME_CARD_GUARD_MS = 1500;

// Persistent Wi-Fi & Server configuration in EEPROM
const uint32_t CONFIG_MAGIC = 0x4C414232; // "LAB2"
struct WifiConfig {
  uint32_t magic;
  char ssid[33];
  char pass[65];
  char serverHost[65];
  uint16_t serverPort;
};

WifiConfig cfg;
LiquidCrystal_I2C lcd(LCD_ADDR, 16, 2);
MFRC522 rfid(PIN_SS, PIN_RST);

enum Mode   { MODE_PREVIEW, MODE_WORKING };
enum WState { W_WAIT_SESSION, W_SCAN_STUDENT, W_SCAN_EQUIPMENT };
enum View   { V_MAIN, V_INFO, V_DIAG };
enum ScanResult { SR_OK, SR_REJECT, SR_EXPIRED, SR_ERROR };

Mode   mode   = MODE_WORKING;
WState wstate = W_WAIT_SESSION;
View   view   = V_MAIN;

String sessionId      = "";
String sessionAction  = "ISSUE";   // "ISSUE" or "RETURN"
String studentUid     = "";
String lastPreviewUid = "";

bool wifiOk   = false;
bool serverOk = false;
bool busy     = false;             // true while a transaction is being processed

uint8_t  infoIdx = 0;
uint8_t  diagPage = 0;
uint32_t viewStart = 0, diagPageStart = 0;
uint32_t lastPoll = 0, lastWifiCheck = 0, lastRfidCheck = 0;
String   lastUid = "";
uint32_t lastScanAt = 0;

// Button state
bool     btnPressed = false, btnRawLast = false, longFired = false;
uint32_t btnChangeAt = 0, pressStart = 0, lastRelease = 0, lastSample = 0;
uint8_t  clickCount = 0;

// ---------------------------- EEPROM Config ----------------------------
void saveConfig() {
  cfg.magic = CONFIG_MAGIC;
  EEPROM.put(0, cfg);
  EEPROM.commit();
}

void loadConfig() {
  EEPROM.begin(512);
  EEPROM.get(0, cfg);
  if (cfg.magic != CONFIG_MAGIC || cfg.ssid[0] == '\0' || cfg.serverHost[0] == '\0' || cfg.serverPort == 0) {
    memset(&cfg, 0, sizeof(cfg));
    cfg.magic = CONFIG_MAGIC;
    strncpy(cfg.ssid, DEFAULT_WIFI_SSID, sizeof(cfg.ssid) - 1);
    strncpy(cfg.pass, DEFAULT_WIFI_PASSWORD, sizeof(cfg.pass) - 1);
    strncpy(cfg.serverHost, DEFAULT_SERVER_HOST, sizeof(cfg.serverHost) - 1);
    cfg.serverPort = DEFAULT_SERVER_PORT;
    saveConfig();
  }
  cfg.ssid[sizeof(cfg.ssid) - 1] = '\0';
  cfg.pass[sizeof(cfg.pass) - 1] = '\0';
  cfg.serverHost[sizeof(cfg.serverHost) - 1] = '\0';
}

// ---------------------------- LEDs ----------------------------
inline void redOn(bool on)   { digitalWrite(PIN_RED,   on ? HIGH : LOW); }   // active HIGH
inline void greenOn(bool on) { digitalWrite(PIN_GREEN, on ? LOW  : HIGH); }  // active LOW

void ledsOff() { redOn(false); greenOn(false); }

void blinkLeds(bool red, bool green, uint8_t times, uint16_t onMs, uint16_t offMs) {
  for (uint8_t i = 0; i < times; i++) {
    if (red) redOn(true);
    if (green) greenOn(true);
    delay(onMs);
    ledsOff();
    delay(offMs);
  }
}

void syncLeds() {
  ledsOff();
  if (mode == MODE_WORKING && wstate == W_SCAN_EQUIPMENT) redOn(true);
}

// ---------------------------- Helpers ----------------------------
String lookupName(const String& uid) {
  for (size_t i = 0; i < KNOWN_COUNT; i++)
    if (uid.equalsIgnoreCase(KNOWN_CARDS[i].uid)) return String(KNOWN_CARDS[i].name);
  return "UNKNOWN CARD";
}

bool readCard(String& uid) {
  if (!rfid.PICC_IsNewCardPresent()) return false;
  if (!rfid.PICC_ReadCardSerial()) return false;
  uid = "";
  for (byte i = 0; i < rfid.uid.size; i++) {
    if (rfid.uid.uidByte[i] < 0x10) uid += "0";
    uid += String(rfid.uid.uidByte[i], HEX);
  }
  uid.toUpperCase();
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
  return true;
}

String baseUrl() {
  return "http://" + String(cfg.serverHost) + ":" + String(cfg.serverPort);
}

void addAuthHeaders(HTTPClient& http) {
  http.addHeader("Authorization", String("Bearer ") + DEVICE_TOKEN);
  http.addHeader("X-Device-ID", DEVICE_ID);
}

String htmlEscape(const String& s) {
  String out;
  out.reserve(s.length() + 16);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else out += c;
  }
  return out;
}

// ---------------------------- LCD ----------------------------
String pad16(String s) {
  if (s.length() > 16) s = s.substring(0, 16);
  while (s.length() < 16) s += ' ';
  return s;
}

void show(const String& l1, const String& l2) {
  lcd.setCursor(0, 0); lcd.print(pad16(l1));
  lcd.setCursor(0, 1); lcd.print(pad16(l2));
}

void renderMain() {
  if (mode == MODE_PREVIEW) {
    if (lastPreviewUid == "") {
      show("PREVIEW MODE", "SCAN ANY RFID");
    } else {
      show(lookupName(lastPreviewUid), "UID:" + lastPreviewUid);
    }
    return;
  }
  switch (wstate) {
    case W_WAIT_SESSION:
      if (!wifiOk)        show("WIFI OFFLINE", "4x PRESS: WIFI");
      else if (!serverOk) show("SERVER OFFLINE", "CHECK APP/PORT");
      else                show("WORKING MODE", "WAITING SESSION");
      break;
    case W_SCAN_STUDENT:    show(sessionAction == "RETURN" ? "RETURN MODE" : "ISSUE MODE", "SCAN STUDENT"); break;
    case W_SCAN_EQUIPMENT:  show("STUDENT VERIFIED", "SCAN EQUIPMENT"); break;
  }
}

void renderInfo() {
  switch (infoIdx) {
    case 1: show("MODE:", mode == MODE_PREVIEW ? "PREVIEW MODE" : "WORKING MODE"); break;
    case 2: show("WIFI RSSI", wifiOk ? String(WiFi.RSSI()) + " dBm" : "NOT CONNECTED"); break;
    case 3: show("ESP IP", wifiOk ? WiFi.localIP().toString() : "NO IP"); break;
    case 4: show("SERVER IP", String(cfg.serverHost) + ":" + String(cfg.serverPort)); break;
    case 5: show("WIFI SSID", String(cfg.ssid)); break;
  }
}

bool readerOk() {
  byte v = rfid.PCD_ReadRegister(MFRC522::VersionReg);
  byte tx = rfid.PCD_ReadRegister(MFRC522::TxControlReg);
  return (v != 0x00 && v != 0xFF && (tx & 0x03) == 0x03);
}

void ensureReaderReady() {
  if (millis() - lastRfidCheck < 3000) return;
  lastRfidCheck = millis();
  if (!readerOk()) {
    Serial.println("[RFID] Reader glitch detected, re-initializing RC522...");
    rfid.PCD_Init();
  }
}

void renderDiag() {
  if (diagPage == 0) {
    show(wifiOk ? "WIFI: CONNECTED" : "WIFI: OFFLINE",
         serverOk ? "SERVER: ONLINE" : "SERVER: OFFLINE");
  } else {
    show(readerOk() ? "RFID: READER OK" : "RFID: NOT FOUND",
         mode == MODE_PREVIEW ? "MODE: PREVIEW" : "MODE: WORKING");
  }
}

void goMain() { view = V_MAIN; renderMain(); }

// ---------------------------- Wi-Fi ----------------------------
bool connectWifi(uint32_t timeoutMs) {
  WiFi.mode(WIFI_STA);
  WiFi.begin(cfg.ssid, cfg.pass);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < timeoutMs) {
    delay(250);
    yield();
  }
  wifiOk = (WiFi.status() == WL_CONNECTED);
  if (wifiOk) {
    Serial.printf("[WIFI] Connected to %s | IP=%s\n", cfg.ssid, WiFi.localIP().toString().c_str());
  } else {
    Serial.printf("[WIFI] Failed to connect to %s\n", cfg.ssid);
  }
  return wifiOk;
}

void checkWifi() {
  if (millis() - lastWifiCheck < WIFI_CHECK_MS) return;
  lastWifiCheck = millis();
  bool now = (WiFi.status() == WL_CONNECTED);
  if (!now) {
    WiFi.reconnect();
    serverOk = false;
  }
  wifiOk = now;
}

// ---------------------------- Server ----------------------------
String fetchCommand(String& outOp, String& outSid) {
  outOp = "";
  outSid = "";
  if (WiFi.status() != WL_CONNECTED) { wifiOk = false; serverOk = false; return ""; }

  String url = baseUrl() + PATH_COMMANDS;
  if (sessionId.length() > 0) {
    url += "?session_id=" + sessionId;
  }

  WiFiClient client;
  HTTPClient http;
  if (!http.begin(client, url)) { serverOk = false; return ""; }
  http.setTimeout(HTTP_TIMEOUT_MS);
  addAuthHeaders(http);

  int code = http.GET();
  String cmd = "";
  if (code == 200) {
    serverOk = true;
    String payload = http.getString();
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, payload);
    if (!err) {
      cmd = String((const char*)(doc["command"] | "NONE"));
      cmd.toUpperCase();
      outOp = String((const char*)(doc["operation"] | ""));
      outOp.toUpperCase();
      outSid = String((const char*)(doc["session_id"] | ""));
      if (cmd != "NONE") {
        Serial.printf("[CMD] %s op=%s sid=%s\n", cmd.c_str(), outOp.c_str(), outSid.c_str());
      }
    } else {
      Serial.printf("[CMD] JSON error: %s | body=%s\n", err.c_str(), payload.c_str());
    }
  } else {
    Serial.printf("[CMD] HTTP %d (%s)\n", code, http.errorToString(code).c_str());
    serverOk = false;
  }
  http.end();
  return cmd;
}

ScanResult postScan(const String& uid, const char* scanType, String& nameOut, String& msgOut) {
  nameOut = "";
  msgOut = "";
  if (WiFi.status() != WL_CONNECTED) { wifiOk = false; serverOk = false; return SR_ERROR; }

  JsonDocument req;
  req["session_id"] = sessionId;
  req["scan_type"]  = scanType;
  req["rfid_uid"]   = uid;
  req["device_id"]  = DEVICE_ID;
  String body;
  serializeJson(req, body);

  WiFiClient client;
  HTTPClient http;
  if (!http.begin(client, baseUrl() + PATH_SCAN)) { serverOk = false; return SR_ERROR; }
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("Content-Type", "application/json");
  addAuthHeaders(http);

  int code = http.POST(body);
  ScanResult result = SR_ERROR;

  if (code > 0) {
    serverOk = true;
    String resp = http.getString();
    JsonDocument doc;
    bool parsed = !deserializeJson(doc, resp);

    if (parsed) {
      bool success       = doc["success"] | false;
      bool accessGranted = doc["access_granted"] | false;
      nameOut = String((const char*)(doc["student_name"] | ""));
      msgOut  = String((const char*)(doc["message"] | ""));

      if (code == 409 && msgOut.indexOf("no longer active") >= 0) {
        result = SR_EXPIRED;
      } else if (code >= 200 && code < 300) {
        if (String(scanType) == "STUDENT") {
          result = success ? SR_OK : SR_REJECT;
        } else {
          result = (success && accessGranted) ? SR_OK : SR_REJECT;
        }
      } else if (code >= 400 && code < 500) {
        result = SR_REJECT;
      } else {
        result = SR_ERROR;
      }
    } else {
      Serial.printf("[SCAN] JSON parse error, HTTP %d\n", code);
      result = SR_ERROR;
    }
  } else {
    Serial.printf("[SCAN] HTTP fail: %d\n", code);
    serverOk = false;
  }

  http.end();
  return result;
}

// ---------------------------- Workflow ----------------------------
void resetSession() {
  sessionId  = "";
  studentUid = "";
  wstate     = W_WAIT_SESSION;
  syncLeds();
}

void startSession(const String& action, const String& sid) {
  sessionAction = (action == "RETURN") ? "RETURN" : "ISSUE";
  sessionId     = sid;
  studentUid    = "";
  wstate        = W_SCAN_STUDENT;
  syncLeds();
  goMain();
}

void signalError(const String& l1, const String& l2) {
  show(l1, l2);
  blinkLeds(true, true, 6, 100, 100);
  delay(600);
}

void handlePreviewScan(const String& uid) {
  lastPreviewUid = uid;
  show("RFID DETECTED", "UID: " + uid);
  delay(1500);
  view = V_MAIN;
  renderMain();
}

void handleWorkingScan(const String& uid) {
  if (wstate == W_WAIT_SESSION) {
    if (!wifiOk)        show("WIFI OFFLINE", "4x PRESS: WIFI");
    else if (!serverOk) show("SERVER OFFLINE", "CHECK APP/PORT");
    else                show("NO ACTIVE", "SESSION");
    delay(1200);
    renderMain();
    return;
  }

  String name, msg;

  if (wstate == W_SCAN_STUDENT) {
    busy = true;
    show("CHECKING STUDENT", "PLEASE WAIT...");
    ScanResult r = postScan(uid, "STUDENT", name, msg);
    if (r == SR_OK) {
      studentUid = uid;
      wstate = W_SCAN_EQUIPMENT;
      redOn(true);
      show(name.length() ? name : "STUDENT VERIFIED", "SCAN EQUIPMENT");
      delay(1000);
    } else if (r == SR_EXPIRED) {
      show("SESSION ENDED", "START ON WEB UI");
      delay(1200);
      resetSession();
    } else if (r == SR_REJECT) {
      show("STUDENT INVALID", msg.length() ? msg : "TRY AGAIN");
      blinkLeds(true, false, 3, 250, 250);
      delay(500);
    } else {
      signalError("SERVER ERROR", "CHECK NETWORK");
    }
    busy = false;
    syncLeds();
    renderMain();
    return;
  }

  if (wstate == W_SCAN_EQUIPMENT) {
    if (uid == studentUid) return;       // ignore student card tapped again
    busy = true;
    show("CHECKING EQUIP.", "PLEASE WAIT...");
    ScanResult r = postScan(uid, "EQUIPMENT", name, msg);
    if (r == SR_OK) {
      greenOn(true);
      show("EQUIP. VERIFIED", "SAVING...");
      delay(600);
      show("RECORD SAVED!", msg.length() ? msg : "DONE");
      ledsOff();
      delay(150);
      blinkLeds(true, true, 3, 300, 250);
      ledsOff();
      show("LAB EQUIPMENT", "SYSTEM READY");
      delay(1200);
      resetSession();
    } else if (r == SR_EXPIRED) {
      show("SESSION ENDED", "START ON WEB UI");
      delay(1200);
      resetSession();
    } else if (r == SR_REJECT) {
      show("EQUIPMENT FAILED", msg.length() ? msg : "TRY AGAIN");
      redOn(false);
      blinkLeds(false, true, 3, 250, 250);
      delay(500);
    } else {
      signalError("SERVER ERROR", "NOT SAVED");
    }
    busy = false;
    syncLeds();
    lastPoll = millis();
    renderMain();
  }
}

// ---------------------------- Wi-Fi Setup Portal (AP Mode) ----------------------------
void runWifiSetupPortal() {
  resetSession();
  ledsOff();
  show("SCANNING WIFI", "PLEASE WAIT...");

  WiFi.setAutoReconnect(false);
  WiFi.disconnect(true);
  delay(100);
  WiFi.mode(WIFI_STA);
  int netCount = WiFi.scanNetworks();

  String optionsHtml = "";
  for (int i = 0; i < netCount; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;
    String escSsid = htmlEscape(s);
    optionsHtml += "<option value='" + escSsid + "'>" + escSsid + " (" + String(WiFi.RSSI(i)) + " dBm)</option>";
  }
  WiFi.scanDelete();

  // Switch to pure AP mode on fixed channel 1 so STA scanning cannot hide the beacon
  WiFi.mode(WIFI_AP);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);
  delay(100);
  IPAddress apIp(192, 168, 4, 1);
  IPAddress subnet(255, 255, 255, 0);
  WiFi.softAPConfig(apIp, apIp, subnet);
  bool apOk = WiFi.softAP(SETUP_AP_SSID, nullptr, 1, false, 4);
  delay(200);
  apIp = WiFi.softAPIP();
  Serial.printf("[PORTAL] AP '%s' ok=%d at http://%s\n", SETUP_AP_SSID, apOk ? 1 : 0, apIp.toString().c_str());

  if (!apOk) {
    show("AP START FAILED", "REBOOT DEVICE");
    delay(2000);
    goMain();
    return;
  }

  show("AP:" + String(SETUP_AP_SSID), "GO " + apIp.toString());

  // Wait for button release so holding at boot doesn't immediately exit the portal
  while (analogRead(PIN_BTN) < 600) {
    delay(25);
  }

  ESP8266WebServer portal(80);
  bool portalDone = false;
  bool shouldReconnect = false;

  auto sendSetupPage = [&]() {
    String page = F(
      "<!doctype html><html><head><meta charset='utf-8'>"
      "<meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<title>LabCore RFID - Wi-Fi Setup</title>"
      "<style>"
      "body{margin:0;background:#0b1324;color:#0f172a;font-family:system-ui,-apple-system,sans-serif;display:grid;place-items:center;min-height:100vh;padding:16px}"
      ".card{width:min(420px,100%);background:#fff;border-radius:14px;padding:24px;box-shadow:0 20px 44px rgba(0,0,0,.35)}"
      "h1{margin:0 0 4px;font-size:20px;color:#0f172a}p{margin:0 0 18px;font-size:13px;color:#475569}"
      "label{display:block;font-size:12px;font-weight:700;color:#334155;margin:12px 0 5px}"
      "input,select{width:100%;box-sizing:border-box;padding:10px 12px;border:1px solid #cbd5e1;border-radius:7px;font-size:14px}"
      ".row{display:grid;grid-template-columns:2fr 1fr;gap:10px}"
      "button{width:100%;margin-top:18px;padding:12px;border:0;border-radius:8px;background:#0369a1;color:#fff;font-weight:700;font-size:14px;cursor:pointer}"
      ".badge{display:inline-block;background:#e0f2fe;color:#0369a1;font-size:11px;font-weight:700;padding:3px 8px;border-radius:999px;margin-bottom:8px}"
      "</style></head><body><div class='card'>"
      "<span class='badge'>LABCORE DEVICE SETUP</span>"
      "<h1>Wi-Fi &amp; Server Config</h1>"
      "<p>Configure network credentials for <b>"
    );
    page += htmlEscape(DEVICE_ID);
    page += F("</b> without re-uploading firmware.</p><form method='post' action='/save'>");

    if (optionsHtml.length() > 0) {
      page += F("<label>Detected Networks</label><select onchange=\"if(this.value)document.getElementById('ssid').value=this.value\"><option value=''>-- Select nearby Wi-Fi --</option>");
      page += optionsHtml;
      page += F("</select>");
    }

    page += F("<label for='ssid'>Wi-Fi Name (SSID)</label><input id='ssid' name='ssid' maxlength='32' required value='");
    page += htmlEscape(cfg.ssid);
    page += F("'><label for='pass'>Wi-Fi Password</label><input id='pass' name='pass' type='password' maxlength='64' placeholder='Enter Wi-Fi password' value='");
    page += htmlEscape(cfg.pass);
    page += F("'><div class='row'><div><label for='host'>Lab Server IP</label><input id='host' name='host' maxlength='64' required value='");
    page += htmlEscape(cfg.serverHost);
    page += F("'></div><div><label for='port'>Port</label><input id='port' name='port' type='number' min='1' max='65535' required value='");
    page += String(cfg.serverPort);
    page += F("'></div></div><button type='submit'>Save &amp; Connect</button></form></div></body></html>");

    portal.send(200, "text/html", page);
  };

  portal.on("/", HTTP_GET, sendSetupPage);
  portal.on("/save", HTTP_POST, [&]() {
    String newSsid = portal.arg("ssid");
    String newPass = portal.arg("pass");
    String newHost = portal.arg("host");
    long   newPort = portal.arg("port").toInt();
    newSsid.trim();
    newHost.trim();

    if (newSsid.length() == 0 || newHost.length() == 0 || newPort < 1 || newPort > 65535) {
      portal.send(400, "text/html", "<h3>Invalid input. Please go back and enter SSID, Server IP and Port.</h3>");
      return;
    }

    memset(cfg.ssid, 0, sizeof(cfg.ssid));
    memset(cfg.pass, 0, sizeof(cfg.pass));
    memset(cfg.serverHost, 0, sizeof(cfg.serverHost));
    strncpy(cfg.ssid, newSsid.c_str(), sizeof(cfg.ssid) - 1);
    strncpy(cfg.pass, newPass.c_str(), sizeof(cfg.pass) - 1);
    strncpy(cfg.serverHost, newHost.c_str(), sizeof(cfg.serverHost) - 1);
    cfg.serverPort = (uint16_t)newPort;
    saveConfig();

    portal.send(200, "text/html",
      "<!doctype html><html><body style='font-family:system-ui;padding:32px;text-align:center'>"
      "<h2>Credentials Saved!</h2><p>Connecting to <b>" + htmlEscape(newSsid) + "</b>...</p>"
      "<p>You can close this page and reconnect to your normal Wi-Fi.</p></body></html>");

    delay(700);
    shouldReconnect = true;
    portalDone = true;
  });
  portal.onNotFound(sendSetupPage);
  portal.begin();

  uint32_t holdStart = 0;
  uint32_t lastBtnPoll = 0;
  while (!portalDone) {
    portal.handleClient();
    // Sample A0 gently (every 50 ms) because tight analogRead() loops disrupt ESP8266 Wi-Fi RF
    if (millis() - lastBtnPoll >= 50) {
      lastBtnPoll = millis();
      if (analogRead(PIN_BTN) < 400) {
        if (holdStart == 0) holdStart = millis();
        else if (millis() - holdStart >= 3000) {
          portalDone = true;
        }
      } else {
        holdStart = 0;
      }
    }
    delay(10);
  }

  portal.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);

  show(shouldReconnect ? "CONNECTING WIFI" : "SETUP CLOSED", "PLEASE WAIT...");
  connectWifi(15000);
  if (wifiOk) {
    String op, sid;
    fetchCommand(op, sid);
    show(serverOk ? "SERVER CONNECTED" : "SERVER OFFLINE", "SYSTEM READY");
  } else {
    show("WIFI FAILED", "4x PRESS: WIFI");
  }
  delay(1200);
  lastPoll = 0;
  goMain();
}

// ---------------------------- Button actions ----------------------------
void onSinglePress() {
  if (view == V_MAIN || view == V_DIAG) infoIdx = 1;
  else infoIdx++;
  if (infoIdx > 5) { infoIdx = 0; goMain(); return; }
  view = V_INFO;
  viewStart = millis();
  renderInfo();
}

void onDoublePress() {
  mode = (mode == MODE_PREVIEW) ? MODE_WORKING : MODE_PREVIEW;
  lastPreviewUid = "";
  resetSession();
  view = V_MAIN;
  show(mode == MODE_PREVIEW ? "PREVIEW MODE" : "WORKING MODE", "ACTIVE");
  delay(900);
  lastPoll = 0;
  renderMain();
}

void onTriplePress() {
  view = V_DIAG;
  diagPage = 0;
  viewStart = diagPageStart = millis();
  renderDiag();
}

void onQuadPress() {
  if (busy) return;
  runWifiSetupPortal();
}

void onLongPress() {
  if (busy) return;
  goMain();
}

void handleButton() {
  if (millis() - lastSample < 20) return;
  lastSample = millis();

  int v = analogRead(PIN_BTN);
  bool raw = btnPressed ? (v < 600) : (v < 400);   // hysteresis

  if (raw != btnRawLast) { btnRawLast = raw; btnChangeAt = millis(); }

  if (millis() - btnChangeAt >= DEBOUNCE_MS && raw != btnPressed) {
    btnPressed = raw;
    if (btnPressed) { pressStart = millis(); longFired = false; }
    else if (!longFired) { clickCount++; lastRelease = millis(); }
  }

  if (btnPressed && !longFired && millis() - pressStart >= LONG_PRESS_MS) {
    longFired = true;
    clickCount = 0;
    onLongPress();
  }

  if (!btnPressed && clickCount > 0 && millis() - lastRelease >= MULTI_CLICK_MS) {
    uint8_t n = clickCount;
    clickCount = 0;
    if (n == 1) onSinglePress();
    else if (n == 2) onDoublePress();
    else if (n == 3) onTriplePress();
    else onQuadPress();
  }
}

// ---------------------------- Periodic tasks ----------------------------
void updateView() {
  if (view == V_INFO && millis() - viewStart > INFO_TIMEOUT_MS) { goMain(); }
  else if (view == V_DIAG) {
    if (millis() - viewStart > DIAG_TIMEOUT_MS) { goMain(); }
    else if (millis() - diagPageStart > DIAG_PAGE_MS) {
      diagPage = (diagPage + 1) % 2;
      diagPageStart = millis();
      renderDiag();
    }
  }
}

void pollServer() {
  if (mode != MODE_WORKING || busy || btnPressed || clickCount > 0) return;
  if (millis() - lastPoll < POLL_INTERVAL_MS) return;
  lastPoll = millis();

  bool prevServerOk = serverOk;
  String op, sid;
  String cmd = fetchCommand(op, sid);
  if (serverOk != prevServerOk && view == V_MAIN && wstate == W_WAIT_SESSION) {
    renderMain();
  }
  if (cmd == "") return;

  if (wstate == W_WAIT_SESSION) {
    if (cmd == "SCAN_STUDENT" && sid != "") {
      startSession(op, sid);
    } else if (cmd == "SCAN_EQUIPMENT" && sid != "") {
      sessionId     = sid;
      sessionAction = (op == "RETURN") ? "RETURN" : "ISSUE";
      wstate        = W_SCAN_EQUIPMENT;
      syncLeds();
      goMain();
    }
  } else {
    if (cmd == "CANCEL" || cmd == "NONE" || cmd == "REJECTED") {
      resetSession();
      goMain();
    } else if (cmd == "SCAN_EQUIPMENT" && wstate == W_SCAN_STUDENT) {
      wstate = W_SCAN_EQUIPMENT;
      syncLeds();
      goMain();
    }
  }
}

// ---------------------------- Setup / loop ----------------------------
void setup() {
  // Boot-strap pins first: D8 LOW, D3 HIGH (LED off)
  pinMode(PIN_RED, OUTPUT);
  pinMode(PIN_GREEN, OUTPUT);
  ledsOff();

  Serial.begin(115200);
  loadConfig();

  Wire.begin(D2, D1);
  lcd.init();
  lcd.backlight();

  show("LAB EQUIPMENT", "SYSTEM STARTING");
  delay(1200);

  SPI.begin();
  rfid.PCD_Init();

  // Hold pushbutton on power-up to jump straight into Wi-Fi Setup Portal
  if (analogRead(PIN_BTN) < 400) {
    runWifiSetupPortal();
    return;
  }

  show("CONNECTING WIFI", String(cfg.ssid));
  connectWifi(15000);

  if (wifiOk) {
    String op, sid;
    fetchCommand(op, sid);     // reachability + auth test (sets serverOk)
    if (serverOk) show("SERVER CONNECTED", "SYSTEM READY");
    else          show("SERVER OFFLINE", "PREVIEW STILL OK");
  } else {
    show("WIFI FAILED", "4x PRESS: WIFI");
  }
  delay(1500);

  resetSession();
  renderMain();
}

void loop() {
  handleButton();
  checkWifi();
  updateView();
  ensureReaderReady();
  pollServer();

  String uid;
  if (!busy && readCard(uid)) {
    Serial.printf("[RFID] Read UID=%s state=%d\n", uid.c_str(), (int)wstate);
    if (uid == lastUid && millis() - lastScanAt < SAME_CARD_GUARD_MS) {
      // ignore bounce of the same card
    } else {
      lastUid = uid;
      lastScanAt = millis();
      view = V_MAIN;
      if (mode == MODE_PREVIEW) handlePreviewScan(uid);
      else handleWorkingScan(uid);
      lastScanAt = millis();
    }
  }
  yield();
}
