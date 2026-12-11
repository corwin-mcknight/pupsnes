# CGRAM ports and dot replay

For [#9](https://github.com/corwin-mcknight/pupsnes/issues/9), run `build/ci/pupsnes_tests "[cgram]"` after building the CI preset.

## Evidence

[SNESdev's PPU memory guide](https://snes.nesdev.org/wiki/Reading_and_writing_PPU_memory#CGRAM) describes wrong-address accesses during active display, normal access during blanking and a 15-bit commit on the second write. Its [register pseudocode](https://snes.nesdev.org/wiki/PPU_registers#CGRAM) uses one byte selector for both ports. CGADD resets that selector. A low read leaves the buffered write byte intact. High reads still drive only seven bits. Bus latch ownership is separate from this change.

[ares](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/io.cpp) and [bsnes](https://github.com/bsnes-emu/bsnes/blob/master/bsnes/sfc/ppu/io.cpp) redirect each read and each word commit on displayed lines during horizontal master clocks **88 through 1095** unless forced blank is set. Both increment the CPU word address independently. These related implementations provide a reference model for the edges, not independent hardware measurements. The [ares DAC](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/dac.cpp) starts with backdrop, processes sub before main and updates the address on palette lookups. Direct color bypasses that lookup.

## Diagnostic expectations

* Mix a low write and high read at word 255. The old high byte returns and CGADD wraps. A low read then high write commits the buffered low byte at word zero.
* With only backdrop enabled, read across clocks 87/88 and 1095/1096. The inner bytes come from word zero and the outer bytes from CGADD. A queued high write at 1095 still redirects. Enabling forced blank between bytes releases the address. Line zero and VBlank allow CGADD, including line 240 after overscan extends contention through 239.
* Give main BG1 index 1 at x=49 and 2 at x=50. In this renderer a commit at the start of x=50 or one clock later sees the last completed lookup at x=49. An intervening read must leave the same destination as deferred replay. With direct-color BG1 and indexed BG2 on sub, a read returns BG2's palette byte even with math disabled.

## Limits

The last completed dot is a **renderer approximation**. The [ares pixel schedule](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/main.cpp) starts DAC work at clock 58, while this renderer starts visible output at clock 88. A hardware trace with alternating palette indices and phased reads/writes is needed to establish the exact fetch lead, sub-dot ordering, and forced-blank transition behavior. The changing-index test checks replay consistency only. Modes 5/6 still use the existing backdrop fallback. The shared pending-log overflow flush can still lose beam timing, and a read draining a mid-dot write can affect the unfinished pixel. These general replay limits remain outside the CGRAM port change.
