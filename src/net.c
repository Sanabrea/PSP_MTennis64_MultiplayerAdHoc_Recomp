/* Ad hoc sessions: one player on each PSP (docs/ADHOC.md).
 *
 * 1. Finding each other (the window: lobby.c). The network comes up when the window opens (joining
 *    the PSP's ad hoc group takes seconds). The host says HELLO to everyone every 12 VIs; a PSP that
 *    joins answers JOIN; the host gives it a controller (WELCOME) and, once everyone is there, tells
 *    them to start (WELCOME with start).
 * 2. The session's start. The host stops its game at its next VI where every game thread waits
 *    (snap.h) and sends its runtime state. The joiner keeps playing its own game until a VI where its
 *    threads are where the host's are (each PSP waits at its own points: the first PSP test found a
 *    thread waiting on another queue), stops there, sends the hashes of its RAM's 1 KB blocks, gets
 *    the blocks that differ, copies, checks the RAM's hash and says READY. Both go on from the host's
 *    VI. Messages of this part go through a reliable channel (sequence numbers, ACK with a mask of
 *    the ones received out of order, resent after 40 ms: WiFi loses bursts, FrogGBA).
 * 3. Input lockstep. At every poll (even VIs) each PSP reads its own controller for a poll some polls
 *    later (its input delay, which it raises when the other PSP had to wait for its input and lowers
 *    after 10 s without: the first PSP test had round trips of 100-160 ms, too many for 2 polls) and
 *    sends, once per poll, its inputs that some other PSP has not confirmed yet (all of them in each
 *    packet, so a lost packet costs nothing while the next one arrives). A poll is played when every
 *    PSP's input for it is here; otherwise the game waits at that VI, sending again every 16 ms (not
 *    every 4 ms: that flood grew with the waits in the first PSP test). After 1 s the picture shows
 *    "Waiting for the other PSP"; after 10 s of silence (or the other PSP's goodbye) "Connection lost"
 *    until OK, then this PSP plays on alone. The host presses A for the first polls, so both games
 *    enter the mode the host chose. Every PERF window (300 VIs) both PSPs hash their RAM and compare.
 *
 * Everything here runs on a game thread (the window's hook) or in session_vi, with every game
 * thread waiting: one at a time, never beside the game. The network itself is plat_net_*. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include "net.h"
#include "rt.h"
#include "log.h"
#include "plat.h"
#include "snap.h"
#include "gfx.h"
#include "lobby.h"

#define MAGIC    0x4D544148u             /* "MTAH" */
#define PROTO    3
#define PKT_MAX  1200
#define BLK      1024u
#define SYNC_BYTES (RDRAM_SIZE + 0x4000u) /* the game's RAM, the TLB trash page and the cartridge handle */
#define NBLK     (SYNC_BYTES / BLK)
#define D_MIN    3                       /* input delay, in polls (33 ms each): 2 waited ~0.9 s every 5 s on the Mac */
#define D_MAX    6                       /* 200 ms: more only adds latency (a slower PSP is not made faster by it) */
#define D_START  3                       /* (PSP-paced, 15-40 ms radio: the renderer's 40-55 ms bursts need the 3rd) */
#define RING     256                     /* polls of input kept per controller */
#define WIN      24                      /* reliable messages in flight per PSP (24 x 1.1 KB: inside the PSP's 32 KB buffer) */
#define MSG_MAX  1100
#define RT_CAP   (96u * 1024u)
#define HOST_A_POLLS 3                   /* the host's A that chose the mode, for both games */
#define RESEND_US    33000u              /* while waiting for an input: ours again once a poll, never more than in play
                                          * (MK64 Portable: 50 ms, "a flood only slows the peer down") */
#define NOTICE_US    1000000u            /* a wait this long shows "Waiting for the other PSP" */
#define LOST_US      20000000u           /* this long without a word: the session is over (room for two rejoins: plat_psp.c) */
#define START_SILENT_US 8000000u         /* the same while the game is copied */
#define MATCH_VIS    600u                /* the joiner looks this many VIs for a point matching the host's */

enum { P_HELLO = 1, P_JOIN, P_WELCOME, P_NOPE, P_DATA, P_ACK, P_INPUT, P_BYE };
enum { M_HASHES = 1, M_PLAN, M_BLOCK, M_RUNTIME, M_DONE, M_READY, M_FAIL, M_RTSIZE };

/* Every packet is broadcast, as MK64 Portable does on real PSPs; dst says whose it is (FF..FF: everyone). */
typedef struct { uint32_t magic; uint8_t type, proto, slot, players; uint32_t session, build; uint8_t dst[6], pad[2]; } Hdr;
typedef struct { uint16_t b; int8_t x, y; } Inp;
typedef struct {
    uint32_t have[NET_MAX];              /* polls below these are here, per controller */
    uint32_t waited_ms[NET_MAX];         /* how long the sender has waited for each controller's input, in all */
    uint32_t first;                      /* the sender's inputs carried, from this poll */
    uint16_t n; uint8_t delay, pad;
    uint32_t t_send, t_echo, t_held;     /* round trip: my time, yours echoed, how long you held it */
    uint32_t hvi[2], h[2];               /* the sender's last two RAM hashes (PERF windows) */
} InpHdr;

typedef struct { uint16_t len; uint8_t acked; uint8_t pad; uint32_t tries; uint64_t sent_us; uint8_t d[MSG_MAX]; } TxSlot;
typedef struct { uint16_t len; uint8_t have; uint8_t pad; uint8_t d[MSG_MAX]; } RxSlot;
typedef struct { uint32_t tx_next, tx_base, rx_next, srtt_us; TxSlot tx[WIN]; RxSlot rx[WIN]; } Rel;

typedef struct {
    int used;
    uint8_t mac[6];
    uint64_t heard_us;
    Rel* rel;                            /* host <-> joiner only */
    /* the host's part of the start, per joiner */
    uint32_t* jh; uint32_t jh_got;
    uint16_t* list; uint32_t n_list, list_pos, rt_pos;
    int started, size_sent, plan_sent, done_sent, ready;
    /* lockstep */
    uint32_t need[NET_MAX];
    uint32_t echo; uint64_t echo_at;
    uint32_t hvi[4], h[4]; int hn;
    uint32_t waited_for_me, waited_seen; /* its total wait for this PSP's input (ms), and at the last look */
    int delay;
} Peer;

static int phase = NP_OFF, role;         /* role: 0, 1 host, 2 joiner */
static int players, me, net_started, net_up, ended, bye_from;
enum { TM_OFF, TM_ASK, TM_MENU_TOLD, TM_MATCH_TOLD, TM_NEW_MENU };
static int to_menu, to_menu_tries;       /* back to the main menu after a lost session (to_menu_vi) */
static uint32_t to_menu_vi0, to_menu_t;
static uint32_t session, build, phase_vi, s_vi, p_first;
static uint8_t self_mac[6];
static char fail_text[48];
static Peer peers[NET_MAX];
static Inp in[NET_MAX][RING];
static uint32_t have[NET_MAX], poll_now, stats_vi;
static int poll_ready;
static uint32_t my_hvi[4], my_h[4]; static int my_hn, desynced;
static int dly, quiet; static uint16_t pend;
static uint64_t wait_acc_us[NET_MAX];
/* the start */
static uint32_t* myh;                    /* this PSP's block hashes */
static uint8_t* rt_buf; static uint32_t rt_n, rt_got, host_vi;
static uint32_t ram_hash, hashes_sent;
static uint8_t* stage; static uint16_t* stage_idx; static uint32_t stage_n, stage_cap;
static int rt_size_got, plan_got, done_got, start_failed;
static uint32_t match_vi0, match_tries;
static char start_why[300], match_why[200];
/* joining */
static int host_known, other_version; static uint32_t join_vi, wait_vi0;
/* stats (NET line every PERF window) */
static struct { uint32_t sent, recv, resent, send_err, waits, inputs, stack0; uint64_t wait_us, wait_max; uint32_t rtt_sum, rtt_n, rtt_min, rtt_max; } st;
volatile int g_net_waiting;              /* the PSP's watchdog: a wait for the network, not a frozen game */
/* the picture over a frozen game */
static uint32_t notice_img[LOBBY_NOTICE_W * LOBBY_NOTICE_H];
static int notice_on;

