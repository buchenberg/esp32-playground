#pragma once
#include <functional>
#include <map>
#include <string>

#include "Arduino.h"

enum HTTPMethod { HTTP_ANY, HTTP_GET };
typedef std::function<void()> THandlerFunction;

// Just enough of Arduino's WebServer for the firmware's routes.  Handlers run
// on the thread that calls handleClient(); host.cpp does the networking.
class WebServer {
 public:
  explicit WebServer(int port);
  void on(const char* uri, HTTPMethod method, THandlerFunction fn);
  void onNotFound(THandlerFunction fn);
  void begin();
  void handleClient();
  bool hasArg(const char* name) const;
  const String& arg(const char* name) const;
  void send(int code, const char* content_type, const String& content);
  void send_P(int code, const char* content_type, const char* content);

 private:
  int port_;
  std::map<std::string, THandlerFunction> routes_;
  THandlerFunction not_found_;
};
