/* SH-2 interpreter. Original code, written from the public SH-2 programming manual's instruction list.
 * Semantics of the integer instructions follow tools/sh2.py, which was checked against the game's routines. */
#include "ds_sh2.h"
#include <string.h>

#define T_BIT 1u
#define S_BIT 2u
#define Q_BIT 0x100u
#define M_BIT 0x200u
#define GET_T(c) ((c)->sr & 1u)
#define SET_T(c, v) ((c)->sr = ((c)->sr & ~1u) | ((v) ? 1u : 0u))
#define GET_Q(c) (((c)->sr >> 8) & 1u)
#define GET_M(c) (((c)->sr >> 9) & 1u)
#define SET_Q(c, v) ((c)->sr = ((c)->sr & ~Q_BIT) | ((v) ? Q_BIT : 0u))
#define SET_M(c, v) ((c)->sr = ((c)->sr & ~M_BIT) | ((v) ? M_BIT : 0u))
#define SR_MASK 0x3F3u

/* ---- memory ---- */
static inline uint8_t *fastp(ds_sh2 *c, uint32_t a) {
    uint32_t area = a >> 29;
    if (area > 1) return 0;                      /* 0x0... cached, 0x2... cache-through; the rest is on-chip or special */
    uint32_t p = a & 0x1FFFFFFF;
    if ((p & 0x0E000000) == 0x06000000) return c->hwram + (p & 0xFFFFF);
    if ((p & 0x0FF00000) == 0x00200000) return c->lwram + (p & 0xFFFFF);
    return 0;
}
/* code fetches and PC-relative literals go through the cache model (see ds_sh2.h) */
static inline int cached_line(const ds_sh2 *c, uint32_t a) { return c->ran && (a & 0xFFF00000u) == 0x06000000u; }
static inline uint32_t rd16(ds_sh2 *c, uint32_t a);
static inline uint32_t rd32(ds_sh2 *c, uint32_t a);
static inline uint32_t fetch16(ds_sh2 *c, uint32_t a) {
    if (cached_line(c, a)) {
        uint32_t o = a & 0xFFFFE, l = o >> 4; c->ran[l] = 1;
        if (c->stale[l]) return (uint32_t)c->shadow[o] << 8 | c->shadow[o + 1];
    }
    return rd16(c, a);
}
static inline uint32_t lit32(ds_sh2 *c, uint32_t a) {
    if (cached_line(c, a)) {
        uint32_t o = a & 0xFFFFC, l = o >> 4; c->ran[l] = 1;
        if (c->stale[l]) return (uint32_t)c->shadow[o] << 24 | (uint32_t)c->shadow[o + 1] << 16 | (uint32_t)c->shadow[o + 2] << 8 | c->shadow[o + 3];
    }
    return rd32(c, a);
}
uint32_t ds_sh2_code16(ds_sh2 *c, uint32_t a) { return fetch16(c, a); }
/* a store into work RAM-H where translated code lives drops that code (ds_sh2jit.c) */
static inline void code_chk(ds_sh2 *c, const uint8_t *p) {
    if (c->codemap) { uint32_t off = (uint32_t)(p - c->hwram); if (off < 0x100000 && c->codemap[off >> 4]) ((void (*)(ds_sh2 *, uint32_t))c->jfn[9])(c, off); }
}
void ds_sh2_code_written(ds_sh2 *c, uint32_t off) { off &= 0xFFFFF; if (c->codemap && c->codemap[off >> 4]) ((void (*)(ds_sh2 *, uint32_t))c->jfn[9])(c, off); }
void ds_sh2_purge(ds_sh2 *c) {
    if (!c->ran) return;
    for (uint32_t l = 0; l < 0x10000; l++) if (c->stale[l]) { c->stale[l] = 0; ds_sh2_code_written(c, l << 4); }
    memset(c->ran, 0, 0x10000);
}
void ds_sh2_purge_line(ds_sh2 *c, uint32_t a) {
    if (!c->ran || (a & 0x0FF00000u) != 0x06000000u) return;
    uint32_t l = (a & 0xFFFFF) >> 4;
    if (c->stale[l]) { c->stale[l] = 0; ds_sh2_code_written(c, l << 4); }
    c->ran[l] = 0;
}
static inline uint32_t rd8(ds_sh2 *c, uint32_t a) { uint8_t *p = fastp(c, a); return p ? p[0] : c->rd(c->bus, a, 1) & 0xFF; }
static inline uint32_t rd16(ds_sh2 *c, uint32_t a) { uint8_t *p = fastp(c, a & ~1u); return p ? (uint32_t)(p[0] << 8 | p[1]) : c->rd(c->bus, a & ~1u, 2) & 0xFFFF; }
static inline uint32_t rd32(ds_sh2 *c, uint32_t a) {
    uint8_t *p = fastp(c, a & ~3u);
    return p ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3] : c->rd(c->bus, a & ~3u, 4);
}
/* the cache model for a CPU store into work RAM-H (see ds_sh2.h): a line another CPU has cached, or this one has cached
 * but writes through the cache-through address (0x2...), keeps its old bytes for that CPU; returns 1 when someone keeps them
 * (then the translations, which show the old code, stay) */
