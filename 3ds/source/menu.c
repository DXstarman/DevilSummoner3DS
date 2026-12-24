/* The bottom-screen menu: see menu.h. Original code; every picture and letter comes from the player's disc. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "menu.h"
#include "ds_film.h"
#include "live.h"

menu_state mn;
enum { P_MAIN, P_PARTY, P_OPT, P_SCR, P_BTN, P_STATE, P_CREDITS, P_INFO, P_QUIT };
static uint16_t *emb;                                          /* the title picture's five emblems, 33 x 33 each, one above the other */
static uint16_t *cv;                                    /* the screen being put together */
static uint8_t *f16, *f8, *tuki; static size_t n16, n8, ntuki;
static int sure;                                               /* 1 / 2: Save state / Load state was touched once, the second touch does it */
static int page, dirty = 1, hot = -1, hot_t, toast_t; static char toast[32];
/* the Credits section: the owner's words. Up to nine lines, in letters the game's font has (A-Z a-z 0-9 - : . ' ! ? > / < ( ) , & # %); a * in front: in yellow */
static const char *const credits[] = { "*DISCLAIMER!!!", "*THIS PROJECT WAS", "*MADE USING AI!", "AI Used: Claude AI", "Maker: u/DXstarman", "English Translation:", "u/janos42us", "*THE ENGLISH TRANSLATION", "*WAS ALSO MADE WITH AI!!!" };
static const uint16_t WHITE = 0xFFFF, YELLOW = 0xFFE0, GREY = 0xBDF7;   /* the game's own Yes / No choice shows the chosen word in yellow */

static void px(int x, int y, uint16_t c) { if ((unsigned)x < 320 && (unsigned)y < 240) cv[y * 320 + x] = c; }
static uint16_t half(uint16_t a, uint16_t b) { return (uint16_t)(((a & 0xF7DE) >> 1) + ((b & 0xF7DE) >> 1)); }
static uint16_t sat565(unsigned p) { return (uint16_t)((p & 31) << 11 | (p >> 5 & 31) << 6 | (p >> 10 & 31)); }

/* where a letter is in FONT16.FON (the game's 16x16 menu font) and FONT8.FON (8x8): the same order for these, except as noted */
static int glyph(int c, int small) {
    if (c >= '0' && c <= '9') return 1 + c - '0';
    if (c >= 'A' && c <= 'Z') return 11 + c - 'A';
    if (c >= 'a' && c <= 'z') return 37 + c - 'a';
    switch (c) {
    case '-': return small ? 174 : 269; case ':': return 175; case '.': return 176; case '\'': return 178; case '!': return 179; case '?': return 180;
    case '>': return 197; case '/': return 198; case '<': return 201; case '(': return small ? 202 : 202; case ')': return 203; case ',': return small ? -1 : 204;
    case '_': return small ? 177 : -1; case '[': return small ? 181 : -1; case ']': return small ? 182 : -1; case '&': return 183; case '#': return 186; case '%': return small ? -1 : 264;
    }
    return -1;
}
/* one letter; big ones take only the width they have, small ones 8. returns the step to the next */
static int letter(int x, int y, int c, uint16_t col, int small, int show) {
    int g = glyph(c, small);
    if (small) {
        if (show && g >= 0 && f8 && (size_t)(g + 1) * 8 <= n8) for (int j = 0; j < 8; j++) for (int i = 0; i < 8; i++) if (f8[g * 8 + j] >> (7 - i) & 1) px(x + i, y + j, col);
        return 8;
    }
    if (c == ' ') return 7;
    if (g < 0 || !f16 || (size_t)(g + 1) * 32 > n16) return 7;
    const uint8_t *q = f16 + g * 32; unsigned all = 0; for (int j = 0; j < 16; j++) all |= (unsigned)q[j * 2] << 8 | q[j * 2 + 1];
    if (!all) return 7;
    int l = 0, r = 15; while (!(all >> (15 - l) & 1)) l++; while (!(all >> (15 - r) & 1)) r--;
    if (show) for (int pass = 0; pass < 2; pass++) for (int j = 0; j < 16; j++) { unsigned v = (unsigned)q[j * 2] << 8 | q[j * 2 + 1]; for (int i = l; i <= r; i++) if (v >> (15 - i) & 1) px(x + i - l + !pass, y + j + !pass, pass ? col : 0); }
    return r - l + 3;
}
static int text_w(const char *t) { int w = 0; for (; *t; t++) w += letter(0, 0, (unsigned char)*t, 0, 0, 0); return w; }
static void text(int x, int y, const char *t, uint16_t col) { for (; *t; t++) x += letter(x, y, (unsigned char)*t, col, 0, 1); }
static void text_c(int x, int y, const char *t, uint16_t col) { text(x - text_w(t) / 2, y, t, col); }
static void small(int x, int y, const char *t, uint16_t col) { for (; *t; t++) x += letter(x, y, (unsigned char)*t, col, 1, 1); }

