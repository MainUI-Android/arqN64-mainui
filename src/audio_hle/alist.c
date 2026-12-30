/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus-rsp-hle - alist.c                                         *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2014 Bobby Smiles                                       *
 *   Copyright (C) 2009 Richard Goedeken                                   *
 *   Copyright (C) 2002 Hacktarux                                          *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.          *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "alist.h"
#include "arithmetics.h"
#include "audio.h"
#include "hle_external.h"
#include "hle_internal.h"
#include "memory.h"

struct ramp_t
{
    int64_t value;
    int64_t step;
    int64_t target;
};

/* local functions */
static void swap(int16_t **a, int16_t **b)
{
    int16_t* tmp = *b;
    *b = *a;
    *a = tmp;
}

static int16_t* sample(struct hle_t* hle, unsigned pos)
{
    return (int16_t*)alist_dmem(hle) + ((pos ^ S) & 0xfff);
}

static uint8_t* alist_u8(struct hle_t* hle, uint16_t dmem)
{
    return (uint8_t*)(alist_dmem(hle) + ((dmem ^ S8) & 0xfff));
}

static int16_t* alist_s16(struct hle_t* hle, uint16_t dmem)
{
    return (int16_t*)(alist_dmem(hle) + ((dmem ^ S16) & 0xfff));
}


static void sample_mix(int16_t* dst, int16_t src, int16_t gain)
{
    *dst = clamp_s16(*dst + ((src * gain) >> 15));
}

/* arqN64: eight samples mixed as sample_mix mixes them, in DMEM order (the compiler's vectors) */
typedef int32_t v4si __attribute__((vector_size(16)));

static void sample_mix8(int16_t* dst, const int16_t* src, const int16_t* gains)
{
    const v4si lo = { INT16_MIN, INT16_MIN, INT16_MIN, INT16_MIN }, hi = { INT16_MAX, INT16_MAX, INT16_MAX, INT16_MAX };
    int16_t out[8];
    int h, m;

    for (h = 0; h < 8; h += 4) {
        v4si d = { dst[h], dst[h + 1], dst[h + 2], dst[h + 3] };
        v4si s = { src[h], src[h + 1], src[h + 2], src[h + 3] };
        v4si g = { gains[h], gains[h + 1], gains[h + 2], gains[h + 3] };
        v4si v = d + ((s * g) >> 15);
        v4si below = v < lo, above = v > hi;
        v = (v & ~below) | (lo & below);
        v = (v & ~above) | (hi & above);
        for (m = 0; m < 4; ++m)
            out[h + m] = (int16_t)v[m];
    }
    memcpy(dst, out, sizeof(out));
}

#if !defined(__ARM_NEON)
/* arqN64: eight samples added with saturation */
static void sample_add8(int16_t* dst, const int16_t* src)
{
    int16_t out[8];
    int m;

    for (m = 0; m < 8; ++m) {
        int32_t v = dst[m] + src[m];
        out[m] = (int16_t)(v < INT16_MIN ? INT16_MIN : v > INT16_MAX ? INT16_MAX : v);
    }
    memcpy(dst, out, sizeof(out));
}
#endif

static void alist_envmix_mix(size_t n, int16_t** dst, const int16_t* gains, int16_t src)
{
    size_t i;

    for(i = 0; i < n; ++i)
        sample_mix(dst[i], src, gains[i]);
}

static int16_t ramp_step(struct ramp_t* ramp)
{
    bool target_reached;

    ramp->value += ramp->step;

    target_reached = (ramp->step <= 0)
        ? (ramp->value <= ramp->target)
        : (ramp->value >= ramp->target);

    if (target_reached)
    {
        ramp->value = ramp->target;
        ramp->step  = 0;
    }

    return (int16_t)(ramp->value >> 16);
}

/* global functions */
void alist_process(struct hle_t* hle, const acmd_callback_t abi[], unsigned int abi_size)
{
    uint32_t w1, w2;
    unsigned int acmd;

    uint32_t alist = *dmem_u32(hle, TASK_DATA_PTR);
    const uint32_t alist_end = alist + (*dmem_u32(hle, TASK_DATA_SIZE) & ~3u);

    while (alist < alist_end) {
        w1 = dram_r32(hle, alist);
        w2 = dram_r32(hle, alist + 4);
        alist += 8;

        acmd = (w1 >> 24) & 0x7f;

        if (acmd < abi_size)
            (*abi[acmd])(hle, w1, w2);
        else
            HleWarnMessage(hle->user_defined, "Invalid ABI command %u", acmd);
    }
}

uint32_t alist_get_address(struct hle_t* hle, uint32_t so, const uint32_t *segments, size_t n)
{
    uint8_t  segment = (so >> 24) & 0x3f;
    uint32_t offset  = (so & 0xffffff);

    if (segment >= n) {
        HleWarnMessage(hle->user_defined, "Invalid segment %u", segment);
        return offset;
    }

    return segments[segment] + offset;
}

void alist_set_address(struct hle_t* hle, uint32_t so, uint32_t *segments, size_t n)
{
    uint8_t  segment = (so >> 24) & 0x3f;
    uint32_t offset  = (so & 0xffffff);

    if (segment >= n) {
        HleWarnMessage(hle->user_defined, "Invalid segment %u", segment);
        return;
    }

    segments[segment] = offset;
}

void alist_clear(struct hle_t* hle, uint16_t dmem, uint16_t count)
{
    while(count != 0) {
        *alist_u8(hle, dmem++) = 0;
        --count;
    }
}

void alist_load(struct hle_t* hle, uint16_t dmem, uint32_t address, uint16_t count)
{
    /* enforce DMA alignment constraints */
    dmem    &= ~3;
    address &= ~7;
    count = align(count, 8);
    dram_to_buffer(hle, alist_dmem(hle), dmem, address, count);
}

void alist_save(struct hle_t* hle, uint16_t dmem, uint32_t address, uint16_t count)
{
    /* enforce DMA alignment constraints */
    dmem    &= ~3;
    address &= ~7;
    count = align(count, 8);
    buffer_to_dram(hle, address, alist_dmem(hle), dmem, count);
}

