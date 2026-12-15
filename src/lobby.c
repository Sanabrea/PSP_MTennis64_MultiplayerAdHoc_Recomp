/* The ad hoc window ("Host a game / Join a game / Cancel"), as the user asked (2026-12-14): it opens
 * only when A is pressed on 2P, 3P or 4P in the main menu, inside the menu, in the game's style and
 * with its sounds, not a system pop-up; then the normal flow goes on for both players.
 *
 * - Opening: a hook in the main menu's input code (mt.us.toml, func_seg71_800EAC94 at 0x800EAF04,
 *   right after it loads the pressed buttons from 0x800638B0) calls mt_lobby_menu with the buttons and
 *   the cursor (0 = 1P .. 3 = 4P). A on 2P-4P opens the window and the menu never sees that A; the
 *   menu's own check (cursor < the controllers counted at boot, 0x800638CC) would let it in.
 * - Input: while the window is open controller 1 reads as nothing to the game (os.c asks lobby_pad);
 *   the window reads the PSP's pad itself, once per menu frame, in the hook.
 * - Sound: the menu's own sound call, func_seg19_802EC008(id, 0, 0xFF, 0x14, 0x7F), from the hook
 *   (the game thread, where the menu makes the same call): 0x245 cursor, 0x24B OK, 0x248 back.
 * - Picture: a display list past the game's RAM (lobby.h), run by gfx.c after the game's: the help
 *   box's own commands (CI8 224x48 at 0x80262CF0, palette 0x80262AF0, at alpha 0xC0) stretched to the
 *   window's height by repeating its middle rows, and the help text's font (I4 12x12 cells, 16 per
 *   row, at 0x802D99D0; advance of each cell at 0x802D9670) with its own combiner, whose color is the
 *   primitive color: white text, the chosen line in yellow.
 * The game's RAM is not touched by the window (sounds aside, which the game makes itself), so the
 * session's start (snap.c) sends the host's state as the game left it. */
#include <stdio.h>
#include <string.h>
#include "lobby.h"
#include "log.h"
#include "net.h"

void func_seg19_802EC008(uint8_t* rdram, recomp_context* ctx);

#define BTN_A     0x8000u
#define BTN_B     0x4000u
#define BTN_START 0x1000u
#define BTN_UP    0x0800u
#define BTN_DOWN  0x0400u

#define SND_MOVE 0x245
#define SND_OK   0x24B
#define SND_BACK 0x248

#define FONT_IMG  0x802D99D0u
#define FONT_ADV  0x802D9670u
#define BOX_IMG   0x80262CF0u
#define BOX_TLUT  0x80262AF0u

enum { L_CLOSED, L_CHOOSE, L_HOST, L_JOIN };
static int state, sel, players, frames;
static uint16_t raw_now, raw_prev;      /* this PSP's buttons, as the window last saw them */
static int8_t stick_y;
static int stick_dir_prev;
static int swallow;                     /* after closing: the game sees nothing until all is let go */
static int polls_away;                  /* controller polls since the menu last ran the window */

int lobby_is_open(void) { return state != L_CLOSED; }

static void close_window(void);
static void ui_off(void) { state = L_CLOSED; swallow = 1; }
void lobby_session_started(void) { ui_off(); }

uint16_t lobby_pad(uint16_t raw, int8_t* x, int8_t* y) {
    raw_now = raw; stick_y = *y;
    /* The window lives in the menu's input state; if the menu stops coming there (1 s: 30 polls),
     * it closes rather than keep the controller from the game. */
    if (state != L_CLOSED && ++polls_away > 30) {
        LOGI(LOG_BOOT, "ad hoc window closed: the main menu no longer asks for input");
        close_window();
    }
    if (state != L_CLOSED || swallow) {
        if (state == L_CLOSED && !raw && *x > -20 && *x < 20 && *y > -20 && *y < 20) swallow = 0;
        else { *x = *y = 0; return 0; }
    }
    return raw;
}

