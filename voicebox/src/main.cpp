// voicebox — a Mutable-style macro oscillator as an HTTP-driven instrument.
//
// The DSP core (src/voice_engine.* + src/vendor/) is the same code the host
// renderer in host/ compiles and tests.  This file is only the platform:
// WiFi, the HTTP API, OTA, and one pinned task that pumps I2S.
//
// API (all GET, JSON):
//   /                        the page (embedded in flash, no filesystem)
//   /voice/state             current params, engine name, output level
//   /voice/params?...        set any subset: engine,note,harmonics,timbre,
//                            morph,decay,lpg — plus the post-voice chain:
//                            attack,env_decay,env_sustain,env_release,
//                            cutoff,resonance,env_amt, delay_time,delay_fb,
//                            delay_mix, chorus_amt,chorus_rate,
//                            rev_decay,rev_damp,rev_mix
//   /voice/trigger           fire the one-shot: a ~60 ms gated pluck
//   /voice/engines           the 24 engine names
//   /scope                   decimated min/max history, for the scope canvas
//   /status                  board telemetry
//
// Audio: I2S, 48 kHz, 16-bit stereo into an external DAC (PCM5102A wiring in
// README) — the gated, filtered voice plus the wet effects bus.  The DSP task
// runs pinned to core 1 at high priority; WiFi and HTTP live on core 0 and
// never interrupt the stream.
//
// MIDI: ws://<ip>:81/ws, a TEXT "midi" frame to register, then 3-byte binary
// frames [status&0xf0, note, velocity].  The Mac-side relay is
// tools/midi_relay.py; the page has an in-browser picker where the browser
// allows it (Web MIDI needs a secure context).

#include <Arduino.h>
#include <ArduinoOTA.h>
#include <ESP_I2S.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_ota_ops.h>

#include "audio_stream.h"
#include "voice_engine.h"
#include "web_assets.h"  // player.js: the AudioWorklet module, served as a file
#include "web_html.h"    // the page, generated from web/ by tools/embed_web.py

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
#define OTA_HOSTNAME "voicebox-esp32"
#endif

