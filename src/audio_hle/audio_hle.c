/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus-rsp-hle - hle.c (audio task detection), arqN64 glue      *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2012 Bobby Smiles                                       *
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

/* arqN64: the audio tasks of mupen64plus-rsp-hle for HLE accuracy, which puts speed first. A task
 * whose microcode isn't one of these is left to the RSP. */

#include <stdarg.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../n64.h"
#include "alist.h"
#include "common.h"
#include "hle_external.h"
#include "hle_internal.h"
#include "memory.h"
#include "ucodes.h"

static ucode_func_t try_audio_task_detection(struct hle_t* hle)
{
    /* identify audio ucode by using the content of ucode_data */
    uint32_t ucode_data = *dmem_u32(hle, TASK_UCODE_DATA);
    uint32_t v;

    if (dram_r32(hle, ucode_data) == 0x00000001) {
        if (dram_r32(hle, ucode_data + 0x30) == 0xf0000f00) {
            v = dram_r32(hle, ucode_data + 0x28);
            switch(v)
            {
            case 0x1e24138c: /* audio ABI (most common) */
                return &alist_process_audio;
            case 0x1dc8138c: /* a 1997 first-person spy shooter */
                return &alist_process_audio_1dc8138c;
            case 0x1e3c1390: /* a 1997 demolition game, a 1997 kart racer */
                return &alist_process_audio_1e3c1390;
            }
        } else {
            v = dram_r32(hle, ucode_data + 0x10);
            switch(v)
            {
            case 0x11181350: /* a 1996 kart racer, a 1996 jet-ski racer (E) */
                return &alist_process_nead_11181350;
            case 0x111812e0: /* a 1997 space shooter (J) */
                return &alist_process_nead_111812e0;
            case 0x110412ac: /* the 1996 jet-ski racer (J RevB) */
                return &alist_process_nead_110412ac;
            case 0x110412cc: /* the 1997 space shooter (except J) */
                return &alist_process_nead_110412cc;
            case 0x1cd01250: /* a 1998 futuristic racer */
                return &alist_process_nead_1cd01250;
            case 0x1f08122c: /* a 1997 side-scrolling platformer */
                return &alist_process_nead_1f08122c;
            case 0x1f38122c: /* a 1998 snowboarding game */
                return &alist_process_nead_1f38122c;
            case 0x1f681230: /* a 1998 action adventure / its 2000 sequel (J, J RevA) */
                return &alist_process_nead_1f681230;
            case 0x1f801250: /* the sequel (except J, J RevA, E Beta), a 2000 turn-based battler */
                return &alist_process_nead_1f801250;
            case 0x109411f8: /* the sequel (E Beta) */
                return &alist_process_nead_109411f8;
            case 0x1eac11b8: /* a 2001 life simulation game */
                return &alist_process_nead_1eac11b8;
            case 0x00010010: /* MusyX v2 (two 2000 action games) */
                return &musyx_v2_task;
            /* arqN64: a 64DD movie maker and the futuristic racer's 64DD expansion run on the RSP. */
            }
        }
    } else {
        v = dram_r32(hle, ucode_data + 0x10);
        switch(v)
        {
        case 0x00000001: /* MusyX v1
            ten games from 1998 to 2000: racers, shooters,
            sports and action games */
            return &musyx_v1_task;
        case 0x0000127c: /* naudio (many games) */
            return &alist_process_naudio;
        case 0x00001280: /* a 1998 3D platformer */
            return &alist_process_naudio_00001280;
        case 0x1c58126c: /* a 1999 3D platformer */
            return &alist_process_naudio_1c58126c;
        case 0x1ae8143c: /* four 1999-2000 games: a platformer, two shooters, a kart racer */
            return &alist_process_naudio_mp3;
        case 0x1ab0140c: /* a 2001 3D platformer */
            return &alist_process_naudio_1ab0140c;
        }
    }

    return NULL;
}

/* arqN64: the video microcodes of video_frames.c and hvqm.c (graphics tasks), from hle.c's
 * try_normal_task_detection. */
static ucode_func_t try_video_task_detection(struct hle_t* hle)
{
    uint32_t ucode = *dmem_u32(hle, TASK_UCODE);
    unsigned int sum = 0;

    for (uint32_t i = 0; i < 256; ++i)
        sum += dram_r8(hle, ucode + i);

    /* a 1999 survival horror game */
    switch (sum) {

    case 0x450f:
        return &resize_bilinear_task;

    case 0x3b44:
        return &decode_video_frame_task;

    case 0x3d84:
        return &fill_video_double_buffer_task;
    }

    /* HVQM */
    sum = 0;
    for (uint32_t i = 0; i < 1488; ++i)
        sum += dram_r8(hle, ucode + i);
    switch (sum) {
    case 0x19495:
        return &hvqm2_decode_sp1_task;

    case 0x19728:
        return &hvqm2_decode_sp2_task;
    }

    return NULL;
}

/* The audio task in DMEM (type 2), or a graphics task of video_frames.c's or hvqm.c's, run on dram when its microcode is
 * known: the cycles its microcode takes. 0 leaves it alone. */
