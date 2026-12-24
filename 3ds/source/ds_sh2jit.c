/* SH-2 -> ARM recompiler (see ds_sh2jit.h). Original code, written from the public SH-2 and ARM instruction set manuals.
 *
 * Generated code (ARM mode, ARMv6K: the 3DS's ARM11):
 *   r4 = the ds_sh2, r5 = high work RAM, r6 = the code map (one byte per 256 bytes of work RAM: 1 = code was translated there),
 *   r7 = a branch target kept across a delay slot, r8 = the instructions this run of blocks may still use, r9 = the block
 *   table, r0-r3 / r12 = scratch. The SH-2's registers stay in the ds_sh2 (loaded and
 *   stored around each instruction), so every exit leaves the CPU state exactly as the interpreter would.
 *   A block counts the SH-2 instructions it ran off r8 (like the interpreter: a branch and its delay slot are one). At its end
 *   it goes straight on into the next block (already translated) when the C loop would do nothing else first: budget left,
 *   no interrupt to take, no wait seen, no native movie loop armed, the target's first line in the cache model.
 * Memory: work RAM-H accesses are done inline (big-endian, with REV); anything else calls the interpreter's memory functions.
 * A store to a 256-byte page that holds translated code drops the translations there (and in the page before it). */
#include "ds_sh2jit.h"
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <stdio.h>

#if defined(__3DS__) && defined(__arm__)
#include <3ds.h>
#include <malloc.h>
#define JIT_OK 1
#else
#define JIT_OK 0
#endif

enum { F_RD8, F_RD16, F_RD32, F_WR8, F_WR16, F_WR32, F_EXEC, F_LOOP, F_CALL, F_INVAL };
#define CODE_MB_MAX 16u                       /* generated code: 16 MB when there is room, else 8 */
#define MAX_OPS 48

struct ds_jit {
    uint32_t *code, *wp, *end, *first; uint32_t words;
    uint32_t *s_chain, *s_const, *s_call, *s_loop, *s_ld[5], *s_st[3];   /* shared pieces of generated code (make_stubs) */
    int reclaimed;                            /* the code memory has been cleared at least once */
    void **tab;                               /* one entry per halfword of work RAM-H: the block starting there */
    uint8_t *len;                             /* per halfword: the block's last byte (code or literal) minus its start */
    uint8_t *ck;                              /* per halfword: 1 = a call there was checked and has no native stand-in */
    uint8_t codemap[0x10000];                 /* one byte per 16 bytes of work RAM-H: some block was made from there */
    int full;                                 /* code memory full and not reusable: the interpreter from then on */
    int depth, want_clear;                    /* generated code running now (nested calls); a clear of the code memory waiting for depth 0 */
    int (*enter)(ds_sh2 *c, void *block);
    void (*log)(void *, const char *); void *ctx;
    uint32_t blocks, flushes, invals, reused;
    /* kept translations: every block made, with the SH-2 code it was made from, so a program the game loads again (MAZE,
     * EVENT, ...) gets its old translation back when its code reads the same, instead of being translated again */
    uint8_t *keep; uint32_t keep_used, keep_size; uint32_t keep_head[4096];   /* pool; per (start >> 1) & 4095: first entry + 1 */
#if JIT_OK
    Handle proc; int backdoor;
#endif
};

static void jlog(ds_jit *j, const char *m) { if (j->log) j->log(j->ctx, m); }

/* ---------------- the ARM encoder ---------------- */
typedef struct { uint32_t *p; ds_sh2 *c; uint32_t start, *hi; ds_jit *j; uint32_t have[4]; } em;   /* c / hi: set while compiling a block (literals are read then) */
/* have[k]: the field of the ds_sh2 (its offset + 1) whose value r0-r3 hold right now, 0 = none: a load of it is left out. Every
 * write to the register, every call and every place code can jump to forgets it. */
static inline void forget(em *e, unsigned rd) { if (rd < 4) e->have[rd] = 0; }
static inline void forget_all(em *e) { e->have[0] = e->have[1] = e->have[2] = e->have[3] = 0; }
static inline void W(em *e, uint32_t w) { *e->p++ = w; }
enum { EQ = 0, NE, CS, CC, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE, AL };
enum { AND = 0, EOR, SUB, RSB, ADD, ADC, SBC, RSC, TST, TEQ, CMP, CMN, ORR, MOV, BIC, MVN };
enum { LSL = 0, LSR, ASR, ROR };
#define RC 4   /* the ds_sh2 */
#define RH 5   /* work RAM-H */
#define RM 6   /* code map */
#define RT 7   /* branch target */
#define R12 12

static void dp(em *e, unsigned cc, unsigned op, unsigned s, unsigned rd, unsigned rn, unsigned rm, unsigned sht, unsigned sha) {
    if (op < TST || op > CMN) forget(e, rd);
    W(e, cc << 28 | op << 21 | s << 20 | rn << 16 | rd << 12 | (sha & 31) << 7 | sht << 5 | rm);
}
static int imm_enc(uint32_t v) {                                    /* ARM "rotated 8-bit" immediate, or -1 */
    for (int r = 0; r < 16; r++) { uint32_t x = r ? (v << (2 * r)) | (v >> (32 - 2 * r)) : v; if (x < 256) return r << 8 | (int)x; }
    return -1;
}
static void dpi(em *e, unsigned cc, unsigned op, unsigned s, unsigned rd, unsigned rn, int enc) {
    if (op < TST || op > CMN) forget(e, rd);
    W(e, cc << 28 | 1u << 25 | op << 21 | s << 20 | rn << 16 | rd << 12 | (uint32_t)enc);
}
static void movr(em *e, unsigned rd, unsigned rm) { dp(e, AL, MOV, 0, rd, 0, rm, LSL, 0); }
static void movc(em *e, unsigned rd, uint32_t v) {
    int k = imm_enc(v);
    if (k >= 0) { dpi(e, AL, MOV, 0, rd, 0, k); return; }
    k = imm_enc(~v);
    if (k >= 0) { dpi(e, AL, MVN, 0, rd, 0, k); return; }
    int first = 1;
    for (int sh = 0; sh < 32; sh += 8) {
        uint32_t b = v & (0xFFu << sh);
        if (!b) continue;
        if (first) dpi(e, AL, MOV, 0, rd, 0, imm_enc(b)); else dpi(e, AL, ORR, 0, rd, rd, imm_enc(b));
        first = 0;
    }
}
static void addi(em *e, unsigned rd, unsigned rn, int32_t v) {        /* rd = rn + v */
    if (v == 0) { if (rd != rn) movr(e, rd, rn); return; }
    int k = imm_enc((uint32_t)v);
    if (k >= 0) { dpi(e, AL, ADD, 0, rd, rn, k); return; }
    k = imm_enc((uint32_t)-v);
    if (k >= 0) { dpi(e, AL, SUB, 0, rd, rn, k); return; }
    movc(e, R12, (uint32_t)v); dp(e, AL, ADD, 0, rd, rn, R12, LSL, 0);
}
static void ldri(em *e, unsigned rd, unsigned rn, uint32_t off) {
    if (rn == 4 && rd < 4) {   /* a field of the ds_sh2: already in a register? */
        if (e->have[rd] == off + 1) return;
        for (unsigned k = 0; k < 4; k++) if (e->have[k] == off + 1) { W(e, 0xE1A00000u | rd << 12 | k); e->have[rd] = off + 1; return; }
        e->have[rd] = off + 1;
    } else forget(e, rd);
    W(e, 0xE5900000u | rn << 16 | rd << 12 | off);
}
static void stri(em *e, unsigned rd, unsigned rn, uint32_t off) {
    W(e, 0xE5800000u | rn << 16 | rd << 12 | off);
    if (rn == 4) { for (unsigned k = 0; k < 4; k++) if (e->have[k] == off + 1) e->have[k] = 0; if (rd < 4) e->have[rd] = off + 1; }
}
static void ldrr(em *e, unsigned rd, unsigned rn, unsigned rm) { forget(e, rd); W(e, 0xE7900000u | rn << 16 | rd << 12 | rm); }
static void strr(em *e, unsigned rd, unsigned rn, unsigned rm) { W(e, 0xE7800000u | rn << 16 | rd << 12 | rm); }
static void ldrbr(em *e, unsigned rd, unsigned rn, unsigned rm) { forget(e, rd); W(e, 0xE7D00000u | rn << 16 | rd << 12 | rm); }
static void strbr(em *e, unsigned rd, unsigned rn, unsigned rm) { W(e, 0xE7C00000u | rn << 16 | rd << 12 | rm); }
static void ldrhr(em *e, unsigned rd, unsigned rn, unsigned rm) { forget(e, rd); W(e, 0xE19000B0u | rn << 16 | rd << 12 | rm); }
static void strhr(em *e, unsigned rd, unsigned rn, unsigned rm) { W(e, 0xE18000B0u | rn << 16 | rd << 12 | rm); }
static void ldrb_lsr4(em *e, unsigned rd, unsigned rn, unsigned rm) { forget(e, rd); W(e, 0xE7D00000u | rn << 16 | rd << 12 | 4u << 7 | 1u << 5 | rm); }
#define X_REV   0xE6BF0F30u
#define X_REV16 0xE6BF0FB0u
#define X_REVSH 0xE6FF0FB0u
#define X_SXTB  0xE6AF0070u
#define X_SXTH  0xE6BF0070u
#define X_UXTB  0xE6EF0070u
#define X_UXTH  0xE6FF0070u
static void xt(em *e, uint32_t base, unsigned rd, unsigned rm) { forget(e, rd); W(e, base | rd << 12 | rm); }
static void mul(em *e, unsigned rd, unsigned rm, unsigned rs) { forget(e, rd); W(e, 0xE0000090u | rd << 16 | rs << 8 | rm); }
static void umull(em *e, unsigned lo, unsigned hi, unsigned rm, unsigned rs) { forget(e, lo); forget(e, hi); W(e, 0xE0800090u | hi << 16 | lo << 12 | rs << 8 | rm); }
static void smull(em *e, unsigned lo, unsigned hi, unsigned rm, unsigned rs) { forget(e, lo); forget(e, hi); W(e, 0xE0C00090u | hi << 16 | lo << 12 | rs << 8 | rm); }
static void blx(em *e, unsigned rm) { forget_all(e); W(e, 0xE12FFF30u | rm); }
static uint32_t *bfwd(em *e, unsigned cc) { uint32_t *at = e->p; W(e, cc << 28 | 0x0A000000u); return at; }
static void patch(uint32_t *at, uint32_t *to) { int32_t off = (int32_t)(to - at) - 2; *at = (*at & 0xFF000000u) | ((uint32_t)off & 0xFFFFFFu); }
static void lab(em *e, uint32_t *at) { patch(at, e->p); forget_all(e); }   /* a jump lands here */
static void bto(em *e, uint32_t *to) { uint32_t *at = bfwd(e, AL); patch(at, to); }
static void blto(em *e, unsigned cc, uint32_t *to) { uint32_t *at = e->p; W(e, cc << 28 | 0x0B000000u); patch(at, to); forget_all(e); }
#define POP_RET 0xE8BD8008u                   /* pop {r3, pc} */