namespace {

// PCM5102A-style wiring; no MCLK needed.  Chosen from the same safe-pin list
// the agenthands firmware drives.
constexpr int8_t kPinBclk = 25;
constexpr int8_t kPinLrc = 26;
constexpr int8_t kPinData = 27;

constexpr uint32_t kSampleRate = 48000;
constexpr size_t kAudioFrames = 128;  // ~2.7 ms per I2S write
constexpr unsigned long kHeartbeatMs = 5000;

WebServer g_server(80);
I2SClass g_i2s;
voicebox::VoiceEngine g_engine;
voicebox::AudioStream g_stream;

unsigned long g_lastHeartbeat = 0;
bool g_otaStarted = false;

// --- arg/JSON helpers (same conventions as the agenthands firmware) --------

long argLong(const char* name, long fallback) {
  if (!g_server.hasArg(name)) {
    return fallback;
  }
  char* end = nullptr;
  const long value = strtol(g_server.arg(name).c_str(), &end, 10);
  return (end != nullptr && *end == '\0') ? value : fallback;
}

float argFloat(const char* name, float fallback) {
  if (!g_server.hasArg(name)) {
    return fallback;
  }
  const float value = g_server.arg(name).toFloat();
  return (value == value) ? value : fallback;  // reject NaN
}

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

// --- handlers ---------------------------------------------------------------

String stateJson() {
  const voicebox::Params p = g_engine.params();
  String s = "{\"engine\":" + String(p.engine);
  s += ",\"name\":\"" + jsonEscape(voicebox::engine_name(p.engine)) + "\"";
  s += ",\"note\":" + String(p.note, 2);
  s += ",\"harmonics\":" + String(p.harmonics, 3);
  s += ",\"timbre\":" + String(p.timbre, 3);
  s += ",\"morph\":" + String(p.morph, 3);
  s += ",\"decay\":" + String(p.decay, 3);
  s += ",\"lpg_colour\":" + String(p.lpg_colour, 3);
  s += ",\"attack\":" + String(p.attack, 4);
  s += ",\"env_decay\":" + String(p.env_decay, 4);
  s += ",\"env_sustain\":" + String(p.env_sustain, 3);
  s += ",\"env_release\":" + String(p.env_release, 4);
  s += ",\"cutoff_hz\":" + String(p.cutoff_hz, 1);
  s += ",\"resonance\":" + String(p.resonance, 3);
  s += ",\"env_amt\":" + String(p.env_amt, 3);
  s += ",\"delay_time\":" + String(p.delay_time, 4);
  s += ",\"delay_fb\":" + String(p.delay_fb, 3);
  s += ",\"delay_mix\":" + String(p.delay_mix, 3);
  s += ",\"chorus_amt\":" + String(p.chorus_amt, 3);
  s += ",\"chorus_rate\":" + String(p.chorus_rate, 3);
  s += ",\"rev_decay\":" + String(p.rev_decay, 3);
  s += ",\"rev_damp\":" + String(p.rev_damp, 3);
  s += ",\"rev_mix\":" + String(p.rev_mix, 3);
  s += ",\"level\":" + String(g_engine.level(), 3);
  s += ",\"sample_rate\":" + String(kSampleRate);
  s += ",\"engines\":" + String(voicebox::kEngineCount);
  s += ",\"midi_client\":" + String(g_stream.midi_connected() ? 1 : 0);
  s += "}";
  return s;
}

void handleState() { sendJson(200, stateJson()); }

void handleParams() {
  voicebox::Params p = g_engine.params();
  if (g_server.hasArg("engine")) {
    p.engine = static_cast<int>(argLong("engine", p.engine));
    if (p.engine < 0 || p.engine >= voicebox::kEngineCount) {
      sendError(400, String("engine must be 0..") + (voicebox::kEngineCount - 1));
      return;
    }
  }
  if (g_server.hasArg("note")) {
    p.note = constrain(argFloat("note", p.note), 0.0f, 96.0f);
  }
  if (g_server.hasArg("harmonics")) {
    p.harmonics = constrain(argFloat("harmonics", p.harmonics), 0.0f, 1.0f);
  }
  if (g_server.hasArg("timbre")) {
    p.timbre = constrain(argFloat("timbre", p.timbre), 0.0f, 1.0f);
  }
  if (g_server.hasArg("morph")) {
    p.morph = constrain(argFloat("morph", p.morph), 0.0f, 1.0f);
  }
  if (g_server.hasArg("decay")) {
    p.decay = constrain(argFloat("decay", p.decay), 0.0f, 1.0f);
  }
  if (g_server.hasArg("lpg")) {
    p.lpg_colour = constrain(argFloat("lpg", p.lpg_colour), 0.0f, 1.0f);
  }
  // Post-voice chain: units are physical (seconds, Hz), clamped in the engine.
  if (g_server.hasArg("attack")) {
    p.attack = argFloat("attack", p.attack);
  }
  if (g_server.hasArg("env_decay")) {
    p.env_decay = argFloat("env_decay", p.env_decay);
  }
  if (g_server.hasArg("env_sustain")) {
    p.env_sustain = constrain(argFloat("env_sustain", p.env_sustain), 0.0f, 1.0f);
  }
  if (g_server.hasArg("env_release")) {
    p.env_release = argFloat("env_release", p.env_release);
  }
  if (g_server.hasArg("cutoff")) {
    p.cutoff_hz = argFloat("cutoff", p.cutoff_hz);
  }
  if (g_server.hasArg("resonance")) {
    p.resonance = constrain(argFloat("resonance", p.resonance), 0.0f, 1.0f);
  }
  if (g_server.hasArg("env_amt")) {
    p.env_amt = constrain(argFloat("env_amt", p.env_amt), 0.0f, 1.0f);
  }
  if (g_server.hasArg("delay_time")) {
    p.delay_time = argFloat("delay_time", p.delay_time);
  }
  if (g_server.hasArg("delay_fb")) {
    p.delay_fb = constrain(argFloat("delay_fb", p.delay_fb), 0.0f, 1.0f);
  }
  if (g_server.hasArg("delay_mix")) {
    p.delay_mix = constrain(argFloat("delay_mix", p.delay_mix), 0.0f, 1.0f);
  }
  if (g_server.hasArg("chorus_amt")) {
    p.chorus_amt = constrain(argFloat("chorus_amt", p.chorus_amt), 0.0f, 1.0f);
  }
  if (g_server.hasArg("chorus_rate")) {
    p.chorus_rate = argFloat("chorus_rate", p.chorus_rate);
  }
  if (g_server.hasArg("rev_decay")) {
    p.rev_decay = argFloat("rev_decay", p.rev_decay);
  }
  if (g_server.hasArg("rev_damp")) {
    p.rev_damp = constrain(argFloat("rev_damp", p.rev_damp), 0.0f, 1.0f);
  }
  if (g_server.hasArg("rev_mix")) {
    p.rev_mix = constrain(argFloat("rev_mix", p.rev_mix), 0.0f, 1.0f);
  }
  g_engine.SetParams(p);
  sendJson(200, stateJson());
}

void handleTrigger() {
  g_engine.Trigger();
  sendJson(200, "{\"ok\":true,\"trigger\":1}");
}

void handleEngines() {
  String s = "[";
  for (int i = 0; i < voicebox::kEngineCount; ++i) {
    if (i > 0) {
      s += ",";
    }
    s += "{\"id\":" + String(i) + ",\"name\":\"" + jsonEscape(voicebox::engine_name(i)) + "\"}";
  }
  s += "]";
  sendJson(200, s);
}

void handleScope() {
  voicebox::VoiceEngine::ScopePoint pts[voicebox::VoiceEngine::kScopeSize];
  const size_t n = g_engine.CaptureScope(pts, voicebox::VoiceEngine::kScopeSize);
  String s = "{\"out\":[";
  for (size_t i = 0; i < n; ++i) {
    if (i > 0) {
      s += ",";
    }
    s += String(pts[i].out_lo, 3) + "," + String(pts[i].out_hi, 3);
  }
  s += "],\"aux\":[";
  for (size_t i = 0; i < n; ++i) {
    if (i > 0) {
      s += ",";
    }
    s += String(pts[i].aux_lo, 3) + "," + String(pts[i].aux_hi, 3);
  }
  s += "]}";
  sendJson(200, s);
}

void handleStatus() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  String s = "{\"chip\":\"" + String(ESP.getChipModel()) + "\"";
  s += ",\"heap_free\":" + String(ESP.getFreeHeap());
  s += ",\"uptime_s\":" + String(millis() / 1000);
  s += ",\"slot\":\"" + String(running != nullptr ? running->label : "unknown") + "\"";
  s += ",\"hostname\":\"" + String(OTA_HOSTNAME) + ".local\"";
  s += ",\"ip\":\"" +
       (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String("")) + "\"";
  s += ",\"rssi_dbm\":" + String(WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0);
  s += ",\"sample_rate\":" + String(kSampleRate);
  s += ",\"stream_ws\":" + String(g_stream.started() ? 1 : 0);
  s += ",\"stream_client\":" + String(g_stream.client_connected() ? 1 : 0);
  s += ",\"midi_client\":" + String(g_stream.midi_connected() ? 1 : 0);
  s += "}";
  sendJson(200, s);
}