void alist_move(struct hle_t* hle, uint16_t dmemo, uint16_t dmemi, uint16_t count)
{
    /* arqN64: when both addresses sit at the same place in their words, move the bytes between the first
     * and last whole words in one go. A word's bytes are reversed in DMEM here, but whole words keep
     * their places, so this gives the same result as the byte-by-byte copy. That holds unless the copy
     * runs into what it already wrote (the destination starts after the source, inside it) or DMEM's end
     * wraps it. */
    if (((dmemo ^ dmemi) & 3) == 0 && dmemo + count <= 0x1000 && dmemi + count <= 0x1000 &&
            !(dmemi < dmemo && dmemo < dmemi + count)) {
        while (count != 0 && (dmemo & 3)) {
            *alist_u8(hle, dmemo++) = *alist_u8(hle, dmemi++);
            --count;
        }
        const uint16_t words = count & ~3;
        memmove(alist_dmem(hle) + dmemo, alist_dmem(hle) + dmemi, words);
        dmemo += words;
        dmemi += words;
        count -= words;
    }
    while (count != 0) {
        *alist_u8(hle, dmemo++) = *alist_u8(hle, dmemi++);
        --count;
    }
}

void alist_copy_every_other_sample(struct hle_t* hle, uint16_t dmemo, uint16_t dmemi, uint16_t count)
{
    while (count != 0) {
        *alist_s16(hle, dmemo) = *alist_s16(hle, dmemi);
        dmemo += 2;
        dmemi += 4;
        --count;
    }
}

void alist_repeat64(struct hle_t* hle, uint16_t dmemo, uint16_t dmemi, uint8_t count)
{
    uint16_t buffer[64];

    memcpy(buffer, alist_dmem(hle) + dmemi, 128);

    while(count != 0) {
        memcpy(alist_dmem(hle) + dmemo, buffer, 128);
        dmemo += 128;
        --count;
    }
}

void alist_copy_blocks(struct hle_t* hle, uint16_t dmemo, uint16_t dmemi, uint16_t block_size, uint8_t count)
{
    int block_left = count;

    do
    {
        int bytes_left = block_size;

        do
        {
            memmove(alist_dmem(hle) + dmemo, alist_dmem(hle) + dmemi, 0x20);
            bytes_left -= 0x20;

            dmemi += 0x20;
            dmemo += 0x20;

        } while(bytes_left > 0);

        --block_left;
    } while(block_left > 0);
}

void alist_interleave(struct hle_t* hle, uint16_t dmemo, uint16_t left, uint16_t right, uint16_t count)
{
    uint16_t       *dst  = (uint16_t*)(alist_dmem(hle) + dmemo);
    const uint16_t *srcL = (uint16_t*)(alist_dmem(hle) + left);
    const uint16_t *srcR = (uint16_t*)(alist_dmem(hle) + right);

    count >>= 2;

    while(count != 0) {
        uint16_t l1 = *(srcL++);
        uint16_t l2 = *(srcL++);
        uint16_t r1 = *(srcR++);
        uint16_t r2 = *(srcR++);

#if M64P_BIG_ENDIAN
        *(dst++) = l1;
        *(dst++) = r1;
        *(dst++) = l2;
        *(dst++) = r2;
#else
        *(dst++) = r2;
        *(dst++) = l2;
        *(dst++) = r1;
        *(dst++) = l1;
#endif
        --count;
    }
}


void alist_envmix_exp(
        struct hle_t* hle,
        bool init,
        bool aux,
        uint16_t dmem_dl, uint16_t dmem_dr,
        uint16_t dmem_wl, uint16_t dmem_wr,
        uint16_t dmemi, uint16_t count,
        int16_t dry, int16_t wet,
        const int16_t *vol,
        const int16_t *target,
        const int32_t *rate,
        uint32_t address)
{
    const int16_t* const in = (int16_t*)(alist_dmem(hle) + dmemi);
    int16_t* const dl = (int16_t*)(alist_dmem(hle) + dmem_dl);
    int16_t* const dr = (int16_t*)(alist_dmem(hle) + dmem_dr);
    int16_t* const wl = (int16_t*)(alist_dmem(hle) + dmem_wl);
    int16_t* const wr = (int16_t*)(alist_dmem(hle) + dmem_wr);

    struct ramp_t ramps[2];
    int32_t exp_seq[2];
    int32_t exp_rates[2];

    uint32_t ptr = 0;
    int x, y;
    short save_buffer[40] = { 0 };

    dram_load_swapped16(hle, save_buffer, address, sizeof(save_buffer) / 2);
    if (init) {
        ramps[0].value  = (vol[0] << 16);
        ramps[1].value  = (vol[1] << 16);
        ramps[0].target = (target[0] << 16);
        ramps[1].target = (target[1] << 16);
        exp_rates[0]    = rate[0];
        exp_rates[1]    = rate[1];
        /* vol * rate can pass 32 bits: it wraps, as the built code always did */
        exp_seq[0]      = (int32_t)((uint32_t)vol[0] * (uint32_t)rate[0]);
        exp_seq[1]      = (int32_t)((uint32_t)vol[1] * (uint32_t)rate[1]);
    } else {
        wet             = *(int16_t *)(save_buffer +  0); /* 0-1 */
        dry             = *(int16_t *)(save_buffer +  2); /* 2-3 */
        ramps[0].target = *(int32_t *)(save_buffer +  4); /* 4-5 */
        ramps[1].target = *(int32_t *)(save_buffer +  6); /* 6-7 */
        exp_rates[0]    = *(int32_t *)(save_buffer +  8); /* 8-9 (save_buffer is a 16bit pointer) */
        exp_rates[1]    = *(int32_t *)(save_buffer + 10); /* 10-11 */
        exp_seq[0]      = *(int32_t *)(save_buffer + 12); /* 12-13 */
        exp_seq[1]      = *(int32_t *)(save_buffer + 14); /* 14-15 */
        ramps[0].value  = *(int32_t *)(save_buffer + 16); /* 12-13 */
        ramps[1].value  = *(int32_t *)(save_buffer + 18); /* 14-15 */
    }

    /* init which ensure ramp.step != 0 iff ramp.value == ramp.target */
    ramps[0].step = ramps[0].target - ramps[0].value;
    ramps[1].step = ramps[1].target - ramps[1].value;

    for (y = 0; y < count; y += 16) {

        if (ramps[0].step != 0)
        {
            exp_seq[0] = ((int64_t)exp_seq[0]*(int64_t)exp_rates[0]) >> 16;
            ramps[0].step = (exp_seq[0] - ramps[0].value) >> 3;
        }

        if (ramps[1].step != 0)
        {
            exp_seq[1] = ((int64_t)exp_seq[1]*(int64_t)exp_rates[1]) >> 16;
            ramps[1].step = (exp_seq[1] - ramps[1].value) >> 3;
        }

        /* arqN64: the block's gains in turn, then its mixes, each in DMEM order (S only swaps samples
         * within it), the wet ones with aux only */
        int16_t samples[8], gains[4][8];
        for (x = 0; x < 8; ++x) {
            int16_t l_vol = ramp_step(&ramps[0]);
            int16_t r_vol = ramp_step(&ramps[1]);

            gains[0][x^S] = clamp_s16((l_vol * dry + 0x4000) >> 15);
            gains[1][x^S] = clamp_s16((r_vol * dry + 0x4000) >> 15);
            gains[2][x^S] = clamp_s16((l_vol * wet + 0x4000) >> 15);
            gains[3][x^S] = clamp_s16((r_vol * wet + 0x4000) >> 15);
        }
        memcpy(samples, in + ptr, sizeof(samples));
        sample_mix8(dl + ptr, samples, gains[0]);
        sample_mix8(dr + ptr, samples, gains[1]);
        if (aux) {
            sample_mix8(wl + ptr, samples, gains[2]);
            sample_mix8(wr + ptr, samples, gains[3]);
        }
        ptr += 8;
    }

    *(int16_t *)(save_buffer +  0) = wet;               /* 0-1 */
    *(int16_t *)(save_buffer +  2) = dry;               /* 2-3 */
    *(int32_t *)(save_buffer +  4) = (int32_t)ramps[0].target;   /* 4-5 */
    *(int32_t *)(save_buffer +  6) = (int32_t)ramps[1].target;   /* 6-7 */
    *(int32_t *)(save_buffer +  8) = exp_rates[0];      /* 8-9 (save_buffer is a 16bit pointer) */
    *(int32_t *)(save_buffer + 10) = exp_rates[1];      /* 10-11 */
    *(int32_t *)(save_buffer + 12) = exp_seq[0];        /* 12-13 */
    *(int32_t *)(save_buffer + 14) = exp_seq[1];        /* 14-15 */
    *(int32_t *)(save_buffer + 16) = (int32_t)ramps[0].value;    /* 12-13 */
    *(int32_t *)(save_buffer + 18) = (int32_t)ramps[1].value;    /* 14-15 */
    dram_store_swapped16(hle, address, save_buffer, sizeof(save_buffer) / 2);
}

