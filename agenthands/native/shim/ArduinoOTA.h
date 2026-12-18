#pragma once
#include <functional>

#include "Arduino.h"

typedef enum {
  OTA_AUTH_ERROR,
  OTA_BEGIN_ERROR,
  OTA_CONNECT_ERROR,
  OTA_RECEIVE_ERROR,
  OTA_END_ERROR,
} ota_error_t;

// Nothing gets flashed on the host: every call is accepted and does nothing.
class ArduinoOTASim {
 public:
  void setHostname(const char*) {}
  void setPassword(const char*) {}
  void onStart(std::function<void()>) {}
  void onEnd(std::function<void()>) {}
  void onError(std::function<void(ota_error_t)>) {}
  void begin() {}
  void handle() {}
};

extern ArduinoOTASim ArduinoOTA;
