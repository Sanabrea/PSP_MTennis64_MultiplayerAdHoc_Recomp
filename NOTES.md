# Mario Tennis (USA) for PSP, with ad hoc multiplayer: notes

Goal: a native PSP build of Mario Tennis (N64, USA, `NM8E`) that each player runs on their own PSP, with 2-player (and doubles) ad hoc multiplayer in input lockstep, like MK64 Portable. Bring your own ROM; nothing from the game is ever committed or published.

## Starting point (2026-12-09)

There is no decompilation. [DellM-79/MarioTennisN64](https://github.com/DellM-79/MarioTennisN64) holds 15 boot-code files. The base is [Ieatzcrayonz/MarioTennisRecomp](https://github.com/Ieatzcrayonz/MarioTennisRecomp) (GPL-3.0, Windows only). It is an **N64Recomp** port: the game's MIPS code is translated mechanically to C from the ROM, and a runtime (N64ModernRuntime + RT64) stands in for the console. What we take from it:

- `tools/gen_symbols.py` and friends: the code layout (main, ~25 overlays, 13 modules at 0x80200000, 17 "window" modules at 0x10000000, one TLB-mapped module at 0x50000000), Camelot's LZ format, 2329 functions.
- `mt.us.toml`: N64Recomp config, including the loader hooks and instruction patches.
- `include/recomp.h`: N64Recomp's header with a **software TLB** in every memory access (the game dereferences TLB-mapped addresses on the CPU).
- `NOTES.md` there: everything learned about the game (TLB, KSEG1 pointers, spin loops, audio microcode, framebuffer reuse, 304-wide menus, EEPROM 16K).

What we do **not** take: N64ModernRuntime (C++, host threads), RT64 (DX12/Vulkan), the RmlUi launcher.

## Layout

```
MarioTennis-PSP/
  Mario Tennis (USA).z64   your ROM, big-endian (converted from .n64; SHA-1 999047f0...)
  MarioTennisRecomp/       upstream clone, unmodified; RecompiledFuncs/ etc. generated here (git-ignored)
  N64Recomp/               N64Recomp at c1a6dc9 (the commit Zelda64Recomp pins) + patches/n64recomp-mario-tennis.patch
  .venv/                   Python with rabbitizer (needed by gen_symbols.py)
  port/                    this project
```

## Steps done

1. **N64Recomp on macOS.** Built at `c1a6dc9` with the game's patch. One build fix: Apple clang 17 rejects `fmt`'s consteval format strings, so `lib/fmt/include/fmt/base.h` lets `-DFMT_USE_CONSTEVAL=0` from the command line win (`cmake -DCMAKE_CXX_FLAGS=-DFMT_USE_CONSTEVAL=0`).
2. **Generated the game's C from the ROM** (`make gen`): 2329 functions, 44 files, 27 MB of C, plus `rsp/aspMain.cpp` (the audio microcode, 2021 lines). `check_branches.py` reports 5 violations and `find_spins.py` 2 spin loops, as upstream's flow expects.
3. **Compiled it for the PSP** (`make objs`): psp-gcc 15.2, `-O2 -G0`, no errors, **9.2 MB of code**. `include/recomp.h` here is upstream's with the `__int128` multiply replaced (the PSP is 32-bit).

## Findings that shape the design

- **Almost no 64-bit code.** In the whole game there are about 110 doubleword instructions (dsll32, dsrl32, daddu, sd, ...), concentrated in a few libultra helpers. N64Recomp still types every register as `uint64_t`; with `uint32_t` the same file compiles 26% smaller (`funcs_5.c`: 79 KB -> 63 KB). A later speed step: 32-bit registers everywhere except the functions that use 64-bit instructions.
- **Some double precision.** About 230 double operations and 370 conversions in 27 of the 44 files. The PSP FPU is single precision only, so these are soft-float calls. Find the hot ones by profiling before changing anything.
- **Memory.** 9.2 MB of code + 8 MB emulated RDRAM + the ROM read on demand fits the PSP-3000's extended memory (~52 MB with `MEMSIZE=1`).
- **What the runtime must provide** (from the undefined symbols of the compiled code, 100 in all): about 70 libultra calls (threads, message queues, VI, PI DMA, AI, SP tasks, controller, EEPROM, TLB), the TLB helpers (`mt_xlat_slow`, `mt_xlat_func_slow`, `mt_osVirtualToPhysical`), the overlay loader hooks (`mt_loader_begin`, `mt_on_segment_loaded`, `section_addresses`, `get_function`), `mt_spin_yield`, and a few upstream extras to stub (`mt_cull_x_scale`, `mt_wide_aspect_bits`, `mt_dump_gfx_task`, `mt_fixup_gfx_task`, `mt_check_range`).

## Design

The PSP has two MIPS cores: the main CPU (Allegrex, 333 MHz, single-precision FPU, VFPU) and the **Media Engine** (ME, 333 MHz), which MK64 Portable already uses for audio.

| Work | Where | How |
|---|---|---|
| Game code (recompiled C) | main CPU | each libultra thread is a PSP thread holding a baton, so exactly one runs at a time, chosen by libultra's rules (src/sched.c) |
| Graphics (F3DEX2 display lists) | main CPU -> GE | MK64 Portable's Fast3D interpreter and sceGu backend (`gfx_pc.c`, `gfx_scegu.c`), extended from F3DEX to F3DEX2 |
| Audio (RSP audio microcode) | **Media Engine** | the audio tasks run on the ME while the main CPU runs the game. Either the recompiled `aspMain` (needs a plain-C version of the RSP vector unit, `rsp_vu_impl.hpp` assumes SSE) or a C high-level emulation of the game's NAudio-style microcode (as mupen64plus-rsp-hle does) |
| Ad hoc multiplayer | main CPU | MK64 Portable's lockstep (`net_adhoc.c`, `lockstep.c`): each PSP runs the whole game, only controller inputs travel, checksums of game state catch desyncs. The lessons from MK64 apply from day one: reset leftover state at session start, never let drawing change game state, compare raw state dumps when a checksum fails |

Determinism matters for lockstep: the game must advance only on emulated events (VI retrace per frame, SP/DP task completion, timers), never on the PSP's real time. Audio and graphics run outside the game's state.

## Runtime (2026-12-09): CPU test build

`src/` replaces N64ModernRuntime with plain C, the same code on the PSP and in a Mac test build:

| File | What |
|---|---|
| `sched.c` | libultra threads, message queues, events, timers, emulated time. One game thread runs at a time (highest priority, preemption at sends). When all wait: deliver RSP completions, then jump the clock to the next VI retrace or timer. Time is emulated, so the game advances the same way on every machine. |
| `os.c` | PI DMA from the ROM, VI, SP tasks (completed at once and discarded for now), AI, controllers, EEPROM (`eeprom.bin`, one write per burst) |
| `overlays.c` | vram -> function table, the game's segment-loader hooks (port of upstream `mt_game.cpp`) |
| `tlb.c` | software TLB (port of upstream `mt_tlb.cpp`) |
| `game.c` | boot (IPL3 copy, boot variables, LZ unpack of main), entry point, small hooks |
| `rom.c` | ROM from DATA.PSAR entry ROM1 (personal EBOOT) or a .z64/.n64/.v64 file next to the EBOOT; checks game code and CRC32 (for ROM1, the CRC1 entry computed by `tools/make_psar.py` at build time) |
| `prof.c` | profiling builds only (`make psp-prof`): game-function time, `prof.txt` at exit |
| `log.c`, `perf.c`, `trace.c` | `log.txt` (format in `docs/LOG.md`), timing report every 5 emulated seconds, call tracing for trace builds |
| `plat_psp.c`, `plat_host.c` | PSP and desktop layers |

Findings:

- **osTvType must be set to NTSC** (`0x80000300` = 1, as IPL3 leaves it). With 0 (PAL), `func_80031420` sets the byte at `0x80049AA8`, the seg0 scene sees it (`func_800322E0`), runs seg285's code and loops forever on a black screen: the USA game's wrong-region path.
- **Deterministic:** two Mac runs of 40 emulated seconds with the same scripted input give identical RDRAM hashes every 5 seconds (`RDRAM hash` lines in PERF). Lockstep can rely on it.
- **N64Recomp does not store `$ra` for direct calls**, so `ctx->r31` doesn't tell who called. Use a trace build instead: `make host-trace` / `make psp-trace` log each function's first call and each thread's last 64 calls.
- The first boot writes the save in 119 blocks; they are grouped into one file write.
- **Memory on the PSP (2026-12-09 tests on a PSP-3000, ARK):** PARAM.SFO MEMSIZE=1 was not honoured, so the game gets the standard 24 MB user memory, about 11.5 MB of it free after the 12 MB program. The port therefore runs in it: 4 MiB N64 RAM (Mario Tennis touches nothing above 0x340000; a 4 MiB and an 8 MiB run differ only in osMemSize and the cartridge-handle pointer), the ROM read from the Memory Stick when 16 MiB don't fit, a 1 MiB C heap, and big blocks from sceKernelAllocPartitionMemory. A heap of "all but 8 MiB" left 764 KB free and still refused 16 MiB.
- **ROM from the Memory Stick needs a cache:** the audio thread reads 1 KB samples ~150 times a second. Without a cache (fourth PSP test) that was 400 Memory Stick reads a second, 7 ms each, 100+ ms per frame, and quitting from HOME in the middle left the Memory Stick unreadable until a restart. Now: a 2 MiB cache of 16 KiB blocks (99.3% hits; the 3-minute footprint is 3 MB, audio 984 KB), direct sceIo reads, one I/O lock for ROM/log/save, and an exit that waits for the I/O in progress. The log is written at most once a second.
- Mac test build (Apple M-series, unoptimised `-O1`): about 0.1-0.3 ms of CPU per game frame in the first 30 seconds (logos, title). The PSP number is the open question.

## Speed (2026-12-09)

First PSP-3000 numbers (log of the fifth test, before this pass): menus 10–14 ms of CPU per game frame, the title-demo match 32–38 ms against a 33.3 ms budget (game logic thread T4 alone 24–29 ms).

**N64 registers as 32-bit locals** (`tools/regs_local.py`, run by the Makefile on every generated file into `build/xform/`; `XFORM=0` builds N64Recomp's output unchanged for comparisons). N64Recomp keeps every register as a 64-bit field of `recomp_context`, so on the 32-bit Allegrex each access was two loads or stores and nothing stayed in a CPU register. Now:

- registers are function-local variables, 32-bit except in the 11 functions that use 64-bit instructions (`ld/sd/dsll/dmult/...`), which keep `uint64_t` locals (`include/mode64_begin.h`);
- `ctx` keeps 32-bit registers (the o32 ABI never keeps a 64-bit value in a register across a call);
- a data-flow analysis per function (gotos, if blocks, jump tables) decides which locals to store to `ctx` before each call and return (those written since the last sync) and which to load after a call (those read later): about 5 stores and 4 loads per call instead of all of them;
- `div/divu` as 32-bit division with the N64's results for a zero divisor (`MT_DIV32`; GCC's zero-divisor trap is off for game code);
- the RAM base (`rdram - 0x80000000`) computed once per function.

Check: 3 emulated minutes with scripted input (`MT_PRESS`) give the same RDRAM hash every 5 seconds as the old build (37 hashes), and so does a start from the ROM-inside EBOOT with the ROM streamed. PSP code 9.15 → 8.47 MB.

**PSP result of that pass (2026-12-09, PSP-3000):** the game took exactly the same path as before (identical TLB counts in every 5-second window up to VI 5700) and used about 40% less CPU: menus 3.8–8 ms per game frame (was 6–14), the title-demo match 20–24 ms (was 32–38), frames over the 33.3 ms budget in the match windows 11 and 4 (were 116 and 95).

**Profile of that build** (`prof.txt`, 84 s, 23,084 game samples; T4 game logic 58%, T3 audio 34%):

| Self | Function | What |
|---|---|---|
| 13.1% | `func_seg19_802ED7E0` | audio sample DMA callback: really our `osEPiStartDma`. Memory Stick reads on ROM-cache misses (457 in 160 s, 4.8 ms each, mostly first reads of streamed music, so a bigger cache barely helps) and a byte-by-byte copy for the 2-byte-aligned sample requests (21 µs per DMA) |
| 10.7% | `func_seg31_800CB470` | float-heavy (288 FPU instructions), FPU registers in `ctx` |
| 6.6% | `func_80046B60` | guMtxCatF, 4×4 float matrix multiply |
| 4.2% | `func_seg462_800E5ED8` | float, calls guMtxCatF |
| 2.7% | `func_seg31_800CA108` | maps a range with osMapTLB (about 8,500 calls a second, 69% identical to the mapping already there) |

**Second pass:** FPU registers as locals too (649 functions; 7 that use `ctx->f_odd` keep them in `ctx`; a register used only as a 32-bit float syncs only its low word). Misaligned DMAs copy whole words put together from two ROM words. osMapTLB returns at once when the entry is unchanged. A suppressed `LOG_N` repeat costs one increment. Same check: 37 identical RDRAM hashes, also with the ROM streamed from the EBOOT. PSP code 8.47 → 8.90 MB: the out-of-line TLB slow paths now save FPU registers around their call.

**PSP result of the second pass:** match windows 23.8 → 19.9 and 20.0 → 16.7 ms per game frame (frames over budget 11 → 3 and 4 → 1), game logic T4 18.5 → 15.0 ms. The profiling build did not speed up (T4 21.1 ms both times): its entry/exit hooks are C calls too and hid the gain.

**Third pass: register-preserving TLB slow path** (`src/xlat_psp.S`). The disassembly of the top function showed the real cost: every memory access had an out-of-line C call to `mt_xlat_slow`, which clobbers the caller-saved registers, so GCC kept values on the stack. 5,083 of its 12,396 instructions were stack loads/stores, a third of them on the fast path. Now the slow path is an assembly stub reached with the address in `$v1` that preserves every other register (a rare C path saves them all), and `mt_xlat` is forced inline (GCC had outlined it at 1,795 sites). That function: 8,424 instructions, 993 stack loads/stores. PSP code 8.90 → 6.64 MB. The page table now holds `0x80000000 | physical page`, shared by the stub and the C path (Mac, runtime).

To check the PSP itself, every PERF window logs `RDRAM hash32` on both platforms: a Mac run without input matched the PSP run of build 47838a5 in the TLB counts of all 31 windows, so the next PSP log can be compared hash by hash.

**PSP result of the third pass (d4c5eec):** the `RDRAM hash32` of both PSP builds (normal and profiling, 190 s each, nobody touching the controls) matched a Mac run without input in all 37 windows: the PSP computes the game byte for byte like the Mac, assembly stub included. Free memory after loading 5.6 → 7.8 MB. Speed is a wash against 47838a5: summed CPU over the windows VI 1200–6600 is identical (154.3 ms), the light windows are 0.1–0.4 ms faster, the two match windows 1.3–1.7 ms slower (T4 15.0 → 16.5, 12.2 → 13.4), while the profiling build's match got faster (T4 21.1 → 19.0). Not the stub's per-call cost (the windows with the most slow-path accesses, 7500/7800, improved as much as the rest); most likely cache and code-layout effects of the much smaller code. To compare builds precisely, a profile restricted to a fixed VI range (the first match, VI 1650–2250) would be the next tool; hot/cold splitting of the slow paths (`-freorder-blocks-and-partition` with a cold label) the next experiment.

**Fourth pass: stack accesses without the TLB check.** 36.7% of the game code's memory accesses (31,221 of 90,932 in the source) are relative to `$sp`, and the N64 stack is always in KSEG0. `tools/regs_local.py` now rewrites them to `MEM_SW(spb, off)` and friends (`include/recomp.h`): `spb` is the host address of `$sp`, set on entry and whenever `$sp` changes, hidden from GCC by an empty asm (without it GCC folded the frame size into every offset and built one pointer per stack slot, then spilled them). Each such access is now one instruction (`sw t3,3420(s8)`) instead of about six. Every function that uses it checks `$sp` once on entry (`MT_SP_CHECK`: a word-aligned KSEG0 address, else a fatal error naming the caller); functions that set `$sp` to anything but `$sp` plus a constant keep the normal accesses (none in this game). The top function: 8,424 → 5,142 instructions; PSP code 6.64 → ~5.1 MB. `restrict` on `ctx` (to let GCC sink the entry loads of the context) changed nothing and was dropped. Same check: identical RDRAM hashes (scripted input, 36 VIs) and TLB counts.

Not done, measured first: a read-ahead thread for the ROM cache. In the d4c5eec PSP log all Memory Stick reads together took 3.1 s of 190 s (1.6%); read-ahead would save about 40% of that (0.2 ms per frame) and add a second thread reading the Memory Stick. The RDRAM hash32 (56 ms once every 5 s on the PSP, a visible hitch) now runs in four interleaved FNV lanes, so its values differ from older builds.

The profiling build also profiles the first match of the title demo separately (VI 1500–2100, the same game work in every run without input) and counts calls there: `prof_report.py` prints that table with µs per call, and `--compare a.txt a.elf b.txt b.elf` shows two builds side by side.

**PSP result of the fourth pass (1a7c2e5):** RDRAM hash32 identical to a Mac run of the same build in all 41 windows (profiling build: 36), TLB counts identical in all 40 complete windows. CPU per game frame summed over 34 comparable windows −9.7% against d4c5eec (game logic T4 −10.4%, audio thread T3 −13.7%); every window got faster: match windows 21.6 → 18.6, 18.0 → 15.5, 18.1 → 15.6, 20.6 → 17.5 ms. Free memory after loading 7.8 → 9.9 MB. The RDRAM hash takes 37 ms (was 56), memory-bound. (The normal build's log said `598a6c8-dirty`: the build id was compiled into game.o and only refreshed when game.c changed. Fixed: `build/build-id.txt`.)

**Match-window profile of 1a7c2e5** (VI 1500–2100, 5,665 game samples, 73% game logic; self time, calls, µs per call including the profiler's own per-call cost):

| Function | Self | Calls | µs/call | What it is |
|---|---|---|---|---|
| 80046B60 | 17.2% | 162,077 | 6.0 | libultra `guMtxCatF` (4×4 float matrix product, temp on the stack, then copied) |
| seg19 802ED7E0 | 9.7% | 29,145 | 18.8 | linear scan of a word table at 0x802F55F0 (each load pays the TLB check) |
| seg462 800E5ED8 | 8.6% | 210 | 2,319 | large game-logic function |
| seg31 800CB470 | 8.0% | 2,150 | 211 | large float function (stack frame 0xD68) |
| 8003A128 | 6.5% | 102,581 | 3.6 | float matrix setup (calls normalize and identity) |
| 80046A60, 80046D80 (sqrt.s), 800385B4, 80039DE8, 80046F20, 80046EC0, 80046A00 | 1.3–2.6% each | 50k–213k each | 0.7–2.6 | small float helpers: identity matrices, normalize, point transform |

About a third of the game-logic samples are small libultra-style float routines called hundreds of times per frame. Native versions (same single-precision operations in the same order, so the RAM stays byte-identical, and the matrix base checked once instead of on every load) are the next speed step.

**Profiling build** (`make psp-prof`, XMB title "Mario Tennis (profiling)"): game code compiled with `-finstrument-functions` keeps a shadow call stack per game thread; a thread above the game samples it every millisecond. `prof.txt` at exit; `tools/prof_report.py prof.txt build/psp-prof/mt.elf` gives self and inclusive time per game function (runtime and libgcc time counts for the game function that called it).

**ROM-inside EBOOT starts 3 s faster:** the CRC32 is computed by `tools/make_psar.py` and stored as DATA.PSAR entry CRC1, so the PSP no longer reads all 16 MiB at every start (also 16 MiB less Memory Stick traffic). A cut-short EBOOT is caught by its size.

## Graphics G1 (2026-12-09)

Written for this port rather than taken from MK64 Portable (its renderer is built around the decomp's
`gfx_pc.c`; here the display lists come straight from the game's RAM). Same ideas where they apply.

- `src/gfx.c`: F3DEX2 interpreter called from `osSpTaskStartGo` for each M_GFXTASK. Reads the game's RAM like the RSP (physical addresses, 16 segments) and **never writes it**: 41 of 41 RDRAM hashes of a 210 s run without input match the build without graphics.
  Vertices are transformed to camera space on the CPU (skinned models mix matrices in one triangle); lighting, texgen and fog alpha as the RSP does; near, far and a 4x guard band clipped on the CPU (the GE drops triangles that leave its depth range). TMEM emulated (LOADBLOCK odd-line swap, LOADTILE, LOADTLUT), tiles decoded to RGBA8888 (mirroring expanded) and cached by a hash of the TMEM bytes (2 MB budget, least recently used out). Colour combiner: both cycles evaluated as `texel * M + K` per channel, then drawn as the GE's MODULATE, ADD, BLEND (uniform M + K), DECAL (`(T - X) * Ta + X`) or MODULATE with an approximation (logged).
- `src/gfx_gu.c`: the GE. Three 512x272 RGBA8888 buffers (triple buffering, no wait for vblank) + 16-bit depth in VRAM, textures in RAM, a 512 KB display list run while it is built (vertices and indices written back from the cache before each draw), `sceGuSync` at the end of each frame.
- `src/gfx_sw.c`: the Mac's stand-in for the GE (same projection, depth, texture functions, blending) with PNG screenshots: `MT_SHOTS="600,1800"` or `MT_SHOT_EVERY=300`; `MT_GFX_NULL=1` draws nothing (measures gfx.c alone: 0.1-0.2 ms per frame on the Mac); `MT_ASPECT=wide|43|stretch`.
- **The picture.** The game renders 384x224 but the video interface shows only x 0-303 of it (`osViSetXScale(0.792)`) from line 1 (swap address + 0x80 + mode origin 0x280 = one line), 222 lines on a 597-dot-wide area: a 1.34:1 picture. Widescreen as in MK64 Portable: the 3D gets a wider field of view (projection x scaled by 365/480) instead of being stretched; 2D keeps its proportions, centred, clipped to the visible area; fills and scissors that span the whole N64 width span the PSP's. Frames that draw a 2D background before any triangle (menus) keep their 3D inside the 4:3 picture, or models off the N64 screen would show in the bars. MK64 Portable also pins race-HUD elements to the screen edge they were designed against; to decide for the match HUD once it is seen on the PSP.
- **Screens:** the screen buffers are 0x382000, 0x3AC000, 0x3D6000; the depth buffer 0x000400 is cleared as a colour image. Not drawn yet: 0x0D7C10 (32 wide, from the intro on) and 0x229CC0 (304 wide, character select), images the game draws and then uses as textures.

**First PSP test of G1 (52949b8):** very slow (the renderer took 17-45 ms of CPU per frame, the Mac
0.1-0.3) and many textures missing. Causes found:
- Missing textures: decoded textures came from the 1 MiB C heap, which was full after 480 KB
  (the GE's vertex store takes half of it). Now a 2 MiB block of their own (`plat_alloc_big`) with a
  buddy allocator (every texture is a power of two of bytes) and LRU eviction of textures the current
  frame does not use. Images loaded in strips keep a 1024x256 tile size: they were decoded at
  512x256 (512 KB each, several per frame); now only what TMEM can hold (line width x the lines that
  fit) is decoded. Screenshots identical to before on the Mac (214 of 214).
- CPU: each drawn vertex's colour went through the whole two-cycle combiner formula (hundreds of
  operations, memsets included); now base + slope per channel, worked out once per combiner state
  and checked with two probes (every combiner of the game qualifies: 0 full evaluations in a 330 s
  run). The texture lookup hashed up to 4 KB of TMEM at every state change: now remembered per tile
  until TMEM, the tile or the cache change. LOADBLOCK copies words (`wsbw`) instead of bytes.
  Light directions and look-at vectors are recomputed only when used.
- The profiling build's log gets a `GFX time split` line (what the renderer was doing at each 1 ms
  sample) to show what is left. Also measured on the PSP: in one window the GE itself was the
  bottleneck (23.7 ms per frame waiting for it, while the character select draws into images):
  textures are RGBA8888, unswizzled, in RAM. 16-bit textures, swizzling and VRAM are the next GE steps.

## Native float routines (2026-12-09)

`src/native_math.c` replaces the ten small float routines of the profile table above (`guMtxCatF`
80046B60, identity 80046A00, translate 80046EC0, point times matrix 80046F20, normalize 80046D80,
float to 16.16 matrix 80046A60, the game's polynomial sine 800385B4 and cosine 80032BB0, the
rotation matrices 80039DE8 and 8003A128). Each does the same single-precision operations in the
same order (`-ffp-contract=off`: no fused multiply-add), writes the same words to RAM, including what
the original leaves below `$sp` (the temporary of `guMtxCatF`, the saved registers of 8003A128),
and leaves the registers as the original does. Pointers are checked once: one outside KSEG0 goes to
the recompiled original (`func_X_orig`, never taken in the runs below).

- Hooked in by `tools/regs_local.py` (list `NATIVE`): it renames the transformed original to
  `func_X_orig` and makes `func_X` call `mt_native_X`. `make ... NATIVE=0` builds without them (give
  it its own `XF_DIR` and `HOST_OUT`/`PSP_OUT`) for A/B checks.
- **Checked on the Mac:** without input, 41 of 41 RDRAM hashes match the reference run of b74fb57;
  with the scripted input (`MT_PRESS`, 330 s), 67 of 67 match the `NATIVE=0` build. Call counts in
  the demo-match window are the same (162,077 `guMtxCatF`, 102,581 8003A128); the sine is called
  4,137 times instead of 213,436 because the native 8003A128 computes it inline.
- **On the PSP (expected, to be measured):** `guMtxCatF` was ~1,250 instructions per call (a TLB
  check on each of its 128 loads and 32 stores); the native one is ~470 with its 16 results in
  registers. It was 17.2% of the match's game logic; the whole set was about a third.

## Lessons from other N64 ports applied (2026-12-10)

From Daedalus (PSP), the SM64/MK64 PSP ports and SSB64PSP: don't emulate TMEM byte by byte, key
textures by their source, use the GE for images the game draws, hash once per frame.

- **TMEM loads recorded, not copied.** LOADBLOCK/LOADTILE from RAM only record what was loaded
  (address, layout, bytes); the texture is found by that key plus a content hash memoised per
  frame. The bytes are copied only when something reads TMEM itself (CPU-drawn images, the screen
  copies), in order, with records a later load wholly covers dropped. Match windows: ~18.7k loads
  recorded, ~1.6k copied, every match texture found by source.
- **More images on the GE.** The 384x224 transition snapshot (0x238040) and the 304-wide attract
  image (0x229CC0) are drawn by the GE now (images up to 512 wide; 64 images, 64 CPU images): the
  transitions no longer read back 1.5 MB per window. GE tile loads may start at any x.
- **RAM over an image.** Cartridge DMAs (`gfx_note_dma`) and CPU writes (RAM checked in bands of
  16 rows) put only the rewritten rows back from RAM; the rest keep what the GE drew. A read with
  another width or texel size than the image is RAM data, not the image. This removed the
  translucent boxes that showed over the court and the stands in replays (the game reuses the
  snapshot's memory for its data) and the duplicated strip at the right in wide mode (side strips
  of a full-width GE image are drawn from its edge column; VRAM rows run on past the picture).
- **Screen rows:** a texture up to 4 rows taller than the rows already in TMEM is still taken
  from the picture; a write over the start of the rows drops them instead of copying them out
  (GE waits in transitions: ~90-238 per window down to 1-2).
- Mac check passes (5 scenes, RAM hashes unchanged). Not checked on the Mac: PSP speed.

## PSP test of 697135c and fixes (2026-12-10)

The PSP logs showed the renderer at ~30 ms a frame in the menus (19.8 before, same display lists)
and 40-60 in matches; the user also saw noisy pictures after a while.
- **Menus:** the game builds a 32x32 thumbnail of the screen (0x0D7C10, ~230 rectangles a frame)
  that only its own CPU reads; the image was kept drawn because the draw over itself counted as a
  read. A read by a draw into the same image no longer counts: the thumbnail goes idle (as in
  5c23664) and its rectangles are left out, without copying screen lines for them.
- **Texture sources** keep their hash across frames (Daedalus): full hash when first seen, after a
  cartridge DMA over them and every 4 frames; 16 sampled words in between. 4 KB pages where a full
  hash found a CPU change are hashed in full every frame from then on (`MT_TL_VERIFY=1` counts
  sampled checks that missed a change: only the first frames of each CPU-animated texture).
- Palette hash remembered until something writes the palette half of TMEM; image RAM checks only
  for the 16-row bands a load reads, by sampled words between full hashes; TMEM marks by memset.
- **Exactness:** at the end of each task the loads still only recorded are done and the records
  dropped (a later task read them from RAM the game had changed: wrong TMEM bytes, a candidate for
  the noise). PSP: VRAM of a freed image is given back only after the GE has run what was sent.
- Mac: renderer samples -23% on the scripted match; the Mac VRAM now starts with noise and uses the
  PSP's allocator (no difference in any scene: not the noise). Mac check passes, screenshots equal.

## PSP test of 6894626's builds: noise and slowness after a mode change (2026-12-10)

The Bowser build was right until the user quit the match and chose another mode: then every
picture (backgrounds too) was noise and the game slow again. The exhibition build was slow from
its first menu. Reproduced on the Mac (new `quit` scene: exhibition, pause, Save → End Game →
Menu, the menus again, a new match). Causes and fixes:
- **Image copies left over game data.** A load the GE can't texture from VRAM (rows of the 304-wide
  menu background read 64 texels from x 248, a CI texture loaded as a block) copied the *whole*
  image back to the CPU (152 KB for 0x229CC0, 344 KB for the pause snapshot 0x238040), VRAM rows
  the CPU had written over included. The copy stayed: the menu's pictures, unpacked over the
  snapshot's memory, came out as the snapshot (noise), and every later load there went word by
  word (3.4 million words a window on the Mac, 0.4-2.7 million on the PSP) and hashed the whole
  copy every frame. Now a spill copies only the rows the load reads, only rows drawn and not
  written by the CPU since; it is hashed when made; an image the CPU wrote all over is freed
  (`images written all over` in the PERF line) and loads only of rows the CPU took back go the
  normal way. Where CPU copies overlap, the one drawn last wins.
- **RAM baselines** of GE images are taken when drawn (16 words a band; full hash at the first
  read), not at the first read: CPU writes between the draw and the read were taken for drawing.
- **TMEM past its end:** the pause's blur loads rows 0..y+4 of the screen per 5-row strip (longer
  than TMEM); the RDP reads the strip's rows where they wrapped to TMEM's start. The tile is now
  moved down to the rows sampled and decoded with the wrap (the pause background was noise with
  the players and score displaced), and rows of such loads that are loaded over are not read.
- Side effects checked against the CPU path (`MT_GE_IMAGES=0`, same pixels): the title screen
  lost vertical bands of shifted columns, Piranha's Court Select its noisy castle, Ring Shot's
  court is clay again (it was green). The CPU path lacks the wall decorations of the matches
  (3D drawn into images): the GE path is the complete one there.
- Mac check: six scenes, new limit `MAX_SLOW` on word-by-word loads per window. Host scripts take
  the stick too (`vi:buttons/x/y`). `MT_GI_DUMP` also dumps the CPU's images (`off-*.ppm`).

## PSP test of fcd4d28: speed in every mode (2026-12-10)

Mode changes now work; the VS screen showed noise once, the first time. Exhibition is never at full
speed; the Bowser Stage is, until a power shot. The renderer (T17) is the cost: exhibition 33.7 ms
per task (5,186 commands, 1,905 vertices, 249 TMEM loads a frame) against a 33.3 ms frame for the
game, its audio and the renderer together; the Bowser Stage with power shots 53-59 ms (5,000-5,700
vertices, about 1,000 triangles into images, 1,800 triangles outside the screen). The GE waits
0.1 ms a frame: the CPU is the limit. The phase split is flat (display list 18-21%, TMEM loads
16-20%, vertices 11-16%, rectangles 10-13%, texture lookup 6-11%); the Mac renderer does the same
work about a hundred times faster, so the Mac cannot rank the PSP's costs. Changes:
- **Screen-mixing effects** (glows, sparkles, the power shots' trails): each such rectangle worked out
  again how to draw itself with GE blending, up to ~80 runs of the combiner on probes; now once per
  combiner, cycle type, prim, env and prim LOD (`um_lookup`).
- **Vertices on the VFPU**: both transforms of a vertex in two `vtfm4.q`, the matrices kept in the
  VFPU for the whole G_VTX (the MK64 port's code). Checked at the first use against the C code in
  both register orientations; the C code stays if neither matches (logged).
- **Frames left undrawn when the game runs late** (PSP only; `MT_FRAMESKIP=force` on the Mac skips
  every other task that may go): the renderer never writes the game's RAM, so leaving a task
  undrawn changes nothing but the frames shown. At most two in a row, only after a drawn task that
  took 12 ms or more and when real time is 8 ms or more past the VI. Never a task whose display list
  (walked first, every branch followed) draws into an image the last drawn task did not draw into
  (snapshots drawn once and shown for many frames). Forced on the Mac: half the tasks undrawn, game
  RAM identical, every screenshot of five scenes pixel-identical to the normal run (the demo's
  differ by a moving detail).
- **Image lookup by TMEM loads** walked every image's 360-byte record; the ranges they answer for
  are now kept packed (`gr`), rebuilt when an image changes.
- **The game's object test widened** to the wide screen (`mt_cull_x_scale` = 4:3 width / screen
  width x 0.97 = 0.733, a constant: the same on both PSPs): the right net post and the umpire
  vanished when the players moved left. This changes the game's RAM on purpose (it draws more):
  new reference hashes, the same with the GE images, the CPU path and forced undrawn frames.
- The profiling build hooks the renderer's functions too, so the next `prof.txt` splits its time
  by function instead of only by phase.

## PSP test of a1fab7b: jerky and sped up, a freeze in Ring Shot (2026-12-11)

Both builds felt sped up and jerky; the profiling build froze the whole PSP in Ring Shot (after an
exhibition; no HOME menu, switched off) and showed noise once at the VS screen. Findings:
- **The game ran at the console's speed** (300 VIs in 5 s: the PERF window's 4961 ms leave out the
  39 ms RAM hash), where fcd4d28 ran exhibition at about half speed. But only 51-64 of every 150
  game frames were drawn in matches: the frame skip took the time since the current VI for
  lateness, and a frame normally starts 8 ms or more after its VI (the audio and the game run
  first), so it skipped two of every three frames even with 30% of the time asleep.
- **Fix:** lateness = how late the last VI reached the game (`sched_late_us`, set when the VI is
  given: 0 after a pacing sleep). A task is left undrawn only once the game is a whole VI late, two
  in a row only when three VIs late. Not shipped before a simulation on the Mac: `MT_PACED=<vi>`
  (real time from that VI on), `MT_GFX_SLOW=draw,game` (each task takes `game` us, each drawn one
  `draw` us more: the PSP's measured costs) and `MT_FRAMESKIP=auto` (the PSP's decision logic).
  Exhibition paced from VI 12600 (the match), per 150 game frames: 22+8.5 ms (under budget) 150
  shown; 27+8.5 ms (exhibition on the PSP) 131 shown, never two undrawn in a row; 40+9 ms (Bowser
  with power shots) 90 shown, none in a row; all three at full speed (300 VIs in 5.0 s). 62+9 ms
  (the hooked profiling build) 75 shown, about 12 in a row, the game at 79% speed: past that, the
  game slows down rather than showing one frame in three.
- **The freeze** did not happen on the Mac (exhibition, then Ring Shot, two of every three frames
  undrawn; the VS screen shot every 4 VIs: no noise, no warnings). The log stops with nothing wrong
  (the writer flushes about every 2 s). A frozen HOME menu fits a GE that never finished a frame. A
  **watchdog** thread (priority 0x11) now logs a GE wait over 1.5 s with the GE's last addresses
  and cancels its queue (`sceGeBreak(1)`) so the game goes on, and logs a game that has not moved
  for 4 s with the thread, the renderer's command and any Memory Stick read in progress.
- The profiling build hooked the renderer's functions: 62 ms a task against 35 in the normal build,
  too distorted to rank them. The hooks are now `PROF_GFX=1` only; the profiling build instead has
  finer phases (triangles with their culling, skip decisions, image changes, task start/end) and
  compiles the renderer with `-Os` (78 KB of code instead of 100, against a 16 KB instruction
  cache): its ms per task in the same scene against the normal build's says which is faster.

## PSP test of 27938bc: smoother but "sped up", VS noise again (2026-12-11)

- Normal build: exhibition (a heavy court, about 7000 vertices a frame with the players' shadows)
  50-54 ms per drawn task, 63-70 of 150 frames shown; Bowser 24-25 ms, 116-128 shown; Ring Shot
  40-45 ms, 70-80 shown; the game at full speed or a little under (5.0-6.3 s per 300 VIs). The
  profiling build (renderer at `-Os`) took 38-46 ms in Bowser and 65-71 in Ring Shot: `-Os` is
  60% slower than `-O2` on the PSP, so the instruction-cache idea was wrong; back to `-O2`.
- The console's speed: the PAL longplay (30 fps video of a 50 Hz console) repeats every sixth
  video frame in matches, Ring Shot and the other modes sampled (325-5800 s): a new picture every
  2 VIs, the game's full rate, with rare slowdowns. So the port's 2 VIs per game frame is right;
  the "sped up" feel was not the game's speed.
- The cause: frames went on screen as soon as drawn. A slow frame came late and the quick ones
  after it caught up (and the frame skip made the steps uneven), so the motion rushed and stalled.
  Simulated on the Mac with the PSP's costs and a spread of +-4-6 ms (`MT_GFX_SLOW=draw,game,spread`,
  now applied only to paced VIs), counting how many frames stayed on screen as many VIs as the
  game moved: Bowser-like 116-150 of 150, Ring Shot-like 48-65 of 77, the heavy exhibition 14-28
  of 64.
- Fix: frames go on screen at their pace. Each drawn frame gets a time: its game time (the real
  time of its task's VI) plus a delay of whole VIs, enough for the slowest of the last 16 frames
  plus half a VI (grows at once, drops one VI after 16 frames that fit, at most 8 VIs; a slower
  frame is shown when ready and not counted). On the PSP a thread at priority 0x10 wakes at each
  vblank and flips the waiting frame at the vblank nearest its time (`IMMEDIATE`, in the vblank);
  one frame waits at most (a second waits in `gb_present`); the picture drawn next is neither on
  screen nor waiting. The old code could start drawing into the picture still on screen when two
  frames finished within one vblank (cheap 2D frames catching up). The Mac simulates the 59.94 Hz
  vblanks (`MT_PACE=asap` = the old way). Same costs: Bowser-like 147-150 of 150 even, Ring
  Shot-like 75-79 of 78, heavy exhibition 59-64 of 64; the game's speed unchanged or better; frames
  on screen 10-25 ms later than before (Bowser about 50 ms after their game time, Ring Shot 85,
  heavy exhibition 133). `GFX motion` in the log counts it on the PSP.
- VS noise: no warning in either log; not reproduced on the Mac.

## PSP test of 44ee5fa: approved; the standard, shadows, VS noise (2026-12-11)

- The user: both builds feel good and the same. 44ee5fa is the floor every later change must
  meet or beat (audio, the players' shadows, ad hoc): speed, frames shown, smoothness. Its PSP log:
  4.94-6.0 s per 300 VIs, 59-139 frames shown per 150, about 93% of them moved at the game's
  speed, 63-137 ms between a frame's game time and the TV, no warnings.
- `tools/psp-sim` holds the PSP's characteristics on the Mac. `fit.py` fits the renderer's time per
  drawn task on the PSP logs' counters (least squares, non-negative; the target is ms per task less
  the wait for the frame before): `src/psp_cost.h`, 2.1 ms rms over 64 windows of 27938bc and
  44ee5fa. `MT_GFX_SLOW=psp[,game,spread]` makes each drawn task take that time on the Mac (plus
  10 ms of game CPU per task and a spread). `run.sh OUT` plays four scenes in real time from a VI
  (exhibition with the VS, Bowser with power shots, Ring Shot, Piranha) with the PSP's frame skip
  and `judge.py` compares them with `standard.txt` (written from a 44ee5fa-equivalent run): slower
  game, fewer frames shown, less even motion or more delay than the standard fails. Predicted
  renderer ms per task match the PSP: Ring Shot 43 (40-45 measured), Bowser 26-29 (24-25), heavy
  court 46-47 (50-54). Refit `psp_cost.h` when the renderer's costs change (new PSP logs).
- Host `MT_PACED=n` started real time at boot (minutes of sleep at VI n): it starts at VI n now.
- The players' shadows: the game draws each silhouette into a 64x64 8-bit image on the GE every
  frame (about 1200 triangles a task, 6 ms on the PSP) and lays it on the floor in black with
  alpha a * (1 - silhouette), the tile mirrored (origin one 64-texel period away, so the
  silhouette is flipped). Both failed: the alpha (a negative slope on the texel) clamped to 0, and
  the GE (no mirror) clamped to the image's white first row. Now the screen is multiplied by
  (1 - a) + a * silhouette (BLEND texture function, vertex colour 1 - a, white environment, GE
  blend = destination times source), and a mirrored tile whose origin is an odd number of periods
  away runs the GE's coordinate backwards. Shadows show under the players, the net post and the
  umpire, cast diagonally as in the console longplay. Same GE work as before (the triangles were
  drawn, invisible); vertex colours stay on the fast path.
- VS noise ("cuadros de ruido" when the dividing line and the VS come, sometimes; the first VS
  an earlier time): still not seen on the Mac, with PSP timing, frame skip and VRAM full of
  noise. Ruled out: depth rounding at the split (GE-like rounding changes isolated pixels only),
  list overflow, cache coherency of the list and vertices, texture eviction, VRAM pressure (600 KB
  free), dirty VRAM in new images. Found and fixed one PSP-only hazard: draws into an image used
  the game's scissor (384x224) while the images are 64x64, 32x32, 304x8: the GE stops only at the
  scissor, so anything past an image went into the next image's VRAM (the Mac clipped to the
  image). The scissor is now kept inside the image, and the Mac draws past an image like the GE.
  No draw went past one in the scripted exhibition, so it is not proven to be the noise.

## Audio (2026-12-11)

- **The game's microcode in C, bit-exact.** `src/audio_hle.c` runs the game's NAudio-style audio
  tasks (the high-level way, as mupen64plus-rsp-hle) and falls back to the recompiled `aspMain`
  for anything it does not do (never seen). `MT_AUDIO=check` runs both on every task and compares
  DMEM and every write: 66,535 tasks in the five scenes, 0 differences, 0 fallbacks. On the Mac
  the HLE takes 60-130 us a task, the recompiled microcode 260-310.
- **Chunks see their own writes.** The game's library processes a task in ~3 chunks of 184
  samples, each reloading the state the chunk before saved: reads must see the task's own earlier
  writes. Without that (first version) the state was stale and the sound had ~1,400 clicks a
  minute; now 0-1.
- **Determinism for ad hoc (depth 3; 5 since the fccb1f4 test, below).** A task's completion
  reaches the game at once, as before; its writes go into RAM when the game starts the task three
  (now five) later (the same emulated moment on every machine, whatever the Media Engine's speed),
  and the tasks in between see them through overlays (older first). Depth 5 leaves the RAM hashes
  of all six earlier scenes identical to depth 3's. Everything a task reads is copied by the CPU when the task starts
  (~16 KB: the command list is rebuilt in place for the next task, decoder states are reset
  within 1-3 tasks): with the copy, 0 bytes the task read changed under it at lags 1-3
  (`MT_AUDIO_RACE`). Depth 0 to 3 give the same RAM and sound in the attract scene; in the other
  four, the same except at one scene change (VI 2064): the game's audio thread zeroes ~38 pieces
  of a reverb buffer the task just wrote, and with the writes some tasks later they land after
  the clear. The RAM hash differs at VI 2100 only, the sound 1.2 s of reverb tail (34.4-35.7 s),
  identical for depths 2 and 3. Deterministic on every machine, so kept. Depth 2 was the first
  choice; the PSP simulation showed why it is not enough: when the game runs late it starts 2-3
  audio tasks ~1.5 ms apart, and the main CPU waited for the Media Engine 41-96 times every 5 s
  (up to 307 ms a window), which put Ring Shot's delay at 113 ms against 69.
- **Faster where the Media Engine spends most, still bit-exact.** The envelope mixer writes each
  of its four buffers on its own and takes the cheapest exact path per buffer: lane gains while
  the volume ramps, one gain once the lanes agree, and at gain 0 (the wet buffers most of the
  time) only a range check, since MIX with gain 0 changes only samples beyond +-16384. The
  resampler reads its input window once into a plain array when the output does not overlap it
  (52 instructions an output on the PSP instead of 76) and leaves the microcode's scratch values
  as it would. `MT_AUDIO=check`: 0 differences in every scene.
- **The console's audio interface, modelled.** `osAiGetLength` and `osAiGetStatus` returned 0, so
  the game always made its largest buffer: 33,116 samples a second, 3.5% more than the console.
  Now a FIFO of two buffers plays at the DAC's rate in emulated time (`osAiSetFrequency(32000)`
  returns 32006 Hz as on NTSC; a buffer given while full is refused, as libultra does): 625 KB a
  window, exactly 32,006 Hz.
- **Media Engine.** `mt_me.prx` (`tools/me`, shipped next to EBOOT.PBP, never written by the
  EBOOT) starts the second core with the recipe of psp_mk64_portable's mk64k.prx (MIT: stub,
  cache handling, sysreg sequence, a signature to find the EBOOT's control line since ARK passes
  no module arguments), and runs a queue of jobs in order. The EBOOT writes its whole data cache
  back before queueing a job and invalidates the job's lines before reading its results; the job
  writes only 64-byte lines of its own. Without the Media Engine (an emulator, no PRX, no answer,
  a job over 500 ms) the jobs run on the main CPU. After a resume the PRX starts the core again
  and a lost job is done again on the CPU.
