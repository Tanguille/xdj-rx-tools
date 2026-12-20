/*
 * fourdeck mod (EXPERIMENT): the front DECK <-> LINE/PHONO switches as layer switches.
 *
 * UTILITY > 4 DECK MODE = OFF (default: the switches select the input, as stock) / ON. With it
 * on, switch N at LINE makes deck N's controls drive deck N+2 while deck N plays on, and back;
 * the channel stays routed to its deck, so the rear inputs are not reachable in this mode.
 *
 * - Every panel event passes KeyManager slot +0x1c once on the UI thread (0x2a4e84): that
 *   vtable slot is ours. KeyEvent: +8 code, +0xa deck, +0xb.0-3 state (0 press, 2 release,
 *   4 absolute), +0xc int, +0x10 float.
 * - Decks 3/4 each get their own instance of rbp's MixerChannel (trim, EQ, fader with the
 *   stock curves, crossfader, cue), so all four decks keep their own mixer settings. They are
 *   not in the mixer's lists: we run them just before the master sum and add their outputs to
 *   the channel strip's.
 * - Pickup: after a switch, a fader or knob does nothing until it reaches the value stored for
 *   the deck it now controls, so no switch makes a level or the tempo jump.
 * - A button's release goes to the deck that got its press.
 *
 * - LOAD goes to the deck that was visible when LOAD was pressed.
 * - Mode OFF unloads decks 3 / 4, USB STOP those playing from that stick: their files close,
 *   so it can unmount.
 *
 * Until deck 1 / 2 loads again after a LOAD on deck 3 / 4, rbp's cue functions hold deck 3's /
 * 4's track, so on that side the keys that store or recall cues (pads, MEMORY, DELETE, CALL) are
 * blocked: they would write to or jump to the wrong track. Aux decks have no loops, hot cues,
 * jog, sync or key lock. The screen: screen.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "fourdeck.h"
#include "mix.h"

#include <string.h>

#define EVENT_SLOT   0x426cecu            /* KeyManager vtable word -> */
#define EVENT_FN     0x2a4e84u            /* void (KeyManager *, KeyEvent *) */
#define MIXER        (*(void **)0x107a1b0u)
#define STRIP(ch)    ((*(void ***)MIXER)[ch])      /* MixerEngine's first vector: input strips */
#define MASTER_FN    0x66328u             /* MasterOutChannel render: sums the strips' +0x20 */
#define LOAD_FN      0x50cc4u             /* DjEngineIF::load(this, deck, PathInfo *) */
#define HAS_TRACK_FN 0x50fb8u             /* DjEngineIF: (this, deck): a track is loaded */
#define MUTE_FN      0x51b60u             /* DjEngineIF: (this, deck, 1) mutes a deck while it loads */
#define PLAYER(d)    (F(PLAYENGINE, 0xc, void **)[d])

#define STRIP_SIZE   0x278
#define STRIP_CTOR   0x84e20u             /* (obj, id, fx id, fx id, beat fx unit) */
#define STRIP_ALLOC  0x83e14u             /* (obj, frames) */
#define STRIP_EQINIT 0x83724u             /* (obj, rate, frames) */
#define STRIP_FXINIT 0x83c9cu             /* (obj, rate, frames) */
#define STRIP_INPUT  0x85914u             /* (obj, const float *src, frames): source gain, trim */
#define STRIP_RENDER 0x852e0u             /* (obj, frames): EQ, meter, fader, crossfader, cue */
#define SET_FADER    0x83fccu             /* setters (obj, 0..1), soft-float: value in a core */
#define SET_EQ       0x836dcu             /* register; EQ is (obj, band, value) */
#define SET_TRIM     0x83df8u
#define SET_XFADER   0x840e8u
#define SET_XSIDE    0x842f8u
#define SET_ROUTE    0x5afc4u             /* DjEngineIF::setRoute(this, source, channel) */
#define DJ           (*(void **)0x1079fe8u)
#define EXT_RELAY    0x80b28u             /* (3 + ch, type): LINE/PHONO relay */
#define SPARE_ID     5                    /* channel-table slot rbp never uses */
#define NO_FX        7                    /* no Beat FX target has this id */

extern void _ZdaPv(void *p);

enum { FADER, TRIM, EQ_LOW, EQ_MID, EQ_HI, TEMPO, NCTL };      /* EQ in rbp's band order */
static const unsigned short CTL_CODE[NCTL] = { 0x5011, 0x5007, 0x500a, 0x5009, 0x5008, 0x410a };
/* Pickup window: the panel's own step is 1/1023 */
#define SLACK 0.006f

