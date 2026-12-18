// effects — the post-voice signal chain, portable DSP with no platform
// dependencies: envelope (ADSR), a state-variable filter whose cutoff the
// envelope can sweep, and a send-style FX bus — delay, chorus and a
// Freeverb-family reverb.
//
// Signal flow (per sample):
//
//   voice out/aux --+--> [ADSR gate] --> [SVF x2] --+--> dry L/R
//                   |                             |
//                   +------------- send ---------+
//                     send --> delay --> chorus --> reverb --> wet L/R
//
// The wet bus starts mono and gains width twice: the chorus reads two
// opposite-phase modulation taps, and the reverb output goes through a
// fixed ~12 ms Haas pair.  Memory is the budget that shaped this design:
// the chain allocates ~63 KB in small blocks once the network is up (see
// Chain::Init and the constants in effects.cpp) — sized against what the
// ESP32 heap has left after the WiFi stack, and every stage bypasses
// itself if its allocation fails rather than taking the synth down.
//
// The reverb and chorus are ports of the author's chorus-verb plugin
// (github.com/buchenberg/chorus-verb), with the JUCE types replaced by
// plain buffers and the chorus upgraded to interpolated reads.  The
// reverb is mono-banked (four combs) and the delay capped at 150 ms to
// fit the fragmented heap an ESP32 has left once the WiFi stack has fed;
// every stage degrades independently if its allocation fails.

#pragma once

#include <cstddef>
#include <cstdint>

namespace voicebox {
namespace fx {

// ADSR with exponential-ish segments (one-pole approach to each target).
// Times are tau*4, i.e. "time to ~98%", in seconds.
class Envelope {
 public:
  void Init(float sample_rate) { sample_rate_ = sample_rate; }

  void SetTimes(float attack, float decay, float release);
  void SetSustain(float level) { sustain_ = level; }

  void NoteOn() { stage_ = Stage::kAttack; }
  void NoteOff() {
    if (stage_ != Stage::kIdle) stage_ = Stage::kRelease;
  }

  // Per-sample; returns 0..1.
  float Process();
  bool gated() const { return stage_ == Stage::kAttack || stage_ == Stage::kDecay; }

 private:
  enum class Stage { kIdle, kAttack, kDecay, kRelease };
  float sample_rate_ = 48000.0f;
  float level_ = 0.0f;
  float sustain_ = 0.8f;
  float attack_coef_ = 1.0f, decay_coef_ = 1.0f, release_coef_ = 1.0f;
  Stage stage_ = Stage::kIdle;
};

// 2-pole TPT (zero-delay-feedback) state-variable filter, lowpass out.
// Cutoff can be set per block; resonance 0..1, self-oscillating near 1.
class Svf {
 public:
  void Init(float sample_rate) { sample_rate_ = sample_rate; }
  void SetCutoff(float hz);
  void SetResonance(float r01);
  float Process(float x);
  void Reset() { ic1_ = ic2_ = 0.0f; }

 private:
  float sample_rate_ = 48000.0f;
  float g_ = 0.5f, k_ = 1.0f, a1_ = 0.0f, a2_ = 0.0f, a3_ = 0.0f;
  float ic1_ = 0.0f, ic2_ = 0.0f;
};

// Feedback delay with one-pole damping in the loop, mono.  Size chosen for
// sync-style delays (default max 0.25 s).
class DelayFx {
 public:
  bool Init(float sample_rate, float max_seconds);
  void Set(float time_seconds, float feedback, float damping);
  float Process(float x);
  bool ready() const { return line_ != nullptr; }

 private:
  float* line_ = nullptr;
  size_t size_ = 0;
  size_t write_ = 0;
  float sample_rate_ = 48000.0f;
  float target_delay_ = 0.0f, delay_ = 0.0f;  // in samples, smoothed
  float feedback_ = 0.0f, damp_coef_ = 0.0f, damp_state_ = 0.0f;
};

// One delay line, two opposing modulated read taps, linear interpolation.
class Chorus {
 public:
  void Init(float sample_rate);
  void Set(float amount, float rate_hz);
  // x in, stereo wet taps out.
  void Process(float x, float* l, float* r);

 private:
  float ReadLag(float delay_samples) const;
  static constexpr size_t kSize = 2048;  // power of two
  float line_[kSize] = {};
  size_t write_ = 0;
  float sample_rate_ = 48000.0f;
  float phase_ = 0.0f, inc_ = 0.0f;
  float depth_ = 0.0f;  // modulation depth in samples
};

// Freeverb-family reverb: parallel combs into a series allpass diffuser,
// mono-banked for RAM (see effects.cpp), pre-delay, Haas stereo widener.
class Reverb {
 public:
  // Four combs, not Freeverb's eight: sized for the heap the ESP32 has
  // left after the WiFi stack, at the cost of a denser (less lush) tail.
  static constexpr int kCombCount = 4;
  static constexpr int kAllpassCount = 4;

  bool Init(float sample_rate);
  void Set(float decay_seconds, float damping);
  // Mono in, stereo wet out.
  void Process(float x, float* l, float* r);
  bool ready() const { return combs_[0].line_ != nullptr; }

 private:
  struct Line {
    float* line_ = nullptr;
    size_t size_ = 0;
    size_t write_ = 0;
  };
  Line combs_[kCombCount];
  Line allpasses_[kAllpassCount];
  float* haas_ = nullptr;  // fixed ~12 ms, for stereo width
  size_t haas_size_ = 0, haas_write_ = 0;
  float feedback_ = 0.8f, damp_coef_ = 0.3f, damp_state_ = 0.0f;
  float sample_rate_ = 48000.0f;
  static float ReadLine(const Line& l, size_t back);
  static void WriteLine(Line& l, float v);
};

// The whole chain behind one interface: knobs are physical units, exactly
// what the Params struct carries and the HTTP API accepts.
struct Knobs {
  // envelope
  float attack = 0.002f, decay = 0.2f, sustain = 0.8f, release = 0.25f;  // s, sustain 0..1
  // filter
  float cutoff_hz = 9000.0f, resonance = 0.2f, env_amt = 0.0f;  // env_amt 0..1 -> up to +4 oct
  // delay
  float delay_time = 0.12f, delay_fb = 0.35f, delay_mix = 0.0f;
  // chorus
  float chorus_amt = 0.0f, chorus_rate = 0.6f;
  // reverb
  float rev_decay = 1.5f, rev_damp = 0.4f, rev_mix = 0.0f;
};

class Chain {
 public:
  // Allocates the FX memory; each stage that allocates reports back via
  // ready() and is bypassed individually — a heap that can fund the delay
  // but not the reverb still gets the delay.  Returns true if all did.
  bool Init(float sample_rate, float max_delay_seconds);
  void SetKnobs(const Knobs& k);
  void NoteOn() { env_.NoteOn(); }
  void NoteOff() { env_.NoteOff(); }

  // dry in (voice out, aux), gated+filtered and mixed with the wet bus.
  void Process(float dry_l, float dry_r, float* out_l, float* out_r);

 private:
  Envelope env_;
  Svf svf_l_, svf_r_;
  DelayFx delay_;
  Chorus chorus_;
  Reverb reverb_;
  Knobs k_;
  float sample_rate_ = 48000.0f;
  float last_cut_ = -1.0f;  // coefficient cache gate
};

}  // namespace fx
}  // namespace voicebox