- **Sound out (`src/aout.c`).** The game makes sound in game time; on the PSP the game runs at
  83-100% of real time (44ee5fa), up to 31% slower in the profiling build. The sound is stretched
  to real time without changing its pitch (WSOLA, as Dolphin's audio stretching: 32 ms pieces
  overlapped by half, each taken where it best continues the one before, searched on sums of 8
  frames then frame by frame; while the natural continuation is close enough it is taken as is,
  so nothing changes at full speed). The stretch is the game's measured sound rate over the last
  2 s, corrected by what is waiting (aim 96 ms, about the picture's own delay, so they stay
  together). Running dry (the game made no sound for a while: a load, the VS screen) fades out
  and back in once 96 ms are waiting; the aim then grows by 32 ms (to 192 ms at most) and comes
  back over ~10 s. An SRC channel at 32 kHz plays it from a thread above the game (0.1 ms of CPU
  per second of sound on the Mac). `MT_WAV_OUT` on the Mac writes what the speaker would play,
  in real time. Exhibition in real time with PSP costs (tools/psp-sim's set-up): at full speed
  stretch 1.000, 0 pieces moved, 0 silences, 0 clicks; with the game slowed (20 ms of game CPU a
  frame) the same once past the VS screen, where the game stalls 128-133 ms and the sound runs dry
  2-3 times (fades of 100-300 ms, as the picture stops too). The first version (an integrating
  controller) learnt a slowdown in ~10 s and ran dry meanwhile.
- **Determinism checked.** The exhibition run in real time with frame skip, PSP renderer costs,
  the Media Engine's simulated timing and two game speeds gives the same RAM hashes as the
  unpaced run (52 of 52 windows). New `tools/mac-check/baseline` from this build (the audio now
  writes RAM and the AI sizes buffers as on the console).

## PSP test of fccb1f4: sound works; doubles slow, VS noise every time, frozen exit (2026-12-11)

The user: the sound works. Exhibition (and a little the cup) got slow once in doubles; Bowser in
doubles stays smooth. The VS screen now always shows noise (in the texts and the dividing light).
The profiling build froze the whole PSP when the Bowser match ended (it switched itself off later).

- **Why doubles got slow: the Media Engine was saturated, and the simulation did not know.** The
  PSP's attract log (3f5f8b07; RAM hashes identical to the Mac's through VI 1500) sampled jobs of
  5.3-5.8 ms in light windows, then 14-47 ms (a backlog), and the game waited for the audio 223 ms
  (VI 1200) and 762 ms (VI 1500) every 5 s. The cost model guessed 4-6 ms a task ("a third of its
  time"): the real jobs took 2.0-2.25x its per-unit estimates, plus the overlays, which looked at
  every write of the two tasks before for each DMA row (60-88k a task, ~0.03 us each). The
  sampling itself (the CPU waited for every 300th job, up to 47 ms) added hitches. With the model
  refitted (`MT_SIM_ME=old` prices fccb1f4's code: VI 1500 waits 1259 ms, as the PSP's backlog)
  the simulation reproduces the slowness; doubles have 300-340 commands, 400-650 ADPCM frames and
  ~1000 resample and envelope groups a task.
- **Fixes, every one bit-exact (`MT_AUDIO=check`: 0 differences in singles, doubles, cup doubles
  and attract, 240 windows):** an index of each task's writes by 256-byte piece (190-350 looked at
  a task instead of 60-88k); the kernels rewritten for the PSP's compiler (ADPCM 0.49x the
  instructions; the resampler reads a plain copy of its window also in place when the output
  trails the input at pitch >= 1, 94-97% of groups instead of ~75%, and drops the inner clamps the
  game's filter table cannot reach, 41 instructions an output instead of 53; the envelope at gain
  0 checks 8 samples with 5 instructions a word; the mixer by words); DMEM in the Media Engine's
  own memory; no sampling wait (each job counts its own CP0 cycles, per kind of work, for the
  log); and five tasks of room instead of three (the game starts 3-4 audio tasks in a row when a
  drawn frame takes ~60 ms: in the simulated doubles the waits went from 1.2 s to 0.2 s in 4.5
  minutes). The Media Engine's queue has 8 slots now (4 could not hold 5 tasks: the game would
  have waited, or a slot been reused); `mt_me.prx` and the EBOOT check each other's version.
