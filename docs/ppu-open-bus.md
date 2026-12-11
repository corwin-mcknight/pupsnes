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

For CPU MMIO, SystemBus records the completed read byte or the written byte. Writes never seed either PPU read latch. The last-read model carries both bytes through rendering, blanking and queued write replay without per-dot updates. Reset clears both for deterministic tests. Physical initial charge, decay time and differences between board revisions are unverified.

**Separate counter behavior.** Anomie's $213F entry and ares gate clearing bit 6 on WRIO bit 7. The existing WRIO falling-edge test expects a STAT78 read to clear the flag even while WRIO is low. Repeated reads after a falling edge with WRIO held low would distinguish the behaviors. This change leaves that side effect alone.
