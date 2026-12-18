// audio_stream — WebSocket PCM streaming to a browser, no filesystem, no
// external library: one esp_http_server instance on port 81 speaking the
// native IDF WebSocket support.
//
// Flow: the audio task taps every rendered block with Push() into a FreeRTOS
// ring buffer (dropping if a client is slow — the DAC path is never blocked),
// and a low-priority stream task batches blocks into ~2 KB binary frames of
// interleaved 16-bit stereo PCM.  The page's AudioWorklet turns them back
// into sound, so voicebox is audible with no DAC wired at all.
//
// One client at a time: a new connection replaces the old one.

#pragma once

#include <cstddef>
#include <cstdint>

namespace voicebox {

class AudioStream {
 public:
  // MIDI bytes received over the control socket land here, on the httpd
  // task: (status & 0xf0, d1, d2) — 0x90 note-on, 0x80 note-off.
  using MidiHandler = void (*)(uint8_t status, uint8_t d1, uint8_t d2);

  // Own httpd server on port 81 + the batch task.  Call once from setup().
  void Start();

  // Create the PCM ring early — right after the engine grabs its FX arena,
  // while the heap is still unfragmented.  A ring that fails here means the
  // stream tap is disabled (the DAC path is unaffected).
  void InitRing();
  void SetMidiHandler(MidiHandler handler) { midi_handler_ = handler; }

  // Tap of the rendered audio, called from the audio task with the same
  // interleaved stereo block that goes to I2S.  Never blocks.
  void Push(const int16_t* block, size_t frames);

  bool client_connected() const { return fd_ >= 0; }
  bool midi_connected() const { return midi_fd_ >= 0; }
  bool started() const { return server_ != nullptr; }

  // Called by the WebSocket handlers: a new client takes over the slot.
  void AttachClient(int fd) { fd_ = fd; }
  void AttachMidiClient(int fd) { midi_fd_ = fd; }
  void DetachClient(int fd) {
    if (fd_ == fd) {
      fd_ = -1;
    }
    if (midi_fd_ == fd) {
      midi_fd_ = -1;
    }
  }

  void HandleFrame(uint8_t status, uint8_t d1, uint8_t d2) {
    if (midi_handler_ != nullptr) {
      midi_handler_(status, d1, d2);
    }
  }

 private:
  static void StreamTask(void* arg);
  void ServeBatch();

  void* server_ = nullptr;   // httpd_handle_t
  void* ring_ = nullptr;     // RingbufHandle_t
  volatile int fd_ = -1;     // WebSocket audio client socket, -1 = none
  volatile int midi_fd_ = -1;  // control-only client (no audio pushed)
  int send_failures_ = 0;     // consecutive async-send failures
  MidiHandler midi_handler_ = nullptr;
};

}  // namespace voicebox
