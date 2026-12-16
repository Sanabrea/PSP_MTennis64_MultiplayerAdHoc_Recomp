# Ad hoc play (2 PSPs, one player on each)

Status (2026-12-16, release 1.0): done and played on two PSP-3000s: singles and doubles matches, the
Ring Shot and the Bowser Stage, disconnections, and the HOME exit on both PSPs, with identical RAM
hashes on both to the end. This document keeps the design and every PSP test in order, the failures
included; the last tests are at the end.

## What the players see

1. Main menu, cursor on 2P, 3P or 4P: the help box says "Play a two-player game." as on an N64 with
   four controllers (the port reports four from boot, see below).
2. A opens the window over the menu, with the game's translucent help box and font and the menu's own
   sounds: "Play with another PSP" / Host a game / Join a game / Cancel. Up/down (D-pad or stick)
   moves (cursor sound), A chooses (OK sound), B or Cancel goes back (back sound). Moving the cursor
   over 2P-4P alone opens nothing.
3. Host: "Hosting a 2-player game / Waiting for another PSP..." (the dots come one by one) / Cancel.
   Join: "Joining a game / Looking for a host PSP..." / Cancel.
4. When the two find each other the window says "Connecting...", the host's game is copied to the
   joiner (below; about 200 KB from the main menu, under a second) and both go on together into the
   mode the host chose (Play Mode, then the game's own player select), controller 1 on the host's
   PSP and controller 2 on the joiner's; from there it is the normal game.
5. Errors stay in the window with an OK line: "The PSPs have different versions", "Turn on the
   wireless switch", "Wireless play is not available", "Could not connect", "The other PSP left".
6. During play, if one PSP has to wait more than 1 s for the other's input, its picture stays still
   under the window's box: "Connection interrupted / Waiting for player 2..." (the dots come and
   go), and goes away when the input comes. After 20 s without a word (or at once if the other PSP
   says goodbye) both PSPs show "Connection lost / Player 2 left the game." (or "is not answering.")
   / "Back to the main menu." / OK; after OK each goes back to the game's main menu (as MK64
   Portable's "host gone"), from a match or from any menu screen, and is controller 1 again there.

The window's text is in English, like the game (USA ROM).

## How it is built

### Four controllers from boot

The game asks for controllers once, at boot (osContInit, then a query by thread 6), counts them
(0x800319A0: status errno 0 and type 5) and keeps the count; the main menu compares its cursor
(0x8012C250: 0 = 1P .. 3 = 4P) with the count at 0x800638CC and with fewer answers with its "no"
sound and "Not enough Controllers for a two-player game". Rewriting the count later did not work (the
menu took its copy earlier), so the port reports four controllers from boot. One-player play draws
and sounds exactly as before (every picture and sound of the nine Mac check scenes unchanged); only
the game's RAM differs, so the Mac check's RAM references were rewritten (commit 8b7dc23).
`MT_PADS=1` (Mac) gives the old RAM exactly.

### The window (src/lobby.c)

- A hook in the main menu's input code (`recomp/hooks.toml`, func_seg71_800EAC94 before 0x800EAF04,
  right after it loads the pressed buttons from 0x800638B0; `make gen` adds the port's hooks to
  MarioTennisRecomp's mt.us.toml, which stays as upstream has it) calls `mt_lobby_menu` with
  the buttons, the cursor ($s3) and the stack pointer. A on 2P-4P opens the window and the menu never
  sees that A. While the window is open the hook runs it once per menu frame and gives the menu no
  buttons; `os.c` also reports controller 1 as idle to the game (and after the window closes, until
  every button is let go, so the B that closed it does not also leave the menu).