static int store_pre(ds_sh2 *c, uint32_t a, const uint8_t *p) {
    uint32_t off = (uint32_t)(p - c->hwram);
    if (c->wline && off < 0x100000 && (off >> 4) == c->wline) { c->wn++; c->wpc = c->pc; c->wpr = c->pr; c->wa = a; c->wdma = 0; }
    if (!c->ran) return 0;
    if (off >= 0x100000) return 0;
    uint32_t l = off >> 4; int kept = 0;
    for (int k = 0; k < 2; k++) {
        ds_sh2 *x = k ? c->other : c;
        if (!x || !x->ran || !x->ran[l]) continue;
        if (x == c && !(a & 0x20000000u)) continue;                      /* own write through the cache: the cache gets it */
        if (!x->stale[l]) { memcpy(x->shadow + l * 16, c->hwram + l * 16, 16); x->stale[l] = 1; }
        kept = 1;
    }
    return kept;
}
static void store_post(ds_sh2 *c, uint32_t a, const uint8_t *p, int n) {     /* own cached write into a stale line: the cache gets it */
    uint32_t off = (uint32_t)(p - c->hwram);
    if (off < 0x100000 && c->stale[off >> 4] && !(a & 0x20000000u)) memcpy(c->shadow + off, p, (size_t)n);
}
static inline void store_done(ds_sh2 *c, uint32_t a, uint8_t *p, int kept, int n) {
    if (c->ran) store_post(c, a, p, n);
    if (!kept) code_chk(c, p);
}
static inline void wr8(ds_sh2 *c, uint32_t a, uint32_t v) { uint8_t *p = fastp(c, a); c->wrote = 1; if (p) { int k = store_pre(c, a, p); p[0] = (uint8_t)v; store_done(c, a, p, k, 1); } else c->wr(c->bus, a, v & 0xFF, 1); }
static inline void wr16(ds_sh2 *c, uint32_t a, uint32_t v) { uint8_t *p = fastp(c, a & ~1u); c->wrote = 1; if (p) { int k = store_pre(c, a, p); p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; store_done(c, a, p, k, 2); } else c->wr(c->bus, a & ~1u, v & 0xFFFF, 2); }
static inline void wr32(ds_sh2 *c, uint32_t a, uint32_t v) {
    uint8_t *p = fastp(c, a & ~3u); c->wrote = 1;
    if (p) { int k = store_pre(c, a, p); p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; store_done(c, a, p, k, 4); } else c->wr(c->bus, a & ~3u, v, 4);
}
static inline uint32_t s8x(uint32_t v) { return (uint32_t)(int32_t)(int8_t)v; }
static inline uint32_t s16x(uint32_t v) { return (uint32_t)(int32_t)(int16_t)v; }

void ds_sh2_reset(ds_sh2 *c, uint32_t pc, uint32_t sp) {
    memset(c->r, 0, sizeof c->r);
    c->r[15] = sp; c->pc = pc; c->pr = 0; c->sr = 0xF0; c->gbr = 0; c->vbr = 0x06000000; c->mach = c->macl = 0;
    c->sleeping = 0; c->error = 0; c->loop_n = 0; c->idle_hint = 0; c->exc_depth = 0; c->nat_len = 0;
}

static void exec(ds_sh2 *c, uint32_t op, uint32_t pc);

/* delayed branch: the next instruction runs first, then the jump */
static inline void delay_to(ds_sh2 *c, uint32_t target, uint32_t pc) {
    uint32_t dpc = pc + 2, op = fetch16(c, dpc);
    c->pc = dpc + 2;
    exec(c, op, dpc);
    c->pc = target;
}

/* a backward branch to the same short loop many times in a row with no writes, where each lap leaves the registers as they were
 * except at most one that steps by the same amount every lap (a timeout or delay count): a wait loop - it reads the same thing
 * and finds nothing has changed. A loop that stores nothing but is working (searching, adding up: a pointer and what it reads
 * both move) is not one; the old check (no stores alone) cut such loops to one lap a line and starved the slave CPU. */
static inline void loop_seen(ds_sh2 *c, uint32_t target, uint32_t pc) {
    if (target <= pc && pc - target <= 24) {
        uint32_t now[17]; memcpy(now, c->r, 64); now[16] = c->sr & 0x301;
        int same = c->loop_pc == target && !c->wrote && c->loop_dr != -2, moved = -1, nmoved = 0;   /* -2: the last lap's registers were not kept (the recompiler's store-lap shortcut) */
        if (same) for (int i = 0; i < 17; i++) if (now[i] != c->loop_r[i]) { moved = i; if (++nmoved > 1) break; }
        uint32_t dv = moved >= 0 ? now[moved] - c->loop_r[moved] : 0;
        int wait = same && (nmoved == 0 || (nmoved == 1 && moved < 16 && moved == c->loop_dr && dv == c->loop_dv));
        if (wait) { if (++c->loop_n >= 16) c->idle_hint = 1; }
        else if (same && nmoved == 1) { if (c->loop_n > 0) c->loop_n = 0; }   /* the first lap of a count: the next ones show whether it keeps stepping alike */
        else { c->loop_pc = target; c->loop_n = 0; }
        c->loop_dr = nmoved == 1 ? moved : -1; c->loop_dv = dv;
        memcpy(c->loop_r, now, sizeof now); c->wrote = 0;
    }
}

static void div1(ds_sh2 *c, int n, int m) {
    uint32_t *r = c->r, old_q = GET_Q(c), q = (r[n] >> 31) & 1, tmp0, t1, b = r[m];
    r[n] = (r[n] << 1) | GET_T(c);
    tmp0 = r[n];
    if (!old_q) {
        if (!GET_M(c)) { r[n] -= b; t1 = r[n] > tmp0; q = q == 0 ? t1 : !t1; }
        else { r[n] += b; t1 = r[n] < tmp0; q = q == 0 ? !t1 : t1; }
    } else {
        if (!GET_M(c)) { r[n] += b; t1 = r[n] < tmp0; q = q == 0 ? t1 : !t1; }
        else { r[n] -= b; t1 = r[n] > tmp0; q = q == 0 ? !t1 : t1; }
    }
    SET_Q(c, q); SET_T(c, q == GET_M(c));
}

