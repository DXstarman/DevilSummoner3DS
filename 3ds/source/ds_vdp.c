/* VDP1 and VDP2 drawing (see ds_vdp.h). Original code.
 * Done: VDP2 NBG0-3 in cell and bitmap mode (1- and 2-word pattern names, 1x1 / 2x2 characters, 16 / 256 / 2048 colours,
 *   RGB 15 and 24 bit), scroll and NBG0/1 zoom, plane sizes and map offsets, colour RAM modes, transparency, priorities, the sprite
 *   layer (frame buffer types 0-15), the back screen, colour calculation (ratio and add, top two layers), colour offset A/B, display off.
 *   VDP1: normal, scaled and distorted sprites, polygons, polylines, lines, user and system clipping, local coordinates, jumps/calls,
 *   colour modes 0-5, flips, mesh, shadow / half-luminance / half-transparency, MSB on, frame buffer erase.
 * STAND-IN or missing (flagged once in the log when the game uses them): RBG0/RBG1 rotation layers, line and vertical-cell scroll,
 *   windows, line colour screen, mosaic, special priority / special colour calculation, Gouraud shading, VDP1 end codes (treated as
 *   transparent), the 8-bit frame buffer's rotation modes, extended colour calculation and the colour calculation ratio rounding. */
#include "ds_vdp.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static inline uint32_t r16(const uint8_t *m, uint32_t a) { return (uint32_t)m[a] << 8 | m[a + 1]; }
static inline uint32_t vreg(const ds_sat *s, uint32_t off) { return r16(s->vdp2reg, off); }
static inline uint32_t v2w(const ds_sat *s, uint32_t a) { a &= 0x7FFFE; return r16(s->vdp2vram, a); }
static inline uint32_t v1w(const ds_sat *s, uint32_t a) { a &= 0x7FFFE; return r16(s->vdp1vram, a); }

static void warn(ds_sat *s, int bit, const char *what) {
    if (s->vdp_warned & (1u << bit)) return;
    s->vdp_warned |= 1u << bit;
    ds_sat_logf(s, "video: %s (not drawn yet)", what);
}

/* ======================= VDP1 ======================= */
typedef struct {
    ds_sat *s;
    int wide8;                         /* 8-bit frame buffer (1024 x 256) */
    int sx1, sy1;                      /* system clip (inclusive) */
    int ux0, uy0, ux1, uy1;            /* user clip */
    int lx, ly;                        /* local coordinates */
    int by0, by1, first, all;          /* only these rows are drawn (two cores share a picture by bands of rows); first: this band counts for the log; all: no line left out (self-test) */
    uint8_t *fb;                       /* draw here instead of the chip's frame buffer (a helper's own copy), 0: the chip's */
    uint32_t opv; int opok;            /* the last texture row looked at by row_opaque, + 1 */
    uint32_t pmod, colr, srca, w, h, ctrl;
    int gour; int32_t gt[4][3], ga[3], gb[3];   /* Gouraud shading on; the four corners' red, green, blue (0..31, in 1/65536); the same at both ends of the line being drawn */
    int lutok; uint16_t lut[256];      /* the current sprite's palette as frame buffer halfwords (colour modes 0-4), made when first needed */
} v1ctx;

static inline uint8_t *fb_of(const v1ctx *c) { return c->fb ? c->fb : c->s->vdp1fb; }
static uint32_t rgb_half(uint32_t c) { return 0x8000 | ((c >> 1) & 0x3DEF); }
/* Gouraud shading: each of red, green, blue moves by (table value - 16), held to 0..31. Only colours given as RGB (top bit set); palette
 * codes stay as they are (the manual allows RGB only) */
static inline uint32_t shade1(int c, int32_t v) { c += (int)(v >> 16) - 16; return (uint32_t)(c < 0 ? 0 : c > 31 ? 31 : c); }
static inline uint32_t shade(uint32_t col, const int32_t *v) {
    if (!(col & 0x8000)) return col;
    return 0x8000 | shade1((int)(col & 31), v[0]) | shade1((int)(col >> 5 & 31), v[1]) << 5 | shade1((int)(col >> 10 & 31), v[2]) << 10;
}
static inline void plot(v1ctx *c, int x, int y, uint32_t col) {
    if (x < 0 || y < c->by0 || y > c->by1 || x > c->sx1 || y > c->sy1) return;
    if (c->wide8 ? (x >= 1024 || y >= 256) : (x >= 512 || y >= 256)) return;
    uint32_t pm = c->pmod;
    if (pm & 0x400) {                                                /* user clipping: inside (CMOD 0) or outside (1) */
        int in = x >= c->ux0 && x <= c->ux1 && y >= c->uy0 && y <= c->uy1;
        if ((pm & 0x200) ? in : !in) return;
    }
    if ((pm & 0x100) && ((x ^ y) & 1)) return;                       /* mesh */
    uint8_t *fb = fb_of(c);
    if (c->wide8) { fb[(uint32_t)y * 1024 + (uint32_t)x] = (uint8_t)col; return; }
    uint32_t a = ((uint32_t)y * 512 + (uint32_t)x) * 2, dst = r16(fb, a);
    if (pm & 0x8000) { col = dst | 0x8000; }                         /* MSB on: only the top bit changes */
    else switch (pm & 7) {
        case 1: if (!(dst & 0x8000)) return; col = rgb_half(dst); break;   /* shadow */
        case 2: if (col & 0x8000) col = rgb_half(col); break;               /* half luminance */
        case 3: if ((dst & 0x8000) && (col & 0x8000)) col = 0x8000 | (((dst & 0x7BDE) + (col & 0x7BDE)) >> 1); break;   /* half transparent */
        case 6: if (c->gour && (col & 0x8000)) col = rgb_half(col); break;  /* shaded (by the caller), then half luminance */
        case 7: if (c->gour && (dst & 0x8000) && (col & 0x8000)) col = 0x8000 | (((dst & 0x7BDE) + (col & 0x7BDE)) >> 1); break;   /* shaded, then half transparent */
        default: break;
    }
    fb[a] = (uint8_t)(col >> 8); fb[a + 1] = (uint8_t)col;
}
/* one texel of the current sprite: returns 0 when transparent */
static inline int texel(v1ctx *c, uint32_t u, uint32_t v, uint32_t *out) {
    ds_sat *s = c->s;
    uint32_t pm = c->pmod, cm = (pm >> 3) & 7, spd = pm & 0x40, ecd = pm & 0x80, i = v * c->w + u, src = c->srca;
    switch (cm) {
    case 0: case 1: {
        uint32_t b = s->vdp1vram[(src + i / 2) & 0x7FFFF], n = (i & 1) ? (b & 15) : (b >> 4);
        if (!n && !spd) return 0;
        if (n == 15 && !ecd) return 0;                                /* end code: STAND-IN, taken as transparent */
        *out = cm == 0 ? ((c->colr & 0xFFF0) | n) : v1w(s, c->colr * 8 + n * 2);
        return 1;
    }
    case 2: case 3: case 4: {
        uint32_t b = s->vdp1vram[(src + i) & 0x7FFFF];
        if (!b && !spd) return 0;
        if (b == 255 && !ecd) return 0;
        *out = cm == 2 ? ((c->colr & 0xFFC0) | (b & 0x3F)) : cm == 3 ? ((c->colr & 0xFF80) | (b & 0x7F)) : ((c->colr & 0xFF00) | b);
        return 1;
    }
    default: {
        uint32_t w = v1w(s, src + i * 2);
        if (!w && !spd) return 0;
        if (w == 0x7FFF && !ecd) return 0;
        *out = w; return 1;
    }
    }
}
/* a plain sprite (replace mode, no MSB on, user clip or mesh) on the 16-bit frame buffer: dots go straight in, the same as plot() would put them */
static inline int plain_ref(const v1ctx *c) { return !c->wide8 && !(c->pmod & 0x8507); }
/* (modes 4..7 without c->gour: only in the self-tests, or with MSB on or the 8-bit frame buffer: unshaded) */
static inline int plain(const v1ctx *c) { uint32_t m = c->pmod; return !c->wide8 && !(m & 0x8100) && (m & 0x600) != 0x600 && !(m & 0x400) && ((m & 7) == 0 || ((m & 7) >= 4 && !c->gour)); }
static inline void put(v1ctx *c, int x, int y, uint32_t col) { uint8_t *p = c->s->vdp1fb + ((uint32_t)y * 512 + (uint32_t)x) * 2; p[0] = (uint8_t)(col >> 8); p[1] = (uint8_t)col; }
static int ax(int a) { return a < 0 ? -a : a; }
static int imax(int a, int b) { return a > b ? a : b; }
static int imin4(const int *v) { int m = v[0]; for (int i = 1; i < 4; i++) if (v[i] < m) m = v[i]; return m; }
static int imax4(const int *v) { int m = v[0]; for (int i = 1; i < 4; i++) if (v[i] > m) m = v[i]; return m; }
/* steps D*j/n (C division, rounded toward zero) for j = 0, 1, 2 ... with additions only: the same numbers as the division */
typedef struct { int cur, q, r, n, rem, neg; } dda;
static inline void dda_init(dda *d, int D, int n) { d->neg = D < 0; if (d->neg) D = -D; d->n = n; d->cur = 0; d->rem = 0;
    if (D < n) { d->q = 0; d->r = D; } else if (D == n) { d->q = n != 0; d->r = 0; } else { d->q = n ? D / n : 0; d->r = n ? D - d->q * n : 0; } }   /* the ARM11 has no divide instruction: divided only when needed */
static inline int dda_val(const dda *d) { return d->neg ? -d->cur : d->cur; }
static inline void dda_next(dda *d) { d->cur += d->q; d->rem += d->r; if (d->rem >= d->n) { d->rem -= d->n; d->cur++; } }
/* the line as first written (every step walked): kept as the reference for the self-test */
static void line_ref(v1ctx *c, int x0, int y0, int x1, int y1, int tex, uint32_t v, int hf, uint32_t flat) {
    int n = imax(ax(x1 - x0), ax(y1 - y0));
    int px = x0, py = y0;
    int fast = plain_ref(c), xmax = c->sx1 < 511 ? c->sx1 : 511, ymax = c->sy1 < 255 ? c->sy1 : 255;
    if (fast && ((x0 < 0 && x1 < 0) || (y0 < 0 && y1 < 0) || (x0 > xmax && x1 > xmax) || (y0 > ymax && y1 > ymax))) return;   /* wholly outside */
    dda dx, dy, du; dda_init(&dx, x1 - x0, n); dda_init(&dy, y1 - y0, n); dda_init(&du, (int)c->w, n + 1);
    int32_t gv[3] = { 0, 0, 0 }, gs[3] = { 0, 0, 0 }; if (c->gour) for (int k = 0; k < 3; k++) { gv[k] = c->ga[k] + 0x8000; gs[k] = n ? (c->gb[k] - c->ga[k]) / n : 0; }
    for (int j = 0; j <= n; j++) {
        int x = x0 + dda_val(&dx), y = y0 + dda_val(&dy);
        uint32_t col = flat;
        int ok = 1;
        if (tex) { uint32_t u = (uint32_t)dda_val(&du); if (hf) u = c->w - 1 - u; ok = texel(c, u, v, &col); }
        if (c->gour) { if (ok) col = shade(col, gv); for (int k = 0; k < 3; k++) gv[k] += gs[k]; }
        if (ok) {
            if (fast) {
                if ((unsigned)x <= (unsigned)xmax && (unsigned)y <= (unsigned)ymax) put(c, x, y, col);
                if (j && x != px && y != py && (unsigned)x <= (unsigned)xmax && (unsigned)py <= (unsigned)ymax) put(c, x, py, col);
            } else {
                plot(c, x, y, col);
                if (j && x != px && y != py) plot(c, x, py, col);          /* fill the diagonal step, as the chip does */
            }
        }
        px = x; py = y;
        dda_next(&dx); dda_next(&dy); dda_next(&du);
    }
}
/* steps D*j/n after j steps, straight away (the same numbers dda_next would reach) */
static inline void dda_seek(dda *d, int j) { if (!d->n) return; uint32_t A = (uint32_t)(d->q * d->n + d->r), P = A * (uint32_t)j; d->cur = (int)(P / (uint32_t)d->n); d->rem = (int)(P % (uint32_t)d->n); }   /* A, j < 65536 (VDP1 coordinates are 16-bit) */
static inline int dda_at(int v0, const dda *d, int j) { if (!d->n) return v0; uint32_t A = (uint32_t)(d->q * d->n + d->r); int t = (int)(A * (uint32_t)j / (uint32_t)d->n); return d->neg ? v0 - t : v0 + t; }
/* the steps j in [0, n] whose coordinate v0 + D*j/n lies in [lo, hi] (it moves one way only, so they are one run): *a > *b if none */
static void dda_span(int v0, const dda *d, int n, int lo, int hi, int *a, int *b) {
    int L = 0, R = n + 1;   /* first j at or past lo (in the direction of travel) */
    while (L < R) { int m = (L + R) / 2, v = dda_at(v0, d, m); if (d->neg ? v <= hi : v >= lo) R = m; else L = m + 1; }
    int ja = L; L = ja; R = n + 1;   /* first j past hi */
    while (L < R) { int m = (L + R) / 2, v = dda_at(v0, d, m); if (d->neg ? v < lo : v > hi) R = m; else L = m + 1; }
    *a = ja; *b = L - 1;
}
/* a line from (x0,y0) to (x1,y1); with a texture, u runs 0..w-1 along it at row v. Only the steps that can put a dot inside the
 * clip are walked (the others can't show: the same dots as walking every step, checked by ds_vdp1_selftest); 3D rooms draw big
 * distorted sprites reaching far off the screen. */
static void tex_row(v1ctx *c, uint32_t v, const uint16_t *us, int n, uint16_t *col, uint8_t *ok);
/* ---- the fast lines: every mode of the 16-bit frame buffer except "draw outside the user window" ----
 * 3D rooms are hundreds of distorted sprites a picture, nearly all with the user window on (drawn inside it), many with mesh. The
 * line is cut to the steps that can show, then walked with one addition a dot along its long axis and Bresenham's test on the
 * short one; colours are handled as the halfwords memory holds (big-endian), so a 16-bit texel goes across as it is. */
