# Nintendo Switch status

This is a Switch port of the Quadzilla ps2x static recompilation of ATV
Offroad Fury 2 (USA v2.00 only), by lewilou22:
https://github.com/lewilou22/Quadzilla-ATV-Off-Road-Fury-2-Recompilation

Upstream history, text and licence are kept as is (GPL-3.0, see LICENSE).
The IPU intra decoder tables retain their MIT and BSD-2-Clause notices
in-file. No game data is included: building needs your own USA v2.00 disc
dump, and the generated code, disc payloads and saves stay gitignored,
exactly as upstream lays out.

## Honest status

Preservation/correctness boot, not a playable port yet.

- Boots on hardware, input works, main menu works, Prospect Springs loads
  and moves in-race.
- The current main source is the deko12 state flown Dec 13, 2026: an
  extracted IPU intra decoder passed on the real stream, so terrain and sky
  are textured instead of black, and a two-band CPU raster option roughly
  doubled a very slow frame rate in a scene-diverged comparison. It was not
  adopted as the resting build, because the IOP thread was absent in two of
  four test arms, including the exact config anyone would rest.
- Exact single-core VU1 at real time on stock clocks is a measured no-go,
  roughly an order of magnitude short even with a free GPU. No inexact or
  reduced-work option is a credible playable go on measured numbers yet;
  the first real gate would be a census of hot programs and true EE/GIF CPU.
- Save/load and audible audio are unproven. Audio is wired up, nobody has
  heard it proven yet.
- Clocks in every test run were stock by donor config only, with no live
  readback.

A separate correctness-instruments branch carries unproven, TU-compiled
only logging for IOP module load, memory card operations and audio counters.
It has not been linked, built in full, or booted.

## Building

Follow upstream first for generating code from your own dump. The Switch
build used devkitPro devkitA64 with libnx, deko3d and SDL2 portlibs,
Release, FFmpeg off, sse2neon. The Switch host layer lives in
ps2xRuntime/switch/. This tree has not been rebuilt from a fresh clone as
part of publishing it, and a bit-identical rebuild of the flown binary is
not claimed.
