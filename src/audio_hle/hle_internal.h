/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus-rsp-hle - hle_internal.h                                  *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2014 Bobby Smiles                                       *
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

#ifndef HLE_INTERNAL_H
#define HLE_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "ucodes.h"

/* rsp hle internal state - internal usage only
 * arqN64: only what the audio microcodes use. DRAM is the emulator's RDRAM (big-endian bytes, see
 * memory.h); DMEM is a copy of the RSP's, as host-order words like the rest of this code expects. */
struct hle_t
{
    unsigned char* dram;
    uint32_t dram_mask;
    /* arqN64: the machine's written-pages bytes (struct N64 dirtyPages) */
    unsigned char* dram_dirty;
    unsigned char* dmem;

    /* for user convenience, this will be passed to "external" functions */
    void* user_defined;

    /* arqN64: the task was left to the RSP (HleForwardTask) */
    int forwarded;

    /* arqN64: the run of DRAM bytes written last, told to the machine by hle_written */
    uint32_t written_start, written_end;

    uint8_t dmem_buffer[0x1000];

    /* alist.c: the lists' DMEM between tasks (alist_dmem has it during one) */
    uint8_t alist_buffer[0x1000];

    /* alist_audio.c */
    struct alist_audio_t alist_audio;

    /* alist_naudio.c */
    struct alist_naudio_t alist_naudio;

    /* alist_nead.c */
    struct alist_nead_t alist_nead;

    /* mp3.c */
    uint8_t  mp3_buffer[0x1000];
};

/* arqN64: what audioHle allocates. A list's commands give DMEM addresses and lengths of 16 bits, which the
 * routines don't check, and one that a game's bug or a cheat has scrambled can reach far past DMEM's 4 KB. So
 * the lists run in a copy with room around it for any address with any length: up to 0xffff, and 0x20000 bytes
 * from there (alist_interleave's output, twice its count), or 16 bytes before 0 (alist_filter with no length). It's
 * outside struct hle_t, which save states hold. */
enum { ALIST_BEFORE = 0x40, ALIST_ROOM = 0x30100 };

struct hle_room_t
{
    struct hle_t hle;
    uint8_t before[ALIST_BEFORE] __attribute__((aligned(16)));
    uint8_t dmem[ALIST_ROOM];
};

static inline uint8_t* alist_dmem(struct hle_t* hle)
{
    return (uint8_t*)hle + offsetof(struct hle_room_t, dmem);
}

/* some mips interface interrupt flags */
#define MI_INTR_SP                  0x1

/* some rsp status flags */
#define SP_STATUS_HALT             0x1
#define SP_STATUS_BROKE            0x2
#define SP_STATUS_INTR_ON_BREAK    0x40
#define SP_STATUS_TASKDONE         0x200

void rsp_break(struct hle_t* hle, unsigned int setbits);
void hle_written(struct hle_t* hle);

#endif

