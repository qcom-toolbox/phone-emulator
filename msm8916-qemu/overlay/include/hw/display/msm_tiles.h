/*
 * How Qualcomm's graphics processors store pictures as tiles, which the
 * display and other parts of the chip read too
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A picture consists of blocks of 256 bytes, and 4 by 4 of those take 4 KiB.
 * The order of the blocks depends on the banks of the memory. The kernel
 * tells programs how, so they rely on it.
 */

#ifndef HW_DISPLAY_MSM_TILES_H
#define HW_DISPLAY_MSM_TILES_H

#include "qemu/bitops.h"

/* From the device tree of the Fairphone 4, like what the kernel tells */
#define MSM_HIGHEST_BANK_BIT    14

typedef struct MsmTiles {
    uint32_t pitch;             /* Of one line, in bytes */
    uint8_t cpp;                /* Bytes of each pixel */
    /* Size of a block, and how rows of blocks differ */
    uint8_t shift_x;
    uint8_t shift_y;
    uint8_t banks;
} MsmTiles;

static inline MsmTiles msm_tiles(uint32_t pitch, uint8_t cpp)
{
    MsmTiles t = {
        .pitch = pitch, .cpp = cpp,
        .shift_x = cpp <= 2 ? 5 : cpp == 4 ? 4 : cpp == 8 ? 3 : 2,
        .shift_y = cpp == 1 ? 3 : 2,
    };
    /* Rows of 16 blocks each: how many blocks of 4 KiB are in one */
    uint32_t stride = pitch / (4u * MAX(cpp, 1) << t.shift_x);
    uint32_t extra = cpp == 1;

    if (!(stride & MAKE_64BIT_MASK(0, MSM_HIGHEST_BANK_BIT - 12 + extra))) {
        t.banks |= BIT(0);
    }
    if (!(stride & MAKE_64BIT_MASK(0, MSM_HIGHEST_BANK_BIT - 11 + extra))) {
        t.banks |= BIT(1);
    }
    return t;
}

/* Where a pixel is, counted from the base */
static inline uint64_t msm_tiles_offset(const MsmTiles *t, uint32_t x,
                                        uint32_t y)
{
    uint32_t bx = x >> t->shift_x, by = y >> t->shift_y;
    uint32_t pixel, block;

    x &= (1u << t->shift_x) - 1;
    y &= (1u << t->shift_y) - 1;
    pixel = (x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 |
            (x & 0x1c) << 2 | (y & 4) << 5;
    block = (bx & 1) * 7 ^ (t->cpp < 16 ? bx & 2 : 0) ^ (bx >> 1) << 3 ^
            (by & 1) * 6 ^ (by >> 1 & 1) * 3 ^ ((by >> 2) & t->banks) << 5;
    return ((uint64_t)(by >> 2) * t->pitch << (t->shift_y + 2)) +
           (block << 8 | pixel * t->cpp);
}

#endif
