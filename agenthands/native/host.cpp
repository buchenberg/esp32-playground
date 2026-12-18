// host.cpp — runs the firmware in ../src/main.cpp, unmodified, on a laptop.
//
// Real: every HTTP route, the embedded web page, the 50 Hz tick and both
// liquid networks, because this is the same translation unit the board runs.
// Simulated (see shim/): WiFi (always "connected"), GPIO (levels kept in
// memory and echoed on stdout), OTA and chip identity.
//
//   make run                            # then open http://127.0.0.1:2020/
//   AGENTHANDS_PORT=9000 make run
//   AGENTHANDS_BIND=0.0.0.0 make run    # LAN-reachable; the API has no auth
//
// Request handling mirrors the board: a server thread only accepts
// connections and reads requests, and every handler runs on the main loop
// thread, one at a time.  A blocking handler (/blink) therefore stalls the
// others here exactly as it does on the board.
//
// Simulator-only extras live under /sim/ (the LFO lab); the board has no such
// routes, and the firmware source is not touched to provide them.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include "Arduino.h"
#include "ArduinoOTA.h"
#include "WebServer.h"
#include "WiFi.h"
#include "esp_ota_ops.h"

// Simulator-only page; not part of the firmware.
#include "lfo_lab.h"

// Defined by the firmware, outside its anonymous namespace.
void setup();
void loop();

// --- simulated hardware ------------------------------------------------------

EspSim ESP;
SerialSim Serial;
WiFiSim WiFi;
ArduinoOTASim ArduinoOTA;

