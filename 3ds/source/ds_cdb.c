/* The CD block (see ds_cdb.h). Original code.
 * Done: status reports (also the periodic ones), hardware info, TOC, session info, init, end data transfer, play / seek (FAD and
 *   track positions), device connection, filter range / mode / connection / subheader conditions, reset selector, buffer size,
 *   sector numbers, actual size, sector info, sector length, get / delete / get-then-delete / copy / move sector data,
 *   the file-system commands (change / read directory, scope, file info, read file, abort), authentication answers,
 *   the 16- and 32-bit data port, HIRQ and its mask.
 * MY READING / STAND-IN: one data track (the Track 1 image); the root folder only (files numbered 2.. in name order, as the disc
 *   stores them); sectors are 2048 bytes of user data (other sector lengths get zero headers); MPEG and audio commands just answer
 *   with the status; subcodes are zero; double speed = 150 sectors a second (2 x 75); no seek time. */
#include "ds_cdb.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NBLK 200
#define NPART 24
#define NFILT 24
enum { CMOK = 1, DRDY = 2, CSCT = 4, BFUL = 8, PEND = 0x10, DCHG = 0x20, ESEL = 0x40, EHST = 0x80, ECPY = 0x100, EFLS = 0x200, SCDQ = 0x400 };
enum { ST_BUSY = 0, ST_PAUSE = 1, ST_STANDBY = 2, ST_PLAY = 3, ST_SEEK = 4, ST_OPEN = 6, ST_NODISC = 7 };

typedef struct { uint32_t fad; uint8_t fn, cn, sm, ci; uint8_t data[2048]; } blk;
typedef struct { uint32_t fad, range; uint8_t mode, tconn, fconn, fn, cn, smmask, smval, cimask, cival; } filt;

struct ds_cdb {
    ds_disc *disc; ds_cdb_log log; void *ctx;
    uint16_t hirq, mask, cr[4];
    int fresh;                                  /* a command answer the game has not read in full yet */
    int status; uint32_t fad, play_end; int playing, read_file;
    uint32_t sec_acc; int report_lines;
    blk *blocks; uint8_t used[NBLK];
    int part[NPART][NBLK]; int pn[NPART];
    filt f[NFILT]; int cdconn; int lastpart;
    int getlen, putlen;
    /* data transfer */
    int xkind;                                  /* 0 none, 1 info words, 2 sectors */
    uint16_t info[2048]; int ninfo;
    int xpart, xstart, xcount, xdel; uint32_t xpos, xwords;
    uint32_t calcsize;
    /* the disc */
    ds_dirent *files; int nfiles; uint32_t root_lba, root_size, total;
    uint32_t warned[8];
    int ncmdlog;                                /* commands written to the log so far (the first ones only) */
    uint32_t ncmd[64]; uint32_t sectors, cmd_total, hirq_rd; uint16_t hirq_last;
    uint16_t recent_w[48][9]; int nrecent, dumped; int poll_same; uint16_t poll_ans[4];   /* the latest commands other than status reads (logged once when the game goes quiet) */        /* commands (by number >> 2) and sectors read since the last ds_cdb_state */
};

static void logm(ds_cdb *c, const char *fmt, unsigned a, unsigned b) {
    char m[64]; snprintf(m, sizeof m, fmt, a, b); if (c->log) c->log(c->ctx, m);
}
static void warn_cmd(ds_cdb *c, int cmd) {
    if (c->warned[(cmd >> 5) & 7] & (1u << (cmd & 31))) return;
    c->warned[(cmd >> 5) & 7] |= 1u << (cmd & 31);
    logm(c, "CD command %02X answered with status only", (unsigned)cmd, 0);
}

static void report(ds_cdb *c, int periodic) {
    c->cr[0] = (uint16_t)((c->status | (periodic ? 0x20 : 0)) << 8);
    c->cr[1] = 0x4101;                                     /* data track 1 */
    c->cr[2] = (uint16_t)(0x0100 | ((c->fad >> 16) & 0xFF));
    c->cr[3] = (uint16_t)(c->fad & 0xFFFF);
}
static int sector_bytes(int code) { return code == 1 ? 2336 : code == 2 ? 2340 : code == 3 ? 2352 : 2048; }