/* ---------------- pieces of generated code ---------------- */
#define OR_(n) ((uint32_t)offsetof(ds_sh2, r) + 4u * (uint32_t)(n))
#define O_PC   ((uint32_t)offsetof(ds_sh2, pc))
#define O_PR   ((uint32_t)offsetof(ds_sh2, pr))
#define O_SR   ((uint32_t)offsetof(ds_sh2, sr))
#define O_GBR  ((uint32_t)offsetof(ds_sh2, gbr))
#define O_VBR  ((uint32_t)offsetof(ds_sh2, vbr))
#define O_MACH ((uint32_t)offsetof(ds_sh2, mach))
#define O_MACL ((uint32_t)offsetof(ds_sh2, macl))
#define O_WROTE ((uint32_t)offsetof(ds_sh2, wrote))
#define O_FN(k) ((uint32_t)offsetof(ds_sh2, jfn) + 4u * (uint32_t)(k))
#define O_IRQ  ((uint32_t)offsetof(ds_sh2, irq_level))
#define O_IDLE ((uint32_t)offsetof(ds_sh2, idle_hint))
#define O_NATL ((uint32_t)offsetof(ds_sh2, nat_len))
#define O_RAN  ((uint32_t)offsetof(ds_sh2, ran))
#define O_XTRA ((uint32_t)offsetof(ds_sh2, extra))
#define O_JBUD ((uint32_t)offsetof(ds_sh2, jbudget))
#define O_JTAB ((uint32_t)offsetof(ds_sh2, jtab))
#define O_JCK  ((uint32_t)offsetof(ds_sh2, jck))
#define O_EXC  ((uint32_t)offsetof(ds_sh2, exc_depth))
#define O_LPC  ((uint32_t)offsetof(ds_sh2, loop_pc))
#define O_LN   ((uint32_t)offsetof(ds_sh2, loop_n))
#define O_LDR  ((uint32_t)offsetof(ds_sh2, loop_dr))
#define O_LDV  ((uint32_t)offsetof(ds_sh2, loop_dv))
#define O_LWR  ((uint32_t)offsetof(ds_sh2, lwram))
_Static_assert(offsetof(ds_sh2, jck) < 4096 && offsetof(ds_sh2, exc_depth) < 4096 && offsetof(ds_sh2, lwram) < 4096, "generated code reaches the CPU state with 12-bit offsets");
static void LDR_(em *e, unsigned a, int n) { ldri(e, a, RC, OR_(n)); }
static void STR_(em *e, unsigned a, int n) { stri(e, a, RC, OR_(n)); }
static void callf(em *e, int k) { ldri(e, R12, RC, O_FN(k)); blx(e, R12); }
/* T from the ARM flags: r2 must hold SR (loaded before the flag-setting instruction) */
static void setT(em *e, unsigned cond) { dpi(e, AL, BIC, 0, 2, 2, 1); dpi(e, cond, ORR, 0, 2, 2, 1); stri(e, 2, RC, O_SR); }

/* load: address in r0 -> value in r0 (size 1/2/4, sign-extended when sx). Work RAM-H in line; anything else in a shared piece */
static int ld_kind(int size, int sx) { return size == 4 ? 0 : size == 2 ? (sx ? 1 : 2) : (sx ? 3 : 4); }
static void ld(em *e, int size, int sx) {
    dpi(e, AL, AND, 0, 1, 0, imm_enc(0xCE000000u));
    dpi(e, AL, CMP, 1, 0, 1, imm_enc(0x06000000u));
    dp(e, EQ, MOV, 0, 1, 0, 0, LSL, 12); dp(e, EQ, MOV, 0, 1, 0, 1, LSR, 12);
    if (size != 1) dpi(e, EQ, BIC, 0, 1, 1, size - 1);
    if (size == 4) { W(e, 0x07900001u | RH << 16); W(e, 0x06BF0F30u); }                                  /* ldreq r0, [r5, r1]; reveq r0, r0 */
    else if (size == 2) { W(e, 0x019000B1u | RH << 16); W(e, sx ? 0x06FF0FB0u : 0x06BF0FB0u); }          /* ldrheq; revsheq / rev16eq */
    else { W(e, 0x07D00001u | RH << 16); if (sx) W(e, 0x06AF0070u); }                                    /* ldrbeq; sxtbeq */
    blto(e, NE, e->j->s_ld[ld_kind(size, sx)]);
}
#define BX_LR 0xE12FFF1Eu
static void ld_stub(em *e, int size, int sx) {
    /* work RAM-L (0x00200000, 1 MB, either cache area): straight from memory too (no code runs from there in the recompiler) */
    dpi(e, AL, BIC, 0, 1, 0, imm_enc(0x30000000u)); dp(e, AL, MOV, 0, 1, 0, 1, LSR, 20); dpi(e, AL, CMP, 1, 0, 1, imm_enc(2u));
    uint32_t *slow = bfwd(e, NE);
    dp(e, AL, MOV, 0, 1, 0, 0, LSL, 12); dp(e, AL, MOV, 0, 1, 0, 1, LSR, 12); ldri(e, 3, RC, O_LWR);
    if (size == 4) { dpi(e, AL, BIC, 0, 1, 1, 3); ldrr(e, 0, 3, 1); xt(e, X_REV, 0, 0); }
    else if (size == 2) { dpi(e, AL, BIC, 0, 1, 1, 1); ldrhr(e, 0, 3, 1); xt(e, sx ? X_REVSH : X_REV16, 0, 0); }
    else { ldrbr(e, 0, 3, 1); if (sx) xt(e, X_SXTB, 0, 0); }
    W(e, BX_LR);
    lab(e, slow);
    W(e, 0xE92D4008u);                                                   /* push {r3, lr} */
    movr(e, 1, 0); movr(e, 0, RC); callf(e, size == 4 ? F_RD32 : size == 2 ? F_RD16 : F_RD8);
    if (sx && size == 2) xt(e, X_SXTH, 0, 0);
    if (sx && size == 1) xt(e, X_SXTB, 0, 0);
    W(e, POP_RET);
}
/* store: address in r0, value in r2. In line: work RAM-H, in a line no code was made from */
static void st(em *e, int size) {
    dpi(e, AL, AND, 0, 1, 0, imm_enc(0xCE000000u));
    dpi(e, AL, CMP, 1, 0, 1, imm_enc(0x06000000u));
    dp(e, EQ, MOV, 0, 1, 0, 0, LSL, 12); dp(e, EQ, MOV, 0, 1, 0, 1, LSR, 12);
    W(e, 0x07D03221u | RM << 16);                                        /* ldrbeq r3, [r6, r1, lsr #4] */
    dpi(e, EQ, CMP, 1, 0, 3, 0);
    if (size != 1) dpi(e, EQ, BIC, 0, 1, 1, size - 1);
    if (size == 4) { W(e, 0x06BF3F32u); W(e, 0x07803001u | RH << 16); }       /* reveq r3, r2; streq r3, [r5, r1] */
    else if (size == 2) { W(e, 0x06BF3FB2u); W(e, 0x018030B1u | RH << 16); }  /* rev16eq r3, r2; strheq */
    else W(e, 0x07C02001u | RH << 16);                                       /* strbeq r2, [r5, r1] */
    dpi(e, EQ, MOV, 0, 3, 0, 1); W(e, 0x05803000u | RC << 16 | O_WROTE);
    blto(e, NE, e->j->s_st[size == 4 ? 2 : size - 1]);
}
static void st_stub(em *e, int size) {
    dpi(e, AL, BIC, 0, 1, 0, imm_enc(0x30000000u)); dp(e, AL, MOV, 0, 1, 0, 1, LSR, 20); dpi(e, AL, CMP, 1, 0, 1, imm_enc(2u));
    uint32_t *slow = bfwd(e, NE);                                        /* work RAM-L: straight into memory */
    dp(e, AL, MOV, 0, 1, 0, 0, LSL, 12); dp(e, AL, MOV, 0, 1, 0, 1, LSR, 12); ldri(e, 12, RC, O_LWR);
    if (size == 4) { dpi(e, AL, BIC, 0, 1, 1, 3); xt(e, X_REV, 3, 2); strr(e, 3, 12, 1); }
    else if (size == 2) { dpi(e, AL, BIC, 0, 1, 1, 1); xt(e, X_REV16, 3, 2); strhr(e, 3, 12, 1); }
    else strbr(e, 2, 12, 1);
    dpi(e, AL, MOV, 0, 3, 0, 1); stri(e, 3, RC, O_WROTE);
    W(e, BX_LR);
    lab(e, slow);
    W(e, 0xE92D4008u);
    movr(e, 1, 0); movr(e, 0, RC); callf(e, size == 4 ? F_WR32 : size == 2 ? F_WR16 : F_WR8);
    W(e, POP_RET);
}
static void ret(em *e, int cnt) { dpi(e, AL, SUB, 0, 8, 8, imm_enc((uint32_t)cnt)); W(e, POP_RET); }
/* the block's end, its next pc in r0 and already in c->pc (tg: known when compiled, else ~0): on into that block when allowed */
static void chain(em *e, int cnt, uint32_t tg) {
    int dyn = tg == ~0u;
    dpi(e, AL, SUB, 1, 8, 8, imm_enc((uint32_t)cnt));
    if (e->c && e->c->prof) { W(e, POP_RET); return; }                    /* the profile counts blocks in the C loop */
    if (!dyn && (tg & 0xFFF00001u) != 0x06000000u) { W(e, POP_RET); return; }
    W(e, (POP_RET & 0x0FFFFFFFu) | (uint32_t)LE << 28);                  /* budget used up */
    ldri(e, 1, RC, O_IDLE); ldri(e, 2, RC, O_NATL); dp(e, AL, ORR, 1, 1, 1, 2, LSL, 0);
    W(e, (POP_RET & 0x0FFFFFFFu) | (uint32_t)NE << 28);                  /* a wait seen / a native loop armed */
    ldri(e, 1, RC, O_IRQ); ldri(e, 2, RC, O_SR); dpi(e, AL, AND, 0, 2, 2, imm_enc(0xF0)); dp(e, AL, CMP, 1, 0, 1, 2, LSR, 4);
    W(e, (POP_RET & 0x0FFFFFFFu) | (uint32_t)GT << 28);                  /* an interrupt to take */
    if (dyn) {
        dp(e, AL, MOV, 0, 1, 0, 0, LSR, 20); dpi(e, AL, CMP, 1, 0, 1, imm_enc(0x60));
        W(e, (POP_RET & 0x0FFFFFFFu) | (uint32_t)NE << 28);
        dpi(e, AL, TST, 1, 0, 0, 1);
        W(e, (POP_RET & 0x0FFFFFFFu) | (uint32_t)NE << 28);
        dp(e, AL, MOV, 0, 1, 0, 0, LSL, 12); dp(e, AL, MOV, 0, 1, 0, 1, LSR, 13);
    } else movc(e, 1, (tg & 0xFFFFFu) >> 1);
    forget(e, 2); W(e, 0xE7900100u | 9u << 16 | 2u << 12 | 1u);              /* ldr r2, [r9, r1, lsl #2]: the block there */
    dpi(e, AL, CMP, 1, 0, 2, 0);
    W(e, (POP_RET & 0x0FFFFFFFu) | (uint32_t)EQ << 28);
    if (e->c && e->c->ran) {                                              /* its first line must be in the cache model already */
        ldri(e, 3, RC, O_RAN);
        if (dyn) { dp(e, AL, MOV, 0, 1, 0, 0, LSL, 12); dp(e, AL, MOV, 0, 1, 0, 1, LSR, 16); } else movc(e, 1, (tg & 0xFFFFFu) >> 4);
        ldrbr(e, 1, 3, 1); dpi(e, AL, CMP, 1, 0, 1, 0);
        W(e, (POP_RET & 0x0FFFFFFFu) | (uint32_t)EQ << 28);
    }
    dpi(e, AL, ADD, 0, 15, 2, 4);                                         /* into it, past its push */
}
#define PLAIN(e) (e->c && !e->c->prof && !e->c->ran)     /* the normal way: the shared pieces (they know no profile and no cache model) */
static void cond_ret(em *e, unsigned cc) { W(e, (POP_RET & 0x0FFFFFFFu) | (uint32_t)cc << 28); }
static void make_stubs(ds_jit *j, em *e) {
    static const int lsz[5] = { 4, 2, 2, 1, 1 }, lsx[5] = { 0, 1, 0, 1, 0 };
    for (int k = 0; k < 5; k++) { j->s_ld[k] = e->p; forget_all(e); ld_stub(e, lsz[k], lsx[k]); }
    for (int k = 0; k < 3; k++) { j->s_st[k] = e->p; forget_all(e); st_stub(e, 1 << k); }
    /* the end of a block: r0 = the next pc, the flags from taking the count off r8. Then on into that block when allowed (as chain) */
    for (int k = 0; k < 2; k++) {
        if (k) j->s_const = e->p; else j->s_chain = e->p;
        forget_all(e);
        stri(e, 0, RC, O_PC);
        cond_ret(e, LE);                                                  /* budget used up */
        ldri(e, 1, RC, O_IDLE); ldri(e, 2, RC, O_NATL); dp(e, AL, ORR, 1, 1, 1, 2, LSL, 0); cond_ret(e, NE);   /* a wait seen / a native loop armed */
        ldri(e, 1, RC, O_IRQ); ldri(e, 2, RC, O_SR); dpi(e, AL, AND, 0, 2, 2, imm_enc(0xF0)); dp(e, AL, CMP, 1, 0, 1, 2, LSR, 4); cond_ret(e, GT);   /* an interrupt to take */
        if (!k) { dp(e, AL, MOV, 0, 1, 0, 0, LSR, 20); dpi(e, AL, CMP, 1, 0, 1, imm_enc(0x60)); cond_ret(e, NE); dpi(e, AL, TST, 1, 0, 0, 1); cond_ret(e, NE); }
        dp(e, AL, MOV, 0, 1, 0, 0, LSL, 12); dp(e, AL, MOV, 0, 1, 0, 1, LSR, 13);
        forget(e, 2); W(e, 0xE7900100u | 9u << 16 | 2u << 12 | 1u);           /* ldr r2, [r9, r1, lsl #2]: the block there */
        dpi(e, AL, CMP, 1, 0, 2, 0); cond_ret(e, EQ);
        dpi(e, AL, ADD, 0, 15, 2, 4);                                     /* into it, past its push */
    }
    /* a call's end (as exit_call): r0 = the routine, the count already off r8 */
    j->s_call = e->p; forget_all(e);
    { uint32_t *sl[3];
      stri(e, 0, RC, O_PC);
      dp(e, AL, MOV, 0, 1, 0, 0, LSR, 20); dpi(e, AL, CMP, 1, 0, 1, imm_enc(0x60)); sl[0] = bfwd(e, NE);
      dpi(e, AL, TST, 1, 0, 0, 1); sl[1] = bfwd(e, NE);
      ldri(e, 3, RC, O_JCK); dp(e, AL, MOV, 0, 1, 0, 0, LSL, 12); dp(e, AL, MOV, 0, 1, 0, 1, LSR, 13); ldrbr(e, 1, 3, 1);
      dpi(e, AL, CMP, 1, 0, 1, 1); sl[2] = bfwd(e, NE);
      ldri(e, 1, RC, O_EXC); dpi(e, AL, CMP, 1, 0, 1, 0); dpi(e, EQ, MOV, 0, 2, 0, 0); W(e, 0x05800000u | RC << 16 | 2u << 12 | O_NATL);
      dpi(e, AL, CMP, 1, 0, 8, 0); bto(e, j->s_chain);
      for (int k = 0; k < 3; k++) lab(e, sl[k]);
      movr(e, 0, RC); callf(e, F_CALL);
      ldri(e, 1, RC, O_XTRA); dp(e, AL, SUB, 0, 8, 8, 1, LSL, 0); dpi(e, AL, MOV, 0, 1, 0, 0); stri(e, 1, RC, O_XTRA);
      ldri(e, 0, RC, O_PC); dpi(e, AL, CMP, 1, 0, 8, 0); bto(e, j->s_chain); }
    /* a short backward branch taken (as taken_exit): r0 = the target, r2 = the branch, the count already off r8 */
    j->s_loop = e->p; forget_all(e);
    { ldri(e, 1, RC, O_WROTE); dpi(e, AL, CMP, 1, 0, 1, 0);
      uint32_t *slow = bfwd(e, EQ);
      stri(e, 0, RC, O_LPC); dpi(e, AL, MOV, 0, 1, 0, 0); stri(e, 1, RC, O_LN); stri(e, 1, RC, O_LDV); stri(e, 1, RC, O_WROTE);
      dpi(e, AL, MVN, 0, 1, 0, 1); stri(e, 1, RC, O_LDR);
      dpi(e, AL, CMP, 1, 0, 8, 0); bto(e, j->s_const);
      lab(e, slow);
      movr(e, RT, 0); movr(e, 1, 0); movr(e, 0, RC); callf(e, F_LOOP);
      movr(e, 0, RT); dpi(e, AL, CMP, 1, 0, 8, 0); bto(e, j->s_const); }
}
static void exit_const(em *e, uint32_t pc, int cnt) {
    if (PLAIN(e) && (pc & 0xFFF00001u) == 0x06000000u) { movc(e, 0, pc); dpi(e, AL, SUB, 1, 8, 8, imm_enc((uint32_t)cnt)); bto(e, e->j->s_const); return; }
    movc(e, 0, pc); stri(e, 0, RC, O_PC); chain(e, cnt, pc); }
