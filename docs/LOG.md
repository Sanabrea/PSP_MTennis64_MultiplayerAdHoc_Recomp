# log.txt: what it records and how to read it

The game writes `log.txt` next to its EBOOT (`ms0:/PSP/GAME/MarioTennis/log.txt`). The previous run's log is kept as `log_prev.txt`, so a crash followed by a restart doesn't lose the log that matters. On the Mac test build it goes to `run-host/log.txt`.

## Line format

```
   12.345 f000123 T4  PI   DMA rom 0x00958B70 -> 0x80057A30, 0x1000 bytes
   |      |       |   |    |
   |      |       |   |    message ("!E " = error, "!W " = warning)
   |      |       |   category
   |      |       game thread running (libultra thread id), "--" outside the game
   |      emulated VI retrace (60 per emulated second; identical on every PSP)
   real seconds since start
```

The emulated retrace count (`f…`) is the same on both PSPs for the same moment of the game. Use it to line up two logs from an ad hoc session.

## Categories

| Tag | What |
|---|---|
| BOOT | Build id and date, mode, platform, start and end of the run, totals, repeat counters |
| ROM | Where the ROM came from (inside EBOOT.PBP or a file), read time, byte order, title, game code, CRC32 check |
| MEM | Memory addresses and free memory, memory fills that leave RDRAM |
| OS | libultra calls with no better category |
| THR | Game threads: created, started, stopped, priorities, and the thread dump (state, queue waited on, CPU ms) |
| MQ | Message queues: created, and the first 150 sends and receives |
| EVT | Interrupt events registered with `osSetEventMesg`, timers, dropped event messages |
| PI | Cartridge DMA (ROM reads) |
| LOAD | Code sections loaded and unloaded, segment loads with their time |
| TLB | TLB mappings, accesses to unmapped addresses (errors) |
| VI | Video mode, swaps |
| SP | RSP tasks (graphics and audio) |
| AI | Audio frequency and buffers |
| SI | Controllers |
| INPT | Controller 1 button changes (the first 40) |
| EEP | Save reads and writes |
| SAVE | `eeprom.bin` written to the Memory Stick (one write per burst, by the background thread) |
| PERF | Timing report, every 5 emulated seconds (see below) |
| NET | Ad hoc (reserved; see "Ad hoc" below) |
| TRC | Trace builds only: first call of each game function, last 64 calls of each thread |
| GFX | Renderer: start, the video mode and picture shape, each image the game draws into (once) and whether the CPU draws it ("drawn by the CPU", "used as a texture") or leaves it ("3D", "copies the screen"), each colour combiner and how the GE draws it (the first 60), screen-mixing effects not drawn yet, unknown commands, out-of-memory, an image's memory given to another ("unused for N tasks"), images drawn every frame that nothing reads ("never read: not drawn until it is", and "read again: drawn again"), an image whose RAM the game has written ("the CPU's drawing is dropped": a fault the Mac check fails on) or reused long after its last drawing ("the game reused its memory": normal), combiners that use both textures and whether they are drawn as two passes (the second multiplying the screen by tile + 1: the intro's grass), reads outside RAM with the command that made them; on the PSP, frames that ended with the GE drawing into another of the three pictures (a warning: it must never appear) |
| ERR | Fatal errors |

Busy lines are capped. After the first N lines from one place, the log prints `(further messages from file:line suppressed)`, and the end of the log lists how many were suppressed from each place.

## PERF block (every 300 retraces = 5 emulated seconds)

```
PERF window VI 300-600: 150 game frames (graphics tasks 150, audio tasks 300, swaps 150), real 5003.1 ms, CPU 2310.4 ms (46%), slept 2692.7 ms, late VIs 0
PERF CPU per game frame: avg 15.4 ms, min 10.2, max 31.0 (budget 33.3 at 30 fps); frames <16.7 ms 80, <33.3 70, <50 0, >=50 0
PERF CPU by game thread (ms per game frame): T3 1.2 T4 12.0 T6 0.1 T17 0.3 ...
PERF switches 3900, spin yields 750, TLB slow path 32257, DMA 209 (104 KB, 3 ms), segment loads 2 (code 0, 12 ms), dropped events 0, AI 625 KB, EEPROM r/w 0/0
```

