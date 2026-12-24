#include "ds_disc.h"
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* RA sectors are read in one go and kept (read-ahead): on the 3DS each seek and read of the SD card is a request to the system's
 * file service, slow next to copying from memory, and the game reads the disc in order almost always */
enum { RA = 32 };
struct ds_disc {
    FILE *f; int sector_size; int data_off; uint8_t *ra; uint32_t ra_lba, ra_n;
    char *path;
    /* the sections kept in memory: slot = lba % cn holds sector tag[slot] (~0 = none); want = the sector after the game's last read */
    uint8_t *cache; uint32_t *tag, cn, want; FILE *f2; uint8_t *fbuf;
    void (*lock)(void *, int); void *lctx;
    uint32_t hits, misses, filled;
};
static void cache_put(ds_disc *d, uint32_t lba, const uint8_t *raw, uint32_t n) {   /* (locked) n sectors read raw from lba */
    for (uint32_t k = 0; k < n; k++) { uint32_t sl = (lba + k) % d->cn; memcpy(d->cache + (size_t)sl * 2048, raw + (size_t)k * (size_t)d->sector_size + (size_t)d->data_off, 2048); d->tag[sl] = lba + k; }
}

static int read_sector(ds_disc *d, uint32_t lba, uint8_t *out) {
    if (d->cache) {
        d->lock(d->lctx, 1);
        uint32_t sl = lba % d->cn; int hit = d->tag[sl] == lba;
        if (hit) memcpy(out, d->cache + (size_t)sl * 2048, 2048);
        d->want = lba + 1; if (hit) d->hits++; else d->misses++;
        d->lock(d->lctx, 0);
        if (hit) return 1;
    }
    if (!d->ra) d->ra = malloc((size_t)RA * (size_t)d->sector_size);
    if (d->ra && !(lba - d->ra_lba < d->ra_n)) {
        d->ra_n = 0;
        if (fseek(d->f, (long)((long long)lba * d->sector_size), SEEK_SET) == 0) {
            size_t got = fread(d->ra, (size_t)d->sector_size, RA, d->f);
            d->ra_lba = lba; d->ra_n = (uint32_t)got;
            if (d->cache && got) { d->lock(d->lctx, 1); cache_put(d, lba, d->ra, (uint32_t)got); d->lock(d->lctx, 0); }
        }
    }
    if (d->ra && lba - d->ra_lba < d->ra_n) { memcpy(out, d->ra + (size_t)(lba - d->ra_lba) * (size_t)d->sector_size + (size_t)d->data_off, 2048); return 1; }
    if (fseek(d->f, (long)((long long)lba * d->sector_size + d->data_off), SEEK_SET) != 0) return 0;   /* (no memory: one at a time) */
    return fread(out, 1, 2048, d->f) == 2048;
}

static uint32_t le32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

ds_disc *ds_disc_open(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    ds_disc *d = calloc(1, sizeof *d);
    if (!d) { fclose(f); return NULL; }
    d->f = f;
    d->path = malloc(strlen(path) + 1); if (d->path) strcpy(d->path, path);
    static const uint8_t sync[12] = {0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0};
    uint8_t head[16];
    if (fread(head, 1, 16, f) == 16 && memcmp(head, sync, 12) == 0) {
        d->sector_size = 2352; d->data_off = head[15] == 1 ? 16 : 24;
    } else { d->sector_size = 2048; d->data_off = 0; }
    uint8_t pvd[2048];
    if (!read_sector(d, 16, pvd) || pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5) != 0) { ds_disc_close(d); return NULL; }
    return d;
}

void ds_disc_close(ds_disc *d) {
    if (!d) return;
    if (d->f) fclose(d->f);
    if (d->f2) fclose(d->f2);
    free(d->ra); free(d->path); free(d->cache); free(d->tag); free(d->fbuf); free(d);
}