- Sounds: the menu's own call `func_seg19_802EC008(id, 0, 0xFF, 0x14, 0x7F)` from the hook (the game
  thread, where the menu makes it), in a stack frame of its own, with the context saved and restored:
  0x245 cursor, 0x24B OK, 0x248 back (0x247 is the menu's "no").
- Picture: a display list past the game's RAM (`LOBBY_PHYS`, in RDRAM_EXTRA, where the game never
  reads or writes and the RAM hashes never look), built by `lobby_dl()` and run by gfx.c after the
  game's list. It repeats the game's own commands: the help box (CI8 224x48 at 0x80262CF0, palette
  0x80262AF0, alpha 0xC0) stretched to 80 rows by repeating its middle rows, and the help text's font
  (I4, 16x16 cells of 12x12 at 0x802D99D0; the advance of each cell at 0x802D9670; cells 0x20-0x5F
  for ASCII 0x20-0x5F, 0xE0-0xFF for 0x60-0x7F) with its combiner, whose color is the primitive
  color: the title white, the other lines light blue, the chosen one yellow. Before opening, the
  window checks a few entries of the width table and the palette; if the menu's art is not there it
  does not open (the menu then goes on as the game would).
- Only `run_dl` reads that list (DL32); `chk`/`P32`, which the vertex loads use, are as before:
  `tools/psp-codegen/loopstat.py build/psp/rt/gfx.o load_vertices` gives the same loops and
  instructions as before the window.

### The session's start (src/snap.c)

No reboot and no replay: at a VI where every game thread waits (or busy-waits in one of the game's
two spin loops, 0x80031D90 and func_seg78_80100010), the host's whole state goes to the joiner:
RDRAM, and the runtime's state (threads matched by OSThread address with a native stack-depth check,
timers, events, emulated hardware, overlay placements, TLB entries, the EEPROM image). The joiner
loads it at one of its own such VIs; the audio's pending Media Engine writes are applied and the
audio's history-dependent copy maps cleared on both sides (`audio_session_reset`), then both run the
same game from the same state.

Checked on the Mac (`MT_SNAP_SAVE` / `MT_SNAP_LOAD`, `MT_PRESS2` for controller 2): two runs with
different histories (one slower through the menus, with extra cursor moves), the second loading the
first's state at its own VI, then the same presses on both controllers on both runs into a 2P match:
every RDRAM hash afterwards identical (17 of 17), pictures identical.

### The connection (src/net.c, plat_net_* in plat_psp.c / plat_host.c)

- Finding each other: the host broadcasts HELLO (session id, build hash, places taken) every 12 VIs;
  a joiner with the same build answers JOIN every 12 VIs, the host gives it a controller (WELCOME)
  and, when every place is taken, the start flag. 4 s of silence before the start: a joiner looks
  again, a host frees the place. A different build: "The PSPs have different versions" (3 s).
- The network comes up when the window opens (joining the PSP's group took 4-8 s in the first PSP
  test), so it is usually ready by the time Host or Join is chosen; leaving Hosting/Joining keeps it
  up, closing the window takes it down.
