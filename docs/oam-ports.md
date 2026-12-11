# OAM ports during rendering

[Issue #13](https://github.com/corwin-mcknight/pupsnes/issues/13) extends the [OBJ pipeline](obj-pipeline.md). The tests translate published observations into bus transactions. No new console captures were made.

## Evidence and implementation

[paulb_nl's horizontal IRQ experiments on a real SNES](https://forums.nesdev.org/viewtopic.php?t=18447#p234317) found writes to both tables. During dots 0–255 the destination advances through 128 sprites. During tile fetch the destination follows the selected sprites backwards. Once fetching finishes, the last fetched index remains available, including after selection on an empty line. The experiments mainly tracked high OAM by observing sprite disappearance.

[Kingizor's port tests](https://forums.nesdev.org/viewtopic.php?t=18447#p234164) report alternating low-table reads and paired X/Y writes, with no character/attribute writes observed. Accordingly, the renderer selects a sprite, the CPU byte phase selects X or Y, and each write also replaces the entire high byte at $200 + (index >> 2). An even write buffers X. An odd write commits both bytes to the sprite selected at commit time. Reads advance the phase without replacing the buffer. This differs from [Mesen2's approximation](https://github.com/SourMesen/Mesen2/blob/master/Core/SNES/SnesPpu.cpp), whose GetOamAddress returns an even address during rendering. Its separate incrementing CPU counter agrees with the existing rotation model. The exact counter carry across active accesses and blank transitions still needs direct measurement.

Both ports synchronize earlier OBJ work before resolving the destination. An access at the start of a dot precedes that dot's position sample. The scan uses the line's rotation point even when the selection loop skips work. Fetch uses the existing position/attribute slots starting at dot 270, retaining one index across multiple tile columns. A single saved index records the last successful position fetch. No extra per-dot scan runs.

Forced blank and VBlank restore ordinary CPU addressing, including high-table mirroring and the shared write buffer. [Anomie's register document](https://www.neperos.com/article/scapkh156ec16a44) describes the first-line INIDISP reset. [Fullsnes, SNES Memory OAM Access](https://problemkaputt.de/fullsnes.htm) specifically identifies release of forced blank on line 225 or 240. The implementation covers that transition. A write that leaves blank asserted remains unverified.

## Remaining measurements

The console report found high addresses $200 or $202 between selection and fetch when the empty-line retention rule did not apply. The implementation holds the previous fetch index (initially zero) until the first setup slot. That fallback does not explain the variation. The report places fetch near dot 272 and does not isolate the two setup dots. Exact endpoints, range/time overflow, clipped columns, blank interruption, rotated scans and sub-dot ordering need a timed console sweep. Vary the CPU phase and table independently, read back both tables under forced blank, and compare the next CPU access and rendered row. Keep #13 open for those measurements.

## Local checks

Run `build/dev/pupsnes_tests '[oam],[obj-timing],[obj-limits]'` and `ctest --test-dir build/dev -j2`. The regressions compare all 544 bytes after batched and single-master-cycle catch-up, distinguish a commit before the position sample from one after it, and exercise HBlank retention, rotation, CPU wrap, latch preservation and both VBlank start lines.

For a dev-build timing check, the unchanged `[obj-limits]~*rotation*` cases took a median 68.04 ms on 61ff184 and 67.48 ms with this change. Each binary ran once to warm up and 13 more times in alternating order on the same Mac. These process wall times include test setup and ordinary uploads. The ranges overlap, so this establishes no measurable slowdown in that workload. It does not isolate heavy active-port traffic.

## Interaction with OBJ interlace

Run `build/ci/pupsnes_tests '[oam][obj-interlace]'` for the combined model.
On line zero, selection visits Y=252 and Y=254, but only the latter enters
reverse fetch for an 8×8 OBJ. The tests check the retained index on an empty
line and the [alternating source rows](obj-interlace.md) in both fields.
A second case blanks the first setup slot, reads through the CPU address,
then commits X/Y before or after the resumed position sample. Batched and
single-cycle replay must agree on the next port read and both rendered rows.

These checks pin emulator behavior. [#13](https://github.com/corwin-mcknight/pupsnes/issues/13)
tracks the port measurements above. [#27](https://github.com/corwin-mcknight/pupsnes/issues/27),
[#28](https://github.com/corwin-mcknight/pupsnes/issues/28) and
[#29](https://github.com/corwin-mcknight/pupsnes/issues/29) track early INIDISP
sampling, recovery after forced blank and model-specific fetch gating.
