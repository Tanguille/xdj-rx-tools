/*
 * fourdeck mod (EXPERIMENT): what 4 DECK MODE adds to the screen.
 *
 * Waveform screen: every deck has its own row, 1 above 3 in the left side's half and 2 above 4 in
 * the right side's. The deck the side controls is tall and bright, the one behind it small and
 * dimmed. rbp's detail renderer (0x1cd0f8) draws deck d into 124 rows of the canvas, from the
 * block its table at 0x10f020c + d * 32 points at. We let it draw twice, first with the tables on
 * the hidden decks, and shrink both results. So colours, beats and cues come out as rbp (and
 * the waveform mod) draw them.
 * Left of each row a cell: the deck's number (filled: in control, outlined: behind), key, BPM, time.
 * Other screens: a line per hidden deck in the band between browser and panels (y 277-303).
 * Both: the number and colour of the deck each panel shows, over the note icon of its title bar.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "screen.h"
#include "font.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CANVAS_SURF  (*(void **)0x10f02bcu)           /* 0: no track to draw */
#define WAVE_SCREEN  (*(volatile int *)0x10f0284u)    /* rbp is on the waveform screen */
#define TABLE(d)     (*(uint32_t **)(0x10f020cu + (d) * 0x20u))       /* [0] block, [1] cues valid */
#define CANVAS_W     536
#define SIDE_ROWS    126                              /* from deck 1's lane to deck 2's; two stay black */
#define LANE_ROWS    124
#define TALL         80
#define GAP          3
#define LOW          (LANE_ROWS - TALL - GAP)         /* 41 */
#define MARK_ROWS    8                                /* beat ticks and cue marks at a lane's edges */

#define BLACK   0x0841                    /* 0 is transparent */
#define CELL_BG 0x10a3
#define WHITE   0xffff
#define GREY_TX 0x9cd3
#define RED     0xf986
#define GREEN   0x3726
static const uint16_t DECK_565[4] = { 0xfe85, 0x269c, 0xf2ba, 0x8f07 };  /* yellow cyan pink green */

/* ---- surfaces ---- */

/* A surface's z is also its id. Free in rbp: 0x20-0x2f (0x45 is a list's scrollbar, 0x40 up
 * windows). */
enum { Z_LINE = 0x28, Z_NUMBER = 0x2a, Z_CELLS = 0x2c, Z_STRIP = 0x2e };
struct pane {
    void *surf;
    char shows[96];                       /* what is drawn: redrawn only when this changes */
};
static struct pane line[NAUX], number[NAUX], cells[NAUX], strip[NAUX];

static void drop(struct pane *p)
{
    if (p->surf && !((int (*)(void *))0x13d7e0u)(p->surf))
        p->surf = 0;
}

struct px { uint16_t *at; unsigned stride; };

static int lock_px(void *surf, struct px *p)
{
    unsigned pitch = 0;
    p->at = 0;
    if (!surf || ((int (*)(void *, uint16_t **, unsigned *))0x13ca98u)(surf, &p->at, &pitch))
        return 0;
    p->stride = pitch / 2;
    return p->at != 0;
}
static void unlock_px(void *surf) { ((int (*)(void *))0x13cb00u)(surf); }

/* 1 with p's pixels locked when it has to be drawn anew */
static int pane_open(struct pane *p, const char *shows, int x, int y, int w, int h, int z, struct px *px)
{
    if (p->surf && !strcmp(p->shows, shows))
        return 0;
    if (!p->surf) {
        uint32_t desc[16] = { 0 };
        desc[2] = (uint32_t)w | (uint32_t)h << 16;
        desc[3] = 9;                      /* RGB565 */
        desc[5] = (uint32_t)z;
        desc[7] = (uint32_t)x;
        desc[8] = (uint32_t)y;
        if (((int (*)(void **, void *))0x13d484u)(&p->surf, desc)) {
            drop(p);                      /* it may fail with the surface half made */
            p->surf = 0;
            return 0;
        }
        ((int (*)(void *, int, int))0x13b46cu)(p->surf, 1, 8);
        ((int (*)(void *, int, int))0x13b46cu)(p->surf, 1, 1);
    }
    if (!lock_px(p->surf, px))
        return 0;
    strncpy(p->shows, shows, sizeof(p->shows) - 1);
    return 1;
}

