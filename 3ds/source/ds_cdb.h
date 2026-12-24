/* The Saturn's CD block (the controller between the drive and the CPUs), replaced by native code that reads the user's disc image.
 * The game's own file library talks to it unchanged: command registers CR1-CR4, HIRQ, sector buffers, filters, partitions,
 * the data port and the file-system commands. Original code, from public descriptions of the CD block's command set. */
#ifndef DS_CDB_H
#define DS_CDB_H
#include <stdint.h>
#include "ds_disc.h"

typedef struct ds_cdb ds_cdb;
typedef void (*ds_cdb_log)(void *ctx, const char *msg);

ds_cdb *ds_cdb_new(ds_disc *d, ds_cdb_log log, void *ctx);
void ds_cdb_free(ds_cdb *c);
/* registers: off = address & 0xFFFF (0x08 HIRQ, 0x0C HIRQ mask, 0x18/0x1C/0x20/0x24 CR1-CR4, 0x8000 and up the data port) */
uint32_t ds_cdb_rd(ds_cdb *c, uint32_t off, int size);
void ds_cdb_wr(ds_cdb *c, uint32_t off, uint32_t v, int size);
/* one scan line of time (15734 a second): the drive delivers sectors at double speed, status reports go out */
void ds_cdb_line(ds_cdb *c);
extern uint32_t ds_cdb_boost;                              /* 1 = the Saturn's double-speed drive */
/* the same with the drive's time given: units in 1/65536 of a sector at double speed (625 = one scan line's worth) */
void ds_cdb_line_t(ds_cdb *c, uint32_t units);
/* nonzero while HIRQ & mask asks for the CPU's attention (SCU external interrupt 0) */
int ds_cdb_irq(const ds_cdb *c);
/* one line for the test log: state, buffers, and how many commands of each kind (number rounded down to 4) since the last call */
int ds_cdb_state(ds_cdb *c, char *out, int n);
int ds_cdb_used(const ds_cdb *c);                          /* sectors waiting in the buffer (test) */
uint32_t ds_cdb_cmds(const ds_cdb *c);                     /* commands so far (test) */
int ds_cdb_nrecent(const ds_cdb *c); const char *ds_cdb_recent(const ds_cdb *c, int i);   /* test: the commands other than status reads, by number */
uint32_t ds_cdb_hirq_reads(const ds_cdb *c, uint16_t *last);
/* nonzero while the game keeps asking how many sectors have come in (Get Sector Number) and keeps getting the same answer: it
 * cannot change until the drive delivers the next sector, so the CPU is only waiting (the caller may skip ahead, as for any wait) */
int ds_cdb_polling(const ds_cdb *c);   /* test: HIRQ reads so far, and the value last read */
/* save states: the drive's whole condition. ds_cdb_state_size bytes; put returns 0 when the bytes cannot be right (nothing changed) */
uint32_t ds_cdb_state_size(void);
void ds_cdb_state_get(const ds_cdb *c, uint8_t *b);
int ds_cdb_state_put(ds_cdb *c, const uint8_t *b);
#endif
