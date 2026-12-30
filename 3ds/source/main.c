/* Devil Summoner 3DS: the disc core. The game's own program runs from your disc: the SH-2 CPUs (an interpreter, and on the
 * New 3DS a recompiler), the Saturn's chips as native replacements (CD block, SCU, VDP1/VDP2, SCSP voice tracking, SMPC, the 68000
 * sound CPU) and a stand-in for the BIOS calls. Original code.
 *
 * Put your own disc image (Track 1 .bin or .iso) in  sd:/3ds/ds/  on the SD card (for an emulator, in its virtual SD folder).
 * Buttons: A B X = Saturn A B C, Y = X, L R, START, the d-pad, SELECT + ZL = Y, SELECT + ZR = Z (MY CHOICE of layout; the menu's Buttons section changes it).
 * ZL / ZR go through the menu on the bottom screen. SELECT + START quits.
 * The bottom screen is a touch menu (menu.c). Saved games are kept in  sd:/3ds/ds/backup.bkr .
 * The earlier native version (battle test, menus, movies) is no longer part of the app; its code is kept in archive/native_main.c.
 */
#include <3ds.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "ds_disc.h"
#include "ds_sat.h"
#include "ds_cdb.h"
#include "ds_vdp.h"
#include "ds_sh2jit.h"
#include "ds_bup.h"
#include "menu.h"
#include "live.h"

static PrintConsole con_top_, con_bot_;
static void to_top(void) { consoleSelect(&con_top_); }
static void to_bot(void) { consoleSelect(&con_bot_); }
static ds_disc *fdisc;

static void jit_log(void *ctx, const char *msg) { ds_sat_logf((ds_sat *)ctx, "%s", msg); }

/* ---- the picture on the New 3DS's second application core ----
 * The game runs on core 0. At each VDP1 draw and at the end of each frame the video chips' memory is copied into a hand-off
 * area; core 2 takes the newest copy, runs the same ds_vdp1_draw / ds_vdp2_render on its own copy of the chips and leaves an
 * RGB565 top-screen image. The picture is the same dot for dot, shown a frame or more later; when core 2 is still busy, frames
 * in between are not drawn (only the newest VDP1 draw and VDP2 state are kept).
 * STAND-IN consequence: the emulated VDP1 frame buffer on core 0 is no longer drawn, so game code reading it back would see
 * old contents (not seen in the intro). */
/* the rows of a picture shared between core 2 and a helper on core 1 (below the sound there in priority, so the sound always
 * comes first and the helper only takes the time core 1 has left). Each takes two rows at a time until none are left; core 2
 * then waits for the rows the helper is still on. next = CLOSED while there is no picture to share. */
enum { CLOSED = 1 << 20 };
typedef struct { ds_vdp2_lines l; uint16_t px[16][400]; } rowbuf;
/* a picture is 15 strips of 16 screen rows. Core 2 and its helper on core 1 each take the next free one. The helper only fills its
 * own buffers and hands them in; core 2 alone writes the screen image. The sound and the system come first on core 1, so the helper
 * can be stopped in the middle of a strip for many ms: core 2 never waits for it, it makes a late strip itself. */
enum { ST_FREE, ST_HELPER, ST_READY = 3, ST_CORE2 = 5, ST_N = 8, HELPERS = 2, BANDS = 8 };   /* ST_HELPER + h, ST_READY + h: helper h (0 on core 1, 1 on core 0) */
typedef struct { struct rowjob_s *j; int h; uint8_t *fb; LightEvent go; Thread th; rowbuf hl; uint16_t hp[15][16][400]; } helper_t;
typedef struct rowjob_s {
    const ds_vdp2_frame *f; uint16_t *o; int ox, oy, hh, w;   /* where the picture goes and its size on the screen */
    int str, kw, kp, kh; uint8_t ys[240], yw[240]; uint16_t xn[4], xd[4][400], xs[4][400];   /* stretched: for each row on the screen the picture's row and how much of the next one (in quarters); the same for the dots of a row, sorted by quarters */
    int next, gen, st[15];                         /* st: picture number * ST_N + state; a strip handed in for an older picture is refused */
    volatile int quit; uint32_t rows1[HELPERS], rows2, late; helper_t *help[HELPERS];
    ds_sat *vs; int bnext, bgen, bst[BANDS], bn, bh; uint32_t bands[HELPERS + 1], blate;   /* VDP1's picture by bands of 32 rows, shared by core 2 and helper 1 */
} rowjob;
/* the picture's part of a buffer out of this core's data cache, for the screen hardware */
static void out_flush(uint16_t *o) { if (R_FAILED(svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)o, 400 * 240 * 2))) GSPGPU_FlushDataCache(o, 400 * 240 * 2); }
static int st_move(rowjob *j, int k, int from, int to) { return __atomic_compare_exchange_n(&j->st[k], &from, to, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE); }
/* the rows a..b-1 of strip k that hold picture */
static int strip_span(const rowjob *j, int k, int *a, int *b) {
    int y0 = k * 16 - j->oy; *a = 0; *b = 16;
    if (j->str) return k * 16;
    if (y0 < 0) *a = -y0;
    if (y0 + 16 > j->hh) *b = j->hh - y0;
    if (*a > 16) *a = 16;
    if (*b < 0) *b = 0;
    return y0;
}
/* a strip into the turned screen image: its rows lie side by side there, one whole cache line for each column */
static void strip_out(rowjob *j, int k, uint16_t (*px)[400]) {
    int a, b, w = j->w; strip_span(j, k, &a, &b);
    if (b <= a) return;
    uint16_t *o = j->o + (size_t)j->ox * 240 + (224 - k * 16);              /* row q of the strip is dot 15 - q */
    if (a == 0 && b == 16) {
        for (int x = 0; x < w; x++, o += 240) { uint32_t *p = (uint32_t *)(void *)o; for (int q = 0; q < 8; q++) p[q] = (uint32_t)px[15 - 2 * q][x] | (uint32_t)px[14 - 2 * q][x] << 16; }
    } else for (int x = 0; x < w; x++, o += 240) for (int q = a; q < b; q++) o[15 - q] = px[q][x];
}
/* the picture's size and what is around it (Options). The size's own dots, or stretched smoothly to the screen's height (320 x 240, the Saturn's 4:3)
 * or to the whole screen (400 x 240). Pictures and screen are both kept turned: a column is 240 dots in a row, the lowest first. */
static uint16_t *bord_[2]; static volatile int bord_gen;        /* the border beside a picture 320 wide, 352 wide; counts the changes */
static void bord_make(void) {
    for (int i = 0; i < 2; i++) { if (!bord_[i]) bord_[i] = malloc(400 * 240 * 2); if (bord_[i]) menu_border(mn.bord, i ? 352 : 320, bord_[i]); }
    __atomic_add_fetch(&bord_gen, 1, __ATOMIC_ACQ_REL);
}
static void bord_put(uint16_t *o, int w) { const uint16_t *b = bord_[w > 320]; if (b && w < 400) memcpy(o, b, 400 * 240 * 2); else memset(o, 0, 400 * 240 * 2); }
/* where each dot of n comes from among m: the dot, and how many quarters of the next one */
static int from_(int x, int n, int m, int *w) {
    if (mn.sharp) { *w = 0; return (2 * x + 1) * m / (2 * n); }                          /* whole dots only (Screen > Picture look) */
    int p = ((2 * x + 1) * m * 4 + n / 2) / n - 4; p = (p + 1) >> 1; if (p < 0) p = 0;   /* in quarters, dot middles on dot middles */
    if (p > (m - 1) * 4) p = (m - 1) * 4;
    *w = p & 3; return p >> 2;
}
static void str_make(rowjob *j, int pw, int ph, int w) {
    int key = w | mn.sharp << 12; if (j->kp == pw && j->kh == ph && j->kw == key) return;
    j->kp = pw; j->kh = ph; j->kw = key; memset(j->xn, 0, sizeof j->xn); int q, c;
    for (int y = 0; y < 240; y++) { q = from_(y, 240, ph, &c); j->ys[y] = (uint8_t)q; j->yw[y] = (uint8_t)c; }
    for (int x = 0; x < w; x++) { q = from_(x, w, pw, &c); int n = j->xn[c]++; j->xd[c][n] = (uint16_t)x; j->xs[c][n] = (uint16_t)q; }
}
static inline uint32_t mid2(uint32_t a, uint32_t b) { return (a & b) + (((a ^ b) & 0xF7DEF7DEu) >> 1); }   /* two dots at once, half and half */
static void row_wide(const rowjob *j, const uint16_t *in, uint16_t *o) {
    const uint16_t *d = j->xd[0], *q = j->xs[0]; int n = j->xn[0];
    for (int i = 0; i < n; i++) o[d[i]] = in[q[i]];
    d = j->xd[1]; q = j->xs[1]; n = j->xn[1]; for (int i = 0; i < n; i++) { uint32_t a = in[q[i]], b = in[q[i] + 1]; o[d[i]] = (uint16_t)mid2(a, mid2(a, b)); }
    d = j->xd[2]; q = j->xs[2]; n = j->xn[2]; for (int i = 0; i < n; i++) { uint32_t a = in[q[i]], b = in[q[i] + 1]; o[d[i]] = (uint16_t)mid2(a, b); }
    d = j->xd[3]; q = j->xs[3]; n = j->xn[3]; for (int i = 0; i < n; i++) { uint32_t a = in[q[i]], b = in[q[i] + 1]; o[d[i]] = (uint16_t)mid2(b, mid2(a, b)); }
}
/* strip k of a stretched picture, all 16 rows; stops when *st is no longer want */
static void strip_str(const rowjob *j, int k, uint16_t (*px)[400], ds_vdp2_lines *l, const int *st, int want) {
    uint32_t t[2][200]; uint16_t raw[352]; int have[2] = { -1, -1 };
    for (int q = 0; q < 16 && (!st || __atomic_load_n(st, __ATOMIC_RELAXED) == want); q++) {
        int y = j->ys[k * 16 + q], c = j->yw[k * 16 + q];
        for (int r = y; r <= y + (c != 0); r++) if (have[r & 1] != r) { ds_vdp2_row565(j->f, r, raw, l); row_wide(j, raw, (uint16_t *)(void *)t[r & 1]); have[r & 1] = r; }
        const uint32_t *a = t[y & 1], *b = t[(y + 1) & 1]; uint32_t *o = (uint32_t *)(void *)px[q]; const int n = j->w / 2;
        if (c == 0) memcpy(o, a, (size_t)n * 4);
        else if (c == 2) for (int i = 0; i < n; i++) o[i] = mid2(a[i], b[i]);
        else { if (c == 3) { const uint32_t *z = a; a = b; b = z; } for (int i = 0; i < n; i++) o[i] = mid2(a[i], mid2(a[i], b[i])); }
    }
}
static void pic_size(int mode, int pw, int ph, int *w, int *h) { *w = mode == 1 ? 320 : mode == 2 ? 400 : pw; *h = mode ? 240 : ph; }
static void col_tall(const uint16_t *c, uint32_t *t, const uint8_t *at, const uint8_t *wt) {   /* one column to 240 dots, as split colours */
    const uint32_t M = 0x07E0F81F;
    for (int i = 0; i < 240; i++) {
        uint32_t a = c[at[i]], b = c[at[i] + 1]; a = (a | a << 16) & M; b = (b | b << 16) & M;
        t[i] = (((a << 5) + (b - a) * wt[i]) >> 5) & M;
    }
}
static void pic_stretch(const uint16_t *in, int pw, int ph, uint16_t *o, int w) {
    const uint32_t M = 0x07E0F81F;
    uint8_t at[240], wt[240]; static uint32_t tb[2][240]; int have[2] = { -1, -1 };      /* one user at a time: core 2, or core 0 without it */
    for (int i = 0; i < 240; i++) {                                  /* dot i from below; the picture's lowest row is dot 240 - ph */
        int p = ((2 * i + 1) * ph * 32 / 240 - 32) / 2; if (p < 0) p = 0; if (p > (ph - 1) * 32) p = (ph - 1) * 32;
        int q = p >> 5, f = p & 31; if (q >= ph - 1) { q = ph - 2; f = 32; }
        if (mn.sharp) { q = (2 * i + 1) * ph / 480; f = 0; if (q > ph - 2) { q = ph - 2; f = 32; } }
        at[i] = (uint8_t)(240 - ph + q); wt[i] = (uint8_t)f;
    }
    o += (400 - w) / 2 * 240;
    for (int x = 0; x < w; x++, o += 240) {
        int p = ((2 * x + 1) * pw * 32 / w - 32) / 2; if (p < 0) p = 0; if (p > (pw - 1) * 32) p = (pw - 1) * 32;
        int q = p >> 5; uint32_t f = p & 31; if (mn.sharp) { q = (2 * x + 1) * pw / (2 * w); f = 0; }
        for (int k = 0; k < 2; k++) { int c = q + k; if (c < pw && have[c & 1] != c) { col_tall(in + c * 240, tb[c & 1], at, wt); have[c & 1] = c; } }
        const uint32_t *a = tb[q & 1], *b = tb[(q + 1) & 1];
        if (!f) for (int i = 0; i < 240; i++) o[i] = (uint16_t)(a[i] | a[i] >> 16);
        else for (int i = 0; i < 240; i++) { uint32_t r = (((a[i] << 5) + (b[i] - a[i]) * f) >> 5) & M; o[i] = (uint16_t)(r | r >> 16); }
    }
}
/* core 2's side: the whole picture */
static void rows_do(rowjob *j, rowbuf *t) {
    int g = j->gen * ST_N, a, b, left = 15; uint8_t out[15] = { 0 };
    for (;;) {
        int k = __atomic_fetch_add(&j->next, 1, __ATOMIC_ACQ_REL);
        if (k >= 15) break;
        if (!st_move(j, k, g + ST_FREE, g + ST_CORE2)) continue;
        int y0 = strip_span(j, k, &a, &b);
        if (j->str) strip_str(j, k, t->px, &t->l, NULL, 0);
        else for (int q = a; q < b; q++) ds_vdp2_row565(j->f, y0 + q, t->px[q], &t->l);
        strip_out(j, k, t->px); out[k] = 1; left--; if (b > a) j->rows2 += (uint32_t)(b - a);
    }
    for (int late = 0; late < 2 && left; late++) for (int k = 0; k < 15; k++) {   /* what the helper handed in, then what it still holds */
        if (out[k]) continue;
        int y0 = strip_span(j, k, &a, &b), st = __atomic_load_n(&j->st[k], __ATOMIC_ACQUIRE) - g, mine = 0;
        if (st < ST_READY) {
            if (!late) continue;
            int q = b;                                                        /* from the last row up, until the helper is there after all */
            if (j->str) { strip_str(j, k, t->px, &t->l, NULL, 0); q = a; }
            while (q > a && __atomic_load_n(&j->st[k], __ATOMIC_ACQUIRE) - g < ST_READY) { q--; ds_vdp2_row565(j->f, y0 + q, t->px[q], &t->l); }
            for (int c = ST_FREE; q <= a && c < ST_READY && !mine; c++) mine = st_move(j, k, g + c, g + ST_CORE2);
            if (mine) j->late++; else st = __atomic_load_n(&j->st[k], __ATOMIC_ACQUIRE) - g;
        }
        strip_out(j, k, mine ? t->px : j->help[st - ST_READY]->hp[k]); out[k] = 1; left--;
        if (b > a) { if (mine) j->rows2 += (uint32_t)(b - a); else j->rows1[st - ST_READY] += (uint32_t)(b - a); }
    }
}
static int bst_move(rowjob *j, int k, int from, int to) { return __atomic_compare_exchange_n(&j->bst[k], &from, to, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE); }
/* the 3D shapes: core 2 and the helper on core 0 each take the next band of 32 rows. As with the strips, the helper draws into its own
 * copy and core 2 never waits: a band the game holds up is drawn by core 2 too, until either has it ready */
