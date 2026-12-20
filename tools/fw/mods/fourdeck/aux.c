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

enum { PCM_READY = 1u, PCM_MIXING = 2u };
enum request_kind { NO_REQUEST, LOAD, UNLOAD };

struct request {
    enum request_kind kind;
    uint32_t generation, id[2];
    int notify;
    char path[0x318];
};

static struct aux {
    int16_t *ring;
    volatile uint32_t rd, wr;             /* track frame being played / decoded up to */
    void *src;
    volatile uint32_t total;              /* frames; 0: nothing loaded */
    uint32_t pcm;                        /* ready to read, audio thread reading */
    volatile int play;
    volatile float gain;
    volatile uint32_t step;               /* playback rate, 16.16 */
    uint32_t frac;                        /* audio thread only */
    float g;                              /* audio thread only: smoothed gain */
    volatile uint32_t underruns;
    struct request want;                 /* protected by want_lock */
    uint32_t seek_frame;
    int seek_pending, seek_pause;
    int quiescing;                        /* decoder only: do not refill until the reset */
} aux[NAUX];

static volatile uint32_t blocks;
static pthread_mutex_t want_lock = PTHREAD_MUTEX_INITIALIZER;
static int block_uses_strips;              /* audio thread only */
static int measuring;                     /* timing stats start when the test harness asks */
static struct timing {
    struct stat_us { uint32_t n, sum, max; } callback, render, aux;
    uint32_t over_budget;
} timing, snapshot;
enum { TIMING_IDLE, TIMING_REQUESTED, TIMING_READY };
static int timing_state;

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

static int mix_ready(struct aux *a, float *out, int n)
{
    int playing = a->play;
    if (playing && !hurry && a->wr - a->rd < LOW_FRAMES && a->wr < a->total)
        decoder_hurry(1);
    float tgt = playing ? a->gain : 0.0f, g = a->g;
    if (tgt - g < 2e-5f && g - tgt < 2e-5f)
        g = tgt;                          /* the fade is over (-94 dB) */
    int audible = tgt != 0.0f || g != 0.0f;
    if (!playing && !audible) {
        a->g = 0.0f;
        return 0;
    }
    uint32_t rd = a->rd, left = a->wr - rd, step = a->step, frac = a->frac;
    uint32_t at = rd & (RING - 1), advance = frac + (uint32_t)n * step, used = advance >> 16;
    const int16_t *s = a->ring + at * 2;
    __sync_synchronize();
    if (g == tgt && left >= used + 4 && (!audible || at + used + 4 <= RING)) {
        if (audible) {
            if (!frac && step == 65536 && !(n & 3))
                mix_plain(out, s + 2, n, g);
            else
                mix_speed(out, s, n, g, frac, step);
        }
        a->frac = advance & 0xffff;
        a->g = g;
        a->rd = rd + used;
        return audible;
    }
    int mixed = 0;
    for (int i = 0; i < n; i++) {         /* fades, the ring's seam, the end of what is decoded */
        if (left < 4) {                   /* 4-point interpolation reads rd .. rd+3 */
            if (a->wr < a->total)
                a->underruns++;
            else if (__atomic_load_n(&a->want.kind, __ATOMIC_RELAXED) != LOAD)
                a->play = 0;              /* else a PLAY meant for the next track would be lost */
            g = 0.0f;
            break;
        }
        if (audible) {
            g += (tgt - g) * 0.005f;      /* ~4.5 ms: no click on play, pause or gain */
            int16_t y[8];
            for (int j = 0; j < 8; j++)
                y[j] = a->ring[(rd * 2 + j) & (RING * 2 - 1)];
            mix_speed(out + 2 * i, y, 1, g, frac, 0);
            mixed = 1;
        }
        frac += step;
        rd += frac >> 16;
        left -= frac >> 16;
        frac &= 0xffff;
    }
    a->frac = frac;
    a->g = g;
    a->rd = rd;
    return mixed;
}

/* Claim before reading any ring state so a stalled callback cannot outlive its buffer. */
int aux_mix(int d, float *out, int n)
{
    struct aux *a = &aux[d];
    if (!(__atomic_load_n(&a->pcm, __ATOMIC_RELAXED) & PCM_READY))
        return 0;
    uint32_t pcm = __atomic_fetch_or(&a->pcm, PCM_MIXING, __ATOMIC_ACQUIRE);
    int mixed = pcm & PCM_READY ? mix_ready(a, out, n) : 0;
    __atomic_fetch_and(&a->pcm, ~PCM_MIXING, __ATOMIC_RELEASE);
    return mixed;
}

int aux_block_uses_strips(void) { return block_uses_strips; }