void alist_envmix_1dc8138c(
        struct hle_t* hle,
        bool init,
        bool aux,
        uint16_t dmem_dl, uint16_t dmem_dr,
        uint16_t dmem_wl, uint16_t dmem_wr,
        uint16_t dmemi, uint16_t count,
        int16_t dry, int16_t wet,
        const int16_t *vol,
        const int16_t *target,
        const int32_t *rate,
        uint32_t address)
{
    unsigned k;
    size_t n = (aux) ? 4 : 2;

    const int16_t* const in = (int16_t*)(alist_dmem(hle) + dmemi);
    int16_t* const dl = (int16_t*)(alist_dmem(hle) + dmem_dl);
    int16_t* const dr = (int16_t*)(alist_dmem(hle) + dmem_dr);
    int16_t* const wl = (int16_t*)(alist_dmem(hle) + dmem_wl);
    int16_t* const wr = (int16_t*)(alist_dmem(hle) + dmem_wr);

    struct ramp_t ramps[2];
    short save_buffer[40] = { 0 };

    dram_load_swapped16(hle, save_buffer, address, 40);
    if (init) {
        ramps[0].value  = (vol[0] << 16);
        ramps[1].value  = (vol[1] << 16);
        ramps[0].target = (target[0] << 16);
        ramps[1].target = (target[1] << 16);
        ramps[0].step   = rate[0] / 8;
        ramps[1].step   = rate[1] / 8;
    } else {
        wet             = *(int16_t *)(save_buffer +  0);   /* 0-1 */
        dry             = *(int16_t *)(save_buffer +  2);   /* 2-3 */
        ramps[0].target = *(int32_t *)(save_buffer +  4);   /* 4-5 */
        ramps[1].target = *(int32_t *)(save_buffer +  6);   /* 6-7 */
        ramps[0].step   = *(int32_t *)(save_buffer +  8);   /* 8-9 (save_buffer is a 16bit pointer) */
        ramps[1].step   = *(int32_t *)(save_buffer + 10);   /* 10-11 */
        /*                *(int32_t *)(save_buffer + 12);*/ /* 12-13 */
        /*                *(int32_t *)(save_buffer + 14);*/ /* 14-15 */
        ramps[0].value  = *(int32_t *)(save_buffer + 16);   /* 12-13 */
        ramps[1].value  = *(int32_t *)(save_buffer + 18);   /* 14-15 */
    }

    count >>= 1;
    for (k = 0; k < count; ++k) {
        int16_t  gains[4];
        int16_t* buffers[4];
        int16_t l_vol = ramp_step(&ramps[0]);
        int16_t r_vol = ramp_step(&ramps[1]);

        buffers[0] = dl + (k^S);
        buffers[1] = dr + (k^S);
        buffers[2] = wl + (k^S);
        buffers[3] = wr + (k^S);

        gains[0] = clamp_s16((l_vol * dry + 0x4000) >> 15);
        gains[1] = clamp_s16((r_vol * dry + 0x4000) >> 15);
        gains[2] = clamp_s16((l_vol * wet + 0x4000) >> 15);
        gains[3] = clamp_s16((r_vol * wet + 0x4000) >> 15);

        alist_envmix_mix(n, buffers, gains, in[k^S]);
    }

    *(int16_t *)(save_buffer +  0) = wet;               /* 0-1 */
    *(int16_t *)(save_buffer +  2) = dry;               /* 2-3 */
    *(int32_t *)(save_buffer +  4) = (int32_t)ramps[0].target;   /* 4-5 */
    *(int32_t *)(save_buffer +  6) = (int32_t)ramps[1].target;   /* 6-7 */
    *(int32_t *)(save_buffer +  8) = (int32_t)ramps[0].step;     /* 8-9 (save_buffer is a 16bit pointer) */
    *(int32_t *)(save_buffer + 10) = (int32_t)ramps[1].step;     /* 10-11 */
    /**(int32_t *)(save_buffer + 12);*/                 /* 12-13 */
    /**(int32_t *)(save_buffer + 14);*/                 /* 14-15 */
    *(int32_t *)(save_buffer + 16) = (int32_t)ramps[0].value;    /* 12-13 */
    *(int32_t *)(save_buffer + 18) = (int32_t)ramps[1].value;    /* 14-15 */
    dram_store_swapped16(hle, address, save_buffer, 40);
}