static void exit_rt(em *e, int cnt) {
    if (PLAIN(e)) { movr(e, 0, RT); dpi(e, AL, SUB, 1, 8, 8, imm_enc((uint32_t)cnt)); bto(e, e->j->s_chain); return; }
    stri(e, RT, RC, O_PC); movr(e, 0, RT); chain(e, cnt, ~0u); }
/* after a call's stand-in check (it may have run the routine natively: pc and the extra count changed) */
static void exit_call(em *e, int cnt) {
    if (PLAIN(e)) { ldri(e, 0, RC, O_PC); dpi(e, AL, SUB, 0, 8, 8, imm_enc((uint32_t)cnt)); bto(e, e->j->s_call); return; }
    /* a target already known to have no stand-in: only what the check would do then (a top-level call forgets the armed
     * movie loops), in line */
    uint32_t *sl[4];
    ldri(e, 0, RC, O_PC);
    dp(e, AL, MOV, 0, 1, 0, 0, LSR, 20); dpi(e, AL, CMP, 1, 0, 1, imm_enc(0x60)); sl[0] = bfwd(e, NE);
    dpi(e, AL, TST, 1, 0, 0, 1); sl[1] = bfwd(e, NE);
    ldri(e, 3, RC, O_JCK); dp(e, AL, MOV, 0, 1, 0, 0, LSL, 12); dp(e, AL, MOV, 0, 1, 0, 1, LSR, 13); ldrbr(e, 1, 3, 1);
    dpi(e, AL, CMP, 1, 0, 1, 1); sl[2] = bfwd(e, NE);
    ldri(e, 1, RC, O_EXC); dpi(e, AL, CMP, 1, 0, 1, 0); dpi(e, AL, MOV, 0, 2, 0, 0); W(e, 0x05800000u | RC << 16 | 2u << 12 | O_NATL); forget_all(e);   /* streq r2, nat_len */
    chain(e, cnt, ~0u);
    lab(e, sl[0]); lab(e, sl[1]); lab(e, sl[2]);
    movr(e, 0, RC); callf(e, F_CALL);
    ldri(e, 1, RC, O_XTRA); dp(e, AL, SUB, 0, 8, 8, 1, LSL, 0); dpi(e, AL, MOV, 0, 1, 0, 0); stri(e, 1, RC, O_XTRA);
    ldri(e, 0, RC, O_PC); chain(e, cnt, ~0u);
}
/* one instruction through the interpreter; check: leave the block (with its pc) when it changed the flow */
static void fallback(em *e, uint32_t op, uint32_t pc, int cnt, int check) {
    movr(e, 0, RC); movc(e, 1, op); movc(e, 2, pc); callf(e, F_EXEC);
    if (check) { dpi(e, AL, CMP, 1, 0, 0, 0); dpi(e, EQ, SUB, 0, 8, 8, imm_enc((uint32_t)cnt)); W(e, (POP_RET & 0x0FFFFFFFu) | (uint32_t)EQ << 28); }
}
static void taken_exit(em *e, uint32_t tg, uint32_t pc, int cnt) {
    if (tg <= pc && pc - tg <= 24) {                                      /* the interpreter's wait-loop check */
        if (PLAIN(e) && (tg & 0xFFF00001u) == 0x06000000u) {
            movc(e, 0, tg); dpi(e, AL, ADD, 0, 2, 0, (int)(pc - tg)); dpi(e, AL, SUB, 0, 8, 8, imm_enc((uint32_t)cnt)); bto(e, e->j->s_loop); return;
        }
        /* a lap that stored is no wait: what the check does then, in line (without keeping the registers: loop_dr -2) */
        ldri(e, 1, RC, O_WROTE); dpi(e, AL, CMP, 1, 0, 1, 0);
        uint32_t *slow = bfwd(e, EQ);
        movc(e, 1, tg); stri(e, 1, RC, O_LPC); dpi(e, AL, MOV, 0, 1, 0, 0); stri(e, 1, RC, O_LN); stri(e, 1, RC, O_LDV); stri(e, 1, RC, O_WROTE);
        dpi(e, AL, MVN, 0, 1, 0, 1); stri(e, 1, RC, O_LDR);
        uint32_t *done = bfwd(e, AL);
        lab(e, slow);
        movr(e, 0, RC); movc(e, 1, tg); movc(e, 2, pc); callf(e, F_LOOP);
        lab(e, done);
    }
    exit_const(e, tg, cnt);
}
static uint32_t sx8(uint32_t v) { return (uint32_t)(int32_t)(int8_t)v; }

/* a PC-relative literal is built into the block (as the cache would hold it) when the cache model is on and the literal's
 * line is close enough that a store into it drops this block too (see jit_inval) */
