/* SH-2 processor core (Hitachi SH7604, as in the Sega Saturn). Original code, written from the public SH-2 instruction set.
 * Runs the game's own program from the user's disc; the Saturn around it (memory, chips) is ds_sat.c.
 * Guest memory is big-endian; the host may be either. */
#ifndef DS_SH2_H
#define DS_SH2_H
#include <stdint.h>

enum { NAT_ROUTINES = 3, NAT_KINDS = 4 };   /* native stand-ins for the movie decoder (ds_sh2nat.h) */

typedef struct ds_sh2 ds_sh2;
struct ds_sh2 {
    uint32_t r[16], pc, pr, sr, gbr, vbr, mach, macl;
    /* fast memory: 1 MB high work RAM (0x06000000) and 1 MB low work RAM (0x00200000), stored big-endian */
    uint8_t *hwram, *lwram;
    /* everything else goes through the bus */
    void *bus;
    uint32_t (*rd)(void *bus, uint32_t a, int size);
    void (*wr)(void *bus, uint32_t a, uint32_t v, int size);
    /* opcodes 0xF000..0xFFFF (no such SH-2 instruction) call this: the emulator's stand-ins for system routines.
     * It returns 1 when it handled the call (it set r0 and pc itself), 0 to stop with an error. */
    int (*hle)(void *bus, ds_sh2 *c, int id);
    /* interrupt the bus wants taken: level 1..15 and vector, 0 = none (ds_sh2_run checks it between instructions) */
    int irq_level, irq_vector;
    void (*irq_ack)(void *bus, ds_sh2 *c);       /* called when the interrupt above is taken */
    uint64_t icount;                             /* instructions run so far */
    int sleeping;                                /* SLEEP ran; wakes on an interrupt */
    int idle_hint;                               /* set when a tight read-only wait loop was seen (the bus may skip time) */
    int error; uint32_t err_pc; uint16_t err_op; /* stopped on an unknown opcode */
    /* idle-loop detector */
    uint32_t loop_pc; int loop_n, wrote; uint32_t loop_sig, sv_loop_sig;   /* (unused) */
    uint32_t loop_r[17]; int loop_dr; uint32_t loop_dv;   /* the registers at the loop's last lap, and the one that moved and by how much */
    uint32_t sv_loop_pc; int sv_loop_n, exc_depth;   /* the wait-loop check as it was when an interrupt came in (put back at its RTE) */
    /* diagnostics for the test screen */
    uint32_t irq_taken, sr15_pc, last_irq_pc; int last_irq_vec;
    uint32_t *prof;
    uint32_t tring[64][2]; int tn; uint32_t tlast;   /* interpreter only: the last 64 jumps (from, to), for a stop report */
    int extra;                                   /* instructions done natively by a stand-in, counted as if run (keeps the timing) */
    uint32_t native_calls;
    uint32_t n_disp, n_fb, n_mem, n_int;         /* test counters: blocks entered, instructions sent back to the interpreter, memory calls, instructions interpreted outside work RAM-H */
    uint32_t *fbop;                              /* test: count per opcode sent back to the interpreter (65536 entries) or NULL */                       /* calls answered by a native stand-in */
    /* the recompiler (ds_sh2jit.c), when attached; NULL = the interpreter only */
    void *jit; uint8_t *codemap;
    /* the instruction/data cache, as far as it matters here (MY MODEL): a line of work RAM-H this CPU ran code or read a
     * literal from since its last cache purge counts as cached; a DMA write into such a line leaves the CPU seeing the old
     * bytes (kept in shadow) until it purges its cache. NULL: off. */
    uint8_t *ran, *stale, *shadow, *jlen;
    struct ds_sh2 *other;
    uint32_t wline, wn, wpc, wpr, wa, wdma;      /* test: a watched 16-byte line of work RAM-H (offset >> 4, 0 = off) and its last writer */                        /* the other CPU (its cache does not see this one's writes) */
    /* native stand-ins for the movie decoder's loops (ds_sh2nat.h): the loops armed by the last call, and the check */
    uint32_t nat_pc[NAT_KINDS], nat_base, nat_lo, nat_len;
    uint8_t nat_off[NAT_KINDS]; int nat_disable, nat_vleft[NAT_KINDS];
    int (*nat_check)(void *bus, ds_sh2 *c, int kind, int budget);   /* runs a slice both ways and compares (ds_sat.c), while nat_vleft > 0 */
    uint32_t nat_runs[NAT_KINDS], nat_insns, nat_seen[4], nat_last;   /* nat_seen: test counters (calls, inside an interrupt, prologue fits, head fits) */
    void *jfn[10];                               /* the functions generated code calls (set by ds_jit_attach) */
    void *(*jlookup)(void *jit, ds_sh2 *c, uint32_t pc);
    int (*jenter)(void *jit, ds_sh2 *c, void *block);
    int jbudget; void **jtab;                    /* block chaining: the instructions a run of blocks may use, and the block table */
    uint8_t *jck;                                /* per halfword of work RAM-H: 1 = a call there needs no stand-in check (see ds_sh2_call_plain) */
    uint32_t exitn[8], exit_pc[16], exit_cnt[16];   /* test: why translated code came back to the run loop (0 wait, 1 time up, 2 interrupt, 3 movie loop, 4 outside work RAM-H, 5 not translated yet, 6 other) and the commonest pcs it came back at for 4-6 */
    uint32_t n_memr[256];                         /* test: memory calls by 1 MB area ((a >> 20) & 255: 0x2... folded onto 0x0...) */
    void (*jquiet)(void *jit);                    /* the game starts another program: a good moment for the recompiler to tidy up */
};

