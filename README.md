# esp32

Four PlatformIO projects for one ESP32 dev board, written as a learning
progression: blink it, find the LED, hand it to an agent, then make it sing.

| Project | What it is |
|---|---|
| [`blinky/`](blinky/) | WiFi + ArduinoOTA + a heartbeat. The "hello world", kept because every later project reuses its OTA setup. |
| [`ledhunt/`](ledhunt/) | Sweeps 18 known-safe pins to find which one lights the onboard LED. **Unresolved** — see below. |
| [`agenthands/`](agenthands/) | The real one: a board API, a browser UI, two on-device liquid neural networks, and a stdio MCP server so an agent can drive the hardware. |
| [`voicebox/`](voicebox/) | The ESP32 as an instrument: a Mutable-style 24-model macro oscillator (vendored Plaits DSP), I2S audio out, knob panel over HTTP, and a host WAV renderer. |

Each project has its own README. [`agenthands/README.md`](agenthands/README.md) is
the substantial one — API surface, the training pipeline, and the two
train/deploy bugs that only showed up on hardware.

## The board

| | |
|---|---|
| chip | ESP32-D0WD-V3 rev 3.1, 2 cores @ 240 MHz |
| RAM / flash | 320 KB / 4 MB |
| USB | CP2102 bridge on `/dev/cu.usbserial-0001` — **no native USB**, so no USB HID |
| network | `yaah-esp32.local`, DHCP |
| partitions | `min_spiffs.csv` — two 1.875 MB app slots |

`min_spiffs.csv` is not cosmetic. The stock table has one app slot and no
`otadata` partition, so ArduinoOTA fails at runtime with a confusing error. Two
slots is what makes over-the-air flashing work.

## Build and flash

```bash
cd agenthands
pio run                                  # build (default_envs = esp32dev)
pio run -e esp32dev -t upload            # first flash over USB
```

After that, over the air:

```bash
export OTA_PASSWORD="$(grep OTA_PASSWORD include/secrets.h | cut -d'"' -f2)"
pio run -e esp32dev-ota -t upload
```

`default_envs = esp32dev` matters: a bare `pio run -t upload` across both
environments also fires a futile espota push against a board that has never had
OTA firmware flashed.

## Credentials

Real values live in each project's `include/secrets.h`, which is **gitignored**
and never committed. Copy the template and fill it in:

```bash
cp include/secrets.h.example include/secrets.h
$EDITOR include/secrets.h
```

```c
#define WIFI_SSID     "your-network"   // 2.4 GHz only; the ESP32 has no 5 GHz radio
#define WIFI_PASSWORD "your-password"
#define OTA_PASSWORD  "your-ota-password"
```

`CHANGEME` means *unconfigured*: for `WIFI_SSID` the sketch stays offline and
blinks, and for `OTA_PASSWORD` it means over-the-air updates are
**unauthenticated** — anyone on the LAN can flash the board. Set it.

## Known unfinished thing

`ledhunt/` sweeps pins looking for the onboard LED and nothing was ever observed
to light. Either the LED is on a pin outside the sweep, or it is not wired the
way the schematic suggests. This is left as-is rather than guessed at, which is
why `agenthands` has virtual LEDs in its web UI: they give an agent something
visibly movable that does not depend on an unconfirmed pin.

## Layout notes

- `.pio/` (build output) and `training/.venv/` (~700 MB of torch) are ignored.
- `agenthands/include/` mixes hand-written headers with generated ones:
  `trained_weights.h` and `train_curve.h` come out of
  `agenthands/training/ltc.py` (as does `training/reference.txt`), and each
  generated file says so at the top. Re-run the trainer rather than editing
  them.
