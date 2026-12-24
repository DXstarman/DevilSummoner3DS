/* The Saturn's backup memory: see ds_bup.h. Original code.
 * Block 0: "BackUpRam Format" four times. Block 1: empty. A file's first block: 80 00 00 00, name (11), language (1), comment (10),
 * date (4), size (4), then the numbers of its other blocks (2 bytes each, 0 ends them), then the data. The other blocks begin with
 * 00 00 00 00 and carry on the list or the data in their remaining 60 bytes. */
#include <stdlib.h>
#include <string.h>
#include "ds_bup.h"

static uint32_t g32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void p32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
int ds_bup_formatted(const uint8_t *m) { for (int i = 0; i < 4; i++) if (memcmp(m + i * 16, "BackUpRam Format", 16)) return 0; return 1; }
void ds_bup_format(uint8_t *m) { memset(m, 0, BUP_SIZE); for (int i = 0; i < 4; i++) memcpy(m + i * 16, "BackUpRam Format", 16); }
static int is_start(const uint8_t *m, int b) { return g32(m + b * BUP_BLOCK) == 0x80000000u; }

/* walks through a file's bytes after its header: the block list, then the data */
typedef struct { int nb; uint16_t b[BUP_BLOCKS]; uint32_t data; } chain;   /* data: where the data begins, in bytes from the end of the header */
static uint32_t place(const chain *c, uint32_t o) {                        /* byte o after the header -> address, 0 = past the end */
    if (o < BUP_BLOCK - 34) return (uint32_t)c->b[0] * BUP_BLOCK + 34 + o;
    o -= BUP_BLOCK - 34; uint32_t k = 1 + o / (BUP_BLOCK - 4);
    return k < (uint32_t)c->nb ? (uint32_t)c->b[k] * BUP_BLOCK + 4 + o % (BUP_BLOCK - 4) : 0;
}
static int get_chain(const uint8_t *m, int start, chain *c) {              /* 0 = broken */
    c->nb = 1; c->b[0] = (uint16_t)start;
    for (uint32_t o = 0; ; o += 2) {
        uint32_t a = place(c, o); if (!a) return 0;
        uint32_t a2 = place(c, o + 1); if (!a2) return 0;
        unsigned v = (unsigned)m[a] << 8 | m[a2];
        if (!v) { c->data = o + 2; break; }
        if (v < 2 || v >= BUP_BLOCKS || c->nb >= BUP_BLOCKS) return 0;
        c->b[c->nb++] = (uint16_t)v;
    }
    uint32_t size = g32(m + start * BUP_BLOCK + 30);
    return size <= BUP_SIZE && (!size || place(c, c->data + size - 1));
}
static void used_map(const uint8_t *m, uint8_t *u) {
    static chain c; memset(u, 0, BUP_BLOCKS); u[0] = u[1] = 1;
    for (int b = 2; b < BUP_BLOCKS; b++) if (is_start(m, b)) { u[b] = 1; get_chain(m, b, &c); for (int i = 0; i < c.nb; i++) u[c.b[i]] = 1; }
}
int ds_bup_free(const uint8_t *m) { uint8_t u[BUP_BLOCKS]; int n = 0; used_map(m, u); for (int b = 0; b < BUP_BLOCKS; b++) n += !u[b]; return n; }
int ds_bup_need(uint32_t size) { int n = 1; while ((uint32_t)(BUP_BLOCK - 34) + (uint32_t)(n - 1) * (BUP_BLOCK - 4) < (uint32_t)n * 2 + size) n++; return n; }
static void entry(const uint8_t *m, int b, ds_bupfile *f) {
    static chain c; const uint8_t *p = m + b * BUP_BLOCK;
    memset(f, 0, sizeof *f); memcpy(f->name, p + 4, 11); f->lang = p[15]; memcpy(f->comment, p + 16, 10);
    f->date = g32(p + 26); f->size = g32(p + 30); f->start = b; get_chain(m, b, &c); f->blocks = (uint16_t)c.nb;
}
int ds_bup_list(const uint8_t *m, const char *prefix, ds_bupfile *out, int max) {
    int n = 0; size_t l = strlen(prefix); if (l > 11) l = 11;
    for (int b = 2; b < BUP_BLOCKS; b++) if (is_start(m, b) && !memcmp(m + b * BUP_BLOCK + 4, prefix, l)) { if (n < max) entry(m, b, &out[n]); n++; }
    return n;
}
int ds_bup_find(const uint8_t *m, const char *name, ds_bupfile *out) {
    char k[12]; memset(k, 0, sizeof k); for (int i = 0; i < 11 && name[i]; i++) k[i] = name[i];
    for (int b = 2; b < BUP_BLOCKS; b++) if (is_start(m, b) && !memcmp(m + b * BUP_BLOCK + 4, k, 11)) { if (out) entry(m, b, out); return 1; }
    return 0;
}
int ds_bup_read(const uint8_t *m, const char *name, uint8_t *out, uint32_t max, uint32_t *size) {
    static chain c; ds_bupfile f; if (!ds_bup_formatted(m)) return BUP_UNFORMAT;
    if (!ds_bup_find(m, name, &f)) return BUP_NOT_FOUND;
    if (!get_chain(m, f.start, &c) || f.size > max) return BUP_BROKEN;
    for (uint32_t i = 0; i < f.size; i++) out[i] = m[place(&c, c.data + i)];
    *size = f.size; return BUP_OK;
}
int ds_bup_delete(uint8_t *m, const char *name) {
    ds_bupfile f; if (!ds_bup_formatted(m)) return BUP_UNFORMAT;
    if (!ds_bup_find(m, name, &f)) return BUP_NOT_FOUND;
    memset(m + f.start * BUP_BLOCK, 0, 4); return BUP_OK;              /* without its mark the file's blocks are free */
}
int ds_bup_write(uint8_t *m, const ds_bupfile *f, const uint8_t *data, int keep_old) {
    if (!ds_bup_formatted(m)) return BUP_UNFORMAT;
    if (keep_old && ds_bup_find(m, f->name, NULL)) return BUP_FOUND;
    static uint8_t t[BUP_SIZE]; static chain c; uint8_t u[BUP_BLOCKS];
    memcpy(t, m, BUP_SIZE); ds_bup_delete(t, f->name); used_map(t, u);
    int need = f->size > BUP_SIZE ? BUP_BLOCKS : ds_bup_need(f->size); c.nb = 0;
    for (int b = 2; b < BUP_BLOCKS && c.nb < need; b++) if (!u[b]) c.b[c.nb++] = (uint16_t)b;
    if (c.nb < need) return BUP_NOT_ENOUGH;
    for (int i = 0; i < c.nb; i++) memset(t + c.b[i] * BUP_BLOCK, 0, BUP_BLOCK);
    uint8_t *p = t + c.b[0] * BUP_BLOCK; p[0] = 0x80;
    for (int i = 0; i < 11 && f->name[i]; i++) p[4 + i] = (uint8_t)f->name[i];
    p[15] = f->lang; memcpy(p + 16, f->comment, 10); p32(p + 26, f->date); p32(p + 30, f->size);
    uint32_t o = 0;
    for (int i = 1; i <= c.nb; i++, o += 2) { unsigned v = i < c.nb ? c.b[i] : 0; t[place(&c, o)] = (uint8_t)(v >> 8); t[place(&c, o + 1)] = (uint8_t)v; }
    for (uint32_t i = 0; i < f->size; i++) t[place(&c, o + i)] = data[i];
    memcpy(m, t, BUP_SIZE); return BUP_OK;
}
static int mdays(int y, int mo) { static const uint8_t d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 }; return mo == 2 && y % 4 == 0 && (y % 100 || y % 400 == 0) ? 29 : d[mo - 1]; }
void ds_bup_date(uint32_t v, uint8_t d[6]) {
    uint32_t days = v / 1440; int y = 1980, mo = 1; d[3] = (uint8_t)(v / 60 % 24); d[4] = (uint8_t)(v % 60); d[5] = (uint8_t)((days + 2) % 7);   /* 1980-01-01 was a Tuesday */
    while (y < 2235) { uint32_t n = 337 + (uint32_t)mdays(y, 2); if (days < n) break; days -= n; y++; }
    while (mo < 12 && days >= (uint32_t)mdays(y, mo)) { days -= (uint32_t)mdays(y, mo); mo++; }
    d[0] = (uint8_t)(y - 1980); d[1] = (uint8_t)mo; d[2] = (uint8_t)(days + 1);
}
uint32_t ds_bup_minutes(const uint8_t d[6]) {
    uint32_t days = 0; int y = 1980 + d[0], mo = d[1] < 1 ? 1 : d[1] > 12 ? 12 : d[1];
    for (int i = 1980; i < y; i++) days += 337 + (uint32_t)mdays(i, 2);
    for (int i = 1; i < mo; i++) days += (uint32_t)mdays(y, i);
    return (days + (d[2] ? d[2] - 1u : 0)) * 1440 + d[3] * 60u + d[4];
}
int ds_bup_selftest(void) {
    int bad = 0; uint8_t *m = malloc(BUP_SIZE), *a = malloc(BUP_SIZE), *b = malloc(BUP_SIZE); uint32_t r = 12345;
    static uint32_t len[20], seed[20]; memset(len, 0xFF, sizeof len);
    if (!m || !a || !b) { free(m); free(a); free(b); return -1; }
    memset(m, 0, BUP_SIZE); bad += ds_bup_formatted(m); ds_bup_format(m); bad += !ds_bup_formatted(m) + (ds_bup_free(m) != BUP_BLOCKS - 2);
    for (int n = 0; n < 1500; n++) {                                  /* random saves, saves over old ones and deletions, checked against what was put in */
        r = r * 1103515245u + 12345u; int k = (int)(r >> 16) % 20; ds_bupfile f; memset(&f, 0, sizeof f); memcpy(f.name, "TESTFILE_00", 11); f.name[9] += k / 10; f.name[10] += k % 10;
        r = r * 1103515245u + 12345u;
        if ((r >> 16) % 4 == 0) { int e = ds_bup_delete(m, f.name); bad += e != (len[k] == ~0u ? BUP_NOT_FOUND : BUP_OK); len[k] = ~0u; }
        else {
            uint32_t sz = (r >> 18) % ((n & 7) ? 2500 : 9000), sd = r; int old = len[k] == ~0u ? 0 : ds_bup_need(len[k]), room = ds_bup_free(m) + old;
            for (uint32_t i = 0; i < sz; i++) a[i] = (uint8_t)((sd + i * 2654435761u) >> 13);
            f.size = sz; f.date = sd & 0xFFFFFF; int e = ds_bup_write(m, &f, a, 0);
            bad += e != (ds_bup_need(sz) <= room ? BUP_OK : BUP_NOT_ENOUGH); if (!e) { len[k] = sz; seed[k] = sd; }
        }
        if (n % 10 == 0) for (int q = 0; q < 20; q++) {
            memcpy(f.name, "TESTFILE_00", 11); f.name[9] += q / 10; f.name[10] += q % 10; uint32_t sz = 0; int e = ds_bup_read(m, f.name, b, BUP_SIZE, &sz);
            if (len[q] == ~0u) bad += e != BUP_NOT_FOUND; else { bad += e != BUP_OK || sz != len[q]; for (uint32_t i = 0; !e && i < sz; i++) if (b[i] != (uint8_t)((seed[q] + i * 2654435761u) >> 13)) { bad++; break; } }
        }
    }
    for (uint32_t v = 0; v < 100u * 525960; v += 9973) { uint8_t d[6]; ds_bup_date(v, d); bad += ds_bup_minutes(d) != v; }
    { static const uint8_t x[6] = { 46, 12, 24, 13, 5, 4 }; uint8_t d[6]; ds_bup_date(ds_bup_minutes(x), d); bad += memcmp(d, x, 6) != 0; }   /* 2026-12-24 was a Thursday */
    free(m); free(a); free(b); return bad;
}
