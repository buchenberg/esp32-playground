// Agent hands — expose the ESP32 to an MCP client, plus a browser UI.
//
// Board API (all GET, JSON):
//   /status                chip, heap, uptime, RSSI, OTA slot
//   /blink?count&ms&pin    pulse a physical pin
//   /gpio?pin&value        drive one allowlisted physical pin
//   /scan                  nearby WiFi networks
//
// Virtual UI state — what the browser renders and the agent manipulates:
//   /                      the page itself (embedded, no filesystem)
//   /ui/state              {leds, gauge, label, pins, telemetry}
//   /ui/led?id&value       value = 1 | 0 | toggle (default toggle)
//   /ui/gauge?value        0..100
//   /ui/label?text         free text, shown as-is
//
// The virtual elements exist because this board's onboard LED pin is
// unconfirmed: they give the agent something to visibly move with no hardware.

#include <Arduino.h>
#include <ArduinoOTA.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_ota_ops.h>

#include "lnn_core.h"
#include "train_curve.h"
#include "web_html.h"  // the page, generated from web/ by tools/embed_web.py

#if __has_include("secrets.h")
#include "secrets.h"
#endif

#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD ""
#endif
#ifndef OTA_PASSWORD
#define OTA_PASSWORD ""
#endif
#ifndef OTA_HOSTNAME
#define OTA_HOSTNAME "yaah-esp32"
#endif

namespace {

// Safe to drive after boot: no strapping pins, no flash pins, all output-capable.
constexpr uint8_t kSafePins[] = {2, 4, 5, 13, 14, 15, 16, 17, 18, 19,
                                 21, 22, 23, 25, 26, 27, 32, 33};
constexpr size_t kSafePinCount = sizeof(kSafePins) / sizeof(kSafePins[0]);

constexpr uint8_t kDefaultLedPin = 2;
constexpr size_t kVledCount = 8;
constexpr unsigned long kHeartbeatMs = 5000;

WebServer g_server(80);

bool g_vled[kVledCount] = {false};
long g_gauge = 0;
String g_label = "agent hands";
unsigned long g_pulses = 0;
int g_lastPin = -1;
int g_lastValue = -1;
int8_t g_pinState[40];  // last level written per GPIO, -1 = untouched
unsigned long g_lastHeartbeat = 0;
bool g_otaStarted = false;

// --- liquid networks ---------------------------------------------------------
// Two 8-neuron liquid time-constant networks.  Both come from include/
// lnn_core.h, which is the same file training/verify_core.cpp compiles, so what
// runs here is the arithmetic the cross-check proved against torch (mean
// disagreement ~6e-6 over 150 steps).
//
//   hand-picked   weights a human chose; the same dance every boot
//   trained       weights gradient descent chose (training/ltc.py)
//
// Both integrate at 50 Hz on a 20 ms tick, always, whichever one the page is
// looking at.  The page can also stop time and advance one tick at a time, and
// read every intermediate value -- tau, the tau in force, the pull, the step --
// which is the difference between watching dynamics and understanding them.
lnn::Handpicked g_hp;
lnn::Trained g_tr;
float g_trProb[lnn::kClasses];

constexpr unsigned long kLnnDtMs = 20;  // 50 Hz
constexpr float kAutoHz = 0.15f;        // the "breathing" default

enum Drive { kDriveAuto, kDriveManual, kDriveSine };
Drive g_drive = kDriveAuto;
float g_hz = 0.5f;        // sine drive frequency, Hz
float g_manual = 0.0f;    // held signal, -1..1
float g_sinePhase = 0.0f;
float g_signal = 0.0f;    // the input both networks just saw
bool g_paused = false;
bool g_trainedEngine = true;  // which network the page is inspecting
unsigned long g_lnnLast = 0;
unsigned long g_lnnAcc = 0;
unsigned long g_steps = 0;

void initLnn() {
  lnn::handpickedInit(g_hp);
  lnn::trainedInit(g_tr);
  lnn::trainedProbs(g_tr, g_trProb);
}

// Phase is accumulated rather than read off millis(), so pausing freezes the
// input too -- otherwise stepping would show a signal that jumps between ticks.
float driveSignal() {
  if (g_drive == kDriveManual) {
    return g_manual;
  }
  const float hz = (g_drive == kDriveAuto) ? kAutoHz : g_hz;
  g_sinePhase = fmodf(g_sinePhase + 2.0f * PI * hz * lnn::kDt, 2.0f * PI);
  return sinf(g_sinePhase);
}

void lnnStep() {
  g_signal = driveSignal();
  lnn::handpickedStep(g_hp, g_signal);
  lnn::trainedStep(g_tr, g_signal);
  lnn::trainedProbs(g_tr, g_trProb);
  ++g_steps;
}

void lnnTick() {
  const unsigned long now = millis();
  const unsigned long elapsed = now - g_lnnLast;
  g_lnnLast = now;
  if (g_paused) {
    g_lnnAcc = 0;  // stepping is explicit; don't bank time
    return;
  }
  g_lnnAcc += (elapsed > 200) ? 200 : elapsed;  // no burst after a stall
  while (g_lnnAcc >= kLnnDtMs) {
    g_lnnAcc -= kLnnDtMs;
    lnnStep();
  }
}

const char* driveName() {
  switch (g_drive) {
    case kDriveManual:
      return "manual";
    case kDriveSine:
      return "sine";
    default:
      return "auto";
  }
}

bool pinAllowed(long pin) {
  for (size_t i = 0; i < kSafePinCount; ++i) {
    if (kSafePins[i] == pin) {
      return true;
    }
  }
  return false;
}

long argLong(const char* name, long fallback) {
  if (!g_server.hasArg(name)) {
    return fallback;
  }
  const String& raw = g_server.arg(name);
  char* end = nullptr;
  const long value = strtol(raw.c_str(), &end, 10);
  return (end != nullptr && *end == '\0') ? value : fallback;
}

// Minimal JSON string escaping: the label is agent-controlled, so quotes and
// control characters must not be able to break the payload.
String jsonEscape(const String& in) {
  String out;
  out.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); ++i) {
    const char c = in[i];
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<unsigned char>(c) < 0x20) {
      out += ' ';
    } else {
      out += c;
    }
  }
  return out;
}

