#include "ds_film.h"
#include <stdlib.h>
#include <string.h>

static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static int be16(const uint8_t *p) { return (p[0] << 8) | p[1]; }
static uint8_t clip8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }

/* ---- Cinepak ---- */
static void put_px(uint8_t *rgb, int w, int h, int x, int y, int yy, int u, int v) {
    if (x >= w || y >= h) return;
    uint8_t *o = rgb + ((size_t)y * w + x) * 3;
    o[0] = clip8(yy + v * 2);
    o[1] = clip8(yy - (u / 2) - v);
    o[2] = clip8(yy + u * 2);
}

static void put_cell(uint8_t *rgb, int w, int h, int x, int y, const ds_cv_entry *e) {
    put_px(rgb, w, h, x, y, e->y[0], e->u, e->v);
    put_px(rgb, w, h, x + 1, y, e->y[1], e->u, e->v);
    put_px(rgb, w, h, x, y + 1, e->y[2], e->u, e->v);
    put_px(rgb, w, h, x + 1, y + 1, e->y[3], e->u, e->v);
}

static int read_codebook(ds_cv_entry *cb, int id, const uint8_t *p, const uint8_t *end) {
    uint32_t flag = 0, mask = 0;
    int sel = id & 1;
    for (int i = 0; i < 256; i++) {
        if (sel) {
            mask >>= 1;
            if (!mask) {
                if (p + 4 > end) return 1;
                flag = be32(p); p += 4; mask = 0x80000000u;
            }
        }
        if (!sel || (flag & mask)) {
            if (p + 6 > end) return 1; /* chunk may carry fewer than 256 entries */
            cb[i].y[0] = p[0]; cb[i].y[1] = p[1]; cb[i].y[2] = p[2]; cb[i].y[3] = p[3];
            cb[i].u = (int8_t)p[4]; cb[i].v = (int8_t)p[5];
            p += 6;
        }
    }
    return 1;
}

static int read_vectors(ds_cv_book *bk, int id, const uint8_t *p, const uint8_t *end,
                        int x0, int y0, int x1, int y1, uint8_t *rgb, int w, int h) {
    uint32_t flag = 0, mask = 0;
    for (int y = y0; y < y1; y += 4) {
        for (int x = x0; x < x1; x += 4) {
            if ((id & 1) && !(mask >>= 1)) {
                if (p + 4 > end) return 0;
                flag = be32(p); p += 4; mask = 0x80000000u;
            }
            if (!(id & 1) || (flag & mask)) {
                if (!(id & 2) && !(mask >>= 1)) {
                    if (p + 4 > end) return 0;
                    flag = be32(p); p += 4; mask = 0x80000000u;
                }
                if ((id & 2) || (~flag & mask)) {
                    if (p >= end) return 0;
                    const ds_cv_entry *e = &bk->v1[*p++];
                    /* each of the four luma values covers a 2x2 block */
                    for (int k = 0; k < 4; k++)
                        for (int dy = 0; dy < 2; dy++)
                            for (int dx = 0; dx < 2; dx++)
                                put_px(rgb, w, h, x + (k & 1) * 2 + dx, y + (k >> 1) * 2 + dy, e->y[k], e->u, e->v);
                } else {
                    if (p + 4 > end) return 0;
                    for (int k = 0; k < 4; k++)
                        put_cell(rgb, w, h, x + (k & 1) * 2, y + (k >> 1) * 2, &bk->v4[p[k]]);
                    p += 4;
                }
            }
        }
    }
    return 1;
}

