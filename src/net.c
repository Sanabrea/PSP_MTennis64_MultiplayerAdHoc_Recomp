/* Ad hoc sessions: one player on each PSP (docs/ADHOC.md).
 *
 * 1. Finding each other (the window: lobby.c). The host says HELLO to everyone every 200 ms; a PSP
 *    that joins answers JOIN; the host gives it a controller (WELCOME) and, once everyone is there,
 *    tells them to start (WELCOME with start).
 * 2. The session's start. Each PSP stops its game at its next VI where every game thread waits
 *    (snap.h), the joiner sends the hashes of its RAM's 1 KB blocks, the host sends the blocks that
 *    differ (about 300 KB from the main menu) and its runtime state; the joiner checks it all
 *    before changing anything, copies it, checks the RAM's hash and says READY. Both go on from the
 *    host's VI. Messages of this part go through a reliable channel (sequence numbers, ACK with a
 *    mask of the ones received out of order, resent after 40 ms: WiFi loses bursts, FrogGBA).
 * 3. Input lockstep. At every poll (even VIs) each PSP reads its own controller for the poll DELAY
 *    later and sends its inputs that some other PSP has not confirmed yet (each packet carries all
 *    of them, so a lost packet costs nothing while the next one arrives). A poll is played when
 *    every PSP's input for it is here; otherwise the game waits at that VI (bounded: 5 s of silence
 *    and the other PSP is gone). The host presses A for the first polls, so both games enter the
 *    mode the host chose. Every PERF window (300 VIs) both PSPs hash their RAM and compare.
 *
 * Everything here runs on a game thread (the window's hook) or in session_vi, with every game
 * thread waiting: one at a time, never beside the game. The network itself is plat_net_*. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "net.h"
#include "rt.h"
#include "log.h"
#include "plat.h"
#include "snap.h"
#include "gfx.h"
#include "lobby.h"

#define MAGIC    0x4D544148u             /* "MTAH" */
#define PROTO    1
#define PKT_MAX  1200
#define BLK      1024u
#define SYNC_BYTES (RDRAM_SIZE + 0x4000u) /* the game's RAM, the TLB trash page and the cartridge handle */
#define NBLK     (SYNC_BYTES / BLK)
#define DELAY    2                       /* polls (4 VIs, 67 ms) from pressing to the game seeing it (MK64 Portable) */
#define RING     256                     /* polls of input kept per controller */
#define WIN      32                      /* reliable messages in flight per PSP */
#define MSG_MAX  1100
#define RT_CAP   (96u * 1024u)
#define HOST_A_POLLS 3                   /* the host's A that chose the mode, for both games */

enum { P_HELLO = 1, P_JOIN, P_WELCOME, P_NOPE, P_DATA, P_ACK, P_INPUT, P_BYE };
enum { M_HASHES = 1, M_PLAN, M_BLOCK, M_RUNTIME, M_DONE, M_READY, M_FAIL };

typedef struct { uint32_t magic; uint8_t type, proto, slot, players; uint32_t session, build; } Hdr;
typedef struct { uint16_t b; int8_t x, y; } Inp;
typedef struct {
    uint32_t have[NET_MAX];              /* polls below these are here, per controller */
    uint32_t first;                      /* the sender's inputs carried, from this poll */
    uint16_t n, vi16;
    uint32_t t_send, t_echo, t_held;     /* round trip: my time, yours echoed, how long you held it */
    uint32_t hvi[2], h[2];               /* the sender's last two RAM hashes (PERF windows) */
} InpHdr;

typedef struct { uint16_t len; uint8_t acked; uint8_t pad; uint32_t tries; uint64_t sent_us; uint8_t d[MSG_MAX]; } TxSlot;
typedef struct { uint16_t len; uint8_t have; uint8_t pad; uint8_t d[MSG_MAX]; } RxSlot;
typedef struct { uint32_t tx_next, tx_base, rx_next; TxSlot tx[WIN]; RxSlot rx[WIN]; } Rel;

typedef struct {
    int used;
    uint8_t mac[6];
    uint64_t heard_us;
    Rel* rel;                            /* host <-> joiner only */
    /* the host's part of the start, per joiner */
    uint32_t* jh; uint32_t jh_got;
    uint16_t* list; uint32_t n_list, list_pos, rt_pos;
    int started, plan_sent, done_sent, ready;
    /* lockstep */
    uint32_t need[NET_MAX];
    uint32_t echo; uint64_t echo_at;
    uint32_t hvi[4], h[4]; int hn;
} Peer;

