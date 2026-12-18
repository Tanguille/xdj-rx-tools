/*
 * fourdeck mod (EXPERIMENT): the screen in 4 DECK MODE.
 *
 * rbp has one set of panel data per side (title, waveforms, beat grid, cue marks) and fills it
 * for the last track LOADed on that side, deck 3 / 4 included. So:
 * - shown[d]: the layer the side shows. On a switch, at the start of a GUI frame, the side's
 *   panel data trades places with the copy kept for the other layer.
 * - owner[d]: the layer rbp's loader fills (the last LOAD). While the other layer is shown, the
 *   loader's "new data" flags are kept back; rbp picks the data up once its layer is shown.
 * - The status block (time, tempo, BPM, deck number) is corrected after rbp builds it.
 * - The right end of each title bar shows the side's hidden deck: number, playing, time left
 *   (blinks under 30 s). A line above the panel has the colour of the deck it shows.
 *
 * ponytail: a switch copies (about 15 bytes per 1/150 s of track: 0.8 MB for 6 minutes);
 * tracks over 20 minutes lose their waveform when hidden. Trade pointers if that ever matters.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "fourdeck.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define U32(a)       (*(volatile uint32_t *)(uintptr_t)(a))

#define FRAME_FN     0x12922cu            /* gui_task: one frame */
#define STATUS_FN    0xe2964u             /* UI cycle: last step for side d's status block */
#define TITLE_FN     0x1ede28u            /* (deck): title block from the loaded track */

/* panel data of side d */
#define WAVE(d)      (0x28d78a0u + (d) * 0x2ee1cu)    /* +0 entries, +8 grid valid, +c beats, +10 {ms, beat} */
#define MAX_BEATS    24000u
#define WAVE_HEAD    (0x10 + 8 * MAX_BEATS)           /* then pointers to the three arrays below */
#define MARKS(d)     (0x18a4518u + (d) * 0x62e080u)   /* 12 bytes per entry: cue marks */
#define BEATS(d)     (0x27cfde0u + (d) * 540000u)     /* 1 per entry: beat marks */
#define BARS(d)      F(WAVE(d), 0x2ee18, char *)      /* 2 per entry: height, colour */
#define MAX_ENTRIES  180000u                          /* 20 minutes */
enum { TITLE, OVERVIEW, CUES, OVERVIEW_CUES, LENGTH, OVERVIEW_OK, CUES_OK, NSMALL };
static const struct { uint32_t addr, stride, size; } SMALL[NSMALL] = {
    [TITLE] = { 0x17ef364, 0x450, 0x450 },                /* and the panel's colour */
    [OVERVIEW] = { 0x18a2ee4, 900, 900 },
    [CUES] = { 0x18a35ec, 0x140, 0x140 },
    [OVERVIEW_CUES] = { 0x18a386c, 0x650, 0x650 },
    [LENGTH] = { 0x18a4510, 4, 4 },                       /* ms */
    [OVERVIEW_OK] = { 0x10829d8, 4, 4 },                  /* valid flags */
    [CUES_OK] = { 0x10829e0, 4, 4 },
};
#define SMALL_MAX 0x1000

static struct side {
    volatile int shown, owner, title_dirty;
    volatile uint32_t claim_ms;           /* LOAD pressed for the other layer, not started yet */
    volatile int flush, forget;           /* for the next frame, see frame_hook */
    uint8_t small[SMALL_MAX];             /* the hidden layer's copy */
    uint8_t *head, *arr[3];               /* head, then MARKS, BEATS, BARS */
    uint32_t entries;
    /* status fields that belong to the track, per layer */
    struct { uint32_t track, key, len; float bpm; } t[2];
    uint32_t pos, moved_ms;               /* stock deck: position, last time it changed */
} side[NAUX];
static volatile pthread_t gui;
static volatile int in_frame;
/* shown / owner and the title block: UI and GUI threads (the rest of the data is the GUI's) */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- trading places (GUI thread) ---- */