static void bands_do(rowjob *j) {
    int g = j->bgen * ST_N; uint8_t *fb = j->vs->vdp1fb; uint8_t out[BANDS] = { 0 };
    for (;;) {
        int k = __atomic_fetch_add(&j->bnext, 1, __ATOMIC_ACQ_REL);
        if (k >= j->bn) break;
        if (!bst_move(j, k, g + ST_FREE, g + ST_CORE2)) continue;
        ds_vdp1_draw_rows(j->vs, k * j->bh, k == j->bn - 1 ? 255 : k * j->bh + j->bh - 1, 0, 0, 0); out[k] = 1; j->bands[HELPERS]++;
    }
    for (int late = 0; late < 2; late++) for (int k = 0; k < j->bn; k++) {
        if (out[k]) continue;
        int st = __atomic_load_n(&j->bst[k], __ATOMIC_ACQUIRE);
        if (st != g + ST_READY) {
            if (!late) continue;
            if (ds_vdp1_draw_rows(j->vs, k * j->bh, k == j->bn - 1 ? 255 : k * j->bh + j->bh - 1, 0, &j->bst[k], st) && bst_move(j, k, st, g + ST_CORE2)) { out[k] = 1; j->bands[HELPERS]++; j->blate++; continue; }
            if (__atomic_load_n(&j->bst[k], __ATOMIC_ACQUIRE) != g + ST_READY) { late = 0; k = -1; continue; }   /* the helper has only just taken it: look again */
        }
        { size_t o = (size_t)(k * j->bh) * 1024, z = (k == j->bn - 1 ? 0x40000 - o : (size_t)j->bh * 1024); memcpy(fb + o, j->help[1]->fb + o, z); } out[k] = 1; j->bands[1]++;
    }
}
static void bands_help(helper_t *me) {
    rowjob *j = me->j;
    for (;;) {
        int k = __atomic_fetch_add(&j->bnext, 1, __ATOMIC_ACQ_REL);
        if (k >= j->bn) break;
        int g = __atomic_load_n(&j->bgen, __ATOMIC_ACQUIRE) * ST_N;
        if (!bst_move(j, k, g + ST_FREE, g + ST_HELPER)) continue;
        const int y0 = k * j->bh, y1 = k == j->bn - 1 ? 255 : y0 + j->bh - 1;
        memcpy(me->fb + y0 * 1024, j->vs->vdp1fb + y0 * 1024, (size_t)(y1 - y0 + 1) * 1024);        /* what the erase leaves standing */
        if (ds_vdp1_draw_rows(j->vs, y0, y1, me->fb, &j->bst[k], g + ST_HELPER)) bst_move(j, k, g + ST_HELPER, g + ST_READY);
    }
}
static void rows_helper(void *arg) {
    helper_t *me = arg; rowjob *j = me->j; const int h = me->h;
    while (!j->quit) {
        LightEvent_Wait(&me->go);
        if (h == 1 && !j->quit) bands_help(me);
        while (!j->quit) {
            int k = __atomic_fetch_add(&j->next, 1, __ATOMIC_ACQ_REL);
            if (k >= 15) break;
            int g = __atomic_load_n(&j->gen, __ATOMIC_ACQUIRE) * ST_N, a, b;
            if (!st_move(j, k, g + ST_FREE, g + ST_HELPER + h)) continue;
            int y0 = strip_span(j, k, &a, &b);
            if (j->str) strip_str(j, k, me->hp[k], &me->hl.l, &j->st[k], g + ST_HELPER + h);
            else for (int q = a; q < b && __atomic_load_n(&j->st[k], __ATOMIC_RELAXED) == g + ST_HELPER + h; q++) ds_vdp2_row565(j->f, y0 + q, me->hp[k][q], &me->hl.l);
            st_move(j, k, g + ST_HELPER + h, g + ST_READY + h);               /* refused when core 2 has made it meanwhile */
        }
    }
}
static void helpers_go(rowjob *j) { for (int h = 0; h < HELPERS; h++) if (j->help[h]) LightEvent_Signal(&j->help[h]->go); }
typedef struct {
    ds_sat *rs;                                    /* core 2's own video chips */
    uint8_t *j1vram, j1reg[0x20]; int j1draw;      /* newest VDP1 draw asked for */
    uint8_t *j2vram, *jcram, j2reg[0x200], j1now[0x20]; int j2ready;
    uint8_t p1[128], p2[128];                      /* pages of j1vram / j2vram that core 2 has not taken yet */
    uint16_t *out[4]; int back;                    /* the picture's buffers, shown in turn (the screen hardware reads them itself) */
    LightLock lock; LightEvent go; volatile int quit;
    Thread th; uint64_t ticks, tk1, tk2, tk3, tkc; uint32_t pics, frames, skipped, d1s;
    rowjob rj; int has_helper; ds_vdp2_frame f; rowbuf t2;
} vidthr;
static void vt_vdp1(void *ctx, ds_sat *s) {
    vidthr *v = ctx;
    LightLock_Lock(&v->lock);
    for (int q = 0; q < 128; q++) if (s->d1dirty[q]) { memcpy(v->j1vram + q * 4096, s->vdp1vram + q * 4096, 4096); v->p1[q] = 1; s->d1dirty[q] = 0; }   /* only the pages written since */
    memcpy(v->j1reg, s->vdp1reg, 0x20); v->j1draw = 1;
    LightLock_Unlock(&v->lock);
}
static void vt_frame(vidthr *v, ds_sat *s) {
    LightLock_Lock(&v->lock);
    for (int q = 0; q < 128; q++) if (s->d2dirty[q]) { memcpy(v->j2vram + q * 4096, s->vdp2vram + q * 4096, 4096); v->p2[q] = 1; s->d2dirty[q] = 0; }
    memcpy(v->jcram, s->cram, 0x1000); memcpy(v->j2reg, s->vdp2reg, 0x200); memcpy(v->j1now, s->vdp1reg, 0x20);
    v->j2ready = 1; v->frames++;
    LightLock_Unlock(&v->lock);
    LightEvent_Signal(&v->go);
}
static void vt_main(void *arg) {
    vidthr *v = arg;
    ds_sat *rs = v->rs;
    while (!v->quit) {
        LightEvent_Wait(&v->go);
        if (v->quit) break;
        u64 tc = svcGetSystemTick();
        LightLock_Lock(&v->lock);
        int d1 = v->j1draw, d2 = v->j2ready;
        if (d1) { for (int q = 0; q < 128; q++) if (v->p1[q]) { memcpy(rs->vdp1vram + q * 4096, v->j1vram + q * 4096, 4096); v->p1[q] = 0; } memcpy(rs->vdp1reg, v->j1reg, 0x20); v->j1draw = 0; }
        uint8_t reg1[0x20];
        if (d2) { for (int q = 0; q < 128; q++) if (v->p2[q]) { memcpy(rs->vdp2vram + q * 4096, v->j2vram + q * 4096, 4096); v->p2[q] = 0; } memcpy(rs->cram, v->jcram, 0x1000); memcpy(rs->vdp2reg, v->j2reg, 0x200); memcpy(reg1, v->j1now, 0x20); v->j2ready = 0; }
        LightLock_Unlock(&v->lock);
        v->tkc += svcGetSystemTick() - tc;
        u64 t0 = svcGetSystemTick();
        if (d1) {
            rowjob *j = &v->rj; j->vs = rs;
            { static uint32_t n0; uint32_t n = ds_v1n[2] + ds_v1n[3], d = n - n0; n0 = n; if (d > 100000) d = 0; j->bn = d > 150 ? 3 : BANDS; j->bh = d > 150 ? 80 : 32; }   /* by the last picture's count */
            { int g = (j->bgen + 1) & 0xFFFFFF; __atomic_store_n(&j->bgen, g, __ATOMIC_RELEASE); for (int k = 0; k < BANDS; k++) __atomic_store_n(&j->bst[k], g * ST_N + ST_FREE, __ATOMIC_RELEASE); }
            __atomic_store_n(&j->bnext, 0, __ATOMIC_RELEASE);
            if (j->help[1]) LightEvent_Signal(&j->help[1]->go);
            bands_do(j);
            __atomic_store_n(&j->bnext, CLOSED, __ATOMIC_RELEASE); v->d1s++;
        }
        u64 ta = svcGetSystemTick(); v->tk1 += ta - t0;
        if (d2) {
            memcpy(rs->vdp1reg, reg1, 0x20);
            /* the rows go straight to the screen image, shared with the helper on core 1 */
            static int lw[4], lh[4], lg[4]; static unsigned swap;
            ds_vdp2_frame *fp = &v->f;
            int pw, ph; ds_vdp2_begin(rs, fp, &pw, &ph);
            uint16_t *o = v->out[v->back];
            int hh = ph > 240 ? 240 : ph, w, h, bg = __atomic_load_n(&bord_gen, __ATOMIC_ACQUIRE); pic_size(mn.pic, pw, hh, &w, &h);
            int str = w != pw || h != hh;
            if (lw[v->back] != w || lh[v->back] != h || lg[v->back] != bg + 1) { bord_put(o, w); lw[v->back] = w; lh[v->back] = h; lg[v->back] = bg + 1; }   /* the border only changes with the size, or when another is chosen */
            rowjob *j = &v->rj;
            if (str) str_make(j, pw, hh, w);
            j->f = fp; j->o = o; j->str = str; j->w = w; j->ox = (400 - w) / 2; j->oy = (240 - h) / 2; j->hh = h;
            { int g = (j->gen + 1) & 0xFFFFFF; __atomic_store_n(&j->gen, g, __ATOMIC_RELEASE); for (int k = 0; k < 15; k++) __atomic_store_n(&j->st[k], g * ST_N + ST_FREE, __ATOMIC_RELEASE); }
            __atomic_store_n(&j->next, 0, __ATOMIC_RELEASE);
            helpers_go(j);
            rows_do(j, &v->t2);
            out_flush(o);
            __atomic_store_n(&j->next, CLOSED, __ATOMIC_RELEASE);
            u64 tb = svcGetSystemTick(); v->tk2 += tb - ta; ta = tb;
            /* shown from here, at the screen's next refresh: RGB565, 2D, from the application's memory (as libctru's gfx presents) */
            swap ^= 1; gspPresentBuffer(GSP_SCREEN_TOP, swap, o, o, 240 * 2, GSP_RGB565_OES | BIT(6) | BIT(8));
            v->tk3 += svcGetSystemTick() - ta;
            v->back = (v->back + 1) & 3; v->pics++;
        }
        v->ticks += svcGetSystemTick() - t0;
    }
}
static void vt_free(vidthr *v) {
    if (!v) return;
    if (v->th) { v->quit = 1; LightEvent_Signal(&v->go); threadJoin(v->th, U64_MAX); threadFree(v->th); }
    v->rj.quit = 1; helpers_go(&v->rj);
    for (int h = 0; h < HELPERS; h++) if (v->rj.help[h]) { threadJoin(v->rj.help[h]->th, U64_MAX); threadFree(v->rj.help[h]->th); free(v->rj.help[h]->fb); free(v->rj.help[h]); }
    if (v->rs) { free(v->rs->vdp1vram); free(v->rs->vdp1fb); free(v->rs->vdp2vram); free(v->rs->cram); free(v->rs); }
    free(v->j1vram); free(v->j2vram); free(v->jcram); gspWaitForVBlank(); for (int q = 0; q < 4; q++) if (v->out[q]) linearFree(v->out[q]);
    free(v);
}
static vidthr *vt_new(ds_sat *s) {
    vidthr *v = calloc(1, sizeof *v);
    if (!v) return NULL;
    v->rs = calloc(1, sizeof *v->rs);
    v->j1vram = malloc(0x80000); v->j2vram = malloc(0x80000); v->jcram = malloc(0x1000);
    int outs = 1; for (int q = 0; q < 4; q++) { v->out[q] = linearAlloc(400 * 240 * 2); if (v->out[q]) memset(v->out[q], 0, 400 * 240 * 2); else outs = 0; }
    if (v->rs) { v->rs->vdp1vram = calloc(1, 0x80000); v->rs->vdp1fb = calloc(1, 0x40000); v->rs->vdp2vram = calloc(1, 0x80000); v->rs->cram = calloc(1, 0x1000); }
    if (!v->rs || !v->rs->vdp1vram || !v->rs->vdp1fb || !v->rs->vdp2vram || !v->rs->cram || !v->j1vram || !v->j2vram || !v->jcram || !outs) { vt_free(v); return NULL; }
    memcpy(v->rs->vdp1fb, s->vdp1fb, 0x40000);
    LightLock_Init(&v->lock); LightEvent_Init(&v->go, RESET_ONESHOT);
    s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    v->rs->clock = (uint64_t (*)(void))svcGetSystemTick;   /* test timing of the rows (core 2 and the helper) */
    v->rj.next = v->rj.bnext = CLOSED;
    APT_SetAppCpuTimeLimit(80);
    for (int h = 0; h < HELPERS; h++) {   /* 0: core 1, after the sound; 1: core 0, in the time the game leaves (it sleeps over half of each frame in 3D rooms) */
        helper_t *p = calloc(1, sizeof *p); if (!p) continue;
        if (h) { p->fb = malloc(0x40000); if (!p->fb) { free(p); continue; } }
        p->j = &v->rj; p->h = h; LightEvent_Init(&p->go, RESET_ONESHOT);
        p->th = threadCreate(rows_helper, p, 0x8000, prio + 1 < 0x3F ? prio + 1 : 0x3F, h ? 0 : 1, false);
        if (p->th) { v->rj.help[h] = p; v->has_helper = 1; } else { free(p->fb); free(p); }
    }
    v->th = threadCreate(vt_main, v, 0x8000, prio, 2, false);
    if (!v->th) { vt_free(v); return NULL; }
    s->vdp1_ctx = v; s->vdp1_hook = vt_vdp1;
    return v;
}
/* ---- the sound: the SCSP's 44100 Hz stereo output goes to the 3DS DSP in chunks of 1024 samples (needs sdmc:/3ds/dspfirm.cdc).
 * New 3DS: the 68000 and the SCSP run on core 1 in real time, paced by the DSP (music keeps its tempo while the game is slow;
 * the game's side still runs at its own speed). Otherwise they run with the game, and gaps come when it is slow. */
