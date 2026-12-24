/* A Motorola 68000 interpreter (see ds_m68k.h). Original code, from the public 68000 programmer's reference manual. */
#include "ds_m68k.h"
#include <string.h>

#define CF 0x01
#define VF 0x02
#define ZF 0x04
#define NF 0x08
#define XF 0x10
#define SF 0x2000

static inline uint32_t mask_of(int sz) { return sz == 1 ? 0xFFu : sz == 2 ? 0xFFFFu : 0xFFFFFFFFu; }
static inline uint32_t msb_of(int sz) { return sz == 1 ? 0x80u : sz == 2 ? 0x8000u : 0x80000000u; }
static inline int32_t sx(uint32_t v, int sz) { return sz == 1 ? (int8_t)v : sz == 2 ? (int16_t)v : (int32_t)v; }

/* ---- memory ---- */
static uint32_t rd(ds_m68k *c, uint32_t a, int sz) {
    a &= 0xFFFFFF;
    c->cyc -= sz == 4 ? 8 : 4;
    if (a < 0x100000) {
        const uint8_t *m = c->ram;
        uint32_t o = a & 0x7FFFF;
        if (sz == 1) return m[o];
        if (sz == 2) return (uint32_t)m[o] << 8 | m[(o + 1) & 0x7FFFF];
        return (uint32_t)m[o] << 24 | (uint32_t)m[(o + 1) & 0x7FFFF] << 16 | (uint32_t)m[(o + 2) & 0x7FFFF] << 8 | m[(o + 3) & 0x7FFFF];
    }
    if (sz == 4) return c->rd(c->bus, a, 2) << 16 | c->rd(c->bus, a + 2, 2);
    return c->rd(c->bus, a, sz);
}
static void wr(ds_m68k *c, uint32_t a, uint32_t v, int sz) {
    a &= 0xFFFFFF;
    c->cyc -= sz == 4 ? 8 : 4;
    if (a < 0x100000) {
        uint8_t *m = c->ram;
        uint32_t o = a & 0x7FFFF;
        if (sz == 1) m[o] = (uint8_t)v;
        else if (sz == 2) { m[o] = (uint8_t)(v >> 8); m[(o + 1) & 0x7FFFF] = (uint8_t)v; }
        else { m[o] = (uint8_t)(v >> 24); m[(o + 1) & 0x7FFFF] = (uint8_t)(v >> 16); m[(o + 2) & 0x7FFFF] = (uint8_t)(v >> 8); m[(o + 3) & 0x7FFFF] = (uint8_t)v; }
        return;
    }
    if (sz == 4) { c->wr(c->bus, a, v >> 16, 2); c->wr(c->bus, a + 2, v & 0xFFFF, 2); return; }
    c->wr(c->bus, a, v & mask_of(sz), sz);
}
static inline uint32_t fetch16(ds_m68k *c) { uint32_t v = rd(c, c->pc, 2); c->pc += 2; return v; }
static inline uint32_t fetch32(ds_m68k *c) { uint32_t v = rd(c, c->pc, 4); c->pc += 4; return v; }
static void push16(ds_m68k *c, uint32_t v) { c->a[7] -= 2; wr(c, c->a[7], v, 2); }
static void push32(ds_m68k *c, uint32_t v) { c->a[7] -= 4; wr(c, c->a[7], v, 4); }
static uint32_t pop16(ds_m68k *c) { uint32_t v = rd(c, c->a[7], 2); c->a[7] += 2; return v; }
static uint32_t pop32(ds_m68k *c) { uint32_t v = rd(c, c->a[7], 4); c->a[7] += 4; return v; }

static void set_sr(ds_m68k *c, uint32_t v) {
    v &= 0xA71F;
    if ((v ^ c->sr) & SF) {
        if (c->sr & SF) { c->ssp = c->a[7]; c->a[7] = c->usp; }
        else { c->usp = c->a[7]; c->a[7] = c->ssp; }
    }
    c->sr = (uint16_t)v;
}
static void exception(ds_m68k *c, int vec) {
    uint16_t old = c->sr;
    set_sr(c, (c->sr | SF) & ~0x8000u);
    push32(c, c->pc); push16(c, old);
    c->pc = rd(c, (uint32_t)vec * 4, 4);
    c->cyc -= 26;
}
static void bad(ds_m68k *c, uint32_t pc, uint16_t op) { c->error = 1; c->err_pc = pc; c->err_op = op; }

