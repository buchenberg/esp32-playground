// lnn_core.h — the two liquid networks, as plain C++.
//
// No Arduino, no WiFi, no globals: the firmware and training/verify_core.cpp
// compile this same file, which is what lets the trained weights be checked
// against Python before they ever reach the board.
//
// Both networks are the same idea at different levels of honesty:
//
//   hand-picked   tau_eff = tau_i / (1 + 2|u|)          a formula a human wrote
//   trained       tau_eff = tau_i / (1 + K f_i(x,u))    a formula gradient
//                                                       descent wrote
//
// In both, the leak rate is a function of the input, which is the defining
// property of a liquid time-constant neuron (Hasani et al., 2020): the
// network's sense of time is set by the data rather than by a fixed clock.
#pragma once

#include <cmath>
#include <cstddef>

namespace lnn {

constexpr std::size_t kNeurons = 8;
constexpr std::size_t kClasses = 4;
constexpr float kDt = 0.02f;  // 20 ms integration step, 50 Hz

}  // namespace lnn

#include "trained_weights.h"  // needs kNeurons/kClasses from above

namespace lnn {

// --- hand-picked ------------------------------------------------------------
// Fixed, deterministic weights so the same dynamics play out every boot.  This
// is the demonstration network: nothing was learned, the numbers are chosen.
struct Handpicked {
  float s[kNeurons];
  float tau[kNeurons];
  float wIn[kNeurons];
  float wRec[kNeurons][kNeurons];
  float bias[kNeurons];
  float wOut[kNeurons];

  // Diagnostics, refreshed by every step.  These exist so the UI can show what
  // the neuron is actually doing rather than just its output.
  float tauEff[kNeurons];
  float drive[kNeurons];  // pre-activation
  float act[kNeurons];    // what the neuron is being pulled toward
  float delta[kNeurons];  // this step's change in state
  float out;
};

inline void handpickedInit(Handpicked& n) {
  constexpr float tauMin = 0.06f;  // 60 ms, tracks quickly
  constexpr float tauMax = 3.0f;   // 3 s, long memory
  for (std::size_t i = 0; i < kNeurons; ++i) {
    const float t = static_cast<float>(i) / static_cast<float>(kNeurons - 1);
    n.tau[i] = tauMin * std::pow(tauMax / tauMin, t);
    n.s[i] = 0.0f;
    n.bias[i] = 0.0f;
    // One neuron in three is inhibitory, so the bank splits into two camps.
    n.wIn[i] = ((i % 3) == 0) ? -0.9f : (1.1f - 0.1f * static_cast<float>(i));
    n.wOut[i] = ((i % 2) == 0) ? 0.35f : -0.25f;
    for (std::size_t j = 0; j < kNeurons; ++j) {
      n.wRec[i][j] = 0.0f;
    }
    n.wRec[i][i] = 0.5f;                     // self-recurrence: memory
    n.wRec[i][(i + 1) % kNeurons] = 0.7f;    // chain forward
    n.wRec[i][(i + 3) % kNeurons] = -0.45f;  // inhibitory cross-link
  }
  n.out = 0.0f;
}

inline void handpickedStep(Handpicked& n, float u) {
  // Two passes: every drive is computed from the *same* snapshot of the
  // state, then the states move together.  Updating in place would let
  // neuron i read an already-advanced neighbour, which is a different
  // (and much twitchier) dynamical system than the one being modelled.
  float next[kNeurons];
  for (std::size_t i = 0; i < kNeurons; ++i) {
    float drive = n.bias[i] + n.wIn[i] * u;
    for (std::size_t j = 0; j < kNeurons; ++j) {
      drive += n.wRec[i][j] * n.s[j];
    }
    const float act = std::tanh(drive);

    // The liquid part: more input shortens the time constant.
    const float tauEff = n.tau[i] / (1.0f + 2.0f * std::fabs(u));
    float a = kDt / tauEff;
    if (a > 0.5f) {
      a = 0.5f;  // explicit-Euler stability guard
    }

    const float delta = a * (act - n.s[i]);
    n.tauEff[i] = tauEff;
    n.drive[i] = drive;
    n.act[i] = act;
    n.delta[i] = delta;
    float s = n.s[i] + delta;
    next[i] = (s > 1.0f) ? 1.0f : ((s < -1.0f) ? -1.0f : s);
  }
  for (std::size_t i = 0; i < kNeurons; ++i) {
    n.s[i] = next[i];
  }

  float out = 0.0f;
  for (std::size_t i = 0; i < kNeurons; ++i) {
    out += n.wOut[i] * n.s[i];
  }
  n.out = std::tanh(out * 2.0f);
}

// --- trained ----------------------------------------------------------------
// Same shape, but every number comes from training/ltc.py.  Two learned
// networks replace the two hand-written formulas:
//
//   f_i     = sigmoid(b_f + Wx_f u + Wr_f s)     how far the leak is opened
//   act_i   = tanh  (b_a + Wx_a u + Wr_a s)      where the neuron is pulled
//
// so a neuron's time constant now depends on what it and its neighbours are
// doing, not just on the raw input.  That is the LTC equation; the difference
// from the hand-picked net is who chose the weights.
struct Trained {
  float s[kNeurons];
  float y[kClasses];  // leaky-averaged class scores