/* ---- drawing ---- */

static void rect(struct px p, int x, int y, int w, int h, uint16_t c)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            p.at[j * p.stride + i] = c;
}

static int find(int face, char c)
{
    for (int i = FACE[face].first; i < FACE[face].first + FACE[face].count; i++)
        if (GLYPH[i].c == c)
            return i;
    return -1;
}

static int width(int face, const char *t)
{
    int w = 0;
    for (; *t; t++)
        if (find(face, *t) >= 0)
            w += GLYPH[find(face, *t)].next;
    return w;
}

/* Our own small fonts (font.h), blended into what is there */
static void label(struct px p, int x, int y, int face, const char *t, uint16_t c)
{
    for (; *t; t++) {
        int g = find(face, *t);
        if (g < 0)
            continue;
        for (int i = 0; i < GLYPH[g].w * GLYPH[g].h; i++) {
            unsigned a = GREY[GLYPH[g].at + i / 2] >> (i & 1) * 4 & 15;
            uint16_t *q = p.at + (y + GLYPH[g].y + i / GLYPH[g].w) * p.stride + x + GLYPH[g].x + i % GLYPH[g].w;
            if (!a)
                continue;
            a = a * 32 / 15;              /* RGB565 spread out, blended, packed */
            uint32_t s = (c | (uint32_t)c << 16) & 0x07e0f81fu, b = (*q | (uint32_t)*q << 16) & 0x07e0f81fu;
            b = ((s * a + b * (32 - a)) >> 5) & 0x07e0f81fu;
            *q = (uint16_t)(b | b >> 16);
        }
        x += GLYPH[g].next;
    }
}

static void play_mark(struct px p, int x, int y, int playing)
{
    if (playing)                          /* triangle */
        for (int i = 0; i < 12; i++)
            rect(p, x + i, y + i / 2, 1, 14 - i / 2 * 2, GREEN);
    else {
        rect(p, x, y + 1, 4, 12, GREY_TX);
        rect(p, x + 7, y + 1, 4, 12, GREY_TX);
    }
}

/* Text in rbp's 24 px font, which has every script; the colour is 0xAABBGGRR. Cut off at w. */
static void title(void *surf, int x, int y, int w, const uint16_t *from, uint32_t abgr)
{
    int (*measure)(int, const uint16_t *, int) = (int (*)(int, const uint16_t *, int))0x129118u;
    uint16_t t[65];
    int n = 0;
    for (; n < 64 && from[n]; n++)
        t[n] = from[n];
    t[n] = 0;
    while (n && measure(0, t, n) > w)     /* it also sets the font's size */
        t[--n] = 0;
    if (!n)
        return;
    char *f = ((char *(*)(int, int))0x1661fcu)(0, ((int (*)(void))0x16c65cu)());
    void *font = ((void *(*)(int))0x166214u)(F(f, 12, int));
    ((int (*)(void *, int, uint32_t))0x13b4d0u)(surf, 1, abgr);
    ((int (*)(void *, void *, const uint16_t *, uint32_t, int, uint32_t, int, int, int, uint32_t,
              uint32_t))0x13d0f0u)(surf, font, t, (uint32_t)n | (uint32_t)F(f, 6, uint8_t) << 16, 0,
                                   F(f, 8, uint32_t), 0, x, y, 0x11, U32(0x463020));
}

/* ---- the deck cells, the hidden deck's line, the panel's number ---- */

struct left { char text[8]; uint16_t colour; };
static struct left time_left(const struct hidden *h)
{
    struct left l = { "", h->playing ? WHITE : GREY_TX };
    uint32_t s = h->len > h->pos ? (h->len - h->pos) / 1000 : 0;
    int late = h->playing && s < 30;      /* blinks */
    if (late)
        l.colour = RED;
    if (!h->loaded)
        strcpy(l.text, "EMPTY");
    else if (!late || !(xm_now_ms() / 500 & 1))
        snprintf(l.text, sizeof(l.text), "-%02u:%02u", s / 60 % 100, s % 60);
    return l;
}