static void take_exception(ds_sh2 *c, uint32_t vector, uint32_t ret_pc) {
    if (c->exc_depth++ == 0) { c->sv_loop_pc = c->loop_pc; c->sv_loop_n = c->loop_n; }   /* the handler's own stores and loops do not count against the loop it interrupted */
    c->r[15] -= 4; wr32(c, c->r[15], c->sr);
    c->r[15] -= 4; wr32(c, c->r[15], ret_pc);
    c->pc = rd32(c, c->vbr + vector * 4);
}

/* The compiler's unsigned 32-bit division routine (the games' overlays carry it, e.g. ATL_LOGO.BIN 0x060296FC):
 *   mov #0,r0 / div0u / 32 x (rotcl r4 / div1 r5,r0) / rotcl r4 / rts / mov r4,r0
 * When a call lands on exactly these 70 instructions' code, the same steps run in C (the same div1, the same T/Q/M,
 * the same r0 and r4) and the call returns at once. The instructions are counted as run, so the timing does not change. */
static int is_udiv(ds_sh2 *c, uint32_t a) {
    uint8_t *p = fastp(c, a);
    if (!p || (a & 0xFFFFF) > 0xFFF00) return 0;
    if (p[0] != 0xE0 || p[1] != 0x00 || p[2] != 0x00 || p[3] != 0x19) return 0;
    for (int k = 0; k < 32; k++) { const uint8_t *q = p + 4 + k * 4; if (q[0] != 0x44 || q[1] != 0x24 || q[2] != 0x30 || q[3] != 0x54) return 0; }
    const uint8_t *q = p + 4 + 32 * 4;
    return q[0] == 0x44 && q[1] == 0x24 && q[2] == 0x00 && q[3] == 0x0B && q[4] == 0x60 && q[5] == 0x43;
}
static void div1(ds_sh2 *c, int n, int m);
static void ref_udiv(ds_sh2 *c) {                                   /* the steps one by one (the reference for the self-test) */
    uint32_t *r = c->r, t;
    r[0] = 0; c->sr &= ~(M_BIT | Q_BIT | T_BIT);                     /* mov #0,r0 ; div0u */
    for (int k = 0; k < 32; k++) { t = GET_T(c); SET_T(c, r[4] >> 31); r[4] = r[4] << 1 | t; div1(c, 0, 5); }
    t = GET_T(c); SET_T(c, r[4] >> 31); r[4] = r[4] << 1 | t;         /* rotcl r4 */
    r[0] = r[4];                                                      /* rts ; mov r4,r0 */
    c->pc = c->pr; c->extra += 69; c->native_calls++;
}
/* The compiler's signed 32-bit division routine (ATL_LOGO.BIN 0x0602BE10 and the other overlays):
 *   mov r4,r1 / mov r5,r0 / tst r0,r0 / bt zero / mov #0,r2 / div0s r2,r1 / subc r3,r3 / subc r2,r1 / div0s r0,r3 /
 *   32 x (rotcl r1 / div1 r0,r3) / rotcl r1 / addc r2,r1 / rts / mov r1,r0      zero: rts / mov #0,r0
 * When a call lands on exactly this code, the same instructions run in C (same registers and flags) and the call returns.
 * The instructions are counted as run, so the timing does not change. */
static const uint16_t sdiv_head[9] = { 0x6143, 0x6053, 0x2008, 0x8948, 0xE200, 0x2127, 0x333A, 0x312A, 0x2307 };
static const uint16_t sdiv_tail[6] = { 0x4124, 0x312E, 0x000B, 0x6013, 0x000B, 0xE000 };
static int is_sdiv(ds_sh2 *c, uint32_t a) {
    uint8_t *p = fastp(c, a);
    if (!p || (a & 0xFFFFF) > 0xFFF00) return 0;
    for (int k = 0; k < 9; k++) if ((p[k * 2] << 8 | p[k * 2 + 1]) != sdiv_head[k]) return 0;
    for (int k = 0; k < 32; k++) { const uint8_t *q = p + 18 + k * 4; if (q[0] != 0x41 || q[1] != 0x24 || q[2] != 0x33 || q[3] != 0x04) return 0; }
    for (int k = 0; k < 6; k++) { const uint8_t *q = p + 18 + 128 + k * 2; if ((q[0] << 8 | q[1]) != sdiv_tail[k]) return 0; }
    return 1;
}
static void exec(ds_sh2 *c, uint32_t op, uint32_t pc);
static void ref_sdiv(ds_sh2 *c) {
    uint32_t *r = c->r, t, a = c->pc;
    for (int k = 0; k < 3; k++) exec(c, sdiv_head[k], a + k * 2);    /* mov r4,r1 ; mov r5,r0 ; tst r0,r0 */
    if (GET_T(c)) { r[0] = 0; c->pc = c->pr; c->extra += 5; c->native_calls++; return; }   /* bt -> rts ; mov #0,r0 */
    for (int k = 4; k < 9; k++) exec(c, sdiv_head[k], a + k * 2);    /* mov #0,r2 ; div0s r2,r1 ; subc r3,r3 ; subc r2,r1 ; div0s r0,r3 */
    for (int k = 0; k < 32; k++) { t = GET_T(c); SET_T(c, r[1] >> 31); r[1] = r[1] << 1 | t; div1(c, 3, 0); }
    exec(c, 0x4124, a); exec(c, 0x312E, a);                           /* rotcl r1 ; addc r2,r1 */
    r[0] = r[1];                                                      /* rts ; mov r1,r0 */
    c->pc = c->pr; c->extra += 76; c->native_calls++;
}
/* The same two routines in closed form: the end state of every register and flag the steps touch, worked out from the
 * steps (and checked against them on 291,000 cases offline). Checked again at start-up (ds_sh2_div_selftest): if any
 * case differs, the step-by-step versions run instead. */