ds_cdb *ds_cdb_new(ds_disc *d, ds_cdb_log log, void *ctx) {
    ds_cdb *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->disc = d; c->log = log; c->ctx = ctx;
    c->blocks = calloc(NBLK, sizeof *c->blocks); c->files = calloc(3000, sizeof *c->files);
    if (!c->blocks || !c->files) { ds_cdb_free(c); return NULL; }
    c->nfiles = ds_disc_list_root(d, c->files, 3000);
    uint8_t *pvd = ds_disc_read_extent(d, 16, 2048);
    if (pvd) {
        c->total = (uint32_t)pvd[80] | (uint32_t)pvd[81] << 8 | (uint32_t)pvd[82] << 16 | (uint32_t)pvd[83] << 24;
        const uint8_t *r = pvd + 156;
        c->root_lba = (uint32_t)r[2] | (uint32_t)r[3] << 8 | (uint32_t)r[4] << 16 | (uint32_t)r[5] << 24;
        c->root_size = (uint32_t)r[10] | (uint32_t)r[11] << 8 | (uint32_t)r[12] << 16 | (uint32_t)r[13] << 24;
        free(pvd);
    }
    for (int i = 0; i < NFILT; i++) { c->f[i].tconn = (uint8_t)i; c->f[i].fconn = 0xFF; }
    c->cdconn = 0xFF; c->lastpart = 0xFF;
    c->status = ST_PAUSE; c->fad = 150;
    c->hirq = CMOK | ESEL | EHST | ECPY | EFLS;              /* no "disc changed" (DCHG): the game reads that as a swapped disc */
    c->cr[0] = 0x0043; c->cr[1] = 0x4442; c->cr[2] = 0x4C4F; c->cr[3] = 0x434B;   /* "CDBLOCK" after power-on */
    c->fresh = 1;
    return c;
}
void ds_cdb_free(ds_cdb *c) { if (!c) return; free(c->blocks); free(c->files); free(c); }
int ds_cdb_irq(const ds_cdb *c) { return (c->hirq & c->mask) != 0; }

/* ---- buffers ---- */
static int free_blocks(const ds_cdb *c) { int n = 0; for (int i = 0; i < NBLK; i++) n += !c->used[i]; return n; }
int ds_cdb_used(const ds_cdb *c) { return NBLK - free_blocks(c); }
uint32_t ds_cdb_cmds(const ds_cdb *c) { return c->cmd_total; }
int ds_cdb_nrecent(const ds_cdb *c) { return c->nrecent; }
static char recent_txt[80];
static const char *recent_fmt(const ds_cdb *c, int i) {
    const uint16_t *w = c->recent_w[i % 48];
    snprintf(recent_txt, sizeof recent_txt, "%04X %04X %04X %04X > %04X %04X %04X %04X h%04X", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8]);
    return recent_txt;
}
const char *ds_cdb_recent(const ds_cdb *c, int i) { return recent_fmt(c, i); }
int ds_cdb_polling(const ds_cdb *c) { return c->poll_same >= 3; }
uint32_t ds_cdb_hirq_reads(const ds_cdb *c, uint16_t *last) { *last = c->hirq_last; return c->hirq_rd; }
static int alloc_block(ds_cdb *c) { for (int i = 0; i < NBLK; i++) if (!c->used[i]) { c->used[i] = 1; return i; } return -1; }
static void part_delete(ds_cdb *c, int p, int off, int cnt) {
    if (p < 0 || p >= NPART) return;
    if (off < 0 || off >= c->pn[p]) return;
    if (cnt < 0 || off + cnt > c->pn[p]) cnt = c->pn[p] - off;
    for (int i = off; i < off + cnt; i++) c->used[c->part[p][i]] = 0;
    memmove(&c->part[p][off], &c->part[p][off + cnt], (size_t)(c->pn[p] - off - cnt) * sizeof(int));
    c->pn[p] -= cnt;
}
static void part_clear(ds_cdb *c, int p) { part_delete(c, p, 0, -1); }