static void number_box(struct px p, int x, int y, int w, int h, int deck, int filled)
{
    char n[2] = { (char)('1' + deck), 0 };
    int face = h > 60 ? NUM_BIG : NUM_SMALL;
    rect(p, x, y, w, h, DECK_565[deck]);
    if (!filled)
        rect(p, x + 2, y + 2, w - 4, h - 4, BLACK);
    label(p, x + (w - width(face, n)) / 2, y + (h - FACE[face].height) / 2, face, n,
          filled ? BLACK : DECK_565[deck]);
}

static void draw_cells(int d, const struct hidden *h)
{
    const struct side *s = &side[d];
    uint32_t st = STATUS(d), key = U32(st + 0x94), bpm = U32(st + 0x54), bars = U32(st + 0x78);
    int deck = d + 2 * s->shown, empty = U32(st + 0x58) == 2 || !U32(st + 0x60);
    struct left l = time_left(h);
    char shows[96], b[24];
    struct px p;
    snprintf(shows, sizeof(shows), "%d %d %u %u %u %s %d %d", deck, empty, key, bpm, bars, l.text, h->playing,
             l.colour);
    if (!pane_open(&cells[d], shows, 0, 49 + SIDE_ROWS * d, 128, LANE_ROWS, Z_CELLS + d, &p))
        return;
    int tall = s->shown ? LOW + GAP : 0, low = s->shown ? 0 : TALL + GAP;
    rect(p, 0, 0, 128, LANE_ROWS, BLACK);
    rect(p, 0, tall, 128, TALL, CELL_BG);
    number_box(p, 0, tall, 40, TALL, deck, 1);
    snprintf(b, sizeof(b), "DECK %d", deck + 1);
    label(p, 48, tall + 5, LABEL, b, WHITE);
    if (empty)
        label(p, 48, tall + 32, TINY, "EMPTY", GREY_TX);
    else if (bpm != 0xffffffffu) {
        snprintf(b, sizeof(b), "%u.%u", bpm / 10, bpm % 10);
        label(p, 48, tall + 42, TIME, b, WHITE);
    }
    if (!empty && bars != 0xffffffffu) {  /* rbp's countdown to the next cue, as it counts */
        unsigned beat = bars & 3 ? bars & 3 : bars ? 4 : 0, bar = bars && !(bars & 3) ? (bars - 4) / 4 : bars / 4;
        snprintf(b, sizeof(b), "%u.%u BARS", bar, beat);
        label(p, 48, tall + 64, TINY, b, WHITE);
    } else
        label(p, 48, tall + 64, TINY, "IN CONTROL", DECK_565[deck]);
    number_box(p, 0, low, 40, LOW, h->deck, 0);
    if (h->loaded) {
        play_mark(p, 50, low + 13, h->playing);
        label(p, 68, low + 13, TIME, l.text, l.colour);
    } else
        label(p, 50, low + 15, TINY, l.text, GREY_TX);
    unlock_px(cells[d].surf);
    if (!empty && key)                    /* rbp's key image */
        ((int (*)(void *, int, int, int))0x129024u)(cells[d].surf, 47, tall + 17,
                                                    *(short *)(0x41d458u + key % 0x53 * 4));
}

static void draw_strip(int d, const struct hidden *h)
{
    const uint8_t *tb = side[d].small;    /* the hidden deck's title block */
    const uint16_t *name = (const uint16_t *)(tb + 0x2a + (F(tb, 4, uint32_t) == 1 ? 0x224 : 0));
    struct left l = time_left(h);
    uint32_t sum = 0;
    char shows[96];
    struct px p;
    for (int i = 0; i < 64 && name[i]; i++)
        sum = sum * 31 + name[i];
    snprintf(shows, sizeof(shows), "%d %d %d %s %x", h->deck, h->loaded, h->playing, l.text, sum);
    if (!pane_open(&strip[d], shows, 402 * d, 277, 398, 27, Z_STRIP + d, &p))
        return;
    rect(p, 0, 0, 398, 27, 0x0861);
    number_box(p, 0, 0, 36, 27, h->deck, 0);
    if (h->loaded) {
        play_mark(p, 46, 6, h->playing);
        label(p, 390 - width(TIME, "-00:00"), 6, TIME, l.text, l.colour);
    } else
        label(p, 46, 8, TINY, l.text, GREY_TX);
    unlock_px(strip[d].surf);
    if (h->loaded)
        title(strip[d].surf, 66, 1, 250, name, h->playing ? 0xffffffff : 0xff9a9a9a);
}

