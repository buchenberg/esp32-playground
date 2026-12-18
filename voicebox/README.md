# voicebox

The ESP32 as an instrument: a Mutable-style macro oscillator — 24 engine
models, wavetables, FM, granular, speech, physical modelling, drums —
driven over HTTP by a browser, an agent, or plain `curl`.

The DSP is Émilie Gillet's Plaits engine code, vendored unmodified (MIT,
see `src/vendor/README.md` for provenance and the trademark note that
explains why this is called "voicebox"). The firmware around it is the
same architecture as `../agenthands`: an embedded web UI, a small JSON
API, OTA, and a host build that compiles the portable core on a laptop.

```
web/  --tools/embed_web.py-->  src/web_html.h
                                 |
agent / browser --HTTP-->  src/main.cpp  (WiFi, I2S, OTA: core 0)
                                 |
                      src/voice_engine.*  (portable core: core 1)
                                 |
                      src/vendor/  (plaits + stmlib, pristine)
```

## Hardware

Audio goes out over I2S to an external DAC — the ESP32-D0WD has no usable
onboard audio. A PCM5102A module (~$2) wires up as:

| DAC pin | ESP32 | | DAC pin | ESP32 |
|---|---|---|---|---|
| BCK | GPIO 25 | | VIN | 3V3 |
| LRCK | GPIO 26 | | GND | GND |
| DIN | GPIO 27 | | H1L0 / x overs | solder for 3.3 V, no filter |

The voice's main out and aux out feed a gated, filtered post-voice chain
(envelope, state-variable filter, delay, chorus, reverb — see below), and
the stereo mix goes to both I2S and the browser tap. No DAC? Click
**listen** on the page — the board also streams the same PCM over a
WebSocket (`ws://<ip>:81/ws`), and the browser plays it. Or render WAVs with
`host/` for any engine.

## MIDI

A USB keyboard on the Mac plays voicebox through `tools/midi_relay.py`:

```bash
uv run --with mido --with python-rtmidi tools/midi_relay.py --host voicebox-esp32.local
```

The relay sends note events as 3-byte binary WebSocket frames to the same
:81 endpoint (`TEXT "midi"` registers a notes-only client, so no audio is
pushed at it). Last-note priority, legato fallback on release; the engine
is one voice. In-browser Web MIDI also works where the browser allows it
(it demands a secure context, which `http://<ip>` is not) — the page's
**midi bridge** button lights up when available.

## Build, test, flash

```bash
make -C host sweep        # all 24 engines must render sound (no hardware)
make -C host render       # writes host/build/wavetable.wav
./host/build/voicebox-render --engine 8 --gate --set rev_mix=0.4 --out g.wav
                          # --gate: note-on at 25%, off at 75% (ADSR demo)
                          # --set name=value: any Params member
pio run                   # firmware for the board
pio run -e esp32dev-ota -t upload    # over the air (OTA_PASSWORD in env)
python3 tools/stream_check.py <ip>   # WS stream: holds a note, checks rate+audio
```

`host/` exists for the same reason as `../agenthands/native/`: it proves the
portable core compiles and renders correctly before WiFi, I2S or FreeRTOS
get involved, and `make sweep` is the gate after any vendor update.

## API (all GET, JSON)

| Endpoint | Purpose |
|---|---|
| `/` | the page (embedded in flash, no filesystem) |
| `/voice/state` | current params, engine name, output level |
| `/voice/params?engine=13&note=60&timbre=0.8` | set any subset; clamped |
| `/voice/trigger` | fire a ~60 ms gated pluck |
| `/voice/engines` | the 24 engine names |
| `/scope` | decimated min/max history (~380 ms) for the scope canvas |
| `/status` | chip, heap, uptime, slot, IP, RSSI |

