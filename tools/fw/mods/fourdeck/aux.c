/*
 * fourdeck mod (EXPERIMENT, not part of a release): two auxiliary decks, 3 and 4, mixed into
 * the inputs of channels 1 and 2 next to the stock decks.
 *
 * Why not two more stock Players: each costs ~35 MiB (26.5 MiB PCM cache, 6 MiB file pool,
 * 2.3 MiB time stretch) on a 256 MB unit, and player ids, file pools and mixer sources are
 * fixed at two. An auxiliary deck is one stock ReaderSource (so every codec rbp plays, plus
 * the wav/flac mods' formats), decoded by our own thread into a 2 MiB ring.
 *
 * Audio: PlayEngine's render (0x43a2c) fills the seven source buffers of one block
 * (interleaved stereo float, +-1.0); right after it we add deck 3 to source 0 and deck 4 to
 * source 1, so each shares its channel's trim, EQ, fader, crossfader, cue and recording.
 * All of rbp's audio runs in one FIFO thread on CPU 1 with 64 frames (1.45 ms) per block:
 * nothing here may block or allocate.
 *
 * Control (test harness): lines written to the FIFO /tmp/auxctl, N = 3 or 4:
 *   load N PATH | play N | pause N | gain N PERMILLE | seek N SECONDS | tempo N PERMILLE |
 *   eject N | stat | mode N (N = 1 / 0: the front-switch mode, layers.c) | mark N
 * Each is logged with the audio block count: blocks * 64 / 44100 = its place in a recording.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "xdjmod.h"
#include "fourdeck.h"

#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define CALLBACK    0x506b0u              /* DjEngineIF audio callback (one block)      */
#define RENDER      0x43a2cu              /* PlayEngine render: fills the source buffers */
#define SOURCE_BUF(ch) (*(float **)(0x107ac88u + 12u * (ch)))   /* source table, slot ch */
#define SRC_OPEN    0x3dac8u              /* int (ReaderSource *, PathInfo *, rate): 0 = ok */
#define SRC_DTOR    0x3d5acu
#define CONV_READ   0x3f190u              /* void (conv *, start, float *, frames)       */
#define SRC_SIZE    0x6b0
#define PATHINFO_SIZE 0x690
#define F(o, off, T) (*(T *)((char *)(o) + (off)))

#define RING   (1u << 19)                 /* frames: 11.9 s, 2 MiB of int16 stereo */
#define CHUNK  512u                       /* frames per read, as rbp's own reader thread */
#define CTL    "/tmp/auxctl"

extern void *_Znwj(unsigned n);           /* rbp frees the ReaderSource's parts itself: */
extern void _ZdlPv(void *p);              /* same allocator for the whole object        */

static struct aux {
    int16_t *ring;
    volatile uint32_t rd, wr;             /* track frame being played / decoded up to */
    void *src;
    volatile uint32_t total;              /* frames; 0: nothing loaded */
    volatile int ready, play;
    volatile float gain;
    volatile uint32_t step;               /* playback rate, 16.16 */
    uint32_t frac;                        /* audio thread only */
    float g;                              /* audio thread only: smoothed gain */
    volatile uint32_t underruns, clipped;
    char want[0x318];                     /* load / cue / unload requests from the UI thread */
    volatile int want_load, want_cue, want_unload;
} aux[NAUX];

static volatile uint32_t blocks;
static pthread_mutex_t want_lock = PTHREAD_MUTEX_INITIALIZER;   /* want[]: UI and decoder threads */
static volatile int measuring;            /* timing stats: only once the test harness asks */
static struct stat_us { uint32_t n, sum, max; } s_cb, s_render, s_aux;
static volatile uint32_t over_budget;

static uint32_t now_us(void)
{
    struct timespec ts;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts);
    return (uint32_t)ts.tv_sec * 1000000u + (uint32_t)(ts.tv_nsec / 1000);
}

static void count(struct stat_us *s, uint32_t us)
{
    s->n++;
    s->sum += us;
    if (us > s->max)
        s->max = us;
}

static uint32_t total_frames(const struct aux *a)
{
    void *conv = F(a->src, 0x698, void *);
    return conv ? F(conv, 8, uint32_t) : F(F(a->src, 0x690, void *), 0x14, uint32_t);
}

/* ---- audio thread ---- */

