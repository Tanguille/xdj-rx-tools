/* fourdeck mod: what aux.c (the auxiliary decks), layers.c (the front switches) and screen.c share.
 * d = 0 / 1 is deck 3 / 4, on channel 1 / 2.  SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FOURDECK_H
#define FOURDECK_H

#include <stdint.h>

#include "xdjmod.h"

#define NAUX 2

#define F(o, off, T) (*(T *)((char *)(o) + (off)))
#define PLAYENGINE   (*(void **)0x1079cb0u)
extern void *_Znwj(unsigned n);                    /* rbp's operator new */

int  aux_loaded(int d);
int  aux_on_usb(int d, int slot);                  /* front USB slot 1 / 2 */
int  aux_playing(int d);
void aux_play(int d, int on);
void aux_cue(int d);
void aux_tempo(int d, float rate);
void aux_load(int d, const char *path, uint32_t id0, uint32_t id1);            /* queued: decoding thread opens it */
void aux_unload(int d);                            /* queued: close the file, free the ring */
int  aux_mix(int d, float *out, int frames);       /* audio thread: adds the deck to out, 0: silent */
int  aux_block_uses_strips(void);                  /* routing chosen at render time for this block */

void layers_init(void);                            /* module init: hooks + UTILITY row */
void layers_setup(void);                           /* decoding thread: builds the strips once */
void layers_mode(int on);
void layers_loaded(int d, int ok, uint32_t id0, uint32_t id1);                 /* decoding thread: a queued load is done */
int  layers_strips_ready(void);                    /* decks 3 / 4 go through their own strips */
void layers_stat(void);
int  layers_on(void);
int  layers_loading(int d);                        /* layer a LOAD under way on side d is for, or -1 */
void layers_cycle(int d);                          /* every UI cycle */
int  layers_visible(int d);                        /* 1: side d's controls drive deck 3 / 4 */

int  aux_position(int d, uint32_t *pos_ms, uint32_t *len_ms);      /* 1 if a track is loaded */
float aux_rate(int d);

int  screen_init(void);                            /* screen.c: the panels' data; view.c */
void screen_unload(int d);                         /* deck 3 / 4 was unloaded */
void screen_load(int d, int l);                    /* a load starts, for layer l */
void screen_stat(void);
int  screen_owner(int d);                          /* layer of the last load: its track is in rbp's UI */

#endif
