# Ad hoc play (2 PSPs, one player on each)

Status (2026-12-14): the window and the session's start are done and checked on the Mac; the
connection between two instances (lockstep) and the PSP's ad hoc network are next. Nothing of this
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
4. When the two find each other (next step), the host's game is copied to the joiner (below) and both
   go on together into the game's own player select, controller 1 on the host's PSP and controller 2
   on the joiner's; from there it is the normal game.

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

## Next

1. Lockstep on the Mac: two `mt_host` processes over UDP on localhost standing in for the PSPs' ad hoc
   (PDP). Inputs keyed by VI with a delay of about 4 VIs, each packet carrying the oldest
   unacknowledged inputs as well as the newest (FrogGBA: WiFi loses bursts of 25-30 % for about 2 s),
   the host's state sent as block hashes plus the blocks that differ, a RAM hash compared every 30
   frames (DESYNC lines with the differing state), the joiner's EEPROM for the session only (never
   written to its eeprom.bin), A for controller 1 at the session's first frame so both enter the mode
   the host chose, NET log lines as planned in LOG.md.
2. The PSP: pspnet_adhoc PDP, network threads at priority 0x18 (above the game), the build id must
   match, bounded waits (the other PSP is gone after 4-6 s of silence), the Memory Stick written only
   from a low-priority thread, about 350 KB more for the network modules (psp-mem).
3. 3P/4P: the window already opens for them ("Play with 2/3 other PSPs"); the host would wait for 2 or
   3 joiners. Tested with 2 PSPs first.
