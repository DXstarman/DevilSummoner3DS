/* The Saturn around the game's program: memory map, timing, interrupts, the pad, and stand-ins for the system (BIOS) routines
 * and the disc file library. Original code. The game's own program (A.BIN and its overlays) is read from the user's disc and run by
 * ds_sh2.c; nothing from the BIOS is used or needed.
 * Video and sound are not drawn here yet: VDP1 / VDP2 / sound memory is kept so a renderer can read it. */
#ifndef DS_SAT_H
#define DS_SAT_H
#include <stdint.h>
#include "ds_sh2.h"
#include "ds_m68k.h"
#include "ds_cdb.h"
#include "ds_disc.h"

/* pad bits (pressed = 1), the Saturn pad's own order: OREG2 << 8 | OREG3 */
enum { SP_B = 0x100, SP_C = 0x200, SP_A = 0x400, SP_START = 0x800, SP_UP = 0x1000, SP_DOWN = 0x2000, SP_LEFT = 0x4000, SP_RIGHT = 0x8000,
       SP_L = 0x08, SP_Z = 0x10, SP_Y = 0x20, SP_X = 0x40, SP_R = 0x80 };

typedef struct { uint8_t on, back; uint32_t seq; uint64_t pos; } ds_vox;   /* a voice's place: pos = samples from SA, in 1/1024 */
typedef struct ds_sat ds_sat;
struct ds_sat {
    ds_sh2 cpu, slave;         /* the master and the slave SH-2 (the slave runs once the game turns it on with SMPC SSHON) */
    int slave_on, cur;         /* cur: which CPU is using the bus (each has its own on-chip registers) */
    uint8_t onchip2[0x200];    /* the slave's on-chip registers */
    uint32_t ufn[2][128]; uint8_t ufull[2][128], uscu[2][128], mdepth[2];
    uint64_t frc_t0[2]; uint16_t frc_base[2]; uint8_t frc_latch[2];   /* each CPU's free-running timer */   /* each CPU's interrupt routines set with SYS_SETUINT / SYS_SETSINT (called through the BIOS stand-in) */
    ds_disc *disc;
    uint8_t *hwram, *lwram, *vdp1vram, *vdp1fb, *vdp2vram, *cram, *sndram, *onchip_ram, *bram;
    uint8_t vdp1reg[0x20], vdp2reg[0x200], scureg[0x100], scsp[0x1000], onchip[0x200], cdreg[0x40];
    uint8_t smpc_ireg[8], smpc_oreg[32], smpc_sr, smpc_sf, smpc_cont;
    uint32_t ims, ist;
    int line, pos; uint32_t frame; int vdp1_auto;
    uint16_t pad;
    uint8_t sem[256]; int warned26c;
    void *logfile; int logfile_n;
    uint64_t (*clock)(void);                    /* optional: a tick counter, to time the parts of a frame (test screen) */
    uint64_t t_snd, t_vdp1, t_sh2, t_master, t_slave;   /* t_master / t_slave: sampled on every 16th line, times 16 */
    /* optional: when set, a VDP1 draw is handed to this instead of being drawn here (the New 3DS draws on another core) */
    void (*vdp1_hook)(void *ctx, ds_sat *s); void *vdp1_ctx;
    int draw_skip;                              /* frame skip: this frame's VDP1 drawing is not done (its end interrupt still comes) */              /* ticks spent in the 68000, the VDP1 drawing, the SH-2s (summed) */
    /* the sound side: the 68000 running the game's sound driver, and the SCSP's timers and interrupts (no audio yet) */
    ds_m68k snd; int snd_on;
    uint32_t snd_acc;                 /* sound samples owed, in 1/65536 */
    uint16_t tim_sub[3];              /* each timer's prescale count */
    /* each voice's place in its sample (no sound is made from it yet): what the voice monitor register 0x408 reports */
    ds_vox vox[32];                              /* where each voice is, moved on with the sound (real time on core 1 when snd_ext) */
    /* real-time sound only: the same places counted in the GAME's own time on core 0, which is what the game's CPU sees when it
     * reads the voice monitor. Reading the real-time place instead let it run ahead of the game whenever the game ran slower than
     * real time; the movie player then took its audio for out of step and waited about two seconds for it to come round again. The
     * sound side marks key on / off in kon / kseq and core 0 follows (core 0 alone writes voxg). */
    ds_vox voxg[32]; uint32_t kseq[32]; uint8_t kon[32];
    int cd_wait; uint32_t cd_wait_lines;          /* the main CPU only asking the drive for sectors that cannot have come yet (see ds_sat_frame) */
    uint32_t cd_aw; uint64_t cd_frac;            /* real-time sound: the drive is clocked by the samples made (see ds_sat_frame) */
    uint32_t t_cdw_n, t_cdw[16][6];
    uint32_t t_pcs[9][4];   /* test: master pc, pr / slave pc, pr every 32 lines of the frame */   /* test: who sent each CD command: pc, pr, the top of the stack */
    uint32_t t_srd_n, t_srd_a, t_srd_v, t_scr_n, t_scr_a, t_scr_v, t_sring[32][2];   /* test: the game's CPU reading sound RAM / sound registers: how often, the last address and value */
    uint16_t mon_last; uint32_t snd_wn, snd_wlast;   /* test: the last voice monitor value the game's CPU read; sound RAM bytes it wrote, and where last */
    uint32_t mon_reads; int vox_on;
    /* the sound itself: each voice playing its sample from sound RAM, mixed to 44100 Hz stereo (see aud_mix in ds_sat.c) */
    struct { uint8_t on, back, eg, strm; uint16_t chk; uint64_t pos; int32_t att; uint32_t t_on, played, pfrac, spd, spdf; } aud[32];   /* eg 0 attack 1 decay 2 sustain 3 release; att in 1/65536 of 0.094 dB */
    int16_t aud_buf[8192 * 2]; uint32_t aud_w, aud_r;    /* stereo samples made and not yet taken by the app (a ring) */
    uint32_t aud_clip, aud_held;   /* test counts: output samples cut at full scale; voice samples held silent waiting for the game */
    /* real-time sound: with snd_ext set, ds_sat_frame leaves the 68000 and the SCSP alone and the app's own thread calls
     * ds_sat_sound in real time; snd_lock (taken with on = 1, given back with 0) keeps the two sides apart */
    int snd_ext; void (*snd_lock)(void *ctx, int on); void *snd_lock_ctx;
    volatile int mc_req, snd_err;
    /* streamed sound with real-time sound: the game's own time in samples, and when the main side last wrote each 4 KB of sound
     * RAM; a voice playing from memory the game is still writing is held to the game's time so it never plays past the data */
    volatile uint32_t game_smp; uint32_t game_acc; uint32_t snd_wtime[128];
    int snd_hold;                                /* 1: streamed voices follow the game's own time (played a little slower while the game is slow) */
    uint32_t dma_fast, dma_slow;
    uint8_t d1dirty[128], d2dirty[128];          /* 4 KB pages of VDP1 / VDP2 VRAM written since the app last took them (for copying only what changed) */                /* test: bytes DMA copied straight / unit by unit */                               /* the hold above: off (it made the movie sound choppy and clipped); streamed voices are only detected */
    uint16_t scipd, mcipd; int mc_raised;
    uint64_t snd_frame;               /* 68000 cycles this frame */
    uint32_t vdp_warned;
    int ccr_logs; uint32_t purge_frame;
    int in_dma;
    int ck_logs;                                 /* a DMA is writing (the CPUs' caches do not see it) */         /* test log: cache purges seen */
    ds_cdb *cdb; int cd_irq;
    uint32_t cd_poll_v; int cd_poll_n;          /* the same CD status read again and again: the CPU is waiting on the drive          /* the CD block and its interrupt line */              /* video features already reported as not drawn */   /* optional: a FILE* every log line is also written to (the test screen sets it) */
    /* the disc's top folder, for the file library stand-in: file id = 2 + index (0 and 1 are "." and "..") */
    ds_dirent *files; int nfiles;
    /* numbers for the speed test */
    uint64_t work_frame, idle_frame, work_total; uint32_t work_max;
    /* what happened lately (shown by the test screen) */
    char log[12][96]; int logn;
    int stopped;
    /* saving: bram holds the backup memory's 32 KB; bup_commit (optional) puts it on the card and returns 1 when it is safely
     * there. The game is only told "saved" after that; when it fails the memory goes back to what it was. */
    int (*bup_commit)(void *ctx, const uint8_t *mem); void *bup_ctx; uint32_t bup_saves, bup_fails;
};

