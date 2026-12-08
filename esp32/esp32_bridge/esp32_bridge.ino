/*
  =====================================================================
  Feel2See - ESP32 WiFi bridge   (board: ESP32 WROOM-32 / "ESP32 Dev Module")
  =====================================================================

  Replaces the laptop + agent.py. Upload this ONCE.

  What it does (every 2 seconds):
    1. Tells the Feel2See server it is online and whether the Mega answers.
    2. When someone presses "Send to machine" on the website, it receives
       the 21 x 21 heightmap, checks it (size + checksum), and sends it to
       the Arduino Mega over Serial2:   MAP 21 21 <882 hex> <checksum>
    3. Sends START, reads the Mega's progress (ROW 7 21 ... DONE) and
       reports it to the server: Connected -> Processing -> Completed.
    4. "Stop" on the website -> sends STOP to the Mega.

  WiFi without re-uploading:
    If the ESP32 can't join a saved WiFi network, it opens its own network
      WiFi name:  Feel2See-Setup     password: feel2see
    Connect your phone to it; a setup page opens (or go to 192.168.4.1).
    Choose the WiFi, type its password, press Save. It is remembered.
    To change WiFi later: press the BOOT button while the LED is blinking
    in the first 5 seconds after power-on, or type "setup" in the Serial Monitor.

  Wiring (ESP32 <-> Arduino Mega):
    ESP32 GPIO17 (TX2)  ->  Mega pin 19 (RX1)
    ESP32 GPIO16 (RX2)  <-  Mega pin 18 (TX1)   through a voltage divider
                            (Mega TX1 -- 1k -- ESP32 GPIO16 -- 2k -- GND)
    ESP32 GND           --  Mega GND
    ESP32 5V/VIN        <-  Mega 5V   (or power the ESP32 from its USB)

  Status LED (blue LED on GPIO2):
    fast blink   = setup page is open (connect to Feel2See-Setup)
    slow blink   = no WiFi / no server / Mega not answering
    on           = everything connected, ready
    quick pulses = drawing

  Libraries: ArduinoJson (Library Manager). Everything else is in the ESP32 core.
*/

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <ArduinoJson.h>

// =====================================================================
// DEFAULT SETTINGS  (can be changed later from the setup page)
// =====================================================================
#define DEFAULT_WIFI_SSID    ""                                  // e.g. "MyPhoneHotspot"
#define DEFAULT_WIFI_PASS    ""
#define DEFAULT_SERVER_URL   "https://feel2see.onrender.com"     // your server address
#define DEFAULT_AGENT_TOKEN  "feel2see-secret-8472-xk"           // same as AGENT_TOKEN on the server

#define SETUP_AP_NAME        "Feel2See-Setup"
#define SETUP_AP_PASS        "feel2see"        // at least 8 characters

// =====================================================================
// PINS AND TIMING
// =====================================================================
#define MEGA_RX_PIN   16          // ESP32 RX2  <- Mega TX1 (pin 18), via divider
#define MEGA_TX_PIN   17          // ESP32 TX2  -> Mega RX1 (pin 19)
#define MEGA_BAUD     115200
#define STATUS_LED    2
#define BOOT_BUTTON   0

const int      GRID_ROWS        = 21;
const int      GRID_COLS        = 21;
const int      MAP_HEX_LEN      = GRID_ROWS * GRID_COLS * 2;   // 882

const uint32_t HEARTBEAT_MS     = 2000;    // ask the server every 2 s
const uint32_t HTTP_TIMEOUT_MS  = 15000;   // a sleeping free server can be slow
const uint32_t WIFI_TIMEOUT_MS  = 20000;   // try saved WiFi this long at boot
const uint32_t PING_EVERY_MS    = 4000;    // check the Mega while idle
const uint32_t MEGA_IDLE_TIMEOUT_MS = 10000;   // no answer -> "not connected"
const uint32_t MEGA_DRAW_TIMEOUT_MS = 90000;   // max silence while drawing
const uint32_t MEGA_REPLY_MS    = 5000;    // wait for MAPOK / STARTED
const uint32_t PORTAL_MAX_MS    = 10UL * 60UL * 1000UL;   // reboot after 10 min unused