static int div_fast = 1;
static void fast_udiv(ds_sh2 *c) {
    uint32_t n = c->r[4], d = c->r[5], q, qf, tf;
    if (d) { q = n / d; qf = !(q & 1); tf = 0; }                          /* worked out from the steps (and checked): the quotient */
    else {                                                                /* by zero: the steps themselves */
        uint32_t r0 = 0, r4 = n, b = d, qq = 0, t = 0, nt, oq, tmp, t1;
        for (int k = 0; k < 32; k++) {
            nt = r4 >> 31; r4 = r4 << 1 | t; t = nt;                      /* rotcl r4 */
            oq = qq; qq = r0 >> 31; r0 = r0 << 1 | t; tmp = r0;          /* div1 r5,r0 (M = 0) */
            if (!oq) { r0 -= b; t1 = r0 > tmp; } else { r0 += b; t1 = r0 < tmp; }
            qq ^= t1; t = qq == 0;
        }
        nt = r4 >> 31; r4 = r4 << 1 | t; t = nt;
        q = r4; qf = qq; tf = t;
    }
    c->r[4] = q; c->r[0] = q;                                             /* rts ; mov r4,r0 */
    c->sr = (c->sr & ~(M_BIT | Q_BIT | T_BIT)) | (qf ? Q_BIT : 0) | (tf ? T_BIT : 0);
    c->pc = c->pr; c->extra += 69; c->native_calls++;
}
/* signed: the quotient truncated toward zero; what the steps leave in r3 (the partial remainder) and Q / T, worked out from
 * them: with N = the dividend - 1 when negative and E = N - quotient x divisor, an odd quotient leaves r3 = E, Q = the
 * dividend's sign, T = 0; an even one r3 = E - divisor (same signs) or E + divisor, Q = not the sign, T = 1 only for a
 * zero quotient of opposite signs. M = the divisor's sign. */
static void fast_sdiv(ds_sh2 *c) {
    uint32_t *r = c->r, n = r[4], d = r[5];
    r[1] = n; r[0] = d;                                                   /* mov r4,r1 ; mov r5,r0 */
    if (!d) { c->sr |= T_BIT; r[0] = 0; c->pc = c->pr; c->extra += 5; c->native_calls++; return; }   /* tst ; bt -> rts ; mov #0,r0 */
    uint32_t neg = n >> 31, dneg = d >> 31, un = neg ? 0u - n : n, ud = dneg ? 0u - d : d, q = un / ud, rr, qf, tf;
    if (neg != dneg) q = 0u - q;
    uint32_t e = (n - neg) - q * d;
    if (q & 1) { rr = e; qf = neg; tf = 0; }
    else { rr = neg == dneg ? e - d : e + d; qf = !neg; tf = q == 0 && neg != dneg; }
    r[1] = q; r[2] = 0; r[3] = rr; r[0] = q;                              /* rts ; mov r1,r0 */
    c->sr = (c->sr & ~(M_BIT | Q_BIT | T_BIT)) | (dneg ? M_BIT : 0) | (qf ? Q_BIT : 0) | (tf ? T_BIT : 0);
    c->pc = c->pr; c->extra += 76; c->native_calls++;
}
static void native_udiv(ds_sh2 *c) { if (div_fast) fast_udiv(c); else ref_udiv(c); }
static void native_sdiv(ds_sh2 *c) { if (div_fast) fast_sdiv(c); else ref_sdiv(c); }
int ds_sh2_div_selftest(void) {
    static ds_sh2 a, b;
    uint32_t s = 0x2468ACEu;
    static const uint32_t edge[] = { 0, 1, 2, 3, 0x7FFFFFFFu, 0x80000000u, 0x80000001u, 0xFFFFFFFFu, 0xFFFFFFFEu, 10, 0xFFFFFFF6u, 0x10000u };
    for (int i = 0; i < 40000; i++) {
        uint32_t v[6];
        for (int k = 0; k < 6; k++) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; v[k] = s; }
        memset(&a, 0, sizeof a);
        for (int k = 0; k < 16; k++) a.r[k] = v[k % 6] * (uint32_t)(k + 1);
        a.r[4] = i < 144 ? edge[i % 12] : (v[0] >> (v[2] & 31));
        a.r[5] = i < 144 ? edge[i / 12] : (v[1] >> (v[3] & 31)) * ((v[4] & 1) ? 1u : 0xFFFFFFFFu);
        a.sr = v[5] & 0x3F3; a.pc = 0x06001000u; a.pr = 0x06002000u;
        for (int kind = 0; kind < 2; kind++) {
            b = a; ds_sh2 x = a;
            if (kind) { ref_sdiv(&b); fast_sdiv(&x); } else { ref_udiv(&b); fast_udiv(&x); }
            if (memcmp(b.r, x.r, sizeof b.r) || b.sr != x.sr || b.pc != x.pc || b.extra != x.extra) { div_fast = 0; return 0; }
        }
    }
    div_fast = 1;
    return 1;
}
#include "ds_sh2nat.h"
static inline void call_to(ds_sh2 *c, uint32_t target, uint32_t pc) {
    c->pr = pc + 4; delay_to(c, target, pc);
    if (c->pc == target && is_udiv(c, target)) native_udiv(c);
    else if (c->pc == target && is_sdiv(c, target)) native_sdiv(c);
    else if (c->pc == target) nat_on_call(c, target);
}

void ds_sh2_exc_return(ds_sh2 *c) { if (c->exc_depth > 0 && --c->exc_depth == 0) { c->loop_pc = c->sv_loop_pc; c->loop_n = c->sv_loop_n; c->wrote = 0; }   /* the handler puts the registers back, so the last lap's registers still compare */ }
static void bad(ds_sh2 *c, uint32_t op, uint32_t pc) { c->error = 1; c->err_pc = pc; c->err_op = (uint16_t)op; }