static const char *const OFF_ON[] = { "OFF", "ON" };
static volatile int mode;
static int layers_available;
static volatile int layer[NAUX];          /* 1 = the channel's controls drive deck 3 / 4 */
static volatile int at_line[NAUX];        /* where the switch is, whatever the mode */
static struct ctl {
    float val[2];                         /* the value each layer's deck has */
    float pos;                            /* where the fader / knob is */
    unsigned char known[2], seen, live;   /* live: it drives the visible deck */
} ctl[NAUX][NCTL];
static unsigned short pressed[8];         /* codes pressed on deck 3/4 (release goes there too) */
static unsigned char pressed_ch[8];
static int cue_on[NAUX];
static void *strip[NAUX];
static int strips_ready;
static volatile int touched[NAUX];        /* a strip control changed: the strip must run */
static float buf[NAUX][2 * 512];

static float fabs_(float f) { return f < 0 ? -f : f; }

/* ---- mixer values ---- */

static void set_strip(int ch, int c, float v)
{
    void *s = strip[ch];
    if (c == TEMPO) {
        aux_tempo(ch, 1.0f + v * 0.10f);  /* +-10 %: the default tempo range */
        return;
    }
    if (!s)
        return;
    if (c == FADER)
        ((void (*)(void *, float))SET_FADER)(s, v);
    else if (c == TRIM)
        ((int (*)(void *, float))SET_TRIM)(s, v);
    else
        ((void (*)(void *, int, float))SET_EQ)(s, c - EQ_LOW, v);
    touched[ch] = 1;
}

static void set_layer(int ch, int l)
{
    if (layer[ch] == l)
        return;
    layer[ch] = l;
    for (int c = 0; c < NCTL; c++) {
        struct ctl *k = &ctl[ch][c];
        if (!k->known[l]) {               /* a deck never touched starts where the panel is, */
            k->val[l] = c == TEMPO ? 0.0f : k->pos;        /* but at its normal speed */
            k->known[l] = 1;
            if (l)
                set_strip(ch, c, k->val[l]);
        }
        k->live = fabs_(k->pos - k->val[l]) <= SLACK;
    }
    xm_log("channel %d: deck %d (fader %s, tempo %s)", ch + 1, ch + 1 + 2 * l,
           ctl[ch][FADER].live ? "live" : "waits", ctl[ch][TEMPO].live ? "live" : "waits");
}

/* An absolute control moved: 1 if it drives the visible deck. */
static int pickup(struct ctl *k, int l, float v)
{
    if (k->seen && !k->live
        && (fabs_(v - k->val[l]) <= SLACK || (k->pos - k->val[l]) * (v - k->val[l]) <= 0.0f))
        k->live = 1;
    if (!k->seen)
        k->seen = k->live = 1;
    k->pos = v;
    if (!k->live)
        return 0;
    k->val[l] = v;
    k->known[l] = 1;
    return 1;
}

/* ---- panel events (UI thread) ---- */

static int owned_release(int ch, unsigned code)
{
    for (int i = 0; i < 8; i++)
        if (pressed[i] == code && pressed_ch[i] == ch) {
            pressed[i] = 0;
            return 1;
        }
    return 0;
}

static void own_press(int ch, unsigned code)
{
    for (int i = 0; i < 8; i++)
        if (!pressed[i]) {
            pressed[i] = (unsigned short)code;
            pressed_ch[i] = (unsigned char)ch;
            return;
        }
}

static void aux_button(int ch, unsigned code)
{
    if (code == 0x4101)                   /* PLAY/PAUSE */
        aux_play(ch, !aux_playing(ch));
    else if (code == 0x4102)              /* CUE: stop, back to the start */
        aux_cue(ch);
    else if (code == 0x5014 && strip[ch]) {                         /* headphone CUE */
        cue_on[ch] = !cue_on[ch];
        typedef void (*set_cue_fn)(void *, int);                    /* strip vtable slot 4 */
        F(F(strip[ch], 0, void *), 0x10, set_cue_fn)(strip[ch], cue_on[ch]);
        touched[ch] = 1;
    }
}

/*
 * Which layer a LOAD is for is decided when it is pressed; the load itself starts later, on a busy
 * unit seconds later. So it is followed by rbp's own state of the deck, not by a clock: that turns
 * to "loading" when the press is accepted and leaves it when the track is in. A press that is
 * refused (a folder, LOAD LOCK) never gets there: forgotten after 250 UI cycles (4 s, or longer when
 * the UI itself is slow).
 */