/* a sector from the drive: through the filters into a partition */
static int route(ds_cdb *c, uint32_t fad) {
    int fi = c->cdconn;
    for (int guard = 0; guard < NFILT && fi != 0xFF && fi < NFILT; guard++) {
        const filt *f = &c->f[fi];
        int ok = 1;
        if ((f->mode & 0x40) && !(fad >= f->fad && fad < f->fad + f->range)) ok = 0;
        if ((f->mode & 0x01) && f->fn != 0) ok = 0;             /* a Mode 1 data track has no subheader: file / channel 0 */
        if ((f->mode & 0x02) && f->cn != 0) ok = 0;
        if ((f->mode & 0x04) && ((0 & f->smmask) != f->smval) != ((f->mode & 0x10) != 0)) ok = 0;
        if ((f->mode & 0x08) && (0 & f->cimask) != f->cival) ok = 0;
        if (ok) {
            int p = f->tconn;
            if (p == 0xFF || p >= NPART) return 1;
            int b = alloc_block(c);
            if (b < 0) return 0;                                 /* buffer full */
            uint8_t *d = ds_disc_read_extent(c->disc, fad - 150, 2048);
            if (d) { memcpy(c->blocks[b].data, d, 2048); free(d); } else memset(c->blocks[b].data, 0, 2048);
            c->blocks[b].fad = fad; c->blocks[b].fn = c->blocks[b].cn = c->blocks[b].sm = c->blocks[b].ci = 0;
            c->part[p][c->pn[p]++] = b; c->lastpart = p;
            return 1;
        }
        fi = f->fconn;
    }
    return 1;                                                    /* nowhere to go: dropped */
}

/* ---- files (root folder: 0 = ".", 1 = "..", 2.. = files) ---- */
static int file_info(const ds_cdb *c, uint32_t fid, uint32_t *fad, uint32_t *size) {
    if (fid < 2) { *fad = c->root_lba + 150; *size = c->root_size; return 1; }
    if (fid - 2 >= (uint32_t)c->nfiles) return 0;
    *fad = c->files[fid - 2].lba + 150; *size = c->files[fid - 2].size; return 1;
}
static void put_info(ds_cdb *c, uint32_t fid) {
    uint32_t fad = 0, size = 0; file_info(c, fid, &fad, &size);
    uint16_t *w = c->info + c->ninfo;
    w[0] = (uint16_t)(fad >> 16); w[1] = (uint16_t)fad; w[2] = (uint16_t)(size >> 16); w[3] = (uint16_t)size;
    w[4] = 0x0000;                                              /* unit size, gap size */
    w[5] = (uint16_t)(fid < 2 ? 0x0002 : 0x0000);               /* file number, attribute (folder) */
    c->ninfo += 6;
}

extern uint32_t ds_cdb_boost; static uint32_t rd_from, rd_lines;
static void start_play(ds_cdb *c, uint32_t from, uint32_t to) {
    rd_from = from; rd_lines = 0;
    c->fad = from; c->play_end = to; c->playing = 1; c->status = ST_PLAY; c->sec_acc = 0;
}

static uint32_t pos_to_fad(const ds_cdb *c, uint32_t pos, int *ok) {
    *ok = 1;
    if (pos == 0xFFFFFF) { *ok = 0; return c->fad; }
    if (pos & 0x800000) return pos & 0x7FFFFF;
    int track = (int)(pos >> 8) & 0xFF;
    if (track <= 1) return 150;
    return c->total + 150;                                       /* only one track in the image */
}