static void exec(ds_sh2 *c, uint32_t op, uint32_t pc) {
    uint32_t *r = c->r;
    int n = (op >> 8) & 15, m = (op >> 4) & 15;
    uint32_t d8 = op & 0xFF, t;
    switch (op >> 12) {
    case 0x0:
        switch (op & 15) {
        case 0x2:
            if (m == 0) r[n] = c->sr; else if (m == 1) r[n] = c->gbr; else if (m == 2) r[n] = c->vbr; else bad(c, op, pc);
            return;
        case 0x3:
            if (m == 0) call_to(c, pc + 4 + r[n], pc);
            else if (m == 2) delay_to(c, pc + 4 + r[n], pc);
            else bad(c, op, pc);
            return;
        case 0x4: wr8(c, r[0] + r[n], r[m]); return;
        case 0x5: wr16(c, r[0] + r[n], r[m]); return;
        case 0x6: wr32(c, r[0] + r[n], r[m]); return;
        case 0x7: c->macl = (uint32_t)((int32_t)r[n] * (int32_t)r[m]); return;
        case 0x8:
            if (op == 0x0008) SET_T(c, 0); else if (op == 0x0018) SET_T(c, 1); else if (op == 0x0028) c->mach = c->macl = 0; else bad(c, op, pc);
            return;
        case 0x9:
            if (op == 0x0009) return;
            if (op == 0x0019) { c->sr &= ~(M_BIT | Q_BIT | T_BIT); return; }
            if (m == 2) { r[n] = GET_T(c); return; }
            bad(c, op, pc); return;
        case 0xA:
            if (m == 0) r[n] = c->mach; else if (m == 1) r[n] = c->macl; else if (m == 2) r[n] = c->pr; else bad(c, op, pc);
            return;
        case 0xB:
            if (op == 0x000B) { delay_to(c, c->pr, pc); return; }
            if (op == 0x001B) { c->sleeping = 1; return; }                    /* SLEEP: wait for an interrupt, then go on after it */
            if (op == 0x002B) {                                               /* RTE */
                uint32_t npc = rd32(c, r[15]); r[15] += 4;
                uint32_t nsr = rd32(c, r[15]) & SR_MASK; r[15] += 4;
                delay_to(c, npc, pc); c->sr = nsr; if ((nsr & 0xF0) == 0xF0) c->sr15_pc = pc;
                ds_sh2_exc_return(c);
                return;
            }
            bad(c, op, pc); return;
        case 0xC: r[n] = s8x(rd8(c, r[0] + r[m])); return;
        case 0xD: r[n] = s16x(rd16(c, r[0] + r[m])); return;
        case 0xE: r[n] = rd32(c, r[0] + r[m]); return;
        case 0xF: {                                                           /* MAC.L @Rm+,@Rn+ */
            int64_t a = (int32_t)rd32(c, r[n]); r[n] += 4;
            int64_t b = (int32_t)rd32(c, r[m]); r[m] += 4;
            int64_t acc = (int64_t)((uint64_t)c->mach << 32 | c->macl) + a * b;
            if (c->sr & S_BIT) { if (acc > 0x00007FFFFFFFFFFFLL) acc = 0x00007FFFFFFFFFFFLL; if (acc < -0x0000800000000000LL) acc = -0x0000800000000000LL; }
            c->mach = (uint32_t)((uint64_t)acc >> 32); c->macl = (uint32_t)acc; return;
        }
        default: bad(c, op, pc); return;
        }
    case 0x1: wr32(c, r[n] + (op & 15) * 4, r[m]); return;
    case 0x2:
        switch (op & 15) {
        case 0x0: wr8(c, r[n], r[m]); return;
        case 0x1: wr16(c, r[n], r[m]); return;
        case 0x2: wr32(c, r[n], r[m]); return;
        case 0x4: t = r[m]; r[n] -= 1; wr8(c, r[n], t); return;
        case 0x5: t = r[m]; r[n] -= 2; wr16(c, r[n], t); return;
        case 0x6: t = r[m]; r[n] -= 4; wr32(c, r[n], t); return;
        case 0x7: SET_Q(c, r[n] >> 31); SET_M(c, r[m] >> 31); SET_T(c, (r[n] >> 31) ^ (r[m] >> 31)); return;
        case 0x8: SET_T(c, (r[n] & r[m]) == 0); return;
        case 0x9: r[n] &= r[m]; return;
        case 0xA: r[n] ^= r[m]; return;
        case 0xB: r[n] |= r[m]; return;
        case 0xC: t = r[n] ^ r[m]; SET_T(c, !(t & 0xFF000000) || !(t & 0xFF0000) || !(t & 0xFF00) || !(t & 0xFF)); return;
        case 0xD: r[n] = (r[m] << 16) | (r[n] >> 16); return;
        case 0xE: c->macl = (r[n] & 0xFFFF) * (r[m] & 0xFFFF); return;
        case 0xF: c->macl = (uint32_t)((int32_t)(int16_t)r[n] * (int32_t)(int16_t)r[m]); return;
        default: bad(c, op, pc); return;
        }
    case 0x3: {
        uint32_t a = r[n], b = r[m];
        switch (op & 15) {
        case 0x0: SET_T(c, a == b); return;
        case 0x2: SET_T(c, a >= b); return;
        case 0x3: SET_T(c, (int32_t)a >= (int32_t)b); return;
        case 0x4: div1(c, n, m); return;
        case 0x5: { uint64_t p = (uint64_t)a * b; c->mach = (uint32_t)(p >> 32); c->macl = (uint32_t)p; return; }
        case 0x6: SET_T(c, a > b); return;
        case 0x7: SET_T(c, (int32_t)a > (int32_t)b); return;
        case 0x8: r[n] = a - b; return;
        case 0xA: { uint32_t tt = GET_T(c), res = a - b - tt; SET_T(c, a < b || (a - b) < tt); r[n] = res; return; }
        case 0xB: { int64_t s = (int64_t)(int32_t)a - (int32_t)b; SET_T(c, s < INT32_MIN || s > INT32_MAX); r[n] = (uint32_t)s; return; }
        case 0xC: r[n] = a + b; return;
        case 0xD: { int64_t p = (int64_t)(int32_t)a * (int32_t)b; c->mach = (uint32_t)((uint64_t)p >> 32); c->macl = (uint32_t)p; return; }
        case 0xE: { uint64_t s = (uint64_t)a + b + GET_T(c); SET_T(c, s >> 32); r[n] = (uint32_t)s; return; }
        case 0xF: { int64_t s = (int64_t)(int32_t)a + (int32_t)b; SET_T(c, s < INT32_MIN || s > INT32_MAX); r[n] = (uint32_t)s; return; }
        default: bad(c, op, pc); return;
        }
    }
    case 0x4:
        if ((op & 15) == 0xF) {                                               /* MAC.W @Rm+,@Rn+ */
            int32_t a = (int16_t)rd16(c, r[n]); r[n] += 2;
            int32_t b = (int16_t)rd16(c, r[m]); r[m] += 2;
            int64_t p = (int64_t)a * b;
            if (c->sr & S_BIT) {
                int64_t s = (int64_t)(int32_t)c->macl + p;
                if (s > INT32_MAX) { s = INT32_MAX; c->mach |= 1; } else if (s < INT32_MIN) { s = INT32_MIN; c->mach |= 1; }
                c->macl = (uint32_t)s;
            } else {
                int64_t acc = (int64_t)((uint64_t)c->mach << 32 | c->macl) + p;
                c->mach = (uint32_t)((uint64_t)acc >> 32); c->macl = (uint32_t)acc;
            }
            return;
        }
        switch (op & 0xFF) {
        case 0x00: SET_T(c, r[n] >> 31); r[n] <<= 1; return;
        case 0x01: SET_T(c, r[n] & 1); r[n] >>= 1; return;
        case 0x02: r[n] -= 4; wr32(c, r[n], c->mach); return;
        case 0x03: r[n] -= 4; wr32(c, r[n], c->sr); return;
        case 0x04: t = r[n] >> 31; r[n] = (r[n] << 1) | t; SET_T(c, t); return;
        case 0x05: t = r[n] & 1; r[n] = (r[n] >> 1) | (t << 31); SET_T(c, t); return;
        case 0x06: c->mach = rd32(c, r[n]); r[n] += 4; return;
        case 0x07: c->sr = rd32(c, r[n]) & SR_MASK; r[n] += 4; if ((c->sr & 0xF0) == 0xF0) c->sr15_pc = pc; return;
        case 0x08: r[n] <<= 2; return;
        case 0x09: r[n] >>= 2; return;
        case 0x0A: c->mach = r[n]; return;
        case 0x0B: { uint32_t tg = r[n]; call_to(c, tg, pc); return; }
        case 0x0E: c->sr = r[n] & SR_MASK; if ((c->sr & 0xF0) == 0xF0) c->sr15_pc = pc; return;
        case 0x10: r[n] -= 1; SET_T(c, r[n] == 0); return;
        case 0x11: SET_T(c, (int32_t)r[n] >= 0); return;
        case 0x12: r[n] -= 4; wr32(c, r[n], c->macl); return;
        case 0x13: r[n] -= 4; wr32(c, r[n], c->gbr); return;
        case 0x15: SET_T(c, (int32_t)r[n] > 0); return;
        case 0x16: c->macl = rd32(c, r[n]); r[n] += 4; return;
        case 0x17: c->gbr = rd32(c, r[n]); r[n] += 4; return;
        case 0x18: r[n] <<= 8; return;
        case 0x19: r[n] >>= 8; return;
        case 0x1A: c->macl = r[n]; return;
        case 0x1B: t = rd8(c, r[n]); SET_T(c, t == 0); wr8(c, r[n], t | 0x80); return;   /* TAS.B */
        case 0x1E: c->gbr = r[n]; return;
        case 0x20: SET_T(c, r[n] >> 31); r[n] <<= 1; return;
        case 0x21: SET_T(c, r[n] & 1); r[n] = (uint32_t)((int32_t)r[n] >> 1); return;
        case 0x22: r[n] -= 4; wr32(c, r[n], c->pr); return;
        case 0x23: r[n] -= 4; wr32(c, r[n], c->vbr); return;
        case 0x24: t = r[n] >> 31; r[n] = (r[n] << 1) | GET_T(c); SET_T(c, t); return;
        case 0x25: t = r[n] & 1; r[n] = (r[n] >> 1) | (GET_T(c) << 31); SET_T(c, t); return;
        case 0x26: c->pr = rd32(c, r[n]); r[n] += 4; return;
        case 0x27: c->vbr = rd32(c, r[n]); r[n] += 4; return;
        case 0x28: r[n] <<= 16; return;
        case 0x29: r[n] >>= 16; return;
        case 0x2A: c->pr = r[n]; return;
        case 0x2B: delay_to(c, r[n], pc); return;
        case 0x2E: c->vbr = r[n]; return;
        default: bad(c, op, pc); return;
        }
    case 0x5: r[n] = rd32(c, r[m] + (op & 15) * 4); return;
    case 0x6: {
        uint32_t a = r[m];
        switch (op & 15) {
        case 0x0: r[n] = s8x(rd8(c, a)); return;
        case 0x1: r[n] = s16x(rd16(c, a)); return;
        case 0x2: r[n] = rd32(c, a); return;
        case 0x3: r[n] = a; return;
        case 0x4: t = s8x(rd8(c, a)); if (n != m) r[m] = a + 1; r[n] = t; return;
        case 0x5: t = s16x(rd16(c, a)); if (n != m) r[m] = a + 2; r[n] = t; return;
        case 0x6: t = rd32(c, a); if (n != m) r[m] = a + 4; r[n] = t; return;
        case 0x7: r[n] = ~a; return;
        case 0x8: r[n] = (a & 0xFFFF0000) | ((a & 0xFF) << 8) | ((a >> 8) & 0xFF); return;
        case 0x9: r[n] = (a << 16) | (a >> 16); return;
        case 0xA: { uint32_t tt = GET_T(c), res = 0 - a - tt; SET_T(c, a != 0 || tt); r[n] = res; return; }
        case 0xB: r[n] = 0 - a; return;
        case 0xC: r[n] = a & 0xFF; return;
        case 0xD: r[n] = a & 0xFFFF; return;
        case 0xE: r[n] = s8x(a); return;
        default:  r[n] = s16x(a); return;
        }
    }
    case 0x7: r[n] += s8x(d8); return;
    case 0x8:
        switch (n) {
        case 0x0: wr8(c, r[m] + (op & 15), r[0]); return;
        case 0x1: wr16(c, r[m] + (op & 15) * 2, r[0]); return;
        case 0x4: r[0] = s8x(rd8(c, r[m] + (op & 15))); return;
        case 0x5: r[0] = s16x(rd16(c, r[m] + (op & 15) * 2)); return;
        case 0x8: SET_T(c, r[0] == s8x(d8)); return;
        case 0x9: if (GET_T(c)) { uint32_t tg = pc + 4 + (s8x(d8) << 1); loop_seen(c, tg, pc); c->pc = tg; } return;
        case 0xB: if (!GET_T(c)) { uint32_t tg = pc + 4 + (s8x(d8) << 1); loop_seen(c, tg, pc); c->pc = tg; } return;
        case 0xD: if (GET_T(c)) { uint32_t tg = pc + 4 + (s8x(d8) << 1); loop_seen(c, tg, pc); delay_to(c, tg, pc); } return;
        case 0xF: if (!GET_T(c)) { uint32_t tg = pc + 4 + (s8x(d8) << 1); loop_seen(c, tg, pc); delay_to(c, tg, pc); } return;
        default: bad(c, op, pc); return;
        }
    case 0x9: r[n] = s16x(fetch16(c, pc + 4 + d8 * 2)); return;
    case 0xA: { int32_t d = (int32_t)(op << 20) >> 20; uint32_t tg = pc + 4 + d * 2; loop_seen(c, tg, pc); delay_to(c, tg, pc); return; }
    case 0xB: { int32_t d = (int32_t)(op << 20) >> 20; call_to(c, pc + 4 + d * 2, pc); return; }
    case 0xC:
        switch (n) {
        case 0x0: wr8(c, c->gbr + d8, r[0]); return;
        case 0x1: wr16(c, c->gbr + d8 * 2, r[0]); return;
        case 0x2: wr32(c, c->gbr + d8 * 4, r[0]); return;
        case 0x3: take_exception(c, d8, pc + 2); return;                    /* TRAPA */
        case 0x4: r[0] = s8x(rd8(c, c->gbr + d8)); return;
        case 0x5: r[0] = s16x(rd16(c, c->gbr + d8 * 2)); return;
        case 0x6: r[0] = rd32(c, c->gbr + d8 * 4); return;
        case 0x7: r[0] = ((pc + 4) & ~3u) + d8 * 4; return;
        case 0x8: SET_T(c, (r[0] & d8) == 0); return;
        case 0x9: r[0] &= d8; return;
        case 0xA: r[0] ^= d8; return;
        case 0xB: r[0] |= d8; return;
        case 0xC: SET_T(c, (rd8(c, c->gbr + r[0]) & d8) == 0); return;
        case 0xD: t = c->gbr + r[0]; wr8(c, t, rd8(c, t) & d8); return;
        case 0xE: t = c->gbr + r[0]; wr8(c, t, rd8(c, t) ^ d8); return;
        default:  t = c->gbr + r[0]; wr8(c, t, rd8(c, t) | d8); return;
        }
    case 0xD: r[n] = lit32(c, ((pc + 4) & ~3u) + d8 * 4); return;
    case 0xE: r[n] = s8x(d8); return;
    default:                                                                  /* 0xF000..: the emulator's own stand-ins */
        c->pc = pc;
        if (!c->hle || !c->hle(c->bus, c, (int)(op & 0xFFF))) bad(c, op, pc);
        return;
    }
}

