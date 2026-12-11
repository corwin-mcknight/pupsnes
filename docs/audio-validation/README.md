# Real-game audio validation

For [issue #10](https://github.com/corwin-mcknight/pupsnes/issues/10), the **Third-party DSP with Gaussian interpolation** produced byte-identical PCM to upstream snes_spc for five Arcana excerpts. Eight cold boots also produced non-silent, repeatable WAV captures. These results cover native digital output on macOS arm64 at revision `61ff184`. No hardware recording or host playback measurement was available.

## Repeat the captures

Use Python 3 and a private directory containing the files named in [cases.csv](cases.csv). Each SHA-256 identifies the entire source file, including any copier header or SPC tags. A renamed local file can be matched by adjusting the path in a local copy of the manifest. The checker reads each input, invokes the existing WAV tool in a temporary directory and removes its capture after each check. No network access or emulator preferences are needed.

```sh
cmake --preset ci
cmake --build --preset ci --target pupsnes_audio_cli -j2
python3 docs/audio-validation/check.py build/ci/pupsnes-audio /path/to/roms
```

Add `--match 'F-Zero'` or `--match 'Arcana SPC'` to select cases. The checker returns nonzero for a missing or mismatched input, capture failure, malformed output or changed measurements. **A changed hash is a prompt to investigate.** In particular a CPU or scheduler correction could legitimately move a ROM's first sound.

To keep a private WAV for diagnosis, use a fresh output filename and the manifest duration. Start from reset, with no input, save RAM file, skip, volume adjustment or metadata fade.

```sh
build/ci/pupsnes-audio --rom "/path/to/roms/F-Zero (USA).sfc" \
  --dsp third-party --quality gaussian --seconds 12 --output build/fzero.wav
```

The manifest records SHA-256 over **PCM only**, the zero-based first frame with either channel nonzero, largest absolute sample across both channels and count of frames with different left and right values. Each second contains 32,000 interleaved signed 16-bit little-endian stereo frames.

## Repeat the SPC comparison

Use a separate checkout of [snes_spc 0.9.0](https://github.com/blarggs-audio-libraries/snes_spc/tree/ec8ee2bbe30451614c1d02a83f7af1c97d497d45) at the linked revision. On a little-endian Unix host, point `d` at its source directory. This optional driver links only upstream code.

```sh
d=/path/to/snes_spc/snes_spc
c++ -std=c++20 -O2 -DNDEBUG -I"$d" docs/audio-validation/reference.cpp \
  "$d"/SNES_SPC*.cpp "$d"/SPC_DSP.cpp -o build/audio-reference
python3 docs/audio-validation/check.py build/ci/pupsnes-audio /path/to/roms \
  --reference build/audio-reference --match 'Arcana SPC'
```

[Upstream reset_buf](https://github.com/blarggs-audio-libraries/snes_spc/blob/ec8ee2bbe30451614c1d02a83f7af1c97d497d45/snes_spc/SNES_SPC_misc.cpp) seeds the output queue with four silent stereo frames. The driver discards exactly those eight scalar samples and renders the full requested length without a filter. All five files start with echo writes disabled (`FLG=$20`), so both loaders preserve echo RAM. The comparator reports the first differing frame without searching for a favorable alignment. The two implementations share DSP ancestry, limiting what this can establish about the hardware.

## Outcome log

| Input | From start | Result |
| --- | ---: | --- |
| Arcana 02 HAL Logo | 5 s | All 160,000 frames matched upstream |
| Arcana 01 Grass Flute, 04 Prologue to the Tale, 07 Crowded Marketplace, 33 Second Armageddon | 120 s each | All 3,840,000 frames per track matched upstream |
| Super Mario World, A Link to the Past, F-Zero, Chrono Trigger | 12 s each | First nonzero frames 46,079, 45,068, 87,853 and 75,153 respectively |
| Super Metroid, Earthbound | 20 s each | First nonzero frames 196,177 and 400,182 respectively |
| Final Fantasy III, USA and USA Rev 1 | 20 s each | Identical PCM across revisions. Both silent until frame 397,664 (12.427 s) |

**ROM hashes are regression baselines.** A 12-second window would have misclassified both Final Fantasy III boots as silent. Low channel separation also needs context. Only 89 Grass Flute frames differed between channels, and upstream reproduced every one.

### Additional driver checks

A temporary local probe sampled DSP registers and exported instruction-boundary snapshots from the cold boots. At 8 s, F-Zero had `EON=$6F`, `EDL=$05`, `EVOL(L)=$20`, while Chrono Trigger had `$FF/$06/$14`. At 11 s Super Mario World had `FLG=$20` and `EON=$00`. These distinguish echo configurations. See ares [register decoding](https://github.com/ares-emulator/ares/blob/master/ares/sfc/dsp/memory.cpp) and [echo reads, feedback and write gating](https://github.com/ares-emulator/ares/blob/master/ares/sfc/dsp/echo.cpp). Disabling writes alone does not suppress echo reads.

For this exploratory comparison, advance to the next SPC instruction boundary at or after the indicated second, copy CPU registers, ARAM, DSP registers, input ports, timer outputs and hidden IPL RAM, then zero writable echo RAM in both copies. Omit the reference driver's `clear_echo()` in this experiment because upstream fills writable echo with `$FF` and PupSNES uses zero. Comparing those different initial histories produced differences as early as frame 7 in Chrono Trigger.

With matched startup, 15 seconds of standalone playback matched exactly for F-Zero, Chrono Trigger and A Link to the Past (8 s), Super Mario World and Super Metroid (11 s), Earthbound and Final Fantasy III USA (16 s). Snapshots from Secret of Mana (8 s), Mega Man X, Contra III and Super Castlevania IV (11 s) yielded silence in both players and were excluded from the positive comparisons. Portable snapshots lose active voice state, instruction timing and subsequent main CPU commands. These probes are separate from the repeatable WAV checks above and do not establish equivalence to uninterrupted ROM playback.

No playback failure survived those controlled comparisons. The next check preserves the voice history and CPU commands that standalone snapshots omit.

## Continuous gameplay audio

For [#34](https://github.com/corwin-mcknight/pupsnes/issues/34), **Super Mario World** produced a repeatable jump effect over ongoing music in both PupSNES and Snes9x. The effect began **31.078 ms later relative to the input marker** in PupSNES. [#44](https://github.com/corwin-mcknight/pupsnes/issues/44) tracks attribution. These are emulator observations on macOS arm64. No physical console recording was available.

### Reproduce locally

Use the exact Super Mario World file in [cases.csv](cases.csv), SHA-256 `d70c9c7716ad12c674fc7dd744736aa48d4d7b4237f58066be620fda26024872`. The [checker](gameplay.py) verifies the hash, makes a fresh temporary copy without SRAM for every process and removes each copy and raw capture. Run from the repository root on a little-endian host with Python 3. The [probe](gameplay.cpp) uses the same libraries as the WAV tool.

```sh
cmake --preset ci
cmake --build --preset ci --target pupsnes_audio_cli -j2
src=docs/audio-validation/gameplay.cpp
c++ -O2 -std=c++23 -Iincludes "$src" -Lbuild/ci -lpupsnes_trace_runner \
  -lpupsnes_debugger_core -lpupsnes -lpupsnes_spc_dsp -o build/gameplay
python3 docs/audio-validation/gameplay.py build/gameplay /path/to/roms
```

For the independent full-system comparison, use a separate [libretro/snes9x checkout](https://github.com/libretro/snes9x/tree/f79edacc82d318420d463403b02bd7f4c2582566) at `f79edacc82d318420d463403b02bd7f4c2582566`. These commands target macOS. The second build of the probe links only the reference core.

```sh
r=/absolute/path/to/snes9x/libretro
make -C "$r" -j2
c++ -O2 -std=c++23 -DUSE_SNES9X -I"$r" docs/audio-validation/gameplay.cpp \
  "$r/snes9x_libretro.dylib" -o build/gameplay-reference
DYLD_LIBRARY_PATH="$r" python3 docs/audio-validation/gameplay.py build/gameplay /path/to/roms \
  --reference build/gameplay-reference
```

### Input and measurement

Capture all 2,160 ticks from cold boot twice per case, without seeking, restoring state or resampling. Tick zero begins before the first advance. PupSNES uses absolute targets spaced by 357,368 master clocks (the trace runner's nominal frame), with Third-party Gaussian at 32,000 Hz. Snes9x uses one `retro_run` per tick, default Gaussian and 32,040 Hz. The marker counts stereo frames already delivered before tick 2,100. This convention includes any core output batching.

**Boot** leaves both controllers untouched. **Idle** holds P1 Start for six ticks each at 180, 240, 300, 360, 420 and 480, then B for six ticks each at 1,380 and 1,800 to dismiss the intro and enter the starting house. **Jump** adds B on ticks 2,100–2,111 inclusive. All other inputs stay released. Comparing jump with idle isolates the added B press. Boot instead exercises the title demo and checks the existing 12-second PupSNES baseline.

For both gameplay runs the probe checks level mode (WRAM `$0100 = $14`) and Mario's Y low byte (`$96`) from the tick preceding the marker. Idle stayed at `$60`. Jump moved upward and returned to `$60` by tick 2,130. The checker requires identical pre-event gameplay PCM and active backing audio immediately before and during the event. It compares the first half-second from the marker, counting a stereo frame once if either channel differs. Delta peak is the largest absolute sample difference across either channel, including changes to the music mix.

| Observation | PupSNES `3bb2f141` | Snes9x `f79edacc` |
| --- | ---: | ---: |
| Total stereo frames per run | 1,150,112 | 1,151,468 |
| First upward step, end of tick | 2,102 | 2,101 |
| Marker, zero-based PCM frame | 1,118,164 | 1,119,481 |
| First difference, zero-based PCM frame | 1,120,368 | 1,120,692 |
| Offset from marker | 68.875 ms | 37.797 ms |
| Changed stereo frames | 13,791 / 16,000 | 14,366 / 16,020 |
| Idle peak / delta peak | 2,705 / 9,116 | 2,565 / 9,888 |

All three runs repeated byte-for-byte within each core. The checker prints full PCM SHA-256 values. PupSNES jump yielded `e2b32a3c9bc57c28dbb6b7e80988927abe2d89a0f906faab50d0936c41d444e1` and idle yielded `759bec075576853ad49052334d08252864cc96b3b25f46cd1cd1a0a7893ae101`.

Input polling phase, game and sound driver timing, different oscillator models and reference buffering can affect these offsets. The first movement already differs by a tick. The two DSP implementations also share ancestry. This check establishes repeatability and a measurable response to the jump. It cannot establish hardware latency, isolate a synthesis fault or evaluate host playback. No production change was justified.