void view_side(int d, int on)
{
    struct px p;
    if (!on) {
        drop(&line[d]);
        drop(&number[d]);
        drop(&cells[d]);
        drop(&strip[d]);
        return;
    }
    struct hidden h = screen_hidden(d);
    int deck = d + 2 * side[d].shown;
    char shows[2] = { (char)('1' + deck), 0 };
    if (pane_open(&line[d], shows, 402 * d, 306, 398, 5, Z_LINE + d, &p)) {
        rect(p, 0, 0, 398, 5, DECK_565[deck]);
        unlock_px(line[d].surf);
    }
    if (pane_open(&number[d], shows, 402 * d, 311, 33, 31, Z_NUMBER + d, &p)) {
        number_box(p, 0, 0, 33, 31, deck, 1);
        unlock_px(number[d].surf);
    }
    if (WAVE_SCREEN) {
        drop(&strip[d]);
        draw_cells(d, &h);
    } else {
        drop(&cells[d]);
        draw_strip(d, &h);
    }
}

/* ---- the waveform rows (GUI thread, inside rbp's frame) ---- */

static uint16_t *low_rows;                /* both hidden decks' rows */

/* lane -> TALL rows further down: the edges as they are, less of the bars between */
static void make_tall(uint16_t *lane, unsigned stride, int at)
{
    for (int i = 0; i < TALL; i++) {
        int r = at ? TALL - 1 - i : i;    /* in place: never over a row still to be read */
        int from = r < MARK_ROWS ? r : r >= TALL - MARK_ROWS ? LANE_ROWS - TALL + r
                 : MARK_ROWS + (r - MARK_ROWS) * (LANE_ROWS - 2 * MARK_ROWS) / (TALL - 2 * MARK_ROWS);
        if (from != at + r)
            memcpy(lane + (at + r) * stride, lane + from * stride, CANVAS_W * 2);
    }
}

static void keep_low(const uint16_t *lane, unsigned stride, uint16_t *to)
{
    for (int r = 0; r < LOW; r++, to += CANVAS_W) {
        const uint32_t *a = (const uint32_t *)(lane + (10 + r * 104 / LOW) * stride);
        for (int i = 0; i < CANVAS_W / 2; i++)          /* half as bright, two pixels at a time */
            ((uint32_t *)to)[i] = a[i] >> 1 & 0x7bef7befu;
    }
}

static void (*detail_orig)(void);