/* The font and the box are the main menu's: checked before the window opens (the width table's
 * entries for 'P' and 'w', from the help text "Play a two-player game.", and the palette's first color). */
static int menu_art_here(void) {
    return rd8(FONT_ADV + 0x50) == 9 && rd8(FONT_ADV + 0x77 + 0x80) == 12 && rd8(FONT_ADV + 0x20) == 5
        && rd16(BOX_TLUT) != 0xFFFF;
}

/* A copy of the menu's font and box, for the notices during a match (lobby_notice). */
static uint8_t a_font[192 * 96], a_adv[256], a_box[224 * 48];
static uint16_t a_tlut[256];
static int a_have;
static void keep_art(void) {
    for (uint32_t i = 0; i < sizeof a_font; i++) a_font[i] = rd8(FONT_IMG + i);
    for (uint32_t i = 0; i < sizeof a_adv; i++) a_adv[i] = rd8(FONT_ADV + i);
    for (uint32_t i = 0; i < sizeof a_box; i++) a_box[i] = rd8(BOX_IMG + i);
    for (uint32_t i = 0; i < 256; i++) a_tlut[i] = rd16(BOX_TLUT + 2 * i);
    a_have = 1;
}

static void game_sound(uint8_t* rdram, recomp_context* ctx, uint32_t sp, int id) {
    recomp_context saved = *ctx;
    uint32_t nsp = (sp - 0x28u) & ~7u;              /* a frame of its own below the menu's */
    ctx->r29 = A(nsp);
    wr32(nsp + 0x10, 0x7F);                         /* 5th argument, as the menu passes it */
    ctx->r4 = A((uint32_t)id); ctx->r5 = A(0); ctx->r6 = A(0xFF); ctx->r7 = A(0x14);
    func_seg19_802EC008(rdram, ctx);
    *ctx = saved;
}

static void close_window(void) { net_cancel(); ui_off(); }

static void frame(uint8_t* rdram, recomp_context* ctx, uint32_t sp) {
    uint16_t press = (uint16_t)(raw_now & ~raw_prev);
    raw_prev = raw_now;
    int dir = stick_y > 50 ? 1 : stick_y < -50 ? -1 : 0;     /* the stick, as the D-pad */
    if (dir == 1 && stick_dir_prev != 1) press |= BTN_UP;
    if (dir == -1 && stick_dir_prev != -1) press |= BTN_DOWN;
    stick_dir_prev = dir;
    frames++;
    int np = net_phase();
    if (state != L_CHOOSE && np == NP_FAIL) {        /* the reason, and OK */
        if (press & (BTN_A | BTN_B | BTN_START)) { game_sound(rdram, ctx, sp, SND_BACK); net_fail_seen(); state = L_CHOOSE; sel = 0; }
        return;
    }
    if (state != L_CHOOSE && np == NP_CONNECT) return;   /* "Connecting...": the game stops in a moment */
    int last = state == L_CHOOSE ? 2 : 0;           /* lines that can be chosen, from 0 */
    if ((press & BTN_UP) && sel > 0) { sel--; game_sound(rdram, ctx, sp, SND_MOVE); }
    if ((press & BTN_DOWN) && sel < last) { sel++; game_sound(rdram, ctx, sp, SND_MOVE); }
    if (press & BTN_B) {
        game_sound(rdram, ctx, sp, SND_BACK);
        if (state == L_CHOOSE) close_window();
        else { net_back(); state = L_CHOOSE; sel = 0; }
        return;
    }
    if (press & (BTN_A | BTN_START)) {
        if (state == L_CHOOSE && sel == 2) { game_sound(rdram, ctx, sp, SND_BACK); close_window(); return; }
        if (state == L_CHOOSE) {
            game_sound(rdram, ctx, sp, SND_OK);
            state = sel == 0 ? L_HOST : L_JOIN; sel = 0; frames = 0;
            LOGI(LOG_BOOT, "ad hoc window: %s a %d-player game", state == L_HOST ? "hosting" : "joining", players);
            if (state == L_HOST) net_host(players); else net_join();
            return;
        }
        game_sound(rdram, ctx, sp, SND_BACK);       /* "Cancel", the only line of the waiting screens */
        net_back();
        state = L_CHOOSE; sel = 0;
    }
}

