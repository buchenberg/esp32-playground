"""Train a small liquid time-constant (LTC) network and export it for the ESP32.

The forward pass below is a line-by-line mirror of include/lnn_core.h, so the
weights mean the same thing on the board as they did during training.  Nothing
is quantised: the ESP32 runs float32, the same as torch.

DEPLOYMENT
----------
The board never resets the network: it integrates at 50 Hz forever, so each
"sample" starts from whatever state the previous one left behind.  Training only
from rest therefore teaches a network that can classify a window but not a
stream.  The first version did exactly that: it learned a latch, locked into
whatever attractor won at boot, and never recovered.  Samples here start from a
random state, and main() also rolls the network continuously for 52 s per band
to check it agrees, because that is the condition it actually runs in.

The task is deliberately toy-sized so training finishes in under a minute on a
laptop CPU: given a sine wave, name which of four log-spaced frequency bands it
belongs to.  A hand-written network cannot do this; a trained one has to
discover timescales that resonate with each band, which is exactly what a
liquid network is for.

    python ltc.py            # train, export include/trained_weights.h
    python ltc.py --report   # train, export, and print the sweep table
"""

from __future__ import annotations

import argparse
import json
import math
import pathlib

import torch

DT = 0.02          # 20 ms integration step, matches kDt in lnn_core.h
T_STEPS = 150      # 3.0 s window = 150 steps at 50 Hz
N_NEURONS = 8

F_LO, F_HI = 0.30, 3.00      # trained frequency range, Hz
N_CLASSES = 4
EDGES = [F_LO * (F_HI / F_LO) ** (k / N_CLASSES) for k in range(N_CLASSES)] + [F_HI]

HERE = pathlib.Path(__file__).resolve().parent
OUT_HEADER = HERE.parent / "include" / "trained_weights.h"
OUT_REF = HERE / "reference.txt"
OUT_CURVE = HERE.parent / "include" / "train_curve.h"


def band_of(f: float) -> int:
    """Map a frequency in Hz to its class index."""
    for k in range(N_CLASSES):
        if f < EDGES[k + 1]:
            return k
    return N_CLASSES - 1


