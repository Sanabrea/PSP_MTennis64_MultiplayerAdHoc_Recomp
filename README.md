# PSP_MTennis64_MultiplayerAdHoc_Recomp

A native PSP port of **Mario Tennis** (Nintendo 64, 2000, North American release), with **ad hoc
multiplayer between two PSPs**. The game's own code is statically recompiled to C with
[N64Recomp](https://github.com/N64Recomp/N64Recomp) and compiled for the PSP's CPU, so it runs as a
native program, not in an emulator. The graphics go to the PSP's GE, the audio runs on the PSP's
Media Engine (its second CPU), and two PSPs play together in lockstep over the PSP's wireless.

> **No game files are included.** This repository holds only the port's own code, tools,
> documentation and original artwork. You need your own copy of the game: the released EBOOT asks for
> your ROM next to it, and everything generated from the ROM when building stays on your machine.
> Mario Tennis is a trademark of Nintendo. This project is not affiliated with or endorsed by
> Nintendo.

## What it does

- **The whole game**: Exhibition (singles and doubles), Tournament cups, Ring Shot, Bowser Stage,
  Piranha Challenge, the menus and the saves (EEPROM, written to `eeprom.bin` next to the EBOOT).
- **Ad hoc play, two PSPs, one player on each**: pick 2P in the main menu and press ✕; a window in
  the game's own style offers *Host a game* / *Join a game*. Singles, doubles (two players and two
  computer players), Ring Shot and Bowser Stage. If the connection drops, both PSPs show a notice
  and return to the main menu.
