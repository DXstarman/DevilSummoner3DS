/* Sega FILM (.CPK) movie reader and Cinepak video decoder. Original code; reads the user's own disc image. */
#ifndef DS_FILM_H
#define DS_FILM_H
#include <stdint.h>
#include "ds_disc.h"

#define DS_FILM_MAX_W 320
#define DS_FILM_MAX_H 240
#define DS_CVID_STRIPS 16

typedef struct { uint8_t y[4]; int8_t u, v; } ds_cv_entry;
typedef struct { ds_cv_entry v1[256], v4[256]; } ds_cv_book;
typedef struct { ds_cv_book book[DS_CVID_STRIPS]; } ds_cvid;

/* Decodes one Cinepak frame into rgb (w*h*3 bytes, R,G,B). Returns 0 on success. */
int ds_cvid_decode(ds_cvid *c, const uint8_t *data, uint32_t len, int w, int h, uint8_t *rgb);

typedef struct {
    ds_disc *disc;
    uint32_t lba;          /* first sector of the file */
    uint32_t file_size;
    uint32_t header_size;  /* sample offsets count from here */
    int width, height;
    int audio_rate, audio_bits, audio_channels; /* 0 if none */
    int timebase;
    int nsamples;
    struct { uint32_t off, size, info1, dur; } *sample;
    int nvideo;            /* count of video samples */
    int *vidx;             /* sample index of each video frame */
    int naudio, *aidx;     /* audio records (in file order) and their sample index */
    uint32_t max_audio;    /* size in bytes of the biggest audio record */
    ds_cvid cv;
} ds_film;

/* name e.g. "OPENING.CPK". NULL if not a readable FILM/Cinepak file. */
ds_film *ds_film_open(ds_disc *d, const char *name);
void ds_film_close(ds_film *f);
/* Decodes video frame n (0-based) into rgb. Frames must be asked for in order (each builds on the last);
 * asking for 0 restarts. Returns 0 on success. */
int ds_film_frame(ds_film *f, int n, uint8_t *rgb);
/* Reads the raw audio of the whole file (16-bit big-endian PCM) converted to little-endian host samples.
 * malloc'd; *frames receives the number of samples (per channel). NULL if no audio. Caps at max_bytes. */
int16_t *ds_film_audio(ds_film *f, uint32_t max_bytes, uint32_t *frames);
/* Reads audio record k (16-bit PCM, converted to host order) into out (room for max_audio/2 samples). Returns samples written or -1. */
int ds_film_audio_rec(ds_film *f, int k, int16_t *out);
/* Frames per second, times 1000. */
int ds_film_fps1000(ds_film *f);
#endif
