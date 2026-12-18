#include "audio_stream.h"

#include <Arduino.h>
#include <string_view>

#include <esp_http_server.h>
#include <freertos/FreeRTOS.h>
#include <freertos/ringbuf.h>
#include <freertos/task.h>

namespace voicebox {
namespace {

constexpr uint16_t kPort = 81;
// Must differ from the ctrl port of the WebServer's httpd instance (:80).
constexpr uint16_t kCtrlPort = 32769;
// The DAC is the primary output; the browser stream is a monitoring tap.
// Sized empirically: 8 KB dropped frames whenever TCP lagged (82% rate),
// 16 KB starved the lwIP reserve and killed WiFi within a minute — 12 KB
// streams cleanly and leaves the heap reserve WiFi needs to stay up.
constexpr size_t kRingBytes = 12 * 1024;
// One WebSocket frame carries up to this much (~21 ms of stereo PCM).
constexpr size_t kBatchBytes = 2048;

AudioStream* g_stream = nullptr;

esp_err_t HandleWs(httpd_req_t* req) {
  // The upgrade handshake is handled entirely inside httpd; this handler sees
  // only incoming data frames.  Protocol, first frame decides the role:
  //   TEXT "ready"  -> the audio listener: server pushes binary PCM frames
  //   TEXT "midi"   -> a control-only client: no audio, notes go upstream
  //   BINARY 3B     -> MIDI bytes [status, d1, d2] (any client may send)
  httpd_ws_frame_t pkt = {};
  if (httpd_ws_recv_frame(req, &pkt, 0) != ESP_OK) {
    return ESP_OK;  // malformed frame: ignore, stay a silent endpoint
  }

  if (pkt.type == HTTPD_WS_TYPE_BINARY && pkt.len == 3) {
    uint8_t b[3] = {};
    pkt.payload = b;
    if (httpd_ws_recv_frame(req, &pkt, sizeof(b)) != ESP_OK) {
      return ESP_OK;
    }
    if (g_stream != nullptr) {
      g_stream->HandleFrame(b[0], b[1], b[2]);
    }
    return ESP_OK;
  }

  if (pkt.type != HTTPD_WS_TYPE_TEXT || pkt.len > 8) {
    return ESP_OK;
  }
  uint8_t payload[8] = {};
  pkt.payload = payload;
  if (httpd_ws_recv_frame(req, &pkt, sizeof(payload)) != ESP_OK) {
    return ESP_OK;
  }
  const std::string_view text(reinterpret_cast<const char*>(payload), pkt.len);
  if (g_stream == nullptr) {
    return ESP_OK;
  }
  if (text == "ready") {
    g_stream->AttachClient(httpd_req_to_sockfd(req));  // new client takes over
  } else if (text == "midi") {
    g_stream->AttachMidiClient(httpd_req_to_sockfd(req));
  }
  return ESP_OK;
}

}  // namespace

void AudioStream::InitRing() {
  if (ring_ != nullptr) {
    return;
  }
  ring_ = xRingbufferCreate(kRingBytes, RINGBUF_TYPE_BYTEBUF);
  // BYTEBUF, not NOSPLIT: xRingbufferReceiveUpTo() asserts against
  // anything else (ringbuf.c:1227).  Split-tolerant bytes are exactly right
  // for a PCM stream — the consumer never needs block boundaries.
  if (ring_ == nullptr) {
    Serial.printf("stream:    ring alloc FAILED — browser tap disabled\n");
  }
}

void AudioStream::Start() {
  g_stream = this;

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = kPort;
  config.ctrl_port = kCtrlPort;
  config.max_open_sockets = 2;
  config.core_id = 0;  // keep core 1 for the DSP
  config.close_fn = [](httpd_handle_t, int sockfd) {
    if (g_stream != nullptr) {
      g_stream->DetachClient(sockfd);  // client gone; only if still ours
    }
  };

  httpd_uri_t ws = {};
  ws.uri = "/ws";
  ws.method = HTTP_GET;
  ws.handler = HandleWs;
  ws.is_websocket = true;

  httpd_handle_t hd = nullptr;
  if (httpd_start(&hd, &config) != ESP_OK || hd == nullptr ||
      httpd_register_uri_handler(hd, &ws) != ESP_OK) {
    server_ = nullptr;
    Serial.printf("stream:    httpd on :%d FAILED\n", kPort);
    return;
  }
  server_ = hd;

  // No ring means no browser tap; never start a task that would assert on a
  // NULL ring handle — that is a boot loop, and boot loops cost a USB cable.
  if (ring_ == nullptr) {
    Serial.printf("stream:    no ring — browser tap disabled, dac unaffected\n");
    return;
  }
  xTaskCreatePinnedToCore(StreamTask, "stream", 4096, this, 4, nullptr, 0);
  Serial.printf("stream:    ws://<ip>:%d/ws  (binary PCM, 48 kHz int16 stereo; \"midi\" for notes)\n",
                kPort);
}

void AudioStream::Push(const int16_t* block, size_t frames) {
  if (ring_ == nullptr) {
    return;
  }
  // Zero timeout: the audio task must never wait on the network.  A full
  // ring means the client stalled, and dropping is the correct behaviour.
  xRingbufferSend(static_cast<RingbufHandle_t>(ring_), block, frames * 4, 0);
}

void AudioStream::StreamTask(void* arg) {
  static_cast<AudioStream*>(arg)->ServeBatch();
}

void AudioStream::ServeBatch() {
  const RingbufHandle_t ring = static_cast<RingbufHandle_t>(ring_);
  if (ring == nullptr) {
    return;  // no tap configured; nothing to serve
  }
  for (;;) {
    size_t size = 0;
    uint8_t* data = static_cast<uint8_t*>(
        xRingbufferReceiveUpTo(ring, &size, pdMS_TO_TICKS(50), kBatchBytes));
    if (data == nullptr || size == 0) {
      continue;
    }
    if (fd_ >= 0 && server_ != nullptr) {
      httpd_ws_frame_t frame = {};
      frame.type = HTTPD_WS_TYPE_BINARY;
      frame.payload = data;
      frame.len = size;
      frame.final = true;
      const esp_err_t err =
          httpd_ws_send_frame_async(static_cast<httpd_handle_t>(server_), fd_, &frame);
      if (err != ESP_OK) {
        // A full work queue (WiFi hiccup) must not kill the listener: skip a
        // batch and move on.  Only a client that stays broken for ~1 s of
        // failures gets detached — close_fn will catch a truly dead socket.
        if (++send_failures_ >= 90) {
          fd_ = -1;
          send_failures_ = 0;
        }
      } else {
        send_failures_ = 0;
      }
    }
    vRingbufferReturnItem(ring, data);
  }
}

}  // namespace voicebox