void alist_envmix_lin(
        struct hle_t* hle,
        bool init,
        uint16_t dmem_dl, uint16_t dmem_dr,
        uint16_t dmem_wl, uint16_t dmem_wr,
        uint16_t dmemi, uint16_t count,
        int16_t dry, int16_t wet,
        const int16_t *vol,
        const int16_t *target,
        const int32_t *rate,
        uint32_t address)
{
    size_t k;
    struct ramp_t ramps[2];
    int16_t save_buffer[40] = { 0 };

    const int16_t * const in = (int16_t*)(alist_dmem(hle) + dmemi);
    int16_t* const dl = (int16_t*)(alist_dmem(hle) + dmem_dl);
    int16_t* const dr = (int16_t*)(alist_dmem(hle) + dmem_dr);
    int16_t* const wl = (int16_t*)(alist_dmem(hle) + dmem_wl);
    int16_t* const wr = (int16_t*)(alist_dmem(hle) + dmem_wr);

    dram_load_swapped16(hle, save_buffer, address, 40);
    if (init) {
        ramps[0].step   = rate[0] / 8;
        ramps[0].value  = (vol[0] << 16);
        ramps[0].target = (target[0] << 16);
        ramps[1].step   = rate[1] / 8;
        ramps[1].value  = (vol[1] << 16);
        ramps[1].target = (target[1] << 16);
    }
    else {
        wet             = *(int16_t *)(save_buffer +  0); /* 0-1 */
        dry             = *(int16_t *)(save_buffer +  2); /* 2-3 */
        ramps[0].target = *(int16_t *)(save_buffer +  4) << 16; /* 4-5 */
        ramps[1].target = *(int16_t *)(save_buffer +  6) << 16; /* 6-7 */
        ramps[0].step   = *(int32_t *)(save_buffer +  8); /* 8-9 (save_buffer is a 16bit pointer) */
        ramps[1].step   = *(int32_t *)(save_buffer + 10); /* 10-11 */
        ramps[0].value  = *(int32_t *)(save_buffer + 16); /* 16-17 */
        ramps[1].value  = *(int32_t *)(save_buffer + 18); /* 16-17 */
    }

    count >>= 1;
    /* arqN64: eight samples at a time, as alist_envmix_exp does them */
    for (k = 0; k + 8 <= count; k += 8) {
        int16_t samples[8], gains8[4][8];
        size_t x;
        for (x = 0; x < 8; ++x) {
            int16_t l_vol = ramp_step(&ramps[0]);
            int16_t r_vol = ramp_step(&ramps[1]);

            gains8[0][x^S] = clamp_s16((l_vol * dry + 0x4000) >> 15);
            gains8[1][x^S] = clamp_s16((r_vol * dry + 0x4000) >> 15);
            gains8[2][x^S] = clamp_s16((l_vol * wet + 0x4000) >> 15);
            gains8[3][x^S] = clamp_s16((r_vol * wet + 0x4000) >> 15);
        }
        memcpy(samples, in + k, sizeof(samples));
        sample_mix8(dl + k, samples, gains8[0]);
        sample_mix8(dr + k, samples, gains8[1]);
        sample_mix8(wl + k, samples, gains8[2]);
        sample_mix8(wr + k, samples, gains8[3]);
    }
    for(; k < count; ++k) {
        int16_t  gains[4];
        int16_t* buffers[4];
        int16_t l_vol = ramp_step(&ramps[0]);
        int16_t r_vol = ramp_step(&ramps[1]);

        buffers[0] = dl + (k^S);
        buffers[1] = dr + (k^S);
        buffers[2] = wl + (k^S);
        buffers[3] = wr + (k^S);

        gains[0] = clamp_s16((l_vol * dry + 0x4000) >> 15);
        gains[1] = clamp_s16((r_vol * dry + 0x4000) >> 15);
        gains[2] = clamp_s16((l_vol * wet + 0x4000) >> 15);
        gains[3] = clamp_s16((r_vol * wet + 0x4000) >> 15);

        alist_envmix_mix(4, buffers, gains, in[k^S]);
    }

    *(int16_t *)(save_buffer +  0) = wet;            /* 0-1 */
    *(int16_t *)(save_buffer +  2) = dry;            /* 2-3 */
    *(int16_t *)(save_buffer +  4) = (int16_t)(ramps[0].target >> 16); /* 4-5 */
    *(int16_t *)(save_buffer +  6) = (int16_t)(ramps[1].target >> 16); /* 6-7 */
    *(int32_t *)(save_buffer +  8) = (int32_t)ramps[0].step;  /* 8-9 (save_buffer is a 16bit pointer) */
    *(int32_t *)(save_buffer + 10) = (int32_t)ramps[1].step;  /* 10-11 */
    *(int32_t *)(save_buffer + 16) = (int32_t)ramps[0].value; /* 16-17 */
    *(int32_t *)(save_buffer + 18) = (int32_t)ramps[1].value; /* 18-19 */
    dram_store_swapped16(hle, address, save_buffer, 40);
}

void alist_envmix_nead(
        struct hle_t* hle,
        bool swap_wet_LR,
        uint16_t dmem_dl,
        uint16_t dmem_dr,
        uint16_t dmem_wl,
        uint16_t dmem_wr,
        uint16_t dmemi,
        unsigned count,
        uint16_t *env_values,
        uint16_t *env_steps,
        const int16_t *xors)
{
    int16_t *in = (int16_t*)(alist_dmem(hle) + dmemi);
    int16_t *dl = (int16_t*)(alist_dmem(hle) + dmem_dl);
    int16_t *dr = (int16_t*)(alist_dmem(hle) + dmem_dr);
    int16_t *wl = (int16_t*)(alist_dmem(hle) + dmem_wl);
    int16_t *wr = (int16_t*)(alist_dmem(hle) + dmem_wr);

    /* make sure count is a multiple of 8 */
    count = align(count, 8);

    if (swap_wet_LR)
        swap(&wl, &wr);

    uint16_t e0 = env_values[0], e1 = env_values[1], e2 = env_values[2];
    const uint32_t x0 = (uint32_t)(int32_t)xors[0], x1 = (uint32_t)(int32_t)xors[1];
    const uint32_t x2 = (uint32_t)(int32_t)xors[2], x3 = (uint32_t)(int32_t)xors[3];

#if defined(__ARM_NEON)
    /* arqN64: the same eight samples at once. (s * e) >> 16 truncated to 16 bits is bits 16-31 of the
     * product, which fits in a signed 32-bit value (|s| <= 32768, e <= 65535). The xors use only their low
     * halves. The four mixes happen in the same order and saturate the same way. */
    while (count != 0) {
        const int16x8_t s = vld1q_s16(in);
        const int32x4_t slo = vmovl_s16(vget_low_s16(s)), shi = vmovl_s16(vget_high_s16(s));
#define ENV_GAIN(lo, hi, e, x) veorq_s16(vcombine_s16(vshrn_n_s32(vmulq_n_s32((lo), (int32_t)(e)), 16), \
            vshrn_n_s32(vmulq_n_s32((hi), (int32_t)(e)), 16)), vdupq_n_s16((int16_t)(x)))
        const int16x8_t l = ENV_GAIN(slo, shi, e0, x0), r = ENV_GAIN(slo, shi, e1, x1);
        const int16x8_t l2 = ENV_GAIN(vmovl_s16(vget_low_s16(l)), vmovl_s16(vget_high_s16(l)), e2, x2);
        const int16x8_t r2 = ENV_GAIN(vmovl_s16(vget_low_s16(r)), vmovl_s16(vget_high_s16(r)), e2, x3);