- **A boot bench on the Media Engine** (log BOOT line): its Count rate, an instruction, a
  multiply, loads and stores to main RAM and its own memory. The model's 2.25x is a fit, not a
  measure: the next PSP log's per-kernel counts refit `audio.c`'s constants.
- **The VS noise:** the doubles VS logo is a CI texture the game loads (by blocks of width 1) from
  memory that was its third screen 12 VIs before; the renderer still took that address for a
  screen and read the GE's last picture of it. A load now reads a screen's picture only when it
  reads it as that screen (the texture as wide as the screen). 9cc7098 shows the noise blocks in
  that frame on the Mac (VI 13510 of the doubles script); now the logo is clean. Every 10 VIs of
  both doubles VS screens are in `tools/mac-check` and `tools/psp-sim` (look at them).
- **The frozen exit:** the Media Engine's control line shared its 64-byte cache line with a
  variable the CPU writes (cached), so a write-back could undo what the uncached side wrote; the
  EBOOT could also end while the Media Engine still ran its code. The line is a whole cache line
  now (checked at compile time) and the EBOOT waits (300 ms at most) until the Media Engine says it
  left for its parking loop in its own memory.
- **The main CPU's part of the audio halved (~540 to ~290 us a task, simulated).** With the
  Media Engine fixed, cup doubles still showed frames ~30 ms later than 9cc7098 (114 against 84
  ms): with no main-CPU cost the simulation matched 9cc7098. That cost is the copies: what a task
  reads at its start (16.9 KB) and its writes into RAM five tasks later (16.9 KB). Most of it is
  the reverb's 8 KB delay line, which every task writes in pieces and the next four tasks read
  and write again. Each task's writes are now known from its list (SAVEBUFF and the three
  states; checked when it is applied), a map keeps the newest task that writes each 16 bytes (and
  counts, for each write, the pieces a later write takes over, so applying needs no pass over the
  map), and the main CPU skips what an in-flight task serves or rewrites: 9.7 KB in, 2.1 KB out
  (only the AI buffers) a task, ~1800 map pieces set or looked at (modelled at 0.04 / 0.03 us). The RAM at every hash and the sound (the Mac's WAV) are byte-identical to
  copying everything. The log splits the main CPU's time per task now (to refit the 80 us base and
  14 us/KB on the PSP).