uint32_t mt_lobby_menu(uint8_t* rdram, recomp_context* ctx, uint32_t buttons, uint32_t cursor, uint32_t sp) {
    polls_away = 0;
    net_menu_seen();
    if (net_in_session()) return buttons;            /* every PSP's controllers: the game's own menu */
    if (state == L_CLOSED) {
        if (!(buttons & BTN_A) || cursor < 1 || cursor > 3 || !menu_art_here()) return buttons;
        players = (int)cursor + 1;
        keep_art();
        net_prepare();                              /* joining the PSP's ad hoc group takes seconds: while the player chooses */
        state = L_CHOOSE; sel = 0; frames = 0;
        raw_prev = raw_now; stick_dir_prev = 0;     /* the A that opened it is not the window's */
        game_sound(rdram, ctx, sp, SND_OK);
        LOGI(LOG_BOOT, "ad hoc window opened (%d players)", players);
        return buttons & ~BTN_A;
    }
    frame(rdram, ctx, sp);
    return 0;
}

/* ---- the picture ---- */
static uint32_t dl_at, dl_end;
static void cmd(uint32_t w0, uint32_t w1) {
    if (dl_at + 16 > dl_end) return;                /* the last 8 bytes stay for the end */
    *(uint32_t*)(g_rdram + dl_at) = w0; *(uint32_t*)(g_rdram + dl_at + 4) = w1;
    dl_at += 8;
}
static void texrect(int x0, int y0, int x1, int y1, int s, int t) {
    cmd(0xE4000000u | (uint32_t)(x1 * 4) << 12 | (uint32_t)(y1 * 4), (uint32_t)(x0 * 4) << 12 | (uint32_t)(y0 * 4));
    cmd(0xE1000000u, (uint32_t)(s * 32) << 16 | (uint32_t)(t * 32));
    cmd(0xF1000000u, 0x04000400u);
}

#define WIN_X0 24          /* centered on the icons (x 136 of the menu's picture) */
#define WIN_W  224
#define WIN_Y0 64
#define WIN_H  80

/* 8 rows of the box texture (from row r) at screen row y */
static void box_strip(int r, int y) {
    cmd(0xFD4800DFu, BOX_IMG);
    cmd(0xF5483800u, 0x07000000u);
    cmd(0xF4000000u | (uint32_t)(r * 4), 0x07000000u | 0x37Cu << 12 | (uint32_t)((r + 7) * 4));
    cmd(0xF5483800u, 0x00000000u);
    cmd(0xF2000000u | (uint32_t)(r * 4), 0x00000000u | 0x37Cu << 12 | (uint32_t)((r + 7) * 4));
    texrect(WIN_X0, y, WIN_X0 + WIN_W, y + 8, 0, r);
}

static int cell_of(int c) { return c < 0x20 || c > 0x7E ? 0x20 : c >= 0x60 ? c + 0x80 : c; }
static int text_width(const char* s) { int w = 0; for (; *s; s++) w += rd8(FONT_ADV + (uint32_t)cell_of((unsigned char)*s)); return w; }