static uint64_t audioHleRun(struct N64* n, uint8_t* dram)
{
    uint32_t type = be32(&n->sp.mem[0xFC0]);
    if (type != 1 && type != 2) {
        return 0;
    }
    if (!n->hleAudio && !(n->hleAudio = audioHleNew())) {
        return 0;
    }
    struct hle_t* hle = n->hleAudio;
    hle->dram = dram;
    hle->dram_mask = RDRAM_SIZE - 1;
    hle->dram_dirty = n->dirtyPages;
    hle->dmem = hle->dmem_buffer;
    hle->user_defined = n;
    for (unsigned i = 0; i < 0x1000; ++i) {
        hle->dmem[i ^ S8] = n->sp.mem[i];
    }
    ucode_func_t run = type == 2 ? try_audio_task_detection(hle) : try_video_task_detection(hle);
    if (!run) {
        return 0;
    }
    memcpy(alist_dmem(hle), hle->alist_buffer, sizeof(hle->alist_buffer));
    run(hle);
    memcpy(hle->alist_buffer, alist_dmem(hle), sizeof(hle->alist_buffer));
    hle_written(hle);
    /* Video frames take their microcode's time on the RSP, which a game's threads wait out (its music
     * stops when they end early). */
    return run == &decode_video_frame_task ? 407600 : run == &fill_video_double_buffer_task ? 422900 : 4096;
}

/* arqN64: the bytes of DRAM the task wrote last, for the machine (the RDP's pages, compiled code);
 * not for the copy N64AUDIOCHECK runs on. */
void hle_written(struct hle_t* hle)
{
    struct N64* n = hle->user_defined;
    if (hle->written_end > hle->written_start && hle->dram == n->rdram)
        n64RdramWrite(n, hle->written_start, hle->written_end - hle->written_start);
    hle->written_start = hle->written_end = 0;
}

/* The audio (or video) task in DMEM run here, done a little later; false leaves it to the RSP. */
bool audioHle(struct N64* n)
{
    bool graphics = be32(&n->sp.mem[0xFC0]) == 1;
    uint64_t const time = graphics && n->gfxRsp ? 0 : audioHleRun(n, n->rdram);
    if (!time) {
        return false;
    }
    n->stats.audioHleTasks += !graphics;
    n->sp.hleDoneAt = n->cycles + time;
    return true;
}

/* N64AUDIOCHECK=1 (with the RSP running audio): each audio task also run here on a copy of RDRAM
 * as it starts, and what it wrote compared with what the microcode wrote when the RSP halts. */
static uint8_t *checkBefore, *checkHle;
static uint64_t checkTask;

void audioCheckStart(struct N64* n)
{
    uint32_t type = be32(&n->sp.mem[0xFC0]);
    if (!getenv("N64AUDIOCHECK") || checkBefore || (type != 1 && type != 2)) {
        return;
    }
    checkBefore = malloc(RDRAM_SIZE);
    checkHle = malloc(RDRAM_SIZE);
    memcpy(checkBefore, n->rdram, RDRAM_SIZE);
    memcpy(checkHle, n->rdram, RDRAM_SIZE);
    if (!audioHleRun(n, checkHle)) {
        if (type == 2)
            printf("AUDIOCHECK task %llu: microcode not known\n", (unsigned long long) ++checkTask);
        free(checkBefore);
        free(checkHle);
        checkBefore = checkHle = NULL;
    }
}

void audioCheckEnd(struct N64* n)
{
    if (!checkBefore) {
        return;
    }
    uint32_t wrong = 0, missing = 0, first = 0;
    for (uint32_t i = 0; i < RDRAM_SIZE; ++i) {
        if (checkHle[i] != checkBefore[i] && checkHle[i] != n->rdram[i]) {
            if (!wrong++) {
                first = i;
            }
        } else if (checkHle[i] == checkBefore[i] && n->rdram[i] != checkBefore[i]) {
            ++missing;
        }
    }
    printf("AUDIOCHECK task %llu (rsp task %llu): %u bytes wrong (first %06x hle %02x rsp %02x), %u written only by the rsp\n",
           (unsigned long long) ++checkTask, (unsigned long long) n->stats.rspTasks, wrong, first, checkHle[first], n->rdram[first], missing);
    free(checkBefore);
    free(checkHle);
    checkBefore = checkHle = NULL;
}

void rsp_break(struct hle_t* hle, unsigned int setbits)
{
}

int HleForwardTask(void* user_defined)
{
    return 0;
}

void HleVerboseMessage(void* user_defined, const char *message, ...)
{
}

void HleInfoMessage(void* user_defined, const char *message, ...)
{
}

void HleWarnMessage(void* user_defined, const char *message, ...)
{
}

void HleErrorMessage(void* user_defined, const char *message, ...)
{
    va_list args;
    va_start(args, message);
    vfprintf(stderr, message, args);
    va_end(args);
    fputc('\n', stderr);
}

struct hle_t* audioHleNew(void)
{
    struct hle_room_t* room = calloc(1, sizeof(*room));
    return room ? &room->hle : NULL;
}

size_t audioHleStateSize(void)
{
    return sizeof(struct hle_t);
}

/* A state's copy: its pointers, which each task sets again (audioHleRun), as zeros. The copy may
 * not be aligned for struct hle_t, so the pointers are cleared as bytes. */
void audioHleStateGet(const struct hle_t* hle, void* out)
{
    uint8_t* copy = out;
    memcpy(copy, hle, sizeof(*hle));
    memset(copy + offsetof(struct hle_t, dram), 0, sizeof(hle->dram));
    memset(copy + offsetof(struct hle_t, dram_dirty), 0, sizeof(hle->dram_dirty));
    memset(copy + offsetof(struct hle_t, dmem), 0, sizeof(hle->dmem));
    memset(copy + offsetof(struct hle_t, user_defined), 0, sizeof(hle->user_defined));
}
