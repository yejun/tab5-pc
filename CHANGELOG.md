# Changelog

## 1.10.0 (2026-12-17)

The Tab5 as a joystick; faster again, most of all for systems with paging and programs under an EMS driver; and
Second Reality runs.

New:

- **The Tab5 as the PC's joystick** (settings panel "Joystick", off by default and remembered): a game port at
  201h with one stick and two buttons. Tilting the Tab5 moves the stick, 25 degrees to its end; touching the left
  half of the PC's picture presses the first button, the right half the second (the touchpad is off meanwhile).
  The stick's centre is how the Tab5 is held when the joystick is switched on, when the settings panel closes, or
  when three fingers touch the screen. With the joystick off the port is absent, as before. Serial
  `joy [0|1|centre|range <degrees>]`.

Faster:

- The game whose time demo took about 59 s in 1.9.0: about 57 s now (2084 and 2007 of its ticks, the two
  versions measured in turns on one Tab5). The figures below were measured change by change.
- The translator has more memory and uses it better. Its code cache and its tables of blocks and links are one
  piece, shared out by what the blocks took at the last fill (a table that was full with the cache 60% used had
  everything translated again); a block's record is 64 bytes for 96. The part of the picture buffer that only
  modes larger than 720 x 480 use is the translator's while no such mode is on (0.88 MB), and tiny386's picture
  and the native renderer's share one buffer (0.69 MB). A big protected-mode system at 640 x 480 starts programs
  6% sooner with the first of these and 4% with the second.
- With Wi-Fi off since the Tab5's start, the translator's jump cache (128 KB) is in internal RAM, which needs no
  second-level cache: a big protected-mode system runs 10 to 14% more instructions in the same time. Switching
  Wi-Fi on moves it to PSRAM.
- Shorter translated code: `INC` and `DEC` and conditions at a block's start no longer call into C for the flags,
  no flags are stored on the way into a block that begins with a read-modify-write of memory, flat 32-bit blocks
  don't check DS and ES for null selectors, `LEA` and operations on memory take fewer instructions. A 3D game's
  time demo is 2.5% faster from the last of these alone.
- x87: a run of instructions checks its results once, by the FPU's flags, where each was tested on its own;
  arithmetic with a 32-bit integer in memory (`FIADD` and the like) is done in place.
