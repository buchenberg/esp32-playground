// host renderer — the voicebox core on a laptop, no hardware.
//
//   make                    build
//   make render             one WAV: every engine, 1 s each, swept
//   make sweep              render + verify every engine made sound
//   ./build/voicebox-render --engine 13 --note 60 --seconds 3 --out t.wav
//
// The point of this binary is architectural: it proves the portable core
// (voice_engine + vendor DSP) renders identically before any WiFi, I2S or
// FreeRTOS is involved, and it doubles as the regression test for vendor
// updates.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "voice_engine.h"

namespace {

constexpr uint32_t kSampleRate = 48000;
constexpr size_t kBlockFrames = 256;  // samples rendered per Render() call

struct Wav {
  std::vector<int16_t> left;
  std::vector<int16_t> right;
};

void WriteWav(const std::string& path, const Wav& wav) {
  FILE* f = fopen(path.c_str(), "wb");
  if (f == nullptr) {
    std::fprintf(stderr, "cannot open %s\n", path.c_str());
    std::exit(1);
  }
  const uint32_t data_bytes = static_cast<uint32_t>(wav.left.size() * 4);
  const uint32_t riff_size = 36 + data_bytes;
  auto p16 = [](uint16_t v) { return std::string(reinterpret_cast<char*>(&v), 2); };
  auto p32 = [](uint32_t v) { return std::string(reinterpret_cast<char*>(&v), 4); };
  std::string h;
  h += "RIFF" + p32(riff_size) + "WAVE";
  h += "fmt " + p32(16) + p16(1) + p16(2);  // PCM, stereo
  h += p32(kSampleRate) + p32(kSampleRate * 4) + p16(4) + p16(16);
  h += "data" + p32(data_bytes);
  fwrite(h.data(), 1, h.size(), f);
  for (size_t i = 0; i < wav.left.size(); ++i) {
    int16_t frame[2] = {wav.left[i], wav.right[i]};
    fwrite(frame, 2, 2, f);
  }
  fclose(f);
}

Wav RenderClip(voicebox::VoiceEngine& engine, double seconds, bool gate) {
  Wav wav;
  const size_t total = static_cast<size_t>(seconds * kSampleRate);
  wav.left.reserve(total);
  wav.right.reserve(total);
  std::vector<int16_t> l(kBlockFrames), r(kBlockFrames);
  const voicebox::Params p = engine.params();
  const uint8_t note = static_cast<uint8_t>(p.note);
  bool fired = false, released = false;
  for (size_t done = 0; done < total; done += kBlockFrames) {
    const size_t n = std::min(kBlockFrames, total - done);
    if (gate && !fired && done >= total / 4) {
      engine.MidiNoteOn(note);  // key down a quarter of the way in
      fired = true;
    }
    if (gate && !released && done >= total * 3 / 4) {
      engine.MidiNoteOff(note);  // key up: the release tail is audible
      released = true;
    }
    engine.Render(l.data(), r.data(), n);
    wav.left.insert(wav.left.end(), l.begin(), l.begin() + n);
    wav.right.insert(wav.right.end(), r.begin(), r.begin() + n);
  }
  return wav;
}

double RmsDb(const std::vector<int16_t>& x) {
  double sum = 0.0;
  for (int16_t v : x) {
    const double d = v / 32768.0;
    sum += d * d;
  }
  return (x.empty() ? 0.0 : 10.0 * std::log10(sum / x.size() + 1e-20));
}

int Peak(const std::vector<int16_t>& x) {
  int peak = 0;
  for (int16_t v : x) {
    peak = std::max(peak, std::abs(static_cast<int>(v)));
  }
  return peak;
}

// Rough pitch check: zero crossings per second.  Good enough to notice a
// badly wrong note; engines like chords/noise will read high, which is fine.
double ZeroCrossHz(const std::vector<int16_t>& x) {
  if (x.size() < 2) {
    return 0.0;
  }
  size_t crossings = 0;
  for (size_t i = 1; i < x.size(); ++i) {
    if ((x[i - 1] < 0) != (x[i] < 0)) {
      ++crossings;
    }
  }
  return static_cast<double>(crossings) * kSampleRate / (2.0 * x.size());
}

void Usage() {
  std::fprintf(stderr,
      "usage: voicebox-render [--engine N] [--note F] [--harmonics F] "
      "[--timbre F] [--morph F] [--decay F] [--lpg F]\n"
      "                     [--set name=value ...]   any Params member "
      "(attack, env_release, cutoff_hz, delay_mix, ...)\n"
      "                     [--gate]                  note-on at 25%%, off at 75%%\n"
      "                     [--seconds S] [--out FILE.wav]\n"
      "                     --sweep    render every engine, print stats, "
      "exit nonzero if any engine is silent\n");
}

// --set name=value: any float Params member, by name.
bool SetParam(voicebox::Params* p, const std::string& name, float value) {
  struct Row {
    const char* name;
    float voicebox::Params::* member;
  };
  const Row table[] = {
      {"harmonics", &voicebox::Params::harmonics},
      {"timbre", &voicebox::Params::timbre},
      {"morph", &voicebox::Params::morph},
      {"decay", &voicebox::Params::decay},
      {"lpg", &voicebox::Params::lpg_colour},
      {"attack", &voicebox::Params::attack},
      {"env_decay", &voicebox::Params::env_decay},
      {"env_sustain", &voicebox::Params::env_sustain},
      {"env_release", &voicebox::Params::env_release},
      {"cutoff_hz", &voicebox::Params::cutoff_hz},
      {"resonance", &voicebox::Params::resonance},
      {"env_amt", &voicebox::Params::env_amt},
      {"delay_time", &voicebox::Params::delay_time},
      {"delay_fb", &voicebox::Params::delay_fb},
      {"delay_mix", &voicebox::Params::delay_mix},
      {"chorus_amt", &voicebox::Params::chorus_amt},
      {"chorus_rate", &voicebox::Params::chorus_rate},
      {"rev_decay", &voicebox::Params::rev_decay},
      {"rev_damp", &voicebox::Params::rev_damp},
      {"rev_mix", &voicebox::Params::rev_mix},
  };
  for (auto& row : table) {
    if (name == row.name) {
      p->*row.member = value;
      return true;
    }
  }
  return false;
}

}  // namespace