static int bakes(const em *e, uint32_t pc, uint32_t a) {
    return e->c && e->c->ran && (pc & 0xFFF00000u) == 0x06000000u && (a & 0xFFF00000u) == 0x06000000u && (a & ~15u) - e->start <= 98;
}
/* one non-branch instruction inline; 0 = not handled here (the caller uses the interpreter) */
static int op_inline(em *e, uint32_t op, uint32_t pc) {
    int n = (int)(op >> 8) & 15, m = (int)(op >> 4) & 15;
    uint32_t d8 = op & 0xFF, lo = op & 15;
    static const int szt[3] = { 1, 2, 4 };
    switch (op >> 12) {
    case 0x0:
        switch (lo) {
        case 0x2: if (m > 2) return 0; ldri(e, 0, RC, m == 0 ? O_SR : m == 1 ? O_GBR : O_VBR); STR_(e, 0, n); return 1;
        case 0x4: case 0x5: case 0x6: LDR_(e, 0, 0); LDR_(e, 1, n); dp(e, AL, ADD, 0, 0, 0, 1, LSL, 0); LDR_(e, 2, m); st(e, szt[lo - 4]); return 1;
        case 0x7: LDR_(e, 0, n); LDR_(e, 1, m); mul(e, 0, 0, 1); stri(e, 0, RC, O_MACL); return 1;
        case 0x8:
            if (op == 0x0008 || op == 0x0018) { ldri(e, 2, RC, O_SR); dpi(e, AL, op == 0x0008 ? BIC : ORR, 0, 2, 2, 1); stri(e, 2, RC, O_SR); return 1; }
            if (op == 0x0028) { dpi(e, AL, MOV, 0, 0, 0, 0); stri(e, 0, RC, O_MACH); stri(e, 0, RC, O_MACL); return 1; }
            return 0;
        case 0x9:
            if (op == 0x0009) return 1;
            if (m == 2) { ldri(e, 2, RC, O_SR); dpi(e, AL, AND, 0, 0, 2, 1); STR_(e, 0, n); return 1; }
            return 0;
        case 0xA: if (m > 2) return 0; ldri(e, 0, RC, m == 0 ? O_MACH : m == 1 ? O_MACL : O_PR); STR_(e, 0, n); return 1;
        case 0xC: case 0xD: case 0xE: LDR_(e, 0, 0); LDR_(e, 1, m); dp(e, AL, ADD, 0, 0, 0, 1, LSL, 0); ld(e, szt[lo - 0xC], lo != 0xE); STR_(e, 0, n); return 1;
        default: return 0;
        }
    case 0x1: LDR_(e, 0, n); addi(e, 0, 0, (int32_t)lo * 4); LDR_(e, 2, m); st(e, 4); return 1;
    case 0x2:
        switch (lo) {
        case 0x0: case 0x1: case 0x2: LDR_(e, 0, n); LDR_(e, 2, m); st(e, szt[lo]); return 1;
        case 0x4: case 0x5: case 0x6: LDR_(e, 2, m); LDR_(e, 0, n); addi(e, 0, 0, -szt[lo - 4]); STR_(e, 0, n); st(e, szt[lo - 4]); return 1;
        case 0x8: ldri(e, 2, RC, O_SR); LDR_(e, 0, n); LDR_(e, 1, m); dp(e, AL, TST, 1, 0, 0, 1, LSL, 0); setT(e, EQ); return 1;
        case 0x9: case 0xA: case 0xB:
            LDR_(e, 0, n); LDR_(e, 1, m); dp(e, AL, lo == 0x9 ? AND : lo == 0xA ? EOR : ORR, 0, 0, 0, 1, LSL, 0); STR_(e, 0, n); return 1;
        case 0xD: LDR_(e, 0, n); LDR_(e, 1, m); dp(e, AL, MOV, 0, 0, 0, 0, LSR, 16); dp(e, AL, ORR, 0, 0, 0, 1, LSL, 16); STR_(e, 0, n); return 1;
        case 0xE: LDR_(e, 0, n); LDR_(e, 1, m); xt(e, X_UXTH, 0, 0); xt(e, X_UXTH, 1, 1); mul(e, 0, 0, 1); stri(e, 0, RC, O_MACL); return 1;
        case 0xF: LDR_(e, 0, n); LDR_(e, 1, m); xt(e, X_SXTH, 0, 0); xt(e, X_SXTH, 1, 1); mul(e, 0, 0, 1); stri(e, 0, RC, O_MACL); return 1;
        default: return 0;
        }
    case 0x3:
        switch (lo) {
        case 0x0: case 0x2: case 0x3: case 0x6: case 0x7: {
            static const unsigned cc[8] = { EQ, 0, CS, GE, 0, 0, HI, GT };
            ldri(e, 2, RC, O_SR); LDR_(e, 0, n); LDR_(e, 1, m); dp(e, AL, CMP, 1, 0, 0, 1, LSL, 0); setT(e, cc[lo]); return 1;
        }
        case 0x5: LDR_(e, 2, n); LDR_(e, 3, m); umull(e, 0, 1, 2, 3); stri(e, 1, RC, O_MACH); stri(e, 0, RC, O_MACL); return 1;
        case 0xD: LDR_(e, 2, n); LDR_(e, 3, m); smull(e, 0, 1, 2, 3); stri(e, 1, RC, O_MACH); stri(e, 0, RC, O_MACL); return 1;
        case 0x8: case 0xC: LDR_(e, 0, n); LDR_(e, 1, m); dp(e, AL, lo == 0x8 ? SUB : ADD, 0, 0, 0, 1, LSL, 0); STR_(e, 0, n); return 1;
        default: return 0;
        }
    case 0x4:
        if (lo == 0xF) return 0;
        switch (op & 0xFF) {
        case 0x00: case 0x20: ldri(e, 2, RC, O_SR); LDR_(e, 0, n); dpi(e, AL, BIC, 0, 2, 2, 1); dp(e, AL, ORR, 0, 2, 2, 0, LSR, 31); stri(e, 2, RC, O_SR); dp(e, AL, MOV, 0, 0, 0, 0, LSL, 1); STR_(e, 0, n); return 1;
        case 0x01: case 0x21:
            ldri(e, 2, RC, O_SR); LDR_(e, 0, n); dpi(e, AL, BIC, 0, 2, 2, 1); dpi(e, AL, AND, 0, 1, 0, 1); dp(e, AL, ORR, 0, 2, 2, 1, LSL, 0); stri(e, 2, RC, O_SR);
            dp(e, AL, MOV, 0, 0, 0, 0, (op & 0xFF) == 0x01 ? LSR : ASR, 1); STR_(e, 0, n); return 1;
        case 0x04: ldri(e, 2, RC, O_SR); LDR_(e, 0, n); dp(e, AL, MOV, 0, 0, 0, 0, ROR, 31); dpi(e, AL, BIC, 0, 2, 2, 1); dpi(e, AL, AND, 0, 1, 0, 1); dp(e, AL, ORR, 0, 2, 2, 1, LSL, 0); stri(e, 2, RC, O_SR); STR_(e, 0, n); return 1;
        case 0x05: ldri(e, 2, RC, O_SR); LDR_(e, 0, n); dp(e, AL, MOV, 0, 0, 0, 0, ROR, 1); dpi(e, AL, BIC, 0, 2, 2, 1); dp(e, AL, ORR, 0, 2, 2, 0, LSR, 31); stri(e, 2, RC, O_SR); STR_(e, 0, n); return 1;
        case 0x24: ldri(e, 2, RC, O_SR); LDR_(e, 0, n); dpi(e, AL, AND, 0, 1, 2, 1); dpi(e, AL, BIC, 0, 2, 2, 1); dp(e, AL, ORR, 0, 2, 2, 0, LSR, 31);
            dp(e, AL, ORR, 0, 0, 1, 0, LSL, 1); stri(e, 2, RC, O_SR); STR_(e, 0, n); return 1;
        case 0x25: ldri(e, 2, RC, O_SR); LDR_(e, 0, n); dpi(e, AL, AND, 0, 1, 2, 1); dpi(e, AL, AND, 0, 3, 0, 1); dpi(e, AL, BIC, 0, 2, 2, 1); dp(e, AL, ORR, 0, 2, 2, 3, LSL, 0);
            dp(e, AL, MOV, 0, 0, 0, 0, LSR, 1); dp(e, AL, ORR, 0, 0, 0, 1, LSL, 31); stri(e, 2, RC, O_SR); STR_(e, 0, n); return 1;
        case 0x08: case 0x18: case 0x28: case 0x09: case 0x19: case 0x29: {
            int sh = (op & 0xF0) == 0 ? 2 : (op & 0xF0) == 0x10 ? 8 : 16;
            LDR_(e, 0, n); dp(e, AL, MOV, 0, 0, 0, 0, (op & 1) ? LSR : LSL, (unsigned)sh); STR_(e, 0, n); return 1;
        }
        case 0x10: ldri(e, 2, RC, O_SR); LDR_(e, 0, n); dpi(e, AL, SUB, 1, 0, 0, 1); STR_(e, 0, n); setT(e, EQ); return 1;
        case 0x11: case 0x15: ldri(e, 2, RC, O_SR); LDR_(e, 0, n); dpi(e, AL, CMP, 1, 0, 0, 0); setT(e, (op & 0xFF) == 0x11 ? GE : GT); return 1;
        case 0x0A: LDR_(e, 0, n); stri(e, 0, RC, O_MACH); return 1;
        case 0x1A: LDR_(e, 0, n); stri(e, 0, RC, O_MACL); return 1;
        case 0x2A: LDR_(e, 0, n); stri(e, 0, RC, O_PR); return 1;
        case 0x1E: LDR_(e, 0, n); stri(e, 0, RC, O_GBR); return 1;
        case 0x2E: LDR_(e, 0, n); stri(e, 0, RC, O_VBR); return 1;
        case 0x02: case 0x12: case 0x22: case 0x03: case 0x13: case 0x23: {
            uint32_t src = (op & 0xFF) == 0x02 ? O_MACH : (op & 0xFF) == 0x12 ? O_MACL : (op & 0xFF) == 0x22 ? O_PR : (op & 0xFF) == 0x03 ? O_SR : (op & 0xFF) == 0x13 ? O_GBR : O_VBR;
            ldri(e, 2, RC, src); LDR_(e, 0, n); addi(e, 0, 0, -4); STR_(e, 0, n); st(e, 4); return 1;
        }
        case 0x06: case 0x16: case 0x26: case 0x17: case 0x27: {
            uint32_t dst = (op & 0xFF) == 0x06 ? O_MACH : (op & 0xFF) == 0x16 ? O_MACL : (op & 0xFF) == 0x26 ? O_PR : (op & 0xFF) == 0x17 ? O_GBR : O_VBR;
            LDR_(e, 0, n); ld(e, 4, 0); stri(e, 0, RC, dst); LDR_(e, 1, n); addi(e, 1, 1, 4); STR_(e, 1, n); return 1;
        }
        default: return 0;
        }
    case 0x5: LDR_(e, 0, m); addi(e, 0, 0, (int32_t)lo * 4); ld(e, 4, 0); STR_(e, 0, n); return 1;
    case 0x6:
        switch (lo) {
        case 0x0: case 0x1: case 0x2: LDR_(e, 0, m); ld(e, szt[lo], lo < 2); STR_(e, 0, n); return 1;
        case 0x4: case 0x5: case 0x6:
            LDR_(e, 0, m); ld(e, szt[lo - 4], lo < 6);
            if (n != m) { LDR_(e, 1, m); addi(e, 1, 1, szt[lo - 4]); STR_(e, 1, m); }
            STR_(e, 0, n); return 1;
        case 0x3: LDR_(e, 0, m); STR_(e, 0, n); return 1;
        case 0x7: LDR_(e, 0, m); dp(e, AL, MVN, 0, 0, 0, 0, LSL, 0); STR_(e, 0, n); return 1;
        case 0x9: LDR_(e, 0, m); dp(e, AL, MOV, 0, 0, 0, 0, ROR, 16); STR_(e, 0, n); return 1;
        case 0xB: LDR_(e, 0, m); dpi(e, AL, RSB, 0, 0, 0, 0); STR_(e, 0, n); return 1;
        case 0xC: LDR_(e, 0, m); xt(e, X_UXTB, 0, 0); STR_(e, 0, n); return 1;
        case 0xD: LDR_(e, 0, m); xt(e, X_UXTH, 0, 0); STR_(e, 0, n); return 1;
        case 0xE: LDR_(e, 0, m); xt(e, X_SXTB, 0, 0); STR_(e, 0, n); return 1;
        case 0xF: LDR_(e, 0, m); xt(e, X_SXTH, 0, 0); STR_(e, 0, n); return 1;
        default: return 0;
        }
    case 0x7: LDR_(e, 0, n); addi(e, 0, 0, (int32_t)sx8(d8)); STR_(e, 0, n); return 1;
    case 0x8:
        switch (n) {
        case 0x0: LDR_(e, 0, m); addi(e, 0, 0, (int32_t)lo); LDR_(e, 2, 0); st(e, 1); return 1;
        case 0x1: LDR_(e, 0, m); addi(e, 0, 0, (int32_t)lo * 2); LDR_(e, 2, 0); st(e, 2); return 1;
        case 0x4: LDR_(e, 0, m); addi(e, 0, 0, (int32_t)lo); ld(e, 1, 1); STR_(e, 0, 0); return 1;
        case 0x5: LDR_(e, 0, m); addi(e, 0, 0, (int32_t)lo * 2); ld(e, 2, 1); STR_(e, 0, 0); return 1;
        case 0x8: {
            int32_t v = (int32_t)sx8(d8);
            ldri(e, 2, RC, O_SR); LDR_(e, 0, 0);
            if (v >= 0) dpi(e, AL, CMP, 1, 0, 0, imm_enc((uint32_t)v)); else dpi(e, AL, CMN, 1, 0, 0, imm_enc((uint32_t)-v));
            setT(e, EQ); return 1;
        }
        default: return 0;
        }
    case 0x9: {
        uint32_t a = pc + 4 + d8 * 2;
        if (bakes(e, pc, a)) { movc(e, 0, (uint32_t)(int32_t)(int16_t)ds_sh2_code16(e->c, a)); STR_(e, 0, n); if (a + 1 > *e->hi) *e->hi = a + 1; return 1; }
        movc(e, 0, a); ld(e, 2, 1); STR_(e, 0, n); return 1;
    }
    case 0xC:
        switch (n) {
        case 0x0: case 0x1: case 0x2: ldri(e, 0, RC, O_GBR); addi(e, 0, 0, (int32_t)(d8 * (uint32_t)szt[n])); LDR_(e, 2, 0); st(e, szt[n]); return 1;
        case 0x4: case 0x5: case 0x6: ldri(e, 0, RC, O_GBR); addi(e, 0, 0, (int32_t)(d8 * (uint32_t)szt[n - 4])); ld(e, szt[n - 4], n < 6); STR_(e, 0, 0); return 1;
        case 0x7: movc(e, 0, ((pc + 4) & ~3u) + d8 * 4); STR_(e, 0, 0); return 1;
        case 0x8: ldri(e, 2, RC, O_SR); LDR_(e, 0, 0); dpi(e, AL, TST, 1, 0, 0, imm_enc(d8)); setT(e, EQ); return 1;
        case 0x9: case 0xA: case 0xB: LDR_(e, 0, 0); dpi(e, AL, n == 9 ? AND : n == 0xA ? EOR : ORR, 0, 0, 0, imm_enc(d8)); STR_(e, 0, 0); return 1;
        default: return 0;
        }
    case 0xD: {
        uint32_t a = ((pc + 4) & ~3u) + d8 * 4;
        if (bakes(e, pc, a)) { movc(e, 0, ds_sh2_code16(e->c, a) << 16 | ds_sh2_code16(e->c, a + 2)); STR_(e, 0, n); if (a + 3 > *e->hi) *e->hi = a + 3; return 1; }
        movc(e, 0, a); ld(e, 4, 0); STR_(e, 0, n); return 1;
    }
    case 0xE: movc(e, 0, sx8(d8)); STR_(e, 0, n); return 1;
    default: return 0;
    }
}

