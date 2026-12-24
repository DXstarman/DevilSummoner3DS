/* See live.h. Original code; every name and number comes from the player's disc or the running game's memory. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "live.h"

live_party lp;
enum { SH_AT = 0x272FC, SH_N = 15, NM_AT = 0x1400, NM_N = 0x39D0 - 0x1400 };
/* MAZE.BIN: the moon's shadows (0x060472FC); COMBAT.BIN: the demons' names */
static uint8_t sh[SH_N * 128], nm[NM_N]; static char rei[8]; static int have;

static uint32_t b32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static int b16(const uint8_t *p) { return p[0] << 8 | p[1]; }

void live_init(ds_disc *d) {
    size_t n = 0; uint8_t *p = ds_disc_read_file(d, "MAZE.BIN", &n); have = 0;
    if (p && n >= SH_AT + sizeof sh) { memcpy(sh, p + SH_AT, sizeof sh); have |= 1; }
    free(p); n = 0; p = ds_disc_read_file(d, "COMBAT.BIN", &n);
    if (p && n >= NM_AT + sizeof nm) { memcpy(nm, p + NM_AT, sizeof nm); have |= 2; if (n > 0x54534) for (int i = 0; i < 7 && p[0x5452C + i] > 32 && p[0x5452C + i] < 127; i++) rei[i] = (char)p[0x5452C + i]; }
    free(p); memset(&lp, 0, sizeof lp);
}
void live_free(void) { have = 0; lp.party_ok = 0; }
int live_shadow(int k, int x, int y) {                             /* the game's rule (0x06040782): 8 has no shadow, the ones after it follow on */
    if (!(have & 1) || k == 8 || k < 0 || k > 15) return 0;
    if (k > 8) k--;
    int v = sh[k * 128 + y * 8 + (x >> 1)]; return (x & 1 ? v & 15 : v >> 4) != 0;
}
const char *live_name(const live_unit *u, char *b) {
    b[0] = 0;
    if (u->kind == 1) strcpy(b, !u->id ? "Hero" : rei[0] ? rei : "Partner");   /* "Hero" is a STAND-IN: the typed name is kept as pictures made while the game runs. The only human partner is Rei (her name: COMBAT.BIN 0x0607452C) */
    if (u->kind == 2) { long o = (long)(u->id - 1) * 16; if ((have & 2) && u->id > 0 && o + 16 <= NM_N) { memcpy(b, nm + o, 16); b[16] = 0; } if (!b[0]) snprintf(b, 20, "Demon %d", u->id); }
    return b;
}
static void party_get(const uint8_t *lw, live_party *p) {
    memset(p, 0, sizeof *p); const uint8_t *g = lw + 0x4000, *u = lw + 0x5000, *d = lw + 0x5200;
    uint32_t hm = b32(u + 8), hp = b32(u + 4); if (hm < 1 || hm > 9999 || hp > hm) return;      /* no game going on yet */
    int n = 0;
    for (int i = 0; i < 6; i++) {
        int v = b16(g + i * 2), k = v & 63; live_unit *q = &p->unit[i]; const uint8_t *r;
        if (v == 0xFF) continue;
        if ((v & 0xFFC0) == 0x40 && k < 12) { r = d + k * 68; q->kind = 2; q->id = b16(r + 16); }
        else if (v < 3) { r = u + v * 84 + 4; q->kind = 1; q->id = v; }
        else return;
        q->hp = (int)b32(r); q->hpm = (int)b32(r + 4); q->mp = (int)b32(r + 8); q->mpm = (int)b32(r + 12); n++;
        if (q->hpm < 0 || q->hpm > 99999 || q->hp < 0 || q->hp > 99999 || q->mp < 0 || q->mp > 99999 || q->mpm < 0 || q->mpm > 99999) return;
    }
    p->money = (int)b32(g + 36); p->mag = (int)b32(g + 40); p->moon = lw[0x4288] & 15; p->party_ok = n > 0;
}
int live_tick(const uint8_t *hw, const uint8_t *lw) {
    static int n; int r = 0; if (!hw || !lw) return 0;
    if (++n & 3) return 0;                                         /* 15 times a second is plenty */
    static live_party p;
    party_get(lw, &p); if (memcmp(&p, &lp, sizeof p)) { lp = p; r |= 1; }
    return r;
}

