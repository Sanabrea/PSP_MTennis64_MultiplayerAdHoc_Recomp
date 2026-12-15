/* Ad hoc sessions (net.c): one player on each PSP, the host's game copied to the others at the
 * start, then every PSP runs the same game with everyone's controllers (input lockstep). */
#ifndef MT_NET_H
#define MT_NET_H
#include <stdint.h>

#define NET_MAX 4                        /* PSPs in a session (controllers 1-4) */

enum { NP_OFF, NP_WAIT, NP_CONNECT, NP_ACTIVE, NP_FAIL };

/* The ad hoc window (lobby.c, game thread) */
void net_host(int players);              /* wait for players-1 others */
void net_join(void);                     /* look for a host */
void net_prepare(void);                  /* the window opened: the network starts coming up */
void net_back(void);                     /* from hosting or joining back to the choice (the network stays up) */
void net_cancel(void);                   /* the window closed: no session, the network goes down */
int  net_phase(void);                    /* NP_*: what the window shows */
const char* net_fail_text(void);         /* NP_FAIL: why, one line in the window's font */
void net_fail_seen(void);                /* the window showed it: NP_OFF */
int  net_in_session(void);               /* a session runs: the menu's A goes to the game */
void net_menu_seen(void);                /* the main menu asks for input (lobby hook): a session that ended is over */

/* The game's side */
void session_vi(void);                   /* every VI, every game thread waiting (sched.c) */
int  net_pads(uint16_t* b, int8_t* x, int8_t* y);   /* os.c, at a poll: 1 = these are the controllers */
void net_ram_hash(uint32_t vi, uint32_t h);         /* perf.c: the RAM hash of a PERF window */
void net_bye(void);                      /* leaving the game: tell the others */

#endif