/* a cell of TUKI.CHR (8x8, 16-bit; bit 15 = drawn), cut to w x h; thin = half see-through (the window's dark inside always is, its lines are not) */
static uint16_t tint(uint16_t c) {                              /* the game's green window in another colour: the same light and dark */
    int r = c >> 11, g = c >> 6 & 31, b = c & 31, k = r > b ? r : b;
    switch (mn.col) {
    case 1: return (uint16_t)(k << 11 | (k + g / 3 > 31 ? 31 : k + g / 3) << 6 | g);
    case 2: return (uint16_t)(g << 11 | k << 6 | k);
    case 3: return (uint16_t)((g * 3 / 4) << 11 | k << 6 | g);
    case 4: return (uint16_t)(g << 11 | (g * 3 / 4) << 6 | k / 2);
    case 5: return (uint16_t)((g * 7 / 8) << 11 | (g * 7 / 8) << 6 | g * 7 / 8);
    }
    return c;
}
static void cell(int x, int y, int t, int w, int h, int thin) {
    if (!tuki || (size_t)(t + 1) * 128 > ntuki) return;
    const uint8_t *c = tuki + t * 128;
    for (int j = 0; j < h && j < 8; j++) for (int i = 0; i < w && i < 8; i++) {
        unsigned v = (unsigned)c[(j * 8 + i) * 2] << 8 | c[(j * 8 + i) * 2 + 1];
        if ((v & 0x8000) && (unsigned)(x + i) < 320 && (unsigned)(y + j) < 240) { uint16_t q = sat565(v); if (t >= 3 && t <= 11) q = tint(q); px(x + i, y + j, thin || (v >> 5 & 31) < 9 ? half(q, cv[(y + j) * 320 + x + i]) : q); }
    }
}
/* the game's window (cells 3..11: corners, edges, inside), any size from 16 x 16 */
static void window(int x, int y, int w, int h) {
    for (int j = 0; j < h; ) {
        int row = j == 0 ? 0 : j >= h - 8 ? 2 : 1, ch = row == 1 && h - 8 - j < 8 ? h - 8 - j : 8;
        for (int i = 0; i < w; ) {
            int col = i == 0 ? 0 : i >= w - 8 ? 2 : 1, cw = col == 1 && w - 8 - i < 8 ? w - 8 - i : 8;
            cell(x + i, y + j, 3 + row * 3 + col, cw, ch, row == 1 && col == 1); i += cw;
        }
        j += ch;
    }
}
static void moon(int x, int y, int k) { for (int i = 0; i < 4; i++) cell(x + (i & 1) * 8, y + (i >> 1) * 8, 32 + 4 * k + i, 8, 8, 0); }

/* the pictures behind the menu (Screen > Menu picture), all from the player's disc, made as tall as the screen and darkened so the words stand out:
 * the Kuzunoha insignia (last picture of the title's movie, where it stands alone), the summoner's seal (the clip shown when the game goes to
 * DDS-NET), the star (a story clip), the coin (the title's movie again), the gun-type COMP (the opening), the title picture. from..to: pictures decoded, the last one is kept;
 * zoom in 1/8; cut: taken off every colour, gain in 1/16 */