/* rbp's renderer once more, with side d's tables on its hidden deck */
static int draw_hidden(void)
{
    static uint32_t table[NAUX][6];
    static uint32_t none[WAVE_BLOCK / 4];  /* an empty deck: 0 entries, but the pointers behind them are read */
    uint32_t *rbps[NAUX], old[NAUX][5];
    static const uint8_t ST[5] = { 0x5c, 0x60, 0x6c, 0x74, 0x78 };
    struct hidden h[NAUX];
    int any = 0;
    for (int d = 0; d < NAUX; d++) {
        h[d] = screen_hidden(d);
        h[d].loaded &= side[d].entries != 0;
        any |= h[d].loaded;
    }
    if (!any || !TABLE(0))                /* rbp fills the tables in its first frame */
        return 0;
    if (pthread_mutex_trylock(&screen_status_lock) != 0)
        return -1;                       /* reuse the last rows while the UI publishes */
    for (int d = 0; d < NAUX; d++) {
        rbps[d] = TABLE(d);
        memcpy(table[d], rbps[d], sizeof(table[d]));
        table[d][0] = (uint32_t)(uintptr_t)(h[d].loaded ? (void *)side[d].head : (void *)none);
        static uint32_t cues = 1;
        table[d][1] = (uint32_t)(uintptr_t)&cues;
        TABLE(d) = table[d];
        screen_trade_overview(d);
        for (int i = 0; i < 5; i++)
            old[d][i] = U32(STATUS(d) + ST[i]);
        U32(STATUS(d) + 0x5c) = h[d].pos;
        U32(STATUS(d) + 0x60) = h[d].len;
        U32(STATUS(d) + 0x6c) = U32(STATUS(d) + 0x74) = 0;
    }
    xm_view = 1;
    detail_orig();
    xm_view = 0;
    for (int d = 0; d < NAUX; d++) {
        for (int i = 0; i < 5; i++)
            U32(STATUS(d) + ST[i]) = old[d][i];
        screen_trade_overview(d);
        TABLE(d) = rbps[d];
    }
    pthread_mutex_unlock(&screen_status_lock);
    struct px p;
    if (lock_px(CANVAS_SURF, &p)) {
        for (int d = 0; d < NAUX; d++) {
            /* Keep the last row if the render did not reach the requested offset. */
            float zoom = F(0x10f0208u + d * 0x20u, 0x18, float);
            int32_t want = zoom > 0.1f ? (int32_t)(h[d].pos * 0.15f / zoom) : 0;
            int32_t off = (int32_t)F(0x10f0208u + d * 0x20u, 0x0c, uint32_t) - want;
            if (!h[d].loaded)
                memset(low_rows + d * LOW * CANVAS_W, 0, LOW * CANVAS_W * 2);
            else if (off > -24 && off < 24)
                keep_low(p.at + d * SIDE_ROWS * p.stride, p.stride, low_rows + d * LOW * CANVAS_W);
        }
        unlock_px(CANVAS_SURF);
    }
    return 1;
}

static void detail_hook(void)
{
    static uint32_t next_ms, any;
    static int drawn = -1;                /* which decks were hidden then */
    if (!layers_on()) {
        free(low_rows);
        low_rows = 0;
        any = 0;
        drawn = -1;
        detail_orig();
        return;
    }
    if (!low_rows)
        low_rows = calloc(NAUX, LOW * CANVAS_W * 2);
    /* The hidden decks' rows are extra work: at most a fifth of the time, however slow the unit is or
     * how high UI FRAME RATE is set. Between two drawings the last one stays. */
    uint32_t now = xm_now_ms();
    int hiding = side[0].shown | side[1].shown << 1;
    for (int d = 0; low_rows && d < NAUX; d++)    /* rows cached for another deck go blank */
        if (drawn >= 0 && (hiding ^ drawn) >> d & 1)
            memset(low_rows + d * LOW * CANVAS_W, 0, LOW * CANVAS_W * 2);
    if (!low_rows || !CANVAS_SURF)
        any = 0;
    else if (hiding != drawn || (int32_t)(now - next_ms) >= 0) {
        int rendered = draw_hidden();
        if (rendered >= 0) {
            drawn = hiding;
            any = (uint32_t)rendered;
            uint32_t took = xm_now_ms() - now;
            next_ms = now + 5 * took;
        }
    }
    detail_orig();
    struct px p;
    if (!lock_px(CANVAS_SURF, &p))
        return;
    for (int d = 0; d < NAUX; d++) {
        uint16_t *lane = p.at + d * SIDE_ROWS * p.stride;
        int v = side[d].shown;
        make_tall(lane, p.stride, v ? LOW + GAP : 0);
        for (int r = 0; r < LOW + GAP; r++) {
            uint16_t *to = lane + (v ? r : TALL + r) * p.stride;
            int from = v ? r : r - GAP;   /* the gap is between the two */
            if (any && from >= 0 && from < LOW)
                memcpy(to, low_rows + (d * LOW + from) * CANVAS_W, CANVAS_W * 2);
            else
                memset(to, 0, CANVAS_W * 2);
        }
    }
    unlock_px(CANVAS_SURF);
}

int view_init(void)
{
    detail_orig = xm_detour(0x1cd0f8u, 0xe92d4ff0u, 0xed2d8b04u, detail_hook);
    return detail_orig != 0;
}
