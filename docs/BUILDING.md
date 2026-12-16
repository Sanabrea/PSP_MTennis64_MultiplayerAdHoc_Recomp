# Building from source

This guide rebuilds both EBOOTs and the Mac test build from scratch, with the exact versions the
released build was made with. Everything was developed and tested on macOS (Apple Silicon). Linux
should work with the same steps (the Makefile only needs `cc`, Python 3 and the PSP toolchain), but it
has not been tried.

**You need your own Mario Tennis (USA) ROM.** Nothing in this repository comes from the game: the
recompiled code, the audio microcode and the assets are generated from your ROM on your machine and
stay there (all of it is git-ignored). Never publish what `make gen` writes, nor an EBOOT made with
`make eboot-rom`.

| ROM | |
|---|---|
| Game | Mario Tennis, North America (USA), game code `NM8E` |
| Size | 16 MiB (16,777,216 bytes) |
| SHA-1 (`.z64`) | `999047f07cec931ffbdcc7b33b8502ef602807ee` |
| MD5 (`.z64`) | `759358fad1ed5ae31dcb2001a07f2fe5` |
| CRC32 (`.z64`) | `4E9560F6` (checked by the EBOOT at start, `src/rom.c`) |

`make gen` needs the `.z64` (big-endian) byte order. The EBOOT itself takes the ROM in any byte order and under any name and extension (it recognises it by its contents, `src/rom.c` `is_mt_rom`).

## 1. Folder layout

The Makefile finds everything relative to the folder that holds this repository (`ROOT := ..`):

```
MarioTennis-PSP/                      any name
├── Mario Tennis (USA).z64            your ROM (this exact name, or pass ROM=... to make)
├── .venv/                            Python virtual environment (step 3)
├── N64Recomp/                        the recompiler (step 4)
├── MarioTennisRecomp/                the game's recompilation config and tools (step 5)
└── port/                             this repository (clone it under any name)
```

## 2. Tools

| Tool | Version used | Notes |
|---|---|---|
| PSP toolchain (pspdev) | psp-gcc 15.2.0, binutils 2.44 (Allegrex), newlib 2026-10 | in `~/pspdev`, or set `PSPDEV=` |
| C/C++ compiler for the host | Apple clang 21 | builds N64Recomp and the Mac test build |
| CMake + Ninja | CMake 4.5, Ninja 1.13 | for N64Recomp |
| Python | 3.15 (3.10+ should do) | with `rabbitizer` 1.16.2 in a venv |
| Microsoft Edge or Google Chrome | any recent | only to redraw the XMB art (`tools/make_art.sh`) |