#define UI_STATE(d)  (*(volatile uint32_t *)(0x17ec92cu + (d) * 0x5cu))
#define UI_LOADING   7
enum { IDLE, PRESSED, LOADING };
static volatile int load_phase[NAUX], load_layer[NAUX], load_cycles[NAUX];

int layers_loading(int d) { return load_phase[d] ? load_layer[d] : -1; }

static void load_pressed(int d)
{
    if (UI_STATE(d) == UI_LOADING)        /* rbp refuses it: the load under way goes on */
        return;
    load_phase[d] = IDLE;
    load_layer[d] = layer[d];
    load_cycles[d] = 0;
    __sync_synchronize();
    load_phase[d] = PRESSED;
}

void layers_cycle(int d)
{
    int loading = UI_STATE(d) == UI_LOADING;
    if (load_phase[d] == PRESSED && loading)
        __sync_bool_compare_and_swap(&load_phase[d], PRESSED, LOADING);
    else if (load_phase[d] == PRESSED && ++load_cycles[d] > 250)
        __sync_bool_compare_and_swap(&load_phase[d], PRESSED, IDLE);
    else if (load_phase[d] == LOADING && !loading)
        __sync_bool_compare_and_swap(&load_phase[d], LOADING, IDLE);
}

int layers_on(void) { return mode; }
int layers_visible(int d) { return layer[d]; }
int layers_strips_ready(void) { return __atomic_load_n(&strips_ready, __ATOMIC_ACQUIRE); }

/* Keys that store or recall cues of the track deck 1 / 2's UI holds */
static int cue_key(unsigned code)
{
    return (code >= 0x4117 && code <= 0x411a) || code == 0x4120 || code == 0x4121
        || code == 0x431e || code == 0x431f;
}

static void event_hook(void *mgr, void *ev)
{
    void (*orig)(void *, void *) = (void (*)(void *, void *))EVENT_FN;
    unsigned code = F(ev, 8, unsigned short), state = F(ev, 0xb, unsigned char) & 15;
    int ch = (int)F(ev, 0xa, unsigned char) - 1;

    if (code == 0x8002 && state == 0)     /* USB STOP: let the stick unmount; ch is the slot */
        for (int d = 0; d < NAUX; d++)
            if (aux_on_usb(d, ch + 1)) {
                aux_unload(d);
                screen_unload(d);
            }
    if (ch < 0 || ch >= NAUX) {
        orig(mgr, ev);
        return;
    }
    if (code == 0x5112 && state == 4)
        at_line[ch] = F(ev, 0xc, int) != 0;
    if (mode && code == 0x5112 && state == 4) {           /* 0 = DECK, 1 = LINE/PHONO */
        set_layer(ch, F(ev, 0xc, int) != 0);
        F(ev, 0xc, int) = 0;              /* the channel itself stays on its deck */
        orig(mgr, ev);
        return;
    }
    if (state == 4)
        for (int c = 0; c < NCTL; c++)
            if (code == CTL_CODE[c]) {
                float v = F(ev, 0x10, float);
                if (!mode)                /* stock: just remember where the control is */
                    ctl[ch][c].live = 1;
                if (!pickup(&ctl[ch][c], layer[ch], v))
                    return;
                if (layer[ch])
                    set_strip(ch, c, v);
                else
                    orig(mgr, ev);
                return;
            }
    if (code == 0x420d && state == 0)
        load_pressed(ch);
    if (state == 2 && owned_release(ch, code))
        return;
    /* on deck 1 / 2 while rbp's UI holds deck 3 / 4's track */
    if (!layer[ch] && screen_owner(ch) && cue_key(code))
        return;
    /* Deck keys (0x41xx, 0x43xx, TRACK SEARCH) and this channel's headphone CUE belong to the
     * visible deck. The rest of 0x42xx is browsing and LOAD. Without a strip there is no cue of
     * its own yet, so the channel keeps it. */
    if (layer[ch] && ((code >= 0x4100 && code < 0x4400 && (code & 0xff00) != 0x4200)
                      || code == 0x421b || code == 0x421c
                      || (code == 0x5014 && strip[ch]))) {
        if (state == 0) {
            own_press(ch, code);
            aux_button(ch, code);
            return;
        }
        if (state != 2)
            return;                       /* jog etc.: not for deck 3/4 yet */
    }
    orig(mgr, ev);
}