static void trade_bytes(uint8_t *a, uint8_t *b, uint32_t n)
{
    static uint8_t tmp[4096];
    while (n) {
        uint32_t k = n < sizeof(tmp) ? n : sizeof(tmp);
        memcpy(tmp, a, k);
        memcpy(a, b, k);
        memcpy(b, tmp, k);
        a += k;
        b += k;
        n -= k;
    }
}

static void trade_small(struct side *s, int d)
{
    uint8_t *p = s->small;
    for (unsigned i = 0; i < NSMALL; i++) {
        trade_bytes((uint8_t *)(uintptr_t)(SMALL[i].addr + d * SMALL[i].stride), p, SMALL[i].size);
        p += SMALL[i].size;
    }
}

static void forget_wave(struct side *s)
{
    free(s->head);
    s->head = 0;
    for (int i = 0; i < 3; i++) {
        free(s->arr[i]);
        s->arr[i] = 0;
    }
    s->entries = 0;
}

/* In place: a few MB is all the memory there is */
static void trade_wave(struct side *s, int d)
{
    static const uint8_t W[3] = { 12, 1, 2 };
    uint8_t *live = (uint8_t *)(uintptr_t)WAVE(d);
    uint8_t *to[3] = { (uint8_t *)(uintptr_t)MARKS(d), (uint8_t *)(uintptr_t)BEATS(d), (uint8_t *)BARS(d) };
    uint32_t n = U32(WAVE(d)), m = s->entries;
    if (!s->head && !(s->head = calloc(1, WAVE_HEAD))) {
        U32(WAVE(d)) = U32(WAVE(d) + 8) = U32(WAVE(d) + 0xc) = 0;
        return;
    }
    if (!m)                               /* nothing kept (or it was unloaded) */
        memset(s->head, 0, 16);
    if (n > MAX_ENTRIES)
        n = 0;
    uint32_t most = n > m ? n : m;
    for (int i = 0; i < 3 && most > m; i++) {
        uint8_t *p = realloc(s->arr[i], most * W[i]);
        if (p)
            s->arr[i] = p;
        else
            most = m, n = 0;              /* keeps what it has; the live one is lost */
    }
    uint32_t beats = F(live, 0xc, uint32_t), kept = F(s->head, 0xc, uint32_t);
    if (kept > beats)
        beats = kept;
    trade_bytes(live, s->head, 0x10 + 8 * (beats < MAX_BEATS ? beats : MAX_BEATS));
    for (int i = 0; i < 3; i++)
        trade_bytes(to[i], s->arr[i], most * W[i]);
    s->entries = n;
    if (!n)
        forget_wave(s);
    else
        for (int i = 0; i < 3 && n < most; i++) {
            uint8_t *p = realloc(s->arr[i], n * W[i]);
            if (p)
                s->arr[i] = p;
        }
}

/* Destroy a surface */
static void drop(void **s)
{
    if (*s && !((int (*)(void *))0x13d7e0u)(*s))
        *s = 0;
}

/* rbp draws these only when it creates them */
static void drop_surfaces(int d)
{
    static const uint32_t SURF[] = { 0x123cd60, 0x123cd78, 0x123cd80 };
    for (int i = 0; i < 3; i++) {
        void **s = (void **)(uintptr_t)(SURF[i] + d * 4);
        if (*s && !((int (*)(void *))0x13d7e0u)(*s))
            *s = 0;
    }
}

/* ---- the loader's flags ---- */

/*
 * Each is "take the flag": 1 once when there is something new. They are also called outside the
 * frame, to throw old data away: that always runs.
 */
static int on_gui_frame(int d)
{
    return in_frame && pthread_equal(pthread_self(), gui) && d >= 0 && d < NAUX;
}
static int other_owner(int d) { return side[d].shown != side[d].owner; }
/* Between the press and the load, new flags are for the next owner: leave them */
static int claimed(int d) { return d >= 0 && d < NAUX && load_recent(side[d].claim_ms); }

typedef int (*flag_fn)(int);
static flag_fn new_wave, no_wave, new_over, no_over, new_cues, no_cues, new_grid;
static int keep_back(int d) { return on_gui_frame(d) && (other_owner(d) || claimed(d)); }
static int new_wave_hook(int d) { return keep_back(d) ? 0 : new_wave(d); }
static int new_over_hook(int d) { return keep_back(d) ? 0 : new_over(d); }
static int new_cues_hook(int d) { return keep_back(d) ? 0 : new_cues(d); }
static int new_grid_hook(int d) { return keep_back(d) ? 0 : new_grid(d); }