/* ---- condition codes and flags ---- */
static int cond(const ds_m68k *c, int cc) {
    int C = c->sr & CF, V = (c->sr & VF) != 0, Z = c->sr & ZF, N = (c->sr & NF) != 0;
    switch (cc) {
    case 0: return 1;              case 1: return 0;
    case 2: return !C && !Z;       case 3: return C || Z;
    case 4: return !C;             case 5: return C != 0;
    case 6: return !Z;             case 7: return Z != 0;
    case 8: return !V;             case 9: return V;
    case 10: return !N;            case 11: return N;
    case 12: return N == V;        case 13: return N != V;
    case 14: return !Z && N == V;  default: return Z || N != V;
    }
}
static void flags_logic(ds_m68k *c, uint32_t v, int sz) {
    v &= mask_of(sz);
    c->sr = (uint16_t)((c->sr & ~(NF | ZF | VF | CF)) | (v == 0 ? ZF : 0) | (v & msb_of(sz) ? NF : 0));
}
static uint32_t do_add(ds_m68k *c, uint32_t s, uint32_t d, int sz, int x, int keepz) {
    uint32_t m = mask_of(sz), msb = msb_of(sz);
    s &= m; d &= m;
    uint64_t full = (uint64_t)s + d + (uint32_t)x;
    uint32_t r = (uint32_t)full & m;
    int carry = (full >> (sz * 8)) & 1;
    uint16_t f = c->sr & ~(NF | ZF | VF | CF | XF);
    if (carry) f |= CF | XF;
    if ((s ^ r) & (d ^ r) & msb) f |= VF;
    if (r & msb) f |= NF;
    if (keepz) { if (r == 0) f |= c->sr & ZF; }
    else if (r == 0) f |= ZF;
    c->sr = f;
    return r;
}
static uint32_t do_sub(ds_m68k *c, uint32_t s, uint32_t d, int sz, int x, int keepz, int setx) {   /* d - s - x */
    uint32_t m = mask_of(sz), msb = msb_of(sz);
    s &= m; d &= m;
    uint32_t r = (d - s - (uint32_t)x) & m;
    int borrow = (uint64_t)s + (uint32_t)x > d;
    uint16_t f = c->sr & ~(NF | ZF | VF | CF | (setx ? XF : 0));
    if (borrow) f |= CF | (setx ? XF : 0);
    if ((s ^ d) & (r ^ d) & msb) f |= VF;
    if (r & msb) f |= NF;
    if (keepz) { if (r == 0) f |= c->sr & ZF; }
    else if (r == 0) f |= ZF;
    c->sr = f;
    return r;
}

/* ---- effective addresses ---- */
typedef struct { int k; uint32_t a; } ea_t;      /* k: 0 Dn, 1 An, 2 memory, 3 immediate */
static uint32_t index_ea(ds_m68k *c, uint32_t base) {
    uint32_t ext = fetch16(c);
    int r = (ext >> 12) & 7;
    uint32_t iv = (ext & 0x8000) ? c->a[r] : c->d[r];
    if (!(ext & 0x800)) iv = (uint32_t)(int16_t)iv;
    c->cyc -= 2;
    return base + (uint32_t)(int8_t)ext + iv;
}
static int ea(ds_m68k *c, int mode, int reg, int sz, ea_t *e) {
    switch (mode) {
    case 0: e->k = 0; e->a = (uint32_t)reg; return 1;
    case 1: e->k = 1; e->a = (uint32_t)reg; return 1;
    case 2: e->k = 2; e->a = c->a[reg]; return 1;
    case 3: e->k = 2; e->a = c->a[reg]; c->a[reg] += (sz == 1 && reg == 7) ? 2 : (uint32_t)sz; return 1;
    case 4: c->a[reg] -= (sz == 1 && reg == 7) ? 2 : (uint32_t)sz; e->k = 2; e->a = c->a[reg]; c->cyc -= 2; return 1;
    case 5: e->k = 2; e->a = c->a[reg] + (uint32_t)(int16_t)fetch16(c); return 1;
    case 6: e->k = 2; e->a = index_ea(c, c->a[reg]); return 1;
    default:
        switch (reg) {
        case 0: e->k = 2; e->a = (uint32_t)(int16_t)fetch16(c); return 1;
        case 1: e->k = 2; e->a = fetch32(c); return 1;
        case 2: { uint32_t b = c->pc; e->k = 2; e->a = b + (uint32_t)(int16_t)fetch16(c); return 1; }
        case 3: { uint32_t b = c->pc; e->k = 2; e->a = index_ea(c, b); return 1; }
        case 4: e->k = 3; e->a = sz == 4 ? fetch32(c) : sz == 2 ? fetch16(c) : (fetch16(c) & 0xFF); return 1;
        default: return 0;
        }
    }
}
static uint32_t rd_e(ds_m68k *c, const ea_t *e, int sz) {
    switch (e->k) {
    case 0: return c->d[e->a] & mask_of(sz);
    case 1: return c->a[e->a] & mask_of(sz);
    case 2: return rd(c, e->a, sz);
    default: return e->a & mask_of(sz);
    }
}
static void wr_e(ds_m68k *c, const ea_t *e, uint32_t v, int sz) {
    uint32_t m = mask_of(sz);
    switch (e->k) {
    case 0: c->d[e->a] = (c->d[e->a] & ~m) | (v & m); break;
    case 1: c->a[e->a] = v; break;
    case 2: wr(c, e->a, v, sz); break;
    default: break;
    }
}
static const int size_bits[4] = { 1, 2, 4, 0 };   /* the usual 2-bit size field */