void sendJson(int code, const String& body) { g_server.send(code, "application/json", body); }

void sendError(int code, const String& message) {
  sendJson(code, String("{\"error\":\"") + jsonEscape(message) + "\"}");
}


void handleIndex() { g_server.send_P(200, "text/html", kIndexHtml); }

void handleStatus() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  String body = "{";
  body += "\"chip\":\"" + String(ESP.getChipModel()) + "\"";
  body += ",\"revision\":" + String(ESP.getChipRevision());
  body += ",\"cores\":" + String(ESP.getChipCores());
  body += ",\"cpu_mhz\":" + String(getCpuFrequencyMhz());
  body += ",\"flash_bytes\":" + String(ESP.getFlashChipSize());
  body += ",\"heap_free\":" + String(ESP.getFreeHeap());
  body += ",\"uptime_s\":" + String(millis() / 1000);
  body += ",\"slot\":\"" + String(running != nullptr ? running->label : "unknown") + "\"";
  body += ",\"hostname\":\"" + String(OTA_HOSTNAME) + ".local\"";
  body += ",\"mac\":\"" + WiFi.macAddress() + "\"";
  body += ",\"ip\":\"" +
          (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String("")) + "\"";
  body += ",\"rssi_dbm\":" + String(WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0);
  body += ",\"default_led_pin\":" + String(kDefaultLedPin);
  body += ",\"pulses\":" + String(g_pulses);
  body += ",\"last_pin\":" + String(g_lastPin);
  body += ",\"last_value\":" + String(g_lastValue);

  String allowed;
  for (size_t i = 0; i < kSafePinCount; ++i) {
    if (i > 0) {
      allowed += ",";
    }
    allowed += String(kSafePins[i]);
  }
  body += ",\"safe_pins\":[" + allowed + "]";
  body += "}";
  sendJson(200, body);
}