static void command_(ds_cdb *c);
static void command(ds_cdb *c) {                 /* the first commands go to the log with their answers (for checking the game's library) */
    uint16_t in[4]; memcpy(in, c->cr, sizeof in);
    c->ncmd[(in[0] >> 10) & 63]++; c->cmd_total++;
    command_(c);
    if ((in[0] >> 8) != 0) {
        uint16_t *w = c->recent_w[c->nrecent % 48];   /* kept as numbers; made into text only when shown (this runs hundreds of times a frame) */
        for (int q = 0; q < 4; q++) { w[q] = in[q]; w[4 + q] = c->cr[q]; } w[8] = c->hirq;
        c->nrecent++; c->dumped = 0;
    }
    /* the same Get Sector Number asked again with the same answer */
    if ((in[0] >> 8) == 0x51 && !memcmp(c->poll_ans, c->cr, sizeof c->poll_ans)) c->poll_same++;
    else if ((in[0] >> 8) != 0) { c->poll_same = 0; memcpy(c->poll_ans, c->cr, sizeof c->poll_ans); }
    if (c->ncmdlog < 400 && c->log) {
        char m[96]; c->ncmdlog++;
        snprintf(m, sizeof m, "CD %04X %04X %04X %04X > %04X %04X %04X %04X h%04X", in[0], in[1], in[2], in[3], c->cr[0], c->cr[1], c->cr[2], c->cr[3], c->hirq);
        c->log(c->ctx, m);
    }
}
static void command_(ds_cdb *c) {
    uint16_t *r = c->cr;
    int cmd = r[0] >> 8;
    uint16_t set = CMOK;
    c->fresh = 1;
    switch (cmd) {
    case 0x00: report(c, 0); break;                              /* get status */
    case 0x01: r[0] = (uint16_t)(c->status << 8); r[1] = 0x0201; r[2] = 0; r[3] = 0x0400; break;   /* hardware info */
    case 0x02: {                                                 /* TOC: 102 entries of 4 bytes */
        c->ninfo = 0;
        for (int i = 0; i < 102; i++) {
            uint32_t e = 0xFFFFFFFF;
            if (i == 0) e = 0x41000096;
            else if (i == 99) e = 0x41010000;
            else if (i == 100) e = 0x41010000;
            else if (i == 101) e = 0x41000000 | (c->total + 150);
            c->info[c->ninfo++] = (uint16_t)(e >> 16); c->info[c->ninfo++] = (uint16_t)e;
        }
        c->xkind = 1; c->xpos = 0; c->xwords = 0;
        r[0] = (uint16_t)(c->status << 8); r[1] = 0xCC; r[2] = 0; r[3] = 0; set |= DRDY;
        break;
    }
    case 0x03: {                                                 /* session info */
        int sess = r[0] & 0xFF;                                  /* 0 = the whole disc (lead-out), 1.. = where that session starts */
        r[0] = (uint16_t)(c->status << 8); r[1] = 0;
        if (sess == 0) { uint32_t lo = c->total + 150; r[2] = (uint16_t)(0x0100 | ((lo >> 16) & 0xFF)); r[3] = (uint16_t)lo; }
        else if (sess == 1) { r[2] = 0x0100; r[3] = 0; }
        else { r[2] = 0xFFFF; r[3] = 0xFFFF; }
        break;
    }
    case 0x04: c->status = ST_PAUSE; c->playing = 0; report(c, 0); set |= ESEL; break;   /* initialise */
    case 0x05: report(c, 0); break;                              /* open tray: ignored */
    case 0x06: {                                                 /* end data transfer */
        if (c->xkind) {
            uint32_t w = c->xwords;
            if (c->xkind == 2 && c->xdel) part_delete(c, c->xpart, c->xstart, c->xcount);
            r[0] = (uint16_t)((c->status << 8) | ((w >> 16) & 0xFF)); r[1] = (uint16_t)w; r[2] = 0; r[3] = 0;
            if (c->ncmdlog < 400) logm(c, "CD transfer ended: %u words (kind %u)", (unsigned)w, (unsigned)c->xkind);
            c->xkind = 0;
            set |= EHST;                                         /* host transfer finished */
        } else { r[0] = (uint16_t)((c->status << 8) | 0xFF); r[1] = 0xFFFF; r[2] = 0; r[3] = 0; }
        c->hirq &= (uint16_t)~DRDY;
        break;
    }
    case 0x10: {                                                 /* play disc */
        uint32_t sp = (uint32_t)(r[0] & 0xFF) << 16 | r[1], ep = (uint32_t)(r[2] & 0xFF) << 16 | r[3];
        int ok, ok2; uint32_t from = pos_to_fad(c, sp, &ok), to;
        if ((ep & 0x800000) && ep != 0xFFFFFF) to = from + (ep & 0x7FFFFF);
        else { to = pos_to_fad(c, ep, &ok2); if (!ok2 || ep == 0) to = c->total + 150; }
        start_play(c, from, to);
        report(c, 0);
        break;
    }
    case 0x11: {                                                 /* seek */
        uint32_t sp = (uint32_t)(r[0] & 0xFF) << 16 | r[1]; int ok;
        c->playing = 0;
        if (sp == 0xFFFFFF) c->status = ST_PAUSE;
        else if (sp == 0) c->status = ST_STANDBY;
        else { c->fad = pos_to_fad(c, sp, &ok); c->status = ST_PAUSE; }
        report(c, 0);
        break;
    }
    case 0x20: r[0] = (uint16_t)(c->status << 8); r[1] = 0; r[2] = 0; r[3] = 0; break;   /* subcode: none */
    case 0x30: c->cdconn = r[2] >> 8; report(c, 0); set |= ESEL; break;                    /* CD device connection */
    case 0x31: r[0] = (uint16_t)(c->status << 8); r[1] = 0; r[2] = (uint16_t)(c->cdconn << 8); r[3] = 0; break;
    case 0x32: r[0] = (uint16_t)(c->status << 8); r[1] = 0; r[2] = (uint16_t)(c->lastpart << 8); r[3] = 0; break;
    case 0x40: { int i = r[2] >> 8; if (i < NFILT) { c->f[i].fad = (uint32_t)(r[0] & 0xFF) << 16 | r[1]; c->f[i].range = (uint32_t)(r[2] & 0xFF) << 16 | r[3]; } report(c, 0); set |= ESEL; break; }
    case 0x41: { int i = (r[2] >> 8) % NFILT; r[0] = (uint16_t)((c->status << 8) | ((c->f[i].fad >> 16) & 0xFF)); r[1] = (uint16_t)c->f[i].fad; r[2] = (uint16_t)((i << 8) | ((c->f[i].range >> 16) & 0xFF)); r[3] = (uint16_t)c->f[i].range; break; }
    case 0x42: { int i = r[2] >> 8; if (i < NFILT) { c->f[i].cn = (uint8_t)r[0]; c->f[i].smmask = (uint8_t)(r[1] >> 8); c->f[i].cimask = (uint8_t)r[1]; c->f[i].fn = (uint8_t)r[2]; c->f[i].smval = (uint8_t)(r[3] >> 8); c->f[i].cival = (uint8_t)r[3]; } report(c, 0); set |= ESEL; break; }
    case 0x43: { int i = (r[2] >> 8) % NFILT; r[0] = (uint16_t)((c->status << 8) | c->f[i].cn); r[1] = (uint16_t)(c->f[i].smmask << 8 | c->f[i].cimask); r[2] = (uint16_t)(i << 8 | c->f[i].fn); r[3] = (uint16_t)(c->f[i].smval << 8 | c->f[i].cival); break; }
    case 0x44: { int i = r[2] >> 8; if (i < NFILT) { uint8_t m = (uint8_t)r[0]; if (m & 0x80) { c->f[i].fad = c->f[i].range = 0; c->f[i].fn = c->f[i].cn = c->f[i].smmask = c->f[i].smval = c->f[i].cimask = c->f[i].cival = 0; m = 0; } c->f[i].mode = m; } report(c, 0); set |= ESEL; break; }
    case 0x45: { int i = (r[2] >> 8) % NFILT; r[0] = (uint16_t)((c->status << 8) | c->f[i].mode); r[1] = 0; r[2] = (uint16_t)(i << 8); r[3] = 0; break; }
    case 0x46: { int i = r[2] >> 8; if (i < NFILT) { if (r[0] & 1) c->f[i].tconn = (uint8_t)(r[1] >> 8); if (r[0] & 2) c->f[i].fconn = (uint8_t)r[1]; } report(c, 0); set |= ESEL; break; }
    case 0x47: { int i = (r[2] >> 8) % NFILT; r[0] = (uint16_t)(c->status << 8); r[1] = (uint16_t)(c->f[i].tconn << 8 | c->f[i].fconn); r[2] = 0; r[3] = 0; break; }
    case 0x48: {                                                 /* reset selector */
        int fl = r[0] & 0xFF, p = r[2] >> 8;
        if (!fl) { if (p < NPART) part_clear(c, p); }
        else {
            if (fl & 0x04) for (int i = 0; i < NPART; i++) part_clear(c, i);
            for (int i = 0; i < NFILT; i++) {
                if (fl & 0x10) { c->f[i].fad = c->f[i].range = 0; c->f[i].mode = 0; c->f[i].fn = c->f[i].cn = c->f[i].smmask = c->f[i].smval = c->f[i].cimask = c->f[i].cival = 0; }
                if (fl & 0x40) c->f[i].tconn = (uint8_t)i;
                if (fl & 0x80) c->f[i].fconn = 0xFF;
            }
            if (fl & 0x20) c->cdconn = 0xFF;
        }
        report(c, 0); set |= ESEL; break;
    }
    case 0x50: r[0] = (uint16_t)(c->status << 8); r[1] = (uint16_t)free_blocks(c); r[2] = NPART << 8; r[3] = NBLK; break;   /* buffer size */
    case 0x51: { int p = (r[2] >> 8) % NPART; r[0] = (uint16_t)(c->status << 8); r[1] = 0; r[2] = 0; r[3] = (uint16_t)c->pn[p]; break; }   /* sector number */
    case 0x52: {                                                 /* calculate actual size */
        int p = (r[2] >> 8) % NPART, off = r[1], cnt = r[3];
        if (off == 0xFFFF) off = c->pn[p] - 1;
        if (cnt == 0xFFFF || off + cnt > c->pn[p]) cnt = c->pn[p] - off;
        if (cnt < 0) cnt = 0;
        c->calcsize = (uint32_t)cnt * (uint32_t)sector_bytes(c->getlen) / 2;
        report(c, 0); set |= ESEL; break;
    }
    case 0x53: r[0] = (uint16_t)((c->status << 8) | ((c->calcsize >> 16) & 0xFF)); r[1] = (uint16_t)c->calcsize; r[2] = 0; r[3] = 0; break;
    case 0x54: {                                                 /* sector info */
        int p = (r[2] >> 8) % NPART, off = r[1] & 0xFF;
        if (off < c->pn[p]) { const blk *b = &c->blocks[c->part[p][off]]; r[0] = (uint16_t)((c->status << 8) | ((b->fad >> 16) & 0xFF)); r[1] = (uint16_t)b->fad; r[2] = (uint16_t)(b->fn << 8 | b->cn); r[3] = (uint16_t)(b->sm << 8 | b->ci); }
        else { r[0] = (uint16_t)((c->status | 0x80) << 8); r[1] = r[2] = r[3] = 0; }
        set |= ESEL; break;
    }
    case 0x60: { int g = r[0] & 0xFF, p = r[1] >> 8; if (g != 0xFF) c->getlen = g & 3; if (p != 0xFF) c->putlen = p & 3; if (c->getlen) logm(c, "CD sector length %u asked (2048 given)", (unsigned)sector_bytes(c->getlen), 0); report(c, 0); set |= ESEL; break; }
    case 0x61: case 0x63: {                                      /* get (then delete) sector data */
        int p = (r[2] >> 8) % NPART, off = r[1], cnt = r[3];
        if (off == 0xFFFF) off = c->pn[p] - 1;
        if (cnt == 0xFFFF || off + cnt > c->pn[p]) cnt = c->pn[p] - off;
        if (cnt < 0) cnt = 0;
        c->xkind = 2; c->xpart = p; c->xstart = off; c->xcount = cnt; c->xdel = cmd == 0x63; c->xpos = 0; c->xwords = 0;
        report(c, 0); set |= DRDY; break;
    }
    case 0x62: { int p = (r[2] >> 8) % NPART, off = r[1], cnt = r[3]; if (off == 0xFFFF) off = c->pn[p] - 1; part_delete(c, p, off, cnt == 0xFFFF ? -1 : cnt); report(c, 0); set |= EHST; break; }
    case 0x65: case 0x66: {                                      /* copy / move sector data */
        int dst = (r[0] & 0xFF) % NPART, src = (r[2] >> 8) % NPART, off = r[1], cnt = r[3];
        if (off == 0xFFFF) off = c->pn[src] - 1;
        if (cnt == 0xFFFF || off + cnt > c->pn[src]) cnt = c->pn[src] - off;
        for (int i = 0; i < cnt; i++) {
            if (cmd == 0x66) c->part[dst][c->pn[dst]++] = c->part[src][off + i];
            else { int b = alloc_block(c); if (b < 0) break; c->blocks[b] = c->blocks[c->part[src][off + i]]; c->part[dst][c->pn[dst]++] = b; }
        }
        if (cmd == 0x66 && cnt > 0) { memmove(&c->part[src][off], &c->part[src][off + cnt], (size_t)(c->pn[src] - off - cnt) * sizeof(int)); c->pn[src] -= cnt; }
        report(c, 0); set |= ECPY; break;
    }
    case 0x67: r[0] = (uint16_t)(c->status << 8); r[1] = r[2] = r[3] = 0; break;
    case 0x70: case 0x71: report(c, 0); set |= EFLS; break;      /* change / read directory: the root is the only folder */
    case 0x72: r[0] = (uint16_t)(c->status << 8); r[1] = (uint16_t)c->nfiles; r[2] = 0x0100; r[3] = 2; set |= EFLS; break;   /* file scope */
    case 0x73: {                                                 /* file info */
        uint32_t fid = (uint32_t)(r[2] & 0xFF) << 16 | r[3];
        c->ninfo = 0;
        if (fid == 0xFFFFFF) for (int i = 0; i < c->nfiles && i < 254; i++) put_info(c, (uint32_t)i + 2);
        else put_info(c, fid);
        c->xkind = 1; c->xpos = 0; c->xwords = 0;
        r[0] = (uint16_t)(c->status << 8); r[1] = (uint16_t)c->ninfo; r[2] = 0; r[3] = 0; set |= DRDY;
        break;
    }
    case 0x74: {                                                 /* read file */
        int fi = r[2] >> 8; uint32_t fid = (uint32_t)(r[2] & 0xFF) << 16 | r[3], off = (uint32_t)(r[0] & 0xFF) << 16 | r[1], fad, size;
        if (fi < NFILT && file_info(c, fid, &fad, &size)) {
            uint32_t ns = (size + 2047) / 2048;
            if (off > ns) off = ns;
            c->f[fi].fad = fad + off; c->f[fi].range = ns - off; c->f[fi].mode = 0x40; c->cdconn = fi;
            start_play(c, fad + off, fad + ns); c->read_file = 1;
        } else logm(c, "CD read file: bad file %u", (unsigned)fid, 0);
        report(c, 0); break;
    }
    case 0x75: c->playing = 0; c->read_file = 0; c->status = ST_PAUSE; report(c, 0); set |= EFLS; break;   /* abort file */
    case 0xE0: r[0] = (uint16_t)(c->status << 8); r[1] = r[2] = r[3] = 0; set |= EFLS | CSCT; break;      /* authenticate */
    case 0xE1: r[0] = (uint16_t)(c->status << 8); r[1] = 4; r[2] = r[3] = 0; break;                       /* a Saturn disc */
    default: warn_cmd(c, cmd); report(c, 0); break;
    }
    c->hirq |= set;
}