- **CPU** is real time minus the time spent sleeping until the next retrace. It is what the game and this runtime cost.
- **CPU per game frame** is the number that decides whether the port runs at full speed. Mario Tennis runs at 30 fps, so each frame has 33.3 ms. Graphics and audio will need part of that.
- **late VIs** counts retraces that came later than real time allowed (the game is running slow).
- **CPU by game thread** shows which game thread costs what. T4 is the game logic, T3 audio, T6 controllers, T17–T19 the frame scheduler, T1 idle.
- **TLB slow path** counts memory accesses outside KSEG0 that went through the software TLB.
- **RDRAM hash32** (every window, PSP and Mac): a 32-bit hash of the first 4 MiB of game RAM. A PSP run and a Mac run with the same input print the same values, so a PSP log proves the PSP computes exactly what the Mac build does (`MT_SECONDS=160 ./build/host/mt_host` without `MT_PRESS` matches a PSP run where nobody touches the controls). It takes about 37 ms on the PSP (56 ms before it used 4 interleaved lanes in build 1a7c2e5; the values changed then, so compare a PSP log only with a Mac run of the same build) and is not counted as game CPU. The Mac build also prints the older 64-bit `RDRAM hash`, used against the baseline build.
- **GFX** (two or three lines): renderer cost (ms per graphics task, measured apart and not counted as game CPU), frames shown and how many of them kept their 3D in the 4:3 picture because they start with a 2D background (menus), commands, vertices, triangles (culled, outside the screen, clipped on the CPU), rectangles, batches; textures decoded and reused, cache size, triangles skipped because they go into images the game reuses as textures (not drawn yet), vertex store peak per frame. On the PSP also how long each frame waited for the GE to finish, the display list peak and the triangles dropped for lack of index space (should be 0). Also: textures evicted from the 2 MiB texture block so far, and vertex colours that needed the full combiner formula (0 when every combiner has the fast per-channel form). `GFX textures used by one frame`: the largest set of cached textures one frame drew with (must stay well under the 2 MiB block, or textures are decoded again every frame), what was decoded into the cache in the window, and the textures made from the screen or from CPU-drawn images (decoded into a 512 KiB per-frame area; "waits for the GE" = the area filled up inside one frame). `GFX pixels the game copied from the screen` (and how many times the GE had to finish early so the picture being drawn could be read), `GFX screen lines copied onto the screen` (whole lines of another screen drawn again: the replay wipe, the VS screen; the GE textures them straight from the picture, with no CPU work per pixel, and only the loads something else needed were also copied into TMEM), `GFX images the game uses as textures` (rectangles the CPU drew into them; rectangles not emulated; triangles drawn into images the CPU draws, not drawn), `GFX two textures` (triangles drawn a second time to multiply by the second texture; batches left with the first only because they are blended or cut out), `GFX work left out` (rectangles into images nothing reads, vertices of 3D drawn into images that are not transformed, screen triangles that used one of those vertices (must be 0), partial depth fills (the VS screen's diagonal), full-width pictures carried to the wide screen's edges (fades, the VS flash, the star wipe)), `GFX texture bytes loaded from past the end of the 4 MB of RAM` (the game loads screen lines below its picture; zeros, as on the console). `GFX TMEM` (texture loads only recorded, not copied: the texture is looked up by what was loaded, address and layout, as Daedalus and the SM64/MK64 ports do; "copied later" = something read the TMEM bytes themselves, "never needed" = overwritten before use; "copied at once" = loads from the screen or images, or replays), `GFX images drawn by the GE in VRAM` (also: loads read back by the CPU and the rows copied for them, which should stay a few hundred a window; DMAs from the cartridge over an image; rows the game's CPU rewrote under one: those rows are taken from RAM again, the rest keep what was drawn; images the CPU wrote all over, freed so their memory is read the normal way). `GFX scissor changes kept inside the image drawn into`: the game's scissor was larger than the image (it draws 64x64 shadow images with a 384x224 scissor); on the GE anything past an image lands in the next image's VRAM, so the scissor is cut to the image (the first time per image a `GFX` line names it). `TMEM words read back` in `GFX images the game uses as textures` counts loads done word by word over CPU copies of images: tens of thousands a window are normal, millions mean a copy was left over game data (the slowdown after a mode change). `GFX TMEM past its end`: rectangles drawn from TMEM rows that wrapped to its start (the pause's blur) and rows of longer loads not read because they are loaded over. The profiling build adds `GFX time split`: the sampler's 1 ms samples taken while the renderer ran, by what it was doing (display list = the commands themselves, vertices, matrices, triangles (with their culling), rectangles, state, texture lookup, texture decode, TMEM loads, GE calls, end of frame = waiting for the GE, deciding to leave a frame undrawn, changes of the image drawn into, start and end of tasks). The profiling build compiles the renderer as the normal build does (`-Os` was tried: 60% slower on the PSP). `make psp-prof PROF_GFX=1` also hooks the renderer's own functions, so `prof.txt` splits its time by function (it makes the renderer about 75% slower on the PSP). `GFX effects that mix the screen under them`: glows and sparkles drawn with GE blending; "with the mix already worked out" = the blending found for that combiner, prim and env before (worked out on probes once, not for every rectangle: this was the slowdown when a power shot is used). `GFX frames left undrawn to keep the game at its speed` (PSP): tasks not drawn because the game was running late, i.e. the last VI reached the game a whole VI (16.7 ms) after its time ("right after another" = the second of two in a row, only when three VIs late); the TV keeps the frame before; never a task that draws into an image the last drawn task did not, such as a transition's or the pause's snapshot; the game's own work is unchanged. A match where most frames are undrawn means the PSP is far over its budget there. `GFX motion`: of the frames that went on screen, how many moved at the game's speed (between two frames shown the game moved as many VIs as the first stayed on screen), how many rushed ahead (stayed fewer VIs than the game moved: the motion looks sped up) and how many were held back; how long after its game time (the real time of the VI its task started at) each went on screen on average and at most, the delay in force (frames go on screen that whole number of VIs after their game time, enough for the slowest of the last 16, at most 8 VIs; a slower one, a transition, is shown when ready), the time a finished frame waited for the one before to go on screen, and frames replaced before they were shown (0 normally). Each session also logs once `frames shown at the game's pace` and `vertices transformed on the VFPU` (or that the C code is used because the VFPU gave different numbers in the check at the first use) and `the game's visibility test widened for the wide screen` (its 4:3 object test widened by that factor, so the net post and the umpire stay while on the screen).
- **audio** (`PERF audio: N tasks on the Media Engine, X us each (max Y); main CPU Z us each, waited for it W times (T ms); copied B in, K out each (S not, written again by the next tasks); HLE left F to the microcode`): the game's audio tasks. "on the Media Engine" (PSP with `mt_me.prx`), "on the main CPU" (no Media Engine: see the BOOT line) or "on the Mac". On the Media Engine each task counts its own time (CP0 Count; converted with the bench's rate below), so the main CPU never waits to measure it. "main CPU" is what the task costs the game's CPU: copying what the task reads, queueing it, copying its writes into RAM five tasks later. Each task's writes are known from its command list, so a read that an earlier task still in flight writes is not copied, and a write that one of the next four tasks writes again is not copied into RAM ("not, written again"); the RAM at every hash and the sound are the same as copying everything. If a task ever writes other than its list says, an error `audio task N did not write ... as its list says` and every copy is made from then on. `PERF audio main CPU per task`: where the main CPU's part goes (on the PSP; the Mac runs the job itself): copying what the task reads (and parsing the list, setting the map of what it writes), queueing it (the data cache written back), collecting it (its lines invalidated), copying its writes into RAM; and the 16-byte map pieces set or looked at. A warning `bytes read from the RAM by the tasks` means a task read something that was neither copied nor in flight (should never appear). "waited" should stay near 0 (a few ms a window at most): the main CPU waits only if the Media Engine is still on a task when the game starts the task five after it. "HLE left to the microcode" counts tasks the C version did not handle (should be 0; they still play, on the recompiled microcode). `PERF audio work per task`: commands, ADPCM frames, groups of 8 samples resampled (and the share read from a plain copy of the input, the faster path), mixed with their envelope (and the share of the four buffers' passes at gain 0, a range check only) and mixed, bytes moved (what the Media Engine's cost is fitted on). `PERF audio DMA per task`: rows read, earlier tasks' writes looked at for them and words taken from those (the overlays of the tasks not in RAM yet), envelope buffer-groups with a gain per lane (volume ramping), resample groups that kept every clamp (0 while the game's filter table is the usual one). `PERF audio on the Media Engine, Count ticks per task (N per ms)`: the job's own count, its longest, the setup, then per kind of work the ticks per task and per unit (an ADPCM frame, a group of 8 resampled, an envelope buffer-group, a mixer group, a KB of DMA): divide by N for ms. This is what `tools/psp-sim` is refitted on.
- **sound out** (`PERF sound out: N steps of 16 ms (stretch a..b, mean m; game sound waiting at least L ms, aim up to A ms; the game's sound came at most G ms apart), P pieces moved to fit, D times ran dry, S starts, K skips, F frames dropped (buffer full); C ms of CPU per second of sound`): the game makes its sound in game time; it is stretched to real time without changing its pitch (`src/aout.c`). Stretch 1.00 = the game keeps up; 1.20 = it runs at 83% of real time (the sound is played 20% longer, same pitch). "pieces moved" = places where the stretch cut in (cross-faded at the best-matching point; 0 when the game keeps up). "ran dry" = the game made no sound for longer than what was waiting (a load, a stall: "came at most G ms apart" says how long); the sound fades out and back in, and the aim grows by 32 ms for a while. "dropped" should be 0. On the PSP the line also says `Media Engine: N jobs lost and done again on the main CPU, R resumes` when the PSP slept.
- **BOOT** `Media Engine: running (mt_me.prx; answered in N us)` or why not (`none in an emulator`, `mt_me.prx not loaded (...)`: copy the whole folder, `not started by mt_me.prx`, `mt_me.prx from another build` (the EBOOT and mt_me.prx must come from the same zip), `no answer to the ping`). `Media Engine bench: Count N per ms ...`: measured once at start (~25 ms): how fast the Media Engine's CP0 Count runs, then in Count ticks an instruction, a multiply, a madd, a load from main RAM (in the cache, a miss, uncached) and from its own memory, and a store to each; "main CPU: M instructions/s" is the same loop on the main CPU. Without it the audio tasks run on the main CPU and the game is slower. `AI osAiSetFrequency(32000 Hz): plays at 32006 Hz`: the console's DAC rate, which the game's audio interface model plays at in emulated time.
- **ROM cache** (only when the 16 MB ROM doesn't fit in memory, as on a PSP without extended memory): reads served from the 2 MB cache, and reads that had to go to the Memory Stick (16 KB each) with their time. After boot there should be only a few per 5 seconds.

The PSP screen shows the same summary.

## When something goes wrong

- **Fatal errors** print `ERR !E FATAL: …`, then a final PERF block and a dump of every thread, and are shown on screen. Press X to quit.
- **A stuck game** (10 emulated seconds with no game thread able to run) logs an error and a thread dump.
- **HOME → quit** writes the final summary and closes the log properly.
- **Crash to the XMB** (a PSP exception) stops the program at once. The log keeps everything up to the last write: the boot phase and every error are written immediately; the rest within 5 emulated seconds.
- **Trace builds** (`make psp-trace`, `make host-trace`) add the first call of every game function and each thread's last 64 calls to every thread dump. Use one to find where the game hangs or crashes. They run slower.

## Writing the log without slowing the game

Lines go to a 256 KB RAM ring. A background thread with a higher priority than the game writes them out once a second, or at once for an error, and never more than 4 times a second (a lesson from FrogGBA: writes from the game thread froze the PSP for 100–300 ms). Each batch is appended and the file closed, so the file is valid even if the game crashes later; the last second of ordinary lines can be missing after a crash, errors are not. If the writer falls behind, lines are dropped and counted, never waited for. The end of the log says how many times log.txt was written.

## Memory Stick safety

Only one Memory Stick operation runs at a time: ROM reads, log writes and save writes share one lock. Every way out (HOME → exit, a fatal error) first waits for the operation in progress to finish and keeps the others out, then writes the save and the log, closes the ROM and quits. The first PSP-3000 test quit while the game was reading the ROM constantly and left the Memory Stick unreadable until the PSP was restarted.

A ROM read the Memory Stick fails is tried again, then twice more after a pause with the file opened again (`PI !W ROM read at ... failed (result ...) and worked on try N`). If all five tries fail, the game stops with "Memory Stick read error" on the screen and `PI !E ROM read failed 5 times at ...` in the log, instead of running on zeros: build 9196298 got error 80220183 at ROM 0xF94000, ran the game on zeros (22 million bad memory accesses) and the console froze on the way out. If it happens, copy EBOOT.PBP again; if it happens again in the same place, back up and check the Memory Stick.

## prof.txt (profiling build only)

`make psp-prof` builds "Mario Tennis (profiling)". At exit it writes `prof.txt` next to `log.txt`, in one go under the same Memory Stick lock: the number of 1 ms samples (game, pacing sleep, outside game code), samples per game thread, the runtime address of `prof_start` (to match addresses to the build's symbols), then one line per game function: address, self samples, inclusive samples. Read it with `tools/prof_report.py prof.txt build/psp-prof/mt.elf`. The instrumentation itself costs some speed, so take frame times from the normal build.

## Ad hoc (planned)

The NET category will follow what worked in MK64 Portable and FrogGBA:

- session: peer MAC and nickname, build id of both sides (they must match), who hosts, controller slots;
- once a second: round-trip time, packets sent/received/re-sent, input delay, frames waited for the other PSP;
- every 30 frames: the state checksum of both sides; on a mismatch, a raw dump of the game state that differs (a DESYNC), so the two logs can be compared side by side;
- disconnections and timeouts with their cause.

## Watchdog (PSP)

A thread above the game looks four times a second (lines in the GFX and THR categories, always errors):
- `the GE did not finish in N ms: its queue cancelled so the game goes on (...)`: the GE never finished a frame (it would leave the game and the HOME menu frozen until the PSP is switched off). The line gives the GE's state, the list size and the last vertex, index, texture and picture addresses it was given, and what the renderer was doing. That frame is lost; the game goes on. The PERF lines then count `the GE was stopped N times`.
- `the game has not moved for N s (VI v): ...`: no VI for 4 s. It names the game thread running, what the renderer was doing (phase, display-list command, image drawn into), whether the renderer was waiting for the GE, and whether a ROM read from the Memory Stick was in progress (since when, offset, size). Once per stall; not after a fatal error or during the exit.