int ds_disc_cache_on(ds_disc *d, uint32_t n, void (*lock)(void *, int), void *ctx) {
    if (d && d->cache) { d->lock = lock; d->lctx = ctx; return 1; }   /* on already (the app came back to it) */
    if (!d || !d->path || n < 2 * RA) return 0;
    d->f2 = fopen(d->path, "rb");
    d->cache = malloc((size_t)n * 2048); d->tag = malloc((size_t)n * 4); d->fbuf = malloc((size_t)RA * (size_t)d->sector_size);
    if (!d->f2 || !d->cache || !d->tag || !d->fbuf) {
        if (d->f2) fclose(d->f2); free(d->cache); free(d->tag); free(d->fbuf);
        d->f2 = NULL; d->cache = d->fbuf = NULL; d->tag = NULL; return 0;
    }
    memset(d->tag, 0xFF, (size_t)n * 4);
    d->cn = n; d->lock = lock; d->lctx = ctx;
    return 1;
}
int ds_disc_fill(ds_disc *d) {
    if (!d || !d->cache) return 0;
    /* the first sector missing in the stretch ahead of the game (all but the last chunk's worth of the memory) */
    d->lock(d->lctx, 1);
    uint32_t w = d->want, from = 0; int found = 0;
    for (uint32_t k = 0; k + RA < d->cn; k++) { uint32_t l = w + k; if (d->tag[l % d->cn] != l) { from = l; found = 1; break; } }
    d->lock(d->lctx, 0);
    if (!found) return 0;
    if (fseek(d->f2, (long)((long long)from * d->sector_size), SEEK_SET) != 0) return 0;
    size_t got = fread(d->fbuf, (size_t)d->sector_size, RA, d->f2);
    if (!got) return 0;                                        /* the end of the disc */
    d->lock(d->lctx, 1);
    if (from - d->want < d->cn - RA) { cache_put(d, from, d->fbuf, (uint32_t)got); d->filled += (uint32_t)got; }   /* still ahead of the game */
    d->lock(d->lctx, 0);
    return 1;
}
void ds_disc_cache_stats(ds_disc *d, uint32_t *hits, uint32_t *misses, uint32_t *filled) {
    if (!d || !d->cache) { *hits = *misses = *filled = 0; return; }
    d->lock(d->lctx, 1); *hits = d->hits; *misses = d->misses; *filled = d->filled; d->hits = d->misses = d->filled = 0; d->lock(d->lctx, 0);
}

static int name_eq(const uint8_t *id, int idlen, const char *want) {
    int n = idlen;
    for (int i = 0; i < idlen; i++) if (id[i] == ';') { n = i; break; }
    if ((int)strlen(want) != n) return 0;
    for (int i = 0; i < n; i++) if (toupper(id[i]) != toupper((unsigned char)want[i])) return 0;
    return 1;
}

/* Depth-first search of a directory extent. Returns 1 and fills lba/size when found. */
static int search_dir(ds_disc *d, uint32_t lba, uint32_t size, const char *want, int want_dir, int depth, uint32_t *flba, uint32_t *fsize) {
    if (depth > 8 || size > (64u << 20)) return 0;
    uint8_t *buf = malloc(((size + 2047) & ~2047u) + 1);   /* whole sectors are read, so round up (a size that is not a multiple of 2048 overflowed) */
    if (!buf) return 0;
    for (uint32_t off = 0; off < size; off += 2048)
        if (!read_sector(d, lba + off / 2048, buf + off)) { free(buf); return 0; }
    int found = 0;
    for (uint32_t pos = 0; pos < size && !found;) {
        uint8_t len = buf[pos];
        if (len == 0) { pos = (pos / 2048 + 1) * 2048; continue; }    /* records never straddle sectors */
        if (pos + len > size || len < 34) break;
        uint8_t idlen = buf[pos + 32];
        const uint8_t *id = buf + pos + 33;
        uint32_t elba = le32(buf + pos + 2), esize = le32(buf + pos + 10);
        int is_dir = buf[pos + 25] & 2;
        int dots = idlen == 1 && (id[0] == 0 || id[0] == 1);
        if (!dots) {
            if (is_dir == (want_dir ? 2 : 0) && name_eq(id, idlen, want)) { *flba = elba; *fsize = esize; found = 1; }
            else if (is_dir && search_dir(d, elba, esize, want, want_dir, depth + 1, flba, fsize)) found = 1;
        }
        pos += len;
    }
    free(buf);
    return found;
}

uint8_t *ds_disc_read_file(ds_disc *d, const char *name, size_t *len) {
    uint8_t pvd[2048];
    if (!d || !read_sector(d, 16, pvd)) return NULL;
    const uint8_t *root = pvd + 156;
    uint32_t flba, fsize;
    if (!search_dir(d, le32(root + 2), le32(root + 10), name, 0, 0, &flba, &fsize)) return NULL;
    if (fsize > (32u << 20)) return NULL;
    uint8_t *out = malloc(fsize + 2048);
    if (!out) return NULL;
    for (uint32_t off = 0; off < fsize; off += 2048)
        if (!read_sector(d, flba + off / 2048, out + off)) { free(out); return NULL; }
    *len = fsize;
    return out;
}