/* the recompiler's run loop: whole translated blocks for code in work RAM-H (0x06000000..0x060FFFFF), single
 * instructions through the interpreter anywhere else; interrupts are taken between blocks */
static int run_jit(ds_sh2 *c, int n) {
    int i = 0;
    c->idle_hint = 0;
    while (i < n && !c->error) {
        if (c->irq_level > (int)((c->sr >> 4) & 15)) {
            int v = c->irq_vector;
            c->sleeping = 0;
            c->irq_taken++; c->last_irq_vec = v; c->last_irq_pc = c->pc;
            take_exception(c, (uint32_t)v, c->pc);
            c->sr = (c->sr & ~0xF0u) | ((uint32_t)c->irq_level << 4);
            if (c->irq_ack) c->irq_ack(c->bus, c);
        }
        if (c->sleeping) break;
        uint32_t pc = c->pc;
        if (c->nat_len) { int k = nat_at(c, pc); if (k >= 0) { i += nat_run(c, k, n - i); continue; } }   /* a movie-decoder loop, natively */
        if ((pc & 0xFFF00001u) == 0x06000000u) {
            if (c->prof) c->prof[(pc & 0xFFFFF) >> 5]++;                     /* the profile counts block starts here */
            void *blk = c->jlookup(c->jit, c, pc);
            if (c->ran && c->jlen) {                                           /* the block's lines (code and literals) are now cached */
                uint32_t o = pc & 0xFFFFF, l0 = o >> 4, l1 = (o + c->jlen[o >> 1]) >> 4;
                for (uint32_t l = l0; l <= l1 && l < 0x10000; l++) c->ran[l] = 1;
            }
            c->n_disp++;
            c->jbudget = n - i;                                                /* blocks may run on into the next ones up to this many */
            if (blk) {
                i += c->jenter(c->jit, c, blk);
                int why = c->idle_hint ? 0 : i + c->extra >= n ? 1 : c->irq_level > (int)((c->sr >> 4) & 15) ? 2 : c->nat_len ? 3
                        : (c->pc & 0xFFF00001u) != 0x06000000u ? 4 : !c->jtab[(c->pc & 0xFFFFF) >> 1] ? 5 : 6;
                c->exitn[why]++;
                if (why >= 4) {   /* the commonest pcs: found, or the least counted slot taken over */
                    int k = 0; for (int q = 0; q < 16; q++) { if (c->exit_pc[q] == c->pc) { k = q; break; } if (c->exit_cnt[q] < c->exit_cnt[k]) k = q; }
                    if (c->exit_pc[k] != c->pc) { c->exit_pc[k] = c->pc; c->exit_cnt[k] = 0; } c->exit_cnt[k]++;
                }
            }
            else { uint32_t op = fetch16(c, pc); c->pc = pc + 2; exec(c, op, pc); i++; }   /* no code memory left */
        }
        else { uint32_t op = fetch16(c, pc); c->pc = pc + 2; exec(c, op, pc); i++; c->n_int++; }
        if (c->extra) { i += c->extra; c->extra = 0; }
        if (c->idle_hint) break;
    }
    c->icount += (uint64_t)i;
    return i;
}