/* "Nothing loaded any more" is for the loader's layer. 0: no, 1: for the one shown, 2: empty the
 * hidden copy instead */
static int gone(int d, flag_fn flag)
{
    if (on_gui_frame(d) && claimed(d))
        return 0;
    int r = flag(d);
    return r && on_gui_frame(d) && other_owner(d) ? 2 : r;
}
static void clear_copy(int d, unsigned i)
{
    uint8_t *p = side[d].small;
    for (unsigned j = 0; j < i; j++)
        p += SMALL[j].size;
    memset(p, 0, SMALL[i].size);
}
static int no_wave_hook(int d)
{
    int r = gone(d, no_wave);
    if (r == 2)
        side[d].entries = 0;
    return r == 1;
}
static int no_over_hook(int d)
{
    int r = gone(d, no_over);
    if (r == 2)
        clear_copy(d, OVERVIEW_OK);
    return r == 1;
}
static int no_cues_hook(int d)
{
    int r = gone(d, no_cues);
    if (r == 2) {
        clear_copy(d, CUES);
        clear_copy(d, LENGTH);
        clear_copy(d, CUES_OK);
    }
    return r == 1;
}

static void (*title_orig)(int);
static void title_hook(int d)
{
    pthread_mutex_lock(&lock);
    if (d >= 0 && d < NAUX && (side[d].shown != side[d].owner || claimed(d)))
        side[d].title_dirty = 1;
    else
        title_orig(d);
    pthread_mutex_unlock(&lock);
}

/* LOAD pressed for layer l; it may come to nothing (a folder, an empty list) */
void screen_press(int d, int l)
{
    struct side *s = &side[d];
    if (s->owner != l && s->shown != s->owner) {          /* this LOAD makes rbp drop what we hold */
        s->flush = 1;                                     /* back: let the owner have it first */
        for (int i = 0; i < 30 && s->flush; i++)
            usleep(5000);
        s->flush = 0;
    }
    s->claim_ms = s->owner != l ? xm_now_ms() | 1 : 0;
}
int screen_owner(int d) { return side[d].owner; }
/* Deck 3 / 4 was unloaded: nothing of its track stays */
void screen_unload(int d) { side[d].forget = 1; }
/* The load starts: rbp fills the side's data for layer l from now on */
void screen_load(int d, int l)
{
    side[d].owner = l;
    __sync_synchronize();
    side[d].claim_ms = 0;
}

/* ---- status block (UI thread) ---- */

/* Tempo (BPM x 10) of the shown track around ms, from its beat grid; 0 without one */
static float grid_bpm(int d, uint32_t ms)
{
    const uint32_t *g = (const uint32_t *)(uintptr_t)WAVE(d);
    uint32_t n = g[3], lo = 0, hi = n;
    if (g[2] != 1 || n < 2 || n > 23999)
        return 0;
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        if (g[4 + 2 * m] <= ms)
            lo = m + 1;
        else
            hi = m;
    }
    uint32_t a = lo > 16 ? lo - 16 : 0, b = a + 32 < n ? a + 32 : n - 1;
    uint32_t t = g[4 + 2 * b] - g[4 + 2 * a];
    return t && b > a ? (b - a) * 600000.0f / t : 0;
}

/* Deck 1 / 2's position from the engine: the UI's own restarts at 0 for a LOAD on deck 3 / 4 */
static uint32_t engine_ms(int d)
{
    return PLAYENGINE ? ((uint32_t (*)(void *, int))0x44150u)(PLAYENGINE, d) : 0;
}