void (*aux_block_hook)(int frames);       /* layers.c: runs first in each block */
int (*aux_own_strip)(int d);              /* layers.c: deck d goes through its own strip */

void aux_mix(int d, float *out, int n)
{
    struct aux *a = &aux[d];
    float tgt = a->play ? a->gain : 0.0f, g = a->g;
    if (!a->ready || (tgt == 0.0f && g < 1e-5f)) {
        a->g = 0.0f;
        return;
    }
    uint32_t rd = a->rd, left = a->wr - rd, step = a->step, frac = a->frac;
    __sync_synchronize();
    for (int i = 0; i < n; i++) {
        if (left < 4) {                   /* 4-point interpolation reads rd .. rd+3 */
            if (a->wr >= total_frames(a))
                a->play = 0;              /* end of track */
            else
                a->underruns++;
            g = 0.0f;
            break;
        }
        g += (tgt - g) * 0.005f;          /* ~4.5 ms: no click on play, pause or gain */
        for (int c = 0; c < 2; c++) {
            float y1 = a->ring[((rd + 1) & (RING - 1)) * 2 + c], v = y1;
            if (frac) {                   /* Catmull-Rom */
                float y0 = a->ring[(rd & (RING - 1)) * 2 + c];
                float y2 = a->ring[((rd + 2) & (RING - 1)) * 2 + c];
                float y3 = a->ring[((rd + 3) & (RING - 1)) * 2 + c], t = frac * (1.0f / 65536);
                v = y1 + 0.5f * t * (y2 - y0 + t * (2 * y0 - 5 * y1 + 4 * y2 - y3
                                                   + t * (3 * (y1 - y2) + y3 - y0)));
            }
            float s = out[2 * i + c] + v * g * (1.0f / 32768);
            out[2 * i + c] = s;
            if (s > 1.0f || s < -1.0f)
                a->clipped++;
        }
        frac += step;
        rd += frac >> 16;
        left -= frac >> 16;
        frac &= 0xffff;
    }
    a->frac = frac;
    a->g = g;
    a->rd = rd;
}

static int (*render_orig)(void *, int, int);
static int render_hook(void *engine, int dev_frames, int eng_frames)
{
    int m = measuring;
    uint32_t t0 = m ? now_us() : 0;
    if (aux_block_hook)
        aux_block_hook(eng_frames);
    int r = render_orig(engine, dev_frames, eng_frames);
    uint32_t t1 = m ? now_us() : 0;
    for (int d = 0; d < NAUX; d++) {
        float *buf = SOURCE_BUF(d);
        if (buf && !(aux_own_strip && aux_own_strip(d)))
            aux_mix(d, buf, eng_frames);
    }
    if (m) {
        count(&s_render, t1 - t0);
        count(&s_aux, now_us() - t1);
    }
    blocks++;
    return r;
}

static void (*callback_orig)(void *, void *, int, void *, int, int);
static void callback_hook(void *self, void *in, int nin, void *out, int nout, int frames)
{
    if (!measuring) {
        callback_orig(self, in, nin, out, nout, frames);
        return;
    }
    uint32_t t0 = now_us();
    callback_orig(self, in, nin, out, nout, frames);
    uint32_t us = now_us() - t0;
    count(&s_cb, us);
    if (us > (uint32_t)frames * 1000000u / 44100u)
        over_budget++;
}

/* ---- decoder / control thread ---- */

static void msleep(int ms)
{
    struct timespec ts = { 0, ms * 1000000 };
    nanosleep(&ts, 0);
}

/* Take the deck away from the audio thread: after two more blocks it has seen ready = 0. */
static void quiesce(struct aux *a)
{
    a->ready = 0;
    __sync_synchronize();
    uint32_t b = blocks;
    for (int i = 0; i < 50 && blocks - b < 2; i++)
        msleep(1);
}

static void eject(struct aux *a)
{
    quiesce(a);
    a->play = 0;
    a->total = 0;
    if (a->src) {
        ((int (*)(void *))SRC_DTOR)(a->src);
        _ZdlPv(a->src);
        a->src = 0;
    }
}

