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

No playback failure survived the controlled comparisons. No production change or defect-specific synthetic test was warranted. Gameplay-triggered effects, longer sequences, other backends and physical console fidelity remain unverified.

[#34](https://github.com/corwin-mcknight/pupsnes/issues/34) tracks a repeatable input sequence and a no-input control for measuring gameplay effects over music during continuous ROM playback.