#undef ENV_GAIN
        vst1q_s16(dl, vqaddq_s16(vld1q_s16(dl), l));
        vst1q_s16(dr, vqaddq_s16(vld1q_s16(dr), r));
        vst1q_s16(wl, vqaddq_s16(vld1q_s16(wl), l2));
        vst1q_s16(wr, vqaddq_s16(vld1q_s16(wr), r2));

        e0 += env_steps[0];
        e1 += env_steps[1];
        e2 += env_steps[2];

        dl += 8;
        dr += 8;
        wl += 8;
        wr += 8;
        in += 8;
        count -= 8;
    }
#else
    while (count != 0) {
        size_t i;
        int16_t s[8], l[8], r[8], l2[8], r2[8];
        /* arqN64: in DMEM order (S only swaps samples within the eight), the samples taken first
         * and each mix in turn */
        memcpy(s, in, sizeof(s));
        for(i = 0; i < 8; ++i) {
            l[i]  = (int16_t)((((int32_t)s[i] * (uint32_t)e0) >> 16) ^ x0);
            r[i]  = (int16_t)((((int32_t)s[i] * (uint32_t)e1) >> 16) ^ x1);
            l2[i] = (int16_t)((((int32_t)l[i] * (uint32_t)e2) >> 16) ^ x2);
            r2[i] = (int16_t)((((int32_t)r[i] * (uint32_t)e2) >> 16) ^ x3);
        }
        sample_add8(dl, l);
        sample_add8(dr, r);
        sample_add8(wl, l2);
        sample_add8(wr, r2);

        e0 += env_steps[0];
        e1 += env_steps[1];
        e2 += env_steps[2];

        dl += 8;
        dr += 8;
        wl += 8;
        wr += 8;
        in += 8;
        count -= 8;
    }
#endif

    env_values[0] = e0;
    env_values[1] = e1;
    env_values[2] = e2;
}


void alist_mix(struct hle_t* hle, uint16_t dmemo, uint16_t dmemi, uint16_t count, int16_t gain)
{
    int16_t       *dst = (int16_t*)(alist_dmem(hle) + dmemo);
    const int16_t *src = (int16_t*)(alist_dmem(hle) + dmemi);

    count >>= 1;

    while(count != 0) {
        sample_mix(dst, *src, gain);

        ++dst;
        ++src;
        --count;
    }
}

void alist_multQ44(struct hle_t* hle, uint16_t dmem, uint16_t count, int8_t gain)
{
    int16_t *dst = (int16_t*)(alist_dmem(hle) + dmem);

    count >>= 1;

    while(count != 0) {
        *dst = clamp_s16(*dst * gain >> 4);

        ++dst;
        --count;
    }
}

void alist_add(struct hle_t* hle, uint16_t dmemo, uint16_t dmemi, uint16_t count)
{
    int16_t       *dst = (int16_t*)(alist_dmem(hle) + dmemo);
    const int16_t *src = (int16_t*)(alist_dmem(hle) + dmemi);

    count >>= 1;

    while(count != 0) {
        *dst = clamp_s16(*dst + *src);

        ++dst;
        ++src;
        --count;
    }
}

static void alist_resample_reset(struct hle_t* hle, uint16_t pos, uint32_t* pitch_accu)
{
    unsigned k;

    for(k = 0; k < 4; ++k)
        *sample(hle, pos + k) = 0;

    *pitch_accu = 0;
}

static void alist_resample_load(struct hle_t* hle, uint32_t address, uint16_t pos, uint32_t* pitch_accu)
{
    *sample(hle, pos + 0) = dram_r16(hle, address + 0);
    *sample(hle, pos + 1) = dram_r16(hle, address + 2);
    *sample(hle, pos + 2) = dram_r16(hle, address + 4);
    *sample(hle, pos + 3) = dram_r16(hle, address + 6);

    *pitch_accu = dram_r16(hle, address + 8);
}

static void alist_resample_save(struct hle_t* hle, uint32_t address, uint16_t pos, uint32_t pitch_accu)
{
    dram_w16(hle, address + 0, *sample(hle, pos + 0));
    dram_w16(hle, address + 2, *sample(hle, pos + 1));
    dram_w16(hle, address + 4, *sample(hle, pos + 2));
    dram_w16(hle, address + 6, *sample(hle, pos + 3));

    dram_w16(hle, address + 8, pitch_accu);
}

