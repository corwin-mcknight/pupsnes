# CGRAM ports and dot replay

For [#9](https://github.com/corwin-mcknight/pupsnes/issues/9), run `build/ci/pupsnes_tests "[cgram]"` after building the CI preset.

## Evidence

[SNESdev's PPU memory guide](https://snes.nesdev.org/wiki/Reading_and_writing_PPU_memory#CGRAM) describes wrong-address accesses during active display, normal access during blanking and a 15-bit commit on the second write. Its [register pseudocode](https://snes.nesdev.org/wiki/PPU_registers#CGRAM) uses one byte selector for both ports. CGADD resets that selector. A low read leaves the buffered write byte intact. High reads still drive only seven bits. The [PPU2 read latch](ppu-open-bus.md) supplies bit 7 even when a low write selects the high read.

[ares](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/io.cpp) and [bsnes](https://github.com/bsnes-emu/bsnes/blob/master/bsnes/sfc/ppu/io.cpp) redirect each read and each word commit on displayed lines during horizontal master clocks **88 through 1095** unless forced blank is set. Both increment the CPU word address independently. These related implementations provide a reference model for the edges, not independent hardware measurements. The [ares DAC](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/dac.cpp) starts with backdrop, processes sub before main and updates the address on palette lookups. Direct color bypasses that lookup.

## Diagnostic expectations

* Mix a low write and high read at word 255. The old high byte returns and CGADD wraps. A low read then high write commits the buffered low byte at word zero.
* With only backdrop enabled, read across clocks 87/88 and 1095/1096. The inner bytes come from word zero and the outer bytes from CGADD. A queued high write at 1095 still redirects. Enabling forced blank between bytes releases the address. Line zero and VBlank allow CGADD, including line 240 after overscan extends contention through 239.
* Give main BG1 index 1 at x=49 and 2 at x=50. In this renderer a commit at the start of x=50 or one clock later sees the last completed lookup at x=49. An intervening read must leave the same destination as deferred replay. With direct-color BG1 and indexed BG2 on sub, a read returns BG2's palette byte even with math disabled.
* With backdrop $3584, read low during display, reset CGADD to 255, buffer $56 and read STAT77. The redirected high read returns $B5 and wraps CGADD. Pull WRIO.7 low and read STAT78, then raise it and read twice. The early three-chip model returns $61, $61, $21. The others return $63, $63, $23 in the first NTSC field. A low write before the last status read leaves CGRAM expecting a high read.
* Fill the write log past 16,384 entries with a backdrop commit at x=50. At dot start, x=50 shows the new color. A commit one clock later with overflow in that same dot leaves x=50 unchanged and updates x=51.

## Limits

The last completed dot is a **renderer approximation**. The [ares pixel schedule](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/main.cpp) starts DAC work at clock 58, while this renderer starts visible output at clock 88. The timing investigation in [#33](https://github.com/corwin-mcknight/pupsnes/issues/33) requires a hardware trace with alternating palette indices and phased reads/writes to establish the exact fetch lead, sub-dot ordering, and forced-blank transition behavior. The changing-index test checks replay consistency only. In [Modes 5 and 6](hires.md), the renderer retains the odd main sample’s palette index after each completed pair. The alternating-index regression checks this convention without establishing the hardware phase.

A register read draining a mid-dot write can still affect the unfinished pixel ([#36](https://github.com/corwin-mcknight/pupsnes/issues/36)). With backdrop $1234 and a commit of $55AA at clock 1653, reading STAT77 at 1654 changes x=50 from $1234 to $55AA. Both runs show $55AA at x=51. [Log overflow](systembus.md) preserves that pixel for bus-paced writes. A synthetic burst filling the entire log within a partial dot still forces an immediate drain.