static int is_branch(uint32_t op) {
    uint32_t h = op & 0xF000, b = op & 0xFF00, f = op & 0xF0FF;
    return h == 0xA000 || h == 0xB000 || b == 0x8900 || b == 0x8B00 || b == 0x8D00 || b == 0x8F00 ||
           op == 0x000B || op == 0x002B || f == 0x0003 || f == 0x0023 || f == 0x400B || f == 0x402B;
}
/* instructions after which the block stops (the interpreter may take an interrupt or change the flow there) */
static int is_end(uint32_t op) {
    return op == 0x001B || op == 0x002B || (op & 0xF0FF) == 0x400E || (op & 0xF0FF) == 0x4007 || (op & 0xFF00) == 0xC300 || (op & 0xF000) == 0xF000;
}
static void delay_slot(em *e, uint32_t dop, uint32_t dpc) { if (!op_inline(e, dop, dpc)) fallback(e, dop, dpc, 0, 0); }

/* ---------------- blocks ---------------- */
static void sync_code(ds_jit *j, uint32_t *a, uint32_t *b);
#if JIT_OK
static Result luma_icache(void);
#endif
/* drops every translation; the code memory is used again only when the instruction cache can be cleared (svcBackdoor):
 * without that (Azahar) old code at the same address could run instead of the new, so new code always goes to fresh memory */
static inline uint32_t rdh(const uint8_t *hw, uint32_t a) { return (uint32_t)hw[a & 0xFFFFF] << 8 | hw[(a + 1) & 0xFFFFF]; }
static void drop_tabs(ds_jit *j) {
    memset(j->tab, 0, 0x80000 * sizeof(void *)); memset(j->codemap, 0, sizeof j->codemap); memset(j->ck, 0, 0x80000);
}
static void flush_all(ds_jit *j, int rewind) {
    drop_tabs(j);
    if (rewind) {
        j->wp = j->first; j->keep_used = 0; memset(j->keep_head, 0, sizeof j->keep_head);              /* the kept code is gone */
        /* zeros, as fresh memory has: the CPU fetches ahead of where it runs, and through old code left lying there it could follow
         * old branches into places the next blocks go, and keep the old lines (build 13.5's crash after its first clear) */
        memset(j->first, 0, (size_t)((uint8_t *)j->end - (uint8_t *)j->first));
        sync_code(j, j->first, j->end); j->reclaimed = 1;
#if JIT_OK
        if (j->backdoor == 2) luma_icache();   /* here, so no rewind can forget it (build 13 hung at start: the self-test rewound without it) */
#endif
    }
    j->flushes++;
}
/* a kept block: header, then the code halfwords [start, start + 2 * n) as the compiler read them */
typedef struct { uint32_t start, next; uint32_t *code; uint16_t n, flags; } keep_e;
static uint32_t keep_flags(const ds_sh2 *c) { return (c->ran ? 1u : 0u) | (c->prof ? 2u : 0u); }
static uint32_t rd_code(ds_sh2 *c, uint32_t a) { return c->ran ? ds_sh2_code16(c, a) : rdh(c->hwram, a); }
static void keep_put(ds_jit *j, ds_sh2 *c, uint32_t start, uint32_t hi, uint32_t *code) {
    uint32_t n = (hi - start + 2) >> 1, sz = (uint32_t)((sizeof(keep_e) + n * 2 + 3) & ~3u);
    if (!j->keep || j->keep_used + sz > j->keep_size || n > 0xFFFF) return;
    keep_e *k = (keep_e *)(j->keep + j->keep_used);
    uint16_t *src = (uint16_t *)(k + 1);
    for (uint32_t i = 0; i < n; i++) src[i] = (uint16_t)rd_code(c, start + i * 2);
    uint32_t h = (start >> 1) & 4095;
    k->start = start; k->code = code; k->n = (uint16_t)n; k->flags = (uint16_t)keep_flags(c); k->next = j->keep_head[h];
    j->keep_head[h] = j->keep_used + 1; j->keep_used += sz;
}
/* a kept block made from code that reads the same now (through the same reads the compiler does), or NULL */
static void *keep_get(ds_jit *j, ds_sh2 *c, uint32_t start) {
    if (!j->keep) return NULL;
    uint32_t fl = keep_flags(c);
    for (uint32_t at = j->keep_head[(start >> 1) & 4095]; at; ) {
        keep_e *k = (keep_e *)(j->keep + at - 1);
        if (k->start == start && k->flags == fl) {
            const uint16_t *src = (const uint16_t *)(k + 1); uint32_t i = 0;
            while (i < k->n && src[i] == (uint16_t)rd_code(c, start + i * 2)) i++;
            if (i == k->n) {
                uint32_t hi = start + k->n * 2 - 1;
                for (uint32_t ln = (start & 0xFFFFF) >> 4; ln <= ((hi & 0xFFFFF) >> 4) && ln < 0x10000; ln++) j->codemap[ln] = 1;
                j->tab[(start & 0xFFFFF) >> 1] = k->code;
                if (j->len) j->len[(start & 0xFFFFF) >> 1] = (uint8_t)(hi - start > 255 ? 255 : hi - start);
                j->reused++;
                return k->code;
            }
        }
        at = k->next;
    }
    return NULL;
}
static int can_reuse(const ds_jit *j) {
#if JIT_OK
    return j->backdoor;
#else
    (void)j; return 1;
#endif
}