void alist_resample(
        struct hle_t* hle,
        bool init,
        bool flag2,
        uint16_t dmemo,
        uint16_t dmemi,
        uint16_t count,
        uint32_t pitch,     /* Q16.16 */
        uint32_t address)
{
    uint32_t pitch_accu;

    uint16_t ipos = dmemi >> 1;
    uint16_t opos = dmemo >> 1;
    count >>= 1;
    ipos -= 4;

    if (flag2)
        HleWarnMessage(hle->user_defined, "alist_resample: flag2 is not implemented");

    if (init)
        alist_resample_reset(hle, ipos, &pitch_accu);
    else
        alist_resample_load(hle, address, ipos, &pitch_accu);

#if defined(__ARM_NEON)
    /* arqN64: four outputs at a time, when every sample read and written is inside DMEM (its
     * 2048 halfwords, below sample()'s 0xfff wrap) and no output lands on an input. For each output, load
     * the eight halfwords at its even position and pick its four samples in order. The pick depends on
     * whether the position is odd or even, and swaps the halves of each word. Multiply them by the
     * output's LUT row, and add up the four outputs' sums in one go. The saturating narrow matches
     * clamp_s16(sum >> 15). */
    if (count >= 4) {
        uint32_t accu = pitch_accu, last = ipos, n;
        for (n = 0; n < count; ++n) {
            accu += pitch;
            last += accu >> 16;
            accu &= 0xffff;
        }
        /* last is the position after the last output, at or past every output's position. Each output uses
         * the four samples from its position but loads eight. */
        if (last + 8 <= 2048 && (uint32_t)opos + count <= 2048 &&
                ((uint32_t)opos + count <= ipos || last + 4 <= opos)) {
            static const uint8_t pick[2][16] = {
                { 2, 3, 0, 1, 6, 7, 4, 5, 2, 3, 0, 1, 6, 7, 4, 5 },
                { 0, 1, 6, 7, 4, 5, 10, 11, 0, 1, 6, 7, 4, 5, 10, 11 } };
            const uint8x16_t picks[2] = { vld1q_u8(pick[0]), vld1q_u8(pick[1]) };
            int16_t* const buf = (int16_t*)alist_dmem(hle);
            while (count >= 4) {
                int32x4_t p[4];
                int16_t out[4];
                for (n = 0; n < 4; ++n) {
                    const uint8x16_t words = vreinterpretq_u8_s16(vld1q_s16(buf + (ipos & ~1u)));
                    const int16x4_t in = vget_low_s16(vreinterpretq_s16_u8(vqtbl1q_u8(words, picks[ipos & 1])));
                    p[n] = vmull_s16(in, vld1_s16(RESAMPLE_LUT + ((pitch_accu & 0xfc00) >> 8)));
                    pitch_accu += pitch;
                    ipos += (pitch_accu >> 16);
                    pitch_accu &= 0xffff;
                }
                vst1_s16(out, vqshrn_n_s32(vpaddq_s32(vpaddq_s32(p[0], p[1]), vpaddq_s32(p[2], p[3])), 15));
                for (n = 0; n < 4; ++n)
                    *sample(hle, opos++) = out[n];
                count -= 4;
            }
        }
    }
#endif

    while (count != 0) {
        const int16_t* lut = RESAMPLE_LUT + ((pitch_accu & 0xfc00) >> 8);

        *sample(hle, opos++) = clamp_s16( (
            (*sample(hle, ipos    ) * lut[0]) +
            (*sample(hle, ipos + 1) * lut[1]) +
            (*sample(hle, ipos + 2) * lut[2]) +
            (*sample(hle, ipos + 3) * lut[3]) ) >> 15);

        pitch_accu += pitch;
        ipos += (pitch_accu >> 16);
        pitch_accu &= 0xffff;
        --count;
    }

    alist_resample_save(hle, address, ipos, pitch_accu);
}

void alist_resample_zoh(
        struct hle_t* hle,
        uint16_t dmemo,
        uint16_t dmemi,
        uint16_t count,
        uint32_t pitch,
        uint32_t pitch_accu)
{
    uint16_t ipos = dmemi >> 1;
    uint16_t opos = dmemo >> 1;
    count >>= 1;

    while(count != 0) {

        *sample(hle, opos++) = *sample(hle, ipos);

        pitch_accu += pitch;
        ipos += (pitch_accu >> 16);
        pitch_accu &= 0xffff;
        --count;
    }
}

typedef unsigned int (*adpcm_predict_frame_t)(struct hle_t* hle,
                                              int16_t* dst, uint16_t dmemi, unsigned char scale);

static unsigned int adpcm_predict_frame_4bits(struct hle_t* hle,
                                              int16_t* dst, uint16_t dmemi, unsigned char scale)
{
    unsigned int i;
    unsigned int rshift = (scale < 12) ? 12 - scale : 0;

#if defined(__ARM_NEON)
    /* arqN64: all 16 nibbles at once. Each one moves to the top of a halfword and is shifted down
     * arithmetically, high nibble first. */
    uint8_t bytes[8];
    for(i = 0; i < 8; ++i)
        bytes[i] = *alist_u8(hle, dmemi++);
    const uint8x8_t b = vld1_u8(bytes);
    const int16x8_t down = vdupq_n_s16(-(int16_t)rshift);
    const int16x8_t high = vshlq_s16(vreinterpretq_s16_u16(vshll_n_u8(vand_u8(b, vdup_n_u8(0xf0)), 8)), down);
    const int16x8_t low = vshlq_s16(vreinterpretq_s16_u16(vshlq_n_u16(vmovl_u8(vand_u8(b, vdup_n_u8(0x0f))), 12)), down);
    const int16x8x2_t pairs = vzipq_s16(high, low);
    vst1q_s16(dst, pairs.val[0]);
    vst1q_s16(dst + 8, pairs.val[1]);
#else
    for(i = 0; i < 8; ++i) {
        uint8_t byte = *alist_u8(hle, dmemi++);

        *(dst++) = adpcm_predict_sample(byte, 0xf0,  8, rshift);
        *(dst++) = adpcm_predict_sample(byte, 0x0f, 12, rshift);
    }
#endif

    return 8;
}

static unsigned int adpcm_predict_frame_2bits(struct hle_t* hle,
                                              int16_t* dst, uint16_t dmemi, unsigned char scale)
{
    unsigned int i;
    unsigned int rshift = (scale < 14) ? 14 - scale : 0;

    for(i = 0; i < 4; ++i) {
        uint8_t byte = *alist_u8(hle, dmemi++);

        *(dst++) = adpcm_predict_sample(byte, 0xc0,  8, rshift);
        *(dst++) = adpcm_predict_sample(byte, 0x30, 10, rshift);
        *(dst++) = adpcm_predict_sample(byte, 0x0c, 12, rshift);
        *(dst++) = adpcm_predict_sample(byte, 0x03, 14, rshift);
    }

    return 4;
}

