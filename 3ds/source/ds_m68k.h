/* A Motorola 68000 interpreter for the Saturn's sound CPU, so the game's own sound driver (SDDRVS.BIN) runs as written.
 * Original code, written from the public 68000 programmer's reference. Cycle counts are approximate (4 per bus word). */
#ifndef DS_M68K_H
#define DS_M68K_H
#include <stdint.h>

typedef struct ds_m68k ds_m68k;
struct ds_m68k {
    uint32_t d[8], a[8];                 /* a[7] is the stack pointer in use */
    uint32_t usp, ssp;                   /* the one not in use */
    uint32_t pc; uint16_t sr;
    uint8_t *ram;                        /* sound RAM (512 KB, big-endian), addresses below 0x100000 */
    void *bus;                           /* everything else (the SCSP registers at 0x100000) */
    uint32_t (*rd)(void *bus, uint32_t a, int size);
    void (*wr)(void *bus, uint32_t a, uint32_t v, int size);
    int ipl;                             /* interrupt level asked for (0 = none) */
    int stopped;                         /* STOP ran: waits for an interrupt */
    int error; uint32_t err_pc; uint16_t err_op;
    int64_t cyc;                         /* cycles left in this slice (counts down) */
    uint64_t icount, cycles_total;
    uint32_t *prof;                      /* test: instruction counts per 16 bytes of sound RAM (32768 entries) or NULL */
};

void ds_m68k_reset(ds_m68k *c);         /* reads the stack and start address from RAM 0 and 4 */
/* runs for about n cycles; returns the cycles used */
int ds_m68k_run(ds_m68k *c, int n);
#endif