enum { CH = 1024, NB = 8 };
typedef struct {
    ds_sat *s; ndspWaveBuf wb[NB]; int16_t *wmem; int ok, wfill, wcur; uint32_t drop, dry, rests; int peak;
    LightLock lock; Thread th; volatile int quit; uint64_t ticks, slices;
} sndout;
static sndout so;
static uint32_t lk_n, lk_wait; static uint64_t lk_t;   /* test: the game's side (core 0) taking the sound lock: times, times it had to wait, time waited */
static void so_lockfn(void *ctx, int on) {
    if (!on) { LightLock_Unlock((LightLock *)ctx); return; }
    if (svcGetProcessorID() != 0) { LightLock_Lock((LightLock *)ctx); return; }
    lk_n++;
    if (LightLock_TryLock((LightLock *)ctx) == 0) return;
    u64 t0 = svcGetSystemTick(); LightLock_Lock((LightLock *)ctx); lk_t += svcGetSystemTick() - t0; lk_wait++;
}
static int so_queued(void) { int n = 0; for (int q = 0; q < NB; q++) if (so.wb[q].status == NDSP_WBUF_QUEUED || so.wb[q].status == NDSP_WBUF_PLAYING) n++; return n; }
static void so_pump(void) {   /* the samples made so far, in 1024-sample chunks, to whichever buffer the DSP is done with */
    ds_sat *s = so.s;
    while (s->aud_r != s->aud_w) {
        if (!so.ok) { s->aud_r = s->aud_w; break; }
        if (so.wfill == 0) {
            int f = -1; for (int q = 0; q < NB; q++) { int b = (so.wcur + q) % NB; if (so.wb[b].status == NDSP_WBUF_DONE || so.wb[b].status == NDSP_WBUF_FREE) { f = b; break; } }
            if (f < 0) { so.drop += s->aud_w - s->aud_r; s->aud_r = s->aud_w; break; }   /* all queued: ahead of real time */
            so.wcur = f;
        }
        int16_t *o = so.wmem + so.wcur * CH * 2;
        while (so.wfill < CH && s->aud_r != s->aud_w) { uint32_t q = s->aud_r & 8191; o[so.wfill * 2] = s->aud_buf[q * 2]; o[so.wfill * 2 + 1] = s->aud_buf[q * 2 + 1]; { int a = o[so.wfill * 2] < 0 ? -o[so.wfill * 2] : o[so.wfill * 2]; if (a > so.peak) so.peak = a; } so.wfill++; s->aud_r++; }
        if (so.wfill == CH) { DSP_FlushDataCache(o, CH * 4); ndspChnWaveBufAdd(0, &so.wb[so.wcur]); so.wfill = 0; so.wcur = (so.wcur + 1) % NB; }
    }
}
static void so_volume(int v) { if (!so.ok) return; float g = v / 10.0f, mix[12] = { g, g }; ndspChnSetMix(0, mix); }   /* 0..10 */
static void so_pause(int on) { if (so.ok) ndspChnSetPaused(0, on != 0); }   /* the sound thread stops by itself: it only makes what the DSP has played */
static void so_main(void *arg) {   /* core 1: keep 5 chunks (~116 ms) queued at the DSP, making sound slice by slice (3 / 70 ms crackled on a real New 3DS: core 1 is shared with the system) */
    (void)arg;
    while (!so.quit) {
        { int qn = so_queued(); if (qn >= 5) { svcSleepThread(2000000); continue; } if (qn == 0 && so.slices) so.dry++;
          if (qn <= 1 && so.slices > 200) { extern volatile int ds_dsp_rest; static int len; static u64 till; u64 now = svcGetSystemTick(); if (ds_dsp_rest <= 0) { so.rests++; len = now < till && len ? (len < 44100 * 64 ? len * 2 : len) : 44100; } ds_dsp_rest = len; till = now + (u64)SYSCLOCK_ARM11 * (u64)(len / 44100 + 10); } }   /* nearly out of sound: a second without the reverb, to catch up; needed again within 10 s: twice as long each time, so it does not flutter */   /* 0 queued: the DSP ran out (a gap) */
        u64 t0 = svcGetSystemTick();
        for (int i = 0; i < 8; i++) ds_sat_sound(so.s);
        so_pump();
        so.ticks += svcGetSystemTick() - t0; so.slices += 8;
    }
}
static void so_start(ds_sat *s, FILE *slog) {
    memset(&so, 0, sizeof so); so.s = s;
    if (R_SUCCEEDED(ndspInit())) {
        so.wmem = linearAlloc(NB * CH * 4);
        if (so.wmem) {
            so.ok = 1;
            ndspSetOutputMode(NDSP_OUTPUT_STEREO);
            ndspChnReset(0); ndspChnSetInterp(0, NDSP_INTERP_LINEAR); ndspChnSetRate(0, 44100.0f); ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
            float mix[12] = { 1.0f, 1.0f }; ndspChnSetMix(0, mix);
            for (int i = 0; i < NB; i++) { so.wb[i].data_vaddr = so.wmem + i * CH * 2; so.wb[i].nsamples = CH; so.wb[i].status = NDSP_WBUF_DONE; }
        } else ndspExit();
    }
    const char *where = "with the game (core 0)";
#ifdef DS_ENHANCED
    if (so.ok) {
        LightLock_Init(&so.lock);
        APT_SetAppCpuTimeLimit(80);
        s->snd_lock = so_lockfn; s->snd_lock_ctx = &so.lock; s->snd_ext = 1;
        s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        so.th = threadCreate(so_main, NULL, 0x8000, prio > 0x19 ? prio - 1 : prio, 1, false);
        if (so.th) where = "real time on core 1"; else s->snd_ext = 0;
    }
#endif
    if (slog) fprintf(slog, "sound output: %s\n", so.ok ? where : "off (ndspInit failed: is sdmc:/3ds/dspfirm.cdc there?)");
}
static void so_stop(void) {
    if (so.th) { so.quit = 1; threadJoin(so.th, U64_MAX); threadFree(so.th); so.th = NULL; so.s->snd_ext = 0; }
    if (so.ok) { ndspChnWaveBufClear(0); ndspExit(); linearFree(so.wmem); so.ok = 0; }
}

/* ---- the test log, written to the SD card by a background thread on core 1 ----
 * On a real 3DS each SD write stops the thread that makes it for a quarter to half a second, which showed as a hitch every
 * ~10 s (movies looked choppy). The game's side now only copies text into a 256 KB ring; the thread writes it out. If the ring
 * is full the newest text is dropped (counted, noted at the end). */
#define LG_N (256 * 1024)
static char lg_buf[LG_N];
typedef struct { FILE *f; const char *path; volatile int want; int begun; volatile uint32_t head, tail; uint32_t lost; LightLock lock; Thread th; volatile int quit; } logring;
static logring lg;
static _READ_WRITE_RETURN_TYPE lg_write(void *ck, const char *p, _READ_WRITE_BUFSIZE_TYPE n_) {
    int n = (int)n_;
    (void)ck; LightLock_Lock(&lg.lock);
    for (int i = 0; i < n; i++) { uint32_t nh = (lg.head + 1) % LG_N; if (nh == lg.tail) { lg.lost += (uint32_t)(n - i); break; } lg_buf[lg.head] = p[i]; lg.head = nh; }
    LightLock_Unlock(&lg.lock); return n;
}
static void lg_drain(void) {
    int want = __atomic_load_n(&lg.want, __ATOMIC_ACQUIRE);    /* read first: what was logged before it was turned off is in the ring by now */
    if (want && !lg.f) { lg.f = fopen(lg.path, lg.begun ? "a" : "w"); if (lg.f) lg.begun = 1; }      /* on again in the same run: goes on in the same file */
    for (;;) {
        uint32_t h = __atomic_load_n(&lg.head, __ATOMIC_ACQUIRE), t = lg.tail; if (h == t) break;
        uint32_t n = h > t ? h - t : LG_N - t; if (lg.f) fwrite(lg_buf + t, 1, n, lg.f);
        LightLock_Lock(&lg.lock); lg.tail = (t + n) % LG_N; LightLock_Unlock(&lg.lock);
    }
    if (lg.f) fflush(lg.f);
    if (!want && lg.f) { fclose(lg.f); lg.f = NULL; }
}
/* the menu's settings (sound, frame skip): written by the log's thread, so the game never waits for the card */
#define SET_FILE "sdmc:/3ds/ds/settings.txt"
static volatile int set_due;
static void set_write(void) {
    if (!__atomic_exchange_n(&set_due, 0, __ATOMIC_ACQ_REL)) return;
    FILE *f = fopen(SET_FILE, "w"); if (!f) return;
    fprintf(f, "sound %d\nframeskip %d\nload %d\npicture %d\nborder %d\nlook %d\nsharp %d\ncolor %d\nhidemenu %d\nfast %d\nreverb %d\nsatlog %d\nopen %d\nbuttons", mn.vol, mn.fs, mn.load, mn.pic, mn.bord, mn.back, mn.sharp, mn.col, mn.hide, mn.fast, mn.echo, mn.log, menu_page());
    for (int i = 0; i < KEYS; i++) fprintf(f, " %d", mn.key[i]);
    fprintf(f, "\n"); fclose(f);
}
static void set_read(void) {                                        /* a line that is missing (older files) or out of bounds keeps the standard */
    mn.vol = 10; mn.fs = 1; mn.load = 3; mn.pic = mn.bord = mn.back = mn.sharp = mn.col = mn.hide = mn.fast = 0; mn.echo = mn.log = 1; menu_keys_std();      /* frame skip starts off (the owner's choice) */
    static int page0; page0 = 0; struct { const char *n; int *v, most; } t[] = { { "sound", &mn.vol, 10 }, { "frameskip", &mn.fs, 4 }, { "load", &mn.load, 4 }, { "picture", &mn.pic, 2 }, { "border", &mn.bord, 2 }, { "look", &mn.back, MENU_PICS + 1 },
        { "sharp", &mn.sharp, 1 }, { "color", &mn.col, MENU_COLS - 1 }, { "hidemenu", &mn.hide, 5 }, { "fast", &mn.fast, 4 }, { "reverb", &mn.echo, 1 }, { "satlog", &mn.log, 1 }, { "open", &page0, 1 } };
    FILE *f = fopen(SET_FILE, "r"); if (!f) return;
    char w[16]; int v;
    while (fscanf(f, "%15s", w) == 1) {
        if (!strcmp(w, "buttons")) { for (int i = 0; i < KEYS && fscanf(f, "%d", &v) == 1; i++) if (v >= 0 && v < FN_N) mn.key[i] = (uint8_t)v; continue; }
        if (fscanf(f, "%d", &v) != 1) continue;
        for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if (!strcmp(w, t[i].n) && v >= 0 && v <= t[i].most) *t[i].v = v;
    }
    fclose(f); menu_open(page0);
}
/* ---- saved games: the Saturn's 32 KB backup memory as a file ----
 * A save is written to a new file first and only then takes the old one's place; the one before is kept as backup.bkr.old. So a
 * power cut or a full card never costs the saves that were there. */