static const struct { const char *file; int from, to, zoom, cut, gain; } bk_[MENU_PICS] = {
    { "TAITLFIX.CPK", 107, 107, 8, 0, 20 }, { "BGDATA/DDS.CPK", 20, 20, 8, 40, 11 }, { "BGDATA/MAHO.CPK", 12, 16, 12, 0, 8 }, { "TAITLFIX.CPK", 40, 40, 8, 0, 9 }, { "OPENING.CPK", 600, 600, 8, 0, 11 }, { NULL, 0, 0, 0, 0, 0 } };
static uint16_t *backs[MENU_PICS];
static uint16_t *film_back(ds_disc *d, int i) {
    ds_film *f = ds_film_open(d, bk_[i].file); if (!f) return NULL;
    const int w = f->width, h = f->height, to = bk_[i].to < f->nvideo ? bk_[i].to : f->nvideo - 1, zd = 240 * bk_[i].zoom; int ok = 0;
    uint8_t *p = calloc((size_t)w * h, 3); uint16_t *o = calloc(320 * 240, 2);
    if (p && o && w > 1 && h > 1) for (int k = bk_[i].from < to ? bk_[i].from : to; k <= to; k++) ok = ds_film_frame(f, k, p) == 0;
    if (ok) for (int y = 0; y < 240; y++) for (int x = 0; x < 320; x++) {
        int sy = h * 128 + (2 * y + 1 - 240) * h * 1024 / zd - 128, sx = w * 128 + (2 * x + 1 - 320) * h * 1024 / zd - 128, c[3];   /* 24.8 */
        if (sx < 0 || sx > (w - 1) * 256 - 1) continue;                      /* beside a narrow picture: black */
        if (sy < 0) sy = 0;
        if (sy > (h - 1) * 256 - 1) sy = (h - 1) * 256 - 1;
        const uint8_t *q = p + ((sy >> 8) * w + (sx >> 8)) * 3; int fx = sx & 255, fy = sy & 255;
        for (int k = 0; k < 3; k++) {
            int v = ((q[k] * (256 - fx) + q[k + 3] * fx) * (256 - fy) + (q[k + w * 3] * (256 - fx) + q[k + 3 + w * 3] * fx) * fy) >> 16;
            c[k] = v > bk_[i].cut ? (v - bk_[i].cut) * bk_[i].gain / 16 : 0;
        }
        o[y * 320 + x] = (uint16_t)((c[0] >> 3) << 11 | (c[1] >> 2) << 5 | c[2] >> 3);
    }
    free(p); ds_film_close(f); if (!ok) { free(o); o = NULL; } return o;
}

