# CPC Plus support

1984 supports the CPC 464 Plus, CPC 6128 Plus, and GX4000 as separate machine
models. The computers boot the bundled Amstrad v4 system cartridge
(`roms/system.cpr`); the GX4000 boots its bundled Burning Rubber cartridge
(`roms/GX4000.cpr`). A standalone RIFF CPR can be selected from
**Media > Cartridge** or supplied on the command line:

```sh
./1984 --6128plus --cartridge=/path/to/game.cpr
./1984 --464plus --cartridge=/path/to/game.cpr
./1984 --gx4000 --cartridge=/path/to/game.cpr
```

GX4000 uses the 64 KB Plus ASIC/Type-3 CRTC path but models the console rather
than a keyboard computer. CPC keyboard events are disconnected while physical
joystick/gamepad and scripted joystick input remain connected. The console has
no floppy controller or cassette deck, so **Media > Drive A**, **Drive B**, and
**Tape** are read-only and configured DSK/CDT files are not mounted. Cartridge
is the only active Media entry. Pressing Delete on Cartridge restores
`GX4000.cpr` for GX4000 or `system.cpr` for either CPC Plus computer.
GX4000 also disables the MX4 expansion bus and generic ROM Board; both General
entries are read-only while the console model is selected.

The CRTC can be selected under **Advanced > CRTC type**, in the configuration
file with `crtc=auto|type0|type1|type2|type3`, or on the command line with
`--crtc=TYPE`. `Auto` selects Type 3 for Plus machines, Type 1 for the CPC
6128, and Type 0 for the CPC 464/664. Pressing Delete on the Advanced entry
restores `Auto`.

The CPR reader accepts sparse and out-of-order chunks from `cb00` to `cb95`.
Standard cartridges use up to 32 pages of 16 KiB each. Larger images use
[PicoGX block switching](https://github.com/Neo2003/PicoGX/blob/c78921b56141737be815c2148e76576afedfdf3f/Programming.md#accessing-more-than-512kb).
A CPU read at offset `0x3fff`, `0x3ffe` or `0x3ffd` in cartridge slot 0 selects
the first, second or third 512 KiB block for subsequent reads. This applies
to both ROM windows and preserves the current RMR2 and upper ROM selections.
Reset selects the first block. Debugger reads leave the block unchanged.

The Plus memory path also implements the system-cartridge lower and upper ROM
layout, RMR2 bank selection and the ASIC register page at `0x4000-0x7fff`.

The initial ASIC implementation includes:

- the documented lock/unlock sequence and RMR2 mapping;
- PPI output latches that survive mode-set writes, a hardware difference
  that iLOOP uses to detect the Plus after language selection;
- the 32-entry 12-bit palette;
- sixteen 16x16 hardware sprites with magnification, priority, coordinate
  wrapping, raster-time register updates, and clipping to the scanned screen;
- horizontal and vertical soft scrolling, including SSCR bit 7's one-character
  left-border mask for the invalid data exposed by horizontal delay;
- CRTC-derived programmable raster interrupts and screen splits;
- ASIC interrupt-mode-2 vectors and source acknowledgement, including DMA
  requests that remain pending when RMR bit 4 resets the raster interrupt;
- three PSG DMA channels with pause/prescaler timing, repeat, loop, interrupt,
  and stop, fetching instructions from physical base RAM independently of
  CPU RAM banking and ROM overlays;
- Plus-aware 64 KB/128 KB, cassette, floppy, and cartridge-only console model
  defaults.

The display records per-frame monitor-beam coverage and fills untouched output
pixels with the current border colour before presentation. This avoids stale
sprite or raster content outside the area scanned by a short Plus frame.
Hardware sprites remain independent of CRTC display enable, as on the ASIC, so
they can appear in the inner border vertically. Horizontally they are clipped
to the CRTC display width (R1) in counter space, matching MAME: sprites enter
and leave exactly at the playfield edges and never bleed into the side
borders.

## Split rasters

A Gate Array colour write can affect part of a character. At the 16 MHz
output resolution, the first dot with the new ink is dot 8 of 16 on the
classic 40010 (dot 9 relative to Mode 2 data) and dot 5 on the Plus 40489.
The Plus edge can fall halfway through a Mode 1 pixel. The soft scroll
register shifts the bitmap underneath this edge. Sprites and the extended
border retain their usual priority.

The legacy scanline interrupt also arrives one character later on the Plus
for equal R2 and R3 settings. This delay is separate from the programmable
raster interrupt and DMA. Restoring a classic v3 snapshot on a Plus retains
the classic raster timing.

The timings follow Longshot's *Amstrad CPC CRTC Compendium* v1.11,
[§9.2.2](https://shaker.logonsystem.eu/ACCC1.11-EN.pdf#page=50) and
[§27.6](https://shaker.logonsystem.eu/ACCC1.11-EN.pdf#page=287).
The regression in `web/test_raster_wasm.js` runs an IM 1 handler and checks
the colour boundaries in the framebuffer without requiring a game image.

## Compatibility

Caprice32 is the general behavioral reference, with Sugarbox used where its
Plus behavior is more complete. The v4 system cartridge, 1942, Robocop 2,
Sonic GX, and the Ghosts 'n Goblins preview are current smoke/regression
cartridges. Sonic GX also exercises ASIC IM2 interrupt vectors.

The 1.5 MiB Puto Zombie demo exercises all three PicoGX blocks and overlapping
raster and DMA requests. Start it from a cold boot on a CPC 6128 Plus with at
least 128 KiB of RAM.

Exact CRTC edge cases and snapshot serialization of internal ASIC state
remain fidelity work.