#define BUP_FILE "sdmc:/3ds/ds/backup.bkr"
static int bup_get(const char *fn, uint8_t *m) {                      /* 1 = a good one was read, 0 = no such file, -1 = not a backup memory */
    FILE *f = fopen(fn, "rb"); if (!f) return 0;
    static uint8_t b[0x10001]; size_t n = fread(b, 1, sizeof b, f); fclose(f);
    if (n == 0x10000) for (int i = 0; i < BUP_SIZE; i++) b[i] = b[i * 2 + 1];        /* some emulators keep the unused even bytes too */
    else if (n != BUP_SIZE) return -1;
    if (!ds_bup_formatted(b)) return -1;
    memcpy(m, b, BUP_SIZE); return 1;
}
static void bup_load(ds_sat *s) {
    int r = bup_get(BUP_FILE, s->bram); const char *from = BUP_FILE;
    if (r < 0) { remove(BUP_FILE ".bad"); rename(BUP_FILE, BUP_FILE ".bad"); }        /* never written over: kept aside */
    if (r <= 0) { r = bup_get(from = BUP_FILE ".new", s->bram); if (r <= 0) r = bup_get(from = BUP_FILE ".old", s->bram); }
    if (r <= 0) { r = bup_get(from = "sdmc:/ds/backup.bkr", s->bram); if (r <= 0) r = bup_get(from = "sdmc:/ds/backup.bkr.old", s->bram); }   /* the old place, if they could not be moved */
    if (r > 0) ds_sat_logf(s, "saved games: %s, %d", strrchr(from, '/') + 1, ds_bup_list(s->bram, "", NULL, 0)); else ds_sat_logf(s, "saved games: none yet");
}
static int bup_store(void *ctx, const uint8_t *m) {
    (void)ctx; FILE *f = fopen(BUP_FILE ".new", "wb"); if (!f) return 0;
    int ok = fwrite(m, 1, BUP_SIZE, f) == BUP_SIZE; if (fclose(f)) ok = 0;
    static uint8_t chk[BUP_SIZE]; if (!ok || bup_get(BUP_FILE ".new", chk) != 1 || memcmp(chk, m, BUP_SIZE)) return 0;   /* read back before it counts */
    remove(BUP_FILE ".old"); rename(BUP_FILE, BUP_FILE ".old"); if (rename(BUP_FILE ".new", BUP_FILE)) return 0;
    return bup_get(BUP_FILE, chk) == 1 && !memcmp(chk, m, BUP_SIZE);     /* and it is there under its own name */
}
/* ---- save states: sd:/3ds/ds/state1.dss .. state3.dss (about 4.5 MB each) ---- */
static void st_name(char *fn, size_t n, int k, const char *end) { snprintf(fn, n, "sdmc:/3ds/ds/state%d.dss%s", k + 1, end); }
static uint32_t now_minutes(void) { time_t t = time(NULL); struct tm *q = localtime(&t); if (!q) return 0; uint8_t d[6] = { (uint8_t)(q->tm_year - 80), (uint8_t)(q->tm_mon + 1), (uint8_t)q->tm_mday, (uint8_t)q->tm_hour, (uint8_t)q->tm_min, 0 }; return ds_bup_minutes(d); }
/* a state's small picture: kept behind the state itself in the file, so states with and without one load the same, in older builds too */
enum { TH_LEN = 8 + TH_W * TH_H * 2 };
static uint8_t th_buf[TH_LEN];
static void th_make(const uint16_t *o) {                            /* from the top screen's picture (400 x 240, turned) */
    memcpy(th_buf, "DSPV", 4); th_buf[4] = TH_W; th_buf[5] = TH_H; th_buf[6] = th_buf[7] = 0;
    for (int y = 0; y < TH_H; y++) for (int x = 0; x < TH_W; x++) {
        int r = 0, g = 0, b = 0, n = 0;
        for (int u = x * 400 / TH_W; u < (x + 1) * 400 / TH_W; u++) for (int v = y * 240 / TH_H; v < (y + 1) * 240 / TH_H; v++) { uint16_t c = o[u * 240 + 239 - v]; r += c >> 11; g += c >> 5 & 63; b += c & 31; n++; }
        uint16_t c = (uint16_t)((r / n) << 11 | (g / n) << 5 | b / n); memcpy(th_buf + 8 + (y * TH_W + x) * 2, &c, 2);
    }
}
static void st_look(void) {
    for (int k = 0; k < 3; k++) { char fn[48]; st_name(fn, sizeof fn, k, ""); uint8_t h[DS_STATE_HEAD]; mn.st_have[k] = 0; FILE *f = fopen(fn, "rb"); if (!f) continue;
        mn.st_have[k] = fread(h, 1, sizeof h, f) == sizeof h && ds_sat_state_head(h, &mn.st_date[k]) ? 1 : 2;
        uint8_t t[8]; mn.st_pic[k] = mn.st_have[k] == 1 && !fseek(f, (long)ds_sat_state_size(), SEEK_SET) && fread(t, 1, 8, f) == 8 && !memcmp(t, "DSPV", 4) && t[4] == TH_W && t[5] == TH_H && fread(mn.st_th[k], 2, TH_W * TH_H, f) == TH_W * TH_H;
        fclose(f); }
}
static int st_save(ds_sat *s, int k) {
    uint32_t n = ds_sat_state_size(); uint8_t *b = malloc(n); if (!b) return 0;
    if (s->snd_lock) s->snd_lock(s->snd_lock_ctx, 1);
    ds_sat_state_get(s, b, now_minutes());
    if (s->snd_lock) s->snd_lock(s->snd_lock_ctx, 0);
    char fn[48], nw[48]; st_name(fn, sizeof fn, k, ""); st_name(nw, sizeof nw, k, ".new");
    FILE *f = fopen(nw, "wb"); int ok = f != NULL;
    if (f) { setvbuf(f, NULL, _IONBF, 0); for (uint32_t o = 0; ok && o < n; o += 0x40000) { uint32_t c = n - o < 0x40000 ? n - o : 0x40000; ok = fwrite(b + o, 1, c, f) == c; } if (ok) ok = fwrite(th_buf, 1, TH_LEN, f) == TH_LEN; if (fclose(f)) ok = 0; }
    free(b); if (!ok) { remove(nw); return 0; }
    remove(fn); if (rename(nw, fn)) return 0;                            /* the old state goes only once the new one is whole */
    f = fopen(fn, "rb"); long sz = -1; if (f) { if (!fseek(f, 0, SEEK_END)) sz = ftell(f); fclose(f); }
    ds_sat_logf(s, "%s on the card: %ld bytes", fn, sz); return sz == (long)n + TH_LEN;   /* it is there under its own name, whole */
}
static int st_load(ds_sat *s, int k) {
    uint32_t n = ds_sat_state_size(); uint8_t *b = malloc(n); if (!b) return 0;
    char fn[48]; st_name(fn, sizeof fn, k, ""); FILE *f = fopen(fn, "rb"); int ok = 0;
    if (f) { setvbuf(f, NULL, _IONBF, 0); ok = fread(b, 1, n, f) == n; fclose(f); }
    if (ok) { if (s->snd_lock) s->snd_lock(s->snd_lock_ctx, 1);
        void (*lk)(void *, int) = s->snd_lock; void *lc = s->snd_lock_ctx; ok = ds_sat_state_put(s, b, n);
        if (lk) lk(lc, 0); }
    free(b); return ok;
}
/* the menu goes away and leaves its picture alone when it was not touched for the time chosen (Screen > Hide menu) */
static u64 bot_seen;
static void bot_wake(void) { bot_seen = svcGetSystemTick(); if (mn.hidden) { mn.hidden = 0; menu_redraw(); } }
static void bot_idle(void) {
    static const int sec[6] = { 0, 15, 30, 60, 120, 300 };
    if (menu_page() == 1 || menu_page() == 2) bot_seen = svcGetSystemTick();                                 /* the party is there to be looked at: it stays */
    if (!mn.hidden && mn.hide && svcGetSystemTick() - bot_seen > (u64)SYSCLOCK_ARM11 * sec[mn.hide]) { mn.hidden = 1; menu_redraw(); }
}
/* the player's buttons as the Saturn pad (Buttons in the menu); fast forward and the menu's sections are on buttons too */
static const u32 key_of[KEYS] = { KEY_A, KEY_B, KEY_X, KEY_Y, KEY_L, KEY_R, KEY_ZL, KEY_ZR, KEY_START, KEY_CSTICK_UP | KEY_CSTICK_DOWN | KEY_CSTICK_LEFT | KEY_CSTICK_RIGHT };
static int key_fn(u32 h, int fn) { for (int i = 0; i < KEYS; i++) if (mn.key[i] == fn && (h & key_of[i])) return 1; return 0; }
static uint16_t key_pad(u32 h) {
    static const uint16_t sp[9] = { SP_A, SP_B, SP_C, SP_X, SP_Y, SP_Z, SP_L, SP_R, SP_START }; uint16_t pad = 0;
    if (h & KEY_SELECT) { if (h & KEY_ZL) pad |= SP_Y; if (h & KEY_ZR) pad |= SP_Z; h &= ~(u32)(KEY_L | KEY_R | KEY_ZL | KEY_ZR); }      /* SELECT with these is taken */
    else { if (h & KEY_UP) pad |= SP_UP; if (h & KEY_DOWN) pad |= SP_DOWN; if (h & KEY_LEFT) pad |= SP_LEFT; if (h & KEY_RIGHT) pad |= SP_RIGHT; }
    for (int i = 0; i < KEYS; i++) if (mn.key[i] < 9 && (h & key_of[i])) pad |= sp[mn.key[i]];
    return pad;
}
static int key_test(void) {                                         /* TEST: the standard layout against the fixed one of the builds before 15, all buttons mixed; how many differ */
    uint8_t keep[KEYS]; memcpy(keep, mn.key, sizeof keep); menu_keys_std(); u32 r = 1; int bad = 0;
    for (int i = 0; i < 200000; i++) {
        r ^= r << 13; r ^= r >> 17; r ^= r << 5; u32 h = r; uint16_t pad = 0; if (i & 1) h &= ~(u32)KEY_SELECT;
        if (h & KEY_A) pad |= SP_A; if (h & KEY_B) pad |= SP_B; if (h & KEY_X) pad |= SP_C; if (h & KEY_START) pad |= SP_START; if (h & KEY_Y) pad |= SP_X;
        if (h & KEY_SELECT) { if (h & KEY_ZL) pad |= SP_Y; if (h & KEY_ZR) pad |= SP_Z; }
        else { if (h & KEY_UP) pad |= SP_UP; if (h & KEY_DOWN) pad |= SP_DOWN; if (h & KEY_LEFT) pad |= SP_LEFT; if (h & KEY_RIGHT) pad |= SP_RIGHT; if (h & KEY_L) pad |= SP_L; if (h & KEY_R) pad |= SP_R; }
        if (pad != key_pad(h) || key_fn(h, FN_PREV) != !!(h & KEY_ZL) || key_fn(h, FN_NEXT) != !!(h & KEY_ZR)) bad++;
    }
    mn.key[0] = FN_B; mn.key[7] = FN_Z; if (key_pad(KEY_A) != SP_B || key_pad(KEY_ZR) != SP_Z || key_fn(KEY_ZR, FN_NEXT) || !key_fn(KEY_CSTICK_LEFT, FN_FAST)) bad++;      /* and two changed ones */
    memcpy(mn.key, keep, sizeof keep); return bad;
}
static void bot_flush(void) { u16 fw, fh; u8 *bf = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &fw, &fh); GSPGPU_FlushDataCache(bf, 320 * 240 * 2); }
static void lg_main(void *arg) { (void)arg; while (!lg.quit) { svcSleepThread(500000000); lg_drain(); if (set_due) set_write(); } }
static int lg_close(void *ck) {
    (void)ck; if (lg.th) { lg.quit = 1; threadJoin(lg.th, U64_MAX); threadFree(lg.th); lg.th = NULL; }
    lg_drain(); if (lg.lost && lg.f) fprintf(lg.f, "(log: %lu bytes dropped, the ring was full)\n", (unsigned long)lg.lost);
    if (lg.f) fclose(lg.f); lg.f = NULL; return 0;
}
/* the log's text goes in here; on = 0: no file yet (Options > Satlog is off). The thread runs either way: it also writes the settings */
static FILE *lg_open(const char *path, int on) {
    lg.path = path; lg.f = NULL; lg.begun = 0; lg.want = on; lg.head = lg.tail = 0; lg.lost = 0; lg.quit = 0; LightLock_Init(&lg.lock);
    lg_drain();                                                /* makes the file now when it is wanted */
    FILE *c = funopen(NULL, NULL, lg_write, NULL, lg_close); if (!c) { if (lg.f) fclose(lg.f); lg.f = NULL; return NULL; }
    s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    lg.th = threadCreate(lg_main, NULL, 0x4000, prio + 2 < 0x3F ? prio + 2 : 0x3F, 1, false);
    if (!lg.th) lg.th = threadCreate(lg_main, NULL, 0x4000, 0x3F, 0, false);   /* Old 3DS without core 1 for us: core 0, lowest */
    return c;
}

/* ---- the disc read ahead into memory by a thread on core 1 (below the sound there): 16 MB on the New 3DS, 4 MB on the Old */
typedef struct { ds_disc *d; LightLock lock; Thread th; volatile int quit; } discahead;
static discahead da;
static void da_lockfn(void *ctx, int on) { if (on) LightLock_Lock((LightLock *)ctx); else LightLock_Unlock((LightLock *)ctx); }
static void da_main(void *arg) { (void)arg; while (!da.quit) { if (!ds_disc_fill(da.d)) svcSleepThread(8000000); } }
static void da_start(ds_disc *d, FILE *slog) {
    if (da.th || !d) return;
    memset(&da, 0, sizeof da); da.d = d; LightLock_Init(&da.lock);
    const char *how = "off (no memory)";
#ifdef DS_ENHANCED
    enum { DA_N = 8192 };   /* 16 MB, about 55 seconds of the CD (the New 3DS has the memory) */
#else
    enum { DA_N = 2048 };   /* 4 MB, about 13 seconds */
#endif
    if (ds_disc_cache_on(d, DA_N, da_lockfn, &da.lock)) {
#ifdef DS_ENHANCED
        APT_SetAppCpuTimeLimit(80);
        s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        da.th = threadCreate(da_main, NULL, 0x4000, prio + 1 < 0x3F ? prio + 1 : 0x3F, 1, false);
#else
        s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        da.th = threadCreate(da_main, NULL, 0x4000, prio + 1 < 0x3F ? prio + 1 : 0x3F, 0, false);   /* Old 3DS: core 0, below the game (it mostly waits on the card) */
#endif
        how = da.th ? (DA_N == 8192 ? "16 MB kept ahead of the game by a background thread" : "4 MB kept ahead of the game by a background thread") : "thread not available (the game reads it itself)";
    }
    if (slog) fprintf(slog, "disc read-ahead: %s\n", how);
}
static void da_stop(void) { if (da.th) { da.quit = 1; threadJoin(da.th, U64_MAX); threadFree(da.th); da.th = NULL; } }

/* TEST: the snapshots in sdmc:/3ds/ds/satscene0..9.bin drawn on this core alone, ms a picture; and by bands against in one go */
static void scene_test(ds_sat *s) {
    static ds_vdp2_frame f; static ds_vdp2_lines t; static uint16_t px[352]; const double q = SYSCLOCK_ARM11 / 1000.0;
    uint8_t *k = malloc(0x80000 * 2 + 0x40000 + 0x1000 + 0x220); if (!k) return;
    uint8_t *k2 = k + 0x80000, *kf = k2 + 0x80000, *kc = kf + 0x40000, *kr = kc + 0x1000, *k1 = kr + 0x200;
    memcpy(k, s->vdp1vram, 0x80000); memcpy(k2, s->vdp2vram, 0x80000); memcpy(kf, s->vdp1fb, 0x40000); memcpy(kc, s->cram, 0x1000); memcpy(kr, s->vdp2reg, 0x200); memcpy(k1, s->vdp1reg, 0x20);
    for (int n = 0; n < 10; n++) {
        char fn[48]; snprintf(fn, sizeof fn, "sdmc:/3ds/ds/satscene%d.bin", n); FILE *fp = fopen(fn, "rb"); if (!fp) continue;
        size_t g = fread(s->vdp2reg, 1, 0x200, fp); g += fread(s->cram, 1, 0x1000, fp); g += fread(s->vdp2vram, 1, 0x80000, fp); g += fread(s->vdp1reg, 1, 0x20, fp); g += fread(s->vdp1vram, 1, 0x80000, fp); fclose(fp);
        if (g != 0x200 + 0x1000 + 0x80000 + 0x20 + 0x80000) continue;
        u64 t0 = svcGetSystemTick(); for (int i = 0; i < 4; i++) ds_vdp1_draw(s);
        u64 t1 = svcGetSystemTick(); uint32_t h1 = 0, h2 = 0; for (int i = 0; i < 0x40000; i += 4) { uint32_t w; memcpy(&w, s->vdp1fb + i, 4); h1 = h1 * 31 + w; }
        u64 t2 = svcGetSystemTick(); for (int i = 0; i < 4; i++) for (int b = 0; b < 8; b++) ds_vdp1_draw_rows(s, b * 32, b * 32 + 31, 0, 0, 0);
        u64 t3 = svcGetSystemTick(); for (int i = 0; i < 0x40000; i += 4) { uint32_t w; memcpy(&w, s->vdp1fb + i, 4); h2 = h2 * 31 + w; }
        int w, h, bad = 0; ds_vdp2_begin(s, &f, &w, &h); s->clock = (uint64_t (*)(void))svcGetSystemTick; memset(&t, 0, sizeof t);
        u64 t4 = svcGetSystemTick(); for (int i = 0; i < 4; i++) for (int y = 0; y < h; y++) ds_vdp2_row565(&f, y, px, &t);
        u64 t5 = svcGetSystemTick(); double tl = t.tl / q / 4, tc = t.tc / q / 4;
        for (int y = 0; y < h; y++) { ds_vdp2_row565(&f, y, px, &t); ds_vdp2_row(&f, y, t.full, &t); for (int x = 0; x < w; x++) { uint32_t c = t.full[x]; if (px[x] != (uint16_t)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x1F))) { bad++; break; } } }
        ds_sat_logf(s, "scene %d: shapes %.2f ms, by bands %.2f (%s)", n, (t1 - t0) / q / 4, (t3 - t2) / q / 4, h1 == h2 ? "same" : "DIFFER");
        ds_sat_logf(s, " layers %.2f (sprites %.2f, planes %.2f), %d rows differ", (t5 - t4) / q / 4, tc, tl, bad);
        for (int i = 0; i < f.nact; i++) { const ds_vdp2_nbg *l = &f.L[f.act[i]]; ds_sat_logf(s, " NBG%d %s%d key %d tp %d chsz %d pn1 %d sx %lX cc %d", f.act[i], l->bitmap ? "bm" : "cell", l->chcn, f.lkey[i], l->tpoff, l->chsz, l->pn1, (unsigned long)l->sx, l->ccen); }
    }
    memcpy(s->vdp1vram, k, 0x80000); memcpy(s->vdp2vram, k2, 0x80000); memcpy(s->vdp1fb, kf, 0x40000); memcpy(s->cram, kc, 0x1000); memcpy(s->vdp2reg, kr, 0x200); memcpy(s->vdp1reg, k1, 0x20); free(k);
}
/* everything the app keeps is in sd:/3ds/ds/ . Builds up to 14.6 had it in sd:/ds/ and sd:/3ds/ : those files are moved over once.
 * A file that is already in the new place is never touched, and the disc image is left where the owner put it. */