#if defined(__GNUC__)
#define ALWAYS static inline __attribute__((always_inline))
#else
#define ALWAYS static inline
#endif
static inline uint32_t sw16(uint32_t v) { return ((v & 255) << 8) | ((v >> 8) & 255); }   /* (3DS and PC are both little-endian) */
static void lut_make(v1ctx *c) {
    uint32_t cm = (c->pmod >> 3) & 7; c->lutok = 1;
    if (cm <= 1) for (uint32_t q = 0; q < 16; q++) c->lut[q] = (uint16_t)sw16(cm == 0 ? ((c->colr & 0xFFF0) | q) : v1w(c->s, c->colr * 8 + q * 2));
    else { uint32_t hi = cm == 2 ? (c->colr & 0xFFC0) : cm == 3 ? (c->colr & 0xFF80) : (c->colr & 0xFF00), lo = cm == 2 ? 0x3F : cm == 3 ? 0x7F : 0xFF; for (uint32_t b = 0; b < 256; b++) c->lut[b] = (uint16_t)sw16(hi | (b & lo)); }
}
/* the first step whose D*j/n (rounded down) is at least t: 0 .. n, or n + 1 when none */
static inline int step_at(int t, int D, int n) { if (t <= 0) return 0; if (t > D) return n + 1; if (D == n) return t; return (int)(((uint32_t)t * (uint32_t)n + (uint32_t)D - 1) / (uint32_t)D); }
/* the steps whose coordinate lies in [lo, hi]: the same run dda_span finds */
static inline void span_at(int v0, int v1, int n, int lo, int hi, int *a, int *b) {
    if (v0 >= lo && v0 <= hi && v1 >= lo && v1 <= hi) { *a = 0; *b = n; return; }
    if (v1 >= v0) { *a = step_at(lo - v0, v1 - v0, n); *b = step_at(hi - v0 + 1, v1 - v0, n) - 1; }
    else { *a = step_at(v0 - hi, v0 - v1, n); *b = step_at(v0 - lo + 1, v0 - v1, n) - 1; }
}
static inline void dot(uint16_t *d, uint32_t raw, uint32_t pm) {     /* the colour calculations plot() does */
    if (pm & 0x8000) { *d |= 0x0080; return; }
    switch (pm & 7) {
    case 1: { uint32_t o = sw16(*d); if (o & 0x8000) *d = (uint16_t)sw16(rgb_half(o)); return; }
    case 2: { uint32_t o = sw16(raw); *d = (uint16_t)((o & 0x8000) ? sw16(rgb_half(o)) : raw); return; }
    case 3: { uint32_t o = sw16(*d), k = sw16(raw); *d = (uint16_t)((o & 0x8000) && (k & 0x8000) ? sw16(0x8000 | (((o & 0x7BDE) + (k & 0x7BDE)) >> 1)) : raw); return; }
    default: *d = (uint16_t)raw;
    }
}
enum { T_FLAT, T_4, T_8, T_16 };
/* kind: how texels are read; gen: mesh or a colour calculation is on (looked at for each dot) */
ALWAYS void walk(v1ctx *c, int kind, int gen, int x0, int y0, int x1, int y1, int n, int ja, int jb, int xlo, int xhi, int ylo, int yhi, uint32_t v, int hf, uint32_t flat) {
    uint32_t pm = c->pmod; const int mesh = gen && (pm & 0x100);
    int adx = ax(x1 - x0), ady = ax(y1 - y0), sx = x1 < x0 ? -1 : 1, sy = (y1 < y0 ? -1 : 1);
    int xmaj = adx == n, mn = xmaj ? ady : adx;                       /* the long axis moves every step, the short one mn times in n */
    int acc, off;                                                     /* the short axis at step ja: mn * ja / n */
    if (!ja) { acc = 0; off = 0; } else if (mn == n) { off = ja; acc = 0; } else { uint32_t P = (uint32_t)mn * (uint32_t)ja; off = (int)(P / (uint32_t)n); acc = (int)(P - (uint32_t)off * (uint32_t)n); }
    int x = x0 + sx * (xmaj ? ja : off), y = y0 + sy * (xmaj ? off : ja);
    /* the texture column: w * j / (n + 1) */
    uint32_t N = (uint32_t)n + 1, w = c->w, cu = 0, ru = 0, qu = 0, r_ = w; const uint8_t *vr = c->s->vdp1vram; uint32_t base = 0, spd = pm & 0x40, ecd = pm & 0x80;
    if (kind != T_FLAT) {
        if (w >= N) { qu = w / N; r_ = w - qu * N; }
        if (ja) { uint32_t P = w * (uint32_t)ja; cu = P / N; ru = P - cu * N; }
        base = kind == T_16 ? c->srca + v * w * 2 : kind == T_8 ? c->srca + v * w : v * w;
    }
    uint32_t ux = hf ? w - 1 - cu : cu; const uint32_t uq = hf ? 0u - qu : qu, u1 = hf ? ~0u : 1u;
    uint16_t *fb = (uint16_t *)(void *)fb_of(c), *d = fb + y * 512 + x;
    const int maj = xmaj ? sx : sy * 512, mino = xmaj ? sy * 512 : sx;
    #define TEXEL() uint32_t raw; int ok = 1; \
        if (kind == T_FLAT) raw = flat; \
        else if (kind == T_16) { raw = *(const uint16_t *)(const void *)(vr + ((base + ux * 2) & 0x7FFFE)); ok = !((!raw && !spd) || (raw == 0xFF7F && !ecd)); } \
        else if (kind == T_8) { uint32_t b = vr[(base + ux) & 0x7FFFF]; ok = !((!b && !spd) || (b == 255 && !ecd)); raw = c->lut[b]; } \
        else { uint32_t i = base + ux, b = vr[(c->srca + i / 2) & 0x7FFFF]; b = (i & 1) ? (b & 15) : (b >> 4); ok = !((!b && !spd) || (b == 15 && !ecd)); raw = c->lut[b]; } \
        if (kind != T_FLAT) { ux += uq; ru += r_; if (ru >= N) { ru -= N; ux += u1; } }
    #define PUT(dd, xx, yy) do { if (!gen) *(dd) = (uint16_t)raw; else if (!mesh || !(((xx) ^ (yy)) & 1)) dot((dd), raw, pm); } while (0)
    /* the first step: its dot may lie outside (the step after leaving the window's last row or column only fills), and its diagonal dot
     * belongs to the step before, so both are looked at */
    int j = ja;
    { TEXEL();
      if (ok) {
        if (x >= xlo && x <= xhi && y >= ylo && y <= yhi) PUT(d, x, y);
        if (j) {   /* did the short axis move on this step? then the dot at this x and the last step's y is filled */
            int moved = mn == n ? 1 : acc < mn, py = xmaj ? (moved ? y - sy : y) : y - sy, px = xmaj ? x - sx : (moved ? x - sx : x);
            if (px != x && py != y && x >= xlo && x <= xhi && py >= ylo && py <= yhi) PUT(fb + py * 512 + x, x, py);
        }
      }
      j++; }
    int last = jb;                                                    /* the steps up to the last but one lie wholly inside */
    #define STEP(CHK) { TEXEL(); \
        d += maj; if (xmaj) x += sx; else y += sy; \
        acc += mn; \
        if (acc >= n) { acc -= n; \
            if (xmaj) { if (ok && (!(CHK) || (x >= xlo && x <= xhi && y >= ylo && y <= yhi))) PUT(d, x, y); d += mino; y += sy; } \
            else { x += sx; if (ok) { uint16_t *e = d - maj + mino; if (!(CHK) || (x >= xlo && x <= xhi && y - sy >= ylo && y - sy <= yhi)) PUT(e, x, y - sy); } d += mino; } } \
        if (ok && (!(CHK) || (x >= xlo && x <= xhi && y >= ylo && y <= yhi))) PUT(d, x, y); }
    for (; j < last; j++) STEP(0)
    for (; j <= jb; j++) STEP(1)
    #undef STEP
    #undef PUT
    #undef TEXEL
}
/* The walls of the 3D rooms: 15-bit texels put straight down. The same dots as walk(), with the two running divisions (the short axis
 * and the texture column) kept as 32-bit fractions whose carry is the step, so a dot costs a few instructions, and no division:
 * D*j/n for all j <= n is floor(j * D*R(n) / 2^32), R(n) = 2^32/n rounded up, as long as n*n*D < 2^32 (the error stays under 1/n). */
enum { RECN = 1500 };
static uint32_t recip[RECN + 2];
static void recip_init(void) {
    static int done; if (__atomic_load_n(&done, __ATOMIC_ACQUIRE)) return;
    for (uint32_t n = 2; n < RECN + 2; n++) recip[n] = 0xFFFFFFFFu / n + 1;
    __atomic_store_n(&done, 1, __ATOMIC_RELEASE);                      /* two cores may both make it: the same numbers */
}
ALWAYS void wall(v1ctx *c, int level, int hf, int inside, int x0, int y0, int x1, int y1, int n, int ja, int jb, int xlo, int xhi, int ylo, int yhi, uint32_t v) {
    const uint32_t pm = c->pmod, w = c->w, N = (uint32_t)n + 1;
    const int adx = ax(x1 - x0), ady = ax(y1 - y0), sx = x1 < x0 ? -1 : 1, sy = y1 < y0 ? -1 : 1, xmaj = adx == n;
    const uint32_t yf = level ? 0 : (uint32_t)(xmaj ? ady : adx) * recip[n];                                       /* below 2^32: the short axis is shorter than n */
    const uint64_t T = (uint64_t)w * recip[N], P = T * (uint32_t)ja, Q = (uint64_t)yf * (uint32_t)ja;
    const uint32_t uf = (uint32_t)T; const int uq = (int)(T >> 32), off = (int)(Q >> 32);
    uint32_t uc = (uint32_t)P, acc = (uint32_t)Q;
    const uint16_t *t = (const uint16_t *)(const void *)(c->s->vdp1vram + c->srca + v * w * 2) + (hf ? (int)w - 1 - (int)(P >> 32) : (int)(P >> 32));
    const uint32_t none = pm & 0x40 ? 0x10000u : 0, end = pm & 0x80 ? 0x10000u : 0xFF7Fu;                           /* the see-through values as they lie in memory */
    int x = x0 + sx * (xmaj ? ja : off), y = y0 + sy * (xmaj ? off : ja);
    uint16_t *fb = (uint16_t *)(void *)fb_of(c), *d = fb + y * 512 + x;
    const int maj = xmaj ? sx : sy * 512, mino = xmaj ? sy * 512 : sx;
    #define NEXT() do { uc += uf; if (hf) t -= uq + (uc < uf); else t += uq + (uc < uf); } while (0)
    #define IN(X, Y) (inside || ((X) >= xlo && (X) <= xhi && (Y) >= ylo && (Y) <= yhi))
    uint32_t raw = *t;
    if (raw != none && raw != end) {
        if (IN(x, y)) *d = (uint16_t)raw;
        if (!level && ja && acc < yf) { int py = y - sy; if (IN(x, py)) fb[py * 512 + x] = (uint16_t)raw; }        /* both axes moved: the dot at this x and the last y */
    }
    int cnt = jb - ja - 1;                                            /* the steps between the first and the last lie wholly inside */
    const int fill = xmaj ? 0 : mino - maj;                           /* from the new row's old column to the dot at this x and the last y */
    for (; cnt > 0; cnt--) {
        NEXT(); d += maj; raw = *t;
        if (level) { if (raw != none && raw != end) *d = (uint16_t)raw; continue; }
        acc += yf;
        if (acc < yf) {
            if (raw != none && raw != end) { d[fill] = (uint16_t)raw; d[mino] = (uint16_t)raw; }
            d += mino;
        } else if (raw != none && raw != end) *d = (uint16_t)raw;
    }
    if (jb > ja) {
        NEXT(); raw = *t; int moved = 0; acc += yf; if (!level && acc < yf) moved = 1;
        d += maj; int o2 = (int)(((uint64_t)yf * (uint32_t)jb) >> 32);
        x = x0 + sx * (xmaj ? jb : o2); y = y0 + sy * (xmaj ? o2 : jb);
        if (raw != none && raw != end) {
            if (moved && IN(x, y - sy)) d[fill] = (uint16_t)raw;
            if (IN(x, y)) d[moved ? mino : 0] = (uint16_t)raw;
        }
    }
    #undef NEXT
    #undef IN
}
#define WALL_ARGS v1ctx *c, int x0, int y0, int x1, int y1, int n, int ja, int jb, int xlo, int xhi, int ylo, int yhi, uint32_t v
#define WALL_PASS x0, y0, x1, y1, n, ja, jb, xlo, xhi, ylo, yhi, v
static void wall_l(WALL_ARGS) { wall(c, 1, 0, 0, WALL_PASS); }
static void wall_lf(WALL_ARGS) { wall(c, 1, 1, 0, WALL_PASS); }
static void wall_s(WALL_ARGS) { wall(c, 0, 0, 0, WALL_PASS); }
static void wall_sf(WALL_ARGS) { wall(c, 0, 1, 0, WALL_PASS); }
/* the same for a line that lies wholly inside the window */
#define WIN(name, level, hf) static void name(v1ctx *c, int x0, int y0, int x1, int y1, int n, uint32_t v) { wall(c, level, hf, 1, x0, y0, x1, y1, n, 0, n, 0, 0, 0, 0, v); }
WIN(win_l, 1, 0) WIN(win_lf, 1, 1) WIN(win_s, 0, 0) WIN(win_sf, 0, 1)
#define WALK_ARGS v1ctx *c, int x0, int y0, int x1, int y1, int n, int ja, int jb, int xlo, int xhi, int ylo, int yhi, uint32_t v, int hf, uint32_t flat
#define WALK_PASS x0, y0, x1, y1, n, ja, jb, xlo, xhi, ylo, yhi, v, hf, flat
static void walk_f(WALK_ARGS) { walk(c, T_FLAT, 0, WALK_PASS); }
static void walk_fg(WALK_ARGS) { walk(c, T_FLAT, 1, WALK_PASS); }
static void walk_4(WALK_ARGS) { walk(c, T_4, 0, WALK_PASS); }
static void walk_4g(WALK_ARGS) { walk(c, T_4, 1, WALK_PASS); }
static void walk_8(WALK_ARGS) { walk(c, T_8, 0, WALK_PASS); }
static void walk_8g(WALK_ARGS) { walk(c, T_8, 1, WALK_PASS); }
static void walk_16(WALK_ARGS) { walk(c, T_16, 0, WALK_PASS); }
static void walk_16g(WALK_ARGS) { walk(c, T_16, 1, WALK_PASS); }
uint32_t ds_v1hidden, ds_v1lines[4], ds_v1pm, ds_v1bench[4];   /* test counts: textured lines level, one-pass; level with a mode; sloping; sloping with a mode; the mode bits of lines sent the slow way */
static void line_slow(v1ctx *c, int x0, int y0, int x1, int y1, int tex, uint32_t v, int hf, uint32_t flat);
/* a line from (x0,y0) to (x1,y1); with a texture, u runs 0..w-1 along it at row v. The same dots as line_ref (ds_vdp1_selftest) */
static void line(v1ctx *c, int x0, int y0, int x1, int y1, int tex, uint32_t v, int hf, uint32_t flat) {
    uint32_t pm = c->pmod;
    int n = imax(ax(x1 - x0), ax(y1 - y0));
    if (c->gour) {                                                    /* shaded lines: rare (menus), so dot by dot */
        int xm = c->sx1 < 511 ? c->sx1 : 511, ym = c->sy1 < c->by1 ? c->sy1 : c->by1;
        if (n > 4096 || (x0 < 0 && x1 < 0) || (x0 > xm && x1 > xm) || (y0 < c->by0 && y1 < c->by0) || (y0 > ym && y1 > ym)) return;
        line_ref(c, x0, y0, x1, y1, tex, v, hf, flat); return;
    }
    if (c->wide8 || (pm & 0x600) == 0x600 || n > 32000 || c->w > 1024) { ds_v1pm |= pm | (c->wide8 ? 0x10000 : 0); line_slow(c, x0, y0, x1, y1, tex, v, hf, flat); return; }
    int xlo = 0, ylo = c->by0, xhi = c->sx1 < 511 ? c->sx1 : 511, yhi = c->sy1 < c->by1 ? c->sy1 : c->by1;
    if (pm & 0x400) { if (c->ux0 > xlo) xlo = c->ux0; if (c->uy0 > ylo) ylo = c->uy0; if (c->ux1 < xhi) xhi = c->ux1; if (c->uy1 < yhi) yhi = c->uy1; }
    if (xlo > xhi || ylo > yhi) return;
    if ((x0 < xlo && x1 < xlo) || (y0 < ylo && y1 < ylo) || (x0 > xhi && x1 > xhi) || (y0 > yhi && y1 > yhi)) return;   /* wholly outside */
    int ja, jb, ya, yb; span_at(x0, x1, n, xlo, xhi, &ja, &jb); span_at(y0, y1, n, ylo, yhi, &ya, &yb);
    if (ya > ja) ja = ya;
    if (yb + 1 < jb) jb = yb + 1;                                     /* the step after the last row inside still fills a dot on that row */
    if (jb > n) jb = n;
    if (ja > jb) return;
    int gen = (pm & 0x8100) || ((pm & 7) >= 1 && (pm & 7) <= 3), cm = (int)(pm >> 3) & 7;
    if (!tex) { (gen ? walk_fg : walk_f)(c, x0, y0, x1, y1, n, ja, jb, xlo, xhi, ylo, yhi, v, hf, sw16(flat)); return; }
    if (c->first) ds_v1lines[(y0 != y1 ? 2 : 0) + (gen ? 1 : 0)]++;
    if (cm >= 5 && !gen && n > 0 && n < RECN && c->srca + (v + 1) * c->w * 2 <= 0x80000) {
        int m = ax(x1 - x0), k = ax(y1 - y0); if (k < m) m = k;       /* the short axis */
        if (!m) { (hf ? wall_lf : wall_l)(c, x0, y0, x1, y1, n, ja, jb, xlo, xhi, ylo, yhi, v); return; }
        if (m < n) { (hf ? wall_sf : wall_s)(c, x0, y0, x1, y1, n, ja, jb, xlo, xhi, ylo, yhi, v); return; }
    }
    if (cm <= 4 && !c->lutok) lut_make(c);
    (cm <= 1 ? (gen ? walk_4g : walk_4) : cm <= 4 ? (gen ? walk_8g : walk_8) : (gen ? walk_16g : walk_16))(c, x0, y0, x1, y1, n, ja, jb, xlo, xhi, ylo, yhi, v, hf, flat);
}
/* the way before, a dot at a time through plot(): still used for the 8-bit frame buffer and drawing outside the user window */
static void line_slow(v1ctx *c, int x0, int y0, int x1, int y1, int tex, uint32_t v, int hf, uint32_t flat) {
    int n = imax(ax(x1 - x0), ax(y1 - y0));
    int fast = plain(c) && !c->by0 && c->by1 >= 255, xmax = c->sx1 < (c->wide8 ? 1023 : 511) ? c->sx1 : (c->wide8 ? 1023 : 511), ymax = c->sy1 < 255 ? c->sy1 : 255;
    int xlo = 0, ylo = c->by0, xhi = xmax, yhi = ymax < c->by1 ? ymax : c->by1;
    if ((c->pmod & 0x600) == 0x400) { if (c->ux0 > xlo) xlo = c->ux0; if (c->uy0 > ylo) ylo = c->uy0; if (c->ux1 < xhi) xhi = c->ux1; if (c->uy1 < yhi) yhi = c->uy1; }   /* user clip, inside */
    if (xlo > xhi || ylo > yhi) return;
    if ((x0 < xlo && x1 < xlo) || (y0 < ylo && y1 < ylo) || (x0 > xhi && x1 > xhi) || (y0 > yhi && y1 > yhi)) return;   /* wholly outside */
    dda dx, dy, du; dda_init(&dx, x1 - x0, n); dda_init(&dy, y1 - y0, n); dda_init(&du, (int)c->w, n + 1);
    int ja = 0, jb = n;
    if (x0 < xlo || x0 > xhi || x1 < xlo || x1 > xhi || y0 < ylo || y0 > yhi || y1 < ylo || y1 > yhi) {
        int xa, xb, ya, yb; dda_span(x0, &dx, n, xlo, xhi, &xa, &xb); dda_span(y0, &dy, n, ylo, yhi, &ya, &yb);
        ja = imax(xa, ya); jb = xb < yb + 1 ? xb : yb + 1;   /* the step after the last row inside still fills a dot on that row */
        if (ja > jb) return;
        if (ja) { dda_seek(&dx, ja); dda_seek(&dy, ja); dda_seek(&du, ja); }
    }
    int px = ja ? dda_at(x0, &dx, ja - 1) : x0, py = ja ? dda_at(y0, &dy, ja - 1) : y0;
    if (ja) { dda_init(&dx, x1 - x0, n); dda_seek(&dx, ja); dda_init(&dy, y1 - y0, n); dda_seek(&dy, ja); }
    uint16_t us[256], cb[256]; uint8_t ob[256];
    for (int j0 = ja; j0 <= jb; j0 += 256) {
        int cnt = jb - j0 + 1 < 256 ? jb - j0 + 1 : 256;
        if (tex) {   /* this run's texels in one go (the same ones texel() gives a dot at a time) */
            for (int k = 0; k < cnt; k++) { uint32_t u = (uint32_t)dda_val(&du); us[k] = (uint16_t)(hf ? c->w - 1 - u : u); dda_next(&du); }
            tex_row(c, v, us, cnt, cb, ob);
        }
        /* the two steppers in locals (kept in registers): the same steps as dda_next */
        int xc = dx.cur, xe = dx.rem, yc = dy.cur, ye = dy.rem;
        const int xq = dx.q, xr = dx.r, xn = dx.n, yq = dy.q, yr = dy.r, yn = dy.n, xs = dx.neg ? -1 : 1, ys = dy.neg ? -1 : 1;
        if (fast) {
            uint8_t *fb = fb_of(c);
            for (int k = 0; k < cnt; k++) {
                int j = j0 + k, x = x0 + xs * xc, y = y0 + ys * yc;
                if (!tex || ob[k]) {
                    uint32_t col = tex ? cb[k] : flat;
                    if ((unsigned)x <= (unsigned)xmax) {
                        if ((unsigned)y <= (unsigned)ymax) { uint8_t *d = fb + ((uint32_t)y * 512 + (uint32_t)x) * 2; d[0] = (uint8_t)(col >> 8); d[1] = (uint8_t)col; }
                        if (j && x != px && y != py && (unsigned)py <= (unsigned)ymax) { uint8_t *d = fb + ((uint32_t)py * 512 + (uint32_t)x) * 2; d[0] = (uint8_t)(col >> 8); d[1] = (uint8_t)col; }
                    }
                }
                px = x; py = y;
                xc += xq; xe += xr; if (xe >= xn) { xe -= xn; xc++; }
                yc += yq; ye += yr; if (ye >= yn) { ye -= yn; yc++; }
            }
        } else {
            for (int k = 0; k < cnt; k++) {
                int j = j0 + k, x = x0 + xs * xc, y = y0 + ys * yc;
                if (!tex || ob[k]) {
                    uint32_t col = tex ? cb[k] : flat;
                    plot(c, x, y, col);
                    if (j && x != px && y != py) plot(c, x, py, col);          /* fill the diagonal step, as the chip does */
                }
                px = x; py = y;
                xc += xq; xe += xr; if (xe >= xn) { xe -= xn; xc++; }
                yc += yq; ye += yr; if (ye >= yn) { ye -= yn; yc++; }
            }
        }
        dx.cur = xc; dx.rem = xe; dy.cur = yc; dy.rem = ye;
    }
}
/* test counts, for the log (core 2 only writes them): commands drawn and their dots (box size) by command number, textured
 * ones by colour mode, how many went the plain way, dots erased */