uint32_t ds_cdb_rd(ds_cdb *c, uint32_t off, int size) {
    if (off >= 0x8000) {                                         /* data port */
        uint32_t v = 0;
        for (int k = 0; k < (size == 4 ? 2 : 1); k++) {
            uint16_t w = 0;
            if (c->xkind == 1) { if (c->xpos < (uint32_t)c->ninfo) { w = c->info[c->xpos++]; c->xwords++; } }
            else if (c->xkind == 2) {
                uint32_t per = (uint32_t)sector_bytes(c->getlen) / 2, si = c->xpos / per, wi = c->xpos % per;
                if ((int)si < c->xcount && c->xstart + (int)si < c->pn[c->xpart]) {
                    const blk *b = &c->blocks[c->part[c->xpart][c->xstart + (int)si]];
                    uint32_t hdr = per - 1024;                       /* longer sector lengths: zero header words first */
                    if (wi >= hdr) { uint32_t i = (wi - hdr) * 2; w = (uint16_t)(b->data[i] << 8 | b->data[i + 1]); }
                    c->xpos++; c->xwords++;
                }
            }
            v = (v << 16) | w;
        }
        return size == 1 ? (v >> 8) & 0xFF : v;
    }
    switch (off & 0x3C) {
    case 0x08: c->hirq_rd++; c->hirq_last = c->hirq; return c->hirq;
    case 0x0C: return c->mask;
    case 0x18: return c->cr[0];
    case 0x1C: return c->cr[1];
    case 0x20: return c->cr[2];
    case 0x24: { uint32_t v = c->cr[3]; c->fresh = 0; return v; }
    default: return 0;
    }
}
void ds_cdb_wr(ds_cdb *c, uint32_t off, uint32_t v, int size) {
    (void)size;
    if (off >= 0x8000) return;                                   /* putting sectors: not used */
    switch (off & 0x3C) {
    case 0x08: c->hirq &= (uint16_t)v; break;
    case 0x0C: c->mask = (uint16_t)v; break;
    case 0x18: c->cr[0] = (uint16_t)v; break;
    case 0x1C: c->cr[1] = (uint16_t)v; break;
    case 0x20: c->cr[2] = (uint16_t)v; break;
    case 0x24: c->cr[3] = (uint16_t)v; command(c); break;
    default: break;
    }
}