void handleUiState() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  String body = "{\"leds\":[";
  for (size_t i = 0; i < kVledCount; ++i) {
    if (i > 0) {
      body += ",";
    }
    body += g_vled[i] ? "1" : "0";
  }
  body += "],\"gauge\":" + String(g_gauge);
  body += ",\"label\":\"" + jsonEscape(g_label) + "\"";
  body += ",\"lnn_out\":" + String(g_hp.out, 3);
  body += ",\"stim\":" + String(g_signal, 3);
  body += ",\"lnn_auto\":" + String(g_drive == kDriveAuto ? 1 : 0);
  body += ",\"pulses\":" + String(g_pulses);
  body += ",\"heap_free\":" + String(ESP.getFreeHeap());
  body += ",\"uptime_s\":" + String(millis() / 1000);
  body += ",\"slot\":\"" + String(running != nullptr ? running->label : "unknown") + "\"";
  body += ",\"ip\":\"" +
          (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String("")) + "\"";
  body += ",\"rssi_dbm\":" + String(WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0);

  body += ",\"pins\":[";
  bool first = true;
  for (int pin = 0; pin < 40; ++pin) {
    if (g_pinState[pin] < 0) {
      continue;
    }
    if (!first) {
      body += ",";
    }
    first = false;
    body += String("{\"pin\":") + pin + ",\"value\":" + g_pinState[pin] + "}";
  }
  body += "]}";
  sendJson(200, body);
}

void handleUiLed() {
  const long id = argLong("id", -1);
  if (id < 0 || (size_t)id >= kVledCount) {
    sendError(400, String("id must be 0..") + (kVledCount - 1));
    return;
  }

  const String want = g_server.hasArg("value") ? g_server.arg("value") : String("toggle");
  bool next;
  if (want == "toggle") {
    next = !g_vled[id];
  } else if (want == "1" || want == "on") {
    next = true;
  } else if (want == "0" || want == "off") {
    next = false;
  } else {
    sendError(400, "value must be 1, 0, or toggle");
    return;
  }
  g_vled[id] = next;

  Serial.printf("ui: led %ld -> %d\n", id, next ? 1 : 0);
  sendJson(200, String("{\"ok\":true,\"id\":") + id + ",\"value\":" + (next ? 1 : 0) + "}");
}

void handleUiGauge() {
  if (!g_server.hasArg("value")) {
    sendError(400, "value required (0..100)");
    return;
  }
  g_gauge = max(0L, min(100L, argLong("value", 0)));
  Serial.printf("ui: gauge -> %ld\n", g_gauge);
  sendJson(200, String("{\"ok\":true,\"gauge\":") + g_gauge + "}");
}

void handleUiLabel() {
  g_label = g_server.arg("text");
  if (g_label.length() > 120) {
    g_label = g_label.substring(0, 120);
  }
  Serial.printf("ui: label -> \"%s\"\n", g_label.c_str());
  sendJson(200, String("{\"ok\":true,\"label\":\"") + jsonEscape(g_label) + "\"}");
}

void appendFloats(String& body, const float* v, size_t n, int digits) {
  body += "[";
  for (size_t i = 0; i < n; ++i) {
    if (i > 0) {
      body += ",";
    }
    body += String(v[i], digits);
  }
  body += "]";
}

