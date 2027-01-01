/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "n64.h"
#include "rdp.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// Save states, taken between fields: struct N64 but for compiled code's tables, then the RDRAM the
// console has (4 MiB without the Expansion Pak) and its hidden bits four to a byte, the RDP's state
// and the HLE renderer's and audio HLE's (zeros where there is none yet). Loading keeps the running
// machine's host pointers, caches and settings, throws its compiled code away, and the renderer
// threads, GPU RDP and GL renderer start again from the loaded RDP. Compiled code stays where the
// state's code is the same. Only the build that made a state loads it, with the Expansion Pak as it
// was: the header holds the sizes. Quick states (run-ahead and rollback, many a second) leave the GL
// renderer's pictures on the GPU and the renderer as it is: the machine is exact, a picture not yet
// given back to RDRAM may not be. They leave out RDRAM's hidden bits, which only the RDP's own
// drawing and the VI's filters read, when the GL renderer draws.

enum { STATE_VERSION = 2, HAS_RDP = 1, HAS_HLE = 2, HAS_AUDIO = 4 };

struct StateHeader {
	char magic[4];
	uint32_t version, machine, rdp, hle, audio, has, ram;
};

// The parts of struct N64 left out, the running machine's kept: compiled code's tables, the HLE check's
// counts (N64HLECHECK), and the RDP's test mode and all after it.
#define PART(first, last) { offsetof(struct N64, first), offsetof(struct N64, last) + sizeof(((struct N64*) 0)->last) }
static const struct {
	size_t from, to;
} notSaved[] = { PART(checkCounts, checkLen), PART(blockPage, blockPage), PART(codeWords, codeWords),
	             PART(jitTable, jitTable), PART(vpageFilled, vpageFilled), PART(rspTable, rspVariants),
	             { offsetof(struct N64, spans), sizeof(struct N64) } };
#define PARTS (sizeof(notSaved) / sizeof(*notSaved))

// The sizes since 1.10's states: with other ones every state saved before is refused.
_Static_assert(sizeof(void*) != 8 || (offsetof(struct N64, spans) == 1174816 && RDP_SAVED == 5216), "save states from earlier versions no longer load");

static size_t machineSize(void) {
	size_t size = sizeof(struct N64);
	for (size_t i = 0; i < PARTS; ++i) {
		size -= notSaved[i].to - notSaved[i].from;
	}
	return size;
}

static size_t stateSizeWith(uint32_t ram) {
	return sizeof(struct StateHeader) + machineSize() + ram + ram / 8 + RDP_SAVED + hleStateSize() + audioHleStateSize();
}

size_t n64StateSize(const struct N64* n) {
	return stateSizeWith(n ? n->ramSize : RDRAM_SIZE);
}

static void header(struct StateHeader* h, uint32_t has, uint32_t ram) {
	*h = (struct StateHeader) { { 'A', 'N', '6', '4' }, STATE_VERSION, offsetof(struct N64, spans), RDP_SAVED, (uint32_t) hleStateSize(),
		                        (uint32_t) audioHleStateSize(), has, ram };
}

// Where a field of struct N64 is in a state's machine (the bytes after the header): the parts left
// out (notSaved) move it down.
static size_t inMachine(size_t offset) {
	size_t skipped = 0;
	for (size_t i = 0; i < PARTS && notSaved[i].from <= offset; ++i) {
		skipped += notSaved[i].to - notSaved[i].from;
	}
	return offset - skipped;
}

// A field of struct N64 in a state's machine: value, or zeros.
static void place(uint8_t* machine, size_t offset, const void* value, size_t size) {
	value ? memcpy(machine + inMachine(offset), value, size) : memset(machine + inMachine(offset), 0, size);
}
#define PLACE(field, value) place(machine, offsetof(struct N64, field), (value), sizeof(((struct N64*) 0)->field))
#define BLANK(field) PLACE(field, NULL)
#define TAKE(field, value) memcpy((value), machine + inMachine(offsetof(struct N64, field)), sizeof(((struct N64*) 0)->field))