int ds_cvid_decode(ds_cvid *c, const uint8_t *data, uint32_t len, int w, int h, uint8_t *rgb) {
    if (len < 12 || w <= 0 || h <= 0 || w > 4096 || h > 4096) return -1;
    int flags = data[0];
    uint32_t flen = ((uint32_t)data[1] << 16) | (data[2] << 8) | data[3];
    (void)flen; /* Sega FILM frames carry two extra bytes after the header and the length field is not reliable: use the sample size */
    uint32_t flen2 = len;
    int strips = be16(data + 8);
    if (strips < 1 || strips > DS_CVID_STRIPS) return -1;
    const uint8_t *p = data + ((data[10] == 0x10 || data[10] == 0x11) ? 10 : 12), *fend = data + flen2;
    int ytop = 0;
    for (int s = 0; s < strips; s++) {
        if (p + 12 > fend) return -1;
        int ssize = be16(p + 2);
        int sh = be16(p + 8);
        const uint8_t *send = p + ssize;
        if (ssize < 12 || send > fend) return -1;
        if (s > 0 && !(flags & 1)) c->book[s] = c->book[s - 1];
        int y0 = ytop, y1 = ytop + sh;
        ytop = y1;
        const uint8_t *q = p + 12;
        while (q + 4 <= send) {
            int id = q[0], csz = be16(q + 2); /* the id is the high byte of a 16-bit tag */
            if (csz < 4 || q + csz > send) break;
            const uint8_t *cd = q + 4, *ce = q + csz;
            switch (id) {
            case 0x20: case 0x21: if (!read_codebook(c->book[s].v4, id, cd, ce)) return -1; break;
            case 0x22: case 0x23: if (!read_codebook(c->book[s].v1, id, cd, ce)) return -1; break;
            case 0x30: case 0x31: case 0x32:
                if (!read_vectors(&c->book[s], id, cd, ce, 0, y0, w, y1 > h ? h : y1, rgb, w, h)) return -1;
                break;
            default: break; /* unknown chunk: skip */
            }
            q += csz;
        }
        p = send;
    }
    return 0;
}

/* ---- FILM container ---- */
static uint8_t *read_range(ds_film *f, uint32_t off, uint32_t size) {
    uint32_t first = off / 2048, skew = off % 2048;
    uint8_t *raw = ds_disc_read_extent(f->disc, f->lba + first, size + skew);
    if (!raw) return NULL;
    if (skew) memmove(raw, raw + skew, size);
    return raw;
}

ds_film *ds_film_open(ds_disc *d, const char *name) {
    ds_dirent *list = malloc(sizeof(ds_dirent) * 1024);
    if (!list) return NULL;
    int n, at = -1;
    const char *sl = strchr(name, '/');
    if (sl && sl - name < 32) {                         /* "DIR/NAME": a clip inside a folder (the battle effects live in COMBDATA) */
        char dir[32]; memcpy(dir, name, (size_t)(sl - name)); dir[sl - name] = 0;
        n = ds_disc_list_dir(d, dir, list, 1024); name = sl + 1;
    } else n = ds_disc_list_root(d, list, 1024);
    for (int i = 0; i < n; i++) {
        const char *a = list[i].name, *b = name;
        while (*a && *b && ((*a | 32) == (*b | 32))) { a++; b++; }
        if (!*a && !*b) { at = i; break; }
    }
    if (at < 0) { free(list); return NULL; }
    ds_film *f = calloc(1, sizeof *f);
    if (!f) { free(list); return NULL; }
    f->disc = d; f->lba = list[at].lba; f->file_size = list[at].size;
    free(list);
    uint8_t *h = ds_disc_read_extent(d, f->lba, 2048 * 4);
    if (!h || memcmp(h, "FILM", 4) || f->file_size < 0x40) goto bad;
    f->header_size = be32(h + 4);
    if (f->header_size < 0x40 || f->header_size > (1u << 22)) goto bad;
    free(h);
    h = read_range(f, 0, f->header_size);
    if (!h) goto bad;
    if (memcmp(h + 16, "FDSC", 4) || memcmp(h + 0x18, "cvid", 4) || memcmp(h + 0x30, "STAB", 4)) goto bad;
    f->height = be32(h + 0x1C); f->width = be32(h + 0x20);
    f->audio_channels = h[0x25]; f->audio_bits = h[0x26]; f->audio_rate = be16(h + 0x28);
    f->timebase = be32(h + 0x38);
    f->nsamples = be32(h + 0x3C);
    if (f->width < 1 || f->height < 1 || f->width > DS_FILM_MAX_W || f->height > DS_FILM_MAX_H) goto bad;
    if (f->nsamples < 1 || 0x40 + 16u * f->nsamples > f->header_size) goto bad;
    f->sample = malloc(sizeof *f->sample * f->nsamples);
    f->vidx = malloc(sizeof(int) * f->nsamples);
    f->aidx = malloc(sizeof(int) * f->nsamples);
    if (!f->sample || !f->vidx || !f->aidx) goto bad;
    for (int i = 0; i < f->nsamples; i++) {
        const uint8_t *e = h + 0x40 + 16 * i;
        f->sample[i].off = be32(e); f->sample[i].size = be32(e + 4);
        f->sample[i].info1 = be32(e + 8); f->sample[i].dur = be32(e + 12);
        if (f->sample[i].info1 != 0xFFFFFFFFu) f->vidx[f->nvideo++] = i;
        else { f->aidx[f->naudio++] = i; if (f->sample[i].size > f->max_audio) f->max_audio = f->sample[i].size; }
    }
    free(h);
    return f;
bad:
    free(h);
    ds_film_close(f);
    return NULL;
}