uint32_t ds_v1n[16], ds_v1px[16], ds_v1cm[8], ds_v1plain, ds_v1erase;

/* one row of texels of the current sprite (row v, columns us[0..n-1]): colour and 1 = drawn, exactly as texel() gives them */
static void tex_row(v1ctx *c, uint32_t v, const uint16_t *us, int n, uint16_t *col, uint8_t *ok) {
    ds_sat *s = c->s;
    uint32_t pm = c->pmod, cm = (pm >> 3) & 7, spd = pm & 0x40, ecd = pm & 0x80, vw = v * c->w, src = c->srca;
    const uint8_t *vr = s->vdp1vram;
    switch (cm) {
    case 0: case 1: {
        uint16_t lut[16];
        for (uint32_t q = 0; q < 16; q++) lut[q] = (uint16_t)(cm == 0 ? ((c->colr & 0xFFF0) | q) : v1w(s, c->colr * 8 + q * 2));
        for (int k = 0; k < n; k++) {
            uint32_t i = vw + us[k], b = vr[(src + i / 2) & 0x7FFFF], q = (i & 1) ? (b & 15) : (b >> 4);
            ok[k] = !((!q && !spd) || (q == 15 && !ecd)); col[k] = lut[q];
        }
        return;
    }
    case 2: case 3: case 4: {
        uint32_t hi = cm == 2 ? (c->colr & 0xFFC0) : cm == 3 ? (c->colr & 0xFF80) : (c->colr & 0xFF00), lo = cm == 2 ? 0x3F : cm == 3 ? 0x7F : 0xFF;
        for (int k = 0; k < n; k++) {
            uint32_t b = vr[(src + vw + us[k]) & 0x7FFFF];
            ok[k] = !((!b && !spd) || (b == 255 && !ecd)); col[k] = (uint16_t)(hi | (b & lo));
        }
        return;
    }
    default:
        for (int k = 0; k < n; k++) {
            uint32_t w = v1w(s, src + (vw + us[k]) * 2);
            ok[k] = !((!w && !spd) || (w == 0x7FFF && !ecd)); col[k] = (uint16_t)w;
        }
        return;
    }
}
/* a normal (scaled = 0: dw, dh = the sprite's size) or scaled sprite at x0, y0, dw x dh dots: the same dots as sprite_ref */
static void sprite(v1ctx *c, int x0, int y0, int dw, int dh, int hf, int vf, int scaled) {
    int win = (c->pmod & 0x600) == 0x400, xa = 0, xb = dw, ya = 0, yb = dh, pl;
    if (win) { uint32_t m = c->pmod; c->pmod = m & ~0x400u; pl = plain(c); c->pmod = m; } else pl = plain(c);
    if (pl) {
        xa = x0 < 0 ? -x0 : 0; ya = y0 < 0 ? -y0 : 0;
        int xl = (c->sx1 < 511 ? c->sx1 : 511) - x0 + 1, yl = (c->sy1 < 255 ? c->sy1 : 255) - y0 + 1;
        if (xb > xl) xb = xl;
        if (yb > yl) yb = yl;
        if (win) {   /* inside the user window: only the box gets smaller */
            if (c->ux0 - x0 > xa) xa = c->ux0 - x0; if (c->uy0 - y0 > ya) ya = c->uy0 - y0;
            if (c->ux1 - x0 + 1 < xb) xb = c->ux1 - x0 + 1; if (c->uy1 - y0 + 1 < yb) yb = c->uy1 - y0 + 1;
        }
        if (c->first) ds_v1plain++;
    }
    if (c->by0 - y0 > ya) ya = c->by0 - y0;
    if (c->by1 - y0 + 1 < yb) yb = c->by1 - y0 + 1;
    if (xb <= xa || yb <= ya || xb - xa > 2048) return;
    int n = xb - xa;
    uint16_t us[2048], col[2048]; uint8_t ok[2048];
    for (int x = xa; x < xb; x++) { uint32_t u = scaled ? (uint32_t)(x * (int)c->w / dw) : (uint32_t)x; if (hf) u = c->w - 1 - u; us[x - xa] = (uint16_t)u; }
    for (int y = ya; y < yb; y++) {
        uint32_t v = scaled ? (uint32_t)(y * (int)c->h / dh) : (uint32_t)y; if (vf) v = c->h - 1 - v;
        tex_row(c, v, us, n, col, ok);
        if (pl) {
            uint8_t *d = fb_of(c) + ((uint32_t)(y0 + y) * 512 + (uint32_t)(x0 + xa)) * 2;
            for (int k = 0; k < n; k++, d += 2) if (ok[k]) { d[0] = (uint8_t)(col[k] >> 8); d[1] = (uint8_t)col[k]; }
        } else if (c->gour) {                                         /* the corners' colours: down both sides, then across */
            int32_t g[3], d[3];
            for (int k = 0; k < 3; k++) {
                int32_t l = c->gt[0][k] + (dh > 1 ? (c->gt[3][k] - c->gt[0][k]) / (dh - 1) * y : 0), q = c->gt[1][k] + (dh > 1 ? (c->gt[2][k] - c->gt[1][k]) / (dh - 1) * y : 0);
                d[k] = dw > 1 ? (q - l) / (dw - 1) : 0; g[k] = l + 0x8000 + d[k] * xa;
            }
            for (int k = 0; k < n; k++) { if (ok[k]) plot(c, x0 + xa + k, y0 + y, shade(col[k], g)); g[0] += d[0]; g[1] += d[1]; g[2] += d[2]; }
        } else for (int k = 0; k < n; k++) if (ok[k]) plot(c, x0 + xa + k, y0 + y, col[k]);
    }
}
/* the sprites as drawn before (one texel() and put() / plot() a dot), kept to check sprite() against */
static void sprite_ref(v1ctx *c, int x0, int y0, int dw, int dh, int hf, int vf, int scaled) {
    if (plain_ref(c)) {
        int xa = x0 < 0 ? -x0 : 0, xb = dw, ya = y0 < 0 ? -y0 : 0, yb = dh;
        int xl = (c->sx1 < 511 ? c->sx1 : 511) - x0 + 1, yl = (c->sy1 < 255 ? c->sy1 : 255) - y0 + 1;
        if (xb > xl) xb = xl;
        if (yb > yl) yb = yl;
        for (int y = ya; y < yb; y++) {
            uint32_t v = scaled ? (uint32_t)(y * (int)c->h / dh) : (uint32_t)y; if (vf) v = c->h - 1 - v;
            for (int x = xa; x < xb; x++) {
                uint32_t u = scaled ? (uint32_t)(x * (int)c->w / dw) : (uint32_t)x; if (hf) u = c->w - 1 - u;
                uint32_t col; if (texel(c, u, v, &col)) put(c, x0 + x, y0 + y, col);
            }
        }
        return;
    }
    for (int y = 0; y < dh; y++) {
        uint32_t v = scaled ? (uint32_t)(y * (int)c->h / dh) : (uint32_t)y; if (vf) v = c->h - 1 - v;
        for (int x = 0; x < dw; x++) {
            uint32_t u = scaled ? (uint32_t)(x * (int)c->w / dw) : (uint32_t)x; if (hf) u = c->w - 1 - u;
            uint32_t col; if (texel(c, u, v, &col)) plot(c, x0 + x, y0 + y, col);
        }
    }
}