uint8_t *ds_disc_read_extent(ds_disc *d, uint32_t lba, uint32_t size) {
    if (!d || size > (32u << 20)) return NULL;
    uint8_t *out = malloc(size + 2048);
    if (!out) return NULL;
    for (uint32_t off = 0; off < size; off += 2048)
        if (!read_sector(d, lba + off / 2048, out + off)) { free(out); return NULL; }
    return out;
}

static int dirent_cmp(const void *a, const void *b) { return strcmp(((const ds_dirent *)a)->name, ((const ds_dirent *)b)->name); }

static int list_extent(ds_disc *d, uint32_t dlba, uint32_t dsize, ds_dirent *out, int max) {
    if (dsize > (4u << 20)) return 0;
    uint8_t *buf = malloc(((dsize + 2047) & ~2047u) + 1);   /* whole sectors are read */
    if (!buf) return 0;
    for (uint32_t off = 0; off < dsize; off += 2048)
        if (!read_sector(d, dlba + off / 2048, buf + off)) { free(buf); return 0; }
    int n = 0;
    for (uint32_t pos = 0; pos < dsize && n < max;) {
        uint8_t len = buf[pos];
        if (len == 0) { pos = (pos / 2048 + 1) * 2048; continue; }
        if (pos + len > dsize || len < 34) break;
        uint8_t idlen = buf[pos + 32];
        const uint8_t *id = buf + pos + 33;
        if (!(buf[pos + 25] & 2) && idlen > 0 && id[0] > 1) {
            int k = 0;
            while (k < idlen && id[k] != ';' && k < (int)sizeof out[n].name - 1) { out[n].name[k] = (char)id[k]; k++; }
            out[n].name[k] = 0;
            out[n].lba = le32(buf + pos + 2); out[n].size = le32(buf + pos + 10);
            n++;
        }
        pos += len;
    }
    free(buf);
    qsort(out, (size_t)n, sizeof out[0], dirent_cmp);
    return n;
}

int ds_disc_list_dir(ds_disc *d, const char *dirname, ds_dirent *out, int max) {
    uint8_t pvd[2048];
    if (!d || !out || max < 1 || !read_sector(d, 16, pvd)) return 0;
    const uint8_t *root = pvd + 156;
    uint32_t dlba, dsize;
    if (!search_dir(d, le32(root + 2), le32(root + 10), dirname, 1, 0, &dlba, &dsize)) return 0;
    return list_extent(d, dlba, dsize, out, max);
}

int ds_disc_list_root(ds_disc *d, ds_dirent *out, int max) {
    uint8_t pvd[2048];
    if (!d || !out || max < 1 || !read_sector(d, 16, pvd)) return 0;
    return list_extent(d, le32(pvd + 156 + 2), le32(pvd + 156 + 10), out, max);
}

static int has_ext(const char *n, const char *ext) {
    size_t a = strlen(n), b = strlen(ext);
    if (a < b) return 0;
    for (size_t i = 0; i < b; i++) if (tolower((unsigned char)n[a - b + i]) != ext[i]) return 0;
    return 1;
}

ds_disc *ds_disc_find_in_dir(const char *dir, char *found_path) {
    DIR *dp = opendir(dir);
    if (!dp) return NULL;
    struct dirent *e;
    ds_disc *best = NULL;
    char path[1024], bestpath[1024] = "";
    /* a .bin named "(Track 1)" / "Track 01" first, then anything else that opens */
    for (int pass = 0; pass < 2 && !best; pass++) {
        rewinddir(dp);
        while (!best && (e = readdir(dp))) {
            const char *n = e->d_name;
            if (!(has_ext(n, ".bin") || has_ext(n, ".iso") || has_ext(n, ".img"))) continue;
            if (strlen(dir) + strlen(n) + 2 > sizeof path) continue;
            if (pass == 0 && !(strstr(n, "Track 1") || strstr(n, "Track 01") || strstr(n, "track01"))) continue;
            snprintf(path, sizeof path, "%s/%s", dir, n);
            best = ds_disc_open(path);
            if (best) strcpy(bestpath, path);
        }
    }
    closedir(dp);
    if (best && found_path) strcpy(found_path, bestpath);
    return best;
}
