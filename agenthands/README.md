# agent hands

The ESP32 as a physical actuator an MCP client can drive. Board firmware exposes
a tiny HTTP API; a stdlib-only Go shim turns it into MCP tools over stdio.

```
yaah  --stdio JSON-RPC-->  esp32mcp  --HTTP-->  ESP32:80
```

## Build and flash

```bash
pio run -t upload                                   # USB
export OTA_PASSWORD='<from secrets.h>'              # WiFi, after first USB flash
pio run -e esp32dev-ota -t upload
```

`include/secrets.h` is shared with `../blinky` and is gitignored.

## Run it on the laptop (no board)

`native/` compiles `src/main.cpp` unmodified against small stand-ins for the
Arduino-ESP32 API, so the web UI, the HTTP API and both liquid networks run as
an ordinary Linux/macOS process:

```bash
make -C native run                  # needs only a C++17 compiler
# then open http://127.0.0.1:2020/
```

The Makefile regenerates `src/web_html.h` from `web/` the same way
`platformio.ini` does, so the sim serves the identical page.

Real: every route, the embedded page, the 50 Hz tick, the trained weights.
Simulated: WiFi (always "connected"; `/status` reports the chip as `host-sim`),
GPIO (levels are kept in memory and echoed on stdout, which is the only way to
"see" a blink), `/scan` (always empty) and OTA (does nothing).

`AGENTHANDS_PORT` changes the port and `AGENTHANDS_BIND` the interface. The
default binds to loopback only, because the API has no authentication.

To drive it from an agent, give the MCP shim that address instead of the
board's mDNS name: run it with `ESP32_BASE_URL=http://127.0.0.1:2020`.

## Board API

| Endpoint | Purpose |
|---|---|
| `GET /` | the web UI (embedded in flash, no filesystem) |
| `GET /status` | chip, cores, heap, uptime, slot, IP, RSSI, `pulses`, `safe_pins` |
| `GET /blink?count=3&ms=120&pin=2` | pulse a pin; count 1-20, ms 20-1000 |
| `GET /gpio?pin=5&value=1` | drive one allowlisted pin and hold it |
| `GET /scan` | nearby WiFi networks (SSID, RSSI, channel) |
| `GET /ui/state` | `{leds:[8], gauge, label, pins, telemetry}` |
| `GET /ui/led?id=0&value=1` | virtual LED; `value` = `1`, `0`, or `toggle` |
| `GET /ui/gauge?value=42` | 0-100, clamped |
| `GET /ui/label?text=...` | free text, capped at 120 chars |

