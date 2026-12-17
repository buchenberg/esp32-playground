# blinky — ESP32 dev sandbox

PlatformIO + Arduino framework for a classic **ESP32-D0WD-V3** (4 MB flash) on a
CP2102 USB bridge. Blinks GPIO2, prints a 1 Hz heartbeat, joins WiFi, and serves
ArduinoOTA.

## One-time setup

```bash
cp include/secrets.h.example include/secrets.h   # already created here
$EDITOR include/secrets.h                        # real WiFi password
```

`include/secrets.h` is gitignored. WiFi values still containing `CHANGEME` count
as unconfigured: the board boots, blinks, and prints a hint instead of hanging.
An `OTA_PASSWORD` still containing `CHANGEME` does *not* disable OTA — it accepts
unauthenticated pushes from anyone on the LAN, so set it.
The ESP32 radio is 2.4 GHz only — a 5 GHz SSID will never associate.

## Everyday commands

```bash
pio run                        # compile
pio run -t upload              # flash over USB (/dev/cu.usbserial-0001)
pio device monitor             # serial, 115200, Ctrl+C to exit
pio run -t upload -t monitor   # flash and watch
pio run -t clean               # wipe build artifacts
```

`default_envs = esp32dev` means bare `pio run` never touches the network. The
OTA env is opt-in.

## OTA over WiFi

The partition table is `min_spiffs.csv`: two 1.875 MB app slots plus `otadata`.
The stock table has a single app slot and no `otadata`, and ArduinoOTA fails at
runtime with "OTA not supported" on it.

```bash
export OTA_PASSWORD='same value as in include/secrets.h'
pio run -e esp32dev-ota -t upload     # pushes to yaah-esp32.local:3232
```

Find the board's IP in the serial log (`wifi: connected, ip=...`). Rename
`OTA_HOSTNAME` in `secrets.h` when running more than one board on the LAN.

Each boot prints the slot it is executing:

```
slot:      app0 @ 0x010000     # USB flash lands in app0
slot:      app1 @ 0x1f0000     # one OTA push later, then they alternate
```

If the slot never changes, the push rewrote the same partition instead of
switching — a partition-table problem, not a network one.

## Layout

```
platformio.ini            # [env] common, env:esp32dev (USB), env:esp32dev-ota
include/secrets.h.example # tracked template
include/secrets.h         # local credentials, gitignored
src/main.cpp              # blinky + WiFi + OTA, non-blocking loop
.pio/                     # build artifacts, gitignored
```

## Pins and traps

- **GPIO2** drives the onboard LED, active high. Change `LED_PIN` if yours is on
  GPIO5 or a bare module with no LED.
- **GPIO0/2/12/15** are strapping pins — don't hold them at boot.
- **GPIO34-39** are input only.
- If an upload ever fails, drop `upload_speed` to `460800`, or hold **BOOT** while
  the upload starts.