- The start: the host stops its game at its next VI where every game thread waits (snap.h), at
  least 8 VIs after "Connecting...", and sends its runtime state (about 7 KB). The joiner keeps
  playing its own game and, at each VI where its threads all wait, checks that state against its
  own (snap_check_runtime: the same threads waiting on the same queues at the same native stack
  depth); at the first VI where it fits (the first PSP test's Mac rerun: a thread on another queue
  at the host's VI, then 2 VIs later it fit) it stops, sends its 1 KB block hashes (4112 blocks: the
  RAM, the TLB trash page, the cartridge handle), gets the blocks that differ (about 200 KB from the
  main menu), copies, checks the whole RAM hash and says READY. Both go on from the host's VI. 600
  VIs without a fit, or 8 s without a word, fail the start and both PSPs go on as before ("Could
  not connect"). A reliable channel carries this: sequence numbers, a window of 24 (inside the PSP's
  32 KB socket buffer), ACK with a mask of what came out of order (an older ACK that arrives late is
  ignored: read as "everything", it once ended the Mac's jittered start), resent after 1.5 measured
  round trips + 10 ms (40-400 ms; 10 ms when the radio refused it).
- Lockstep: at every poll (even VIs) each PSP reads its own pad for some polls later (its input
  delay) and sends once per poll all its inputs some other PSP has not confirmed (up to 64), how long
  it has waited for each controller in all, the round-trip stamps and its last two RAM hashes. A
  poll is played when every controller's input for it is here; otherwise that VI waits, sending its
  inputs again every 33 ms (once a poll, never faster than in play; MK64 Portable: 50 ms). The first PSP test (round trips 100-160 ms, spikes to 500) waited 1-5 s
  of every 5 s with 2 polls of delay, and resent every 4 ms, which grew with the waits (1373 packets
  a window, 2189 refused by the radio before the link died). The input delay starts at 3 polls
  (100 ms) and adapts once a second: up one poll (to 6, 200 ms) when the other PSP waited 20 ms or
  more for this one's input in that second, down one (never under 3) after 10 s with less than 5 ms
  a second; a change fills or merges slots so no press is lost. 2 polls waited ~0.9 s every 5 s on
  the Mac paced like the PSP with a 15-40 ms radio: the renderer's 40-55 ms bursts need the third.
  The host presses A for the first 3 polls so both games enter the mode the host chose. After any
  wait the real-time pacing starts again from there (MK64 Portable does the same): a PSP that
  catches up the lost time leaves frames undrawn and then waits again (with this only for waits
  over 200 ms the Mac's joiner waited 659 ms and showed 65 frames of 83 every 5 s).
- Desync check: the RAM hash of every PERF window (300 VIs, the same VIs on both after the start)
  is compared; a difference is one `!E NET DESYNC at VI ...` line.
- The joiner plays the host's save (the EEPROM is part of the state) and never writes its own
  eeprom.bin for the rest of that run.
- Every packet is broadcast to the group, as MK64 Portable does on real PSPs; its header names the
  PSP it is for (FF:FF:FF:FF:FF:FF for everyone), and the others drop it.
- PSP: group "MTENNIS", PDP port 0x4D54, a thread brings the network up and down (seconds) while
  the window animates; joining the group is tried 3 times for 10 s (one try in the first test stayed
  out for 15 s, the next joined in 4 s). While up, the thread reads the group's state every 200 ms;
  out of the group for 1 s, it joins again with a new socket (the game shows "waiting" meanwhile):
  it leaves and waits until the PSP says it is out (1.5 s at most), connects, waits 7 s at most for
  the group; from the second try the ad hoc control is restarted first (Term/Init). The session
  waits 20 s for a silent PSP, room for two tries (PSP test of 82702ad: one PSP left the group in a
  match and two plain rejoins, 200 ms after the Disconnect, failed; the session ended at 10 s).
- Two groups of the same name: in the same test the two PSPs connected 1 s apart, each made its own
  "MTENNIS" and they never merged (53 s, window closed with no session). While net.c looks for a host
  it has not heard (`plat_net_seek`), the PSP reads the group's peer list every 200 ms; alone in it
  for 4 s (plus up to 2 s from its address), it leaves and connects again, which joins the other's
  group. The NET lines count it ("connected again alone N").
  Network stack threads at 0x18 (above the game: FrogGBA); every step logs the free memory; every
  NET line ends with the group's state and the radio's send/receive errors. The watchdog does not
  count a wait for the other PSP as a frozen game.
- The network stack's CPU. The second PSP test (c6fa368) was still slow: round trips of 300-500 ms
  in matches, waits of 2.5-3.4 s in every 8 s, input delay stuck at 6 polls, the game at 99% CPU.
  The third (193444c) slept 100 us at every VI of a session (FrogGBA's fix): about the same (round
  trips 250-500 ms, waits up to 4 s every 6-9 s, 91-142 ms a window in those sleeps), and HOME took
  until the PSP almost switched itself off. Its thread list says why: the WLAN driver's threads
  (SceWlanMac, SceWlanHal) run at 0x27 and the ad hoc authentication's (SceNetAdhocAuth) at 0x30,
  kernel threads a game cannot move, below the game's 0x20. Since then the game's threads go to
  0x31 while the network modules are loaded (plat_psp.c game_prio_set, from the network thread
  before the modules load and after they unload) and back to 0x20 after; nothing else of the
  system's is between 0x20 and 0x31 (the battery's thread is at 0x40) and every other thread of the
  port is above the game. No sleeps. NET lines give the network threads' CPU in the window
  (runClocks of every SceNet*/SceWlan* thread). The stack threads at or below the game's priority
  ("SceNet...") still go to 0x18 when the PSP allows it (it did not for SceNetAdhocAuth).
- HOME (safe_exit): the game's threads go to 0x70 first (they still run when nothing else wants
  the CPU), then the network comes down (3 s at most, logged as "exit: ... network down in N ms"),
  then the log, the save and sceKernelExitGame.