static void load(int d, const char *path)
{
    struct aux *a = &aux[d];
    static uint32_t info[PATHINFO_SIZE / 4];
    if (a->play && a->ready) {            /* loading over a playing deck: fade out first */
        a->play = 0;
        msleep(30);
    }
    eject(a);
    if (!a->ring && !(a->ring = malloc(RING * 4))) {
        xm_log("deck %d: no memory", d + 3);
        return;
    }
    memset(info, 0, sizeof(info));
    strncpy((char *)info, path, 0x315);
    info[0x320 / 4] = 2;                  /* plain buffered file: no static pool, no extra thread */
    char *src = _Znwj(SRC_SIZE);
    memset(src, 0, SRC_SIZE);
    F(src, 0x6a8, void *) = F(src, 0x6ac, void *) = src + 0x6a8;      /* empty list */
    int r = ((int (*)(void *, void *, unsigned))SRC_OPEN)(src, info, 44100);
    if (r) {
        xm_log("deck %d: cannot open %s (%d)", d + 3, path, r);
        ((int (*)(void *))SRC_DTOR)(src);
        _ZdlPv(src);
        return;
    }
    a->rd = a->wr = a->frac = 0;
    a->src = src;
    a->total = total_frames(a);
    xm_log("deck %d: %s, %u Hz, %u frames", d + 3, path, F(F(src, 0x690, void *), 0x18, uint32_t),
           total_frames(a));
}

/* Decode a little; 1 if there was work. */
static int fill(struct aux *a)
{
    static float f[CHUNK * 2];
    if (!a->src)
        return 0;
    uint32_t total = total_frames(a), wr = a->wr, n = CHUNK;
    if (wr >= total || wr - a->rd > RING - CHUNK) {
        a->ready = 1;
        return 0;
    }
    if (n > total - wr)
        n = total - wr;
    void *conv = F(a->src, 0x698, void *), *rdr = F(a->src, 0x690, void *);
    if (conv)
        ((void (*)(void *, uint32_t, float *, int))CONV_READ)(conv, wr, f, n);
    else
        (*(void (***)(void *, uint32_t, float *, uint32_t))rdr)[3](rdr, wr, f, n);
    for (uint32_t i = 0; i < n * 2; i++) {
        float v = f[i] * 32768.0f;
        a->ring[((wr & (RING - 1)) * 2 + i) & (RING * 2 - 1)] =
            v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
    }
    __sync_synchronize();
    a->wr = wr + n;
    if (a->wr - a->rd > 44100)
        a->ready = 1;                     /* 1 s ahead is enough to start */
    return 1;
}

static void show(const char *name, struct stat_us *s)
{
    xm_log("%s: avg %u us, max %u us, %u blocks", name, s->n ? s->sum / s->n : 0, s->max, s->n);
    memset(s, 0, sizeof(*s));
}

/* ---- requests from other threads (layers.c) ---- */

int aux_loaded(int d) { return aux[d].src != 0; }
int aux_position(int d, uint32_t *pos_ms, uint32_t *len_ms)
{
    uint32_t total = aux[d].total, rd = aux[d].rd;
    *len_ms = (uint32_t)(total * 1000ull / 44100);
    *pos_ms = (uint32_t)((rd < total ? rd : total) * 1000ull / 44100);
    return total != 0;
}
float aux_rate(int d) { return aux[d].step / 65536.0f; }
int aux_playing(int d) { return aux[d].play; }
void aux_play(int d, int on) { aux[d].play = on; }
void aux_tempo(int d, float rate) { aux[d].step = (uint32_t)(rate * 65536.0f); }
void aux_cue(int d) { aux[d].play = 0; aux[d].want_cue = 1; }
void aux_load(int d, const char *path)
{
    pthread_mutex_lock(&want_lock);
    strncpy(aux[d].want, path, sizeof(aux[d].want) - 1);
    aux[d].want_load = 1;
    aux[d].want_unload = 0;
    pthread_mutex_unlock(&want_lock);
}
/* Close the file (so USB STOP can unmount) and give the ring's 2 MiB back. */
void aux_unload(int d) { aux[d].play = 0; aux[d].want_unload = 1; }

static void requests(int d)
{
    struct aux *a = &aux[d];
    if (a->want_load) {
        char path[sizeof(a->want)];
        pthread_mutex_lock(&want_lock);
        memcpy(path, a->want, sizeof(path));
        a->want_load = 0;
        pthread_mutex_unlock(&want_lock);
        load(d, path);
        if (!a->want_load)                /* a newer LOAD reports for both */
            layers_loaded(d, a->src != 0);
    }
    if (a->want_unload) {
        a->want_unload = 0;
        msleep(30);                       /* the fade-out has ended */
        eject(a);
        free(a->ring);
        a->ring = 0;
    }
    if (a->want_cue) {                    /* back to the start (the only cue point so far) */
        a->want_cue = 0;
        msleep(30);                       /* the 4.5 ms fade-out has ended */
        quiesce(a);
        a->rd = a->wr = 0;
    }
}