#define ELEMENTS(field) (int) (sizeof(((struct N64*) 0)->field) / sizeof(((struct N64*) 0)->field[0]))

// A state's machine with what the code indexes with, or divides by, as the machine itself keeps it:
// the RDRAM the header says; the full syncs queued behind the pending one; the words of an RDP command
// not yet whole; the AI's buffers queued and its rate, as its register takes it; the graphics
// microcodes MLE runs at high level; the idle loop's traced loads; the D-cache line being filled; the
// Transfer Paks' cartridge RAM; and the clocks, at one of the overclock's ratios (1 to 4 in halves)
// with the CPU's Count and the field's cycles at it.
static bool machineFits(const uint8_t* machine, uint32_t ram) {
	int syncQueued, partialWords, aiQueued, gfxHighCount, loads, passLoads;
	uint32_t ramSize, dacrate, fillLine, ocNum, ocDen, countCycles;
	uint64_t fieldCycles;
	TAKE(ramSize, &ramSize), TAKE(dp.syncQueued, &syncQueued), TAKE(dp.partialWords, &partialWords);
	TAKE(ai.queued, &aiQueued), TAKE(ai.dacrate, &dacrate), TAKE(sp.gfxHighCount, &gfxHighCount);
	TAKE(idle.loads, &loads), TAKE(idle.passLoads, &passLoads), TAKE(cpu.fillLine, &fillLine);
	TAKE(ocNum, &ocNum), TAKE(ocDen, &ocDen), TAKE(countCycles, &countCycles), TAKE(fieldCycles, &fieldCycles);
	if (ramSize != ram || syncQueued < 0 || syncQueued > ELEMENTS(dp.syncQueue) || partialWords < 0 ||
	    partialWords >= ELEMENTS(dp.partial) || aiQueued < 0 || aiQueued > ELEMENTS(ai.queueLen) || dacrate > 0x3FFF ||
	    gfxHighCount < 0 || gfxHighCount > ELEMENTS(sp.gfxHigh) || loads < 0 || loads > ELEMENTS(idle.load) ||
	    passLoads < 0 || passLoads > ELEMENTS(idle.load) || fillLine >= (uint32_t) ELEMENTS(cpu.dcacheTag)) {
		return false;
	}
	for (size_t i = 0; i < 4; ++i) {
		uint32_t cartRam;
		memcpy(&cartRam, machine + inMachine(offsetof(struct N64, tpak[0].cart.ramSize) + i * sizeof(struct TransferPak)), sizeof(cartRam));
		if (cartRam > sizeof(((struct N64*) 0)->tpak[0].cart.ram)) {
			return false;
		}
	}
	if ((ocDen != 1 && ocDen != 2) || ocNum < ocDen || ocNum > 4 * ocDen || countCycles != 2 * ocNum / ocDen) {
		return false;
	}
	return fieldCycles == (uint64_t) CPU_HZ / 50 * ocNum / ocDen || fieldCycles == (uint64_t) CPU_HZ / 60 * ocNum / ocDen;
}

