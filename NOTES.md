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
| Game code (recompiled C) | main CPU | the game's libultra threads as cooperative threads on one PSP thread; the scheduler switches at blocking `osRecvMesg` calls, like ultramodern |
| Graphics (F3DEX2 display lists) | main CPU -> GE | MK64 Portable's Fast3D interpreter and sceGu backend (`gfx_pc.c`, `gfx_scegu.c`), extended from F3DEX to F3DEX2 |
| Audio (RSP audio microcode) | **Media Engine** | the audio tasks run on the ME while the main CPU runs the game. Either the recompiled `aspMain` (needs a plain-C version of the RSP vector unit, `rsp_vu_impl.hpp` assumes SSE) or a C high-level emulation of the game's NAudio-style microcode (as mupen64plus-rsp-hle does) |
| Ad hoc multiplayer | main CPU | MK64 Portable's lockstep (`net_adhoc.c`, `lockstep.c`): each PSP runs the whole game, only controller inputs travel, checksums of game state catch desyncs. The lessons from MK64 apply from day one: reset leftover state at session start, never let drawing change game state, compare raw state dumps when a checksum fails |

Determinism matters for lockstep: the game must advance only on emulated events (VI retrace per frame, SP/DP task completion, timers), never on the PSP's real time. Audio and graphics run outside the game's state.

## Next steps

1. **Runtime, CPU only:** cooperative threads, message queues, VI events on a fixed frame clock, PI DMA from the ROM, overlay loading, TLB, EEPROM in a file, graphics and audio tasks completed immediately and discarded. Goal: boot to the title-screen demo and measure **game CPU time per frame on a real PSP-3000**. The game runs at 30 fps, so it must fit well under 33 ms with room for graphics.
2. Graphics: F3DEX2 on the GE through MK64 Portable's renderer.
3. Audio on the ME.
4. Controls, saves, then ad hoc.
