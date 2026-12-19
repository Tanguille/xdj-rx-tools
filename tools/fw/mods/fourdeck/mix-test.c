/*
 * Checks mix.h against plain C: same audio at own speed and at other speeds.
 *   arm-linux-gnueabi-gcc -O2 -march=armv7-a -mtune=cortex-a9 -mfloat-abi=softfp \
 *     -mfpu=vfpv3-d16 -static -o mix-test mix-test.c -lm && qemu-arm ./mix-test
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "mix.h"

#define FRAMES 4096
static int16_t ring[FRAMES * 2];

static float plain(const int16_t *s, uint32_t at, int c)
{
    const int16_t *y = s + (at >> 16) * 2 + c;
    double t = (at & 0xffff) / 65536.0, y0 = y[0], y1 = y[2], y2 = y[4], y3 = y[6];
    return (float)((y1 + 0.5 * t * (y2 - y0 + t * (2 * y0 - 5 * y1 + 4 * y2 - y3
                                                  + t * (3 * (y1 - y2) + y3 - y0)))) / 32768);
}

int main(void)
{
    static const uint32_t STEP[] = { 65536, 65537, 67502, 64225, 72090, 58982, 131071, 1 };
    float out[128], want[128], worst = 0;
    for (int i = 0; i < FRAMES * 2; i++)
        ring[i] = (int16_t)(i % 97 == 0 ? (i & 1 ? 32767 : -32768) : rand() % 65536 - 32768);
    for (unsigned k = 0; k < sizeof(STEP) / sizeof(STEP[0]); k++)
        for (uint32_t frac = 0; frac < 65536; frac += 8191) {
            uint32_t at = frac;
            for (int i = 0; i < 64; i++, at += STEP[k])
                for (int c = 0; c < 2; c++) {
                    out[2 * i + c] = 0.25f;
                    want[2 * i + c] = 0.25f + 0.7f * plain(ring + 40, at, c);
                }
            if (mix_speed(out, ring + 40, 64, 0.7f, frac, STEP[k]) != at)
                return puts("FAIL: position"), 1;
            for (int i = 0; i < 128; i++)
                worst = fmaxf(worst, fabsf(out[i] - want[i]));
        }
    for (int i = 0; i < 128; i++)
        out[i] = want[i] = 0.25f, want[i] += 0.7f * ring[42 + i] / 32768;
    mix_plain(out, ring + 42, 64, 0.7f);
    mix_add(out, want, 63);               /* an odd count: the last frame stays */
    for (int i = 0; i < 126; i++)
        worst = fmaxf(worst, fabsf(out[i] - 2 * want[i]));
    for (int i = 0; i < 128; i++)
        out[i] = (float)(i * i % 4099 - 2049) / 1900;         /* beyond +-1 too */
    int16_t pack[128];
    mix_pack(pack, out, 128);
    for (int i = 0; i < 128; i++) {
        float v = out[i] * 32768.0f;
        if (pack[i] != (v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v))
            return puts("FAIL: pack"), 1;
    }
    static const float A[2] = { 0.8f, 0.6f }, G[2] = { 1.5f, 0.5f };
    mix_gain(out, want, 63, A, G);
    for (int i = 0; i < 126; i++)         /* must be the very same bits */
        if (out[i] != (float)(want[i] * A[i & 1]) * G[i & 1])
            return puts("FAIL: gain"), 1;
    printf("%s: largest difference %.1f dBFS\n", worst < 1e-6f ? "PASS" : "FAIL", 20 * log10f(worst + 1e-12f));
    return worst >= 1e-6f;
}
