/* fourdeck mod: the audio thread's inner loops, for the Cortex-A9's NEON unit (rbp's own mixer
 * needs it too). Check and cost: mix-test.c.  SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FOURDECK_MIX_H
#define FOURDECK_MIX_H

#include <stdint.h>

#pragma GCC push_options
#pragma GCC target("fpu=neon")
#include <arm_neon.h>

/* to += from, n stereo frames */
static inline void mix_add(float *to, const float *from, int n)
{
    for (; n > 1; n -= 2, to += 4, from += 4)
        vst1q_f32(to, vaddq_f32(vld1q_f32(to), vld1q_f32(from)));
    if (n)
        vst1_f32(to, vadd_f32(vld1_f32(to), vld1_f32(from)));
}

/* to = from * a * b, n stereo frames; a and b are { left, right } */
static inline void mix_gain(float *to, const float *from, int n, const float *a, const float *b)
{
    float32x2_t a2 = vld1_f32(a), b2 = vld1_f32(b);
    float32x4_t a4 = vcombine_f32(a2, a2), b4 = vcombine_f32(b2, b2);
    for (; n > 3; n -= 4, to += 8, from += 8) {
        float32x4_t x = vmulq_f32(vld1q_f32(from), a4), y = vmulq_f32(vld1q_f32(from + 4), a4);
        vst1q_f32(to, vmulq_f32(x, b4));
        vst1q_f32(to + 4, vmulq_f32(y, b4));
    }
    for (; n > 0; n--, to += 2, from += 2)
        vst1_f32(to, vmul_f32(vmul_f32(vld1_f32(from), a2), b2));
}

/* Float samples (+-1.0) to 16 bit, clipped; n samples, a multiple of 8 */
static inline void mix_pack(int16_t *to, const float *from, int n)
{
    for (; n > 0; n -= 8, to += 8, from += 8)
        vst1q_s16(to, vcombine_s16(vqmovn_s32(vcvtq_n_s32_f32(vld1q_f32(from), 15)),
                                   vqmovn_s32(vcvtq_n_s32_f32(vld1q_f32(from + 4), 15))));
}

/* out += s * g, n stereo frames (a multiple of 4) at the track's own speed */
static inline void mix_plain(float *out, const int16_t *s, int n, float g)
{
    for (; n > 0; n -= 4, out += 8, s += 8) {
        int16x8_t v = vld1q_s16(s);
        float32x4_t a = vcvtq_n_f32_s32(vmovl_s16(vget_low_s16(v)), 15);          /* / 32768 */
        float32x4_t b = vcvtq_n_f32_s32(vmovl_s16(vget_high_s16(v)), 15);
        vst1q_f32(out, vmlaq_n_f32(vld1q_f32(out), a, g));
        vst1q_f32(out + 4, vmlaq_n_f32(vld1q_f32(out + 4), b, g));
    }
}

/* The same at another speed (step, frac: 16.16), 4-point Catmull-Rom between s[1] and s[2].
 * Returns the new position: frames moved on << 16 | frac. */
static inline uint32_t mix_speed(float *out, const int16_t *s, int n, float g, uint32_t frac, uint32_t step)
{
    static const float C[4][4] = { { 0, 1, 0, 0 }, { -0.5f, 0, 0.5f, 0 },
                                   { 1, -2.5f, 2, -0.5f }, { -0.5f, 1.5f, -1.5f, 0.5f } };
    float32x4_t c0 = vld1q_f32(C[0]), c1 = vld1q_f32(C[1]), c2 = vld1q_f32(C[2]), c3 = vld1q_f32(C[3]);
    uint32_t at = frac;
    for (; n > 0; n--, out += 2, at += step) {
        int16x4x2_t y = vld2_s16(s + (at >> 16) * 2);
        float32x4_t t = vcvtq_n_f32_u32(vdupq_n_u32(at & 0xffff), 16);
        float32x4_t w = vmlaq_f32(c0, t, vmlaq_f32(c1, t, vmlaq_f32(c2, t, c3)));
        float32x4_t l = vmulq_f32(vcvtq_n_f32_s32(vmovl_s16(y.val[0]), 15), w);
        float32x4_t r = vmulq_f32(vcvtq_n_f32_s32(vmovl_s16(y.val[1]), 15), w);
        float32x2_t v = vpadd_f32(vadd_f32(vget_low_f32(l), vget_high_f32(l)),
                                  vadd_f32(vget_low_f32(r), vget_high_f32(r)));
        vst1_f32(out, vmla_n_f32(vld1_f32(out), v, g));
    }
    return at;
}
#pragma GCC pop_options

#endif
