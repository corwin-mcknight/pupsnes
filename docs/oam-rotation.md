# OAM priority rotation probe

[Issue #25](https://github.com/corwin-mcknight/pupsnes/issues/25) needs console evidence for the byte trigger and the rotation-enable gate. **No hardware results have been recorded.** The table below describes pupsnes only.

## Build and run

From the repository root with the [build prerequisites](../BUILDING.md) and ca65/ld65 installed, run

```sh
cmake --preset ci
cmake --build --preset ci --target pupsnes_tests -j2
build/ci/pupsnes_tests 'OAM rotation ROM*'
shasum -a 256 build/ci/test-roms/ppu_oam_rotation.sfc
```

Copy the unmodified 32 KiB LoROM image to a compatible flash cartridge. Boot it on a stock NTSC SNES or Super Famicom with patches, cheats and in-game hooks disabled. No controller input is needed. The [source](../testroms/ppu_oam_rotation/ppu_oam_rotation.s) includes a checksum pair checked against the linked image. After editing, initialize the pair to $FFFF and $0000, sum all image bytes modulo 65536, then rebuild with the complement and sum in that order.

## What the ROM measures

All 128 small OBJs overlap at (124,63) at equal priority. Each has a unique opaque 8×8 tile. Even though this deliberately exceeds the sprite limit, the first 32 sprites fit the 34-tile budget. Every row therefore identifies the winning sprite directly, assuming normal selection and priority. It does not read back an internal PPU counter.

Every VBlank the ROM writes $0F to INIDISP before programming OAM, avoiding the [first-line forced-blank release reload](oam-ports.md). It writes word 34 (record 17) to $2102, $00 or $80 to $2103, then reads $2138 zero to three times. All reads finish during blanking. The nonzero base separates fixed rotation from sprite zero. The address is re-established every field because VBlank can reload it.

## Capture and decode

Record at least three complete cycles (64 fields each) after startup. Use lossless 240p capture with enough horizontal resolution to distinguish adjacent pixels, preferably RGB. Preserve the raw recording. Disable scaling, blending, deinterlacing and smoothing. Inspect a middle field of each eight-field hold, then check repeats and transitions. A blurred or missing pattern is inconclusive.

The backdrop's brighter RGB channels encode enable, offset bit 1 and offset bit 0 respectively. At native 256×224 coordinates crop x=124–131 and y=63–70, adjusting for borders or capture offset. Enlarge with nearest-neighbor sampling. Read each row left to right as a **white start pixel** followed by seven binary digits, white for one and black for zero, most significant first. For example, 10010001 means sprite 17. Read the eight winners top to bottom.

| Backdrop | $2103 | Byte address | Emulator winners |
| --- | --- | --- | --- |
| Dark gray | $00 | 68 | 0 × 8 |
| Blue | $00 | 69 | 0 × 8 |
| Green | $00 | 70 | 0 × 8 |
| Cyan | $00 | 71 | 0 × 8 |
| Red | $80 | 68 | 17 × 8 |
| Magenta | $80 | 69 | 17 × 8 |
| Yellow | $80 | 70 | 17 × 8 |
| Light gray | $80 | 71 | 80, 81, 82, 83, 84, 85, 86, 87 |

Advancement on yellow as well as light gray would support the odd-word reading. Magenta checks the upper byte of an even word. Compare the four disabled cases independently for evidence of advancement without $2103.7. Preserve unexpected sequences verbatim, including offsets of one line.

For each run record ROM SHA-256, console region and board/PPU revisions if known, cartridge and firmware, capture chain, field numbers, raw crops and all eight sequences. Repeat after power cycling. Attach the observations to #25 before revising the model or the [correctness notes](../CORRECTNESS_GAPS.md). This probe does not exercise active-display port redirection, which has separate measurements in [#13](https://github.com/corwin-mcknight/pupsnes/issues/13).