/* 1 when row v of the texture has no see-through dot */
static int row_opaque(v1ctx *c, uint32_t v) {
    uint32_t pm = c->pmod, cm = (pm >> 3) & 7;
    if ((pm & 0xC0) == 0xC0) return 1;
    if (c->opv == v + 1) return c->opok;
    c->opv = v + 1; c->opok = 0;
    const uint8_t *vr = c->s->vdp1vram; uint32_t i = v * c->w, spd = pm & 0x40, ecd = pm & 0x80;
    for (uint32_t u = 0; u < c->w; u++, i++) {
        uint32_t t, end;
        if (cm <= 1) { t = vr[(c->srca + i / 2) & 0x7FFFF]; t = (i & 1) ? (t & 15) : (t >> 4); end = 15; }
        else if (cm <= 4) { t = vr[(c->srca + i) & 0x7FFFF]; end = 255; }
        else { t = v1w(c->s, c->srca + i * 2); end = 0x7FFF; }
        if ((!t && !spd) || (t == end && !ecd)) return 0;
    }
    return c->opok = 1;
}
static void quad(v1ctx *c, const int *X, const int *Y, int tex, int hf, int vf, uint32_t flat) {
    int len = imax(imax(ax(X[3] - X[0]), ax(Y[3] - Y[0])), imax(ax(X[2] - X[1]), ax(Y[2] - Y[1])));
    if (len > 1024) return;
    {   /* every dot lies inside the corners' box: nothing to do when that box is off the screen */
        int x0 = imin4(X), x1 = imax4(X), y0 = imin4(Y), y1 = imax4(Y), xm = c->wide8 ? 1023 : 511;
        if (x1 < 0 || y1 < c->by0 || x0 > c->sx1 || y0 > c->sy1 || x0 > xm || y0 > c->by1) return;
    }
    dda lx, ly, rx, ry, dv;
    dda_init(&lx, X[3] - X[0], len); dda_init(&ly, Y[3] - Y[0], len); dda_init(&rx, X[2] - X[1], len); dda_init(&ry, Y[2] - Y[1], len);
    dda_init(&dv, (int)c->h, len + 1);
    /* A wall or floor seen from close by reaches far off the screen, and its lines (as many as its longest side has dots) then fall
     * many times on the same screen row, each hiding the one before. A level (or upright) line that the next one covers wholly, with
     * no see-through dot and no mixing of colours, is not drawn: the picture ends up the same (checked by ds_vdp1_selftest). */
    uint32_t pm = c->pmod; const int cover = !c->all && !c->wide8 && (pm & 0x600) != 0x600 && !(pm & 0x8100) && !((pm & 7) >= 1 && (pm & 7) <= 3) && !c->gour;
    int xlo = 0, ylo = c->by0, xhi = c->sx1 < 511 ? c->sx1 : 511, yhi = c->sy1 < c->by1 ? c->sy1 : c->by1;
    if (pm & 0x400) { if (c->ux0 > xlo) xlo = c->ux0; if (c->uy0 > ylo) ylo = c->uy0; if (c->ux1 < xhi) xhi = c->ux1; if (c->uy1 < yhi) yhi = c->uy1; }
    const int in = tex && cover && ((pm >> 3) & 7) >= 5 && c->srca + c->w * c->h * 2 <= 0x80000 && imin4(X) >= xlo && imax4(X) <= xhi && imin4(Y) >= ylo && imax4(Y) <= yhi;
    int xa = X[0], ya = Y[0], xb = X[1], yb = Y[1]; uint32_t v = vf ? c->h - 1 : 0;
    #define LO2(a, b) ((a) < (b) ? (a) : (b))
    #define HI2(a, b) ((a) > (b) ? (a) : (b))
    for (int i = 0; i <= len; i++) {
        int nxa = 0, nya = 0, nxb = 0, nyb = 0; uint32_t nv = 0;
        if (i < len) {
            dda_next(&lx); dda_next(&ly); dda_next(&rx); dda_next(&ry); dda_next(&dv);
            nxa = X[0] + dda_val(&lx); nya = Y[0] + dda_val(&ly); nxb = X[1] + dda_val(&rx); nyb = Y[1] + dda_val(&ry);
            nv = (uint32_t)dda_val(&dv); if (vf) nv = c->h - 1 - nv;
        }
        int skip = (ya < c->by0 && yb < c->by0) || (ya > c->by1 && yb > c->by1);
        if (!skip && cover && i < len) {
            if (ya == yb && nya == ya && nyb == ya) {
                int lo = LO2(xa, xb), hi = HI2(xa, xb); if (lo < xlo) lo = xlo; if (hi > xhi) hi = xhi;
                skip = lo > hi || (LO2(nxa, nxb) <= lo && HI2(nxa, nxb) >= hi && (!tex || row_opaque(c, nv)));
            } else if (xa == xb && nxa == xa && nxb == xa) {
                int lo = LO2(ya, yb), hi = HI2(ya, yb); if (lo < ylo) lo = ylo; if (hi > yhi) hi = yhi;
                skip = lo > hi || (LO2(nya, nyb) <= lo && HI2(nya, nyb) >= hi && (!tex || row_opaque(c, nv)));
            }
            if (skip && c->first) ds_v1hidden++;
        }
        if (!skip) {
            int dx = ax(xb - xa), dy = ax(yb - ya), n = dx > dy ? dx : dy, m = dx > dy ? dy : dx;
            if (in && n && m < n && n < RECN) { if (c->first) ds_v1lines[ya != yb ? 2 : 0]++; (!m ? (hf ? win_lf : win_l) : (hf ? win_sf : win_s))(c, xa, ya, xb, yb, n, v); }
            else {
                if (c->gour) for (int k = 0; k < 3; k++) { c->ga[k] = c->gt[0][k] + (len ? (c->gt[3][k] - c->gt[0][k]) / len * i : 0); c->gb[k] = c->gt[1][k] + (len ? (c->gt[2][k] - c->gt[1][k]) / len * i : 0); }
                line(c, xa, ya, xb, yb, tex, v, hf, flat);
            }
        }
        xa = nxa; ya = nya; xb = nxb; yb = nyb; v = nv;
    }
    #undef LO2
    #undef HI2
}

/* checks line() (only the steps inside the clip) against line_ref() (every step) on random lines, clips and modes: the same
 * frame buffer bytes each time. Uses the frame buffer and the first 64 KB of VDP1 memory (kept and put back). Returns failures. */
int ds_vdp1_selftest(ds_sat *s) {
    recip_init();
    enum { FB = 512 * 256 * 2, VR = 0x10000 };
    uint8_t *keep = malloc(FB + VR), *ref = malloc(FB); if (!keep || !ref) { free(keep); free(ref); return -1; }
    memcpy(keep, s->vdp1fb, FB); memcpy(keep + FB, s->vdp1vram, VR);
    uint32_t r = 0x13579BDFu; int bad = 0;
#define RND() (r ^= r << 13, r ^= r >> 17, r ^= r << 5, r)
    for (int i = 0; i < VR; i++) s->vdp1vram[i] = (uint8_t)RND();
    for (int k = 0; k < 6000; k++) {
        v1ctx c; memset(&c, 0, sizeof c); c.s = s; c.by1 = 255; c.first = 1;
        c.sx1 = (int)(RND() % 600); c.sy1 = (int)(RND() % 300);
        c.ux0 = (int)(RND() % 400) - 50; c.uy0 = (int)(RND() % 200) - 50; c.ux1 = c.ux0 + (int)(RND() % 300); c.uy1 = c.uy0 + (int)(RND() % 200);
        static const uint32_t pm[] = { 0, 0x400, 0x600, 0x100, 0x3, 0x2, 0x40, 0x5 << 3 | 0x40, 0x8000, 0x1 << 3, 0x4 << 3 | 0x80, 0x4, 0x6 | 0x5 << 3, 0x7 | 0x40, 0x104, 0x404, 0x400 | 0x5 << 3, 0x404 | 0x5 << 3, 0x500 | 0x5 << 3, 0x504 | 0x5 << 3, 0x403 | 0x5 << 3, 0x401, 0x402, 0x8400, 0x408, 0x420, 0x4C0 };
        c.pmod = pm[RND() % (sizeof pm / sizeof pm[0])]; if (RND() & 1) c.pmod ^= (RND() % 8) << 3; c.colr = RND() & 0xFFFF; c.srca = RND() & 0x7FF0; c.w = 8 + RND() % 64; c.h = 8;
        int big = RND() % 3 == 0 ? 3000 : 700, x0 = (int)(RND() % big) - big / 3, y0 = (int)(RND() % big) - big / 3, x1 = (int)(RND() % big) - big / 3, y1 = (int)(RND() % big) - big / 3;
        { uint32_t q = RND() % 4; if (q == 0) y1 = y0; else if (q == 1) x1 = x0; }   /* level and upright lines (the fast ways) */
        int tex = (int)(RND() & 1), hf = (int)(RND() & 1); uint32_t v = RND() % 8, flat = RND() & 0xFFFF;
        uint32_t seed = RND(); for (int q = 0; q < FB; q += 4) { seed = seed * 1103515245u + 12345u; memcpy(s->vdp1fb + q, &seed, 4); }
        memcpy(ref, s->vdp1fb, FB); { uint8_t *t = s->vdp1fb; s->vdp1fb = ref; line_ref(&c, x0, y0, x1, y1, tex, v, hf, flat); s->vdp1fb = t; }
        line(&c, x0, y0, x1, y1, tex, v, hf, flat);
        if (memcmp(ref, s->vdp1fb, FB)) bad++;
    }
    for (int k = 0; k < 1500; k++) {   /* sprites: sprite() against sprite_ref() */
        v1ctx c; memset(&c, 0, sizeof c); c.s = s; c.by1 = 255; c.first = 1;
        c.sx1 = (int)(RND() % 600); c.sy1 = (int)(RND() % 300);
        c.ux0 = (int)(RND() % 400) - 50; c.uy0 = (int)(RND() % 200) - 50; c.ux1 = c.ux0 + (int)(RND() % 300); c.uy1 = c.uy0 + (int)(RND() % 200);
        static const uint32_t pm[] = { 0, 0x400, 0x600, 0x100, 0x3, 0x2, 0x40, 0x80, 0xC0, 0x8000, 0x1, 0x4, 0x5, 0x6, 0x7 | 0x40, 0x104, 0x404, 0x440, 0x500 };
        c.pmod = pm[RND() % (sizeof pm / sizeof pm[0])] | (RND() % 8) << 3; c.colr = RND() & 0xFFFF; c.srca = RND() & 0x7FF8;
        c.w = 8 * (1 + RND() % 40); c.h = 1 + RND() % 200;
        int scaled = (int)(RND() & 1), dw = scaled ? 1 + (int)(RND() % 500) : (int)c.w, dh = scaled ? 1 + (int)(RND() % 300) : (int)c.h;
        int x0 = (int)(RND() % 700) - 200, y0 = (int)(RND() % 400) - 120, hf = (int)(RND() & 1), vf = (int)(RND() & 1);
        uint32_t seed = RND(); for (int q = 0; q < FB; q += 4) { seed = seed * 1103515245u + 12345u; memcpy(s->vdp1fb + q, &seed, 4); }
        memcpy(ref, s->vdp1fb, FB); { uint8_t *t = s->vdp1fb; s->vdp1fb = ref; sprite_ref(&c, x0, y0, dw, dh, hf, vf, scaled); s->vdp1fb = t; }
        sprite(&c, x0, y0, dw, dh, hf, vf, scaled);
        if (memcmp(ref, s->vdp1fb, FB)) bad++;
    }
    if (s->clock) {   /* speed: textured sloping lines inside the screen, old way and new way (clock ticks for 3000 lines) */
        v1ctx c; memset(&c, 0, sizeof c); c.s = s; c.by1 = 255; c.first = 1; c.sx1 = 511; c.sy1 = 255; c.ux1 = 511; c.uy1 = 255; c.pmod = 5 << 3; c.srca = 0; c.w = 128; c.h = 64;
        uint32_t r0 = r; uint64_t t0 = s->clock();
        for (int k = 0; k < 3000; k++) line_ref(&c, (int)(RND() % 100), (int)(RND() % 50), 300 + (int)(RND() % 200), 100 + (int)(RND() % 150), 1, RND() % 64, 0, 0);
        uint64_t t1 = s->clock(); r = r0;
        for (int k = 0; k < 3000; k++) line(&c, (int)(RND() % 100), (int)(RND() % 50), 300 + (int)(RND() % 200), 100 + (int)(RND() % 150), 1, RND() % 64, 0, 0);
        uint64_t t2 = s->clock();
        ds_v1bench[0] = (uint32_t)(t1 - t0); ds_v1bench[1] = (uint32_t)(t2 - t1);
        c.pmod = 0x404 | 5 << 3; c.ux0 = 8; c.uy0 = 8; c.ux1 = 343; c.uy1 = 200;
        for (int w = 0; w < 2; w++) {
            r = r0; t0 = s->clock();
            for (int k = 0; k < 20000; k++) {
                int X = (int)(RND() % 380) - 20, Y = (int)(RND() % 220) - 10, dx = (int)(RND() % 90) - 45, dy = (int)(RND() % 40) - 20; uint32_t v = RND() % 64;
                if (w) line(&c, X, Y, X + dx, Y + dy, 1, v, 0, 0); else line_slow(&c, X, Y, X + dx, Y + dy, 1, v, 0, 0);
            }
            ds_v1bench[2 + w] = (uint32_t)(s->clock() - t0);
        }
    }
#undef RND
    memcpy(s->vdp1fb, keep, FB); memcpy(s->vdp1vram, keep + FB, VR); free(keep); free(ref);
    return bad;
}

static int v1_band(ds_sat *s, int by0, int by1, int first, int all, uint8_t *fbuf, const int *st, int want) {
    recip_init();
    v1ctx c; memset(&c, 0, sizeof c); c.fb = fbuf; uint8_t *const fb = fbuf ? fbuf : s->vdp1fb; c.by0 = by0; c.by1 = by1; c.first = first; c.all = all;
    c.s = s; c.wide8 = s->vdp1reg[1] & 1;                             /* TVMR bit 0: 8-bit frame buffer */
    c.sx1 = c.wide8 ? 1023 : 511; c.sy1 = 255; c.ux1 = c.sx1; c.uy1 = c.sy1;
    /* erase (EWDR / EWLR / EWRR) */
    uint32_t ewdr = r16(s->vdp1reg, 6), ewlr = r16(s->vdp1reg, 8), ewrr = r16(s->vdp1reg, 10);
    int ex0 = (int)((ewlr >> 9) & 0x3F) * 8, ey0 = (int)(ewlr & 0x1FF), ex1 = (int)((ewrr >> 9) & 0x7F) * 8, ey1 = (int)(ewrr & 0x1FF);
    if (ex1 > 512) ex1 = 512;
    if (ey1 > by1) ey1 = by1;
    if (ey0 < by0) ey0 = by0;
    if (!c.wide8 && ex1 > ex0 && ey1 >= ey0) {   /* one row made, then copied: the same bytes as dot by dot */
        uint8_t *r0 = fb + ((uint32_t)ey0 * 512 + (uint32_t)ex0) * 2; size_t nb = (size_t)(ex1 - ex0) * 2;
        for (size_t q = 0; q < nb; q += 2) { r0[q] = (uint8_t)(ewdr >> 8); r0[q + 1] = (uint8_t)ewdr; }
        for (int y = ey0 + 1; y <= ey1; y++) memcpy(fb + ((uint32_t)y * 512 + (uint32_t)ex0) * 2, r0, nb);
        ds_v1erase += (uint32_t)(nb / 2) * (uint32_t)(ey1 - ey0 + 1);   /* (a count for the log: two cores may lose one) */
    }
    else for (int y = ey0; y <= ey1; y++) for (int x = ex0 * 2; x < ex1 * 2 && x < 1024; x++) fb[(uint32_t)y * 1024 + (uint32_t)x] = (uint8_t)(x & 1 ? ewdr : ewdr >> 8);
    uint32_t addr = 0, ret = 0; int have_ret = 0;
    for (int guard = 0; guard < 8000; guard++) {
        if (st && __atomic_load_n(st, __ATOMIC_RELAXED) != want) return 0;   /* the other core has made this band meanwhile */
        uint32_t ctrl = v1w(s, addr);
        if (ctrl & 0x8000) break;                                     /* end of the list */
        uint32_t jp = (ctrl >> 12) & 7, link = v1w(s, addr + 2) * 8;
        if (!(jp & 4)) {
            const uint8_t *t = s->vdp1vram + (addr & 0x7FFFF);
            int X[4], Y[4];
            for (int k = 0; k < 4; k++) { X[k] = (int16_t)r16(t, 12 + k * 4); Y[k] = (int16_t)r16(t, 14 + k * 4); }
            c.ctrl = ctrl; c.pmod = r16(t, 4); c.colr = r16(t, 6); c.srca = r16(t, 8) * 8; c.lutok = 0; c.opv = 0;
            uint32_t size = r16(t, 10); c.w = ((size >> 8) & 0x3F) * 8; c.h = size & 0xFF;
            int hf = (ctrl >> 4) & 1, vf = (ctrl >> 5) & 1, cmd = (int)(ctrl & 0xF);
            if (first) ds_v1n[cmd]++;
            c.gour = cmd <= 7 && (c.pmod & 4) && !(c.pmod & 0x8000) && !c.wide8;
            if (c.gour) { uint32_t gr = r16(t, 28) * 8; for (int k = 0; k < 4; k++) { uint32_t q = v1w(s, gr + (uint32_t)k * 2); for (int m = 0; m < 3; m++) c.gt[k][m] = (int32_t)(q >> (m * 5) & 31) << 16; } }
            if (first && cmd >= 2 && cmd <= 7) { ds_v1px[cmd] += (uint32_t)((imax4(X) - imin4(X) + 1) * (imax4(Y) - imin4(Y) + 1)); if (cmd <= 3) ds_v1cm[(c.pmod >> 3) & 7]++; }
            switch (cmd) {
            case 0: {                                                 /* normal sprite */
                if (!c.w || !c.h) break;
                int x0 = X[0] + c.lx, y0 = Y[0] + c.ly;
                if (first) { ds_v1px[0] += c.w * c.h; ds_v1cm[(c.pmod >> 3) & 7]++; }
                sprite(&c, x0, y0, (int)c.w, (int)c.h, hf, vf, 0);
                break;
            }
            case 1: {                                                 /* scaled sprite */
                if (!c.w || !c.h) break;
                int zp = (int)((ctrl >> 8) & 0xF), x0, y0, x1, y1;
                if (!zp) { x0 = X[0]; y0 = Y[0]; x1 = X[2]; y1 = Y[2]; }
                else {
                    int dw = X[1], dh = Y[1];
                    x0 = (zp & 3) == 2 ? X[0] - dw / 2 : (zp & 3) == 3 ? X[0] - dw : X[0];
                    y0 = ((zp >> 2) & 3) == 2 ? Y[0] - dh / 2 : ((zp >> 2) & 3) == 3 ? Y[0] - dh : Y[0];
                    x1 = x0 + dw; y1 = y0 + dh;
                }
                #define GSWAP(a, b) for (int m = 0; m < 3; m++) { int32_t q = c.gt[a][m]; c.gt[a][m] = c.gt[b][m]; c.gt[b][m] = q; }
                if (x1 < x0) { int k = x0; x0 = x1; x1 = k; hf ^= 1; GSWAP(0, 1) GSWAP(3, 2) }
                if (y1 < y0) { int k = y0; y0 = y1; y1 = k; vf ^= 1; GSWAP(0, 3) GSWAP(1, 2) }
                #undef GSWAP
                x0 += c.lx; x1 += c.lx; y0 += c.ly; y1 += c.ly;
                int dw = x1 - x0 + 1, dh = y1 - y0 + 1;
                if (dw > 2048 || dh > 2048) break;
                if (first) { ds_v1px[1] += (uint32_t)(dw * dh); ds_v1cm[(c.pmod >> 3) & 7]++; }
                sprite(&c, x0, y0, dw, dh, hf, vf, 1);
                break;
            }
            case 2: case 3: case 4: case 5: case 6: case 7: {
                for (int k = 0; k < 4; k++) { X[k] += c.lx; Y[k] += c.ly; }
                if (cmd <= 3) { if (c.w && c.h) quad(&c, X, Y, 1, hf, vf, 0); }
                else if (cmd == 4) quad(&c, X, Y, 0, 0, 0, c.colr);
                else if (cmd == 6) { memcpy(c.ga, c.gt[0], sizeof c.ga); memcpy(c.gb, c.gt[1], sizeof c.gb); line(&c, X[0], Y[0], X[1], Y[1], 0, 0, 0, c.colr); }
                else for (int k = 0; k < 4; k++) memcpy(c.ga, c.gt[k], sizeof c.ga), memcpy(c.gb, c.gt[(k + 1) & 3], sizeof c.gb), line(&c, X[k], Y[k], X[(k + 1) & 3], Y[(k + 1) & 3], 0, 0, 0, c.colr);
                break;
            }
            case 8: c.ux0 = X[0]; c.uy0 = Y[0]; c.ux1 = X[2]; c.uy1 = Y[2]; break;   /* user clipping */
            case 9: c.sx1 = X[2]; c.sy1 = Y[2]; break;                                 /* system clipping */
            case 10: c.lx = X[0]; c.ly = Y[0]; break;                                   /* local coordinates */
            default: break;
            }
        }
        switch (jp & 3) {
        case 0: addr += 0x20; break;
        case 1: addr = link; break;
        case 2: ret = addr + 0x20; have_ret = 1; addr = link; break;
        default: if (have_ret) { addr = ret; have_ret = 0; } else addr += 0x20; break;
        }
        addr &= 0x7FFFF;
    }
    return 1;
}