static int (*render_orig)(void *, int, int);
static int render_hook(void *engine, int dev_frames, int eng_frames)
{
    int m = __atomic_load_n(&measuring, __ATOMIC_RELAXED);
    uint32_t t0 = m ? now_us() : 0;
    block_uses_strips = layers_strips_ready() && eng_frames <= 512;
    int r = render_orig(engine, dev_frames, eng_frames);
    uint32_t t1 = m ? now_us() : 0;
    if (!block_uses_strips)
        for (int d = 0; d < NAUX; d++) {
            float *buf = SOURCE_BUF(d);
            if (buf)
                aux_mix(d, buf, eng_frames);
        }
    if (m) {
        count(&timing.render, t1 - t0);
        count(&timing.aux, now_us() - t1);
    }
    blocks++;
    return r;
}

static void (*callback_orig)(void *, void *, int, void *, int, int);
static void callback_hook(void *self, void *in, int nin, void *out, int nout, int frames)
{
    int m = __atomic_load_n(&measuring, __ATOMIC_RELAXED);
    uint32_t t0 = m ? now_us() : 0;
    callback_orig(self, in, nin, out, nout, frames);
    if (!m)
        return;
    uint32_t us = now_us() - t0;
    count(&timing.callback, us);
    if (us > (uint32_t)frames * 1000000u / 44100u)
        timing.over_budget++;
    if (__atomic_load_n(&timing_state, __ATOMIC_ACQUIRE) == TIMING_REQUESTED) {
        snapshot = timing;
        memset(&timing, 0, sizeof(timing));
        __atomic_store_n(&timing_state, TIMING_READY, __ATOMIC_RELEASE);
    }
}

/* ---- decoder / control thread ---- */

static void msleep(int ms)
{
    struct timespec ts = { 0, ms * 1000000 };
    nanosleep(&ts, 0);
}

/* Leave the reset pending while the audio thread still owns the ring. */
static int prepare_change(struct aux *a, int pause)
{
    if (!a->quiescing) {
        a->quiescing = 1;
        if (pause) {                     /* whoever asked has stopped the deck already */
            if (__atomic_load_n(&a->pcm, __ATOMIC_RELAXED) & PCM_READY)
                msleep(30);              /* let the existing fade finish */
        }
    }
    return !(__atomic_fetch_and(&a->pcm, ~PCM_READY, __ATOMIC_ACQ_REL) & PCM_MIXING);
}

