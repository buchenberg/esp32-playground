// verify_core.cpp — host-side cross-check for include/lnn_core.h.
//
// Compiles the *same* header the ESP32 firmware compiles, feeds it the input
// trace that training/ltc.py recorded, and compares the result against what
// torch produced.  If these agree, the trained weights mean the same thing on
// the board as they did during training -- which is the only claim that makes
// the on-device demo trustworthy.
//
//   c++ -std=c++17 -O2 -I../include verify_core.cpp -o verify_core && ./verify_core
//
// Exit status 0 means every check passed.

#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "lnn_core.h"

namespace {

int failures = 0;

void check(bool ok, const std::string& what, const std::string& detail = "") {
  std::printf("  %s  %s%s\n", ok ? "PASS" : "FAIL", what.c_str(),
              detail.empty() ? "" : ("  " + detail).c_str());
  if (!ok) {
    ++failures;
  }
}

std::vector<float> readNumbers(const std::string& line) {
  std::vector<float> out;
  std::istringstream in(line);
  std::string token;
  in >> token;  // drop the leading keyword
  float v = 0;
  while (in >> v) {
    out.push_back(v);
  }
  return out;
}

// The reference is plain text: an `expected` line, a `steps` line, then one
// input sample per line.  Workers see stdout only, so keep it readable.
bool loadReference(const char* path, int* steps, std::vector<float>* u,
                   std::vector<float>* expected) {
  std::ifstream in(path);
  if (!in) {
    std::printf("cannot open %s\n", path);
    return false;
  }
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("#", 0) == 0 || line.empty()) {
      continue;
    }
    if (line.rfind("expected ", 0) == 0) {
      *expected = readNumbers(line);
    } else if (line.rfind("steps ", 0) == 0) {
      *steps = static_cast<int>(readNumbers(line)[0]);
    } else {
      u->push_back(std::stof(line));
    }
  }
  return !u->empty() && !expected->empty();
}

}  // namespace