namespace {

const esp_partition_t kRunningPartition = {0, 0, "sim"};
int g_gpioLevel[40] = {};
const std::chrono::steady_clock::time_point kStart = std::chrono::steady_clock::now();

// --- request plumbing --------------------------------------------------------

struct Request {
  std::string target;  // "/path?query", as sent
  int code = 200;
  std::string type = "application/json";
  std::string body;
  std::mutex mu;
  std::condition_variable replied;
  bool finished = false;
};

std::mutex g_mu;
std::condition_variable g_cv;
std::deque<Request*> g_queue;
Request* g_current = nullptr;  // the request whose handler is running
std::map<std::string, String> g_args;

// --- simulator-only: the LFO lab ---------------------------------------------
// /sim/lnn/stream pushes the firmware's own /lnn JSON once per tick as
// server-sent events, and /sim/lfo is a page that scopes the eight neuron
// states and lets them drive a synthesizer in the browser.  The firmware's
// /lnn handler is simply invoked internally (sampleLnn, on the loop thread).

std::mutex g_frameMu;
std::condition_variable g_frameCv;
std::string g_frame;  // the last /lnn body, one per tick
unsigned long g_frameSteps = 0;
unsigned long g_frameVersion = 0;
unsigned long g_lastSampleMs = 0;

bool writeAll(int fd, const std::string& data) {
  std::size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
    if (n <= 0) return false;
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

void writeStatic(int fd, const char* type, const std::string& body) {
  writeAll(fd, "HTTP/1.1 200 OK\r\nContent-Type: " + std::string(type) +
                   "\r\nCache-Control: no-store\r\nConnection: close\r\nContent-Length: " +
                   std::to_string(body.size()) + "\r\n\r\n" + body);
}

// Streams until the client goes away; runs on the connection's own thread.
void streamLnn(int fd) {
  writeAll(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
               "Connection: keep-alive\r\n\r\n");
  unsigned long seen = g_frameVersion;
  for (;;) {
    std::string frame;
    {
      std::unique_lock<std::mutex> lock(g_frameMu);
      const bool fresh = g_frameCv.wait_for(lock, std::chrono::seconds(2),
                                            [&seen] { return g_frameVersion != seen; });
      if (!fresh) {
        if (!writeAll(fd, ": ping\n\n")) return;
        continue;
      }
      seen = g_frameVersion;
      frame = g_frame;
    }
    if (!writeAll(fd, "data: " + frame + "\n\n")) return;
  }
}

void serveSim(int fd, const std::string& target) {
  const std::string path = target.substr(0, target.find('?'));
  if (path == "/sim/lfo") {
    writeStatic(fd, "text/html; charset=utf-8", kLfoLabHtml);
  } else if (path == "/sim/lnn/stream") {
    streamLnn(fd);
  } else {
    writeAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\nContent-Length: 22\r\n"
                 "Connection: close\r\n\r\nno such /sim/ endpoint");
  }
}

// Runs on the main loop thread, between firmware handlers: ask the firmware's
// own /lnn route for a frame and publish it whenever the tick counter moved.
void sampleLnn(const std::map<std::string, THandlerFunction>& routes) {
  const unsigned long now = millis();
  if (now - g_lastSampleMs < 4) return;
  g_lastSampleMs = now;
  const auto route = routes.find("/lnn");
  if (route == routes.end()) return;
  Request scratch;
  g_current = &scratch;
  route->second();
  g_current = nullptr;
  const std::string key = "\"steps\":";
  const std::size_t at = scratch.body.find(key);
  if (at == std::string::npos) return;
  const unsigned long steps = std::strtoul(scratch.body.c_str() + at + key.size(), nullptr, 10);
  if (steps == g_frameSteps) return;
  g_frameSteps = steps;
  std::lock_guard<std::mutex> lock(g_frameMu);
  g_frame = scratch.body;
  ++g_frameVersion;
  g_frameCv.notify_all();
}

int hexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string urlDecode(const std::string& in) {
  std::string out;
  for (std::size_t i = 0; i < in.size(); ++i) {
    const int hi = (in[i] == '%' && i + 2 < in.size()) ? hexValue(in[i + 1]) : -1;
    const int lo = (hi >= 0) ? hexValue(in[i + 2]) : -1;
    if (lo >= 0) {
      out += static_cast<char>(hi * 16 + lo);
      i += 2;
    } else {
      out += (in[i] == '+') ? ' ' : in[i];
    }
  }
  return out;
}

const char* statusText(int code) {
  switch (code) {
    case 400:
      return "Bad Request";
    case 404:
      return "Not Found";
    default:
      return "OK";
  }
}

// One request per connection; the reply closes it, as it does on the board.
bool readRequest(int fd, std::string* target) {
  std::string buf;
  char chunk[2048];
  for (;;) {
    const ssize_t n = ::recv(fd, chunk, sizeof chunk, 0);
    if (n <= 0) return false;
    buf.append(chunk, static_cast<std::size_t>(n));
    if (buf.find("\r\n\r\n") != std::string::npos || buf.find("\n\n") != std::string::npos) break;
    if (buf.size() > 64 * 1024) return false;
  }
  const std::size_t sp1 = buf.find(' ');
  const std::size_t sp2 = buf.find(' ', sp1 + 1);
  if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
  *target = buf.substr(sp1 + 1, sp2 - sp1 - 1);
  return !target->empty();
}

void serveConnection(int fd) {
  // A browser's idle pre-connect must not hold this thread for long.
  struct timeval tv;
  tv.tv_sec = 2;
  tv.tv_usec = 0;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

  Request r;
  const bool got = readRequest(fd, &r.target);
  // Simulator-only paths are answered here and never reach the main loop.
  if (got && r.target.rfind("/sim/", 0) == 0) {
    serveSim(fd, r.target);
    ::close(fd);
    return;
  }
  if (got) {
    {
      std::lock_guard<std::mutex> lock(g_mu);
      g_queue.push_back(&r);
    }
    g_cv.notify_one();
    // The main loop runs the handler, which fills in the reply.
    std::unique_lock<std::mutex> lock(r.mu);
    r.replied.wait(lock, [&r] { return r.finished; });

    // Only failures are logged: the page polls /lnn every 120 ms.
    if (r.code >= 400) {
      std::printf("http:      %s  <- %d\n", r.target.c_str(), r.code);
    }
    const std::string head = "HTTP/1.1 " + std::to_string(r.code) + " " + statusText(r.code) +
                             "\r\nContent-Type: " + r.type +
                             "\r\nContent-Length: " + std::to_string(r.body.size()) +
                             "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
    (void)::send(fd, head.data(), head.size(), MSG_NOSIGNAL);
    (void)::send(fd, r.body.data(), r.body.size(), MSG_NOSIGNAL);
  }
  ::close(fd);
}

void acceptLoop(int listenFd) {
  for (;;) {
    const int fd = ::accept(listenFd, nullptr, nullptr);
    if (fd < 0) continue;
    std::thread(serveConnection, fd).detach();
  }
}

}  // namespace

// --- Arduino stand-ins -------------------------------------------------------

const esp_partition_t* esp_ota_get_running_partition() { return &kRunningPartition; }

uint32_t getCpuFrequencyMhz() { return 0; }