- Paging: a TLB entry pushed out of its slot gets a second chance (two pages that share a slot no longer cost a
  walk of the page tables at every turn); a page that was a page table and is one no longer stops being watched;
  writes into code that are known to hit nothing are remembered by page; a flush looks only at the page table
  entries written since the last one. Programs under an EMS driver, which reloads CR3 at every mapping call, take
  about 15% fewer host cycles per instruction (Second Reality's last part: 130 to 112).
- Cirrus card: the blitter's large plain copies run in the background by the chip's DMA (a game that copies its
  whole frame to the screen: 7.6% more instructions a second), and `REP MOVS` into video memory takes the bulk
  way also when its source or destination is misaligned.
- A known routine more (as the two games' inner loops before): one game's SHA-1 check of its data files at every
  start, 43 of the 99 seconds to its menu, is done by a routine of the translator's own when the code's bytes
  are exactly the known ones: 62 seconds to the menu. `jit known 0` switches all of these off.
- Sprig Linux's graphics console is faster with a Sprig kernel that has its patch 0008: the display engine
  draws runs of text itself from the screen's cells and the 8x16 font (a new command of the engine at port
  0xf1e0), where the kernel made a bitmap of every run before. On the Tab5 a full page of text is drawn in 28%
  less time and a scrolling colour listing in 25% less; single characters written here and there take as long
  as before. Other kernels are not affected.

Fixed:

- No single-step trap after `INT n` run with the trap flag set: the handler was entered and then trapped as well,
  so it ran twice. Second Reality (Future Crew's 1993 demo) hung on a black screen before its setup menu.
- Sound Blaster: a block that is not auto-initialized and plays for under 10 ms raises its interrupt when its
  playing time is over, not at once. Second Reality's card test ("Failed to initialize the selected soundcard")
  passes; the demo needs EMS with a page frame (`FRAME=D000` on the EMS driver's line).
- Web page: a delete request with the path `/.` on a PC disk passed the "not the whole disk" check and would have
  deleted everything on that disk. Paths with a `.` part are refused.
- The PC could run one more step after something asked it to stop (Wi-Fi switched on, a disk opened from the web
  page, a CD changed), if the request fell into a window of a few instructions. Closed. A pause and a resume
  from two places at once (the screen and the web page) could also leave the first one waiting for good.

## 1.9.0 (2026-12-01)

Faster again, most of all for DOS games and 16-bit protected-mode programs; a Cirrus graphics card, DOS/32A in
place of DOS/4GW, and a CPU bar in the side panel.

Speed since 1.8.0, measured on a Tab5:

- the game whose time demo went from 103 s to 87 s in 1.8.0: about 59 s now;
- a 3D game under DOS/4GW: about a quarter more frames from DOS/32A alone, up to a fifth more from a routine for its
  inner loop, a tenth more from the translator;
- 16-bit protected-mode programs: 15 to 20% fewer host cycles per instruction (segment loads and far calls from a
  descriptor cache);
- systems that flush the TLB often: 23 to 39% fewer cycles per instruction (TLB entries kept while the page tables
  agree);
- every start is 2.5 s shorter (no BIOS boot menu wait).

New:

- `vga = cirrus` in a machine's ini file: a Cirrus Logic GD5446 card (ported from QEMU) with its own VGA BIOS,
  blitter and hardware cursor.
- Programs that come with DOS/4GW are started under DOS/32A, which the firmware holds (`dos32a = 0` turns it off;
  serial `d32`).
- A CPU bar in the side panel: how busy the PC keeps the emulator.

Fixed:

- Timer 2's output in mode 2 was inverted, and the BIOS had no copyright year text: a system information program
  and a DOS benchmark stopped.
- The VGA BIOS can't be written once loaded, as a PC's ROM (a system crashed at its shutdown after its display
  driver cleared it).

## 1.8.0 (2026-11-22)

Faster, mostly in the translator and under paging, with the emulator's own code in PSRAM, a fix for a crash, x87
results closer to a real x87, and a number of other fixes.
tiny386 is at c74cb71 (was 2c1205c).

Speed since 1.7.0, measured on a Tab5:

- a 3D game's time demo under a DOS extender with paging: 226 s (4.3 fps) -> 171 s (5.7 fps);
- another game's time demo: 103 s -> 87 s;
- Linux, `ls -lR /` over the whole system: 24.4 s -> 17.9 s;
- a 3D game whose engine rewrites operands in its inner loops: 1.2 -> about 7 fps;
- the emulator's own code runs from PSRAM instead of flash (code the caches have lost comes back several times
  faster).

Fixed:

- A guest program that read port 43h (the timer's control word) crashed the Tab5 at the next timer interrupt. The
  read gives FFh now (the control word is write only).
- A Tab5 set to start with Wi-Fi on could restart over and over (too little internal memory left for Wi-Fi's
  driver). Wi-Fi is not started without enough memory now, and a Tab5 that crashes or hangs while starting gets
  itself out: Wi-Fi left off after two crashes in a row, the PC too after four, a start stuck for 20 s ended as a
  crash; the settings panel says what happened.
- Writes to the linear frame buffer under paging could miss the screen (parts of a picture stayed as they were).
- Web server: an upload with a bad offset or without a length could delete or empty the file; an upload that
  stalled held the server; a folder holding the running PC's disk images could be deleted, and an image wasn't
  recognised under its short (8.3) name; a download the card stopped answering ended as a shorter file.
- Commands to a missing second IDE drive are aborted, as a drive does: two seconds less at every start of a system
  whose disk driver probes for it.
- The BIOS's check for a key returns with interrupts on (a benchmark under DOS's power manager stopped for good).
- x87: register and double stores keep or round from all 80 bits, NaNs keep their sign and payload through single
  precision, double subnormals widen exactly, FBLD loads all 18 digits, and sums, products and quotients at 24-bit
  precision round as an x87 does.
- x87 results closer to a real x87: square roots at 24-bit precision and arithmetic at 53-bit precision round as an
  x87 does (the directed rounding modes too); FBSTP stores all 18 digits; FSAVE and FRSTOR keep the registers in stack
  order; empty registers are tracked (stack faults give the masked result and the right tags); FIST and FISTP set the
  invalid and inexact flags.
- BOUND with a register operand raises the invalid-opcode exception instead of reading memory.
- ROL and ROR by 32, 64... leave the flags alone; BT, BTS, BTR and BTC on memory take a register's bit number as
  signed; translated shifts of memory by CL = 0 read the operand.
- The VGA status register (3DAh) shows horizontal blanking: a game that waits for it before each palette write
  stood still half of the time.
- The PS/2 mouse reports at the rate the guest set, one packet at a time (a protected-mode GUI could lose bytes of
  packets that came faster: the pointer leapt).

New serial switches to narrow down a problem (`jit dir`, `jit grp`, `jit flrelax`, `jit rvc`, `jit invlpg`, `jit
reval`, `steps auto`, `pit drop`) are listed in the README.

## 1.7.0 (2026-11-11)

The side panels dressed for the holidays, faster x87 floating-point code, a resting second core while the PC
halts, translator speedups, and fixes for DOS debuggers and screenshots of large screens. The firmware image with
its notices and corresponding source, as for 1.6.0.

- Faster x87 floating-point code. Runs of consecutive x87 instructions that have inline code (single-precision loads
  and stores, the arithmetic, the compares, FXCH, FLD/FST ST(i), FILD/FIST with 32-bit integers, FNSTSW AX) are
  translated with the x87's registers in the ESP32-P4's FPU registers: each value is loaded once and stored back once
  at the end of the run, and FXCH and the stack copies need no code at all; before, each instruction was a call of
  its routine. When a value isn't a normal single the registers are written back and the exact software path takes
  over, as before. With paging, operands close together in memory share one TLB lookup. FLDCW, FNSTCW and FNSTSW
  AX are done in translated code too (float-to-int conversions change the control word twice each). A 3D game's
  timedemo: 3.6 -> 4.3 fps. Serial `jit x87fast 0|1` turns the runs off and on; `jit` counts them.
- 32-bit protected-mode programs whose data and stack segments start where their code segment does, at an address
  other than 0 (DOS extenders that give a program its own base), have that base built into the translated code
  instead of loading it for each memory access (about 1%).
- A halted PC (HLT, waiting for an interrupt) lets the Tab5's second core rest: it sleeps a millisecond at a time
  while the PC's timer interrupts no more often than every 3 ms and no input waits, instead of a busy wait (the
  FreeDOS prompt: second core resting 0 -> 99% of the time). A loop that only waits for an interrupt to change
  something (a jump back to its own start after compares and loads) halts the CPU the same way. Serial `idle 0|1`
  and `jit idle 0|1`; `S` shows the sleeps.
- With paging, writes into a page that holds translated code, but beside the code (data next to code: small DOS
  programs, resident programs), are done in translated code instead of going through C each time (a test loop
  under a memory manager: 194 -> 118 ticks). Serial `jit ctagw 0|1`.
- The translator's dispatcher finds a block's place in the code cache through an index instead of a search through
  PSRAM, and code it makes or patches is made executable in one go before translated code runs again (one cache
  operation and one fence.i instead of one per change): a big protected-mode system's startup did 11 thousand of
  them a second, now 7.5 thousand. Serial `jit tlbinline 0|1` puts paged TLB lookups into the blocks instead of a
  call (off: no gain).
- Serial `vga cell <row> <col>`: a text cell's character and attribute, the font maps selected, and its glyph in
  both maps, for looking into wrong characters on a text screen.
- Fixed: a screenshot of Sprig Linux's 800 x 600 console often wasn't saved: the copy of the picture (960 KB) and
  the PNG writer's memory (~200 KB) didn't both fit beside the PC. When they don't, the PC's picture now holds still
  on the screen for a moment (~330 ms) while the PNG is made from it, the PC running on; with room, as before.
- The side panels dress for the holidays from November 15 to January 6 (the local date, once the Tab5's clock has
  been set): thin snow caps on the keys and windows with icicles and flakes, a pine garland with baubles along the
  top, presents and a snowman at the bottom, the power and disk lights hung as baubles, a Santa hat on the camera and
  the hold ring in candy-cane stripes. The keys are a little smaller (104 px) and the right-hand windows shorter (132
  px) to make room. The decorations are pictures drawn once, like the rest of the panels;
  `tools/holiday/make_art.py` makes them (`firmware/tab5_386/holiday_art.h`) from `tools/holiday/art.html`. Serial
  `holiday 1|0|auto` shows or hides them for now, or goes back to the date.
- Fixed: a DOS debugger's quit, go and trace commands restarted the Tab5 (an IRET with a 32-bit operand outside
  protected mode stopped the emulator); now handled as QEMU does (`vendor/patches/0030`).