int main() {
  std::printf("network core cross-check\n");

  std::vector<float> u, expected;
  int steps = 0;
  if (!loadReference("reference.txt", &steps, &u, &expected)) {
    std::printf("FAIL  no reference.txt (run: python ltc.py first)\n");
    return 1;
  }
  check(static_cast<int>(u.size()) == steps, "reference input loaded",
        std::to_string(u.size()) + " samples");

  // --- trained network against torch ---------------------------------------
  lnn::Trained trained;
  lnn::trainedInit(trained);
  for (float sample : u) {
    lnn::trainedStep(trained, sample);
  }
  float worst = 0.0f;
  for (std::size_t k = 0; k < lnn::kClasses && k < expected.size(); ++k) {
    worst = std::fmax(worst, std::fabs(trained.y[k] - expected[k]));
  }
  {
    char buf[160];
    std::snprintf(buf, sizeof buf, "max |C - torch| = %.2e", worst);
    check(worst < 1e-4f, "trained forward pass matches torch", buf);
  }

  // Class decisions must agree exactly, not just approximately.
  std::size_t expectedClass = 0;
  for (std::size_t k = 1; k < expected.size(); ++k) {
    if (expected[k] > expected[expectedClass]) {
      expectedClass = k;
    }
  }
  {
    const int got = lnn::trainedClass(trained);
    char buf[96];
    std::snprintf(buf, sizeof buf, "C says %d, torch says %zu", got, expectedClass);
    check(got == static_cast<int>(expectedClass), "trained argmax agrees", buf);
  }

  // --- the network must stay bounded ---------------------------------------
  lnn::Trained hot;
  lnn::trainedInit(hot);
  bool bounded = true;
  for (int i = 0; i < 5000; ++i) {
    lnn::trainedStep(hot, std::sin(static_cast<float>(i) * 0.31f) * 4.0f);
    for (std::size_t n = 0; n < lnn::kNeurons; ++n) {
      if (!std::isfinite(hot.s[n]) || std::fabs(hot.s[n]) > 1.0f) {
        bounded = false;
      }
    }
  }
  check(bounded, "trained states stay in [-1,1] under a 4x overdrive");

  lnn::Handpicked hp;
  lnn::handpickedInit(hp);
  bool hpBounded = true;
  float maxTauEff = 0.0f, minTauEff = 1e9f;
  for (int i = 0; i < 5000; ++i) {
    lnn::handpickedStep(hp, std::sin(static_cast<float>(i) * 0.31f) * 4.0f);
    for (std::size_t n = 0; n < lnn::kNeurons; ++n) {
      if (!std::isfinite(hp.s[n]) || std::fabs(hp.s[n]) > 1.0f) {
        hpBounded = false;
      }
      maxTauEff = std::fmax(maxTauEff, hp.tauEff[n]);
      minTauEff = std::fmin(minTauEff, hp.tauEff[n]);
    }
  }
  check(hpBounded, "hand-picked states stay in [-1,1] under a 4x overdrive");

  // The claimed behaviour of the hand-picked net: tau shrinks when u is large.
  lnn::Handpicked quiet;
  lnn::handpickedInit(quiet);
  lnn::handpickedStep(quiet, 0.0f);
  const float tauQuiet = quiet.tauEff[0];
  lnn::handpickedStep(quiet, 1.0f);
  const float tauLoud = quiet.tauEff[0];
  {
    char buf[128];
    std::snprintf(buf, sizeof buf, "%.3f s at rest -> %.3f s at full input",
                  tauQuiet, tauLoud);
    check(tauLoud < tauQuiet * 0.4f, "input shortens the hand-picked timescale", buf);
  }

  // The point of training: the learned timescales should not be the ones we
  // handed it.  If they were identical, nothing was learned.
  int moved = 0;
  for (std::size_t n = 0; n < lnn::kNeurons; ++n) {
    const float ratio = lnn::kTauBase[n] / hp.tau[n];
    if (ratio > 1.25f || ratio < 0.8f) {
      ++moved;
    }
  }
  check(moved >= 2, "training moved the timescales away from the init",
        std::to_string(moved) + " of 8 neurons moved");

  // --- switching cost ------------------------------------------------------
  // On the board you drag the frequency slider, so the network has to change
  // its mind.  Training samples now arrive mid-signal for exactly this reason;
  // this check keeps that honest, since a model can be accurate per-frequency
  // and still be sluggish to switch (it was: 1.88 s worst before transitions
  // were added to training).
  {
    const float bands[lnn::kClasses] = {0.40f, 0.71f, 1.27f, 2.25f};
    float worst = 0.0f;
    std::string detail;
    for (std::size_t i = 0; i < lnn::kClasses; ++i) {
      for (std::size_t j = 0; j < lnn::kClasses; ++j) {
        if (i == j) {
          continue;
        }
        lnn::Trained t;
        lnn::trainedInit(t);
        float phase = 0.0f;
        auto drive = [&](float hz) {
          phase = std::fmod(phase + 2.0f * 3.14159265f * hz * lnn::kDt,
                            2.0f * 3.14159265f);
          lnn::trainedStep(t, std::sin(phase));
        };
        for (int s = 0; s < 150; ++s) {
          drive(bands[i]);
        }
        int steps = 0;
        while (steps < 500 && lnn::trainedClass(t) != static_cast<int>(j)) {
          drive(bands[j]);
          ++steps;
        }
        const float seconds = static_cast<float>(steps) * lnn::kDt;
        worst = std::fmax(worst, seconds);
      }
    }
    char buf[96];
    std::snprintf(buf, sizeof buf, "worst %.2f s over 12 band changes", worst);
    check(worst < 2.0f, "switches band in under 2 s", buf);
  }

  // --- the deployment condition --------------------------------------------
  // The board never resets the network: it integrates forever, so each decision
  // starts from whatever the last one left behind.  Roll 52 s continuously at
  // each band centre, from several random start states, and require the right
  // answer every time.  A model can ace cold 3 s windows and still latch in the
  // wrong basin here -- that is exactly how the first version of these weights
  // failed on hardware while passing every other check.
  {
    const float bands[lnn::kClasses] = {0.40f, 0.71f, 1.27f, 2.25f};
    bool allOk = true;
    std::string detail;
    unsigned seed = 12345u;
    for (std::size_t k = 0; k < lnn::kClasses; ++k) {
      for (int trial = 0; trial < 3; ++trial) {
        lnn::Trained t;
        lnn::trainedInit(t);
        for (std::size_t i = 0; i < lnn::kNeurons; ++i) {
          seed = seed * 1103515245u + 12345u;
          t.s[i] = static_cast<float>((seed >> 16) & 0x7fff) / 16384.0f - 1.0f;
        }
        float phase = 0.0f;
        for (int i = 0; i < 2600; ++i) {
          phase = std::fmod(phase + 2.0f * 3.14159265f * bands[k] * lnn::kDt,
                            2.0f * 3.14159265f);
          lnn::trainedStep(t, std::sin(phase));
        }
        const int got = lnn::trainedClass(t);
        if (got != static_cast<int>(k)) {
          allOk = false;
          detail += " band" + std::to_string(k) + "->" + std::to_string(got);
        }
      }
    }
    check(allOk, "classifies a continuous 52 s stream, 3 random starts/band", detail);
  }

  std::printf("%s\n", failures == 0 ? "all checks passed" : "CHECKS FAILED");
  return failures == 0 ? 0 : 1;
}