- **Full-speed game logic** in almost every mode, with frame skip to keep the game at its real speed
  (see [Performance](#performance)).
- **The game's own sound**: the N64's audio microcode, recompiled and run on the Media Engine.

## Playing

### What you need

- A PSP with custom firmware that runs homebrew EBOOTs. Tested on a **PSP-3000 with ARK**. The port
  runs within the standard 24 MB of user memory, so other models may work, but only the PSP-3000 was
  tested.
- Your own **Mario Tennis (USA)** ROM (game code `NM8E`, 16 MiB), with **any file name and extension**
  (`.z64`, `.n64`, `.v64`, `.rom`, `.bin`, `.u64`, none...) and any byte order: the EBOOT recognises it
  by its contents and checks it at start (CRC32 `4E9560F6`; SHA-1 as `.z64`
  `999047f07cec931ffbdcc7b33b8502ef602807ee`). Other regions do not work. Unzip it first: the EBOOT does
  not read `.zip` or `.7z` files.

### Install

1. Download `MarioTennis-PSP-<version>.zip` from the [Releases](../../releases) page.
2. Copy its `MarioTennis` folder to `PSP/GAME/` on the Memory Stick.
3. Put your ROM in that folder, next to `EBOOT.PBP`, with any name.
4. Start **Mario Tennis** from the XMB's Game menu.

On first start the EBOOT writes `mt_me.prx` (its Media Engine module) next to itself; the saves go
to `eeprom.bin` in the same folder. For ad hoc play both PSPs need the same EBOOT and their wireless
switch on.

### Controls

| PSP | N64 |
|---|---|
| Analog stick | Control stick |
| D-pad | D-pad |
| ✕ | A |
| □ | B |
| L | Z |
| R | R |
| △ | C-up |
| ○ | C-right |
| START | START |

HOME → Exit leaves the game at any moment; the save is already on the Memory Stick.

### Performance

PSP-3000 at 333 MHz. The figures are those of `tools/psp-sim/standard.txt`: the build approved after
play on the PSP, as the PSP timing model (fitted on the PSP's own logs) plays each mode; every later
build, the released one included, had to match or beat them. "Speed" is the game's speed against the
real N64; "pictures" are the frames drawn each second (the game draws at most 30; the rest are
skipped to keep the speed).

| Mode | Speed | Pictures per second |
|---|---|---|
| Exhibition (singles) | 99% | ~16 |
| Exhibition (doubles) | 88% | ~10 |
| Tournament cup (singles) | 100% | ~18 |
| Tournament cup (doubles) | 98% | ~11 |
| Bowser Stage | 99% | ~20 |
| Ring Shot | 100% | ~13 |
| Piranha Challenge | 99% | ~13 |
| Ad hoc (two PSPs) | as the same mode on one PSP | as the same mode on one PSP |

Ring Shot in doubles is the heaviest scene (four players and the rings): about 80% speed.

### Known issues

- **Rejoining right after cancelling a join**: if you cancel *Join a game* and choose it again within
  about 3 seconds, the window may say "Wireless play is not available". Choose it once more and it
  joins.
- **Rare Memory Stick stalls**: when the whole ROM does not fit in memory it is read from the Memory
  Stick through a 2 MiB cache. Once in a long session a read can take about a second (seen once in
  the final tests); in ad hoc play the other PSP waits for it.
- **3 and 4 PSPs**: the window offers them on 3P and 4P, but only two PSPs were ever tested together.
- The released EBOOT writes no log. For a bug report, build the development EBOOT (`make psp`),
  which writes `log.txt` (see [docs/LOG.md](docs/LOG.md)).

## How it was made

The full story, with the problems met and how each was solved, is in the documentation:

| Document | Contents |
|---|---|
| [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md) | Architecture: recompilation, the runtime that replaces the N64's OS and hardware, graphics on the GE, audio on the Media Engine, the performance work, testing, the hard bugs and their fixes. |
| [docs/ADHOC.md](docs/ADHOC.md) | Ad hoc multiplayer: the lobby window, the session start, lockstep, input delay, desync checks, disconnections, the PSP's wireless quirks, and every PSP test. |
| [docs/BUILDING.md](docs/BUILDING.md) | Building from source, step by step, with exact versions. |
| [docs/PORTING-OTHER-GAMES.md](docs/PORTING-OTHER-GAMES.md) | Using this project as a template for another N64 game on the PSP. |
| [docs/LOG.md](docs/LOG.md) | The development build's `log.txt`: every category and what it tells. |
| [NOTES.md](NOTES.md) | The development journal, in order, with every measurement and decision. |
| [docs/BUILD-IDS.md](docs/BUILD-IDS.md) | The build ids the notes use, mapped to the commits of this repository. |

In short:

1. **Recompile.** N64Recomp turns the game's MIPS code (main program, about 25 overlays and the
   modules Camelot loads at fixed addresses) into C. The port's `tools/regs_local.py` rewrites that C
   so the N64's 64-bit registers become 32-bit locals, which is what makes it fast on the PSP's 32-bit
   Allegrex CPU. RSPRecomp turns the game's audio microcode into C++.
2. **Replace the N64.** `src/` re-implements what the game expects from the console: threads, message
   queues and timers of the N64's OS, the TLB, the cartridge (PI DMA from the ROM), the EEPROM,
   controllers, the video interface, the RSP and RDP.
3. **Draw on the GE.** The game's display lists are interpreted and sent to the PSP's GE, with the
   vertex transforms on the VFPU.
4. **Sound on the Media Engine.** The recompiled audio microcode runs on the PSP's second CPU through
   a small kernel module, so the main CPU is free for the game and the graphics.
5. **Ad hoc.** Two PSPs run the same game in lockstep: only controller input crosses the air, with
   an input delay; the game's RAM is hashed every 5 seconds on both PSPs to detect any divergence.
6. **Measure everything.** A Mac build of the same code (`make host`) plays scripted matches and
   compares pictures, sound and the game's RAM with approved baselines. A model of the PSP's timing
   checks speed and smoothness before any PSP build, and checks of the PSP's memory and code
   generation catch PSP-only problems.

## Repository layout

```
src/            the runtime: OS, scheduler, memory/TLB, ROM, graphics, audio, ad hoc, platform layers
src/rsp/        the RSP vector unit in portable C++ (runs on the Media Engine)
include/        recomp.h (the recompiled code's macros, PSP variant) and the register-mode headers
recomp/         the port's N64Recomp hooks (merged into the game's config at generation time)
tools/          generation, transforms, packaging, the Media Engine module, and all the test gates
patches/        the patches applied to N64Recomp and its fmt library
art/            the original XMB icon and background (SVG sources and PNGs)
docs/           the documentation above
```

## Building

See [docs/BUILDING.md](docs/BUILDING.md). In short, with the PSP toolchain, N64Recomp,
MarioTennisRecomp and your ROM next to this repository:

```bash
make gen        # the game as C, from your ROM (stays on your machine)
make release    # build/release/EBOOT.PBP (asks for the ROM) and build/release/with-rom/EBOOT.PBP (personal)
```

## Credits

- [N64Recomp](https://github.com/N64Recomp/N64Recomp) by Wiseguy and contributors (MIT): the static
  recompiler and RSPRecomp.
- [MarioTennisRecomp](https://github.com/Ieatzcrayonz/MarioTennisRecomp) (GPL-3.0): the PC port of
  Mario Tennis this port started from; its symbol tools and recompiler configuration are used to
  generate the code.
- [N64ModernRuntime](https://github.com/N64Recomp/N64ModernRuntime) (GPL-3.0): the runtime design the
  PC ports use; this port's `include/recomp.h` and `include/librecomp/sections.h` derive from it and
  N64Recomp.
- [pspdev](https://github.com/pspdev) (the PSP toolchain and SDK) and
  [rabbitizer](https://github.com/Decompollaborate/rabbitizer) (MIPS disassembly).
- [n64brew](https://n64brew.dev) and the [ares](https://ares-emu.net) emulator, as references for the
  RSP's behaviour.
- [MK64 Portable](https://github.com/beckerd/psp_mk64_portable), another N64 game on the PSP, as a
  reference for ad hoc play.

## License

[GPL-3.0](LICENSE), as MarioTennisRecomp and N64ModernRuntime, whose work this port builds on. The
game itself is Nintendo's and is not covered by this license; no part of it is in this repository.