- The trap flag works: a debugger's trace runs one instruction at a time (tiny386 had no single-step trap).
- Fixed: a word read from port 40h (the timer) returned FFFF; it now reads 40h and 41h, as the ISA bus splits it
  (pull request #2 by canardleteer).

## 1.6.0 (2026-11-08)

Faster DOS programs (more instructions translated, text-mode video memory through the fast paths), faster disks
(bus-master DMA, write gathering, read-ahead), the FPU reported by the BIOS, a 486 with CPUID, and Wi-Fi that stays
as you left it. The firmware image with its notices and corresponding source, as for 1.5.0.

- Fixed: after the translator's code cache was emptied, newly translated read-modify-write instructions in pages
  with translated code could call a helper at a place later overwritten (a crash or wrong results after long runs).
- Fixed: a REP MOVS or STOS to or from video memory with an address near 4 GB could read outside the PC's memory.
- Fixed: updating an existing checkout kept its old BIOS image, without the math coprocessor fix above;
  `tools/fetch_vendor.sh` now rebuilds the BIOS when it was built from other source.
- CPUID now names the CPU's maker as GenuineIntel, as QEMU's Intel CPU models do, instead of tiny386's own "TINY386
  CPU ": a DOS system information program took the 486 for another maker's.
- Fixed: F2XM1 with an operand outside -1..+1 (where the result is undefined) now leaves it as it was, as Intel
  FPUs can, instead of computing 2^x - 1: a DOS system information program reported a "Non-Intel" coprocessor.
- WiFi now starts as you last left it, on or off, after a power-off or a crash too; before, it came back on only
  after a restart from the web page.
- More instructions stay in translated code: REP string instructions with the direction flag set (backward
  searches and copies, such as a C library's overlapping memmove), LAR and LSL in protected mode, and 16-bit SHLD
  and SHRD. With paging on, a REP string instruction whose page isn't in the fast TLB yet now fills it and carries on
  instead of running in the interpreter.
- Fixed: a backward REP MOVS or REP STOS between memory and the VGA window (video memory) was done forwards by the
  helper added for them; it now leaves those to the interpreter.
- The BIOS reports the math coprocessor when the PC has one (patch 0027): it never did, so DOS programs that ask the
  BIOS before using the FPU did their floating point in software instead (a DOS benchmark's FPU test: 6.5 -> 205
  "MHz"). Building the firmware now builds the BIOS from its pinned source (`tools/fetch_vendor.sh`; needs a gcc that
  can build 32-bit x86 code), the VGA BIOS still from tiny386's release.
- Writes that add to or change a value in memory (ADD, INC and the like) next to translated code, in the same 4 KB
  page but not in its lines, no longer go through a slow check each time: a DOS benchmark that keeps its stack
  beside its loop's code runs ~15% faster.
- The last instructions that DOS programs commonly ran in the interpreter are translated: RCL and RCR by CL or by a
  count, the BCD instructions (DAA, DAS, AAA, AAS, AAM, AAD), and POP SS in real mode; and REP MOVS and REP STOS
  between memory and the VGA window (text and graphics video memory) no longer go through the interpreter. With
  cold caches, which is how code that runs now and then meets the CPU, an interpreted instruction cost tens of
  microseconds. With the changes below, a DOS benchmark's score goes from 83 to about 184; 3D games, a desktop
  start and Linux measure the same as before.
- Text on the screen is faster for DOS programs: reads and writes of text-mode video memory (and CGA modes') go
  straight to the emulated VGA's memory from every part of the emulator, instead of a byte or a character at a time
  through the general VGA code. With the change below, a DOS benchmark's score goes from 83 to about 134 (its video
  memory test ~40% faster); 3D games, a desktop start and Linux measure the same as before.
- Long string copies and searches in DOS programs run in translated code: REP MOVS and REP STOS that cross a 4 KB
  page (all longer than 4 KB) went to the interpreter and now go a page at a time, and REP LODS and REPE/REPNE
  CMPS/SCAS (string compares and searches) are translated too. A DOS benchmark's memory test runs ~2.5x faster
  (its score 83 -> 97); 3D games, a desktop start and Linux measure the same as before.
- The 486 CPU (`gen = 4`) is a 486 with CPUID (patch 0026): programs can set the EFLAGS ID bit, and CPUID reports
  the 486's features only (the FPU; no time-stamp counter or CMPXCHG8B, which came with the Pentium). Before, CPUID
  answered but the ID bit stayed fixed, so programs that check the bit first took the CPU for an early 486 without
  CPUID; a benchmark's CPU detection then probed for a 386SL/486SL with interrupts off, left them off, and hung.
- The PC's IDE controller can do bus-master DMA (the emulated PIIX3's bus master, patch 0025): a disk read or write
  from Linux moves its sectors to or from memory in one go, with one interrupt, instead of a sector at a time
  through the data port. Sprig Linux 1.5.0's kernels use it (disk reads ~3.7 -> ~4.1 MB/s, writes ~18% faster);
  older kernels, DOS and the BIOS keep using PIO as before, and Sprig 1.5.0 uses PIO on older firmware. A big
  sequential read is also read ahead on the other core, and the card's DMA goes straight to and from the drive's
  buffer. The read buffers grow only when a guest makes big reads, so DOS machines keep that memory for the code
  cache.
- Disk reads and writes are faster:
  - A write command's sectors go to the card together (up to 64 KB at a time) instead of one block at a time: a
    DOS file copy takes about half as long (4.2 MB: 18.9 -> 9.1 s), and Linux writes ~1.7x faster. The command
    still completes only once its sectors are on the card.
  - While a guest reads a file sequentially, the next 32 KB are read from the card on the other core: DOS file
    reads ~4.2 -> ~6 MB/s, Linux disk reads 2.4 -> ~3.8 MB/s (also READ/WRITE MULTIPLE in 16-sector blocks now).
  - CD-ROM images are read as raw card sectors, as hard disk images are: reads 0.2-0.5 -> 4-6 MB/s, and changing
    the disc takes 0.5 s instead of up to 13 s for a 600 MB image (finding an image's place on the card no longer
    reads a sector of every cluster).
  - Linux kernels and other files loaded at the PC's start: a 2.9 MB kernel in 0.22 s instead of 2.1 s. Web
    downloads ~2x faster. (Card files are read with read(), not fread, which went 512 bytes at a time.)
  - New serial commands: `sdbench` (the card's raw read speed, reads only) and `loads` (the files loaded at the
    PC's start and how long they took). Serial `S` shows the prefetched reads.
- Smaller translated code (~20% less: 33 -> 27 bytes per x86 instruction on a Linux start), so more of it fits the
  code cache: a game's timed demo ~3% faster, a Linux file-listing workload ~13%, a text web browser's page ~10%,
  a graphical desktop's start ~1 s quicker.
- While Wi-Fi is on, the Tab5 checks its clock with pool.ntp.org (SNTP): when Wi-Fi comes up, then every 3 hours;
  the RTC is written when it is more than 2 s off. Only while the user has Wi-Fi on: nothing turns it on for this.
- Opening the Tab5's web page sets its clock and time zone from the browser's (screenshots' names, file dates on the
  card): the zone is sent as a POSIX TZ string worked out in the page (the browser's offsets and this year's
  daylight-saving changes), kept in NVS; the clock is written only when it is more than 2 s off. Serial `clock`
  still shows and sets them.
- tiny386 updated (to 2c1205c). Our fixes for AAM with 0, real-mode interrupts' stack, the 9-dot text's ninth column
  and the Sound Blaster's DMA are now tiny386's own (five patches fewer). New from tiny386: text mode drawn as a VGA
  shows it (blinking characters, the cursor's shape), the keyboard's scancode set 2, PS/2 mouse packets queued whole,
  and page protection that treats only CPL 3 as user level. After a reset the keyboard controller also forgets a
  half-received key code and a mouse packet waiting for room.
- Blinking text (attribute bit 7) blinks, at half the cursor's rate.
- Timings measured against 1.5.0 on the Tab5 show no change beyond run-to-run noise (~1-3%): two games' timed
  demos, a graphical desktop's start and two of its programs, Sprig Linux's start and a file-listing workload.
- Built with the M5Stack board package m5stack:esp32 3.3.10, M5Unified 0.2.29 and M5GFX 0.3.0 (before: 3.3.9, 0.2.26,
  0.2.36). The licenses in the repository now include the LGPL 3.0 (with the GPL 3.0) for patch 0027's change to
  tiny386's SeaBIOS patch.

## 1.5.0 (2026-11-05)

Screenshots from a camera on the side panel, the Tab5's clock, and faster Linux programs. The firmware image with
its notices and corresponding source, as for 1.4.1.

- **Screenshots**: a camera on the right side panel (a retro camera drawn in a window between the CD-ROM tray and
  the battery; the right panel's windows now line up with the left panel's keys). A tap saves the PC's picture on
  the card as a PNG in `screenshots/`, named by the day and that day's count (`2026-11-05_001.png`), at the
  picture's own size, as the PC drew it. The camera's flash lights up, then its light shows green (saved) or red
  (not saved). Encoded as it is written (no copy of the whole file in
  memory), in a task beside the PC's: ~0.3 s for 800 x 600. Serial `shot` does the same.
- The Tab5's clock (its RTC) sets the time at the start: file dates on the card, screenshots' names. Serial
  `clock` shows it, `clock YYYY-MM-DD HH:MM:SS` sets it (UTC), `clock tz <POSIX TZ>` sets the time zone for local
  dates (kept). The PC's own clock (CMOS) now has the date too, in UTC.
- The emulated CPU's translator finds the code of indirect jumps (returns, jumps and calls through a register or
  memory) more often without a trip through its dispatcher: its jump cache, in the same 16 KB, holds two entries per
  set, and the address's high bits are folded in before the hash. Linux programs that make many such jumps run
  faster: the lynx web browser lays out a large page ~4.5% sooner (18.2 -> 17.4 s for a 424 KB article). Timings
  under DOS and Wi-Fi transfers are unchanged.
- Serial `codec`: the speaker codec's (ES8388) registers and the amplifier's state; serial `spk restart`: the codec
  set up again (an orderly power-down, then reset and configured as at the start, its state machines started
  again), the PC and its sound running on. For the rare starts after which all sound crackles (a codec left running
  by a restart or a flash starts again from where it was): `codec`, then `spk restart`. Serial `i2c <addr> <reg>
  [<value>]` (hex): read or write a register on the internal I2C bus.

## 1.4.1 (2026-11-02)

PAUSE dims the PC's picture instead of the backlight. The firmware image with its notices and corresponding source,
as for 1.4.0.

- Paused, the PC's picture is dimmed (each colour halved) and left as it was, a text mode's cursor no longer
  blinking; the backlight stays at the brightness setting (it was a quarter of it, the side panels included). The
  picture comes back in full when the PC goes on.

## 1.4.0 (2026-11-02)

A CD-ROM tray on the side panel (the disc changes while the PC runs), and fixes: the keyboard and mouse after RESET,
a DOS extender's real-mode calls, the DMA controller's decrement mode, serial checks for the speaker. The firmware
image with its notices and corresponding source, as for 1.3.0.

- A PC reset (a reboot, the RESET button) resets the keyboard controller, the keyboard and the mouse too, as a real
  board's reset does. After RESET, a mouse moved while Linux started left it with no keyboard and no mouse: the mouse
  was still reporting from before the reset, its data piled up, and Linux, finding more than 16 bytes waiting, took
  the controller for absent ("i8042: No controller found") (vendor/patches/0022).
- A CD-ROM tray on the right side panel, between the lights and the battery: the disc's name; a tap opens a dialog
  with the `.iso` files at the card's root and "No disc", **Insert** / **Eject**. The disc changes while the PC runs
  (the PC is told the medium changed, as by a real drive) and is saved in the machine's settings file (its `cdX`
  line), so it stays in the drive across restarts. The right panel's three windows (lights, CD tray, battery) are
  one size. Every machine has a CD-ROM drive now: its settings file's, or an empty one as `cdc` (`cdd` if `hdc` is
  taken); a disc not on the card leaves the drive empty instead of removing it. FreeDOS installs keep their CD-ROM
  driver (`CDROM.BAT` no longer gets a `rem`). Serial `cd [<file>.iso | -]`. tiny386's drive gets empty drives,
  "medium not present" with no disc, and a medium-change notice reported once (FreeDOS's CD-ROM driver never asks
  for it, and the drive stayed "not ready") (vendor/patches/0021).
