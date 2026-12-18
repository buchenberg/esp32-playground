# The liquid network, in detail

Two 8-neuron liquid time-constant networks run on the board, side by side, on
the same input. One has written weights; one was trained. This document explains
what they compute, how the demo is wired, what training actually changed, how it
is verified, and where the whole thing is weaker than the name suggests.

Everything here was measured or read out of `include/lnn_core.h` and
`include/trained_weights.h`; nothing is aspirational.

---

## 1. The problem: a network with no clock

An ordinary feed-forward network has no notion of time. Each neuron computes

```
out = activation( Σ w_i · x_i + b )
```

— a pure function of whatever you hand it *right now*. Ask it the same question
twice and you get the same answer; it has no idea whether the last input arrived
a microsecond or a minute ago.

To handle anything that unfolds over time, that missing memory has to be bolted
on from outside: feed it a window of the last N samples, or unroll it into one
copy per timestep. Time becomes scaffolding *around* the network. The
consequences are practical:

- you must choose a sample rate in advance, and the network is only valid at
  that rate;
- something changing at 7 ms and something changing at 700 ms are handled by
  the same fixed machinery;
- the state lives in your window buffer, not in the neuron.

A liquid neuron moves the memory *inside* the unit. That single change is the
whole idea.

---

## 2. One neuron: a leaky integrator

A liquid neuron's state does not jump to its input. It *flows* toward it, at a
rate set by a time constant `τ`:

```
τ · ds/dt = act - s
```

where `s` is the neuron's state and `act` is what it is currently being pulled
toward. Read the equation as a sentence: *the rate of change is proportional to
the gap between where I am and where I am being pulled.*

Solve it and you get exponential approach: after one `τ`, the gap has closed by
63%. After `3τ`, by 95%. That is the entire memory mechanism — the state is a
decayed record of its own history.

The analogue is a bucket with a hole. Water pours in (`act`), water leaks out at
a rate proportional to the depth (`-s/τ`), and the depth settles where inflow
matches outflow. Stop pouring and the level drains slowly instead of snapping to
zero. You cannot read the current level without knowing how long the water has
been arriving.

### Discretising it for a microcontroller

The chip integrates on a fixed 20 ms tick (`kDt = 0.02f`, 50 Hz). Moving the
equation forward one step (explicit Euler):

```
a  = dt / τ                    fraction of the gap closed this tick
s ← s + a · (act - s)
```

`a` is the only thing that matters computationally:

| τ | `a` per 20 ms tick | behaviour |
|---|---|---|
| 60 ms | 0.333 | 33% of the gap per tick — tracks fast |
| 600 ms | 0.033 | 3% per tick — smooths |
| 3 s | 0.0067 | 0.7% per tick — long memory |

Two guards in the code exist for good reasons:

- **`a` is clamped to 0.5.** Explicit Euler on this stable linear system is
  stable for `a < 2`, but `a > 1` overshoots and `a = 2` is marginal. Clamping
  at 0.5 guarantees the state never jumps past its target — monotone approach,
  always. With tanh activations and recurrence in the loop, that headroom is
  worth more than the step size it costs.
- **`s` is clamped to [-1, 1].** The activations are tanh, so the reachable set
  is naturally this interval; the clamp makes saturation explicit rather than
  letting rounding wander outside.

---

## 3. Where "liquid" comes from

If `τ` were a constant, this would be an ordinary leaky integrator — a nice
component, but not liquid. The distinctive move is that **`τ` is not a
constant.** It is a function of what the neuron is seeing:

```
τ_eff = τ / (1 + g)
```

where `g` depends on the input (and, in the trained network, on the state of the
neighbourhood too). Increase `g` and the timescale shortens: the neuron gets
twitchy and tracks the moment. Decrease `g` and it lengthens: the neuron becomes
sluggish and averages over a longer stretch.

So the network's *sense of time* is set by the data. Nothing about the wiring
changes — the flow does. That is the meaning of the name, and it is worth being
precise about its two origins:

- **Liquid State Machines** (Maass, 2002): throw an input into a recurrent pool
  like a stone into a pond, and read the ripples. "Liquid" = the ripples settle
  and interfere, so one stone leaves a signature that persists.
- **Liquid Time-Constant Networks** (Hasani, 2020): the state is a solution to a
  differential equation, and the time constant is input-dependent. Flows were
  already "flows" in dynamical-systems language; this one changes viscosity
  depending on what falls into it.

