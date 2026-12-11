# PPU register read buses

[Issue #15](https://github.com/corwin-mcknight/pupsnes/issues/15) covers the byte returned by a register read. The memory ports still select their data and advance their addresses independently of this logic.

[Anomie's register notes](https://raw.githubusercontent.com/gilligan/snesdev/master/docs/snes_registers.txt) describe the read domains in the introduction and the floating bits under $213B–$213F. The [ares SFC PPU readIO implementation](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/io.cpp#L56-L173) corroborates the address list and the order of partial updates. These are documented observations and an implementation cross-check. No new hardware measurements were made.

| Register read | Latch | Bits replaced, low / high where applicable |
| --- | --- | --- |
| $2134–$2136, $2138–$213A | PPU1 | $FF |
| $213E STAT77 | PPU1 | $EF |
| $213B CGRAM | PPU2 | $FF / $7F |
| $213C OPHCT, $213D OPVCT | PPU2 | $FF / $01 |
| $213F STAT78 | PPU2 | $DF |

Each read in the table retains the remaining bits from its own chip and drives the resulting byte onto the CPU bus. The console model supplies both version nibbles. Reads of $21x4–$21x6 and $21x8–$21xA for x = 0, 1, 2 expose PPU1 unchanged. Other write-only ports and $2137 return CPU open bus. The $2137 counter strobe remains independent of the returned value.

For CPU MMIO, SystemBus records the completed read byte or the written byte. Writes never seed either PPU read latch. The last-read model carries both bytes through rendering, blanking and queued write replay without per-dot updates. Reset clears both for deterministic tests. Physical initial charge, decay time and differences between board revisions are unverified ([#35](https://github.com/corwin-mcknight/pupsnes/issues/35)).

## Counter capture and STAT78

[Anomie's $213C–$213F notes](https://github.com/gilligan/snesdev/blob/master/docs/snes_registers.txt#L666-L711) distinguish the counter read positions from the capture flag. Capturing H/V leaves the two independent read positions unchanged. Every STAT78 read restarts both ports at the low byte. Only a read with WRIO bit 7 high clears the pending flag, after reporting it.

The [ares CPU write handler](https://github.com/ares-emulator/ares/blob/master/ares/sfc/cpu/io.cpp#L131-L134) captures on the falling edge of WRIO bit 7. Holding it low or raising it does not recapture. The [ares PPU read handler](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/io.cpp#L87-L90) enables SLHV only while the line is high and [reports STAT78 bit 6 as set while low](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/io.cpp#L155-L168). The flag sequence for two reads while low followed by two after raising the line is therefore **1, 1, 1, 0** in the absence of further captures.

The bus regression uses the early three-chip model and primes PPU2 bit 5 from H=$21. It expects $61, $61, $61, $21, preserving version 1 throughout. This sequence has not been measured on a console ([#38](https://github.com/corwin-mcknight/pupsnes/issues/38)). The tests exercise CPU-controlled WRIO with no peripheral driving the line and do not establish external light-gun timing.