// Everything the page needs to draw either network, internals included: per
// neuron its base time constant, the tau in force this step, what is pulling
// it, and how far it moved.  Numbers rather than adjectives, because the whole
// point is that you can check the arithmetic yourself.
void handleLnn() {
  String body = "{";
  body += "\"dt_ms\":" + String(kLnnDtMs);
  body += ",\"mode\":\"" + String(driveName()) + "\"";
  body += ",\"paused\":" + String(g_paused ? 1 : 0);
  body += ",\"steps\":" + String(g_steps);
  body += ",\"u\":" + String(g_signal, 4);
  body += ",\"engine\":\"" + String(g_trainedEngine ? "trained" : "handpicked") + "\"";

  body += ",\"hp\":{\"s\":";
  appendFloats(body, g_hp.s, lnn::kNeurons, 4);
  body += ",\"tau\":";
  appendFloats(body, g_hp.tau, lnn::kNeurons, 4);
  body += ",\"tauEff\":";
  appendFloats(body, g_hp.tauEff, lnn::kNeurons, 4);
  body += ",\"drive\":";
  appendFloats(body, g_hp.drive, lnn::kNeurons, 3);
  body += ",\"act\":";
  appendFloats(body, g_hp.act, lnn::kNeurons, 4);
  body += ",\"delta\":";
  appendFloats(body, g_hp.delta, lnn::kNeurons, 5);
  body += ",\"out\":" + String(g_hp.out, 4) + "}";

  body += ",\"tr\":{\"s\":";
  appendFloats(body, g_tr.s, lnn::kNeurons, 4);
  body += ",\"tau\":";
  appendFloats(body, lnn::kTauBase, lnn::kNeurons, 4);
  body += ",\"tauEff\":";
  appendFloats(body, g_tr.tauEff, lnn::kNeurons, 4);
  body += ",\"f\":";
  appendFloats(body, g_tr.f, lnn::kNeurons, 4);
  body += ",\"act\":";
  appendFloats(body, g_tr.act, lnn::kNeurons, 4);
  body += ",\"delta\":";
  appendFloats(body, g_tr.delta, lnn::kNeurons, 5);
  body += ",\"prob\":";
  appendFloats(body, g_trProb, lnn::kClasses, 4);
  body += ",\"cls\":" + String(lnn::trainedClass(g_tr));
  body += ",\"k\":" + String(lnn::kLeakGain, 3) + "}";

  // Flat aliases of the selected network, so older clients keep working: this
  // is the shape the panel used before the trained network existed.
  const bool trained = g_trainedEngine;
  body += ",\"s\":";
  appendFloats(body, trained ? g_tr.s : g_hp.s, lnn::kNeurons, 4);
  body += ",\"tau\":";
  appendFloats(body, trained ? lnn::kTauBase : g_hp.tau, lnn::kNeurons, 4);
  body += ",\"out\":" + String(trained ? g_trProb[lnn::trainedClass(g_tr)] : g_hp.out, 4);
  body += ",\"stim\":" + String(g_signal, 4);
  body += ",\"auto\":" + String(g_drive == kDriveAuto ? 1 : 0);
  body += ",\"hz\":" + String(g_drive == kDriveAuto ? kAutoHz : g_hz, 3);
  body += "}";
  sendJson(200, body);
}

// What training measured, so the page plots the run rather than a number
// somebody typed in.
void handleLnnTraining() {
  String body = "{\"acc\":" + String(lnn::kFinalAcc, 4);
  body += ",\"steps\":" + String(lnn::kTrainSteps);
  body += ",\"settle_s\":" + String(lnn::kSettleS, 3);
  body += ",\"bands\":[0.300,0.533,0.949,1.687,3.000]";
  body += ",\"curve\":[";
  for (int i = 0; i < lnn::kCurveCount; ++i) {
    if (i > 0) {
      body += ",";
    }
    body += "[" + String(lnn::kCurveSteps[i]) + "," + String(lnn::kCurveAcc[i], 4) + "]";
  }
  body += "]}";
  sendJson(200, body);
}