The metaphor is not hollow, because the equation bottoms out in two places where
it is literal:

- **Analogue electronics** — this is an RC circuit. A resistor and capacitor is
  a bucket with a hole: voltage is pressure, current is flow, capacitance is
  bucket width. Built in hardware, actual charge moves.
- **A biological neuron** — the leak is a real ion channel, sodium and potassium
  physically crossing a membrane, which has real capacitance and conductance.
  "The input opens the hole" is a real phenomenon: channels whose opening
  depends on voltage or ligand.

On the ESP32 it is 206 floats of arithmetic. Same shape, different substrate.

---

## 4. Network A: the hand-picked one

Eight neurons. Nothing learned — every number chosen by hand, so the same dance
plays out on every boot. This is the architecture on display, not a skill.

**State:** `s[0..7]`, each in [-1, 1], all zero at boot.

**Time constants:** log-spaced from 60 ms to 3 s.

```
tau[i] = 0.06 · (3.0/0.06)^(i/7)
```

Log spacing, not linear, so each neuron is a roughly equal *ratio* away from its
neighbour. That makes them equally spaced on a log axis — which is how frequency
is actually perceived.

**Wiring** (from `handpickedInit`):

| | value | why |
|---|---|---|
| `wIn[i]` | `-0.9` if `i % 3 == 0`, else `1.1 - 0.1·i` | one neuron in three is inhibitory, so the bank splits into two camps rather than moving as one block |
| `wOut[i]` | `+0.35` or `-0.25`, alternating | the read-out is a signed mix, so fast and slow neurons partially cancel instead of summing into mush |
| `wRec[i][i]` | `0.5` | self-recurrence — the memory channel |
| `wRec[i][(i+1) % 8]` | `0.7` | chain forward, so activity travels |
| `wRec[i][(i+3) % 8]` | `-0.45` | inhibitory cross-link, so it cannot simply ring |
| `bias[i]` | `0` | — |

**The liquid part:**

```
tauEff = tau[i] / (1 + 2·|u|)
```

An absolute value, deliberately: the neuron does not care whether the input is
pushing positive or negative, only how hard. So both directions of a swing
shorten the timescale.

**The tick:**

```c
drive = wIn[i]·u + Σ_j wRec[i][j]·s[j]
act   = tanh(drive)
a     = min(0.5, dt / tauEff)
s[i] += a · (act - s[i])
```

Read-out: `out = tanh(2 · Σ wOut[i]·s[i])`.

### What it actually does

Measured with `training/verify_core.cpp` and a companion harness:

- **A held input of ±1 shortens τ by 3×**, uniformly: 60 ms → 20 ms, and 3 s → 1 s. This is the adaptation, visible as plain numbers in the UI.
- **Under a 0.4 Hz tone, the τ=60 ms neuron swings 2.8× wider than the τ=3 s one.** Fast tracks, slow lags.
- **At exactly zero input, nothing moves at all**: `Σ|s| = 0`. Every drive is zero, `tanh(0) = 0`, so the origin is a fixed point. Honest limitation: this network has no spontaneous activity. Hold the input at 50 (its zero) and the display goes quiet.
- At full drive, `Σ|s| = 5.696`.

### Two passes, not one

