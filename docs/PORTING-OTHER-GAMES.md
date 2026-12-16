# Porting another N64 game with this project as a template

This guide is for a developer who wants to bring another N64 game to the PSP the way Mario Tennis was brought
here: N64Recomp's C on the PSP's main CPU, a small C runtime instead of libultra and the console, the display
lists drawn by the GE, the audio microcode on the Media Engine, and optionally ad hoc play in input lockstep.
Only Mario Tennis was ever done with this code, so what follows is what this port needed and learned, not a
tested recipe for every game. How each piece works is in [`docs/HOW-IT-WORKS.md`](HOW-IT-WORKS.md); the tools
and versions are in [`docs/BUILDING.md`](BUILDING.md); ad hoc is in [`docs/ADHOC.md`](ADHOC.md).

Two rules carry over unchanged. Nothing generated from a ROM (code, data, assets, recompiled C, the recompiled
microcode) is committed: it lives in the sibling recompilation checkout and in `build/`, both outside git. An
EBOOT with the ROM inside is for its owner's own use only; the EBOOT to share looks for the player's ROM.

## 1. Does the game fit?

The port makes a handful of assumptions about the game. Check them first: each one that does not hold is real
work (section 8).

| Assumption here | Where it is built in | If the game differs |
|---|---|---|
| An N64Recomp configuration exists: symbols, sections, overlays, the game's segment loader | upstream MarioTennisRecomp: `tools/gen_symbols.py`, `mt.us.toml` | Without a recomp project or a decompilation, finding the functions and overlays is the largest job of all |
| Graphics microcode F3DEX2 (fifo/xbus 2.08) | [`src/gfx.c`](../src/gfx.c) | Another command decoder (section 8) |
| Audio microcode of the NAudio family | [`src/audio_hle.c`](../src/audio_hle.c), the write prediction in [`src/audio.c`](../src/audio.c) | Recompile it with RSPRecomp and run it on [`rsp.hpp`](../src/rsp/librecomp/rsp.hpp), or write a new HLE (section 8) |
| 4 MiB of RAM | `MT_RDRAM_KB` in `src/rt.h`, `include/recomp.h`, `src/xlat_psp.S` | 8 MiB is supported by the code, not by the memory budget (section 8) |
| EEPROM save (16 Kbit) | [`src/os.c`](../src/os.c) | SRAM, FlashRAM or Controller Pak saves need emulating |
| The game advances only on VI retraces, timers and task completions | [`src/sched.c`](../src/sched.c) (`osGetCount` and `osGetTime` are emulated time too) | Anything that reads real time breaks determinism, and with it lockstep and every RAM-hash gate |
| About 10-14 ms of PSP CPU a game frame for game logic, at 30 frames a second | PSP logs of this port | A heavier game needs its frame skip and its budget rethought before graphics |

Mario Tennis also uses some double precision (about 230 double operations and 370 conversions in 27 of its 44
generated files); the PSP's FPU is single precision, so those are soft-float calls. Find the hot ones by
profiling before changing anything.

## 2. Toolchain and layout

The Makefile expects the repository next to the ROM, the recompilation project, N64Recomp and a Python
environment (all overridable: `ROM=`, `GEN=`, `PY=`, `PSPDEV=`; `TITLE=` sets the XMB title). For a new game:

- **N64Recomp** at `c1a6dc9` (the commit Zelda64Recomp pins), with [`patches/`](../patches): the patch
  MarioTennisRecomp applies and a fix that lets `-DFMT_USE_CONSTEVAL=0` build it with Apple clang 17. Another
  game may need other N64Recomp patches; keep them in `patches/` too.
- **RSPRecomp** (built with N64Recomp) for the audio microcode, configured by a `*.us.toml` like upstream's
  `aspMain.us.toml`.