- Fluidity gate, before any ad hoc EBOOT: `tools/adhoc-sim/run.sh OUT [radio env]` (MODE=doubles
  for 2 humans + 2 CPUs): two Mac instances paced like the PSP into a 2P match, once with a perfect
  network ("ref") and once with the PSP's radio as measured (one way 15-40 ms, 3% loss, 250 us of
  the network threads' CPU a packet, `MT_NET_CPU_US`); the match windows must keep the ref's speed
  (within 2% and of the mode's single-player standard), 95% of its frames, its share moved at the
  game's speed (2 points), waits under 1% of the time, no DESYNC. `tools/adhoc-sim/session.py LOG`
  prints the windows. 2026-12-15: exhibition 5013-5027 ms per 300 VIs, 79-81 frames shown, 97-99%
  moved, waits 10-15 ms (ref 4993, 82.3); doubles 5022, 65.7, 96-98.5% (single-player doubles
  standard 5670, 59.4, 95.2%); with a bad radio (25-95 ms, 5% loss, 400 us a packet) 5013, 79.5.
  `MT_NET_STARVE=1` still models the old state (the stack only while the game sleeps).
- A game bug the N64 forgives (recomp/hooks.toml): in 2P doubles the match setting at 0x80153424
  is 4, which func_seg86_80115740 does not know; it then indexes its table with the caller's $s2
  and reads 35 MB away, outside RDRAM. The N64 reads 0 there; the Mac crashed (both instances, at the
  same VI) and a PSP would read its own memory (a crash, or a desync). The hook gives 0 as the N64
  does. Found by the doubles gate.
- The notices are drawn by the CPU: the window's box and font are copied when the window opens (they
  are not in RAM during a match), composed into an image (lobby_notice), and blended into a copy of
  the picture on screen, which is shown instead while the game is stopped (gfx_notice; on the Mac,
  `MT_NOTICE_SHOTS=1` writes each one as notice-<VI>-<n>.png).
- Back to the main menu (net.c, to_menu_vi), with the game's own ways out found in the recompiled
  code. The scene loop (0x800C8620, thread 4) runs one scene at a time: the menus (file 0x47 at
  0x800E8000) or a match of any mode (file 0x56 at 0x800E2000; exhibition, doubles, Ring Shot,
  Bowser Stage, Piranha Challenge and cup all play in it). In a match, the pause menu's Quit stores 1
  at 0x80153434 and 1 at the byte 0x80065257 (the screen the menu opens at: the main menu); the
  match loop sees it at its next frame and returns 0, and the scene loop loads the menu. The menu
  scene loops until 0x8012C4FC is not 0; 2 makes it return 1, and the scene loop loads it again. The
  scene in memory is told by its first instruction (j 0x800E805C / j 0x800E2494). Each value is
  written only while it is 0 and again if a scene's start clears it; nobody's buttons reach the game
  until the main menu's input code runs (240 VIs later it tries again, 4 times; 30 s at most).
