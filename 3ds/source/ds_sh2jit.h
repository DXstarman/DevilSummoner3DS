/* SH-2 -> ARM recompiler for the 3DS (New 3DS build). Original code.
 * Runs of the game's own SH-2 code in high work RAM are translated to ARM code on first use and kept until that memory is
 * written again. Common instructions become ARM instructions; the rest call the interpreter (ds_sh2.c) for that one instruction,
 * so the results are the interpreter's. Instruction counts (the machine's timing) are the same as the interpreter's.
 * ds_jit_selftest() compares it with the interpreter on generated programs before it is used. On other systems it is not
 * available (ds_jit_new returns NULL) and the interpreter runs. */
#ifndef DS_SH2JIT_H
#define DS_SH2JIT_H
#include "ds_sh2.h"

typedef struct ds_jit ds_jit;
/* NULL when executable memory cannot be had (then the interpreter is used); log gets one line per message */
ds_jit *ds_jit_new(void (*log)(void *ctx, const char *msg), void *ctx);
void ds_jit_free(ds_jit *j);
/* runs generated programs through both the interpreter and the recompiler and compares everything; 1 = all agree */
int ds_jit_selftest(ds_jit *j);
/* from now on this CPU runs through the recompiler (both of the Saturn's CPUs can share one) */
void ds_jit_attach(ds_jit *j, ds_sh2 *c);
/* statistics for the test screen */
void ds_jit_stats(const ds_jit *j, uint32_t *blocks, uint32_t *flushes, uint32_t *invals, uint32_t *kb_used);
/* blocks given back from the kept translations (a program loaded again), and the KB the kept ones take */
uint32_t ds_jit_reused(const ds_jit *j, uint32_t *keep_kb);
#endif
