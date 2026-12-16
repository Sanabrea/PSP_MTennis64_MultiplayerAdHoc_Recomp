# Build ids

The development notes ([NOTES.md](../NOTES.md), [ADHOC.md](ADHOC.md), [HOW-IT-WORKS.md](HOW-IT-WORKS.md)) and the
logs name each build by the commit id it was built from (`git describe`, shown on the boot screen).
Those ids are from the development history; the published history carries the same commits under new
ids (only the author line was changed). This table maps one to the other, newest first.

| Build id in the notes | Commit in this repository | Subject |
|---|---|---|
| `e1c8763` | `3e7b619` | Release 1.0: no-log release build, ROM found by its contents, original XMB art, full documentation |
| `cc58348` | `fd4838f` | HOME exit hang fixed: a Media Engine job left at the exit counts as done; mac-check ends a run as the PSP's... |
| `2d00cb9` | `c96e50b` | PSP: FPU traps off in every thread (the silent freezes in doubles), N64 results for 64-bit division by zero... |
| `f3e0df0` | `4d72de4` | Final ad hoc build: memory bound, ME module in the EBOOT, regroup, real 2P gates, frame skip |
| `82702ad` | `b7f5e06` | Ad hoc: game under the WLAN threads while the network is up; doubles crash fix |
| `193444c` | `36a42df` | Ad hoc: give the PSP's network stack CPU time at every VI of a session |
| `c6fa368` | `2744e2b` | Ad hoc after the first PSP test: MK64's transport and timing, waiting and lost notices, back to the main menu |
| `d0bd8a5` | `5f88a47` | Ad hoc connection: discovery, session start over the network, input lockstep; PSP PDP transport |
| `04b9183` | `bd65d69` | Ad hoc window: Host / Join / Cancel in the main menu, in the game's style |
| `8b7dc23` | `6cdd109` | Session sync groundwork: state snapshot, four controllers from boot |
| `e1e37e3` | `3b9d0e1` | docs/LOG.md: the watchdog's freeze line on the screen |
| `2c731ba` | `3e15877` | A game stopped for 4 s is written on the screen too, with the Media Engine's jobs |
| `c311852` | `34a2898` | Vertex positions and clip bits in the VFPU's registers, vmmul for matrices: checked and timed at boot |
| `c4bc1d6` | `9286773` | Finished frames queued two deep; vertex loop back to 9509e6a's code |
| `d8321ce` | `600dccb` | Vertices of loads wholly outside the view left untransformed; thread stacks 256 -> 64 KB |
| `9509e6a` | `9a39a83` | Every mode played to its end on the Mac; PSP crash reports; memory and battery in the log |
| `c71bcea` | `0087e33` | PSP: revert the renderer's hot/cold split (broke addresses); relocation gate |
| `e051f52` | `43e399a` | Renderer: exhibition and doubles toward Bowser's speed |
| `04e2949` | `936195e` | Sound sent as soon as the Media Engine is done; simulation priced by instructions; gates on pictures and sound |
| `a5b0b63` | `4dcefe5` | Audio fits with margin in every mode; VS noise and frozen exit fixed; gates per mode and RAM |
| `fccb1f4` | `5b6e330` | Audio: the game's microcode in C on the Media Engine, deterministic, stretched to real time |
| `9cc7098` | `de50c18` | Renderer: shorter TMEM load bookkeeping, state changes only when they change |
| `8f69a8b` | `dd92f9c` | Pause menu: selected icon without its white square |
| `90b2937` | `76e6350` | Players' shadows; draws kept inside GE images; PSP simulation gate |
| `44ee5fa` | `fd69c94` | Frames on screen at the game's pace; profiling build back to -O2 |
| `27938bc` | `ba393c9` | Frame skip only when a VI late; watchdog for a frozen GE or game; finer profiling phases |
| `a1fab7b` | `5ee6da5` | Speed: frames left undrawn when late, VFPU vertices, screen-mix memo, wider object test |
| `fcd4d28` | `8806da9` | Graphics: no image copies left over game data (noise and slowness after a mode change) |
| `6894626` | `9f4fcb9` | Graphics: menu thumbnail left out again, texture hashes kept across frames |
| `697135c` | `7c0095f` | Graphics: TMEM loads keyed by source, transitions and replays on the GE |
| `5c23664` | `3c9a797` | Graphics: intro grass, trophy, rings, VS, replays and less work per frame |
| `5b30dc5` | `3c516ff` | Screen copies drawn by the GE from the picture; ROM reads retried, then a clean stop |
| `9196298` | `0ed91b8` | PSP: keep drawing into the frame's picture after a GE wait; faster texture loads and CPU drawing |
| `ebc8631` | `727a7d0` | Graphics: memory and texture fixes for the PSP, Mac check before PSP builds |
| `7d1e2ec` | `7082205` | Graphics: images the game draws and reuses, screen-mixing effects, copies of the last frame |
| `066f4d5` | `b51bc35` | Graphics: textures in their own block, strip images at their real size, fast vertex colours |
| `52949b8` | `418a436` | Native float routines: guMtxCatF and nine small matrix/vector helpers |
| `b74fb57` | `dec9954` | Graphics G1: F3DEX2 renderer on the GE, Mac software stand-in with screenshots, widescreen |
| `e521b86` | `d3e5ef9` | NOTES: PSP results of the fourth speed pass, match-window profile; build id refreshed on every commit |
| `1a7c2e5` | `b432699` | Stack accesses without the TLB check, match-window profile with call counts, 4-lane RDRAM hash |
| `598a6c8` | `94e7455` | NOTES: PSP results of the third speed pass (RDRAM hashes identical to the Mac) |
| `d4c5eec` | `f331b98` | Speed: register-preserving assembly stub for the TLB slow path; RDRAM hash32 on the PSP too |
| `47838a5` | `9719913` | Speed: FPU registers as locals, word copy for misaligned ROM DMAs, cheaper osMapTLB and LOG_N repeats |
| `fbb2df9` | `fec7053` | Profiling build (prof.txt per game function), ROM CRC computed when the EBOOT is built |
| `a910636` | `320715f` | Speed: N64 registers as 32-bit locals (tools/regs_local.py), 32-bit divisions, RAM base once per function |
| `c290963` | `4acc768` | Perf: pacing sleep no longer counted as the idle thread's CPU time |
| `e075fab` | `62c778d` | Memory Stick safety: ROM cache (2 MiB, 16 KiB blocks), direct sceIo reads, one I/O lock, exit waits for I/O... |
| `5485c45` | `a8cea63` | 4 MiB N64 RAM (the game never uses more), 1 MiB C heap: fits the PSP's standard 24 MB |
| `a443c96` | `3d55f3b` | PSP: N64 RAM and ROM from system memory (sceKernelAllocPartitionMemory), 4 MiB C heap; memory logged at sta... |
| `8e34d79` | `066753a` | Log: one writer at a time, keep lines until written; ROM streamed from the Memory Stick when 16 MiB are not... |
| `e1b0a6e` | `003b23c` | CPU test runtime: threads, queues, emulated time, PI/VI/SP/AI/SI/EEPROM, overlays, TLB, log.txt with timing... |
| `e823735` | `6bebd4b` | Mario Tennis PSP: project start, PSP recomp header, build of the generated code, notes |
