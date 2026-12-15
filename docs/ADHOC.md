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
6. If the other PSP leaves or goes silent for 5 s during play, each PSP plays on alone with its own
   controller (the other side's player idles) until the main menu, where it is controller 1 again.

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
- The start: each side stops its game at its next VI where every game thread waits (snap.h), at
  least 8 VIs after "Connecting..." so the window shows it. The joiner sends its 1 KB block hashes
  (4112 blocks: the RAM, the TLB trash page, the cartridge handle); the host sends the blocks that
  differ, its runtime state (about 7 KB) and the roster. The joiner keeps them apart (blocks from
  the PSP's free memory, not the 1 MB heap), checks the runtime state before changing anything,
  copies, checks the whole RAM hash and says READY. A reliable channel carries this: sequence
  numbers, a window of 32, ACK with a mask of what came out of order, resent after 40 ms; 6 s
  without an answer fails the start and both PSPs go on as before ("Could not connect").
- Lockstep: at every poll (even VIs) each PSP reads its own pad for 2 polls later (4 VIs, 67 ms) and
  sends, every 2-4 VIs, all its inputs some other PSP has not confirmed (up to 64), the round-trip
  stamps and its last two RAM hashes. A poll is played when every controller's input for it is
  here, otherwise that VI waits (resending every 4 ms; 5 s of silence ends the session). The host
  presses A for the first 3 polls so both games enter the mode the host chose.
- Desync check: the RAM hash of every PERF window (300 VIs, the same VIs on both after the start)
  is compared; a difference is one `!E NET DESYNC at VI ...` line.
- The joiner plays the host's save (the EEPROM is part of the state) and never writes its own
  eeprom.bin for the rest of that run.
- PSP: group "MTENNIS", PDP port 0x4D54, a thread brings the network up and down (seconds) while
  the window animates; network stack threads at 0x18 (above the game: FrogGBA); every step logs the
  free memory. The watchdog does not count a wait for the other PSP as a frozen game.
- Mac: `MT_NET=0..3` (UDP on 127.0.0.1, port `MT_NET_PORT` 47100 + id), `MT_NET_LOSS=%`,
  `MT_NET_DELAY=ms`, `MT_NET_VANISH=vi`, `MT_NET_BUILD=x` (another version).

Checked on the Mac (two `mt_host`, different histories up to the window): a whole session into a 2P
match with every RAM hash and picture identical after the start; the same with 20 % loss and 20 ms
delay (start 0.7 s, inputs never lost) and paced at real time with 10 % loss and 15 ms delay (round
trip 50-60 ms, no waits); both silent at VI 6500 (each ends the session after 5 s and plays on); a
different build (the joiner says so after 3 s, OK goes back).

## Next

1. Two PSPs: the network up, the start, a few points of a 2P match, the NET lines of both logs side
   by side (round trip, waits, no DESYNC), free memory with the network modules loaded.
2. 3P/4P: the window already opens for them ("Play with 2/3 other PSPs"); the host waits for 2 or
   3 joiners and joiners talk to each other directly for inputs. Not tested yet.
3. A notice in the match when the other PSP leaves (today only the log says so).
