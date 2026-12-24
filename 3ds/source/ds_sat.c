/* Saturn machine stand-in around the game's program. Original code, from public descriptions of the Saturn's memory map and chips.
 * Where something is a guess it says so; the test screen shows every unknown call so it can be filled in. */
#include "ds_sat.h"
#include "ds_bup.h"
#include <time.h>
#include "ds_vdp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
/* real-time sound: the main side takes the sound lock whenever it touches the 68000 or the SCSP registers (sound RAM is shared
 * without it, as on the Saturn) */
#define SND_LOCK(s) do { if ((s)->snd_ext) (s)->snd_lock((s)->snd_lock_ctx, 1); } while (0)
#define SND_UNLOCK(s) do { if ((s)->snd_ext) (s)->snd_lock((s)->snd_lock_ctx, 0); } while (0)
static int nat_check(void *bus, ds_sh2 *c, int k, int budget);   /* below: the movie decoder stand-ins' check */

#define INSN_PER_LINE 1200          /* about 19 million instructions a second / 15734 lines (STAND-IN pace): the SH-2 runs at 28.6 MHz but loses clocks to memory waits and multi-clock instructions; one instruction a clock (1820) overstated it and made busy scenes (the Atlus logo) half again as costly to run. The movie freezes were the wait-loop check, not this. */
#define LINES 263
#define VBLANK_LINE 224
#define VEC_TRAP  0xA00u            /* vector v points at 0xA00 + 2v: runs the BIOS-style call of the game's routine (it ends with rts) */
#define RET_TRAP  0xC00u            /* the routine returns here: restore and rte */
#define RET_TRAPF 0xC02u            /* same, after a full register save (SYS_SETSINT) */
#define RET_TRAPM 0xC04u            /* same, then the SCU mask saved on entry is put back (SYS_SETUINT routines of SCU interrupts) */
#define SLAVE_SP  0x06001000u       /* STAND-IN: where the slave's stack starts (the BIOS's own choice is not known) */
#define SLAVE_VBR 0x06000400u
#define BUP_TRAP  0xD00u            /* the backup library: function n (as the library numbers them, 1..10) is at BUP_TRAP + 4n */
#define DUMMY_FN  0x06000900u       /* rts; nop */
#define RTE_FN    0x06000910u       /* rte; nop */
#define GFS_NAMETOID 0x06010ACCu    /* the game's file library (found from load_file 0x0600E934) */
#define GFS_LOAD     0x06010EB4u

static void logf_(ds_sat *s, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int i = s->logn++ % 12; vsnprintf(s->log[i], sizeof s->log[i], fmt, ap);
    if (s->logfile && s->logfile_n < 5000) { s->logfile_n++; fprintf((FILE *)s->logfile, "f%u l%d %s\n", (unsigned)s->frame, s->line, s->log[i]); if (s->frame < 2) fflush((FILE *)s->logfile); }   /* flushed by the test screen, not per line (SD writes are slow); at start-up at once (a crash there keeps what came before) */
    va_end(ap);
}
void ds_sat_logf(ds_sat *s, const char *fmt, ...) {
    char buf[96]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    logf_(s, "%s", buf);
}
const char *ds_sat_log_line(const ds_sat *s, int i) { if (i >= s->logn || i >= 12) return ""; return s->log[(s->logn - 1 - i) % 12]; }