// What a load takes from the running machine (n64StateLoad) saved as zeros, so two machines in the
// same state save the same bytes: netplay compares states by their checksums, and pointers, compiled
// code's bookkeeping and the host's FPU mode differ from one machine (and CPU) to the next. compat
// and fast stay, and pageFlags' marks of what the RSP has read: a load reads them. pollTried (a64's compiled poll loops) needs nothing back: a
// block entered sets it anew; nor do jitLimit and jitFire (cpuJitReady sets them before compiled code
// runs), cachedAccess (each translation sets it), and curPc and inDelay (set before anything that can
// raise an exception; blocks set them only there, and which instructions those are depends on what is
// compiled and mapped so far), so the recompilers and the interpreter save the same.
static void blankRunning(uint8_t* machine) {
	BLANK(rdram), BLANK(hidden), BLANK(rom), BLANK(romSize), BLANK(cheat.flash);
	BLANK(rdp), BLANK(hle), BLANK(hleAudio), BLANK(isViewer);
	BLANK(hleCheck), BLANK(gfxRsp), BLANK(hleShortTasks), BLANK(fle), BLANK(slice), BLANK(accuracy), BLANK(opCycles);
	BLANK(emulatorLike), BLANK(rspPlainTiming), BLANK(ocWantNum), BLANK(ocWantDen);
	BLANK(quickSi), BLANK(quickPi), BLANK(quickRdp), BLANK(rdpPending), BLANK(dirtyPages);
	uint8_t* const flags = machine + inMachine(offsetof(struct N64, pageFlags));
	for (uint32_t p = 0; p <= (RDRAM_SIZE >> 12); ++p) {
		flags[p] = p < (RDRAM_SIZE >> 12) ? flags[p] & PAGE_RSP_READS : 0;
	}
	BLANK(blockGen), BLANK(codeGen), BLANK(useBlocks), BLANK(useJit);
	BLANK(jitArena), BLANK(jitUsed), BLANK(jitEnter), BLANK(jitLeave), BLANK(jitRedispatch);
	BLANK(links), BLANK(linkCount), BLANK(linkCap), BLANK(linkGen), BLANK(vpages), BLANK(vpageFillCount);
	BLANK(useRspJit), BLANK(rspArena), BLANK(rspUsed), BLANK(rspEnter), BLANK(rspLeave), BLANK(rspCodeGen);
	BLANK(rdpTap), BLANK(rdpThreads), BLANK(rdpGpu), BLANK(rdpGl), BLANK(glr), BLANK(glrScale);
	BLANK(rspThread), BLANK(rspWindow), BLANK(viGpu), BLANK(viFilters), BLANK(glrHost), BLANK(gpuDevice), BLANK(gpuDeviceFailed);
	BLANK(viProgram), BLANK(viNoBuffer), BLANK(picture), BLANK(pictureWidth), BLANK(pictureHeight), BLANK(pictureCapacityWidth);
	BLANK(pictureCapacityHeight), BLANK(pictureReadback), BLANK(pictureReadbackSize), BLANK(skip.on), BLANK(skip.automatic);
	BLANK(lastPicture), BLANK(viKept), BLANK(viPool), BLANK(lastWidth), BLANK(lastHeight), BLANK(settings);
	BLANK(audio), BLANK(audioCapacity), BLANK(audioCount), BLANK(plugged), BLANK(pak), BLANK(pad);
	for (int i = 0; i < 4; ++i) {
		BLANK(tpak[i].cart.rom), BLANK(tpak[i].cart.romSize);
	}
	BLANK(unimplemented), BLANK(stats), BLANK(dd.ipl), BLANK(dd.disk), BLANK(dd.diskSize), BLANK(idle.enabled);
	BLANK(catchingUp), BLANK(saveDirty), BLANK(cpu.mxcsr), BLANK(cpu.pollTried);
	BLANK(jitLimit), BLANK(jitFire), BLANK(cpu.cachedAccess), BLANK(cpu.curPc), BLANK(cpu.inDelay);
}

// Copies size bytes from from (or zeros) to *at and moves on.
static void put(uint8_t** at, const void* from, size_t size) {
	from ? memcpy(*at, from, size) : memset(*at, 0, size);
	*at += size;
}

// The hidden bits, a byte (0 to 3) for each halfword, four to a byte in the state: eight at a time,
// each pair of bits shifted down beside the last (a little-endian host).
static void packHidden(uint8_t* to, const uint8_t* from, size_t size) {
	for (size_t i = 0; i < size; i += 2, from += 8) {
		uint64_t x;
		memcpy(&x, from, 8);
		x = (x | x >> 6) & 0x000F000F000F000Full;
		x = (x | x >> 12) & 0x000000FF000000FFull;
		uint16_t const packed = (uint16_t) (x | x >> 24);
		memcpy(to + i, &packed, 2);
	}
}

