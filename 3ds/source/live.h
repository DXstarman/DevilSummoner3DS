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
void live_init(ds_disc *d);
void live_free(void);
int live_tick(const uint8_t *hw, const uint8_t *lw);               /* once a frame, between two frames of the game: bit 0 = the party changed */
const char *live_name(const live_unit *u, char *b);                /* b: 20 letters */
int live_shadow(int phase, int x, int y);                          /* 1 = the moon's dot x, y (of 16 x 16) is dark */
#endif
