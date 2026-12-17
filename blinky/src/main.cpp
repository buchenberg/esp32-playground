// Blinky + WiFi + ArduinoOTA for a classic ESP32 dev board.
//
// Three states, all non-blocking:
//   no credentials  -> blinks, prints a hint, never touches the radio
//   credentials     -> joins WiFi, prints its IP, serves OTA on <host>.local
//   password set    -> OTA additionally requires that password
//
// Serial runs at 115200 baud (see platformio.ini).

#include <Arduino.h>
#include <ArduinoOTA.h>
#include <WiFi.h>
#include <esp_ota_ops.h>

#if __has_include("secrets.h")
#include "secrets.h"
#endif

// Degrade to an offline blinky when secrets.h is absent or incomplete.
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

// Onboard LED. Most ESP32-WROOM-32 DevKitC-style boards wire it to GPIO2,
// active high. Boards with the LED on GPIO5 only need this changed.
#ifndef LED_PIN
#define LED_PIN 2
#endif

namespace {

constexpr unsigned long kHeartbeatMs = 1000;
// Safety net only: the core's auto-reconnect handles normal retries, so this is
// a slow nudge for the stuck case. Polling faster just collides with an attempt
// already in flight ("sta is connecting, return error" from the IDF driver).
constexpr unsigned long kWifiNudgeMs = 30000;
constexpr unsigned kOtaPort = 3232;  // ArduinoOTA default espota port

unsigned long g_tick = 0;
unsigned long g_lastHeartbeat = 0;
unsigned long g_lastWifiAttempt = 0;

bool g_ledOn = false;
bool g_wifiStarted = false;
bool g_otaStarted = false;
bool g_otaInProgress = false;

// A value left as the template placeholder counts as "not configured".
bool unset(const char* value) {
  return value == nullptr || value[0] == '\0' || strstr(value, "CHANGEME") != nullptr;
}

bool credentialsPresent() { return !unset(WIFI_SSID) && !unset(WIFI_PASSWORD); }

void startWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(OTA_HOSTNAME);
  // Modem sleep off: steadier latency and steadier serial output while debugging.
  WiFi.setSleep(false);
  // Default is already true; set explicitly because wifiTick relies on it.
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  g_wifiStarted = true;
  g_lastWifiAttempt = millis();
  Serial.printf("wifi:      joining \"%s\"...\n", WIFI_SSID);
}

void startOta() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  if (!unset(OTA_PASSWORD)) {
    ArduinoOTA.setPassword(OTA_PASSWORD);
  }

  ArduinoOTA.onStart([]() {
    g_otaInProgress = true;
    const char* what = ArduinoOTA.getCommand() == U_FLASH ? "firmware" : "filesystem";
    Serial.printf("\nota:       start (%s), %lu bytes\n", what, (unsigned long)ESP.getFreeSketchSpace());
  });
  ArduinoOTA.onProgress([](unsigned int done, unsigned int total) {
    static unsigned int lastPercent = 0;
    const unsigned int percent = total == 0 ? 0 : (done * 100U) / total;
    if (percent >= lastPercent + 10U || percent == 100U) {
      lastPercent = percent;
      Serial.printf("ota:       %u%%\n", percent);
    }
  });
  ArduinoOTA.onEnd([]() {
    g_otaInProgress = false;
    Serial.println("\nota:       done, rebooting");
  });
  ArduinoOTA.onError([](ota_error_t error) {
    g_otaInProgress = false;
    Serial.printf("ota:       error[%u] ", error);
    if (error == OTA_AUTH_ERROR) {
      Serial.println("auth failed");
    } else if (error == OTA_BEGIN_ERROR) {
      Serial.println("begin failed");
    } else if (error == OTA_CONNECT_ERROR) {
      Serial.println("connect failed");
    } else if (error == OTA_RECEIVE_ERROR) {
      Serial.println("receive failed");
    } else {
      Serial.println("end failed");
    }
  });

  ArduinoOTA.begin();
  g_otaStarted = true;

  // 3232 is ArduinoOTA's default espota port (settable via ArduinoOTA.setPort).
  Serial.printf("ota:       ready at %s.local:%u (%s)\n", OTA_HOSTNAME, kOtaPort,
                unset(OTA_PASSWORD) ? "no password" : "password required");
}

void wifiTick() {
  if (!g_wifiStarted) {
    return;
  }

  const unsigned long now = millis();

  if (WiFi.status() == WL_CONNECTED) {
    if (!g_otaStarted) {
      Serial.printf("wifi:      connected, ip=%s rssi=%d dBm mac=%s\n",
                    WiFi.localIP().toString().c_str(), WiFi.RSSI(),
                    WiFi.macAddress().c_str());
      startOta();
    }
    return;
  }

  if (now - g_lastWifiAttempt >= kWifiNudgeMs) {
    g_lastWifiAttempt = now;
    Serial.printf("wifi:      still down (status=%d), nudging\n", (int)WiFi.status());
    // begin() restarts the join; let the core's own retry loop do the work
    // in between instead of hammering it every few seconds.
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
}

void printBanner() {
  Serial.println();
  Serial.println("=== yaah esp32 bring-up ===");
  Serial.printf("chip:      %s rev %d, %d core(s) @ %lu MHz\n", ESP.getChipModel(),
                ESP.getChipRevision(), ESP.getChipCores(), getCpuFrequencyMhz());
  Serial.printf("flash:     %lu bytes, %lu Hz\n", ESP.getFlashChipSize(),
                ESP.getFlashChipSpeed());
  Serial.printf("free heap: %lu bytes\n", ESP.getFreeHeap());
  // Which OTA slot is executing: app0 after a USB flash, app1 after one OTA
  // push, then they alternate. Makes A/B rollover visible in the log.
  const esp_partition_t* running = esp_ota_get_running_partition();
  Serial.printf("slot:      %s @ 0x%06lx\n", running != nullptr ? running->label : "unknown",
                running != nullptr ? (unsigned long)running->address : 0UL);
  Serial.printf("led:       GPIO%d\n", LED_PIN);

  if (credentialsPresent()) {
    Serial.printf("hostname:  %s.local\n", OTA_HOSTNAME);
  } else {
    Serial.println("wifi:      not configured");
    Serial.println("           fill include/secrets.h (cp include/secrets.h.example)");
    Serial.println("           then: pio run -t upload");
  }
  Serial.println("===========================");
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(200);  // let the UART settle before the first line

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  printBanner();

  if (credentialsPresent()) {
    startWifi();
  }
}

void loop() {
  const unsigned long now = millis();

  if (now - g_lastHeartbeat >= kHeartbeatMs) {
    g_lastHeartbeat = now;
    g_ledOn = !g_ledOn;
    digitalWrite(LED_PIN, g_ledOn ? HIGH : LOW);

    // Keep the line short and skip it while flashing, so OTA logs stay readable.
    if (!g_otaInProgress) {
      if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("[%lus] tick=%lu led=%s wifi=up ip=%s heap=%lu\n", now / 1000, g_tick,
                      g_ledOn ? "on" : "off", WiFi.localIP().toString().c_str(),
                      ESP.getFreeHeap());
      } else {
        Serial.printf("[%lus] tick=%lu led=%s wifi=%s heap=%lu\n", now / 1000, g_tick,
                      g_ledOn ? "on" : "off", g_wifiStarted ? "down" : "off", ESP.getFreeHeap());
      }
    }
    ++g_tick;
  }

  wifiTick();

  if (g_otaStarted) {
    ArduinoOTA.handle();
  }
}
