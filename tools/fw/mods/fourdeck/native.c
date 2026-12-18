/*
 * fourdeck mod, experiment 2: can the stock engine itself build four Players?
 *
 * rbp reads the number of Players from one constant, *0x3753ac (2): the PlayEngine constructor
 * loop and every per-deck range check. This module runs before PlayEngine exists and sets it to
 * PLAYERS, then points the two users that must stay at two decks (the mixer's deck strips, the source
 * routing) at the neighbouring constant 2. It answers one question - does rbp boot with four
 * Players, and what does that leave of the 256 MB (logged every 2 s) - and adds no controls.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "xdjmod.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#ifndef PLAYERS
#define PLAYERS 4
#endif

#define N_PLAYERS   0x3753acu             /* const int = 2 */
#define N_EXT       0x3753a4u             /* const int = 2: what the two literals get */
#define LIT_STRIPS  0x65b48u              /* MixerEngine ctor: &N_PLAYERS */
#define LIT_ROUTE   0x460c8u              /* PlayEngine::setRoute: &N_PLAYERS */

static int kb(const char *file, const char *key)
{
    char l[128];
    int v = -1;
    FILE *f = fopen(file, "r");
    while (f && fgets(l, sizeof(l), f))
        if (!strncmp(l, key, strlen(key)))
            sscanf(l + strlen(key), "%d", &v);
    if (f)
        fclose(f);
    return v;
}

static void *watch(void *arg)
{
    struct timespec ts = { 2, 0 };
    struct sched_param sp = { .sched_priority = 98 };       /* still runs if rbp hogs the CPU */
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    for (int i = 0; i < 120; i++) {
        nanosleep(&ts, 0);
        xm_log("native4: free %d kB, file cache %d + %d kB, rbp RSS %d kB", kb("/proc/meminfo", "MemFree:"),
               kb("/proc/meminfo", "Active(file):"), kb("/proc/meminfo", "Inactive(file):"),
               kb("/proc/self/status", "VmRSS:"));
    }
    return 0;
}

XM_MODULE(native4)
{
    pthread_t t;
    if (!xm_expect32(N_EXT, 2) || !xm_patch32(LIT_STRIPS, N_PLAYERS, N_EXT)
        || !xm_patch32(LIT_ROUTE, N_PLAYERS, N_EXT) || !xm_patch32(N_PLAYERS, 2, PLAYERS))
        return;
    xm_log("native4: PlayEngine will build %d Players", PLAYERS);
    pthread_create(&t, 0, watch, 0);
}
