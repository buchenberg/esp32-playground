// voice_engine — the portable synth core.
//
// Wraps the vendored plaits::Voice behind a small, thread-safe interface so
// that a web server (or an MCP client, or a host WAV renderer) can drive it
// without knowing anything about the DSP underneath.
//
//   Params          the knobs, in the terms a UI or an agent thinks in
//   VoiceEngine     one plaits voice: lock-free parameter publication,
//                   block rendering, a decimated scope ring and a level meter
//
// No Arduino, no WiFi, no I2S in this file: it compiles unchanged on the
// ESP32 and on a laptop, and both builds render the identical samples.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "effects.h"
#include "plaits/dsp/voice.h"

namespace voicebox {

// The knobs. Everything is 0..1 unless noted; note is MIDI (48 = C3,
// fractional values are fine).  SetParams() publishes a whole Params at once,
// so callers should start from params() and change what they want.
struct Params {
  int engine = 8;             // 0..23, see engine_name()
  float note = 48.0f;          // MIDI note
  float harmonics = 0.5f;
  float timbre = 0.5f;
  float morph = 0.5f;
  float decay = 0.5f;          // Plaits' internal envelope decay
  float lpg_colour = 0.5f;     // low-pass gate colour
  bool trigger = false;        // one-shot latch, consumed by Render

  // Post-voice chain (fx::Knobs in effects.h carries the same values into
  // the DSP).  Units are physical — seconds and Hz — so an agent can reason.
  float attack = 0.002f;
  float env_decay = 0.2f;
  float env_sustain = 0.8f;    // 0..1
  float env_release = 0.25f;
  float cutoff_hz = 9000.0f;   // 20..16000
  float resonance = 0.2f;      // 0..1, self-oscillating near 1
  float env_amt = 0.0f;        // 0..1 -> up to +4 oct of cutoff sweep
  float delay_time = 0.12f;    // 0.02..0.10 s
  float delay_fb = 0.35f;      // 0..0.92
  float delay_mix = 0.0f;      // 0..1
  float chorus_amt = 0.0f;     // 0..1
  float chorus_rate = 0.6f;   // 0.05..6 Hz
  float rev_decay = 1.5f;     // 0.2..8 s
  float rev_damp = 0.4f;      // 0..1
  float rev_mix = 0.0f;       // 0..1
};

constexpr int kEngineCount = 24;

// Short names for the engine grid, in EngineRegistry order (indices 0-7 are
// the firmware-2.0 engines, three of them DX7 six-op slots).
const char* engine_name(int engine);

class VoiceEngine {
 public:
  // drone=true holds a note from boot (the web-only experience keeps making
  // sound without any gate source); the host renderer passes false and
  // drives the gate explicitly.
  void Init(bool drone = true);

  // Allocates the delay/reverb arena (~95 KB) and arms the wet bus.  Call
  // AFTER WiFi is up: the station stack needs the heap first, and until this
  // succeeds the chain simply plays the gated, filtered dry signal.
  bool InitEffects();

  // Publish new params; callable from any task.  Takes effect at the next
  // block boundary.  A Params with trigger=true arms the one-shot.
  void SetParams(const Params& p);

  // The last published params (trigger already consumed).
  Params params() const;

  // Fire the one-shot: Plaits sees its trigger, the ADSR sees a ~60 ms
  // gated pulse.  Callable from any task.
  void Trigger();

  // MIDI-style gate, last-note priority.  Note-on retriggering while other
  // notes are held is legato (pitch follows the newest note); releasing the
  // top note falls back to the next held one.  Callable from any task.
  void MidiNoteOn(uint8_t note);
  void MidiNoteOff(uint8_t note);

  // Render `frames` samples into separate left/right int16 buffers: the
  // post-chain stereo mix (gated, filtered voice + wet effects bus).
  // Consumes the trigger latch, updates the scope ring and the level meter.
  void Render(int16_t* left, int16_t* right, size_t frames);

  // Smoothed output level, 0..1 — cheap enough to poll.
  float level() const { return level_.load(std::memory_order_relaxed); }

  // Scope: kScopeSize min/max pairs per channel covering roughly 380 ms.
  // CaptureScope copies the newest entries first (index 0 = newest).
  static constexpr size_t kScopeSize = 96;
  struct ScopePoint {
    float out_lo, out_hi, aux_lo, aux_hi;
  };
  size_t scope_count() const;
  // Copy up to n points, newest first.  Returns how many were filled.
  size_t CaptureScope(ScopePoint* out, size_t n);

 private:
  // Publishes to the inactive slot and flips.  Callers hold params_mu_ so
  // the HTTP server and the MIDI handler cannot clobber each other.
  void PublishLocked(const Params& p);
  void ConsumeMidiEvents();
  static void HoldNote(uint8_t* held, size_t& n, uint8_t note, bool on);

  plaits::Voice voice_;
  uint8_t scratch_[16384];  // engines share this via plaits::BufferAllocator

  fx::Chain chain_;         // envelope, SVF, delay, chorus, reverb

  // Double-buffered params: writer fills the inactive slot, then flips the
  // atomic index; readers always copy a fully-written slot.
  Params slots_[2];
  std::atomic<int> active_slot_{0};
  std::atomic<bool> trigger_latch_{false};
  mutable std::mutex params_mu_;  // serializes writers (HTTP + MIDI tasks)

  // MIDI note events: SPSC ring, httpd task produces, Render consumes.
  struct Event {
    uint8_t note;
    bool on;
  };
  static constexpr size_t kEventCap = 32;
  Event events_[kEventCap];
  std::atomic<size_t> ev_head_{0};  // next to write
  std::atomic<size_t> ev_tail_{0};  // next to read

  uint8_t held_[kEventCap];  // LIFO: held_[0] is the current note
  size_t held_n_ = 0;
  bool drone_held_ = false;   // the boot drone retires on the first real key
  uint8_t drone_note_ = 48;
  int gate_pulse_samples_ = 0;  // the trigger button's ~60 ms gate
  bool gate_prev_ = false;

  Params live_;                 // what the render loop is playing
  int trigger_hold_blocks_ = 0;  // trigger kept high for N blocks

  // Scope ring, written by Render, read by the HTTP task.
  ScopePoint scope_[kScopeSize];
  size_t scope_pos_ = 0;
  size_t scope_count_ = 0;
  size_t scope_stride_ = 0;  // decimate: one entry per 8 blocks
  std::atomic<uint32_t> scope_seq_{0};  // bumped while the ring mutates
  std::atomic<float> level_{0.0f};
};

}  // namespace voicebox