- **The gates cover every mode now.** `tools/psp-sim` plays exhibition, doubles, cup, cup doubles,
  Bowser, Ring Shot and Piranha (4 at a time) and also fails when the audio keeps the Media Engine
  over 60% busy in any window or the game waits for it over 20 ms a window. Doubles and cup carry
  9cc7098's numbers (the last build without audio) as their standard. `tools/mac-check` has the
  three new scenes too. `tools/psp-mem/check.sh` predicts the PSP's free memory while playing
  from the EBOOT's size against fccb1f4's (6512 KB measured) and fails under 4 MB (room for ad
  hoc).
- **Simulated results of this build (`tools/psp-sim`, all at the standard):** exhibition 5044
  ms/300 VIs, 90.8 frames shown (91.8-92.7 in other runs; 95.1 with no audio, 96.9 for 9cc7098),
  delay 90 ms; doubles 5500, 72.6, 130 ms; cup 5018, 95.9, 85 ms; cup doubles 5098, 75.5, 104
  ms; Bowser 4996, 109.8, 75 ms; Ring Shot 4993, 75.1, 78 ms; Piranha 4997, 72.4, 120 ms. Media
  Engine at most 58% busy in a window (cup doubles' longest task 11.7 ms); main CPU 270-333 us a
  audio task; the game waits for the audio 10-180 ms in 4-6 minutes. What is left of the gap to
  9cc7098 is the main CPU's copies (~1.3 frames shown a window per 100 us a task); the 80 us base
  (cache upkeep of the 90 KB job, parsing) is a fit: the PSP log's split refits it next.
  `tools/psp-mem/check.sh`: 6258 KB free expected while playing.

## PSP test of a5b0b63: the normal build approved; the simulation recalibrated (2026-12-11)

The user played the profiling build first (battery 93%) and the normal one last (90%): the normal
build is "el mejor, el más fluido, sin lag", maybe a few sound skips; both are perfect at Bowser;
the profiling build is still slow in exhibition, cup and Piranha. From now on the user gets one
EBOOT, the normal build: the profiling build hooks every game function (+15% game logic, +5-7%
renderer, +30% audio thread) and always plays slower.

- **What the PSP measured (log 808d794d):** exhibition doubles 6778-7530 ms/300 VIs (~70% of the
  game's speed; it still looked smooth), renderer 55.8-59.2 ms a drawn task, game logic (T4)
  9.0-9.8, audio library (T3) 2.8-3.7, audio tasks' main CPU (T18) 1.5-1.7 ms a game frame;
  singles 5132-6496; Bowser doubles 4943-5612, asleep 0-80 ms a window (no margin). The audio
  tasks' main CPU is 584-928 us a task: the 16-byte map costs ~0.3 us a piece on the PSP, not the
  0.03-0.04 modelled (start ~ 162 us + 38.4 us/KB read), so a5b0b63's "halving" did not happen
  on the PSP. The ME bench printed "Count 0 per ms": the ME's Count does not tick there, so the
  Media Engine's own time is unmeasured (its waits were 0-14 ms a window).
- **The simulation had been optimistic** (it passed doubles at full speed): the game's CPU was a
  constant 10 ms a task and the audio's main CPU a model. Now, on the Mac only, both are priced by
  the Mac's own instruction count per thread (`plat_thread_instr`: macOS keeps the CPU's fixed
  counters per thread; the same count in every run to 0.01%): the game's CPU is 10 us a thousand
  instructions of every game thread but the renderer's and the audio task's (`PSP_GAME_K` in
  `psp_cost.h`; the Mac 981 and 1294 thousand a game frame in singles and doubles against the
  PSP's 10.0-10.6 and 12.4-13.8 ms), the audio task's copies 7.7 / 7.5 us a thousand + 26 / 17 us
  (the Mac 63.6 / 25.2 thousand against the PSP's 490 / 190 us). A first try used the Mac thread's
  CPU clock: 55-78 us a game frame for the same work, by the core it ran on, so the simulated speed
  of the same build went from 5831 to 7012 ms/300 VIs between runs (and the wall time per thread
  was useless, the Mac's switches dominate it). The renderer is refitted on a5b0b63's and
  fccb1f4's logs (70 windows, rms 1.8 ms). The calibrated run of a5b0b63 (`MT_AI_LATE=1`) is the
  standard now (`tools/psp-sim/standard.txt`); the judge compares frames a real second (frames per
  300 VIs counted a faster game as worse), counts the speaker's dry-outs (fails on more) and prints
  the share of the time asleep: the margin for ad hoc. What it still does not match: in doubles it
  shows the PSP's frames a real second (10.5 against 10.6) and renderer time (54 against 56-59 ms)
  but leaves more tasks undrawn (56 drawn of 150 against 69-83), so its game runs nearer full speed
  (5670 against 6778-7530 ms/300 VIs); outside the game's threads both spend 1%. Likely the timing
  of the game's work: the simulation spends it all before each graphics task, the PSP spreads it
  over the game's threads, so the lateness the frame skip reads differs. Builds are compared under
  the same model, so the gate holds; a PSP log is still the judge of absolute speed. The
  simulation's own waits (the audio's priced copies, the early sending) run Mac instructions in the
  game's threads: they must not count as the game's work (`sched_not_game`), or the price is paid
  twice and more (the first run of the early sending showed T3 at 1856 thousand instructions a
  frame instead of ~300, and every mode 30-80% slower: a fault of the model, not of the game).
- **Where a drawn doubles task goes (~57 ms):** constant 6.6, triangles 2563 x 8.25 us = 21,
  batches 241 x 49 us = 11.8, TMEM 4.7, the shadows' triangles 1864 x 4.6 us = 8.6. The TLB slow
  path runs 1.29 M times a window. The profile: renderer 67% of the samples, T4 17.7%, T3 8.5%,
  T18 4.4%; hottest game functions `func_seg31_800CB470` (~490 us a call) and `func_seg19_802ED7E0`.
- **The ROM cache is not the problem:** replaying the Mac's DMA traces through an LRU, matches
  miss 2-5 blocks a window at 2 MB (4 MB: -40%, more: nothing); the PSP's big miss counts are at
  loads, where the long sound gaps (300-560 ms) are too.
- **Sound skips in a match:** each AI buffer reached the speaker only when its audio tasks'
  writes went into the RAM, five tasks later, so the sound came in bursts up to 100-200 ms apart
  when frames took long, and the speaker (at ~41-48 ms at its lowest) ran dry. Now each AI buffer
  goes out as soon as the Media Engine has done the tasks before it (looked at each audio task,
  each VI, each graphics task and every 1024 display-list commands): it is read from the RAM with
  those tasks' writes laid over it, oldest first, as the RAM will be once they are in; nothing is
  written into the RAM, so the game runs exactly as before. `MT_AI_LATE=1` (Mac) keeps the old
  way. The Mac's recorded sound is byte-identical both ways in all 9 mac-check scenes (singles,
  doubles, cup, cup doubles, Bowser, Piranha, Ring Shot, attract, quit), RAM at the baseline;
  99.7% of the buffers go out early (`PERF audio to the speaker`). The PSP side polls the Media
  Engine's queue (`plat_me_poll`: collects done jobs in order, as `plat_me_wait` would, never
  waits).
- **Gates tightened (the user: no new noise, always at the VS screen; test every mode, singles
  too).** `tools/mac-check` now shoots every 10 VIs of every VS screen (exhibition 12300-12600,
  cup 11100-11400, doubles, cup doubles, both of quit's) and Ring Shot's start, and fails unless
  every screenshot (1279) is pixel for pixel a5b0b63's (`baseline/<scene>-shots.txt`, written with
  `--write-shots` from a5b0b63's own binary; rewrite it only after looking at the new pictures).
  `tools/psp-mem`: fccb1f4's reference forgot two blocks taken in the game (CPU images 768 KB,
  one frame's textures 512 KB): a5b0b63 has 4965 KB free while playing on the PSP (8293 after
  loading), not ~6250. Still over the 4096 kept for ad hoc; the 2 MB static `mt_page_table` is the
  biggest block to win back.

## Exhibition and doubles toward Bowser's speed (2026-12-14)

The user (log 5427bcb1, build 04e2949): exhibition is not as fast as Bowser, "que sea perfecto".
On that log the exhibition match (court CA4170) runs at ~81% of the game's speed: 6139 ms a
300-VI window, 63 of 150 frames drawn, the renderer 56.5 ms a drawn task (Bowser 37.8-39.3) with
11178 commands and 7226 vertices a task (Bowser ~6600 and ~2900), the GE never waited for. One in
two drawn keeps the speed only under ~38 ms a drawn task.

- **Exact speed-ups** (all 9 mac-check scenes pixel for pixel and sound byte for byte): f2b and
  the vertex colours through a signed conversion (an unsigned one is ~20 instructions on the PSP);
  ge_color remembers its last result (a quarter of the vertices repeat the shade before; a
  combiner with all slopes 0, the shadows, gives one colour); palettes hashed again only when
  their own 128 bytes of TMEM change; a cartridge DMA skips the 1024 texture sources unless one is
  in its 64 KB regions; gi_begin's fast path for the same image again; the triangle state worked
  out before the waiting triangles are drawn, so the same state keeps one draw (batches a task in
  the match windows about halved: exhibition 85.7 -> 49.4, Bowser 50.8 -> 20.9 over the run);
  load_vertices keeps what it reads in locals (with -fno-strict-aliasing every colour byte stored
  made the compiler read the geometry mode, lights and fog again), reads the RAM directly and works
  out the clip codes from registers; a texture load from RAM no image is near (64 KB regions)
  skips the image list; the 128 screen strips a frame copied into the idle 32x32 screen sample
  (every match, Bowser too) are only recorded (each covered by the next), not copied.
  mac-check caught a first try of the region filter: quit's menus differed in one row (4 of its
  pictures) because gi_src, finding no image, still marks views only filled so far as used (their
  fill ranges), and an image not drawn yet (an empty range) still meets a load over its first byte;
  the regions now cover both ranges, empty ones included.
  The Mac's instructions per drawn task: -4% (exhibition 3300k -> 3158k, doubles 3904k -> 3747k,
  Bowser 2819k -> 2711k). psp-sim (count-based): the renderer 37.9 -> 37.6 ms in exhibition, 54.2
  -> 52.3 in doubles, 33.5 -> 30.7 at Bowser.