static void unpackHidden(uint8_t* to, const uint8_t* from, size_t size) {
	for (size_t i = 0; i < size; i += 2, to += 8) {
		uint16_t packed;
		memcpy(&packed, from + i, 2);
		uint64_t x = packed;
		x = (x | x << 24) & 0x000000FF000000FFull;
		x = (x | x << 12) & 0x000F000F000F000Full;
		x = (x | x << 6) & 0x0303030303030303ull;
		memcpy(to, &x, 8);
	}
}

static bool zeros(const uint8_t* p, size_t size) {
	uint64_t any = 0;
	for (size_t i = 0; i < size; i += 8) {
		uint64_t w;
		memcpy(&w, p + i, 8);
		any |= w;
	}
	return !any;
}

// Without the Expansion Pak the state has no RDRAM above 4 MiB, memory the console doesn't have then,
// which only the RDP, the VI and the HLE renderers still reach (a game made for 4 MiB doesn't point
// them there): anything they wrote there goes as the state is taken too, so the game goes on the
// same from the state as without it.
static void clearAbove(struct N64* n, uint32_t ram) {
	if (!zeros(n->rdram + ram, RDRAM_SIZE - ram)) {
		n64RdramWrite(n, ram, RDRAM_SIZE - ram);
		memset(n->rdram + ram, 0, RDRAM_SIZE - ram);
	}
	if (!zeros(n->hidden + ram / 2, (RDRAM_SIZE - ram) / 2)) {
		memset(n->hidden + ram / 2, 0, (RDRAM_SIZE - ram) / 2);
	}
}