class LTC(torch.nn.Module):
    """A liquid time-constant layer.

        f_i        = sigmoid(b_f + Wx_f u + Wr_f s)     how open the leak is
        tau_eff_i  = tau_i / (1 + K f_i)                ... learned, so the
                                                        timescale tracks input
        act_i      = tanh(b_a + Wx_a u + Wr_a s)        where the neuron is pulled
        s_i       += min(0.5, dt/tau_eff_i) (act_i - s_i)
        logit_k    = b_o + Wo s
        y_k       += (dt/tau_out)(logit_k - y_k)        averaged read-out
        class      = argmax y

    tau_i and K are learned, which is the whole point: the network chooses its
    own timescales instead of being handed them.  Initialised to the same
    log-spaced 60 ms .. 3 s the hand-written network uses, so the comparison in
    the UI starts from a level field.
    """

    def __init__(self, n: int = N_NEURONS, n_out: int = N_CLASSES) -> None:
        super().__init__()
        lo, hi = math.log(0.06), math.log(3.0)
        init_tau = torch.tensor([math.exp(lo + (hi - lo) * i / (n - 1)) for i in range(n)])
        self.log_tau = torch.nn.Parameter(init_tau.log())
        self.log_leak_gain = torch.nn.Parameter(torch.tensor(2.0))   # softplus -> K
        self.b_f = torch.nn.Parameter(torch.zeros(n))
        self.wx_f = torch.nn.Parameter(torch.zeros(n))
        self.wr_f = torch.nn.Parameter(torch.randn(n, n) * 0.1)
        self.b_a = torch.nn.Parameter(torch.zeros(n))
        self.wx_a = torch.nn.Parameter(torch.ones(n))
        self.wr_a = torch.nn.Parameter(torch.randn(n, n) * 0.1)
        self.b_o = torch.nn.Parameter(torch.zeros(n_out))
        self.w_o = torch.nn.Parameter(torch.randn(n_out, n) * 0.1)
        self.log_tau_out = torch.nn.Parameter(torch.tensor(math.log(0.4)))

    # derived constants, kept as attributes so export and forward agree
    @property
    def tau_base(self) -> torch.Tensor:
        return self.log_tau.exp()

    @property
    def leak_gain(self) -> torch.Tensor:
        return torch.nn.functional.softplus(self.log_leak_gain)

    @property
    def tau_out(self) -> torch.Tensor:
        return self.log_tau_out.exp()

    def forward(self, u, s0=None, y0=None):
        """u: (batch, steps).  Returns (y final, full y trace).

        s0/y0 let a training sample start from an arbitrary state.  That matters
        more than it looks: the board runs continuously, so the network never
        gets the clean "everything at zero" start that a naive training loop
        provides.  Training only from rest taught it a latch that could not
        recover from a wrong basin -- see DEPLOYMENT below.
        """
        batch, steps = u.shape
        n = self.w_o.shape[1]
        s = torch.zeros(batch, n, dtype=u.dtype) if s0 is None else s0
        y = torch.zeros(batch, self.w_o.shape[0], dtype=u.dtype) if y0 is None else y0
        trace = []
        tau_base = self.tau_base
        gain = self.leak_gain
        a_out = DT / self.tau_out
        for t in range(steps):
            ut = u[:, t].unsqueeze(1)                       # (batch,1)
            f = torch.sigmoid(self.b_f + self.wx_f * ut + s @ self.wr_f.T)
            tau_eff = tau_base / (1.0 + gain * f)
            a = torch.clamp(DT / tau_eff, max=0.5)          # the C stability guard
            act = torch.tanh(self.b_a + self.wx_a * ut + s @ self.wr_a.T)
            s = s + a * (act - s)
            s = torch.clamp(s, -1.0, 1.0)
            y = y + a_out * ((self.b_o + s @ self.w_o.T) - y)
            trace.append(y)
        return y, torch.stack(trace)


def make_batch(n: int, steps: int, generator: torch.Generator, f_range=(F_LO, F_HI),
               transitions: bool = True):
    """Random sines plus a random starting state.

    Log-uniform frequency, random phase, mild amplitude jitter, and -- the part
    that makes it survive deployment -- a state drawn from a wide distribution
    rather than zeros.  A continuous board gives the network whatever state it
    already had, so the only honest question to train for is "given an arbitrary
    state, will 3 s of this tone end up in the right class".
    """
    lo, hi = math.log(f_range[0]), math.log(f_range[1])
    f = torch.exp(lo + (hi - lo) * torch.rand(n, generator=generator))
    phase = torch.rand(n, generator=generator) * 2 * math.pi
    amp = 0.8 + 0.2 * torch.rand(n, generator=generator)
    t = torch.arange(steps, dtype=torch.float32) * DT
    u = amp[:, None] * torch.sin(2 * math.pi * f[:, None] * t[None, :] + phase[:, None])
    u = u + torch.randn(u.shape, generator=generator) * 0.02
    s0 = (torch.rand(n, N_NEURONS, generator=generator) - 0.5) * 2.0
    y0 = torch.randn(n, N_CLASSES, generator=generator) * 0.5

    # Half the batch arrives mid-signal: it starts on some other frequency and
    # switches, with the label belonging to whatever comes last.  Without this
    # the network is only ever asked to classify a tone it has heard from the
    # first sample -- on the board you slide the frequency and it must change
    # its mind, which is a different and harder question.
    if transitions:
        f_prev = torch.exp(lo + (hi - lo) * torch.rand(n, generator=generator))
        phase2 = torch.rand(n, generator=generator) * 2 * math.pi
        dwell = 1.0 + 1.5 * torch.rand(n, generator=generator)  # seconds at f
        switch_at = steps * DT - dwell
        use_prev = (t[None, :] < switch_at[:, None]) & (switch_at[:, None] > 0)
        before = amp[:, None] * torch.sin(
            2 * math.pi * f_prev[:, None] * t[None, :] + phase2[:, None])
        u = torch.where(use_prev, before, u)

    return u, f, s0, y0