unsigned long millis() {
  const auto elapsed = std::chrono::steady_clock::now() - kStart;
  return static_cast<unsigned long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
}

void delay(unsigned long ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

void pinMode(uint8_t, int) {}

// The simulator's only "LED": a level change is printed, so a blink is visible.
void digitalWrite(uint8_t pin, uint8_t value) {
  if (pin < 40 && g_gpioLevel[pin] != value) {
    g_gpioLevel[pin] = value;
    std::printf("gpio:      GPIO%u -> %s\n", unsigned(pin), value ? "HIGH" : "LOW");
  }
}

// --- WebServer ---------------------------------------------------------------

WebServer::WebServer(int port) : port_(port) {}

void WebServer::on(const char* uri, HTTPMethod, THandlerFunction fn) { routes_[uri] = std::move(fn); }

void WebServer::onNotFound(THandlerFunction fn) { not_found_ = std::move(fn); }

// The firmware asks for port 80, which needs privileges on a host, so the
// simulation defaults to 2020 instead.  AGENTHANDS_PORT / AGENTHANDS_BIND
// override the port and the interface.
void WebServer::begin() {
  const char* port = std::getenv("AGENTHANDS_PORT");
  port_ = (port != nullptr && std::atoi(port) > 0) ? std::atoi(port) : 2020;
  const char* bind = std::getenv("AGENTHANDS_BIND");
  const std::string address = (bind != nullptr && *bind != '\0') ? bind : "127.0.0.1";
  const std::string shown = (address == "0.0.0.0") ? std::string("127.0.0.1") : address;

  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port_));
  (void)inet_pton(AF_INET, address.c_str(), &addr.sin_addr);
  if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
      ::listen(fd, 16) != 0) {
    std::fprintf(stderr, "agenthands-sim: cannot listen on %s:%d (%s)\n", address.c_str(), port_,
                 std::strerror(errno));
    std::exit(1);
  }
  WiFi.setSimIp(shown);
  std::printf("sim:       serving http://%s:%d/  (host simulation; Ctrl-C to stop)\n",
              shown.c_str(), port_);
  std::thread(acceptLoop, fd).detach();
}

bool WebServer::hasArg(const char* name) const { return g_args.count(name) != 0; }

const String& WebServer::arg(const char* name) const {
  static const String kEmpty;
  const auto it = g_args.find(name);
  return (it == g_args.end()) ? kEmpty : it->second;
}

void WebServer::send(int code, const char* content_type, const String& content) {
  if (g_current == nullptr) return;
  g_current->code = code;
  g_current->type = content_type;
  g_current->body = content;
}

void WebServer::send_P(int code, const char* content_type, const char* content) {
  if (g_current == nullptr) return;
  g_current->code = code;
  g_current->type = content_type;
  g_current->body = (content != nullptr) ? content : "";
}

// Runs at most one handler per call.  With nothing queued it waits up to 5 ms,
// which is also what keeps the host's main loop from spinning.
void WebServer::handleClient() {
  Request* r = nullptr;
  {
    std::unique_lock<std::mutex> lock(g_mu);
    g_cv.wait_for(lock, std::chrono::milliseconds(5), [] { return !g_queue.empty(); });
    if (!g_queue.empty()) {
      r = g_queue.front();
      g_queue.pop_front();
    }
  }

  sampleLnn(routes_);  // simulator-only: publish one frame per tick
  if (r == nullptr) return;

  g_args.clear();
  std::string path = r->target;
  const std::size_t q = path.find('?');
  if (q != std::string::npos) {
    std::size_t pos = q + 1;
    while (pos < path.size()) {
      std::size_t amp = path.find('&', pos);
      if (amp == std::string::npos) amp = path.size();
      const std::size_t eq = path.find('=', pos);
      if (eq < amp) {
        g_args[urlDecode(path.substr(pos, eq - pos))] = String(urlDecode(path.substr(eq + 1, amp - eq - 1)));
      }
      pos = amp + 1;
    }
    path.erase(q);
  }

  g_current = r;
  const auto route = routes_.find(path);
  if (route != routes_.end()) {
    route->second();
  } else if (not_found_) {
    not_found_();
  }
  g_current = nullptr;

  std::lock_guard<std::mutex> lock(r->mu);
  r->finished = true;
  r->replied.notify_all();
}

// --- entry point -------------------------------------------------------------

int main() {
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  setup();
  for (;;) {
    loop();
  }
}