- A real-mode interrupt (hardware ones too) changes SP only, as on x86: it set ESP to (ESP - 6) & 0xffff, clearing
  ESP's upper half, which a DOS extender's real-mode calls can keep a value in (vendor/patches/0019; sent to
  tiny386 upstream with the AAM, 9th-column and Sound Blaster DMA fixes).
- The DMA controller's decrement mode transfers downwards from the current address, as the 8237: reads overwrote
  half their bytes instead of reversing them, and with the Sound Blaster's shorter reads (1.3.0) a sound played that
  way would have come out wrong; writes scrambled the buffer they came from (vendor/patches/0020, also upstream).
- Serial `S` shows `peak`, the loudest sample the PC played since the last `S`; serial `beep` plays a tone through
  the speaker without the PC and shows the amplifier's enable bit. If the PC plays (a high peak) but nothing is heard,
  even the beep: switching the Tab5 fully off and on again has brought the speaker back (restarts leave its codec and
  amplifier powered).

## 1.3.0 (2026-11-01)

Side panels beside the PC's picture (buttons and lights, as on a PC's case), ISO installs, a faster translator with a
larger code cache, and fixes (FreeDOS EDIT under JemmEx, the card under Wi-Fi traffic, the speaker, thin lines across
pictures). The firmware image with its notices and corresponding source, as for 1.2.1.

