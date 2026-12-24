/* Reads files out of a CD image (ISO 9660 inside 2048-byte, raw 2352-byte Mode 1 or Mode 2 sectors).
 * Original code. Only reads; never writes. The image is the user's own backup. */
#ifndef DS_DISC_H
#define DS_DISC_H
#include <stddef.h>
#include <stdint.h>

typedef struct ds_disc ds_disc;

/* Opens path. Returns NULL unless it really is a data track (ISO 9660 volume descriptor found at sector 16). */
ds_disc *ds_disc_open(const char *path);
void ds_disc_close(ds_disc *d);
/* Finds a file by name anywhere in the directory tree (case-insensitive, ";1" ignored).
 * Returns malloc'd contents (caller frees) or NULL. */
uint8_t *ds_disc_read_file(ds_disc *d, const char *name, size_t *len);
/* Lists the files (not folders) of the first folder called dirname, sorted by name. Returns how many were written (at most max). */
typedef struct { char name[32]; uint32_t lba, size; } ds_dirent;
int ds_disc_list_dir(ds_disc *d, const char *dirname, ds_dirent *out, int max);
/* Same for the files in the top-level folder of the disc. */
int ds_disc_list_root(ds_disc *d, ds_dirent *out, int max);
/* Reads size bytes starting at sector lba (as found by ds_disc_list_dir). malloc'd, caller frees; NULL on failure. */
uint8_t *ds_disc_read_extent(ds_disc *d, uint32_t lba, uint32_t size);
/* Looks in dir for a usable disc image (any .bin/.iso/.img/.cue-referenced file that opens). Returns an open disc or NULL.
 * found_path (optional, >= 1024 bytes) receives the path used. */
ds_disc *ds_disc_find_in_dir(const char *dir, char *found_path);
/* Sections of the disc kept in memory ahead of the game: n sectors (their 2048 data bytes) filled by ds_disc_fill, which the app
 * calls from a thread of its own (with its own handle on the image, so the game's reads never wait for that thread's). lock(ctx, 1/0)
 * guards the shared part. Reads the memory holds are a copy; the rest go to the card as before. 0 = no memory. */
int ds_disc_cache_on(ds_disc *d, uint32_t n, void (*lock)(void *ctx, int on), void *ctx);
int ds_disc_fill(ds_disc *d);                                 /* one chunk ahead of the game's last read; 0 = all there already */
void ds_disc_cache_stats(ds_disc *d, uint32_t *hits, uint32_t *misses, uint32_t *filled);   /* since the last call */
#endif
