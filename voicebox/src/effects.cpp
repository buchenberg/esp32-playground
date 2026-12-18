#include "effects.h"

#include <cmath>
#include <cstdlib>

namespace voicebox {
namespace fx {
namespace {

// One-pole approach coefficient: reaches ~98% of the target in `seconds`.
float ApproachCoef(float seconds, float sample_rate) {
  const float t = seconds > 0.0005f ? seconds : 0.0005f;
  return 1.0f - std::exp(-4.0f / (t * sample_rate));
}

}  // namespace

// --- Envelope ---------------------------------------------------------------

void Envelope::SetTimes(float attack, float decay, float release) {
  attack_coef_ = ApproachCoef(attack, sample_rate_);
  decay_coef_ = ApproachCoef(decay, sample_rate_);
  release_coef_ = ApproachCoef(release, sample_rate_);
}

float Envelope::Process() {
  switch (stage_) {
    case Stage::kAttack:
      level_ += (1.0f - level_) * attack_coef_;
      if (level_ > 0.995f) {
        level_ = 1.0f;
        stage_ = Stage::kDecay;
      }
      break;
    case Stage::kDecay:
      level_ += (sustain_ - level_) * decay_coef_;
      break;
    case Stage::kRelease:
      level_ += (0.0f - level_) * release_coef_;
      if (level_ < 0.0005f) {
        level_ = 0.0f;
        stage_ = Stage::kIdle;
      }
      break;
    case Stage::kIdle:
      break;
  }
  return level_;
}

// --- Svf (TPT / Andy Simper's "The Art of VA Filter Design" SVF) ------------

void Svf::SetCutoff(float hz) {
  const float hz_c = hz < 20.0f ? 20.0f : (hz > sample_rate_ * 0.45f ? sample_rate_ * 0.45f : hz);
  g_ = std::tan(3.14159265f * hz_c / sample_rate_);
  a1_ = 1.0f / (1.0f + g_ * (g_ + k_));
  a2_ = g_ * k_ * a1_;
  a3_ = g_ * a1_;
}

void Svf::SetResonance(float r01) {
  const float r = r01 < 0.0f ? 0.0f : (r01 > 0.98f ? 0.98f : r01);
  // r=0 -> k=2 (no resonance), r=0.98 -> k=0.04 (near self-oscillation)
  k_ = 2.0f - 1.96f * r;
}

float Svf::Process(float x) {
  const float v3 = x - ic2_;
  const float v1 = a1_ * ic1_ + a3_ * v3;
  const float v2 = ic2_ + a2_ * ic1_;
  ic1_ = 2.0f * v1 - ic1_;
  ic2_ = 2.0f * v2 - ic2_;
  return v2;  // lowpass
}

// --- DelayFx ----------------------------------------------------------------

bool DelayFx::Init(float sample_rate, float max_seconds) {
  sample_rate_ = sample_rate;
  size_ = static_cast<size_t>(max_seconds * sample_rate) + 2;
  line_ = static_cast<float*>(calloc(size_, sizeof(float)));
  return line_ != nullptr;
}

void DelayFx::Set(float time_seconds, float feedback, float damping) {
  target_delay_ = time_seconds * sample_rate_;
  feedback_ = feedback > 0.92f ? 0.92f : feedback;
  damp_coef_ = damping < 0.0f ? 0.0f : (damping > 1.0f ? 1.0f : damping);
}

// Smoothed delay time: knob turns glide instead of zippering.
float DelayFx::Process(float x) {
  delay_ += (target_delay_ - delay_) * 0.001f;
  if (delay_ < 1.0f) delay_ = 1.0f;
  if (delay_ > static_cast<float>(size_ - 2)) delay_ = static_cast<float>(size_ - 2);

  const size_t d = static_cast<size_t>(delay_);
  const float frac = delay_ - static_cast<float>(d);
  const size_t i0 = (write_ + size_ - d) % size_;
  const size_t i1 = (i0 + 1) % size_;
  const float out = line_[i0] + (line_[i1] - line_[i0]) * frac;

  damp_state_ += (out - damp_state_) * damp_coef_;
  line_[write_] = x + damp_state_ * feedback_;
  write_ = (write_ + 1) % size_;
  return out;
}

// --- Chorus -----------------------------------------------------------------

void Chorus::Init(float sample_rate) {
  sample_rate_ = sample_rate;
  write_ = 0;
  phase_ = 0.0f;
}

void Chorus::Set(float amount, float rate_hz) {
  inc_ = rate_hz / sample_rate_;
  depth_ = amount * 256.0f;  // up to ~5 mm of wobble in delay time
}

float Chorus::ReadLag(float delay_samples) const {
  const float d = delay_samples > (kSize - 2.0f) ? (kSize - 2.0f) : delay_samples;
  const size_t i0 = (write_ + kSize - static_cast<size_t>(d) - 1) % kSize;
  const size_t i1 = (i0 + 1) % kSize;
  const float frac = d - static_cast<float>(static_cast<size_t>(d));
  return line_[i0] + (line_[i1] - line_[i0]) * frac;
}

void Chorus::Process(float x, float* l, float* r) {
  line_[write_] = x;
  const float mod = std::sin(phase_ * 6.2831853f);
  phase_ += inc_;
  if (phase_ >= 1.0f) phase_ -= 1.0f;
  const float base = 1024.0f;  // ~21 ms center
  *l = ReadLag(base - mod * depth_);
  *r = ReadLag(base + mod * depth_);
  write_ = (write_ + 1) % kSize;
}

// --- Reverb -----------------------------------------------------------------
// Freeverb delays at 44.1 kHz; scaled to the running rate.  Six combs and
// four allpasses, single-banked (mono in, mono core) to fit the ESP32's
// heap; stereo width comes from the Haas pair on the output.

namespace {
// Spread across the Freeverb range rather than its first four: with four
// combs, even spacing buys back some of the density eight would give.
constexpr int kCombDelays44[Reverb::kCombCount] = {1116, 1277, 1422, 1491};
constexpr int kAllpassDelays44[Reverb::kAllpassCount] = {556, 441, 341, 225};
}  // namespace

bool Reverb::Init(float sample_rate) {
  sample_rate_ = sample_rate;
  const float scale = sample_rate / 44100.0f;
  auto alloc_line = [scale](Line* l, int delay44) {
    l->size_ = static_cast<size_t>(delay44 * scale) + 2;
    l->line_ = static_cast<float*>(calloc(l->size_, sizeof(float)));
    l->write_ = 0;
    return l->line_ != nullptr;
  };
  for (auto& c : combs_) {
    if (!alloc_line(&c, kCombDelays44[&c - combs_])) return false;
  }
  for (auto& a : allpasses_) {
    if (!alloc_line(&a, kAllpassDelays44[&a - allpasses_])) return false;
  }

  haas_size_ = static_cast<size_t>(sample_rate * 0.012f);  // ~12 ms
  haas_ = static_cast<float*>(calloc(haas_size_, sizeof(float)));
  return haas_ != nullptr;
}

void Reverb::Set(float decay_seconds, float damping) {
  // Freeverb-style feedback from the mean comb length: longer decay needs
  // feedback closer to 1.  Map 0.2..8 s onto 0.70..0.95.
  float fb;
  if (decay_seconds < 0.2f) decay_seconds = 0.2f;
  if (decay_seconds > 8.0f) decay_seconds = 8.0f;
  const float t = (decay_seconds - 0.2f) / 7.8f;
  fb = 0.70f + t * 0.25f;
  feedback_ = fb;
  damp_coef_ = damping < 0.0f ? 0.0f : damping;
}

float Reverb::ReadLine(const Line& l, size_t back) {
  return l.line_[(l.write_ + l.size_ - back) % l.size_];
}

void Reverb::WriteLine(Line& l, float v) {
  l.line_[l.write_] = v;
  l.write_ = (l.write_ + 1) % l.size_;
}

void Reverb::Process(float x, float* l, float* r) {
  const float in = x * 0.5f;  // input gain into the tank

  // Parallel combs, feedback damped by a one-pole in the loop.  The damping
  // state is shared across combs (a mono-tank simplification); what feeds
  // back is each comb's own stored sample, so the tank stays stable.
  float sum = 0.0f;
  for (auto& c : combs_) {
    const float out = ReadLine(c, 0);
    const float filtered = out * (1.0f - damp_coef_) + damp_state_ * damp_coef_;
    damp_state_ = filtered;
    WriteLine(c, in + filtered * feedback_);
    sum += out;
  }

  // Series allpass diffusers at the Freeverb 0.5 g.
  float y = sum * 0.35f;  // six unity combs summed; keep the tank tame
  for (auto& a : allpasses_) {
    const float delayed = ReadLine(a, 0);
    const float out = delayed - y;
    WriteLine(a, y + delayed * 0.5f);
    y = out;
  }

  // Haas pair: same tail, right ear ~12 ms late.  Cheap, effective width.
  haas_[haas_write_] = y;
  const size_t back = static_cast<size_t>(haas_size_ * 0.5f);
  const float delayed = haas_[(haas_write_ + haas_size_ - back) % haas_size_];
  haas_write_ = (haas_write_ + 1) % haas_size_;
  *l = y;
  *r = delayed;
}

// --- Chain ------------------------------------------------------------------

bool Chain::Init(float sample_rate, float max_delay_seconds) {
  sample_rate_ = sample_rate;
  env_.Init(sample_rate);
  svf_l_.Init(sample_rate);
  svf_r_.Init(sample_rate);
  chorus_.Init(sample_rate);  // BSS-backed: always available
  delay_.Init(sample_rate, max_delay_seconds);
  reverb_.Init(sample_rate);
  SetKnobs(k_);
  return delay_.ready() && reverb_.ready();
}

void Chain::SetKnobs(const Knobs& k) {
  k_ = k;
  env_.SetTimes(k.attack, k.decay, k.release);
  env_.SetSustain(k.sustain);
  svf_l_.SetResonance(k.resonance);
  svf_r_.SetResonance(k.resonance);
  chorus_.Set(k.chorus_amt, k.chorus_rate);
  delay_.Set(k.delay_time, k.delay_fb, 0.4f);
  reverb_.Set(k.rev_decay, k.rev_damp);
}

void Chain::Process(float dry_l, float dry_r, float* out_l, float* out_r) {
  const float e = env_.Process();
  // Envelope sweeps the filter: up to +4 octaves on top of the base cutoff.
  // Coefficients only recompute when the cutoff actually moved, so the
  // env_amt=0 case (and the sustain plateau) costs nothing.
  const float cut = k_.env_amt > 0.0f ? k_.cutoff_hz * std::exp2f(e * k_.env_amt * 4.0f)
                                      : k_.cutoff_hz;
  if (std::fabs(cut - last_cut_) > cut * 0.001f + 0.01f) {
    svf_l_.SetCutoff(cut);
    svf_r_.SetCutoff(cut);
    last_cut_ = cut;
  }

  const float fl = svf_l_.Process(dry_l * e);
  const float fr = svf_r_.Process(dry_r * e);

  // Wet bus: mono send, stereo by the chorus taps, widened again by Haas.
  // Every stage checks its own readiness, so a heap that could fund the
  // delay but not the reverb still gets the delay.
  const float send = (fl + fr) * 0.5f;
  float bus = send;
  if (delay_.ready()) {
    const float d = delay_.Process(send);
    bus = send * (1.0f - k_.delay_mix) + d * k_.delay_mix;
  }
  float cl, cr;
  chorus_.Process(bus, &cl, &cr);
  float wl = bus * (1.0f - k_.chorus_amt) + cl * k_.chorus_amt;
  float wr = bus * (1.0f - k_.chorus_amt) + cr * k_.chorus_amt;
  if (reverb_.ready()) {
    float rl, rr;
    reverb_.Process((wl + wr) * 0.5f, &rl, &rr);
    wl = wl * (1.0f - k_.rev_mix) + rl * k_.rev_mix;
    wr = wr * (1.0f - k_.rev_mix) + rr * k_.rev_mix;
  }
  *out_l = fl + wl;
  *out_r = fr + wr;
}

}  // namespace fx
}  // namespace voicebox