static void eject(struct aux *a)
{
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
    if (!a->src || a->quiescing)
        return 0;
    uint32_t total = total_frames(a), wr = a->wr, n = CHUNK;
    if (wr >= total || wr - a->rd > RING - CHUNK) {
        __atomic_fetch_or(&a->pcm, PCM_READY, __ATOMIC_RELEASE);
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
        __atomic_fetch_or(&a->pcm, PCM_READY, __ATOMIC_RELEASE);  /* 1 s ahead is enough to start */
    return 1;
}

static void show(const char *name, const struct stat_us *s)
{
    xm_log("%s: avg %u us, max %u us, %u blocks", name, s->n ? s->sum / s->n : 0, s->max, s->n);
}

/* ---- requests from other threads (layers.c) ---- */

int aux_loaded(int d) { return aux[d].total != 0; }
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
static void queue_seek(int d, uint32_t frame, int pause)
{
    struct aux *a = &aux[d];
    pthread_mutex_lock(&want_lock);
    a->seek_frame = frame;
    a->seek_pause = pause;
    a->seek_pending = 1;
    if (pause)
        a->play = 0;
    pthread_mutex_unlock(&want_lock);
}

void aux_cue(int d) { queue_seek(d, 0, 1); }

static int queue_load(int d, const char *path, int notify, uint32_t id0, uint32_t id1)
{
    struct request *want = &aux[d].want;
    pthread_mutex_lock(&want_lock);
    if (!notify && want->notify) {       /* a panel LOAD still waits for its result */
        pthread_mutex_unlock(&want_lock);
        return 0;
    }
    aux[d].play = 0;                     /* now: a later PLAY applies to the new track */
    want->generation++;
    want->kind = notify && !layers_on() ? UNLOAD : LOAD;
    want->notify = notify;
    want->id[0] = id0;
    want->id[1] = id1;
    strncpy(want->path, path, sizeof(want->path) - 1);
    want->path[sizeof(want->path) - 1] = 0;
    pthread_mutex_unlock(&want_lock);
    return 1;
}

/* Is the deck's last requested track on the stick in front slot 1 or 2? */
int aux_on_usb(int d, int slot)
{
    char mount[] = "/media/usb0/";
    mount[10] = (char)('0' + slot);
    pthread_mutex_lock(&want_lock);
    int on = !strncmp(aux[d].want.path, mount, sizeof(mount) - 1);
    pthread_mutex_unlock(&want_lock);
    return on;
}

void aux_load(int d, const char *path, uint32_t id0, uint32_t id1)
{
    queue_load(d, path, 1, id0, id1);
}

/* Close the file (so USB STOP can unmount) and give the ring's 2 MiB back. */
void aux_unload(int d)
{
    struct aux *a = &aux[d];
    pthread_mutex_lock(&want_lock);
    a->play = 0;
    a->seek_pending = 0;
    a->want.generation++;
    a->want.kind = UNLOAD;               /* retain the pending LOAD's id to report cancellation */
    pthread_mutex_unlock(&want_lock);
}

static void requests(int d)
{
    struct aux *a = &aux[d];
    pthread_mutex_lock(&want_lock);
    int pending = a->want.kind != NO_REQUEST || a->seek_pending;
    int pause = a->want.kind != NO_REQUEST || a->seek_pause;
    pthread_mutex_unlock(&want_lock);
    if (!pending || !prepare_change(a, pause))
        return;

    pthread_mutex_lock(&want_lock);
    struct request request = a->want;
    uint32_t seek_frame = a->seek_frame;
    if (request.kind == NO_REQUEST)
        a->seek_pending = 0;
    pthread_mutex_unlock(&want_lock);

    a->g = 0.0f;
    a->frac = 0;
    if (request.kind == LOAD) {
        load(d, request.path);
        if (!a->src)
            a->play = 0;
    }
    else if (request.kind == UNLOAD) {
        eject(a);
        free(a->ring);
        a->ring = 0;
    } else if (a->src)
        a->rd = a->wr = seek_frame < a->total ? seek_frame : a->total;

    pthread_mutex_lock(&want_lock);
    /* Commit the result before notifying the UI. A replacement or cancellation owns its ids. */
    int current = request.generation == a->want.generation;
    if (current) {
        a->want.kind = NO_REQUEST;
        a->want.notify = 0;
    }
    a->quiescing = !current || a->seek_pending;
    pthread_mutex_unlock(&want_lock);
    if (current && request.notify)
        layers_loaded(d, request.kind == LOAD && a->src, request.id[0], request.id[1]);
}

static void command(char *l)
{
    char verb[16] = "", arg[256] = "";
    int n = 0;
    sscanf(l, "%15s %d %255[^\n]", verb, &n, arg);
    if (!strcmp(verb, "stat")) {
        __atomic_store_n(&measuring, 1, __ATOMIC_RELAXED);
        if (__atomic_load_n(&timing_state, __ATOMIC_ACQUIRE) == TIMING_IDLE)
            __atomic_store_n(&timing_state, TIMING_REQUESTED, __ATOMIC_RELEASE);
        for (int i = 0; i < 50 && __atomic_load_n(&timing_state, __ATOMIC_ACQUIRE) != TIMING_READY; i++)
            msleep(1);
        if (__atomic_load_n(&timing_state, __ATOMIC_ACQUIRE) == TIMING_READY) {
            show("callback", &snapshot.callback);
            show("stock render", &snapshot.render);
            show("aux mix", &snapshot.aux);
            xm_log("over budget: %u", snapshot.over_budget);
            __atomic_store_n(&timing_state, TIMING_IDLE, __ATOMIC_RELEASE);
        }
        for (int d = 0; d < NAUX; d++)
            xm_log("deck %d: ready %d play %d pos %u wr %u gain %d underruns %u", d + 3,
                   !!(__atomic_load_n(&aux[d].pcm, __ATOMIC_RELAXED) & PCM_READY),
                   aux[d].play, aux[d].rd, aux[d].wr, (int)(aux[d].gain * 1000),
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
    if (!strcmp(verb, "load")) {
        if (!queue_load(n - 3, arg, 0, 0, 0)) {
            xm_log("aux: load %d refused: a panel LOAD is pending", n);
            return;
        }
    }
    else if (!strcmp(verb, "play"))
        a->play = 1;
    else if (!strcmp(verb, "pause"))
        a->play = 0;
    else if (!strcmp(verb, "gain"))
        a->gain = atoi(arg) / 1000.0f;
    else if (!strcmp(verb, "tempo"))
        aux_tempo(n - 3, atoi(arg) / 1000.0f);
    else if (!strcmp(verb, "eject"))
        aux_unload(n - 3);
    else if (!strcmp(verb, "seek") && a->src) {
        unsigned long sec = strtoul(arg, 0, 10);
        queue_seek(n - 3, sec > UINT32_MAX / 44100u ? UINT32_MAX : (uint32_t)sec * 44100u, 0);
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
            break;                       /* handle the request before reading the next command */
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
    int err = pthread_create(&t, 0, worker, 0);
    if (err) {
        xm_log("4 deck mode: decoder start failed (%d)", err);
        return;
    }
    pthread_detach(t);
    layers_init();
}