uint32_t ds_cdb_boost = 1;   /* how many times the Saturn's drive speed (not part of a save state) */
static uint32_t rd_from, rd_lines;   /* the read going on, for the log */
void ds_cdb_line(ds_cdb *c) { ds_cdb_line_t(c, 625); }   /* double speed: 150 sectors a second / 15734 lines, in 1/65536 */
void ds_cdb_line_t(ds_cdb *c, uint32_t units) {
    if (c->playing) {
        rd_lines++; c->sec_acc += units * ds_cdb_boost;
        while (c->sec_acc >= 65536 && c->playing) {
            c->sec_acc -= 65536;
            if (c->fad >= c->play_end) {
                c->playing = 0; c->status = ST_PAUSE; c->hirq |= PEND;
                { char m[96]; snprintf(m, sizeof m, "disc read: FAD %lu, %lu sectors in %lu frames", (unsigned long)rd_from, (unsigned long)(c->fad - rd_from), (unsigned long)(rd_lines / 263)); if (c->log) c->log(c->ctx, m); }
                if (c->ncmdlog < 400) logm(c, "CD play ended at FAD %u", (unsigned)c->fad, 0);
                if (c->read_file) { c->hirq |= EFLS; c->read_file = 0; }
                break;
            }
            if (!route(c, c->fad)) { c->hirq |= BFUL; c->sec_acc = 0; break; }   /* buffers full: wait */
            c->fad++; c->hirq |= CSCT; c->sectors++; c->poll_same = 0;   /* a sector came in: the answer can change */
        }
    }
    /* the periodic status report and its flag SCDQ: one for every sector's time, 150 a second while playing at double speed, 75 a second
     * at rest (as the drive's speed setting goes up, so do these). The game's file library waits for SCDQ around every read. (Until
     * build 14.5 there were only 60 a second: loads took longer than on a Saturn.) */
    if (++c->report_lines >= (int)((c->playing ? 105 : 210) / ds_cdb_boost)) {
        c->report_lines = 0;
        if (!c->fresh) { report(c, 1); c->hirq |= SCDQ; }
    }
}