// Drive the network: mode=auto|manual|sine, value=0..100, hz=0.05..10.
void handleStimulus() {
  if (g_server.hasArg("mode")) {
    const String mode = g_server.arg("mode");
    if (mode == "auto") {
      g_drive = kDriveAuto;
    } else if (mode == "manual") {
      g_drive = kDriveManual;
    } else if (mode == "sine") {
      g_drive = kDriveSine;
    } else {
      sendError(400, "mode must be auto, manual or sine");
      return;
    }
  }
  if (g_server.hasArg("hz")) {
    const float hz = g_server.arg("hz").toFloat();
    if (!(hz > 0.0f)) {
      sendError(400, "hz must be a positive number");
      return;
    }
    g_hz = (hz < 0.05f) ? 0.05f : ((hz > 10.0f) ? 10.0f : hz);
    g_drive = kDriveSine;
  }
  if (g_server.hasArg("value")) {
    const long raw = argLong("value", 0);
    g_manual = static_cast<float>(max(0L, min(100L, raw))) / 50.0f - 1.0f;  // 0..100 -> -1..1
    g_drive = kDriveManual;
  }
  String body = "{\"ok\":true,\"mode\":\"";
  body += driveName();
  body += "\",\"hz\":" + String(g_hz, 3);
  body += ",\"u\":" + String(g_signal, 3);
  body += ",\"stim\":" + String(g_manual, 3);
  body += ",\"auto\":" + String(g_drive == kDriveAuto ? 1 : 0) + "}";
  sendJson(200, body);
}

// Freeze the integration, or advance it by exactly one 20 ms tick.  Stepping is
// how the machinery stops being magic: every bar moves by one fixed formula,
// once per tick, and nothing else happens in between.
void handleLnnPause() {
  const String on = g_server.arg("on");
  if (on == "0") {
    g_paused = false;
  } else if (on == "1") {
    g_paused = true;
  } else {
    g_paused = !g_paused;
  }
  sendJson(200, String("{\"ok\":true,\"paused\":") + String(g_paused ? 1 : 0) + "}");
}

void handleLnnStep() {
  g_paused = true;  // stepping implies stopped
  lnnStep();
  sendJson(200, String("{\"ok\":true,\"paused\":1,\"steps\":") + String(g_steps) + "}");
}

void handleLnnEngine() {
  const String name = g_server.arg("name");
  if (name == "trained") {
    g_trainedEngine = true;
  } else if (name == "handpicked") {
    g_trainedEngine = false;
  } else {
    sendError(400, "name must be trained or handpicked");
    return;
  }
  sendJson(200, String("{\"ok\":true,\"engine\":\"") + name + "\"}");
}

void handleBlink() {
  const long pin = argLong("pin", kDefaultLedPin);
  const long count = max(1L, min(20L, argLong("count", 3)));
  const long ms = max(20L, min(1000L, argLong("ms", 120)));

  if (!pinAllowed(pin)) {
    sendError(400, String("pin ") + pin + " not allowlisted");
    return;
  }

  // Deliberately blocking: the reply itself doubles as completion.
  pinMode((uint8_t)pin, OUTPUT);
  for (long i = 0; i < count; ++i) {
    digitalWrite((uint8_t)pin, HIGH);
    delay((unsigned long)ms);
    digitalWrite((uint8_t)pin, LOW);
    delay((unsigned long)ms);
    ++g_pulses;
  }
  g_lastPin = (int)pin;
  g_lastValue = 0;
  g_pinState[pin] = 0;

  sendJson(200, String("{\"ok\":true,\"pin\":") + pin + ",\"count\":" + count +
                    ",\"ms\":" + ms + ",\"pulses\":" + String(g_pulses) + "}");
}

void handleGpio() {
  const long pin = argLong("pin", -1);
  const long value = argLong("value", -1);

  if (!pinAllowed(pin)) {
    sendError(400, String("pin ") + pin + " not allowlisted");
    return;
  }
  if (value != 0 && value != 1) {
    sendError(400, "value must be 0 or 1");
    return;
  }

  pinMode((uint8_t)pin, OUTPUT);
  digitalWrite((uint8_t)pin, value == 1 ? HIGH : LOW);
  g_lastPin = (int)pin;
  g_lastValue = (int)value;
  g_pinState[pin] = (int8_t)value;

  sendJson(200, String("{\"ok\":true,\"pin\":") + pin + ",\"value\":" + value + "}");
}

void handleScan() {
  const int found = WiFi.scanNetworks(/*async=*/false, /*show_hidden=*/false);
  String body = String("{\"count\":") + found + ",\"networks\":[";
  for (int i = 0; i < found; ++i) {
    if (i > 0) {
      body += ",";
    }
    body += "{\"ssid\":\"" + jsonEscape(WiFi.SSID(i)) + "\",\"rssi_dbm\":" + String(WiFi.RSSI(i)) +
            ",\"channel\":" + String(WiFi.channel(i)) + "}";
  }
  body += "]}";
  WiFi.scanDelete();

  // A scan briefly drops the link; the core reconnects on its own.
  sendJson(200, body);
}