- **The PSP's own cost per unit is the open question** (from 323746b7's split: ~0.76 us a
  command for the display list alone, ~1.6 us a vertex with the transform on the VFPU, ~22 us a
  TMEM load), several times what the Mac's instruction counts would give. The hot renderer code
  (gfx_run_task 15 KB, get_texture 10.6, rect_draw 13, load_tile 5, load_vertices 4.8) is far over
  the 16 KB instruction cache. e051f52 tried `log_write` cold and gfx.c / gfx_gu.c built with
  `-freorder-blocks-and-partition` (9 KB of rare blocks out of the hot code): **it broke the game
  on the PSP** (user, log 9b31344f: characters without eyes and wrong shadows in the intro movie,
  texture loads from past the end of the RAM, 58 MB a window, the frame skip's log line garbage,
  then a freeze that switched the PSP off at the title screen). gcc left the %hi of some addresses
  in .text and their %lo in .text.unlikely; the PSP's loader pairs each HI16 relocation with the
  next LO16, so those addresses came out wrong (47 in gfx.o). The Mac cannot show it. Reverted,
  and `tools/psp-mem/check.sh` now runs `relocs.py`: every HI16 of every PSP object must be
  followed by the LO16 of the same symbol in its section (all 64 objects paired after the revert).
  Lesson: a PSP-only build flag changes nothing the Mac gates see; only a check of the PSP binary
  itself can clear it.