void ds_film_close(ds_film *f) {
    if (!f) return;
    free(f->sample); free(f->vidx); free(f->aidx); free(f);
}

int ds_film_fps1000(ds_film *f) {
    for (int i = 0; i < f->nsamples; i++)
        if (f->sample[i].info1 != 0xFFFFFFFFu && f->sample[i].dur)
            return (int)((int64_t)f->timebase * 1000 / f->sample[i].dur);
    return 15000;
}

int ds_film_frame(ds_film *f, int n, uint8_t *rgb) {
    if (!f || n < 0 || n >= f->nvideo) return -1;
    const typeof(f->sample[0]) *s = &f->sample[f->vidx[n]];
    if (s->size < 10 || s->size > (1u << 21) || (uint64_t)f->header_size + s->off + s->size > f->file_size) return -1;
    if (n == 0) memset(&f->cv, 0, sizeof f->cv);
    uint8_t *d = read_range(f, f->header_size + s->off, s->size);
    if (!d) return -1;
    int r = ds_cvid_decode(&f->cv, d, s->size, f->width, f->height, rgb);
    free(d);
    return r;
}

int16_t *ds_film_audio(ds_film *f, uint32_t max_bytes, uint32_t *frames) {
    if (!f || f->audio_bits != 16 || f->audio_channels != 1) return NULL;
    uint32_t total = 0;
    for (int i = 0; i < f->nsamples; i++) if (f->sample[i].info1 == 0xFFFFFFFFu) total += f->sample[i].size;
    if (!total || total > max_bytes) return NULL;
    uint8_t *raw = malloc(total);
    if (!raw) return NULL;
    uint32_t at = 0;
    for (int i = 0; i < f->nsamples; i++) {
        if (f->sample[i].info1 != 0xFFFFFFFFu) continue;
        uint8_t *d = read_range(f, f->header_size + f->sample[i].off, f->sample[i].size);
        if (!d) { free(raw); return NULL; }
        memcpy(raw + at, d, f->sample[i].size); at += f->sample[i].size; free(d);
    }
    int16_t *out = (int16_t *)raw;
    for (uint32_t i = 0; i < total / 2; i++) out[i] = (int16_t)((raw[2 * i] << 8) | raw[2 * i + 1]);
    *frames = total / 2;
    return out;
}

int ds_film_audio_rec(ds_film *f, int k, int16_t *out) {
    if (!f || k < 0 || k >= f->naudio || f->audio_bits != 16 || f->audio_channels != 1) return -1;
    uint32_t sz = f->sample[f->aidx[k]].size;
    if ((uint64_t)f->header_size + f->sample[f->aidx[k]].off + sz > f->file_size) return -1;
    uint8_t *d = read_range(f, f->header_size + f->sample[f->aidx[k]].off, sz);
    if (!d) return -1;
    for (uint32_t i = 0; i < sz / 2; i++) out[i] = (int16_t)((d[2 * i] << 8) | d[2 * i + 1]);
    free(d);
    return (int)(sz / 2);
}