static uint32_t hash_words(const uint32_t* w, uint32_t n) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ w[i]) * 16777619u;
    return h;
}
static uint32_t build_hash(void) {
    uint32_t h = 2166136261u;
    const char* id = MT_BUILD_ID;
#ifdef MT_HOST
    if (getenv("MT_NET_BUILD")) id = getenv("MT_NET_BUILD");     /* test: another version */
#endif
    for (const char* s = id; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    return (h ^ RDRAM_SIZE) * 16777619u;
}
static uint64_t now_us(void) { return plat_time_us(); }
static const uint8_t bcast_mac[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static int mac_eq(const uint8_t* a, const uint8_t* b) { return !memcmp(a, b, 6); }

/* ---- notices over the frozen picture (the window's box and font: lobby.c) ---- */
static void notice_show(const char* title, const char* l1, const char* l2, const char* ok, int dots) {
    int h = lobby_notice(notice_img, title, l1, l2, ok, dots);
    if (!h) return;                                  /* the menu's art was never seen */
    gfx_notice(notice_img, LOBBY_NOTICE_W, h);
    notice_on = 1;
}
static void notice_off(void) { if (notice_on) { gfx_notice_off(); notice_on = 0; } }

/* The game stays stopped until A, B or START. */
static void notice_until_ok(const char* title, const char* l1, const char* l2) {
    g_net_waiting = 1;
    notice_show(title, l1, l2, "OK", -1);
    LOGI(LOG_NET, "on the screen until OK: %s. %s %s", title, l1, l2 ? l2 : "");
    int8_t x, y;
    uint16_t prev = (uint16_t)plat_pad(&x, &y);     /* a button held now does not count */
    uint64_t t0 = now_us();
    for (;;) {
        uint16_t b = (uint16_t)plat_pad(&x, &y);
        if (b & ~prev & 0xD000u) break;              /* A, B or START */
        prev = b;
#ifdef MT_HOST
        if (now_us() - t0 > 1500000) break;          /* Mac tests: OK by itself */
#else
        (void)t0;
#endif
        plat_sleep_us(16000);
    }
    notice_off();
    lobby_session_started();                         /* the game sees nothing until that button is let go */
    sched_repace();
    g_net_waiting = 0;
}

/* ---- packets ---- */
static void put_hdr(uint8_t* p, int type) {
    Hdr h = { MAGIC, (uint8_t)type, PROTO, (uint8_t)me, (uint8_t)players, session, build, { 0 }, { 0 } };
    memcpy(p, &h, sizeof h);
}
static int send_to(const uint8_t* mac, void* p, int n) {     /* mac NULL: everyone */
    memcpy((uint8_t*)p + offsetof(Hdr, dst), mac ? mac : bcast_mac, 6);
    st.sent++;
    if (plat_net_send(NULL, p, n) < 0) { st.send_err++; return -1; }
    return 0;
}
static void send_small(const uint8_t* mac, int type, const void* body, int n) {
    uint8_t p[64];
    put_hdr(p, type);
    if (n) memcpy(p + sizeof(Hdr), body, (size_t)n);
    send_to(mac, p, (int)sizeof(Hdr) + n);      /* (HELLO: mac NULL) */
}

/* ---- the reliable channel ---- */
/* Resent after 1.5 round trips (measured on this channel) + 10 ms, 40-400 ms: a fixed 40 ms resent
 * most messages twice when round trips were 50-190 ms (the Mac's jittered run: 454 of 731). */
static uint32_t rel_rto(const Rel* r) {
    uint32_t t = r->srtt_us ? r->srtt_us * 3 / 2 + 10000 : 100000;
    return t < 40000 ? 40000 : t > 400000 ? 400000 : t;
}
static int rel_room(Rel* r) { return r && r->tx_next - r->tx_base < WIN; }
static void send_data(Peer* p, uint32_t seq) {
    TxSlot* t = &p->rel->tx[seq % WIN];
    uint8_t pk[PKT_MAX];
    put_hdr(pk, P_DATA);
    memcpy(pk + sizeof(Hdr), &seq, 4);
    memcpy(pk + sizeof(Hdr) + 4, &t->len, 2);
    memcpy(pk + sizeof(Hdr) + 8, t->d, t->len);
    uint64_t now = now_us();
    /* refused by the radio (its queue full): again in 10 ms, not after a whole timeout */
    t->sent_us = send_to(p->mac, pk, (int)sizeof(Hdr) + 8 + t->len) < 0 ? now - (rel_rto(p->rel) - 10000) : now;
}
static void rel_put(Peer* p, const void* m, uint32_t len) {
    Rel* r = p->rel;
    TxSlot* t = &r->tx[r->tx_next % WIN];
    t->len = (uint16_t)len; t->acked = 0; t->tries = 0;
    memcpy(t->d, m, len);
    send_data(p, r->tx_next++);
}
static void rel_service(Peer* p) {
    Rel* r = p->rel;
    if (!r) return;
    uint64_t t = now_us();
    uint32_t rto = rel_rto(r);
    for (uint32_t s = r->tx_base; s != r->tx_next; s++) {
        TxSlot* x = &r->tx[s % WIN];
        if (x->acked || t - x->sent_us < rto) continue;
        x->tries++; st.resent++;
        send_data(p, s);
    }
}
static void send_ack(Peer* p) {
    Rel* r = p->rel;
    uint32_t b[2] = { r->rx_next, 0 };
    for (uint32_t i = 0; i < 31 && i + 1 < WIN; i++) if (r->rx[(r->rx_next + 1 + i) % WIN].have) b[1] |= 1u << i;
    send_small(p->mac, P_ACK, b, 8);
}
static void on_msg(Peer* p, int slot, const uint8_t* m, uint32_t len);
static void on_data(Peer* p, int slot, const uint8_t* d, int n) {
    Rel* r = p->rel;
    if (!r || n < 8) return;
    uint32_t seq; uint16_t len;
    memcpy(&seq, d, 4); memcpy(&len, d + 4, 2);
    if (len > MSG_MAX || 8 + len > n) return;
    if (seq - r->rx_next < WIN && !r->rx[seq % WIN].have) {
        r->rx[seq % WIN].have = 1; r->rx[seq % WIN].len = len;
        memcpy(r->rx[seq % WIN].d, d + 8, len);
    }
    while (r->rx[r->rx_next % WIN].have) {
        RxSlot* x = &r->rx[r->rx_next % WIN];
        x->have = 0; r->rx_next++;
        on_msg(p, slot, x->d, x->len);
        if (!p->rel) return;             /* the message ended this PSP's part */
    }
    send_ack(p);
}
static void on_ack(Peer* p, const uint8_t* d, int n) {
    Rel* r = p->rel;
    if (!r || n < 8) return;
    p->started = 1;                      /* it answers on the channel: it got the start */
    uint32_t next, mask;
    memcpy(&next, d, 4); memcpy(&mask, d + 4, 4);
    /* an older ACK that came late (WiFi and the Mac's jitter reorder): from before tx_base, so it
     * would read as "all of it" below. The Mac's first jittered run lost the start this way. */
    if (next - r->tx_base > r->tx_next - r->tx_base) return;
    uint64_t t = now_us();
    for (uint32_t s = r->tx_base; s != r->tx_next; s++) {
        TxSlot* x = &r->tx[s % WIN];
        int now_acked = s - r->tx_base < next - r->tx_base || (s - next - 1 < 31 && (mask >> (s - next - 1) & 1));
        if (!now_acked || x->acked) continue;
        x->acked = 1;
        if (!x->tries && t - x->sent_us < 2000000) {         /* sent once: its round trip is a sample */
            uint32_t rtt = (uint32_t)(t - x->sent_us);
            r->srtt_us = r->srtt_us ? (r->srtt_us * 7 + rtt) / 8 : rtt;
        }
    }
    while (r->tx_base != r->tx_next && r->tx[r->tx_base % WIN].acked) r->tx_base++;
}

/* ---- the session's state ---- */
static void free_start(void) {
    plat_free_tmp(myh); myh = NULL; plat_free_tmp(rt_buf); rt_buf = NULL; plat_free_tmp(stage); stage = NULL; plat_free_tmp(stage_idx); stage_idx = NULL;
    for (int s = 0; s < NET_MAX; s++) { plat_free_tmp(peers[s].jh); peers[s].jh = NULL; plat_free_tmp(peers[s].list); peers[s].list = NULL; }
}
static void reset_all(void) {
    free_start();
    for (int s = 0; s < NET_MAX; s++) { plat_free_tmp(peers[s].rel); memset(&peers[s], 0, sizeof(Peer)); }
    role = players = me = 0; host_known = other_version = 0; bye_from = 0;
    rt_size_got = plan_got = done_got = start_failed = 0; rt_n = rt_got = stage_n = stage_cap = hashes_sent = 0;
    match_vi0 = match_tries = 0;
    poll_ready = 0; desynced = 0; my_hn = 0;
}
static void net_down(void) { if (net_started) { plat_net_stop(); net_started = net_up = 0; } }
static void fail(const char* text, const char* log_why) {
    LOGW(LOG_NET, "no session: %s", log_why);
    for (int s = 0; s < NET_MAX; s++) if (peers[s].used && s != me) send_small(peers[s].mac, P_BYE, NULL, 0);
    reset_all();
    snprintf(fail_text, sizeof fail_text, "%s", text);
    phase = NP_FAIL;
    net_down();
}
static Peer* add_peer(int slot, const uint8_t* mac, int reliable) {
    Peer* p = &peers[slot];
    if (!p->used) {
        memset(p, 0, sizeof *p);
        p->used = 1;
        memcpy(p->mac, mac, 6);
        p->heard_us = now_us();
    }
    if (reliable && !p->rel) {
        p->rel = (Rel*)plat_alloc_tmp(sizeof(Rel), "ad hoc channel");
        if (!p->rel) { fail("Not enough memory", "no memory for the reliable channel"); return NULL; }
    }
    return p;
}

/* ---- the window's calls ---- */
void net_prepare(void) {                 /* the window opened: join the ad hoc group while the player chooses */
    if (net_started || phase == NP_ACTIVE) return;
    if (plat_net_start() == 0) net_started = 1;
}
static void start_net(void) {
    net_prepare();
    if (!net_started) { fail("Wireless play is not available", "the network could not start"); return; }
    build = build_hash();
    wait_vi0 = g_vi_count;
    phase = NP_WAIT;
}
void net_host(int n) {
    reset_all();
    role = 1; players = n < 2 ? 2 : n > NET_MAX ? NET_MAX : n; me = 0;
    start_net();
    session = (uint32_t)(now_us() * 2654435761u) | 1u;
    LOGI(LOG_NET, "hosting a %d-player game (build %s)", players, MT_BUILD_ID);
}
void net_join(void) {
    reset_all();
    role = 2; players = 0; me = 0;
    start_net();
    LOGI(LOG_NET, "looking for a host (build %s)", MT_BUILD_ID);
}
void net_back(void) {                    /* from Hosting / Joining back to the choice: the network stays up */
    if (phase == NP_ACTIVE) return;
    for (int s = 0; s < NET_MAX; s++) if (peers[s].used && s != me && net_up) send_small(peers[s].mac, P_BYE, NULL, 0);
    reset_all();
    phase = NP_OFF;
}
void net_cancel(void) {                  /* the window closed */
    if (phase == NP_ACTIVE) return;
    if (phase != NP_OFF || net_started) LOGI(LOG_NET, "window closed: no session");
    net_back();
    net_down();
}
int net_phase(void) { return phase; }
const char* net_fail_text(void) { return fail_text; }
void net_fail_seen(void) { if (phase == NP_FAIL) phase = NP_OFF; }
int net_in_session(void) { return phase == NP_ACTIVE; }
void net_menu_seen(void) {
    if (to_menu) {
        uint32_t t10 = (g_vi_count - to_menu_vi0) / 6;
        LOGI(LOG_NET, "main menu after %u.%u s", (unsigned)(t10 / 10), (unsigned)(t10 % 10));
        to_menu = TM_OFF;
    }
    if (ended) { ended = 0; me = 0; LOGI(LOG_NET, "main menu: this PSP is controller 1 again"); }
}

/* ---- packets in ---- */
static int slot_of(const uint8_t* mac) {
    for (int s = 0; s < NET_MAX; s++) if (peers[s].used && s != me && mac_eq(peers[s].mac, mac)) return s;
    return -1;
}
static void send_welcome(Peer* p, int slot) {
    uint8_t b[2] = { (uint8_t)slot, 0 };
    int joined = 0;
    for (int s = 1; s < NET_MAX; s++) joined += peers[s].used;
    b[1] = (uint8_t)(joined == players - 1);
    send_small(p->mac, P_WELCOME, b, 2);
}
static void on_input(Peer* p, int slot, const uint8_t* d, int n);
/* ---- back to the main menu (a session that cannot go on) ----
 * As MK64 Portable's end_session_to_menu, with the game's own ways out (found in the recompiled code):
 *   - a match (scene file 0x56 at 0x800E2000): its pause menu's Quit stores 1 at 0x80153434 (and the
 *     menu's start screen, 1 = the main menu, at 0x80065257); the match loop sees it at its next frame,
 *     returns 0, and the scene loop (0x800C8620) loads the menu;
 *   - the menus (file 0x47 at 0x800E8000): the menu scene loops until 0x8012C4FC is not 0; 2 makes it
 *     return 1, and the scene loop loads it again, at the screen 0x80065257 names.
 * Which scene is in memory: the first instruction of each (j 0x800E805C, j 0x800E2494). Each value is
 * written only while it is 0 (the game's own choice stays) and again if a scene's start clears it;
 * done when the main menu's input code runs (net_menu_seen). The players' buttons do not reach the
 * game meanwhile. */
#define SCENE_MENU_SIG   0x0803A017u     /* 0x800E8000: j 0x800E805C (file 0x47) */
#define SCENE_MATCH_SIG  0x08038925u     /* 0x800E2000: j 0x800E2494 (file 0x56) */
#define MENU_START_SCREEN 0x80065257u    /* byte: the screen the menu scene opens at (1: main menu) */
#define MENU_END         0x8012C4FCu     /* menu scene: 0 while it runs */
#define MATCH_END        0x80153434u     /* match scene: 0 while it runs, 1 Quit */
static int scene_now(void) {
    if (rd32(0x800E8000u) == SCENE_MENU_SIG) return 1;
    if (rd32(0x800E2000u) == SCENE_MATCH_SIG) return 2;
    return 0;
}
static void to_menu_start(void) {
    to_menu = TM_ASK; to_menu_tries = 1; to_menu_vi0 = to_menu_t = g_vi_count;
    LOGI(LOG_NET, "to the main menu (in the %s)", scene_now() == 1 ? "menus" : scene_now() == 2 ? "match" : "scene change");
}
static void to_menu_vi(void) {
    int sc = scene_now();
    uint32_t vi = g_vi_count;
    switch (to_menu) {
    case TM_ASK:
        if (sc == 1 && rd32(MENU_END) == 0) {
            wr8(MENU_START_SCREEN, 1); wr32(MENU_END, 2);
            to_menu = TM_MENU_TOLD; to_menu_t = vi;
            LOGI(LOG_NET, "to the main menu: the menu scene starts again (VI %u)", (unsigned)vi);
        } else if (sc == 2 && rd32(MATCH_END) == 0) {
            wr8(MENU_START_SCREEN, 1); wr32(MATCH_END, 1);
            to_menu = TM_MATCH_TOLD; to_menu_t = vi;
            LOGI(LOG_NET, "to the main menu: the match quits (VI %u)", (unsigned)vi);
        }
        break;
    case TM_MENU_TOLD:                   /* the menu's start clears it: a new menu scene */
        if (sc == 1 && rd32(MENU_END) == 0) { to_menu = TM_NEW_MENU; to_menu_t = vi; }
        break;
    case TM_MATCH_TOLD:
        if (sc == 2 && rd32(MATCH_END) == 0) { wr8(MENU_START_SCREEN, 1); wr32(MATCH_END, 1); }   /* the match was starting */
        if (sc == 1) { to_menu = TM_NEW_MENU; to_menu_t = vi; }
        break;
    case TM_NEW_MENU:                    /* its main screen shows within a second */
        if (vi - to_menu_t > 240) {
            if (++to_menu_tries > 4) { LOGW(LOG_NET, "to the main menu: not there after %d tries, left as it is", to_menu_tries - 1); to_menu = TM_OFF; break; }
            LOGW(LOG_NET, "to the main menu: another screen after 4 s, again (try %d)", to_menu_tries);
            to_menu = TM_ASK;
        }
        break;
    }
    if (to_menu != TM_OFF && to_menu != TM_NEW_MENU && vi - to_menu_t > 1800) {   /* 30 s with no scene change */
        LOGW(LOG_NET, "to the main menu: no way found in 30 s (state %d, scene %d), left as it is", to_menu, sc);
        to_menu = TM_OFF;
    }
}

/* The session ends: this PSP keeps its own controller, on its slot, until the main menu
 * (net_menu_seen). */
static void end_session(const char* why) {
    LOGW(LOG_NET, "session over at VI %u: %s (%s)", (unsigned)g_vi_count, why, plat_net_status());
    for (int s = 0; s < NET_MAX; s++) if (peers[s].used && s != me) send_small(peers[s].mac, P_BYE, NULL, 0);
    int keep = me;
    reset_all();
    me = keep;
    phase = NP_OFF; ended = 1; g_net_waiting = 0;
    net_down();
}
/* Lost for good: both PSPs say so, then go back to the main menu (MK64 Portable: HOST_GONE). */
static void session_lost(const char* why, const char* l1) {
    notice_off();
    end_session(why);
    notice_until_ok("Connection lost", l1, "Back to the main menu.");
    to_menu_start();
}
static void handle(const uint8_t* from, const uint8_t* pk, int n) {
    if (n < (int)sizeof(Hdr)) return;
    Hdr h; memcpy(&h, pk, sizeof h);
    if (h.magic != MAGIC || h.proto != PROTO) return;
    if (!mac_eq(h.dst, bcast_mac) && !mac_eq(h.dst, self_mac)) return;   /* another PSP's */
    const uint8_t* d = pk + sizeof(Hdr);
    int dn = n - (int)sizeof(Hdr);
    st.recv++;
    if (h.type == P_HELLO) {
        if (role != 2 || phase != NP_WAIT) return;
        if (h.build != build) { other_version = 1; return; }
        if (host_known || dn < 1 || d[0] >= h.players - 1) return;
        host_known = 1; session = h.session;
        add_peer(0, from, 1);
        join_vi = g_vi_count - 100;     /* JOIN at once */
        LOGI(LOG_NET, "host found: %02X:%02X:%02X:%02X:%02X:%02X, a %d-player game", from[0], from[1], from[2], from[3], from[4], from[5], h.players);
        return;
    }
    if (h.type == P_JOIN) {
        if (role != 1 || (phase != NP_WAIT && phase != NP_CONNECT) || h.session != session) return;
        if (h.build != build) { send_small(from, P_NOPE, "v", 1); return; }
        int s = slot_of(from);
        if (s < 0) {
            if (phase != NP_WAIT) return;
            for (s = 1; s < players && peers[s].used; s++) { }
            if (s >= players) return;
            if (!add_peer(s, from, 1)) return;
            LOGI(LOG_NET, "PSP %02X:%02X:%02X:%02X:%02X:%02X joined: controller %d", from[0], from[1], from[2], from[3], from[4], from[5], s + 1);
            int joined = 0;
            for (int k = 1; k < NET_MAX; k++) joined += peers[k].used;
            if (joined == players - 1) { phase = NP_CONNECT; phase_vi = g_vi_count; }
        }
        peers[s].heard_us = now_us();
        send_welcome(&peers[s], s);
        return;
    }
    if (h.session != session) return;
    if (h.type == P_NOPE) {
        if (role == 2 && phase == NP_WAIT) fail("The PSPs have different versions", "the host has another build");
        return;
    }
    if (h.type == P_WELCOME) {
        if (role != 2 || !host_known || !mac_eq(from, peers[0].mac) || dn < 2) return;
        peers[0].heard_us = now_us();
        if (phase == NP_WAIT && (me != d[0] || players != h.players)) {
            me = d[0]; players = h.players;
            LOGI(LOG_NET, "the host made this PSP controller %d of %d", me + 1, players);
        }
        if (d[1] && phase == NP_WAIT) { phase = NP_CONNECT; phase_vi = g_vi_count; }
        return;
    }
    int s = slot_of(from);
    if (s < 0) return;
    Peer* p = &peers[s];
    p->heard_us = now_us();
    switch (h.type) {
    case P_DATA: on_data(p, s, d, dn); break;
    case P_ACK: on_ack(p, d, dn); break;
    case P_INPUT: on_input(p, s, d, dn); break;
    case P_BYE:
        if (phase == NP_ACTIVE) {
            if (!bye_from) bye_from = s + 1;         /* handled after this pump: session_lost */
        } else if (role == 1 && (phase == NP_WAIT || phase == NP_CONNECT) && s > 0) {
            LOGI(LOG_NET, "controller %d's PSP cancelled: its place is free again", s + 1);   /* the host keeps waiting */
            plat_free_tmp(p->rel); memset(p, 0, sizeof(Peer));
            phase = NP_WAIT;
        } else if (phase != NP_OFF && phase != NP_FAIL) {
            fail("The other PSP left", "the other PSP left");
        }
        break;
    }
}
/* The PSP's network stack needs its own threads to run: the WLAN driver's (0x27) and the ad hoc
 * authentication's (0x30) are kernel threads below the game's usual priority, so plat_psp.c puts the
 * game's threads at 0x31 while the network is up. Before that (c6fa368, 193444c) a match kept the
 * CPU 99% busy and packets moved only while the game slept: round trips of 300-500 ms, waits of 1-4
 * s in every 6-9 s; 100 us sleeps at every VI (193444c) cost ~130 ms a window and did not help
 * enough. Host: MT_NET_STARVE=1 runs the UDP stack only while a game thread sleeps (that old state). */

static void pump(void) {
    if (!net_up) return;
    uint8_t buf[PKT_MAX + 64], from[6];
    for (int k = 0; k < 512; k++) {
        int n = plat_net_recv(from, buf, (int)sizeof buf);
        if (n <= 0) break;
        handle(from, buf, n);
    }
    for (int s = 0; s < NET_MAX; s++) if (peers[s].used && peers[s].rel) rel_service(&peers[s]);
}

/* ---- the start ---- */
static void block_hashes(uint32_t* out) {
    for (uint32_t b = 0; b < NBLK; b++) out[b] = hash_words((const uint32_t*)(g_rdram + b * BLK), BLK / 4);
}
static void start_fail(const char* why) {
    if (!start_failed) { start_failed = 1; snprintf(start_why, sizeof start_why, "%s", why); }
}
static void on_msg(Peer* p, int slot, const uint8_t* m, uint32_t len) {
    (void)slot;
    if (!len) return;
    switch (m[0]) {
    case M_RTSIZE: {                     /* joiner <- host: its game stopped; the runtime state follows */
        if (role != 2 || len < 12 || rt_size_got) return;
        memcpy(&rt_n, m + 4, 4); memcpy(&host_vi, m + 8, 4);
        if (rt_n > RT_CAP || !rt_n) { start_fail("bad runtime state size"); return; }
        rt_buf = (uint8_t*)plat_alloc_tmp(rt_n, "ad hoc state");
        if (!rt_buf) { start_fail("not enough memory for the host's state"); return; }
        rt_size_got = 1;
        LOGI(LOG_NET, "the host's game stopped at its VI %u; %u bytes of its runtime state follow", (unsigned)host_vi, (unsigned)rt_n);
        break;
    }
    case M_RUNTIME: {
        uint32_t off;
        if (role != 2 || !rt_size_got || len < 8) return;
        memcpy(&off, m + 4, 4);
        if (off + (len - 8) > rt_n) { start_fail("runtime state too long"); return; }
        memcpy(rt_buf + off, m + 8, len - 8);
        rt_got += len - 8;
        break;
    }
    case M_HASHES: {                     /* host <- joiner */
        uint32_t first, n16 = 0;
        if (role != 1 || len < 8) return;
        memcpy(&n16, m + 2, 2); memcpy(&first, m + 4, 4);
        if (!p->jh) p->jh = (uint32_t*)plat_alloc_tmp(NBLK * 4, "ad hoc hashes");
        if (!p->jh || first + n16 > NBLK || 8 + n16 * 4 > len) { start_fail("bad block hashes"); return; }
        memcpy(p->jh + first, m + 8, n16 * 4);
        p->jh_got += n16;
        p->started = 1;
        break;
    }
    case M_PLAN: {                       /* joiner <- host */
        if (role != 2 || len < 12) return;
        uint32_t nb; memcpy(&nb, m + 4, 4); memcpy(&ram_hash, m + 8, 4);
        if (nb > NBLK) { start_fail("bad plan"); return; }
        stage_cap = nb;
        stage = (uint8_t*)plat_alloc_tmp(nb ? nb * BLK : 1, "ad hoc RAM");
        stage_idx = (uint16_t*)plat_alloc_tmp(nb ? nb * 2 : 2, "ad hoc list");
        if (!stage || !stage_idx) { start_fail("not enough memory for the host's RAM"); return; }
        plan_got = 1;
        LOGI(LOG_NET, "the host sends %u KB of RAM that differ", (unsigned)nb);
        break;
    }
    case M_BLOCK: {
        uint16_t idx;
        if (role != 2 || !plan_got || len < 4 + BLK) return;
        memcpy(&idx, m + 2, 2);
        if (stage_n >= stage_cap || idx >= NBLK) { start_fail("more blocks than planned"); return; }
        stage_idx[stage_n] = idx;
        memcpy(stage + stage_n * BLK, m + 4, BLK);
        stage_n++;
        break;
    }
    case M_DONE: {
        if (role != 2 || len < 1 + NET_MAX * 6) return;
        for (int s = 1; s < NET_MAX; s++) {           /* the other joiners, for inputs */
            const uint8_t* mac = m + 1 + s * 6;
            if (s != me && s < players) add_peer(s, mac, 0);
        }
        done_got = 1;
        break;
    }
    case M_READY: if (role == 1) p->ready = 1; break;
    case M_FAIL: {
        char t[48] = { 0 };
        memcpy(t, m + 1, len - 1 < 47 ? len - 1 : 47);
        start_fail(t);
        break;
    }
    }
}

static void host_produce(Peer* p) {
    uint8_t m[MSG_MAX];
    while (rel_room(p->rel)) {
        if (!p->size_sent) {
            m[0] = M_RTSIZE; m[1] = m[2] = m[3] = 0; memcpy(m + 4, &rt_n, 4); memcpy(m + 8, &g_vi_count, 4);
            rel_put(p, m, 12);
            p->size_sent = 1;
            continue;
        }
        if (p->rt_pos < rt_n) {
            uint32_t k = rt_n - p->rt_pos > 1024 ? 1024 : rt_n - p->rt_pos;
            m[0] = M_RUNTIME; m[1] = m[2] = m[3] = 0; memcpy(m + 4, &p->rt_pos, 4);
            memcpy(m + 8, rt_buf + p->rt_pos, k);
            rel_put(p, m, 8 + k);
            p->rt_pos += k;
            continue;
        }
        if (!p->plan_sent) {
            if (p->jh_got < NBLK) return;                 /* its game has not stopped yet */
            p->list = (uint16_t*)plat_alloc_tmp(NBLK * 2, "ad hoc list");
            if (!p->list) { start_fail("not enough memory"); return; }
            p->n_list = 0;
            for (uint32_t b = 0; b < NBLK; b++) if (p->jh[b] != myh[b]) p->list[p->n_list++] = (uint16_t)b;
            m[0] = M_PLAN; m[1] = m[2] = m[3] = 0; memcpy(m + 4, &p->n_list, 4); memcpy(m + 8, &ram_hash, 4);
            rel_put(p, m, 12);
            p->plan_sent = 1;
            LOGI(LOG_NET, "controller %d's PSP stopped its game where this one did; it needs %u KB of this RAM (of %u)",
                 (int)(p - peers) + 1, (unsigned)p->n_list, (unsigned)NBLK);
            continue;
        }
        if (p->list_pos < p->n_list) {
            uint16_t idx = p->list[p->list_pos++];
            m[0] = M_BLOCK; m[1] = 0; memcpy(m + 2, &idx, 2);
            memcpy(m + 4, g_rdram + (uint32_t)idx * BLK, BLK);
            rel_put(p, m, 4 + BLK);
            continue;
        }
        if (!p->done_sent) {
            memset(m, 0, 1 + NET_MAX * 6);
            m[0] = M_DONE;
            for (int s = 0; s < NET_MAX; s++) memcpy(m + 1 + s * 6, s == 0 ? self_mac : peers[s].mac, 6);
            rel_put(p, m, 1 + NET_MAX * 6);
            p->done_sent = 1;
        }
        return;
    }
}
static void joiner_produce(void) {
    Peer* p = &peers[0];
    uint8_t m[MSG_MAX];
    while (hashes_sent < NBLK && rel_room(p->rel)) {
        uint32_t n = NBLK - hashes_sent > 256 ? 256 : NBLK - hashes_sent;
        uint16_t n16 = (uint16_t)n;
        m[0] = M_HASHES; m[1] = 0; memcpy(m + 2, &n16, 2); memcpy(m + 4, &hashes_sent, 4);
        memcpy(m + 8, myh + hashes_sent, n * 4);
        rel_put(p, m, 8 + n * 4);
        hashes_sent += n;
    }
}

static void activate(void) {
    s_vi = g_vi_count;
    p_first = s_vi / 2 + 1;              /* the first poll after this VI */
    poll_now = p_first - 1;
    dly = D_START; quiet = 0; pend = 0;
    memset(in, 0, sizeof in);
    memset(wait_acc_us, 0, sizeof wait_acc_us);
    for (int s = 0; s < NET_MAX; s++) {
        have[s] = p_first + D_START;     /* the first polls: nobody pressed anything, but the host's A */
        for (uint32_t q = p_first; q < p_first + D_START; q++) if (s == 0 && q < p_first + HOST_A_POLLS) in[s][q % RING].b = 0x8000;
    }
    for (int s = 0; s < NET_MAX; s++) { for (int k = 0; k < NET_MAX; k++) peers[s].need[k] = p_first + D_START; peers[s].delay = D_START; }
    memset(&st, 0, sizeof st);
    st.rtt_min = ~0u;
    st.stack0 = plat_net_stack_us();
    stats_vi = s_vi;
    phase = NP_ACTIVE; ended = 0; bye_from = 0;
    lobby_session_started();
    LOGI(LOG_NET, "session started at VI %u: %d PSPs, this one is controller %d; input delay %d polls (%d ms)",
         (unsigned)s_vi, players, me + 1, dly, dly * 100 / 3);
}

static void start_progress(uint64_t t0, uint64_t* last_log) {
    uint64_t t = now_us();
    if (t - *last_log < 1000000) return;
    *last_log = t;
    Peer* p = &peers[role == 1 ? 1 : 0];
    Rel* r = p->rel;
    LOGI(LOG_NET, "start, %u ms: packets sent %u (resent %u, refused by the radio %u), received %u; channel out %u-%u, in %u, round trip %u ms; blocks %u of %u, runtime %u of %u, plan %d, done %d (%s)",
         (unsigned)((t - t0) / 1000), (unsigned)st.sent, (unsigned)st.resent, (unsigned)st.send_err, (unsigned)st.recv,
         r ? (unsigned)r->tx_base : 0, r ? (unsigned)r->tx_next : 0, r ? (unsigned)r->rx_next : 0, r ? (unsigned)(r->srtt_us / 1000) : 0,
         role == 1 ? (unsigned)p->list_pos : (unsigned)stage_n, role == 1 ? (unsigned)p->n_list : (unsigned)stage_cap,
         role == 1 ? (unsigned)p->rt_pos : (unsigned)rt_got, (unsigned)rt_n, role == 1 ? p->plan_sent : plan_got, role == 1 ? p->done_sent : done_got,
         plat_net_status());
}

/* The host: every game thread waits at this VI. Stop here until every joiner has the game. */
static void host_freeze(void) {
    uint64_t t0 = now_us(), last_log = t0, last_welcome = 0;
    g_net_waiting = 1;
    memset(&st, 0, sizeof st);
    sched_sync_normalize();
    audio_session_reset();                       /* every audio task's writes in the RAM first */
    myh = (uint32_t*)plat_alloc_tmp(NBLK * 4, "ad hoc hashes");
    rt_buf = (uint8_t*)plat_alloc_tmp(RT_CAP, "ad hoc state");
    rt_n = myh && rt_buf ? snap_save_runtime(rt_buf, RT_CAP) : 0;
    if (!rt_n) { g_net_waiting = 0; fail("Not enough memory", "no memory for the session's start"); return; }
    block_hashes(myh);
    ram_hash = hash_words(myh, NBLK);
    LOGI(LOG_NET, "VI %u: game stopped for the session's start (%u bytes of runtime state)", (unsigned)g_vi_count, (unsigned)rt_n);
    for (;;) {
        pump();
        uint64_t t = now_us();
        if (start_failed) break;
        int all = 1;
        for (int s = 1; s < players; s++) {
            Peer* p = &peers[s];
            if (!p->used) { start_fail("a PSP left"); break; }
            if (!p->started && t - last_welcome > 100000) send_welcome(p, s);   /* until it answers on the channel */
            host_produce(p);
            if (!p->ready) all = 0;
            if (t - p->heard_us > START_SILENT_US) start_fail("no answer for 8 s");
        }
        if (t - last_welcome > 100000) last_welcome = t;
        if (all && !start_failed) break;
        start_progress(t0, &last_log);
        plat_sleep_us(200);
    }
    if (start_failed) {
        g_net_waiting = 0;
        char why[340]; snprintf(why, sizeof why, "the session's start failed: %s", start_why);
        fail("Could not connect", why);
        sched_repace();
        return;
    }
    uint32_t ms = (uint32_t)((now_us() - t0) / 1000), kb = peers[1].n_list;
    LOGI(LOG_NET, "session's start done in %u ms (%u KB of RAM sent, %u KB/s; packets sent %u, resent %u, refused by the radio %u; round trip %u ms)",
         (unsigned)ms, (unsigned)kb, (unsigned)(ms ? kb * 1000 / ms : 0), (unsigned)st.sent, (unsigned)st.resent, (unsigned)st.send_err,
         peers[1].rel ? (unsigned)(peers[1].rel->srtt_us / 1000) : 0);
    free_start();
    perf_session_start();
    sched_repace();
    g_net_waiting = 0;
    activate();
}

/* The joiner: its threads are where the host's were. Stop here, get the RAM that differs, load. */
static void joiner_freeze(void) {
    uint64_t t0 = now_us(), last_log = t0;
    g_net_waiting = 1;
    memset(&st, 0, sizeof st);
    sched_sync_normalize();
    audio_session_reset();
    myh = (uint32_t*)plat_alloc_tmp(NBLK * 4, "ad hoc hashes");
    if (!myh) { g_net_waiting = 0; fail("Not enough memory", "no memory for the block hashes"); return; }
    block_hashes(myh);
    LOGI(LOG_NET, "VI %u: game stopped for the session's start, where the host's did (%u VIs looked at)", (unsigned)g_vi_count, (unsigned)match_tries + 1);
    for (;;) {
        pump();
        uint64_t t = now_us();
        if (start_failed) break;
        Peer* p = &peers[0];
        if (!p->used) start_fail("the host left");
        else if (t - p->heard_us > START_SILENT_US) start_fail("no answer for 8 s");
        if (start_failed) break;
        joiner_produce();
        if (done_got && plan_got && stage_n == stage_cap) break;
        start_progress(t0, &last_log);
        plat_sleep_us(200);
    }
    char why[220];
    if (!start_failed && snap_load_runtime(rt_buf, rt_n, why, sizeof why) < 0) {   /* checks first: nothing changed if refused */
        char w2[280]; snprintf(w2, sizeof w2, "the host's state does not fit this game: %s", why);
        start_fail(w2);
    }
    if (start_failed) {
        if (peers[0].rel) {
            uint8_t m[48] = { M_FAIL };
            snprintf((char*)m + 1, 46, "%.45s", start_why);
            rel_put(&peers[0], m, 47);
            for (int k = 0; k < 50; k++) { pump(); plat_sleep_us(2000); }
        }
        g_net_waiting = 0;
        char w3[340]; snprintf(w3, sizeof w3, "the session's start failed: %s", start_why);
        fail("Could not connect", w3);
        sched_repace();
        return;
    }
    for (uint32_t k = 0; k < stage_n; k++) memcpy(g_rdram + (uint32_t)stage_idx[k] * BLK, stage + k * BLK, BLK);
    block_hashes(myh);
    if (hash_words(myh, NBLK) != ram_hash) rt_fatal("ad hoc: the RAM copied from the host does not match its hash");
    gfx_note_dma(0, RDRAM_SIZE);                     /* the renderer's copies: from the RAM again */
    os_eeprom_hold();                                /* the host's save: never written here */
    uint8_t m[1] = { M_READY };
    rel_put(&peers[0], m, 1);
    uint32_t ms = (uint32_t)((now_us() - t0) / 1000);
    LOGI(LOG_NET, "session's start done in %u ms (%u KB of RAM received, %u KB/s; packets sent %u, resent %u, refused by the radio %u)",
         (unsigned)ms, (unsigned)stage_n, (unsigned)(ms ? stage_n * 1000 / ms : 0), (unsigned)st.sent, (unsigned)st.resent, (unsigned)st.send_err);
    free_start();
    perf_session_start();
    sched_repace();
    g_net_waiting = 0;
    activate();
}

/* ---- lockstep ---- */
static void send_input(void) {
    uint8_t pk[PKT_MAX];
    InpHdr ih;
    memset(&ih, 0, sizeof ih);
    for (int s = 0; s < NET_MAX; s++) { ih.have[s] = have[s]; ih.waited_ms[s] = (uint32_t)(wait_acc_us[s] / 1000); }
    uint32_t first = have[me];
    for (int s = 0; s < players; s++) if (s != me && peers[s].used && peers[s].need[me] < first) first = peers[s].need[me];
    if (have[me] - first > 64) first = have[me] - 64;
    ih.first = first; ih.n = (uint16_t)(have[me] - first); ih.delay = (uint8_t)dly;
    ih.t_send = (uint32_t)now_us();
    for (int i = 0; i < 2 && i < my_hn; i++) { ih.hvi[i] = my_hvi[(my_hn - 1 - i) & 3]; ih.h[i] = my_h[(my_hn - 1 - i) & 3]; }
    put_hdr(pk, P_INPUT);
    for (int s = 0; s < players; s++) {
        if (s == me || !peers[s].used) continue;
        Peer* p = &peers[s];
        ih.t_echo = p->echo; ih.t_held = p->echo_at ? (uint32_t)(now_us() - p->echo_at) : 0;
        memcpy(pk + sizeof(Hdr), &ih, sizeof ih);
        for (uint32_t i = 0; i < ih.n; i++) memcpy(pk + sizeof(Hdr) + sizeof ih + i * 4, &in[me][(first + i) % RING], 4);
        send_to(p->mac, pk, (int)(sizeof(Hdr) + sizeof ih + ih.n * 4));
    }
}
static void check_hashes(Peer* p, int slot) {
    for (int i = 0; i < 4 && i < p->hn; i++)
        for (int j = 0; j < 4 && j < my_hn; j++)
            if (p->hvi[i] && p->hvi[i] == my_hvi[j] && p->h[i] != my_h[j] && !desynced) {
                desynced = 1;
                LOGE(LOG_NET, "DESYNC at VI %u: this PSP's RAM hash %08X, controller %d's %08X", (unsigned)my_hvi[j], (unsigned)my_h[j], slot + 1, (unsigned)p->h[i]);
            }
}
static void on_input(Peer* p, int slot, const uint8_t* d, int n) {
    if (phase != NP_ACTIVE || n < (int)sizeof(InpHdr)) return;
    InpHdr ih; memcpy(&ih, d, sizeof ih);
    if ((int)(sizeof ih + ih.n * 4u) > n) return;
    for (int s = 0; s < NET_MAX; s++) if (ih.have[s] - p->need[s] < 0x80000000u) p->need[s] = ih.have[s];
    if (ih.waited_ms[me] - p->waited_for_me < 0x80000000u) p->waited_for_me = ih.waited_ms[me];
    p->delay = ih.delay;
    for (uint32_t i = 0; i < ih.n; i++) {
        uint32_t q = ih.first + i;
        if (q != have[slot]) continue;
        if (q >= poll_now + RING - 8) break;                     /* never past what the ring holds */
        memcpy(&in[slot][q % RING], d + sizeof ih + i * 4, 4);
        have[slot] = q + 1;
        st.inputs++;
    }
    p->echo = ih.t_send; p->echo_at = now_us();
    if (ih.t_echo) {
        uint32_t rtt = (uint32_t)now_us() - ih.t_echo - ih.t_held;
        if (rtt < 5000000) {
            st.rtt_sum += rtt; st.rtt_n++;
            if (rtt < st.rtt_min) st.rtt_min = rtt;
            if (rtt > st.rtt_max) st.rtt_max = rtt;
        }
    }
    for (int i = 1; i >= 0; i--) {
        if (!ih.hvi[i]) continue;
        int k; for (k = 0; k < 4 && k < p->hn; k++) if (p->hvi[k] == ih.hvi[i]) break;
        if (k < 4 && k < p->hn) continue;
        p->hvi[p->hn & 3] = ih.hvi[i]; p->h[p->hn & 3] = ih.h[i]; p->hn++;
        if (p->hn > 4) p->hn = 4 + (p->hn & 3);
    }
    check_hashes(p, slot);
}
void net_ram_hash(uint32_t vi, uint32_t h) {
    if (phase != NP_ACTIVE) return;
    my_hvi[my_hn & 3] = vi; my_h[my_hn & 3] = h; my_hn++;
    if (my_hn > 4) my_hn = 4 + (my_hn & 3);
    for (int s = 0; s < players; s++) if (s != me && peers[s].used) check_hashes(&peers[s], s);
}

static void stats_line(void) {
    int od = 0;
    for (int s = 0; s < players; s++) if (s != me && peers[s].used) od = peers[s].delay;
    LOGI(LOG_NET, "VI %u: round trip %u ms (min %u, max %u), input delay %d polls (the other PSP's %d), packets sent %u (refused by the radio %u), received %u, inputs in %u, waits %u (%u ms, longest %u ms), network threads' CPU %u ms; %s",
         (unsigned)g_vi_count, st.rtt_n ? (unsigned)(st.rtt_sum / st.rtt_n / 1000) : 0, st.rtt_n ? (unsigned)(st.rtt_min / 1000) : 0,
         (unsigned)(st.rtt_max / 1000), dly, od, (unsigned)st.sent, (unsigned)st.send_err, (unsigned)st.recv, (unsigned)st.inputs,
         (unsigned)st.waits, (unsigned)(st.wait_us / 1000), (unsigned)(st.wait_max / 1000), (unsigned)((plat_net_stack_us() - st.stack0) / 1000),
         plat_net_status());
    memset(&st, 0, sizeof st);
    st.rtt_min = ~0u;
    st.stack0 = plat_net_stack_us();
}

/* Once a second: the other PSPs' waits for this one's input set its input delay: up one poll on 20 ms
 * or more in a second, down one after 10 s with less than 5 ms a second (never under D_MIN). Since a
 * PSP that waited no longer catches up the lost time (lockstep), the waits left are the radio's and
 * the renderer's bursts, which a longer delay does cover. */
static void adapt_delay(void) {
#ifdef MT_HOST
    static int fixed = -1;               /* host MT_NET_FIXED_DELAY=n: the delay goes to n polls and stays (experiments) */
    if (fixed < 0) { const char* e = getenv("MT_NET_FIXED_DELAY"); fixed = e ? atoi(e) : 0; }
    if (fixed) { if (dly > fixed) dly--; else if (dly < fixed) dly++; return; }
#endif
    uint32_t w = 0;
    for (int s = 0; s < players; s++) {
        if (s == me || !peers[s].used) continue;
        w += peers[s].waited_for_me - peers[s].waited_seen;
        peers[s].waited_seen = peers[s].waited_for_me;
    }
    if (w >= 20 && dly < D_MAX) {
        dly++; quiet = 0;
        LOGI(LOG_NET, "input delay up to %d polls (%d ms): the other PSP waited %u ms for this one's input in the last second", dly, dly * 100 / 3, (unsigned)w);
    } else if (w < 5) {
        if (++quiet >= 10 && dly > D_MIN) {
            dly--; quiet = 0;
            LOGI(LOG_NET, "input delay down to %d polls (%d ms): 10 s with the other PSP waiting less than 5 ms a second", dly, dly * 100 / 3);
        }
    } else quiet = 0;
}

static void lockstep(void) {
    uint32_t vi = g_vi_count;
    poll_ready = 0;
    if (vi & 1) return;                  /* one packet per poll */
    uint32_t P = vi / 2;
    poll_now = P;
    if (P >= p_first) {
        int8_t x = 0, y = 0;
        uint16_t b = (uint16_t)plat_pad(&x, &y);
        b = lobby_pad(b, &x, &y);
        uint32_t target = P + (uint32_t)dly;
        if (have[me] > target) pend |= b;    /* the delay just went down: this poll's slot was filled before */
        else {
            while (have[me] <= target) {     /* the delay went up: the slots between get this input too */
                uint32_t q = have[me];
                Inp v = { (uint16_t)(b | pend | (me == 0 && q < p_first + HOST_A_POLLS ? 0x8000 : 0)), x, y };
                in[me][q % RING] = v;
                have[me] = q + 1;
                pend = 0;
            }
        }
    }
    send_input();
    uint64_t t0 = 0, last = 0, tprev = 0;
    int dots = -1;
    for (;;) {
        int missing = -1;
        for (int s = 0; s < players; s++) if (have[s] <= P) { missing = s; break; }
        if (missing < 0) break;
        uint64_t t = now_us();
        if (!t0) { t0 = last = tprev = t; g_net_waiting = 1; st.waits++; }
        wait_acc_us[missing] += t - tprev;
        tprev = t;
        if (t - t0 >= NOTICE_US) {
            int d = (int)((t - t0) / 300000) & 3;
            if (d != dots) {
                char l1[32]; snprintf(l1, sizeof l1, "Waiting for player %d", missing + 1);
                dots = d; notice_show("Connection interrupted", l1, NULL, NULL, d);
            }
        }
        if (t - peers[missing].heard_us > LOST_US) {
            char w[80], l1[32]; snprintf(w, sizeof w, "controller %d's PSP has not answered for %u s", missing + 1, LOST_US / 1000000);
            snprintf(l1, sizeof l1, "Player %d is not answering.", missing + 1);
            session_lost(w, l1);
            return;
        }
        if (t - last >= RESEND_US) { send_input(); last = t; }
        plat_sleep_us(500);
        pump();
        if (bye_from) {
            char w[60], l1[32]; snprintf(w, sizeof w, "controller %d's PSP left", bye_from);
            snprintf(l1, sizeof l1, "Player %d left the game.", bye_from);
            session_lost(w, l1);
            return;
        }
    }
    if (t0) {
        uint64_t w = now_us() - t0;
        st.wait_us += w; if (w > st.wait_max) st.wait_max = w;
        if (notice_on) { notice_off(); LOGI(LOG_NET, "the other PSP answered again after %u ms", (unsigned)(w / 1000)); }
        g_net_waiting = 0;
        /* Real time starts again here after any wait, as MK64 Portable does: the PSP that waited does
         * not catch up the time it lost (it would leave frames undrawn to rush ahead, then wait
         * again: Mac, PSP-paced with a 15-40 ms radio, the joiner waited 659 ms and showed 65 frames
         * of 83 every 5 s with this only for waits over 200 ms). The session runs at the slower
         * PSP's speed; that one hardly waits, so it keeps its own pacing. */
        if (w >= 1000) sched_repace();
    }
    poll_ready = 1;
    if ((P - p_first) % 30 == 29) adapt_delay();
    if (vi - stats_vi >= 300) { stats_vi = vi; stats_line(); }
}

int net_pads(uint16_t* b, int8_t* x, int8_t* y) {
    if (phase == NP_ACTIVE) {
        for (int s = 0; s < NET_MAX; s++) {     /* the session's VI itself (no poll agreed yet): nobody presses */
            Inp v = poll_ready && s < players ? in[s][poll_now % RING] : (Inp){ 0, 0, 0 };
            b[s] = v.b; x[s] = v.x; y[s] = v.y;
        }
        return 1;
    }
    if (to_menu) {                       /* on the way to the main menu: nobody presses */
        for (int s = 0; s < NET_MAX; s++) { b[s] = 0; x[s] = y[s] = 0; }
        return 1;
    }
    if (ended) {                         /* after a session: this PSP keeps its controller until the main menu */
        int8_t lx = 0, ly = 0;
        uint16_t lb = lobby_pad((uint16_t)plat_pad(&lx, &ly), &lx, &ly);
        for (int s = 0; s < NET_MAX; s++) { b[s] = 0; x[s] = y[s] = 0; }
        b[me] = lb; x[me] = lx; y[me] = ly;
        return 1;
    }
    return 0;
}

void net_bye(void) {
    if (!net_up) return;
    for (int k = 0; k < 3; k++)
        for (int s = 0; s < NET_MAX; s++) if (peers[s].used && s != me) send_small(peers[s].mac, P_BYE, NULL, 0);
}

/* ---- every VI ---- */
void session_vi(void) {
#ifdef MT_HOST
    snap_file_test_vi();
#endif
    if (to_menu) to_menu_vi();
    plat_net_seek(phase == NP_WAIT && role == 2 && !host_known);
    if (phase == NP_OFF || phase == NP_FAIL) return;
    if (!net_up) {
        int r = plat_net_ready(self_mac);
        if (r == -2) { fail("Turn on the wireless switch", "the wireless switch is off"); return; }
        if (r < 0) { fail("Wireless play is not available", "the network did not start"); return; }
        if (r == 0) return;
        net_up = 1;
        LOGI(LOG_NET, "network up: this PSP is %02X:%02X:%02X:%02X:%02X:%02X", self_mac[0], self_mac[1], self_mac[2], self_mac[3], self_mac[4], self_mac[5]);
    }
    if (phase == NP_ACTIVE) {
        pump();
        if (bye_from) {
            char w[60], l1[32]; snprintf(w, sizeof w, "controller %d's PSP left", bye_from);
            snprintf(l1, sizeof l1, "Player %d left the game.", bye_from);
            session_lost(w, l1);
            return;
        }
        lockstep();
        return;
    }
    pump();
    if (phase != NP_WAIT && phase != NP_CONNECT) return;
    uint32_t vi = g_vi_count;
    if (role == 1 && phase == NP_WAIT && vi % 12 == 0) {
        int joined = 0;
        for (int s = 1; s < NET_MAX; s++) joined += peers[s].used;
        uint8_t j = (uint8_t)joined;
        send_small(NULL, P_HELLO, &j, 1);
    }
    uint64_t t = now_us();
    if (role == 2) {                     /* JOIN until the game stops: the host answers WELCOME (both know the other is there) */
        if (host_known && vi - join_vi >= 12) { send_small(peers[0].mac, P_JOIN, NULL, 0); join_vi = vi; }
        if (host_known && t - peers[0].heard_us > 4000000) {
            if (phase == NP_CONNECT) { fail("Could not connect", "the host stopped answering before the start"); return; }
            LOGW(LOG_NET, "the host stopped answering: looking again");
            plat_free_tmp(peers[0].rel); memset(&peers[0], 0, sizeof(Peer)); host_known = 0; me = 0;
        }
        if (!host_known && other_version && vi - wait_vi0 > 180) { fail("The PSPs have different versions", "only hosts of another build answered"); return; }
        /* the host's game has stopped and its state is here: go on until this game is where the host's was */
        if (phase == NP_CONNECT && rt_size_got && rt_got == rt_n && sched_sync_ready()) {
            if (!match_vi0) match_vi0 = vi;
            if (snap_check_runtime(rt_buf, rt_n, match_why, sizeof match_why) == 0) { joiner_freeze(); return; }
            if (!match_tries++) LOGI(LOG_NET, "VI %u: this game is not where the host's stopped yet (%s); going on", (unsigned)vi, match_why);
            if (vi - match_vi0 > MATCH_VIS) {
                char w[300]; snprintf(w, sizeof w, "this game never got where the host's stopped (%u VIs): %s", (unsigned)MATCH_VIS, match_why);
                fail("Could not connect", w);
            }
        }
        if (phase == NP_CONNECT && start_failed) { char w[340]; snprintf(w, sizeof w, "the session's start failed: %s", start_why); fail("Could not connect", w); }
    } else {
        for (int k = 1; k < NET_MAX; k++) {
            if (!peers[k].used || t - peers[k].heard_us <= 4000000) continue;
            LOGW(LOG_NET, "controller %d's PSP stopped answering: its place is free again", k + 1);
            plat_free_tmp(peers[k].rel); memset(&peers[k], 0, sizeof(Peer));
            phase = NP_WAIT;
        }
        /* stop the game a few VIs after "Connecting..." so the window shows it, at a VI where every thread waits */
        if (phase == NP_CONNECT && vi - phase_vi >= 8 && sched_sync_ready()) host_freeze();
    }
}
