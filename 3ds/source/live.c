/* See live.h. Original code; every name and number comes from the player's disc or the running game's memory. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "live.h"

live_party lp;
live_fight lf; int live_fake;
/* The types of attack (docs/damage.md). 12..15 are the hero's own weapons (COMBAT.BIN 0x0603DDB4: swords and whips, spears, thrown ones,
 * guns), 16 a demon's plain attack, 17..19 the skills. The words are the app's; type 0 is never changed by anyone */
const char *const live_elem[LIVE_ELEMS] = { NULL, "Fire", "Ice", "Elec", "Force", "Psy", "Mind", "Expel", "Death", "Magic", "Bind", "Nerve", "Blade", "Spear", "Throw", "Gun", "Demon", "Rush", "Skill", "Sword" };
enum { SH_AT = 0x272FC, SH_N = 15, NM_AT = 0x1400, NM_N = 0x39D0 - 0x1400 };
/* MAZE.BIN: the moon's shadows (0x060472FC); COMBAT.BIN: the demons' names */
static uint8_t sh[SH_N * 128], nm[NM_N]; static char rei[8]; static int have;
/* DEVILS.BIN: each demon's profile number (byte 24 of 44); DVLMAP.BIN 0x3F00: the profiles, 10 bytes each; COMBAT.BIN 0x0603D1C4: the routine that looks them up, also how a fight is known to go on */
enum { DV_N = 320, PF_N = 97, SIG_AT = 0x1D1C4 };
static uint8_t dvp[DV_N], pf[PF_N * 10], sig[64];

static uint32_t b32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static int b16(const uint8_t *p) { return p[0] << 8 | p[1]; }

void live_init(ds_disc *d) {
    size_t n = 0; uint8_t *p = ds_disc_read_file(d, "MAZE.BIN", &n); have = 0;
    if (p && n >= SH_AT + sizeof sh) { memcpy(sh, p + SH_AT, sizeof sh); have |= 1; }
    free(p); n = 0; p = ds_disc_read_file(d, "COMBAT.BIN", &n);
    if (p && n >= NM_AT + sizeof nm) { memcpy(nm, p + NM_AT, sizeof nm); have |= 2; if (n > 0x54534) for (int i = 0; i < 7 && p[0x5452C + i] > 32 && p[0x5452C + i] < 127; i++) rei[i] = (char)p[0x5452C + i]; }
    if (p && n >= SIG_AT + sizeof sig) { memcpy(sig, p + SIG_AT, sizeof sig); have |= 4; }
    free(p); n = 0; p = ds_disc_read_file(d, "DEVILS.BIN", &n); if (p && n >= DV_N * 44) { for (int i = 0; i < DV_N; i++) dvp[i] = p[i * 44 + 24]; have |= 8; }
    free(p); n = 0; p = ds_disc_read_file(d, "DVLMAP.BIN", &n); if (p && n >= 0x3F00 + sizeof pf) { memcpy(pf, p + 0x3F00, sizeof pf); have |= 16; }
    free(p); memset(&lf, 0, sizeof lf); memset(&lp, 0, sizeof lp);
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
/* what the game's own routine 0x0603D1C4 would answer for this foe: its profile, the two states that change it, the barriers on its side */
static int foe_code(int id, int state, int wall, int e) {
    int p = state & 0x200 ? 33 : state & 0x400 ? 32 : dvp[id]; if (p >= PF_N) return 10;
    int c = pf[p * 10 + (e >> 1)]; c = e & 1 ? c & 15 : c >> 4;
    static const uint16_t w[9] = { 0, 0x100, 0x200, 0, 0, 0x400, 0, 0x1000, 0x1000 };
    if (e < 9 && (wall & w[e])) c = 6;
    if (wall & (e > 11 ? 0x80 : 0x40)) c = 4;
    return c > 12 ? 10 : c;
}
static void fight_get(const uint8_t *hw, const uint8_t *lw, live_fight *q) {
    memset(q, 0, sizeof *q);
    if (live_fake) { q->on = 1; q->kinds = live_fake; for (int i = 0; i < live_fake; i++) { live_foe *f = &q->f[i]; f->id = 9 + i * 13; f->n = 1 + i % 3; f->lv = 40 + i; for (int e = 0; e < LIVE_ELEMS; e++) f->code[e] = (uint8_t)foe_code(f->id, 0, 0, e); } return; }
    if ((have & 28) != 28 || memcmp(hw + 0x20000 + SIG_AT, sig, sizeof sig)) return;     /* the battle program is not in memory */
    int wall = b16(hw + 0x9FA54);
    for (int row = 0; row < 2; row++) for (int i = 0, n = lw[0x10030 + row]; i < n && i < 6; i++) {       /* the game's two rows of foes: a count, then their numbers */
        int k = lw[0x10032 + row * 6 + i] & 0x7F; if (k >= 12) continue;
        const uint8_t *r = lw + 0x5680 + k * 68; int id = b16(r + 16); if (id < 1 || id >= DV_N || !b32(r + 4)) continue;
        live_foe f; memset(&f, 0, sizeof f); f.id = id; f.lv = b16(r + 22); for (int e = 0; e < LIVE_ELEMS; e++) f.code[e] = (uint8_t)foe_code(id, b16(r + 20), wall, e);
        int j = 0; while (j < q->kinds && (q->f[j].id != id || q->f[j].lv != f.lv || memcmp(q->f[j].code, f.code, sizeof f.code))) j++;
        if (j == LIVE_FOES) continue;
        if (j == q->kinds) { q->f[j] = f; q->kinds++; }
        q->f[j].n++; q->on = 1;
    }
}
int live_tick(const uint8_t *hw, const uint8_t *lw) {
    static int n; int r = 0; if (!hw || !lw) return 0;
    if (++n & 3) return 0;                                         /* 15 times a second is plenty */
    static live_party p;
    party_get(lw, &p); if (memcmp(&p, &lp, sizeof p)) { lp = p; r |= 1; }
    static live_fight g; fight_get(hw, lw, &g); if (memcmp(&g, &lf, sizeof g)) { lf = g; r |= 2; }
    return r;
}