void handleIndex() {
  // no-store: a page from a previous firmware era must never be served from
  // browser cache — it polls endpoints that may no longer exist.
  g_server.sendHeader("Cache-Control", "no-store");
  g_server.send_P(200, "text/html", kIndexHtml);
}

// The AudioWorklet module must be a real URL; some browsers refuse Blob URLs.
void handlePlayerJs() {
  g_server.sendHeader("Cache-Control", "no-store");
  g_server.send_P(200, "application/javascript", kPlayerJs);
}

void handleNotFound() { sendError(404, "no such endpoint"); }

// --- audio ------------------------------------------------------------------
//
// The only thing this task does: render a block, hand it to the DMA.  The
// I2S write blocks once the DMA queue is full, which is exactly the pacing
// the renderer needs — the loop can never run ahead of real time.

void audioTask(void*) {
  static int16_t left[kAudioFrames];
  static int16_t right[kAudioFrames];
  static int16_t interleaved[kAudioFrames * 2];
  for (;;) {
    g_engine.Render(left, right, kAudioFrames);
    for (size_t i = 0; i < kAudioFrames; ++i) {
      interleaved[2 * i] = left[i];
      interleaved[2 * i + 1] = right[i];
    }
    g_stream.Push(interleaved, kAudioFrames);  // tap for the browser stream
    g_i2s.write(reinterpret_cast<const uint8_t*>(interleaved), sizeof(interleaved));
  }
}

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

  g_engine.Init();
  // FX arena and stream ring are NOT allocated here: WiFi claims the heap
  // first, then loop() gives the leftovers to the effects and the browser
  // tap once the network is up.

  Serial.println();
  Serial.println("=== voicebox ===");
  Serial.printf("chip:      %s rev %d\n", ESP.getChipModel(), ESP.getChipRevision());
  Serial.printf("engines:   %d, %.1f kHz stereo I2S on BCLK=%d LRC=%d DATA=%d\n",
                voicebox::kEngineCount, kSampleRate / 1000.0, kPinBclk, kPinLrc, kPinData);

  g_i2s.setPins(kPinBclk, kPinLrc, kPinData);
  if (!g_i2s.begin(I2S_MODE_STD, kSampleRate, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    Serial.println("i2s:       begin FAILED — no audio");
  } else {
    Serial.println("i2s:       started");
  }

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(OTA_HOSTNAME);
  WiFi.setSleep(false);  // power save adds latency jitter on the audio task
  WiFi.setAutoReconnect(true);
  // WiFi dying silently cost an hour of debugging: now every reason code
  // lands on the console the moment the stack reports it.
  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
    switch (event) {
      case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
        Serial.printf("wifi:      DISCONNECTED reason=%d\n", info.wifi_sta_disconnected.reason);
        break;
      case ARDUINO_EVENT_WIFI_STA_CONNECTED:
        Serial.println("wifi:      associated");
        break;
      case ARDUINO_EVENT_WIFI_STA_GOT_IP:
        Serial.println("wifi:      got ip");
        break;
      default:
        break;
    }
  });
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("wifi:      joining \"%s\"...\n", WIFI_SSID);

  // MIDI notes arrive on the :81 control socket as 3-byte binary frames.
  // Channel is ignored: this is one voice, everything plays it.
  g_stream.SetMidiHandler([](uint8_t status, uint8_t d1, uint8_t d2) {
    switch (status & 0xf0u) {
      case 0x90:
        if (d2 > 0) {
          g_engine.MidiNoteOn(d1);
          break;
        }
        // fall through: note-on with velocity 0 is a note-off
      case 0x80:
        g_engine.MidiNoteOff(d1);
        break;
      default:
        break;  // CC and friends: not mapped yet
    }
  });

  g_server.on("/", HTTP_GET, handleIndex);
  g_server.on("/player.js", HTTP_GET, handlePlayerJs);
  g_server.on("/voice/state", HTTP_GET, handleState);
  g_server.on("/voice/params", HTTP_GET, handleParams);
  g_server.on("/voice/trigger", HTTP_GET, handleTrigger);
  g_server.on("/voice/engines", HTTP_GET, handleEngines);
  g_server.on("/scope", HTTP_GET, handleScope);
  g_server.on("/status", HTTP_GET, handleStatus);
  g_server.onNotFound(handleNotFound);
  g_server.begin();
  Serial.println("http:      listening on :80");

  // Core 1: the DSP.  Core 0 keeps WiFi, the HTTP server and OTA.
  xTaskCreatePinnedToCore(audioTask, "audio", 12288, nullptr, 20, nullptr, 1);
  Serial.println("audio:     task pinned to core 1");
  Serial.println("===================");
}

void loop() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!g_otaStarted) {
      Serial.printf("wifi:      connected, ip=%s rssi=%d\n", WiFi.localIP().toString().c_str(),
                    WiFi.RSSI());
      // The leftovers go to the DSP, in vulnerability order: the ring and
      // the servers first (they are the recovery path if anything later
      // goes wrong), the FX arena last — a heap that cannot fund it just
      // mutes the wet stages, never the synth or the network.
      g_stream.InitRing();
      g_stream.Start();
      startOta();
      const bool fx = g_engine.InitEffects();
      Serial.printf("fx:        %s (%lu free)\n",
                    fx ? "delay+chorus+reverb armed" : "partial — see stream/fx lines above",
                    ESP.getFreeHeap());
    }
    g_server.handleClient();
  }

  if (g_otaStarted) {
    ArduinoOTA.handle();
  }

  const unsigned long now = millis();
  if (now - g_lastHeartbeat >= kHeartbeatMs) {
    g_lastHeartbeat = now;
    const voicebox::Params p = g_engine.params();
    Serial.printf("[%lus] heap=%lu engine=%d(%s) level=%.2f\n", now / 1000,
                  ESP.getFreeHeap(), p.engine, voicebox::engine_name(p.engine),
                  g_engine.level());
  }
}