ds_sat *ds_sat_new(ds_disc *d);          /* loads IP.BIN and A.BIN from the disc and gets the program ready to start */
void ds_sat_free(ds_sat *s);
int ds_sat_frame(ds_sat *s);             /* one video frame (263 lines); -1 when the program stopped on something unknown */
void ds_sat_sound(ds_sat *s);          /* real-time sound (snd_ext): 8 lines of the 68000 and their ~22 samples */
const char *ds_sat_log_line(const ds_sat *s, int i);
void ds_sat_logf(ds_sat *s, const char *fmt, ...);   /* adds a line to the log */   /* i = 0 newest */
uint32_t ds_sat_rd(ds_sat *s, uint32_t a, int size);
void ds_sat_wr(ds_sat *s, uint32_t a, uint32_t v, int size);
/* save states: the whole machine between two frames (work RAM, the chips' memories and registers, the CPUs, the drive), about 4.5 MB.
 * NOT in it: the backup memory, so loading a state never changes the player's saved games. The sound side must be held (snd_lock)
 * while these run. A state fits only a build with the same insides (DS_STATE_VER and the sizes are checked) and the same disc. */
enum { DS_STATE_VER = 1, DS_STATE_HEAD = 32 };
uint32_t ds_sat_state_size(void);
void ds_sat_state_get(const ds_sat *s, uint8_t *b, uint32_t date);
int ds_sat_state_put(ds_sat *s, const uint8_t *b, uint32_t n);      /* 1 = done; 0 = not a state for this build and disc (nothing changed) */
int ds_sat_state_head(const uint8_t *b, uint32_t *date);            /* from the first DS_STATE_HEAD bytes: 1 = made by a build like this one */
#endif