Knob ranges: `engine` 0-23, `note` 0-96 (MIDI, fractional ok), the
voice knobs 0-1. The post-voice chain knobs are physical units —
seconds and Hz — and clamp to: `attack`/`env_decay` 0.001-4 s,
`env_sustain` 0-1, `env_release` 0.001-8 s, `cutoff` 20-16000 Hz,
`resonance`/`env_amt` 0-1 (env→cutoff sweeps up to +4 oct on every note),
`delay_time` 0.02-0.10 s, `delay_fb` 0-0.92, `delay_mix`/`chorus_amt` 0-1,
`chorus_rate` 0.05-6 Hz, `rev_decay` 0.2-8 s, `rev_damp`/`rev_mix` 0-1.
Sound from an agent is one line:

```bash
curl "http://voicebox-esp32.local/voice/params?engine=2&note=52&harmonics=0.8"
curl "http://voicebox-esp32.local/voice/trigger"
```

## Architecture notes

- `src/vendor/` is pristine upstream code; nothing in it is edited. The
  only concession to non-STM32 targets is the `-DTEST` build flag, which
  switches stmlib to its own portable paths (C `Clip16`/`Sqrt` instead of
  ARM asm, RAM stubs instead of the STM32 HAL), plus `-include stdio.h`
  for a missing include. Each vendored `.cc` compiles as its own
  translation unit, exactly like upstream builds it.
- `src/voice_engine.*` is the only code that talks to the DSP. Params are
  published via a double-buffered slot with an atomic index, so any task
  can set them; the render loop adopts them at block boundaries. MIDI
  notes ride a small SPSC event ring into the render loop, which keeps a
  LIFO of held notes (last-note priority, legato fallback). The board
  boots holding one drone note so the web UI makes sound with no keyboard;
  the first real MIDI key retires it, and from then on the engine behaves
  like a proper gated synth.
- `src/effects.*` is the post-voice chain: ADSR (exponential segments), a
  TPT state-variable filter whose cutoff the envelope can sweep, then a
  wet bus — delay → chorus → reverb → Haas stereo pair. The reverb and
  chorus are ports of the author's chorus-verb plugin with the JUCE types
  stripped; the reverb is mono-banked (four Freeverb combs, allpass
  diffusers) because RAM is the whole design budget here: the arena is
  ~51 KB of delay lines, allocated only after WiFi is up, and each stage
  bypasses itself if its allocation failed rather than taking the synth
  down. Same file compiles in the host renderer, so `make sweep` covers it.
- The audio task is pinned to core 1 and renders 128-frame blocks; WiFi,
  the HTTP server and OTA stay on core 0. The I2S write blocks when the
  DMA is full, which paces the loop to real time.
- Heap discipline, learned the hard way: lwIP needs a large free-heap
  reserve — at ~60 KB free the WiFi stack silently died within a minute
  (no error, no disconnect event, heartbeats still printing). The stream
  ring is 12 KB and the FX arena ~51 KB precisely so the free heap stays
  around 78-85 KB, which soaks clean. Boot order: WiFi first, then ring,
  :81 server, OTA, and only then the FX arena.
- Tuning: the upstream code assumes its native 47.872 kHz clock, so at the
  ESP32's exact 48 kHz the pitch reads about 4.7 cents flat. Below
  perception; kept that way to leave the vendor tree untouched.
- Browser audio: `src/audio_stream.*` runs a second HTTP server on :81
  using the IDF's native WebSocket support (no extra library).  The audio
  task taps each rendered block into a byte-mode ring buffer — the DAC path
  is never blocked, a slow client just drops chunks — and a stream task
  pushes ~2 KB binary frames of interleaved PCM.  A WS client announces its
  role with one TEXT frame: `ready` (audio listener) or `midi` (notes-only);
  binary 3-byte frames are MIDI `[status & 0xf0, note, velocity]`.  Audio
  plays through an AudioWorklet with a jitter buffer.  One listener at a
  time; a new one takes over.  The tap is monitoring-grade: under weaker
  RF the server drops whatever TCP cannot carry, so the DAC is the path
  for real listening.
- The stream server only starts after WiFi connects, so a problem there
  can never take the board off the network — it stays OTA-flashable.
