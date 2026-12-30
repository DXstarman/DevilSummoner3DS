/* What the bottom screen shows of the running game: the party, money, magnetite, the moon. Read only: nothing
 * in the game's memory is ever changed. Where each thing is was read from the game's own programs (MAZE.BIN, COMBAT.BIN; see docs/HANDOFF.md). */
#ifndef LIVE_H
#define LIVE_H
#include <stdint.h>
#include "ds_disc.h"
typedef struct { int kind, id, hp, hpm, mp, mpm; } live_unit;      /* kind: 0 empty, 1 human, 2 demon */
typedef struct {
    int party_ok, money, mag, moon;                                /* moon: 0 new .. 8 full .. 15 */
    live_unit unit[6];                                             /* the game's own places: three in front, three behind */
} live_party;
extern live_party lp;
/* the fight going on: each kind of foe still standing, and what every type of attack does to it. code: the game's own 13 steps:
 * 0..2 drains it, 3..5 thrown back, 6 nothing, 7 a tenth, 8 half, 9 seven tenths, 10 normal, 11 x1.5, 12 x3 */
enum { LIVE_ELEMS = 20, LIVE_FOES = 12 };
typedef struct { int id, n, lv; uint8_t code[LIVE_ELEMS]; } live_foe;
typedef struct { int on, kinds; live_foe f[LIVE_FOES]; } live_fight;
extern live_fight lf;
extern int live_fake;                                              /* TEST: this many kinds of foes instead of the fight there is */
extern const char *const live_elem[LIVE_ELEMS];                    /* what the types are called; NULL = not shown */
void live_init(ds_disc *d);
void live_free(void);
int live_tick(const uint8_t *hw, const uint8_t *lw);               /* once a frame, between two frames of the game: bit 0 = the party changed, bit 1 = the fight did */
const char *live_name(const live_unit *u, char *b);                /* b: 20 letters */
int live_shadow(int phase, int x, int y);                          /* 1 = the moon's dot x, y (of 16 x 16) is dark */
#endif