static void command(char *l)
{
    char verb[16] = "", arg[256] = "";
    int n = 0;
    sscanf(l, "%15s %d %255[^\n]", verb, &n, arg);
    if (!strcmp(verb, "stat")) {
        measuring = 1;
        show("callback", &s_cb);
        show("stock render", &s_render);
        show("aux mix", &s_aux);
        xm_log("over budget: %u", over_budget);
        over_budget = 0;
        for (int d = 0; d < NAUX; d++)
            xm_log("deck %d: ready %d play %d pos %u wr %u gain %d underruns %u clipped %u", d + 3,
                   aux[d].ready, aux[d].play, aux[d].rd, aux[d].wr, (int)(aux[d].gain * 1000),
                   aux[d].underruns, aux[d].clipped);
        layers_stat();
        return;
    }
    if (!strcmp(verb, "mode"))
        layers_mode(n);
    if (!strcmp(verb, "mode") || !strcmp(verb, "mark")) {
        xm_log("aux: %s %d %s@%u", verb, n, arg, blocks);
        return;
    }
    if (n < 3 || n >= 3 + NAUX) {
        xm_log("aux: bad command");
        return;
    }
    struct aux *a = &aux[n - 3];
    if (!strcmp(verb, "load"))
        load(n - 3, arg);
    else if (!strcmp(verb, "play"))
        a->play = 1;
    else if (!strcmp(verb, "pause"))
        a->play = 0;
    else if (!strcmp(verb, "gain"))
        a->gain = atoi(arg) / 1000.0f;
    else if (!strcmp(verb, "tempo"))
        a->step = (uint32_t)(atoi(arg) * 65536ll / 1000);
    else if (!strcmp(verb, "eject"))
        eject(a);
    else if (!strcmp(verb, "seek") && a->src) {
        quiesce(a);
        a->rd = a->wr = (uint32_t)atoi(arg) * 44100u;
    }
    xm_log("aux: %s %d %s@%u", verb, n, arg, blocks);
}

static void *worker(void *arg)
{
    static char line[512];
    unsigned len = 0;
    uint32_t cpu0 = 1;
    struct sched_param sp = { .sched_priority = 10 };     /* below the UI and database tasks (18-39): the ring is 11.9 s */
    syscall(SYS_sched_setaffinity, 0, sizeof(cpu0), &cpu0);   /* CPU 1 is the audio thread's */
    pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    mkfifo(CTL, 0600);
    int fd = open(CTL, O_RDWR | O_NONBLOCK);
    for (;;) {
        char c;
        while (fd >= 0 && read(fd, &c, 1) == 1) {
            if (c != '\n' && len < sizeof(line) - 1) {
                line[len++] = c;
                continue;
            }
            line[len] = 0;
            len = 0;
            command(line);
        }
        int busy = 0, low = 0;
        for (int d = 0; d < NAUX; d++)
            requests(d);
        layers_setup();
        for (int d = 0; d < NAUX; d++)    /* under 2 s decoded ahead: hurry */
            low |= aux[d].src && aux[d].wr < total_frames(&aux[d]) && aux[d].wr - aux[d].rd < 2 * 44100;
        for (int i = 0; i < (low ? 8 : 1); i++)          /* up to 93 ms of audio per deck */
            for (int d = 0; d < NAUX; d++)
                busy |= fill(&aux[d]);
        msleep(low ? 1 : busy ? 5 : 10);  /* topping up the ring leaves CPU 0 to rbp's threads */
    }
    return 0;
}

XM_MODULE(fourdeck)
{
    pthread_t t;
    for (int d = 0; d < NAUX; d++) {
        aux[d].gain = 1.0f;
        aux[d].step = 65536;
    }
    render_orig = xm_detour(RENDER, 0xe92d40f8, 0xe1a05000, render_hook);
    callback_orig = xm_detour(CALLBACK, 0xe92d47f0, 0xe1a09003, callback_hook);
    if (!render_orig || !callback_orig)
        return;
    layers_init();
    pthread_create(&t, 0, worker, 0);
}