def accuracy(model: LTC, n: int = 512, seed: int = 1234) -> tuple[float, float]:
    """Held-out accuracy and the mean settling time in steps."""
    gen = torch.Generator().manual_seed(seed)
    u, f, s0, y0 = make_batch(n, T_STEPS, gen, transitions=False)
    labels = torch.tensor([band_of(x) for x in f.tolist()])
    with torch.no_grad():
        y, trace = model(u, s0, y0)
        guess = y.argmax(dim=1)
        acc = (guess == labels).float().mean().item()
        settled = []
        for b in range(n):
            hit = (trace[:, b].argmax(dim=1) == labels[b]).nonzero()
            settled.append(int(hit[0]) + 1 if len(hit) else T_STEPS)
    return acc, sum(settled) / len(settled)


def export(model: LTC, meta: dict) -> float:
    """Write the header the firmware includes.  Returns the read-out tau."""
    with torch.no_grad():
        tau_base = model.tau_base.tolist()
        gain = float(model.leak_gain)
        b_f, wx_f = model.b_f.tolist(), model.wx_f.tolist()
        wr_f = model.wr_f.tolist()
        b_a, wx_a = model.b_a.tolist(), model.wx_a.tolist()
        wr_a = model.wr_a.tolist()
        b_o, w_o = model.b_o.tolist(), model.w_o.tolist()
        tau_out = float(model.tau_out)

    # metrics.json (the export-only path) and the in-memory dict use different
    # key names; normalise once here rather than at every use.
    steps_n = meta.get("epochs", meta.get("steps", 0))
    settle_s = meta.get("settle_s")
    if settle_s is None:
        settle_s = meta.get("settle_steps", 0.0) * DT

    body = [
        "// Generated by training/ltc.py -- do not edit by hand.",
        "//",
        "// Trained weights for the 8-neuron liquid time-constant layer in",
        "// lnn_core.h.  Task: classify a sine into one of four log-spaced",
        "// frequency bands.  Nothing here is hand-picked; these numbers came",
        "// out of gradient descent.",
        "//",
        f"// held-out accuracy {meta['val_acc'] * 100:.1f}%"
        f"  |  mean settling {settle_s:.2f} s"
        f"  |  {steps_n} Adam steps",
        "// bands (Hz): " + ", ".join(f"{EDGES[k]:.2f}-{EDGES[k + 1]:.2f}" for k in range(N_CLASSES)),
        "",
        "#pragma once",
        "",
        "namespace lnn {",
        "// kNeurons and kClasses are defined by lnn_core.h before including this.",
        "",
        f"constexpr float kTauBase[kNeurons] = {{"
        + ", ".join(f"{v:.6f}f" for v in tau_base) + "};",
        f"constexpr float kLeakGain = {gain:.6f}f;  // K: how far input may shorten tau",
        f"constexpr float kTauOut = {tau_out:.6f}f;  // read-out averaging window",
        "",
        "constexpr float kBf[kNeurons] = {" + ", ".join(f"{v:.6f}f" for v in b_f) + "};",
        "constexpr float kWxf[kNeurons] = {" + ", ".join(f"{v:.6f}f" for v in wx_f) + "};",
        "constexpr float kWa[kNeurons] = {" + ", ".join(f"{v:.6f}f" for v in b_a) + "};",
        "constexpr float kWxa[kNeurons] = {" + ", ".join(f"{v:.6f}f" for v in wx_a) + "};",
        "",
    ]
    body.append("// row i = neuron i's received weights")
    body.append("constexpr float kWrf[kNeurons][kNeurons] = {")
    for row in wr_f:
        body.append("    {" + ", ".join(f"{v:.6f}f" for v in row) + "},")
    body.append("};")
    body.append("constexpr float kWra[kNeurons][kNeurons] = {")
    for row in wr_a:
        body.append("    {" + ", ".join(f"{v:.6f}f" for v in row) + "},")
    body.append("};")
    body.append("")
    body.append(f"constexpr float kBo[{N_CLASSES}] = {{"
                + ", ".join(f"{v:.6f}f" for v in b_o) + "};")
    body.append(f"constexpr float kWo[{N_CLASSES}][kNeurons] = {{")
    for row in w_o:
        body.append("    {" + ", ".join(f"{v:.6f}f" for v in row) + "},")
    body.append("};")
    body.append("")
    body.append("}  // namespace lnn")
    OUT_HEADER.write_text("\n".join(body) + "\n")
    return tau_out