int main(int argc, char** argv) {
  voicebox::Params p;
  p.engine = 8;  // classic waves — the model the original module boots into
  double seconds = 2.0;
  std::string out = "voicebox.wav";
  bool sweep = false;
  bool gate = false;

  auto next = [&](int& i, const char* what) -> double {
    if (i + 1 >= argc) {
      std::fprintf(stderr, "missing value for %s\n", what);
      Usage();
      std::exit(2);
    }
    return std::atof(argv[++i]);
  };
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--engine") p.engine = static_cast<int>(next(i, a.c_str()));
    else if (a == "--note") p.note = static_cast<float>(next(i, a.c_str()));
    else if (a == "--harmonics") p.harmonics = static_cast<float>(next(i, a.c_str()));
    else if (a == "--timbre") p.timbre = static_cast<float>(next(i, a.c_str()));
    else if (a == "--morph") p.morph = static_cast<float>(next(i, a.c_str()));
    else if (a == "--decay") p.decay = static_cast<float>(next(i, a.c_str()));
    else if (a == "--lpg") p.lpg_colour = static_cast<float>(next(i, a.c_str()));
    else if (a == "--seconds") seconds = next(i, a.c_str());
    else if (a == "--trigger") p.trigger = true;
    else if (a == "--gate") gate = true;
    else if (a == "--set") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for --set\n");
        return 2;
      }
      const std::string kv = argv[++i];
      const size_t eq = kv.find('=');
      if (eq == std::string::npos ||
          !SetParam(&p, kv.substr(0, eq), std::atof(kv.c_str() + eq + 1))) {
        std::fprintf(stderr, "unknown --set name in %s\n", kv.c_str());
        return 2;
      }
    }
    else if (a == "--out") out = argv[++i];
    else if (a == "--sweep") sweep = true;
    else {
      std::fprintf(stderr, "unknown arg %s\n", a.c_str());
      Usage();
      return 2;
    }
  }
  if (p.engine < 0 || p.engine >= voicebox::kEngineCount) {
    std::fprintf(stderr, "engine must be 0..%d\n", voicebox::kEngineCount - 1);
    return 2;
  }

  voicebox::VoiceEngine engine;
  engine.Init(false);  // no boot drone: the gate is driven explicitly here

  if (!sweep) {
    engine.SetParams(p);
    const Wav wav = RenderClip(engine, seconds, gate);
    WriteWav(out, wav);
    std::printf("%s  engine %d (%s), note %.1f, %.1f s\n"
                "  out:  rms %.1f dBFS, peak %d, ~%.0f Hz\n"
                "  aux:  rms %.1f dBFS, peak %d\n",
                out.c_str(), p.engine, voicebox::engine_name(p.engine), p.note, seconds,
                RmsDb(wav.left), Peak(wav.left), ZeroCrossHz(wav.left),
                RmsDb(wav.right), Peak(wav.right));
    return 0;
  }

  std::printf("%-3s %-13s %9s %8s %9s\n", "#", "engine", "rms dB", "peak", "~Hz");
  int failures = 0;
  for (int e = 0; e < voicebox::kEngineCount; ++e) {
    voicebox::Params sp = p;
    sp.engine = e;
    engine.SetParams(sp);
    engine.Trigger();
    const Wav wav = RenderClip(engine, 1.0, false);
    const double rms = RmsDb(wav.left);
    const int peak = Peak(wav.left);
    const double hz = ZeroCrossHz(wav.left);
    std::printf("%-3d %-13s %9.1f %8d %9.0f\n", e, voicebox::engine_name(e), rms, peak, hz);
    if (rms < -60.0) {
      std::printf("     SILENT — FAIL\n");
      ++failures;
    }
  }
  if (failures > 0) {
    std::printf("%d of %d engines rendered silence\n", failures, voicebox::kEngineCount);
    return 1;
  }
  std::printf("all %d engines audible\n", voicebox::kEngineCount);
  return 0;
}