void handleNotFound() { sendError(404, "no such endpoint"); }

void startOta() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  if (OTA_PASSWORD[0] != '\0' && strstr(OTA_PASSWORD, "CHANGEME") == nullptr) {
    ArduinoOTA.setPassword(OTA_PASSWORD);
  }
  ArduinoOTA.onStart([]() { Serial.println("ota: start"); });
  ArduinoOTA.onEnd([]() { Serial.println("ota: done, rebooting"); });
  ArduinoOTA.onError([](ota_error_t error) { Serial.printf("ota: error[%u]\n", error); });
  ArduinoOTA.begin();
  g_otaStarted = true;
  Serial.printf("ota:       ready at %s.local:3232\n", OTA_HOSTNAME);
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(200);

  for (int i = 0; i < 40; ++i) {
    g_pinState[i] = -1;
  }
  initLnn();

  Serial.println();
  Serial.println("=== agent hands ===");
  Serial.printf("chip:      %s rev %d\n", ESP.getChipModel(), ESP.getChipRevision());
  const esp_partition_t* running = esp_ota_get_running_partition();
  Serial.printf("slot:      %s\n", running != nullptr ? running->label : "unknown");
  Serial.println("api:       / /ui/state /status /blink /gpio /scan");
  Serial.printf("lnn:       trained %s, %d curve points\n",
                lnn::kFinalAcc > 0.9f ? "ready" : "untrained", lnn::kCurveCount);

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(OTA_HOSTNAME);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("wifi:      joining \"%s\"...\n", WIFI_SSID);

  g_server.on("/", HTTP_GET, handleIndex);
  g_server.on("/ui/state", HTTP_GET, handleUiState);
  g_server.on("/ui/led", HTTP_GET, handleUiLed);
  g_server.on("/ui/gauge", HTTP_GET, handleUiGauge);
  g_server.on("/ui/label", HTTP_GET, handleUiLabel);
  g_server.on("/ui/stimulus", HTTP_GET, handleStimulus);
  g_server.on("/lnn", HTTP_GET, handleLnn);
  g_server.on("/lnn/training", HTTP_GET, handleLnnTraining);
  g_server.on("/ui/lnn/pause", HTTP_GET, handleLnnPause);
  g_server.on("/ui/lnn/step", HTTP_GET, handleLnnStep);
  g_server.on("/ui/lnn/engine", HTTP_GET, handleLnnEngine);
  g_server.on("/status", HTTP_GET, handleStatus);
  g_server.on("/blink", HTTP_GET, handleBlink);
  g_server.on("/gpio", HTTP_GET, handleGpio);
  g_server.on("/scan", HTTP_GET, handleScan);
  g_server.onNotFound(handleNotFound);
  g_server.begin();
  Serial.println("http:      listening on :80");
  Serial.println("===================");
}

void loop() {
  const unsigned long now = millis();

  lnnTick();  // 50 Hz integration, independent of HTTP traffic
  if (WiFi.status() == WL_CONNECTED) {
    if (!g_otaStarted) {
      Serial.printf("wifi:      connected, ip=%s rssi=%d\n", WiFi.localIP().toString().c_str(),
                    WiFi.RSSI());
      startOta();
    }
    g_server.handleClient();
  }

  if (g_otaStarted) {
    ArduinoOTA.handle();
  }

  if (now - g_lastHeartbeat >= kHeartbeatMs) {
    g_lastHeartbeat = now;
    Serial.printf("[%lus] heap=%lu pulses=%lu ui_leds=", now / 1000, ESP.getFreeHeap(), g_pulses);
    for (size_t i = 0; i < kVledCount; ++i) {
      Serial.print(g_vled[i] ? '1' : '0');
    }
    Serial.println();
  }
}
