# Vendored Mutable Instruments code

Unmodified sources vendored in for the voicebox firmware. **Do not edit anything
here** — replace it wholesale if you want a newer revision (see the origin
commit hashes below).

Copied from a clone of `https://github.com/pichenettes/eurorack`:

- `plaits/dsp/` — the complete Plaits DSP tree: 24 engines (16 classic, 8 from
  firmware 2.0), oscillators, FM, speech synthesis, physical modelling, the
  shared post-processing voice.
- `plaits/resources.{h,cc}` — wavetables, LUTs and the DX7 patch data the
  six-op engines load.
- `plaits/user_data.h` — user data interface the voice references.
- `stmlib/{stmlib.h,dsp/,utils/}` — the subset of the
  `https://github.com/pichenettes/stmlib` DSP/utility library the engines use.
  This subset contains no platform-specific code (no CMSIS, no ARM intrinsics
  — even `fast_rsqrt` is a bit trick), so it compiles on any C++11 target,
  including Xtensa and a host compiler.

Not vendored on purpose: `plaits/drivers/` (STM32F373 I2S/DMA/ADC plumbing —
replaced by this project's audio sink), `plaits.cc` and `ui.cc` (hardware UI,
settings storage, interrupt handling), and everything else under `stmlib/`
that only STM32 firmware needs (`system/`, `ui/`, `midi/`, `third_party/`).

Origin:

- eurorack: commit `f4cfa7697095a28d292bff758beb51deb49b5a86` (master)
- stmlib submodule at that commit: `e3bd7c9cc00e4364166f9905c0509b6ffd0535ec`

License: the STM32 firmware is MIT (see each file's header); the "Mutable
Instruments" name is a registered trademark and must not appear on derivative
works — hence "voicebox", not "Plaits".