static void do_clear(ds_jit *j, const char *why) {
    uint32_t kb = (uint32_t)((j->wp - j->first) * 4 / 1024);
    j->want_clear = 0;
    flush_all(j, 1);                                                   /* also drops the instruction cache */
    { char m[110]; snprintf(m, sizeof m, "recompiler: code memory %s: cleared at %lu KB (%lu times)", why, (unsigned long)kb, (unsigned long)j->flushes); jlog(j, m); }
}
static void *compile(ds_jit *j, ds_sh2 *c, uint32_t start) {
    { void *k = keep_get(j, c, start); if (k) return k; }
    if (j->full) return NULL;
    if (j->end - j->wp < 8192) {                                       /* full: start over when the caches can be cleared (see flush_all) */
        if (!can_reuse(j)) { j->full = 1; jlog(j, "recompiler: code memory full; the interpreter runs from now on"); return NULL; }
        /* never while generated code is running (a call back from it, e.g. the other CPU run from a store): clearing would
         * overwrite the code it returns into. Then this block is interpreted and the clear waits for jit_lookup at depth 0 */
        if (j->depth) { j->want_clear = 1; return NULL; }
        do_clear(j, "full");
    }
    em E = { j->wp, c, start, NULL, j, { 0 } }, *e = &E;
    uint32_t *blk = e->p;
    W(e, 0xE92D4008u);                                                  /* push {r3, lr} */
    const uint8_t *hw = c->hwram;
    uint32_t pc = start, hi = start + 1;
    e->hi = &hi;
    int cnt = 0;
    for (;;) {
        uint32_t op = c->ran ? ds_sh2_code16(c, pc) : rdh(hw, pc);
        cnt++;
        if (pc + 1 > hi) hi = pc + 1;
        if (is_branch(op) && op != 0x002B) {
            uint32_t dpc = pc + 2, dop = c->ran ? ds_sh2_code16(c, dpc) : rdh(hw, dpc), b = op & 0xFF00;
            if (dpc + 1 > hi) hi = dpc + 1;
            if (b == 0x8900 || b == 0x8B00) {                                /* bt / bf: no delay slot; not taken goes on in this block */
                uint32_t tg = pc + 4 + (sx8(op & 0xFF) << 1);
                ldri(e, 2, RC, O_SR); dpi(e, AL, TST, 1, 0, 2, 1);
                uint32_t *sk = bfwd(e, b == 0x8900 ? EQ : NE);
                taken_exit(e, tg, pc, cnt);
                lab(e, sk);
                pc += 2;
                goto next;
            }
            if (is_branch(dop)) { fallback(e, op, pc, cnt, 0); ret(e, cnt); break; }   /* a branch in a delay slot: as the interpreter does */
            if (b == 0x8D00 || b == 0x8F00) {                                /* bt/s / bf/s: taken runs the delay slot first */
                uint32_t tg = pc + 4 + (sx8(op & 0xFF) << 1);
                ldri(e, 2, RC, O_SR); dpi(e, AL, TST, 1, 0, 2, 1);
                uint32_t *sk = bfwd(e, b == 0x8D00 ? EQ : NE);
                delay_slot(e, dop, dpc);
                taken_exit(e, tg, pc, cnt);
                lab(e, sk);
                pc += 2;                                                     /* not taken: the next instruction (the slot) runs on its own */
                goto next;
            }
            int n = (int)(op >> 8) & 15;
            if ((op & 0xF000) == 0xA000) {                                   /* bra */
                int32_t d = (int32_t)(op << 20) >> 20; uint32_t tg = pc + 4 + (uint32_t)(d * 2);
                delay_slot(e, dop, dpc); taken_exit(e, tg, pc, cnt); break;
            }
            if ((op & 0xF000) == 0xB000) {                                   /* bsr */
                int32_t d = (int32_t)(op << 20) >> 20; uint32_t tg = pc + 4 + (uint32_t)(d * 2);
                movc(e, 0, pc + 4); stri(e, 0, RC, O_PR);
                delay_slot(e, dop, dpc);
                movc(e, 0, tg); stri(e, 0, RC, O_PC); exit_call(e, cnt); break;
            }
            if (op == 0x000B) { ldri(e, RT, RC, O_PR); delay_slot(e, dop, dpc); exit_rt(e, cnt); break; }   /* rts */
            if ((op & 0xF0FF) == 0x0023 || (op & 0xF0FF) == 0x0003) {       /* braf / bsrf */
                LDR_(e, 0, n); movc(e, 1, pc + 4); dp(e, AL, ADD, 0, RT, 0, 1, LSL, 0);
                if ((op & 0xF0FF) == 0x0003) { stri(e, 1, RC, O_PR); }
                delay_slot(e, dop, dpc);
                if ((op & 0xF0FF) == 0x0003) { stri(e, RT, RC, O_PC); exit_call(e, cnt); }
                else exit_rt(e, cnt);
                break;
            }
            if ((op & 0xF0FF) == 0x402B) { LDR_(e, RT, n); delay_slot(e, dop, dpc); exit_rt(e, cnt); break; }   /* jmp */
            /* jsr */
            LDR_(e, RT, n); movc(e, 0, pc + 4); stri(e, 0, RC, O_PR);
            delay_slot(e, dop, dpc);
            stri(e, RT, RC, O_PC); exit_call(e, cnt); break;
        }
        if (is_end(op)) { fallback(e, op, pc, cnt, 0); ret(e, cnt); break; }
        if (!op_inline(e, op, pc)) fallback(e, op, pc, cnt, 1);
        pc += 2;
    next:
        if (cnt >= MAX_OPS || (pc & 0xFF) == 0) { exit_const(e, pc, cnt); break; }
    }
    for (uint32_t ln = (start & 0xFFFFF) >> 4; ln <= ((hi & 0xFFFFF) >> 4) && ln < 0x10000; ln++) j->codemap[ln] = 1;
    j->tab[(start & 0xFFFFF) >> 1] = blk;
    if (j->len) j->len[(start & 0xFFFFF) >> 1] = (uint8_t)(hi - start > 255 ? 255 : hi - start);
    j->wp = e->p; j->blocks++;
    keep_put(j, c, start, hi, blk);
    sync_code(j, blk, e->p);
#if JIT_OK
    if (j->reclaimed && j->backdoor == 2) luma_icache();                /* after a clear, every new block: written, then the instruction cache dropped */
#endif
    j->wp = (uint32_t *)(((uintptr_t)j->wp + 31u) & ~(uintptr_t)31u) + 16;  /* the next block: two whole 32-byte cache lines on */
    return blk;
}

/* a call (bsr / jsr / bsrf) from generated code: the stand-in check, remembered for targets that turn out to have none */
static void jit_call(ds_sh2 *c) {
    uint32_t a = c->pc;
    if ((a & 0xFFF00001u) == 0x06000000u && c->jck) {
        uint32_t o = a & 0xFFFFF; int k = c->jck[o >> 1];
        if (!k) {
            k = ds_sh2_call_kind(c, a); c->jck[o >> 1] = (uint8_t)k;
            if ((k == 2 || k == 3) && c->codemap)                         /* a store into the routine must make it be checked again */
                for (uint32_t l = o >> 4; l <= ((o + 0xB0) >> 4) && l < 0x10000; l++) c->codemap[l] = 1;
        }
        if (k == 1) { c->nat_seen[0]++; if (!c->exc_depth) c->nat_len = 0; return; }   /* as nat_on_call does for such a target */
        if (k == 2 || k == 3) { ds_sh2_jdiv(c, k); return; }
    }
    ds_sh2_jcall(c);
}
static void *jit_lookup(void *jv, ds_sh2 *c, uint32_t pc) {
    ds_jit *j = jv;
    if (j->want_clear && !j->depth) do_clear(j, j->want_clear == 2 ? "filling up, at a quiet moment" : "full");   /* nothing generated is running now */
    void *b = j->tab[(pc & 0xFFFFF) >> 1];
    return b ? b : compile(j, c, pc);
}
/* the game is about to start another program (a loading screen): when the code memory is over half full, clear it now rather
 * than in the middle of play (the owner's idea) */
static void jit_quiet(void *jv) {
    ds_jit *j = jv;
    if (!j->want_clear && can_reuse(j) && (uint32_t)(j->wp - j->first) > j->words / 2) j->want_clear = 2;
}
static int jit_enter(void *jv, ds_sh2 *c, void *block) { ds_jit *j = jv; j->depth++; int r = j->enter(c, block); j->depth--; return r; }

static void jit_inval(ds_sh2 *c, uint32_t off) {
    ds_jit *j = c->jit;
    /* a store into a 16-byte line some block was made from: drop every block that could cover it (a block spans at most
     * 98 bytes, so the ones starting up to 98 bytes before the line) */
    uint32_t ln = (off & 0xFFFFF) >> 4, lo = ln * 16 >= 98 ? ln * 16 - 98 : 0, a = lo >> 1, b = (ln * 16 + 16) >> 1;
    j->codemap[ln] = 0;
    memset(&j->tab[a], 0, (b - a) * sizeof(void *));
    { uint32_t c0 = ln * 16 >= 0x400 ? (ln * 16 - 0x400) >> 1 : 0; memset(&j->ck[c0], 0, b - c0); }   /* calls whose routine (up to 1 KB) this line may be part of: check again */
    j->invals++;
}

void ds_jit_attach(ds_jit *j, ds_sh2 *c) {
    c->jfn[F_RD8] = (void *)ds_sh2_jrd8; c->jfn[F_RD16] = (void *)ds_sh2_jrd16; c->jfn[F_RD32] = (void *)ds_sh2_jrd32;
    c->jfn[F_WR8] = (void *)ds_sh2_jwr8; c->jfn[F_WR16] = (void *)ds_sh2_jwr16; c->jfn[F_WR32] = (void *)ds_sh2_jwr32;
    c->jfn[F_EXEC] = (void *)ds_sh2_jexec; c->jfn[F_LOOP] = (void *)ds_sh2_jloop; c->jfn[F_CALL] = (void *)jit_call;
    c->jfn[F_INVAL] = (void *)jit_inval;
    c->codemap = j->codemap; c->jlookup = jit_lookup; c->jenter = jit_enter; c->jlen = j->len; c->jtab = j->tab; c->jck = j->ck;
    c->jit = j; c->jquiet = jit_quiet;
}

uint32_t ds_jit_reused(const ds_jit *j, uint32_t *keep_kb) { *keep_kb = j->keep_used / 1024; return j->reused; }
void ds_jit_stats(const ds_jit *j, uint32_t *blocks, uint32_t *flushes, uint32_t *invals, uint32_t *kb_used) {
    *blocks = j->blocks; *flushes = j->flushes; *invals = j->invals; *kb_used = (uint32_t)((j->wp - j->first) * 4 / 1024);
}

/* ---------------- the 3DS side: executable memory and caches ---------------- */
#if JIT_OK
static volatile int bd_ran;
static s32 k_caches(void) {                     /* kernel mode (svcBackdoor): clean the data cache, drop the instruction cache */
    __asm__ volatile("mov r0, #0\n\t"
                     "mcr p15, 0, r0, c7, c10, 0\n\t"
                     "mcr p15, 0, r0, c7, c10, 4\n\t"
                     "mcr p15, 0, r0, c7, c5, 0\n\t"
                     "mcr p15, 0, r0, c7, c5, 6\n\t"
                     "mcr p15, 0, r0, c7, c5, 4\n\t" ::: "r0", "memory");
    bd_ran = 1;
    return 0;
}
/* Luma3DS's own system call 0x94 (InvalidateEntireInstructionCache; the custom firmware nearly every homebrew 3DS runs): drops
 * the instruction cache from user mode, the safe way to use code memory again. Only called after Luma3DS was seen
 * (svcGetSystemInfo 0x10000 answers only there) and a first call worked. */
static Result luma_icache(void) {
    /* the call returns nothing: r0 is set to 0 first so whatever was left in it is not read as an error code (build 11's bug) */
    register Result r0 __asm__("r0") = 0;
    __asm__ volatile("svc 0x94" : "+r"(r0) : : "r1", "r2", "r3", "r12", "lr", "memory");
    return r0;
}
static void sync_code(ds_jit *j, uint32_t *a, uint32_t *b) {
    svcFlushProcessDataCache(j->proc, (u32)a, (u32)((b - a) * 4) + 4);
    /* the instruction cache is dropped once per clear of the code memory (compile), not here: after a clear, code is written
     * only where the CPU has not run since (each block two cache lines past the last one's end), as before the first clear */
}
#else
static void sync_code(ds_jit *j, uint32_t *a, uint32_t *b) { (void)j; (void)a; (void)b; }
#endif