- **Side panels** beside the PC's picture, as on a PC's case: POWER (held a second: the PC off, its picture gone and
  its sound stopped; a tap: on again, a cold start), RESET (held a second), PAUSE (the backlight dimmed, the sound
  stopped) and SETUP (the settings panel) on the left; the power light, the disk light and the battery on the right.
  A ring fills around POWER's or RESET's icon while held; short taps do nothing while the PC runs. Drawn with LVGL
  (anti-aliased) as two displays of their own, only where something changed: programs run as fast as without them.
- The PC's picture is always 4:3 (960 x 720 at most); the settings panel's picture-shape switch is now **Side
  panels** (off: black margins, part of the touchpad).
- The PC off is a state of its own: when its system powers it off (APM) the firmware no longer stops for good, and
  POWER turns it on again. Paused or off, the sound is silent (a held note went on before).
- Battery: a pack counts as present only after a minute without a low reading (with none fitted, the charger's cycle
  showed a full pack for a moment now and then).
- The translator brings dead translations back: each block keeps the x86 bytes it was translated from, and when the
  same code is at the same place again (a program loaded where it was before, code a program patches and puts back)
  the old translation is used instead of a new one. A dead block's entry jumps out while the links into it stay, for
  when it lives again; the links of dead blocks are used again; a large write cleans up its pages once. Installing
  FreeDOS (its command shell swaps itself out and back for each program the installer runs, ~4500 blocks a second
  died and were translated again, the code cache emptied every 5 s): the copy 578 -> 495 s.