`handpickedStep` computes every neuron's drive from a single snapshot of `s`, then
writes all eight states together. Updating in place would let neuron 3 read a
neuron 0 that had already advanced — a subtly different, twitchier dynamical
system. See [§10](#10-three-bugs-worth-knowing) for how this was caught.

---

## 5. Network B: the trained one

Same eight neurons, same 20 ms tick, same input. Every number comes out of
gradient descent.

**Two learned networks replace the two hand-written formulas:**

```
f[i]     = sigmoid( b_f[i] + Wx_f[i]·u + Σ_j Wr_f[i][j]·s[j] )     how open the leak is
tauEff[i]= tau_base[i] / (1 + K·f[i])                              the timescale in force
act[i]   = tanh(   b_a[i] + Wx_a[i]·u + Σ_j Wr_a[i][j]·s[j] )      where it is pulled
a        = min(0.5, dt / tauEff[i])
s[i]    += a · (act[i] - s[i])
```

The difference from Network A is not the shape of the equation. It is that `f`
is a **learned function of both the input and the state of all eight neurons**,
rather than a fixed `|u|`. In Network A a neuron's leak depends only on the
stimulus; in Network B it depends on what the network itself is doing. That
state-dependent leak is the LTC equation proper.

**Read-out** — a leaky average of a linear projection:

```
logit[k] = b_o[k] + Σ_i W_o[k][i]·s[i]
y[k]    += (dt/tau_out)·(logit[k] - y[k])
class    = argmax_k y[k]
```

Two details that matter:

- **`tau_out` (0.147 s) smooths the verdict.** The logits are computed from a
  single instant of an oscillating state, so they swing wildly tick to tick. The
  averaging is what turns that into a stable opinion. It is learned, not chosen.
- **`y` is state, not a post-hoc filter.** It is integrated in the same loop as
  `s`, which is what lets training account for it.

**Size:** 206 parameters — 824 bytes of constants — and the running state is 12
floats (48 bytes) plus diagnostics.

---

## 6. What runs on the chip, tick by tick

```
loop()
 ├─ lnnTick()                    ← every iteration
 │   ├─ elapsed = now - last
 │   ├─ if paused: acc = 0; return            (time is frozen)
 │   ├─ acc += min(elapsed, 200 ms)           (no burst after a stall)
 │   └─ while acc >= 20 ms:
 │        acc -= 20 ms
 │        u = driveSignal()                   one shared input
 │        handpickedStep(hp, u)                both networks, every tick
 │        trainedStep(tr, u)
 │        trainedProbs(tr, prob)
 │        steps++
 └─ server.handleClient()        ← HTTP serviced between ticks
```

Points worth knowing:

- **Both networks always run.** The UI toggle only chooses what you are *looking
  at*, so switching is instant and the comparison is genuinely live rather than
  remembered.
- **The input is one shared value.** `driveSignal()` produces `u ∈ [-1, 1]` from
  one of three sources: `auto` (the board's own 0.15 Hz oscillator), `manual`
  (a held level; slider 0-100 maps to -1..1 via `v/50 - 1`), or `sine` at a
  chosen frequency.
- **Phase is accumulated, not read from `millis()`.** `phase += 2π·hz·dt`, wrapped
  with `fmod`. If it read the wall clock instead, pressing *step* would show the
  input jumping between ticks, and pausing would not actually freeze the world.
- **Catch-up is capped at 200 ms.** After a long stall (an OTA write, say) the
  loop must not integrate five seconds of ticks in one burst and rail every
  neuron.
- **Pause is real.** `g_lnnAcc = 0` and return, so no time is banked and no tick
  happens until you ask for one.

Cost: roughly **180 multiply-adds and ~20 transcendentals per tick** for the
trained network (~80 and ~9 for the hand-picked one), 50 times a second. On a
240 MHz core that is noise — which is the point of the whole family.

---

## 7. What the browser shows, and how to read it

The page is one `<PROGMEM>` string served from flash: no filesystem, no build
step, ~17 KB. It polls `/lnn` every 120 ms — fast enough not to alias 50 Hz
dynamics into a slideshow — and `/ui/state` every 500 ms for the LEDs, gauge,
label and board panel.

### Panel 1 — liquid network

- **Engine toggle** (`hand-picked` / `trained`): switches which network the other
  panels describe. Both keep running.
- **Eight bars**: neuron state. Green positive, amber negative, blue for the
  selected neuron. Bar height is `|s|`, growing from the midline.
- **Trace**: grey is the input on a fixed -1..1 axis so its shape is comparable
  across modes; blue is the read-out. For the trained network the blue line is
  the winning class's *confidence* on 0..1 — a different axis, which is why the
  caption changes with the engine.
- **Drive controls**: auto / manual / sine, a level slider, and a frequency
  slider (0.30-3.00 Hz — the trained range).
- **Pause / step 20 ms**: the most useful control on the page. Pause, then step.
  Every bar moves by exactly one multiplication. Nothing else happens in between.

### Panel 2 — what each neuron is doing

A clickable table: `#`, τ base, τ *now*, drive (or leak `f` in trained mode),
pull, state, and Δ this tick. Click any row and the box underneath unpacks its
arithmetic with the live numbers substituted:

```
neuron 0   leak f = 0.522  (learned, from state and input)
tau now  = 0.060 / (1 + 3.57 x 0.522) = 0.021 s
step     = min(0.5, 0.02 / 0.021) = 0.500   (fraction of the gap closed per tick)
pull     = -0.919        state = -0.916        gap = -0.002
delta s  = 0.500 x -0.002 = -0.002
so s     : -0.916  ->  -0.919
```

That box is the whole document compressed into six lines. Nothing in it is
inferred by the page: every number is returned by `/lnn`, computed by the chip.

### Panel 3 — trained classifier

Four bars for the four frequency bands, the winning one highlighted, plus the
package: class index, band, and confidence. Underneath, the accuracy recorded
during training, plotted from `include/train_curve.h` — 50 points, the real run,
served from flash rather than drawn by hand.

### An honest note on the axes

`Δ tick` is tiny when the state is near its target — that is the equation
working, not a bug. If a bar looks frozen, click it and read the gap: `pull` is
already almost equal to `state`, so there is nothing left to close.

---

## 8. Training

`training/ltc.py`, ~2 minutes on a laptop CPU. No GPU, no framework beyond
PyTorch, no `ncps` — the forward pass is written out longhand so it can be
mirrored line-for-line in C++.

### The task

Name which of four log-spaced bands a sine falls into:

| band | range (Hz) | geometric ratio between edges |
|---|---|---|
| 0 | 0.300 - 0.533 | 1.78 |
| 1 | 0.533 - 0.949 | 1.78 |
| 2 | 0.949 - 1.687 | 1.78 |
| 3 | 1.687 - 3.000 | 1.78 |

Deliberately toy. Telling a tone's pitch is not a drone controller; what
transfers is the mechanism, plus the fact that the timescales were *learned*.

Deliberately hard enough to matter: distinguishing 0.3 Hz from 0.53 Hz is a
1.78× ratio, and over a 3 s window that is a handful of cycles. A linear filter
can do it; a random network cannot.

### The samples

Each sample is 150 steps = 3.0 s at 50 Hz, and three things are randomised:

1. **Frequency** — log-uniform across the range.
2. **Phase and amplitude** — random phase, amplitude 0.8-1.0, Gaussian noise σ=0.02. So it cannot cheat on amplitude or on where the tone started.
3. **Starting state** — `s0 ~ U(-1, 1)` per neuron, `y0 ~ N(0, 0.5)`.

That third one is not a detail. It is the difference between a model that works
and one that looks perfect on paper. See [§10](#10-three-bugs-worth-knowing).

Additionally, **half the batch arrives mid-signal**: it starts on a different
frequency and switches, with the label belonging to whatever comes last. Without
this the network is only ever asked about a tone it has heard from the first
sample — but on the board you drag a slider, and it has to change its mind.

### The loss

Cross-entropy on `y` at the final step. Optimiser: Adam, lr 1e-2, batch 96,
5,000 steps, gradient norm clipped to 1.0.

Backpropagation runs *through the integrator* — 150 unrolled steps — which is
the expensive part and the reason the task is kept small. The trainable
parameters include the time constants themselves (`log_tau`), so the optimiser is
choosing the network's sense of time, not just its weights.

### Export

`ltc.py` writes:

| file | contents |
|---|---|
| `include/trained_weights.h` | all 206 floats as `constexpr`, with the measured accuracy in the header comment |
| `include/train_curve.h` | held-out accuracy every 100 steps, for the page to plot |
| `training/reference.txt` | one input trace plus torch's expected output, for the C++ cross-check |

`--export-only` re-exports from the saved checkpoint without retraining, which is
how the C++ side gets iterated on.

---

## 9. What training discovered

### The timescales collapsed

| neuron | hand-picked τ | trained τ_base |
|---|---|---|
| 0 | 0.060 s | 0.060 s |
| 1 | 0.105 s | 0.075 s |
| 2 | 0.183 s | 0.298 s |
| 3 | 0.321 s | 0.318 s |
| 4 | 0.561 s | 0.349 s |
| 5 | 0.981 s | 0.420 s |
| 6 | 1.716 s | 0.635 s |
| 7 | 3.000 s | 0.388 s |
| **spread** | **50×** | **10.6×** |

Both networks were initialised *identically* — the trained one started from the
same log-spaced 60 ms-3 s spread. Gradient descent then compressed it by a factor
of five and parked six of the eight neurons between 300 and 640 ms.

**It threw away the long memory.** The slowest neuron it kept is 635 ms, not 3 s.
For a task whose whole window is 3 seconds, a 3-second integrator is a constant —
useless. Nobody told it that; it was not in the loss function, only in the data.

Note too that the *base* τ is not what the neuron experiences. Because the leak
is open at rest, the timescale actually in force at `u = 0` is shorter:

```
at-rest τ_eff spans 19 ms .. 310 ms   (16.3× spread)
```

### Each neuron became a signed half-wave detector

The `Wx_f` weights — how strongly the input opens that neuron's leak — came out
in near-perfect antisymmetric pairs:

| neuron | `b_f` | `Wx_f` | `f` at u=+1 | `f` at u=-1 | timescale at u=+1 vs u=-1 |
|---|---|---|---|---|---|
| 0 | 0.000 | **0.000** | 0.500 | 0.500 | unchanged |
| 1 | 0.355 | **+2.668** | 0.954 | 0.090 | fast when positive, slow when negative |
| 2 | -0.355 | **-1.600** | 0.124 | 0.776 | mirror of 1 |
| 3 | -0.989 | **+1.474** | 0.619 | 0.079 | — |
| 4 | -0.464 | **-2.818** | 0.036 | 0.913 | mirror of 3 |
| 5 | -0.332 | **+1.454** | 0.754 | 0.144 | — |
| 6 | -0.486 | **-1.631** | 0.107 | 0.759 | mirror of 5 |
| 7 | -2.777 | **-2.253** | 0.006 | 0.372 | mostly shut, opens only on negative swings |

Read the pattern: neurons 1/2, 3/4, 5/6 are **mirror-image pairs**. When the
signal swings positive, one member of the pair speeds up and the other slows
down; on the negative swing it flips. A neuron whose timescale depends on the
*sign* of the input is a half-wave detector of how fast the signal is moving, and
a matched pair of them gives the read-out a signed comparison to work with.

This is my interpretation of the weights, not something observable at runtime —
but it is consistent with the read-out, whose rows are large and alternating
(`W_o` entries up to ±6.3), i.e. difference-of-neurons templates. That is the
classic structure of a frequency discriminator, and it is why frequency becomes
linearly decodable from `s` by a single matrix.

**Neuron 0 was left alone.** Its `b_f` and `Wx_f` moved by less than 1e-6, and
its τ stayed at exactly the initial 0.060 s. Training kept one fast,
input-independent neuron at a fixed 19 ms and specialised the other seven. If you
want to see what "not trained" looks like next to "trained" on the same chip,
open the table, select neuron 0, and toggle the engine — the row barely changes.

### Why the recurrent leak matters

`Wr_f` entries are large — up to 3.7 — so `f` depends on the other neurons as
much as on the input. That is what makes it a liquid *network* rather than eight
independent filters: a neuron's sense of time is modulated by what its
neighbours are doing. It is also what makes the failure in [§10](#10-three-bugs-worth-knowing)
possible, since it introduces genuine multi-stability.

---

## 10. Three bugs worth knowing

All three were found by comparing the chip against a reference, and none would
have been found by looking at the page.

### 1. Asynchronous update (caught by the cross-check)

The first C++ version updated `s[i]` in place inside the loop. Neuron 3 then read
a neuron 0 that had already advanced — a different dynamical system from the
synchronous one Python simulated.

The C++/torch check went from *passing* to `max |C - torch| = 9.19e-01` on 150
steps. The fix is two passes: compute all drives from one snapshot, then move all
states together.

Worth internalising: the per-tick difference is invisible. It compounds.

### 2. The latch (caught only on hardware)

The first trained version scored 98% on held-out windows and was **completely
broken on the board**: class 0 forever, confidence 1.00.

Cause: training sampled windows starting from all-zero state. The board never
resets — it integrates forever — so the network only ever had to decide *once*
per window. It learned a latch. Once the wrong attractor won, every neuron sat
at ±1 with `delta ≈ 0`, and no input could move it, because the recurrent terms
dominated the input term. Symptom on the wire: `s ≈ act` on every neuron.

The host, started cold, looked perfect — which is exactly why the naive test
passed.

Fix: samples start from a **random state**, so the question becomes the honest
one — *given an arbitrary state, will 3 s of this tone reach the right class?*
Plus a deployment check that rolls the network continuously for 52 s per band.

### 3. Sluggish switching (caught by measuring)

Even after the fix, dragging the frequency slider took up to 4 s to relabel. The
network was accurate per-frequency but bad at being *interrupted*, because it had
never been asked to change its mind.

Fix: half the batch arrives mid-signal. Measured over all twelve band-to-band
changes:

| | worst | mean |
|---|---|---|
| before | 1.88 s | 1.19 s |
| after | **0.84 s** | **0.55 s** |

On the board the same matrix went from 4.06 s worst to **1.01 s**.

---

## 11. Verification: three gates, and what each one is for

`training/verify_core.cpp` compiles the *same* `lnn_core.h` the firmware uses —
plain C++, no Arduino dependency — and refuses to pass if any gate fails. It is
cheap to run and it has already caught a real defect.

| Gate | Threshold | Current | What it protects |
|---|---|---|---|
| C++ vs torch, 150 steps | < 1e-4 | **7.6e-06** | the export is faithful; the board computes what was trained |
| argmax agrees with torch | exact | agreed | disagreements, not just numbers |
| bounded under 4× overdrive | stays in [-1,1] | passed | neither network can run away |
| hand-picked τ shrinks with input | < 0.4× | 0.060 → 0.020 s | the claimed adaptation is real |
| training moved the timescales | ≥ 2 neurons | 6 of 8 | something was actually learned |
| switches band | < 2 s | **0.84 s** | bug 3 cannot return |
| continuous 52 s stream | all 4 bands, 3 starts each | passed | bug 2 cannot return |

Then, on the physical board:

| Check | Result |
|---|---|
| 12-point frequency sweep | 12/12, confidence 0.94-1.00 |
| 12 transition pairs, settle time | worst 1.01 s, none stuck |
| Chip agreement with torch (host-equalised) | same class, same confidence |
| Flash / RAM | 55.5% (1,091,168 B) / 17.0% |

The page was verified separately: both script blocks parse as JavaScript, every
element id resolves, and the script was *executed* against real captured `/lnn`
payloads in a DOM stub — which is the only way to catch a typo that a syntax
check sails past.

---

## 12. Honest limits

- **The task is a toy.** Pitch classification, four bands, one signal. It demonstrates a mechanism; it does not fly anything. Nothing here proves a liquid network would beat an alternative on a real control problem, and no baseline was run.
- **8 neurons is very small.** Real LTC models use 20-100 units and multiple layers. At this size the network can only hold a handful of timescales, which is exactly the constraint that produced the 10.6× compression.
- **The time constants are the interesting part, not the accuracy.** 97.5% is not impressive in absolute terms — a simple Goertzel filter or an FFT bin would hit 100% on this task at trivial cost. What is worth looking at is that gradient descent *chose its own timescales* and that the trained behaviour can be read off the network, neuron by neuron.
- **This is an LTC-style model, not the reference `ncps` implementation.** The equation family is the one from Hasani et al. 2020 — a leak whose rate is a learned function of input and recurrent state — written longhand with explicit Euler. It is not `ncps.torch.LTC`, which sub-steps its solver and organises weights differently. The reason for writing it out is that the C++ could then be a line-for-line mirror, which is what makes the 7.6e-06 agreement meaningful.
- **`f` shares a sign convention that makes it a "opening", not a signed term.** In the paper the leak can also be driven negative; here `f ≥ 0` by sigmoid, so a neuron can only ever have its leak opened relative to `tau_base`, never closed. That is a simplification, though `Wx_f` being signed means different inputs open different neurons.
- **The read-out is a leaky average, which is a cheat for oscillatory inputs.** A single instant of an oscillating state is ambiguous; averaging over 147 ms resolves it. Trained as part of the model, so it is accounted for — but a purist would call it a filter bolted onto the classifier.
- **Still unresolved from earlier work:** the onboard LED pin was never found, which is why the demo has virtual LEDs, and why "did the hardware actually move?" is answered by counters rather than by eyes.

---

## 13. Reading list

- Hasani et al., *Liquid Time-constant Networks* (2020) — the model family.
- Maass, Leen, Natschläger, *Real-time computing without stable states* (2002) — liquid state machines, the pond.
- `ncps` (Neural Circuit Policies) — the reference implementation, if you want to compare against a library.
- Lechner et al., *Neural circuit policies enabling auditable autonomy* (2020) — the driving-agent work that made liquid networks famous, and the strongest argument for why 20 neurons is not automatically too few.