ds_jit *ds_jit_new(void (*log)(void *ctx, const char *msg), void *ctx) {
#if JIT_OK
    ds_jit *j = calloc(1, sizeof *j);
    if (!j) return NULL;
    j->log = log; j->ctx = ctx;
    j->tab = calloc(0x80000, sizeof(void *)); j->len = calloc(0x80000, 1); j->ck = calloc(0x80000, 1);
    for (uint32_t mb = CODE_MB_MAX; mb >= 8 && !j->code; mb /= 2) {      /* as much as leaves 28 MB for the rest (the disc kept in memory, the picture side) */
        j->code = memalign(0x1000, mb << 20); j->words = mb << 18;
        void *room = j->code ? malloc(28u << 20) : NULL;
        if (!room && mb > 8) { free(j->code); j->code = NULL; }
        free(room);
    }
    if (j->code) memset(j->code, 0, (size_t)j->words * 4);
    j->keep_size = 3u << 20; j->keep = malloc(j->keep_size); if (!j->keep) j->keep_size = 0;   /* no room: nothing kept */
    if (!j->tab || !j->len || !j->ck || !j->code) { jlog(j, "recompiler: not enough memory"); ds_jit_free(j); return NULL; }
    if (R_FAILED(svcDuplicateHandle(&j->proc, CUR_PROCESS_HANDLE))) { jlog(j, "recompiler: no process handle"); ds_jit_free(j); return NULL; }
    Result r = svcControlProcessMemory(j->proc, (u32)j->code, (u32)j->code, j->words * 4, MEMOP_PROT, MEMPERM_READ | MEMPERM_WRITE | MEMPERM_EXECUTE);
    if (R_FAILED(r)) { char m[80]; snprintf(m, sizeof m, "recompiler: no executable memory (%08lX)", (unsigned long)r); jlog(j, m); svcCloseHandle(j->proc); j->proc = 0; ds_jit_free(j); return NULL; }
    /* NOT svcBackdoor (kernel mode): on a real New 3DS it crashed the system (prefetch abort in the kernel, first hardware test
     * 2026-12-23). Without it the code memory is never reused, and each block starts two cache lines past the last one's end
     * (the CPU may have fetched ahead into memory that was still empty). */
    (void)k_caches; j->backdoor = 0;
    {   /* code memory used again when full, if Luma3DS's cache call is there (backdoor = 2); otherwise the interpreter takes over when full */
        s64 v = 0; Result q = svcGetSystemInfo(&v, 0x10000, 0), r = 1;
        /* only Luma3DS answers with its version (non-zero); Azahar says yes to the query with 0 and has no such call */
        /* the call gives back no result (build 12's hardware log: a leftover value), so it is tested by what it does: a tiny routine
         * returning 1 is run, overwritten with one returning 2, the call made, and run again: 2 = the instruction cache was dropped.
         * At the end of the code memory, which blocks never reach (compile stops 8192 words before it). */
        int got1 = 0, got2 = 0;
        if (R_SUCCEEDED(q) && v) {
            uint32_t *t = j->code + j->words - 64;
            int (*fn)(void) = (int (*)(void))(void *)t;
            t[0] = 0xE3A00001u; t[1] = 0xE12FFF1Eu;                    /* mov r0, #1; bx lr */
            svcFlushProcessDataCache(j->proc, (u32)t, 8); got1 = fn();
            t[0] = 0xE3A00002u;                                        /* mov r0, #2 */
            svcFlushProcessDataCache(j->proc, (u32)t, 8); r = luma_icache(); (void)r; got2 = fn();
            if (got1 == 1 && got2 == 2) j->backdoor = 2;
        }
        char m[160]; snprintf(m, sizeof m, "recompiler: Luma3DS check: version query %08lX (value %08lX), cache call test %s (ran %d then %d)", (unsigned long)q,
                              (unsigned long)(uint32_t)v, !(R_SUCCEEDED(q) && v) ? "not tried" : j->backdoor == 2 ? "works" : "failed", got1, got2); jlog(j, m);
    }
    { char m[80]; snprintf(m, sizeof m, "recompiler: %lu MB code memory ready, cache control %s", (unsigned long)(j->words >> 18), j->backdoor == 2 ? "on (Luma3DS)" : j->backdoor ? "on" : "off (code memory not reused)"); jlog(j, m); }
    /* the way in: push {r4-r10,lr}; r4 = cpu; r5 = work RAM; r6 = code map; r8 = budget; r9 = block table; blx block;
     * return the budget used; pop {r4-r10,pc} */
    em E = { j->code, NULL, 0, NULL, j, { 0 } }, *e = &E;
    W(e, 0xE92D47F0u); movr(e, RC, 0);
    ldri(e, RH, RC, (uint32_t)offsetof(ds_sh2, hwram)); ldri(e, RM, RC, (uint32_t)offsetof(ds_sh2, codemap));
    ldri(e, 8, RC, O_JBUD); ldri(e, 9, RC, O_JTAB);
    blx(e, 1);
    ldri(e, 0, RC, O_JBUD); dp(e, AL, SUB, 0, 0, 0, 8, LSL, 0);
    W(e, 0xE8BD87F0u);
    make_stubs(j, e);
    j->enter = (int (*)(ds_sh2 *, void *))(void *)j->code;
    j->first = j->wp = (uint32_t *)(((uintptr_t)e->p + 31u) & ~(uintptr_t)31u) + 16; j->end = j->code + j->words;
    sync_code(j, j->code, j->first);
    return j;
#else
    (void)log; (void)ctx;
    return NULL;
#endif
}

void ds_jit_free(ds_jit *j) {
    if (!j) return;
#if JIT_OK
    if (j->proc && j->code) svcControlProcessMemory(j->proc, (u32)j->code, (u32)j->code, j->words * 4, MEMOP_PROT, MEMPERM_READ | MEMPERM_WRITE);
    if (j->proc) svcCloseHandle(j->proc);
#endif
    free(j->keep); free(j->code); free(j->tab); free(j->len); free(j->ck); free(j);
}

