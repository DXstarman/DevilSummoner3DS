/* Native stand-ins for the movie (Cinepak) decoder's inner loops. Original code; included by ds_sh2.c only.
 *
 * The game's movie library (linked into OPENING.BIN, and maybe others) decodes each frame with three leaf routines: one turns a
 * codebook chunk (6-byte entries: four luma bytes, two signed chroma bytes) into 32-bit pixels through the game's own clamp table,
 * one fills a strip of a key frame with 4x4 blocks (one codebook entry stretched, "V1", or four entries, "V4", chosen by flag bits),
 * and one does the same for a frame that also keeps blocks from the last one (two flag bits a block). The Cinepak format itself
 * is public; the routines are recognised by a checksum of their code (no game code is kept here), and only when they are called.
 *
 * The stand-ins take over at the top of each routine's main loop and run whole rounds of it in C. A slice ends either where the
 * loop ends (pc then goes on to the routine's own code after the loop) or back at the top of the loop when the time slice is used
 * up, so interrupts come between rounds just as they could in the game's own loop. Every SH-2 register, the T bit and every store
 * end up exactly as the game's code leaves them there, and the instructions are counted as the interpreter counts them (a delayed
 * branch and its slot are one), so the timing does not change. ds_sat.c checks the first slices of each kind against the game's
 * own code (run by the interpreter) and switches a kind off if anything differs. */