void alist_adpcm(
        struct hle_t* hle,
        bool init,
        bool loop,
        bool two_bit_per_sample,
        uint16_t dmemo,
        uint16_t dmemi,
        uint16_t count,
        const int16_t* codebook,
        uint32_t loop_address,
        uint32_t last_frame_address)
{
    int16_t last_frame[16];
    size_t i;

    adpcm_predict_frame_t predict_frame = (two_bit_per_sample)
        ? adpcm_predict_frame_2bits
        : adpcm_predict_frame_4bits;

    assert((count & 0x1f) == 0);

    if (init)
        memset(last_frame, 0, 16*sizeof(last_frame[0]));
    else
        dram_load_u16(hle, (uint16_t*)last_frame, (loop) ? loop_address : last_frame_address, 16);

    for(i = 0; i < 16; ++i, dmemo += 2)
        *alist_s16(hle, dmemo) = last_frame[i];

    while (count != 0) {
        int16_t frame[16];
        uint8_t code = *alist_u8(hle, dmemi++);
        unsigned char scale = (code & 0xf0) >> 4;
        const int16_t* const cb_entry = codebook + ((code & 0xf) << 4);

        dmemi += predict_frame(hle, frame, dmemi, scale);

        adpcm_compute_residuals(last_frame    , frame    , cb_entry, last_frame + 14, 8);
        adpcm_compute_residuals(last_frame + 8, frame + 8, cb_entry, last_frame + 6 , 8);

#if defined(__ARM_NEON)
        /* arqN64: store a word-aligned frame that doesn't wrap at DMEM's end in one go, swapping each
         * word's halves. */
        if (!(dmemo & 3) && dmemo <= 0x1000 - 32) {
            vst1q_s16((int16_t*)(alist_dmem(hle) + dmemo), vrev32q_s16(vld1q_s16(last_frame)));
            vst1q_s16((int16_t*)(alist_dmem(hle) + dmemo + 16), vrev32q_s16(vld1q_s16(last_frame + 8)));
            dmemo += 32;
        } else
#endif
        for(i = 0; i < 16; ++i, dmemo += 2)
            *alist_s16(hle, dmemo) = last_frame[i];

        count -= 32;
    }

    dram_store_u16(hle, (uint16_t*)last_frame, last_frame_address, 16);
}


void alist_filter(
        struct hle_t* hle,
        uint16_t dmem,
        uint16_t count,
        uint32_t address,
        const uint32_t* lut_address)
{
    int x;
    int16_t outbuff[0x3c0];
    int16_t *outp = outbuff;

    /* arqN64: no longer than outbuff, whatever the list says */
    if (count > sizeof(outbuff))
        count = sizeof(outbuff);

    /* arqN64: the tables and the last input as mupen64plus's word-swapped DRAM has them, halfword k
     * being k ^ 1. */
    int16_t lutt6[8], lutt5[8], last[8];
    for (x = 0; x < 8; ++x) {
        lutt6[x] = (int16_t)dram_r16(hle, lut_address[0] + 2 * (x ^ 1));
        lutt5[x] = (int16_t)dram_r16(hle, lut_address[1] + 2 * (x ^ 1));
        last[x]  = (int16_t)dram_r16(hle, address + 2 * (x ^ 1));
    }

    int16_t* in1 = last;
    int16_t* in2 = (int16_t*)(alist_dmem(hle) + dmem);


    for (x = 0; x < 8; ++x) {
        int32_t v = (lutt5[x] + lutt6[x]) >> 1;
        lutt5[x] = lutt6[x] = v;
        dram_w16(hle, lut_address[0] + 2 * (x ^ 1), (uint16_t)v);
        dram_w16(hle, lut_address[1] + 2 * (x ^ 1), (uint16_t)v);
    }

#if defined(__ARM_NEON)
    /* arqN64: put the halfwords of each word in order, with X the eight samples before followed by the
     * eight now, and T[k] = lutt6[k ^ 1]. Then output n is the sum of T[k] * X[n - k] for k from 0 to 7,
     * and all eight outputs come at once from X shifted k lanes along. Their 32-bit sums wrap like the
     * scalar ones, (v + 0x4000) >> 15 is truncated to 16 bits as it's stored, and the halves are swapped
     * back. */
    {
        const int16x8_t taps = vrev32q_s16(vld1q_s16(lutt6));
        const int32x4_t round = vdupq_n_s32(0x4000);
        int16x8_t before = vrev32q_s16(vld1q_s16(in1));
        for (x = 0; x < count; x += 16) {
            const int16x8_t now = vrev32q_s16(vld1q_s16(in2));
            int32x4_t lo = vmull_laneq_s16(vget_low_s16(now), taps, 0), hi = vmull_laneq_s16(vget_high_s16(now), taps, 0);
#define FILTER_TAP(k) { \
            const int16x8_t moved = vextq_s16(before, now, 8 - (k)); \
            lo = vmlal_laneq_s16(lo, vget_low_s16(moved), taps, (k)); \
            hi = vmlal_laneq_s16(hi, vget_high_s16(moved), taps, (k)); }
            FILTER_TAP(1) FILTER_TAP(2) FILTER_TAP(3) FILTER_TAP(4) FILTER_TAP(5) FILTER_TAP(6) FILTER_TAP(7)
#undef FILTER_TAP
            const int16x8_t y = vcombine_s16(vshrn_n_s32(vaddq_s32(lo, round), 15), vshrn_n_s32(vaddq_s32(hi, round), 15));
            vst1q_s16(outp, vrev32q_s16(y));
            before = now;
            in1 = in2;
            in2 += 8;
            outp += 8;
        }
    }