def deployment_check(model: LTC, seconds: float = 52.0):
    """Roll continuously at each band centre -- precisely what the board does.

    A model can score 100% on 3 s windows from rest and still be useless here,
    because on the board there is no reset.  Failing this check means the
    network settled into an attractor it cannot leave.
    """
    results = []
    steps = int(seconds / DT)
    with torch.no_grad():
        for k in range(N_CLASSES):
            f = (EDGES[k] * EDGES[k + 1]) ** 0.5  # geometric centre of the band
            t = torch.arange(steps, dtype=torch.float32) * DT
            u = torch.sin(2 * math.pi * f * t)[None, :]
            y, _ = model(u)
            guess = int(y.argmax(dim=1)[0])
            results.append((f, guess, guess == band_of(f)))
    return results


def write_reference(model: LTC, f_hz: float = 0.9) -> dict:
    """A fixed input trace + expected output, for the host cross-check.

    Plain text, because training/verify_core.cpp has to read it without a JSON
    library: an `expected` line, a `steps` line, then one input sample per line.
    """
    steps = T_STEPS
    t = torch.arange(steps, dtype=torch.float32) * DT
    u = torch.sin(2 * math.pi * f_hz * t)[None, :]
    with torch.no_grad():
        y, _ = model(u)
    ys = [float(v) for v in y[0].tolist()]
    lines = [f"# sine at {f_hz} Hz, {steps} steps of {DT} s",
             "expected " + " ".join(f"{v:.9f}" for v in ys),
             f"steps {steps}"]
    lines += [f"{v:.9f}" for v in u[0].tolist()]
    OUT_REF.write_text("\n".join(lines) + "\n")
    return {"hz": f_hz, "y": ys}