bool n64StateSave(struct N64* n, void* data, size_t size, bool quick) {
	if (size < n64StateSize(n)) {
		return false;
	}
	if (n->rspThread) {
		if (!quick || !rspThreadQuickSave(n)) {
			rspThreadHleJoin(n);
		}
		rspThreadJoin(n);
	}
	// What the renderers and the GPU drew goes to RDRAM first.
	bool const keepGl = quick && n->glr;
	struct GlrOwned* const owned = n->glr && !keepGl && n->rdpPending ? malloc(sizeof(*owned)) : NULL;
	if (owned) {
		glrOwned(n, owned);
	}
	if (!keepGl) {
		rdpWait(n);
	}
	uint32_t const ram = n->ramSize;
	if (ram < RDRAM_SIZE) {
		clearAbove(n, ram);
	}
	uint8_t* at = data;
	struct StateHeader h;
	header(&h, (n->rdp ? HAS_RDP : 0) | (n->hle ? HAS_HLE : 0) | (n->hleAudio ? HAS_AUDIO : 0), ram);
	put(&at, &h, sizeof(h));
	size_t from = 0;
	for (size_t i = 0; i < PARTS; ++i) {
		put(&at, (const uint8_t*) n + from, notSaved[i].from - from);
		from = notSaved[i].to;
	}
	put(&at, (const uint8_t*) n + from, sizeof(*n) - from);
	uint8_t* const machine = at - machineSize();
	blankRunning(machine);
	// What the RSP's thread keeps goes where the activity counts were, so states keep their size.
	_Static_assert(RSP_THREAD_SAVED <= sizeof(n->stats), "room for the RSP's thread");
	rspThreadStateGet(n, machine + inMachine(offsetof(struct N64, stats)));
	// Without the D-cache's data kept (mle and hle, where RDRAM has it), what the lines hold isn't
	// used, and a load to lle fills them from RDRAM (cpuCachesFromState).
	if (n->compat || n->fast) {
		BLANK(cpu.dcacheData);
	}
	// The timer's check as the CPU makes it before its next instruction (cpuStep, cpuJitReady): where
	// it was made last depends on where compiled code ends its blocks, which differs between the
	// recompilers, and the machine goes on the same either way.
	uint32_t const now = cpuCount(n), last = n->cpu.lastCount;
	uint64_t cause = n->cpu.cop0[CP0_CAUSE];
	if ((uint32_t) ((uint32_t) n->cpu.cop0[CP0_COMPARE] - last - 1) < now - last) {
		cause |= 0x8000;
	}
	PLACE(cpu.lastCount, &now);
	PLACE(cpu.cop0[CP0_CAUSE], &cause);
	// The idle loop's traced loads past those its passes are checked against: what a pass traced
	// again from where a slice left it put there, which no one reads before the next trace writes it.
	int const kept = n->idle.on ? n->idle.passLoads : 0;
	size_t const loadSize = sizeof(n->idle.load[0]);
	PLACE(idle.loads, &kept);
	place(machine, offsetof(struct N64, idle.load) + (size_t) kept * loadSize, NULL, (sizeof(n->idle.load) / loadSize - (size_t) kept) * loadSize);
	put(&at, n->rdram, ram);
	if (keepGl) {
		put(&at, NULL, ram / 8);
	} else {
		packHidden(at, n->hidden, ram / 8);
		at += ram / 8;
	}
	struct RDP* rdp = n->rdp ? malloc(sizeof(*rdp)) : NULL;
	if (rdp) {
		rdpStateGet(n, rdp);
		// (pointers, which a load makes again: rdpStateLoad)
		rdp->tmemSource = NULL, rdp->renderers = NULL, rdp->gpu = NULL;
		for (int i = 0; i < 2; ++i) {
			struct Stage* s = &rdp->stage[i];
			struct Input* const inputs[4] = { &s->a, &s->b, &s->m, &s->d };
			for (int j = 0; j < 4; ++j) {
				// (with the bytes no field uses, which the compiler may leave as they were)
				int const step = inputs[j]->step;
				memset(inputs[j], 0, sizeof(*inputs[j]));
				memcpy(&inputs[j]->step, &step, sizeof(step));
			}
			memset(s->alpha, 0, sizeof(s->alpha));
			size_t const used = offsetof(struct Stage, readsCombined) + sizeof(s->readsCombined);
			memset((uint8_t*) s + used, 0, sizeof(*s) - used);
		}
		rdpKeyPut(rdp);
	}
	put(&at, rdp, RDP_SAVED);
	free(rdp);
	put(&at, n->hle, hleStateSize());
	if (n->hle) {
		hleStateBlank(at - hleStateSize());
	}
	if (n->hleAudio) {
		audioHleStateGet(n->hleAudio, at);
		at += audioHleStateSize();
	} else {
		put(&at, NULL, audioHleStateSize());
	}
	if (owned) {
		glrOwn(n, owned);
		free(owned);
	}
	if (keepGl) {
		glrQuickSaved(n);
	}
	if (quick) {
		n->viBlankFramesQuick = n->viBlankFrames;
	}
	return true;
}

// Builds between 1.11 and 1.12 saved eight bytes more in front of viProgram, and eight at the machine's end.
// Their state without them, to be freed, or NULL.
enum { EXTRA = 8 };
static uint8_t* withoutExtra(const uint8_t* data, size_t size, struct StateHeader h) {
	size_t const at = sizeof(h) + inMachine(offsetof(struct N64, viProgram)), end = sizeof(h) + machineSize();
	uint8_t* const state = size > end + 2 * EXTRA ? malloc(size - 2 * EXTRA) : NULL;
	if (state) {
		h.machine -= EXTRA;
		memcpy(state, data, at);
		memcpy(state, &h, sizeof(h));
		memcpy(state + at, data + at + EXTRA, end - at);
		memcpy(state + end, data + end + 2 * EXTRA, size - 2 * EXTRA - end);
	}
	return state;
}