- **The normal build's log now has `GFX time split`** (sampled at every vblank by the thread that
  puts frames on screen), so every PSP log shows where the renderer's time goes, not only the
  profiling build's.
- **Frame skip: the second undrawn frame in a row as soon as the game is a VI late** (it was three
  VIs). A drawn task too slow for one in two let the game fall behind until the scheduler gave
  the time up at 100 ms late (the lost speed). Simulated: doubles 90.6% -> 95.9% of the speed,
  cup doubles 97.9% -> 99%, the same frames a second (10.5, 11.3), the delay to the screen 133 ->
  105 ms (cup doubles 131 -> 101, Ring Shot 130 -> 93, Piranha 128 -> 99), motion as even
  (doubles 93.7% -> 97.2%). Host: `MT_FS_LATE2=50000` gives the old rule.

## The PSP switched itself off in a cup doubles match; every mode played to its end (2026-12-14)

The user (log 4d80877a, eeprom a601ecb6, build c71bcea): "todo va rápido", but Bowser feels more
fluid than the other modes, and "cuando pasé en copa al siguiente partido, se bloqueó la consola y
se apagó"; earlier builds also broke "cuando se acaba" a match; "el juego debe ser probado de inicio
hasta el final completo", in every mode.

- **What the log shows.** 339 s, 9 matches loaded, each left 20-45 s in from its pause menu:
  exhibition singles and doubles, Bowser Stage singles and doubles, two normal-court singles, cup
  singles (intro, menus, match), then cup doubles (intro 308.0 s, menus 309.9, match 312.0; the
  same loads as the Mac's cup doubles start). The log stops at 339.04 s (VI 18900, its PERF
  window), 27 s into that first cup doubles match: no error, no watchdog line (it logs a game
  stopped for 4 s and a GE stuck for 1.5 s), no exit line, so the whole PSP stopped (or the Memory
  Stick did), not one thread. Battery 85% at the start. Nothing unusual in the last windows (free
  VRAM 196 KB, texture cache full and evicting as everywhere, no ROM read errors). The eeprom.bin
  is the blank one written at the start (no eeprom.bin was there). Of the user's ~50 PSP logs none
  reached the end of a match; the abrupt ends: a1fab7b, fccb1f4 (frozen exit, fixed), e051f52
  (the relocations), c71bcea (this one).