- Mac: `MT_NET=0..3` (UDP on 127.0.0.1, port `MT_NET_PORT` 47100 + id), `MT_NET_LOSS=%`,
  `MT_NET_DELAY=ms`, `MT_NET_JITTER=ms` (0 to that much more per packet), `MT_NET_VANISH=vi`,
  `MT_NET_BUILD=x` (another version), `MT_NET_STARVE=1` (the stack runs only while the game sleeps),
  `MT_NET_CPU_US=us` (the PSP's network threads' CPU for each packet, as busy time),
  `MT_NET_FIXED_DELAY=n` (the input delay held at n polls, for experiments). A crash in the game's
  code prints its MIPS registers (CRASH ... to stderr).

Checked on the Mac (two `mt_host`, different histories up to the window): a whole session into a 2P
match with every RAM hash and picture identical after the start; the same with 20 % loss and 20 ms
delay (start 0.7 s, inputs never lost) and paced at real time with 10 % loss and 15 ms delay (round
trip 50-60 ms, no waits); a different build (the joiner says so after 3 s, OK goes back). One PSP
silent (`MT_NET_VANISH`) in a match (VI 6000), in Player Select (4400) and 6 VIs after the match's
code loaded (5182): both say "Connection lost" and are in the main menu 7-11 VIs after OK. Again
on 2026-12-15 with the game at 0x31 (the host or the joiner silent at 4400, 5182, 6000, 6600): both
in the main menu 0.1-0.2 s after OK.

## The PSP test of 82702ad (2026-12-15) and what changed after it

- Both PSPs stopped and switched themselves off together in a 2P Ring Shot doubles match, nothing
  in either log (same RAM hash at the last window). The recompiled code's fast path took all of
  KSEG0 to the PSP's copy of the N64 RAM without a bound, so a game access past the 4 MiB (the doubles
  bug in recomp/hooks.toml was one: 35 MB past it) reached whatever PSP memory follows. Now only the
  game's 4 MiB is the fast path (the same instructions: only the mask changed; the PSP code got 360
  bytes smaller); the rest goes to the slow path (src/tlb.c, src/xlat_psp.S, KSEG1 too), which keeps
  the port's area after the RAM and sends anything past it to the TLB trash page, logged once a call
  site with the game code that made it (`TLB !W the game touched 0x... past its RAM ... (code at ...)`,
  and a PERF line in the window it happens). `MT_XLAT_TEST=1` on the Mac checks it. With
  `make host-memck` the Mac played 2P Ring Shot and Bowser Stage, singles and doubles, 4 minutes each
  (paced, checked with shots: the first such runs, before 2026-12-16, played Exhibition by mistake,
  see below): no access past the RAM, no DESYNC; the PSP's match could not be replayed (its inputs
  are not in the log).
- `!E no room for a 512x128 texture (cache 503 KB in use by this frame)` on both PSPs at a 2P
  screen: the 2 MiB texture cache had no free block that big while the frame's small textures were
  spread over it. Now such a texture is drawn from the frame's own area (decoded again each frame
  it is drawn); a Mac build with a 256 KB cache (`-DPOOL_ORDER=18`) gave identical pictures.
- The HOME exit waited 500 ms for an audio job the parked Media Engine would not do, and logged six
  warnings: now jobs are dropped once the exit has parked it.
- mt_me.prx is inside EBOOT.PBP (DATA.PSAR entry MEK1): the EBOOT is the only file to copy. It is
  loaded from the open EBOOT at the entry's offset (sceKernelLoadModuleByID), else from a copy in
  memory (sceKernelLoadModuleBufferUsbWlan), else from a file next to the EBOOT written from the
  entry when missing or different; the BOOT line says which.
- `tools/adhoc-sim/run.sh` MODE=ringshot|ringshotd|bowser|bowserd: 2P Ring Shot and Bowser Stage,
  singles and doubles, through the window, both players pressing A and moving every 45 VIs.