/* ---- shifts and rotates ---- */
static uint32_t shift(ds_m68k *c, int type, int left, int sz, uint32_t v, int cnt) {
    uint32_t m = mask_of(sz), msb = msb_of(sz);
    v &= m;
    int C = 0, X = (c->sr & XF) != 0, V = 0;
    uint32_t first = v & msb;
    for (int i = 0; i < cnt; i++) {
        if (left) {
            C = (v & msb) != 0;
            switch (type) {
            case 0: case 1: v = (v << 1) & m; if (type == 0 && (v & msb) != first) V = 1; break;
            case 2: v = ((v << 1) | (uint32_t)X) & m; X = C; break;
            default: v = ((v << 1) | (uint32_t)C) & m; break;
            }
        } else {
            C = v & 1;
            switch (type) {
            case 0: v = (v >> 1) | (v & msb); break;
            case 1: v >>= 1; break;
            case 2: v = (v >> 1) | (X ? msb : 0); X = C; break;
            default: v = (v >> 1) | (C ? msb : 0); break;
            }
        }
    }
    uint16_t f = c->sr & ~(NF | ZF | VF | CF);
    if (cnt == 0) { if (type == 2 && X) f |= CF; }
    else {
        if (C) f |= CF;
        if (type != 3) { f = (uint16_t)((f & ~XF) | (type == 2 ? (X ? XF : 0) : (C ? XF : 0))); }
    }
    if (V) f |= VF;
    if (v & msb) f |= NF;
    if (v == 0) f |= ZF;
    c->sr = f;
    c->cyc -= 2 * cnt;
    return v;
}

/* ---- BCD ---- */
static uint32_t abcd(ds_m68k *c, uint32_t s, uint32_t d) {
    int x = (c->sr & XF) != 0;
    int lo = (int)(s & 0xF) + (int)(d & 0xF) + x, carry = 0;
    if (lo > 9) { lo -= 10; carry = 1; }
    int hi = (int)(s >> 4 & 0xF) + (int)(d >> 4 & 0xF) + carry, C = 0;
    if (hi > 9) { hi -= 10; C = 1; }
    uint32_t r = (uint32_t)((hi << 4) | (lo & 0xF)) & 0xFF;
    uint16_t f = c->sr & ~(CF | XF | NF);
    if (C) f |= CF | XF;
    if (r) f &= ~ZF;
    if (r & 0x80) f |= NF;
    c->sr = f;
    return r;
}
static uint32_t sbcd(ds_m68k *c, uint32_t s, uint32_t d) {       /* d - s - X */
    int x = (c->sr & XF) != 0;
    int lo = (int)(d & 0xF) - (int)(s & 0xF) - x, borrow = 0;
    if (lo < 0) { lo += 10; borrow = 1; }
    int hi = (int)(d >> 4 & 0xF) - (int)(s >> 4 & 0xF) - borrow, C = 0;
    if (hi < 0) { hi += 10; C = 1; }
    uint32_t r = (uint32_t)((hi << 4) | (lo & 0xF)) & 0xFF;
    uint16_t f = c->sr & ~(CF | XF | NF);
    if (C) f |= CF | XF;
    if (r) f &= ~ZF;
    if (r & 0x80) f |= NF;
    c->sr = f;
    return r;
}