/* s centered as `as` would be (a line whose dots come and go stays put) */
static void text_as(const char* s, const char* as, int y, uint32_t rgba) {
    cmd(0xFA000000u, rgba);
    int x = WIN_X0 + (WIN_W - text_width(as)) / 2;
    for (; *s; s++) {
        int cl = cell_of((unsigned char)*s);
        int cs = (cl & 15) * 12, ct = (cl >> 4) * 12;
        if (*s != ' ') {
            cmd(0xFD88005Fu, FONT_IMG);
            cmd(0xF5880200u, 0x07000000u);
            cmd(0xF4000000u | (uint32_t)(cs / 2 * 4) << 12 | (uint32_t)(ct * 4), 0x07000000u | (uint32_t)(cs / 2 * 4 + 0x16) << 12 | (uint32_t)((ct + 11) * 4));
            cmd(0xF5800200u, 0x00000000u);
            cmd(0xF2000000u | (uint32_t)(cs * 4) << 12 | (uint32_t)(ct * 4), (uint32_t)((cs + 11) * 4) << 12 | (uint32_t)((ct + 11) * 4));
            texrect(x, y, x + 12, y + 12, cs, ct);
        }
        x += rd8(FONT_ADV + (uint32_t)cl);
    }
}
static void text(const char* s, int y, uint32_t rgba) { text_as(s, s, y, rgba); }

#define WHITE  0xFFFFFFFFu
#define DIM    0xB8C8FFFFu
#define YELLOW 0xFFE030FFu

uint32_t lobby_dl(void) {
    if (state == L_CLOSED) return 0;
    dl_at = LOBBY_PHYS; dl_end = LOBBY_PHYS + LOBBY_BYTES;
    cmd(0xED000000u, 0x00560380u);                  /* the menu's scissor (344x224, mt.us.toml) */
    /* the help box: its render mode, palette and combiner, as the game sets them */
    cmd(0xE3000817u, 0x00008C00u);
    cmd(0xE200001Fu, 0x00504244u);
    cmd(0xFD100000u, BOX_TLUT);
    cmd(0xF5000100u, 0x07000000u);
    cmd(0xF0000000u, 0x073FC000u);
    cmd(0xFA000000u, 0xFFFFFFC0u);
    cmd(0xFCFFB3FFu, 0xFF64FE7Fu);
    box_strip(0, WIN_Y0); box_strip(8, WIN_Y0 + 8);
    for (int y = WIN_Y0 + 16, k = 0; y < WIN_Y0 + WIN_H - 16; y += 8, k ^= 1) box_strip(16 + 8 * k, y);
    box_strip(32, WIN_Y0 + WIN_H - 16); box_strip(40, WIN_Y0 + WIN_H - 8);
    /* the help text's font */
    cmd(0xE3000817u, 0x00000C00u);
    cmd(0xE200001Fu, 0x00504244u);
    cmd(0xFCFFD3FFu, 0xFFA5FEFFu);
    cmd(0xFB000000u, 0xFFFFFFFFu);
    char title[40];
    int y = WIN_Y0 + 10;
    if (state == L_CHOOSE) {
        if (players == 2) strcpy(title, "Play with another PSP");
        else snprintf(title, sizeof title, "Play with %d other PSPs", players - 1);
        text(title, y, WHITE);
        static const char* const line[3] = { "Host a game", "Join a game", "Cancel" };
        for (int i = 0; i < 3; i++) text(line[i], y + 22 + 14 * i, i == sel ? YELLOW : DIM);
    } else if (net_phase() == NP_FAIL) {
        text(state == L_HOST ? "Hosting a game" : "Joining a game", y, WHITE);
        text(net_fail_text(), y + 22, DIM);
        text("OK", y + 50, YELLOW);
    } else if (net_phase() == NP_CONNECT) {
        text(state == L_HOST ? "Hosting a game" : "Joining a game", y, WHITE);
        text("Connecting...", y + 22, DIM);
    } else {
        const char* wait;
        if (state == L_HOST) {
            snprintf(title, sizeof title, "Hosting a %d-player game", players);
            text(title, y, WHITE);
            wait = players == 2 ? "Waiting for another PSP..." : "Waiting for other PSPs...";
        } else {
            text("Joining a game", y, WHITE);
            wait = "Looking for a host PSP...";
        }
        char shown[40];
        size_t n = strlen(wait) - 3 + (size_t)((frames / 15) & 3);   /* the dots come one by one */
        memcpy(shown, wait, n); shown[n] = 0;
        text_as(shown, wait, y + 22, DIM);
        text("Cancel", y + 50, YELLOW);
    }
    *(uint32_t*)(g_rdram + dl_at) = 0xDF000000u; *(uint32_t*)(g_rdram + dl_at + 4) = 0;   /* G_ENDDL */
    return LOBBY_PHYS;
}