## 2026-12-16: the gate's real modes, and Ring Shot's cost

- The ring and Bowser gates played Exhibition singles: paced, the joiner was still on Player Select
  when the host pressed for Play Mode. Every menu now has its own press (shots checked: Ring Shot
  singles and doubles with rings, Bowser Stage singles and doubles on its court), and in singles the
  characters of the one-PSP scene judged against (Ring Shot Wario vs Toad, Bowser Stage Wario vs
  Mario). `MT_SHOTS=vi,...` takes shots on both PSPs of both runs.
- Ad hoc costs nothing measurable in any mode: the radio run stays within 0.5% of the same content on
  a perfect network (ref) in all six.
- Ring Shot is the heaviest content, on one PSP as on two: both players swinging, the game's own work
  is 1.36M instructions a frame (doubles 1.78M, four players) against 1.08M in the one-PSP scene,
  and every drawn frame copies 128 strips of the screen into a 32x32 image (128 rectangles,
  13-21% of the renderer's time in the PSP logs of Ring Shot). Simulated: the one-PSP scene with its
  player swinging as in the gate runs at 94% of the game's speed, 2P singles at 96%, 2P doubles at
  78% (5218 and 6383 ms per 300 VIs; 5578 and 7629 before the third undrawn frame below).
- Frames drawn for their new images alone (`GFX frames left undrawn ... with only the images`, docs/
  LOG.md): such a task was always drawn whole, late already, and the scheduler then gave up the time.
- A third undrawn frame in a row while the game is still a VI late after two: Ring Shot doubles 68%
  -> 78-81% of the game's speed with more frames at its pace (70% -> 82-85%); every one-PSP scene
  the same or better (doubles 5218 -> 5084 ms). Gates on the final build: psp-sim, mac-check,
  psp-mem, the vertex loop as 82702ad's, ad hoc exhibition, doubles, Bowser, Bowser doubles at the
  standard; Ring Shot singles and doubles below the one-PSP scene's standard by their content (same
  numbers with a perfect network); one PSP vanishing in a match, either way: lost notice, main menu.

## 2026-12-16: the freezes in doubles were the PSP's FPU traps

- The PSP test of f3e0df0: 2P Ring Shot doubles, both PSPs stopped and switched off in the same
  second, ~9 s into the fourth match, with the same RAM hash at the last window and nothing logged
  (no CRASH line, no watchdog line). The same game state on both: a cause in the game, not the radio.
  The freezes since the first builds were the same (a1fab7b Ring Shot, c71bcea cup doubles, c311852
  Bowser doubles, 82702ad Ring Shot doubles).