/*
 * LOAD puts the track on the visible deck. For a LOAD, rbp's UI mutes the channel's own deck,
 * asks the engine to load and unmutes when the engine reports the result. For deck 3 / 4 the
 * mute is skipped, the load goes to the auxiliary deck, and we report its result, so the UI
 * finishes the load and deck 1 / 2 plays on.
 */
static int (*mute_orig)(void *, int, int);
static int mute_hook(void *dj, int deck, int on)
{
    if (on && deck >= 0 && deck < NAUX && layers_loading(deck) == 1)
        return 0;
    return mute_orig(dj, deck, on);
}

void layers_loaded(int d, int ok, uint32_t id0, uint32_t id1)      /* decoding thread */
{
    void *cb = F(PLAYER(d), 0x130, void *);
    typedef void (*result_fn)(void *, int, int, uint32_t, uint32_t);
    /* rbp's player first reports its four cache blocks (3.75 s each): without them the UI keeps
     * waiting for the track and refuses the channel's next LOAD */
    typedef void (*cached_fn)(void *, int, int, uint32_t, uint32_t, int, int);
    for (int n = 1; cb && ok && n <= 4; n++) {
        F(F(cb, 0, void *), 0x18, cached_fn)(cb, 0, d, id0, id1, n, n * 165375);
        typedef void (*blocks_fn)(void *, int, int, int);
        F(F(cb, 0, void *), 0x20, blocks_fn)(cb, 0, d, n);
    }
    if (cb)                               /* queues itself to the UI thread; -2 = cannot open */
        F(F(cb, 0, void *), 0xc, result_fn)(cb, ok ? 0 : -2, d, id0, id1);
}

/*
 * After a load rbp's UI takes a snapshot of the deck (0x232fa8). "The engine has no track" there
 * leaves the UI loading for ever, and the side's LOAD refused: so when deck 1 / 2 itself is
 * empty, deck 3 / 4's track counts. Only there: elsewhere the stock deck is meant.
 */
#define SNAPSHOT_ASKS 0x233038u           /* return address of its call */
static int (*has_track_orig)(void *, int);
static int has_track_hook(void *dj, int deck)
{
    uint32_t from = (uint32_t)(uintptr_t)__builtin_return_address(0);
    int r = has_track_orig(dj, deck);
    if (r || from != SNAPSHOT_ASKS || deck < 0 || deck >= NAUX)
        return r;
    return screen_owner(deck) && aux_loaded(deck);
}

/*
 * rbp's housekeeping loop (0x16ff00..) waits for a loaded deck's length with one flag for both sides:
 * "unknown on one, known on the other" makes it rebuild the other's cues in every pass. With only
 * deck 3 / 4 on a side that is for ever (seen: a flood of new cue data, four swaps a second in
 * screen.c), so there the side has deck 3 / 4's length.
 */
#define LENGTH_FN     0xd40b8u            /* (deck): the engine's track length in ms, -1: none */
#define LOOP_ASKS_1   0x1705d0u           /* return addresses of the loop's two calls */
#define LOOP_ASKS_2   0x1705ecu
static uint32_t (*length_orig)(int);
static uint32_t length_hook(int deck)
{
    uint32_t from = (uint32_t)(uintptr_t)__builtin_return_address(0), r = length_orig(deck), pos, len;
    if (r != 0xffffffffu || (from != LOOP_ASKS_1 && from != LOOP_ASKS_2) || deck < 0 || deck >= NAUX)
        return r;
    return screen_owner(deck) && aux_position(deck, &pos, &len) ? len : r;
}

/*
 * The length of the track a side has in rbp's UI. Once loaded, rbp asks the stock deck for it. Under
 * deck 3 / 4's track that is wrong: with the stock deck empty, the waveform is dropped as "over
 * 16 minutes" (or not: a race of milliseconds), else the overview's cue marks are misplaced.
 */
#define TRACK_LENGTH_FN 0xbd5a4u          /* (deck): ms, -1: unknown */
#define WAVEFORM_LENGTH_ASK 0xb891cu     /* after the waveform task's length call */
static uint32_t (*track_length_orig)(int);
static uint32_t track_length_hook(int deck)
{
    uint32_t pos, len;
    if (deck < 0 || deck >= NAUX)
        return track_length_orig(deck);
    if (screen_owner(deck) && aux_position(deck, &pos, &len))
        return len;
    len = track_length_orig(deck);
    if (len != UINT32_MAX || !mode
        || (uintptr_t)__builtin_return_address(0) != WAVEFORM_LENGTH_ASK)
        return len;
    /* The decoder can still be opening the track. Use the same database duration
     * the stock UI uses while loading, so a valid short track is not rejected as long. */
    uint32_t seconds = F(0x17ec95cu, deck * 0x5cu, uint32_t);
    return F(0x17ec950u, deck * 0x5cu, uint32_t) && seconds > 0 && seconds < 16 * 60
        ? seconds * 1000 : len;
}