void ds_vdp1_draw(ds_sat *s) { v1_band(s, 0, 255, 1, 0, 0, 0, 0); }
/* rows y0..y1 of the same picture: any split into bands, on any threads at the same time, gives what ds_vdp1_draw gives */
int ds_vdp1_draw_rows(ds_sat *s, int y0, int y1, uint8_t *fb, const int *st, int want) { return v1_band(s, y0, y1, y0 == 0 && !st, 0, fb, st, want); }
/* whole command lists: drawn by bands with the covered lines left out, against one go with every line. Lists that differ (0 = none) */
int ds_vdp1_listtest(ds_sat *s, uint64_t *t_old, uint64_t *t_new) {
    enum { FB = 512 * 256 * 2, VR = 0x20000 };
    uint8_t *keep = malloc(FB + VR), *ref = malloc(FB); uint8_t r1[0x20]; if (!keep || !ref) { free(keep); free(ref); return -1; }
    memcpy(keep, s->vdp1fb, FB); memcpy(keep + FB, s->vdp1vram, VR); memcpy(r1, s->vdp1reg, 0x20);
    uint32_t r = 0x51F15EEDu, bad = 0, warned = s->vdp_warned; s->vdp_warned = ~0u; *t_old = *t_new = 0;
#define RND() (r = r * 1664525u + 1013904223u, r >> 8)
#define W16(a, v) do { uint32_t v_ = (uint32_t)(v); s->vdp1vram[a] = (uint8_t)(v_ >> 8); s->vdp1vram[(a) + 1] = (uint8_t)v_; } while (0)
    for (int k = 0; k < 160; k++) {
        for (int i = 0; i < 0x20; i++) s->vdp1reg[i] = 0;
        s->vdp1reg[6] = (uint8_t)RND(); s->vdp1reg[7] = (uint8_t)RND(); s->vdp1reg[10] = 0x50; s->vdp1reg[11] = 0xEF;   /* erase all of it */
        for (int i = 0x10000; i < VR; i += 4) { uint32_t q = RND() | 0x01010101u; if (k & 1 && !(RND() & 31)) q = 0; memcpy(s->vdp1vram + i, &q, 4); }   /* textures, some with holes */
        int n = 3 + (int)(RND() % 24), a = 0;
        W16(0, 9); W16(20, 351); W16(22, 200 + RND() % 56); a += 32;
        W16(a, 8); W16(a + 12, RND() % 60); W16(a + 14, RND() % 60); W16(a + 20, 200 + RND() % 150); W16(a + 22, 120 + RND() % 120); a += 32;
        for (int q = 0; q < n; q++, a += 32) {
            static const uint8_t cmds[8] = { 2, 2, 2, 2, 4, 0, 1, 6 }; uint32_t cmd = cmds[RND() % 8], kind = RND() % 5, m = RND() % 8;
            uint32_t pm = (RND() % 6) << 3 | (RND() & 0xC0) | (m == 0 ? 3 : m == 1 ? 0x100 : m == 2 ? 1 : m == 3 ? 4 + RND() % 4 : 0) | (RND() & 1 ? 0x400 : 0) | (RND() % 16 == 0 ? 0x600 : 0);
            W16(a, cmd | (RND() & 0x30)); W16(a + 2, 0); W16(a + 4, pm); W16(a + 6, 0x2000 + (RND() & 0x1FFF)); W16(a + 8, (0x10000 + (RND() & 0x7FE0)) >> 3); W16(a + 10, (1 + RND() % 8) << 8 | (8 + RND() % 64)); W16(a + 28, (0x10000 + (RND() & 0x7FE0)) >> 3);
            int x0 = (int)(RND() % 500) - 80, y0 = (int)(RND() % 300) - 40, w = (int)(RND() % 400), h = (int)(RND() % 240), sk = (int)(RND() % 800) - 400;
            int P[8] = { x0, y0, x0 + w, y0, x0 + w, y0 + h, x0, y0 + h };
            if (kind == 1) { P[4] += sk; P[6] -= sk; }                                                   /* floors and ceilings: level lines, sides far off the screen */
            else if (kind == 2) { P[3] += sk / 3; P[5] -= sk / 3; }                                      /* side walls */
            else if (kind == 3) { P[2] = x0; P[3] = y0 + h; P[4] = x0 + w; P[5] = y0 + h + sk / 4; P[6] = x0 + w; P[7] = y0 - sk / 4; }   /* upright lines */
            else if (kind == 4) for (int i = 0; i < 8; i++) P[i] += (int)(RND() % 200) - 100;
            for (int i = 0; i < 8; i++) W16(a + 12 + i * 2, P[i]);
        }
        W16(a, 0x8000);
        uint64_t t0 = s->clock ? s->clock() : 0;
        memcpy(s->vdp1fb, keep, FB); v1_band(s, 0, 255, 0, 1, 0, 0, 0); memcpy(ref, s->vdp1fb, FB); memcpy(s->vdp1fb, keep, FB);   /* both from the same start */
        uint64_t t1 = s->clock ? s->clock() : 0;
        for (int b = 7; b >= 0; b--) v1_band(s, b * 32, b * 32 + 31, 0, 0, 0, 0, 0);
        uint64_t t2 = s->clock ? s->clock() : 0; *t_old += t1 - t0; *t_new += t2 - t1;
        if (memcmp(ref, s->vdp1fb, FB)) bad++;
    }
#undef RND
#undef W16
    memcpy(s->vdp1fb, keep, FB); memcpy(s->vdp1vram, keep + FB, VR); memcpy(s->vdp1reg, r1, 0x20); s->vdp_warned = warned; free(keep); free(ref);
    return (int)bad;
}

/* ======================= VDP2 ======================= */
static uint32_t rgb555(uint32_t v) {
    uint32_t r = (v & 31) << 3, g = ((v >> 5) & 31) << 3, b = ((v >> 10) & 31) << 3;
    return (r | r >> 5) << 16 | (g | g >> 5) << 8 | (b | b >> 5);
}
/* colour RAM as RGB for this frame, 2048 entries, indexed with (index & 0x7FF); the colour RAM mode's own mask is applied here */
static void pal_build(const ds_sat *s, uint32_t *pal) {
    int mode = (int)(vreg(s, 0x0E) >> 12) & 3;
    if (mode >= 2) { for (uint32_t i = 0; i < 2048; i++) { const uint8_t *p = s->cram + (i & 0x3FF) * 4; pal[i] = (uint32_t)p[3] << 16 | (uint32_t)p[2] << 8 | p[1]; } }
    else { uint32_t m = mode ? 0x7FF : 0x3FF; for (uint32_t i = 0; i < 2048; i++) pal[i] = rgb555(r16(s->cram, (i & m) * 2)); }
}

typedef ds_vdp2_nbg nbg;

static void nbg_setup(ds_sat *s, nbg *L, int n) {
    memset(L, 0, sizeof *L);
    uint32_t bgon = vreg(s, 0x20);
    L->on = (bgon >> n) & 1; L->tpoff = (bgon >> (8 + n)) & 1;
    uint32_t ca = vreg(s, 0x28), cb = vreg(s, 0x2A);
    switch (n) {
    case 0: L->chsz = ca & 1; L->bitmap = (ca >> 1) & 1; L->bmsz = (ca >> 2) & 3; L->chcn = (ca >> 4) & 7; break;
    case 1: L->chsz = (ca >> 8) & 1; L->bitmap = (ca >> 9) & 1; L->bmsz = (ca >> 10) & 3; L->chcn = (ca >> 12) & 3; break;
    case 2: L->chsz = cb & 1; L->chcn = (cb >> 1) & 1; break;
    default: L->chsz = (cb >> 4) & 1; L->chcn = (cb >> 5) & 1; break;
    }
    uint32_t pncn = vreg(s, 0x30 + (uint32_t)n * 2);
    L->pn1 = (pncn >> 15) & 1; L->cnsm = (pncn >> 14) & 1; L->spcn = pncn & 0x1F; L->splt = (pncn >> 5) & 7;
    int pl = (int)(vreg(s, 0x3A) >> (n * 2)) & 3;
    L->plw = (pl == 1 || pl == 3) ? 2 : 1; L->plh = pl == 3 ? 2 : 1;
    L->mpof = (int)(vreg(s, 0x3C) >> (n * 4)) & 7;
    uint32_t ab = vreg(s, 0x40 + (uint32_t)n * 4), cd = vreg(s, 0x42 + (uint32_t)n * 4);
    L->mp[0] = ab & 0x3F; L->mp[1] = (ab >> 8) & 0x3F; L->mp[2] = cd & 0x3F; L->mp[3] = (cd >> 8) & 0x3F;
    if (n < 2) {
        uint32_t b = n ? 0x80 : 0x70;
        L->sx = (int32_t)((vreg(s, b) & 0x7FF) << 16 | (vreg(s, b + 2) & 0xFF00));
        L->sy = (int32_t)((vreg(s, b + 4) & 0x7FF) << 16 | (vreg(s, b + 6) & 0xFF00));
        L->zx = (int32_t)((vreg(s, b + 8) & 7) << 16 | (vreg(s, b + 10) & 0xFF00));
        L->zy = (int32_t)((vreg(s, b + 12) & 7) << 16 | (vreg(s, b + 14) & 0xFF00));
        if (!L->zx) L->zx = 0x10000;
        if (!L->zy) L->zy = 0x10000;
    } else {
        uint32_t b = n == 2 ? 0x90 : 0x94;
        L->sx = (int32_t)((vreg(s, b) & 0x7FF) << 16); L->sy = (int32_t)((vreg(s, b + 2) & 0x7FF) << 16);
        L->zx = L->zy = 0x10000;
    }
    L->caos = ((vreg(s, 0xE4) >> (n * 4)) & 7) << 8;
    L->bmpal = ((vreg(s, 0x2C) >> (n ? 8 : 0)) & 7) << 8;
    L->prio = (int)(vreg(s, n < 2 ? 0xF8 : 0xFA) >> ((n & 1) * 8)) & 7;
    L->ccen = (vreg(s, 0xEC) >> n) & 1;
    L->ccr = (int)(vreg(s, n < 2 ? 0x108 : 0x10A) >> ((n & 1) * 8)) & 31;
    L->cofen = (vreg(s, 0x110) >> n) & 1; L->cofb = (vreg(s, 0x112) >> n) & 1;
}

/* one row of a layer: rgb[x] and ok[x] (0 = transparent) for the w screen dots, map row my.
 * The pattern name of a cell is decoded once per run of dots in the same cell (the dots themselves are read one by one). */
