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
 * What is added to the screen: view.c.
 *
 * ponytail: a switch copies (about 15 bytes per 1/150 s of track: 0.8 MB for 6 minutes);
 * tracks over 20 minutes lose their waveform when hidden. Trade pointers if that ever matters.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "screen.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


#define FRAME_FN     0x12922cu            /* gui_task: one frame */
#define STATUS_FN    0xe2964u             /* UI cycle: last step for side d's status block */
#define TITLE_FN     0x1ede28u            /* (deck): title block from the loaded track */

/* panel data of side d */
#define WAVE(d)      (0x28d78a0u + (d) * 0x2ee1cu)    /* +0 entries, +8 grid valid, +c beats, +10 {ms, beat} */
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
struct side side[NAUX];
static volatile pthread_t gui;
static volatile int in_frame;
/* shown / owner and the title block: UI and GUI threads (the rest of the data is the GUI's) */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- trading places (GUI thread) ---- */

static void trade_bytes(uint8_t *a, uint8_t *b, uint32_t n)
{
    uint8_t tmp[1024];                    /* on the stack: GUI and UI threads */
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
    if (!s->head && !(s->head = calloc(1, WAVE_BLOCK))) {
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
        for (int i = 0; i < 3; i++) {
            uint8_t *p = n < most ? realloc(s->arr[i], n * W[i]) : 0;
            if (p)
                s->arr[i] = p;
            F(s->head, WAVE_HEAD + 4 * i, uint8_t *) = s->arr[i];         /* as rbp's own block */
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
    for (int i = 0; i < 3; i++)
        drop((void **)(uintptr_t)(SURF[i] + d * 4));
}

void screen_trade_overview(int d)
{
    uint8_t *p = side[d].small;
    for (int i = 0; i < NSMALL; p += SMALL[i++].size)
        if (i == OVERVIEW || i == LENGTH)
            trade_bytes((uint8_t *)(uintptr_t)(SMALL[i].addr + d * SMALL[i].stride), p, SMALL[i].size);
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
static int other_owner(int d) { return (side[d].shown ^ side[d].taking) != side[d].owner; }
/* Between the press and the load, new flags are for the next owner: leave them */
static int claimed(int d)
{
    return d >= 0 && d < NAUX && layers_loading(d) >= 0 && layers_loading(d) != side[d].owner;
}

typedef int (*flag_fn)(int);
static flag_fn new_wave, no_wave, new_over, no_over, new_cues, no_cues, new_grid;
static int keep_back(int d) { return on_gui_frame(d) && (other_owner(d) || claimed(d)); }
/*
 * rbp raises "nothing any more" when a load starts and "something new" when its data is there. It
 * looks at them in the opposite order, which is fine as long as it looks often. Kept back, both
 * can be waiting: then the new data is the later one and the other is void.
 */
#define FLAG(i) (((volatile uint32_t *)(uintptr_t)0x17d92a8u)[i])
enum { NEW_OVER = 0x556, NEW_CUES = 0x558, NO_OVER = 0x55a, NO_CUES = 0x55c, NO_WAVE = 0x55e, NEW_WAVE = 0x560 };
#define NEW_GRID(d) U32(0x17f3288u + (d) * 0x186c4u)
static int arrived(int d)
{
    return FLAG(NEW_OVER + d) == 1 || FLAG(NEW_CUES + d) == 1 || FLAG(NEW_WAVE + d) == 1 || NEW_GRID(d) == 1;
}
static int take(int d, flag_fn fresh, int no_flag)
{
    if (keep_back(d) || !fresh(d))
        return 0;
    if (on_gui_frame(d))
        FLAG(no_flag + d) = 0;
    return 1;
}
static int new_wave_hook(int d) { return take(d, new_wave, NO_WAVE); }
static int new_over_hook(int d) { return take(d, new_over, NO_OVER); }
static int new_cues_hook(int d) { return take(d, new_cues, NO_CUES); }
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

int screen_owner(int d) { return side[d].owner; }
/* Deck 3 / 4 was unloaded: nothing of its track stays */
void screen_unload(int d) { side[d].forget = 1; }
/* The load starts: rbp fills the side's data for layer l from now on */
void screen_load(int d, int l)
{
    side[d].owner = l;
    __sync_synchronize();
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

pthread_mutex_t screen_status_lock = PTHREAD_MUTEX_INITIALIZER;

/* The stock UI publishes both status blocks after status_hook returns. */
static void (*publish_status_orig)(void);
static void publish_status_hook(void)
{
    pthread_mutex_lock(&screen_status_lock);
    publish_status_orig();
    pthread_mutex_unlock(&screen_status_lock);
}

static uint32_t (*status_orig)(int, char *);
static uint32_t status_hook(int d, char *st)
{
    uint32_t r = status_orig(d, st), now = xm_now_ms();
    if (d < 0 || d >= NAUX)
        return r;
    layers_cycle(d);
#define S(off) F(st, off, uint32_t)
    struct side *s = &side[d];
    pthread_mutex_lock(&lock);
    if (s->title_dirty && !s->taking && !claimed(d)) {
        uint8_t *live = (uint8_t *)(uintptr_t)(SMALL[TITLE].addr + d * SMALL[TITLE].stride);
        s->title_dirty = 0;
        if (s->shown != s->owner)         /* into the hidden deck's copy (the first one in small) */
            trade_bytes(live, s->small, SMALL[TITLE].size);
        title_orig(d);
        if (s->shown != s->owner)
            trade_bytes(live, s->small, SMALL[TITLE].size);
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
        S(0x28) = 1;                      /* BPM box: plain. 3 = MASTER, which only deck 1 / 2 can be */
        S(0x50) = (uint32_t)(int)((rate - 1.0f) * 10000.0f + (rate < 1 ? -0.5f : 0.5f));
        if (!s->taking)                   /* else the grid in place is the other deck's */
            s->t[1].bpm = on ? grid_bpm(d, pos) : 0;
    } else
        len = s->t[0].len;
    S(0x58) = on ? 0 : 2;                 /* time: shown, dashes */
    S(0x5c) = on ? pos : 0;
    S(0x60) = len;
    S(0x68) = !on || !len ? 0 : pos < len ? (uint32_t)(pos * 300ull / len) + 1 : 300;     /* overview */
    S(0x6c) = S(0x74) = 0;                /* cached part, end warning: the loader's track's */
    S(0x78) = 0xffffffffu;                /* bars to the next cue: likewise */
    S(0x4c) = on ? s->t[v].track : 0xffffffffu;
    S(0x94) = on ? s->t[v].key : 0;
    S(0x54) = s->t[v].bpm > 0 ? (uint32_t)(s->t[v].bpm * rate + 0.5f) : 0xffffffffu;
    return r;
#undef S
}

struct hidden screen_hidden(int d)
{
    const struct side *s = &side[d];
    struct hidden h = { .deck = d + 2 * !s->shown };
    if (!s->shown) {
        h.loaded = aux_position(d, &h.pos, &h.len);
        h.playing = h.loaded && aux_playing(d);
    } else {
        h.len = s->t[0].len;
        h.loaded = h.len != 0;
        h.pos = h.loaded ? engine_ms(d) : 0;
        h.playing = h.loaded && xm_now_ms() - s->moved_ms < 300;
    }
    return h;
}

/* xm_playhead */
static uint32_t shown_playhead(int d, uint32_t stock_ms)
{
    uint32_t pos, len;
    if (side[d].shown)
        return aux_position(d, &pos, &len) ? pos : 0;
    return side[d].owner ? engine_ms(d) : stock_ms;
}

/* What the panel says instead of a waveform: 0, or a message such as "Not Loaded." */
#define NOT_LOADED 0x7d
static int (*message_orig)(int);
static int message_hook(int d)
{
    int m = message_orig(d);
    uint32_t pos, len;
    if (!on_gui_frame(d) || (!side[d].shown && !side[d].owner))
        return m;
    if (side[d].shown ? aux_position(d, &pos, &len) : side[d].t[0].len != 0)
        return m == NOT_LOADED ? 0 : m;
    return m ? m : NOT_LOADED;
}

/* For the test harness: what each deck holds on screen */
void screen_stat(void)
{
    for (int k = 0; k < 2 * NAUX; k++) {
        int d = k % NAUX, l = k / NAUX;
        const char *tb = side[d].shown == l ? (const char *)(uintptr_t)(SMALL[TITLE].addr + d * 0x450u)
                                           : (const char *)side[d].small;
        const uint16_t *t = (const uint16_t *)(tb + 0x2a + (F(tb, 4, uint32_t) == 1 ? 0x224 : 0));
        char name[40];
        int n = 0;
        for (; n < 39 && t[n]; n++)
            name[n] = t[n] < 128 ? (char)t[n] : '?';
        name[n] = 0;
        xm_log("screen deck %d: [%s] wave %u shown %d owner %d", k + 1, name,
               side[d].shown == l ? (unsigned)U32(WAVE(d)) : (unsigned)side[d].entries, side[d].shown == l,
               side[d].owner == l);
    }
    xm_log("messages %x %x, waveform screen %d", (unsigned)U32(0x17f3254), (unsigned)U32(0x17f3260),
           (int)U32(0x10f0284));
}

/* ---- one frame ---- */

static void trade(int d, int l, int taking)
{
    pthread_mutex_lock(&lock);
    trade_small(&side[d], d);
    side[d].shown = l;
    side[d].taking = taking;
    pthread_mutex_unlock(&lock);
    trade_wave(&side[d], d);
}

static void show_layer(int d, int l)
{
    if (side[d].shown == l)
        return;
    trade(d, l, 0);
    drop_surfaces(d);
}

/*
 * A frame takes new data first and draws then. When the deck it is for is hidden, its data is put
 * in place for the first part only (after_data_hook), so the screen never shows it.
 */
static void taken(void)
{
    for (int d = 0; d < NAUX; d++)
        if (side[d].taking)
            trade(d, side[d].shown, 0);
}
static void (*after_data_orig)(int);
static void after_data_hook(int ms)
{
    taken();
    after_data_orig(ms);
}

static void *(*frame_orig)(void);
static void *frame_hook(void)
{
    if (in_frame)                         /* rbp draws a frame from inside one */
        return frame_orig();
    gui = pthread_self();
    for (int d = 0; d < NAUX; d++) {
        struct side *s = &side[d];
        uint32_t now = xm_now_ms();
        if (s->forget) {
            s->forget = 0;
            show_layer(d, 0);             /* deck 3 / 4's data is the copy now */
            memset(s->small, 0, sizeof(s->small));
            forget_wave(s);
        }
        show_layer(d, layers_visible(d));
        view_side(d, layers_on());
        /* not each frame: rbp may raise the waveform's flag before it can hand it over */
        if (s->shown != s->owner && !claimed(d) && arrived(d) && now - s->take_ms > 250) {
            s->take_ms = now;
            trade(d, s->shown, 1);
        }
    }
    in_frame = 1;
    void *r = frame_orig();
    in_frame = 0;
    taken();                              /* should the frame have ended before that */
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
        { 0xe49ac, 0xe92d41f0, 0xe3a00000, (void *)publish_status_hook, &publish_status_orig },
        { 0xe17a4, 0xe92d45f0, 0xe24dd00c, (void *)message_hook, &message_orig },
        { 0x24b6f0, 0xe92d4010, 0xe1a04000, (void *)view_state_hook, &view_state_orig },
        { 0x1655b0, 0xe92d45f0, 0xe1a07000, (void *)after_data_hook, &after_data_orig },
        { FRAME_FN, 0xe30c1c34, 0xe340117e, (void *)frame_hook, &frame_orig },
    };
    for (unsigned i = 0; i < sizeof(H) / sizeof(H[0]); i++)      /* all or nothing */
        if (!xm_expect32(H[i].at, H[i].w0) || !xm_expect32(H[i].at + 4, H[i].w1))
            return 0;
    for (unsigned i = 0; i < sizeof(H) / sizeof(H[0]); i++)
        if (!(*(void **)H[i].orig = xm_detour(H[i].at, H[i].w0, H[i].w1, H[i].hook)))
            return 0;
    xm_playhead = shown_playhead;
    return view_init();
}