static int (*load_orig)(void *, int, void *);
static int load_hook(void *dj, int deck, void *info)
{
    if (deck < 0 || deck >= NAUX)
        return load_orig(dj, deck, info);
    int to = layers_loading(deck) == 1;   /* not pressed (AUTO PLAY): the stock deck */
    if (!to) {
        screen_load(deck, 0);
        load_phase[deck] = IDLE;
        return load_orig(dj, deck, info);
    }
    screen_load(deck, 1);
    load_phase[deck] = IDLE;
    aux_load(deck, info, F(info, 0x318, uint32_t), F(info, 0x31c, uint32_t));
    static const unsigned short OWNED[] = { 0x328, 0x334, 0x33c, 0x344 };
    for (int i = 0; i < 4; i++)           /* arrays the Player thread would have freed */
        if (F(info, OWNED[i], void *))
            _ZdaPv(F(info, OWNED[i], void *));
    return 0;
}

/* ---- audio thread ---- */

static void (*master_orig)(void *, int);
/* STRIP_INPUT calls a function per frame. With its gains at rest (source fade +0x248 off, ramps
 * +0x1b0 and +0x100 done) it only multiplies by the source gain and the trim. */
static void strip_input(void *s, const float *src, int frames)
{
    if (!F(s, 0x248, int) && F(s, 0x1b0, uint8_t) && F(s, 0x100, uint8_t))
        mix_gain(F(s, 0x1c, float *), src, frames, &F(s, 0x198, float), &F(s, 0xe8, float));
    else
        ((void (*)(void *, const float *, int))STRIP_INPUT)(s, src, frames);
}

/*
 * A strip costs the audio thread ten times what its deck does, so a silent one sleeps: 1 s after
 * the last sound or change, when its EQ has rung out and its gain ramps have arrived.
 */
static void master_hook(void *master, int frames)
{
    static int awake[NAUX];               /* frames left to run */
    if (mode && aux_block_uses_strips() && frames <= 512)
        for (int d = 0; d < NAUX; d++) {
            void *s = strip[d], *ch = STRIP(d);
            if (!aux_loaded(d))
                continue;
            /* crossfader position, side, curve and fader curve follow the channel's */
            if (F(s, 0x184, void *) != F(ch, 0x184, void *) || F(s, 0x180, int) != F(ch, 0x180, int)) {
                F(s, 0x184, void *) = F(ch, 0x184, void *);
                ((void (*)(void *, float))SET_XFADER)(s, F(ch, 0x180, float));
                touched[d] = 1;
            }
            if (F(s, 0x178, int) != F(ch, 0x178, int)) {
                ((void (*)(void *, int))SET_XSIDE)(s, F(ch, 0x178, int));
                touched[d] = 1;
            }
            F(s, 0x140, int) = F(ch, 0x140, int);
            memset(buf[d], 0, (size_t)frames * 8);
            int on = aux_mix(d, buf[d], frames);
            if (on || touched[d]) {
                touched[d] = 0;
                awake[d] = 44100;
            } else if (awake[d] <= 0)
                continue;
            awake[d] -= frames;
            strip_input(s, buf[d], frames);
            ((void (*)(void *, int))STRIP_RENDER)(s, frames);
            for (int b = 0x20; b <= 0x24; b += 4) {          /* master bus, cue bus */
                mix_add(F(ch, b, float *), F(s, b, float *), frames);
            }
        }
    master_orig(master, frames);
}

/* ---- test harness ---- */

static int permille(float f) { return (int)(f * 1000.0f + (f < 0 ? -0.5f : 0.5f)); }