/* ---------------- self-test: the same programs through the interpreter and the recompiler ---------------- */
static uint32_t rng_s = 0x1234567u;
static uint32_t rnd(void) { rng_s ^= rng_s << 13; rng_s ^= rng_s >> 17; rng_s ^= rng_s << 5; return rng_s; }
static uint32_t t_rd(void *b, uint32_t a, int size) { (void)b; (void)size; return a & 0xFF; }
static void t_wr(void *b, uint32_t a, uint32_t v, int size) { (void)b; (void)a; (void)v; (void)size; }
#define RA() (rnd() & 7)                       /* r0..r7: values */
#define RB() (8 + (rnd() & 3))                 /* r8..r11: pointers into the test area */
static uint32_t gen_op(void) {
    uint32_t n = RA(), m = RA(), b = RB(), k = rnd() % 64, d = rnd() & 15;
    switch (k) {
    case 0: return 0x6003 | n << 8 | m << 4;
    case 1: return 0xE000 | n << 8 | (rnd() & 0xFF);
    case 2: return 0x7000 | n << 8 | (rnd() & 0xFF);
    case 3: return 0x300C | n << 8 | m << 4;
    case 4: return 0x3008 | n << 8 | m << 4;
    case 5: return 0x2009 + (rnd() % 3) | n << 8 | m << 4;
    case 6: { static const uint16_t t[] = { 0x6007, 0x600B, 0x600C, 0x600D, 0x600E, 0x600F, 0x6009, 0x6008, 0x600A }; return t[rnd() % 9] | n << 8 | m << 4; }
    case 7: return 0x200D | n << 8 | m << 4;
    case 8: return 0xC900 + (rnd() % 3) * 0x100 | (rnd() & 0xFF);
    case 9: { static const uint8_t t[] = { 0x00, 0x01, 0x20, 0x21, 0x04, 0x05, 0x24, 0x25, 0x08, 0x09, 0x18, 0x19, 0x28, 0x29, 0x10, 0x11, 0x15 }; return 0x4000 | n << 8 | t[rnd() % 17]; }
    case 10: { static const uint8_t t[] = { 0, 2, 3, 6, 7 }; return 0x3000 | n << 8 | m << 4 | t[rnd() % 5]; }
    case 11: return 0x2008 | n << 8 | m << 4;
    case 12: return 0x8800 | (rnd() & 0xFF);
    case 13: return 0xC800 | (rnd() & 0xFF);
    case 14: return (rnd() & 1) ? 0x0008 : 0x0018;
    case 15: return 0x0029 | n << 8;
    case 16: return 0x0007 | n << 8 | m << 4;
    case 17: return 0x200E + (rnd() & 1) | n << 8 | m << 4;
    case 18: return (rnd() & 1 ? 0x3005 : 0x300D) | n << 8 | m << 4;
    case 19: { static const uint16_t t[] = { 0x001A, 0x000A, 0x002A, 0x0002, 0x0012 }; return t[rnd() % 5] | n << 8; }
    case 20: { static const uint16_t t[] = { 0x401A, 0x400A, 0x402A }; return t[rnd() % 3] | n << 8; }
    case 21: { static const uint16_t t[] = { 0x300E, 0x300A, 0x300F, 0x300B, 0x2007, 0x3004, 0x200C }; return t[rnd() % 7] | n << 8 | m << 4; }
    case 22: return 0x0019;
    case 23: case 24: return 0x6000 + (rnd() % 3) | n << 8 | b << 4;               /* mov.x @rb, rn */
    case 25: case 26: return 0x6004 + (rnd() % 3) | n << 8 | b << 4;               /* mov.x @rb+, rn */
    case 27: case 28: return 0x2000 + (rnd() % 3) | b << 8 | m << 4;               /* mov.x rm, @rb */
    case 29: case 30: return 0x2004 + (rnd() % 3) | b << 8 | m << 4;               /* mov.x rm, @-rb */
    case 31: return 0x5000 | n << 8 | b << 4 | d;
    case 32: return 0x1000 | b << 8 | m << 4 | d;
    case 33: return 0x8400 + (rnd() & 1) * 0x100 | b << 4 | d;
    case 34: return 0x8000 + (rnd() & 1) * 0x100 | b << 4 | d;
    case 35: return 0xC000 + (rnd() % 3) * 0x100 | (rnd() & 0x3F);
    case 36: return 0xC400 + (rnd() % 3) * 0x100 | (rnd() & 0x3F);
    case 37: return 0x9000 | n << 8 | (rnd() & 0x3F);
    case 38: return 0xD000 | n << 8 | (rnd() & 0x3F);
    case 39: return 0xC700 | (rnd() & 0x3F);
    case 40: { static const uint8_t t[] = { 0x02, 0x12, 0x22, 0x13, 0x23 }; return 0x4000 | b << 8 | t[rnd() % 5]; }
    case 41: { static const uint8_t t[] = { 0x06, 0x16, 0x26 }; return 0x4000 | b << 8 | t[rnd() % 3]; }
    case 42: return 0x0009;
    case 43: return 0x0028;
    case 44: return 0x000C + (rnd() % 3) | n << 8 | b << 4;                         /* mov.x @(r0,rb), rn: r0 is small here */
    default: return 0x6003 | n << 8 | m << 4;
    }
}
static int cmp_state(ds_jit *j, const ds_sh2 *a, const ds_sh2 *b, const uint8_t *ha, const uint8_t *hb, int prog) {
    char m[96];
    for (int i = 0; i < 16; i++) if (a->r[i] != b->r[i]) { snprintf(m, sizeof m, "recompiler test %d: r%d %08lX vs %08lX", prog, i, (unsigned long)a->r[i], (unsigned long)b->r[i]); jlog(j, m); return 0; }
    const uint32_t *pa = &a->pc, *pb = &b->pc;
    static const char *nm[7] = { "pc", "pr", "sr", "gbr", "vbr", "mach", "macl" };
    for (int i = 0; i < 7; i++) if (pa[i] != pb[i]) { snprintf(m, sizeof m, "recompiler test %d: %s %08lX vs %08lX", prog, nm[i], (unsigned long)pa[i], (unsigned long)pb[i]); jlog(j, m); return 0; }
    for (uint32_t o = 0x7000; o < 0xA000; o++) if (ha[o] != hb[o]) { snprintf(m, sizeof m, "recompiler test %d: memory %05lX %02X vs %02X", prog, (unsigned long)o, ha[o], hb[o]); jlog(j, m); return 0; }
    return 1;
}
static void dump_prog(ds_jit *j, const uint8_t *h, uint32_t at, int nops) {
    char m[96];
    for (int i = 0; i < nops; i += 10) {
        int k = 0; k += snprintf(m + k, sizeof m - (size_t)k, "  %04X:", (unsigned)(at + (uint32_t)i * 2) & 0xFFFF);
        for (int q = i; q < nops && q < i + 10; q++) k += snprintf(m + k, sizeof m - (size_t)k, " %04X", (unsigned)rdh(h, at + (uint32_t)q * 2));
        jlog(j, m);
    }
}
int ds_jit_selftest(ds_jit *j) {
    if (!j) return 0;
    ds_sh2 *a = calloc(1, sizeof *a), *b = calloc(1, sizeof *b);
    uint8_t *ha = malloc(0x100000), *hb = malloc(0x100000), *lw = calloc(1, 0x100000), *lw2 = calloc(1, 0x100000), *ho = malloc(0x100000);
    ds_sh2 *b0 = calloc(1, sizeof *b0);
    int ok = 1, progs = 0;
    if (!a || !b || !ha || !hb || !lw || !lw2 || !ho || !b0) { free(lw2); free(a); free(b); free(ha); free(hb); free(lw); free(ho); free(b0); jlog(j, "recompiler test: no memory"); return 0; }
    static const uint16_t loop_prog[] = { 0xE10A, 0x7203, 0x4110, 0x8BFC, 0xB002, 0x6423, 0x7401, 0x001B, 0x7405, 0x000B, 0x6543 };
    for (int prog = 0; prog < 300 && ok; prog++) {
        memset(ha, 0, 0x100000);
        for (uint32_t o = 0x7000; o < 0xA000; o++) ha[o] = (uint8_t)rnd();
        const uint32_t at = 0x1000;
        int nops = 0;
        if (prog == 0) { for (int i = 0; i < 11; i++) { ha[at + i * 2] = (uint8_t)(loop_prog[i] >> 8); ha[at + i * 2 + 1] = (uint8_t)loop_prog[i]; } nops = 11; }
        else {
            nops = 20 + (int)(rnd() % 40);
            for (int i = 0; i < nops; i++) {
                uint32_t op = gen_op();
                if (i < nops - 4 && (rnd() & 7) == 0) {                          /* a forward branch now and then */
                    static const uint16_t br[] = { 0x8900, 0x8B00, 0x8D00, 0x8F00, 0xA000 };
                    uint32_t k = rnd() % 5, disp = rnd() % 2;
                    op = k == 4 ? (0xA000u | disp) : (br[k] | disp);
                    ha[at + i * 2] = (uint8_t)(op >> 8); ha[at + i * 2 + 1] = (uint8_t)op; i++;
                    op = gen_op();                                               /* the delay slot / next: never a branch */
                }
                ha[at + i * 2] = (uint8_t)(op >> 8); ha[at + i * 2 + 1] = (uint8_t)op;
            }
            ha[at + nops * 2] = 0x00; ha[at + nops * 2 + 1] = 0x1B;             /* sleep */
            ha[at + nops * 2 + 2] = 0x00; ha[at + nops * 2 + 3] = 0x09;
            ha[at + nops * 2 + 4] = 0x00; ha[at + nops * 2 + 5] = 0x1B;
        }
        memcpy(hb, ha, 0x100000);
        memset(a, 0, sizeof *a);
        for (int i = 0; i < 8; i++) a->r[i] = (i == 0) ? (rnd() & 0x3C) : rnd();
        for (int i = 8; i < 12; i++) a->r[i] = 0x06007800u + (uint32_t)(i - 8) * 0x400 + (rnd() & 0x1FC);
        if (prog % 3 == 1) { a->r[9] = (a->r[9] & 0xFFFF) | ((prog & 1) ? 0x00200000u : 0x20200000u); a->r[10] |= 0x20000000u; a->r[11] = 0x05C00000u | (a->r[11] & 0xFFFF); }   /* work RAM-L, the cache-through area, a chip */
        for (uint32_t o = 0x7000; o < 0xA000; o++) lw[o] = lw2[o] = (uint8_t)(o * 37 + (uint32_t)prog);
        a->r[12] = rnd(); a->r[13] = rnd(); a->r[14] = rnd(); a->r[15] = 0x06009F00u;
        a->pc = 0x06000000u + at; a->pr = rnd(); a->sr = (rnd() & 0x303) | 0xF0; a->gbr = 0x06008800u; a->vbr = 0x06000000u; a->mach = rnd(); a->macl = rnd();
        a->rd = t_rd; a->wr = t_wr; a->lwram = lw;
        *b = *a;
        a->hwram = ha; b->hwram = hb; b->lwram = lw2;
        ds_jit_attach(j, b);
        if (prog == 0) flush_all(j, 0); else drop_tabs(j);   /* blocks of earlier programs at the same address stay kept */
        memcpy(ho, hb, 0x100000); *b0 = *b;
        ds_sh2_run(a, 600);
        for (int g = 0; g < 600 && !b->sleeping && !b->error; ) g += ds_sh2_run(b, 600 - g);
        progs++;
        if (memcmp(lw + 0x7000, lw2 + 0x7000, 0x3000)) { jlog(j, "recompiler test: work RAM-L differs"); dump_prog(j, ha, at, nops + 1); ok = 0; }
        if (!cmp_state(j, a, b, ha, hb, prog)) { dump_prog(j, ha, at, nops + 1); ok = 0; }
        else if (a->error || b->error) { jlog(j, "recompiler test: a program stopped"); ok = 0; }
        else {   /* the same program "loaded again": its blocks must come back from the kept ones and give the same result */
            uint32_t r0 = j->reused;
            for (uint32_t o = 0x7000; o < 0xA000; o++) lw2[o] = (uint8_t)(o * 37 + (uint32_t)prog);
            drop_tabs(j); memcpy(hb, ho, 0x100000); *b = *b0; ds_jit_attach(j, b);
            for (int g = 0; g < 600 && !b->sleeping && !b->error; ) g += ds_sh2_run(b, 600 - g);
            if (!cmp_state(j, a, b, ha, hb, prog)) { jlog(j, "recompiler test: a kept block gave a different result"); dump_prog(j, ha, at, nops + 1); ok = 0; }
            else if (j->reused == r0 && j->keep) { jlog(j, "recompiler test: kept blocks were not used"); ok = 0; }
        }
    }
#if JIT_OK
    if (ok) {   /* speed test (system ticks a lap): which kinds of generated code cost what */
        static uint32_t dprof[32768];
        uint16_t pg[6][64]; int np[6] = { 0 };
        #define PUT(k, v) (pg[k][np[k]++] = (uint16_t)(v))
        #define BACK(k) do { int q_ = np[k]; PUT(k, 0x8B00 | ((uint32_t)(-(q_ + 2)) & 0xFF)); PUT(k, 0x001B); PUT(k, 0x0009); } while (0)
        PUT(0, 0x4110); PUT(0, 0x2822); BACK(0);                                          /* short loop: the wait check each lap */
        for (int q = 0; q < 14; q++) PUT(1, 0x0009); PUT(1, 0x4110); PUT(1, 0x2822); BACK(1);   /* long loop: a chain each lap */
        for (int q = 0; q < 14; q++) PUT(2, 0x0009); PUT(2, 0x4110); PUT(2, 0x2822); BACK(2);   /* the same, no chaining (C loop) */
        for (int q = 0; q < 14; q++) PUT(3, 0x332C); PUT(3, 0x4110); PUT(3, 0x2822); BACK(3);   /* long loop of adds */
        for (int q = 0; q < 14; q++) PUT(4, 0x6482); PUT(4, 0x4110); PUT(4, 0x2822); BACK(4);   /* long loop of loads (mov.l @r8,r4) */
        PUT(5, 0xB011); PUT(5, 0x0009); for (int q = 0; q < 12; q++) PUT(5, 0x0009); PUT(5, 0x4110); PUT(5, 0x2822); BACK(5);   /* a call + return each lap */
        pg[5][np[5]++] = 0x000B; pg[5][np[5]++] = 0x0009;                                  /* the routine: rts; nop (at +0x1C) */
        static const char *nm[6] = { "wait-check loop", "chained", "unchained", "+14 adds", "+14 loads", "call+rts" };
        char m[200]; int k = snprintf(m, sizeof m, "recompiler speed, ticks a lap:");
        const int iters = 20000;
        for (int t = 0; t < 6; t++) {
            memset(ha, 0, 0x100000); for (int q = 0; q < np[t]; q++) { ha[0x1000 + q * 2] = (uint8_t)(pg[t][q] >> 8); ha[0x1000 + q * 2 + 1] = (uint8_t)pg[t][q]; }
            ds_sh2 *x = b;
            memset(x, 0, sizeof *x); x->pc = 0x06001000u; x->r[1] = (uint32_t)iters; x->r[8] = 0x06008000u; x->r[15] = 0x06009F00u;
            x->sr = 0xF0; x->rd = t_rd; x->wr = t_wr; x->lwram = lw; x->hwram = ha; if (t == 2) x->prof = dprof;
            ds_jit_attach(j, x); flush_all(j, 0);   /* never rewound in the tests: new code only in fresh memory */
            uint64_t t0 = svcGetSystemTick();
            for (int g = 0; g < 100000000 && !x->sleeping && !x->error; ) g += ds_sh2_run(x, 1200);
            uint64_t tk = svcGetSystemTick() - t0;
            k += snprintf(m + k, sizeof m - (size_t)k, " %s %lu,", nm[t], (unsigned long)(tk / iters));
        }
        #undef PUT
        #undef BACK
        jlog(j, m);
    }
#endif
    flush_all(j, 0); j->blocks = 0; j->flushes = 0; j->invals = 0;
    free(a); free(b); free(ha); free(hb); free(lw); free(lw2); free(ho); free(b0);
    j->keep_used = 0; memset(j->keep_head, 0, sizeof j->keep_head); j->reused = 0;   /* nothing of the test is kept for the game */
    char m[80]; snprintf(m, sizeof m, "recompiler test: %d programs, %s", progs, ok ? "all the same as the interpreter" : "DIFFERENT: recompiler off");
    jlog(j, m);
    return ok;
}