The PSP toolchain: download the latest release for your system from
[pspdev/pspdev releases](https://github.com/pspdev/pspdev/releases) and unpack it to `~/pspdev` (the
Makefile's default; `make PSPDEV=/other/path` otherwise). `~/pspdev/build.txt` lists the exact commits
of the toolchain the release was built with.

## 3. Python

```bash
cd MarioTennis-PSP
python3 -m venv .venv
.venv/bin/pip install rabbitizer==1.16.2
```

## 4. N64Recomp (the recompiler)

[N64Recomp](https://github.com/N64Recomp/N64Recomp) at commit `c1a6dc93bfa5977de0ea256562058be4f1b73353`,
with two patches from this repository's `patches/` folder:

- `n64recomp-mario-tennis.patch`: the same patch MarioTennisRecomp applies (its
  `patches/n64recomp-mario-tennis.patch`): address translation in the live recompiler and `@event:N`
  hooks. The port's static build uses neither, but this is the recompiler its code was generated with.
- `fmt-consteval-macos.patch`: lets `-DFMT_USE_CONSTEVAL=0` on the command line win in `lib/fmt`. The
  bundled fmt does not build with Apple clang 21 otherwise.

```bash
git clone --recursive https://github.com/N64Recomp/N64Recomp.git
cd N64Recomp
git checkout c1a6dc93bfa5977de0ea256562058be4f1b73353
git submodule update --init --recursive
git apply ../port/patches/n64recomp-mario-tennis.patch
git -C lib/fmt apply ../../../port/patches/fmt-consteval-macos.patch
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS=-DFMT_USE_CONSTEVAL=0
cmake --build build --target N64Recomp RSPRecomp
cd ..
```

The Makefile expects `N64Recomp/build/N64Recomp` and `N64Recomp/build/RSPRecomp`.

## 5. MarioTennisRecomp (the game's configuration)

[Ieatzcrayonz/MarioTennisRecomp](https://github.com/Ieatzcrayonz/MarioTennisRecomp) (GPL-3.0), the
PC port this PSP port started from, at commit `856e128e319dc1bc3a4f6d726bf0402e532bfadc`. The PSP port
uses its symbol tools (`tools/gen_symbols.py`, `check_branches.py`, `find_spins.py`, which decompress
Camelot's LZ overlays and find every function in the ROM), its N64Recomp config `mt.us.toml` and the
audio microcode config `aspMain.us.toml`. **Leave its tracked files unmodified**: the port adds its own
hooks at generation time (`recomp/hooks.toml`, merged by `tools/port_toml.py` into
`port/build/mt.port.toml`).

```bash
git clone https://github.com/Ieatzcrayonz/MarioTennisRecomp.git
git -C MarioTennisRecomp checkout 856e128e319dc1bc3a4f6d726bf0402e532bfadc
```

Its submodules (RT64, N64ModernRuntime...) are not needed for the PSP port.

## 6. Generate the game's code from your ROM

```bash
cd port
make gen
```

This runs, inside `MarioTennisRecomp/`:

1. `tools/gen_symbols.py` with your ROM: symbols for main, about 25 overlays, the modules at
   0x80200000, the "window" modules at 0x10000000 and the TLB-mapped module at 0x50000000, plus
   `src/game/mt_overlay_table.inc`.
2. `tools/check_branches.py` and `tools/find_spins.py`: sanity checks on the symbol table.
3. `port/tools/port_toml.py`: `mt.us.toml` + the port's `recomp/hooks.toml` → `port/build/mt.port.toml`.
4. `N64Recomp port/build/mt.port.toml` → `MarioTennisRecomp/RecompiledFuncs/` (the game as C).
5. `RSPRecomp aspMain.us.toml` → `MarioTennisRecomp/rsp/aspMain.cpp` (the audio microcode as C++).

All of these outputs come from the ROM: they are git-ignored and must never be published.

The first PSP build then runs `tools/regs_local.py` over the generated C (the `XFORM=1` default): it
turns the N64 registers into 32-bit locals, which is what makes the code fast on the PSP's 32-bit CPU
(see [HOW-IT-WORKS.md](HOW-IT-WORKS.md)). Its output goes to `port/build/xform/`.

## 7. Build

| Command | Output | What it is |
|---|---|---|
| `make release` | `build/release/EBOOT.PBP` | **The released EBOOT**: no log (`LOG=0`), asks for the ROM next to it. Safe to share. |
| | `build/release/with-rom/EBOOT.PBP` | The same program with your ROM inside. **Personal use only.** |
| `make` / `make psp` | `build/psp/EBOOT.PBP` | Development build: writes `log.txt` (see [LOG.md](LOG.md)). |
| `make eboot-rom` | `build/psp/with-rom/EBOOT.PBP` | Development build with your ROM inside. |
| `make host` | `build/host/mt_host` | Mac/Linux test build (software renderer, no window). `make run-host` runs it. |
| `make psp-prof` / `make host-prof` | `build/psp-prof/`, `build/host-prof/` | Profiling build: per-function times (`src/prof.c`, `tools/prof_report.py`). Never ship it. |
| `make host-asan`, `host-memck`, `host-divchk` | `build/host-*/` | Address sanitizer; every game RAM access checked; every division by zero reported. |

A full build takes a few minutes (the generated code is about 9 MB of machine code). Use `-j8`.

Build switches (all on the `make` command line):

| Switch | Default | Meaning |
|---|---|---|
| `LOG=0` | 1 | No log at all: lines are not even formatted, no file is written, the 320 KB of log buffers are not allocated, and the 4 MiB RAM hash runs only during ad hoc sessions. `make release` sets it. |
| `XFORM=0` | 1 | Use N64Recomp's output as is (64-bit registers in memory). Slow; kept to prove both give the same game RAM. |
| `NATIVE=0` | =XFORM | Without the hand-written float routines of `src/native_math.c`. |
| `PROF=1` | 0 | Profiling build. |
| `ROM=path` | `../Mario Tennis (USA).z64` | Your ROM. |

The build id shown on the boot screen comes from `git describe --always --dirty`.

### The EBOOT's parts

`EBOOT.PBP` = `PARAM.SFO` (title "Mario Tennis") + `ICON0.PNG` + `PIC1.PNG` + `DATA.PSP` (the program,
`mt.prx`) + `DATA.PSAR`, a small archive (`tools/make_psar.py`) with:

- `MEK1`: `mt_me.prx`, the kernel module that runs the audio on the Media Engine (`tools/me/`). The
  firmware refuses to load it from inside the EBOOT or from memory, so on first start the EBOOT writes
  it next to itself as `mt_me.prx` and loads it from there.
- `ROM1` + `CRC1` (only `make eboot-rom`): your ROM and its CRC32.

The XMB art of the shareable EBOOT is original (`art/icon0.svg`, `art/pic1.svg`, redrawn to PNG by
`tools/make_art.sh`). `make eboot-rom` uses `local-art/ICON0.PNG` and `local-art/PIC1.PNG` instead
when that folder exists (git-ignored: put your own art there for a personal build).

## 8. Check before you ship a build

These are the gates every build of this port had to pass. They need the development build (`LOG=1`),
because they read the log.

```bash
make host -j8
tools/mac-check/run.sh /tmp/mc         # 9 scenes + HOME exit: pictures, sound and game RAM vs the baselines
tools/psp-sim/run.sh /tmp/sim          # paced like a PSP: speed and smoothness vs tools/psp-sim/standard.txt
MODE=doubles tools/adhoc-sim/run.sh /tmp/ah   # two instances over UDP with a simulated PSP radio
make psp -j8
tools/psp-mem/check.sh                 # PSP memory model + every %hi/%lo relocation paired
python3 -I tools/psp-codegen/loopstat.py build/psp/rt/gfx.o load_vertices   # the vertex loop stays 122 instructions
```

What each one protects against, and why it exists, is in [HOW-IT-WORKS.md](HOW-IT-WORKS.md#testing).
The released build adds one more check: the same scenes with `LOG=0`, whose pictures, sound and game
RAM (dumped with `MT_DUMP_RAM_AT`) must be identical to the development build's.

## 9. Install on a PSP

Copy `EBOOT.PBP` into `PSP/GAME/MarioTennis/` on the Memory Stick, and for the shareable EBOOT put
your ROM in the same folder (any name and extension). Custom firmware is
needed (tested with ARK on a PSP-3000). See the [README](../README.md#playing).