static uint32_t (*status_orig)(int, char *);
static uint32_t status_hook(int d, char *st)
{
    uint32_t r = status_orig(d, st), now = xm_now_ms();
    if (d < 0 || d >= NAUX)
        return r;
#define S(off) F(st, off, uint32_t)
    struct side *s = &side[d];
    pthread_mutex_lock(&lock);
    if (s->title_dirty && s->shown == s->owner && !claimed(d)) {
        s->title_dirty = 0;
        title_orig(d);
    }
    pthread_mutex_unlock(&lock);
    int v = s->shown, o = s->owner;
    uint32_t pos = o ? engine_ms(d) : S(0x5c), len = 0;
    if (pos != s->pos) {
        s->pos = pos;
        s->moved_ms = now;
    }
    /* rbp's own fields: the loader's track, at the stock deck's tempo */
    float rate = 1.0f + (int)S(0x50) / 10000.0f;
    if (!claimed(d)) {                    /* else they may be the next track's already */
        s->t[o].track = S(0x4c);
        s->t[o].key = S(0x94);
        s->t[o].bpm = (int)S(0x54) > 0 && rate > 0.01f ? (int)S(0x54) / rate : 0;
        if (!o)
            s->t[0].len = S(0x60);
    }
    if (!v && !o)
        return r;
    int on = 1;
    if (v) {
        on = aux_position(d, &pos, &len);
        rate = aux_rate(d);
        S(0x44) = 5 + d;                  /* DECK3 / DECK4 (3 and 4 are link players) */
        S(0x50) = (uint32_t)(int)((rate - 1.0f) * 10000.0f + (rate < 1 ? -0.5f : 0.5f));
        s->t[1].bpm = on ? grid_bpm(d, pos) : 0;
    } else
        len = s->t[0].len;
    S(0x58) = on ? 0 : 2;                 /* time: shown, dashes */
    S(0x5c) = on ? pos : 0;
    S(0x60) = len;
    S(0x68) = !on || !len ? 0 : pos < len ? (uint32_t)(pos * 300ull / len) + 1 : 300;     /* overview */
    S(0x6c) = S(0x74) = 0;                /* cached part, end warning: the loader's track's */
    S(0x4c) = on ? s->t[v].track : 0xffffffffu;
    S(0x94) = on ? s->t[v].key : 0;
    S(0x54) = s->t[v].bpm > 0 ? (uint32_t)(s->t[v].bpm * rate + 0.5f) : 0xffffffffu;
    return r;
#undef S
}

/* xm_playhead: the shown deck's position */
static uint32_t shown_playhead(int d, uint32_t stock_ms)
{
    uint32_t pos, len;
    if (side[d].shown)
        return aux_position(d, &pos, &len) ? pos : 0;
    return side[d].owner ? engine_ms(d) : stock_ms;
}

/* ---- the hidden deck's box, the colour line (GUI thread) ---- */

#define BOX_W 134
#define BOX_H 26
#define LINE_W 396
#define LINE_H 4
static void *box[NAUX], *line[NAUX];
static char box_text[NAUX][64];
static int line_deck[NAUX];
static const uint16_t DECK_565[4] = { 0xfc63, 0x2d5f, 0xea7a, 0x4e89 };   /* orange blue pink green */

/* z is also the surface's id: 0x2c-0x2f are free (0x45 is a list's scrollbar, 0x40 up windows) */
static void *surface(void **s, int x, int y, int w, int h, int z)
{
    uint32_t desc[16] = { 0 };
    if (*s)
        return *s;
    desc[2] = (uint32_t)w | (uint32_t)h << 16;
    desc[3] = 9;                          /* RGB565 */
    desc[5] = (uint32_t)z;
    desc[7] = (uint32_t)x;
    desc[8] = (uint32_t)y;
    if (((int (*)(void **, void *))0x13d484u)(s, desc)) {
        if (*s)                           /* it may fail with the surface half made */
            ((int (*)(void *))0x13d7e0u)(*s);
        return *s = 0;
    }
    ((int (*)(void *, int, int))0x13b46cu)(*s, 1, 8);
    ((int (*)(void *, int, int))0x13b46cu)(*s, 1, 1);
    return *s;
}

static void rect(uint16_t *px, unsigned stride, int x, int y, int w, int h, uint16_t c)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            px[j * stride + i] = c;
}

