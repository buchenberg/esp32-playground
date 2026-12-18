#pragma once
#include "Arduino.h"

enum {
  WL_IDLE_STATUS = 0,
  WL_NO_SSID_AVAIL = 1,
  WL_CONNECTED = 3,
  WL_CONNECT_FAILED = 4,
  WL_DISCONNECTED = 6,
};
#define WIFI_STA 1

class IPAddress {
 public:
  explicit IPAddress(std::string text = "127.0.0.1") : text_(text) {}
  String toString() const { return String(text_); }

 private:
  std::string text_;
};

// Simulated radio: "connecting" always succeeds, and the address reported is
// wherever the host server is listening (WebServer::begin sets it).
class WiFiSim {
 public:
  void mode(int) {}
  void setHostname(const char*) {}
  void setSleep(bool) {}
  void setAutoReconnect(bool) {}
  void begin(const char* ssid, const char* password) {
    connected_ = true;
    (void)ssid;
    (void)password;
  }
  int status() const { return connected_ ? WL_CONNECTED : WL_DISCONNECTED; }
  IPAddress localIP() const { return IPAddress(ip_); }
  int8_t RSSI() const { return -50; }
  String macAddress() const { return "02:00:00:00:00:42"; }
  // No radio, so there are no neighbours to find.
  int scanNetworks(bool async = false, bool show_hidden = false) { return 0; }
  String SSID(int) { return ""; }
  int8_t RSSI(int) { return 0; }
  int channel(int) { return 0; }
  void scanDelete() {}
  void setSimIp(const std::string& ip) { ip_ = ip; }

 private:
  bool connected_ = false;
  std::string ip_ = "127.0.0.1";
};

extern WiFiSim WiFi;
