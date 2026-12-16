# How the port works

This document explains how Mario Tennis (N64, USA, game code `NM8E`) runs natively on a PSP: how the game's code
gets from the ROM into an EBOOT, what replaces the N64's operating system and hardware, how pictures and sound
are made, how the speed was found and measured, and which problems were met on the way and how they were solved.
It is a map of the code and a summary of the development journal, [`NOTES.md`](../NOTES.md), which keeps every
measurement in the order it was made. Ad hoc play has its own document, [`docs/ADHOC.md`](ADHOC.md); the log
format is in [`docs/LOG.md`](LOG.md); building step by step is in [`docs/BUILDING.md`](BUILDING.md). For using
this project as a template for another game, see [`docs/PORTING-OTHER-GAMES.md`](PORTING-OTHER-GAMES.md).

Builds are named by the commit ids of the development history (for example `a5b0b63`, `f3e0df0`, `cc58348`), as
the notes name them. The published history carries them under new ids: see [BUILD-IDS.md](BUILD-IDS.md).

Nothing from the game (code, data, assets, generated C) is in this repository. Everything generated from the ROM
lives outside it, and every player brings their own ROM.

Sections: 1 at a glance; 2 from the ROM to the EBOOT; 3 the runtime; 4 graphics; 5 audio; 6 performance; 7 ad
hoc; 8 testing and gates; 9 [problems met and how they were solved](#9-problems-met-and-how-they-were-solved);
10 [known limitations](#10-known-limitations).

## 1. The port at a glance

| | |
|---|---|
| Game | Mario Tennis (USA), 16 MiB ROM, CRC32 `4E9560F6` in .z64 byte order (checked at start) |
| Code | N64Recomp static recompilation: 2329 game functions in 44 C files (27 MB of C); the audio microcode recompiled by RSPRecomp |
| Base | [MarioTennisRecomp](https://github.com/Ieatzcrayonz/MarioTennisRecomp) (GPL-3.0, Windows): code layout, N64Recomp config, software-TLB header, notes on the game. Its runtime (N64ModernRuntime, RT64, the launcher) is not used |
| Target | PSP, developed and tested on a PSP-3000 running ARK custom firmware; psp-gcc 15.2, `-O2 -G0`, CPU at 333 MHz |
| CPUs | game code on the main CPU (Allegrex); the game's audio tasks on the second core, the Media Engine |
| Memory | runs in the standard 24 MB of user memory: 4 MiB of N64 RAM, the ROM streamed from the Memory Stick through a 2 MiB cache, ~4.3 MB free while playing |
| Graphics | the game's F3DEX2 display lists interpreted on the CPU and drawn by the GE; 480x272 with a wider 3D field of view |
| Sound | the game's own audio microcode rewritten in C, bit-exact, on the Media Engine; stretched to real time without changing pitch |
| Multiplayer | two PSPs over ad hoc Wi-Fi in input lockstep (singles, and doubles with two humans and two computer players) |
| Test build | the same runtime and game code on macOS (`make host`), with a software stand-in for the GE |

## 2. From the ROM to EBOOT.PBP

```
ROM (.z64)
  |  upstream tools/gen_symbols.py (symbols, sections, overlays)
  |  N64Recomp (build/mt.port.toml = upstream mt.us.toml + recomp/hooks.toml)   RSPRecomp (aspMain.us.toml)
  v                                                                             v
RecompiledFuncs/funcs_*.c, recomp_overlays.inl                              rsp/aspMain.cpp
  |  tools/regs_local.py  (XFORM=1: 32-bit register locals, $sp fast path,     |
  |                        32-bit divisions, native float routines)            |
  v                                                                             |
build/xform/.../funcs_*.c + include/recomp.h, mode32.h, mode64_*.h, mt_decls.h  |
  |  psp-gcc -O2 -G0           src/*.c runtime, src/xlat_psp.S, src/audio_rsp.cpp <-'
  v
build/psp/mt.elf -> mt.prx ----------------------------------------------+
tools/me (mt_me.prx, kernel module) -> tools/make_psar.py -> data.psar --+--> pack-pbp --> EBOOT.PBP
PARAM.SFO (mksfoex), art/ICON0.PNG, art/PIC1.PNG -------------------------+
```

### 2.1 Folder layout

The Makefile expects this repository next to things it never commits (all overridable: `ROM=`, `GEN=`, `PY=`,
`PSPDEV=`):

```
<parent>/
  Mario Tennis (USA).z64   the ROM (ROM=), for make gen, make eboot-rom and make run-host
  MarioTennisRecomp/       upstream clone, unmodified; RecompiledFuncs/, rsp/aspMain.cpp, build_assets/ are generated here
  N64Recomp/               N64Recomp at c1a6dc9 (the commit Zelda64Recomp pins) with upstream's patches/n64recomp-mario-tennis.patch
  .venv/                   Python with rabbitizer (for upstream's gen_symbols.py)
  port/                    this repository
```

N64Recomp builds on macOS with one fix: Apple clang 17 rejects fmt's consteval format strings, so it is
configured with `-DCMAKE_CXX_FLAGS=-DFMT_USE_CONSTEVAL=0`.

### 2.2 Generating the C (`make gen`)

1. Upstream's `tools/gen_symbols.py` reads the ROM and writes the code layout: main (fixed at `0x80031000`),
   about 25 overlays, 13 modules at `0x80200000`, 17 "window" modules at `0x10000000` and one TLB-mapped module
   at `0x50000000`, compressed with Camelot's LZ format. Upstream's `check_branches.py` (5 violations expected)
   and `find_spins.py` (2 busy-wait loops) run as upstream's flow expects.
2. `tools/port_toml.py` writes `build/mt.port.toml`: upstream's `mt.us.toml` (loader hooks, instruction patches;
   its paths made absolute) followed by the port's own hooks, [`recomp/hooks.toml`](../recomp/hooks.toml).
   Upstream's file stays as upstream has it.
3. N64Recomp writes `RecompiledFuncs/funcs_*.c` and `recomp_overlays.inl` (the section table).
4. RSPRecomp writes `rsp/aspMain.cpp`, the game's audio microcode as C++ (2021 lines).

The compiled game code leaves about 100 symbols undefined: that list was the runtime's to-do list. About 70 are
libultra calls (threads, message queues, VI, PI DMA, AI, SP tasks, controllers, EEPROM, TLB); the rest are the
TLB helpers, the overlay loader hooks (`mt_loader_begin`, `mt_on_segment_loaded`, `section_addresses`,
`get_function`), `mt_spin_yield` and a few upstream extras (`mt_cull_x_scale`, `mt_wide_aspect_bits`,
`mt_check_range`, ...). [`include/mt_decls.h`](../include/mt_decls.h) declares them and is force-included into
every file.

### 2.3 Transforming the C for a 32-bit CPU

N64Recomp models a 64-bit MIPS: every register is a `uint64_t` field of `recomp_context`. On the 32-bit Allegrex
each access was two loads or stores, and since the registers lived in memory GCC could keep nothing in its own
registers across the game's RAM stores. Yet the whole game has only about 110 doubleword instructions.

[`tools/regs_local.py`](../tools/regs_local.py) rewrites each generated file into `build/xform/` (the Makefile
runs it on every file). Per function:

- **Registers become locals**, 32-bit except in the 11 functions that use 64-bit instructions (recognised from
  the MIPS mnemonics N64Recomp leaves in comments), which keep `uint64_t` locals and switch the register macros
  with [`include/mode64_begin.h`](../include/mode64_begin.h) / [`mode64_end.h`](../include/mode64_end.h)
  ([`mode32.h`](../include/mode32.h) is the default). `ctx` itself stays 32-bit: the o32 ABI never keeps a
  64-bit value in a register across a call.
- **A data-flow analysis** over the function's gotos, if blocks and jump tables decides which locals to store to
  `ctx` before each call and return, and which to load after a call: about 5 stores and 4 loads per call instead
  of all of them.
- **FPU registers** get the same treatment (649 functions; 7 that reach odd registers through `ctx->f_odd` keep
  theirs in `ctx`; a register used only as a 32-bit float syncs only its low word).
- **`$sp`-relative accesses skip the TLB check** (36.7% of all memory accesses in the source: 31,221 of 90,932).
  They become `MEM_SW(spb, off)` and friends, `spb` being the host address of `$sp`, hidden from GCC by an empty
  asm (without it GCC folded the frame size into every offset and built one pointer per stack slot). Each such
  function checks `$sp` once on entry (`MT_SP_CHECK`: a word-aligned KSEG0 address, else a fatal error).
- **32-bit divisions** stay 32-bit (N64Recomp emits a 64-bit division, a libgcc call on the PSP), with the N64's
  results for a zero divisor (`MT_DIV32`); the generated code is built with `-mno-check-zero-division`.
- The RAM base (`rdram - 0x80000000`) is computed once per function.
- **Native float routines**: the ten hottest small float routines (the `NATIVE` list: `guMtxCatF`
  `func_80046B60`, identity, translate, point times matrix, normalize, float to 16.16 matrix, the game's
  polynomial sine and cosine, two rotation-matrix builders) are renamed `func_X_orig` and `func_X` calls
  `mt_native_X` in [`src/native_math.c`](../src/native_math.c). Those do the same single-precision operations in
  the same order (`-ffp-contract=off`), write the same words to RAM (including what the original leaves below
  `$sp`) and fall back to the original for a pointer outside KSEG0. `guMtxCatF` went from ~1,250 PSP
  instructions per call (a TLB check on each of its 128 loads and 32 stores) to ~470.

`XFORM=0` builds N64Recomp's output unchanged and `NATIVE=0` builds without the natives: every transform was
accepted only if the game's RAM stayed byte for byte the same (RDRAM hashes every 5 emulated seconds under
scripted input, e.g. 37 of 37 identical over 3 emulated minutes).

[`include/recomp.h`](../include/recomp.h) is upstream's generated header with the PSP's changes: `gpr` is
`uint32_t`; the `__int128` multiply is done in 32-bit pieces (`DMULT`/`DMULTU`); 64-bit divisions
(`DDIV`/`DDIVU`) give the N64's results for a zero divisor instead of reaching libgcc's `break 7`; the software
TLB (`mt_xlat`, section 3.3); the stack macros; and host diagnostics (`MT_MEMCHECK`, `MT_DIVCHK`).

### 2.4 Compiling and packing

Generated code: `psp-gcc -O2 -G0 -mno-check-zero-division -fno-strict-aliasing -DNDEBUG` (RDRAM is accessed
through casts of a byte pointer; `NDEBUG` removes N64Recomp's per-instruction float-register asserts). The first
compile was 9.2 MB of code; the transforms brought it to about 5.1 MB (path in section 6.2). The program is
linked as a PRX (`prxspecs`, `psp-fixup-imports`, `psp-prxgen`).

`pack-pbp` assembles EBOOT.PBP from:

- `PARAM.SFO` (`mksfoex -d MEMSIZE=1`: asks for the extended memory, which the tested setup did not grant, see
  section 3.3);
- `ICON0.PNG` / `PIC1.PNG` from `art/` (`local-art/`, not in git, wins for the personal build);
- `DATA.PSP`: `mt.prx`;
- `DATA.PSAR`: the port's own container, written by [`tools/make_psar.py`](../tools/make_psar.py): `MTENPSAR |
  u32 count | count x {tag[4], offset, size} | payloads (16-byte aligned)`, with `MEK1` = `mt_me.prx` (the Media
  Engine module, always), and in personal builds only `ROM1` = the ROM and `CRC1` = its CRC32 computed at build
  time.

| Command | Output | What it is |
|---|---|---|
| `make` | `build/psp/EBOOT.PBP` | looks for the ROM (any `.z64/.n64/.v64`) next to the EBOOT; the one to share |
| `make eboot-rom` | `build/psp/with-rom/EBOOT.PBP` | ROM inside (`ROM1` + `CRC1`): personal use only, never share it |
| `make release` | `build/release/` (both) | `LOG=0`: no `log.txt` |
| `make psp-prof` | `build/psp-prof/` | profiling build, XMB title "Mario Tennis (profiling)" |
| `make psp-trace`, `host-trace` | | each function's first call and each thread's last 64 calls (needs N64Recomp output generated with trace hooks) |
| `make host`, `run-host` | `build/host/mt_host` | macOS test build (`-O1`) |
| `make host-asan`, `host-memck`, `host-divchk` | | runtime under ASan/UBSan; game accesses past its RAM logged; game float divisions by zero logged |

Storing `CRC1` made the ROM-inside EBOOT start 3 s faster: the PSP no longer reads all 16 MiB at every start to
check it (a ROM file next to the EBOOT is still read once through to compute its CRC32). A cut-short EBOOT is
caught by its size. Both EBOOTs then read the ROM the same way, from a file (at the entry's offset for `ROM1`).

On the Memory Stick the game's folder holds `EBOOT.PBP` (and the ROM for the shareable build); the EBOOT writes
`eeprom.bin`, `log.txt`, `log_prev.txt` (the previous run's log) and, on its first run, `mt_me.prx` (section
5.3).

## 3. The runtime that replaces libultra and the N64

`src/` replaces N64ModernRuntime (C++, host threads) with plain C. The same files run on the PSP and on the Mac;
only the platform layer (`plat_psp.c` / `plat_host.c`) and the drawing backend (`gfx_gu.c` / `gfx_sw.c`) differ.

### 3.1 Threads and the scheduler ([`src/sched.c`](../src/sched.c))

- Each libultra thread is a real PSP thread holding a **baton** (`plat_baton`, a binary semaphore). Exactly one
  game thread runs at a time, chosen as libultra chooses: the highest-priority runnable thread, preempting at
  message sends. The thread state is mirrored into the game's `OSThread`.
- **Time is emulated.** When every game thread waits, pending RSP completions are delivered, then the clock
  jumps to the next event: a VI retrace (1/60 s) or a timer. The game therefore advances only on emulated
  events, identically on every machine. Two Mac runs with the same input give the same RAM hash every 5 seconds,
  and a PSP run gives the same hashes as a Mac run: what lockstep needs.
- **Real time only paces and measures.** Each VI is held back until its real time (a sleep). How late the last
  VI reached the game (`sched_late_us`) drives the frame skip (section 4.7). More than 100 ms behind
  (`MT_GIVEUP_US`), the time is let go: the game slows down rather than rushing.
- The game's two busy-wait loops (`0x80031D90` and `func_seg78_80100010`) call `mt_spin_yield` (hooks from
  upstream's config), which lets other threads and events run. 10 emulated seconds with no runnable thread is
  reported as a stuck game. Stacks are 64 KB a thread (`THREAD_STACK_KB`).

Game threads in the log: T1 idle, T3 audio library, T4 game logic, T6 controllers, T17-T19 the frame scheduler
(the renderer runs in T17; T18 carries the main CPU's part of the audio tasks).

### 3.2 libultra services ([`src/os.c`](../src/os.c))

- **PI**: `osEPiStartDma` copies from the ROM at once (`rom_to_rdram`); cartridge writes are ignored.
- **VI**: modes, x/y scale, swaps and retrace events; the renderer reads the mode to know what the TV shows
  (section 4.5).
- **SP**: `osSpTaskStartGo` sends graphics tasks to `gfx.c` and audio tasks to `audio.c`.
- **AI**: a model of the console's audio interface (section 5.4).
- **SI**: four controllers present from boot (the game counts them once, at boot, and its 2P-4P menu entries
  need them); controller 1 is the PSP's pad. No Controller, Rumble or Transfer Pak.
- **EEPROM** (16 Kbit): `eeprom.bin` next to the EBOOT, written by the background writer once per burst (the
  first boot's 119 block writes become one file write).
- Caches and interrupt masks are no-ops.

### 3.3 Memory

**The N64 RAM** is 4 MiB plus 64 KB (`RDRAM_EXTRA`: the TLB trash page, the cartridge handle the port returns
from `osCartRomInit`, and the ad hoc window's display list), allocated with `sceKernelAllocPartitionMemory`. It
is stored as N64Recomp does, little-endian 32-bit words (byte `a` at `g_rdram[a ^ 3]`), so aligned words copy
with `memcpy`; the ROM is kept in the same layout. Mario Tennis is a 4 MiB game (it touched nothing above
`0x340000` with 8 MiB), and `osMemSize` is set to 4 MiB. `MT_RDRAM_KB=8192` gives 8 MiB.

**Every load and store** of the recompiled code goes through `mt_xlat` (`include/recomp.h`):

1. The fast path, inline: `(a & MT_RAM_MASK) == 0x80000000`, the game's own 4 MiB in KSEG0: the address is used
   as is.
2. Anything else: `jal mt_xlat_stub` ([`src/xlat_psp.S`](../src/xlat_psp.S)) with the address in `$v1`. The stub
   preserves every register except `$at` (and `$ra`), so for GCC a memory access is not a call and nothing is
   spilled around it. It turns KSEG1 into KSEG0 and maps KUSEG pages through `mt_page_table` (one word per 4 KB
   page: `0x80000000 | physical page`, or unmapped; 2 MiB, shared with the C path); the rest goes to
   `mt_xlat_rare` in C, with the caller's `$ra`.
3. **The memory bound**: a KSEG0 address past the game's RAM and the port's area after it goes to the trash page
   (the "spare page") and is logged once per call site with the game code that made it. Until `f3e0df0` the fast
   path covered all of KSEG0, and a game bug that read 35 MB past the RAM reached whatever PSP memory followed
   (section 9).

**The TLB** ([`src/tlb.c`](../src/tlb.c), a port of upstream's `mt_tlb.cpp`): the game maps data (segment 2 at
`0x02000000`: 28 entries of 8 KB, contiguous) and code (the `0x10000000` windows, the `0x50000000` module) and
dereferences those addresses on the CPU. `osMapTLB` returns at once when the entry is unchanged (it is called
about 8,500 times a second, 69% of them with the mapping already there). In doubles the slow path still runs
about 250,000 times a second (~3% of the CPU).

**The memory budget.** `PARAM.SFO MEMSIZE=1` was not honoured on the test PSP-3000 (ARK), so the port runs in
the standard 24 MB of user memory, with a 1 MiB C heap and every large block taken from the kernel's partition
(`plat_alloc_big`):

| Block | Size |
|---|---|
| EBOOT code, data and static tables (`mt.elf`) | ~8.6 MB (8,995,484 bytes at `d8321ce`), including the 2 MiB TLB page table, the GE's 512 KB display list and the log's 256 KB ring |
| C heap | 1 MiB |
| N64 RAM | 4160 KB |
| ROM cache | 2048 KB |
| Texture cache | 2048 KB |
| Images drawn by the CPU | 768 KB |
| One frame's textures | 512 KB |
| Thread stacks | 8 threads x 64 KB |
| **Free while playing** | **4369 KB** (PSP log of `d8321ce`; `c4bc1d6`: 4368 KB) |

`tools/psp-mem/check.sh` predicts this number from the EBOOT's size before any PSP build (section 8).

### 3.4 Code sections and overlays ([`src/overlays.c`](../src/overlays.c))

N64Recomp emits a table of sections (main and every overlay or module) with each function's offset. Overlays are
LZ-compressed in the ROM and unpacked by the game's own loader (`func_80035CC0`); its hooks (upstream's config)
call `mt_loader_begin` / `mt_on_segment_loaded`, which register the section's functions at the address it landed
on in a hash table (vram to C function, 16,384 slots, open addressing). Sections overlapping the new one are
unregistered; a TLB-mapped module is registered at both its virtual and physical address. Indirect calls
(`jalr`, function pointers) go through `get_function`. The placements are part of the ad hoc session state
(`overlays_ser`).

### 3.5 ROM access and the Memory Stick ([`src/rom.c`](../src/rom.c))

- **Sources**: `ROM1` inside the EBOOT (personal build), else the first `.z64/.n64/.v64` in the EBOOT's folder.
  Any byte order; stored word-swapped like the RAM; size and CRC32 checked (for `ROM1` against `CRC1`).
- **Kept in memory** when 16 MiB are free, which never happens in 24 MB; so it is **streamed** through a 2 MiB
  cache of 16 KiB blocks, least recently used out (smaller caches are tried if 2 MiB is not there). Measured
  over 3 emulated minutes: 45,000 reads (98% the audio thread's 1 KB sample reads) touch 3 MB; the 2 MiB cache
  serves 99.3% of them. In matches 2-5 blocks a window miss; a 4 MiB cache would cut that by only 40%.
- **Direct `sceIo` reads under one I/O lock** shared with the log and the save writes: only one Memory Stick
  operation runs at a time, and every exit waits for the one in progress. A failed read is retried (five tries,
  the file reopened), then the game stops on a "Memory Stick read error" screen.
- Misaligned DMAs (the 2-byte-aligned sample requests) copy whole words built from two ROM words.

### 3.6 Input ([`src/plat_psp.c`](../src/plat_psp.c) `plat_pad`)

Cross = A, Square = B, L = Z, R = R, Triangle = C-up, Circle = C-right, Start and the D-pad as they are; the
analog stick with a dead zone of 24 (of 128), scaled to the N64's +-80.

### 3.7 The platform layer and its threads

[`src/plat.h`](../src/plat.h) is the contract: time, batons and threads, the background writer and the I/O lock,
the on-screen status, the pad, the Media Engine queue, sound out and datagrams.
[`src/plat_host.c`](../src/plat_host.c) implements it with pthreads for the Mac and adds the test hooks listed
in its header (scripted input `MT_PRESS="vi:buttons[/x/y],..."`, state save and load, game-RAM watch and poke,
...) and each thread's own instruction count (`plat_thread_instr`, for the simulation).

PSP thread priorities (a lower number runs first):

| Priority | Thread |
|---|---|
| 0x10 | `mt_flip`: puts finished frames on screen at their vblank |
| 0x11 | `mt_watch` (watchdog), `mt_cb` (HOME callback) |
| 0x12 | `mt_prof` (profiling builds: the 1 ms sampler) |
| 0x14 | `mt_audio`: feeds the SRC sound channel |
| 0x18 | `mt_writer` (log and save), `mt_net` (network), and the `SceNet*` stack threads when the PSP lets them move |
| 0x20 | the game's threads (0x31 while the network modules are loaded, 0x70 during the HOME exit) |
| system | `SceWlanMac`/`SceWlanHal` 0x27, `SceNetAdhocAuth` 0x30, the battery's thread 0x40 |

### 3.8 Boot ([`src/game.c`](../src/game.c))

What the cartridge's IPL3 and the game's boot stub do: copy ROM `0x1000` (1 MiB) to `0x80300000`; set the boot
variables at `0x80000300` (**`osTvType` must be 1, NTSC**: with 0 the USA game takes its wrong-region path and
loops on a black screen); clear memory; unpack main (Camelot LZ, `0x2AE10` bytes) to `0x80031000`; enter it with
`$sp = 0x803FF000` and the segment table's ROM offset in `$a0`.

### 3.9 Log, watchdog, crash reports and the exit

- `log.txt` lines go to a 256 KB RAM ring that a writer thread above the game writes out once a second, at once
  for an error, never more than 4 times a second (writes from the game thread froze the PSP for 100-300 ms in an
  earlier project). Every 300 VIs a PERF block gives speed, per-thread CPU, renderer and audio counters and the
  `RDRAM hash32` of the game's RAM (37-45 ms on the PSP, not counted as game time). Release builds (`LOG=0`)
  format and write nothing (an error's text still reaches the error screen) and hash the RAM only in an ad hoc
  session, where it is the desync check.
- A **watchdog** (0x11) looks four times a second: a GE unfinished for 1.5 s is logged and its queue cancelled
  (`sceGeBreak`), so a frozen GE no longer freezes the HOME menu; a game that has not moved for 4 s is logged
  (thread, renderer command, Memory Stick read in progress, Media Engine jobs) and the same text is drawn over
  the last picture: text on screen means the PSP still ran.
- **Crash reports**: `mt_me.prx` registers a default exception handler ([`tools/me/exc.S`](../tools/me/exc.S));
  a CPU exception in a user-mode thread saves the registers into the EBOOT's `mt_crash_blk`
  ([`src/me_share.h`](../src/me_share.h)) and returns into `mt_crash_entry`, which logs a `CRASH:` line.
- **HOME exit** (`safe_exit`): the Media Engine parked, the game threads down to 0x70, the I/O lock taken (a
  thread killed in the middle of Memory Stick I/O can leave the driver stuck until a restart), the network down,
  then the final report, the save, the log, the ROM closed, `sceKernelExitGame`.

## 4. Graphics

The renderer was written for this port: MK64 Portable's renderer is built around that decomp's `gfx_pc.c`, while
here the display lists come straight from the game's RAM. Its ideas, and those of Daedalus and the
SM64/MK64/SSB64 PSP ports, were applied where they fit.

### 4.1 The display-list interpreter ([`src/gfx.c`](../src/gfx.c))

`osSpTaskStartGo` hands each graphics task to `gfx.c`, which walks the F3DEX2 (fifo/xbus 2.08) list as the RSP
would (physical addresses, 16 segments) and **never writes the game's RAM**: drawing cannot change the game, so
a frame can be left undrawn and two PSPs stay identical (41 of 41 RAM hashes of a 210 s run match the build
without graphics).

- **Vertices** are transformed to camera space on the CPU (skinned models mix vertices loaded under different
  matrices in one triangle); lighting, texture generation and fog alpha as the RSP does; triangles crossing the
  near or far plane or leaving a 4x guard band are clipped on the CPU (the GE drops a triangle with any vertex
  outside its depth range). The backend applies the projection.
- **The colour combiner**: the GE has one texture stage with fixed functions, so each N64 two-cycle combiner is
  reduced to `texel * M + K` per channel, drawn as MODULATE, ADD, BLEND, DECAL or MODULATE with an approximation
  (logged). Each channel is worked out once per combiner state as base + slope from probes (every combiner of
  the game qualifies), so a vertex colour costs a few operations. Combiners that multiply by `TEXEL1` get a
  second pass with the next tile (the intro's grass). Effects that mix the screen under them (glows, sparkles,
  power-shot trails) use GE blending, worked out once per combiner, cycle type, prim, env and prim LOD.
- State commands only mark the state dirty; the first draw after them compares it with the batch's, so the same
  state keeps one draw (batches a task about halved at `e051f52`).

### 4.2 The backends ([`src/gfx_be.h`](../src/gfx_be.h), [`gfx_gu.c`](../src/gfx_gu.c), [`gfx_sw.c`](../src/gfx_sw.c))

`gfx_be.h` defines what a backend must do: camera-space triangles in, projection, viewport, depth,
perspective-correct texturing, the texture functions and blending, images to draw into.

- **PSP (`gfx_gu.c`, sceGu)**: VRAM holds three 512x272 RGB565 colour buffers (dithered, like the N64's own
  16-bit pictures: one on screen, one finished and waiting for its vblank, one being drawn), a 16-bit depth
  buffer, and in the rest the small images the game draws into. Textures stay in RAM. The 512 KB display list
  runs while it is built (`GU_DIRECT`), so vertices and indices are written back from the CPU cache before each
  draw; a frame ends with `sceGuSync`.
- **Mac (`gfx_sw.c`)**: a software renderer that does what the GE is asked to (same projection, depth, texture
  functions, blending, even drawing past an image into the next one's memory as the GE would), into 480x272 PNG
  screenshots (`MT_SHOTS`, `MT_SHOT_EVERY`). It is what lets every picture be checked pixel for pixel on the Mac
  (section 8).

### 4.3 Textures and TMEM

- TMEM is emulated: LOADBLOCK with its odd-line word swap, LOADTILE, LOADTLUT, tiles, palettes.
- **Loads are recorded, not copied** (as Daedalus and the SM64/MK64 ports do): a texture is found by what was
  loaded (source address, layout) plus a content hash. The bytes are copied into TMEM only when something reads
  TMEM itself (CPU-drawn images, screen copies). In match windows: ~18.7k loads recorded, ~1.6k copied, every
  match texture found by its source.
- **Hashes kept across frames**: a full hash when a source is first seen, after a cartridge DMA over it and
  every 4 frames; 16 sampled words in between; 4 KB pages where the CPU was seen changing texture data are
  hashed in full every frame.
- Tiles are decoded to GE formats (16-bit wherever nothing is lost, else 8888) into a 2 MiB texture cache of
  their own with a buddy allocator (every texture is a power of two of bytes) and LRU eviction of textures the
  current frame does not use. Textures made from the screen or from images the CPU draws go to a 512 KiB
  per-frame area.

### 4.4 Images the game draws and reads back (render to texture)

The N64 game draws into images and then textures from them. Two cases:

- **2D images drawn by the CPU** (score digits and labels, the speed sign): rectangles are drawn into shadow
  copies (their own 768 KB block), never into the game's RAM, and TMEM loads read the shadows.
- **Images drawn by the GE in VRAM**: the players' shadow silhouettes (64x64 8-bit images, about 1200 triangles
  a task), the transition snapshot (384x224 at `0x238040`), the 304-wide attract image, the VS screen's scratch
  image in the depth buffer's memory. They are textured straight from VRAM. Cartridge DMAs and CPU writes over
  one (checked in bands of 16 rows) put only the rewritten rows back from RAM; the rest keep what the GE drew.
  Draws into an image keep the scissor inside it (the GE stops only at the scissor). The shadows are drawn as
  the screen multiplied by `(1 - a) + a * silhouette`, and a mirrored tile runs the GE's coordinate backwards
  (the GE has no mirror mode).
- The game's 32x32 thumbnail of the screen (about 230 rectangles a frame in menus, 128 screen strips a frame in
  matches) is read only by the game's own CPU code: while nothing reads it, its rectangles are left out and its
  strip loads are only recorded, never copied.

### 4.5 The picture's shape

The game renders 384x224, but the video interface shows only x 0-303 (`osViSetXScale(0.792)`) from line 1, 222
lines on a 597-dot-wide area: a 1.34:1 picture. The renderer reads this from the VI mode (`aspect_update`). The
PSP shows it wide, as MK64 Portable does: the 3D gets a wider field of view (the projection's x scaled, not
stretched), 2D keeps its proportions, centred, and anything that spans the whole N64 width (clears, full-screen
scissors and viewports) spans the PSP's. A frame that draws a 2D background before its first triangle (menus)
keeps its 3D inside the 4:3 picture, or models off the N64 screen would show at the sides. The Mac build also
has `MT_ASPECT=43|stretch`.

Because the game decides what to draw for its own 4:3 view, its visibility test (`func_800346A0`) is widened
through upstream's hook `mt_cull_x_scale`: 4:3 width / screen width x 0.97 = 0.733, a constant (the same on both
PSPs). Without it the right net post and the umpire vanished at the sides. This changes the game's RAM on
purpose (it draws more), so the reference hashes were rewritten then.

### 4.6 Vertices on the VFPU

- Both transforms of a vertex (model-view and model-view-projection) are two `vtfm4.q` with the matrices kept in
  the VFPU for the whole `G_VTX`, checked at first use against the C code in both register orientations (the C
  code stays if neither matches).
- At boot the PSP times its own options and picks the fastest that is bit-identical on 1024 test vertices
  (`vfpu_fast_check`, ~50 ms, log line "PSP timing at boot"): a vertex costs 897 ns in C, 668-680 through
  memory, **517 wholly in the VFPU's registers** (used). `vmmul` for matrix products matched no operand form
  within 1e-5 of the C product and is not used.
- **Loads wholly outside the view are not transformed.** On the normal courts 31-53% of a match's vertices
  (doubles up to 67%) are in loads wholly outside one side of the view (crowd, judges, stands behind the
  camera). Each load of 4 or more vertices is tested first by its bounding box (in integers); a load wholly
  outside keeps that side's clip bit and is transformed later (`vtx_late`) only if a triangle or command needs
  it (~1%), with the same numbers it would have had.
- **Rule from experience**: the per-vertex loop's PSP code is compared with the previous build's with
  `tools/psp-codegen/loopstat.py` (section 8): 155 instructions and 17 loads at `9509e6a`; 122 instructions at
  the final build.

### 4.7 Frame pacing and frames left undrawn

The game runs at 30 frames a second (one graphics task every 2 VIs). The PSP cannot always draw every frame of a
heavy match in 33.3 ms, so two mechanisms keep the game at its speed and its motion even:

- **Frames left undrawn** (PSP only; `MT_FRAMESKIP=auto|force|force2` on the Mac): since the renderer never
  writes the game's RAM, a task can be skipped with no effect on the game. A task is left undrawn once the game
  is a whole VI late (the lateness of the last VI, not the time the current frame has taken: that mistake
  skipped two of every three frames at `a1fab7b`), a second in a row while still a VI late, a third only while
  still late after two (Ring Shot doubles: 68% -> 78-81% of the game's speed in simulation). Never a task that
  draws into an image the last drawn task did not (transition and pause snapshots, drawn once and shown for many
  frames), except a **partial draw**: a task whose new images (scores, faces, at most 8) can be drawn on their
  own draws those alone and leaves the screen undrawn. The decision walks the display list first, every branch
  followed (0.3-1.4 ms a task on the PSP).
- **Frames shown at the game's pace**: shown as soon as drawn, a slow frame and the quick ones after it rushed
  and stalled (the "sped up" feel of `27938bc`). Each drawn frame now goes on screen a fixed delay after its
  game time (the real time of its task's VI): whole VIs, enough for the slowest of the last 16 frames plus half
  a VI, at most 8 VIs. The `mt_flip` thread (0x10) wakes at each vblank and flips the waiting frame at the
  vblank nearest its time. Since `c4bc1d6` two finished frames may wait for their vblanks, so the renderer no
  longer waits with the game's baton held (Bowser Stage: 77-87 -> 121-126 frames shown per 5 s on the PSP).

## 5. Audio

### 5.1 The microcode, twice ([`src/audio_rsp.cpp`](../src/audio_rsp.cpp), [`src/audio_hle.c`](../src/audio_hle.c))

- The recompiled microcode (`rsp/aspMain.cpp`, from RSPRecomp) runs on
  [`src/rsp/librecomp/rsp.hpp`](../src/rsp/librecomp/rsp.hpp), a plain C++ RSP vector unit (no SIMD: upstream's
  `rsp_vu_impl.hpp` assumes SSE, and the Media Engine has no VFPU). It is the reference and the fallback.
- `audio_hle.c` is the game's NAudio-style microcode rewritten in C command by command (the high-level approach
  of mupen64plus-rsp-hle), on the same DMEM layout, keeping the microcode's order of loads and stores wherever
  buffers may overlap. `MT_AUDIO=check` runs both on every task and compares DMEM and every write: 66,535 tasks
  in five scenes, 0 differences, 0 fallbacks. On the Mac the HLE takes 60-130 us a task, the recompiled
  microcode 260-310.
- Its kernels were rewritten for the PSP's compiler and the Media Engine's in-order core (ADPCM with
  multiply-accumulate at 0.49x the instructions; the resampler reading a plain copy of its window; the envelope
  mixer taking the cheapest exact path per buffer, a range check only at gain 0), all still bit-exact.

### 5.2 Determinism: copies at the start, writes five tasks later ([`src/audio.c`](../src/audio.c))

The Media Engine runs beside the game, so its timing must never reach the game's RAM:

- A task's completion reaches the game at once, as before. **Its writes go into RAM when the game starts the
  task five later**: the same emulated moment on every machine, whatever the Media Engine's speed. Tasks in
  between see earlier tasks' writes through overlays (older first), as on the RSP. Depth 3 was not enough: when
  the game runs late it starts 3-4 audio tasks ~1.5 ms apart, and the main CPU waited for the Media Engine (1.2
  s in 4.5 simulated minutes of doubles with 3, 0.2 s with 5).
- **Everything a task reads is copied when it starts** (`AudSnap`, ~16 KB): the game rebuilds the next command
  list in the same place, resets decoder states and clears delay lines while the task may still run.
  `MT_AUDIO_RACE` checks that nothing else is read.
- Within a task, reads see the task's own earlier writes (the library processes ~3 chunks of 184 samples a task,
  each reloading the state the one before saved; without this, ~1,400 clicks a minute).
- Delaying writes changes the RAM at one scene change (the game's audio thread clears a reverb buffer a task
  just wrote, and with the delay the writes land after the clear): 1.2 s of reverb tail differ from immediate
  writes. It is deterministic on every machine, so it was kept.

### 5.3 The Media Engine ([`tools/me`](../tools/me), [`src/me_share.h`](../src/me_share.h))

- A user-mode EBOOT cannot drive the second core's reset lines, so a small kernel module, `mt_me.prx`
  ([`tools/me/mek.c`](../tools/me/mek.c)), does: it copies a start-up stub
  ([`me_stub.S`](../tools/me/me_stub.S): bus set-up, cache tags cleared, FPU on) to the ME's reset vector and
  lets it out of reset, at start and again after a resume. The recipe follows psp_mk64_portable's `mk64k.prx`
  (MIT); since ARK passes a kernel module no arguments, the module finds the EBOOT's control block by a
  signature in memory. The two check each other's version.
- **The control line** (`struct MeCtl`) is one whole 64-byte cache line, only ever used through the uncached
  alias (`address | 0x40000000`) on both sides. Jobs are queued in 8 slots (`req`/`done` counters, a function
  pointer, one argument per slot); the ME runs them in order.
- **Cache rules**: the EBOOT writes its whole data cache back before queueing a job and invalidates the job's
  lines before reading its results; the job writes only 64-byte lines of its own; the ME writes back and
  invalidates its whole data cache around every job. DMEM lives in the ME's own memory (`0x80100000`). The ME's
  FPU traps are off.
- **At exit** the ME leaves the EBOOT's code for a parking loop in its own memory and says so; the EBOOT waits
  for that (300 ms at most). Jobs left at the exit count as done (section 9).
- **Fallback**: without the ME (an emulator, no module, no answer, a job over 500 ms) the jobs run on the main
  CPU; after a resume a lost job is done again on the CPU.
- **Loading the module**: it is packed in the EBOOT (`MEK1`) so the EBOOT is the only file to copy. The firmware
  refused loading it from inside the EBOOT (`sceKernelLoadModuleByID`, `80020146`) and from memory (`80020149`)
  for a user-mode EBOOT, so the EBOOT writes it next to itself the first time (and whenever it differs) and
  loads it from there.
- A boot bench measures the ME (instruction, multiply, loads and stores). On the PSP its CP0 Count did not tick
  ("Count 0 per ms"), so the ME's own time could not be measured there: the simulation's ME model is a fit
  (section 6.1).

### 5.4 The main CPU's part, the AI and the sound out ([`src/audio.c`](../src/audio.c), [`src/aout.c`](../src/aout.c))

- **Write prediction**: each task's writes are known from its command list (SAVEBUFF and the three states),
  checked when applied. A map of 16-byte pieces keeps the newest task that writes each, so the main CPU skips
  copying what an in-flight task serves or a later task rewrites (9.7 KB in and 2.1 KB out a task instead of
  16.9 + 16.9 KB). On the PSP the map costs ~0.3 us a piece, not the 0.03-0.04 first modelled: the main CPU
  still spends 584-928 us a task (PSP log of `a5b0b63`).
- **The audio interface modelled**: `osAiGetLength`/`osAiGetStatus` returned 0 at first, so the game always made
  its largest buffer (3.5% too much sound). Now a FIFO of two buffers plays at the DAC's rate in emulated time;
  `osAiSetFrequency(32000)` gives 32006 Hz as on NTSC.
- **Early sending**: each AI buffer goes to the speaker as soon as the Media Engine has done the tasks before
  it, read from RAM with those tasks' writes laid over it, without writing RAM (99.7% of the buffers). Waiting
  for the writes to land (five tasks later) sent sound in bursts up to 100-200 ms apart and the speaker ran dry.
- **Sound out** (`aout.c`): the game makes sound in game time and the PSP sometimes runs slower than real time,
  so the sound is stretched without changing its pitch (WSOLA, as Dolphin's audio stretching: 32 ms pieces
  overlapped by half, each taken where it best continues the one before; at full speed the natural continuation
  is taken as is). The stretch follows the game's measured sound rate over 2 s, corrected toward 96 ms waiting
  (about the picture's own delay); a dry-out fades out and in, and the aim grows by 32 ms (to 192 ms) for a
  while. An SRC channel at 32 kHz plays it from `mt_audio` (0x14).

## 6. Performance: how it was measured and what was done

### 6.1 Measuring

- **The PERF block** of every log (docs/LOG.md): real time per 300 VIs (5,000 ms is full speed), CPU per game
  frame against the 33.3 ms budget, CPU per game thread, TLB slow-path count, renderer ms per task and its
  counters, frames shown, motion, audio per task.
- **The profiling build** (`make psp-prof`, [`src/prof.c`](../src/prof.c)): game code compiled with
  `-finstrument-functions` keeps a shadow call stack per game thread; a sampler thread above the game credits
  the top function every millisecond (self and inclusive time). A second table covers only the title demo's
  first match (VI 1500-2100, the same work in every untouched run) with call counts.
  [`tools/prof_report.py`](../tools/prof_report.py) maps addresses to names; `--compare` sets two builds side by
  side. It plays slower (+15% game logic, +30% audio thread; `PROF_GFX=1`, which hooks the renderer too, 75%
  slower), so PSP tests use the normal build, whose log has a `GFX time split` sampled at every vblank.
- **The PSP cost model** ([`src/psp_cost.h`](../src/psp_cost.h)): the Mac renders about a hundred times faster
  than the PSP and cannot rank the PSP's costs, so `tools/psp-sim/fit.py` fits the PSP renderer's time per drawn
  task on the PSP logs' counters (least squares, non-negative; 70 windows of `a5b0b63` and `fccb1f4`, 1.8 ms
  rms): 6.6 ms a task, 8.25 us a triangle, 49 us a batch, 71 us a rectangle, 27 us a recorded TMEM load, 4.6 us
  a triangle into a GE image, ... The game's own CPU is priced at `PSP_GAME_K` = 10 us per thousand of the Mac's
  instructions, counted per thread (`plat_thread_instr`, the same in every run to 0.01%, where the Mac's own
  clock varied by core).
- **The Mac simulation of PSP timing** (`MT_PACED`, `MT_GFX_SLOW=psp`, `MT_FRAMESKIP=auto`; the audio's main-CPU
  copies and the Media Engine priced as fitted): every scene played in real time from a VI, as the PSP would.
  `tools/psp-sim` turns it into a gate (section 8). It predicted the PSP's renderer time per task within a few
  ms (Ring Shot 43 vs 40-45 measured, Bowser 26-29 vs 24-25), but it is a model: a PSP log stays the judge of
  absolute speed.
- **Boot timings on the PSP** (section 4.6) for costs the Mac cannot know.

### 6.2 The passes

CPU side (PSP-3000 logs, the title demo's match windows, budget 33.3 ms a game frame):

| Pass | Build | Result on the PSP |
|---|---|---|
| Starting point | before `a910636` | menus 10-14 ms CPU a game frame; match 32-38 ms (game logic T4 alone 24-29) |
| N64 registers as 32-bit locals, 32-bit divisions | `a910636` | ~40% less CPU: menus 3.8-8, match 20-24 ms; frames over budget 116 -> 11; code 9.15 -> 8.47 MB |
| FPU registers as locals, word copies for misaligned DMAs, unchanged `osMapTLB` returns at once | `47838a5` | match 23.8 -> 19.9 and 20.0 -> 16.7 ms; T4 18.5 -> 15.0 |
| Register-preserving TLB stub (`xlat_psp.S`), `mt_xlat` forced inline | `d4c5eec` | code 8.90 -> 6.64 MB, free memory 5.6 -> 7.8 MB; speed a wash (cache and layout effects) |
| `$sp` accesses without the TLB check | `1a7c2e5` | -9.7% CPU over 34 windows, every window faster (21.6 -> 18.6 ms ...); code ~5.1 MB; free after loading 7.8 -> 9.9 MB |
| Native float routines | `52949b8` | `guMtxCatF` ~1,250 -> ~470 instructions a call (it was 17.2% of the match's game logic) |

The hottest function examined in those passes went from 12,396 PSP instructions (5,083 of them stack loads and
stores) to 8,424 with the TLB stub and 5,142 with the `$sp` fast path. What remains of the game thread is mostly
`func_seg31_800CB470`, the skeletal animation (per bone a binary search of the keyframe times, then quaternions,
slerp and blended layers: ~33% of the game thread in doubles).

Renderer side (after graphics arrived the renderer became the main cost: in matches the CPU was 96-99% busy,
renderer ~57%, game logic ~25%, audio thread ~11%, audio tasks' main-CPU part ~5%):

| Change | Build | Effect |
|---|---|---|
| Textures in their own block, per-channel base+slope colours, TMEM hash remembered per tile | `066f4d5` | first PSP renderer was 17-45 ms a frame with textures missing |
| TMEM loads recorded not copied, hashes kept across frames, transitions on the GE | `697135c`, `6894626` | |
| Screen-mix memo, VFPU vertices, frames left undrawn, packed image ranges | `a1fab7b` | the game at the console's speed (`fcd4d28` ran exhibition at about half), but only 51-64 of 150 frames drawn in matches |
| Lateness = the last VI's, watchdog | `27938bc` | frames shown per 150: Bowser 116-128, Ring Shot 70-80, heavy exhibition 63-70 |
| Frames on screen at the game's pace | `44ee5fa` | approved on the PSP: the floor every later build must meet |
| Exact speed-ups (signed conversions, colour memo, fewer state changes, region filters) | `e051f52` / `c71bcea` | -4% instructions a drawn task; batches about halved |
| Second undrawn frame as soon as a VI late | `e051f52` | simulated doubles 90.6% -> 95.9% of speed, delay 133 -> 105 ms |
| Off-view vertex loads left untransformed; stacks 256 -> 64 KB | `d8321ce` | normal court ~2-4 ms less a drawn frame (expected); +1.5 MB free |
| Vertex loop restored (by value), two-deep frame queue | `c4bc1d6` | Bowser 121-126 frames per 5 s (was 77-87); doubles vertex phase 13 -> 10 ms |
| Vertices wholly in VFPU registers | `c311852` | doubles vertex phase ~10 -> 8-9.5 ms a drawn frame |
| Third undrawn frame; partial draws for new images | `f3e0df0` | Ring Shot doubles 68% -> 78-81% (simulated) |

Things tried and dropped: compiling the renderer with `-Os` for the 16 KB instruction cache (60% slower on the
PSP); a hot/cold split with `-freorder-blocks-and-partition` (broke the PSP's relocations, section 9); `vmmul`;
a ROM read-ahead thread (all Memory Stick reads together were 1.6% of the time; it would have saved ~0.2 ms a
frame).

### 6.3 Where it ended up

The gate's standard ([`tools/psp-sim/standard.txt`](../tools/psp-sim/standard.txt)) is the build approved on the
PSP (`a5b0b63`) as the calibrated simulation plays it; every later build had to meet or beat it in every column.
Per 300-VI window (5 s of game time; full speed is 5,000 ms):

| Mode (one PSP) | Real ms | Frames shown | Moved at game speed | Delay to screen | Renderer per drawn task |
|---|---|---|---|---|---|
| Exhibition singles | 5045 | 82.2 | 98.0% | 86 ms | 37.9 ms |
| Exhibition doubles | 5670 | 59.4 | 95.2% | 134 ms | 54.2 ms |
| Mushroom Cup singles | 4997 | 89.9 | 99.5% | 83 ms | 34.0 ms |
| Mushroom Cup doubles | 5112 | 55.8 | 98.0% | 132 ms | 49.0 ms |
| Bowser Stage | 5040 | 98.5 | 96.8% | 82 ms | 33.5 ms |
| Ring Shot | 5020 | 65.7 | 98.3% | 130 ms | 47.2 ms |
| Piranha Challenge | 5027 | 64.2 | 97.5% | 128 ms | 45.8 ms |

Later builds beat it in the simulation (for example doubles 5218 -> 5084 ms with the third undrawn frame).
Measured on the PSP: the last single-PSP logs (`c4bc1d6`, `c311852`) showed the Bowser Stage at 121-126 frames
per 5 s, a lighter Bowser Stage doubles scene 77-85, normal-court singles 69-76, and exhibition doubles 55-62
frames per 5 s at about 90% of the game's speed (5.2-6.1 s of real time per 5 s of game; it was ~70% at
`a5b0b63`). Ring Shot is the heaviest content (section 10). Ad hoc costs nothing measurable: in the two-instance
simulation the radio run stays within 0.5% of the same content on a perfect network in all six modes tested
(exhibition 5013-5027 ms and 79-81 frames per window; doubles 5022 ms, 65.7 frames).

Memory: 4368-4369 KB free while playing; the thread stacks used at most 5 KB of their 64.

## 7. Ad hoc multiplayer

The design, the protocol and the PSP test history are in [`docs/ADHOC.md`](ADHOC.md). In short:

- **Input lockstep**, as MK64 Portable: each PSP runs the whole game and only controller inputs travel, which
  works because the game is deterministic (section 3.1) and drawing and sound never write its RAM. Inputs are
  polled every even VI; a poll is played when every controller's input is there. The input delay adapts between
  3 and 6 polls (100-200 ms); the `RDRAM hash32` of every 300-VI window is compared (`NET DESYNC` on a
  difference).
- **The window** ([`src/lobby.c`](../src/lobby.c)): A on 2P-4P in the main menu opens "Host a game / Join a game
  / Cancel" inside the menu, with the game's own help box, font and sounds, from a hook in the menu's input code
  (`recomp/hooks.toml`); its display list lives past the game's RAM.
- **Session start** ([`src/snap.c`](../src/snap.c)): no reboot, no replay. The host's runtime state (about 7 KB)
  goes to the joiner at a VI where every game thread waits, and only the 1 KB RAM blocks whose hashes differ
  follow (about 200 KB from the main menu, under a second).
- **Regroup and rejoin** rules recover from the PSP's ad hoc quirks (a PSP out of its group rejoins; two groups
  of the same name merge); a silent PSP ends the session after 20 s with "Connection lost", and both go back to
  the main menu through the game's own ways out.
- **Thread priorities**: the WLAN driver's threads (0x27) and the ad hoc authentication's (0x30) are kernel
  threads below the game's 0x20; round trips were 300-500 ms until the game's threads moved to 0x31 while the
  network modules are loaded.

<a id="testing"></a>

## 8. Testing and gates

The Mac build runs the same game code and runtime, so almost everything is checked there first; the gates below
exist because each one caught, or would have caught, a real failure on the PSP. No EBOOT went to the PSP without
them.

| Gate | What it does | Fails on | Why it exists |
|---|---|---|---|
| [`tools/mac-check/run.sh`](../tools/mac-check/run.sh) | Plays 9 scenes on `mt_host` (attract, exhibition, doubles, cup, cup doubles, Bowser with power shots, Piranha, Ring Shot, quit-and-replay) from scripted input (`press-*.txt`), then an `exit` run | The game's RAM hashes differing from `baseline/<scene>.txt`; any of the 1,279 screenshots (every 10 VIs of every VS screen, Ring Shot's start, ...) not pixel-identical to `baseline/<scene>-shots.txt`; the speaker's sound not byte-identical to `baseline/<scene>-sound.txt`; any warning or error; limits on screen copies, texture evictions, rectangles not emulated, slow TMEM loads; the HOME-exit run (`MT_EXIT_HOME` at VI 2460, audio jobs in flight) not ending within 60 s | Drawing and sound must never change the game (lockstep); the VS-screen noise; the mode-change slowdown; the HOME exit hang |
| [`tools/psp-sim/run.sh`](../tools/psp-sim/run.sh) | Plays 7 modes paced in real time with the PSP's costs and frame skip, 4 at a time | Slower game, fewer frames a real second, less even motion, more delay or more speaker dry-outs than `standard.txt`; Media Engine over 60% busy in a window; the game waiting for audio over 20 ms a window | The Mac cannot feel the PSP's speed; the standard is the build approved on the PSP. Must run alone (beside other heavy runs it fell below the standard) |
| [`tools/psp-mem/check.sh`](../tools/psp-mem/check.sh) | Predicts free memory while playing from `mt.elf`'s size against `reference.txt` (a PSP-measured build) and the stack size; runs [`relocs.py`](../tools/psp-mem/relocs.py) | Under 2048 KB free (warns under 4096 for ad hoc); any `R_MIPS_HI16` not followed by the `LO16` of the same symbol in its section | `MEMSIZE` not honoured; the split relocations of `e051f52` |
| [`tools/psp-codegen/loopstat.py`](../tools/psp-codegen/loopstat.py) | The PSP code of a function's hot loop from its object file: instructions, loads (from the stack), stores, compares, conversions | Compared by hand with the build before | `d8321ce` passed every Mac gate and its vertex loop was slower on the PSP |
| [`tools/full-match/run.sh`](../tools/full-match/run.sh) | Every mode from boot to the end of its matches (cups with their final, trophy and save) on the ASan/UBSan build, with all frames and with `MT_FRAMESKIP=force2`; `marathon` replays a whole PSP session in one run. Matches play themselves (player 1 held as a computer player by a RAM poke, `MT_POKE`) | A crash, a sanitizer report, warnings, a scene not reaching its end | The PSP switched itself off in a cup's next match, a path no scene reached |
| [`tools/adhoc-sim/run.sh`](../tools/adhoc-sim/run.sh) | Two `mt_host` instances over UDP, paced like the PSP, through the window into a 2P match; once on a perfect network ("ref"), once on the PSP's radio as measured (one way 15-40 ms, 3% loss, 250 us of network CPU a packet). `MODE=doubles|ringshot|ringshotd|bowser|bowserd` | Speed not within 2% of the ref and the mode's standard, under 95% of its frames, 2 points fewer moved at the game's speed, waits over 1% of the time, any `DESYNC` | No ad hoc EBOOT without matching single-player fluidity |
| Diagnostic builds | `make host-asan`, `host-memck` (accesses past the RAM), `host-divchk` (float divisions by zero, `FDIV0` lines), `MT_FPE=1` (the operations the PSP's FPU traps on), `MT_AUDIO=check`, `MT_AUDIO_RACE`, `MT_XLAT_TEST` | | Each found or excluded a class of PSP-only faults |

Two process rules came out of the failures: a PSP-only change (a compiler flag, a hot loop) changes nothing the
Mac gates see, so only a check of the PSP binary itself clears it; and a PSP log is compared with a Mac run of
the same build hash by hash (`RDRAM hash32`), which proved, from the third speed pass on, that the PSP computes
the game byte for byte like the Mac.

## 9. Problems met and how they were solved

**Boot and memory**

- *`MEMSIZE=1` not honoured*: the PSP-3000 (ARK) gave the standard 24 MB. Fix: 4 MiB N64 RAM (the game uses
  less), 1 MiB C heap, big blocks from the kernel partition, the ROM streamed.
- *The ROM from the Memory Stick without a cache*: the audio thread reads 1 KB samples ~150 times a second: 400
  Memory Stick reads a second at 7 ms each, 100+ ms a frame; and quitting from HOME in the middle left the
  Memory Stick unreadable until a restart. Fix: the 2 MiB block cache (99.3% hits), direct `sceIo` reads, one
  I/O lock for ROM, log and save, an exit that waits for the I/O in progress, the log written at most once a
  second.
- *A failed ROM read ran the game on zeros*: build `9196298` got `80220183` at ROM `0xF94000`, ran on zeros (22
  million bad accesses) and froze on the way out. Fix: retries, then a clean stop.
- *Missing textures*: decoded textures came from the 1 MiB C heap, full after 480 KB. Fix: a 2 MiB block of
  their own with a buddy allocator (a texture that finds no free block is drawn from the frame's own area).
- *The memory model missed 2 MB*: `psp-mem` predicted 4.9 MB free, the PSP had 2847 KB: the stacks of the eight
  threads made at start (256 KB each) were not counted. Measured on the Mac (`MT_STACKS=1`), no thread used more
  than 8 KB in any mode played to the end; PSP frames are about a third of the Mac's. Fix: 64 KB stacks, counted
  by the gate.

**Code generation**

- *Split `%hi`/`%lo` relocations*: building the renderer with `-freorder-blocks-and-partition` left the `%hi` of
  some addresses in `.text` and their `%lo` in `.text.unlikely`; the PSP's loader pairs each HI16 relocation
  with the next LO16, so 47 addresses in `gfx.o` came out wrong (characters without eyes, texture loads past the
  RAM, garbage in the log, then a freeze at the title screen). The Mac cannot show it. Fix: reverted
  (`c71bcea`), and `relocs.py` checks every PSP object.
- *A slower hot loop on the PSP only*: `d8321ce` passed a struct of lights, fog and modes by address to the
  vertex transform; the VFPU asm's memory clobber and the colours' byte stores made GCC reload it for every
  vertex (163 instructions, 23 loads, 7 from the stack, against 155/17/1). Fix: values passed by value again, an
  integer bounding box; the `loopstat.py` rule.
- *N64Recomp does not store `$ra` for direct calls*, so `ctx->r31` does not tell who called. Fix: trace builds
  (each function's first call, each thread's last 64 calls).

**The PSP's FPU and libgcc: the silent freezes**

- Since the first builds the PSP sometimes stopped and switched itself off with nothing in the log: `a1fab7b` in
  Ring Shot, `c71bcea` in cup doubles, `c311852` in Bowser doubles, `82702ad` and `f3e0df0` in 2P Ring Shot
  doubles, where both PSPs stopped in the same second with the same RAM hash: a cause in the game, not the
  radio.
- Cause: the PSP starts every thread with FCR31 `0x00000E00` (overflow, divide-by-zero and invalid traps on);
  the N64's libultra enables only invalid. Mario Tennis divides floats by zero: `func_seg86_800F02B4` (the
  players' update) slows an object by friction and divides by `sqrt(vx^2 + vz^2)`, which underflows to 0 once
  the speed is ~1e-20 (Ring Shot swings, players slowing down; four players do it more often: doubles). The N64
  and the Mac go on with inf; the PSP trapped.
- Fix (`2d00cb9`): `fpu_no_traps()` in `plat_psp.c` clears the enables in `main` and at the start of every
  thread of the port (the Media Engine already ran without them); the boot log says what the PSP started with,
  and `THR FPE` lines report each such operation. The next PSP test confirmed it: both PSPs logged the division
  at VI 16802 and played on with the same hashes. Likewise 64-bit divisions by zero (`DDIV`/`DDIVU`, libultra's
  `__ll_div` and friends) now give the N64's results instead of reaching libgcc's `break 7`. On the Mac only
  `make host-divchk` or `MT_FPE=1` show them; ASan, UBSan, alignment checks and lossy-network 2P runs were all
  clean.

**Graphics**

- *Noise and slowness after a mode change*: a TMEM load the GE could not texture from VRAM copied the whole
  image back to the CPU, and the copy stayed over the game's later data (the menus' pictures, unpacked over the
  pause snapshot's memory, came out as the snapshot). Fix: copy only the rows a load reads, drawn and not since
  written by the CPU; free an image the CPU wrote all over.
- *VS-screen noise*: the doubles VS logo is a CI texture loaded from memory that was the third screen 12 VIs
  before; the renderer took that address for a screen and read the GE's last picture. Fix: a screen's picture is
  read only when a load reads it as that screen. Every 10 VIs of every VS screen are now in mac-check.
- *TMEM past its end*: the pause's blur loads screen rows longer than TMEM; the RDP reads them where they wrap.
  Fix: the tile is moved and decoded with the wrap.

**Audio and the Media Engine**

- *Doubles slow once audio arrived*: the Media Engine was saturated (jobs 2.0-2.25x the per-unit estimates, and
  the overlays looked at every earlier write for each DMA row, 60-88k a task) and the simulation did not know.
  Fix: an index of writes by 256-byte piece (190-350 looked at instead), the kernels rewritten for the PSP, DMEM
  in the ME's memory, no sampling waits, five tasks of room and an 8-slot queue; the model refitted.
- *Frozen exit (profiling build)*: the Media Engine's control line shared its cache line with a cached variable,
  so a write-back could undo what the uncached side wrote, and the EBOOT could end while the ME still ran its
  code. Fix: a whole 64-byte line (checked at compile time) and a wait for the parked ME.
- *The HOME exit hung* (`2d00cb9`, both PSPs on "Please wait..." until the battery came out): a job the parked
  Media Engine had left was skipped without counting it done, and the exit's last RAM hash (`perf_final` ->
  `rdram_hash32` -> `audio_sync`) waited for it forever at priority 0x11, so the power switch went unanswered
  too. It was the third fix on that path (`82702ad` waited 500 ms for such a job; `f3e0df0` applied it and
  logged an error). Fix (`cc58348`): such a job counts as done, `apply_upto` gives up with an error line on a
  job a collect did not advance, and mac-check ends one run as the PSP's HOME exit (where `2d00cb9` hung, the
  fix ends in 8 s with no errors).

**Game bugs the N64 forgives**

- In 2P doubles the match setting at `0x80153424` is 4, which `func_seg86_80115740` does not know; it indexes
  its table with the caller's `$s2` and reads 35 MB away. The N64 reads 0; the Mac crashed; a PSP would read its
  own memory (a crash, or a desync). Fix: a hook in `recomp/hooks.toml` gives 0. And the memory bound now sends
  any such access to the trash page (section 3.3).
- The main menu compares its cursor with the controller count taken at boot, so rewriting the count later did
  nothing. Fix: four controllers from boot (one-player play draws and sounds exactly as before; only the RAM
  references were rewritten).

**Ad hoc on real PSPs** (details in docs/ADHOC.md)

- *Priority inversion with the WLAN threads* (section 7): round trips of 300-500 ms and waits of 2.5-4 s every
  few seconds; sleeping 100 us a VI did not help. Fix: the game's threads at 0x31 while the network is up.
- *A resend flood*: resending every 4 ms grew with the waits (1,373 packets a window, 2,189 refused by the radio
  before the link died). Fix: resend once a poll (33 ms); input delay 3-6 polls.
- *The gates played the wrong mode*: paced, the joiner was still on Player Select when the host pressed for Play
  Mode, so the Ring Shot and Bowser gates played Exhibition. Fix: a press per menu, checked with screenshots on
  both instances.
- *HOME with the network up took until the PSP almost switched itself off*: the game's threads now drop to 0x70
  first, then the network comes down (3 s at most).

## 10. Known limitations

- **Ring Shot doubles runs at about 80% of the game's speed** (78-81% in the simulation after the third undrawn
  frame; it was 68%). Its content is the heaviest: four players swinging (1.78 M of the Mac's instructions a
  frame against 1.08 M in the one-PSP scene), and docs/ADHOC.md puts the game's 128 screen strips a frame into
  a 32x32 image at 13-21% of the renderer's time in Ring Shot's PSP logs. Ring Shot singles played by two PSPs is also
  below the one-PSP standard by its content (the same on a perfect network); on one PSP it is at full speed.
- **Doubles on the normal courts** run about 10% under the game's speed on the PSP (last measured 5.2-6.1 s of
  real time per 5 s of game, 55-62 frames shown per 5 s). The renderer's ~55 ms a drawn frame is spread over a
  dozen phases with no single one to cut.
- **Occasional Memory Stick read stalls**: ROM cache misses gather at loads, where sound gaps of 300-560 ms were
  seen (the sound fades out and back in); the last two-PSP test saw one stall of ~950 ms mid-match (3 reads,
  48 KB), the other PSP waiting for it in lockstep.
- **Rejoining within about 3 s after cancelling a join can fail once** (it gets the cancelled try's result,
  "Wireless play is not available"); trying again works. A fix exists but was not shipped: it is PSP-only and
  untested, and an untested exit-path change is what hung `2d00cb9`.
- **The log is off in released builds** (`make release`, `LOG=0`: no `log.txt`; the RAM is hashed only in an ad
  hoc session, for the desync check) and on in development builds, which every gate reads.
- **3P/4P ad hoc** is designed (the window opens for it) but not tested.
- **Graphics not done**: fog blending, level of detail, centring of the 304-wide menu layout, two-texture
  combiners beyond the multiply case; the PSP always shows the wide layout (the 4:3 and stretch options exist
  only on the Mac). In wide mode objects can still appear late at the very edges, since the game decides
  visibility for its own view.
- **Unmeasured on the PSP**: the Media Engine's own time (its CP0 Count did not tick); the crash handler has
  never been exercised by a real fault.
- Tested on a PSP-3000 with ARK custom firmware; other models and firmwares were not tried.