- **tools/full-match** (new gate): every mode from the boot to the end of its matches and the
  screens after them, on the ASan/UBSan build (`make host-asan`) with the real renderer: exhibition
  singles and doubles, Mushroom Cup singles and doubles (its three matches, the final in two sets,
  the trophy, the save, a new cup), Bowser Stage singles and doubles, Piranha Challenge, Ring Shot
  (left from its pause menu twice: it ends only when the rings are scored), and `marathon`: the
  user's session in one run (tools/full-match/marathon.py: the same modes in the same order, each
  left ~25 s in, the cup singles with End Game, then the whole cup doubles). Matches play
  themselves: player 1 held as a computer player from the match setup (RAM 80065238 = FF, the
  controller byte; 00 is controller 1), and in the cups player 1 always serving (80153445 = 0).
  MT_WATCH / MT_POKE (plat_host.c) watch and write game RAM at every controller read. RAM found:
  80153445 server; 8015344A/4B points of each side (0/15/30/40, then deuce and tiebreak values);
  4C the last point's winner; 4D/4E games; 4F/50 sets; 80065217/1B/1F/23 characters of players 1-4;
  80065238-3B their controllers (FF: computer). Cup pause menu: five icons, the fifth "Save" (save
  and quit) opens the save slots with End Game below them (down three times, A, left off Cancel, A).
  Runs: all scenes with every frame drawn and with `MT_FRAMESKIP=force2` (the PSP's undrawn
  frames); the marathon also PSP-paced (`MT_PACED=1 MT_FRAMESKIP=auto MT_GFX_SLOW=psp`). The Mac
  never reproduced the freeze: no sanitizer report, no error, every match ended and every cup won.
  The script runs a copy of itself (editing it once broke a run in progress).
- **Crash reports on the PSP** (the Mac cannot show a PSP-only fault): mt_me.prx (now version 3,
  replaced together with the EBOOT) registers a default exception handler (tools/me/exc.S). A CPU
  exception in a user-mode thread saves the registers into the EBOOT's `mt_crash_blk` (me_share.h,
  struct MtCrash) and returns into `mt_crash_entry`, which logs `CRASH: CPU exception ... at ...,
  bad address ..., in thread ...; main() at ...` and the registers (LOGE: written at once), then
  the error screen. Map an address: subtract main()'s run-time address, add main's address in
  build/psp/mt.elf (psp-nm), psp-addr2line. Kernel-mode exceptions and a second one go to the
  handler that was there before. Untested by construction (no PSP fault to try it on); the boot
  log says "crash reports on" when registered.
- **Every 30 s on the PSP**: free memory (largest block, lowest so far), battery %, charger, battery
  temperature; and a warning when the PSP reports a low battery (nothing logged while it suspends).
- **Fluidity per mode** (log 4d80877a, medians of the 5 s windows): Bowser singles 79 frames shown
  (15.8 a second), normal singles 71 (14.2), Bowser doubles 69 (13.8), normal doubles 61 (12.2); the
  game thread 5.8 / 6.8 / 7.9 / 9.0 ms a game frame, the renderer ~21 ms a game frame everywhere (the
  frame skip spends the same time; heavier frames, fewer of them). Per object in a doubles frame
  (Mac, MT_DLPROF experiment, not kept): the four players ~530 vertices each on both courts; the
  normal court adds seven animated characters around it (umpire, line judges, spectators: ~2150
  vertices with their matrices, textures and state) and four objects wholly off the screen (~880
  vertices transformed for nothing; the game uses no G_CULLDL for them). No single hot spot: the
  time split is display list 12-17%, vertices 16-18%, triangles 10-16%, texture lookup 8%, TMEM
  loads 7-10%, matrices 4-8%, vertex colours 5-6%. G_BRANCH_Z (level of detail; the renderer always
  takes the detailed branch) is never used by the game in the matches: no gain there. The TLB slow
  path is ~250k calls a second in doubles (~3% of the CPU).

## Vertices of objects wholly outside the view are not transformed (2026-12-14)

The user's log d56afa4e (9509e6a, 87 s: a Bowser Stage match and a normal-court match, left with
HOME; no stop; "crash reports on"; free memory 4127 KB at 30 s, 2847 KB at 60 s: the 768 + 512 KB of
the CPU's images and one frame's textures, taken at 31.3 s, so no leak). In matches the CPU is 96-99%
busy: renderer ~57%, game logic ~25%, audio thread ~11%, T18 ~5%. Frames shown: Bowser singles 75-76
a window, the normal court 73; even Bowser has 12-14 pairs of frames left undrawn in a row a window.

Where the rest goes (Mac `sample` of a doubles match, line info from a `-g` build of the game file):
- game thread: `func_seg31_800CB470` is ~33% of it (skeletal animation: per bone, a binary search of
  the keyframe times, then the quaternions, slerp, layers blended); the TLB slow path ~13% (its data
  is in the mapped segment 0x02000000: 28 entries of 8 KB, contiguous, to physical 0x1DC000). The
  binary search (800CBEC4) is a quarter of the function.