static int phase = NP_OFF, role;         /* role: 0, 1 host, 2 joiner */
static int players, me, net_up, ended;
static uint32_t session, build, phase_vi, s_vi, p_first;
static uint8_t self_mac[6];
static char fail_text[48];
static Peer peers[NET_MAX];
static Inp in[NET_MAX][RING];
static uint32_t have[NET_MAX], poll_now, stats_vi;
static int poll_ready;
static uint32_t my_hvi[4], my_h[4]; static int my_hn, desynced;
/* the start */
static uint32_t* myh;                    /* this PSP's block hashes */
static uint8_t* rt_buf; static uint32_t rt_n, rt_got;
static uint32_t ram_hash, hashes_sent;
static uint8_t* stage; static uint16_t* stage_idx; static uint32_t stage_n, stage_cap;
static int plan_got, done_got, start_failed;
static char start_why[120];
/* joining */
static int host_known, other_version; static uint32_t join_vi, wait_vi0;
/* stats (NET line every PERF window) */
static struct { uint32_t sent, recv, resent, waits, inputs; uint64_t wait_us, wait_max; uint32_t rtt_sum, rtt_n, rtt_min, rtt_max; } st;
volatile int g_net_waiting;              /* the PSP's watchdog: a wait for the network, not a frozen game */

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
static int mac_eq(const uint8_t* a, const uint8_t* b) { return !memcmp(a, b, 6); }

/* ---- packets ---- */
static void put_hdr(uint8_t* p, int type) {
    Hdr h = { MAGIC, (uint8_t)type, PROTO, (uint8_t)me, (uint8_t)players, session, build };
    memcpy(p, &h, sizeof h);
}
static void send_to(const uint8_t* mac, const void* p, int n) { plat_net_send(mac, p, n); st.sent++; }
static void send_small(const uint8_t* mac, int type, const void* body, int n) {
    uint8_t p[64];
    put_hdr(p, type);
    if (n) memcpy(p + sizeof(Hdr), body, (size_t)n);
    send_to(mac, p, (int)sizeof(Hdr) + n);
}