static uint16_t *lock_px(void *s, unsigned *stride)
{
    uint16_t *px = 0;
    unsigned pitch = 0;
    if (((int (*)(void *, uint16_t **, unsigned *))0x13ca98u)(s, &px, &pitch))
        return 0;
    *stride = pitch / 2;
    return px;
}
static void unlock_px(void *s) { ((int (*)(void *))0x13cb00u)(s); }

static int text_width(const uint16_t *t, int n)
{
    return ((int (*)(int, const uint16_t *, int))0x129118u)(0, t, n);
}

/* rbp's normal 24 px text; the colour is 0xAABBGGRR */
static void text(void *s, int x, int y, const char *from, uint32_t abgr)
{
    uint16_t t[16];
    int n = 0;
    for (; from[n] && n < 15; n++)
        t[n] = (uint8_t)from[n];
    t[n] = 0;
    char *f = ((char *(*)(int, int))0x1661fcu)(0, ((int (*)(void))0x16c65cu)());
    void *font = ((void *(*)(int))0x166214u)(F(f, 12, int));
    if (x < 0)                            /* right-aligned at -x */
        x = -x - text_width(t, n);
    else
        text_width(t, n);                 /* also sets the font's size */
    ((int (*)(void *, int, uint32_t))0x13b4d0u)(s, 1, abgr);
    ((int (*)(void *, void *, const uint16_t *, uint32_t, int, uint32_t, int, int, int, uint32_t,
              uint32_t))0x13d0f0u)(s, font, t, (uint32_t)n | (uint32_t)F(f, 6, uint8_t) << 16, 0,
                                   F(f, 8, uint32_t), 0, x, y, 0x11, U32(0x463020));
}

static void hidden_deck(int d, int on)
{
    struct side *s = &side[d];
    unsigned stride;
    uint16_t *px;
    if (!on) {
        drop(&box[d]);
        drop(&line[d]);
        return;
    }
    int shown = d + 2 * s->shown, hid = !s->shown, deck = d + 2 * hid, loaded, playing;
    if ((!line[d] || line_deck[d] != shown) && surface(&line[d], 1 + 401 * d, 306, LINE_W, LINE_H, 0x2c + d)
        && (px = lock_px(line[d], &stride))) {
        rect(px, stride, 0, 0, LINE_W, LINE_H, DECK_565[shown]);
        unlock_px(line[d]);
        line_deck[d] = shown;
    }
    uint32_t pos = 0, len = 0, now = xm_now_ms();
    if (hid) {
        loaded = aux_position(d, &pos, &len);
        playing = loaded && aux_playing(d);
    } else {
        pos = s->pos;
        len = s->t[0].len;
        loaded = len != 0;
        playing = loaded && now - s->moved_ms < 300;
    }
    uint32_t left = len > pos ? (len - pos) / 1000 : 0;
    int late = playing && left < 30, dark = late && (now / 500 & 1);
    char want[64], b[16];
    snprintf(want, sizeof(want), "%d %d %d %u %d", deck, loaded, playing, left, dark);
    if (box[d] && !strcmp(want, box_text[d]))
        return;
    if (!surface(&box[d], 262 + 401 * d, 314, BOX_W, BOX_H, 0x2e + d) || !(px = lock_px(box[d], &stride)))
        return;
    strcpy(box_text[d], want);
    rect(px, stride, 0, 0, BOX_W, BOX_H, 0x0861);
    rect(px, stride, 0, 0, 24, BOX_H, DECK_565[deck]);
    if (playing)                          /* triangle */
        for (int i = 0; i < 12; i++)
            rect(px, stride, 31 + i, 6 + i / 2, 1, 14 - i / 2 * 2, 0x3726);
    else if (loaded) {
        rect(px, stride, 31, 7, 4, 12, 0x8c51);
        rect(px, stride, 38, 7, 4, 12, 0x8c51);
    }
    unlock_px(box[d]);
    b[0] = (char)('1' + deck);
    b[1] = 0;
    text(box[d], 5, 0, b, 0xff000000);
    if (!loaded)
        text(box[d], -(BOX_W - 4), 0, "empty", 0xff8a8a8a);
    else if (!dark) {
        snprintf(b, sizeof(b), "-%02u:%02u", left / 60 % 100, left % 60);
        text(box[d], -(BOX_W - 4), 0, b, !playing ? 0xff8a8a8a : late ? 0xff3030ff : 0xffffffff);
    }
}