- A short conditional jump whose opcode a program rewrites as it runs (a game's ray caster, for every ray) reads it
  where it runs instead of being translated again; writes to code that invalidate nothing skip the search for blocks.
  That game: 40-41 -> 42-46 fps.
- 16-bit addresses that are a constant alone take 1 or 2 instructions instead of 5.
- With paging, translations ~30% smaller (70 -> 49 bytes an x86 instruction): a read's or write's slow path, pushes
  and pops through shared routines. A graphical desktop starts 4% faster and its applications 7-12%; a Linux
  workload 10-16%. The indirect jump cache's slot by a multiplicative hash: Linux's console prints 5-7% faster.
- Sound Blaster: its DMA reads only what fits in its buffer (it read up to 512 bytes and dropped them while the buffer
  was full: up to 3% of the time while digitized sound played). vendor/patches/0017.
- The installers download in 256 KB pieces, not 16 KB (each piece a round trip to the server): FreeDOS 1.4's 17 MB
  in ~40 s instead of ~5.5 min; a Sprig Linux install, all of it, in under a minute.
- Serial `text`: the screen's text in a text mode; `stap <x> <y> <ms>`: a press on the side panels (for tests).
- The card's file system sectors go through a buffer of the firmware's own in PSRAM: left to the card's driver, each
  took a little DMA-capable internal RAM, of which Wi-Fi leaves only ~3 KB, and with traffic on the web page that
  ran out (a file not created, a folder listed empty, as if the card had gone). An upload refused unread (over
  256 KB) closes its connection (its data held Wi-Fi's receive buffers). The code cache leaves the PSRAM meant for
  Wi-Fi, uploads and the disks again (the revival tables were left out of its sizing).
- The speaker starts once, when the Tab5 starts, and stays; silence switches only its amplifier off. Started with
  each sound, it took a little DMA-capable internal RAM each time, which Wi-Fi can leave too little of: the sound
  failed to start and came out as noise (a graphical desktop's start and exit sounds, with Wi-Fi on).
- No more thin dark lines left across a picture drawn from the bottom up (a graphical desktop's startup logo, about 2
  starts in 3): the PPA's scaling filter mixes the line above a group of 16 picture lines into the group's first
  panel line (and the line below into its last), so a group is drawn again when the line next to it changed, not
  only its own lines.
- The translator's code cache takes the PSRAM free when the PC starts, less 1.5 MB kept for Wi-Fi, uploads and
  disks: 3 to 8 MB instead of 3 MB (about 5.5 MB for a PC with 16 MB of RAM), with a block in its tables per 256
  bytes of it. Programs with a lot of code empty it less often: a graphical desktop's applications start 15 to 20%
  faster (programs whose code fitted in 3 MB run as before, within 1%). Room for it: M5GFX's second frame buffer,
  which the panel never shows, is given back (1.8 MB); the settings panel draws with one buffer instead of two (it
  waited for each anyway); the translator's page map takes 128 KB instead of 1 MB (the MMU maps its part for
  addresses above 256 MB, all "not RAM", onto one shared page).
- The translator's two biggest functions are compiled for size: its code runs from flash, and translating mostly
  waits for it there. A block takes about 10% less time to translate (Linux starting: 47 -> 43 us a block).
- The Machine frame's **ISO**, beside **DOS** and **Linux** (as the three now read): a new machine that starts from
  an installer CD's `.iso` at the card's root, chosen in the dialog, with an empty 512 MB `C.IMG` (no download, no
  Wi-Fi needed); it starts from C: once the installer has put a system there. Serial: `install iso <name> [<file>]`.
- README: no longer says the translator is off while an installer runs (it has been on since 1.1.0).
- The translator makes fewer moves: MOV between 32-bit registers as one move (was two); a shift of a 32-bit register
  by a constant whose flags aren't read, as one instruction (was three); an address [base+index] without a
  displacement without an extra add.
- REP MOVS and REP STOS are translated: when both sides are plain RAM (the destination without translated code),
  each within a page, forwards, the copy or fill is one call (memcpy, or element by element where the destination
  overlaps the source after it, as the CPU does); with paging each side's page comes from the fast path's TLB. Before,
  every one went to the interpreter. 32-bit DIV and IDIV of a 64-bit EDX:EAX (16.16 fixed-point divides) are
  translated too (a zero divisor or a quotient that doesn't fit: #DE from the interpreter, as before); they left the
  block every time. A 3D game's timed demo ~5% faster; Linux's gunzip ~4%.
- The instructions run in place are counted by opcode only once asked for (the count cost every one a little).
- Side panels: the power and disk lights keep their colour, dim, when off, as a real LED's lens; the battery icon is
  grey (red at 15% or less), no longer green.
- The settings panel's dialog (a Wi-Fi password, a new machine's name) is as tall as what it shows: ISO's buttons
  ran past its bottom edge, its title and hint past its right edge. Titles "Install DOS / Linux / ISO: machine name".
- Fix: a translated far JMP or CALL in virtual-8086 mode with paging (DOS under a memory manager such as JemmEx or
  EMM386), to code in another page, went on with the old code segment's base and ran whatever was translated at
  that offset in the calling segment. FreeDOS's EDIT under JemmEx (the FreeDOS installer's default) stopped with
  "exception 06" almost every time it started after the first; now 8 starts of 8 run. (Since 1.0.0.)
- Text modes are drawn 8 dots wide by default (640 x 400, scaled 1.5 to the panel) instead of 9 (720 x 400, scaled
  4/3): shaded backgrounds (FreeDOS EDIT's desktop) showed vertical stripes. `vga_force_8dm = 0` in a machine's ini
  brings 9-dot cells back. With 9-dot cells, only the box-drawing characters C0h-DFh repeat their 8th column in the
  9th, as on the VGA; the shades B0h-B2h no longer get a doubled dot in every cell (vendor/patches/0018).
- Side panels: POWER or RESET held, the settings panel opened by a key before the second was up and the finger lifted
  while it was open: the hold fired once the panel closed (the PC off or reset). Opening the panel now forgets the
  press. Pause and Resume in the settings panel silence and restore the sound at once (Resume used to leave the PC
  silent until the panel closed, Pause to leave held notes playing), and the panel has its full brightness when
  opened while the PC is paused. Serial `S` shows "(silenced)" and the backlight.

## 1.2.1 (2026-10-28)

The empty card's settings panel with the Machine frame alone, and README updates. The firmware image with its
notices and corresponding source, as for 1.2.0.

- The settings panel on an empty card: no FreeDOS frame in place of the sliders any more; the Machine frame's
  **Install DOS** and **Install Linux** set up the first machine, as any other (its list reads "(none yet)"). The
  offer to start the PC from an installer CD's `.iso` at the card's root went with the frame (the README says how to
  set that up by hand); a machine set up that way by 1.2.0 still finishes its install as before.
- README: a screenshot of Sprig Linux starting; the empty card's panel.

## 1.2.0 (2026-10-28)

Machines by name, with DOS and Linux installed from the settings panel; a faster fast interpreter; fixes. The firmware
image with its notices and corresponding source, as for 1.1.0.

- `LICENSE` holds the plain MIT text (the list of third-party material is in `THIRD_PARTY_NOTICES.md`).
- Machines: the settings panel's **Machine** frame lists `default` (`/tiny386.ini`) and the machines named N
  (`/tiny386-N.ini`, their files in `/N`), and restarts into the one chosen, which stays chosen through every restart.
- **Install DOS** and **Install Linux** make a named machine: FreeDOS 1.4 (its own installer), or the latest
  [Sprig Linux](https://github.com/yejun/sprig-linux) release, every file checked against its checksums (installing
  it again with the same name updates its kernel, keeping its files). The Tab5 restarts into an install mode for it,
  with no PC running (all the memory free), then into the new machine. The empty card's **Install FreeDOS 1.4** asks
  for a name too.
- The fast interpreter (used with the translator off, and by the translator for what it leaves) is about 1.5 times
  as fast: its handlers in 16-bit, 32-bit and generic copies, cheaper memory and window checks, and pre-decoded
  blocks (`t386_fast_pd.h`; serial `pd`, `pd 0|1`), kept in the translator's code cache while it is off. A game's
  built-in benchmark with the translator off takes about 35% less time.
- A program that goes wild no longer takes the Tab5 down: an interrupt or exception that can't be delivered becomes
  a double fault, and if that fails too, a PC reset (a triple fault, as a board does); tiny386 aborted there.
- AAM with an immediate of 0 raises a divide error (`vendor/patches/0016`); it divided by 0.
- Fast interpreter fixes: MOVS from video memory with a null ES raised no #GP; a real-mode INT whose stack overlapped
  the vector table read the vector after pushing; exceptions in its handlers left the instructions before them out of
  the instruction count; pre-decoded blocks at addresses 0-2 missed stores into them, and code going to another page
  at every block (a loop over a page boundary with paging) didn't return to service devices.

## 1.1.0 (2026-10-26)

The PC's network, a faster translator (Linux too), VBE graphics modes, a DOS-era settings panel and web page, and
fixes. Firmware images with their notices and corresponding source, as for 1.0.0.

- The PC's network card (NE2000, port 300h, IRQ 9) is connected while Wi-Fi is on: a network of its own inside the
  Tab5 (192.168.77.0/24, the Tab5 at .1 with a DHCP server), routed to the Wi-Fi network with address translation;
  ports 2222, 2323 and 8080 of the Tab5 lead to the PC's 22, 23 and 80. Serial `net` shows the card's state.
- One lock for the SD card: the PC's disks (raw access) and FatFs (the web page, the settings panel) each had their
  own, and a command sent while the card was busy with the other's could time out, so a web download could end
  early. Downloads that fail now close the connection (the browser reports an error, not a shorter file).
- The translator: more instructions translated (SHLD/SHRD by CL and in memory, BSF/BSR, BT/BTS/BTR/BTC in memory
  with the bit number in a register, BSWAP, RDTSC, CMPXCHG, XADD, FWAIT); a bigger table of translated blocks; in
  protected mode with DS, ES and SS based at 0 (flat), their bases aren't added to every address. The fast
  interpreter computes the carry flag inline.
- tiny386 fixes (`vendor/patches`): CMPXCHG set the flags of destination - accumulator instead of accumulator -
  destination (0014); 64-bit integers and 80-bit values copied through the FPU (FILD/FISTP, FLD/FSTP) lost bits
  beyond a double's 53 (0015).
- The translator's description (README, `docs/NOTES.md`): it handles paged protected mode too.
- The PC's picture at 4:3, as a monitor showed every mode (the default): text, 320 x 200 and 640 x 350 graphics fill
  the panel's height like 640 x 480 (at most 960 x 720). A switch in the settings panel, or serial `aspect 43|square`,
  goes back to square pixels. Fixed with it: the last lines of a picture whose height isn't a multiple of 16
  (640 x 350) weren't redrawn, and the black around a picture was cleared on the wrong side upside down.
- tiny386 at upstream 1a8f1e0 (was d81e225), which has the task-switch and timer-mode fixes (patch 0011 and
  `t386_pit_fix.h` dropped) and VGA, PS/2, ATAPI and floppy fixes; patches 0002, 0004 and 0007 rebased onto it.
- Disk images that lie in pieces on the card (copied onto a card in use) are read and written as card sectors too,
  through a list of their pieces made at startup, instead of through FatFs, which walked the file's cluster chain on
  every backward seek. Reading a 3 MB file from an image in 590 pieces took 2.6 s instead of 85 s.
- Video memory in the VGA's other write modes is written without tiny386's callbacks: write mode 0 with rotation,
  set/reset, a logical operation or a bit mask, and write modes 2 and 3, by translated code itself, and read mode 1
  (colour compare) by the fast path. Twenty fills of the 640 x 480 x 16 screen with set/reset or write modes 2 and 3
  take about 6-7 BIOS ticks instead of 16-17. Writes go nowhere while the misc output register's RAM enable bit is
  clear, as in vga.c.
- VBE modes up to 1024 x 768 (were 720 x 480): 800 x 600 and 1024 x 768 with 256 colours, 32K and 64K, 800 x 600
  with 16M too (2 MB of video memory), drawn at their own size and scaled onto the panel by the PPA (1024 x 768 at
  960 x 720). tiny386's renderer cut off what lay beyond 720 x 480. The 1024 x 768 buffer (1.5 MB) is taken when
  there is the memory, else VBE modes stay at 720 x 480.
- What VBE modes' writes change (through the linear frame buffer or the 64 KB window) is marked in 2 KB pieces, and
  only those lines are read again: checking a still 1024 x 768 x 16 picture for changes takes 0.1 ms a frame instead
  of 15 ms.
- The copy of video memory each tiny386 refresh reads is 256 KB, not all of it: 1.3 MB more memory free.
- tiny386.ini [pc] ne2000_irq: the network card's interrupt (9 unless set; 3, 5, 7, 10, 11 or 15). Some NE2000 drivers
  don't work on 9, the second interrupt controller's line that stands in for 2.
- The linear frame buffer is mapped by the fast path's TLB straight to video memory, as RAM is: reads by translated
  code and the fast path at RAM speed, writes without a page walk and tiny386's callbacks (still marked for the
  screen). Its place comes from pc.c's BAR callback.
- The settings panel and the web page in a DOS-era look: the panel like a BIOS setup screen in a pixel font drawn
  at 2x3 and 3x4 (UNSCII), the web page like a DOS file manager.
- The settings panel's Wi-Fi switch moves as soon as it is tapped (it waited for Wi-Fi to start, a few seconds),
  with "Switching Wi-Fi on ..." meanwhile; its label toggles it too, and the switches take taps around them. After
  switching Wi-Fi on, the networks are scanned once it has connected (the list said to switch Wi-Fi on).
- A 2D engine for the linear frame buffer on port F1E0h (fill, copy, monochrome expansion, `src/t386_accel.h`), for
  a Linux guest whose vesafb uses it: its graphics console prints twice as fast.
- Linear frame buffer writes: a page is marked for the screen once per refresh, at its first write, then written at
  RAM speed until the next refresh (before, every write went through the TLB's slow path to mark its piece).
- The translator: jumps between blocks in different pages, and blocks whose last instruction runs into the next
  page, are linked (serial `jit xlink 0` turns that off). Translated code leaves for the dispatcher
  when tiny386 empties its TLB in place (INVLPG).
- tiny386 at upstream 003c266 (was 1a8f1e0): FXCH without losing precision, VGA line compare and pel panning,
  linuxstart's `vga=` option; patches 0002, 0013 and 0015 rebased (0015 now only the 80-bit moves).
- The translator's code sync writes back and drops cache lines twice, as ESP-IDF's own version of the write-back
  routine does (this build linked the ROM's). With one pass, new code occasionally ran as first emitted, before its
  jumps were patched: the rare stops in long runs of programs that redraw the whole screen. A 4-minute game demo 20
  times over and a DOS stress loop for 44 minutes ran without one (before, a stop within a few runs).
- FreeDOS's installer runs with the translator on again (it ran with it off after two of five installs had stopped
  partway, from the code sync above): copying took about 8 minutes.
- Restarts (the web page's, the installer's) no longer lose the SD card now and then: after a restart with the PC
  running from the card until just before, the card was sometimes missing (the PC started without disks) or the
  start hung, until the Tab5 was switched off; 3 in 30 restarts. The Tab5 now restarts through deep sleep, a fuller
  reset (30 of 30 found the card and Wi-Fi), and once more that way if the card is missing after a panic.
- Settings panel: the battery's state fits its title bar ("Charging 82% - ~0 h 37 min to full"); it took two lines,
  the second cut off. Volts and milliamps stay in the serial and web status.
- `tools/fetch_vendor.sh` applies ESP-Hosted's patch in a clone of this repository too: run inside another
  repository's work tree, `git apply` skipped the file and still reported success, so a build from a clone had the
  Wi-Fi link's driver unpatched (the 1.0.0 images were not affected).
- The PC's network is there from the start, Wi-Fi on or off (it started with Wi-Fi): with Wi-Fi off the PC still gets
  its address by DHCP, instead of its DHCP client waiting for a server that wasn't there (some systems stopped at a
  message about it). The DNS server handed out is now the Tab5 itself, relaying to the Wi-Fi network's DNS server of
  the moment, so names resolve on a lease taken before Wi-Fi was on or before it joined another network; with Wi-Fi
  off, lookups fail at once. Network setup failures leave the card unconnected instead of half set up.
- Serial `ptap x y` (a tap on the settings panel) and `mev dx dy buttons` (a PS/2 mouse event), for testing.

## 1.0.0 (2026-10-22)

The first public release: the source code, and firmware images with their notices and corresponding source (see
`docs/DISTRIBUTION.md`). No SD card images.

- A 386/486 PC on the M5Stack Tab5, built on tiny386 (pinned commit, with the patches in `vendor/patches`): VGA,
  PS/2 keyboard and mouse, Sound Blaster 16, AdLib, PC speaker, IDE hard disks, CD-ROM images, floppies, SeaBIOS.
- A fast interpreter and a translator to RISC-V code in front of tiny386's own CPU (see `docs/NOTES.md`).
- First start on an empty card: downloads FreeDOS 1.4 and runs its installer, or starts an installer CD image from
  the card; then sets the PC up to start from `C.IMG`. `tools/make_sdcard.py` prepares a card on a computer instead.
- The Tab5 Keyboard, USB keyboards and mice, and the touch screen as a touchpad.
- Copying files over Wi-Fi from a browser (the SD card and the PC's disks); `tools/upload.py` from a shell.
- The settings panel: Wi-Fi, brightness, volume, touchpad speed, pause and reset.
- The serial console: status, screenshots (`tools/shot.py`), commands.
