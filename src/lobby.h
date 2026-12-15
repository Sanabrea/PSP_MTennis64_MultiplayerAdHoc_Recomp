/* The ad hoc window: "Host a game / Join a game / Cancel", opened by A on 2P, 3P or 4P in the main
 * menu, drawn with the game's own help box and font and played with its own menu sounds (lobby.c). */
#ifndef MT_LOBBY_H
#define MT_LOBBY_H
#include <stdint.h>
#include "rt.h"

/* Its display list lives past the game's RAM (rt.h: RDRAM_EXTRA), where the game never reads or
 * writes and the RAM hashes never look: 0x400000 is the TLB trash page, 0x402000 the cartridge handle. */
#define LOBBY_PHYS   (RDRAM_SIZE + 0x4000u)
#define LOBBY_BYTES  0x3000u

/* Controller 1 as the game should see it (os.c, every poll): nothing while the window is open, and
 * after it closes nothing until every button is let go (the B or A that closed it is not the menu's). */
uint16_t lobby_pad(uint16_t raw, int8_t* x, int8_t* y);
/* The window's display list for this graphics task (gfx.c runs it after the game's), 0 if closed. */
uint32_t lobby_dl(void);
int lobby_is_open(void);
void lobby_session_started(void);       /* net.c: the session runs, the window goes away */

/* A notice in the window's style (its box and font, kept from when the window opened: the menu's
 * art is not in RAM during a match) for net.c to put over the stopped game: title, one or two lines,
 * and "OK" (or NULL). dots >= 0: l1 ends with that many of "..." (it stays centered as with three).
 * Returns the height used (LOBBY_NOTICE_W wide, 0xAARRGGBB), 0 if the art was never seen. */
#define LOBBY_NOTICE_W 224
#define LOBBY_NOTICE_H 88
int lobby_notice(uint32_t* img, const char* title, const char* l1, const char* l2, const char* ok, int dots);

#endif