bool n64StateLoad(struct N64* n, const void* data, size_t size, bool quick) {
	struct StateHeader h, want;
	if (size < sizeof(h)) {
		return false;
	}
	memcpy(&h, data, sizeof(h));
	// The machine takes the state's memory, with the Expansion Pak or without.
	if (h.ram != RDRAM_SIZE && h.ram != RDRAM_SIZE / 2) {
		return false;
	}
	header(&want, h.has, h.ram);
	if (h.machine == want.machine + EXTRA) {
		uint8_t* const state = withoutExtra(data, size, h);
		bool const loaded = state && n64StateLoad(n, state, size - 2 * EXTRA, quick);
		free(state);
		return loaded;
	}
	if (memcmp(&h, &want, sizeof(h)) || size < stateSizeWith(h.ram)) {
		return false;
	}
	// A state can come from a file or a netplay host: what it says the machine and the HLE renderer
	// index with is checked before any of it is taken, and one out of range is refused, the running
	// machine as it was. (One this build saved never is.)
	const uint8_t* const machine = (const uint8_t*) data + sizeof(h);
	if (!machineFits(machine, h.ram)) {
		return false;
	}
	if ((h.has & HAS_HLE) && !hleStateFits(machine + machineSize() + h.ram + h.ram / 8 + RDP_SAVED)) {
		return false;
	}
	struct N64* was = malloc(sizeof(*was));
	if (!was) {
		return false;
	}
	if (n->rspThread) {
		rspThreadDrop(n);
	}
	bool const keepGl = quick && n->glr;
	struct GlrOwned* owned = n->glr && !keepGl && n->rdpPending && n->ramSize == h.ram ? malloc(sizeof(*owned) + h.ram / 8) : NULL;
	if (owned) {
		glrOwned(n, owned);
	}
	if (!keepGl) {
		rdpWait(n);
	}
	if (owned) {
		const uint8_t* const ramAt = machine + machineSize();
		uint8_t* const packed = (uint8_t*) (owned + 1);
		packHidden(packed, n->hidden, h.ram / 8);
		glrOwnedSame(n, owned, ramAt, ramAt + h.ram, packed);
	}
	memcpy(was, n, sizeof(*was));
	const uint8_t* at = (const uint8_t*) data + sizeof(h);
	size_t from = 0;
	for (size_t i = 0; i < PARTS; ++i) {
		memcpy((uint8_t*) n + from, at, notSaved[i].from - from);
		at += notSaved[i].from - from;
		from = notSaved[i].to;
	}
	memcpy((uint8_t*) n + from, at, sizeof(*n) - from);
	at += sizeof(*n) - from;
	bool const keptData = !n->compat && !n->fast;

	// The running machine's memory, code, renderers, settings and input.
	n->rdram = was->rdram, n->hidden = was->hidden, n->rom = was->rom, n->romSize = was->romSize;
	n->cheat.flash = was->cheat.flash;
	n->rdp = was->rdp, n->hle = was->hle, n->hleAudio = was->hleAudio, n->isViewer = was->isViewer;
	n->hleCheck = was->hleCheck, n->gfxRsp = was->gfxRsp, n->hleShortTasks = was->hleShortTasks, n->fle = was->fle, n->slice = was->slice, n->accuracy = was->accuracy, n->compat = was->compat, n->emulatorLike = was->emulatorLike, n->rspPlainTiming = was->rspPlainTiming;
	// Fast's CPU has the caches' timing for its first fields, then goes without: a state from before the change
	// goes back to it, its caches as they were (n64RunField).
	n->fast = n->accuracy == ACCURACY_HLE ? n->fast : was->fast;
	bool const sameTiming = n->fast == was->fast;
	n->opCycles = sameTiming ? was->opCycles : n->fast ? 2 : 1;
	n->ocWantNum = was->ocWantNum, n->ocWantDen = was->ocWantDen;
	n->quickSi = was->quickSi, n->quickPi = was->quickPi, n->quickRdp = was->quickRdp;
	// The GL renderer kept, its pages stay flagged for giving back what it drew. The pages the RSP's task has
	// read are the state's: a store to one waits for the RSP, which would be elsewhere without.
	for (uint32_t p = 0; p < (RDRAM_SIZE >> 12); ++p) {
		n->pageFlags[p] = (was->pageFlags[p] & (keepGl ? 0xFF & ~PAGE_RSP_READS : PAGE_CODE)) | (n->pageFlags[p] & PAGE_RSP_READS);
	}
	// Pending work is this machine's renderers', never the state's (another machine's, with netplay).
	n->rdpPending = keepGl && was->rdpPending;
	n->pageFlags[RDRAM_SIZE >> 12] = 0xFF;
	// The same TLB maps the same: the code for each address and the pages found stand.
	bool const sameRam = n->ramSize == was->ramSize;
	bool const sameTlb = sameRam && !memcmp(n->cpu.tlb, was->cpu.tlb, sizeof(n->cpu.tlb));
	n->blockGen = was->blockGen + !sameTlb;
	n->codeGen = was->codeGen + 1;
	n->useBlocks = was->useBlocks, n->useJit = was->useJit;
	n->jitArena = was->jitArena, n->jitUsed = was->jitUsed, n->jitEnter = was->jitEnter, n->jitLeave = was->jitLeave;
	n->jitRedispatch = was->jitRedispatch;
	n->links = was->links, n->linkCount = was->linkCount, n->linkCap = was->linkCap, n->linkGen = was->linkGen;
	n->vpages = was->vpages;
	n->useRspJit = was->useRspJit, n->rspArena = was->rspArena, n->rspUsed = was->rspUsed;
	n->rspEnter = was->rspEnter, n->rspLeave = was->rspLeave, n->rspCodeGen = was->rspCodeGen + 1;
	n->rdpTap = was->rdpTap, n->rdpThreads = was->rdpThreads, n->rdpGpu = was->rdpGpu, n->rdpGl = was->rdpGl;
	n->glr = was->glr, n->glrScale = was->glrScale;
	n->rspThread = was->rspThread, n->rspWindow = was->rspWindow;
	n->viGpu = was->viGpu, n->viFilters = was->viFilters;
	// Keep the host, the device the GPU RDP and VI draw on, and the VI's objects on it. The GPU RDP
	// starts again on that device (rdpStateLoad).
	n->glrHost = was->glrHost, n->gpuDevice = was->gpuDevice, n->gpuDeviceFailed = was->gpuDeviceFailed;
	n->viProgram = was->viProgram, n->viNoBuffer = was->viNoBuffer, n->picture = was->picture;
	n->pictureWidth = was->pictureWidth, n->pictureHeight = was->pictureHeight;
	n->pictureCapacityWidth = was->pictureCapacityWidth, n->pictureCapacityHeight = was->pictureCapacityHeight;
	n->pictureReadback = was->pictureReadback, n->pictureReadbackSize = was->pictureReadbackSize;
	n->skip.on = was->skip.on;
	n->skip.automatic = was->skip.automatic;
	n->lastPicture = was->lastPicture, n->viKept = was->viKept, n->viPool = was->viPool;
	n->lastWidth = was->lastWidth, n->lastHeight = was->lastHeight, n->settings = was->settings;
	n->audio = was->audio, n->audioCapacity = was->audioCapacity, n->audioCount = 0;
	memcpy(n->plugged, was->plugged, sizeof(n->plugged));
	memcpy(n->pak, was->pak, sizeof(n->pak));
	memcpy(n->pad, was->pad, sizeof(n->pad));
	for (int i = 0; i < 4; ++i) {
		n->tpak[i].cart.rom = was->tpak[i].cart.rom, n->tpak[i].cart.romSize = was->tpak[i].cart.romSize;
	}
	n->unimplemented = was->unimplemented, n->stats = was->stats;
	n->dd.ipl = was->dd.ipl, n->dd.disk = was->dd.disk, n->dd.diskSize = was->dd.diskSize;
	// And where the disk's blocks are in its image, as ddLoad found them: the disk is this machine's,
	// whichever the state was taken with.
	n->dd.diskType = was->dd.diskType, n->dd.sysOffset = was->dd.sysOffset, n->dd.idOffset = was->dd.idOffset;
	memcpy(n->dd.readable, was->dd.readable, sizeof(n->dd.readable));
	memcpy(n->dd.lbaOffset, was->dd.lbaOffset, sizeof(n->dd.lbaOffset));
	memcpy(n->dd.physLba, was->dd.physLba, sizeof(n->dd.physLba));
	n->idle.enabled = was->idle.enabled;
	n->catchingUp = false;
	n->saveDirty = true;
	n->vpageFillCount = sameRam ? was->vpageFillCount : VPAGE_FILLED + 1;
	free(was);
	// (nothing in a state from before this was saved: each microcode's first task runs beside the CPU
	// again, as in a machine just started)
	rspThreadStateLoad(n, machine + inMachine(offsetof(struct N64, stats)));
	if (quick && n->rspThread) {
		rspThreadQuickLoad(n);
	}
	fpuHostRound(&n->cpu, (int) (n->cpu.fcr31 & 3));
	if (!sameTlb) {
		cpuTlbChanged(n);
	}
	// Compiled code checks addresses against the memory there was.
	if (!sameRam) {
		blocksFree(n);
	}
	if (!sameTiming) {
		blocksFree(n);
		jitFree(n);
		n->vpageFillCount = VPAGE_FILLED + 1;
		cpuTlbChanged(n);
	}
	// Code that differs in the state's RDRAM is compiled again (above the RDRAM the console has, the
	// state's is zeros).
	static const uint8_t none[4096];
	uint32_t const ram = n->ramSize;
	for (uint32_t p = 0; p < (RDRAM_SIZE >> 12); ++p) {
		if ((n->pageFlags[p] & PAGE_CODE) && memcmp(n->rdram + (p << 12), p < (ram >> 12) ? at + (p << 12) : none, 4096)) {
			blocksInvalidatePage(n, p);
		}
	}
	memcpy(n->rdram, at, ram);
	memset(n->rdram + ram, 0, RDRAM_SIZE - ram);
	memset(n->dirtyPages, 0, sizeof(n->dirtyPages));
	cpuCachesFromState(n, keptData);
	++n->linesGen, ++n->tagsGen;
	at += ram;
	if (!keepGl) {
		unpackHidden(n->hidden, at, ram / 8);
		memset(n->hidden + ram / 2, 0, (RDRAM_SIZE - ram) / 2);
	}
	at += ram / 8;
	rdpStateLoad(n, h.has & HAS_RDP ? (const struct RDP*) at : NULL, quick);
	if (owned) {
		glrOwnLoaded(n, owned);
		free(owned);
	}
	if (keepGl) {
		glrQuickLoaded(n);
	}
	if (quick) {
		n->viBlankFrames = n->viBlankFramesQuick;
	}
	at += RDP_SAVED;
	// A state from before the first list or sound task has neither: what a field that's gone back over made of
	// them goes too.
	if (!(h.has & HAS_HLE)) {
		free(n->hle);
		n->hle = NULL;
	} else if (n->hle || (n->hle = calloc(1, hleSize()))) {
		memcpy(n->hle, at, hleStateSize());
	}
	at += hleStateSize();
	if (!(h.has & HAS_AUDIO)) {
		free(n->hleAudio);
		n->hleAudio = NULL;
	} else if (n->hleAudio || (n->hleAudio = audioHleNew())) {
		memcpy(n->hleAudio, at, audioHleStateSize());
	}
	return true;
}
