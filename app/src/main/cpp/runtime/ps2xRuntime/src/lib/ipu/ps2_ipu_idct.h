#pragma once
/* Fast integer 8x8 IDCT (standard separable butterfly, ISO/IEC 13818-2 Annex A precision). */
#include <stdint.h>

static inline void ps2_ipu_idct_row(int32_t *blk)
{
    enum { W1 = 2841, W2 = 2676, W3 = 2408, W5 = 1609, W6 = 1108, W7 = 565 };
    int32_t x0, x1, x2, x3, x4, x5, x6, x7, x8;

    x1 = blk[4] << 11;
    x2 = blk[6];
    x3 = blk[2];
    x4 = blk[1];
    x5 = blk[7];
    x6 = blk[5];
    x7 = blk[3];
    if ((x1 | x2 | x3 | x4 | x5 | x6 | x7) == 0)
    {
        const int32_t dc = blk[0] << 3;
        blk[0] = dc; blk[1] = dc; blk[2] = dc; blk[3] = dc;
        blk[4] = dc; blk[5] = dc; blk[6] = dc; blk[7] = dc;
        return;
    }

    x0 = (blk[0] << 11) + 128;

    x8 = W7 * (x4 + x5);
    x4 = x8 + (W1 - W7) * x4;
    x5 = x8 - (W1 + W7) * x5;
    x8 = W3 * (x6 + x7);
    x6 = x8 - (W3 - W5) * x6;
    x7 = x8 - (W3 + W5) * x7;

    x8 = x0 + x1;
    x0 -= x1;
    x1 = W6 * (x3 + x2);
    x2 = x1 - (W2 + W6) * x2;
    x3 = x1 + (W2 - W6) * x3;
    x1 = x4 + x6;
    x4 -= x6;
    x6 = x5 + x7;
    x5 -= x7;

    x7 = x8 + x3;
    x8 -= x3;
    x3 = x0 + x2;
    x0 -= x2;
    x2 = (181 * (x4 + x5) + 128) >> 8;
    x4 = (181 * (x4 - x5) + 128) >> 8;

    blk[0] = (x7 + x1) >> 8;
    blk[1] = (x3 + x2) >> 8;
    blk[2] = (x0 + x4) >> 8;
    blk[3] = (x8 + x6) >> 8;
    blk[4] = (x8 - x6) >> 8;
    blk[5] = (x0 - x4) >> 8;
    blk[6] = (x3 - x2) >> 8;
    blk[7] = (x7 - x1) >> 8;
}

static inline void ps2_ipu_idct_col(int32_t *blk, int16_t *out, int lo, int hi)
{
    enum { W1 = 2841, W2 = 2676, W3 = 2408, W5 = 1609, W6 = 1108, W7 = 565 };
    int32_t x0, x1, x2, x3, x4, x5, x6, x7, x8;

    x1 = blk[8 * 4] << 8;
    x2 = blk[8 * 6];
    x3 = blk[8 * 2];
    x4 = blk[8 * 1];
    x5 = blk[8 * 7];
    x6 = blk[8 * 5];
    x7 = blk[8 * 3];
    if ((x1 | x2 | x3 | x4 | x5 | x6 | x7) == 0)
    {
        int32_t dc = (blk[8 * 0] + 32) >> 6;
        if (dc < lo) dc = lo;
        else if (dc > hi) dc = hi;
        const int16_t v = (int16_t)dc;
        out[8 * 0] = v; out[8 * 1] = v; out[8 * 2] = v; out[8 * 3] = v;
        out[8 * 4] = v; out[8 * 5] = v; out[8 * 6] = v; out[8 * 7] = v;
        return;
    }

    x0 = (blk[8 * 0] << 8) + 8192;

    x8 = W7 * (x4 + x5) + 4;
    x4 = (x8 + (W1 - W7) * x4) >> 3;
    x5 = (x8 - (W1 + W7) * x5) >> 3;
    x8 = W3 * (x6 + x7) + 4;
    x6 = (x8 - (W3 - W5) * x6) >> 3;
    x7 = (x8 - (W3 + W5) * x7) >> 3;

    x8 = x0 + x1;
    x0 -= x1;
    x1 = W6 * (x3 + x2) + 4;
    x2 = (x1 - (W2 + W6) * x2) >> 3;
    x3 = (x1 + (W2 - W6) * x3) >> 3;
    x1 = x4 + x6;
    x4 -= x6;
    x6 = x5 + x7;
    x5 -= x7;

    x7 = x8 + x3;
    x8 -= x3;
    x3 = x0 + x2;
    x0 -= x2;
    x2 = (181 * (x4 + x5) + 128) >> 8;
    x4 = (181 * (x4 - x5) + 128) >> 8;

    const int32_t vals[8] = {
        (x7 + x1) >> 14, (x3 + x2) >> 14, (x0 + x4) >> 14, (x8 + x6) >> 14,
        (x8 - x6) >> 14, (x0 - x4) >> 14, (x3 - x2) >> 14, (x7 - x1) >> 14
    };
    for (int y = 0; y < 8; ++y)
    {
        int32_t r = vals[y];
        if (r < lo) r = lo;
        else if (r > hi) r = hi;
        out[8 * y] = (int16_t)r;
    }
}

static inline void ps2_ipu_idct_8x8(const int16_t *in, int16_t *out, int lo, int hi)
{
    int32_t tmp[64];
    for (int i = 0; i < 64; ++i)
        tmp[i] = in[i];
    for (int y = 0; y < 8; ++y)
        ps2_ipu_idct_row(tmp + y * 8);
    for (int x = 0; x < 8; ++x)
        ps2_ipu_idct_col(tmp + x, out + x, lo, hi);
}

