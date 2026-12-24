/* The Saturn's built-in backup memory (32 KB), and the backup library of the BIOS that games save through (stand-in, original code).
 * The memory's layout is the Saturn's own (64-byte blocks, "BackUpRam Format"), from the public documentation of that format, so
 * the image is meant to be the plain 32 KB file other emulators use. */
#ifndef DS_BUP_H
#define DS_BUP_H
#include <stdint.h>
enum { BUP_SIZE = 0x8000, BUP_BLOCK = 64, BUP_BLOCKS = 512 };
/* the library's results */
enum { BUP_OK = 0, BUP_NON = 1, BUP_UNFORMAT = 2, BUP_WRITE_PROTECT = 3, BUP_NOT_ENOUGH = 4, BUP_NOT_FOUND = 5, BUP_FOUND = 6, BUP_NO_MATCH = 7, BUP_BROKEN = 8 };
typedef struct { char name[12]; char comment[11]; uint8_t lang; uint32_t date, size; uint16_t blocks; int start; } ds_bupfile;   /* date: minutes since 1980-01-01 */
int ds_bup_formatted(const uint8_t *m);
void ds_bup_format(uint8_t *m);
int ds_bup_free(const uint8_t *m);                                          /* free blocks */
int ds_bup_need(uint32_t size);                                             /* blocks a file of this size takes */
int ds_bup_list(const uint8_t *m, const char *prefix, ds_bupfile *out, int max);   /* returns how many there are (may be over max) */
int ds_bup_find(const uint8_t *m, const char *name, ds_bupfile *out);       /* 1 = found */
int ds_bup_read(const uint8_t *m, const char *name, uint8_t *out, uint32_t max, uint32_t *size);
int ds_bup_write(uint8_t *m, const ds_bupfile *f, const uint8_t *data, int keep_old);   /* the memory is unchanged unless BUP_OK */
int ds_bup_delete(uint8_t *m, const char *name);
void ds_bup_date(uint32_t minutes, uint8_t d[6]);                           /* year - 1980, month, day, hour, minute, weekday (0 = Sunday) */
uint32_t ds_bup_minutes(const uint8_t d[6]);
int ds_bup_selftest(void);                                                  /* wrong results found (0 = all right) */
#endif
