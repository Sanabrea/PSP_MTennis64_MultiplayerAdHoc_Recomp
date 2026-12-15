# Ad hoc play (2 PSPs, one player on each)

Status (2026-12-15): window, session start, lockstep and the PSP's ad hoc transport are written;
two instances on the Mac play a whole session (into a 2P match) with identical RAM. Nothing of this
has run on a PSP yet.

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
   go), and goes away when the input comes. After 10 s without a word (or at once if the other PSP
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
  a window, 2189 refused by the radio before the link died). The input delay now starts at 4 polls
  (133 ms) and adapts once a second: up one poll (to 6, 200 ms) when the other PSP waited 50 ms or
  more for this one's input in that second, down one (to 2, 67 ms) after 10 s with less than 20 ms
  a second (the faster PSP always waits a little for the slower one, and a longer delay does not
  change that: with 20 ms the Mac's host went to 5 polls while the joiner waited as much as before);
  a change fills or merges slots so no press is lost. The host presses A for the first 3 polls so
  both games enter the mode the host chose. A wait over 200 ms starts the real-time pacing again
  from there (no rush to catch up).
- Desync check: the RAM hash of every PERF window (300 VIs, the same VIs on both after the start)
  is compared; a difference is one `!E NET DESYNC at VI ...` line.
- The joiner plays the host's save (the EEPROM is part of the state) and never writes its own
  eeprom.bin for the rest of that run.
- Every packet is broadcast to the group, as MK64 Portable does on real PSPs; its header names the
  PSP it is for (FF:FF:FF:FF:FF:FF for everyone), and the others drop it.
- PSP: group "MTENNIS", PDP port 0x4D54, a thread brings the network up and down (seconds) while
  the window animates; joining the group is tried 3 times for 10 s (one try in the first test stayed
  out for 15 s, the next joined in 4 s). While up, the thread reads the group's state every 200 ms;
  out of the group for 1 s, it joins again with a new socket (the game shows "waiting" meanwhile).
  Network stack threads at 0x18 (above the game: FrogGBA); every step logs the free memory; every
  NET line ends with the group's state and the radio's send/receive errors. The watchdog does not
  count a wait for the other PSP as a frozen game.
- The network stack's CPU. The second PSP test (c6fa368) was still slow: round trips of 300-500 ms
  in matches (up to 1 s; about 100 in menus), waits of 2.5-3.4 s in every 8 s on both PSPs, input
  delay stuck at 6 polls, while the game itself took 33.4 ms a frame (99% CPU, no idle time). Some
  of the stack's helper threads are below the game's priority, so packets moved only while the
  game slept, mostly while it waited for the other PSP (FrogGBA Multiplayer WiFi: 220 ms against 53,
  fixed with a 100 us sleep every frame). Now net_yield sleeps 100 us at every VI of a session: at a
  poll right after the input goes out (then the packets are read again), at the VI between before
  they are read. The PSP log lists every thread and its priority once in the group, and moves the
  stack's ("SceNet...") at or below the game's to 0x18; NET lines say the sleeps' total ("network
  stack's time"). Mac: `MT_NET_STARVE=1` runs the UDP stack only while a game thread sleeps; paced
  like the PSP (MT_GFX_SLOW=psp) with a clean 10-20 ms radio, c6fa368 gave round trips of 200-275
  ms, delay 6, waits of 140-1160 ms every 5 s; with the sleeps 100-120 ms, delay 2-4, waits 0-130 ms
  (0 at most windows), RAM hashes identical.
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
  `MT_NET_BUILD=x` (another version), `MT_NET_STARVE=1` (the stack runs only while the game sleeps).

Checked on the Mac (two `mt_host`, different histories up to the window): a whole session into a 2P
match with every RAM hash and picture identical after the start; the same with 20 % loss and 20 ms
delay (start 0.7 s, inputs never lost) and paced at real time with 10 % loss and 15 ms delay (round
trip 50-60 ms, no waits); a different build (the joiner says so after 3 s, OK goes back). One PSP
silent (`MT_NET_VANISH`) in a match (VI 6000), in Player Select (4400) and 6 VIs after the match's
code loaded (5182): both say "Connection lost" and are in the main menu 7-11 VIs after OK.

## Next

1. Two PSPs: the network up, the start, a few points of a 2P match, the NET lines of both logs side
   by side (round trip, waits, no DESYNC), free memory with the network modules loaded.
2. 3P/4P: the window already opens for them ("Play with 2/3 other PSPs"); the host waits for 2 or
   3 joiners and joiners talk to each other directly for inputs. Not tested yet.