static void nbg_line(const ds_sat *s, const nbg *L, const uint32_t *pal, uint32_t my, int w, int hi, uint32_t *rgb, uint8_t *ok) {
    const uint8_t *vr = s->vdp2vram;
    int32_t fx = L->sx, step = hi ? L->zx * 2 : L->zx;
    int tpoff = L->tpoff;
    if (L->bitmap) {
        uint32_t bw = (L->bmsz & 2) ? 1024 : 512, bh = (L->bmsz & 1) ? 512 : 256, base = (uint32_t)L->mpof * 0x20000;
        uint32_t row = (my & (bh - 1)) * bw, bm = bw - 1, po = L->bmpal + L->caos;
        #define BMLOOP(...) for (int x = 0; x < w; x++, fx += step) { uint32_t i = row + (((uint32_t)fx >> 16) & bm); __VA_ARGS__ }
        switch (L->chcn) {
        case 0: BMLOOP({ uint32_t b = vr[(base + i / 2) & 0x7FFFF], dot = (i & 1) ? (b & 15) : (b >> 4); ok[x] = dot || tpoff; rgb[x] = pal[(po + dot) & 0x7FF]; }) break;
        case 1: BMLOOP({ uint32_t dot = vr[(base + i) & 0x7FFFF]; ok[x] = dot || tpoff; rgb[x] = pal[(po + dot) & 0x7FF]; }) break;
        case 2: BMLOOP({ uint32_t dot = v2w(s, base + i * 2) & 0x7FF; ok[x] = dot || tpoff; rgb[x] = pal[(dot + L->caos) & 0x7FF]; }) break;
        case 3: BMLOOP({ uint32_t dot = v2w(s, base + i * 2); ok[x] = (dot & 0x8000) || tpoff; rgb[x] = rgb555(dot); }) break;
        default:
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            /* one word load: on a little-endian host the bytes M,B,G,R read as R<<24 | G<<16 | B<<8 | M, so the colour is the top 3 bytes */
            BMLOOP({ uint32_t q; memcpy(&q, vr + ((base + i * 4) & 0x7FFFC), 4); ok[x] = (q & 0x80) || tpoff; rgb[x] = q >> 8; })
#else
            BMLOOP({ uint32_t a = (base + i * 4) & 0x7FFFC; ok[x] = (vr[a] & 0x80) || tpoff; rgb[x] = (uint32_t)vr[a + 3] << 16 | (uint32_t)vr[a + 2] << 8 | vr[a + 1]; })
#endif
            break;
        }
        #undef BMLOOP
        return;
    }
    uint32_t pws = L->plw == 2 ? 10 : 9, phs = L->plh == 2 ? 10 : 9;
    uint32_t xm = (1u << (pws + 1)) - 1, y = my & ((1u << (phs + 1)) - 1);
    uint32_t pnb = L->pn1 ? 2 : 4, side = L->chsz ? 32 : 64, pagebytes = side * side * pnb, cs = L->chsz ? 16 : 8, css = L->chsz ? 4 : 3;
    uint32_t pmask = (L->plw * L->plh == 2) ? ~1u : (L->plw * L->plh == 4) ? ~3u : ~0u;
    uint32_t py = y & 511, cy = py >> css, iy0 = py & (cs - 1);
    static const uint32_t cellb[8] = { 32, 64, 128, 128, 256, 256, 256, 256 };
    uint32_t key = ~0u, a0 = 0, pal_ = 0, hf = 0;
    for (int x = 0; x < w; x++, fx += step) {
        uint32_t mx = ((uint32_t)fx >> 16) & xm;
        uint32_t k = mx >> css;
        if (k != key) {                                              /* a new cell: decode its pattern name */
            key = k;
            int plane = (int)(mx >> pws) + 2 * (int)(y >> phs);
            uint32_t page = ((mx >> 9) & (uint32_t)(L->plw - 1)) + (uint32_t)L->plw * ((y >> 9) & (uint32_t)(L->plh - 1));
            uint32_t pnum = (uint32_t)(L->mpof << 6 | L->mp[plane]) & pmask;
            uint32_t ent = (pnum + page) * pagebytes + (cy * side + ((mx & 511) >> css)) * pnb;
            uint32_t chr, vf;
            if (!L->pn1) {
                uint32_t w0 = v2w(s, ent), w1 = v2w(s, ent + 2);
                vf = (w0 >> 15) & 1; hf = (w0 >> 14) & 1; pal_ = w0 & 0x7F; chr = w1 & 0x7FFF;
            } else {
                uint32_t wd = v2w(s, ent), sp = (uint32_t)L->spcn;
                pal_ = L->chcn == 0 ? (((wd >> 12) & 0xF) | (uint32_t)L->splt << 4) : ((wd >> 12) & 7) << 4;
                if (!L->cnsm) { hf = (wd >> 10) & 1; vf = (wd >> 11) & 1; uint32_t c10 = wd & 0x3FF; chr = !L->chsz ? ((sp & 0x1F) << 10 | c10) : ((sp & 0x1C) << 10 | c10 << 2 | (sp & 3)); }
                else { hf = vf = 0; uint32_t c12 = wd & 0xFFF; chr = !L->chsz ? ((sp & 0x1C) << 10 | c12) : ((sp & 0x10) << 10 | c12 << 2 | (sp & 3)); }
            }
            uint32_t iy = vf ? cs - 1 - iy0 : iy0;
            a0 = chr * 0x20;
            if (L->chsz) { a0 += (iy >> 3) * 2 * cellb[L->chcn]; iy &= 7; }
            a0 += iy * (L->chcn == 0 ? 4 : L->chcn == 1 ? 8 : L->chcn <= 3 ? 16 : 32);   /* start of the dot row in the character */
        }
        uint32_t ix = mx & (cs - 1), dot, idx, a = a0;
        if (hf) ix = cs - 1 - ix;
        if (L->chsz) { a += (ix >> 3) * cellb[L->chcn]; ix &= 7; }
        ok[x] = 0;
        switch (L->chcn) {
        case 0: { uint32_t b = vr[(a + ix / 2) & 0x7FFFF]; dot = (ix & 1) ? (b & 15) : (b >> 4); if (!dot && !tpoff) continue; idx = pal_ << 4 | dot; break; }
        case 1: dot = vr[(a + ix) & 0x7FFFF]; if (!dot && !tpoff) continue; idx = (pal_ & 0x70) << 4 | dot; break;
        case 2: dot = v2w(s, a + ix * 2) & 0x7FF; if (!dot && !tpoff) continue; idx = dot; break;
        case 3: dot = v2w(s, a + ix * 2); if (!(dot & 0x8000) && !tpoff) continue; rgb[x] = rgb555(dot); ok[x] = 1; continue;
        default: { uint32_t q = (a + ix * 4) & 0x7FFFC; if (!(vr[q] & 0x80) && !tpoff) continue; rgb[x] = (uint32_t)vr[q + 3] << 16 | (uint32_t)vr[q + 2] << 8 | vr[q + 1]; ok[x] = 1; continue; }
        }
        rgb[x] = pal[(idx + L->caos) & 0x7FF]; ok[x] = 1;
    }
}

/* colour calculation: ratio (a x (31 - ccr) + b x (ccr + 1)) / 32, or add (each channel up to 255). Two channels at a time:
 * red and blue each stay under 16 bits in their own half of the word, so the result is the same as channel by channel */
static inline uint32_t mix(uint32_t a, uint32_t b, int ccr, int add) {
    if (add) {
        uint32_t rb = (a & 0xFF00FF) + (b & 0xFF00FF), g = (a & 0xFF00) + (b & 0xFF00);
        if (rb & 0x100) rb |= 0xFF; if (rb & 0x1000000) rb |= 0xFF0000; if (g & 0x10000) g |= 0xFF00;
        return (rb & 0xFF00FF) | (g & 0xFF00);
    }
    uint32_t ia = (uint32_t)(31 - ccr), ib = (uint32_t)(ccr + 1);
    uint32_t rb = (((a & 0xFF00FF) * ia + (b & 0xFF00FF) * ib) >> 5) & 0xFF00FF;
    uint32_t g = (((a & 0xFF00) * ia + (b & 0xFF00) * ib) >> 5) & 0xFF00;
    return rb | g;
}
#define C565(c) ((((c) >> 8) & 0xF800) | (((c) >> 5) & 0x07E0) | (((c) >> 3) & 0x001F))
/* which colour offset: 0 none, 1 A, 2 B (from a layer's or the sprites' bits) */
static inline int ofs_of(int att) { return att & 0x40 ? 1 + (att >> 7 & 1) : 0; }
/* a 16-bit dot that came from a 15-bit colour, back to what rgb555() makes of that colour */
static inline uint32_t un565(uint32_t c) { uint32_t r = c >> 11, g = (c >> 6) & 31, b = c & 31; return (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2); }
static inline uint32_t offset_t(const uint32_t (*t)[256], uint32_t c) { return t[0][(c >> 16) & 255] | t[1][(c >> 8) & 255] | t[2][c & 255]; }

int ds_vdp2_begin(ds_sat *s, ds_vdp2_frame *f, int *wp, int *hp) {
    uint32_t tvmd = vreg(s, 0x00);
    int hres = (int)(tvmd & 7), vres = (int)(tvmd >> 4) & 3;
    f->s = s; f->hi = hres & 2;
    f->w = (hres & 1) ? 352 : 320; f->h = vres == 0 ? 224 : vres == 1 ? 240 : 256;
    *wp = f->w; *hp = f->h;
    f->on = (tvmd & 0x8000) != 0;
    if (!f->on) return 0;
    pal_build(s, f->pal);
    for (int b = 0; b < 2; b++) for (int k = 0; k < 3; k++) {
        int o = (int)(vreg(s, (b ? 0x11Au : 0x114u) + (uint32_t)k * 2) & 0x1FF); if (o & 0x100) o -= 0x200;
        for (int v = 0; v < 256; v++) { int q = v + o; if (q < 0) q = 0; if (q > 255) q = 255; f->oft[b][k][v] = (uint32_t)q << (16 - 8 * k); }
    }
    for (int n = 0; n < 4; n++) nbg_setup(s, &f->L[n], n);
    uint32_t bgon = vreg(s, 0x20);
    if (bgon & 0x30) warn(s, 1, "rotation layer RBG0/RBG1");
    if (vreg(s, 0x9A) & 0x3F3F) warn(s, 2, "line / vertical-cell scroll");
    if (vreg(s, 0xC0) | vreg(s, 0xC2) | vreg(s, 0xC4) | vreg(s, 0xC6)) { if (vreg(s, 0xD0) | vreg(s, 0xD2)) warn(s, 3, "windows"); }
    if (vreg(s, 0x22) & 0x1F) warn(s, 4, "mosaic");
    uint32_t spctl = vreg(s, 0xE0); f->sptype = (int)(spctl & 15); f->spclmd = (spctl >> 5) & 1; f->wide8 = s->vdp1reg[1] & 1;
    f->spcaos = ((vreg(s, 0xE6) >> 4) & 7) << 8;
    for (int k = 0; k < 8; k++) { f->sprio[k] = (int)(vreg(s, 0xF0 + (uint32_t)(k / 2) * 2) >> ((k & 1) * 8)) & 7; f->sccr[k] = (int)(vreg(s, 0x100 + (uint32_t)(k / 2) * 2) >> ((k & 1) * 8)) & 31; }
    f->spcc = (vreg(s, 0xEC) >> 6) & 1; f->ccadd = (vreg(s, 0xEC) >> 8) & 1;
    int spcof = (vreg(s, 0x110) >> 6) & 1, spcofb = (vreg(s, 0x112) >> 6) & 1;
    uint32_t bktu = vreg(s, 0xAC); f->bka = (((bktu & 7) << 16) | vreg(s, 0xAE)) * 2; f->bkoff = (bktu & 0x8000) != 0;
    f->bkcof = (vreg(s, 0x110) >> 5) & 1; f->bkcofb = (vreg(s, 0x112) >> 5) & 1;
    f->nact = 0;
    for (int n = 0; n < 4; n++) if (f->L[n].on && f->L[n].prio) f->act[f->nact++] = n;
    for (int i = 0; i < f->nact; i++) { const nbg *l = &f->L[f->act[i]]; f->lkey[i] = l->prio * 16 + (15 - (2 + f->act[i])); f->latt[i] = l->ccen | l->ccr << 1 | l->cofen << 6 | l->cofb << 7; }
    f->spatt = f->spcc | spcof << 6 | spcofb << 7;
    for (int b = 0; b < 2; b++) {                                     /* a colour offset of 0, 0, 0 changes nothing: taken as switched off (the town map leaves one on for the sprites) */
        uint32_t o = b ? 0x11A : 0x114; if ((vreg(s, o) | vreg(s, o + 2) | vreg(s, o + 4)) & 0x1FF) continue;
        for (int i = 0; i < f->nact; i++) if ((f->latt[i] >> 7 & 1) == b) f->latt[i] &= ~0x40;
        if ((f->spatt >> 7 & 1) == b) f->spatt &= ~0x40;
        if (f->bkcofb == b) f->bkcof = 0;
    }
    /* no colour calculation on anything shown (a colour offset, as in fades, is fine: it only changes the colours): only the top source of each dot counts, and the rows can be
     * made straight in the screen's own 16-bit colours (ds_vdp2_row565) */
    f->direct = !(f->spatt & 1) && !f->wide8 && f->sptype < 8 && !f->hi;
    f->ccl = -1;                                                     /* the one layer that is mixed with what lies under it, if any (the panels of a 3D room) */
    for (int i = 0; i < f->nact; i++) { if (f->L[f->act[i]].zx != 0x10000) f->direct = 0; if (f->latt[i] & 1) { if (f->ccl >= 0) f->direct = 0; f->ccl = i; } }
    if (f->direct && f->ccl >= 0) {                                  /* mixing needs the exact colours back from 16 bits: right for 15-bit ones only */
        for (int i = 0; i < f->nact; i++) if (f->L[f->act[i]].chcn > 3) f->direct = 0;
        for (int i = 0; i < 2048 && f->direct; i++) if (un565(C565(f->pal[i])) != f->pal[i]) f->direct = 0;
        memset(f->kofs, 0, sizeof f->kofs); f->anyofs = 0;
        f->kofs[0] = (uint8_t)(f->bkcof ? 1 + f->bkcofb : 0);
        for (int q = 0; q < 8; q++) if (f->sprio[q]) f->kofs[f->sprio[q] * 16 + 15] = (uint8_t)ofs_of(f->spatt);
        for (int i = 0; i < f->nact; i++) f->kofs[f->lkey[i]] = (uint8_t)ofs_of(f->latt[i]);
        for (int i = 0; i < 128; i++) f->anyofs |= f->kofs[i];
    }
    for (int i = 0; i < f->nact; i++) f->ord[i] = i;                 /* the layers from the top one down */
    for (int i = 1; i < f->nact; i++) for (int k = i; k > 0 && f->lkey[f->ord[k]] > f->lkey[f->ord[k - 1]]; k--) { int t = f->ord[k]; f->ord[k] = f->ord[k - 1]; f->ord[k - 1] = t; }
    if (f->direct) {
        int use = 1; if (f->spatt & 0x40) use |= 2 << (f->spatt >> 7 & 1); if (f->bkcof) use |= 2 << f->bkcofb;
        for (int i = 0; i < f->nact; i++) if (f->latt[i] & 0x40) use |= 2 << (f->latt[i] >> 7 & 1);
        for (uint32_t i = 0; i < 256; i++) { f->raw_lo[i] = (uint16_t)C565(rgb555(i)); f->raw_hi[i] = (uint16_t)C565(rgb555(i << 8)); }
        for (int i = 0; i < 2048; i++) f->pal565[0][i] = (uint16_t)C565(f->pal[i]);
        for (int k = 0; k < 2; k++) if (use & (2 << k)) {               /* the same with colour offset A / B */
            for (int c = 0; c < 3; c++) for (int i = 0; i < 256; i++) f->ot[k][c][i] = (uint16_t)C565(f->oft[k][c][i]);
            for (int c = 0; c < 3; c++) for (int i = 0; i < 32; i++) f->o5[k][c][i] = f->ot[k][c][i << 3 | i >> 2];
            for (int i = 0; i < 2048; i++) { uint32_t c = f->pal[i]; f->pal565[k + 1][i] = (uint16_t)(f->ot[k][0][(c >> 16) & 255] | f->ot[k][1][(c >> 8) & 255] | f->ot[k][2][c & 255]); }
        }
    }
    return 1;
}