/* ---- one instruction ---- */
static void step(ds_m68k *c) {
    uint32_t pc0 = c->pc;
    uint16_t op = (uint16_t)fetch16(c);
    int mode = (op >> 3) & 7, reg = op & 7, rx = (op >> 9) & 7;
    ea_t e, e2;
    c->icount++;
    switch (op >> 12) {
    case 0x0: {
        if ((op & 0x0138) == 0x0108) {                                   /* MOVEP */
            uint32_t a = c->a[reg] + (uint32_t)(int16_t)fetch16(c);
            int om = (op >> 6) & 7;
            if (om == 4) { c->d[rx] = (c->d[rx] & 0xFFFF0000u) | rd(c, a, 1) << 8 | rd(c, a + 2, 1); }
            else if (om == 5) { c->d[rx] = rd(c, a, 1) << 24 | rd(c, a + 2, 1) << 16 | rd(c, a + 4, 1) << 8 | rd(c, a + 6, 1); }
            else if (om == 6) { wr(c, a, c->d[rx] >> 8, 1); wr(c, a + 2, c->d[rx], 1); }
            else { wr(c, a, c->d[rx] >> 24, 1); wr(c, a + 2, c->d[rx] >> 16, 1); wr(c, a + 4, c->d[rx] >> 8, 1); wr(c, a + 6, c->d[rx], 1); }
            return;
        }
        if ((op & 0x0100) || (op & 0x0F00) == 0x0800) {                 /* BTST / BCHG / BCLR / BSET */
            uint32_t bit = (op & 0x0100) ? c->d[rx] : (fetch16(c) & 0xFF);
            int t = (op >> 6) & 3, sz = mode == 0 ? 4 : 1;
            if (!ea(c, mode, reg, sz, &e)) { bad(c, pc0, op); return; }
            bit &= sz == 4 ? 31 : 7;
            uint32_t v = rd_e(c, &e, sz);
            c->sr = (uint16_t)((c->sr & ~ZF) | ((v >> bit) & 1 ? 0 : ZF));
            if (t == 1) v ^= 1u << bit; else if (t == 2) v &= ~(1u << bit); else if (t == 3) v |= 1u << bit;
            if (t) wr_e(c, &e, v, sz);
            return;
        }
        int kind = (op >> 9) & 7, sz = size_bits[(op >> 6) & 3];
        if (!sz) { bad(c, pc0, op); return; }
        if ((op & 0x3F) == 0x3C && (kind == 0 || kind == 1 || kind == 5)) {   /* to CCR / to SR */
            uint32_t imm = fetch16(c), cur = c->sr;
            if (sz == 1) imm = (imm & 0xFF) | (kind == 1 ? 0xFF00u : 0);   /* CCR: the upper byte stays */
            set_sr(c, kind == 0 ? (cur | imm) : kind == 1 ? (cur & imm) : (cur ^ imm));
            return;
        }
        uint32_t imm = sz == 4 ? fetch32(c) : sz == 2 ? fetch16(c) : (fetch16(c) & 0xFF);
        if (!ea(c, mode, reg, sz, &e)) { bad(c, pc0, op); return; }
        uint32_t d = rd_e(c, &e, sz), r;
        switch (kind) {
        case 0: r = d | imm; flags_logic(c, r, sz); wr_e(c, &e, r, sz); break;
        case 1: r = d & imm; flags_logic(c, r, sz); wr_e(c, &e, r, sz); break;
        case 2: r = do_sub(c, imm, d, sz, 0, 0, 1); wr_e(c, &e, r, sz); break;
        case 3: r = do_add(c, imm, d, sz, 0, 0); wr_e(c, &e, r, sz); break;
        case 5: r = d ^ imm; flags_logic(c, r, sz); wr_e(c, &e, r, sz); break;
        case 6: do_sub(c, imm, d, sz, 0, 0, 0); break;
        default: bad(c, pc0, op); break;
        }
        return;
    }
    case 0x1: case 0x2: case 0x3: {                                      /* MOVE / MOVEA */
        int sz = (op >> 12) == 1 ? 1 : (op >> 12) == 3 ? 2 : 4;
        if (!ea(c, mode, reg, sz, &e)) { bad(c, pc0, op); return; }
        uint32_t v = rd_e(c, &e, sz);
        int dm = (op >> 6) & 7;
        if (dm == 1) { c->a[rx] = sz == 2 ? (uint32_t)(int16_t)v : v; return; }
        if (!ea(c, dm, rx, sz, &e2)) { bad(c, pc0, op); return; }
        flags_logic(c, v, sz);
        wr_e(c, &e2, v, sz);
        return;
    }
    case 0x4: {
        if (op == 0x4E71) return;                                         /* NOP */
        if (op == 0x4E75) { c->pc = pop32(c); return; }                    /* RTS */
        if (op == 0x4E73) {                                               /* RTE */
            uint32_t nsr = rd(c, c->a[7], 2); c->pc = rd(c, c->a[7] + 2, 4); c->a[7] += 6;
            set_sr(c, nsr); return;
        }
        if (op == 0x4E77) { uint32_t ccr = pop16(c); c->sr = (uint16_t)((c->sr & 0xFF00) | (ccr & 0x1F)); c->pc = pop32(c); return; }   /* RTR */
        if (op == 0x4E72) { uint32_t v = fetch16(c); set_sr(c, v); c->stopped = 1; return; }   /* STOP */
        if (op == 0x4E70) return;                                         /* RESET (the outside chips are not reset) */
        if (op == 0x4E76) { if (c->sr & VF) exception(c, 7); return; }    /* TRAPV */
        if (op == 0x4AFC) { exception(c, 4); return; }                    /* ILLEGAL */
        if ((op & 0xFFF0) == 0x4E40) { exception(c, 32 + (op & 15)); return; }   /* TRAP */
        if ((op & 0xFFF8) == 0x4E50) { push32(c, c->a[reg]); c->a[reg] = c->a[7]; c->a[7] += (uint32_t)(int16_t)fetch16(c); return; }   /* LINK */
        if ((op & 0xFFF8) == 0x4E58) { c->a[7] = c->a[reg]; c->a[reg] = pop32(c); return; }   /* UNLK */
        if ((op & 0xFFF8) == 0x4E60) { c->usp = c->a[reg]; return; }      /* MOVE An,USP */
        if ((op & 0xFFF8) == 0x4E68) { c->a[reg] = c->usp; return; }      /* MOVE USP,An */
        if ((op & 0xFFC0) == 0x4E80 || (op & 0xFFC0) == 0x4EC0) {         /* JSR / JMP */
            if (mode < 2 || mode == 3 || mode == 4 || !ea(c, mode, reg, 4, &e)) { bad(c, pc0, op); return; }
            if ((op & 0xFFC0) == 0x4E80) push32(c, c->pc);
            c->pc = e.a; return;
        }
        if ((op & 0xF1C0) == 0x41C0) {                                    /* LEA */
            if (!ea(c, mode, reg, 4, &e) || e.k != 2) { bad(c, pc0, op); return; }
            c->a[rx] = e.a; return;
        }
        if ((op & 0xF1C0) == 0x4180) {                                    /* CHK.W */
            if (!ea(c, mode, reg, 2, &e)) { bad(c, pc0, op); return; }
            int32_t bound = (int16_t)rd_e(c, &e, 2), v = (int16_t)c->d[rx];
            if (v < 0) { c->sr |= NF; exception(c, 6); }
            else if (v > bound) { c->sr &= ~NF; exception(c, 6); }
            return;
        }
        if ((op & 0xFFC0) == 0x40C0) { if (!ea(c, mode, reg, 2, &e)) { bad(c, pc0, op); return; } wr_e(c, &e, c->sr, 2); return; }   /* MOVE from SR */
        if ((op & 0xFFC0) == 0x44C0) { if (!ea(c, mode, reg, 2, &e)) { bad(c, pc0, op); return; } c->sr = (uint16_t)((c->sr & 0xFF00) | (rd_e(c, &e, 2) & 0x1F)); return; }   /* MOVE to CCR */
        if ((op & 0xFFC0) == 0x46C0) { if (!ea(c, mode, reg, 2, &e)) { bad(c, pc0, op); return; } set_sr(c, rd_e(c, &e, 2)); return; }   /* MOVE to SR */
        if ((op & 0xFFC0) == 0x4800) {                                    /* NBCD */
            if (!ea(c, mode, reg, 1, &e)) { bad(c, pc0, op); return; }
            wr_e(c, &e, sbcd(c, rd_e(c, &e, 1), 0), 1); return;
        }
        if ((op & 0xFFF8) == 0x4840) {                                    /* SWAP */
            uint32_t v = c->d[reg]; v = (v >> 16) | (v << 16); c->d[reg] = v; flags_logic(c, v, 4); return;
        }
        if ((op & 0xFFC0) == 0x4840) {                                    /* PEA */
            if (!ea(c, mode, reg, 4, &e) || e.k != 2) { bad(c, pc0, op); return; }
            push32(c, e.a); return;
        }
        if ((op & 0xFFF8) == 0x4880) { uint32_t v = (uint32_t)(int8_t)c->d[reg] & 0xFFFF; c->d[reg] = (c->d[reg] & 0xFFFF0000u) | v; flags_logic(c, v, 2); return; }   /* EXT.W */
        if ((op & 0xFFF8) == 0x48C0) { uint32_t v = (uint32_t)(int16_t)c->d[reg]; c->d[reg] = v; flags_logic(c, v, 4); return; }   /* EXT.L */
        if ((op & 0xFB80) == 0x4880) {                                    /* MOVEM */
            int sz = (op & 0x40) ? 4 : 2, tomem = !(op & 0x0400);
            uint32_t list = fetch16(c);
            if (tomem && mode == 4) {
                uint32_t a = c->a[reg];
                for (int i = 0; i < 16; i++) if (list >> i & 1) {          /* bit 0 = a7 ... bit 15 = d0 */
                    int r = 15 - i; a -= (uint32_t)sz;
                    wr(c, a, r < 8 ? c->d[r] : c->a[r - 8], sz);
                }
                c->a[reg] = a; return;
            }
            uint32_t a;
            if (mode == 3) a = c->a[reg];
            else { if (!ea(c, mode, reg, sz, &e) || e.k != 2) { bad(c, pc0, op); return; } a = e.a; }
            for (int r = 0; r < 16; r++) if (list >> r & 1) {
                if (tomem) wr(c, a, r < 8 ? c->d[r] : c->a[r - 8], sz);
                else { uint32_t v = rd(c, a, sz); if (sz == 2) v = (uint32_t)(int16_t)v; if (r < 8) c->d[r] = v; else c->a[r - 8] = v; }
                a += (uint32_t)sz;
            }
            if (mode == 3) c->a[reg] = a;
            return;
        }
        if ((op & 0xFFC0) == 0x4AC0) {                                    /* TAS */
            if (!ea(c, mode, reg, 1, &e)) { bad(c, pc0, op); return; }
            uint32_t v = rd_e(c, &e, 1); flags_logic(c, v, 1); wr_e(c, &e, v | 0x80, 1); return;
        }
        {
            int sz = size_bits[(op >> 6) & 3], k = (op >> 8) & 0xF;
            if (!sz || (k != 0 && k != 2 && k != 4 && k != 6 && k != 0xA)) { bad(c, pc0, op); return; }
            if (!ea(c, mode, reg, sz, &e)) { bad(c, pc0, op); return; }
            uint32_t v = rd_e(c, &e, sz);
            switch (k) {
            case 0x0: wr_e(c, &e, do_sub(c, v, 0, sz, (c->sr & XF) != 0, 1, 1), sz); break;   /* NEGX */
            case 0x2: c->sr = (uint16_t)((c->sr & ~(NF | VF | CF)) | ZF); wr_e(c, &e, 0, sz); break;   /* CLR */
            case 0x4: wr_e(c, &e, do_sub(c, v, 0, sz, 0, 0, 1), sz); break;  /* NEG */
            case 0x6: v = ~v; flags_logic(c, v, sz); wr_e(c, &e, v, sz); break;   /* NOT */
            default: flags_logic(c, v, sz); break;                          /* TST */
            }
            return;
        }
    }
    case 0x5: {
        if ((op & 0xC0) == 0xC0) {
            int cc = (op >> 8) & 15;
            if (mode == 1) {                                              /* DBcc */
                uint32_t base = c->pc; int16_t disp = (int16_t)fetch16(c);
                if (!cond(c, cc)) {
                    uint32_t lo = (c->d[reg] - 1) & 0xFFFF;
                    c->d[reg] = (c->d[reg] & 0xFFFF0000u) | lo;
                    if (lo != 0xFFFF) c->pc = base + (uint32_t)(int32_t)disp;
                }
                return;
            }
            if (!ea(c, mode, reg, 1, &e)) { bad(c, pc0, op); return; }    /* Scc */
            wr_e(c, &e, cond(c, cc) ? 0xFF : 0, 1); return;
        }
        int sz = size_bits[(op >> 6) & 3]; uint32_t q = rx ? (uint32_t)rx : 8;
        if (mode == 1) { if (op & 0x100) c->a[reg] -= q; else c->a[reg] += q; return; }   /* ADDQ/SUBQ to An: whole register, no flags */
        if (!ea(c, mode, reg, sz, &e)) { bad(c, pc0, op); return; }
        uint32_t d = rd_e(c, &e, sz);
        wr_e(c, &e, (op & 0x100) ? do_sub(c, q, d, sz, 0, 0, 1) : do_add(c, q, d, sz, 0, 0), sz);
        return;
    }
    case 0x6: {                                                          /* Bcc / BRA / BSR */
        uint32_t base = c->pc; int32_t disp = (int8_t)(op & 0xFF);
        if (disp == 0) disp = (int16_t)fetch16(c);
        int cc = (op >> 8) & 15;
        if (cc == 1) { push32(c, c->pc); c->pc = base + (uint32_t)disp; return; }
        if (cond(c, cc)) c->pc = base + (uint32_t)disp;
        return;
    }
    case 0x7: {                                                          /* MOVEQ */
        uint32_t v = (uint32_t)(int8_t)(op & 0xFF); c->d[rx] = v; flags_logic(c, v, 4); return;
    }
    case 0x8: case 0xC: {
        int is_and = (op >> 12) == 0xC;
        if ((op & 0x1C0) == 0xC0 || (op & 0x1C0) == 0x1C0) {               /* DIVU/DIVS, MULU/MULS */
            int sgn = (op & 0x100) != 0;
            if (!ea(c, mode, reg, 2, &e)) { bad(c, pc0, op); return; }
            uint32_t s = rd_e(c, &e, 2);
            if (is_and) {
                uint32_t r = sgn ? (uint32_t)((int32_t)(int16_t)c->d[rx] * (int32_t)(int16_t)s) : (c->d[rx] & 0xFFFF) * s;
                c->d[rx] = r; flags_logic(c, r, 4); c->cyc -= 54; return;
            }
            c->cyc -= 120;
            if (s == 0) { exception(c, 5); return; }
            if (sgn) {
                int32_t dv = (int32_t)c->d[rx], q, rr;
                if (dv == INT32_MIN && (int16_t)s == -1) { c->sr |= VF; c->sr &= ~CF; return; }
                q = dv / (int16_t)s; rr = dv % (int16_t)s;
                if (q > 32767 || q < -32768) { c->sr = (uint16_t)((c->sr | VF) & ~CF); return; }
                c->d[rx] = ((uint32_t)rr << 16) | ((uint32_t)q & 0xFFFF);
                flags_logic(c, (uint32_t)q, 2);
            } else {
                uint32_t dv = c->d[rx], q = dv / s, rr = dv % s;
                if (q > 0xFFFF) { c->sr = (uint16_t)((c->sr | VF) & ~CF); return; }
                c->d[rx] = (rr << 16) | q;
                flags_logic(c, q, 2);
            }
            return;
        }
        if ((op & 0x1F0) == 0x100) {                                      /* ABCD / SBCD */
            uint32_t s, d;
            if (op & 8) {
                c->a[reg] -= reg == 7 ? 2 : 1; s = rd(c, c->a[reg], 1);
                c->a[rx] -= rx == 7 ? 2 : 1; d = rd(c, c->a[rx], 1);
                wr(c, c->a[rx], is_and ? abcd(c, s, d) : sbcd(c, s, d), 1);
            } else {
                s = c->d[reg] & 0xFF; d = c->d[rx] & 0xFF;
                c->d[rx] = (c->d[rx] & ~0xFFu) | (is_and ? abcd(c, s, d) : sbcd(c, s, d));
            }
            return;
        }
        if (is_and && (op & 0x1F8) == 0x140) { uint32_t t = c->d[rx]; c->d[rx] = c->d[reg]; c->d[reg] = t; return; }   /* EXG */
        if (is_and && (op & 0x1F8) == 0x148) { uint32_t t = c->a[rx]; c->a[rx] = c->a[reg]; c->a[reg] = t; return; }
        if (is_and && (op & 0x1F8) == 0x188) { uint32_t t = c->d[rx]; c->d[rx] = c->a[reg]; c->a[reg] = t; return; }
        int sz = size_bits[(op >> 6) & 3];
        if (!ea(c, mode, reg, sz, &e)) { bad(c, pc0, op); return; }
        if (op & 0x100) { uint32_t r = is_and ? (rd_e(c, &e, sz) & c->d[rx]) : (rd_e(c, &e, sz) | c->d[rx]); flags_logic(c, r, sz); wr_e(c, &e, r, sz); }
        else { uint32_t r = is_and ? (rd_e(c, &e, sz) & c->d[rx]) : (rd_e(c, &e, sz) | c->d[rx]); flags_logic(c, r, sz); e2.k = 0; e2.a = (uint32_t)rx; wr_e(c, &e2, r, sz); }
        return;
    }
    case 0x9: case 0xD: {                                                /* SUB / ADD / SUBA / ADDA / SUBX / ADDX */
        int add = (op >> 12) == 0xD, om = (op >> 6) & 7;
        if (om == 3 || om == 7) {
            int sz = om == 3 ? 2 : 4;
            if (!ea(c, mode, reg, sz, &e)) { bad(c, pc0, op); return; }
            uint32_t s = rd_e(c, &e, sz); if (sz == 2) s = (uint32_t)(int16_t)s;
            c->a[rx] = add ? c->a[rx] + s : c->a[rx] - s; return;
        }
        int sz = size_bits[om & 3];
        if ((om & 4) && mode <= 1) {                                      /* ADDX / SUBX */
            int x = (c->sr & XF) != 0;
            if (mode == 1) {
                uint32_t st = sz == 1 && reg == 7 ? 2 : (uint32_t)sz, dt = sz == 1 && rx == 7 ? 2 : (uint32_t)sz;
                c->a[reg] -= st; uint32_t s = rd(c, c->a[reg], sz);
                c->a[rx] -= dt; uint32_t d = rd(c, c->a[rx], sz);
                wr(c, c->a[rx], add ? do_add(c, s, d, sz, x, 1) : do_sub(c, s, d, sz, x, 1, 1), sz);
            } else {
                uint32_t r = add ? do_add(c, c->d[reg], c->d[rx], sz, x, 1) : do_sub(c, c->d[reg], c->d[rx], sz, x, 1, 1);
                e2.k = 0; e2.a = (uint32_t)rx; wr_e(c, &e2, r, sz);
            }
            return;
        }
        if (!ea(c, mode, reg, sz, &e)) { bad(c, pc0, op); return; }
        if (om & 4) { uint32_t d = rd_e(c, &e, sz); wr_e(c, &e, add ? do_add(c, c->d[rx], d, sz, 0, 0) : do_sub(c, c->d[rx], d, sz, 0, 0, 1), sz); }
        else { uint32_t s = rd_e(c, &e, sz); uint32_t r = add ? do_add(c, s, c->d[rx], sz, 0, 0) : do_sub(c, s, c->d[rx], sz, 0, 0, 1); e2.k = 0; e2.a = (uint32_t)rx; wr_e(c, &e2, r, sz); }
        return;
    }
    case 0xB: {                                                          /* CMP / CMPA / CMPM / EOR */
        int om = (op >> 6) & 7;
        if (om == 3 || om == 7) {
            int sz = om == 3 ? 2 : 4;
            if (!ea(c, mode, reg, sz, &e)) { bad(c, pc0, op); return; }
            uint32_t s = rd_e(c, &e, sz); if (sz == 2) s = (uint32_t)(int16_t)s;
            do_sub(c, s, c->a[rx], 4, 0, 0, 0); return;
        }
        int sz = size_bits[om & 3];
        if (om & 4) {
            if (mode == 1) {                                              /* CMPM (Ay)+,(Ax)+ */
                uint32_t st = sz == 1 && reg == 7 ? 2 : (uint32_t)sz, dt = sz == 1 && rx == 7 ? 2 : (uint32_t)sz;
                uint32_t s = rd(c, c->a[reg], sz); c->a[reg] += st;
                uint32_t d = rd(c, c->a[rx], sz); c->a[rx] += dt;
                do_sub(c, s, d, sz, 0, 0, 0); return;
            }
            if (!ea(c, mode, reg, sz, &e)) { bad(c, pc0, op); return; }   /* EOR Dn,<ea> */
            uint32_t r = rd_e(c, &e, sz) ^ c->d[rx]; flags_logic(c, r, sz); wr_e(c, &e, r, sz); return;
        }
        if (!ea(c, mode, reg, sz, &e)) { bad(c, pc0, op); return; }
        do_sub(c, rd_e(c, &e, sz), c->d[rx], sz, 0, 0, 0); return;
    }
    case 0xE: {                                                          /* shifts and rotates */
        if ((op & 0xC0) == 0xC0) {
            if (!ea(c, mode, reg, 2, &e)) { bad(c, pc0, op); return; }
            wr_e(c, &e, shift(c, (op >> 9) & 3, (op >> 8) & 1, 2, rd_e(c, &e, 2), 1), 2); return;
        }
        int sz = size_bits[(op >> 6) & 3];
        int cnt = (op & 0x20) ? (int)(c->d[rx] & 63) : (rx ? rx : 8);
        uint32_t r = shift(c, (op >> 3) & 3, (op >> 8) & 1, sz, c->d[reg], cnt);
        e.k = 0; e.a = (uint32_t)reg; wr_e(c, &e, r, sz);
        return;
    }
    case 0xA: c->pc = pc0; exception(c, 10); return;
    case 0xF: c->pc = pc0; exception(c, 11); return;
    }
}

void ds_m68k_reset(ds_m68k *c) {
    memset(c->d, 0, sizeof c->d); memset(c->a, 0, sizeof c->a);
    c->sr = 0x2700; c->usp = 0; c->stopped = 0; c->error = 0; c->ipl = 0;
    c->a[7] = c->ssp = rd(c, 0, 4);
    c->pc = rd(c, 4, 4);
    c->cyc = 0;
}

int ds_m68k_run(ds_m68k *c, int n) {
    c->cyc += n;
    int64_t start = c->cyc;
    while (c->cyc > 0 && !c->error) {
        int mask = (c->sr >> 8) & 7;
        if (c->ipl && (c->ipl > mask || c->ipl == 7)) {                    /* autovectored interrupt */
            c->stopped = 0;
            exception(c, 24 + c->ipl);
            c->sr = (uint16_t)((c->sr & ~0x0700u) | ((uint32_t)c->ipl << 8));
            continue;
        }
        if (c->stopped) { c->cyc = 0; break; }
        if (c->prof) c->prof[(c->pc >> 4) & 0x7FFF]++;
        step(c);
    }
    int used = (int)(start - c->cyc);
    c->cycles_total += (uint64_t)used;
    return used;
}
