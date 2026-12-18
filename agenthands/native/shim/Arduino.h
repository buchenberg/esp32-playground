// Host stand-in for the part of the Arduino-ESP32 API that ../src/main.cpp
// uses.  Everything here is a simulation: "Serial" is stdout, GPIO levels live
// in memory, and the chip reports itself as "host-sim".
#pragma once

#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <type_traits>

using std::max;
using std::min;

#define PI 3.1415926535897932384626433832795f
#define PROGMEM
typedef const char* PGM_P;

enum { LOW = 0, HIGH = 1, INPUT = 0, OUTPUT = 1 };

// Arduino's String: std::string plus the numeric constructors and the
// concatenations the firmware relies on.  Every operator here returns a
// String, so a chain such as String("a") + n + "b" + m keeps working.
class String : public std::string {
 public:
  String() = default;
  String(const char* s) : std::string(s ? s : "") {}
  String(const std::string& s) : std::string(s) {}
  template <typename T,
            typename = std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool> &&
                                        !std::is_same_v<T, char>>>
  String(T v) : std::string(std::to_string(v)) {}
  String(float v, int digits = 2) : String(static_cast<double>(v), digits) {}
  String(double v, int digits = 2) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*f", digits, v);
    assign(buf);
  }
  int length() const { return static_cast<int>(size()); }
  float toFloat() const { return std::strtof(c_str(), nullptr); }
  String substring(std::size_t from, std::size_t to) const {
    if (from >= size()) return String();
    return String(substr(from, to > size() ? size() - from : to - from));
  }
};

inline String operator+(const String& a, const String& b) {
  return String(static_cast<const std::string&>(a) + static_cast<const std::string&>(b));
}
inline String operator+(const String& a, const char* b) {
  return String(static_cast<const std::string&>(a) + b);
}
inline String operator+(const char* a, const String& b) {
  return String(a + static_cast<const std::string&>(b));
}
// Numeric only: an unconstrained T also matched String itself, which newer
// libc++ overloads turned into an ambiguous std::string + String.
template <typename T,
          typename = std::enable_if_t<std::is_arithmetic_v<T> && !std::is_same_v<T, bool> &&
                                      !std::is_same_v<T, char>>>
String operator+(const String& a, T number) {
  return String(static_cast<const std::string&>(a) +
                static_cast<const std::string&>(String(number)));
}

class EspSim {
 public:
  const char* getChipModel() const { return "host-sim"; }
  int getChipRevision() const { return 0; }
  int getChipCores() const { return static_cast<int>(std::thread::hardware_concurrency()); }
  uint32_t getFlashChipSize() const { return 4u * 1024 * 1024; }
  uint32_t getFreeHeap() const { return 250000; }
};

struct SerialSim {
  void begin(unsigned long) {}
  template <typename T>
  void print(const T& v) { std::cout << v; }
  void println() { std::cout << '\n'; }
  template <typename T>
  void println(const T& v) { std::cout << v << '\n'; }
  void printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
  }
};

extern EspSim ESP;
extern SerialSim Serial;

uint32_t getCpuFrequencyMhz();
unsigned long millis();
void delay(unsigned long ms);
void pinMode(uint8_t pin, int mode);
void digitalWrite(uint8_t pin, uint8_t value);
