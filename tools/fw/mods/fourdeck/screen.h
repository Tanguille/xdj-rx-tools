/* fourdeck mod: the two decks of a panel side, shared by screen.c (their data) and view.c (what is
 * drawn).  SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FOURDECK_SCREEN_H
#define FOURDECK_SCREEN_H

#include "fourdeck.h"

#include <pthread.h>

#define U32(a)       (*(volatile uint32_t *)(uintptr_t)(a))
#define STATUS(d)    (0x1824000u + (d) * 0xa0u)       /* status block the GUI draws from */
#define SMALL_MAX    0x1000
/* rbp's waveform block: 0x10 bytes and the beat grid, then pointers to the MARKS, BEATS and BARS arrays */
#define MAX_BEATS    24000u
#define WAVE_HEAD    (0x10 + 8 * MAX_BEATS)
#define WAVE_BLOCK   (WAVE_HEAD + 12)

extern struct side {
    volatile int shown, owner, title_dirty;
    volatile int forget;                  /* for the next frame: deck 3 / 4 was unloaded */
    volatile int taking;                  /* rbp is taking new data for the hidden deck: its data is live */
    uint32_t take_ms;
    uint8_t small[SMALL_MAX];             /* the hidden layer's copy */
    uint8_t *head, *arr[3];               /* waveform block (then pointers to arr), MARKS, BEATS, BARS */
    uint32_t entries;                     /* 0: head and arr hold nothing */
    /* status fields that belong to the track, per layer */
    struct { uint32_t track, key, len; float bpm; } t[2];
    uint32_t pos, moved_ms;               /* stock deck: position, last time it changed */
} side[NAUX];

/* The hidden deck of side d */
struct hidden {
    int deck;                             /* 0-3 */
    int loaded, playing;
    uint32_t pos, len;                    /* ms */
};
extern pthread_mutex_t screen_status_lock;
struct hidden screen_hidden(int d);
void screen_trade_overview(int d);        /* overview + length only: the waveform mod knows a track by them */

int  view_init(void);                     /* view.c */
void view_side(int d, int on);            /* GUI thread, before each frame */

#endif