void ds_vdp2_row(const ds_vdp2_frame *f, int y, uint32_t *row, ds_vdp2_lines *t) {
    ds_sat *s = f->s;
    int w = f->w, hi = f->hi, nact = f->nact;
    if (!f->on) { memset(row, 0, (size_t)w * 4); return; }
    static const uint8_t prs[8] = { 14, 13, 14, 13, 13, 12, 12, 12 }, prn[8] = { 2, 3, 1, 2, 2, 3, 3, 3 };
    static const uint8_t ccs[8] = { 11, 11, 11, 11, 10, 11, 10, 9 }, ccn[8] = { 3, 2, 3, 2, 3, 1, 2, 3 };
    static const uint16_t dcm[8] = { 0x7FF, 0x7FF, 0x7FF, 0x7FF, 0x3FF, 0x7FF, 0x3FF, 0x1FF };
    const uint32_t *pal = f->pal;
    uint32_t back = rgb555(v2w(s, f->bka + (f->bkoff ? (uint32_t)y * 2 : 0)));
    uint32_t backo = f->bkcof ? offset_t(f->oft[f->bkcofb], back) : back;
    uint64_t c0 = s->clock ? s->clock() : 0;
    for (int i = 0; i < nact; i++) { const nbg *l = &f->L[f->act[i]]; nbg_line(s, l, pal, (uint32_t)((l->sy + y * l->zy) >> 16), w, hi, t->rgb[i], t->ok[i]); }
    uint64_t c1 = s->clock ? s->clock() : 0; t->tl += c1 - c0;
    /* the sprite layer's row: how far it reaches across this row, and where it starts in the frame buffer */
    int sptype = f->sptype, wide8 = f->wide8, fbw = wide8 ? 1024 : 512, xs = hi ? 1 : 0;
    int spx = y < 256 ? (fbw >> xs) : 0; if (spx > w) spx = w;
    const uint8_t *fbrow = s->vdp1fb + (uint32_t)y * 1024u;   /* a row is 1024 bytes in both frame buffer modes */
    int sp16 = !wide8 && sptype < 8, spclmd = f->spclmd, spatt = f->spatt, ccadd = f->ccadd;
    uint32_t spcaos = f->spcaos, dmask = dcm[sptype & 7];
    int prsh = prs[sptype & 7], prm = (1 << prn[sptype & 7]) - 1, ccsh = ccs[sptype & 7], ccm = (1 << ccn[sptype & 7]) - 1;
    /* the common case, worked out the short way: no colour calculation and no colour offset anywhere, at most one layer and the
     * sprite layer in a 16-bit mode (or not reaching this row). Only the top source counts then; the result is the same as below. */
    int simple = !(spatt & 0x41) && !f->bkcof && nact <= 1 && (sp16 || spx == 0);
    for (int i = 0; i < nact; i++) if (f->latt[i] & 0x41) simple = 0;
    if (simple) {
        const uint8_t *lok = nact ? t->ok[0] : 0; const uint32_t *lrgb = nact ? t->rgb[0] : 0; int lk = nact ? f->lkey[0] : 0;
        int spk[8]; for (int q = 0; q < 8; q++) spk[q] = f->sprio[q] ? f->sprio[q] * 16 + 15 : 0;
        for (int x = 0; x < w; x++) {
            int k = 0; uint32_t col = back;
            if (lok && lok[x]) { k = lk; col = lrgb[x]; }
            if (x < spx) {
                uint32_t sxh = (uint32_t)x << xs, v = (uint32_t)fbrow[sxh * 2] << 8 | fbrow[sxh * 2 + 1];
                if (v) {
                    if (spclmd && (v & 0x8000)) { if (spk[0] > k) col = rgb555(v); }
                    else { uint32_t dc = v & dmask; if (dc && spk[(v >> prsh) & (uint32_t)prm] > k) col = pal[(dc + spcaos) & 0x7FF]; }
                }
            }
            row[x] = col;
        }
        if (s->clock) t->tc += s->clock() - c1;
        return;
    }
    for (int x = 0; x < w; x++) {
        /* the top two of the layers and the sprite by priority (equal priority: sprite, then NBG0..3). A source with priority 0
         * shows the back screen, the same as none. key = priority * 16 + (15 - order); att = cc | ratio << 1 | offset << 6 | its bank << 7 */
        int k0 = 0, k1 = 0, at0 = 0; uint32_t r0 = 0, r1 = 0;
        #define PUSH(k_, rgb_, at_) do { int kk_ = (k_); if (kk_ > k0) { k1 = k0; r1 = r0; k0 = kk_; r0 = (rgb_); at0 = (at_); } else if (kk_ > k1) { k1 = kk_; r1 = (rgb_); } } while (0)
        for (int i = 0; i < nact; i++) if (t->ok[i][x]) PUSH(f->lkey[i], t->rgb[i][x], f->latt[i]);
        if (x < spx) {
            uint32_t sxh = (uint32_t)x << xs;
            if (sp16) {
                uint32_t v = (uint32_t)fbrow[sxh * 2] << 8 | fbrow[sxh * 2 + 1];
                if (v) {
                    if (spclmd && (v & 0x8000)) { if (f->sprio[0]) PUSH(f->sprio[0] * 16 + 15, rgb555(v), spatt | f->sccr[0] << 1); }
                    else {
                        uint32_t dc = v & dmask;
                        int pr = (int)(v >> prsh) & prm, cc = (int)(v >> ccsh) & ccm;
                        if (dc && f->sprio[pr]) PUSH(f->sprio[pr] * 16 + 15, pal[(dc + spcaos) & 0x7FF], spatt | f->sccr[cc] << 1);
                    }
                }
            } else {
                uint32_t v = wide8 ? fbrow[sxh] : fbrow[sxh * 2 + 1];
                if (v) {
                    int t8 = sptype & 7, pr = 0, cc = 0; uint32_t dc = v;
                    switch (t8) {
                    case 0: pr = (int)(v >> 7) & 1; dc = v & 0x7F; break;
                    case 1: pr = (int)(v >> 7) & 1; cc = (int)(v >> 6) & 1; dc = v & 0x3F; break;
                    case 2: pr = (int)(v >> 6) & 3; dc = v & 0x3F; break;
                    case 3: cc = (int)(v >> 6) & 3; dc = v & 0x3F; break;
                    case 4: pr = (int)(v >> 7) & 1; break;
                    case 5: pr = (int)(v >> 7) & 1; cc = (int)(v >> 6) & 1; break;
                    case 6: pr = (int)(v >> 6) & 3; break;
                    default: cc = (int)(v >> 6) & 3; break;
                    }
                    if (dc && f->sprio[pr]) PUSH(f->sprio[pr] * 16 + 15, pal[(dc + spcaos) & 0x7FF], spatt | f->sccr[cc] << 1);
                }
            }
        }
        #undef PUSH
        uint32_t col;
        if (!k0) col = backo;
        else {
            col = r0;
            if (at0 & 1) col = mix(col, k1 ? r1 : back, (at0 >> 1) & 31, ccadd);
            if (at0 & 64) col = offset_t(f->oft[(at0 >> 7) & 1], col);
        }
        row[x] = col;
    }
    if (s->clock) t->tc += s->clock() - c1;
}

/* ---- a row straight in the 3DS screen's 16-bit colours ----
 * The sprite layer goes down first with its priority kept for each dot, then the layers from the top one down, each only where
 * nothing above it is: a cell wholly covered (most of the background in a 3D room) is not even looked up. The same dots as
 * ds_vdp2_row's, turned to 16 bits (checked by ds_vdp2_selftest). */