- **The recompilation project** (here `../MarioTennisRecomp`, unmodified): the symbol generator, the
  configuration, the generated overlay table (`src/game/mt_overlay_table.inc`, which `overlays.c` includes:
  hence `-I$(RECOMP)/src/game`), and `RecompiledFuncs/` once generated. Rename `RECOMP` in the Makefile.
- **pspdev** with psp-gcc 15.2.

The `gen` target runs the project's own flow (`gen_symbols.py`, `check_branches.py`, `find_spins.py`), then
[`tools/port_toml.py`](../tools/port_toml.py) writes `build/mt.port.toml` (the project's TOML with its three
input paths made absolute, followed by [`recomp/hooks.toml`](../recomp/hooks.toml)), then N64Recomp and
RSPRecomp. Keeping the upstream TOML untouched and appending the port's hooks lets upstream move on without
merges.

## 3. What is reusable and what is Mario Tennis

"As is" means no Mario Tennis knowledge inside (beyond names and magic numbers); "adapt" means a generic
mechanism with game facts in it; "rewrite" means the file is about this game.

### `src/`

| File | Role | Reuse | Mario Tennis inside |
|---|---|---|---|
| `sched.c` | libultra threads, queues, timers, emulated time, VI pacing | as is | `func_80031C4C` (a copy of `osStartThread` linked into the game, listed as `ignored` in upstream's TOML) |
| `os.c` | PI, VI, SP, AI, SI, EEPROM | adapt | EEPROM 16 Kbit; four controllers present from boot (the 2P-4P menu needs them); the Transfer Pak entry `func_80049950` |
| `tlb.c`, `xlat_psp.S` | software TLB, the register-preserving slow path, the memory bound | as is | none (4 or 8 MiB) |
| `overlays.c` | vram-to-function table, the segment loader's hooks | adapt | the seg71 viewport fix-up (upstream's 304-wide menu centring); the loader hooks come from the game's TOML |
| `rom.c` | ROM file or `ROM1`, byte order, CRC, the 2 MiB block cache, the I/O lock | adapt | `ROM_SIZE`, `ROM_CRC32`, game code `NM8E` |
| `game.c` | boot: what IPL3 and the boot stub do, then the game's entry | rewrite | ROM `0x1000` (1 MiB) to `0x80300000`, `osTvType` NTSC, Camelot LZ unpack of main (`MAIN_LZ_SIZE`), `$sp` |
| `gfx.c` | F3DEX2 interpreter, combiner reduction, TMEM, images the game draws into, frame skip, wide mode | adapt | no hard-coded addresses, but the heuristics were tuned on this game's behaviour (screen copies, the 32x32 thumbnail, transition snapshots, partial draws) |
| `gfx_be.h`, `gfx_gu.c`, `gfx_sw.c` | the backend contract, the GE backend, the Mac software stand-in | as is | none |
| `audio.c` | audio tasks on the ME, copies at start, writes five tasks later, AI model, early sending | adapt | write prediction reads NAudio's commands (SAVEBUFF and the three states) |
| `audio_hle.c` | the microcode in C | rewrite | the whole file is the NAudio microcode |
| `audio_rsp.cpp`, `src/rsp/librecomp/rsp.hpp` | recompiled microcode on a plain C++ vector unit | as is, extend | `rsp.hpp` holds only the instructions `aspMain` uses |
| `aout.c` | time-stretch (WSOLA) to real time, the SRC channel | as is | none |
| `me_share.h`, `tools/me/` | Media Engine kernel module, start-up stub, crash handler | as is | names only |
| `native_math.c` | native float routines | rewrite | the game's own `guMtxCatF` and friends (the `NATIVE` list in `regs_local.py`) |
| `lobby.c` | the Host/Join window inside the game's menu | rewrite | the menu's hook site, help box, font and sound call (`func_seg19_802EC008`) |
| `net.c` | ad hoc transport, lockstep, input delay, desync check | adapt | the way back to the main menu: scene signatures and flags (`SCENE_MENU_SIG`, `MENU_END`, `MATCH_END`, `MENU_START_SCREEN`) |
| `snap.c` | session start: runtime state plus RAM blocks that differ | as is | none |
| `plat.h`, `plat_psp.c`, `plat_host.c` | platform layer, threads, ME queue, pad, datagrams, exit | as is | pad mapping (`plat_pad`); ad hoc group `MTENNIS`, port `0x4D54`, product `MTENNIS64` |
| `log.c`, `perf.c`, `prof.c`, `trace.c` | log, PERF blocks, profiler, call traces | as is | none |
| `psp_cost.h` | the PSP renderer's cost model for the simulation | refit | coefficients fitted on this game's PSP logs |