def write_curve(meta: dict) -> None:
    """Emit the held-out accuracy per checkpoint, so the page can plot it.

    This is the only evidence that anything was learned: the numbers the page
    draws are the ones measured during training, not a number typed in by hand.
    """
    curve = meta.get("curve") or []
    steps = [int(c[0]) for c in curve]
    accs = [float(c[1]) for c in curve]
    if not steps:
        steps, accs = [0], [float(meta.get("val_acc", 0.0))]
    body = [
        "// Generated by training/ltc.py -- do not edit by hand.",
        "//",
        "// Held-out accuracy recorded every 100 Adam steps.  The page plots",
        "// this so the training run is visible, not just its result.",
        "#pragma once",
        "",
        "namespace lnn {",
        f"constexpr int kCurveSteps[] = {{{', '.join(str(v) for v in steps)}}};",
        "constexpr float kCurveAcc[] = {"
        + ", ".join(f"{v:.4f}f" for v in accs) + "};",
        f"constexpr int kCurveCount = {len(steps)};",
        f"constexpr int kTrainSteps = {int(meta.get('steps', steps[-1]))};",
        f"constexpr float kFinalAcc = {float(meta.get('val_acc', 0.0)):.4f}f;",
        f"constexpr float kSettleS = {float(meta.get('settle_s', 0.0)):.4f}f;",
        "}  // namespace lnn",
    ]
    OUT_CURVE.write_text("\n".join(body) + "\n")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--steps", type=int, default=1500)
    ap.add_argument("--batch", type=int, default=64)
    ap.add_argument("--lr", type=float, default=1e-2)
    ap.add_argument("--report", action="store_true")
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--export-only", action="store_true",
                    help="re-export the last checkpoint without retraining")
    args = ap.parse_args()

    if args.export_only:
        meta = json.loads((HERE / "metrics.json").read_text())
        model = LTC()
        model.load_state_dict(torch.load(HERE / "model.pt"))
        tau_out = export(model, meta)
        write_reference(model)
        write_curve(meta)
        print(f"re-exported at {meta['val_acc'] * 100:.1f}% accuracy,"
              f" read-out tau {tau_out:.3f}s")
        return

    torch.manual_seed(args.seed)
    gen = torch.Generator().manual_seed(args.seed)
    model = LTC()
    opt = torch.optim.Adam(model.parameters(), lr=args.lr)
    curve: list[tuple[int, float]] = []
    best = 0.0

    for step in range(1, args.steps + 1):
        u, f, s0, y0 = make_batch(args.batch, T_STEPS, gen)
        labels = torch.tensor([band_of(x) for x in f.tolist()])
        y, _ = model(u, s0, y0)
        loss = torch.nn.functional.cross_entropy(y, labels)
        opt.zero_grad()
        loss.backward()
        torch.nn.utils.clip_grad_norm_(model.parameters(), 1.0)
        opt.step()
        if step % 100 == 0:
            acc, settle = accuracy(model)
            best = max(best, acc)
            curve.append((step, acc))
            print(f"step {step:5d}  loss {loss.item():.4f}  val {acc * 100:5.1f}%"
                  f"  settle {settle * DT:.2f}s")
            if acc >= 0.995:
                print(f"converged at step {step}")
                break

    val_acc, settle = accuracy(model, n=1024)
    meta = {"val_acc": val_acc, "settle_steps": settle, "epochs": step,
            "best_acc": best, "curve": curve}
    tau_out = export(model, meta)
    ref = write_reference(model)

    print("\nlearned timescales")
    with torch.no_grad():
        for i in range(N_NEURONS):
            print(f"  n{i}  tau_base {model.tau_base[i].item():6.3f}s"
                  f"   fastest {model.tau_base[i].item() / (1 + model.leak_gain.item()):6.3f}s")
    print(f"  leak gain K = {model.leak_gain.item():.2f}")
    print(f"  read-out tau = {tau_out:.3f}s")
    print(f"\nheld-out accuracy {val_acc * 100:.1f}% over 1024 samples (random start states)")
    print("deployment check -- 52 s continuous, no reset:")
    deploy_ok = True
    for f, guess, ok in deployment_check(model):
        deploy_ok &= ok
        print(f"  {f:5.2f} Hz  band {band_of(f)}  ->  cls {guess}  {'ok' if ok else 'FAIL'}")
    print("  all bands recover" if deploy_ok else "  LATCHED: retrain before exporting")
    print(f"wrote {OUT_HEADER.relative_to(HERE.parent)} and {OUT_REF.relative_to(HERE.parent)}")

    if args.report:
        print("\nfrequency sweep (class scores, rounded)")
        print("   Hz    band  " + "  ".join(f"y{k}" for k in range(N_CLASSES)))
        with torch.no_grad():
            for f_hz in [0.30, 0.40, 0.53, 0.65, 0.95, 1.20, 1.69, 2.10, 3.00]:
                t = torch.arange(T_STEPS, dtype=torch.float32) * DT
                u = torch.sin(2 * math.pi * f_hz * t)[None, :]
                yy, _ = model(u)
                probs = yy.softmax(dim=1)[0].tolist()
                print(f" {f_hz:5.2f}   {band_of(f_hz):4d}  "
                      + "  ".join(f"{p:5.2f}" for p in probs))

    (HERE / "metrics.json").write_text(json.dumps(
        {"val_acc": val_acc, "settle_s": settle * DT, "steps": step,
         "leak_gain": float(model.leak_gain.detach()), "tau_out": tau_out,
         "tau_base": model.tau_base.detach().tolist(), "curve": curve,
         "edges": EDGES, "best_acc": best}, indent=1))
    torch.save(model.state_dict(), HERE / "model.pt")
    write_curve(json.loads((HERE / "metrics.json").read_text()))


if __name__ == "__main__":
    main()