static int there(const char *fn) { FILE *f = fopen(fn, "rb"); if (f) fclose(f); return f != NULL; }
static int files_move(void) {
    static const char *mv[][2] = { { "ds/state1.dss", "state1.dss" }, { "ds/state2.dss", "state2.dss" }, { "ds/state3.dss", "state3.dss" }, { "3ds/ds3ds_settings.txt", "settings.txt" },
        { "3ds/satcd", "satcd" }, { "3ds/satnojit", "satnojit" }, { "ds/backup.bkr", "backup.bkr" }, { "ds/backup.bkr.old", "backup.bkr.old" }, { "ds/backup.bkr.new", "backup.bkr.new" }, { "ds/backup.bkr.bad", "backup.bkr.bad" } };
    int done = 0, bad = 0; mkdir("sdmc:/3ds", 0777); mkdir("sdmc:/3ds/ds", 0777);
    int bup = there(BUP_FILE) || there(BUP_FILE ".old") || there(BUP_FILE ".new");   /* saves in the new place already: the old ones stay where they are */
    for (unsigned i = 0; i < sizeof mv / sizeof *mv; i++) {
        char a[64], b[64]; snprintf(a, sizeof a, "sdmc:/%s", mv[i][0]); snprintf(b, sizeof b, "sdmc:/3ds/ds/%s", mv[i][1]);
        if ((i >= 6 && bup) || !there(a) || there(b)) continue;
        if (rename(a, b) == 0 && there(b)) done++; else bad++;
    }
    if (done) rmdir("sdmc:/ds");                                          /* goes only when nothing is left in it */
    remove("sdmc:/3ds/satlog.txt");                                       /* the last run's log: the new one is written in the new place */
    return done | bad << 8;
}
static void satcore_test(void) {
    int moved = files_move();
    if (!fdisc) fdisc = ds_disc_find_in_dir("sdmc:/3ds/ds", NULL);
    if (!fdisc) fdisc = ds_disc_find_in_dir("sdmc:/ds", NULL);              /* where builds up to 14.6 wanted it: still fine */
    to_top(); printf("\x1b[2J"); to_bot(); printf("\x1b[2J\x1b[1;1H");
    ds_sat *s = fdisc ? ds_sat_new(fdisc) : NULL;
    if (!s) { printf("No disc found, or not enough memory.\n\nPut the disc image (Track 1 .bin\nor .iso) in the folder  3ds/ds\non the SD card.\n\nSELECT+START: quit\n"); }
    set_read();
    FILE *lgw = s ? lg_open("sdmc:/3ds/ds/satlog.txt", mn.log) : NULL, *slog = mn.log ? lgw : NULL;   /* written out by a background thread (SD writes stall a real 3DS) */
    if (lgw) setvbuf(lgw, NULL, _IOFBF, 16 * 1024);
    if (s) s->logfile = slog;
    if (s && moved) ds_sat_logf(s, "files moved to 3ds/ds: %d%s", moved & 0xFF, moved >> 8 ? ", some could NOT be moved" : "");
    mn.paused = mn.quit = mn.changed = mn.act = 0; st_look();
    if (s) { bup_load(s); s->bup_commit = bup_store; u64 tm = svcGetSystemTick(); menu_init(fdisc); live_init(fdisc); ds_sat_logf(s, "menu pictures read in %.0f ms", (svcGetSystemTick() - tm) / (SYSCLOCK_ARM11 / 1000.0)); bord_make(); if (menu_tick()) gfxFlushBuffers(); }
    static uint32_t prof[32768];                         /* where the main CPU spends its time: the top spots go to the log */
    memset(prof, 0, sizeof prof);
    /* the deep test reports (where the CPUs spend their time) cost time themselves: only with the file sdmc:/3ds/ds/satprof */
    int deep = 0; { FILE *pf = fopen("sdmc:/3ds/ds/satprof", "rb"); if (pf) { fclose(pf); deep = 1; } }
    ds_cdb_boost = 1u << mn.load; { FILE *pf = fopen("sdmc:/3ds/ds/satcd", "rb"); if (pf) { int b = 1; if (fscanf(pf, "%d", &b) == 1 && b >= 1 && b <= 64) ds_cdb_boost = (uint32_t)b; fclose(pf); } }   /* TEST: another drive speed */
    if (s) ds_sat_logf(s, "disc drive: %lu times the Saturn's", (unsigned long)ds_cdb_boost);
    FILE *trace = NULL; { FILE *pf = fopen("sdmc:/3ds/ds/sattrace", "rb"); if (pf) { fclose(pf); trace = fopen("sdmc:/3ds/ds/sattrace.txt", "w"); } }
    if (s && deep) s->cpu.prof = prof;
    if (s) s->clock = (uint64_t (*)(void))svcGetSystemTick;
    ds_jit *jit = NULL;
    if (s) { FILE *tf = fopen("sdmc:/3ds/ds/sattest", "rb"); if (tf) { int tc_ = fgetc(tf), quick = tc_ >= '2'; { extern int ds_mix_cmp; ds_mix_cmp = tc_ == '3'; } fclose(tf); u64 t0 = svcGetSystemTick(); int b = quick ? 0 : ds_vdp1_selftest(s); { uint64_t to, tn; int lb = ds_vdp1_listtest(s, &to, &tn); ds_sat_logf(s, "VDP1 lists: %d of 160 differ by bands; %.0f ms, %.0f by bands", lb, to / (SYSCLOCK_ARM11 / 1000.0), tn / (SYSCLOCK_ARM11 / 1000.0)); }
        scene_test(s);
        if (quick) ds_sat_logf(s, "sattest 2: the VDP1 test left out"); else ds_sat_logf(s, "VDP1 self-test: %d of the lines and sprites differ from dot by dot (%.0f ms)", b, (svcGetSystemTick() - t0) / (SYSCLOCK_ARM11 / 1000.0)); ds_sat_logf(s, "VDP1 speed, 3000 textured sloping lines: old way %.1f ms, new way %.1f ms", ds_v1bench[0] / (SYSCLOCK_ARM11 / 1000.0), ds_v1bench[1] / (SYSCLOCK_ARM11 / 1000.0)); ds_sat_logf(s, "VDP1 speed, 20000 lines as in 3D rooms: old way %.1f ms, new way %.1f ms", ds_v1bench[2] / (SYSCLOCK_ARM11 / 1000.0), ds_v1bench[3] / (SYSCLOCK_ARM11 / 1000.0)); int dn; b = ds_vdp2_selftest(s, &dn); ds_sat_logf(s, "VDP2 self-test: %d rows differ from the long way (%d went the short way, %lu of them with a mixed layer)", b, dn, (unsigned long)ds_v2cc); } }   /* test switch sdmc:/3ds/ds/sattest: ~24 s */
    { FILE *tf = fopen("sdmc:/3ds/ds/sattest", "rb"); if (tf) { fclose(tf); if (s) ds_sat_logf(s, "backup memory test: %d wrong", ds_bup_selftest()); if (s) ds_sat_logf(s, "button test: %d wrong", key_test()); } }
    if (s) ds_sat_logf(s, ds_sh2_div_selftest() ? "division stand-ins: fast ones, the same as step by step" : "division stand-ins: the fast ones DIFFER, step by step used");
#ifdef DS_ENHANCED                                       /* New 3DS: the SH-2 recompiler, once it agrees with the interpreter */
    if (s) {
        jit = ds_jit_new(jit_log, s);
        FILE *nj = fopen("sdmc:/3ds/ds/satnojit", "rb");           /* test switch: this file keeps the interpreter */
        if (nj) { fclose(nj); ds_jit_free(jit); jit = NULL; ds_sat_logf(s, "recompiler: off (satnojit)"); }
        if (jit && ds_jit_selftest(jit)) { ds_jit_attach(jit, &s->cpu); ds_jit_attach(jit, &s->slave); }
        else if (jit) { ds_jit_free(jit); jit = NULL; }
    }
#endif
    vidthr *vt = NULL;
#ifdef DS_ENHANCED
    if (s) { vt = vt_new(s); ds_sat_logf(s, "%s", vt ? "picture: drawn on core 2" : "picture: core 2 not available, drawn here"); }
#endif
    uint64_t tsum = 0; uint32_t tmax = 0, ndt = 0; int shown = 0;
    { extern int ds_dsp_off; ds_dsp_off = !mn.echo; }
    if (s) { s->snd_hold = 1; so_start(s, slog); so_volume(mn.vol); da_start(fdisc, slog); }
    /* frame skip (picture only: the game itself runs every frame). 0 = auto: a frame is drawn when the picture side has
     * finished the last one (core 2), or, without core 2, when the last frame took under a 60th of a second. 1 = off (every
     * frame), 2..4 = draw one frame in 2..4. SELECT + up/down changes it. */
    int was_paused = 0, wreset = 0, ff = 0; uint32_t saves0 = 0, fails0 = 0;
    static const char *fs_name[5] = { "auto", "off", "1 in 2", "1 in 3", "1 in 4" };
    int fs = mn.fs, fs_since = 0; u32 last_dt = 0;
    static uint32_t fbop[65536]; if (s && deep) { s->cpu.fbop = fbop; s->slave.fbop = fbop; }
    static uint32_t prof68[32768];                       /* where the 68000 spends its time: the top spots go to the log */
    memset(prof68, 0, sizeof prof68);
    if (s && deep) s->snd.prof = prof68;
    uint64_t snd_ic0 = 0;
    uint64_t t_hand = 0, t_lock = 0, t_fb = 0, t_sleep = 0, t_loop0 = 0, t_rest = 0; u32 lost = 0;   /* test: core 0's time outside the game */
    bot_seen = svcGetSystemTick(); int page0 = menu_page(), ff_test = 0;
    while (aptMainLoop()) {
        u64 lp0 = svcGetSystemTick(); if (t_loop0) t_rest += lp0 - t_loop0;
        hidScanInput(); u32 k = hidKeysDown(), h = hidKeysHeld();
        if ((h & KEY_SELECT) && (h & KEY_START)) break;              /* SELECT + START: leave */
        if (h & KEY_SELECT) { if (k & KEY_DUP) fs = (fs + 4) % 5; if (k & KEY_DDOWN) fs = (fs + 1) % 5; if (fs != mn.fs) { mn.fs = fs; mn.changed = 1; menu_redraw(); } }
        int woke = mn.hidden; if (k & KEY_TOUCH) bot_wake();
        if (s && (k & KEY_TOUCH) && !woke) { touchPosition tp; hidTouchRead(&tp); menu_touch(tp.px, tp.py); }
        if (s && !woke && !(k & KEY_TOUCH)) { if (h & KEY_TOUCH) { touchPosition tp; hidTouchRead(&tp); menu_drag(tp.py); } else if (hidKeysUp() & KEY_TOUCH) menu_release(); }
            /* the touch that brings the menu back does nothing else */
        /* ZL / ZR (or SELECT + L / R on models without them, always there) go through the menu's sections */
        if (s) { int d = 0; if (h & KEY_SELECT) { if (k & KEY_L) d = -1; if (k & KEY_R) d = 1; } else { if (key_fn(k, FN_PREV)) d = -1; if (key_fn(k, FN_NEXT)) d = 1; } if (d) { bot_wake(); if (!woke) menu_flip(d); } }
        if (s) bot_idle();
        if (menu_page() != page0) { page0 = menu_page(); if (page0 < 2) set_due = 1; }                 /* the party or the main menu is there again next time */
        if (mn.quit) break;
        if (s && mn.act) {                                          /* a state, between two frames; the sound waits meanwhile */
            int act = mn.act; mn.act = 0; so_pause(1);
            if (act == 1) th_make(vt ? vt->out[(vt->back + 3) & 3] : (uint16_t *)(void *)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL));
            menu_toast(act == 1 ? "Saving state..." : "Loading state..."); menu_tick(); bot_flush();
            u64 t0 = svcGetSystemTick(); int ok = act == 1 ? st_save(s, mn.slot) : st_load(s, mn.slot);
            ds_sat_logf(s, "state %d %s: %s, %.0f ms", mn.slot + 1, act == 1 ? "saved" : "loaded", ok ? "done" : "FAILED", (svcGetSystemTick() - t0) / (SYSCLOCK_ARM11 / 1000.0));
            menu_toast(ok ? (act == 1 ? "State saved" : "State loaded") : act == 1 ? "Failed, SD card full?" : "Could not be loaded");
            st_look(); if (act == 2 && ok) { mn.paused = 0; memset(&lf, 0, sizeof lf); menu_fight(0); }     /* a fight in the state loaded counts as one that begins */
            was_paused = mn.paused; so_pause(was_paused); wreset = 1;
        }
        if (mn.changed) { mn.changed = 0; fs = mn.fs; so_volume(mn.vol); { extern int ds_dsp_off; ds_dsp_off = !mn.echo; } ds_cdb_boost = 1u << mn.load; set_due = 1;
            if (s && lgw && mn.log != (slog != NULL)) {         /* Options > Satlog: from here on written, or not; the file is opened and closed by the log's thread */
                if (mn.log) { s->logfile = slog = lgw; s->logfile_n = 0; __atomic_store_n(&lg.want, 1, __ATOMIC_RELEASE); ds_sat_logf(s, "log turned on; the first report's sums also hold the time it was off"); }
                else { ds_sat_logf(s, "log turned off"); fflush(slog); s->logfile = slog = NULL; __atomic_store_n(&lg.want, 0, __ATOMIC_RELEASE); }
            }
            static int bd = -1; if (bd != mn.bord) { bd = mn.bord; bord_make(); } if (mn.paused && vt) vt_frame(vt, s); }
        { static int wait; if (!set_due) wait = 0; else if (++wait > 180) { wait = 0; set_write(); } }
        if (mn.paused != was_paused) { was_paused = mn.paused; so_pause(was_paused); wreset = 1; }
        if (s && !s->stopped && mn.paused) {                       /* paused: only the menu runs (and the test orders for it) */
            FILE *af; static int pn; if (++pn % 60 == 0 && (af = fopen("sdmc:/3ds/ds/satauto", "rb"))) { static int id0 = -1; int n; char b[8] = ""; if (fscanf(af, "%d %7s", &n, b) == 2 && n != id0 && b[0] == 'M') { id0 = n; menu_shot("sdmc:/3ds/ds/menu99.raw"); } else if (b[0] == 'P' && n != id0) { id0 = n; int xy; if (sscanf(b + 1, "%6d", &xy) == 1) { menu_touch(xy / 1000, xy % 1000); menu_release(); } else menu_touch(60, 50); } fclose(af); }
        }
        if (s && !s->stopped && !mn.paused) {
            uint16_t pad = key_pad(h);
            static int autop = -1; if (autop < 0) { FILE *af = fopen("sdmc:/3ds/ds/satauto", "rb"); autop = af != NULL; if (af) fclose(af); }
            if (autop) {   /* TEST switch sdmc:/3ds/ds/satauto: buttons from that file, read again every 20 frames: a number (a new one = new orders), then letters: S A B C X U D L R (6 frames each, 6 off), . waits 24 frames, * A/START over and over */
                static char q[1024]; static int id = -1, at; static u32 t0f; u32 fr = s->frame;
                if (fr % 20 == 0) { FILE *af = fopen("sdmc:/3ds/ds/satauto", "rb"); if (af) { int n; char b[1024] = ""; if (fscanf(af, "%d %1023s", &n, b) == 2 && n != id) { id = n; strcpy(q, b); at = 0; t0f = fr; } fclose(af); } }
                char c = q[at]; u32 ph = fr - t0f; if (c) pad = 0; if (c == 'T') { int xy; if (sscanf(q + at + 1, "%6d", &xy) == 1 && strlen(q + at) >= 7) { int dk = mn.hidden; bot_wake(); if (!dk) { menu_touch(xy / 1000, xy % 1000); menu_release(); } } at += 6; }
                if (c == 'G') { int a_, b_; if (sscanf(q + at + 1, "%3d%3d", &a_, &b_) == 2) { menu_touch(100, a_); for (int z = 0; z <= 8; z++) menu_drag(a_ + (b_ - a_) * z / 8); menu_release(); } at += 6; }   /* Gaaabbb: a swipe from height aaa to bbb */
                  /* Txxxyyy: a touch on the bottom screen */   /* no orders left: the player's own buttons */
                { extern int16_t *ds_aud_cap; extern uint32_t ds_aud_capn, ds_aud_capmax, ds_aud_keyn; extern uint16_t ds_aud_key[256][10]; extern int ds_dsp_off, ds_soft_off; static int capk;   /* r: record 15 s of sound to cap<n>.raw; e: the effect processor on / off; s: soft peaks on / off */
                  if (c == 'r') { if (!ds_aud_cap) { ds_aud_capn = ds_aud_keyn = 0; ds_aud_capmax = 44100 * 15; int16_t *m_ = malloc(ds_aud_capmax * 4); __atomic_store_n(&ds_aud_cap, m_, __ATOMIC_RELEASE); } at++; t0f = fr; c = 0; }
                  if (c == 'e') { ds_dsp_off = !ds_dsp_off; at++; t0f = fr; c = 0; }
                  if (c == 'o') { extern int ds_snd_solo; ds_snd_solo = !ds_snd_solo; at++; t0f = fr; c = 0; }
                  if (c == 'c') { extern int ds_dsp_check; ds_dsp_check = !ds_dsp_check; at++; t0f = fr; c = 0; }
                  if (c == 's') { ds_soft_off = !ds_soft_off; at++; t0f = fr; c = 0; }
                  if (ds_aud_cap && ds_aud_capn >= ds_aud_capmax) { char nm[48]; snprintf(nm, sizeof nm, "sdmc:/3ds/ds/cap%d.raw", capk); FILE *cf = fopen(nm, "wb"); if (cf) { fwrite(ds_aud_cap, 4, ds_aud_capn, cf); fclose(cf); }
                      snprintf(nm, sizeof nm, "sdmc:/3ds/ds/cap%d.txt", capk++); cf = fopen(nm, "w"); if (cf) { for (uint32_t z = 0; z < ds_aud_keyn; z++) { for (int y = 0; y < 10; y++) fprintf(cf, "%04X ", ds_aud_key[z][y]); fprintf(cf, "\n"); } fclose(cf); } int16_t *m_ = ds_aud_cap; s->snd_lock(s->snd_lock_ctx, 1); ds_aud_cap = NULL; s->snd_lock(s->snd_lock_ctx, 0); free(m_); } }
                if (c == 'F') { ff_test = !ff_test; at++; t0f = fr; c = 0; }                         /* F: fast forward held / let go */
                if (c == 'W') { live_fake = live_fake == 12 ? 0 : live_fake == 4 ? 12 : 4; at++; t0f = fr; c = 0; }      /* W: a fight with 4 kinds of foes, then 12, then the real one again (the menu only) */
                if (c == 'M') { static int mk; char fn[40]; snprintf(fn, sizeof fn, "sdmc:/3ds/ds/menu%d.raw", mk++); menu_shot(fn); at++; t0f = fr; c = 0; }      /* M: the bottom screen to a file */
                static u32 vdone; if (c == 'V' && vdone != t0f) { vdone = t0f;                       /* a snapshot of the two video chips, for timing real scenes in the test (stays on the SD card) */
                    static int vn; char fn[48]; snprintf(fn, sizeof fn, "sdmc:/3ds/ds/satscene%d.bin", vn++); FILE *f = fopen(fn, "wb");
                    if (f) { fwrite(s->vdp2reg, 1, 0x200, f); fwrite(s->cram, 1, 0x1000, f); fwrite(s->vdp2vram, 1, 0x80000, f); fwrite(vt ? vt->j1reg : s->vdp1reg, 1, 0x20, f); fwrite(vt ? vt->j1vram : s->vdp1vram, 1, 0x80000, f); fclose(f); ds_sat_logf(s, "snapshot %s", fn); }
                }
                if (c == '*') { if (fr % 24 < 4) pad = (fr / 24) % 6 == 5 ? SP_START : SP_A; }
                else if (c) { if (ph < 6) pad = c == 'S' ? SP_START : c == 'A' ? SP_A : c == 'B' ? SP_B : c == 'C' ? SP_C : c == 'X' ? SP_X : c == 'U' ? SP_UP : c == 'D' ? SP_DOWN : c == 'L' ? SP_LEFT : c == 'R' ? SP_RIGHT : 0; if (ph >= (c == '.' ? 24u : 12u)) { at++; t0f = fr; } }
            }
            s->pad = pad;
            int draw;
            if (fs == 0) {
                if (vt) { LightLock_Lock(&vt->lock); draw = !vt->j2ready && !vt->j1draw; LightLock_Unlock(&vt->lock); }
                else draw = last_dt < (u32)(SYSCLOCK_ARM11 / 60) || fs_since >= 3;
            } else draw = fs_since + 1 >= fs;
            ff = mn.fast && (ff_test || (!(h & KEY_SELECT) && key_fn(h, FN_FAST))) ? mn.fast : 0; if (ff && fs_since < (ff < 4 ? ff : 5)) draw = 0;   /* fast forward: only one picture in so many */
            fs_since = draw ? 0 : fs_since + 1;
            s->draw_skip = !draw;
            u64 t0 = svcGetSystemTick();
            uint32_t nat0 = s->cpu.nat_runs[0] + s->cpu.nat_runs[1] + s->cpu.nat_runs[2] + s->cpu.nat_runs[3], sw0 = s->snd_wn, cc0 = s->cdb ? ds_cdb_cmds(s->cdb) : 0; uint16_t hl0; uint32_t hr0 = s->cdb ? ds_cdb_hirq_reads(s->cdb, &hl0) : 0; int nr0 = s->cdb ? ds_cdb_nrecent(s->cdb) : 0; uint32_t sr0 = s->t_srd_n, sc0 = s->t_scr_n, cw0 = s->t_cdw_n;
            ds_sat_frame(s);
            u32 dt = (u32)(svcGetSystemTick() - t0);
            if (trace) {   /* TEST (sdmc:/3ds/ds/sattrace present): one line a frame for the movie player's inputs */
                int sl = (s->scsp[0x408] >> 3) & 31;
                fprintf(trace, "%lu dt %.1f dec %lu cdbuf %d cdcmd %lu sndw %lu@%05lX mon %04X sl %d g %lu v %lu a %lu strm %d spd %lX pc %08lX\n", (unsigned long)s->frame, dt / (SYSCLOCK_ARM11 / 1000.0),
                    (unsigned long)(s->cpu.nat_runs[0] + s->cpu.nat_runs[1] + s->cpu.nat_runs[2] + s->cpu.nat_runs[3] - nat0), s->cdb ? ds_cdb_used(s->cdb) : -1, (unsigned long)((s->cdb ? ds_cdb_cmds(s->cdb) : 0) - cc0),
                    (unsigned long)(s->snd_wn - sw0), (unsigned long)s->snd_wlast, s->mon_last, sl, (unsigned long)(s->voxg[sl].pos >> 10), (unsigned long)(s->vox[sl].pos >> 10), (unsigned long)(s->aud[sl].pos >> 10), s->aud[sl].strm, (unsigned long)s->aud[sl].spd, (unsigned long)s->cpu.pc);
                if (s->cdb) { uint16_t hl; uint32_t hr = ds_cdb_hirq_reads(s->cdb, &hl); fprintf(trace, "   hirq reads %lu last %04X | sound RAM reads %lu last %05lX=%lX | sound reg reads %lu last %03lX=%lX\n", (unsigned long)(hr - hr0), hl, (unsigned long)(s->t_srd_n - sr0), (unsigned long)s->t_srd_a, (unsigned long)s->t_srd_v, (unsigned long)(s->t_scr_n - sc0), (unsigned long)s->t_scr_a, (unsigned long)s->t_scr_v);
                    for (int q = nr0; q < ds_cdb_nrecent(s->cdb); q++) fprintf(trace, "   CD %s\n", ds_cdb_recent(s->cdb, q)); }
                { uint32_t n = s->t_srd_n - sr0; if (n > 32) n = 32; if (n) { fprintf(trace, "   snd:"); for (uint32_t q = s->t_srd_n - n; q != s->t_srd_n; q++) fprintf(trace, " %05lX=%lX", (unsigned long)s->t_sring[q & 31][0], (unsigned long)s->t_sring[q & 31][1]); fprintf(trace, "\n"); } }
                { uint32_t n = s->t_cdw_n - cw0; if (n > 16) n = 16; for (uint32_t q = s->t_cdw_n - n; q != s->t_cdw_n; q++) { const uint32_t *e = s->t_cdw[q & 15]; fprintf(trace, "   cdby pc %08lX pr %08lX st %08lX %08lX %08lX %08lX\n", (unsigned long)e[0], (unsigned long)e[1], (unsigned long)e[2], (unsigned long)e[3], (unsigned long)e[4], (unsigned long)e[5]); } }
                fprintf(trace, "   pcs"); for (int q = 0; q < 9; q++) fprintf(trace, " %lX/%lX", (unsigned long)s->t_pcs[q][0], (unsigned long)s->t_pcs[q][1]); { uint32_t g = s->cpu.gbr; if ((g >> 20) == 0x060) fprintf(trace, " | gbr %lX +18 %d +19 %d +B5 %d +B4 %d", (unsigned long)g, (int8_t)s->hwram[(g + 18) & 0xFFFFF], (int8_t)s->hwram[(g + 19) & 0xFFFFF], (int8_t)s->hwram[(g + 181) & 0xFFFFF], (int8_t)s->hwram[(g + 180) & 0xFFFFF]); } fprintf(trace, " | slave"); for (int q = 0; q < 9; q++) fprintf(trace, " %lX/%lX", (unsigned long)s->t_pcs[q][2], (unsigned long)s->t_pcs[q][3]); fprintf(trace, "\n");
                if (s->frame % 16 == 0) {   /* test: the movie player's globals (the game's CPK library), to see what it waits on */
                    #define BE32(a) ((uint32_t)s->hwram[(a) & 0xFFFFF] << 24 | (uint32_t)s->hwram[((a) + 1) & 0xFFFFF] << 16 | (uint32_t)s->hwram[((a) + 2) & 0xFFFFF] << 8 | s->hwram[((a) + 3) & 0xFFFFF])
                    fprintf(trace, "   mem"); for (uint32_t q = 0x8C000; q < 0x8E000; q += 4) fprintf(trace, " %lX", (unsigned long)BE32(q)); fprintf(trace, "\n");
                }
                if (s->frame % 100 == 0) fflush(trace);
            }
            last_dt = dt;
            if (!s->snd_ext) so_pump();
            if (vt) {   /* the newest picture from core 2 */
                u64 q0 = svcGetSystemTick();
                if (draw) vt_frame(vt, s); else vt->skipped++;
                u64 q1 = svcGetSystemTick(); t_hand += q1 - q0;
                (void)q1;
                if (s->frame % 100 == 0 && slog) {
                    fprintf(slog, "core 2: %lu pictures for %lu frames handed over (%lu skipped, frame skip %s), %.2f ms each\n", (unsigned long)vt->pics, (unsigned long)vt->frames, (unsigned long)vt->skipped, fs_name[fs], vt->pics ? (double)vt->ticks / vt->pics / (SYSCLOCK_ARM11 / 1000.0) : 0.0);
                    if (mn.pic) fprintf(slog, "picture stretched (%d)\n", mn.pic);
                    { double q = SYSCLOCK_ARM11 / 1000.0, np = vt->pics ? vt->pics : 1; fprintf(slog, "core 2 split per picture: copies %.2f  VDP1 %.2f (%lu draws)  VDP2 + to screen %.2f (rows: %lu on core 2, %lu on core 1, %lu on core 0%s, %lu strips late; VDP1 bands: %lu on core 2, %lu on core 0, %lu late)  other %.2f ms\n", vt->tkc / q / np, vt->tk1 / q / np, (unsigned long)vt->d1s, vt->tk2 / q / np, (unsigned long)vt->rj.rows2, (unsigned long)vt->rj.rows1[0], (unsigned long)vt->rj.rows1[1], vt->has_helper ? "" : ", no helper", (unsigned long)vt->rj.late, (unsigned long)vt->rj.bands[2], (unsigned long)vt->rj.bands[1], (unsigned long)vt->rj.blate, vt->tk3 / q / np); }
vt->rj.rows1[0] = vt->rj.rows1[1] = vt->rj.rows2 = vt->rj.late = vt->rj.bands[1] = vt->rj.bands[2] = 0; vt->rj.blate = 0; { fprintf(slog, "VDP1 commands for %lu draws (count/dots):", (unsigned long)vt->d1s); static const char *cn[8] = { "sprite", "scaled", "distorted", "distorted", "polygon", "polyline", "line", "polyline" }; for (int q = 0; q < 8; q++) if (ds_v1n[q]) fprintf(slog, " %s%d %lu/%lu", cn[q], q, (unsigned long)ds_v1n[q], (unsigned long)ds_v1px[q]); fprintf(slog, " | colour modes:"); for (int q = 0; q < 8; q++) if (ds_v1cm[q]) fprintf(slog, " %d:%lu", q, (unsigned long)ds_v1cm[q]); fprintf(slog, " | covered lines left out %lu, plain %lu, erased %lu dots | textured lines: level %lu, level with mesh or blending %lu, sloping %lu, sloping with mesh or blending %lu (sent the slow way: mode bits %05lX)\n", (unsigned long)ds_v1hidden, (unsigned long)ds_v1plain, (unsigned long)ds_v1erase, (unsigned long)ds_v1lines[0], (unsigned long)ds_v1lines[1], (unsigned long)ds_v1lines[2], (unsigned long)ds_v1lines[3], (unsigned long)ds_v1pm); memset(ds_v1lines, 0, sizeof ds_v1lines); ds_v1pm = 0; memset(ds_v1n, 0, sizeof ds_v1n); memset(ds_v1px, 0, sizeof ds_v1px); memset(ds_v1cm, 0, sizeof ds_v1cm); ds_v1plain = ds_v1erase = ds_v1hidden = 0; }
                    { double q = SYSCLOCK_ARM11 / 1000.0, np = vt->pics ? vt->pics : 1; const ds_vdp2_frame *f = &vt->f;
                      fprintf(slog, "core 2 rows: layers %.2f, putting together %.2f ms a picture | %dx%d hi %d, layers:", vt->t2.l.tl / q / np, vt->t2.l.tc / q / np, f->w, f->h, f->hi);
                      for (int i = 0; i < f->nact; i++) { const ds_vdp2_nbg *l = &f->L[f->act[i]]; fprintf(slog, " NBG%d %s%d zoom %lX/%lX cc %d", f->act[i], l->bitmap ? "bitmap c" : "cells c", l->chcn, (unsigned long)l->zx, (unsigned long)l->zy, l->ccen); }
                      fprintf(slog, " | sprite type %d%s\n", f->sptype, f->wide8 ? " 8-bit" : ""); fprintf(slog, "core 2 rows made the long way: %lu (direct %d)\n", (unsigned long)vt->t2.l.nfull, f->direct); vt->t2.l.nfull = 0; vt->t2.l.tl = vt->t2.l.tc = 0; }
                    vt->pics = vt->frames = vt->skipped = vt->d1s = 0; vt->ticks = vt->tk1 = vt->tk2 = vt->tk3 = vt->tkc = 0;
                }
            } else if (draw) {   /* the Saturn picture, centred on the top screen */
                static uint32_t pic[352 * 256];
                static uint64_t trend; u64 tr = svcGetSystemTick();
                int pw, ph; ds_vdp2_render(s, pic, 352, &pw, &ph);
                trend += svcGetSystemTick() - tr;
                if (s->frame % 100 == 0 && slog) { fprintf(slog, "VDP2 picture: %.2f ms per frame\n", (double)trend / (SYSCLOCK_ARM11 / 10.0)); trend = 0; }
                uint16_t *fb = (uint16_t *)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
                int hh = ph > 240 ? 240 : ph, w, h; static uint16_t *stage; if (mn.pic && !stage) stage = malloc(352 * 240 * 2);
                pic_size(stage ? mn.pic : 0, pw, hh, &w, &h); int str = w != pw || h != hh, ox = str ? 0 : (400 - pw) / 2, oy = str ? 0 : (240 - hh) / 2;
                static struct { uint16_t *o; int w, h, g; } had[2]; int hb = had[0].o == fb ? 0 : had[1].o == fb ? 1 : had[0].o ? 1 : 0, bg = bord_gen + 1;
                if (had[hb].o != fb || had[hb].w != w || had[hb].h != h || had[hb].g != bg) { bord_put(fb, w); had[hb].o = fb; had[hb].w = w; had[hb].h = h; had[hb].g = bg; }
                uint16_t *to = str ? stage : fb;
                for (int y = 0; y < hh; y++) for (int x = 0; x < pw; x++) {
                    uint32_t c = pic[y * 352 + x];
                    to[(x + ox) * 240 + (239 - (y + oy))] = (uint16_t)((((c >> 16) & 255) >> 3) << 11 | (((c >> 8) & 255) >> 2) << 5 | ((c & 255) >> 3));
                }
                if (str) pic_stretch(stage, pw, hh, fb, w);
            }
            static int stop_told;
            if (slog && s->stopped && !stop_told) {               /* what the CPUs looked like when one stopped */
                stop_told = 1;
                ds_sh2 *cs[2] = { &s->cpu, &s->slave };
                for (int k = 0; k < 2; k++) {
                    ds_sh2 *x = cs[k];
                    fprintf(slog, "%s: pc %08lX pr %08lX sr %03lX gbr %08lX vbr %08lX last irq %d at %08lX\n  r:", k ? "slave" : "master", (unsigned long)x->pc, (unsigned long)x->pr, (unsigned long)x->sr, (unsigned long)x->gbr, (unsigned long)x->vbr, x->last_irq_vec, (unsigned long)x->last_irq_pc);
                    for (int q = 0; q < 16; q++) fprintf(slog, " %08lX", (unsigned long)x->r[q]);
                    fprintf(slog, "\n  stack:");
                    for (int q = 0; q < 24; q++) { uint32_t a = (x->r[15] + (uint32_t)q * 4) & 0xFFFFF; fprintf(slog, " %08lX", (unsigned long)((uint32_t)s->hwram[a] << 24 | (uint32_t)s->hwram[a + 1] << 16 | (uint32_t)s->hwram[a + 2] << 8 | s->hwram[a + 3])); }
                    fprintf(slog, "\n");
                }
                fprintf(slog, "master's last jumps (interpreter only), oldest first:");
                for (int q = 0; q < 64; q++) { int k2 = (s->cpu.tn + q) & 63; if (q % 4 == 0) fprintf(slog, "\n "); fprintf(slog, " %08lX>%08lX", (unsigned long)s->cpu.tring[k2][0], (unsigned long)s->cpu.tring[k2][1]); }
                fprintf(slog, "\ninterrupt routines 0x40-0x50 (master):");
                for (int q = 0x40; q <= 0x50; q++) fprintf(slog, " %02X:%08lX%s", q, (unsigned long)s->ufn[0][q], s->ufull[0][q] ? "" : "r");
                fprintf(slog, "\nSCU mask %08lX timer0 %08lX timer1 %08lX t1mode %08lX\n", (unsigned long)s->ims, (unsigned long)((uint32_t)s->scureg[0x90] << 24 | (uint32_t)s->scureg[0x91] << 16 | (uint32_t)s->scureg[0x92] << 8 | s->scureg[0x93]),
                        (unsigned long)((uint32_t)s->scureg[0x94] << 24 | (uint32_t)s->scureg[0x95] << 16 | (uint32_t)s->scureg[0x96] << 8 | s->scureg[0x97]), (unsigned long)((uint32_t)s->scureg[0x98] << 24 | (uint32_t)s->scureg[0x99] << 16 | (uint32_t)s->scureg[0x9A] << 8 | s->scureg[0x9B]));
                fprintf(slog, "code 06028740:");
                for (int q = 0; q < 0x80; q += 2) fprintf(slog, "%s%04X", q % 32 ? " " : "\n ", (unsigned)(s->hwram[0x28740 + q] << 8 | s->hwram[0x28741 + q]));
                fprintf(slog, "\ncode 06000F80:");
                for (int q = 0; q < 0x20; q += 2) fprintf(slog, "%s%04X", q % 32 ? " " : "\n ", (unsigned)(s->hwram[0xF80 + q] << 8 | s->hwram[0xF81 + q]));
                fprintf(slog, "\n"); fflush(slog);
            }
            if (slog && s->frame % 100 == 0) fflush(slog);   /* into the ring only; the log thread writes it to the card */
            if (s->frame % 100 == 0 && slog) {
                double tk = SYSCLOCK_ARM11 / 1000.0 * 100;
                fprintf(slog, "ms per frame (last 100): all %.2f  68000 %.2f  VDP1 %.2f\n", (double)(tsum - s->t_sh2) / tk, (double)s->t_snd / tk, (double)s->t_vdp1 / tk);
                fprintf(slog, "native divisions so far: %lu\n", (unsigned long)s->cpu.native_calls);
                {   /* the SH-2s: time, and what the recompiler did, per frame */
                    double q = SYSCLOCK_ARM11 / 1000.0 * 100;
                    fprintf(slog, "SH-2 per frame: master %.2f ms, slave %.2f ms | master: %lu blocks, %lu sent back, %lu memory calls, %lu interpreted | slave: %lu blocks, %lu sent back, %lu memory calls, %lu interpreted\n",
                        s->t_master / q, s->t_slave / q, (unsigned long)s->cpu.n_disp / 100, (unsigned long)s->cpu.n_fb / 100, (unsigned long)s->cpu.n_mem / 100, (unsigned long)s->cpu.n_int / 100,
                        (unsigned long)s->slave.n_disp / 100, (unsigned long)s->slave.n_fb / 100, (unsigned long)s->slave.n_mem / 100, (unsigned long)s->slave.n_int / 100);
                    fprintf(slog, "movie decoder stand-ins: %lu %lu %lu %lu slices, %lu instructions a frame done natively | calls %lu, in interrupt %lu, prologue %lu, head %lu (last %08lX), depth %d\n", (unsigned long)s->cpu.nat_runs[0], (unsigned long)s->cpu.nat_runs[1], (unsigned long)s->cpu.nat_runs[2], (unsigned long)s->cpu.nat_runs[3], (unsigned long)s->cpu.nat_insns / 100, (unsigned long)s->cpu.nat_seen[0], (unsigned long)s->cpu.nat_seen[1], (unsigned long)s->cpu.nat_seen[2], (unsigned long)s->cpu.nat_seen[3], (unsigned long)s->cpu.nat_last, s->cpu.exc_depth);
                    for (int q = 0; q < NAT_KINDS; q++) s->cpu.nat_runs[q] = 0; s->cpu.nat_insns = 0;
                    fprintf(slog, "DMA per frame: %lu bytes copied straight, %lu unit by unit\n", (unsigned long)s->dma_fast / 100, (unsigned long)s->dma_slow / 100); s->dma_fast = s->dma_slow = 0;
                    for (int w = 0; w < 2; w++) {   /* why translated code came back to the run loop, and where */
                        ds_sh2 *x = w ? &s->slave : &s->cpu;
                        fprintf(slog, "back to the run loop a frame (%s): wait %lu, time up %lu, interrupt %lu, movie loop %lu, outside RAM-H %lu, not translated %lu, other %lu | at",
                                w ? "slave" : "master", (unsigned long)x->exitn[0] / 100, (unsigned long)x->exitn[1] / 100, (unsigned long)x->exitn[2] / 100, (unsigned long)x->exitn[3] / 100, (unsigned long)x->exitn[4] / 100, (unsigned long)x->exitn[5] / 100, (unsigned long)x->exitn[6] / 100);
                        for (int t = 0; t < 4; t++) { int bq = -1; for (int q = 0; q < 16; q++) if (x->exit_cnt[q] && (bq < 0 || x->exit_cnt[q] > x->exit_cnt[bq])) bq = q; if (bq < 0) break; fprintf(slog, " %08lX %lu", (unsigned long)x->exit_pc[bq], (unsigned long)x->exit_cnt[bq] / 100); x->exit_cnt[bq] = 0; }
                        fprintf(slog, "\n"); memset(x->exitn, 0, sizeof x->exitn); memset(x->exit_cnt, 0, sizeof x->exit_cnt); memset(x->exit_pc, 0, sizeof x->exit_pc);
                    }
                    for (int w = 0; w < 2; w++) {   /* where the memory calls went: the 4 busiest 1 MB areas */
                        ds_sh2 *x = w ? &s->slave : &s->cpu; uint32_t tot = 0; for (int q = 0; q < 256; q++) tot += x->n_memr[q];
                        if (tot) { fprintf(slog, "memory calls by area (%s):", w ? "slave" : "master");
                            for (int t = 0; t < 4; t++) { int bq = -1; for (int q = 0; q < 256; q++) if (x->n_memr[q] && (bq < 0 || x->n_memr[q] > x->n_memr[bq])) bq = q; if (bq < 0) break; fprintf(slog, " %03X00000 %lu", bq, (unsigned long)x->n_memr[bq] / 100); x->n_memr[bq] = 0; }
                            fprintf(slog, " a frame\n"); }
                        memset(x->n_memr, 0, sizeof x->n_memr); }
                    s->t_master = s->t_slave = 0; s->cpu.n_disp = s->cpu.n_fb = s->cpu.n_mem = s->cpu.n_int = 0; s->slave.n_disp = s->slave.n_fb = s->slave.n_mem = s->slave.n_int = 0;
                    if (deep) { fprintf(slog, "sent back most:");
                    for (int t = 0; t < 12; t++) { int bi = 0; for (int q2 = 1; q2 < 65536; q2++) if (fbop[q2] > fbop[bi]) bi = q2; if (!fbop[bi]) break; fprintf(slog, " %04X:%lu", bi, (unsigned long)fbop[bi] / 100); fbop[bi] = 0; }
                    memset(fbop, 0, sizeof fbop); fprintf(slog, "\n"); }
                }
                {   /* the 68000: instructions per frame and where they go */
                    { extern uint32_t ds_dsp_cnt[4], ds_dsp_bad; extern int ds_dsp_check; fprintf(slog, "reverb: %lu programs taken in, %lu samples made, loudest in %lu, out %lu, both ways %lu differ of %d, rests %lu\n", (unsigned long)ds_dsp_cnt[0], (unsigned long)ds_dsp_cnt[1], (unsigned long)ds_dsp_cnt[2], (unsigned long)ds_dsp_cnt[3], (unsigned long)ds_dsp_bad, ds_dsp_check >> 4, (unsigned long)so.rests); memset(ds_dsp_cnt, 0, sizeof ds_dsp_cnt); } { int sn = 0, sh = 0; for (int q = 0; q < 32; q++) { sn += s->aud[q].on; sh += s->aud[q].on && s->aud[q].strm; } fprintf(slog, "sound: %d voices sounding (%d streamed, held to game time), %lu samples dropped, loudest %d, %lu cut at full scale, %lu held for the game, %lu times the DSP ran dry, %u chunks queued, core 1 %.1f%% busy\n", sn, sh, (unsigned long)so.drop, so.peak, (unsigned long)s->aud_clip, (unsigned long)s->aud_held, (unsigned long)so.dry, (unsigned)so_queued(), so.slices ? 100.0 * (double)so.ticks / (double)(so.slices * 8.0 * (SYSCLOCK_ARM11 / 15782.0)) : 0.0); so.peak = 0; so.ticks = 0; so.slices = 0; s->aud_clip = s->aud_held = 0; so.dry = 0; }
                    fprintf(slog, "68000: %lu instructions a frame; top spots:", (unsigned long)((s->snd.icount - snd_ic0) / 100)); snd_ic0 = s->snd.icount;
                    uint64_t tot = 0; if (deep) for (int q = 0; q < 32768; q++) tot += prof68[q];
                    for (int t = 0; t < 8 && tot; t++) { int bi = 0; for (int q = 1; q < 32768; q++) if (prof68[q] > prof68[bi]) bi = q; if (!prof68[bi]) break; fprintf(slog, " %05X %.1f%%", bi << 4, 100.0 * prof68[bi] / tot); prof68[bi] = 0; }
                    if (deep) memset(prof68, 0, sizeof prof68); fprintf(slog, "\n");
                }
                { extern uint32_t ds_snd_ghost, ds_snd_rekey, ds_snd_fm, ds_snd_noise; fprintf(slog, "sound voices playing %d, voice monitor reads %lu | key-ons so far: FM %lu, noise %lu, held ones left alone %lu (%lu of them with a new sample)\n", s->vox_on, (unsigned long)s->mon_reads, (unsigned long)ds_snd_fm, (unsigned long)ds_snd_noise, (unsigned long)ds_snd_ghost, (unsigned long)ds_snd_rekey); } s->mon_reads = 0;
                fprintf(slog, "master r0-3 %08lX %08lX %08lX %08lX t %d | FFCA6 %02X\n", (unsigned long)s->cpu.r[0], (unsigned long)s->cpu.r[1], (unsigned long)s->cpu.r[2], (unsigned long)s->cpu.r[3], (int)(s->cpu.sr & 1), s->hwram[0xFFCA6]);
                { fprintf(slog, "master sleep %d idle %d loop_n %d irq_level %d | code", s->cpu.sleeping, s->cpu.idle_hint, s->cpu.loop_n, s->cpu.irq_level);
                  uint32_t at = (s->cpu.pc & 0xFFFFF) & ~0x1Fu; if (at >= 0x20) at -= 0x20;
                  for (int q = 0; q < 0x60; q += 2) fprintf(slog, "%s%04X", q % 32 ? " " : (q ? " |" : " "), (unsigned)(s->hwram[at + q] << 8 | s->hwram[at + q + 1]));
                  fprintf(slog, " (from %05lX)\n", (unsigned long)at); }
                if (s->cdb) { char cl[400]; ds_cdb_state(s->cdb, cl, sizeof cl); fprintf(slog, "%s\n", cl); }
                fprintf(slog, "master pc %08lX pr %08lX r4 %08lX sr %03lX gbr %08lX | slave pc %08lX r4 %08lX gbr %08lX sleep %d | FFC44 %08lX FFC48 %08lX\n", (unsigned long)s->cpu.pc, (unsigned long)s->cpu.pr, (unsigned long)s->cpu.r[4], (unsigned long)s->cpu.sr, (unsigned long)s->cpu.gbr,
                        (unsigned long)s->slave.pc, (unsigned long)s->slave.r[4], (unsigned long)s->slave.gbr, s->slave.sleeping,
                        (unsigned long)((uint32_t)s->hwram[0xFFC44] << 24 | (uint32_t)s->hwram[0xFFC45] << 16 | (uint32_t)s->hwram[0xFFC46] << 8 | s->hwram[0xFFC47]),
                        (unsigned long)((uint32_t)s->hwram[0xFFC48] << 24 | (uint32_t)s->hwram[0xFFC49] << 16 | (uint32_t)s->hwram[0xFFC4A] << 8 | s->hwram[0xFFC4B]));
                if (jit) { uint32_t jb, jf, ji, jk; ds_jit_stats(jit, &jb, &jf, &ji, &jk); fprintf(slog, "recompiler: %lu blocks, %lu KB, %lu flushes, %lu code writes", (unsigned long)jb, (unsigned long)jk, (unsigned long)jf, (unsigned long)ji); { uint32_t kk, ku = ds_jit_reused(jit, &kk); fprintf(slog, ", %lu blocks given back from kept translations (%lu KB kept)\n", (unsigned long)ku, (unsigned long)kk); } }
                s->t_sh2 = tsum; s->t_snd = 0; s->t_vdp1 = 0;
                uint32_t tot = 0; if (deep) for (int i = 0; i < 32768; i++) tot += prof[i];
                if (deep) fprintf(slog, "profile to frame %lu (%lu instructions in work RAM):\n", (unsigned long)s->frame, (unsigned long)tot);
                for (int k = 0; k < 16 && deep; k++) {
                    int best = 0; for (int i = 1; i < 32768; i++) if (prof[i] > prof[best]) best = i;
                    if (!prof[best]) break;
                    fprintf(slog, "  %08lX %5.1f%%\n", 0x06000000ul + (unsigned long)best * 32, tot ? prof[best] * 100.0 / tot : 0.0);
                    prof[best] = 0;
                }
                if (deep) memset(prof, 0, sizeof prof);
            }
            if (deep && (s->frame == 120 || s->frame == 300 || s->frame == 600 || s->frame == 900 || s->frame == 1500)) {   /* video memory snapshots for checking the renderers on the PC (stay on the SD card) */
                char fn[64]; snprintf(fn, sizeof fn, "sdmc:/3ds/ds/satdump_%lu.bin", (unsigned long)s->frame);
                FILE *f = fopen(fn, "wb");
                if (f) {
                    fwrite("SATDUMP1", 1, 8, f);
                    fwrite(s->vdp2reg, 1, 0x200, f); fwrite(s->cram, 1, 0x1000, f); fwrite(s->vdp2vram, 1, 0x80000, f);
                    fwrite(s->vdp1reg, 1, 0x20, f); fwrite(s->vdp1vram, 1, 0x80000, f); fwrite(s->vdp1fb, 1, 0x40000, f);
                    fclose(f);
                    if (slog) { fprintf(slog, "dump %s\n", fn); fflush(slog); }
                }
            }
            tsum += dt; ndt++; if (dt > tmax) tmax = dt;
        }
        if (s && (++shown % 60 == 0 || s->stopped) && menu_wants_info()) {   /* the test page: once a second */
            double ms = ndt ? (double)tsum / ndt / (SYSCLOCK_ARM11 / 1000.0) : 0, msmax = (double)tmax / (SYSCLOCK_ARM11 / 1000.0); int n = 0;
            #define IL(...) snprintf(mn.info[n++], sizeof mn.info[0], __VA_ARGS__)
            IL("%s %s", s->stopped ? "STOPPED" : "running", jit ? "(recompiler)" : "(interpreter)");
            IL("frames %lu", (unsigned long)s->frame);
            IL("a frame takes %.2f ms, longest %.2f", ms, msmax);
            IL("CPU pc %08lX slave pc %08lX", (unsigned long)s->cpu.pc, (unsigned long)s->slave.pc);
            IL("sound CPU %s pc %06lX", s->snd_on ? "on" : "off", (unsigned long)s->snd.pc);
            IL("saves written %lu, failed %lu", (unsigned long)s->bup_saves, (unsigned long)s->bup_fails);
            for (int i = 0; n < INFO_LINES; i++) IL("%.40s", i < 12 ? ds_sat_log_line(s, i) : "");
            menu_redraw();
        }
        if (s && s->bup_saves != saves0) { saves0 = s->bup_saves; menu_toast("Game saved"); }
        if (s && s->bup_fails != fails0) { fails0 = s->bup_fails; menu_toast("Save failed, SD card?"); }
        if (s) {                                                    /* the party and the fight, for the menu; a fight brings its section up by itself */
            int on0 = lf.on, lv = live_tick(s->hwram, s->lwram);
            if (((lv & 1) && menu_page() == 1) || ((lv & 2) && menu_page() == 2)) menu_redraw();
            if (lf.on != on0) { if (menu_fight(lf.on)) bot_wake(); ds_sat_logf(s, lf.on ? "fight: %d kinds of foes, first %d x%d" : "fight over", lf.kinds, lf.f[0].id, lf.f[0].n); }
        }
        int txt = s ? menu_tick() : 0;
        /* with core 2 showing the picture itself, this core only touches the bottom screen, and only when its text changed (flushing and
         * swapping both screens every frame took core 0's time from the game) */
        u64 fl0 = svcGetSystemTick();
        if (!vt) { gfxFlushBuffers(); gfxSwapBuffers(); }
        else if (txt) bot_flush();
        t_fb += svcGetSystemTick() - fl0;
        /* the pace: the Saturn's own frame rate (263 lines at 15734 a second, 59.83 a second) kept by the clock, not by waiting
         * for the 3DS's next screen refresh. Waiting for the refresh made every frame that ran a little over 1/60 s cost two
         * refreshes, so the game fell well behind the sound (which keeps real time on core 1): streamed sound, such as the
         * movie's, then ran out of new data and played old data again. A frame never starts before its turn (never faster than the Saturn, the owner's
         * call); a slow frame's lost time is let go, not made up. The new picture shows at the next refresh either way. */
        if (s && !s->stopped && !mn.paused) {
            static u64 next; const u64 per = (u64)(SYSCLOCK_ARM11 * 263.0 / 15734.0); static int ff0; if (ff != ff0) { ff0 = ff; next = 0; wreset = 1; }
            u64 now = svcGetSystemTick();
            if (!next || now > next + 6 * per) { if (next) lost++; next = now; }   /* up to 6 frames (0.1 s) behind is made up by running the next frames back to back, so the average stays the Saturn's (a real 3DS stalls now and then, e.g. writing to the SD card: letting every such stall go kept the game at ~93%, and streamed sound ran dry) */   /* late by more than a frame: start now, nothing made up (a hard cap at the Saturn's speed); less (a sleep ending a little late) is carried, so the average is the Saturn's rate exactly */
            if (ff == 4) next = now;
            if (now < next) { svcSleepThread((s64)((next - now) * 1000000000.0 / SYSCLOCK_ARM11)); t_sleep += next - now; }
            next += ff ? per / (ff + 1) : per;
            static u64 w0; static u32 f0; if (wreset) { wreset = 0; w0 = 0; }
            if (s->frame % 100 == 0 && slog) {
                if (w0) { double q = SYSCLOCK_ARM11 / 1000.0 * (s->frame - f0);
                    fprintf(slog, "game speed: %.1f%% of the Saturn's (frames by the wall clock) | core 0 outside the game, ms a frame: hand-over %.2f, lock wait %.2f, screens %.2f, sleep %.2f, loop total %.2f; %lu frames late by over a frame\n",
                        100.0 * (s->frame - f0) * per / (double)(svcGetSystemTick() - w0), t_hand / q, t_lock / q, t_fb / q, t_sleep / q, t_rest / q, (unsigned long)lost); }
                t_hand = t_lock = t_fb = t_sleep = t_rest = 0; lost = 0;
                { uint32_t dh, dm, df; ds_disc_cache_stats(fdisc, &dh, &dm, &df); fprintf(slog, "disc: %lu sectors from memory, %lu from the card by the game, %lu read ahead | main CPU lines spent only waiting for the drive: %lu\n", (unsigned long)dh, (unsigned long)dm, (unsigned long)df, (unsigned long)s->cd_wait_lines); s->cd_wait_lines = 0; }
                { extern uint32_t ds_mix_n[3], ds_mix_d[4]; extern int ds_mix_cmp; fprintf(slog, "mixer a frame: %lu short, %lu silent, %lu long", (unsigned long)ds_mix_n[0] / 100, (unsigned long)ds_mix_n[1] / 100, (unsigned long)ds_mix_n[2] / 100); ds_mix_n[0] = ds_mix_n[1] = ds_mix_n[2] = 0;
                    if (ds_mix_cmp) fprintf(slog, " | both ways: %lu samples, %lu over 128 apart, most %lu, loudest %lu", (unsigned long)ds_mix_d[0], (unsigned long)ds_mix_d[1], (unsigned long)ds_mix_d[2], (unsigned long)ds_mix_d[3]);
                    fprintf(slog, "\n"); }
                fprintf(slog, "sound lock from the game's side: %lu a frame, %lu waited, %.2f ms a frame waiting\n", (unsigned long)lk_n / 100, (unsigned long)lk_wait / 100, lk_t / (SYSCLOCK_ARM11 / 1000.0) / 100); lk_n = lk_wait = 0; lk_t = 0;
                w0 = svcGetSystemTick(); f0 = s->frame;
            }
        } else gspWaitForVBlank();
        t_loop0 = lp0;
    }
    set_due = 1; set_write();
    if (lgw) fclose(lgw);
    if (trace) fclose(trace);
    vt_free(vt);
    if (s) so_stop();
    da_stop();
    ds_sat_free(s);
    ds_jit_free(jit); menu_free(); live_free();
    to_bot(); printf("\x1b[2J"); to_top(); printf("\x1b[2J");
}

int main(void) {
    gfxInitDefault();
#ifdef DS_ENHANCED                                  /* the New 3DS / New 2DS XL build: needs the faster CPU and extra memory of those models */
    {
        bool is_new = false; aptInit(); APT_CheckNew3DS(&is_new); aptExit();
        if (!is_new) {
            consoleInit(GFX_BOTTOM, NULL);
            printf("\x1b[2;2HThis is the enhanced build.\n\n  It needs a New 3DS or New 2DS XL.\n  Please use the standard build\n  (ds3ds.3dsx) on this system.\n\n  Press START to exit.");
            while (aptMainLoop()) { hidScanInput(); if (hidKeysDown() & KEY_START) break; gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank(); }
            gfxExit(); return 0;
        }
        osSetSpeedupEnable(true);                   /* 804 MHz CPU and the L2 cache */
    }
#endif
    consoleInit(GFX_TOP, &con_top_);
    consoleInit(GFX_BOTTOM, &con_bot_);
    to_top();
    satcore_test();
    gfxExit();
    return 0;
}