// =====================================================================
// SETTINGS (saved in flash)
// =====================================================================
Preferences prefs;
String cfgSsid, cfgPass, cfgServer, cfgToken;

void loadSettings() {
  prefs.begin("feel2see", true);
  cfgSsid   = prefs.getString("ssid",   DEFAULT_WIFI_SSID);
  cfgPass   = prefs.getString("pass",   DEFAULT_WIFI_PASS);
  cfgServer = prefs.getString("server", DEFAULT_SERVER_URL);
  cfgToken  = prefs.getString("token",  DEFAULT_AGENT_TOKEN);
  prefs.end();
  while (cfgServer.endsWith("/")) cfgServer.remove(cfgServer.length() - 1);
}

void saveSettings(const String &ssid, const String &pass, const String &server, const String &token) {
  prefs.begin("feel2see", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.putString("server", server);
  prefs.putString("token", token);
  prefs.end();
}

// =====================================================================
// STATUS LED
// =====================================================================
enum LedMode { LED_SETUP, LED_PROBLEM, LED_READY, LED_DRAWING };
LedMode ledMode = LED_PROBLEM;

void updateLed() {
  uint32_t t = millis();
  bool on = false;
  switch (ledMode) {
    case LED_SETUP:   on = (t / 100) % 2;          break;   // fast blink
    case LED_PROBLEM: on = (t / 600) % 2;          break;   // slow blink
    case LED_READY:   on = true;                   break;   // solid
    case LED_DRAWING: on = (t % 1000) < 120 || ((t % 1000) > 240 && (t % 1000) < 360); break;
  }
  digitalWrite(STATUS_LED, on ? HIGH : LOW);
}

// =====================================================================
// LINK TO THE ARDUINO MEGA (Serial2)
// =====================================================================
HardwareSerial &Mega = Serial2;
String   megaLine;
uint32_t megaLastHeard = 0;
uint32_t lastPing      = 0;
bool     megaEverHeard = false;

// ---------- the job we are working on ----------
enum JobStage { JOB_NONE, JOB_LOADING, JOB_STARTING, JOB_DRAWING, JOB_FINISHED };
struct Job {
  JobStage stage = JOB_NONE;
  String   id;
  String   status;      // loading / drawing / completed / failed / stopped
  String   message;
  int      row  = 0;
  int      rows = GRID_ROWS;
  uint32_t since = 0;
  bool     stopSent = false;
} job;

bool reportNow = false;   // send a heartbeat right away (job finished)

bool jobBusy() {
  return job.stage == JOB_LOADING || job.stage == JOB_STARTING || job.stage == JOB_DRAWING;
}

bool megaConnected() {
  if (!megaEverHeard) return false;
  uint32_t limit = (job.stage == JOB_DRAWING) ? MEGA_DRAW_TIMEOUT_MS : MEGA_IDLE_TIMEOUT_MS;
  return millis() - megaLastHeard < limit;
}

void finishJob(const char *status, const String &message) {
  job.stage = JOB_FINISHED;
  job.status = status;
  job.message = message;
  reportNow = true;
  Serial.printf("[job] %s: %s\n", status, message.c_str());
}

// Send a long line in small pieces so the Mega's 64-byte buffer never overflows
void sendToMega(const String &line) {
  const char *p = line.c_str();
  size_t n = line.length();
  for (size_t i = 0; i < n; i += 48) {
    size_t len = (n - i < 48) ? (n - i) : 48;
    Mega.write((const uint8_t *)p + i, len);
    Mega.flush();
    delay(4);
  }
  Mega.write('\n');
  Mega.flush();
}

void handleMegaLine(const String &line) {
  megaLastHeard = millis();
  megaEverHeard = true;

  int sp = line.indexOf(' ');
  String cmd = (sp < 0) ? line : line.substring(0, sp);

  if (cmd == "READY") {
    if (job.stage == JOB_DRAWING) finishJob("failed", "The Arduino restarted while drawing");
  } else if (cmd == "MAPOK") {
    if (job.stage == JOB_LOADING) {
      Serial.println("[mega] heightmap loaded, starting");
      sendToMega("START");
      job.stage = JOB_STARTING;
      job.since = millis();
    }
  } else if (cmd == "MAPERR") {
    if (job.stage == JOB_LOADING) finishJob("failed", "Arduino rejected the heightmap (" + line + ")");
  } else if (cmd == "NOMAP") {
    if (job.stage == JOB_STARTING) finishJob("failed", "Arduino has no heightmap loaded");
  } else if (cmd == "BUSY") {
    if (job.stage == JOB_LOADING || job.stage == JOB_STARTING) finishJob("failed", "Arduino is busy");
  } else if (cmd == "STARTED") {
    if (job.stage == JOB_STARTING || job.stage == JOB_LOADING) {
      job.stage = JOB_DRAWING;
      job.status = "drawing";
      job.message = "Drawing";
      reportNow = true;
      Serial.println("[mega] drawing started");
    }
  } else if (cmd == "ROW") {
    int a = line.indexOf(' ');
    int b = line.indexOf(' ', a + 1);
    if (a > 0 && b > a && job.stage == JOB_DRAWING) {
      job.row  = line.substring(a + 1, b).toInt();
      job.rows = line.substring(b + 1).toInt();
      job.message = "Row " + String(job.row) + " of " + String(job.rows);
      Serial.printf("[mega] row %d / %d\n", job.row, job.rows);
    }
  } else if (cmd == "DONE") {
    if (job.stage == JOB_DRAWING) finishJob("completed", "Completed");
  } else if (cmd == "STOPPED") {
    if (job.stage == JOB_DRAWING) finishJob("stopped", "Stopped");
  }
  // Other lines ("Image row 12", "group 1: push" ...) only show the Mega is alive.
}

void readMega() {
  while (Mega.available()) {
    char c = Mega.read();
    if (c == '\r') continue;
    if (c == '\n') {
      megaLine.trim();
      if (megaLine.length()) handleMegaLine(megaLine);
      megaLine = "";
    } else if (megaLine.length() < 160) {
      megaLine += c;
    }
  }
}

void checkMegaTimeouts() {
  uint32_t now = millis();
  // Ping while idle so we know the Mega is there
  if (!jobBusy() && now - lastPing > PING_EVERY_MS) {
    lastPing = now;
    sendToMega("PING");
  }
  if ((job.stage == JOB_LOADING || job.stage == JOB_STARTING) && now - job.since > MEGA_REPLY_MS) {
    finishJob("failed", job.stage == JOB_LOADING ? "Arduino did not confirm the heightmap"
                                                 : "Arduino did not start");
  }
  if (job.stage == JOB_DRAWING && now - megaLastHeard > MEGA_DRAW_TIMEOUT_MS) {
    finishJob("failed", "Arduino stopped answering while drawing");
  }
}

// ---------- a new job from the server ----------
int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

void startJob(const String &id, int rows, int cols, const String &hex, long checksum) {
  job = Job();
  job.id = id;
  job.status = "loading";
  job.message = "Loading heightmap into the Arduino";
  job.since = millis();
  Serial.printf("[job] new job %s\n", id.c_str());

  // Check the data before it goes anywhere near the machine
  if (rows != GRID_ROWS || cols != GRID_COLS) {
    finishJob("failed", "Wrong size " + String(rows) + "x" + String(cols) + " (machine is 21x21)");
    return;
  }
  if ((int)hex.length() != MAP_HEX_LEN) {
    finishJob("failed", "Heightmap has the wrong length");
    return;
  }
  uint32_t sum = 0;
  for (int i = 0; i < MAP_HEX_LEN; i += 2) {
    int hi = hexVal(hex[i]), lo = hexVal(hex[i + 1]);
    if (hi < 0 || lo < 0) { finishJob("failed", "Heightmap contains bad characters"); return; }
    sum += (hi << 4) | lo;
  }
  if ((long)(sum & 0xFFFF) != checksum) {
    finishJob("failed", "Checksum does not match (data damaged on the way)");
    return;
  }

  char cs[5];
  snprintf(cs, sizeof(cs), "%04X", (unsigned)(sum & 0xFFFF));
  String upper = hex;
  upper.toUpperCase();
  while (Mega.available()) Mega.read();        // drop old replies
  megaLine = "";
  sendToMega("MAP 21 21 " + upper + " " + cs);
  job.stage = JOB_LOADING;
  job.since = millis();
}

// =====================================================================
// SERVER (heartbeat)
// =====================================================================
uint32_t lastBeat = 0;
bool     serverOk = false;
uint32_t backoffUntil = 0;
WiFiClientSecure secureClient;
WiFiClient       plainClient;

const char *machineState() {
  if (!megaConnected()) return "offline_arduino";
  if (job.stage == JOB_DRAWING) return "drawing";
  if (job.stage == JOB_LOADING || job.stage == JOB_STARTING) return "loading";
  return "idle";
}

void heartbeat() {
  JsonDocument body;
  body["arduino_connected"] = megaConnected();
  body["port"]     = "ESP32";
  body["state"]    = machineState();
  body["busy"]     = jobBusy();
  body["simulate"] = false;
  body["device"]   = "esp32";
  body["hex"]      = true;            // send the map as hex text, please
  if (job.stage != JOB_NONE) {
    JsonObject j = body["job"].to<JsonObject>();
    j["id"]      = job.id;
    j["status"]  = job.status;
    j["row"]     = job.row;
    j["rows"]    = job.rows;
    j["message"] = job.message;
  } else {
    body["job"] = nullptr;
  }
  String payload;
  serializeJson(body, payload);

  String url = cfgServer + "/api/agent/heartbeat";
  HTTPClient http;
  bool ok;
  if (url.startsWith("https://")) ok = http.begin(secureClient, url);
  else                            ok = http.begin(plainClient, url);
  if (!ok) { serverOk = false; Serial.println("[server] bad server address"); return; }
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.setConnectTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Agent-Token", cfgToken);

  int code = http.POST(payload);
  String resp = (code > 0) ? http.getString() : "";
  http.end();

  if (code == 401) {
    serverOk = false;
    Serial.println("[server] AGENT_TOKEN refused. Fix it on the setup page (type 'setup').");
    backoffUntil = millis() + 10000;
    return;
  }
  if (code != 200) {
    static uint32_t lastErrPrint = 0;
    if (serverOk || millis() - lastErrPrint > 30000) {      // don't flood the Serial Monitor
      lastErrPrint = millis();
      if (code > 0) Serial.printf("[server] error %d from %s\n", code, url.c_str());
      else Serial.printf("[server] can't reach %s (%s)\n", url.c_str(), HTTPClient::errorToString(code).c_str());
    }
    serverOk = false;
    return;
  }
  if (!serverOk) Serial.println("[server] connected");
  serverOk = true;

  // The finished job has been reported now
  if (job.stage == JOB_FINISHED) job = Job();

  JsonDocument reply;
  if (deserializeJson(reply, resp)) {
    Serial.println("[server] could not read the reply");
    return;
  }

  if ((reply["stop"] | false) && job.stage == JOB_DRAWING && !job.stopSent) {
    Serial.println("[job] stop requested from the website");
    sendToMega("STOP");
    job.stopSent = true;
  }

  JsonVariant nj = reply["job"];
  if (!nj.isNull() && job.stage == JOB_NONE) {
    startJob(nj["id"] | "", nj["rows"] | 0, nj["cols"] | 0, nj["hex"] | "", nj["checksum"] | -1L);
    reportNow = true;
  }
}

// =====================================================================
// WIFI SETUP PAGE
// =====================================================================
WebServer web(80);
DNSServer dns;
bool     portalOn = false;
uint32_t portalStarted = 0;
uint32_t portalLastUse = 0;
String   scanOptions;

String htmlEscape(const String &s) {
  String o;
  for (char c : s) {
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else o += c;
  }
  return o;
}

void scanWifi() {
  int n = WiFi.scanNetworks();
  scanOptions = "";
  for (int i = 0; i < n && i < 20; i++) {
    String name = WiFi.SSID(i);
    if (name == SETUP_AP_NAME) continue;
    if (name.length() == 0 || scanOptions.indexOf("\"" + htmlEscape(name) + "\"") >= 0) continue;
    scanOptions += "<option value=\"" + htmlEscape(name) + "\">";
  }
  WiFi.scanDelete();
}

const char PAGE_HEAD[] PROGMEM = R"HTML(<!DOCTYPE html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Feel2See setup</title>
<style>body{font-family:system-ui,sans-serif;background:#E6EAEE;color:#17222E;margin:0;padding:20px}
.card{max-width:420px;margin:auto;background:#F6F8FA;border:1px solid #C9D1D9;border-radius:14px;padding:20px}
h1{font-size:1.4rem;margin:0 0 4px}p{color:#5B6876;margin:0 0 16px}
label{display:block;font-weight:700;margin:14px 0 5px}
input{width:100%;box-sizing:border-box;font-size:1rem;padding:10px;border:1px solid #C9D1D9;border-radius:8px}
button{margin-top:20px;width:100%;padding:12px;font-size:1.05rem;font-weight:700;border:0;border-radius:9px;background:#1F5FD1;color:#fff}
small{color:#5B6876}a{color:#1F5FD1}</style></head><body><div class="card">)HTML";

void pageRoot() {
  portalLastUse = millis();
  String h = FPSTR(PAGE_HEAD);
  h += "<h1>Feel2See setup</h1><p>Choose the WiFi the machine should use: your router or a phone hotspot (2.4 GHz), not Feel2See-Setup.</p>";
  h += "<form method='POST' action='/save'>";
  h += "<label>WiFi name</label><input name='ssid' list='nets' required value=\"" + htmlEscape(cfgSsid) + "\">";
  h += "<datalist id='nets'>" + scanOptions + "</datalist>";
  h += "<small><a href='/rescan'>Search again</a></small>";
  h += "<label>WiFi password</label><input name='pass' type='password' placeholder='leave empty to keep the saved one'>";
  h += "<label>Server address</label><input name='server' required value=\"" + htmlEscape(cfgServer) + "\">";
  h += "<label>Agent token</label><input name='token' required value=\"" + htmlEscape(cfgToken) + "\">";
  h += "<button type='submit'>Save and connect</button></form></div></body></html>";
  web.send(200, "text/html", h);
}

void pageRescan() {
  scanWifi();
  web.sendHeader("Location", "/");
  web.send(302, "text/plain", "");
}

void pageSave() {
  String ssid   = web.arg("ssid");   ssid.trim();
  String pass   = web.arg("pass");
  String server = web.arg("server"); server.trim();
  String token  = web.arg("token");  token.trim();
  while (server.endsWith("/")) server.remove(server.length() - 1);

  String err;
  if (ssid.length() == 0) err = "Enter the WiFi name.";
  else if (ssid == SETUP_AP_NAME) err = "Feel2See-Setup is this machine's own setup network. Enter your router's or phone hotspot's WiFi name.";
  else if (!server.startsWith("http://") && !server.startsWith("https://")) err = "Server address must start with https:// or http://";
  else if (token.length() == 0) err = "Enter the agent token.";
  if (err.length()) {
    web.send(400, "text/html", String(FPSTR(PAGE_HEAD)) + "<h1>Not saved</h1><p>" + err + "</p><a href='/'>Back</a></div></body></html>");
    return;
  }
  if (pass.length() == 0 && ssid == cfgSsid) pass = cfgPass;   // keep the saved password
  saveSettings(ssid, pass, server, token);
  web.send(200, "text/html", String(FPSTR(PAGE_HEAD)) +
           "<h1>Saved</h1><p>The machine restarts and joins <b>" + htmlEscape(ssid) +
           "</b>. The LED stays on when everything is connected.</p></div></body></html>");
  delay(1500);
  ESP.restart();
}

void startPortal(const char *why) {
  Serial.printf("[setup] %s -> opening WiFi '%s' (password '%s'), page at 192.168.4.1\n",
                why, SETUP_AP_NAME, SETUP_AP_PASS);
  WiFi.disconnect(true);                         // stop the failed attempt first
  delay(300);
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(SETUP_AP_NAME, SETUP_AP_PASS);
  delay(200);
  scanWifi();
  dns.start(53, "*", WiFi.softAPIP());          // phones open the page by themselves
  web.on("/", pageRoot);
  web.on("/rescan", pageRescan);
  web.on("/save", HTTP_POST, pageSave);
  web.onNotFound(pageRoot);
  web.begin();
  portalOn = true;
  portalStarted = portalLastUse = millis();
  ledMode = LED_SETUP;
  if (cfgSsid.length() && cfgSsid != SETUP_AP_NAME)
    WiFi.begin(cfgSsid.c_str(), cfgPass.c_str());   // keep trying in the background
}

void stopPortal() {
  web.stop();
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  portalOn = false;
  Serial.println("[setup] saved WiFi is back, closing the setup page");
}

void portalLoop() {
  dns.processNextRequest();
  web.handleClient();
  // Saved WiFi came back and nobody is using the page -> go online
  if (WiFi.status() == WL_CONNECTED && WiFi.softAPgetStationNum() == 0 && millis() - portalStarted > 15000) {
    stopPortal();
    return;
  }
  if (millis() - portalLastUse > PORTAL_MAX_MS && WiFi.softAPgetStationNum() == 0) {
    Serial.println("[setup] unused for 10 minutes, restarting");
    ESP.restart();
  }
}

// =====================================================================
// WIFI
// =====================================================================
bool connectWifi(uint32_t timeoutMs) {
  if (cfgSsid.length() == 0 || cfgSsid == SETUP_AP_NAME) return false;
  Serial.printf("[wifi] connecting to '%s'", cfgSsid.c_str());
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(cfgSsid.c_str(), cfgPass.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < timeoutMs) {
    updateLed();
    readMega();
    delay(100);
    if ((millis() - t0) % 1000 < 100) Serial.print('.');
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("[wifi] connected, IP %s\n", WiFi.localIP().toString().c_str());
    return true;
  }
  Serial.println("[wifi] could not connect");
  return false;
}

// =====================================================================
// SERIAL MONITOR COMMANDS (USB): "status", "setup"
// =====================================================================
String usbLine;
void printStatus() {
  Serial.println("---- Feel2See bridge ----");
  Serial.printf("WiFi:   %s (%s)\n", cfgSsid.c_str(), WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "not connected");
  Serial.printf("Server: %s (%s)\n", cfgServer.c_str(), serverOk ? "OK" : "not reachable");
  Serial.printf("Mega:   %s\n", megaConnected() ? "answering" : "NOT answering - check wiring");
  Serial.printf("Job:    %s %s\n", job.id.c_str(), job.status.c_str());
}
void readUsb() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      usbLine.trim();
      if (usbLine == "status") printStatus();
      else if (usbLine == "setup" && !portalOn) startPortal("asked from Serial Monitor");
      usbLine = "";
    } else if (usbLine.length() < 40) usbLine += c;
  }
}

// =====================================================================
// SETUP / LOOP
// =====================================================================
void setup() {
  Serial.begin(115200);
  pinMode(STATUS_LED, OUTPUT);
  pinMode(BOOT_BUTTON, INPUT_PULLUP);
  Mega.setRxBufferSize(2048);
  Mega.begin(MEGA_BAUD, SERIAL_8N1, MEGA_RX_PIN, MEGA_TX_PIN);
  delay(200);
  Serial.println("\n=== Feel2See ESP32 bridge ===");
  loadSettings();
  secureClient.setInsecure();      // HTTPS without storing the server's certificate

  // Press BOOT in the first 5 s to open the setup page
  uint32_t t0 = millis();
  bool wantSetup = false;
  while (millis() - t0 < 5000) {
    ledMode = LED_PROBLEM; updateLed();
    if (digitalRead(BOOT_BUTTON) == LOW) { wantSetup = true; break; }
    delay(20);
  }

  if (wantSetup)                         startPortal("BOOT button pressed");
  else if (cfgSsid.length() == 0)        startPortal("no WiFi saved yet");
  else if (!connectWifi(WIFI_TIMEOUT_MS)) startPortal("saved WiFi not found");

  sendToMega("PING");
  lastPing = millis();
}

void loop() {
  readUsb();
  readMega();
  checkMegaTimeouts();

  if (portalOn) {
    portalLoop();
    updateLed();
    return;
  }

  uint32_t now = millis();
  if (WiFi.status() == WL_CONNECTED && now > backoffUntil &&
      (reportNow || now - lastBeat >= HEARTBEAT_MS)) {
    reportNow = false;
    lastBeat = now;
    heartbeat();
  }
  if (WiFi.status() != WL_CONNECTED) serverOk = false;

  if (job.stage == JOB_DRAWING || job.stage == JOB_LOADING || job.stage == JOB_STARTING) ledMode = LED_DRAWING;
  else if (serverOk && megaConnected()) ledMode = LED_READY;
  else ledMode = LED_PROBLEM;
  updateLed();
}