void layers_stat(void)
{
    if (!MIXER)
        return;
    for (int i = 0; i < 4; i++) {
        void *s = i < 2 ? STRIP(i) : strip[i - 2];
        if (!s)
            continue;
        void *eq = F(s, 0xb8, void *);
        xm_log("strip %d: trim %d eq %d %d %d fader %d cue gain %d", i + 1, permille(F(s, 0xd0, float)),
               permille(F(eq, 0x10, float)), permille(F(eq, 0x14, float)), permille(F(eq, 0x18, float)),
               permille(F(s, 0x144, float)), permille(F(s, 0x1f8, float)));
    }
    for (int d = 0; d < NAUX; d++)
        xm_log("switch %d: deck %d; pos/live fader %d/%d trim %d/%d hi %d/%d tempo %d/%d", d + 1,
               d + 1 + 2 * layer[d], permille(ctl[d][FADER].pos), ctl[d][FADER].live,
               permille(ctl[d][TRIM].pos), ctl[d][TRIM].live, permille(ctl[d][EQ_HI].pos),
               ctl[d][EQ_HI].live, permille(ctl[d][TEMPO].pos), ctl[d][TEMPO].live);
    for (int d = 0; d < NAUX; d++)
        xm_log("ui %d: state %u, load phase %d for layer %d", d + 1, (unsigned)UI_STATE(d), load_phase[d],
               load_layer[d]);
    screen_stat();
}

/* ---- setup ---- */

void layers_setup(void)
{
    if (layers_strips_ready() || !mode || !MIXER)
        return;
    int n = 512;                          /* the most master_hook passes: blocks may grow */
    for (int d = 0; d < NAUX; d++) {
        void *s = _Znwj(STRIP_SIZE), *ch = STRIP(d);
        memset(s, 0, STRIP_SIZE);
        ((void *(*)(void *, int, int, int, void *))STRIP_CTOR)(s, SPARE_ID, NO_FX, NO_FX,
                                                              F(MIXER, 0x3c, void *));
        ((void (*)(void *, int))STRIP_ALLOC)(s, n);
        ((void (*)(void *, int, int))STRIP_EQINIT)(s, 44100, n);
        ((void (*)(void *, int, int))STRIP_FXINIT)(s, 44100, n);
        strip[d] = s;
        /* start from the channel's settings */
        const float *eq = (const float *)(F(ch, 0xb8, char *) + 0x10);
        const float from[TEMPO] = { F(ch, 0x144, float), F(ch, 0xd0, float), eq[0], eq[1], eq[2] };
        for (int c = 0; c < TEMPO; c++)
            set_strip(d, c, ctl[d][c].known[1] ? ctl[d][c].val[1] : from[c]);
    }
    /* the constructor reset channel 2's LINE/PHONO relay: put it back */
    ((void (*)(int, int))EXT_RELAY)(4, F(STRIP(1), 0x25c, int));
    __atomic_store_n(&strips_ready, 1, __ATOMIC_RELEASE);
    xm_log("4 deck mode: strips ready (%d frames)", n);
}

void layers_mode(int on)
{
    if (!__atomic_load_n(&layers_available, __ATOMIC_ACQUIRE))
        return;
    mode = on;
    for (int d = 0; d < NAUX; d++) {
        if (!on) {
            load_phase[d] = IDLE;
            aux_unload(d);
            screen_unload(d);
        }
        set_layer(d, on && at_line[d]);
        if (DJ && at_line[d])             /* a switch at LINE: its deck's layer, or its input again */
            ((void (*)(void *, int, int))SET_ROUTE)(DJ, on ? d : 3 + d, d);
    }
    xm_log("4 deck mode: %s", OFF_ON[!!on]);
}

void layers_init(void)
{
    if (!xm_expect32(EVENT_SLOT, EVENT_FN))
        return;
    master_orig = xm_detour(MASTER_FN, 0xe92d41f0, 0xe3a07000, master_hook);
    load_orig = xm_detour(LOAD_FN, 0xe92d41f0, 0xe1a05001, load_hook);
    mute_orig = xm_detour(MUTE_FN, 0xe92d41f0, 0xe1a05001, mute_hook);
    has_track_orig = xm_detour(HAS_TRACK_FN, 0xe92d40f8, 0xe1a05001, has_track_hook);
    length_orig = xm_detour(LENGTH_FN, 0xe92d4008, 0xe1a01000, length_hook);
    track_length_orig = xm_detour(TRACK_LENGTH_FN, 0xe92d4ff0, 0xe24dd014, track_length_hook);
    if (!master_orig || !load_orig || !mute_orig || !has_track_orig || !length_orig || !track_length_orig
        || !screen_init())
        return;
    if (!xm_patch32(EVENT_SLOT, EVENT_FN, (uint32_t)(uintptr_t)event_hook))
        return;
    __atomic_store_n(&layers_available, 1, __ATOMIC_RELEASE);
    xm_menu_add("4 DECK MODE", OFF_ON, 2, "fourdeck", 0, layers_mode);
}