- The PSP starts every thread with the FPU's overflow, divide-by-zero and invalid-operation traps on
  (FCR31 0x00000E00, PPSSPP's thread reset has the same value); the N64's games run with the invalid
  one only (libultra: FS | EV). Mario Tennis divides floats by zero: func_seg86_800F02B4 (the players'
  update) slows an object down by friction and divides by sqrt(vx^2 + vz^2), which underflows to 0
  once the speed is ~1e-20 (the Mac: 1/0 at swings in Ring Shot, -7e-26/0 every frame for 2 s in the
  `quit` scene's second match). The N64 and the Mac go on with inf; the PSP stopped. Four players slow
  down more often than two: doubles.
- Now src/plat_psp.c fpu_no_traps() turns the traps off at the start of every thread of the port
  (mt_me.prx did it on the Media Engine already); boot logs `FPU: threads start with FCR31 ...`, and
  `THR FPE ... divide-by-zero` each time (20 lines at most) the game does what stopped the PSP before.
  64-bit divisions by zero (libultra's __ll_div etc.) get the N64's results too: the PSP's libgcc
  stops at a `break` there (none seen on the Mac). The Mac finds them: `make host-divchk` (FDIV0 lines,
  each place once) and MT_FPE=1 on any build (FPE lines). Neither misaligned accesses (a host built
  with -fsanitize=alignment) nor ASan/UBSan in 2P doubles with a lossy network found anything.
- The HOME exit's `audio task ... did not write ...` error (both PSPs, f3e0df0): the Media Engine had
  left its jobs; such a job is no longer checked or applied.
- Gates on this build: mac-check, psp-sim (every scene at the standard), psp-mem with the relocation
  pairs, the vertex loop as before (122 instructions), ad hoc exhibition, doubles, Bowser, Bowser
  doubles at the standard (one at a time: two heavy pairs at once on the Mac slowed both), Ring Shot
  singles and doubles below the one-PSP scene by their content as with f3e0df0 (the radio run as fast
  as the perfect network or faster); one PSP silent in a match, in Player Select and as the match
  loads, host or joiner: both show the lost notice and are in the main menu after OK.
- mt_me.prx: the firmware refuses a user-mode EBOOT both ways from inside the EBOOT
  (sceKernelLoadModuleByID 80020146, from memory 80020149), so the EBOOT writes it next to itself
  the first time and loads it from there: still one file to copy.

## The PSP test of 2d00cb9 (2026-12-16): the cause confirmed; the HOME exit hung

- Both PSPs boot with `FPU: threads start with FCR31 00000E00 (exception traps on: invalid
  divide-by-zero overflow)`, and both logged `THR FPE game T4 at VI 16802: divide-by-zero` (5 times
  to VI 16824) in the same game moment, then played on to VI 25322 with the same RAM hashes: before
  2d00cb9 both would have stopped there, as in every silent freeze.
- HOME -> quit left both on "Please wait..." until the battery came out; no line after the last
  window. 2d00cb9's skip of a job the Media Engine had left (apply_one) did not count it done, and
  the exit's last RAM hash (perf_final -> rdram_hash32 -> audio_sync) waited for it forever in the
  exit thread, at priority 0x11 (the power switch went unanswered too). The f3e0df0 exits worked
  because the job was applied (and logged an error). Fixed: such a job counts as done, and
  apply_upto leaves (with an error line) a job that a collect did not advance.
- The Mac did not see it: every run ended at a 300-VI report, all jobs collected. `MT_EXIT_HOME=1`
  ends a run as the PSP's exit (jobs left as they are), and mac-check now ends one at VI 2460 (between
  reports): 2d00cb9's code hung there, the fix ends in 8 s with no errors.

## The PSP test of cc58348 (2026-12-16): the release

- Two PSP-3000s, doubles, four sessions (two per PSP, `log.txt` and `log_prev.txt` of each): every
  session ends with "the player quit from the HOME menu" (the exit hang is gone), and both PSPs
  logged the same RAM hashes to the end (VI 15150/15152). The FPU fix held: the division by zero came
  20 times logged plus 331 suppressed on each PSP, and the game played on.
- A join closed while it was still joining logged `joining the ad hoc group (cancelled) failed`; the
  Join chosen 2.2 s later got that cancelled try's result ("the network did not start") and the next
  try joined. Known issue in 1.0 (choose Join again); a fix (a request counter in `plat_psp.c`) was
  written but left out, because only a PSP can run it.
- One PSP stalled ~950 ms on three Memory Stick reads (48 KB) mid-match; the other waited for it in
  lockstep, as designed. A one-off of the Memory Stick.
- The session's first window (VI 1967-2267) has one 1.5 s frame on both PSPs: the session start.

The released EBOOT (`make release`) writes no log; its RAM hash still runs during a session, as the
desync check. Two Mac instances of the no-log build kept identical game RAM at every in-session
check point.

## Not done

- 3 and 4 PSPs: the window already offers them ("Play with 2/3 other PSPs"; the host waits for 2 or 3
  joiners, and joiners send each other their inputs directly), but it was never tried with more than
  two PSPs.