int ds_sh2_run(ds_sh2 *c, int n) {
    if (c->jit) return run_jit(c, n);
    int i = 0;
    c->idle_hint = 0;
    while (i < n && !c->error) {
        if (c->irq_level > (int)((c->sr >> 4) & 15)) {                      /* take the interrupt between instructions */
            int v = c->irq_vector;
            c->sleeping = 0;
            c->irq_taken++; c->last_irq_vec = v; c->last_irq_pc = c->pc;
            take_exception(c, (uint32_t)v, c->pc);
            c->sr = (c->sr & ~0xF0u) | ((uint32_t)c->irq_level << 4);
            if (c->irq_ack) c->irq_ack(c->bus, c);
        }
        if (c->sleeping) break;
        if (c->nat_len) { int k = nat_at(c, c->pc); if (k >= 0) { i += nat_run(c, k, n - i); continue; } }
        uint32_t pc = c->pc, op = fetch16(c, pc);
        if (pc != c->tlast + 2) { c->tring[c->tn & 63][0] = c->tlast; c->tring[c->tn & 63][1] = pc; c->tn++; }
        c->tlast = pc;
        if (c->prof && (pc & 0x0FF00000) == 0x06000000) c->prof[(pc & 0xFFFFF) >> 5]++;
        c->pc = pc + 2;
        exec(c, op, pc);
        i++;
        if (c->extra) { i += c->extra; c->extra = 0; }
        if (c->idle_hint) break;
    }
    c->icount += (uint64_t)i;
    return i;
}

