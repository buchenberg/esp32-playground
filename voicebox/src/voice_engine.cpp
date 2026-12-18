#include "voice_engine.h"

#include <algorithm>
#include <cmath>

#include "stmlib/utils/buffer_allocator.h"

namespace voicebox {
namespace {

// One Render() step is at most kMaxBlockSize (24) samples, matching how the
// original firmware paces the voice.  A triggered gate is held high for
// kTriggerHoldBlocks: long enough for the voice's 5-block trigger delay line
// to see a clean rising edge, then low long enough to re-arm.
constexpr size_t kRenderBlock = plaits::kMaxBlockSize;
constexpr int kTriggerHoldBlocks = 40;   // ~20 ms at 48 kHz
constexpr size_t kScopeDecimation = 8;    // one scope point per 8 blocks
// The trigger button gates the ADSR for ~60 ms: a pluck, not a drone.
constexpr int kTriggerPulseSamples = 2880;
constexpr float kSampleRate = 48000.0f;

const char* const kEngineNames[kEngineCount] = {
    "va filter",   "phase dist", "six-op 1",    "six-op 2",  "six-op 3",
    "wave terrain", "string synth", "chiptune", "classic waves", "waveshaper",
    "2-op fm",     "granular",   "additive",    "wavetable", "chords",
    "speech",      "swarm",      "noise",       "particle",  "string",
    "modal",       "bass drum",  "snare",       "hi-hat",
};

float Clamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// Ranges the engine enforces on published params, so neither a sloppy HTTP
// client nor a host flag can push the DSP somewhere undefined.
void Sanitize(Params* p) {
  p->note = Clamp(p->note, 0.0f, 96.0f);
  p->harmonics = Clamp(p->harmonics, 0.0f, 1.0f);
  p->timbre = Clamp(p->timbre, 0.0f, 1.0f);
  p->morph = Clamp(p->morph, 0.0f, 1.0f);
  p->decay = Clamp(p->decay, 0.0f, 1.0f);
  p->lpg_colour = Clamp(p->lpg_colour, 0.0f, 1.0f);
  p->attack = Clamp(p->attack, 0.001f, 4.0f);
  p->env_decay = Clamp(p->env_decay, 0.001f, 4.0f);
  p->env_sustain = Clamp(p->env_sustain, 0.0f, 1.0f);
  p->env_release = Clamp(p->env_release, 0.001f, 8.0f);
  p->cutoff_hz = Clamp(p->cutoff_hz, 20.0f, 16000.0f);
  p->resonance = Clamp(p->resonance, 0.0f, 0.98f);
  p->env_amt = Clamp(p->env_amt, 0.0f, 1.0f);
  p->delay_time = Clamp(p->delay_time, 0.02f, 0.10f);
  p->delay_fb = Clamp(p->delay_fb, 0.0f, 0.92f);
  p->delay_mix = Clamp(p->delay_mix, 0.0f, 1.0f);
  p->chorus_amt = Clamp(p->chorus_amt, 0.0f, 1.0f);
  p->chorus_rate = Clamp(p->chorus_rate, 0.05f, 6.0f);
  p->rev_decay = Clamp(p->rev_decay, 0.2f, 8.0f);
  p->rev_damp = Clamp(p->rev_damp, 0.0f, 1.0f);
  p->rev_mix = Clamp(p->rev_mix, 0.0f, 1.0f);
}

}  // namespace

const char* engine_name(int engine) {
  return (engine >= 0 && engine < kEngineCount) ? kEngineNames[engine] : "?";
}

void VoiceEngine::HoldNote(uint8_t* held, size_t& n, uint8_t note, bool on) {
  // LIFO with dedupe: note-on promotes an existing entry to the top.
  size_t found = n;
  for (size_t i = 0; i < n; ++i) {
    if (held[i] == note) {
      found = i;
      break;
    }
  }
  if (on) {
    if (found < n) {
      for (size_t i = found; i > 0; --i) {
        held[i] = held[i - 1];
      }
    } else if (n < kEventCap) {
      ++n;
      for (size_t i = n - 1; i > 0; --i) {
        held[i] = held[i - 1];
      }
    }
    held[0] = note;
  } else if (found < n) {
    for (size_t i = found; i + 1 < n; ++i) {
      held[i] = held[i + 1];
    }
    --n;
  }
}

void VoiceEngine::Init(bool drone) {
  // All engines share one scratch arena, exactly as the original firmware
  // allocates them: 16 KB, reset per engine init.
  stmlib::BufferAllocator allocator(scratch_, sizeof(scratch_));
  voice_.Init(&allocator);
  for (size_t i = 0; i < kEventCap; ++i) {
    held_[i] = 0;
  }
  held_n_ = 0;
  live_ = slots_[active_slot_.load(std::memory_order_relaxed)];
  drone_note_ = static_cast<uint8_t>(live_.note);
  if (drone) {
    drone_held_ = true;
    MidiNoteOn(drone_note_);  // the boot drone
  }
}

bool VoiceEngine::InitEffects() {
  // The wet bus allocates late by design: the WiFi stack claims the heap
  // first.  Until this call the chain runs with the wet stages bypassed.
  const bool ok = chain_.Init(kSampleRate, 0.10f);
  if (!ok) {
    // Delay/reverb buffers refused to allocate: dry gated+filtered voice
    // only.  Disclosed on the serial console, not a boot problem.
  }
  return ok;
}

void VoiceEngine::PublishLocked(const Params& p) {
  const int active = active_slot_.load(std::memory_order_relaxed);
  slots_[1 - active] = p;
  active_slot_.store(1 - active, std::memory_order_release);
}

void VoiceEngine::SetParams(const Params& p) {
  Params copy = p;
  Sanitize(&copy);
  if (copy.trigger) {
    copy.trigger = false;
    trigger_latch_.store(true, std::memory_order_release);
  }
  std::lock_guard<std::mutex> lock(params_mu_);
  PublishLocked(copy);
}

Params VoiceEngine::params() const {
  return slots_[active_slot_.load(std::memory_order_acquire)];
}

void VoiceEngine::Trigger() { trigger_latch_.store(true, std::memory_order_release); }

void VoiceEngine::MidiNoteOn(uint8_t note) {
  const size_t head = ev_head_.load(std::memory_order_relaxed);
  const size_t next = (head + 1) % kEventCap;
  if (next == ev_tail_.load(std::memory_order_acquire)) {
    return;  // ring full: better to drop a note than to corrupt state
  }
  events_[head] = Event{note, true};
  ev_head_.store(next, std::memory_order_release);
}

void VoiceEngine::MidiNoteOff(uint8_t note) {
  const size_t head = ev_head_.load(std::memory_order_relaxed);
  const size_t next = (head + 1) % kEventCap;
  if (next == ev_tail_.load(std::memory_order_acquire)) {
    return;
  }
  events_[head] = Event{note, false};
  ev_head_.store(next, std::memory_order_release);
}

void VoiceEngine::ConsumeMidiEvents() {
  bool retrigger = false;
  while (ev_tail_.load(std::memory_order_relaxed) != ev_head_.load(std::memory_order_acquire)) {
    const Event e = events_[ev_tail_.load(std::memory_order_relaxed)];
    ev_tail_.store((ev_tail_.load(std::memory_order_relaxed) + 1) % kEventCap,
                   std::memory_order_release);
    // A real key retires the boot drone: the page keeps its drone until a
    // keyboard speaks, and from then on the engine behaves like a proper
    // gated synth (silence when no key is held).
    if (e.on && drone_held_ && e.note != drone_note_) {
      HoldNote(held_, held_n_, drone_note_, false);
      drone_held_ = false;
    }
    const size_t before = held_n_;
    HoldNote(held_, held_n_, e.note, e.on);
    if (e.on && before > 0) {
      retrigger = true;  // a new note on top of held ones: attack again
    }
  }
  // Pitch follows the top of the stack; the note slider and MIDI agree
  // because both publish through the same param slots.
  if (held_n_ > 0) {
    std::lock_guard<std::mutex> lock(params_mu_);
    Params p = params();
    p.note = static_cast<float>(held_[0]);
    PublishLocked(p);
  }
  if (retrigger) {
    chain_.NoteOn();
  }
}

void VoiceEngine::Render(int16_t* left, int16_t* right, size_t frames) {
  ConsumeMidiEvents();
  live_ = params();  // adopt published params at a block boundary
  if (trigger_latch_.exchange(false, std::memory_order_acquire)) {
    trigger_hold_blocks_ = kTriggerHoldBlocks;
    gate_pulse_samples_ = kTriggerPulseSamples;  // ADSR: a pluck, not a drone
  }

  // Gate logic: MIDI holds + the trigger pulse, edge-detected into the ADSR.
  const bool gate_now = held_n_ > 0 || gate_pulse_samples_ > 0;
  if (gate_now && !gate_prev_) {
    chain_.NoteOn();
  }
  if (!gate_now && gate_prev_) {
    chain_.NoteOff();
  }
  gate_prev_ = gate_now;

  fx::Knobs k;
  k.attack = live_.attack;
  k.decay = live_.env_decay;
  k.sustain = live_.env_sustain;
  k.release = live_.env_release;
  k.cutoff_hz = live_.cutoff_hz;
  k.resonance = live_.resonance;
  k.env_amt = live_.env_amt;
  k.delay_time = live_.delay_time;
  k.delay_fb = live_.delay_fb;
  k.delay_mix = live_.delay_mix;
  k.chorus_amt = live_.chorus_amt;
  k.chorus_rate = live_.chorus_rate;
  k.rev_decay = live_.rev_decay;
  k.rev_damp = live_.rev_damp;
  k.rev_mix = live_.rev_mix;
  chain_.SetKnobs(k);

  plaits::Voice::Frame block[kRenderBlock];
  while (frames > 0) {
    const size_t n = std::min(frames, kRenderBlock);
    if (gate_pulse_samples_ > 0) {
      gate_pulse_samples_ -= static_cast<int>(n);
    }

    plaits::Patch patch;
    patch.note = live_.note;
    patch.harmonics = live_.harmonics;
    patch.timbre = live_.timbre;
    patch.morph = live_.morph;
    patch.frequency_modulation_amount = 0.0f;
    patch.timbre_modulation_amount = 0.0f;
    patch.morph_modulation_amount = 0.0f;
    patch.engine = live_.engine;
    patch.decay = live_.decay;
    patch.lpg_colour = live_.lpg_colour;

    plaits::Modulations mod;
    mod.engine = 0.0f;       // engine CV: patch.engine carries the selection
    mod.note = 0.0f;         // live_.note is the whole pitch
    mod.frequency = 0.0f;
    mod.harmonics = 0.0f;
    mod.timbre = 0.0f;
    mod.morph = 0.0f;
    mod.level = 0.8f;        // the "unpatched accent" the firmware uses
    mod.frequency_patched = false;
    mod.timbre_patched = false;
    mod.morph_patched = false;
    mod.level_patched = false;
    if (trigger_hold_blocks_ > 0) {
      --trigger_hold_blocks_;
      mod.trigger = 1.0f;
      mod.trigger_patched = true;  // engines see edges, envelopes fire
    } else {
      mod.trigger = 0.0f;
      mod.trigger_patched = false;  // free-running, like an unpatched gate
    }

    voice_.Render(patch, mod, block, n);

    float lo_out = 1.0f, hi_out = -1.0f, lo_aux = 1.0f, hi_aux = -1.0f;
    for (size_t i = 0; i < n; ++i) {
      const float dry_l = block[i].out * (1.0f / 32768.0f);
      const float dry_r = block[i].aux * (1.0f / 32768.0f);
      float l, r;
      chain_.Process(dry_l, dry_r, &l, &r);
      l = l > 1.0f ? 1.0f : (l < -1.0f ? -1.0f : l);
      r = r > 1.0f ? 1.0f : (r < -1.0f ? -1.0f : r);
      left[i] = static_cast<int16_t>(l * 32767.0f);
      right[i] = static_cast<int16_t>(r * 32767.0f);
      lo_out = std::min(lo_out, l);
      hi_out = std::max(hi_out, l);
      lo_aux = std::min(lo_aux, r);
      hi_aux = std::max(hi_aux, r);
    }

    float lvl = level_.load(std::memory_order_relaxed);
    const float peak = std::max(hi_out, -lo_out);
    lvl = std::max(peak, lvl * 0.90f);  // peak-hold with decay
    level_.store(lvl, std::memory_order_relaxed);

    // Scope ring: one min/max pair per kScopeDecimation blocks (~4 ms), a
    // seqlock around the whole ring so CaptureScope never tears.
    if (++scope_stride_ >= kScopeDecimation) {
      scope_stride_ = 0;
      scope_seq_.fetch_add(1, std::memory_order_acq_rel);  // odd: writing
      scope_[scope_pos_].out_lo = lo_out;
      scope_[scope_pos_].out_hi = hi_out;
      scope_[scope_pos_].aux_lo = lo_aux;
      scope_[scope_pos_].aux_hi = hi_aux;
      scope_pos_ = (scope_pos_ + 1) % kScopeSize;
      scope_count_ = std::min(scope_count_ + 1, kScopeSize);
      scope_seq_.fetch_add(1, std::memory_order_acq_rel);  // even: stable
    }

    left += n;
    right += n;
    frames -= n;
  }
}

size_t VoiceEngine::scope_count() const {
  uint32_t s0, s1;
  size_t count;
  do {
    s0 = scope_seq_.load(std::memory_order_acquire);
    count = scope_count_;
    s1 = scope_seq_.load(std::memory_order_acquire);
  } while (s0 != s1 || (s0 & 1));
  return count;
}

size_t VoiceEngine::CaptureScope(ScopePoint* out, size_t n) {
  uint32_t s0, s1;
  size_t count;
  size_t pos;
  size_t copy = 0;
  do {
    s0 = scope_seq_.load(std::memory_order_acquire);
    count = scope_count_;
    pos = scope_pos_;
    copy = std::min(n, count);
    for (size_t i = 0; i < copy; ++i) {
      // Index 0 is the newest entry.
      const size_t src = (pos + kScopeSize - 1 - i) % kScopeSize;
      out[i] = scope_[src];
    }
    s1 = scope_seq_.load(std::memory_order_acquire);
  } while (s0 != s1 || (s0 & 1));
  return copy;
}

}  // namespace voicebox