### `include/`, `recomp/`, `tools/`, Makefile

| Path | Reuse | Notes |
|---|---|---|
| `include/recomp.h` | adapt | upstream's generated header with the PSP's changes (32-bit `gpr`, the 64-bit multiply without `__int128`, 64-bit divisions with the N64's results for a zero divisor, `mt_xlat`, the `$sp` macros); check it against the N64Recomp version used |
| `include/mode32.h`, `mode64_begin.h`, `mode64_end.h`, `librecomp/sections.h` | as is | |
| `include/mt_decls.h` | regenerate | the runtime functions the generated code calls, from its undefined symbols |
| `recomp/hooks.toml` | rewrite | the port's own hooks (section 5) |
| `tools/regs_local.py` | as is, check | its regular expressions match N64Recomp `c1a6dc9`'s output (`RECOMP_FUNC void name(uint8_t* rdram, recomp_context* ctx)`, calls written as `name(rdram, ctx);`, the division pattern); `NATIVE` is game-specific |
| `tools/port_toml.py`, `make_psar.py`, `prof_report.py`, `psp-codegen/loopstat.py`, `psp-mem/relocs.py` | as is | `make_psar.py` detects any ROM byte order |
| `tools/psp-sim/` | adapt | `run.sh` (scenes and presses) and `standard.txt` are per game; `judge.py`, `fit.py`, `windows.py` as is |
| `tools/psp-mem/` | adapt | `reference.txt` comes from a PSP log of the new game |
| `tools/mac-check/`, `tools/full-match/`, `tools/adhoc-sim/` | adapt | press scripts, scenes, baselines and RAM pokes (here `80065238 = FF` holds player 1 as a computer player, `80153445 = 0` makes player 1 serve) are this game's |
| `Makefile` | adapt | `RECOMP`, `ROM`, `TITLE`, `RT_SRCS`, the microcode's path, the `gen` target |

## 4. Order of work

This port went from generated C to a released EBOOT between 2026-12-09 and 2026-12-16 in this order, and each
step relied on the one before. The order is the advice.

1. **Generate and compile for the PSP, even though nothing links.** The undefined symbols are the runtime's
   to-do list: here 100, about 70 of them libultra calls, then the TLB helpers, the overlay loader hooks,
   `mt_spin_yield` and a few upstream extras. They also become `include/mt_decls.h`.
2. **A Mac build with no graphics and no sound.** Boot, threads, emulated time, overlays. Prove determinism at
   once: two runs with the same input must print the same RAM hash every 5 emulated seconds. Every later gate
   and lockstep itself stand on that.
3. **Boot on the PSP early**, to learn its real memory (here `MEMSIZE=1` was not honoured: 24 MB, not 52) and
   plan the budget before the code grows. Stream the ROM through a cache from the start.
4. **CPU speed on the PSP**, before graphics: `regs_local.py`'s transforms, then profiling (`make psp-prof`)
   for the hot functions. Accept a transform only if the game's RAM stays byte for byte the same as with
   `XFORM=0`, and judge the speed only by PSP logs.
5. **Graphics on the Mac first** (`gfx_sw.c` draws what the GE would be asked to), compared with a video of the
   real console: a longplay settled the game's true speed and how its shadows should look. Then the GE backend,
   then pixel baselines.
6. **Frame skip and pacing** once the renderer's PSP cost is known. Fit the cost model on PSP logs
   (`tools/psp-sim/fit.py --header src/psp_cost.h LOG...`), and write `standard.txt` only from a build approved
   on the PSP.
7. **Audio**: the recompiled microcode as the reference, an HLE checked bit-exact against it (`MT_AUDIO=check`),
   then the Media Engine with writes delayed so its timing never reaches the game's RAM.
8. **Every mode played to its end** (`tools/full-match`), on the ASan/UBSan build, before calling a build
   finished: a cup's next match switched the PSP off once, a path no short scene reached.
9. **Ad hoc last.** Lockstep needs a deterministic game whose drawing and sound never write its RAM, and a
   two-instance simulation (`tools/adhoc-sim`) that matches single-player fluidity before any two-PSP test.

## 5. Finding and hooking game functions

### Hooks

N64Recomp inserts C text before a given instruction of a recompiled function. A hook in `recomp/hooks.toml`
has three keys:

```toml
[[patches.hook]]
func = "func_XXXXXXXX"           # the recompiled function, by its generated name
before_vram = 0xXXXXXXXX         # the instruction the text runs before
text = "    { ... C using ctx->rN, MEM_W(off, base), goto L_XXXXXXXX ... }"
```

This port has two: the ad hoc window's entry in the main menu's input code, and the fix for a game bug that
reads 35 MB past the RAM (see [`recomp/hooks.toml`](../recomp/hooks.toml) for both, with comments). Lessons:

- `regs_local.py` turns `ctx->rN` in the hook text into the function's locals, but it syncs `ctx` only around
  calls written as `name(rdram, ctx);`. So pass registers to a runtime function **as arguments** and take its
  result back into a register, as `mt_lobby_menu` does; do not let it read `ctx` registers itself.
- A runtime function that calls game code (`lobby.c` plays the menu's own sound) uses `ctx` as scratch: save
  it, set `$sp` to a frame of its own below the caller's (passed in as an argument, since `ctx->r29` may be
  stale), set the arguments, call, restore.
- A hook may jump to a label of the function (`goto L_XXXXXXXX`), as the bug fix does to skip the bad read.
- Whole functions are replaced by listing them as `ignored` in the game's TOML and defining them in the runtime
  (`func_80031C4C` in `sched.c`, `func_80049950` in `os.c`). libultra functions arrive as `name_recomp` calls.
- Busy-wait loops (upstream's `find_spins.py` finds them) must call `mt_spin_yield`: a spinning thread holds
  the baton, so without it the other threads and events it waits for never run.

### Finding the addresses

There is no decompilation of Mario Tennis; everything was found from the running game:

| Tool | What it gives |
|---|---|
| `MT_WATCH=addr,...` (Mac) | a log line whenever a RAM byte changes, at each controller read: scores, flags, menu state |
| `MT_POKE=vi-vi:addr=val,...` (Mac) | RAM bytes written at each controller read, as a GameShark does: whole matches that play themselves |
| `MT_SNAP_SAVE` / `MT_SNAP_LOAD` (Mac) | the whole game state saved at one VI and taken over by another run (made to test the ad hoc session start) |
| `make host-trace`, `psp-trace` | each function's first call and each thread's last 64 calls (N64Recomp does not store `$ra` for direct calls, so `ctx->r31` cannot say who called) |
| `make host-memck`, the memory bound | accesses past the game's RAM, with the game code that made them |
| `make psp-prof` and `tools/prof_report.py` | the hot functions by self and inclusive time, and call counts in a fixed window |
| A scene's first instruction | which overlay is loaded (`net.c` tells the menu scene from the match scene this way) |

## 6. Regression gates for a new game

Build them as soon as the thing they protect exists, and never send a build to the PSP that fails one.

- **RAM hashes** (`RDRAM hash32` every 300 VIs in the log) are the base of everything: a Mac run and a PSP run
  with the same input print the same values, and drawing, sound, frame skip and every speed-up must leave them
  unchanged. A change that alters the game on purpose (here the wider culling for wide mode) rewrites the
  baselines once, knowingly.
- **Press scripts** (`tools/mac-check/press-*.txt`): `vi:buttons[/x/y],...`, the buttons as the N64 controller
  word in hex (A `8000`, B `4000`, Z `2000`, Start `1000`, D-pad `0800` `0400` `0200` `0100`, R `0010`, C-up
  `0008`, C-right `0001`), the stick from -80 to 80. A press per menu screen, checked with screenshots: when the
  game runs paced, a press too early lands on the wrong screen (the ad hoc gates once played Exhibition instead
  of Ring Shot this way).
- **Baselines**: `tools/mac-check/run.sh OUT --write-shots` writes the screenshot and sound hashes after the
  pictures were looked at and the sound listened to; the RAM-hash baselines sit beside them. Here 9 scenes,
  1,279 screenshots, and one run that ends as a HOME exit (`MT_EXIT_HOME`) and must finish within 60 s.
- **Speed**: `tools/psp-sim/run.sh OUT --write` only for a build approved on the PSP; every later build must
  meet that standard in every column (speed, frames a real second, even motion, delay, sound dry-outs). Run it
  alone: beside other heavy runs it fell below the standard.
- **Memory**: put a PSP log's "free while playing" and `mt.elf`'s size into `tools/psp-mem/reference.txt`;
  `check.sh` then predicts each new build's free memory and runs `relocs.py`.
- **Hot loops**: `tools/psp-codegen/loopstat.py OBJECT FUNCTION` on each build's PSP object, compared by hand
  with the build before.
- **Full matches** and **ad hoc**: `tools/full-match` with the new game's pokes, `tools/adhoc-sim` with its menu
  presses and modes.

## 7. PSP pitfalls checklist

Each item cost at least one PSP test here; most cannot be seen on the Mac.

- [ ] **FPU traps.** The PSP starts every thread with FCR31 `0x00000E00` (overflow, divide-by-zero and invalid
  traps on); libultra enables only invalid. A float division by zero then stops the PSP with nothing logged.
  Clear the enables in `main` and at the start of every thread you create (`fpu_no_traps()` in `plat_psp.c`).
  Check on the Mac with `make host-divchk` and `MT_FPE=1`.
- [ ] **Integer divisions by zero.** Give them the N64's results: 32-bit ones inline (`MT_DIV32`,
  `-mno-check-zero-division`), 64-bit ones (`DDIV`/`DDIVU`) in `recomp.h`, or libgcc reaches `break 7`.
- [ ] **Relocations.** No hot/cold splitting (`-freorder-blocks-and-partition`): the PSP's loader pairs each
  `HI16` with the next `LO16`, and split pairs came out wrong. Run `relocs.py` on every PSP object.
- [ ] **Code size and `-Os`.** `-Os` was 60% slower than `-O2` on the PSP. Watch hot loops with `loopstat.py`: a
  struct passed by address plus an asm memory clobber made GCC reload it for every vertex.
- [ ] **Memory.** Plan for 24 MB of user memory (`MEMSIZE=1` may not be honoured); count the thread stacks (8 x
  256 KB went unnoticed; 64 KB is plenty, measured with `MT_STACKS=1`); take large blocks from the kernel's
  partition; keep 4 MB free for the network modules if ad hoc is planned.
- [ ] **Media Engine.** No OS and no VFPU there; its FPU traps off. The shared control block is a whole 64-byte
  cache line used only through the uncached alias. Write the data cache back before queueing a job, invalidate
  before reading its results, let a job write only 64-byte lines of its own. Park the ME before exit and count
  jobs left behind as done. Keep a main-CPU fallback. A user-mode EBOOT could not load the kernel module from
  inside itself or from memory (`80020146`, `80020149`): it is written next to the EBOOT and loaded from there.
- [ ] **Never let the Media Engine's timing reach the game.** Copy what a task reads when it starts, apply its
  writes at a fixed later point in emulated time (five tasks here).
- [ ] **Memory Stick I/O.** One lock for every file operation (ROM, log, save); no file writes from the game
  thread (a background writer, at most 4 times a second); retries, then a clean stop instead of running on
  zeros; a block cache for the ROM (here 99.3% hits from 2 MiB).
- [ ] **HOME exit.** Park the ME, drop the game's threads to a low priority, take the I/O lock, bring the network
  down, then save, log, close. Anything that waits forever at a high priority also blocks the power switch.
  Test the exit on the Mac (`MT_EXIT_HOME`) after every change to that path.
- [ ] **Thread priorities.** The WLAN driver's kernel threads (0x27) and the ad hoc authentication's (0x30)
  must run: the game's threads move from 0x20 to 0x31 while the network modules are loaded.
- [ ] **The GE.** It drops a triangle with any vertex outside its depth range (clip on the CPU), stops drawing
  only at the scissor (keep it inside an image), has no mirror mode, and reads a `GU_DIRECT` list while it is
  built (write vertices back from the cache before each draw).
- [ ] **The VFPU.** Check its results against the C code at boot and keep only bit-identical paths (`vmmul`
  never matched here).
- [ ] **Diagnosis.** A watchdog that draws its report over the last picture tells a stuck game (text on screen)
  from a stopped PSP (none); `log_prev.txt` keeps the run before.

## 8. Rework for other microcodes or more RAM

**Graphics microcodes.** `gfx.c` decodes F3DEX2 (fifo/xbus 2.08) only. A game on another microcode needs its
command decoding made per microcode (opcodes, the vertex buffer, the matrix and geometry-mode commands); the
rest of the renderer (the combiner reduction to `texel * M + K`, TMEM records and hashes, images drawn on the
GE, frame skip, both backends) does not depend on it. A game with its own custom microcode needs its own
interpreter.

**Audio microcodes.** Two routes, best both, as here:

1. Recompile the microcode with RSPRecomp and run it on `rsp.hpp`, adding the vector instructions this game's
   microcode does not use. Slow (on the Mac 260-310 us a task against 60-130 for the HLE) but exact: the
   reference and the fallback.
2. Write an HLE in plain C on the same DMEM layout, keeping the microcode's order of loads and stores where
   buffers may overlap, and compare it with route 1 on every task until it matches (here 66,535 tasks, 0
   differences).

`audio.c`'s write prediction reads NAudio's commands to know what a task writes; for another microcode, teach
it that microcode's output commands or let the main CPU copy everything a task may write (the cost the
prediction removed: 16.9 KB in and 16.9 KB out a task).

**The Expansion Pak.** `MT_RDRAM_KB=8192` builds an 8 MiB RAM (`rt.h`, `recomp.h`, `xlat_psp.S` with
`RAM_SHIFT` 23), but the 24 MB budget has about 4.3 MB free while playing: 4 MB more needs the extended memory
actually granted, or cuts elsewhere (the 2 MiB TLB page table, the texture and ROM caches). For ad hoc, review
what the session start sends (`SYNC_BYTES` follows the RAM size), the `RDRAM hash32` (it covers the first 4 MiB)
and where the window's display list lives (past the game's RAM).

**Saves and accessories.** Only EEPROM is emulated; cartridge writes on the PI are ignored, so SRAM and
FlashRAM games need them, and the Controller Pak and Rumble Pak entries (`__osPfsGetStatus`, `__osContRamRead`,
`__osContRamWrite`, `__osMotorAccess`) are stubs that answer "no pak".

**Frame rate and resolution.** Frame skip and pacing were tuned on a 30 frames-a-second game at 384x224 with
three 512x272 RGB565 buffers in VRAM; a 60 frames-a-second game halves the time per frame, and a larger picture
leaves less VRAM for the images the game draws into.