  float f[kNeurons];      // leak opening, 0..1
  float tauEff[kNeurons];
  float act[kNeurons];
  float delta[kNeurons];
  float logit[kClasses];
};

inline void trainedInit(Trained& n) {
  for (std::size_t i = 0; i < kNeurons; ++i) {
    n.s[i] = 0.0f;
    n.f[i] = 0.0f;
    n.tauEff[i] = 0.0f;
    n.act[i] = 0.0f;
    n.delta[i] = 0.0f;
  }
  for (std::size_t k = 0; k < kClasses; ++k) {
    n.y[k] = 0.0f;
    n.logit[k] = 0.0f;
  }
}

inline void trainedStep(Trained& n, float u) {
  const float aOut = kDt / kTauOut;

  // Two passes, as above: a synchronous update, which is what the training
  // script simulates.
  float next[kNeurons];
  for (std::size_t i = 0; i < kNeurons; ++i) {
    float driveF = kBf[i] + kWxf[i] * u;
    float driveA = kWa[i] + kWxa[i] * u;
    for (std::size_t j = 0; j < kNeurons; ++j) {
      driveF += kWrf[i][j] * n.s[j];
      driveA += kWra[i][j] * n.s[j];
    }
    const float f = 1.0f / (1.0f + std::exp(-driveF));
    const float act = std::tanh(driveA);

    const float tauEff = kTauBase[i] / (1.0f + kLeakGain * f);
    float a = kDt / tauEff;
    if (a > 0.5f) {
      a = 0.5f;
    }

    const float delta = a * (act - n.s[i]);
    n.f[i] = f;
    n.tauEff[i] = tauEff;
    n.act[i] = act;
    n.delta[i] = delta;
    float s = n.s[i] + delta;
    next[i] = (s > 1.0f) ? 1.0f : ((s < -1.0f) ? -1.0f : s);
  }
  for (std::size_t i = 0; i < kNeurons; ++i) {
    n.s[i] = next[i];
  }

  for (std::size_t k = 0; k < kClasses; ++k) {
    float logit = kBo[k];
    for (std::size_t i = 0; i < kNeurons; ++i) {
      logit += kWo[k][i] * n.s[i];
    }
    n.logit[k] = logit;
    n.y[k] += aOut * (logit - n.y[k]);
  }
}

// Softmax over the averaged scores, in place (kClasses entries).
inline void trainedProbs(const Trained& n, float* probs) {
  float maxY = n.y[0];
  for (std::size_t k = 1; k < kClasses; ++k) {
    if (n.y[k] > maxY) {
      maxY = n.y[k];
    }
  }
  float sum = 0.0f;
  for (std::size_t k = 0; k < kClasses; ++k) {
    probs[k] = std::exp(n.y[k] - maxY);
    sum += probs[k];
  }
  for (std::size_t k = 0; k < kClasses; ++k) {
    probs[k] /= sum;
  }
}

inline int trainedClass(const Trained& n) {
  int best = 0;
  for (std::size_t k = 1; k < kClasses; ++k) {
    if (n.y[k] > n.y[best]) {
      best = static_cast<int>(k);
    }
  }
  return best;
}

}  // namespace lnn
