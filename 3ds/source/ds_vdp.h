/* The Saturn's two video chips, drawn from what the game's own program wrote into them (see ds_sat.h).
 * VDP1 draws sprites and polygons into its frame buffer; VDP2 puts the background layers, the sprite layer and the back colour together.
 * Original code, from public descriptions of the VDP1/VDP2 registers and memory formats. What is left out is listed in ds_vdp.c. */
#ifndef DS_VDP_H
#define DS_VDP_H
#include <stdint.h>
#include "ds_sat.h"

/* run the VDP1 command list (VDP1 VRAM from 0) into the frame buffer, after the erase the registers ask for */
void ds_vdp1_draw(ds_sat *s);
int ds_vdp1_draw_rows(ds_sat *s, int y0, int y1, uint8_t *fb, const int *st, int want);   /* into fb (0: the chip's frame buffer); given st, stops when *st is no longer want (returns 0) */   /* the same, rows y0..y1 only: bands may be drawn on several cores at once */
int ds_vdp1_listtest(ds_sat *s, uint64_t *t_old, uint64_t *t_new);
int ds_vdp1_selftest(ds_sat *s);   /* also sprites against the dot-by-dot way */
extern uint32_t ds_v1hidden, ds_v2cc, ds_v1n[16], ds_v1px[16], ds_v1cm[8], ds_v1plain, ds_v1erase, ds_v1lines[4], ds_v1pm, ds_v1bench[4];   /* test counts (see ds_vdp.c) */   /* clipped lines against walking every step: failures (0 = the same), -1 no memory */
/* the picture VDP2 shows now, as 0x00RRGGBB, at most 352 x 256 (high-resolution modes are halved).
 * Returns 0 when the display is switched off (TVMD bit 15 clear): out is then black. */
int ds_vdp2_render(ds_sat *s, uint32_t *out, int stride, int *w, int *h);

/* The same picture, row by row, so that more than one core can share it: ds_vdp2_begin reads the registers and colour RAM once
 * (into f), then ds_vdp2_row makes any row y (0 .. h-1) from f and the chips' memory, in any order and on any thread (each thread
 * with its own ds_vdp2_lines). The rows are the same dot for dot as ds_vdp2_render's. */
typedef struct {
    int on, tpoff, bitmap, chsz, bmsz, chcn, pn1, cnsm, spcn, splt;
    int plw, plh, mpof, mp[4];
    int32_t sx, sy, zx, zy;            /* 16.16 */
    uint32_t caos, bmpal;
    int prio, ccen, ccr, cofen, cofb;
} ds_vdp2_nbg;
typedef struct {
    ds_sat *s;
    int w, h, hi, on, nact, act[4], lkey[4], latt[4];
    ds_vdp2_nbg L[4];
    uint32_t pal[2048];
    uint32_t oft[2][3][256];           /* colour offset A / B as tables: red (<< 16), green (<< 8), blue */
    int bkoff, bkcof, bkcofb; uint32_t bka;
    int sptype, spclmd, wide8, spcc, ccadd, spatt; uint32_t spcaos; int sprio[8], sccr[8];
    int ccl, anyofs; uint8_t kofs[128]; uint16_t o5[2][3][32];   /* ccl: the active layer with colour calculation, -1 none; kofs: the colour offset by a dot's key */
    int direct, ord[4]; uint16_t pal565[3][2048], ot[2][3][256], raw_hi[256], raw_lo[256];   /* direct: ds_vdp2_row565 can take its short way */
} ds_vdp2_frame;
typedef struct { uint32_t rgb[4][352], full[352]; uint8_t ok[4][352]; uint64_t tl, tc; uint32_t nfull; } ds_vdp2_lines;   /* tl, tc: test timing (layers, putting together) when the chips have a clock */
int ds_vdp2_begin(ds_sat *s, ds_vdp2_frame *f, int *w, int *h);          /* 0: the display is off (every row black) */
void ds_vdp2_row(const ds_vdp2_frame *f, int y, uint32_t *row, ds_vdp2_lines *t);
void ds_vdp2_row565(const ds_vdp2_frame *f, int y, uint16_t *row, ds_vdp2_lines *t);   /* the same row in the 3DS screen's RGB565 */
int ds_vdp2_selftest(ds_sat *s, int *direct);
#endif