/* ---- notices over the stopped game (net.c) ----
 * The same picture as the window's, made by the CPU from the copy: the box (palette RGBA5551, its
 * texels at the window's alpha 0xC0 where their alpha bit is set; the middle rows repeated to the
 * height, as box_strip does) and the text (color = the primitive color, alpha = the I4 texel). */
static void put_over(uint32_t* p, uint32_t rgb, uint32_t a) {   /* rgb at alpha a over what p holds */
    uint32_t d = *p, da = d >> 24;
    uint32_t oa = a + da * (255 - a) / 255;
    if (!oa) return;
    uint32_t c[3];
    for (int k = 0; k < 3; k++) {
        uint32_t sc = rgb >> (16 - 8 * k) & 255, dc = d >> (16 - 8 * k) & 255;
        c[k] = (sc * a + dc * da * (255 - a) / 255) / oa;
    }
    *p = oa << 24 | c[0] << 16 | c[1] << 8 | c[2];
}
static int note_width(const char* s) { int w = 0; for (; *s; s++) w += a_adv[cell_of((unsigned char)*s)]; return w; }
static void note_text(uint32_t* img, int h, const char* s, const char* as, int y, uint32_t rgb) {
    int x = (LOBBY_NOTICE_W - note_width(as)) / 2;
    if (note_width(as) > 186) LOGW(LOG_NET, "notice text wider than the window's lines: %s (%d)", as, note_width(as));   /* 185: "Waiting for another PSP..." */
    for (; *s; s++) {
        int cl = cell_of((unsigned char)*s);
        int cs = (cl & 15) * 12, ct = (cl >> 4) * 12;
        for (int v = 0; v < 12 && *s != ' '; v++)
            for (int u = 0; u < 12; u++) {
                int px = x + u, py = y + v;
                if (px < 0 || px >= LOBBY_NOTICE_W || py < 0 || py >= h) continue;
                uint8_t b = a_font[(ct + v) * 96 + (cs + u) / 2];
                uint32_t i = (u & 1) ? b & 15 : b >> 4;
                if (i) put_over(&img[py * LOBBY_NOTICE_W + px], rgb, i * 17);
            }
        x += a_adv[cl];
    }
}
int lobby_notice(uint32_t* img, const char* title, const char* l1, const char* l2, const char* ok, int dots) {
    if (!a_have) return 0;
    int h = ok ? 88 : l2 ? 72 : 56;
    for (int y = 0; y < h; y++) {
        int ty = y < 16 ? y : y >= h - 16 ? 32 + y - (h - 16) : 16 + (y - 16) % 16;
        for (int x = 0; x < LOBBY_NOTICE_W; x++) {
            uint16_t c = a_tlut[a_box[ty * 224 + x]];
            uint32_t r = c >> 11 & 31, g = c >> 6 & 31, b = c >> 1 & 31;
            img[y * LOBBY_NOTICE_W + x] = (c & 1) ? 0xC0000000u | (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2) : 0;
        }
    }
    note_text(img, h, title, title, 10, WHITE >> 8);
    if (l1) {
        char shown[48], as[48];
        snprintf(as, sizeof as, "%s%s", l1, dots >= 0 ? "..." : "");
        snprintf(shown, sizeof shown, "%s", as);
        if (dots >= 0) shown[strlen(l1) + (size_t)(dots > 3 ? 3 : dots)] = 0;
        note_text(img, h, shown, as, 32, DIM >> 8);
    }
    if (l2) note_text(img, h, l2, l2, 46, DIM >> 8);
    if (ok) note_text(img, h, ok, ok, 66, YELLOW >> 8);
    return h;
}