- renderer (beside the Mac's software GE): the vertex loads, then triangles; texture bookkeeping is
  small on the Mac but 11% (TMEM loads) + 7% (texture lookup) of the PSP's samples.

**The change.** On the normal court 31-53% of a match's vertices (55% at the serve, 31% in rallies;
doubles up to 67%) are in loads wholly outside one side of the view (the crowd, judges and stands
behind the camera, the far side), 15% on the Bowser Stage; the PSP transformed every one (~1.5 us each:
the vertex phase is 15% of its samples) and then dropped their triangles. `load_vertices` now tests
each load of 3 or more vertices first: the positions' box, its centre through the
model-view-projection and each clip coordinate's reach (|row| . half size), with a margin of 1e-4 of
the magnitudes (the per-vertex test's rounding is ~1e-7 of them). A load wholly outside one side is
not transformed: its vertices keep that side's bit (all of them have it, so a triangle of them is
dropped as before) and their RAM words, and the matrices and lights of the load go into a record
(16, reference-counted). A triangle not dropped by the bits known, G_MODIFYVTX, or G_CULLDL whose
known bits do not cull transforms them then (`vtx_late`) through the same `vtx_one` (VFPU loaded
with the record's matrices), so every number is the one the load would have given. ~1% of them are
transformed later. Mac: pictures, sound and RAM identical in the 9 mac-check scenes; the PSP
simulation does not price vertices (its fit gave them 0), so the PSP log is the measure: on the
normal court ~2-4 ms less a drawn frame (5-9% of the renderer), on the Bowser Stage ~1 ms.

**The PSP's memory: the threads' stacks.** tools/psp-mem said 4.9 MB free while playing; the log said
2847 KB. Its model (a5b0b63's log: free after loading less the blocks the game takes) missed the
stacks of the eight threads made after loading (the boot thread and T1, T3, T4, T6, T17, T18, T19:
256 KB each, 2048 KB: 6199 KB free after the texture cache, 4127 at 30 s). Measured: on the Mac
(MT_STACKS=1 in plat_host.c: each stack filled with a pattern, the most used at the exit) no thread
used more than 8 KB in any mode played to the end (T17 7.7 KB, T1 5.2, T4 4.4, the others 3.3-3.7),
the same in every mode (the deepest point is in the boot and the log's formatting); the game's
functions compiled for the PSP have frames ~1/3 of the Mac's (-fstack-usage on both: median 0.29,
90% under 0.50, the largest 232 bytes), the runtime's largest is 2.2 KB (load_tile). THREAD_STACK_KB
256 -> 64 (8 times the Mac's most): 1536 KB back, ~4.3 MB free while playing, over the 4 MB kept for
ad hoc. The PSP log now says each stack's most at 60 s and every 2 minutes ("stack used at most":
the kernel reads a stack's untouched fill, one thread a watchdog tick since that thread is above the
game's). tools/psp-mem/reference.txt is now 9509e6a's measured 2847 KB with the stack size it had,
and check.sh counts THREAD_STACK_KB against it (fails under 2048 KB, warns under the 4096 for ad hoc).

Gates on this build: mac-check passed (pictures, sound, RAM identical in the 9 scenes); full-match
passed with all frames and with force2 (and MT_STACKS=1: the same stack figures); psp-sim at the
standard. psp-sim must run alone: run beside two ASan full-match runs (load 30 on 10 cores) it fell
below the standard (exhibition 70 frames shown against 82) with the same code that passes alone.

## The finished frame queued, not waited for (2026-12-14)

The user's log 8b779098 (d8321ce, 403 s, HOME exit clean, 0 errors): free memory 4369 KB while
playing from 60 s on (tools/psp-mem said 4372), the stacks at most 5 KB of 64 (T17). Frames shown a
window (300 VIs) against the logs before, grouped by the scene's vertices and triangles a task:
normal-court singles 76-78 in the first match (9509e6a: 73; renderer CPU a drawn frame 41 ms against
43.6); a later singles match (66-70: a heavier scene, 46-50 ms a drawn frame, which one is not in the
log); doubles median 58 (c71bcea 59.5: no gain; 22% of vertices skipped there); Bowser Stage 68-75
(9509e6a 75-76).

The renderer's time a drawn frame on the Bowser Stage (same 2930 vertices a task in every log)
went from 36.4 to 43.5 ms between windows and logs, and that spread is "waiting for the frame
before" (motion line): the work less that wait is 33-36 ms everywhere, the wait 2-11 ms a drawn frame
(c71bcea 11.5, 9509e6a 2-7.7, d8321ce 1.7-8.2). gb_present waited there, at the end of a frame,
for the frame before to go on screen at its vblank (one frame could wait), with the game's baton
held: the game threads could not run, while the game was 220-280 VIs late a window. In singles the
wait was 2-5 ms a drawn frame, in doubles ~0 (the renderer is behind there).

**The change** (gfx_gu.c, and the Mac's model in gfx_sw.c): two finished frames may wait for their
vblanks (with the one on screen, the three pictures); gb_present queues the frame and returns; the
next frame's start (gb_begin) picks a picture neither on screen nor waiting and waits only if both
still wait (at most 8 vblanks, then the older is dropped, as before). The game logic between the
two frames now runs in that time. The queue is a two-slot ring changed with interrupts off (the
flipper thread is above the game). The order the game runs in is untouched (the renderer's waits
are in real time only): pictures, sound and RAM as before. psp-sim (alone): Bowser Stage 102.3 ->
111.7 frames shown, its renderer 32.3 -> 29.5 ms a drawn frame, its wait 202 -> 118 ms a window;
exhibition 83.5 -> 84.1 (the Mac's model waits ~14 ms a window there, the PSP 200-300: the PSP's
gain in singles should be larger than the simulation's); the motion as even (97-98% of the frames at
the game's speed, none replaced, latency 72 against 69 ms on the Bowser Stage).

## d8321ce's vertex loop was slower on the PSP; fixed (2026-12-14)

Log 8b779098 by scene (same work a task: commands, vertices, triangles, batches, TMEM loads):
doubles took 56.7 ms of renderer a drawn frame against c71bcea's 53.3 with the same work; a
singles scene with 170 rectangles a task 45.5 against 42.5; the other singles scene 37.9 against
~40 (the gain). The vertex phase (time split x the renderer's time) grew in every scene though
22-40% of the vertices were no longer transformed: doubles 11.1 -> 13.0 ms, singles 7.0 -> 8.3 and
6.6 -> 7.8. Why (the PSP's code, tools/psp-codegen/loopstat.py on gfx.o of each build): the
per-vertex loop read the lights, fog and modes through a struct passed by its address (VxLit),
which the VFPU asm's memory clobber and the colours' byte stores make the compiler read again for
every vertex: 163 instructions and 23 loads (7 from the stack) against 9509e6a's 155 and 17 (1);
and the box test before every load of 3 or more did 3 int-to-float conversions and 6 float
compares with branches a vertex (49-61 instructions). The Mac could not show it (psp-sim prices
no vertex; the Mac's compiler and CPU differ).

Fixed: the transform takes those values by value again (load_vertices' locals, as 9509e6a: the
loop is 155 instructions, 17 loads, 1 from the stack, the same as 9509e6a's), the record keeps them
as fields, the box is in integers (16 instructions a vertex: the PSP's min/max) and only for loads
of 4 or more (box_outside costs about one vertex). **Rule: a change to a PSP hot loop is compared
with the build before it with tools/psp-codegen/loopstat.py before any EBOOT.**

## c4bc1d6 on the PSP; costs measured at boot (2026-12-14)

Log 5d7971f1 (c4bc1d6, 218 s, 0 errors, 4368 KB free, stacks at most 5 KB), frames shown per 5 s
against d8321ce's log: Bowser Stage 77-87 -> 121-126 (the renderer no longer waits with the game
held for the frame before); the singles scene of ~2900 vertices a frame 68-75 -> 77-85; the other
singles scenes as before (76; 69-71); doubles ~59 as in every build. The vertex phase in doubles is
back to ~10 ms a drawn frame (d8321ce 13, c71bcea 11). Doubles still runs ~10% under the game's
speed (5.2-6.1 s of real time for 5 s of game) in every build: the renderer takes ~55 ms a drawn
frame, spread over a dozen phases (triangles 20%, vertices 18%, display list 16%, TMEM loads 9%,
GE calls 7%, ...), no single one to cut. Counted on the Mac (doubles, a frame): ~507 vertex loads
of ~13 vertices, 410 G_MTX, ~5700 triangle commands (2536 drawn, 72% of them into the shadow
images, 1890 culled, 1275 outside); 65% of the screen's vertices lit (1.6 lights on average).

The Mac cannot price PSP code, so the PSP now prices it at its first vertices (vfpu_fast_check,
~50 ms once) and logs "PSP timing at boot": a vertex in C, through memory (the VFPU transform with
its values stored and read back, vfpu_xform_*), and wholly in the VFPU's registers (vtx_fast: the
RAM's integers in, both positions stored straight into the vertex, the clip bits from vcmp/mfvc
after a vsync), lighting by 2 lights, a matrix multiply in C and with vmmul, a matrix read, a light
direction. vtx_fast is used only if every bit of 1024 test vertices (on the planes, at w = WMIN, on
the guard band, match-like views) equals the path through memory's and it is faster; vmmul only if
an operand form gives the C product to 1e-5 of its terms and it is faster (and the matrices are
16-byte aligned; the others take the C code). V now starts with cx cy cz cw (16-byte aligned).

## c311852 on the PSP: costs at boot; the PSP stopped again with nothing logged (2026-12-14)

"PSP timing at boot" (two runs, ns each): a vertex 897 in C, 668-680 through memory, 517 in the
VFPU's registers (same bits on 1024 vertices: used); lighting by 2 lights +415-426; a matrix
multiply 2145-2150 in C (vmmul: no operand form matched the C product within 1e-5, not used; to
look at again: 2.1 us x ~700 products a doubles frame is ~1.5 ms); a matrix read ~2240; a light
direction ~905. In exhibition doubles the vertex phase went from ~10 to ~8-9.5 ms a drawn frame;
the frames shown stayed ~55-62.

Log 98a7ac03 (= log_prev 2e13bb7d): the PSP stopped and switched itself off a few seconds into a
Bowser doubles match (the log ends at 126.7 s, its last PERF window; no CRASH line, no watchdog
line), as c71bcea did in a cup doubles match. The same build then played Bowser doubles ~25 s,
doubles and singles and quit from HOME (log 0db76b0b, 170 s, 0 errors); c4bc1d6 had played Bowser
doubles 20 s (the scene of ~2900 vertices and no shadow images is Bowser doubles, not singles).
On the Mac, Bowser doubles (ASan build, all frames and forced frame skip) played its three matches
to the end without a report. Intermittent, PSP-only, and nothing is left to read: the watchdog
(prio 0x11; only the flipper, which blocks on every vblank, is above it) logs a game stopped for
4 s, so either the whole PSP stopped or the Memory Stick did (then nothing reaches log.txt).
Now the watchdog also writes its line on the screen over the last picture (freeze_screen), with
the Media Engine's jobs done of started: text on the screen = the PSP still ran; none = it stopped.

## The PSP stops with nothing logged: the FPU's traps (2026-12-16)

The freezes that stopped and switched off the PSP with nothing logged (a1fab7b Ring Shot, c71bcea cup
doubles, c311852 Bowser doubles, 82702ad and f3e0df0 2P Ring Shot doubles: both PSPs in the same
second, same RAM hash) were most likely the FPU: the PSP gives each new thread FCR31 0x00000E00
(overflow, divide-by-zero and invalid traps on), the N64's libultra only invalid. The game divides
floats by zero in func_seg86_800F02B4 (`make host-divchk` names the line: 1/|v| and dot/|d| once the
squares of a slowed-down speed underflow; Ring Shot swings, a match's players slowing down), which
is inf on the N64 and the Mac and stopped the PSP. src/plat_psp.c `fpu_no_traps()` now clears the
enables in every thread (and main), as mt_me.prx does on the Media Engine; the boot line says what
the PSP started with, and `THR FPE` lines show each such operation. 64-bit divisions by zero
(DDIV/DDIVU) give the N64's results instead of libgcc's `break 7`. None of this shows on the Mac
without `make host-divchk` or MT_FPE=1: ASan, UBSan, alignment, memck and lossy-network 2P runs were
clean. Details: docs/ADHOC.md.

The PSP test of 2d00cb9 confirmed it (FCR31 00000E00 at boot; both PSPs logged the division at VI
16802 and played on), and its HOME exit hung: a Media Engine job left at the exit was skipped without
counting it done, and the exit thread's last RAM hash waited for it forever. Fixed; mac-check now ends a
run as the PSP's HOME exit (MT_EXIT_HOME) between two reports, where the bad build hung.

## Release 1.0 (2026-12-16)

The PSP test of cc58348 (two PSPs, doubles, then HOME exit on both) was the last one: every session
ended with "the player quit from the HOME menu", both PSPs logged the same RAM hashes to the end
(VI 15150), and the FPU fix held (the division by zero happened 350+ times and the game played on).
What that log still showed, and what was done about it:

- **Rejoin right after a cancelled join**: closing the window while joining and choosing Join again
  within ~3 s got the cancelled try's result ("Wireless play is not available"); the next try joined.
  A fix was written (a request counter in `plat_psp.c`) but not shipped: it is PSP-only, the Mac
  cannot run it, and an untested exit-path change is what hung 2d00cb9. Documented as a known issue.
- **"AI buffer dropped" at exit**: the Media Engine stops taking audio while the exit parks it; the
  warning is now silent while leaving (`plat_me_leaving()`).
- **One Memory Stick stall** of ~950 ms mid-match (3 reads, 48 KB) on one PSP, the other waiting for it
  in lockstep: the Memory Stick itself; nothing in the port changed around it. Documented.

**The released build writes no log** (`make release` = `LOG=0`, `-DMT_NOLOG`): `log_write` returns
before formatting (warnings are counted, an error's text is kept for the error screen), no file is
created, the 320 KB of log buffers are not allocated, and the 4 MiB RAM hash of each 5-second report
(40-45 ms on the PSP, measured on the cc58348 log) runs only during an ad hoc session, where it is the
desync check; outside one only its `audio_sync()` runs, so the game's RAM goes exactly as in the
tested builds. Checked on the Mac: the 9 mac-check scenes give the approved pictures and sound, game
RAM dumped at VIs 6000/9000/12000 (Ring Shot) and 9000/15000/19800 (quit) is byte-identical with and
without the log, the HOME-exit run ends, and in a two-instance ad hoc session the RAM is identical on
both instances at every in-session check point. The development build (`make psp`) keeps the log:
every gate reads it.

**XMB art**: the shareable EBOOT now has an original icon and background (`art/`, drawn from SVG by
`tools/make_art.sh`: a sunny cartoon court, "MT64" and an "AD HOC" badge; nothing from the game).

## Possible future work

- Speed in the heavy scenes (doubles, Ring Shot doubles at ~80%): the renderer's per-batch and
  per-triangle cost, the shadows, the audio copies, the TLB slow path, the 2 MiB page table.
- Graphics: render-to-texture images (0x0D7C10, 0x229CC0), fog, a screen-shape option.
- Ad hoc: 3-4 players (the protocol has room for four), and the rejoin-after-cancel fix above once it
  can be tried on two PSPs.