/* ---- the reliable channel ---- */
static int rel_room(Rel* r) { return r && r->tx_next - r->tx_base < WIN; }
static void send_data(Peer* p, uint32_t seq) {
    TxSlot* t = &p->rel->tx[seq % WIN];
    uint8_t pk[PKT_MAX];
    put_hdr(pk, P_DATA);
    memcpy(pk + sizeof(Hdr), &seq, 4);
    memcpy(pk + sizeof(Hdr) + 4, &t->len, 2);
    memcpy(pk + sizeof(Hdr) + 8, t->d, t->len);
    send_to(p->mac, pk, (int)sizeof(Hdr) + 8 + t->len);
    t->sent_us = now_us();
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
    for (uint32_t s = r->tx_base; s != r->tx_next; s++) {
        TxSlot* x = &r->tx[s % WIN];
        if (x->acked || t - x->sent_us < 40000) continue;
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
    uint32_t next, mask;
    memcpy(&next, d, 4); memcpy(&mask, d + 4, 4);
    for (uint32_t s = r->tx_base; s != r->tx_next; s++) {
        if (s - r->tx_base < next - r->tx_base) r->tx[s % WIN].acked = 1;
        else if (s - next - 1 < 31 && (mask >> (s - next - 1) & 1)) r->tx[s % WIN].acked = 1;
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
    role = players = me = 0; host_known = other_version = 0;
    plan_got = done_got = start_failed = 0; rt_n = rt_got = stage_n = stage_cap = hashes_sent = 0;
    poll_ready = 0; desynced = 0; my_hn = 0;
}
static void fail(const char* text, const char* log_why) {
    LOGW(LOG_NET, "no session: %s", log_why);
    for (int s = 0; s < NET_MAX; s++) if (peers[s].used && s != me) send_small(peers[s].mac, P_BYE, NULL, 0);
    reset_all();
    snprintf(fail_text, sizeof fail_text, "%s", text);
    phase = NP_FAIL;
    plat_net_stop(); net_up = 0;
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
static void start_net(void) {
    if (!net_up && plat_net_start() < 0) { fail("Wireless play is not available", "the network could not start"); return; }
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
void net_cancel(void) {
    if (phase == NP_ACTIVE) return;
    if (phase != NP_OFF) LOGI(LOG_NET, "window closed: no session");
    for (int s = 0; s < NET_MAX; s++) if (peers[s].used && s != me && net_up) send_small(peers[s].mac, P_BYE, NULL, 0);
    reset_all();
    phase = NP_OFF;
    if (net_up) { plat_net_stop(); net_up = 0; }
}
int net_phase(void) { return phase; }
const char* net_fail_text(void) { return fail_text; }
void net_fail_seen(void) { if (phase == NP_FAIL) phase = NP_OFF; }
int net_in_session(void) { return phase == NP_ACTIVE; }
void net_menu_seen(void) {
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
/* The session ends (a PSP left or stopped answering): this PSP plays on with its own controller,
 * the others idle, until the main menu (net_menu_seen). */
static void end_session(const char* why) {
    LOGW(LOG_NET, "session over at VI %u: %s", (unsigned)g_vi_count, why);
    for (int s = 0; s < NET_MAX; s++) if (peers[s].used && s != me) send_small(peers[s].mac, P_BYE, NULL, 0);
    int keep = me;
    reset_all();
    me = keep;
    phase = NP_OFF; ended = 1; g_net_waiting = 0;
    plat_net_stop(); net_up = 0;
}
static void handle(const uint8_t* from, const uint8_t* pk, int n) {
    if (n < (int)sizeof(Hdr)) return;
    Hdr h; memcpy(&h, pk, sizeof h);
    if (h.magic != MAGIC || h.proto != PROTO) return;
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
            char w[60]; snprintf(w, sizeof w, "controller %d's PSP left", s + 1);
            end_session(w);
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
        if (role != 2 || len < 16) return;
        uint32_t nb; memcpy(&nb, m + 4, 4); memcpy(&rt_n, m + 8, 4); memcpy(&ram_hash, m + 12, 4);
        stage_cap = nb;
        if (nb > NBLK || rt_n > RT_CAP) { start_fail("bad plan"); return; }
        stage = (uint8_t*)plat_alloc_tmp(nb ? nb * BLK : 1, "ad hoc RAM");
        stage_idx = (uint16_t*)plat_alloc_tmp(nb ? nb * 2 : 2, "ad hoc list");
        rt_buf = (uint8_t*)plat_alloc_tmp(rt_n ? rt_n : 1, "ad hoc state");
        if (!stage || !stage_idx || !rt_buf) { start_fail("not enough memory for the host's state"); return; }
        plan_got = 1;
        LOGI(LOG_NET, "the host sends %u KB of RAM that differ and %u bytes of runtime state", (unsigned)nb, (unsigned)rt_n);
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
    case M_RUNTIME: {
        uint32_t off;
        if (role != 2 || !plan_got || len < 8) return;
        memcpy(&off, m + 4, 4);
        if (off + (len - 8) > rt_n) { start_fail("runtime state too long"); return; }
        memcpy(rt_buf + off, m + 8, len - 8);
        rt_got += len - 8;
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
        if (!p->plan_sent) {
            if (p->jh_got < NBLK) return;
            p->list = (uint16_t*)plat_alloc_tmp(NBLK * 2, "ad hoc list");
            if (!p->list) { start_fail("not enough memory"); return; }
            p->n_list = 0;
            for (uint32_t b = 0; b < NBLK; b++) if (p->jh[b] != myh[b]) p->list[p->n_list++] = (uint16_t)b;
            m[0] = M_PLAN; memcpy(m + 4, &p->n_list, 4); memcpy(m + 8, &rt_n, 4); memcpy(m + 12, &ram_hash, 4);
            rel_put(p, m, 16);
            p->plan_sent = 1;
            LOGI(LOG_NET, "controller %d's PSP needs %u KB of this RAM (of %u)", (int)(p - peers) + 1, (unsigned)p->n_list, (unsigned)NBLK);
            continue;
        }
        if (p->list_pos < p->n_list) {
            uint16_t idx = p->list[p->list_pos++];
            m[0] = M_BLOCK; m[1] = 0; memcpy(m + 2, &idx, 2);
            memcpy(m + 4, g_rdram + (uint32_t)idx * BLK, BLK);
            rel_put(p, m, 4 + BLK);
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
    memset(in, 0, sizeof in);
    for (int s = 0; s < NET_MAX; s++) {
        have[s] = p_first + DELAY;       /* the first polls: nobody pressed anything, but the host's A */
        for (uint32_t q = p_first; q < p_first + DELAY; q++) if (s == 0 && q < p_first + HOST_A_POLLS) in[s][q % RING].b = 0x8000;
    }
    for (int s = 0; s < NET_MAX; s++) for (int k = 0; k < NET_MAX; k++) peers[s].need[k] = p_first + DELAY;
    memset(&st, 0, sizeof st);
    st.rtt_min = ~0u;
    stats_vi = s_vi;
    phase = NP_ACTIVE; ended = 0;
    lobby_session_started();
    LOGI(LOG_NET, "session started at VI %u: %d PSPs, this one is controller %d", (unsigned)s_vi, players, me + 1);
}

/* Every game thread waits at this VI: stop here until the start is done (or failed). */
static void freeze_and_start(void) {
    uint64_t t0 = now_us();
    g_net_waiting = 1;
    sched_sync_normalize();
    audio_session_reset();                       /* every audio task's writes in the RAM first */
    myh = (uint32_t*)plat_alloc_tmp(NBLK * 4, "ad hoc hashes");
    if (!myh) { g_net_waiting = 0; fail("Not enough memory", "no memory for the block hashes"); return; }
    block_hashes(myh);
    if (role == 1) {
        rt_buf = (uint8_t*)plat_alloc_tmp(RT_CAP, "ad hoc state");
        rt_n = rt_buf ? snap_save_runtime(rt_buf, RT_CAP) : 0;
        if (!rt_n) { g_net_waiting = 0; fail("Not enough memory", "the runtime state did not fit"); return; }
        ram_hash = hash_words(myh, NBLK);
    }
    LOGI(LOG_NET, "VI %u: game stopped for the session's start (%s)", (unsigned)g_vi_count, role == 1 ? "sending this game" : "receiving the host's");
    uint64_t last_resend = 0;
    for (;;) {
        pump();
        uint64_t t = now_us();
        if (start_failed) break;
        if (role == 1) {
            int all = 1;
            for (int s = 1; s < players; s++) {
                Peer* p = &peers[s];
                if (!p->used) { start_fail("a PSP left"); break; }
                if (!p->started && t - last_resend > 100000) send_welcome(p, s);   /* until its game stops too */
                host_produce(p);
                if (!p->ready) all = 0;
                if (t - p->heard_us > 6000000) start_fail("no answer for 6 s");
            }
            if (t - last_resend > 100000) last_resend = t;
            if (all && !start_failed) break;
        } else {
            Peer* p = &peers[0];
            if (!p->used) start_fail("the host left");
            else if (t - p->heard_us > 6000000) start_fail("no answer for 6 s");
            joiner_produce();
            if (done_got && plan_got && stage_n == stage_cap && rt_got == rt_n) break;
        }
        plat_sleep_us(200);
    }
    if (start_failed) {
        if (role == 2 && peers[0].rel) {
            uint8_t m[48] = { M_FAIL };
            snprintf((char*)m + 1, 46, "%.45s", start_why);
            rel_put(&peers[0], m, 47);
        }
        g_net_waiting = 0;
        char why[160]; snprintf(why, sizeof why, "the session's start failed: %s", start_why);
        fail("Could not connect", why);
        sched_repace();
        return;
    }
    if (role == 2) {
        char why[200];
        if (snap_load_runtime(rt_buf, rt_n, why, sizeof why) < 0) {   /* checks first: nothing changed if refused */
            uint8_t m[48] = { M_FAIL };
            snprintf((char*)m + 1, 46, "the games do not match");
            rel_put(&peers[0], m, 47);
            for (int k = 0; k < 50; k++) { pump(); plat_sleep_us(2000); }
            g_net_waiting = 0;
            char w2[260]; snprintf(w2, sizeof w2, "the host's state does not fit this game: %s", why);
            fail("Could not connect", w2);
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
    }
    LOGI(LOG_NET, "session's start done in %u ms (%u KB of RAM sent)", (unsigned)((now_us() - t0) / 1000),
         (unsigned)(role == 2 ? stage_n : peers[1].n_list));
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
    for (int s = 0; s < NET_MAX; s++) ih.have[s] = have[s];
    uint32_t first = have[me];
    for (int s = 0; s < players; s++) if (s != me && peers[s].used && peers[s].need[me] < first) first = peers[s].need[me];
    if (have[me] - first > 64) first = have[me] - 64;
    ih.first = first; ih.n = (uint16_t)(have[me] - first); ih.vi16 = (uint16_t)g_vi_count;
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
    LOGI(LOG_NET, "VI %u: round trip %u ms (min %u, max %u), packets sent %u, received %u, resent %u, inputs in %u, waits %u (%u ms, longest %u ms)",
         (unsigned)g_vi_count, st.rtt_n ? (unsigned)(st.rtt_sum / st.rtt_n / 1000) : 0, st.rtt_n ? (unsigned)(st.rtt_min / 1000) : 0,
         (unsigned)(st.rtt_max / 1000), (unsigned)st.sent, (unsigned)st.recv, (unsigned)st.resent, (unsigned)st.inputs,
         (unsigned)st.waits, (unsigned)(st.wait_us / 1000), (unsigned)(st.wait_max / 1000));
    memset(&st, 0, sizeof st);
    st.rtt_min = ~0u;
}

static void lockstep(void) {
    uint32_t vi = g_vi_count;
    poll_ready = 0;
    if (vi & 1) { if ((vi & 3) == 1) send_input(); return; }
    uint32_t P = vi / 2;
    poll_now = P;
    if (P >= p_first) {
        int8_t x = 0, y = 0;
        uint16_t b = (uint16_t)plat_pad(&x, &y);
        b = lobby_pad(b, &x, &y);
        uint32_t q = P + DELAY;
        if (me == 0 && q < p_first + HOST_A_POLLS) b |= 0x8000;
        Inp v = { b, x, y };
        in[me][q % RING] = v;
        have[me] = q + 1;
    }
    send_input();
    uint64_t t0 = 0, last = 0;
    for (;;) {
        int missing = -1;
        for (int s = 0; s < players; s++) if (have[s] <= P) { missing = s; break; }
        if (missing < 0) break;
        uint64_t t = now_us();
        if (!t0) { t0 = last = t; g_net_waiting = 1; st.waits++; }
        if (t - peers[missing].heard_us > 5000000) {
            g_net_waiting = 0;
            char w[80]; snprintf(w, sizeof w, "controller %d's PSP has not answered for 5 s", missing + 1);
            end_session(w);
            return;
        }
        if (t - last > 4000) { send_input(); last = t; }
        plat_sleep_us(250);
        pump();
    }
    if (t0) {
        uint64_t w = now_us() - t0;
        st.wait_us += w; if (w > st.wait_max) st.wait_max = w;
        g_net_waiting = 0;
    }
    poll_ready = 1;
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
    if (phase == NP_OFF || phase == NP_FAIL) return;
    if (!net_up) {
        int r = plat_net_ready(self_mac);
        if (r == -2) { fail("Turn on the wireless switch", "the wireless switch is off"); return; }
        if (r < 0) { fail("Wireless play is not available", "the network did not start"); return; }
        if (r == 0) return;
        net_up = 1;
        LOGI(LOG_NET, "network up: this PSP is %02X:%02X:%02X:%02X:%02X:%02X", self_mac[0], self_mac[1], self_mac[2], self_mac[3], self_mac[4], self_mac[5]);
    }
    if (phase == NP_ACTIVE) { pump(); if (phase == NP_ACTIVE) lockstep(); return; }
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
    } else {
        for (int k = 1; k < NET_MAX; k++) {
            if (!peers[k].used || t - peers[k].heard_us <= 4000000) continue;
            LOGW(LOG_NET, "controller %d's PSP stopped answering: its place is free again", k + 1);
            plat_free_tmp(peers[k].rel); memset(&peers[k], 0, sizeof(Peer));
            phase = NP_WAIT;
        }
    }
    /* stop the game a few VIs after "Connecting..." so the window shows it, at a VI where every thread waits */
    if (phase == NP_CONNECT && vi - phase_vi >= 8 && sched_sync_ready()) freeze_and_start();
}