/* ---- for the recompiler (ds_sh2jit.c) ---- */
uint32_t ds_sh2_jrd8(ds_sh2 *c, uint32_t a) { c->n_mem++; c->n_memr[(a >> 20) & 255]++; return rd8(c, a); }
uint32_t ds_sh2_jrd16(ds_sh2 *c, uint32_t a) { c->n_mem++; c->n_memr[(a >> 20) & 255]++; return rd16(c, a); }
uint32_t ds_sh2_jrd32(ds_sh2 *c, uint32_t a) { c->n_mem++; c->n_memr[(a >> 20) & 255]++; return rd32(c, a); }
void ds_sh2_jwr8(ds_sh2 *c, uint32_t a, uint32_t v) { c->n_mem++; c->n_memr[(a >> 20) & 255]++; wr8(c, a, v); }
void ds_sh2_jwr16(ds_sh2 *c, uint32_t a, uint32_t v) { c->n_mem++; c->n_memr[(a >> 20) & 255]++; wr16(c, a, v); }
void ds_sh2_jwr32(ds_sh2 *c, uint32_t a, uint32_t v) { c->n_mem++; c->n_memr[(a >> 20) & 255]++; wr32(c, a, v); }
int ds_sh2_jexec(ds_sh2 *c, uint32_t op, uint32_t pc) {
    c->n_fb++; if (c->fbop) c->fbop[op & 0xFFFF]++;
    c->pc = pc + 2;
    exec(c, op, pc);
    return c->pc == pc + 2 && !c->error && !c->sleeping;
}
void ds_sh2_jloop(ds_sh2 *c, uint32_t target, uint32_t pc) { loop_seen(c, target, pc); }
int ds_sh2_call_kind(ds_sh2 *c, uint32_t a) {
    if (is_udiv(c, a)) return 2;
    if (is_sdiv(c, a)) return 3;
    uint8_t *p = fastp(c, a);
    if (p && p[0] == 0x2F && p[1] == 0x86 && (a & 0xFFFFF) <= 0xFFC00) {
        uint32_t h = nat_crc(p, 32);
        for (int k = 0; k < NAT_ROUTINES; k++) if (h == nat_rt[k].head) return 4;
    }
    return 1;
}
void ds_sh2_jdiv(ds_sh2 *c, int kind) { if (kind == 2) native_udiv(c); else native_sdiv(c); }
void ds_sh2_jcall(ds_sh2 *c) { if (is_udiv(c, c->pc)) native_udiv(c); else if (is_sdiv(c, c->pc)) native_sdiv(c); else nat_on_call(c, c->pc); }