void menu_init(ds_disc *d) {
    cv = malloc(320 * 240 * 2);
    f16 = ds_disc_read_file(d, "FONT16.FON", &n16); f8 = ds_disc_read_file(d, "FONT8.FON", &n8); tuki = ds_disc_read_file(d, "TUKI.CHR", &ntuki);
    for (int i = 0; i < MENU_PICS; i++) if (bk_[i].file) backs[i] = film_back(d, i);
    uint16_t *back = backs[MENU_PICS - 1] = calloc(1, 320 * 240 * 2);
    /* TESTLOGO.COF: the title picture, 352 x 240 of (0x80, blue, green, red). The middle 320 of it is the last of the choices */
    size_t n = 0; uint8_t *l = ds_disc_read_file(d, "TESTLOGO.COF", &n);
    if (l && back && n >= 352 * 240 * 4) for (int y = 0; y < 240; y++) for (int x = 0; x < 320; x++) {
        const uint8_t *p = l + (y * 352 + x + 16) * 4; back[y * 320 + x] = (uint16_t)((p[3] * 3 >> 6) << 11 | (p[2] * 3 >> 5) << 5 | p[1] * 3 >> 6);
    }
    static const int ex[5] = { 51, 112, 174, 236, 297 };       /* the middles of the emblems in it, all at height 128 */
    if (l && n >= 352 * 240 * 4 && (emb = calloc(5 * 33 * 33, 2))) for (int e = 0; e < 5; e++) for (int y = -16; y <= 16; y++) for (int x = -16; x <= 16; x++) {
        const uint8_t *p = l + ((y + 128) * 352 + x + ex[e]) * 4;
        if (abs(x) + abs(y) <= 16) emb[(e * 33 + y + 16) * 33 + x + 16] = (uint16_t)((p[3] >> 3) << 11 | (p[2] >> 2) << 5 | p[1] >> 3) | 0x20;   /* never 0: that is see-through */
    }
    free(l); page = P_MAIN; dirty = 1;
}
/* the game's window down each side of the picture, with the title's emblems or the moon's eight phases in it. Put together on the menu's own page, which is drawn anew after */
void menu_border(int kind, int pw, uint16_t *o) {
    memset(o, 0, 400 * 240 * 2); int w = (400 - pw) / 2; if (!kind || !cv || w < 16) return;
    memset(cv, 0, 320 * 240 * 2); window(0, 0, w, 240);
    if (kind == 1 && emb) {                                    /* whole, or 19 x 19 beside the wider pictures (battles): each dot the middle of the ones it stands for */
        int z = w >= 36 ? 33 : 19;
        for (int e = 0; e < 5; e++) for (int y = 0; y < z; y++) for (int x = 0; x < z; x++) {
            int n = 0, all = 0, r = 0, g = 0, b = 0;
            for (int v = y * 33 / z; v < ((y + 1) * 33 + z - 1) / z; v++) for (int u = x * 33 / z; u < ((x + 1) * 33 + z - 1) / z; u++) { uint16_t c = emb[(e * 33 + v) * 33 + u]; all++; if (c) { n++; r += c >> 11; g += c >> 5 & 63; b += c & 31; } }
            if (n * 2 >= all && n) px(w / 2 - z / 2 + x, 28 + e * 46 - z / 2 + y, (uint16_t)((r / n) << 11 | (g / n) << 5 | b / n));
        }
    }
    if (kind == 2) for (int k = 0; k < 8; k++) moon(w / 2 - 8, 13 + k * 28, k);
    for (int x = 0; x < w; x++) for (int y = 0; y < 240; y++) o[x * 240 + 239 - y] = o[(400 - w + x) * 240 + 239 - y] = cv[y * 320 + x];
    dirty = 1;
}
void menu_free(void) { free(emb); emb = NULL; free(cv); for (int i = 0; i < MENU_PICS; i++) { free(backs[i]); backs[i] = NULL; } free(f16); free(f8); free(tuki); cv = NULL; f16 = f8 = tuki = NULL; }
void menu_redraw(void) { dirty = 1; }
int menu_page(void) { return page; }
void menu_open(int p) { page = p == P_PARTY ? p : P_MAIN; dirty = 1; }
void menu_keys_std(void) { static const uint8_t k[KEYS] = { FN_A, FN_B, FN_C, FN_X, FN_L, FN_R, FN_PREV, FN_NEXT, FN_START, FN_FAST }; memcpy(mn.key, k, sizeof k); }   /* MY CHOICE of layout */
static const char *const key_name[KEYS] = { "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "Start", "C-stick" };
int menu_wants_info(void) { return page == P_INFO; }
void menu_toast(const char *t) { snprintf(toast, sizeof toast, "%s", t); toast_t = 180; dirty = 1; }

enum { ROW_Y = 38, ROW_STEP = 28, ROW_H = 26, ROWS = 7, TX = 4, HALF = 148 };       /* TX: the words' place in a row */
static void go(int p) {
    if (p == P_STATE) {                                        /* it opens on the first empty slot; with none left, on the oldest state */
        int k = 0; while (k < 3 && mn.st_have[k]) k++;
        if (k == 3) { k = 0; for (int i = 1; i < 3; i++) if ((mn.st_have[i] == 1 ? mn.st_date[i] : 0) < (mn.st_have[k] == 1 ? mn.st_date[k] : 0)) k = i; }
        mn.slot = k;
    }
    page = p; sure = 0; hot = -1; hot_t = 0; }
static void set_fs(int v) { mn.fs = v; mn.changed = 1; }
static void turn(int *v, int n, int down) { *v = (*v + (down ? n - 1 : 1)) % n; mn.changed = 1; }
static void press(int row, int down, int right, int lessx) {    /* down: the left half of a setting; right: the right one of two boxes in a row; lessx: the left end of such a box */
    hot = row + (right ? 16 : 0); hot_t = 12; dirty = 1;
    if (page == P_MAIN) switch (row) {
        case 2: mn.paused = !mn.paused; break;
        case 3: go(P_CREDITS); break;
        case 4: go(P_QUIT); break;
    }
    else if (row == ROWS - 1) go(P_MAIN);
    else if (page == P_BTN) {
        if (row == 5) menu_keys_std(); else { uint8_t *k = &mn.key[row * 2 + right]; *k = (uint8_t)((*k + (lessx ? FN_N - 1 : 1)) % FN_N); }
        mn.changed = 1;
    }
    else if (page == P_OPT) {
        if (row == 4) { mn.echo = !mn.echo; mn.changed = 1; }
        if (row == 0) { int v = mn.vol + (down ? -1 : 1); if (v >= 0 && v <= 10) { mn.vol = v; mn.changed = 1; } }
        if (row == 1) set_fs((mn.fs + (down ? 4 : 1)) % 5);
        if (row == 2) { int v = mn.load + (down ? -1 : 1); if (v >= 0 && v <= 4) { mn.load = v; mn.changed = 1; } }
        if (row == 3) {
            turn(&mn.fast, 5, down); int k = 0; while (k < KEYS && mn.key[k] != FN_FAST) k++;
            if (mn.fast) { char t[32]; if (k < KEYS) snprintf(t, sizeof t, "Hold %s", key_name[k]); else snprintf(t, sizeof t, "Set it in Buttons"); menu_toast(t); }
        }
    } else if (page == P_SCR) {
        if (row == 0) turn(&mn.pic, 3, down);
        if (row == 1) turn(&mn.sharp, 2, down);
        if (row == 2) turn(&mn.bord, 3, down);
        if (row == 3) turn(&mn.back, MENU_PICS + 1, down);
        if (row == 4) turn(&mn.col, MENU_COLS, down);
        if (row == 5) turn(&mn.hide, 6, down);
    } else if (page == P_STATE) {
        if (row < 4) { mn.slot = lessx; sure = 0; hot = -1; }      /* one of the three pictures */
        else if (row == 4) { if (mn.st_have[mn.slot] && sure != 1) sure = 1; else { sure = 0; mn.act = 1; } }        /* an empty slot is filled at once */
        else if (mn.st_have[mn.slot] == 1) { if (sure != 2) sure = 2; else { sure = 0; mn.act = 2; } }
    } else if (page == P_QUIT && row == 5) mn.quit = 1;
}
void menu_flip(int d) { go(page >= P_QUIT ? (d > 0 ? P_MAIN : P_INFO) : (page + d + P_QUIT) % P_QUIT); dirty = 1; }   /* round and round; Quit is not among them */
void menu_touch(int x, int y) {
    if (y >= 3 && y < 35) { if (x >= 10 && x < 74) menu_flip(-1); else if (x >= 246 && x < 310) menu_flip(1); return; }     /* the title window's ends */
    if (y < ROW_Y || x < 10 || x >= 310) return;
    if (page == P_STATE && y < ROW_Y + 4 * ROW_STEP - 2) { press(0, 0, 0, (x - 10) / 100); return; }
    int r = (y - ROW_Y) / ROW_STEP; if (r >= ROWS || (y - ROW_Y) % ROW_STEP >= ROW_H) return;
    int two = page == P_BTN && r < 5, right = two && x >= 160;
    if ((page == P_MAIN && r > 1 && r < 5) || (page == P_STATE && r > 3 && r < 6) || (page != P_MAIN && r == ROWS - 1) || (page == P_OPT && r < 5) || page == P_SCR || page == P_BTN || (page == P_QUIT && r == 5)) press(r, x >= 170 && x < 236, right, (x - 10) % 152 < 56);
}
static void row_box(int r) { window(10, ROW_Y + r * ROW_STEP, 300, ROW_H); }
static void row_text(int r, const char *t) { text(26, ROW_Y + TX + r * ROW_STEP, t, r == hot ? YELLOW : WHITE); }
static void row_value(int r, const char *v, int less, int more) {
    int y = ROW_Y + TX + r * ROW_STEP; if (less) text(176, y, "<", YELLOW); if (more) text(282, y, ">", YELLOW); text_c(234, y, v, WHITE);
}
static void button(int r, const char *t) { row_box(r); text_c(160, ROW_Y + TX + r * ROW_STEP, t, r == hot ? YELLOW : WHITE); }

static void bar(int x, int y, int w, int v, int most, uint16_t c) { for (int j = 0; j < 4; j++) for (int i = 0; i < w; i++) px(x + i, y + j, most > 0 && (long)i * most < (long)v * w ? c : 0x2104); }
static void line(int x, int y, int n, int down, uint16_t c) { for (int i = 0; i <= n; i++) px(down ? x : x + i, down ? y + i : y, c); }
static void phase(int x, int y, int k) {                       /* the game's moon with the shadow it has at this phase */
    moon(x, y, 7); for (int j = 0; j < 16; j++) for (int i = 0; i < 16; i++) if (live_shadow(k, i, j) && (unsigned)(x + i) < 320 && (unsigned)(y + j) < 240) { uint16_t *q = &cv[(y + j) * 320 + x + i]; *q = half(half(half(*q, 0), 0), 0); }
}
static void draw_party(void) {
    char b[48], nm[24]; window(10, ROW_Y, 300, 48);
    if (!lp.party_ok) { text_c(160, ROW_Y + 16, "No game going on yet.", WHITE); return; }
    int k = lp.moon; phase(24, ROW_Y + 7, k);
    if (k == 0 || k == 8) snprintf(b, sizeof b, k ? "Full moon" : "New moon"); else if (k == 4 || k == 12) snprintf(b, sizeof b, "Half moon"); else snprintf(b, sizeof b, "Moon %d/8", k < 8 ? k : 16 - k);   /* as the game names them (0x060408C8) */
    text(46, ROW_Y + 7, b, WHITE);
    snprintf(b, sizeof b, "Yen %d", lp.money); text(296 - text_w(b), ROW_Y + 7, b, WHITE);
    snprintf(b, sizeof b, "Magnetite %d", lp.mag); text(296 - text_w(b), ROW_Y + 26, b, WHITE);
    for (int i = 0; i < 6; i++) {
        const live_unit *u = &lp.unit[i]; int x = 10 + i % 3 * 101, y = ROW_Y + 51 + i / 3 * 58; window(x, y, 98, 56); if (!u->kind) continue;
        live_name(u, nm); nm[11] = 0; small(x + 6, y + 7, nm, WHITE);
        bar(x + 6, y + 18, 86, u->hp, u->hpm, u->hp * 4 <= u->hpm ? 0xF800 : 0x07E0); bar(x + 6, y + 35, 86, u->mp, u->mpm, 0x3C9F);
        snprintf(b, sizeof b, "H%4d/%d", u->hp, u->hpm); small(x + 6, y + 25, b, u->hp * 4 <= u->hpm ? YELLOW : WHITE);
        snprintf(b, sizeof b, "M%4d/%d", u->mp, u->mpm); small(x + 6, y + 42, b, WHITE);
    }
}
static void thumb(int i, int x, int y) {
    for (int v = 0; v < TH_H; v++) for (int u = 0; u < TH_W; u++) px(x + u, y + v, mn.st_have[i] == 1 && mn.st_pic[i] ? mn.st_th[i][v * TH_W + u] : 0);
    if (mn.st_have[i] != 1 || !mn.st_pic[i]) { const char *t = !mn.st_have[i] ? "Empty" : mn.st_have[i] == 2 ? "Old" : "No"; small(x + TH_W / 2 - (int)strlen(t) * 4, y + 16, t, GREY); if (mn.st_have[i]) { t = mn.st_have[i] == 2 ? "version" : "picture"; small(x + TH_W / 2 - 28, y + 28, t, GREY); } }
}

static void draw(void) {
    { const uint16_t *b = mn.back >= 0 && mn.back < MENU_PICS ? backs[mn.back] : NULL; if (b) memcpy(cv, b, 320 * 240 * 2); else memset(cv, 0, 320 * 240 * 2); }
    if (mn.hidden) {                                           /* the picture alone, half as bright again: no words to read on it */
        for (int i = 0; i < 320 * 240; i++) { int r = (cv[i] >> 11) * 3 / 2, g = (cv[i] >> 5 & 63) * 3 / 2, b = (cv[i] & 31) * 3 / 2; cv[i] = (uint16_t)((r > 31 ? 31 : r) << 11 | (g > 63 ? 63 : g) << 5 | (b > 31 ? 31 : b)); }
        return;
    }
    static const char *name[] = { "Main menu", "Party", "Options", "Screen", "Buttons", "Save / load state", "Credits", "Debug info", "Quit" };
    window(10, 3, 300, 32); text(22, 11, "ZL", YELLOW); text(298 - text_w("ZR"), 11, "ZR", YELLOW);
    { const char *t = toast_t ? toast : page == P_MAIN && mn.paused ? "Paused" : name[page]; int w = text_w(t), m = w < 170; text(160 - w / 2 + (m ? 11 : 0), 11, t, toast_t ? YELLOW : WHITE); if (m) moon(160 - w / 2 - 11, 11, page & 7); }
    char b[64];
    if (page == P_MAIN) {
        button(2, mn.paused ? "Resume" : "Pause"); button(3, "Credits"); button(4, "Quit");      /* the other sections: by ZL / ZR (the owner's choice) */
    } else if (page == P_PARTY) { draw_party(); button(ROWS - 1, "Back");
    } else if (page == P_BTN) {
        static const char *fn[FN_N] = { "A", "B", "C", "X", "Y", "Z", "L", "R", "Start", "Fast", "Menu <", "Menu >", "None" };
        for (int k = 0; k < KEYS; k++) { int r = k / 2, x = k & 1 ? 162 : 10; window(x, ROW_Y + r * ROW_STEP, HALF, ROW_H); text(x + 10, ROW_Y + TX + r * ROW_STEP, key_name[k], hot == r + (k & 1 ? 16 : 0) ? YELLOW : WHITE); text(x + HALF - 8 - text_w(fn[mn.key[k]]), ROW_Y + TX + r * ROW_STEP, fn[mn.key[k]], YELLOW); }
        button(5, "Back to standard"); button(ROWS - 1, "Back");
    } else if (page == P_OPT) {
        static const char *fsn[5] = { "Auto", "Off", "1 in 2", "1 in 3", "1 in 4" };
        row_box(0); row_text(0, "Sound"); snprintf(b, sizeof b, "%d%%", mn.vol * 10); row_value(0, b, mn.vol > 0, mn.vol < 10);
        row_box(1); row_text(1, "Frame skip"); row_value(1, fsn[mn.fs], 1, 1);
        static const char *ldn[5] = { "Saturn", "2x", "4x", "8x", "16x" };
        row_box(2); row_text(2, "Load speed"); row_value(2, ldn[mn.load], mn.load > 0, mn.load < 4);
        static const char *ffn[5] = { "Off", "2x", "3x", "4x", "Max" };
        row_box(3); row_text(3, "Fast forward"); row_value(3, ffn[mn.fast], 1, 1);
        row_box(4); row_text(4, "Reverb"); row_value(4, mn.echo ? "On" : "Off", 1, 1);
        button(ROWS - 1, "Back");
    } else if (page == P_SCR) {
        static const char *mpn[MENU_PICS + 1] = { "Insignia", "Seal", "Star", "Coin", "COMP", "Title", "Off" };
        static const char *pcn[3] = { "Original", "Taller", "Full" }, *bdn[3] = { "Off", "Emblems", "Moons" };
        row_box(0); row_text(0, "Picture size"); row_value(0, pcn[mn.pic], 1, 1);
        static const char *cln[MENU_COLS] = { "Green", "Blue", "Red", "Purple", "Gold", "Grey" }, *ofn[6] = { "Never", "15 s", "30 s", "1 min", "2 min", "5 min" };
        row_box(1); row_text(1, "Picture look"); row_value(1, mn.sharp ? "Sharp" : "Smooth", 1, 1);
        row_box(2); row_text(2, "Border"); row_value(2, bdn[mn.bord], 1, 1);
        row_box(3); row_text(3, "Menu picture"); row_value(3, mpn[mn.back], 1, 1);
        row_box(4); row_text(4, "Menu color"); row_value(4, cln[mn.col], 1, 1);
        row_box(5); row_text(5, "Hide menu"); row_value(5, ofn[mn.hide], 1, 1);
        button(ROWS - 1, "Back");
    } else if (page == P_STATE) {
        for (int r = 0; r < 3; r++) {
            uint16_t c = r == mn.slot ? YELLOW : WHITE; int x = 10 + r * 101;
            window(x, ROW_Y, 98, 4 * ROW_STEP - 2); snprintf(b, sizeof b, "State %d", r + 1); text(x + 49 - text_w(b) / 2, ROW_Y + 5, b, c); thumb(r, x + 5, ROW_Y + 25);
            if (r == mn.slot) for (int k = 0; k < 2; k++) { int h = 4 * ROW_STEP - 3; uint16_t o = tint(k ? 0x07E0 : 0x9FF3); line(x + k, ROW_Y + k, 97 - 2 * k, 0, o); line(x + k, ROW_Y + h - k, 97 - 2 * k, 0, o); line(x + k, ROW_Y + k, h - 2 * k, 1, o); line(x + 97 - k, ROW_Y + k, h - 2 * k, 1, o); }
            if (mn.st_have[r] == 1) { uint8_t d[6]; ds_bup_date(mn.st_date[r], d); snprintf(b, sizeof b, "%d-%02d-%02d", 1980 + d[0], d[1], d[2]); small(x + 9, ROW_Y + 82, b, c); snprintf(b, sizeof b, "%02d:%02d", d[3], d[4]); small(x + 29, ROW_Y + 94, b, c); }
        }
        snprintf(b, sizeof b, "Save to state %d", mn.slot + 1); button(4, sure == 1 ? "Touch again to replace" : b);
        if (mn.st_have[mn.slot] == 1) snprintf(b, sizeof b, "Load state %d", mn.slot + 1); else snprintf(b, sizeof b, "Touch a state to load");
        row_box(5); text_c(160, ROW_Y + TX + 5 * ROW_STEP, sure == 2 ? "Touch again to load" : b, mn.st_have[mn.slot] != 1 ? 0x7BEF : hot == 5 ? YELLOW : WHITE);
        button(ROWS - 1, "Back");
    } else if (page == P_CREDITS) {
        window(10, ROW_Y, 300, ROW_STEP * 6 - 2); int n = (int)(sizeof credits / sizeof *credits), y = ROW_Y + (ROW_STEP * 6 - 2 - n * 17) / 2;
        for (int i = 0; i < n; i++) { int k = credits[i][0] == '*'; text_c(160, y + i * 17, credits[i] + k, k ? YELLOW : WHITE); }
        button(ROWS - 1, "Back");
    } else if (page == P_INFO) {
        window(0, ROW_Y - 2, 320, ROW_STEP * 6 + 1);
        for (int i = 0; i < INFO_LINES; i++) { char t[39]; snprintf(t, sizeof t, "%.38s", mn.info[i]); small(8, ROW_Y + 5 + i * 9, t, WHITE); }
        button(ROWS - 1, "Back");
    } else {
        window(10, ROW_Y, 300, ROW_STEP * 5 - 2);
        text_c(160, ROW_Y + 26, "Quit the game?", WHITE); text_c(160, ROW_Y + 56, "Anything you have not", GREY); text_c(160, ROW_Y + 76, "saved will be lost.", GREY);
        button(5, "Quit"); button(ROWS - 1, "Back");
    }
}
int menu_tick(void) {
    if (!cv) return 0;
    if (hot_t && !--hot_t) { hot = -1; dirty = 1; }
    if (toast_t && !--toast_t) dirty = 1;
    if (!dirty) return 0;
    dirty = 0; draw();
    u16 fw, fh; uint16_t *o = (uint16_t *)(void *)gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &fw, &fh);
    for (int y = 0; y < 240; y++) { const uint16_t *q = cv + y * 320; uint16_t *p = o + 239 - y; for (int x = 0; x < 320; x++, p += 240) *p = q[x]; }
    return 1;
}