/* ---- one frame ---- */

static void show_layer(int d, int l)
{
    struct side *s = &side[d];
    if (s->shown == l)
        return;
    pthread_mutex_lock(&lock);
    trade_small(s, d);
    s->shown = l;
    pthread_mutex_unlock(&lock);
    trade_wave(s, d);
    drop_surfaces(d);
}

static void *(*frame_orig)(void);
static void *frame_hook(void)
{
    if (in_frame)                         /* rbp draws a frame from inside one */
        return frame_orig();
    gui = pthread_self();
    int flushing = 0;
    for (int d = 0; d < NAUX; d++) {
        struct side *s = &side[d];
        if (s->forget) {
            s->forget = 0;
            show_layer(d, 0);             /* deck 3 / 4's data is the copy now */
            memset(s->small, 0, sizeof(s->small));
            forget_wave(s);
        }
        show_layer(d, layers_visible(d));
        if (s->flush) {                   /* one frame with the owner's layer; the UI thread waits */
            flushing |= 1 << d;
            show_layer(d, s->owner);
            if (s->title_dirty) {
                s->title_dirty = 0;
                title_orig(d);
            }
        }
        hidden_deck(d, layers_on());
    }
    in_frame = 1;
    void *r = frame_orig();
    in_frame = 0;
    for (int d = 0; d < NAUX; d++)
        if (flushing & 1 << d) {
            show_layer(d, layers_visible(d));
            side[d].flush = 0;
        }
    return r;
}

/*
 * rbp crashed here twice at power-on in a slow emulator (write to 0 + 0xe4 at 0x24b700): a
 * callback that stores a state in a view the UI has not created yet. Skip it then.
 */
static void (*view_state_orig)(int);
static void view_state_hook(int state)
{
    char *ui = *(char **)0x123e568u;
    if (ui && F(ui, 0xd0, void *))
        view_state_orig(state);
    else
        xm_log("start-up: view state %d before its view, skipped", state);
}

int screen_init(void)
{
    static const struct { uint32_t at, w0, w1; void *hook; void *orig; } H[] = {
        { 0xe1e1c, 0xe92d47f0, 0xe24dd008, (void *)new_wave_hook, &new_wave },
        { 0xe202c, 0xe92d4070, 0xe1a05000, (void *)no_wave_hook, &no_wave },
        { 0x1776fc, 0xe92d4038, 0xe1a04000, (void *)new_over_hook, &new_over },
        { 0x17773c, 0xe92d4038, 0xe1a04000, (void *)no_over_hook, &no_over },
        { 0x1774c4, 0xe92d4038, 0xe1a04000, (void *)new_cues_hook, &new_cues },
        { 0x177504, 0xe92d4038, 0xe1a04000, (void *)no_cues_hook, &no_cues },
        { 0xe2104, 0xe92d4038, 0xe1a04000, (void *)new_grid_hook, &new_grid },
        { TITLE_FN, 0xe92d47f0, 0xe1a04000, (void *)title_hook, &title_orig },
        { STATUS_FN, 0xe92d41f0, 0xe1a04000, (void *)status_hook, &status_orig },
        { 0x24b6f0, 0xe92d4010, 0xe1a04000, (void *)view_state_hook, &view_state_orig },
        { FRAME_FN, 0xe30c1c34, 0xe340117e, (void *)frame_hook, &frame_orig },
    };
    for (unsigned i = 0; i < sizeof(H) / sizeof(H[0]); i++)      /* all or nothing */
        if (!xm_expect32(H[i].at, H[i].w0) || !xm_expect32(H[i].at + 4, H[i].w1))
            return 0;
    for (unsigned i = 0; i < sizeof(H) / sizeof(H[0]); i++)
        if (!(*(void **)H[i].orig = xm_detour(H[i].at, H[i].w0, H[i].w1, H[i].hook)))
            return 0;
    xm_playhead = shown_playhead;
    return 1;
}
