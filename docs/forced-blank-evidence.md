# Forced blank and the OBJ pipeline: online evidence

This note collects what hardware-facing sources say about `$2100` (INIDISP) forced-blank transitions that collide with sprite work, for issue [#18](https://github.com/corwin-mcknight/pupsnes/issues/18). It records evidence only; it does not describe a new implementation and does not treat any emulator's output as a hardware measurement.

The question is narrower than "what does forced blank do". It is: when the force-blank bit changes at a particular dot of an active line, what happens to sprite selection, the sprite graphics fetch, already-fetched row data, and the overflow flags.

## What the sources establish

### 1. Forced blank suppresses sprite fetching, not just output

Anomie's register document says force blank "CAN be disabled mid-scanline", but warns that "this can result in glitched graphics on that scanline, as the internal rendering buffers will not have been updated during force blank. Current theory is that BGs will be glitched for a few tiles (depending on how far in advance the PPU operates), and OBJ will be glitched for the entire scanline."

That is a statement about internal buffers, not about the visible black screen: during blank the PPU is still running, but the data it would have latched for the next line is not there.

On the nesdev forum, Near states the same thing more directly: "force blank being on does prevent sprite caching. anomie mentioned it can take up to a full scanline before sprites will start acting normally again whenever you force blank. It's insidiously difficult behavior to reverse engineer without a logic analyzer, which is why emulators do a bad job at it." ([H-blank emulator inaccuracy](https://forums.nesdev.org/viewtopic.php?t=18216), archived 2023-08-26)

The same thread has a demo whose author observes the partial nature of the suppression: "the forced blank means that the ppu only loads the latter sprites rather than the earlier ones", and later "the two righter sprites are just not getting loaded in the h-blank" — the missing sprites are identified by screen position, not OAM slot. Results varied by console: PAL 3-chip and PAL 1-chip showed the intended picture, while NTSC S-CPU-A/APU and NTSC 1-chip did not.

So the published picture is: force blank prevents *some* sprite caching, the effect can be position-dependent within the line, and it can outlive the blank itself by up to a scanline.

A direct hardware observation of the same mechanism comes from a 2020 experiment that used forced blank to open VRAM for HDMA during HBlank:

> "I've used all 8 HDMA channels to force blank, write the VRAM address, transfer 20 bytes of data, and turn the screen back on. It appears to work as well as could reasonably be expected. […] On my SNES, the sprite layer on the line following the data burst not only doesn't work properly (which was expected), it shows white flickering segments despite white being nowhere in the palette. However, turning off sprites with TM/TS ($212C/$212D) removes the artifacting."

— 93143, [Writing to VRAM during HBlank](https://forums.nesdev.org/viewtopic.php?t=19896), archived 2026-07-05. Another poster confirms the technique "works on my 1/1/1".

Two things follow. The failure is in the sprite data path, not in output masking: the corrupted line draws colours that exist only as arbitrary indices in the fetched data, and disabling the OBJ layer removes the artefact entirely. And a short blank — long enough for about 20 bytes of VRAM traffic — is enough to break the following line, which is consistent with a cache that is invalidated rather than a display that is merely switched off.

Later in the same thread the mechanism is named: HBlank "is where the PPU loads sprite graphics from VRAM into its line buffer", and while the screen is blanked "the PPU doesn't load sprite graphics … and the line buffer doesn't get filled properly." The author attaches two qualifications: he is unsure whether the blank bit or the VRAM writes themselves block the load ("or perhaps just while the writes are happening? The 1CHIP seems to behave funny in this regard"), and the test used a flat-colour sprite layer, so it could not show whether the sprite pixels that do appear are stale.

### 2. The transition is dot-granular, and the write can be latched one dot early

Undisbeliever's INIDISP page documents an early-read hardware bug: "the PPU erroneously latches the data-bus too early during a write to `INIDISP`. This can cause the PPU to use the previous value on the data-bus for the *brightness* and *force-blank* bits for about a single dot." ([INIDISP Register](https://undisbeliever.net/snesdev/registers/inidisp.html))

The SNESdev wiki states it as: "the SNES will end up rendering about one pixel where INIDISP has been set to whatever was on the data bus before the correct value", and notes writes during VBlank do not exhibit it. ([PPU registers](https://snes.nesdev.org/wiki/PPU_registers), archived 2026-12-07)

The 2021 discovery thread adds the inverse direction. UnDisbeliever lists, among the triggers measured on a 3-chip console: "This glitch also affects the inverse. Accidentally activating the display for about a dot while in force-blank if the data-bus had bit 7 clear before the INIDISP write." ([Errors with INIDISP](https://forums.nesdev.org/viewtopic.php?t=21971), page 2, archived 2025-08-12)

Near describes the same class through the bug that motivated the thread: "if the screen turns off during Hblank with active display, it disrupts OAM tiledata fetches. bsnes is accurate enough to reflect this in fact if I emulate this behavior." When asked what the disruption looks like, Near says: "It appears to offset the fetched data, so the sprite line gets pushed X pixels to the left or right (forget which offhand.) But don't quote me on this."

Two distinct behaviours are in play, and the sources keep them separate:

- a one-dot window in which the *previous data-bus value* supplies the force-blank bit, and
- an ongoing disruption of OAM tile-data fetching while the bit is actually set during HBlank.

The 2020 experiment adds a timing bound on the second: "it does appear that once properly established, the VRAM address carries over between HBlanks, and that VRAM is open for data pretty much immediately after force blank is set." The port opens at the write; the sprite cache does not recover immediately. Any model that treats blank as one switch — freeze everything, then resume everything at the unblanked dot — gets that asymmetry wrong.

### 3. Recovery is not immediate after the bit is cleared

Near's "up to a full scanline before sprites will start acting normally again" is the only quantified recovery statement found online. The 2014 thread about enabling the display at the end of VBlank describes the visible side of the same delay: artefacts "on the left hand side of the first active scanline" that "come in 8-pixel chunks on the real system", while the same code in higan did not show them. The author also found the real console needed more margin than the emulator before the screen reliably came on in the intended line. ([Force Blank timing issue - SNES vs. higan](https://forums.nesdev.org/viewtopic.php?t=12000), archived 2023-08-26)

An 8-pixel granularity is consistent with fetch/caching at tile-row granularity rather than a per-pixel output switch, but no source in this set states the fetch unit explicitly.

### 4. Observable symptoms, as recorded on consoles

Undisbeliever's real-console captures on a 1-CHIP SFC:

- clearing force blank during Horizontal Blank "can cause sprite glitches on the next scanline", shown as object tile corruption plus a single scanline with missing object tiles;
- clearing it in the middle of a scanline "can cause tile glitches for the current scanline and sprite glitches for the next two scanlines", with BG tile corruption and two scanlines of missing object tiles;
- 3-chip consoles "show similar output" for both cases, with differences documented separately for the early-read bug.

The SNESdev wiki summarises the same rules more tersely: clearing the bit outside VBlank "will output graphical glitches. The current and next scanline will contain sprite glitches. If force blank is cleared outside the Horizontal Blanking Period there will be a small background tile glitch."

The scanline counts therefore differ between sources: "current and next" in the wiki's summary, "next scanline" after HBlank and "next two" after a mid-scanline clear in Undisbeliever's captures. The sources do not reconcile these into one rule, and the count plausibly depends on where in the line the bit changes.

One capture resolves the failure *inside* a single line rather than per line. On a flat-colour 64x64 sprite layer, the affected scanline showed "multiple regions of sprites, no sprites, and flickering sprites" — roughly "a quarter of the line … solid sprite colour, another quarter … flickering, and maybe half … black" ([t=19896](https://forums.nesdev.org/viewtopic.php?t=19896), 2023-06-07). That is sub-scanline granularity: the line buffer is partially filled, left with gaps and intermittent data, not switched off wholesale. It is the closest published observation to the sub-dot collision #18 tracks.

The black regions also suggest something about what an unfilled slot holds: with a solid-colour sprite covering the line, a retained row from the previous line would still look solid, so the black areas are more consistent with unfilled slots rendering as transparent than with stale rows being drawn. The test was not designed to separate those, so this is inference from the capture, not a measured rule.

### 5. Console revision changes the behaviour

[Undisbeliever's captures](https://undisbeliever.net/snesdev/registers/inidisp.html#early-read-glitch) distinguish two directions. With `$8F` on the prior bus and `$0F` written, the captures show tile corruption on the 3-chip SFC but not on the 1-CHIP SFC. In the inverse test (`$0F` on the prior bus and `$8F` written during forced blank), the author reports a very faint display flash on 1-CHIP, too faint to capture.

[Ikari's FXPAK scope and logic-analyzer write-up](https://sd2snes.de/blog/archives/1116), “Exhibit 1: The Open Bus Glitch” (May 2021), attributes the corruption to the PPU sampling the bus throughout the write cycle. It gives a plain CPU-write example where the address byte `$80` briefly asserts blank before `$0F` reaches `$2100`, interrupting sprite fetching even without a VRAM port write. It does not identify the interrupted fetch phase or explain the 1-CHIP result.

In the 2021 thread, Near wrote that "the 1CHIP evidently *ignores* INIDISP.d7 and keeps fetching OAM tiledata inside Hblank which is ... remarkable in and of itself." That is an interpretation of the fetch behavior, not a measured latch or timing rule. The absence of tile corruption does not show that the display path ignores the bit, and neither test establishes how sustained forced blank affects 1-CHIP fetching.

The INIDISP page also records a 1-CHIP brightness-DAC rise time that can last 72 pixels or more, and recommends writing `$8F` rather than `$80` when blanking so the brightness does not change on the enable transition. That is a display-output effect, not a sprite-fetch effect, but it affects what a capture looks like.

### 6. Related documents that only bound the behaviour

Fullsnes is explicit about its uncertainty: "Forced blank doesn't apply immediately... so one must wait whatever (maybe a scanline) before VRAM can be freely accessed... or is it only vice-versa: disabling forced blank doesn't apply immediately/shows garbage pixels?" ([fullsnes](https://problemkaputt.de/fullsnes.htm), extracted from no$sns documentation)

Fullsnes does add one concrete forced-blank interaction outside this issue's scope: the OAM address is reloaded from its reload value "also when deactivating forced blank anytime during the first scanline of vblank (ie. during line 225/240)". Anomie records the same OAM reset on "certain writes to `$2100`". Neither source gives the write data that qualifies.

## What the sources do not establish

No source found online gives any of the following:

- the dot at which a force-blank write becomes effective within the write's own dot, beyond "about a single dot" for the early-read path;
- whether a partially fetched graphics word (planes 0/1 already latched, 2/3 not) is retained, dropped, or replaced when blank asserts between the two words;
- whether sprite *selection* is suppressed during blank, or only the graphics fetches and caching — Anomie's "internal rendering buffers" language and Near's "sprite caching" both point at the fetch/cache side, but neither excludes selection;
- whether the gate is the blank bit itself or VRAM write activity on the same port, which the 2023 exchange raises and the 1-CHIP behaviour makes non-trivial;
- whether sprite pixels drawn from a partially filled line buffer are stale data or freshly fetched garbage — the one capture that looked used flat colours and could not tell;
- how `$213E` range-over and time-over respond to a blank that starts or ends inside the selection/fetch window;
- whether the disruption seen in HBlank is a stall, a one-word offset, or dropped slots — Near's "pushed X pixels" is explicitly offered as uncertain;
- any dot-level table measured with a logic analyser. Near's own statement is that this is "insidiously difficult behavior to reverse engineer without a logic analyzer", and the surviving discussion is observational rather than a timing table.

## What this means for the current model

PupSNES prepares OBJ one line ahead: selection at dots 0–255, graphics words at 272–339, sampled rows held for display on line V+1 ([docs/obj-pipeline.md](/Users/corwin/ufs/desk/projects/pupsnes/docs/obj-pipeline.md)). That matches the hardware account, where the next line's sprite entries are filled during HBlank.

The model is closer to that picture than a whole-line switch. While `forced_blank_` is set, `SyncObjPipeline` skips selection slots outright, `StepObjPipeline` still consumes fetch dots but samples nothing, a tile whose low planes were already latched is zeroed and dropped at the next dot, and the next-line tile list is cleared at dot 0. Tiles completed before the bit changed remain. So a blank covering part of the fetch window reproduces the published shape — the slots that ran before the bit changed keep their tiles, the ones the blank displaced are missing — and a fully blanked preparation leaves an empty line rather than a stale one.

The early-read path is modelled for composition on all profiles. `ReplayWrite` decodes the written byte immediately, so register state and the change events track the CPU write exactly. If the byte the system bus drove on the preceding cycle differs from the written byte in bit 7 or bits 3–0, the window opens: that dot's pixel uses the preceding byte's blank bit and brightness, and the window closes when that pixel is sampled (`Ppu::SamplePixel`), including during a [partial-dot drain](systembus.md#partial-dot-replay). Both directions are covered — a write that unblanks while the bus still reads blanked loses one dot of display, and a write that blanks while the bus still reads unblanked shows one dot. The window is keyed on `SystemBus::GetDataBusValue()`, which still holds the prior byte when `Ppu::WriteRegister` runs because the bus latch is updated after the device call returns.

For OBJ graphics, both 3-chip profiles use the transient to suppress the VRAM word scheduled on that dot, but only when the written value itself does not force blank. A missed low word leaves planes 0/1 zero; a missed high word prevents the tile from being published. This is a one-dot approximation of the observed corruption, not a measured value or fetch phase. 1-CHIP ignores this transient on the graphics-fetch path only. OAM selection, OAM tile setup, and the handling of sustained blank are unchanged on all profiles.

What remains open:

1. **Interrupted graphics reads.** The exact phase and whether the result is a missed word, shifted fetch, or stale or corrupt data remain unmeasured. Tracked in [#27](https://github.com/corwin-mcknight/pupsnes/issues/27).
2. **Recovery delay.** Fetching resumes on the first dot after the bit clears. Near's "up to a full scanline before sprites will start acting normally again" is not modelled, and the 2014 thread's 8-pixel left-edge artefacts are consistent with a refill delay. Tracked in [#28](https://github.com/corwin-mcknight/pupsnes/issues/28).
3. **The gate and the revision.** A brief blank can disrupt fetching without a VRAM port write; whether port activity independently affects fetching, and how sustained blank differs by revision, remain open. Tracked in [#29](https://github.com/corwin-mcknight/pupsnes/issues/29).
4. **Selection during blank.** The model skips selection slots during decoded blank but not during the early-read transient. No source measures those selection slots. Tracked in [#27](https://github.com/corwin-mcknight/pupsnes/issues/27).

## Next evidence, not next code

The open questions above need measurement, not another reading of the same prose. The useful artifact is a cartridge ROM that:

- sets up a known OAM/VRAM scene whose graphics planes resolve to distinct colours, so a partial fetch is visible;
- varies the `$2100` write over a range of master-clock offsets across selection, each graphics word, and the line-end fence;
- records `$213E` before the next line can evaluate more sprites;
- logs the pre-write data-bus value, since the early-read path depends on it;
- records the console revision and, if available, both a 3-chip and a 1-CHIP result.

Until such a capture exists, the dot-level ordering in `docs/obj-pipeline.md` remains reference-informed, and the statements above are evidence about symptoms and mechanisms, not a measured phase table.