int ds_cdb_state(ds_cdb *c, char *out, int n) {
    int used = 0, k = 0;
    for (int i = 0; i < NBLK; i++) used += c->used[i];
    k += snprintf(out + k, (size_t)(n - k), "CD st%d fad %lu end %lu play %d buf %d hirq %04X mask %04X sec %lu cmds",
                  c->status, (unsigned long)c->fad, (unsigned long)c->play_end, c->playing, used, c->hirq, c->mask, (unsigned long)c->sectors);
    for (int i = 0; i < 64 && k < n - 12; i++) if (c->ncmd[i]) k += snprintf(out + k, (size_t)(n - k), " %02X:%lu", i * 4, (unsigned long)c->ncmd[i]);
    int any = 0; for (int i = 0; i < 64; i++) any |= c->ncmd[i] != 0;
    if (!any && !c->dumped && c->log) {                    /* the game stopped talking to the drive: show what it asked last */
        c->dumped = 1;
        int from = c->nrecent > 48 ? c->nrecent - 48 : 0;
        for (int i = from; i < c->nrecent; i++) { char m[96]; snprintf(m, sizeof m, "CD last %d: %s", i - c->nrecent, recent_fmt(c, i)); c->log(c->ctx, m); }
    }
    memset(c->ncmd, 0, sizeof c->ncmd); c->sectors = 0;
    return k;
}

uint32_t ds_cdb_state_size(void) { return (uint32_t)(sizeof(ds_cdb) + NBLK * sizeof(blk)); }
void ds_cdb_state_get(const ds_cdb *c, uint8_t *b) { memcpy(b, c, sizeof *c); memcpy(b + sizeof *c, c->blocks, NBLK * sizeof(blk)); }
int ds_cdb_state_put(ds_cdb *c, const uint8_t *b) {
    ds_cdb *t = malloc(sizeof *t); if (!t) return 0;
    memcpy(t, b, sizeof *t);
    if (t->nfiles != c->nfiles || t->total != c->total || t->root_lba != c->root_lba) { free(t); return 0; }   /* another disc */
    for (int i = 0; i < NPART; i++) if (t->pn[i] < 0 || t->pn[i] > NBLK) { free(t); return 0; }
    t->disc = c->disc; t->log = c->log; t->ctx = c->ctx; t->blocks = c->blocks; t->files = c->files;    /* this run's own */
    memcpy(c, t, sizeof *t); memcpy(c->blocks, b + sizeof *c, NBLK * sizeof(blk)); free(t); return 1;
}
