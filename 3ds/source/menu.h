/* The bottom screen: a touch menu drawn with the game's own fonts, window frame, moon and title picture, all read from the
 * player's disc when the app starts. The menu itself (what is on it, where things are) is the app's own; the game has no such
 * screen. The buttons stay with the game: the menu is used by touch, and by ZL / ZR, which go from section to section. */
#ifndef MENU_H
#define MENU_H
#include <3ds.h>
#include "ds_disc.h"
#include "ds_bup.h"
enum { INFO_LINES = 17, MENU_PICS = 6, MENU_COLS = 6, TH_W = 88, TH_H = 52, KEYS = 10 };
/* what a button can do: the Saturn pad's buttons, fast forward while held, the menu's section before / after, nothing */
enum { FN_A, FN_B, FN_C, FN_X, FN_Y, FN_Z, FN_L, FN_R, FN_START, FN_FAST, FN_PREV, FN_NEXT, FN_NONE, FN_N };
typedef struct {
    int echo;                           /* the game's reverb: 1 on, 0 off */
    int log;                            /* the test log satlog.txt: 1 written, 0 not */
    int paused, vol, fs;                /* vol: 0..10; fs: 0 auto, 1 off, 2..4 = one picture in 2..4 */
    int pic, bord;                      /* pic: 0 the Saturn's own dots, 1 the screen's full height (4:3), 2 the whole screen; bord: 0 none, 1 emblems, 2 moons */
    int back;                           /* the menu's style: 0 metal (as the game's own save / load screen), else its green windows on: 1 insignia, 2 seal, 3 star, 4 coin, 5 COMP, 6 title, 7 nothing */
    int sharp;                          /* a stretched picture: 0 mixed (smooth), 1 whole dots */
    int col;                            /* the menu's window: 0 green (the game's), 1 blue, 2 red, 3 purple, 4 gold, 5 grey */
    int hide;                           /* the menu goes away, only its picture stays, when it was not touched for: 0 never, 1 15 s, 2 30 s, 3 1 min, 4 2 min, 5 5 min */
    int hidden;                         /* 1: only the picture shows now */
    int fast;                           /* fast forward: 0 off, 1..3 = 2, 3, 4 times, 4 as fast as it goes */
    uint8_t key[KEYS];                  /* what A, B, X, Y, L, R, ZL, ZR, START and the C-stick do (FN_) */
    int load;                           /* how fast the disc is read: 0 as on the Saturn, 1..4 = 2, 4, 8, 16 times */
    int quit;                           /* 1: the player chose to leave */
    int changed;                        /* a setting changed (the app writes them to the card and clears this) */
    int act, slot;                      /* act: 1 = save a state in the slot, 2 = load it (the app does it and clears act) */
    uint8_t st_have[3]; uint32_t st_date[3];   /* each slot: 0 empty, 1 good, 2 from another build */
    uint8_t st_pic[3]; uint16_t st_th[3][TH_W * TH_H];   /* its small picture, if the state has one */
    char info[INFO_LINES][41];          /* the test page's text, filled by the app */
} menu_state;
extern menu_state mn;
void menu_keys_std(void);               /* the buttons as they were made */
int menu_page(void); void menu_open(int p);   /* the section shown; opens one (only the main menu or the party) */
void menu_init(ds_disc *d);             /* reads the art */
void menu_touch(int x, int y);
void menu_drag(int y); void menu_release(void);   /* the stylus moved while down (the list of foes follows it); it was lifted */
void menu_flip(int d);                  /* the ZL (-1) and ZR (1) buttons: the section before or after */
void menu_toast(const char *t);         /* a short message in the title window */
int menu_wants_info(void);
int menu_fight(int on);                 /* a fight began (1) or ended (0): the Battle section comes up by itself and goes again; 1 = the section changed */
void menu_redraw(void);                 /* something it shows has changed */
int menu_tick(void);                    /* once a frame: draws when needed; 1 = the screen changed */
void menu_border(int kind, int pw, uint16_t *o);   /* the top screen's border (RGB565, turned as the screen is) beside a picture pw wide */
void menu_shot(const char *fn);          /* TEST: the bottom screen as it is, 320 x 240 RGB565 */
void menu_free(void);
#endif