void ds_sh2_reset(ds_sh2 *c, uint32_t pc, uint32_t sp);
/* runs up to n instructions; returns how many ran (fewer when sleeping, idle or stopped) */
int ds_sh2_run(ds_sh2 *c, int n);
/* for the recompiler's generated code: the interpreter's own memory access and single instructions */
uint32_t ds_sh2_jrd8(ds_sh2 *c, uint32_t a);
uint32_t ds_sh2_jrd16(ds_sh2 *c, uint32_t a);
uint32_t ds_sh2_jrd32(ds_sh2 *c, uint32_t a);
void ds_sh2_jwr8(ds_sh2 *c, uint32_t a, uint32_t v);
void ds_sh2_jwr16(ds_sh2 *c, uint32_t a, uint32_t v);
void ds_sh2_jwr32(ds_sh2 *c, uint32_t a, uint32_t v);
int ds_sh2_jexec(ds_sh2 *c, uint32_t op, uint32_t pc);   /* 1 = the flow went on to the next instruction */
void ds_sh2_jloop(ds_sh2 *c, uint32_t target, uint32_t pc);
void ds_sh2_jcall(ds_sh2 *c);
int ds_sh2_call_kind(ds_sh2 *c, uint32_t a);    /* what starts at a: 1 = nothing native, 2 / 3 = the unsigned / signed division, 4 = maybe a movie routine */
void ds_sh2_jdiv(ds_sh2 *c, int kind);          /* the division routine of that kind, natively (at its entry; returns to pr) */
int ds_sh2_div_selftest(void);                  /* the fast division stand-ins against the step-by-step ones; 0 = different (the step-by-step ones are used) */
/* something other than the CPU wrote work RAM-H at this offset (drops translated code there) */
void ds_sh2_code_written(ds_sh2 *c, uint32_t off);
void ds_sh2_purge(ds_sh2 *c);                       /* the whole cache purged: stale lines go */
void ds_sh2_purge_line(ds_sh2 *c, uint32_t a);      /* one line purged (the 0x40000000 purge area) */
uint32_t ds_sh2_code16(ds_sh2 *c, uint32_t a);
int ds_sh2_nat_slice(ds_sh2 *c, int kind, int budget);   /* one slice of an armed movie-decoder loop, natively; returns the instructions counted */
void ds_sh2_steps(ds_sh2 *c, int n);
void ds_sh2_exc_return(ds_sh2 *c);                       /* an interrupt ended another way than RTE (the BIOS stand-in): the same bookkeeping */                     /* exactly n instructions of the game's code, interpreted, no interrupts */      /* a halfword as this CPU's cache would give it (code and literals) */
#endif