static inline uint32_t raw565(uint32_t v) { uint32_t g = (v >> 5) & 31; return (v & 31) << 11 | (g << 1 | g >> 4) << 5 | ((v >> 10) & 31); }   /* rgb555() then C565() */
static inline uint32_t raw565o(const ds_vdp2_frame *f, int k, uint32_t v) { if (!k) return raw565(v); return (uint32_t)f->o5[k - 1][0][v & 31] | f->o5[k - 1][1][(v >> 5) & 31] | f->o5[k - 1][2][(v >> 10) & 31]; }
static inline uint32_t px24(const ds_vdp2_frame *f, int k, uint32_t q) {   /* a 24-bit dot as it lies in memory */
    if (!k) return ((q >> 16) & 0xF800) | ((q >> 13) & 0x07E0) | ((q >> 11) & 0x1F);
    return (uint32_t)f->ot[k - 1][0][q >> 24] | f->ot[k - 1][1][(q >> 16) & 255] | f->ot[k - 1][2][(q >> 8) & 255];
}
/* two 15-bit dots at once, as they lie in memory (the high byte first) */
static inline uint32_t raw565x2(uint32_t w) {
#if defined(__arm__)
    __asm__("rev16 %0, %1" : "=r"(w) : "r"(w));
#else
    w = (w & 0x00FF00FFu) << 8 | ((w >> 8) & 0x00FF00FFu);
#endif
    return (w & 0x001F001Fu) << 11 | (w & 0x03E003E0u) << 1 | ((w >> 4) & 0x00200020u) | ((w >> 10) & 0x001F001Fu);
}
static inline int covered(const uint8_t *kx, int n, int lk) { for (int i = 0; i < n; i++) if (kx[i] < lk) return 0; return 1; }
static inline int covered8(const uint8_t *kx, uint32_t t) {           /* all eight at or above the layer: keys and t under 128 a byte */
    uint32_t a, b; memcpy(&a, kx, 4); memcpy(&b, kx + 4, 4);
    return ((((a | 0x80808080u) - t) & ((b | 0x80808080u) - t)) & 0x80808080u) == 0x80808080u;
}
static void nbg_565(const ds_sat *s, const ds_vdp2_frame *f, const nbg *L, int lk, int ofs, uint32_t my, int w, uint16_t *o, uint8_t *kx) {
    const uint8_t *vr = s->vdp2vram; const uint16_t *pal = f->pal565[ofs];
    const int tp = L->tpoff; const uint32_t lk4 = (uint32_t)lk * 0x01010101u;
    uint32_t mx = (uint32_t)L->sx >> 16;
    if (L->bitmap) {
        uint32_t bw = (L->bmsz & 2) ? 1024 : 512, bh = (L->bmsz & 1) ? 512 : 256, base = (uint32_t)L->mpof * 0x20000, row = (my & (bh - 1)) * bw, bm = bw - 1, po = L->bmpal + L->caos;
        if (L->chcn >= 4 && !(w & 7) && (mx & bm) + (uint32_t)w <= bw && ((base + row * 4) & 0x7FFFF) + bw * 4 <= 0x80000) {   /* a movie's picture (24-bit): straight along the row */
            const uint32_t *p = (const uint32_t *)(const void *)(vr + ((base + row * 4) & 0x7FFFF)) + (mx & bm);
            for (int x = 0; x < w; x += 8, p += 8) {
                uint32_t a, b; memcpy(&a, kx + x, 4); memcpy(&b, kx + x + 4, 4);
                if (!(a | b) && (tp || (p[0] & p[1] & p[2] & p[3] & p[4] & p[5] & p[6] & p[7] & 0x80))) {   /* nothing above, all eight dots there */
                    #define T2(i) { uint32_t q = p[i], v = p[(i) + 1], h = px24(f, ofs, q) | px24(f, ofs, v) << 16; memcpy(o + x + (i), &h, 4); }
                    T2(0) T2(2) T2(4) T2(6)
                    #undef T2
                    memcpy(kx + x, &lk4, 4); memcpy(kx + x + 4, &lk4, 4);
                } else for (int i = 0; i < 8; i++) if (kx[x + i] < lk && ((p[i] & 0x80) || tp)) { uint32_t q = p[i]; o[x + i] = (uint16_t)px24(f, ofs, q); kx[x + i] = (uint8_t)lk; }
            }
            return;
        }
        for (int x0 = 0; x0 < w; x0 += 8) {
            int e = x0 + 8 < w ? x0 + 8 : w;
            if (e - x0 == 8 ? covered8(kx + x0, lk4) : covered(kx + x0, e - x0, lk)) continue;
            switch (L->chcn) {
            #define BM(...) for (int x = x0; x < e; x++) if (kx[x] < lk) { uint32_t i = row + ((mx + (uint32_t)x) & bm); __VA_ARGS__ }
            case 0:
                if (!(mx & 7) && e - x0 == 8 && !tp) { uint32_t A, i = row + ((mx + (uint32_t)x0) & bm); memcpy(&A, vr + ((base + i / 2) & 0x7FFFC), 4); if (!A) break; }   /* eight empty dots */
                BM({ uint32_t b = vr[(base + i / 2) & 0x7FFFF], d = (i & 1) ? (b & 15) : (b >> 4); if (d || tp) { o[x] = pal[(po + d) & 0x7FF]; kx[x] = (uint8_t)lk; } }) break;
            case 1: BM({ uint32_t d = vr[(base + i) & 0x7FFFF]; if (d || tp) { o[x] = pal[(po + d) & 0x7FF]; kx[x] = (uint8_t)lk; } }) break;
            case 2: BM({ uint32_t d = v2w(s, base + i * 2) & 0x7FF; if (d || tp) { o[x] = pal[(d + L->caos) & 0x7FF]; kx[x] = (uint8_t)lk; } }) break;
            case 3: BM({ uint32_t d = v2w(s, base + i * 2); if ((d & 0x8000) || tp) { o[x] = (uint16_t)raw565o(f, ofs, d); kx[x] = (uint8_t)lk; } }) break;
            default: BM({ uint32_t q; memcpy(&q, vr + ((base + i * 4) & 0x7FFFC), 4); if ((q & 0x80) || tp) { o[x] = (uint16_t)px24(f, ofs, q); kx[x] = (uint8_t)lk; } }) break;
            #undef BM
            }
        }
        return;
    }
    uint32_t pws = L->plw == 2 ? 10 : 9, phs = L->plh == 2 ? 10 : 9, xm = (1u << (pws + 1)) - 1, y = my & ((1u << (phs + 1)) - 1);
    uint32_t pnb = L->pn1 ? 2 : 4, side = L->chsz ? 32 : 64, pagebytes = side * side * pnb, cs = L->chsz ? 16 : 8, css = L->chsz ? 4 : 3;
    uint32_t pmask = (L->plw * L->plh == 2) ? ~1u : (L->plw * L->plh == 4) ? ~3u : ~0u, py = y & 511, cy = py >> css, iy0 = py & (cs - 1);
    static const uint32_t cellb[8] = { 32, 64, 128, 128, 256, 256, 256, 256 };
    for (int x0 = 0; x0 < w; ) {
        uint32_t m = (mx + (uint32_t)x0) & xm, ix = m & 7; int cnt = 8 - (int)ix; if (cnt > w - x0) cnt = w - x0;
        uint8_t *k = kx + x0; uint16_t *q = o + x0; x0 += cnt;
        if (cnt == 8 ? covered8(k, lk4) : covered(k, cnt, lk)) continue;
        int plane = (int)(m >> pws) + 2 * (int)(y >> phs);
        uint32_t page = ((m >> 9) & (uint32_t)(L->plw - 1)) + (uint32_t)L->plw * ((y >> 9) & (uint32_t)(L->plh - 1));
        uint32_t ent = (((uint32_t)(L->mpof << 6 | L->mp[plane]) & pmask) + page) * pagebytes + (cy * side + ((m & 511) >> css)) * pnb, chr, vf, hf, pl;
        if (!L->pn1) { uint32_t w0 = v2w(s, ent), w1 = v2w(s, ent + 2); vf = (w0 >> 15) & 1; hf = (w0 >> 14) & 1; pl = w0 & 0x7F; chr = w1 & 0x7FFF; }
        else {
            uint32_t wd = v2w(s, ent), sp = (uint32_t)L->spcn;
            pl = L->chcn == 0 ? (((wd >> 12) & 0xF) | (uint32_t)L->splt << 4) : ((wd >> 12) & 7) << 4;
            if (!L->cnsm) { hf = (wd >> 10) & 1; vf = (wd >> 11) & 1; uint32_t c10 = wd & 0x3FF; chr = !L->chsz ? ((sp & 0x1F) << 10 | c10) : ((sp & 0x1C) << 10 | c10 << 2 | (sp & 3)); }
            else { hf = vf = 0; uint32_t c12 = wd & 0xFFF; chr = !L->chsz ? ((sp & 0x1C) << 10 | c12) : ((sp & 0x10) << 10 | c12 << 2 | (sp & 3)); }
        }
        uint32_t iy = vf ? cs - 1 - iy0 : iy0, a = chr * 0x20, half = L->chsz ? (m >> 3) & 1 : 0;
        if (L->chsz) { a += (iy >> 3) * 2 * cellb[L->chcn]; iy &= 7; if (hf) half ^= 1; a += half * cellb[L->chcn]; }
        a += iy * (L->chcn == 0 ? 4 : L->chcn == 1 ? 8 : L->chcn <= 3 ? 16 : 32);
        const uint32_t fl = hf ? 7 : 0;
        #define CELL(...) for (int i = 0; i < cnt; i++) if (k[i] < lk) { uint32_t t = (ix + (uint32_t)i) ^ fl; __VA_ARGS__ }
        switch (L->chcn) {
        case 0: { if (!tp && a + 4 <= 0x80000) { uint32_t A; memcpy(&A, vr + a, 4); if (!A) break; }
            const uint16_t *pp = pal; uint32_t pb = (pl << 4) + L->caos; CELL({ uint32_t b = vr[(a + t / 2) & 0x7FFFF], d = (t & 1) ? (b & 15) : (b >> 4); if (d || tp) { q[i] = pp[(pb + d) & 0x7FF]; k[i] = (uint8_t)lk; } }) break; }
        case 1: { uint32_t pb = ((pl & 0x70) << 4) + L->caos;
            if (cnt == 8 && a + 8 <= 0x80000) {
                uint32_t A, B, ka, kb; memcpy(&A, vr + a, 4); memcpy(&B, vr + a + 4, 4);
                if (!tp && !(A | B)) break;                               /* an empty row of the cell */
                memcpy(&ka, k, 4); memcpy(&kb, k + 4, 4);
                #define NOZ(v) (!(((v) - 0x01010101u) & ~(v) & 0x80808080u))
                if (!(ka | kb) && (tp || (NOZ(A) && NOZ(B)))) {           /* nothing above it and no holes */
                    const uint8_t *c8 = vr + a;
                    for (int i = 0; i < 8; i += 2) { uint32_t h = pal[(pb + c8[(uint32_t)i ^ fl]) & 0x7FF] | (uint32_t)pal[(pb + c8[(uint32_t)(i + 1) ^ fl]) & 0x7FF] << 16; memcpy(q + i, &h, 4); }
                    memcpy(k, &lk4, 4); memcpy(k + 4, &lk4, 4); break;
                }
                #undef NOZ
            }
            CELL({ uint32_t d = vr[(a + t) & 0x7FFFF]; if (d || tp) { q[i] = pal[(pb + d) & 0x7FF]; k[i] = (uint8_t)lk; } }) break; }
        case 2: CELL({ uint32_t d = v2w(s, a + t * 2) & 0x7FF; if (d || tp) { q[i] = pal[(d + L->caos) & 0x7FF]; k[i] = (uint8_t)lk; } }) break;
        case 3:
            if (cnt == 8 && a + 16 <= 0x80000) {
                uint32_t A[4], ka, kb; memcpy(A, vr + a, 16);
                if (!tp && !((A[0] | A[1] | A[2] | A[3]) & 0x00800080u)) break;                        /* an empty row of the cell */
                memcpy(&ka, k, 4); memcpy(&kb, k + 4, 4);
                if (!(ka | kb) && (ofs || fl) && (tp || (A[0] & A[1] & A[2] & A[3] & 0x00800080u) == 0x00800080u)) {
                    const uint16_t *h = (const uint16_t *)(const void *)A; for (uint32_t i = 0; i < 8; i++) q[i] = (uint16_t)raw565o(f, ofs, sw16(h[i ^ fl]));
                    memcpy(k, &lk4, 4); memcpy(k + 4, &lk4, 4); break;
                }
                if (!(ka | kb) && !ofs && !fl && (tp || (A[0] & A[1] & A[2] & A[3] & 0x00800080u) == 0x00800080u)) {
                    for (int i = 0; i < 4; i++) A[i] = raw565x2(A[i]);
                    memcpy(q, A, 16); memcpy(k, &lk4, 4); memcpy(k + 4, &lk4, 4); break;
                }
            }
            CELL({ uint32_t d = v2w(s, a + t * 2); if ((d & 0x8000) || tp) { q[i] = (uint16_t)raw565o(f, ofs, d); k[i] = (uint8_t)lk; } }) break;
        default: CELL({ uint32_t v; memcpy(&v, vr + ((a + t * 4) & 0x7FFFC), 4); if ((v & 0x80) || tp) { q[i] = (uint16_t)px24(f, ofs, v); k[i] = (uint8_t)lk; } }) break;
        }
        #undef CELL
    }
}
void ds_vdp2_row565(const ds_vdp2_frame *f, int y, uint16_t *o, ds_vdp2_lines *t) {
    ds_sat *s = f->s; const int w = f->w;
    if (!f->on || !f->direct) {                                       /* everything else: the full way, then to 16 bits */
        ds_vdp2_row(f, y, t->full, t); for (int x = 0; x < w; x++) o[x] = (uint16_t)C565(t->full[x]);
        t->nfull++; return;
    }
    static const uint8_t prs[8] = { 14, 13, 14, 13, 13, 12, 12, 12 }, prn[8] = { 2, 3, 1, 2, 2, 3, 3, 3 };
    static const uint16_t dcm[8] = { 0x7FF, 0x7FF, 0x7FF, 0x7FF, 0x3FF, 0x7FF, 0x3FF, 0x1FF };
    uint64_t c0 = s->clock ? s->clock() : 0;
    uint8_t *kx = t->ok[0]; const int st = f->sptype, prsh = prs[st]; const uint32_t prm = (1u << prn[st]) - 1, dmask = dcm[st];
    const int cc = f->ccl >= 0, so = cc ? 0 : ofs_of(f->spatt); const uint16_t *spal = f->pal565[so];
    const uint16_t back = (uint16_t)raw565o(f, f->bkcof && !cc ? 1 + f->bkcofb : 0, v2w(s, f->bka + (f->bkoff ? (uint32_t)y * 2 : 0)));
    int spk[8]; for (int q = 0; q < 8; q++) spk[q] = f->sprio[q] ? f->sprio[q] * 16 + 15 : 0;
    if (y < 256) {
        const uint16_t *fb = (const uint16_t *)(const void *)(s->vdp1fb + (uint32_t)y * 1024u); const uint32_t raw_rgb = f->spclmd ? 0x80u : 0; const int k0 = spk[0];   /* 0x80: the top bit as the bytes lie in memory */
        const uint16_t *th = f->raw_hi, *tl = f->raw_lo;                  /* a 15-bit colour as it lies in memory, a table for each byte */
        uint32_t lv = 0, lc = back; int lk_ = 0;                          /* the last dot: neighbours are often alike */
        const uint32_t back2 = (uint32_t)back << 16 | back, k04 = (uint32_t)k0 * 0x01010101u; const int rgb4 = raw_rgb && k0 && !so;
        for (int x = 0; x < w; x++) {
            if (!(x & 3) && x + 4 <= w) {                                 /* four empty dots at once: most of the layer usually */
                uint32_t e0, e1; memcpy(&e0, fb + x, 4); memcpy(&e1, fb + x + 2, 4);
                if (!(e0 | e1)) { memcpy(o + x, &back2, 4); memcpy(o + x + 2, &back2, 4); e0 = 0; memcpy(kx + x, &e0, 4); x += 3; continue; }
                if (rgb4 && (e0 & e1 & 0x00800080u) == 0x00800080u) { e0 = raw565x2(e0); e1 = raw565x2(e1); memcpy(o + x, &e0, 4); memcpy(o + x + 2, &e1, 4); memcpy(kx + x, &k04, 4); x += 3; continue; }   /* four 15-bit colours: a 3D room's walls */
            }
            uint32_t v = fb[x], c = back; int k = 0;
            if ((v & raw_rgb) && k0 && !so) { o[x] = th[v & 255] | tl[v >> 8]; kx[x] = (uint8_t)k0; continue; }
            if (v == lv) { o[x] = (uint16_t)lc; kx[x] = (uint8_t)lk_; continue; }
            if (v) {
                if (v & raw_rgb) { if (k0) { c = raw565o(f, so, sw16(v)); k = k0; } }
                else { v = sw16(v); uint32_t dc = v & dmask; if (dc) { int p = spk[(v >> prsh) & prm]; if (p) { c = spal[(dc + f->spcaos) & 0x7FF]; k = p; } } }
            }
            lv = fb[x]; lc = c; lk_ = k; o[x] = (uint16_t)c; kx[x] = (uint8_t)k;
        }
    } else for (int x = 0; x < w; x++) { o[x] = back; kx[x] = 0; }
    uint64_t c1 = s->clock ? s->clock() : 0; t->tc += c1 - c0;
    for (int i = 0; i < f->nact; i++) { int q = f->ord[i]; const nbg *l = &f->L[f->act[q]]; if (q == f->ccl) continue; nbg_565(s, f, l, f->lkey[q], cc ? 0 : ofs_of(f->latt[q]), (uint32_t)((l->sy + y * l->zy) >> 16), w, o, kx); }
    if (cc) {
        /* the mixed layer by itself, only where it is on top; then its dots are mixed with the picture under them, in the exact colours */
        int q = f->ccl, lk = f->lkey[q]; const nbg *l = &f->L[f->act[q]]; uint8_t *k2 = t->ok[1]; uint16_t *o2 = (uint16_t *)(void *)t->rgb[0];
        memcpy(k2, kx, (size_t)w); nbg_565(s, f, l, lk, 0, (uint32_t)((l->sy + y * l->zy) >> 16), w, o2, k2);
        const int ratio = (f->latt[q] >> 1) & 31, add = f->ccadd; uint32_t lt = 0, lb = 0, lm = 0; int have = 0;
        for (int x = 0; x < w; x += 4) {
            uint32_t a, b; memcpy(&a, kx + x, 4); memcpy(&b, k2 + x, 4); if (a == b) continue;
            for (int i = x; i < x + 4; i++) if (k2[i] != kx[i]) {
                if (!have || lt != o2[i] || lb != o[i]) { lt = o2[i]; lb = o[i]; have = 1; lm = mix(un565(lt), un565(lb), ratio, add); if (f->kofs[lk]) lm = offset_t(f->oft[f->kofs[lk] - 1], lm); lm = C565(lm); }
                o[i] = (uint16_t)lm;
            }
        }
        if (f->anyofs) for (int x = 0; x < w; x++) if (k2[x] == kx[x] && f->kofs[kx[x]]) o[x] = (uint16_t)C565(offset_t(f->oft[f->kofs[kx[x]] - 1], un565(o[x])));
    }
    if (s->clock) t->tl += s->clock() - c1;
}
/* ds_vdp2_row565 against ds_vdp2_row on random chip contents: rows that differ (0 = the same); *direct: rows that went the short way */
uint32_t ds_v2cc;
int ds_vdp2_selftest(ds_sat *s, int *direct) {
    ds_v2cc = 0;
    enum { VR = 0x80000, CR = 0x1000, FB = 0x40000 };
    uint8_t *keep = malloc(VR + CR + FB); ds_vdp2_frame *f = malloc(sizeof *f); ds_vdp2_lines *t = calloc(1, sizeof *t);
    uint8_t r2[0x200], r1[0x20]; uint32_t warned = s->vdp_warned; *direct = 0;
    if (!keep || !f || !t) { free(keep); free(f); free(t); return -1; }
    memcpy(keep, s->vdp2vram, VR); memcpy(keep + VR, s->cram, CR); memcpy(keep + VR + CR, s->vdp1fb, FB); memcpy(r2, s->vdp2reg, 0x200); memcpy(r1, s->vdp1reg, 0x20);
    uint32_t r = 0x2468ACE1u; int bad = 0; s->vdp_warned = ~0u;
#define RND() (r ^= r << 13, r ^= r >> 17, r ^= r << 5, r)
    for (int i = 0; i < VR; i += 4) { uint32_t q = RND(); if (RND() & 1) q &= 0x00FF00F0; if (i & 0x1000) q |= 0x80; memcpy(s->vdp2vram + i, &q, 4); }
    for (int i = 0; i < CR; i += 4) { uint32_t q = RND(); memcpy(s->cram + i, &q, 4); }
    for (int i = 0; i < FB; i += 4) { uint32_t q = (i >> 6) % 3 ? RND() : 0; memcpy(s->vdp1fb + i, &q, 4); }
    s->vdp1reg[1] = 0;
    for (int k = 0; k < 1200; k++) {
        for (int i = 0; i < 0x200; i++) s->vdp2reg[i] = (uint8_t)RND();
        s->vdp2reg[0] = 0x80; s->vdp2reg[1] = (uint8_t)((RND() & 0x30) | (RND() & 1));
        if (k % 8) {   /* mostly without colour calculation, offset, zoom or a changed sprite mode, as the game has it */
            s->vdp2reg[0xEC] = 0; s->vdp2reg[0xED] = 0; if (k & 1) { s->vdp2reg[0x110] = 0; s->vdp2reg[0x111] = 0; } s->vdp2reg[0xE1] = (uint8_t)((RND() & 7) | (RND() & 0x20));
            if (k % 3 == 0) { s->vdp2reg[0x20] = 0; s->vdp2reg[0x21] = 1; s->vdp2reg[0x28] = 0; s->vdp2reg[0x29] = (uint8_t)(0x42 | (RND() & 0x0C)); if (k % 6 == 0) { s->vdp2reg[0x70] = 0; s->vdp2reg[0x71] = 0; } }   /* a movie's setup: NBG0 alone, a 24-bit bitmap */
            if (k % 5 == 1) { s->vdp2reg[0x0E] &= 0x0F; s->vdp2reg[0x28] &= 0x3F; s->vdp2reg[0x29] &= 0x3F; s->vdp2reg[0x2B] &= 0xDD; }   /* a colour mode the mixing's short way takes */
            if (k % 5 == 1) s->vdp2reg[0xED] = (uint8_t)(1u << (RND() & 3));   /* one layer mixed with what is under it */
            if (k % 5 == 1 && k & 2) { s->vdp2reg[0xEC] = 1; s->vdp2reg[0x28] &= 0x3F; }
            for (int n = 0; n < 2; n++) { int b = n ? 0x88 : 0x78; s->vdp2reg[b] = 0; s->vdp2reg[b + 1] = 1; s->vdp2reg[b + 2] = s->vdp2reg[b + 3] = 0; }
        }
        int w, h; if (!ds_vdp2_begin(s, f, &w, &h)) continue;
        *direct += f->direct * 4; ds_v2cc += (uint32_t)(f->direct && f->ccl >= 0) * 4;
        for (int q = 0; q < 4; q++) {
            int y = (int)(RND() % (uint32_t)h), d = 0; uint32_t a[352]; uint16_t b[352];
            ds_vdp2_row(f, y, a, t); ds_vdp2_row565(f, y, b, t);
            for (int x = 0; x < w; x++) if (b[x] != (uint16_t)C565(a[x])) {
                if (!d && s->logfile) {   /* what the first dot that differs looks like */
                    fprintf(s->logfile, "VDP2 test %d row %d dot %d of %d: %04X, should be %04X | direct %d sprite type %d rgb %d fb %04X offs %d %d:", k, y, x, w, b[x], (unsigned)C565(a[x]), f->direct, f->sptype, f->spclmd, (unsigned)(y < 256 ? s->vdp1fb[y * 1024 + x * 2] << 8 | s->vdp1fb[y * 1024 + x * 2 + 1] : 0), f->spatt, f->bkcof);
                    for (int i = 0; i < f->nact; i++) { const nbg *l = &f->L[f->act[i]]; fprintf(s->logfile, " NBG%d %s c%d tp%d att %X key %d sx %lX size %d", f->act[i], l->bitmap ? "bitmap" : "cells", l->chcn, l->tpoff, (unsigned)f->latt[i], f->lkey[i], (unsigned long)l->sx, l->bitmap ? l->bmsz : l->chsz); }
                    fprintf(s->logfile, "\n");
                }
                d = 1;
            }
            bad += d;
        }
    }
#undef RND
    memcpy(s->vdp2vram, keep, VR); memcpy(s->cram, keep + VR, CR); memcpy(s->vdp1fb, keep + VR + CR, FB); memcpy(s->vdp2reg, r2, 0x200); memcpy(s->vdp1reg, r1, 0x20); s->vdp_warned = warned;
    free(keep); free(f); free(t);
    return bad;
}

int ds_vdp2_render(ds_sat *s, uint32_t *out, int stride, int *wp, int *hp) {
    static ds_vdp2_frame f; static ds_vdp2_lines t;
    int on = ds_vdp2_begin(s, &f, wp, hp);
    for (int y = 0; y < f.h; y++) ds_vdp2_row(&f, y, out + y * stride, &t);
    return on;
}