static inline uint32_t ld(const uint8_t *p, int size) {
    return size == 1 ? p[0] : size == 2 ? (uint32_t)(p[0] << 8 | p[1]) : (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static inline void st(uint8_t *p, uint32_t v, int size) {
    if (size == 1) p[0] = (uint8_t)v;
    else if (size == 2) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
    else { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
}

/* ---- interrupts (SCU): bit k = vector 0x40 + k ---- */
static const int scu_level[32] = { 15, 14, 13, 12, 11, 10, 9, 8, 8, 6, 6, 5, 3, 2, 0, 0,   7, 7, 7, 7, 4, 4, 4, 4, 1, 1, 1, 1, 1, 1, 1, 1 };   /* bits 16-31: the A-bus (external) interrupts; 16 = the CD block */
static void irq_update(ds_sat *s) {
    uint32_t p = s->ist & ~(s->ims & 0x3FFF) & 0xFFFF3FFF;
    if (s->ims & 0x8000) p &= 0x3FFF;                                /* A-bus interrupts masked */
    int best = -1, lv = 0;
    for (int k = 0; k < 32; k++) if ((p >> k) & 1 && scu_level[k] > lv) { lv = scu_level[k]; best = k; }
    s->cpu.irq_level = best < 0 ? 0 : lv; s->cpu.irq_vector = best < 0 ? 0 : 0x40 + best;
}
static void irq_raise(ds_sat *s, int bit) { s->ist |= 1u << bit; irq_update(s); }
static void irq_ack(void *bus, ds_sh2 *c) { ds_sat *s = bus; if (c->irq_vector >= 0x40) s->ist &= ~(1u << (c->irq_vector - 0x40)); irq_update(s); }

/* ---- SMPC (system manager): commands, the pad ---- */
static void smpc_pad(ds_sat *s) {
    uint16_t v = (uint16_t)~s->pad;
    s->smpc_oreg[0] = 0xF1; s->smpc_oreg[1] = 0x02;              /* port 1: one standard pad, 2 bytes */
    s->smpc_oreg[2] = (uint8_t)(v >> 8); s->smpc_oreg[3] = (uint8_t)(v | 0x07);
    s->smpc_oreg[4] = 0xF0;                                      /* port 2: nothing */
    s->smpc_sr = 0xC0;                                           /* peripheral data, first and last */
}
static void smpc_command(ds_sat *s, uint8_t cmd) {
    s->smpc_oreg[31] = cmd;
    switch (cmd) {
    case 0x10:                                                   /* INTBACK */
        if (s->smpc_ireg[0] & 1) {                               /* status first */
            memset(s->smpc_oreg, 0, 31);
            s->smpc_oreg[0] = 0x80;                              /* clock set */
            { time_t t = time(NULL); struct tm *q = localtime(&t);      /* the machine's own clock (the 3DS's) */
              if (q) { int y = q->tm_year + 1900;
                s->smpc_oreg[1] = (uint8_t)(y / 1000 << 4 | y / 100 % 10); s->smpc_oreg[2] = (uint8_t)(y / 10 % 10 << 4 | y % 10); s->smpc_oreg[3] = (uint8_t)(q->tm_wday << 4 | (q->tm_mon + 1));
                s->smpc_oreg[4] = (uint8_t)(q->tm_mday / 10 << 4 | q->tm_mday % 10); s->smpc_oreg[5] = (uint8_t)(q->tm_hour / 10 << 4 | q->tm_hour % 10);
                s->smpc_oreg[6] = (uint8_t)(q->tm_min / 10 << 4 | q->tm_min % 10); s->smpc_oreg[7] = (uint8_t)(q->tm_sec / 10 << 4 | q->tm_sec % 10); } }
            s->smpc_oreg[9] = 0x01;                              /* area: Japan */
            s->smpc_oreg[10] = 0x34; s->smpc_oreg[11] = 0x00;
            s->smpc_sr = 0x40 | ((s->smpc_ireg[1] & 8) ? 0x20 : 0) | 0x0F;
            s->smpc_cont = (s->smpc_ireg[1] & 8) != 0;
        } else if (s->smpc_ireg[1] & 8) smpc_pad(s);
        irq_raise(s, 7);
        break;
    case 0x00: case 0x02: case 0x03: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0E: case 0x0F: case 0x16: case 0x17: case 0x19: case 0x1A:
        if (cmd == 0x02) {                                       /* SSHON: the slave starts at the address the game left at 0x06000250 */
            uint32_t pc = ld(s->hwram + 0x250, 4);
            ds_sh2_reset(&s->slave, pc, SLAVE_SP); s->slave.vbr = SLAVE_VBR; memset(s->onchip2, 0, sizeof s->onchip2);
            s->slave_on = 1; logf_(s, "slave CPU on at %08X", (unsigned)pc);
        }
        if (cmd == 0x03) { s->slave_on = 0; logf_(s, "slave CPU off"); }
        if (cmd == 0x06) {                                       /* SNDON: the 68000 starts from the vectors at sound RAM 0 */
            SND_LOCK(s); ds_m68k_reset(&s->snd); s->snd_on = 1; SND_UNLOCK(s);
            logf_(s, "sound CPU on: pc %06X sp %06X", (unsigned)s->snd.pc, (unsigned)s->snd.a[7]);
        }
        if (cmd == 0x07) { SND_LOCK(s); s->snd_on = 0; SND_UNLOCK(s); logf_(s, "sound CPU off"); }
        break;
    default: logf_(s, "SMPC command %02X", cmd); break;
    }
    s->smpc_sf = 0;
}

/* ---- SH-2 on-chip: the divider and the DMA controller ---- */
#define OC(s) ((s)->cur ? (s)->onchip2 : (s)->onchip)
static void divu(ds_sat *s, int long_div) {
    uint8_t *o = OC(s) + 0x100;
    int32_t dvsr = (int32_t)ld(o + 0x00, 4);
    if (!long_div) {
        int32_t dvd = (int32_t)ld(o + 0x04, 4);
        if (dvsr == 0 || (dvd == INT32_MIN && dvsr == -1)) { st(o + 0x08, ld(o + 0x08, 4) | 1, 4); st(o + 0x14, dvd < 0 ? 0x80000000u : 0x7FFFFFFFu, 4); st(o + 0x10, 0, 4); }
        else { st(o + 0x14, (uint32_t)(dvd / dvsr), 4); st(o + 0x10, (uint32_t)(dvd % dvsr), 4); }
    } else {
        int64_t dvd = (int64_t)((uint64_t)ld(o + 0x10, 4) << 32 | ld(o + 0x14, 4));
        if (dvsr == 0) { st(o + 0x08, ld(o + 0x08, 4) | 1, 4); st(o + 0x14, dvd < 0 ? 0x80000000u : 0x7FFFFFFFu, 4); }
        else {
            int64_t q = dvd / dvsr, r = dvd % dvsr;
            if (q > INT32_MAX || q < INT32_MIN) { st(o + 0x08, ld(o + 0x08, 4) | 1, 4); q = q < 0 ? INT32_MIN : INT32_MAX; }
            st(o + 0x14, (uint32_t)q, 4); st(o + 0x10, (uint32_t)r, 4);
        }
    }
    st(o + 0x04, ld(o + 0x14, 4), 4); st(o + 0x1C, ld(o + 0x14, 4), 4); st(o + 0x18, ld(o + 0x10, 4), 4);
}
/* ---- DMA between plain memories (work RAM, VDP1 / VDP2 VRAM, colour RAM, sound RAM: big-endian bytes with no side effects on
 * write) is a straight byte copy: the same bytes land in the same places as the unit-by-unit loop, only faster. A store into
 * work RAM-H still drops recompiled code there. Anything else (registers, the CD port), an overlap that a forward copy would
 * repeat, or the cache model / write watch being on: the unit-by-unit loop. */
static uint8_t *dma_mem(ds_sat *s, uint32_t a, uint32_t *room, int *kind) {
    if ((a >> 29) > 1) return NULL;
    uint32_t p = a & 0x1FFFFFFF; *kind = 0;
    if (p >= 0x06000000) { *kind = 1; *room = 0x100000 - (p & 0xFFFFF); return s->hwram + (p & 0xFFFFF); }
    if ((p & 0xFFF00000) == 0x00200000) { *room = 0x100000 - (p & 0xFFFFF); return s->lwram + (p & 0xFFFFF); }
    if (p >= 0x05A00000 && p < 0x05B00000) { *kind = 2; *room = 0x80000 - (p & 0x7FFFF); return s->sndram + (p & 0x7FFFF); }
    if (p >= 0x05C00000 && p < 0x05C80000) { *kind = 3; *room = 0x80000 - (p & 0x7FFFF); return s->vdp1vram + (p & 0x7FFFF); }
    if (p >= 0x05C80000 && p < 0x05D00000) { *room = 0x40000 - (p & 0x3FFFF); return s->vdp1fb + (p & 0x3FFFF); }
    if (p >= 0x05E00000 && p < 0x05F00000) { *kind = 4; *room = 0x80000 - (p & 0x7FFFF); return s->vdp2vram + (p & 0x7FFFF); }
    if (p >= 0x05F00000 && p < 0x05F80000) { *room = 0x1000 - (p & 0xFFF); return s->cram + (p & 0xFFF); }
    return NULL;
}
/* copies up to bytes from src to dst while both are plain memory, in whole units of g bytes; returns how many it copied */
static uint32_t dma_fast(ds_sat *s, uint32_t src, uint32_t dst, uint32_t bytes, uint32_t g) {
    if (s->cpu.ran || s->slave.ran || s->cpu.wline) return 0;
    uint32_t done = 0;
    while (done < bytes) {
        uint32_t rs, rdm; int ks, kd;
        uint8_t *ps = dma_mem(s, src + done, &rs, &ks), *pd = dma_mem(s, dst + done, &rdm, &kd);
        if (!ps || !pd) break;
        uint32_t n = bytes - done; if (n > rs) n = rs; if (n > rdm) n = rdm;
        n -= n % g;
        if (!n || (pd > ps && pd < ps + n)) break;
        memmove(pd, ps, n);
        uint32_t d0 = dst + done;
        if (kd == 1) for (uint32_t l = (d0 & 0xFFFFF) >> 4, le = ((d0 + n - 1) & 0xFFFFF) >> 4; ; l++) { ds_sh2_code_written(&s->cpu, l << 4); if (l == le) break; }
        if (kd == 3 || kd == 4) { uint8_t *dm = kd == 3 ? s->d1dirty : s->d2dirty; for (uint32_t pg = (d0 & 0x7FFFF) >> 12, pe = ((d0 + n - 1) & 0x7FFFF) >> 12; ; pg = (pg + 1) & 127) { dm[pg] = 1; if (pg == pe) break; } }
        if (kd == 2 && s->snd_ext) for (uint32_t pg = ((d0 & 0x7FFFF) >> 12); pg <= (((d0 + n - 1) & 0x7FFFF) >> 12) && pg < 128; pg++) s->snd_wtime[pg] = s->game_smp | 1;
        done += n;
    }
    s->dma_fast += done;
    return done;
}
static void dmac(ds_sat *s, int ch) {
    uint8_t *o = OC(s) + 0x180 + ch * 0x10;
    uint32_t chcr = ld(o + 0x0C, 4), dmaor = ld(OC(s) + 0x1B0, 4);
    if (!(chcr & 1) || (chcr & 2) || !(dmaor & 1) || !(chcr & 0x200)) return;   /* enabled, not done, master on, auto request */
    uint32_t src = ld(o, 4), dst = ld(o + 4, 4), n = ld(o + 8, 4) & 0xFFFFFF; if (!n) n = 0x1000000;
    int ts = (chcr >> 10) & 3, sz = ts == 0 ? 1 : ts == 1 ? 2 : 4, units = ts == 3 ? 4 : 1;
    int sm = (chcr >> 12) & 3, dm = (chcr >> 14) & 3;
    s->in_dma++;
    uint32_t i = 0;
    if (sm == 1 && dm == 1) {   /* both counting up: a straight copy as far as plain memory goes */
        uint32_t ub = (uint32_t)(sz * units), nb = n > 0xFFFFFFFFu / ub ? 0 : n * ub, k = nb ? dma_fast(s, src, dst, nb, ub) : 0;
        i = k / ub; src += k; dst += k;
    }
    s->dma_slow += (n - i) * (uint32_t)(sz * units);
    for (; i < n; i++) for (int u = 0; u < units; u++) {
        ds_sat_wr(s, dst, ds_sat_rd(s, src, sz), sz);
        if (sm == 1) src += sz; else if (sm == 2) src -= sz;
        if (dm == 1) dst += sz; else if (dm == 2) dst -= sz;
    }
    s->in_dma--;
    st(o, src, 4); st(o + 4, dst, 4); st(o + 8, 0, 4); st(o + 0x0C, chcr | 2, 4);
}

/* ---- SCU DMA (levels 0..2) ---- */
static void scu_dma(ds_sat *s, int lv) {
    uint8_t *g = s->scureg + lv * 0x20;
    uint32_t md = ld(g + 0x14, 4), ad = ld(g + 0x0C, 4);
    int radd = (ad >> 8) & 1 ? 4 : 0, wadd = (ad & 7) ? 1 << (ad & 7) : 0;
    uint32_t tab = ld(g + 0x04, 4);
    s->in_dma++;
    for (int guard = 0; guard < 4096; guard++) {
        uint32_t src, dst, cnt; int last = 1;
        if (md & 0x01000000) { cnt = ds_sat_rd(s, tab, 4); dst = ds_sat_rd(s, tab + 4, 4); src = ds_sat_rd(s, tab + 8, 4); last = (src >> 31) & 1; src &= 0x07FFFFFF; tab += 12; }
        else { src = ld(g, 4); dst = ld(g + 4, 4); cnt = ld(g + 8, 4); }
        cnt &= lv == 0 ? 0xFFFFF : 0xFFF; if (!cnt) cnt = lv == 0 ? 0x100000 : 0x1000;
        int bbus = (dst & 0x0FFFFFFF) >= 0x05A00000 && (dst & 0x0FFFFFFF) < 0x06000000;
        uint32_t i = 0;
        if (radd == 4 && wadd == (bbus ? 2 : 4)) {   /* both counting up by a word: a straight copy as far as plain memory goes */
            uint32_t k = dma_fast(s, src, dst, (cnt + 3) & ~3u, 4);
            i = k; src += k; dst += k;
        }
        s->dma_slow += cnt > i ? cnt - i : 0;
        for (; i < cnt; i += 4) {
            uint32_t v = ds_sat_rd(s, src, 4); src += radd;
            if (bbus) { ds_sat_wr(s, dst, v >> 16, 2); dst += wadd; ds_sat_wr(s, dst, v & 0xFFFF, 2); dst += wadd; }
            else { ds_sat_wr(s, dst, v, 4); dst += wadd ? wadd : 0; }
        }
        if (!(md & 0x01000000)) { st(g, src, 4); st(g + 4, dst, 4); }
        if (last) break;
    }
    s->in_dma--;
    irq_raise(s, lv == 0 ? 11 : lv == 1 ? 10 : 9);
}

/* ---- the CD block: the file library stand-in reads the disc directly, so this only answers "ready" (STAND-IN) ---- */
static uint32_t cd_rd(ds_sat *s, uint32_t off, int size) {
    uint32_t v = s->cdb ? ds_cdb_rd(s->cdb, off, size) : 0;
    /* a CPU reading the drive's status flags (HIRQ) over and over with nothing changing is waiting for the drive (the game's
     * library polls for "new sector" at 0x060161CC): end that CPU's work for this line, as the SH-2's own wait-loop check does.
     * Only time spent waiting is skipped; the game sees the same flags at the same moments (timing STAND-IN for the busy wait). */
    if ((off & 0x3C) == 0x08 && off < 0x8000) {
        if (v == s->cd_poll_v) { if (++s->cd_poll_n >= 4) { (s->cur ? &s->slave : &s->cpu)->idle_hint = 1; s->cd_poll_n = 0; }   /* only the CPU that is polling (the other may be working) */ }
        else { s->cd_poll_v = v; s->cd_poll_n = 0; }
    }
    return v;
}
static void cd_log(void *ctx, const char *m) { logf_((ds_sat *)ctx, "%s", m); }

/* ---- the SCSP (sound chip): its timers and interrupts. The 32 voices' registers are only stored (no audio from this path yet).
 * Common registers (offsets from 0x25B00000, or 0x100000 for the 68000): 0x418/0x41A/0x41C timers A/B/C (bits 8-10 prescale, 0-7 count),
 * 0x41E SCIEB / 0x420 SCIPD / 0x422 SCIRE (the 68000's interrupts), 0x424..0x428 SCILV0-2 (their levels),
 * 0x42A MCIEB / 0x42C MCIPD / 0x42E MCIRE (the main CPU's, through the SCU's sound request). Pending bits: 5 = CPU, 6/7/8 = timers A/B/C, 10 = sample. ---- */
static uint16_t scsp_w(const ds_sat *s, uint32_t off) { return (uint16_t)ld(s->scsp + (off & 0xFFE), 2); }
static void scsp_irq(ds_sat *s) {
    uint32_t p = s->scipd & scsp_w(s, 0x41E);
    int lv = 0;
    for (int b = 0; b < 11; b++) if (p >> b & 1) {
        int bb = b < 7 ? b : 7;
        int l = (scsp_w(s, 0x424) >> bb & 1) | (scsp_w(s, 0x426) >> bb & 1) << 1 | (scsp_w(s, 0x428) >> bb & 1) << 2;
        if (l > lv) lv = l;
    }
    s->snd.ipl = lv;
    int mc = (s->mcipd & scsp_w(s, 0x42A)) != 0;
    if (mc && !s->mc_raised) { if (s->snd_ext) s->mc_req = 1; else irq_raise(s, 6); }   /* SCU sound request (real-time sound: passed to the main side) */
    s->mc_raised = mc;
}
static uint32_t scsp_rd(ds_sat *s, uint32_t off, int size, int main) {
    off &= 0xFFF;
    if ((off & 0xFFE) == 0x420) { uint8_t t[2] = { (uint8_t)(s->scipd >> 8), (uint8_t)s->scipd }; return size == 1 ? t[off & 1] : s->scipd; }
    if ((off & 0xFFE) == 0x42C) { uint8_t t[2] = { (uint8_t)(s->mcipd >> 8), (uint8_t)s->mcipd }; return size == 1 ? t[off & 1] : s->mcipd; }
    if ((off & 0xFFE) == 0x408) {                                 /* the voice monitor: the chosen voice's call address (bits 12-15 of its place) */
        uint16_t w = scsp_w(s, 0x408); int sl = (w >> 11) & 31;
        uint16_t r = (uint16_t)(w & 0xF800);
        /* both CPUs see the place in the game's own time (the sound CPU too: its driver copies it to sound RAM, where the movie player
         * takes it as its clock; in real time it ran ahead of the disc whenever the game ran under 100%, and the movie stopped to rebuffer).
         * Only the speakers follow real time. Read as 32 bits (one load: core 0 moves it while core 1 reads). */
        const ds_vox *vx = s->snd_ext ? &s->voxg[sl] : &s->vox[sl];
        if (__atomic_load_n(&vx->on, __ATOMIC_RELAXED)) r |= (uint16_t)((((uint32_t)vx->pos >> 22) & 15) << 7);      /* EG 0 (loudest), SGC 0: STAND-IN, no envelope yet */
        else r |= (uint16_t)(3 << 5 | 0x1F);                                          /* released and silent */
        s->mon_reads++; if (main) s->mon_last = r;
        return size == 1 ? (off & 1 ? (r & 0xFF) : (uint32_t)(r >> 8)) : r;
    }
    return ld(s->scsp + off, size);
}
static int32_t atk_to_att(int32_t att);
static uint8_t snd_kb[32];                  /* the KYONB last applied to each voice (not in save states: taken from the registers after a load) */
static uint32_t snd_touch;                  /* voices given a new sample address since their last key-on */
uint32_t ds_snd_ghost, ds_snd_rekey, ds_snd_fm, ds_snd_noise;   /* for the log: key-ons not repeated, FM key-ons, noise key-ons */
static uint16_t snd_klog[64][8]; static volatile uint32_t snd_kw; static uint32_t snd_kr;   /* the first key-ons of each FM / noise kind, for the log */
static volatile int dsp_dirty = 1;
extern int16_t *ds_aud_cap; extern uint32_t ds_aud_capn, ds_aud_keyn; extern uint16_t ds_aud_key[256][10];
static void scsp_wr(ds_sat *s, uint32_t off, uint32_t v, int size) {
    off &= 0xFFF;
    if (off >= 0x700 && off < 0xC00) { if (ld(s->scsp + off, size) != (size == 1 ? v & 255 : size == 2 ? v & 65535 : v)) { st(s->scsp + off, v, size); if (off < 0x780 || off >= 0x800) dsp_dirty = 1; } return; }   /* the effect processor's program */
    uint32_t w = off & 0xFFE;
    uint16_t val;
    if (size == 1) { uint8_t t[2]; st(t, scsp_w(s, w), 2); t[off & 1] = (uint8_t)v; val = (uint16_t)(t[0] << 8 | t[1]); }
    else val = (uint16_t)v;
    if (size == 4) { scsp_wr(s, off, v >> 16, 2); scsp_wr(s, off + 2, v & 0xFFFF, 2); return; }
    if (w < 0x400 && (w & 0x1F) == 2) snd_touch |= 1u << (w >> 5);
    if (w < 0x400 && (w & 0x1F) == 0) {                             /* a voice's first register: KYONEX (bit 12) applies every voice's KYONB */
        st(s->scsp + w, val & 0xEFFF, 2);
        if (val & 0x1000) for (int i = 0; i < 32; i++) {
            int kb = (scsp_w(s, (uint32_t)i * 0x20) >> 11) & 1, was = snd_kb[i]; snd_kb[i] = (uint8_t)kb;
            if (!was) snd_touch &= ~(1u << i);
            if (kb && was) { if (!s->aud[i].on) { ds_snd_ghost++; if (snd_touch >> i & 1) { ds_snd_rekey++; snd_touch &= ~(1u << i); } } continue; }   /* still held down: a one-shot sound that has ended does not start again when another voice is keyed on */
            if (kb) { uint16_t e = scsp_w(s, (uint32_t)i * 0x20 + 0xE), r_ = scsp_w(s, (uint32_t)i * 0x20); int fm = (e >> 12) >= 5, nz = ((r_ >> 7) & 3) == 1; ds_snd_fm += (uint32_t)fm; ds_snd_noise += (uint32_t)nz;
                if ((fm || nz) && snd_kw < 64) { uint16_t *k = snd_klog[snd_kw]; k[0] = (uint16_t)i; k[1] = r_; k[2] = scsp_w(s, (uint32_t)i * 0x20 + 2); k[3] = scsp_w(s, (uint32_t)i * 0x20 + 6); k[4] = scsp_w(s, (uint32_t)i * 0x20 + 0xC); k[5] = e; k[6] = scsp_w(s, (uint32_t)i * 0x20 + 0x10); k[7] = scsp_w(s, (uint32_t)i * 0x20 + 0x16); __atomic_store_n(&snd_kw, snd_kw + 1, __ATOMIC_RELEASE); } }
            if (kb && ds_aud_cap && ds_aud_keyn < 256) { uint16_t *q = ds_aud_key[ds_aud_keyn++]; q[0] = (uint16_t)(ds_aud_capn >> 5); q[1] = (uint16_t)i; for (int z = 0; z < 8; z++) { static const uint8_t ro[8] = { 0, 2, 6, 0xC, 0xE, 0x10, 0x14, 0x16 }; q[2 + z] = scsp_w(s, (uint32_t)i * 0x20 + ro[z]); } }
            if (kb && !s->vox[i].on) { s->vox[i].on = 1; s->vox[i].back = 0; s->vox[i].pos = 0; s->kon[i] = 1; __atomic_add_fetch(&s->kseq[i], 1, __ATOMIC_RELEASE); }
            else if (!kb && (s->vox[i].on || s->voxg[i].on)) { s->vox[i].on = 0; s->kon[i] = 0; __atomic_add_fetch(&s->kseq[i], 1, __ATOMIC_RELEASE); }
            if (kb && (!s->aud[i].on || s->aud[i].eg == 3)) { s->aud[i].on = 1; s->aud[i].back = 0; s->aud[i].pos = 0; s->aud[i].eg = 0; s->aud[i].att = 0x280 << 16; s->aud[i].t_on = s->game_smp; s->aud[i].played = 0; s->aud[i].pfrac = 0; s->aud[i].spd = 0x10000; s->aud[i].chk = 0; s->aud[i].strm = 0; }
            else if (!kb && s->aud[i].on) { if (s->aud[i].eg == 0) s->aud[i].att = atk_to_att(s->aud[i].att); s->aud[i].eg = 3; }
        }
        scsp_irq(s); return;
    }
    switch (w) {
    case 0x418: case 0x41A: case 0x41C: s->tim_sub[(w - 0x418) / 2] = 0; st(s->scsp + w, val, 2); break;
    case 0x420: if (val & 0x20) s->scipd |= 0x20; break;
    case 0x422: s->scipd &= (uint16_t)~val; break;
    case 0x42C: if (val & 0x20) s->mcipd |= 0x20; break;
    case 0x42E: s->mcipd &= (uint16_t)~val; break;
    case 0x412: case 0x414: case 0x416:
        st(s->scsp + w, val, 2);
        if (w == 0x416 && (val & 0x1000)) logf_(s, "SCSP DMA asked (not done)");
        break;
    default: st(s->scsp + w, val, 2); break;
    }
    scsp_irq(s);
}
/* move each keyed-on voice n samples on: pitch (1024 + FNS) << OCT in 1/1024 sample, then the loop mode at LSA / LEA
 * (0 stop at the end, 1 loop LSA..LEA, 2 backward from LEA to LSA, 3 back and forth) */
static void vox_adv(ds_sat *s, ds_vox *vx, int n) {
    int on = 0;
    for (int i = 0; i < 32; i++) {
        if (!vx[i].on) continue;
        on++;
        const uint8_t *r = s->scsp + i * 0x20;
        uint16_t r0 = (uint16_t)ld(r, 2), r10 = (uint16_t)ld(r + 0x10, 2);
        int oct = (r10 >> 11) & 15; if (oct & 8) oct -= 16;
        uint64_t step = (uint64_t)(1024 + (r10 & 0x3FF));
        step = oct >= 0 ? step << oct : step >> -oct;
        uint64_t lsa = (uint64_t)ld(r + 4, 2) << 10, lea = (uint64_t)ld(r + 6, 2) << 10, d = step * (uint64_t)n;
        int lp = (r0 >> 5) & 3;
        uint64_t *pos = &vx[i].pos;
        if (!vx[i].back) {
            *pos += d;
            if (lp == 2 && *pos >= lsa) { uint64_t over = *pos - lsa; vx[i].back = 1; *pos = lea; d = over; }
            else if (*pos >= lea) {
                uint64_t over = *pos - lea;
                if (lp == 0 || lea <= lsa) { vx[i].on = 0; continue; }
                if (lp == 1) *pos = lsa + over % (lea - lsa);
                else { vx[i].back = 1; *pos = lea; d = over; }
            } else continue;
            if (!vx[i].back) continue;
        }
        if (lea <= lsa) { vx[i].on = 0; continue; }       /* going backward from LEA towards LSA */
        if (vx[i].back && d) {
            uint64_t span = lea - lsa; d %= 2 * span;
            uint64_t from_lea = (lea - *pos) + d;
            if (lp == 2) *pos = lea - from_lea % span;
            else if (from_lea < span) *pos = lea - from_lea;
            else if (from_lea < 2 * span) { vx[i].back = 0; *pos = lsa + (from_lea - span); }
            else *pos = lea - (from_lea - 2 * span);
        }
    }
    if (vx == s->vox) s->vox_on = on;
}
static void vox_samples(ds_sat *s, int n) { vox_adv(s, s->vox, n); }
/* ---- the sound output: each keyed-on voice reads its sample from sound RAM (16-bit or 8-bit, signed, big-endian) at its pitch,
 * follows the loop mode, and is mixed by its total level (TL), direct send level (DISDL) and pan (DIPAN), then the master volume.
 * From the SCSP's register layout. STAND-INs (MY MODEL): the envelope has no
 * EGHOLD / LPSLNK (the game's sound banks do not use them), no DSP effects (a voice sent only to the DSP is played dry at its effect level),
 * sign control is ignored, and samples are joined by straight-line interpolation. */
static int32_t eg_inc[64], eg_atk[64];     /* attenuation steps (0.094 dB) a sample at each decay rate, and loudness steps (1/1024 of full) at each attack rate, in 1/65536 */
static int16_t att_gain[1024];             /* attenuation step -> gain in 1/32768 */
static void aud_tables(void) {
    if (att_gain[0]) return;
    for (int a = 0; a < 1024; a++) { double g = 32767.0; for (int k = 0; k < a; k++) g *= 0.98926; att_gain[a] = (int16_t)g; }   /* 0.094 dB a step */
    /* the time from one end to the other: decay 709200 ms, attack 48600 ms, over (4 + the rate's lowest 2 bits) << (rate / 4). These are
     * the times Saturn emulators use (e.g. rate 4: 88.6 s and 6.1 s); the manual's text does not give them. Rates 0 and 1 stand still.
     * (Until build 14.7 the attack used the decay's times: sounds that fade in were about 7 times too slow, so short ones stayed silent.) */
    for (int r = 2; r < 64; r++) {
        double q = 1024.0 * 65536.0 * (double)((4 + (r & 3)) << (r >> 2)) / 44.1;
        eg_inc[r] = (int32_t)(q / 709200.0) + 1; eg_atk[r] = (int32_t)(q / 48600.0) + 1;
    }
}
/* a voice let go while still fading in: its loudness there (1023 - att, linear) as an attenuation, from where it dies away */
static int32_t atk_to_att(int32_t att) {
    int v = 1023 - (att >> 16), g; if (v <= 0) return 1023 << 16; g = v * 32; aud_tables();
    int lo = 0, hi = 1023; while (lo < hi) { int m = (lo + hi) / 2; if (att_gain[m] > g) lo = m + 1; else hi = m; } return lo << 16;
}
/* the LFO: each voice has one, wavering its pitch and loudness (register 0x12). Speeds and depths from the SCSP manual (tables 4.14 and
 * 4.17); which number is which wave (saw, square, triangle, noise) is the order it names them in. Moved on once per call (0.5 ms). */
static const float lfo_hz[32] = { 0.17f, 0.19f, 0.23f, 0.27f, 0.34f, 0.39f, 0.45f, 0.55f, 0.68f, 0.78f, 0.92f, 1.10f, 1.39f, 1.60f, 1.87f, 2.27f, 2.87f, 3.31f, 3.92f, 4.79f, 6.15f, 7.18f, 8.6f, 10.8f, 14.4f, 17.2f, 21.5f, 28.7f, 43.1f, 57.4f, 86.1f, 172.3f };
static const float lfo_cent[8] = { 0, 7, 13.5f, 27, 55, 112, 230, 494 }, lfo_db[8] = { 0, 0.4f, 0.8f, 1.5f, 3, 6, 12, 24 };
static uint32_t lfo_ph[32], lfo_nz = 0x1ACE1;
static int lfo_wave(int w, int i) {          /* i 0..255 -> -128..127 */
    if (w == 0) return i < 128 ? i : i - 256;
    if (w == 1) return i < 128 ? 127 : -128;
    if (w == 2) return i < 64 ? i * 2 : i < 192 ? 255 - i * 2 < -128 ? -128 : 255 - i * 2 : i * 2 - 512;
    return (int)(lfo_nz & 255) - 128;
}
static inline int aud_smp(const uint8_t *ram, uint32_t sa, int pcm8, uint32_t i) {
    if (pcm8) return (int8_t)ram[(sa + i) & 0x7FFFF] * 256;
    uint32_t a = (sa + i * 2) & 0x7FFFE; return (int16_t)(ram[a] << 8 | ram[a + 1]);
}
/* FM: a voice's place in its sample is moved by the outputs of two other voices (register 0x0E: MDL how much, MDXSL / MDYSL which, counted
 * in the chip's ring of the last 64 voice outputs = 32 voices, 2 samples). At MDL 15 a full-scale output moves it by 32768 samples, half
 * as much for each step down, nothing below 5. Most of the game's own sound effects (SE01T) are made this way from one short sine wave. */
enum { MIX_MAX = 32 };
static int16_t fm_h[32][64]; static uint32_t fm_t, fm_web0, nz_r = 0x1FFFF;
/* ---- the SCSP's effect processor (DSP): the reverb the game loads at 0x700-0xBFF (COEF, MADRS, MPRO). Every voice sends to one of 16
 * inputs (register 0x14: ISEL which, IMXL how loud); the program runs once a sample with a delay line in sound RAM (register 0x402) and
 * its 16 outputs are heard at the levels in the low byte of voices 0-15's register 0x16. How a step works (24-bit numbers, 13-bit factors,
 * the packed 16-bit delay line, memory only on odd steps) is as public Saturn sound emulation describes it, from memory; not measured on a
 * Saturn. Steps whose sum nothing uses are not worked out: the results are the same. */
typedef struct { uint8_t tra, twt, twa, xsel, ysel, ira, iwt, iwa, table, mwt, mrd, ewt, ewa, adrl, frcl, shift, yrl, negb, zero, bsel, nofl, masa, adreb, nxadr, sum, in; int32_t coef; } dspstep;
static dspstep dsp_st[128]; static int dsp_n, dsp_hold; int ds_dsp_off, ds_soft_off; volatile int ds_dsp_rest; int ds_snd_solo; uint32_t ds_dsp_cnt[4];   /* rest: samples to go without it (the sound core fell behind) | solo: TEST, only the sound effects' bank | for the log: programs taken in, samples made, loudest input, loudest output */
static int32_t dsp_temp[128], dsp_mems[32], dsp_memval, dsp_mix[16][MIX_MAX]; static uint32_t dsp_dec;
int16_t *ds_aud_cap; uint32_t ds_aud_capn, ds_aud_capmax; uint16_t ds_aud_key[256][10]; uint32_t ds_aud_keyn;   /* TEST: a recording of the sound, and the voices started meanwhile */
static inline int32_t sx24(int32_t v) { return (int32_t)((uint32_t)v << 8) >> 8; }
static inline int32_t cl24(int32_t v) { return v > 0x7FFFFF ? 0x7FFFFF : v < -0x800000 ? -0x800000 : v; }
static uint16_t dsp_pack(int32_t v) {
    uint32_t u = (uint32_t)v & 0xFFFFFF, sign = u >> 23 & 1, t = (u ^ (u << 1)) & 0xFFFFFF; int e = t ? __builtin_clz(t) - 8 : 24; if (e > 12) e = 12;
    u = e < 12 ? (u << e) & 0x3FFFFF : u << 11;
    return (uint16_t)((u >> 11 & 0x7FF) | sign << 15 | (uint32_t)e << 11);
}
static inline int32_t dsp_unpack(uint32_t v) {
    uint32_t sign = v >> 15 & 1, e = v >> 11 & 15, u = (v & 0x7FF) << 11;
    if (e > 11) e = 11; else u |= (sign ^ 1) << 22;
    return sx24((int32_t)(u | sign << 23)) >> e;
}
static void dsp_load(ds_sat *s) {
    ds_dsp_cnt[0]++;
    dsp_dirty = 0; dsp_n = 0; memset(dsp_st, 0, sizeof dsp_st);
    for (int i = 0; i < 128; i++) {
        uint32_t o = 0x800 + (uint32_t)i * 8, a = scsp_w(s, o), b = scsp_w(s, o + 2), c = scsp_w(s, o + 4), d = scsp_w(s, o + 6); dspstep *p = &dsp_st[i];
        if (a | b | c | d) dsp_n = i + 1;
        p->tra = a >> 8 & 127; p->twt = a >> 7 & 1; p->twa = a & 127;
        p->xsel = b >> 15 & 1; p->ysel = b >> 13 & 3; p->ira = b >> 6 & 63; p->iwt = b >> 5 & 1; p->iwa = b & 31;
        p->table = c >> 15 & 1; p->mwt = (c >> 14 & 1) & i; p->mrd = (c >> 13 & 1) & i; p->ewt = c >> 12 & 1; p->ewa = c >> 8 & 15; p->adrl = c >> 7 & 1; p->frcl = c >> 6 & 1;
        p->shift = c >> 4 & 3; p->yrl = c >> 3 & 1; p->negb = c >> 2 & 1; p->zero = c >> 1 & 1; p->bsel = c & 1;
        p->nofl = d >> 15 & 1; p->coef = (int16_t)scsp_w(s, 0x700 + (d >> 9 & 63) * 2) >> 3; p->masa = d >> 2 & 31; p->adreb = d >> 1 & 1; p->nxadr = d & 1;
    }
    for (int i = 0; i < 128; i++) {
        const dspstep *q = &dsp_st[i + 1 < 128 ? i + 1 : 127]; dspstep *p = &dsp_st[i];
        p->sum = i + 1 < dsp_n && (q->twt || q->mwt || q->ewt || q->frcl || (q->adrl && q->shift == 3) || (q->bsel && !q->zero));
        p->in = (p->sum && p->xsel) || p->yrl || (p->adrl && p->shift != 3);
    }
}
static void dsp_step(ds_sat *s, int k, int32_t *ef) {                 /* one sample: inputs dsp_mix[..][k], outputs ef[16] (16-bit scale) */
    const uint32_t rb = scsp_w(s, 0x402), len = 0x2000u << (rb >> 7 & 3), base = (rb & 0x3F) << 12, dec = dsp_dec--;
    int32_t acc = 0, sh = 0, frc = 0, y_ = 0, adrs = 0; uint8_t *ram = s->sndram;
    memset(ef, 0, 16 * sizeof *ef);
    for (const dspstep *p = dsp_st, *e = p + dsp_n; p < e; p++) {
        int32_t in = 0;
        if (p->in) in = p->ira < 32 ? dsp_mems[p->ira] : p->ira < 48 ? dsp_mix[p->ira - 32][k] * 16 : 0;    /* 48, 49: the CD's own sound, not joined here */
        if (p->iwt) { dsp_mems[p->iwa] = dsp_memval; if (p->ira == p->iwa) in = dsp_memval; }
        if (p->twt | p->mwt | p->ewt | p->frcl | p->adrl) sh = p->shift == 0 ? cl24(acc) : p->shift == 1 ? cl24(acc * 2) : p->shift == 2 ? sx24(acc * 2) : sx24(acc);
        if (p->sum) {
            const int32_t t = p->xsel && (p->zero || p->bsel) ? 0 : dsp_temp[(p->tra + dec) & 127];
            int32_t b = p->zero ? 0 : p->bsel ? acc : t; if (p->negb) b = -b;
            const int32_t x = p->xsel ? in : t;
            int32_t y = p->ysel == 0 ? frc : p->ysel == 1 ? p->coef : p->ysel == 2 ? y_ >> 11 & 0x1FFF : y_ >> 4 & 0xFFF; y = (int32_t)((uint32_t)y << 19) >> 19;
            if (p->yrl) y_ = in;
            acc = (int32_t)(((int64_t)x * y) >> 12) + b;
        } else if (p->yrl) y_ = in;
        if (p->twt) dsp_temp[(p->twa + dec) & 127] = sh;
        if (p->frcl) frc = p->shift == 3 ? sh & 0xFFF : sh >> 11 & 0x1FFF;
        if (p->mrd | p->mwt) {
            uint32_t a = scsp_w(s, 0x780 + (uint32_t)p->masa * 2); if (!p->table) a += dec; if (p->adreb) a += (uint32_t)adrs & 0xFFF; a += p->nxadr;
            a = ((p->table ? a & 0xFFFF : a & (len - 1)) + base) * 2 & 0x7FFFE;
            if (p->mrd) { uint32_t v = (uint32_t)ram[a] << 8 | ram[a + 1]; dsp_memval = p->nofl ? (int32_t)(int16_t)v * 256 : dsp_unpack(v); }
            if (p->mwt) { uint32_t v = p->nofl ? (uint32_t)sh >> 8 : dsp_pack(sh); ram[a] = (uint8_t)(v >> 8); ram[a + 1] = (uint8_t)v; }
        }
        if (p->adrl) adrs = p->shift == 3 ? sh >> 12 & 0xFFF : in >> 16;
        if (p->ewt) ef[p->ewa] += sh >> 8;
    }
}
/* The same program as a short list of simple operations, made once when it is loaded (what a step does not use is left out). Only for programs
 * that keep to coefficients, plain addresses and packed memory, as the ones seen do; any other goes through dsp_step. dsp_check: both ways. */
enum { DO_IWT, DO_SH0, DO_SH1, DO_SH2, DO_SH3, DO_T0, DO_TA, DO_TT, DO_TN, DO_I0, DO_IA, DO_IT, DO_IN, DO_TWT, DO_MRD, DO_MWT, DO_EWT, DO_END };
typedef struct { uint8_t op, a, b; int16_t c; int32_t *p; uint32_t m; } dspop;
static dspop dsp_op[128 * 6 + 1]; static int dsp_fast; int ds_dsp_check; uint32_t ds_dsp_bad;
static void dsp_lower(ds_sat *s) {
    static int32_t none; dspop *o = dsp_op; dsp_fast = 1;
    #define OP(...) *o++ = (dspop){ __VA_ARGS__ }
    for (int i = 0; i < dsp_n; i++) {
        const dspstep *p = &dsp_st[i]; const int xt = !p->xsel, bt = !p->zero && !p->bsel;
        if (p->yrl || p->frcl || p->adrl || ((p->mrd | p->mwt) && (p->table || p->adreb || p->nofl)) || (p->sum && p->ysel != 1) || (p->sum && p->negb && !bt)) { dsp_fast = 0; return; }
        if (p->iwt) OP(DO_IWT, .p = &dsp_mems[p->iwa]);
        if (p->twt | p->mwt | p->ewt) OP((uint8_t)(DO_SH0 + p->shift));
        if (p->sum) {
            int32_t *in = p->ira < 32 ? &dsp_mems[p->ira] : p->ira < 48 ? dsp_mix[p->ira - 32] : &none;
            uint8_t k = p->zero ? 0 : p->bsel ? 1 : p->negb ? 3 : 2;
            OP((uint8_t)((xt ? DO_T0 : DO_I0) + k), p->tra, (uint8_t)(p->ira >= 32 && p->ira < 48), (int16_t)p->coef, in);
        }
        if (p->twt) OP(DO_TWT, p->twa);
        if (p->mrd) OP(DO_MRD, .m = scsp_w(s, 0x780 + (uint32_t)p->masa * 2) + p->nxadr);
        if (p->mwt) OP(DO_MWT, .m = scsp_w(s, 0x780 + (uint32_t)p->masa * 2) + p->nxadr);
        if (p->ewt) OP(DO_EWT, p->ewa);
    }
    OP(DO_END);
    #undef OP
}
static void dsp_run(ds_sat *s, int k, int32_t *ef) {
    static const void *const go[] = { &&iwt, &&sh0, &&sh1, &&sh2, &&sh3, &&t0, &&ta, &&tt, &&tn, &&i0, &&ia, &&it, &&in, &&twt, &&mrd, &&mwt, &&ewt, &&end };
    const uint32_t rb = scsp_w(s, 0x402), mask = (0x2000u << (rb >> 7 & 3)) - 1, base = (rb & 0x3F) << 12, dec = dsp_dec--;
    int32_t acc = 0, sh = 0, val = dsp_memval, *const tp = dsp_temp; uint8_t *const ram = s->sndram; const dspop *o = dsp_op;
    for (int i = 0; i < 16; i++) ef[i] = 0;
    #define NEXT goto *go[(++o)->op]
    #define T tp[(o->a + dec) & 127]
    #define MUL(x) ((int32_t)(((int64_t)((x) * 16) * o->c) >> 16))
    #define I (o->b ? o->p[k] * 16 : *o->p)
    #define ADR (((((o->m + dec) & mask) + base) * 2) & 0x7FFFE)
    goto *go[o->op];
    iwt: *o->p = val; NEXT;
    sh0: sh = cl24(acc); NEXT;
    sh1: sh = cl24(acc * 2); NEXT;
    sh2: sh = sx24(acc * 2); NEXT;
    sh3: sh = sx24(acc); NEXT;
    t0: acc = MUL(T); NEXT;
    ta: acc += MUL(T); NEXT;
    tt: { int32_t t = T; acc = MUL(t) + t; } NEXT;
    tn: { int32_t t = T; acc = MUL(t) - t; } NEXT;
    i0: acc = MUL(I); NEXT;
    ia: acc += MUL(I); NEXT;
    it: acc = MUL(I) + T; NEXT;
    in: acc = MUL(I) - T; NEXT;
    twt: T = sh; NEXT;
    mrd: { val = dsp_unpack(__builtin_bswap16(*(const uint16_t *)(ram + ADR))); } NEXT;
    mwt: { *(uint16_t *)(ram + ADR) = __builtin_bswap16(dsp_pack(sh)); } NEXT;
    ewt: ef[o->a] += sh >> 8; NEXT;
    end: dsp_memval = val;
    #undef NEXT
    #undef T
    #undef MUL
    #undef I
    #undef ADR
}
static void dsp_both(ds_sat *s, int k, int32_t *ef) {                 /* TEST: the short way and the long way from the same state must agree (the delay line: the long way writes over what the short way wrote, checked at the end) */
    static int32_t t0[128], m0[32], t1[128], m1[32], e1[16]; static uint8_t r0[0x20000]; int32_t v0 = dsp_memval, v1; uint32_t d0 = dsp_dec;
    const uint32_t rb = scsp_w(s, 0x402), a = (rb & 0x3F) << 13, l = 0x4000u << (rb >> 7 & 3); static uint8_t r1[0x20000]; if (a + l > 0x80000) { dsp_step(s, k, ef); return; }
    memcpy(t0, dsp_temp, sizeof t0); memcpy(m0, dsp_mems, sizeof m0); memcpy(r0, s->sndram + a, l); dsp_run(s, k, e1);
    memcpy(t1, dsp_temp, sizeof t0); memcpy(m1, dsp_mems, sizeof m0); memcpy(r1, s->sndram + a, l); v1 = dsp_memval;
    memcpy(dsp_temp, t0, sizeof t0); memcpy(dsp_mems, m0, sizeof m0); memcpy(s->sndram + a, r0, l); dsp_memval = v0; dsp_dec = d0; dsp_step(s, k, ef);
    ds_dsp_bad += v1 != dsp_memval || memcmp(t1, dsp_temp, sizeof t1) || memcmp(m1, dsp_mems, sizeof m1) || memcmp(e1, ef, sizeof e1) || memcmp(r1, s->sndram + a, l);
}
/* one voice's registers taken apart, once per call (the sound CPU changes them only between calls), and its place while it is mixed */
typedef struct {
    uint32_t sa, spd, allow, xt, yt; uint64_t lsa, lea, step, pos;
    int src, pcm8, lp, mdl, sdl, al, ar, dl, hist, fmg, back, eg, xs, ys, stop; int32_t att, inc[4]; int ar62;
    int as0, as, isel; int32_t *send;                                                       /* to the effect processor: loudness, input, where to (0: nothing) */
    int al0, ar0, fmg0, known; uint64_t step0; uint8_t rg[0x18]; uint16_t rl, tldir;       /* as the registers say, before the LFO; the registers they were read from */
} mixv;
static void mix_setup(ds_sat *s, int i, mixv *m, int n) {
    const uint8_t *r = s->scsp + i * 0x20;
    if (!m->known || memcmp(m->rg, r, 0x18)) {
    m->known = 1; memcpy(m->rg, r, 0x18);
    uint16_t r0 = (uint16_t)ld(r, 2), r8 = (uint16_t)ld(r + 8, 2), ra = (uint16_t)ld(r + 0xA, 2), rc = (uint16_t)ld(r + 0xC, 2), re = (uint16_t)ld(r + 0xE, 2), r10 = (uint16_t)ld(r + 0x10, 2), r14 = (uint16_t)ld(r + 0x14, 2), r16 = (uint16_t)ld(r + 0x16, 2);
    m->src = (r0 >> 7) & 3;                                                       /* 0 sound RAM, 1 noise, 2 silence */
    m->sa = ((uint32_t)(r0 & 0xF) << 16 | (uint16_t)ld(r + 2, 2)); m->pcm8 = (r0 >> 4) & 1; m->lp = (r0 >> 5) & 3;
    m->lsa = (uint64_t)ld(r + 4, 2) << 10; m->lea = (uint64_t)ld(r + 6, 2) << 10;
    int oct = (r10 >> 11) & 15; if (oct & 8) oct -= 16;
    uint64_t step = (uint64_t)(1024 + (r10 & 0x3FF)); step = oct >= 0 ? step << oct : step >> -oct;
    int sdl = (r16 >> 13) & 7, pan = (r16 >> 8) & 31;
    if (!sdl && ds_dsp_off) { sdl = r14 & 7; pan = 0; }                           /* reverb switched off in the menu: sounds sent only there are played plain (STAND-IN) */
    m->isel = r14 >> 3 & 15; m->as0 = (r14 & 7) ? (rc & 0xFF) * 4 + (7 - (r14 & 7)) * 64 : 1024;
    m->sdl = sdl | (r14 & 7);                                                     /* 0: heard nowhere */
    int base = (rc & 0xFF) * 4 + (7 - sdl) * 64;                                  /* TL 0.375 dB a step, send level 6 dB a step */
    int pa = (pan & 15) == 15 ? 1024 : (pan & 15) * 32;                           /* pan: 3 dB a step on one side */
    m->al0 = base + ((pan & 16) ? pa : 0); m->ar0 = base + ((pan & 16) ? 0 : pa); if (!sdl) m->al0 = m->ar0 = 4096; m->step0 = step;
    m->dl = ((ra >> 5) & 31) * 32;
    /* the envelope's rates, raised with the pitch by KRS (15 = off) */
    int krs = (ra >> 10) & 15, kb = krs == 15 ? 0 : oct + 2 * krs + ((r10 >> 9) & 1);
    #define EGR(x) (kb + (int)(x) * 2 < 0 ? 0 : kb + (int)(x) * 2 > 63 ? 63 : kb + (int)(x) * 2)
    { int ar_ = EGR(r8 & 31); m->ar62 = ar_ >= 62; m->inc[0] = eg_atk[ar_]; }
    m->inc[1] = eg_inc[EGR((r8 >> 6) & 31)]; m->inc[2] = eg_inc[EGR((r8 >> 11) & 31)]; m->inc[3] = eg_inc[EGR(ra & 31)];
    #undef EGR
    m->mdl = re >> 12; { int x = i + ((re >> 6) & 63), y = i + (re & 63); m->xs = x & 31; m->xt = (uint32_t)(x >> 5) - 2; m->ys = y & 31; m->yt = (uint32_t)(y >> 5) - 2; }
    m->fmg0 = (rc & 0x200) ? 1024 : (rc & 0x100) ? 0 : (rc & 0xFF) * 4; m->tldir = rc & 0x100; m->rl = (uint16_t)ld(r + 0x12, 2);
    }
    m->hist = 0; m->al = m->al0; m->ar = m->ar0; m->as = m->as0; m->fmg = m->fmg0; m->send = dsp_n && !ds_dsp_off && m->as0 < 1024 ? dsp_mix[m->isel] : 0;
    uint64_t step = m->step0; const uint16_t rl = m->rl;
    if (rl & 0x8000) lfo_ph[i] = 0; else lfo_ph[i] += (uint32_t)(lfo_hz[(rl >> 10) & 31] * (float)n * 97391.55f);     /* 2^32 / 44100 */
    if (rl & 0xE0) { float c = lfo_cent[(rl >> 5) & 7] * (float)lfo_wave((rl >> 8) & 3, (int)(lfo_ph[i] >> 24)) * (0.00057762f / 128.0f); step = (uint64_t)((float)step * (1.0f + c + c * c * 0.5f)); }
    if (rl & 7) { int al_ = (int)(lfo_db[rl & 7] * (float)(128 + lfo_wave((rl >> 3) & 3, (int)(lfo_ph[i] >> 24))) * (1.0f / (256.0f * 0.094f))); m->al += al_; m->ar += al_; m->as += al_; if (!m->tldir) m->fmg += al_; }
    m->pos = s->aud[i].pos; m->back = s->aud[i].back; m->eg = s->aud[i].eg; m->att = s->aud[i].att; m->stop = 0;
    m->allow = 0xFFFFFFFFu;
    if (s->snd_ext) {
        uint32_t now = s->game_smp;
        if (s->aud[i].chk == 0) {   /* every ~180 samples: was any of its memory written by the game in the last second (game time)? */
            uint32_t a0 = m->sa & 0x7FFFF, a1 = a0 + (uint32_t)(m->lea >> 10) * (m->pcm8 ? 1u : 2u); if (a1 > 0x80000) a1 = 0x80000;
            /* written by the game while this voice plays (after its key-on): a stream. A sound loaded once before it is played is not */
            int st_ = 0; for (uint32_t pg = a0 >> 12; pg <= ((a1 - 1) >> 12) && pg < 128; pg++) { uint32_t t = s->snd_wtime[pg]; if (t && now - t < 44100u && (int32_t)(t - s->aud[i].t_on) > 2205) { st_ = 1; break; } }
            s->aud[i].strm = (uint8_t)st_;
        }
        s->aud[i].chk = (uint16_t)(s->aud[i].chk + n); if (s->aud[i].chk >= 180) s->aud[i].chk = 0;
        if (s->aud[i].strm && s->snd_hold) {
            /* MY CHOICE (the real SCSP always plays in real time; here the game is sometimes slower than real time, and a stream it
             * fills would then run past the newest data and play old data again): a streamed voice is slowed to the speed the
             * game really runs at. Full speed up to 4096 samples ahead of the game's own time (the game runs each frame in a burst
             * and then sleeps, so the lead swings by a frame's worth all the time), 2% slower at 6144, 40% at 12000: the voice
             * settles where it takes sound as fast as the game makes it, with no gaps. (Before, 2% was the most and the rest was
             * cut out in tiny pieces: the crackle of builds up to 13.5.) It still waits when 14000 ahead. The change is eased
             * over about 2900 samples so the lead's swing does not make the pitch waver. At full game speed nothing changes. */
            int32_t lead = (int32_t)(s->aud[i].played - (now - s->aud[i].t_on));
            if (lead > 14000) m->allow = s->aud[i].played;
            uint32_t want = lead <= 4096 ? 0x10000u : lead <= 6144 ? 0x10000u - (uint32_t)(lead - 4096) * 1311u / 2048u
                          : lead >= 12000 ? 39322u : 64225u - (uint32_t)(lead - 6144) * 24903u / 5856u;
            int32_t f_ = (int32_t)s->aud[i].spdf; if (f_ <= 0 || s->aud[i].spd == 0x10000) f_ = 0x10000 << 12;   /* the speed in finer steps */
            f_ += ((int32_t)(want << 12) - f_) / 2900 * n;
            if (want == 0x10000 && (0x10000 << 12) - f_ < (64 << 12)) f_ = 0x10000 << 12;
            s->aud[i].spdf = (uint32_t)f_; s->aud[i].spd = (uint32_t)f_ >> 12;
        } else s->aud[i].spd = 0x10000;
    }
    m->spd = s->aud[i].spd ? s->aud[i].spd : 0x10000;
    m->step = m->spd != 0x10000 ? (step * m->spd) >> 16 : step;
}
/* The short way for the voices that make up nearly all of the music: a plain sample, no FM, played forward, past its attack. The envelope is
 * worked out for the call's first and last sample (0.5 ms apart) and the loudness goes from one to the other in a straight line; a voice that
 * cannot be heard is only moved on. Returns 0, with nothing changed, when the voice needs the long way (mix_run). */
uint32_t ds_mix_n[3];                      /* test counts: the short way, silent, the long way */
static int mix_plain(ds_sat *s, int i, mixv *m, int n, int32_t *mixl, int32_t *mixr) {
    if (m->stop || m->src || m->hist || m->mdl >= 5 || m->lp > 1 || m->back || m->eg == 0 || m->spd != 0x10000 || m->allow != 0xFFFFFFFFu || m->lea > 0x7FFFFFFu) return 0;
    if (m->pos >= m->lea || m->step == 0 || m->step > 0x7FFFFFFu || (m->lp == 1 && m->lea <= m->lsa)) return 0;
    if ((m->sa & 0x7FFFF) + (((uint32_t)(m->lea >> 10) + 2) << !m->pcm8) >= 0x80000) return 0;
    int32_t a0 = m->att, a1 = a0 + m->inc[m->eg] * n;
    if (m->eg == 1 && (a1 >> 16) >= m->dl) return 0;
    if ((a1 >> 16) >= 1023) { if (m->eg == 3) return 0; a1 = 1023 << 16; }
    int e0 = a0 >> 16, e1 = a1 >> 16;
    #define G(x) ((x) < 1024 ? att_gain[x] : 0)
    int32_t gl = G(m->al + e0) << 8, gr = G(m->ar + e0) << 8, dl = ((G(m->al + e1) << 8) - gl) / n, dr = ((G(m->ar + e1) << 8) - gr) / n;
    int32_t gs = m->send ? G(m->as + e0) << 8 : 0, ds = m->send ? ((G(m->as + e1) << 8) - gs) / n : 0, *const snd = m->send;
    #undef G
    const uint32_t lea = (uint32_t)m->lea, step = (uint32_t)m->step; uint32_t pos = (uint32_t)m->pos; int k = 0, quiet = !(gl | gr | dl | dr | gs | ds);
    ds_mix_n[quiet]++;
    while (k < n) {
        int c = (int)((lea - 1 - pos) / step) + 1; if (c > n - k) c = n - k;       /* so many samples until the end of the sound */
        if (quiet) pos += step * (uint32_t)c;
        else if (m->pcm8) {
            const int8_t *q = (const int8_t *)s->sndram + (m->sa & 0x7FFFF);
            for (int z = 0; z < c; z++, pos += step, gl += dl, gr += dr, gs += ds) {
                const int8_t *p = q + (pos >> 10); int a = p[0] * 256, b = p[1] * 256, v = a + (((b - a) * (int)(pos & 1023)) >> 10);
                mixl[k + z] += (v * (gl >> 8)) >> 15; mixr[k + z] += (v * (gr >> 8)) >> 15; if (snd) snd[k + z] += (v * (gs >> 8)) >> 11;
            }
        } else {
            const uint16_t *q = (const uint16_t *)(const void *)(s->sndram + (m->sa & 0x7FFFE));
            for (int z = 0; z < c; z++, pos += step, gl += dl, gr += dr, gs += ds) {
                const uint16_t *p = q + (pos >> 10); int a = (int16_t)__builtin_bswap16(p[0]), b = (int16_t)__builtin_bswap16(p[1]), v = a + (((b - a) * (int)(pos & 1023)) >> 10);
                mixl[k + z] += (v * (gl >> 8)) >> 15; mixr[k + z] += (v * (gr >> 8)) >> 15; if (snd) snd[k + z] += (v * (gs >> 8)) >> 11;
            }
        }
        k += c;
        if (pos >= lea) {
            if (m->lp == 0) { s->aud[i].on = 0; m->stop = 1; break; }
            pos = (uint32_t)m->lsa + (pos - lea) % (lea - (uint32_t)m->lsa);
        }
    }
    s->aud[i].played += (uint32_t)k; m->pos = pos; m->att = a1; return 1;
}
/* samples k0 .. k1-1 of one voice into the mix */
static void mix_run(ds_sat *s, int i, mixv *m, int k0, int k1, int32_t *mixl, int32_t *mixr) {
    if (m->stop) return;
    const uint8_t *ram = s->sndram; const uint32_t sa = m->sa, spd = m->spd; const uint64_t lsa = m->lsa, lea = m->lea, step = m->step;
    const int pcm8 = m->pcm8, lp = m->lp, al = m->al, ar = m->ar; uint64_t pos = m->pos; int back = m->back, eg = m->eg; int32_t att = m->att;
    for (int k = k0; k < k1; k++) {
        if (s->aud[i].played >= m->allow) { s->aud_held += (uint32_t)(k1 - k); break; }   /* held: silent until the game catches up */
        if (spd == 0x10000) s->aud[i].played++; else { s->aud[i].pfrac += spd; s->aud[i].played += s->aud[i].pfrac >> 16; s->aud[i].pfrac &= 0xFFFF; }
        /* the envelope */
        if (eg == 0) { if (m->ar62) att = 0; else { att -= m->inc[0]; if (att < 0) att = 0; } if (att == 0) eg = 1; }
        else if (eg == 1) { att += m->inc[1]; if ((att >> 16) >= m->dl) { att = m->dl << 16; eg = 2; } }
        else att += m->inc[eg];
        if ((att >> 16) >= 1023) { if (eg == 3) { s->aud[i].on = 0; m->stop = 1; break; } att = 1023 << 16; }
        /* the sample, joined to the next */
        uint32_t idx = (uint32_t)(pos >> 10); int fr = (int)(pos & 1023);
        if (m->mdl >= 5) {
            uint32_t t = fm_t + (uint32_t)k;
            int q = (fm_h[m->xs][(t + m->xt) & 63] + fm_h[m->ys][(t + m->yt) & 63]) * 512;   /* the two halved, in 1/1024 sample */
            q = (q >> (15 - m->mdl)) + fr; idx += (uint32_t)(q >> 10); fr = q & 1023;
        }
        int v, e = att >> 16, lin = 0; if (eg == 0) { lin = 1023 - e; e = 0; }
        if (m->src) { nz_r = (nz_r >> 1) ^ (-(nz_r & 1u) & 0x12000u); v = (int16_t)(nz_r & 0xFFFF); }                /* noise: a shift register (which one the chip has is not known: STAND-IN) */
        else { int a0 = aud_smp(ram, sa, pcm8, idx), a1 = aud_smp(ram, sa, pcm8, back ? idx - 1 : idx + 1); v = a0 + (((a1 - a0) * fr) >> 10); }
        if (lin) v = v * lin / 1023;
        if (m->hist) { int g = e + m->fmg; fm_h[i][(fm_t + (uint32_t)k) & 63] = g < 1024 ? (int16_t)((v * att_gain[g]) >> 15) : 0; }
        if (m->sdl) {
            int gl = al + e, gr = ar + e;
            if (gl < 1024) mixl[k] += (v * att_gain[gl]) >> 15;
            if (gr < 1024) mixr[k] += (v * att_gain[gr]) >> 15;
            if (m->send && m->as + e < 1024) m->send[k] += (v * att_gain[m->as + e]) >> 11;
        }
        if (m->src) continue;
        /* on to the next sample: the loop modes as in vox_samples */
        if (!back) {
            pos += step;
            if (lp == 2 && pos >= lsa) { back = 1; pos = lea; }
            else if (pos >= lea) {
                if (lp == 0 || lea <= lsa) { s->aud[i].on = 0; m->stop = 1; break; }
                if (lp == 1) pos = lsa + (pos - lea) % (lea - lsa);
                else { back = 1; pos = lea - ((pos - lea) % (lea - lsa)); }
            }
        } else {
            if (lea <= lsa) { s->aud[i].on = 0; m->stop = 1; break; }
            if (pos <= lsa + step) { if (lp == 2) pos = lea; else { back = 0; pos = lsa; } }
            else pos -= step;
        }
    }
    m->pos = pos; m->back = back; m->eg = eg; m->att = att;
}
int ds_mix_cmp; uint32_t ds_mix_d[4];      /* TEST (file sattest): each voice both ways; samples, those more than 1 / 256 of full scale apart, the most apart, the loudest */
static void mix_voice(ds_sat *s, int i, mixv *m, int n, int32_t *mixl, int32_t *mixr) {
    if (ds_mix_cmp) {
        int32_t a[MIX_MAX] = { 0 }, b[MIX_MAX] = { 0 }, c[MIX_MAX] = { 0 }, d[MIX_MAX] = { 0 }; const typeof(s->aud[i]) sv = s->aud[i]; const mixv mm = *m; m->send = 0;
        if (mix_plain(s, i, m, n, a, b)) {
            const uint64_t p = m->pos; const int on = s->aud[i].on; s->aud[i] = sv; *m = mm; mix_run(s, i, m, 0, n, c, d);
            if (p != m->pos || on != s->aud[i].on) ds_mix_d[1] += 1000000;
            for (int k = 0; k < n; k++) { uint32_t x = (uint32_t)abs(a[k] - c[k]), y = (uint32_t)abs(b[k] - d[k]), z = (uint32_t)abs(c[k]); if (y > x) x = y; ds_mix_d[0]++; if (x > 128) ds_mix_d[1]++; if (x > ds_mix_d[2]) ds_mix_d[2] = x; if (z > ds_mix_d[3]) ds_mix_d[3] = z; mixl[k] += c[k]; mixr[k] += d[k]; }
            return;
        }
    }
    if (!mix_plain(s, i, m, n, mixl, mixr)) { ds_mix_n[2]++; mix_run(s, i, m, 0, n, mixl, mixr); }
}
/* Loud moments with many voices go over full scale. The Saturn cuts them off flat, which crackles; here (MY CHOICE) what is over three
 * quarters of full scale is bent smoothly instead and never gets there. Below that nothing changes. */
static inline int soft(int v) {
    enum { T = 24576, R = 32767 - T }; int a = v < 0 ? -v : v; if (a <= T) return v;
    a = T + (int)((int64_t)(a - T) * R / (a - T + R)); return v < 0 ? -a : a;
}
static void aud_mix(ds_sat *s, int n) {
    static mixv mv_[32]; lfo_nz = (lfo_nz >> 1) ^ (-(lfo_nz & 1u) & 0x12000u);
    aud_tables();
    int32_t mixl[MIX_MAX] = { 0 }, mixr[MIX_MAX] = { 0 };
    if (n > MIX_MAX) n = MIX_MAX;
    uint32_t on = 0, web = 0, srcs = 0;
    if (dsp_dirty) { dsp_load(s); dsp_lower(s); dsp_hold = 4410; memset(dsp_temp, 0, sizeof dsp_temp); memset(dsp_mems, 0, sizeof dsp_mems); }   /* 0.1 s of rest while the sound CPU is still writing the program */
    if (dsp_n) memset(dsp_mix, 0, sizeof dsp_mix);
    { static int off_; if (off_ != ds_dsp_off) { off_ = ds_dsp_off; for (int i = 0; i < 32; i++) mv_[i].known = 0; } }
    for (int i = 0; i < 32; i++) {
        if (!s->aud[i].on) continue;
        mix_setup(s, i, &mv_[i], n); if (mv_[i].src > 1) continue;
        if (ds_snd_solo && mv_[i].sa != 0x4D120) continue;
        on |= 1u << i; if (mv_[i].sdl && mv_[i].mdl >= 5) web |= 1u << i;
    }
    /* the voices that move a heard voice, and those that move them */
    for (uint32_t todo = web; todo; ) {
        int i = __builtin_ctz(todo); todo &= todo - 1; if (mv_[i].mdl < 5) continue;
        uint32_t q = 1u << mv_[i].xs | 1u << mv_[i].ys; srcs |= q; q &= on & ~web; web |= q; todo |= q;
    }
    if (web) {
        int one = 0;                                                              /* does one take a later voice's samples? Then they are made one sample at a time */
        for (uint32_t w = srcs; w; w &= w - 1) {
            int i = __builtin_ctz(w); if (!(fm_web0 >> i & 1)) memset(fm_h[i], 0, sizeof fm_h[i]);
            for (int k = 0; k < n; k++) fm_h[i][(fm_t + (uint32_t)k) & 63] = 0;
            if (on >> i & 1) mv_[i].hist = 1;
        }
        for (uint32_t w = web; w; w &= w - 1) { int i = __builtin_ctz(w); if (mv_[i].mdl >= 5 && ((mv_[i].xs > i && (on >> mv_[i].xs & 1)) || (mv_[i].ys > i && (on >> mv_[i].ys & 1)))) one = 1; }
        if (one) { for (int k = 0; k < n; k++) for (uint32_t w = web; w; w &= w - 1) { int i = __builtin_ctz(w); mix_run(s, i, &mv_[i], k, k + 1, mixl, mixr); } }
        else for (uint32_t w = web; w; w &= w - 1) { int i = __builtin_ctz(w); mix_run(s, i, &mv_[i], 0, n, mixl, mixr); }
    }
    fm_web0 = srcs;
    for (uint32_t w = on & ~web; w; w &= w - 1) { int i = __builtin_ctz(w); if (mv_[i].sdl) mix_voice(s, i, &mv_[i], n, mixl, mixr); }     /* a voice heard nowhere waits */
    for (uint32_t w = on; w; w &= w - 1) { int i = __builtin_ctz(w); s->aud[i].pos = mv_[i].pos; s->aud[i].back = (uint8_t)mv_[i].back; s->aud[i].eg = (uint8_t)mv_[i].eg; s->aud[i].att = mv_[i].att; }
    fm_t += (uint32_t)n;
    if (dsp_hold > 0) dsp_hold -= n;
    else if (ds_dsp_rest > 0) ds_dsp_rest -= n;
    else if (dsp_n && !ds_dsp_off) {
        int gl[16], gr[16], who[16], any = 0; int32_t ef[16];
        for (int i = 0; i < 16; i++) {                                            /* the outputs' levels and places (EFSDL, EFPAN) */
            uint32_t r = s->scsp[i * 0x20 + 0x17], pa = (r & 15) == 15 ? 1024 : (r & 15) * 32, l = r >> 5; int b = l ? (int)(7 - l) * 64 : 1024, x = b + ((r & 16) ? (int)pa : 0), y = b + ((r & 16) ? 0 : (int)pa);
            gl[i] = x < 1024 ? att_gain[x] : 0; gr[i] = y < 1024 ? att_gain[y] : 0; if (gl[i] | gr[i]) who[any++] = i;
        }
        for (int i = 0; i < 16; i++) for (int k = 0; k < n; k++) { int32_t *q = &dsp_mix[i][k]; if (*q > 0x7FFFF) *q = 0x7FFFF; else if (*q < -0x80000) *q = -0x80000; }
        ds_dsp_cnt[1] += (uint32_t)n; { int32_t q = dsp_mix[0][0] | dsp_mix[1][0]; if (q < 0) q = -q; if ((uint32_t)q > ds_dsp_cnt[2]) ds_dsp_cnt[2] = (uint32_t)q; }
        for (int k = 0; k < n; k++) {
            if (!dsp_fast) dsp_step(s, k, ef); else if (ds_dsp_check && (ds_dsp_check++ & 15) == 1) dsp_both(s, k, ef); else dsp_run(s, k, ef);
            { int32_t q = ef[0] < 0 ? -ef[0] : ef[0]; if ((uint32_t)q > ds_dsp_cnt[3]) ds_dsp_cnt[3] = (uint32_t)q; }
            for (int z = 0; z < any; z++) { int i = who[z], v = ef[i] > 32767 ? 32767 : ef[i] < -32768 ? -32768 : ef[i]; mixl[k] += (v * gl[i]) >> 15; mixr[k] += (v * gr[i]) >> 15; }
        }
    }
    int mv = scsp_w(s, 0x400) & 15, mg = att_gain[(15 - mv) * 32];               /* master volume: 3 dB a step (STAND-IN scale) */
    for (int k = 0; k < n; k++) {
        int l = (mixl[k] * mg) >> 15, rr = (mixr[k] * mg) >> 15;
        if (l > 32767 || l < -32768 || rr > 32767 || rr < -32768) s->aud_clip++;
        if (!ds_soft_off) { l = soft(l); rr = soft(rr); }
        if (l > 32767) l = 32767; if (l < -32768) l = -32768; if (rr > 32767) rr = 32767; if (rr < -32768) rr = -32768;
        if (ds_aud_cap && ds_aud_capn < ds_aud_capmax) { ds_aud_cap[ds_aud_capn * 2] = (int16_t)l; ds_aud_cap[ds_aud_capn * 2 + 1] = (int16_t)rr; ds_aud_capn++; }
        uint32_t w = s->aud_w & 8191; s->aud_buf[w * 2] = (int16_t)l; s->aud_buf[w * 2 + 1] = (int16_t)rr; s->aud_w++;
        if (s->aud_w - s->aud_r > 8192) s->aud_r = s->aud_w - 8192;          /* nobody is taking them: keep the newest */
    }
}
/* advance the SCSP by n sound samples (44100 a second): the three timers count at 44100 >> prescale and flag when they pass 0xFF */
static void scsp_samples(ds_sat *s, int n) {
    if (n > 0) { vox_samples(s, n); aud_mix(s, n); }
    for (int i = 0; i < n; i++) {
        for (int t = 0; t < 3; t++) {
            uint32_t r = 0x418 + (uint32_t)t * 2;
            uint16_t tv = scsp_w(s, r);
            int pre = (tv >> 8) & 7;
            if (++s->tim_sub[t] < (1u << pre)) continue;
            s->tim_sub[t] = 0;
            uint16_t cnt = (uint16_t)((tv & 0xFF) + 1);
            if (cnt > 0xFF) { cnt = 0; s->scipd |= (uint16_t)(0x40 << t); s->mcipd |= (uint16_t)(0x40 << t); }
            st(s->scsp + r, (uint32_t)((tv & 0xFF00) | cnt), 2);
        }
        s->scipd |= 0x400; s->mcipd |= 0x400;
    }
    scsp_irq(s);
}
static uint32_t snd_bus_rd(void *b, uint32_t a, int size) {
    ds_sat *s = b; a &= 0xFFFFFF;
    if (a >= 0x100000 && a < 0x101000) {
        uint32_t off = a - 0x100000;
        /* the sound driver's main loop (SDDRVS 0x10E6) reads SCIPD for timer A and loops back when it has not fired:
         * nothing more happens until the timer does, so the rest of this line's time is skipped (timing STAND-IN) */
        if ((off & 0xFFE) == 0x420 && !(s->scipd & 0x40)) s->snd.cyc = 0;
        return scsp_rd(s, off, size, 0);
    }
    return 0;
}
static void snd_bus_wr(void *b, uint32_t a, uint32_t v, int size) {
    ds_sat *s = b; a &= 0xFFFFFF;
    if (a >= 0x100000 && a < 0x101000) scsp_wr(s, a - 0x100000, v, size);
}

/* ---- each CPU's free-running timer (FRC, 0xFFFFFE12): counts the machine's time / 8, 32 or 128 (TCR 0xFFFFFE16) ---- */
static uint64_t now(const ds_sat *s) { return ((uint64_t)s->frame * LINES + (uint64_t)s->line) * INSN_PER_LINE + (uint64_t)(s->cur ? 0 : s->pos); }
static uint16_t frc(ds_sat *s) {
    int k = s->cur, d = (OC(s)[0x16] & 3) == 0 ? 8 : (OC(s)[0x16] & 3) == 1 ? 32 : 128;
    return (uint16_t)(s->frc_base[k] + (now(s) - s->frc_t0[k]) / (uint64_t)d);
}

/* ---- the bus ---- */
uint32_t ds_sat_rd(ds_sat *s, uint32_t a, int size) {
    uint32_t area = a >> 29;
    if (area == 6) return ld(s->onchip_ram + (a & 0xFFF), size);                /* 0xC0000000: cache used as RAM */
    if (area == 7) {
        uint32_t o = a & 0x1FF;
        if (a < 0xFFFFFE00) return 0;
        if (o == 0x12) { uint16_t v = frc(s); s->frc_latch[s->cur] = (uint8_t)v; return size == 1 ? (uint32_t)(v >> 8) : v; }
        if (o == 0x13) return s->frc_latch[s->cur];
        if (o >= 0x100 && o < 0x120) { if ((o & 0x1C) == 0x04) o = 0x114; return ld(OC(s) + o, size); }
        return ld(OC(s) + o, size);
    }
    if (area > 1) return 0;
    uint32_t p = a & 0x1FFFFFFF;
    if (p < 0x00080000) return size == 2 && p < 0x1000 ? 0xF000 | (p & 0xFFF) : 0;  /* BIOS ROM: function addresses run the stand-ins */
    if (p >= 0x06000000) return ld(s->hwram + (p & 0xFFFFF), size);
    if ((p & 0xFFF00000) == 0x00200000) return ld(s->lwram + (p & 0xFFFFF), size);
    if ((p & 0xFFF80000) == 0x00100000) {
        uint32_t r = p & 0x7F;
        if (r >= 0x21 && r <= 0x5F) return s->smpc_oreg[(r - 0x21) >> 1];
        if (r == 0x61) return s->smpc_sr;
        if (r == 0x63) return s->smpc_sf;
        if (r == 0x75 || r == 0x77) return 0xFF;
        return 0;
    }
    if ((p & 0xFFF80000) == 0x00180000) return size == 1 ? (p & 1 ? s->bram[(p & 0xFFFF) >> 1] : 0xFF) : size == 2 ? 0xFF00u | s->bram[(p & 0xFFFF) >> 1] : 0xFF00FF00u | (uint32_t)s->bram[(p & 0xFFFF) >> 1] << 16 | s->bram[((p + 2) & 0xFFFF) >> 1];   /* on the odd addresses */
    if (p >= 0x05800000 && p < 0x05900000) return cd_rd(s, p & 0xFFFF, size);
    if (p >= 0x05A00000 && p < 0x05B00000) { uint32_t v = ld(s->sndram + (p & 0x7FFFF), size); s->t_sring[s->t_srd_n & 31][0] = p & 0x7FFFF; s->t_sring[s->t_srd_n & 31][1] = v | (uint32_t)size << 28; s->t_srd_n++; s->t_srd_a = p & 0x7FFFF; s->t_srd_v = v; return v; }
    if (p >= 0x05B00000 && p < 0x05C00000) { SND_LOCK(s); uint32_t v = scsp_rd(s, p & 0xFFF, size, 1); SND_UNLOCK(s); s->t_scr_n++; s->t_scr_a = p & 0xFFF; s->t_scr_v = v; return v; }
    if (p >= 0x05C00000 && p < 0x05C80000) return ld(s->vdp1vram + (p & 0x7FFFF), size);
    if (p >= 0x05C80000 && p < 0x05D00000) return ld(s->vdp1fb + (p & 0x3FFFF), size);
    if (p >= 0x05D00000 && p < 0x05E00000) { uint32_t r = p & 0x1F; if (r == 0x10) return 2; return ld(s->vdp1reg + r, size); }   /* EDSR: drawing done */
    if (p >= 0x05E00000 && p < 0x05F00000) return ld(s->vdp2vram + (p & 0x7FFFF), size);
    if (p >= 0x05F00000 && p < 0x05F80000) return ld(s->cram + (p & 0xFFF), size);
    if (p >= 0x05F80000 && p < 0x05FC0000) {
        uint32_t r = p & 0x1FF;
        if (r == 0x04) return (s->line >= VBLANK_LINE ? 8 : 0) | (s->pos > INSN_PER_LINE * 4 / 5 ? 4 : 0) | (s->frame & 1 ? 2 : 0);   /* TVSTAT */
        if (r == 0x0A) return (uint32_t)s->line;                                                                                  /* VCNT */
        return ld(s->vdp2reg + r, size);
    }
    if (p >= 0x05FE0000 && p < 0x05FF0000) {
        uint32_t r = p & 0xFF;
        if (r == 0x7C) return 0;                                  /* DMA status: idle */
        if (r == 0xA4) return s->ist;
        if (r == 0xA0) return s->ims;
        if (r == 0xC4) return 4;                                  /* SCU version */
        return ld(s->scureg + r, size);
    }
    if (p >= 0x02000000 && p < 0x05000000) return size == 1 ? 0xFF : size == 2 ? 0xFFFF : 0xFFFFFFFF;   /* no cartridge */
    return 0;
}

void ds_sat_wr(ds_sat *s, uint32_t a, uint32_t v, int size) {
    uint32_t area = a >> 29;
    if (area == 6) { st(s->onchip_ram + (a & 0xFFF), v, size); return; }
    if (area == 7) {
        if (a < 0xFFFFFE00) return;
        uint32_t o = a & 0x1FF;
        if (o == 0x12 || o == 0x13) {                            /* FRC write (high byte, then low byte; 16-bit at once) */
            uint16_t cur = frc(s), v16 = size == 2 ? (uint16_t)v : o == 0x12 ? (uint16_t)((v << 8) | (cur & 0xFF)) : (uint16_t)((cur & 0xFF00) | (v & 0xFF));
            s->frc_base[s->cur] = v16; s->frc_t0[s->cur] = now(s); return;
        }
        if (o == 0x11 && size == 1) { uint8_t old = OC(s)[0x11]; OC(s)[0x11] = (uint8_t)((old & v & 0x8E) | (v & 0x01)); return; }   /* FTCSR: flags only clear */
        st(OC(s) + o, v, size);
        if (o == 0x92 && (v & 0x10)) ds_sh2_purge(s->cur ? &s->slave : &s->cpu);   /* CCR CP: the whole cache purged */
        if (o == 0x104) divu(s, 0);
        else if (o == 0x114) divu(s, 1);
        else if (o == 0x18C) dmac(s, 0);
        else if (o == 0x19C) dmac(s, 1);
        else if (o == 0x1B0) { dmac(s, 0); dmac(s, 1); }
        return;
    }
    if (area == 2) { ds_sh2_purge_line(s->cur ? &s->slave : &s->cpu, a); return; }   /* 0x40000000: one cache line purged */
    if (area > 1) return;
    uint32_t p = a & 0x1FFFFFFF;
    if (p >= 0x06000000) {
        if (s->cpu.wline && ((p & 0xFFFFF) >> 4) == s->cpu.wline) { s->cpu.wn++; s->cpu.wpc = s->cpu.pc; s->cpu.wpr = s->cpu.pr; s->cpu.wa = a; s->cpu.wdma = 1 + (uint32_t)s->in_dma * 0 + (uint32_t)(s->in_dma ? 1 : 0); }
        if (s->in_dma) {                                           /* a CPU that has this line cached keeps seeing the old bytes */
            uint32_t l = (p & 0xFFFFF) >> 4; int kept = 0;
            for (int k = 0; k < 2; k++) {
                ds_sh2 *x = k ? &s->slave : &s->cpu;
                if (!x->ran || !x->ran[l]) continue;
                if (!x->stale[l]) { memcpy(x->shadow + l * 16, s->hwram + l * 16, 16); x->stale[l] = 1; }
                kept = 1;
            }
            st(s->hwram + (p & 0xFFFFF), v, size);
            if (!kept) ds_sh2_code_written(&s->cpu, p);
            return;
        }
        st(s->hwram + (p & 0xFFFFF), v, size); ds_sh2_code_written(&s->cpu, p); return;
    }
    if ((p & 0xFFF00000) == 0x00200000) { st(s->lwram + (p & 0xFFFFF), v, size); return; }
    if ((p & 0xFFF80000) == 0x00100000) {
        uint32_t r = p & 0x7F;
        if (size == 2) { r |= 1; v &= 0xFF; }
        if (r >= 0x01 && r <= 0x0D) { s->smpc_ireg[(r - 1) >> 1] = (uint8_t)v; if (r == 0x01 && s->smpc_cont && (v & 0x80)) { s->smpc_cont = 0; smpc_pad(s); irq_raise(s, 7); } }
        else if (r == 0x1F) smpc_command(s, (uint8_t)v);
        else if (r == 0x63) s->smpc_sf = (uint8_t)v;
        return;
    }
    if ((p & 0xFFF80000) == 0x00180000) { for (int i = 0; i < size; i++) if ((p + (uint32_t)i) & 1) s->bram[((p + (uint32_t)i) & 0xFFFF) >> 1] = (uint8_t)(v >> (8 * (size - 1 - i))); return; }
    if ((p & 0xFF800000) == 0x01000000) {                         /* signal the other CPU: its free-running timer's input capture (ICF) */
        uint8_t *o = (p & 0x00800000) ? s->onchip : s->onchip2;    /* 0x01000000 = to the slave, 0x01800000 = to the master */
        o[0x11] |= 0x80;
        if (o[0x10] & 0x80) logf_(s, "FRT capture interrupt wanted (not done)");
        return;
    }
    if (p >= 0x05800000 && p < 0x05900000) { if (s->cdb) { if ((p & 0x3C) == 0x24) { ds_sh2 *c_ = s->cur ? &s->slave : &s->cpu; uint32_t *e = s->t_cdw[s->t_cdw_n++ & 15]; e[0] = c_->pc | (uint32_t)s->cur << 31; e[1] = c_->pr; for (int q = 0; q < 4; q++) e[2 + q] = ((c_->r[15] >> 20) & 0xFF) == 0x60 ? (uint32_t)s->hwram[(c_->r[15] + 4 * q) & 0xFFFFF] << 24 | (uint32_t)s->hwram[(c_->r[15] + 4 * q + 1) & 0xFFFFF] << 16 | (uint32_t)s->hwram[(c_->r[15] + 4 * q + 2) & 0xFFFFF] << 8 | s->hwram[(c_->r[15] + 4 * q + 3) & 0xFFFFF] : 0; } ds_cdb_wr(s->cdb, p & 0xFFFF, v, size); if (ds_cdb_polling(s->cdb)) { (s->cur ? &s->slave : &s->cpu)->idle_hint = 1; if (!s->cur) s->cd_wait = 1; }   /* only waiting for the drive: the rest of this line is skipped, as for a wait loop */ int q = ds_cdb_irq(s->cdb); if (q && !s->cd_irq) irq_raise(s, 16); s->cd_irq = q; } return; }
    if (p >= 0x05A00000 && p < 0x05B00000) { st(s->sndram + (p & 0x7FFFF), v, size); if (s->snd_ext) s->snd_wtime[(p & 0x7FFFF) >> 12] = s->game_smp | 1; s->snd_wn += (uint32_t)size; s->snd_wlast = p & 0x7FFFF; return; }
    if (p >= 0x05B00000 && p < 0x05C00000) { SND_LOCK(s); scsp_wr(s, p & 0xFFF, v, size); SND_UNLOCK(s); return; }
    if (p >= 0x05C00000 && p < 0x05C80000) { st(s->vdp1vram + (p & 0x7FFFF), v, size); s->d1dirty[(p & 0x7FFFF) >> 12] = 1; s->d1dirty[((p + (uint32_t)size - 1) & 0x7FFFF) >> 12] = 1; return; }
    if (p >= 0x05C80000 && p < 0x05D00000) { st(s->vdp1fb + (p & 0x3FFFF), v, size); return; }
    if (p >= 0x05D00000 && p < 0x05E00000) {
        uint32_t r = p & 0x1F; st(s->vdp1reg + r, v, size);
        if (r == 0x04) { int m = (int)(v & 3); s->vdp1_auto = m == 2; if (m == 1) { if (s->draw_skip) {} else if (s->vdp1_hook) s->vdp1_hook(s->vdp1_ctx, s); else ds_vdp1_draw(s); irq_raise(s, 13); } }   /* PTMR: draw now / every frame */
        return;
    }
    if (p >= 0x05E00000 && p < 0x05F00000) { st(s->vdp2vram + (p & 0x7FFFF), v, size); s->d2dirty[(p & 0x7FFFF) >> 12] = 1; s->d2dirty[((p + (uint32_t)size - 1) & 0x7FFFF) >> 12] = 1; return; }
    if (p >= 0x05F00000 && p < 0x05F80000) { st(s->cram + (p & 0xFFF), v, size); return; }
    if (p >= 0x05F80000 && p < 0x05FC0000) { st(s->vdp2reg + (p & 0x1FF), v, size); return; }
    if (p >= 0x05FE0000 && p < 0x05FF0000) {
        uint32_t r = p & 0xFF;
        if (r == 0xA0) { if (v != s->ims) logf_(s, "SCU mask %08X written (size %d, pr %08X)", (unsigned)v, size, (unsigned)s->cpu.pr); s->ims = v; irq_update(s); return; }
        if (r == 0xA4) { s->ist &= v; irq_update(s); return; }
        st(s->scureg + r, v, size);
        if (r < 0x60 && (r & 0x1F) == 0x10 && (v & 0x100) && (v & 1)) {
            int lv = (int)(r >> 5);
            if ((ld(s->scureg + lv * 0x20 + 0x14, 4) & 7) == 7) scu_dma(s, lv);   /* start now */
        }
        return;
    }
}
static uint32_t bus_rd(void *b, uint32_t a, int size) { return ds_sat_rd(b, a, size); }
static void bus_wr(void *b, uint32_t a, uint32_t v, int size) { ds_sat_wr(b, a, v, size); }

/* ---- stand-ins for the BIOS routines (function table 0x06000200..0x060003FF) and the file library ---- */
static int find_file(ds_sat *s, const char *nm) {
    for (int i = 0; i < s->nfiles; i++) {
        const char *a = s->files[i].name, *b = nm;
        while (*a && *a != ';' && *b && toupper((unsigned char)*a) == toupper((unsigned char)*b)) { a++; b++; }
        if ((!*a || *a == ';') && !*b) return i;
    }
    return -1;
}
static void push(ds_sat *s, ds_sh2 *c, uint32_t v) { c->r[15] -= 4; ds_sat_wr(s, c->r[15], v, 4); }
static uint32_t pop(ds_sat *s, ds_sh2 *c) { uint32_t v = ds_sat_rd(s, c->r[15], 4); c->r[15] += 4; return v; }
/* ---- the backup library (STAND-IN for the BIOS's; its calls and results as the Saturn's published library interface has them) ----
 * BUP_Init is the routine at 0x06000358; it leaves the address of the other routines' table at 0x06000354. Device 0 is the built-in
 * 32 KB memory; 1 (a memory cartridge) and 2 are "not there". */
static int bup_commit(ds_sat *s, const uint8_t *old) {
    if (!s->bup_commit || s->bup_commit(s->bup_ctx, s->bram)) { s->bup_saves++; return BUP_OK; }
    memcpy(s->bram, old, BUP_SIZE); s->bup_fails++; logf_(s, "backup memory: could not be written to the card"); return BUP_WRITE_PROTECT;
}
static void bup_name(ds_sat *s, uint32_t a, char nm[12]) { memset(nm, 0, 12); for (int i = 0; i < 11; i++) if (!(nm[i] = (char)ds_sat_rd(s, a + (uint32_t)i, 1))) break; }
static uint32_t bup_call(ds_sat *s, int fn, const uint32_t *r) {
    static uint8_t old[BUP_SIZE], buf[BUP_SIZE]; char nm[12]; int e;
    if (fn >= 1 && fn <= 8 && r[4] != 0) return BUP_NON;
    if (fn >= 3 && fn <= 8 && !ds_bup_formatted(s->bram)) return fn == 7 ? 0 : BUP_UNFORMAT;
    memcpy(old, s->bram, BUP_SIZE);
    switch (fn) {
    case 1: return BUP_OK;                                                                              /* SelPart(device, number) */
    case 2: ds_bup_format(s->bram); e = bup_commit(s, old); logf_(s, "backup memory: formatted (%d)", e); return (uint32_t)e;                    /* Format(device) */
    case 3: {                                                                                           /* Stat(device, size, out) */
        int fr = ds_bup_free(s->bram), nd = ds_bup_need(r[5] > BUP_SIZE ? BUP_SIZE : r[5]);
        const uint32_t v[6] = { BUP_SIZE, BUP_BLOCKS, BUP_BLOCK, fr ? (uint32_t)(fr * (BUP_BLOCK - 6) - 30) : 0, (uint32_t)fr, (uint32_t)(fr / nd) };
        for (int i = 0; i < 6; i++) ds_sat_wr(s, r[6] + (uint32_t)i * 4, v[i], 4);
        return BUP_OK; }
    case 4: {                                                                                           /* Write(device, entry, data, do not overwrite) */
        ds_bupfile f; memset(&f, 0, sizeof f); bup_name(s, r[5], f.name);
        for (int i = 0; i < 10; i++) f.comment[i] = (char)ds_sat_rd(s, r[5] + 12 + (uint32_t)i, 1);
        f.lang = (uint8_t)ds_sat_rd(s, r[5] + 23, 1); f.date = ds_sat_rd(s, r[5] + 24, 4); f.size = ds_sat_rd(s, r[5] + 28, 4);
        if (f.size > BUP_SIZE) return BUP_NOT_ENOUGH;
        for (uint32_t i = 0; i < f.size; i++) buf[i] = (uint8_t)ds_sat_rd(s, r[6] + i, 1);
        e = ds_bup_write(s->bram, &f, buf, (r[7] & 0xFF) != 0); if (!e) e = bup_commit(s, old);
        logf_(s, "backup memory: write %s, %u bytes: %d", f.name, (unsigned)f.size, e); return (uint32_t)e; }
    case 5: case 8: {                                                                                   /* Read(device, name, out) / Verify(device, name, data) */
        uint32_t n = 0; bup_name(s, r[5], nm); e = ds_bup_read(s->bram, nm, buf, BUP_SIZE, &n);
        if (!e && fn == 5) for (uint32_t i = 0; i < n; i++) ds_sat_wr(s, r[6] + i, buf[i], 1);
        if (!e && fn == 8) for (uint32_t i = 0; i < n; i++) if (buf[i] != (uint8_t)ds_sat_rd(s, r[6] + i, 1)) { e = BUP_NO_MATCH; break; }
        logf_(s, "backup memory: %s %s: %d", fn == 5 ? "read" : "check", nm, e); return (uint32_t)e; }
    case 6: bup_name(s, r[5], nm); e = ds_bup_delete(s->bram, nm); if (!e) e = bup_commit(s, old); logf_(s, "backup memory: delete %s: %d", nm, e); return (uint32_t)e;
    case 7: {                                                                                           /* Dir(device, name's beginning, places, out): how many; negative when over the places */
        static ds_bupfile l[BUP_BLOCKS]; bup_name(s, r[5], nm); int mx = (int)(r[6] & 0xFFFF), n = ds_bup_list(s->bram, nm, l, BUP_BLOCKS);
        for (int i = 0; i < n && i < mx; i++) { uint32_t a = r[7] + (uint32_t)i * 36;
            for (int k = 0; k < 12; k++) ds_sat_wr(s, a + (uint32_t)k, (uint8_t)l[i].name[k], 1);
            for (int k = 0; k < 11; k++) ds_sat_wr(s, a + 12 + (uint32_t)k, (uint8_t)l[i].comment[k], 1);
            ds_sat_wr(s, a + 23, l[i].lang, 1); ds_sat_wr(s, a + 24, l[i].date, 4); ds_sat_wr(s, a + 28, l[i].size, 4); ds_sat_wr(s, a + 32, l[i].blocks, 2); }
        return (uint32_t)(n > mx ? -n : n); }
    case 9: { uint8_t d[6]; ds_bup_date(r[4], d); for (int i = 0; i < 6; i++) ds_sat_wr(s, r[5] + (uint32_t)i, d[i], 1); return BUP_OK; }   /* GetDate(minutes, out) */
    case 10: { uint8_t d[6]; for (int i = 0; i < 6; i++) d[i] = (uint8_t)ds_sat_rd(s, r[4] + (uint32_t)i, 1); return ds_bup_minutes(d); }     /* SetDate(date): minutes */
    }
    return BUP_OK;
}
static uint32_t gfs_pos[3000];   /* each open file's read position */
static int hle(void *bus, ds_sh2 *c, int id) {
    ds_sat *s = bus;
    uint32_t *r = c->r;
    if (id >= (int)VEC_TRAP && id < (int)RET_TRAP) {             /* an interrupt arrived (PC and SR are on the stack) */
        int v = (id - (int)VEC_TRAP) / 2; uint32_t fn = s->ufn[s->cur][v];
        if (!fn) { c->pc = pop(s, c); c->sr = pop(s, c) & 0x3F3; ds_sh2_exc_return(c); return 1; }
        if (s->ufull[s->cur][v]) { for (int i = 0; i < 8; i++) push(s, c, r[i]); push(s, c, c->mach); push(s, c, c->macl); }
        /* the BIOS's call of a SYS_SETUINT routine for an SCU interrupt keeps the SCU mask as it was when the interrupt came
         * and puts it back afterwards, so a mask change made inside the routine does not last. The game relies on this: A.BIN's
         * VBlank-IN routine calls SYS_CHGSCUIM(0x80, 0) every frame (which, kept, would unmask everything), and TITLE/OPENING
         * mask their timer-0 routine when they end; without the put-back, timer 0 later ran the next program's bytes ("now
         * loading" crash, attract-loop crash). MY READING of the BIOS (as the HLE BIOS of Yabause has it), from the game's behaviour. */
        int keepm = s->uscu[s->cur][v] && v >= 0x40 && v < 0x60;
        if (keepm) { push(s, c, s->ims); s->mdepth[s->cur]++; }
        push(s, c, c->pr);
        c->pr = keepm ? RET_TRAPM : s->ufull[s->cur][v] ? RET_TRAPF : RET_TRAP; c->pc = fn;
        return 1;
    }
    if (id == (int)RET_TRAP || id == (int)RET_TRAPF || id == (int)RET_TRAPM) {
        c->pr = pop(s, c);
        if (id == (int)RET_TRAPM) { uint32_t m = pop(s, c); if (s->mdepth[s->cur]) s->mdepth[s->cur]--; if (m != s->ims) { s->ims = m; ds_sat_wr(s, 0x06000348, m, 4); irq_update(s); } id = (int)RET_TRAPF; }
        if (id == (int)RET_TRAPF) { c->macl = pop(s, c); c->mach = pop(s, c); for (int i = 7; i >= 0; i--) r[i] = pop(s, c); }
        c->pc = pop(s, c); c->sr = pop(s, c) & 0x3F3; ds_sh2_exc_return(c);   /* the end of the interrupt, as an RTE */
        return 1;
    }
    if (id > (int)BUP_TRAP && id <= (int)BUP_TRAP + 40 && !(id & 3)) { r[0] = bup_call(s, (id - (int)BUP_TRAP) / 4, r); c->pc = c->pr; return 1; }
    switch (id) {
    case 0x358:                                                                                       /* BUP_Init(library space, work space, out: the devices) */
        ds_sat_wr(s, 0x06000354, r[5], 4);
        for (uint32_t i = 1; i <= 10; i++) ds_sat_wr(s, r[5] + i * 4, BUP_TRAP + i * 4, 4);
        for (uint32_t i = 0; i < 3; i++) { ds_sat_wr(s, r[6] + i * 4, i == 0, 2); ds_sat_wr(s, r[6] + i * 4 + 2, i == 0, 2); }
        break;
    case 0x300: case 0x310:                                                                           /* SYS_SETUINT / SYS_SETSINT */
        if (r[4] >= 0x40 && r[4] < 0x60) logf_(s, "%s %02X = %08X (cpu %d, pr %08X)", id == 0x310 ? "SETSINT" : "SETUINT", (unsigned)r[4], (unsigned)r[5], s->cur, (unsigned)c->pr);
        if (r[4] < 128) { s->ufn[s->cur][r[4]] = r[5]; s->ufull[s->cur][r[4]] = 1; s->uscu[s->cur][r[4]] = id == 0x300;   /* the BIOS keeps r0-r7, MACH, MACL for both: the games pass plain C functions (SBL INT_SetFunc uses SYS_SETUINT), which clobber them */ ds_sat_wr(s, c->vbr + r[4] * 4, VEC_TRAP + r[4] * 2, 4); }
        break;
    case 0x304: case 0x314: r[0] = r[4] < 128 ? s->ufn[s->cur][r[4]] : 0; break;                    /* SYS_GETUINT / SYS_GETSINT */
        case 0x320: if (s->cpu.jquiet) s->cpu.jquiet(s->cpu.jit);                                                                                      /* SYS_CHGSYSCK */
            /* the BIOS changes the clock with the SMPC's CKCHG320/CKCHG352 command, which resets the SCU (on the real machine
             * also VDP1, VDP2, the SCSP and the slave CPU: not modelled here). The timers stop, the interrupt status clears and
             * the mask goes to its reset value. A.BIN's system init (06019DEE) calls this before every program it starts; that
             * is what keeps TITLE's timer-0 routine (06028788) from running once OPENING is put back over it. */
            ds_sat_wr(s, 0x06000324, r[4], 4);
            if (s->ck_logs < 20) { s->ck_logs++; logf_(s, "SYS_CHGSYSCK %u: SCU reset (pr %08X)", (unsigned)r[4], (unsigned)c->pr); }
            st(s->scureg + 0x90, 0, 4); st(s->scureg + 0x94, 0, 4); st(s->scureg + 0x98, 0, 4);
            s->ist = 0; s->ims = 0xBFFF; ds_sat_wr(s, 0x06000348, s->ims, 4); irq_update(s);
            break;
    case 0x330: { int k = r[4] & 255; r[0] = s->sem[k] ? 0 : 1; s->sem[k] = 1; break; }             /* SYS_TASSEM */
    case 0x334: s->sem[r[4] & 255] = 0; break;                                                       /* SYS_CLRSEM */
    case 0x340: if (r[4] != s->ims) logf_(s, "SCU mask %08X set (pr %08X)", (unsigned)r[4], (unsigned)c->pr); s->ims = r[4]; ds_sat_wr(s, 0x06000348, r[4], 4); irq_update(s); break;            /* SYS_SETSCUIM */
    case 0x344: if (((s->ims & r[4]) | r[5]) != s->ims && !s->mdepth[s->cur]) logf_(s, "SCU mask %08X changed (pr %08X)", (unsigned)((s->ims & r[4]) | r[5]), (unsigned)c->pr); s->ims = (s->ims & r[4]) | r[5]; ds_sat_wr(s, 0x06000348, s->ims, 4); irq_update(s); break;   /* SYS_CHGSCUIM */
    case 0x800: {                                                                                     /* GFS_NameToId(name) */
        char nm[40]; int k = 0; for (; k < 39; k++) { nm[k] = (char)ds_sat_rd(s, r[4] + k, 1); if (!nm[k]) break; } nm[k] = 0;
        int i = find_file(s, nm); r[0] = i < 0 ? (uint32_t)-1 : (uint32_t)(i + 2);
        if (i < 0) logf_(s, "file not found: %s", nm);
        break;
    }
    case 0x801: {                                                                                     /* GFS_Load(id, sector, buf, size) */
        int i = (int)r[4] - 2; uint32_t sec = r[5], buf = r[6]; int32_t want = (int32_t)r[7];
        if (i < 0 || i >= s->nfiles || sec * 2048 >= s->files[i].size) { r[0] = (uint32_t)-1; logf_(s, "bad load id %d", (int)r[4]); break; }
        uint32_t n = s->files[i].size - sec * 2048; if (want >= 0 && (uint32_t)want < n) n = (uint32_t)want;
        uint8_t *d = ds_disc_read_extent(s->disc, s->files[i].lba + sec, n);
        if (!d) { r[0] = (uint32_t)-1; break; }
        for (uint32_t k = 0; k < n; k++) ds_sat_wr(s, buf + k, d[k], 1);
        free(d); r[0] = n;
        logf_(s, "load %s -> %08X (%u)", s->files[i].name, (unsigned)buf, (unsigned)n);
        break;
    }
    case 0x802: {                                                                                     /* GFS_Open(id): the handle is the id */
        int i = (int)r[4] - 2;
        if (i < 0 || i >= s->nfiles) { r[0] = 0; logf_(s, "bad open id %d", (int)r[4]); break; }
        gfs_pos[i] = 0; r[0] = r[4]; break;
    }
    case 0x803: {                                                                                     /* GFS_GetFileInfo(h, &sector size, &sectors, &last sector bytes) */
        int i = (int)r[4] - 2; if (i < 0 || i >= s->nfiles) break;
        uint32_t sz = s->files[i].size, ns = (sz + 2047) / 2048, last = sz - (ns ? ns - 1 : 0) * 2048;
        if (r[5]) ds_sat_wr(s, r[5], 2048, 4);
        if (r[6]) ds_sat_wr(s, r[6], ns, 4);
        if (r[7]) ds_sat_wr(s, r[7], last, 4);
        break;
    }
    case 0x804: {                                                                                     /* GFS_Fread(h, sectors, buf, bytes): reads on from where the last read stopped */
        int i = (int)r[4] - 2; uint32_t buf = r[6], want = r[7];
        if (i < 0 || i >= s->nfiles) { r[0] = (uint32_t)-1; break; }
        uint32_t pos = gfs_pos[i], sz = s->files[i].size; if (r[5] * 2048 < want) want = r[5] * 2048;
        uint32_t n = pos >= sz ? 0 : sz - pos; if (want < n) n = want;
        uint8_t *d = n ? ds_disc_read_extent(s->disc, s->files[i].lba + pos / 2048, n) : NULL;
        if (n && !d) { r[0] = (uint32_t)-1; break; }
        for (uint32_t k = 0; k < n; k++) ds_sat_wr(s, buf + k, d[k], 1);
        free(d); gfs_pos[i] = pos + (n + 2047) / 2048 * 2048; r[0] = n;
        logf_(s, "read %s -> %08X (%u)", s->files[i].name, (unsigned)buf, (unsigned)n);
        break;
    }
    case 0x805: r[0] = 0; break;                                                                      /* GFS_Close */
    case 0x26C:                                                                                       /* STAND-IN: BIOS 0x26C (asked for when the pad poll returns bit 5; role not known) */
        if (!s->warned26c) { s->warned26c = 1; logf_(s, "BIOS 26C asked (ignored)"); }
        break;
    default:
        if (id < 0x800) logf_(s, "BIOS call %03X (r4=%X) not known", id, (unsigned)r[4]);
        else logf_(s, "stand-in %03X not known", id);
        r[0] = 0; break;
    }
    c->pc = c->pr;
    return 1;
}

static void put16(uint8_t *m, uint32_t a, uint16_t v) { m[a & 0xFFFFF] = (uint8_t)(v >> 8); m[(a + 1) & 0xFFFFF] = (uint8_t)v; }
static void put32(uint8_t *m, uint32_t a, uint32_t v) { put16(m, a, (uint16_t)(v >> 16)); put16(m, a + 2, (uint16_t)v); }

ds_sat *ds_sat_new(ds_disc *d) {
    ds_sat *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->disc = d;
    s->hwram = calloc(1, 0x100000); s->lwram = calloc(1, 0x100000);
    s->vdp1vram = calloc(1, 0x80000); s->vdp1fb = calloc(1, 0x40000); s->vdp2vram = calloc(1, 0x80000);
    s->cram = calloc(1, 0x1000); s->sndram = calloc(1, 0x80000); s->onchip_ram = calloc(1, 0x1000); s->bram = calloc(1, 0x10000);
    s->files = calloc(3000, sizeof *s->files);
    if (!s->hwram || !s->lwram || !s->vdp1vram || !s->vdp1fb || !s->vdp2vram || !s->cram || !s->sndram || !s->onchip_ram || !s->bram || !s->files) { ds_sat_free(s); return NULL; }
    ds_bup_format(s->bram);                                            /* an empty, formatted memory until the app puts the saved one in */
    s->nfiles = ds_disc_list_root(d, s->files, 3000);
    /* what the BIOS leaves behind: vector table at 0x06000000, function table, interrupt stubs */
    put16(s->hwram, DUMMY_FN & 0xFFFFF, 0x000B); put16(s->hwram, (DUMMY_FN + 2) & 0xFFFFF, 0x0009);
    put16(s->hwram, RTE_FN & 0xFFFFF, 0x002B); put16(s->hwram, (RTE_FN + 2) & 0xFFFFF, 0x0009);
    for (int v = 0; v < 128; v++) put32(s->hwram, (uint32_t)v * 4, VEC_TRAP + (uint32_t)v * 2);   /* no routine yet: plain rte */
    for (uint32_t o = 0x200; o < 0x400; o += 4) put32(s->hwram, o, o);   /* each function's address runs its stand-in */
    put32(s->hwram, 0x324, 0); put32(s->hwram, 0x348, 0xFFFFFFFF);
    s->ims = 0xFFFFFFFF;
    /* IP.BIN (the disc's first 16 sectors) at 0x06002000, the program at 0x06004000 */
    uint8_t *ip = ds_disc_read_extent(d, 0, 0x8000);
    if (ip) { memcpy(s->hwram + 0x2000, ip, 0x2000); free(ip); }
    size_t n = 0; uint8_t *ab = ds_disc_read_file(d, "A.BIN", &n);
    if (!ab || n > 0xFC000) { free(ab); logf_(s, "A.BIN missing"); s->stopped = 1; }
    else { memcpy(s->hwram + 0x4000, ab, n); free(ab); }
    /* the file library calls run the stand-ins */
    /* the game's own file library runs unchanged against the CD block (ds_cdb.c); the old GFS stand-ins (0x800..0x805 below) are no longer patched in */
    s->cdb = ds_cdb_new(d, cd_log, s);
    if (!s->cdb) { ds_sat_free(s); return NULL; }
    ds_sh2 *c = &s->cpu;
    c->ran = c->stale = c->shadow = NULL;
#ifdef DS_CACHE_MODEL                              /* the SH-2 cache model (MY MODEL): off by default, it cost ~17 ms a frame and fixed nothing seen */
    c->ran = calloc(1, 0x10000); c->stale = calloc(1, 0x10000); c->shadow = malloc(0x100000);
#endif
    if (!c->ran || !c->stale || !c->shadow) { free(c->ran); free(c->stale); free(c->shadow); c->ran = c->stale = c->shadow = NULL; }   /* no room: no cache model */
    c->hwram = s->hwram; c->lwram = s->lwram; c->bus = s; c->rd = bus_rd; c->wr = bus_wr; c->hle = hle; c->irq_ack = irq_ack;
    ds_sh2_reset(c, 0x06004000, 0x06002000);
    for (int v = 0; v < 128; v++) put32(s->hwram, SLAVE_VBR + (uint32_t)v * 4, VEC_TRAP + (uint32_t)v * 2);
    memset(s->d1dirty, 1, sizeof s->d1dirty); memset(s->d2dirty, 1, sizeof s->d2dirty);
    for (int k = 0; k < NAT_KINDS; k++) { s->cpu.nat_vleft[k] = 2; s->slave.nat_vleft[k] = 2; }
    s->cpu.nat_check = nat_check; s->slave.nat_check = nat_check;
    s->snd.ram = s->sndram; s->snd.bus = s; s->snd.rd = snd_bus_rd; s->snd.wr = snd_bus_wr;
    ds_sh2 *sl = &s->slave;
    sl->ran = sl->stale = sl->shadow = NULL;
#ifdef DS_CACHE_MODEL
    sl->ran = calloc(1, 0x10000); sl->stale = calloc(1, 0x10000); sl->shadow = malloc(0x100000);
#endif
    if (!sl->ran || !sl->stale || !sl->shadow) { free(sl->ran); free(sl->stale); free(sl->shadow); sl->ran = sl->stale = sl->shadow = NULL; }
    sl->other = &s->cpu; s->cpu.other = sl;
    sl->hwram = s->hwram; sl->lwram = s->lwram; sl->bus = s; sl->rd = bus_rd; sl->wr = bus_wr; sl->hle = hle; sl->irq_ack = NULL;
    logf_(s, "%d files on the disc; program ready", s->nfiles);
    return s;
}
void ds_sat_free(ds_sat *s) {
    if (!s) return;
    ds_cdb_free(s->cdb);
    for (int k = 0; k < 2; k++) { ds_sh2 *x = k ? &s->slave : &s->cpu; free(x->ran); free(x->stale); free(x->shadow); }
    free(s->hwram); free(s->lwram); free(s->vdp1vram); free(s->vdp1fb); free(s->vdp2vram); free(s->cram); free(s->sndram); free(s->onchip_ram); free(s->bram); free(s->files);
    free(s);
}

/* real-time sound: one slice, 8 lines' worth (about 0.5 ms): the SCSP's samples line by line, then the 68000 for the 8 lines,
 * as ds_sat_frame does it when the sound runs with the game */
void ds_sat_sound(ds_sat *s) {
    SND_LOCK(s);
    s->snd_acc += 183300u * 8; scsp_samples(s, (int)(s->snd_acc >> 16)); s->snd_acc &= 0xFFFF;   /* the 8 lines' 22 or 23 samples in one go (the sound CPU only runs after them) */
    if (s->snd_on) {
        s->snd_frame += (uint64_t)ds_m68k_run(&s->snd, 716 * 8);
        if (s->snd.error) { s->snd_on = 0; s->snd_err = 1; }
    }
    SND_UNLOCK(s);
}

/* ---- the check of the movie decoder's native stand-ins (ds_sh2nat.h): the first slices of each kind run both ways, natively
 * and as the game's own code through the interpreter, from the same state; every register and all of work RAM, VDP1 / VDP2 VRAM
 * and colour RAM must come out the same. A difference switches that kind off (the game's own result is kept either way). */
static const char *nat_name[NAT_KINDS] = { "codebook (all entries)", "codebook (picked entries)", "key-frame strip", "in-between strip" };
static int nat_cmp_mem(const uint8_t *a, const uint8_t *b, uint32_t n) { if (!memcmp(a, b, n)) return -1; for (uint32_t i = 0; i < n; i++) if (a[i] != b[i]) return (int)i; return -1; }   /* memcmp first: a byte loop over 3 MB made each check cost a frame or more */
static int nat_check(void *bus, ds_sh2 *c, int k, int budget) {
    ds_sat *s = bus;
    static uint8_t *snap, *res;
    enum { SZ = 0x100000 * 2 + 0x80000 * 2 + 0x1000 };
    if (!snap) { snap = malloc(SZ); res = malloc(SZ); }
    if (!snap || !res) { c->nat_vleft[k] = 0; return ds_sh2_nat_slice(c, k, budget); }
    uint8_t *mem[5] = { s->hwram, s->lwram, s->vdp1vram, s->vdp2vram, s->cram };
    static const uint32_t len[5] = { 0x100000, 0x100000, 0x80000, 0x80000, 0x1000 };
    static const char *mname[5] = { "work RAM-H", "work RAM-L", "VDP1 VRAM", "VDP2 VRAM", "colour RAM" };
    uint32_t o = 0;
    for (int m = 0; m < 5; m++) { memcpy(snap + o, mem[m], len[m]); o += len[m]; }
    ds_sh2 before = *c;
    int n = ds_sh2_nat_slice(c, k, budget);
    ds_sh2 nat = *c;
    o = 0;
    for (int m = 0; m < 5; m++) { memcpy(res + o, mem[m], len[m]); memcpy(mem[m], snap + o, len[m]); o += len[m]; }
    *c = before;
    ds_sh2_steps(c, n);                                            /* the game's own code, the same number of instructions */
    char d[160]; int dl = 0;
    for (int q = 0; q < 16 && dl < 120; q++) if (nat.r[q] != c->r[q]) dl += snprintf(d + dl, sizeof d - (size_t)dl, " r%d %08X/%08X", q, (unsigned)nat.r[q], (unsigned)c->r[q]);
    if (nat.pc != c->pc) dl += snprintf(d + dl, sizeof d - (size_t)dl, " pc %08X/%08X", (unsigned)nat.pc, (unsigned)c->pc);
    if ((nat.sr ^ c->sr) & 0x3F3u) dl += snprintf(d + dl, sizeof d - (size_t)dl, " sr %03X/%03X", (unsigned)nat.sr, (unsigned)c->sr);
    if (nat.mach != c->mach || nat.macl != c->macl || nat.pr != c->pr || nat.gbr != c->gbr) dl += snprintf(d + dl, sizeof d - (size_t)dl, " mac/pr/gbr");
    o = 0;
    for (int m = 0; m < 5 && dl < 140; m++) { int at = nat_cmp_mem(res + o, mem[m], len[m]); if (at >= 0) dl += snprintf(d + dl, sizeof d - (size_t)dl, " %s +%05X", mname[m], (unsigned)at); o += len[m]; }
    c->nat_vleft[k]--;
    if (dl) { c->nat_off[k] = 1; c->nat_vleft[k] = 0; logf_(s, "movie decoder stand-in, %s: DIFFERS after %d instructions (native/game):%s; switched off", nat_name[k], n, d); }
    else if (!c->nat_vleft[k]) logf_(s, "movie decoder stand-in, %s: the same as the game's code on every check; native from now on", nat_name[k]);
    return n;
}

int ds_sat_frame(ds_sat *s) {
    if (s->stopped) return -1;
    s->work_frame = s->idle_frame = 0; s->snd_frame = 0;
    for (s->line = 0; s->line < LINES; s->line++) {
        if ((s->line & 31) == 0) { uint32_t *e = s->t_pcs[s->line >> 5]; e[0] = s->cpu.pc; e[1] = s->cpu.pr; e[2] = s->slave.pc; e[3] = s->slave.pr; }
        if (s->line == 0) { irq_raise(s, 1); if (s->vdp1_auto) { uint64_t t0 = s->clock ? s->clock() : 0; if (s->draw_skip) {} else if (s->vdp1_hook) s->vdp1_hook(s->vdp1_ctx, s); else ds_vdp1_draw(s); if (s->clock) s->t_vdp1 += s->clock() - t0; irq_raise(s, 13); } }   /* VBlank-OUT (and the automatic VDP1 draw) */
        if (s->line == VBLANK_LINE) irq_raise(s, 0);                                      /* VBlank-IN */
        if (!(s->ims & 4)) irq_raise(s, 2);                                                /* HBlank-IN, only when the game listens */
        if (!(s->ims & 8) && (ld(s->scureg + 0x98, 4) & 1) && (int)(ld(s->scureg + 0x90, 4) & 0x3FF) == s->line) irq_raise(s, 3);   /* timer 0 */
        if (s->cdb) {
            ds_cdb_line(s->cdb);   /* (tried: clocking the drive by the real-time sound samples; it did not change the movie's pauses, so the drive stays on the game's own time) */
            int q = ds_cdb_irq(s->cdb); if (q && !s->cd_irq) irq_raise(s, 16); s->cd_irq = q; }   /* the CD block's interrupt, on its rising edge */
        if (s->snd_ext) {   /* real-time sound: the app's thread runs it; here only its interrupt requests and stops are taken */
            s->game_acc += 183300u; int gn = (int)(s->game_acc >> 16); s->game_smp += (uint32_t)gn; s->game_acc &= 0xFFFF;
            for (int i = 0; i < 32; i++) { uint32_t q = __atomic_load_n(&s->kseq[i], __ATOMIC_ACQUIRE); if (q != s->voxg[i].seq) { s->voxg[i].seq = q; s->voxg[i].on = s->kon[i]; s->voxg[i].back = 0; s->voxg[i].pos = 0; } }
            if (gn) vox_adv(s, s->voxg, gn);                       /* the voices' places in the game's own time (what its CPU reads) */
            if (s->mc_req && __atomic_exchange_n(&s->mc_req, 0, __ATOMIC_ACQ_REL)) irq_raise(s, 6);
            while (snd_kr != __atomic_load_n(&snd_kw, __ATOMIC_ACQUIRE)) { const uint16_t *k = snd_klog[snd_kr++]; logf_(s, "FM/noise voice %u: r0 %04X SA %04X LEA %04X TL %04X mod %04X pitch %04X out %04X", k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7]); }
            if (s->snd_err == 1) { s->snd_err = 2; logf_(s, "sound CPU stopped: %04X at %06X", s->snd.err_op, (unsigned)s->snd.err_pc); }
        } else {
        s->snd_acc += 183300u;                                                             /* 44100 samples a second / (59.94 * 263) lines, in 1/65536 */
        scsp_samples(s, (int)(s->snd_acc >> 16)); s->snd_acc &= 0xFFFF;
        if (s->snd_on && (s->line & 7) == 7) {   /* the 68000: 11.29 MHz -> about 716 cycles a line, run in slices of 8 lines (timing STAND-IN: its driver
                                                  * idles on the timer-A flag, so one slice per line cost a lap of its loop on every line; it now reacts within
                                                  * 8 lines, ~0.5 ms, while timer A ticks about every 4 ms) */
            { int tm = s->clock && (s->line & 15) == 15; uint64_t t0 = tm ? s->clock() : 0; s->snd_frame += (uint64_t)ds_m68k_run(&s->snd, 716 * 8); if (tm) s->t_snd += (s->clock() - t0) * 2; }   /* timed on every other slice (reading the clock costs time too) */
            if (s->snd.error) { logf_(s, "sound CPU stopped: %04X at %06X", s->snd.err_op, (unsigned)s->snd.err_pc); s->snd_on = 0; }
        }
        }
        if (s->slave_on) {                                                                 /* the slave gets the same time, run first in one go */
            s->cur = 1;
            for (int sp = 0; sp < INSN_PER_LINE; ) {
                int tm_ = s->clock && (s->line & 15) == (int)(s->frame & 15); uint64_t t0_ = tm_ ? s->clock() : 0;
                int ran = ds_sh2_run(&s->slave, INSN_PER_LINE - sp);
                if (tm_) s->t_slave += (s->clock() - t0_) * 16;
                sp += ran; s->work_frame += (uint64_t)ran;
                if (s->slave.error) { logf_(s, "slave stopped: %04X at %08X", s->slave.err_op, (unsigned)s->slave.err_pc); s->stopped = 1; s->cur = 0; return -1; }
                if (s->slave.sleeping || s->slave.idle_hint) break;
            }
            s->cur = 0;
        }
        if (s->cd_wait) {   /* still only waiting for the drive (no sector came, no interrupt to take): this whole line is waiting too */
            if (s->cdb && ds_cdb_polling(s->cdb) && !(s->cpu.irq_level > (int)((s->cpu.sr >> 4) & 15))) { s->idle_frame += INSN_PER_LINE; s->pos = INSN_PER_LINE; s->cd_wait_lines++; }
            else s->cd_wait = 0;
        }
        if (!s->cd_wait) for (s->pos = 0; s->pos < INSN_PER_LINE; ) {
            int tm_ = s->clock && (s->line & 15) == (int)(s->frame & 15); uint64_t t0_ = tm_ ? s->clock() : 0;
            int ran = ds_sh2_run(&s->cpu, INSN_PER_LINE - s->pos);
            if (tm_) s->t_master += (s->clock() - t0_) * 16;
            s->pos += ran; s->work_frame += (uint64_t)ran;
            if (s->cpu.error) {
                logf_(s, "stopped: opcode %04X at %08X", s->cpu.err_op, (unsigned)s->cpu.err_pc);
                s->stopped = 1; return -1;
            }
            if (s->cpu.sleeping || s->cpu.idle_hint) {                                    /* waiting: skip the rest of this line */
                int skip = INSN_PER_LINE - s->pos;
                if (s->pos < INSN_PER_LINE * 4 / 5) { skip = INSN_PER_LINE * 4 / 5 - s->pos; }   /* first to the line's blanking part */
                s->idle_frame += (uint64_t)skip; s->pos += skip;
                if (s->cpu.idle_hint && s->cpu.loop_n >= 16) s->cpu.loop_n = 15;   /* still waiting: one more lap of the same loop with no store says so again (it was 0: 16 laps on every line) */
            }
        }
    }
    s->frame++;
    s->work_total += s->work_frame;
    if (s->work_frame > s->work_max) s->work_max = (uint32_t)s->work_frame;
    return 0;
}

/* ---- save states: see ds_sat.h ---- */
static void st_mems(const ds_sat *s, uint8_t *m[8]) { m[0] = s->hwram; m[1] = s->lwram; m[2] = s->vdp1vram; m[3] = s->vdp1fb; m[4] = s->vdp2vram; m[5] = s->cram; m[6] = s->sndram; m[7] = s->onchip_ram; }
static const uint32_t st_len[8] = { 0x100000, 0x100000, 0x80000, 0x40000, 0x80000, 0x1000, 0x80000, 0x1000 };
uint32_t ds_sat_state_size(void) { uint32_t n = DS_STATE_HEAD + (uint32_t)sizeof(ds_sat) + ds_cdb_state_size(); for (int i = 0; i < 8; i++) n += st_len[i]; return n; }
static uint32_t st_sum(const uint8_t *b, uint32_t n) { uint32_t h = 2166136261u; for (uint32_t i = 0; i + 4 <= n; i += 4) { uint32_t v; memcpy(&v, b + i, 4); h = (h ^ v) * 16777619u; h ^= h >> 15; } return h; }
void ds_sat_state_get(const ds_sat *s, uint8_t *b, uint32_t date) {
    uint8_t *m[8]; st_mems(s, m); uint32_t n = ds_sat_state_size(), o = DS_STATE_HEAD;
    memset(b, 0, DS_STATE_HEAD); memcpy(b, "DS3DSSTA", 8); st(b + 8, DS_STATE_VER, 4); st(b + 12, (uint32_t)sizeof(ds_sat), 4); st(b + 16, ds_cdb_state_size(), 4); st(b + 20, n, 4); st(b + 24, date, 4);
    memcpy(b + o, s, sizeof *s); o += (uint32_t)sizeof *s; ds_cdb_state_get(s->cdb, b + o); o += ds_cdb_state_size();
    for (int i = 0; i < 8; i++) { memcpy(b + o, m[i], st_len[i]); o += st_len[i]; }
    st(b + 28, st_sum(b + DS_STATE_HEAD, n - DS_STATE_HEAD), 4);
}
int ds_sat_state_head(const uint8_t *b, uint32_t *date) {
    *date = ld(b + 24, 4);
    return !memcmp(b, "DS3DSSTA", 8) && ld(b + 8, 4) == DS_STATE_VER && ld(b + 12, 4) == sizeof(ds_sat) && ld(b + 16, 4) == ds_cdb_state_size() && ld(b + 20, 4) == ds_sat_state_size();
}
/* what belongs to this run of the app, not to the game: addresses, hooks, the log, the test counters' places */
static void st_cpu(ds_sh2 *c, const ds_sh2 *o) {
    c->hwram = o->hwram; c->lwram = o->lwram; c->bus = o->bus; c->rd = o->rd; c->wr = o->wr; c->hle = o->hle; c->irq_ack = o->irq_ack; c->prof = o->prof; c->fbop = o->fbop;
    c->jit = o->jit; c->codemap = o->codemap; c->ran = o->ran; c->stale = o->stale; c->shadow = o->shadow; c->jlen = o->jlen; c->other = o->other; c->nat_check = o->nat_check;
    memcpy(c->jfn, o->jfn, sizeof c->jfn); c->jlookup = o->jlookup; c->jenter = o->jenter; c->jtab = o->jtab; c->jck = o->jck; c->jquiet = o->jquiet;
    memcpy(c->nat_off, o->nat_off, sizeof c->nat_off); memcpy(c->nat_vleft, o->nat_vleft, sizeof c->nat_vleft); c->nat_disable = o->nat_disable;
    if (c->jtab) memset(c->jtab, 0, 0x80000 * sizeof *c->jtab);                         /* no translated code holds for the new memory (kept translations are compared with it before they are used) */
    if (c->jck) memset(c->jck, 0, 0x80000);
    if (c->codemap) memset(c->codemap, 0, 0x10000);
}
int ds_sat_state_put(ds_sat *s, const uint8_t *b, uint32_t n) {
    uint32_t date, o = DS_STATE_HEAD;
    if (n != ds_sat_state_size() || !ds_sat_state_head(b, &date) || st_sum(b + DS_STATE_HEAD, n - DS_STATE_HEAD) != ld(b + 28, 4)) return 0;
    ds_sat *l = malloc(sizeof *l); if (!l) return 0;
    if (!ds_cdb_state_put(s->cdb, b + o + sizeof *s)) { free(l); return 0; }
    memcpy(l, s, sizeof *l); memcpy(s, b + o, sizeof *s); o += (uint32_t)sizeof *s + ds_cdb_state_size();
    st_cpu(&s->cpu, &l->cpu); st_cpu(&s->slave, &l->slave);
    s->disc = l->disc; s->hwram = l->hwram; s->lwram = l->lwram; s->vdp1vram = l->vdp1vram; s->vdp1fb = l->vdp1fb; s->vdp2vram = l->vdp2vram; s->cram = l->cram; s->sndram = l->sndram;
    s->onchip_ram = l->onchip_ram; s->bram = l->bram; s->logfile = l->logfile; s->logfile_n = l->logfile_n; s->clock = l->clock; s->vdp1_hook = l->vdp1_hook; s->vdp1_ctx = l->vdp1_ctx;
    s->snd.ram = l->snd.ram; s->snd.bus = l->snd.bus; s->snd.rd = l->snd.rd; s->snd.wr = l->snd.wr; s->snd.prof = l->snd.prof;
    s->snd_ext = l->snd_ext; s->snd_lock = l->snd_lock; s->snd_lock_ctx = l->snd_lock_ctx; s->snd_hold = l->snd_hold;
    s->cdb = l->cdb; s->files = l->files; s->nfiles = l->nfiles; memcpy(s->log, l->log, sizeof s->log); s->logn = l->logn;
    s->bup_commit = l->bup_commit; s->bup_ctx = l->bup_ctx; s->bup_saves = l->bup_saves; s->bup_fails = l->bup_fails;
    s->aud_r = s->aud_w = 0; dsp_dirty = 1; free(l);
    uint8_t *m[8]; st_mems(s, m); for (int i = 0; i < 8; i++) { memcpy(m[i], b + o, st_len[i]); o += st_len[i]; }
    for (int i = 0; i < 32; i++) snd_kb[i] = (uint8_t)(scsp_w(s, (uint32_t)i * 0x20) >> 11 & 1);
    memset(s->d1dirty, 1, sizeof s->d1dirty); memset(s->d2dirty, 1, sizeof s->d2dirty);  /* the picture side takes everything again */
    if (s->vdp1_hook) s->vdp1_hook(s->vdp1_ctx, s);                                      /* and draws the sprites once, for scenes that do not redraw them */
    return 1;
}