/* CRC-32 (the usual polynomial), for recognising the routines */
static uint32_t nat_crc_tab[256];
static uint32_t nat_crc(const uint8_t *p, uint32_t n) {
    if (!nat_crc_tab[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t v = i; for (int k = 0; k < 8; k++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1; nat_crc_tab[i] = v; }
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) c = nat_crc_tab[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}

/* the routines: code length (up to their literals), checksum of that code and of its first 32 bytes */
static const struct { uint32_t len, crc, head; } nat_rt[NAT_ROUTINES] = {
    { 0x272, 0x920DB273u, 0x422CAAF3u },   /* the codebook routine */
    { 0x182, 0xD4884934u, 0x7E92E1A6u },   /* the key-frame strip routine */
    { 0x1B0, 0x57D14390u, 0x9D9426A2u },   /* the in-between strip routine */
};
/* the loops: which routine, where the top of the loop is and where the code after it starts (offsets in the routine) */
static const struct { int rt; uint32_t head, done; } nat_lp[NAT_KINDS] = {
    { 0, 0x044, 0x128 },   /* codebook, every entry given */
    { 0, 0x13C, 0x260 },   /* codebook, entries picked by flag bits */
    { 1, 0x054, 0x170 },   /* key-frame strip */
    { 2, 0x048, 0x19E },   /* in-between strip */
};

/* a call at the top level (not inside an interrupt): forget the loops armed before, and arm a routine's loops if this is it */
static void nat_on_call(ds_sh2 *c, uint32_t target) {
    c->nat_seen[0]++;
    if (c->exc_depth) { c->nat_seen[1]++; return; }
    c->nat_len = 0;
    if (c->nat_disable) return;
    uint8_t *p = fastp(c, target);
    if (!p || p[0] != 0x2F || p[1] != 0x86 || (target & 0xFFFFF) > 0xFFC00) return;
    c->nat_seen[2]++;
    uint32_t h = nat_crc(p, 32);
    if (h == nat_rt[0].head || h == nat_rt[1].head || h == nat_rt[2].head) { c->nat_seen[3]++; c->nat_last = target; }
    for (int r = 0; r < NAT_ROUTINES; r++) {
        if (h != nat_rt[r].head || nat_crc(p, nat_rt[r].len) != nat_rt[r].crc) continue;
        for (int k = 0; k < NAT_KINDS; k++) c->nat_pc[k] = nat_lp[k].rt == r ? target + nat_lp[k].head : 0;
        c->nat_base = target; c->nat_lo = target; c->nat_len = nat_rt[r].len;
        return;
    }
}
/* which armed loop starts at pc, or -1 */
static inline int nat_at(const ds_sh2 *c, uint32_t pc) {
    if (pc - c->nat_lo >= c->nat_len) return -1;
    for (int k = 0; k < NAT_KINDS; k++) if (c->nat_pc[k] == pc && !c->nat_off[k]) return k;
    return -1;
}

static inline uint32_t sb(ds_sh2 *c, uint32_t a) { return (uint32_t)(int32_t)(int8_t)rd8(c, a); }

/* n bytes of plain work RAM at a (words), or NULL: then the careful way, an access at a time. wr: only where no code was translated */
static inline uint8_t *nat_mem(ds_sh2 *c, uint32_t a, uint32_t n, int wr) {
    a &= ~3u;
    if (c->ran || c->wline || (a & 0xFFFFF) + n > 0x100000) return 0;
    uint8_t *p = fastp(c, a);
    if (p && wr && c->codemap) { uint32_t o = (uint32_t)(p - c->hwram); if (o < 0x100000 && (c->codemap[o >> 4] | c->codemap[(o + n - 1) >> 4])) return 0; }
    return p;
}
#define NW(p, k) (((uint32_t *)(void *)(p))[k])      /* a word as it lies in memory (both ends are big-endian: no swap) */

/* one codebook entry at r4 into four pixels at r5.. (r5 itself is not moved here; its stores are at r5, +4, +8, +12): the
 * registers as the game's code leaves them after its fourth pixel. k = the register holding 0x80000000 (8 or 12) */
static void nat_cb_entry(ds_sh2 *c, int k) {
    uint32_t *r = c->r, p = r[4], hi = r[k], tb = r[10];
    r[6] = sb(c, p + 5) * 2u;                         /* chroma: 2 x the second, 2 x the first, (first + 2 x second) / 2 */
    uint32_t u = sb(c, p + 4);
    r[9] = u * 2u;
    r[7] = (uint32_t)((int32_t)(u + r[6]) >> 1);
    uint8_t *ys = (p & 0xFFFFF) <= 0xFFFFC ? fastp(c, p) : 0, *dst = nat_mem(c, r[5], 16, 1), *ct = nat_mem(c, tb - 2048, 5120, 0);   /* y -/+ chroma: -508 .. 763 entries */
    if (ys && dst && ct && !(tb & 3)) {
        const uint32_t *T = (const uint32_t *)(void *)(ct + 2048); uint32_t y = 0, w = 0, g = 0; const int32_t rr = (int32_t)r[9], gg = (int32_t)r[7], bb = (int32_t)r[6];
        for (int j = 0; j < 4; j++) {
            y = ys[j];
            w = __builtin_bswap32(T[(int32_t)y + rr]) << 16;
            w |= (__builtin_bswap32(T[(int32_t)y - gg]) << 8) | hi;
            g = __builtin_bswap32(T[(int32_t)y + bb]); w |= g;
            NW(dst, j) = __builtin_bswap32(w);
        }
        c->wrote = 1; r[0] = (y + r[6]) << 2; r[1] = g; r[2] = w; r[3] = y;
        r[4] = p + 6; r[5] += 12;
        return;
    }
    for (int j = 0; j < 4; j++) {
        uint32_t y = rd8(c, p + (uint32_t)j);
        uint32_t w = rd32(c, tb + ((y + r[9]) << 2)) << 16;
        w |= (rd32(c, tb + ((y - r[7]) << 2)) << 8) | hi;
        r[0] = (y + r[6]) << 2; r[1] = rd32(c, tb + r[0]); w |= r[1];
        r[2] = w; r[3] = y;
        wr32(c, r[5] + (uint32_t)j * 4, w);
    }
    r[4] = p + 6;
    r[5] += 12;                                       /* the fourth store's address; the caller adds the last 4 */
}

/* codebook, every entry given: rounds of 113 (111 for the last) */
static int nat_cb_full(ds_sh2 *c, int budget) {
    uint32_t *r = c->r; int n = 0;
    for (;;) {
        nat_cb_entry(c, 8);
        int t = r[4] > r[13];
        r[5] += 4;
        if (t) { n += 111; c->sr |= 1; c->pc = c->nat_base + nat_lp[0].done; return n; }
        n += 113; c->sr &= ~1u;
        if (n >= budget) { c->pc = c->nat_pc[0]; return n; }
    }
}
/* the next 32 flag bits, big-endian at r4 (or r7): the registers as the game's code leaves them */
static void nat_flags(ds_sh2 *c, int src, int dst, int cnt, uint32_t cntv) {
    uint32_t *r = c->r, p = r[src];
    uint32_t b0 = rd8(c, p), b1 = rd8(c, p + 1), b2 = rd8(c, p + 2), b3 = rd8(c, p + 3);
    r[cnt] = cntv;
    uint32_t v = b0 << 24 | b1 << 16 | b2 << 8 | b3;
    r[dst] = v; r[1] = b3; r[src] = p + 4;
    if (dst == 8) r[2] = v & ~0xFFu;                  /* the codebook routine builds it in r8 with r2 as the helper */
}
/* codebook, entries picked by flag bits (r8, r11 bits left) */
static int nat_cb_pick(ds_sh2 *c, int budget) {
    uint32_t *r = c->r; int n = 0;
    for (;;) {
        if (r[11] == 0) { nat_flags(c, 4, 8, 11, 32); n += 25; } else n += 2;
        if ((int32_t)r[8] >= 0) { r[1] = r[4]; r[5] += 16; n += 4; }                  /* not given: kept */
        else { nat_cb_entry(c, 12); r[5] += 4; n += 110; }
        r[8] <<= 1;
        int t = r[4] > r[13];
        r[11] -= 1;
        if (t) { n += 3; c->sr |= 1; c->pc = c->nat_base + nat_lp[1].done; return n; }
        n += 5; c->sr &= ~1u;
        if (n >= budget) { c->pc = c->nat_pc[1]; return n; }
    }
}

/* one 4x4 block from four codebook entries (V4): rows at r9, r4, r6, r8, each moved on by 16 */
static void nat_v4(ds_sh2 *c) {
    uint32_t *r = c->r, w[4];
    /* entry by entry in the game's order: its index, its four words, then its stores (top-left, top-right, bottom-left,
     * bottom-right quarter of the block) */
    uint8_t *d0 = nat_mem(c, r[9], 16, 1), *d1 = nat_mem(c, r[4], 16, 1), *d2 = nat_mem(c, r[6], 16, 1), *d3 = nat_mem(c, r[8], 16, 1), *ix = (r[7] & 0xFFFFF) <= 0xFFFFC ? fastp(c, r[7]) : 0;
    if (d0 && d1 && d2 && d3 && ix) {
        uint8_t *s0[4]; int q = 0;
        for (; q < 4; q++) { uint32_t ea = r[13] + ((uint32_t)(int32_t)(int8_t)ix[q] << 2); uint8_t *t = nat_mem(c, ea, 4, 0); if (!t || !(s0[q] = nat_mem(c, (uint32_t)t[0] << 24 | (uint32_t)t[1] << 16 | (uint32_t)t[2] << 8 | t[3], 16, 0))) break; }
        if (q == 4) {
            for (q = 0; q < 4; q++) {
                uint32_t a = NW(s0[q], 0), b = NW(s0[q], 1), x = NW(s0[q], 2), y = NW(s0[q], 3); int o = (q & 1) * 2; uint8_t *t = q < 2 ? d0 : d2, *u = q < 2 ? d1 : d3;
                NW(t, o) = a; NW(t, o + 1) = b; NW(u, o) = x; NW(u, o + 1) = y;
                if (q == 3) { r[0] = __builtin_bswap32(x); r[1] = __builtin_bswap32(y); }
            }
            c->wrote = 1; r[7] += 4; r[9] += 16; r[4] += 16; r[6] += 16; r[8] += 16;
            return;
        }
    }
    static const uint8_t ra[4] = { 9, 9, 6, 6 }, rb[4] = { 4, 4, 8, 8 }, ox[4] = { 0, 8, 0, 8 };
    for (int q = 0; q < 4; q++) {
        uint32_t a = rd32(c, r[13] + (sb(c, r[7]) << 2)); r[7]++;
        for (int k = 0; k < 4; k++) w[k] = rd32(c, a + (uint32_t)k * 4);
        wr32(c, r[ra[q]] + ox[q], w[0]); wr32(c, r[ra[q]] + ox[q] + 4, w[1]); wr32(c, r[rb[q]] + ox[q], w[2]); wr32(c, r[rb[q]] + ox[q] + 4, w[3]);
    }
    r[0] = w[2]; r[1] = w[3];
    r[9] += 16; r[4] += 16; r[6] += 16; r[8] += 16;
}
/* one 4x4 block from one codebook entry, each pixel doubled (V1) */
static void nat_v1(ds_sh2 *c) {
    uint32_t *r = c->r;
    r[0] = c->mach;
    uint32_t a = rd32(c, r[0] + (sb(c, r[7]) << 2)); r[7]++;
    { uint8_t *e = nat_mem(c, a, 16, 0), *d0 = nat_mem(c, r[9], 16, 1), *d1 = nat_mem(c, r[4], 16, 1), *d2 = nat_mem(c, r[6], 16, 1), *d3 = nat_mem(c, r[8], 16, 1);
      if (e && d0 && d1 && d2 && d3) {
        uint32_t p = NW(e, 0), q = NW(e, 1), x = NW(e, 2), y = NW(e, 3);
        NW(d0, 0) = p; NW(d0, 1) = p; NW(d0, 2) = q; NW(d0, 3) = q; NW(d1, 0) = p; NW(d1, 1) = p; NW(d1, 2) = q; NW(d1, 3) = q;
        NW(d2, 0) = x; NW(d2, 1) = x; NW(d2, 2) = y; NW(d2, 3) = y; NW(d3, 0) = x; NW(d3, 1) = x; NW(d3, 2) = y; NW(d3, 3) = y;
        c->wrote = 1; r[1] = a + 12; r[3] = __builtin_bswap32(y);
        r[9] += 16; r[4] += 16; r[6] += 16; r[8] += 16;
        return;
      } }
    uint32_t w0 = rd32(c, a), w1 = rd32(c, a + 4), w2 = rd32(c, a + 8), w3 = rd32(c, a + 12);
    wr32(c, r[9], w0); wr32(c, r[9] + 4, w0); wr32(c, r[4], w0); wr32(c, r[4] + 4, w0);
    wr32(c, r[9] + 8, w1); wr32(c, r[9] + 12, w1); wr32(c, r[4] + 8, w1); wr32(c, r[4] + 12, w1);
    wr32(c, r[6], w2); wr32(c, r[6] + 4, w2); wr32(c, r[8], w2); wr32(c, r[8] + 4, w2);
    wr32(c, r[6] + 8, w3); wr32(c, r[6] + 12, w3); wr32(c, r[8] + 8, w3); wr32(c, r[8] + 12, w3);
    r[1] = a + 12; r[3] = w3;
    r[9] += 16; r[4] += 16; r[6] += 16; r[8] += 16;
}
/* the end of a row of blocks (both strip routines): 1 = the strip is done (pc set), 0 = on to the next row (back at the top),
 * 2 = a row of no blocks (pc set to the routine's own code) */
static int nat_row_end(ds_sh2 *c, int k, int *n) {
    uint32_t *r = c->r;
    r[9] += r[11]; r[4] += r[11]; r[6] += r[11]; r[12] -= 1;
    int t = r[12] == 0;
    r[8] += r[11];
    if (t) { *n += 6; c->sr |= 1; c->pc = c->nat_base + nat_lp[k].done; return 1; }
    r[10] = r[14];
    if (!r[10]) { *n += 12; c->sr |= 1; c->pc = c->nat_base + nat_lp[k].done - 0x12; return 2; }   /* (never seen) */
    *n += 11; c->sr &= ~1u;
    return 0;
}
/* key-frame strip: flag bit 1 = V4, 0 = V1 (r2 the bits, r5 bits left, r10 blocks left in the row, r12 rows left) */
static int nat_key(ds_sh2 *c, int budget) {
    uint32_t *r = c->r; int n = 0;
    for (;;) {
        if (r[5] == 0) { nat_flags(c, 7, 2, 5, 32); n += 19; } else n += 2;
        if ((int32_t)r[2] < 0) { r[0] = c->mach; nat_v4(c); n += 64; }
        else { nat_v1(c); n += 41; }
        r[2] <<= 1; r[10] -= 1;
        int t = r[10] == 0;
        r[5] -= 1;
        if (t) { n += 5; int e = nat_row_end(c, 2, &n); if (e) return n; }
        else { n += 7; c->sr &= ~1u; }
        if (n >= budget) { c->pc = c->nat_pc[2]; return n; }
    }
}
/* in-between strip: flag bit 0 = keep the block, 1 = coded, then 1 = V4, 0 = V1 */
static int nat_inter(ds_sh2 *c, int budget) {
    uint32_t *r = c->r; int n = 0;
    for (;;) {
        if (r[5] == 0) { nat_flags(c, 7, 2, 5, 32); n += 19; } else n += 2;
        if ((int32_t)r[2] >= 0) { r[9] += 16; r[4] += 16; r[6] += 16; r[8] += 16; n += 6; }
        else {
            r[5] -= 1; r[2] <<= 1;
            if (r[5] != 0) n += 4;
            else { nat_flags(c, 7, 2, 5, 32); n += 20; }
            if ((int32_t)r[2] < 0) { r[0] = c->mach; nat_v4(c); n += 66; }
            else { nat_v1(c); n += 43; }
        }
        r[2] <<= 1; r[10] -= 1;
        int t = r[10] == 0;
        r[5] -= 1;
        if (t) { n += 4; int e = nat_row_end(c, 3, &n); if (e) return n; }
        else { n += 6; c->sr &= ~1u; }
        if (n >= budget) { c->pc = c->nat_pc[3]; return n; }
    }
}
int ds_sh2_nat_slice(ds_sh2 *c, int k, int budget) {
    int n = k == 0 ? nat_cb_full(c, budget) : k == 1 ? nat_cb_pick(c, budget) : k == 2 ? nat_key(c, budget) : nat_inter(c, budget);
    c->nat_runs[k]++; c->nat_insns += (uint32_t)n;
    return n;
}
/* the game's own code for exactly n counted instructions, through the interpreter, no interrupts (for the check) */
void ds_sh2_steps(ds_sh2 *c, int n) {
    int i = 0;
    while (i < n && !c->error) {
        uint32_t pc = c->pc, op = fetch16(c, pc);
        c->pc = pc + 2; exec(c, op, pc); i++;
        if (c->extra) { i += c->extra; c->extra = 0; }
    }
}
/* the dispatch: a slice of an armed loop, natively (or checked against the game's code, while the check wants more) */
static inline int nat_run(ds_sh2 *c, int k, int budget) {
    if (c->nat_check && c->nat_vleft[k] > 0) return c->nat_check(c->bus, c, k, budget);
    return ds_sh2_nat_slice(c, k, budget);
}
