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
 * (interleaved stereo float, +-1.0). In 4 DECK MODE decks 3 and 4 go through mixer strips of
 * their own (layers.c); without them they are added to sources 0 and 1 right after it.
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
#include "fourdeck.h"
#include "mix.h"

#include <dirent.h>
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

#define RING   (1u << 19)                 /* frames: 11.9 s, 2 MiB of int16 stereo */
#define CHUNK  512u                       /* frames per read, as rbp's own reader thread */
#define CTL    "/tmp/auxctl"

extern void _ZdlPv(void *p);              /* rbp frees the ReaderSource's parts itself: same allocator */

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
    volatile uint32_t underruns;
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

/*
 * Priorities on CPU 0. The ring holds 11.9 s, so normally rbp's threads go first (GUI 24, database 21,
 * UI 39). They can keep the CPU busy for as long as they like, so while a playing deck runs low the
 * decoder goes before them, and so do the threads it reads the stick through: they are pinned to
 * CPU 0 without real-time priority, and the decoder would only wait for them. Panel events (98)
 * and timers (92) stay ahead. The audio thread raises them, because a starved decoder can't.
 * (Not pthread_setschedparam: it takes a lock.)
 */
#define LOW_FRAMES (2u * 44100)           /* hurry from here until twice this */
static volatile int decoder_tid, reader_tid[8], hurry;
static void decoder_hurry(int on)
{
    struct sched_param high = { .sched_priority = 60 }, low = { .sched_priority = 10 }, none = { 0 };
    syscall(SYS_sched_setscheduler, decoder_tid, SCHED_RR, on ? &high : &low);
    for (unsigned i = 0; i < sizeof(reader_tid) / sizeof(reader_tid[0]); i++)
        if (reader_tid[i])
            syscall(SYS_sched_setscheduler, reader_tid[i], on ? SCHED_RR : SCHED_OTHER, on ? &high : &none);
    hurry = on;                           /* after it: the other side acts on the flag */
}

/* At each load, the stick may be a new one: the kernel's USB threads and the exFAT driver */
static void find_readers(void)
{
    unsigned n = 0;
    DIR *proc = opendir("/proc");
    for (struct dirent *e; proc && (e = readdir(proc)) && n < sizeof(reader_tid) / sizeof(reader_tid[0]);) {
        char path[32], name[16] = "";
        int pid = atoi(e->d_name), fd;
        if (pid <= 0)
            continue;
        snprintf(path, sizeof(path), "/proc/%d/comm", pid);
        if ((fd = open(path, O_RDONLY)) < 0)
            continue;
        if (read(fd, name, sizeof(name) - 1) > 0
            && (!strncmp(name, "usb-storage", 11) || !strncmp(name, "mount.exfat", 11)))
            reader_tid[n++] = pid;
        close(fd);
    }
    while (n < sizeof(reader_tid) / sizeof(reader_tid[0]))
        reader_tid[n++] = 0;
    if (proc)
        closedir(proc);
    if (hurry)                            /* for the other deck: the new ones too */
        decoder_hurry(1);
}

/* ---- audio thread ---- */

/* Adds the deck to out; 0 if it is silent */
int aux_mix(int d, float *out, int n)
{
    struct aux *a = &aux[d];
    if (a->play && !hurry && a->wr - a->rd < LOW_FRAMES && a->wr < a->total)
        decoder_hurry(1);
    float tgt = a->play ? a->gain : 0.0f, g = a->g;
    if (tgt - g < 2e-5f && g - tgt < 2e-5f)
        g = tgt;                          /* the fade is over (-94 dB) */
    if (!a->ready || (tgt == 0.0f && g == 0.0f)) {
        a->g = 0.0f;
        return 0;
    }
    uint32_t rd = a->rd, left = a->wr - rd, step = a->step, frac = a->frac;
    uint32_t at = rd & (RING - 1), used = (frac + (uint32_t)n * step) >> 16;
    const int16_t *s = a->ring + at * 2;
    __sync_synchronize();
    if (g == tgt && left >= used + 4 && at + used + 4 <= RING) {          /* nearly every block */
        if (!frac && step == 65536 && !(n & 3))
            mix_plain(out, s + 2, n, g);
        else
            frac = mix_speed(out, s, n, g, frac, step) & 0xffff;
        a->frac = frac;
        a->g = g;
        a->rd = rd + used;
        return 1;
    }
    for (int i = 0; i < n; i++) {         /* fades, the ring's seam, the end of what is decoded */
        if (left < 4) {                   /* 4-point interpolation reads rd .. rd+3 */
            if (a->wr >= total_frames(a))
                a->play = 0;              /* end of track */
            else
                a->underruns++;
            g = 0.0f;
            break;
        }
        g += (tgt - g) * 0.005f;          /* ~4.5 ms: no click on play, pause or gain */
        int16_t y[8];
        for (int j = 0; j < 8; j++)
            y[j] = a->ring[(rd * 2 + j) & (RING * 2 - 1)];
        mix_speed(out + 2 * i, y, 1, g, frac, 0);
        frac += step;
        rd += frac >> 16;
        left -= frac >> 16;
        frac &= 0xffff;
    }
    a->frac = frac;
    a->g = g;
    a->rd = rd;
    return 1;
}

static int (*render_orig)(void *, int, int);
static int render_hook(void *engine, int dev_frames, int eng_frames)
{
    int m = measuring;
    uint32_t t0 = m ? now_us() : 0;
    int r = render_orig(engine, dev_frames, eng_frames);
    uint32_t t1 = m ? now_us() : 0;
    for (int d = 0; d < NAUX; d++) {
        float *buf = SOURCE_BUF(d);
        if (buf && !layers_strips_ready())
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
    find_readers();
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
    uint32_t at = wr & (RING - 1), first = RING - at < n ? RING - at : n;
    int16_t pcm[CHUNK * 2];
    mix_pack(pcm, f, (int)(n * 2 + 7) & ~7);
    memcpy(a->ring + at * 2, pcm, first * 4);
    memcpy(a->ring, pcm + first * 2, (n - first) * 4);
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
            xm_log("deck %d: ready %d play %d pos %u wr %u gain %d underruns %u", d + 3,
                   aux[d].ready, aux[d].play, aux[d].rd, aux[d].wr, (int)(aux[d].gain * 1000),
                   aux[d].underruns);
        layers_stat();
        xm_log("stat end");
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
        aux_tempo(n - 3, atoi(arg) / 1000.0f);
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
    syscall(SYS_sched_setaffinity, 0, sizeof(cpu0), &cpu0);   /* CPU 1 is the audio thread's */
    decoder_tid = (int)syscall(SYS_gettid);
    decoder_hurry(0);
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
        int busy = 0, low = 0, playing_low = 0;
        for (int d = 0; d < NAUX; d++)
            requests(d);
        if (blocks)                       /* the mixer runs */
            layers_setup();
        for (int d = 0; d < NAUX; d++)
            if (aux[d].src && aux[d].wr < total_frames(&aux[d])
                && aux[d].wr - aux[d].rd < LOW_FRAMES * (hurry ? 2 : 1)) {
                low = 1;
                playing_low |= aux[d].play;
            }
        if (playing_low != hurry)
            decoder_hurry(playing_low);
        for (int i = 0; i < (low ? 8 : 1); i++)          /* up to 93 ms of audio per deck */
            for (int d = 0; d < NAUX; d++)
                busy |= fill(&aux[d]);
        int idle = !layers_on() && !aux[0].src && !aux[1].src;
        msleep(low ? 1 : busy ? 5 : idle ? 50 : 10);      /* leave CPU 0 to rbp's threads */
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