#else
    for (x = 0; x < count; x += 16) {
        int32_t v[8];

        v[1] =  in1[0] * lutt6[6];
        v[1] += in1[3] * lutt6[7];
        v[1] += in1[2] * lutt6[4];
        v[1] += in1[5] * lutt6[5];
        v[1] += in1[4] * lutt6[2];
        v[1] += in1[7] * lutt6[3];
        v[1] += in1[6] * lutt6[0];
        v[1] += in2[1] * lutt6[1]; /* 1 */

        v[0] =  in1[3] * lutt6[6];
        v[0] += in1[2] * lutt6[7];
        v[0] += in1[5] * lutt6[4];
        v[0] += in1[4] * lutt6[5];
        v[0] += in1[7] * lutt6[2];
        v[0] += in1[6] * lutt6[3];
        v[0] += in2[1] * lutt6[0];
        v[0] += in2[0] * lutt6[1];

        v[3] =  in1[2] * lutt6[6];
        v[3] += in1[5] * lutt6[7];
        v[3] += in1[4] * lutt6[4];
        v[3] += in1[7] * lutt6[5];
        v[3] += in1[6] * lutt6[2];
        v[3] += in2[1] * lutt6[3];
        v[3] += in2[0] * lutt6[0];
        v[3] += in2[3] * lutt6[1];

        v[2] =  in1[5] * lutt6[6];
        v[2] += in1[4] * lutt6[7];
        v[2] += in1[7] * lutt6[4];
        v[2] += in1[6] * lutt6[5];
        v[2] += in2[1] * lutt6[2];
        v[2] += in2[0] * lutt6[3];
        v[2] += in2[3] * lutt6[0];
        v[2] += in2[2] * lutt6[1];

        v[5] =  in1[4] * lutt6[6];
        v[5] += in1[7] * lutt6[7];
        v[5] += in1[6] * lutt6[4];
        v[5] += in2[1] * lutt6[5];
        v[5] += in2[0] * lutt6[2];
        v[5] += in2[3] * lutt6[3];
        v[5] += in2[2] * lutt6[0];
        v[5] += in2[5] * lutt6[1];

        v[4] =  in1[7] * lutt6[6];
        v[4] += in1[6] * lutt6[7];
        v[4] += in2[1] * lutt6[4];
        v[4] += in2[0] * lutt6[5];
        v[4] += in2[3] * lutt6[2];
        v[4] += in2[2] * lutt6[3];
        v[4] += in2[5] * lutt6[0];
        v[4] += in2[4] * lutt6[1];

        v[7] =  in1[6] * lutt6[6];
        v[7] += in2[1] * lutt6[7];
        v[7] += in2[0] * lutt6[4];
        v[7] += in2[3] * lutt6[5];
        v[7] += in2[2] * lutt6[2];
        v[7] += in2[5] * lutt6[3];
        v[7] += in2[4] * lutt6[0];
        v[7] += in2[7] * lutt6[1];

        v[6] =  in2[1] * lutt6[6];
        v[6] += in2[0] * lutt6[7];
        v[6] += in2[3] * lutt6[4];
        v[6] += in2[2] * lutt6[5];
        v[6] += in2[5] * lutt6[2];
        v[6] += in2[4] * lutt6[3];
        v[6] += in2[7] * lutt6[0];
        v[6] += in2[6] * lutt6[1];

        outp[1] = ((v[1] + 0x4000) >> 15);
        outp[0] = ((v[0] + 0x4000) >> 15);
        outp[3] = ((v[3] + 0x4000) >> 15);
        outp[2] = ((v[2] + 0x4000) >> 15);
        outp[5] = ((v[5] + 0x4000) >> 15);
        outp[4] = ((v[4] + 0x4000) >> 15);
        outp[7] = ((v[7] + 0x4000) >> 15);
        outp[6] = ((v[6] + 0x4000) >> 15);
        in1 = in2;
        in2 += 8;
        outp += 8;
    }
#endif

    for (x = 0; x < 8; ++x)
        dram_w16(hle, address + 2 * (x ^ 1), (uint16_t)in2[x - 8]);
    memcpy(alist_dmem(hle) + dmem, outbuff, count);
}

void alist_polef(
        struct hle_t* hle,
        bool init,
        uint16_t dmemo,
        uint16_t dmemi,
        uint16_t count,
        uint16_t gain,
        int16_t* table,
        uint32_t address)
{
    int16_t *dst = (int16_t*)(alist_dmem(hle) + dmemo);

    const int16_t* const h1 = table;
          int16_t* const h2 = table + 8;

    unsigned i;
    int16_t l1, l2;
    int16_t h2_before[8];

    count = align(count, 16);

    if (init) {
        l1 = 0;
        l2 = 0;
    }
    else {
        l1 = dram_r16(hle, address + 4);
        l2 = dram_r16(hle, address + 6);
    }

    for(i = 0; i < 8; ++i) {
        h2_before[i] = h2[i];
        h2[i] = (((int32_t)h2[i] * gain) >> 14);
    }

    do
    {
        int16_t frame[8];

        for(i = 0; i < 8; ++i, dmemi += 2)
            frame[i] = *alist_s16(hle, dmemi);

        for(i = 0; i < 8; ++i) {
            int32_t accu = frame[i] * gain;
            accu += h1[i]*l1 + h2_before[i]*l2 + rdot(i, h2, frame);
            dst[i^S] = clamp_s16(accu >> 14);
        }

        l1 = dst[6^S];
        l2 = dst[7^S];

        dst += 8;
        count -= 16;
    } while (count != 0);

    dram_store_u32(hle, (uint32_t*)(dst - 4), address, 2);
}

void alist_iirf(
        struct hle_t* hle,
        bool init,
        uint16_t dmemo,
        uint16_t dmemi,
        uint16_t count,
        int16_t* table,
        uint32_t address)
{
    int16_t *dst = (int16_t*)(alist_dmem(hle) + dmemo);
    int32_t i, prev;
    int16_t frame[8];
    int16_t ibuf[4];
    uint16_t index = 7;


    count = align(count, 16);

    if(init)
    {
        for(i = 0; i < 8; ++i)
            frame[i] = 0;
        ibuf[1] = 0;
        ibuf[2] = 0;
    }
    else
    {
        frame[6] = dram_r16(hle, address + 4);
        frame[7] = dram_r16(hle, address + 6);
        ibuf[1] = (int16_t)dram_r16(hle, address + 8);
        ibuf[2] = (int16_t)dram_r16(hle, address + 10);
    }

    prev = vmulf(table[9], frame[6]) * 2;
    do
    {
        for(i = 0; i < 8; ++i)
        {
            int32_t accu;
            ibuf[index&3] = *alist_s16(hle, dmemi);

            accu = prev + vmulf(table[0], ibuf[index&3]) + vmulf(table[1], ibuf[(index-1)&3]) + vmulf(table[0], ibuf[(index-2)&3]);
            accu += vmulf(table[8], frame[index]) * 2;
            prev = vmulf(table[9], frame[index]) * 2;
            dst[i^S] = frame[i] = accu;

            index=(index+1)&7;
            dmemi += 2;
        }
        dst += 8;
        count -= 0x10;
    } while (count > 0);

    dram_store_u16(hle, (uint16_t*)&frame[6], address + 4, 2);
    dram_store_u16(hle, (uint16_t*)&ibuf[(index-2)&3], address+8, 1);
    dram_store_u16(hle, (uint16_t*)&ibuf[(index-1)&3], address+10, 1);
}

/* Perform a clamped gain, then attenuate it back by an amount */
void alist_overload(struct hle_t* hle, uint16_t dmem, int16_t count, int16_t gain, uint16_t attenuation)
{
    int16_t accu;
    int16_t * sample = (int16_t*)(alist_dmem(hle) + dmem);

    while (count != 0)
    {
        accu = clamp_s16(*sample * gain);
        *sample = (accu * attenuation) >> 16;
        sample++;
        count --;
    }
}