The liquid-network endpoints are listed under [Liquid networks](#liquid-networks-on-device).

Writes are allowlist-checked on the board: `2,4,5,13,14,15,16,17,18,19,21,22,23,25,26,27,32,33`.
Strapping pins, the SPI flash pins (6-11), and input-only pins (34-39) return
HTTP 400, so a stray tool call cannot brick the boot.

## Web UI

Open `http://yaah-esp32.local/` (or the IP the board prints). One self-contained
page, served from flash with no filesystem.

The source lives in `web/` as plain, separately editable files — `index.html`,
`style.css`, `base.js` (LEDs, gauge, label, board panel) and `lnn.js` (both
liquid-network panels). `tools/embed_web.py` inlines the stylesheet and scripts
into the markup and regenerates `src/web_html.h` (gitignored); both builds run
it first, so the served page is the same from the board and the host sim.
`web/index.html` also opens directly in a browser while iterating on the UI.

- **8 virtual LEDs** — click to toggle, or let the agent drive them over MCP
- **gauge** — 0-100, for levels and percentages
- **label** — free text, rendered with `textContent` so agent-supplied HTML shows
  as literal text rather than markup
- **board panel** — link, IP, RSSI, heap, uptime, OTA slot, pulse count, and the
  last level written to each physical pin

The page polls `/ui/state` every 500 ms, so it also works with the tab left open
while the agent acts.

These virtual elements exist because this board's onboard LED pin is
unconfirmed: they give the agent something visibly movable with no hardware.

## Liquid networks (on-device)

Two 8-neuron liquid time-constant networks run in the firmware at 50 Hz, side by
side, on the same input. The page plots both and can stop time to inspect them.

```
tau_eff_i = tau_i / (1 + K f_i)          f_i = learned leak opening
s_i      += min(0.5, dt/tau_eff_i) * (act_i - s_i)
```

The defining property is that a neuron's time constant is a function of its
input and its neighbours, so the network's sense of time is set by the data
rather than by a fixed clock. Both networks share `include/lnn_core.h`, which is
plain C++ with no Arduino dependency — that is what lets the same code be
compiled and checked on a laptop (see [Training](#training)).

| | hand-picked | trained |
|---|---|---|
| weights | written by hand | came out of gradient descent |
| leak | `tau/(1 + 2\|u\|)`, a formula | `tau/(1 + K f)`, `f` a learned net |
| read-out | one tanh | 4-way softmax over frequency bands |
| can it do a task? | no | yes: 97.5% on held-out tones |

Both integrate every 20 ms tick regardless of which one you are looking at, so
switching is instant and the comparison is live.

### The hand-picked network

Fixed weights, wired as a chain with an inhibitory cross-link, τ log-spaced
**60 ms → 3 s**. Nothing is learned: this is the architecture on display, not a
skill. Measured with `training/verify_core.cpp`:

- a held input of ±1 shortens τ by 3× across the board (60 ms → 20 ms,
  3 s → 1 s) — the adaptation, visible as numbers
- under a 0.4 Hz tone the τ=60 ms neuron swings **2.8×** wider than the τ=3 s one
- at rest nothing moves: `Σ|s| = 0`

### The trained network

Trained in `training/ltc.py` to name which of four log-spaced bands a tone falls
into (0.30-0.53, 0.53-0.95, 0.95-1.69, 1.69-3.00 Hz). See [Training](#training).

What training did to the timescales, which is the point of a liquid network:

```
        hand-picked   trained
  n0       0.060 s    0.060 s
  n4       0.561 s    0.349 s
  n7       3.000 s    0.388 s
  spread   50x        10.6x
```

Training **compressed the spread from 50× to 10.6×** and clustered six of the
eight neurons between 300 and 640 ms. Given a 3 s window it discarded the
timescales it did not need, keeping the ones that discriminate between 0.3 and
3 Hz. Nobody told it to do that; gradient descent decided. The slowest neuron it
kept is 640 ms, not 3 s — the long memory was dead weight for this task.

### Driving it

| Endpoint | Purpose |
|---|---|
| `GET /lnn` | both networks, internals included (see below) |
| `GET /lnn/training` | held-out accuracy, curve, settle time, band edges |
| `GET /ui/stimulus?mode=auto` | the board's own 0.15 Hz oscillator |
| `GET /ui/stimulus?value=0..100` | held level; 50 is zero, ends are ±1 |
| `GET /ui/stimulus?mode=sine&hz=0.8` | continuous tone, 0.05-10 Hz |
| `GET /ui/lnn/pause?on=1` | freeze integration |
| `GET /ui/lnn/step` | advance exactly one 20 ms tick |
| `GET /ui/lnn/engine?name=trained` | pick the network the page inspects |

`/lnn` returns, per network, everything a step computed: `tau` (base), `tauEff`
(in force this tick), `act` (the pull), `s` (state) and `delta` (this tick's
move), plus `f` for the trained net and `prob`/`cls` for its verdict. The page
turns those into a table you can click, and an unpacked equation:

```
neuron 0   leak f = 0.522  (learned, from state and input)
tau now  = 0.060 / (1 + 3.57 x 0.522) = 0.021 s
step     = min(0.5, 0.02 / 0.021) = 0.500   (fraction of the gap closed per tick)
pull     = -0.919        state = -0.916        gap = -0.002
delta s  = 0.500 x -0.002 = -0.002
so s     : -0.916  ->  -0.919
```

## Training

```bash
cd training
uv venv --python 3.12 .venv && uv pip install torch numpy
./.venv/bin/python ltc.py --steps 4000 --batch 96      # ~2 min, writes the headers
c++ -std=c++17 -O2 -I../include verify_core.cpp -o verify_core && ./verify_core
```

`ltc.py` writes three generated files into `include/`: `trained_weights.h`,
`train_curve.h`, and `training/reference.txt` (an input trace plus torch's
expected output).

`verify_core.cpp` compiles the *same* `lnn_core.h` the firmware uses and checks
it against that reference — the trained forward pass agrees with torch to
**7.6e-06** over 150 steps. It also enforces the two conditions that hardware
taught us to care about (below and [Switching](#switching-cost)). Do not flash
weights that fail it.

### The bug worth remembering

The first trained version scored 98% on held-out windows and was completely
broken on hardware: it reported class 0 forever, at confidence 1.00.

The cause was a train/deploy mismatch. Training sampled 3 s windows starting from
all-zero state. The board never resets — it integrates forever — so the network
only ever had to decide once per window, and it learned a *latch*: once the wrong
attractor won, every neuron sat at ±1 with `delta ≈ 0` and no input could move
it. The giveaway was `s ≈ act` on the board while the host, started cold, looked
perfect.

The fix is in `make_batch`: samples now start from a random state, so the
question being trained is the honest one — "given an arbitrary state, will 3 s of
this tone reach the right class?" `deployment_check()` and the last check in
`verify_core.cpp` then roll the network continuously for 52 s at each band to
prove it recovers.

### Switching cost

`make_batch` also hands the network samples that arrive **mid-signal**: it starts
on one frequency and switches to another, with the label belonging to whatever
comes last. Without that, it is only ever asked about a tone it heard from the
first sample, and dragging the slider is a different, harder question.

That mattered. Measured over all twelve band-to-band changes:

| | worst | mean |
|---|---|---|
| trained without transitions | 1.88 s | 1.19 s |
| trained with transitions | **0.84 s** | **0.55 s** |

On the board the same matrix went from a 4.06 s worst case to **1.01 s**, and a
twelve-point frequency sweep is 12/12 correct at 0.94-1.00 confidence.

## MCP tools

`esp32_status`, `esp32_blink`, `esp32_gpio_set`, `esp32_wifi_scan`,
`esp32_ui_state`, `esp32_ui_led`, `esp32_ui_gauge`, `esp32_ui_label`,
`esp32_lnn_state`, `esp32_lnn_stimulus`.

`esp32_lnn_state` returns both networks, including `tr.prob` / `tr.cls` — so the
agent can be asked "what does the trained network think this signal is" and
answer from numbers the board computed.

`esp32_lnn_stimulus` takes `mode` (`auto` | `manual` | `sine`), `value` (0-100),
and `hz`. A held level and a swept tone are refused together, since sending both
used to silently resolve to `manual`.

## Register with yaah

```bash
cd mcp && go build -o esp32mcp .
yaah mcp add esp32 -- "$PWD/esp32mcp"
yaah mcp list
```

Or by hand in `~/.yaah/config.yaml`:

```yaml
mcp_servers:
  esp32:
    command: /Users/greg/Code/esp32/agenthands/mcp/esp32mcp
    transport: stdio
```

The shim is stdlib-only and speaks newline-delimited JSON-RPC; yaah's client
auto-detects that framing.

## Environment

| Variable | Default | Meaning |
|---|---|---|
| `ESP32_BASE_URL` | `http://yaah-esp32.local` | Board base URL. Override when DHCP moves it or you skip mDNS. |
| `ESP32MCP_DEBUG` | unset | `1` traces the protocol on stderr; stdout stays clean JSON-RPC. |

## Why IPv4 is forced

The board's mDNS record carries both an A record and a link-local IPv6 address.
Both curl and Go prefer the IPv6 one and the connection fails, while IPv4 works:

```
curl      http://yaah-esp32.local/status   -> 000   (dials IPv6, fails)
curl -4   http://yaah-esp32.local/status   -> 200
```

So the shim's dialer pins `tcp4`. If a tool ever returns a dial timeout while
`ping` succeeds, that preference is the reason.

## Verifying without seeing the LED

The onboard LED pin is unconfirmed on this board, so a blink cannot always be
observed. `pulses` in `/status` increments for every completed pulse, and the
`/blink` reply is sent only after the pulses finish — so a successful tool
result proves the hardware actually moved, not just that a request was accepted.
