/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "n64.h"

#include <string.h>

#define RS ((op >> 21) & 31)
#define RT ((op >> 16) & 31)
#define RD ((op >> 11) & 31)
#define SA ((op >> 6) & 31)
#define IMM ((uint64_t) (int64_t) (int16_t) op)
#define UIMM ((uint64_t) (uint16_t) op)

enum { ST_IE = 1, ST_EXL = 2, ST_ERL = 4, ST_FR = 1 << 26, ST_CU1 = 1 << 29, ST_CU2 = 1 << 30, ST_BEV = 1 << 22 };

// Timing, in CPU cycles on top of one a instruction (hacktarux's n64-systembench, from hardware):
// uncached reads of RDRAM, of RCP registers and over the PI bus; uncached writes, posted, done after
// a while that the next uncached read waits for; another row opened in an RDRAM bank.
enum { RDRAM_READ = 32, RCP_READ = 22, SP_MEM_READ = 27, PI_READ = 214, PIF_READ = 2959, RDRAM_WRITE = 12, RCP_WRITE = 6, DMEM_WRITE = 6, IMEM_WRITE = 10, ROW_MISS = 8 };

static uint32_t rowCost(struct CPU* c, uint32_t paddr) {
	uint32_t const bank = (paddr >> 20) & 7, row = paddr >> 11;
	if (c->openRow[bank] == row) {
		return 0;
	}
	c->openRow[bank] = row;
	return ROW_MISS;
}

// An uncached read waits its turn while the VI fetches lines from the same 1 MB bank of RDRAM:
// 4 cycles more there in the picture's lines, none in another bank (nemu64-test's uncached loads with
// the VI on; n64emu's VI bank latency).
enum { VI_BANK_WAIT = 4 };

static uint32_t viBankWait(const struct N64* n, uint32_t paddr) {
	uint32_t const* vi = n->vi.reg;
	if ((vi[0] & 3) < 2 || !n->fieldCycles) {
		return 0;
	}
	uint32_t const lines = (vi[6] & 0x3FF) + 1, start = (vi[10] >> 16) & 0x3FF, end = vi[10] & 0x3FF;
	uint64_t const into = n->cycles - (n->nextVi - n->fieldCycles);
	uint32_t const line = (uint32_t) (into * lines / n->fieldCycles % lines);
	if (line < start || line >= end) {
		return 0;
	}
	uint32_t const row = (((line - start) >> 1) * (vi[13] & 0xFFF) + ((vi[13] >> 16) & 0xFFF)) >> 10;
	uint32_t const fetch = (vi[1] & 0xFFFFFF) + row * (vi[2] & 0xFFF) * ((vi[0] & 3) == 3 ? 4 : 2);
	return ((fetch ^ paddr) & 0x700000) ? 0 : VI_BANK_WAIT;
}

static void readTiming(struct N64* n, uint32_t paddr, int size) {
	struct CPU* c = &n->cpu;
	uint64_t const now = n->cycles + c->stall;
	if (c->writesDone > now) {
		c->stall += (uint32_t) (c->writesDone - now);
	}
	if (paddr < RDRAM_SIZE) {
		c->stall += RDRAM_READ + (size == 8 ? 3 : 0) + rowCost(c, paddr) + viBankWait(n, paddr);
	} else if (paddr < 0x04000000) {
		c->stall += RDRAM_READ + (size == 8);
	} else if (paddr < 0x04040000) {
		c->stall += SP_MEM_READ;
	} else {
		c->stall += paddr >= 0x05000000 && paddr < 0x1FC00000 ? PI_READ : paddr >= 0x1FC00000 && paddr < 0x1FC00800 ? PIF_READ : RCP_READ;
	}
}

static void writeTiming(struct N64* n, uint32_t paddr) {
	struct CPU* c = &n->cpu;
	if (paddr >= 0x05000000) {
		return;
	}
	uint64_t const now = n->cycles + c->stall;
	uint32_t const cost = paddr < 0x04000000 ? RDRAM_WRITE + (paddr < RDRAM_SIZE ? rowCost(c, paddr) : 0) :
	                      paddr < 0x04001000 ? DMEM_WRITE : paddr < 0x04040000 ? IMEM_WRITE : RCP_WRITE;
	c->writesDone = (c->writesDone > now ? c->writesDone : now) + cost;
}

static bool address(struct N64* n, uint64_t vaddr, int align, bool store, uint32_t* paddr);

// The caches (VR4300 manual, as ares has them): 512 D-cache lines of 16 bytes and 512 I-cache lines
// of 32, picked by the virtual address and tagged with the physical one (bits 12 and up; the line
// supplies the rest). Outside mle the lines hold their own data: stores stay in the
// D-cache until a line is written back, and instructions come from the I-cache. mle keeps
// memory up to date, the tags only costing the misses.
static uint32_t dcacheAddress(const struct CPU* c, uint32_t i) {
	return c->dcachePtag[i] | (i << 4 & 0xFF0);
}

static uint32_t icacheAddress(const struct CPU* c, uint32_t i) {
	return c->icachePtag[i] | (i << 5 & 0xFE0);
}

static void dcacheSet(struct CPU* c, uint32_t i, uint32_t ptag, bool valid) {
	c->dcachePtag[i] = ptag & ~0xFFFu;
	c->dcacheTag[i] = valid ? dcacheAddress(c, i) : DCACHE_NONE;
}

static void icacheSet(struct N64* n, uint32_t i, uint32_t ptag, bool valid) {
	struct CPU* c = &n->cpu;
	++n->tagsGen;
	c->icachePtag[i] = ptag & ~0xFFFu;
	c->icacheTag[i] = valid ? icacheAddress(c, i) : DCACHE_NONE;
}

static void dcacheWriteBack(struct N64* n, uint32_t i) {
	n->cpu.stall += DCACHE_WRITEBACK + rowCost(&n->cpu, dcacheAddress(&n->cpu, i));
	if (!n->compat) {
		busWriteLine(n, dcacheAddress(&n->cpu, i), n->cpu.dcacheData[i], 16);
	}
}

static void dcacheFill(struct N64* n, uint32_t i, uint32_t paddr) {
	struct CPU* c = &n->cpu;
	// While the VI fetches a picture, a line waits a cycle on average for its turn (nemu64-test).
	c->stall += DCACHE_FILL + rowCost(c, paddr) + ((n->vi.reg[0] & 3) >= 2);
	dcacheSet(c, i, paddr, true);
	c->dcacheDirty[i] = false;
	if (!n->compat) {
		busReadLine(n, dcacheAddress(c, i), c->dcacheData[i], 16);
	}
}

static void icacheFill(struct N64* n, uint32_t i, uint32_t paddr) {
	struct CPU* c = &n->cpu;
	c->stall += ICACHE_FILL + rowCost(c, paddr);
	icacheSet(n, i, paddr, true);
	if (!n->compat) {
		busReadLine(n, icacheAddress(c, i), c->icacheData[i], 32);
	}
}

static bool interruptPending(struct N64* n);

// The D-cache line a cached access at cycle now uses, written back if dirty and filled when it
// misses. A line comes in critical word first: the rest of it is in 4 cycles after the access that
// missed (3 after a store), and an access to the line before then waits for it (n64-systembench).
static uint32_t dcacheLine(struct N64* n, uint64_t vaddr, uint32_t paddr, uint64_t now, bool store) {
	struct CPU* c = &n->cpu;
	uint32_t i = ((uint32_t) vaddr >> 4) & 511;
	uint32_t const tag = c->dcacheTag[i];
	if (tag == ((paddr & ~0xFu) | DCACHE_FILLING)) {
		c->dcacheTag[i] = tag & ~DCACHE_FILLING;
		uint32_t const wait = c->fillReady - (uint32_t) now;
		c->stall += wait <= 4 ? wait : 0;
	} else if (tag != (paddr & ~0xFu)) {
		uint32_t const before = c->stall;
		if (tag != DCACHE_NONE && c->dcacheDirty[i]) {
			dcacheWriteBack(n, i);
		}
		dcacheFill(n, i, paddr);
		if (c->dcacheTag[c->fillLine] != DCACHE_NONE) {
			c->dcacheTag[c->fillLine] &= ~DCACHE_FILLING;
		}
		c->dcacheTag[i] |= DCACHE_FILLING;
		c->fillLine = i;
		c->fillReady = (uint32_t) now + 1 + (c->stall - before) + (store ? 3 : 4);
	}
	return i;
}

// For compiled code: a load from a page the RDP may still be drawing to waits for it, as the
// interpreter's does.
uint32_t cpuRdpWaitRead(struct N64* n, uint32_t paddr, uint32_t len) {
	if (paddr < RDRAM_SIZE) {
		n64RdramRead(n, paddr, len);
	}
	return interruptPending(n) ? JIT_INTERRUPT : 0;
}

// And a store, as n64RdramWrite has it for the RDP and the RSP.
uint32_t cpuRdpWaitWrite(struct N64* n, uint32_t paddr, uint32_t len) {
	if (paddr < RDRAM_SIZE) {
		if (n->pageFlags[paddr >> 12] & PAGE_RDP) {
			rdpWaitFor(n, paddr, len);
		}
		rspSeesWrite(n, paddr >> 12);
	}
	return interruptPending(n) ? JIT_INTERRUPT : 0;
}

// For compiled code: a D-cache miss as dcacheLine has it; the cycles it costs. UINT32_MAX, with
// nothing done, when writing the old line back could throw compiled code away (or reach the RCP): the
// interpreter then runs the access.
uint32_t cpuDcacheMiss(struct N64* n, uint32_t vaddr, uint32_t paddr, uint64_t now, bool store) {
	// The time the RSP and RDP are caught up to when the line goes to or comes from RDRAM.
	n->cycles = now;
	struct CPU* c = &n->cpu;
	uint32_t const i = (vaddr >> 4) & 511, back = dcacheAddress(c, i);
	if (!n->compat && c->dcacheTag[i] != DCACHE_NONE && c->dcacheDirty[i] && (back >= RDRAM_SIZE || (n->pageFlags[back >> 12] & PAGE_CODE))) {
		return UINT32_MAX;
	}
	dcacheLine(n, vaddr, paddr, now, store);
	uint32_t stall = n->cpu.stall;
	n->cpu.stall = 0;
	return interruptPending(n) ? stall | JIT_INTERRUPT : stall;
}

static void cacheOp(struct N64* n, uint32_t op, uint64_t vaddr);

// For compiled code: a D-cache or secondary cache CACHE at an aligned kseg0 address (which can't
// fault); the cycles it costs, or UINT32_MAX as cpuDcacheMiss.
uint32_t cpuCacheOp(struct N64* n, uint32_t op, uint32_t vaddr) {
	struct CPU* c = &n->cpu;
	uint32_t const i = (vaddr >> 4) & 511, back = dcacheAddress(c, i);
	if (!n->compat && c->dcacheTag[i] != DCACHE_NONE && c->dcacheDirty[i] && (back >= RDRAM_SIZE || (n->pageFlags[back >> 12] & PAGE_CODE))) {
		return UINT32_MAX;
	}
	cacheOp(n, op, sext32(vaddr));
	uint32_t stall = c->stall;
	c->stall = 0;
	return interruptPending(n) ? stall | JIT_INTERRUPT : stall;
}

// For compiled code: an I-cache miss; the cycles it costs.
uint32_t cpuIcacheMiss(struct N64* n, uint32_t vaddr, uint32_t paddr) {
	icacheFill(n, (vaddr >> 5) & 511, paddr);
	uint32_t stall = n->cpu.stall;
	n->cpu.stall = 0;
	return interruptPending(n) ? stall | JIT_INTERRUPT : stall;
}

// Whether a block compiled from RDRAM runs what the I-cache would: no line it touches holds other
// words than memory has.
bool cpuCodeCoherent(struct N64* n, uint32_t vaddr, uint32_t paddr, uint32_t count) {
	struct CPU* c = &n->cpu;
	if (n->compat || n->fast) {
		return true;
	}
	for (uint32_t p = paddr & ~31u; p < paddr + 4 * count; p += 32) {
		uint32_t i = ((vaddr + (p - paddr)) >> 5) & 511;
		if (c->icacheTag[i] == p && memcmp(c->icacheData[i], &n->rdram[p], 32)) {
			return false;
		}
	}
	return true;
}

// An instruction word at a translated address.
static inline __attribute__((always_inline)) uint32_t fetch(struct N64* n, uint64_t vaddr, uint32_t paddr) {
	struct CPU* c = &n->cpu;
	if (!c->cachedAccess || n->fast) {
		if (!c->cachedAccess) {
			readTiming(n, paddr, 4);
		}
		return busRead32(n, paddr);
	}
	uint32_t i = ((uint32_t) vaddr >> 5) & 511;
	if (c->icacheTag[i] != (paddr & ~31u)) {
		icacheFill(n, i, paddr);
	}
	if (n->compat) {
		return busRead32(n, paddr);
	}
	const uint8_t* w = &c->icacheData[i][paddr & 28];
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	uint32_t word;
	memcpy(&word, w, 4);
	return __builtin_bswap32(word);
#else
	return (uint32_t) w[0] << 24 | (uint32_t) w[1] << 16 | (uint32_t) w[2] << 8 | w[3];
#endif
}

// A line's tag for CACHE Index Store Tag: compiled code holding the words it now claims runs again
// from what the line has.
static void icacheStoreTag(struct N64* n, uint32_t i) {
	struct CPU* c = &n->cpu;
	uint32_t const tl = (uint32_t) c->cop0[CP0_TAGLO];
	icacheSet(n, i, (tl >> 8 & 0xFFFFF) << 12, tl & 0x80);
	++n->linesGen, ++n->tagsGen;
	uint32_t const p = icacheAddress(c, i), page = p >> 12;
	if (c->icacheTag[i] != DCACHE_NONE && p < RDRAM_SIZE && (n->pageFlags[page] & PAGE_CODE) && n64HoldsCode(n, page, p, 32)) {
		blocksInvalidatePage(n, page);
	}
}

// CACHE: the address translated as a word load's (address errors, TLB exceptions); the line the
// virtual address picks; the hit operations only when it holds the physical one. The secondary
// cache isn't there.
static void cacheOp(struct N64* n, uint32_t op, uint64_t vaddr) {
	struct CPU* c = &n->cpu;
	uint32_t p;
	if (!address(n, vaddr, 4, false, &p) || n->fast) {
		return;
	}
	uint32_t const di = ((uint32_t) vaddr >> 4) & 511, ii = ((uint32_t) vaddr >> 5) & 511;
	if (c->dcacheTag[di] != DCACHE_NONE) {
		c->dcacheTag[di] &= ~DCACHE_FILLING;
	}
	bool const dvalid = c->dcacheTag[di] != DCACHE_NONE, dhit = c->dcacheTag[di] == (p & ~0xFu);
	bool const ihit = c->icacheTag[ii] == (p & ~31u);
	switch ((op >> 16) & 31) {
	case 0x00:
		icacheSet(n, ii, p, false);
		break;
	case 0x04:
		c->cop0[CP0_TAGLO] = (c->icachePtag[ii] >> 12) << 8 | (c->icacheTag[ii] != DCACHE_NONE ? 0x80 : 0);
		break;
	case 0x08:
		icacheStoreTag(n, ii);
		break;
	case 0x10:
		if (ihit) {
			icacheSet(n, ii, c->icachePtag[ii], false);
		}
		break;
	case 0x14:
		icacheFill(n, ii, p);
		break;
	case 0x18:
		if (ihit) {
			c->stall += ICACHE_FILL;
			if (!n->compat) {
				busWriteLine(n, icacheAddress(c, ii), c->icacheData[ii], 32);
			}
		}
		break;
	case 0x01:
		if (dvalid) {
			if (c->dcacheDirty[di]) {
				dcacheWriteBack(n, di);
			}
			dcacheSet(c, di, p, false);
		}
		break;
	case 0x05:
		c->cop0[CP0_TAGLO] = (c->dcachePtag[di] >> 12) << 8 | (dvalid ? 0xC0 : 0);
		// Six cycles in all, the tag read holding the pipeline (nemu64-test's register dependency).
		c->stall += 5;
		break;
	case 0x09: {
		uint32_t const tl = (uint32_t) c->cop0[CP0_TAGLO];
		dcacheSet(c, di, (tl >> 8 & 0xFFFFF) << 12, tl & 0x80);
		break;
	}
	case 0x0D:
		if (!dhit) {
			if (dvalid && c->dcacheDirty[di]) {
				dcacheWriteBack(n, di);
			}
			c->dcacheDirty[di] = false;
		}
		dcacheSet(c, di, p, true);
		break;
	case 0x11:
		if (dhit) {
			dcacheSet(c, di, c->dcachePtag[di], false);
		}
		break;
	case 0x15:
		if (dhit) {
			if (c->dcacheDirty[di]) {
				dcacheWriteBack(n, di);
			}
			dcacheSet(c, di, c->dcachePtag[di], false);
		}
		break;
	case 0x19:
		if (dhit && c->dcacheDirty[di]) {
			dcacheWriteBack(n, di);
			c->dcacheDirty[di] = false;
		}
		break;
	}
}

void cpuReset(struct N64* n) {
	struct CPU* c = &n->cpu;
	memset(c, 0, sizeof(*c));
	memset(c->dcacheTag, 0xFF, sizeof(c->dcacheTag));
	memset(c->icacheTag, 0xFF, sizeof(c->icacheTag));
	++n->linesGen, ++n->tagsGen;
	memset(c->openRow, 0xFF, sizeof(c->openRow));
	fpuHostRound(c, 0);
	cpuTlbChanged(n);
	c->cop0[CP0_STATUS] = 0x34000000;
	c->cop0[CP0_CONFIG] = 0x7006E463;
	c->cop0[CP0_PRID] = 0x00000B22;
	c->cop0[CP0_RANDOM] = 0;
	c->cop0[CP0_EPC] = c->cop0[CP0_ERROREPC] = ~0ull;
	c->pc = 0xFFFFFFFFBFC00000ull;
	c->nextPc = c->pc + 4;
}

// Count runs at half the hardware's clock (countCycles CPU cycles a tick), from the cycle countBase (a
// write starts it on an edge, ares).
uint32_t cpuCount(struct N64* n) {
	uint64_t const passed = n->cycles - n->cpu.countBase;
	return (uint32_t) (n->countCycles == 2 ? passed >> 1 : passed / n->countCycles);
}

static bool cpuWide(const struct CPU* c);

void cpuException(struct N64* n, int code, int coprocessor) {
	n->idle.fatal = true;
	struct CPU* c = &n->cpu;
	uint64_t* cop0 = c->cop0;
	bool refill = (code == EXC_TLBL || code == EXC_TLBS) && c->exception;
	// The TLB refill vector, 0x080 with 64-bit addressing.
	uint32_t const refillAt = cpuWide(c) ? 0x80 : 0;
	c->exception = false;
	if (!(cop0[CP0_STATUS] & ST_EXL)) {
		cop0[CP0_EPC] = c->inDelay ? c->curPc - 4 : c->curPc;
		cop0[CP0_CAUSE] = (cop0[CP0_CAUSE] & ~0x80000000ull) | (c->inDelay ? 0x80000000ull : 0);
	} else {
		refill = false;
	}
	cop0[CP0_CAUSE] = (cop0[CP0_CAUSE] & ~0x3000007Cull) | (uint64_t) code << 2 | (uint64_t) coprocessor << 28;
	cop0[CP0_STATUS] |= ST_EXL;
	// The pipeline flushed (nemu64-test): 3 cycles for what RF finds, 4 for what EX and DC find.
	c->stall += code == EXC_SYS || code == EXC_BP || code == EXC_RI || code == EXC_CPU ? 3
	          : code != EXC_INT ? 4 : 0;
	uint64_t base = cop0[CP0_STATUS] & ST_BEV ? 0xFFFFFFFFBFC00200ull : 0xFFFFFFFF80000000ull;
	c->pc = base + (refill ? refillAt : 0x180);
	c->nextPc = c->pc + 4;
	c->nextInDelay = false;
	c->inDelay = false;
}

void cpuCheckInterrupts(struct N64* n) {
	uint64_t* cop0 = n->cpu.cop0;
	if (n->miIntr & n->miMask) {
		cop0[CP0_CAUSE] |= 0x400;
	} else {
		cop0[CP0_CAUSE] &= ~0x400ull;
	}
	// The cartridge line (IP3): the 64DD's.
	if (ddInterrupt(n)) {
		cop0[CP0_CAUSE] |= 0x800;
	} else {
		cop0[CP0_CAUSE] &= ~0x800ull;
	}
}

static bool interruptPending(struct N64* n) {
	uint64_t* cop0 = n->cpu.cop0;
	uint64_t st = cop0[CP0_STATUS];
	return (st & ST_IE) && !(st & (ST_EXL | ST_ERL)) && (cop0[CP0_CAUSE] & st & 0xFF00);
}

// Counts the TLB's changes (and the lookups compiled code keeps from it), for the interpreter's
// fetchPage: a page translated through the TLB maps the same while it stays.
static uint32_t tlbGen;

static uint32_t vpageUnknown(uint32_t page);

// Compiled code finds cached mapped pages through vpages (data, and code's jitTable tags), by 32-bit
// kernel addresses only.
static void fillVpage(struct N64* n, uint32_t v, uint32_t paddr, uint64_t lo) {
	if ((paddr & ~0xFFFu) >= n->ramSize || ((lo >> 3) & 7) == 2 || !cpuPlainMode(n)) {
		return;
	}
	uint32_t delta = (paddr & ~0xFFFu) - (v & ~0xFFFu);
	uint32_t page = v >> 12, writes = lo & 4 ? delta : vpageUnknown(page);
	if (n->vpages[page] != delta || n->vpages[VPAGES + page] != writes) {
		if (n->vpageFillCount < VPAGE_FILLED) {
			n->vpageFilled[n->vpageFillCount] = page;
		}
		++n->vpageFillCount;
		n->vpages[page] = delta;
		n->vpages[VPAGES + page] = writes;
	}
}

// Virtual to physical. Returns false after raising the exception.
// A virtual page's entry in vpages when it isn't known: the page past RDRAM.
static uint32_t vpageUnknown(uint32_t page) {
	return ((RDRAM_SIZE >> 12) - page) << 12;
}

void cpuCachesFromState(struct N64* n, bool keptData) {
	struct CPU* c = &n->cpu;
	if (keptData == (!n->compat && !n->fast)) {
		return;
	}
	// To mle or hle the lines not written back go to RDRAM; to lle the valid lines are filled from it.
	for (uint32_t i = 0; i < 512; ++i) {
		uint32_t const a = dcacheAddress(c, i);
		if (c->dcacheTag[i] == DCACHE_NONE || a > n->ramSize - 16) {
			continue;
		}
		if (!keptData) {
			memcpy(c->dcacheData[i], n->rdram + a, 16);
		} else if (c->dcacheDirty[i]) {
			memcpy(n->rdram + a, c->dcacheData[i], 16);
			if (n->pageFlags[a >> 12] & PAGE_CODE) {
				blocksInvalidatePage(n, a >> 12);
			}
		}
		c->dcacheDirty[i] = false;
	}
	for (uint32_t i = 0; i < 512 && !keptData; ++i) {
		uint32_t const a = icacheAddress(c, i);
		if (c->icacheTag[i] != DCACHE_NONE && a <= RDRAM_SIZE - 32) {
			memcpy(c->icacheData[i], n->rdram + a, 32);
		}
	}
}

void cpuTlbChanged(struct N64* n) {
	++tlbGen;
	if (n->vpageFillCount > VPAGE_FILLED) {
		for (uint32_t page = 0; page < VPAGES; ++page) {
			n->vpages[page] = n->vpages[VPAGES + page] = vpageUnknown(page);
		}
		// kseg0's RDRAM, which the TLB doesn't change; with FLE kseg1's too for compiled code, uncached
		// accesses costing nothing more (the interpreter pays for them).
		for (uint32_t page = 0x80000; page < 0x80000 + (n->ramSize >> 12); ++page) {
			n->vpages[page] = n->vpages[VPAGES + page] = 0x80000000u;
		}
		for (uint32_t page = 0xA0000; n->fast && n->fle && n->useJit && page < 0xA0000 + (n->ramSize >> 12); ++page) {
			n->vpages[page] = n->vpages[VPAGES + page] = 0x60000000u;
		}
	} else {
		for (uint32_t i = 0; i < n->vpageFillCount; ++i) {
			uint32_t page = n->vpageFilled[i];
			n->vpages[page] = n->vpages[VPAGES + page] = vpageUnknown(page);
		}
	}
	n->vpageFillCount = 0;
}

// The 4 KB pages a TLB entry covers (both halves) look up again, and compiled code there goes: false
// when it covers too many.
static bool tlbPagesChanged(struct N64* n, const struct TLBEntry* e) {
	uint32_t const size = e->pageMask + 0x2000, first = ((uint32_t) e->entryHi & ~(size - 1)) >> 12;
	if (size > 0x10000) {
		return false;
	}
	for (uint32_t page = first; page < first + (size >> 12) && page < VPAGES; ++page) {
		// kseg0 and kseg1 aren't mapped (an entry put there is one taken out of use).
		if (page < 0x80000 || page >= 0xC0000) {
			n->vpages[page] = n->vpages[VPAGES + page] = vpageUnknown(page);
		}
	}
	return true;
}

// The privilege the CPU runs at: kernel (KSU 0, or EXL or ERL set), supervisor (KSU 1) or user;
// and whether it addresses with 64 bits there (KX, SX or UX).
enum { MODE_KERNEL, MODE_SUPERVISOR, MODE_USER };

static int cpuMode(const struct CPU* c) {
	uint64_t st = c->cop0[CP0_STATUS];
	int ksu = (st >> 3) & 3;
	return st & (ST_EXL | ST_ERL) || ksu == 0 ? MODE_KERNEL : ksu == 1 ? MODE_SUPERVISOR : MODE_USER;
}

static bool cpuWide(const struct CPU* c) {
	return c->cop0[CP0_STATUS] >> (7 - cpuMode(c)) & 1;
}

// User mode with Status.RE runs little-endian: the bus sees each access's byte lanes swapped within
// the doubleword, the address xored by this (ares).
static uint32_t endianLanes(const struct CPU* c, int size) {
	if (!(c->cop0[CP0_STATUS] & (1u << 25)) || cpuMode(c) != MODE_USER) {
		return 0;
	}
	return size == 1 ? 7 : size == 2 ? 6 : size == 4 ? 4 : 0;
}

// Whether compiled code may run: kernel mode. Its addresses are 32-bit ones sign-extended (anything
// else goes to the interpreter), which 64-bit addressing maps as 32-bit addressing does.
bool cpuPlainMode(const struct N64* n) {
	// Nor does compiled code look for watched addresses.
	return cpuMode(&n->cpu) == MODE_KERNEL && !(n->cpu.cop0[CP0_WATCHLO] & (WATCH_R | WATCH_W));
}

// Where an address goes in the mode the CPU is in (the VR4300's segments): nowhere (an address
// error), through the TLB, or straight to a physical address, through the caches or not.
enum { SEG_UNUSED, SEG_MAPPED, SEG_CACHED, SEG_DIRECT };

static int segmentOf(const struct CPU* c, uint64_t vaddr, uint32_t* paddr) {
	int const mode = cpuMode(c);
	if (!cpuWide(c)) {
		uint32_t v = (uint32_t) vaddr;
		*paddr = v & 0x1FFFFFFF;
		if (v < 0x80000000u) {
			return SEG_MAPPED;
		}
		if (mode == MODE_KERNEL) {
			return v < 0xA0000000u ? SEG_CACHED : v < 0xC0000000u ? SEG_DIRECT : SEG_MAPPED;
		}
		return mode == MODE_SUPERVISOR && v >= 0xC0000000u && v < 0xE0000000u ? SEG_MAPPED : SEG_UNUSED;
	}
	*paddr = (uint32_t) vaddr;
	if (vaddr <= 0x000000FFFFFFFFFFull) {
		return SEG_MAPPED;
	}
	if (mode != MODE_USER && vaddr >= 0x4000000000000000ull && vaddr <= 0x400000FFFFFFFFFFull) {
		return SEG_MAPPED;
	}
	if (mode == MODE_SUPERVISOR) {
		return vaddr >= 0xFFFFFFFFC0000000ull && vaddr <= 0xFFFFFFFFDFFFFFFFull ? SEG_MAPPED : SEG_UNUSED;
	}
	if (mode == MODE_USER) {
		return SEG_UNUSED;
	}
	// xkphys: the cache algorithm in bits 61-59 (2 uncached), 32 bits of physical address.
	if (vaddr >= 0x8000000000000000ull && vaddr <= 0xBFFFFFFFFFFFFFFFull) {
		if (vaddr & 0x07FFFFFF00000000ull) {
			return SEG_UNUSED;
		}
		return ((vaddr >> 59) & 7) == 2 ? SEG_DIRECT : SEG_CACHED;
	}
	if (vaddr >= 0xC000000000000000ull && vaddr <= 0xC00000FF7FFFFFFFull) {
		return SEG_MAPPED;
	}
	if (vaddr >= 0xFFFFFFFF80000000ull) {
		*paddr = (uint32_t) vaddr & 0x1FFFFFFF;
		return vaddr < 0xFFFFFFFFA0000000ull ? SEG_CACHED : vaddr < 0xFFFFFFFFC0000000ull ? SEG_DIRECT : SEG_MAPPED;
	}
	return SEG_UNUSED;
}

// What an address error or TLB exception records of the address: BadVAddr, the page in EntryHi,
// and the page in Context and XContext.
static void faultAddress(struct CPU* c, uint64_t vaddr) {
	uint64_t* cop0 = c->cop0;
	cop0[CP0_BADVADDR] = vaddr;
	cop0[CP0_ENTRYHI] = (cop0[CP0_ENTRYHI] & 0xFF) | (vaddr & 0xC00000FFFFFFE000ull);
	cop0[CP0_CONTEXT] = (cop0[CP0_CONTEXT] & ~0x7FFFF0ull) | ((vaddr >> 9) & 0x7FFFF0);
	cop0[CP0_XCONTEXT] = (cop0[CP0_XCONTEXT] & ~0x1FFFFFFF0ull) | ((vaddr >> 9) & 0x7FFFFFF0) | (vaddr >> 62) << 31;
}

// The TLB entry mapping vaddr (its region, 40 bits of page and address space), or -1.
static int tlbFind(const struct CPU* c, uint64_t vaddr) {
	for (int i = 0; i < 32; ++i) {
		const struct TLBEntry* e = &c->tlb[i];
		uint64_t mask = ~(uint64_t) (e->pageMask | 0x1FFF) & 0xC00000FFFFFFFFFFull;
		if (((vaddr ^ e->entryHi) & mask) != 0) {
			continue;
		}
		bool global = e->entryLo[0] & e->entryLo[1] & 1;
		if (!global && ((e->entryHi ^ c->cop0[CP0_ENTRYHI]) & 0xFF)) {
			continue;
		}
		return i;
	}
	return -1;
}

static bool translate(struct N64* n, uint64_t vaddr, bool store, uint32_t* paddr) {
	struct CPU* c = &n->cpu;
	uint32_t v = (uint32_t) vaddr;
	int const seg = segmentOf(c, vaddr, paddr);
	if (seg == SEG_CACHED || seg == SEG_DIRECT) {
		c->cachedAccess = seg == SEG_CACHED;
		return true;
	}
	if (seg == SEG_UNUSED) {
		faultAddress(c, vaddr);
		cpuException(n, store ? EXC_ADES : EXC_ADEL, 0);
		return false;
	}
	int const i = tlbFind(c, vaddr);
	if (i < 0) {
		c->exception = true;
		faultAddress(c, vaddr);
		cpuException(n, store ? EXC_TLBS : EXC_TLBL, 0);
		return false;
	}
	struct TLBEntry* e = &c->tlb[i];
	uint32_t offsetMask = (e->pageMask | 0x1FFF) >> 1;
	uint64_t lo = e->entryLo[(v & (offsetMask + 1)) ? 1 : 0];
	if (!(lo & 2) || (store && !(lo & 4))) {
		faultAddress(c, vaddr);
		cpuException(n, !(lo & 2) ? (store ? EXC_TLBS : EXC_TLBL) : EXC_MOD, 0);
		return false;
	}
	*paddr = ((uint32_t) (lo >> 6) << 12 & ~offsetMask) | (v & offsetMask);
	c->cachedAccess = ((lo >> 3) & 7) != 2;
	if ((uint64_t) (int64_t) (int32_t) v == vaddr) {
		fillVpage(n, v, *paddr, lo);
	}
	return true;
}

void cpuCodePage(struct N64* n, uint32_t vaddr) {
	struct CPU* c = &n->cpu;
	uint32_t paddr;
	if (segmentOf(c, (uint64_t) (int64_t) (int32_t) vaddr, &paddr) != SEG_MAPPED) {
		return;
	}
	int const i = tlbFind(c, (uint64_t) (int64_t) (int32_t) vaddr);
	if (i < 0) {
		return;
	}
	const struct TLBEntry* e = &c->tlb[i];
	uint32_t const offsetMask = (e->pageMask | 0x1FFF) >> 1;
	uint64_t const lo = e->entryLo[(vaddr & (offsetMask + 1)) ? 1 : 0];
	if (lo & 2) {
		fillVpage(n, vaddr, ((uint32_t) (lo >> 6) << 12 & ~offsetMask) | (vaddr & offsetMask), lo);
	}
}

// For tools: the physical address of a virtual one, without raising exceptions or changing state.
bool cpuPeekAddress(struct N64* n, uint64_t vaddr, uint32_t* paddr) {
	struct CPU* c = &n->cpu;
	int const seg = segmentOf(c, vaddr, paddr);
	if (seg != SEG_MAPPED) {
		return seg != SEG_UNUSED;
	}
	int const i = tlbFind(c, vaddr);
	if (i < 0) {
		return false;
	}
	const struct TLBEntry* e = &c->tlb[i];
	uint32_t offsetMask = (e->pageMask | 0x1FFF) >> 1;
	uint64_t lo = e->entryLo[((uint32_t) vaddr & (offsetMask + 1)) ? 1 : 0];
	*paddr = ((uint32_t) (lo >> 6) << 12 & ~offsetMask) | ((uint32_t) vaddr & offsetMask);
	return lo & 2;
}

// As cpuPeekAddress, for code about to run from blocks: a mapped page also goes into vpages, which
// is otherwise filled by loads and stores only.
bool cpuCodeAddress(struct N64* n, uint64_t vaddr, uint32_t* paddr) {
	struct CPU* c = &n->cpu;
	int const seg = segmentOf(c, vaddr, paddr);
	if (seg != SEG_MAPPED) {
		return seg != SEG_UNUSED;
	}
	int const i = tlbFind(c, vaddr);
	if (i < 0) {
		return false;
	}
	const struct TLBEntry* e = &c->tlb[i];
	uint32_t offsetMask = (e->pageMask | 0x1FFF) >> 1;
	uint64_t lo = e->entryLo[((uint32_t) vaddr & (offsetMask + 1)) ? 1 : 0];
	*paddr = ((uint32_t) (lo >> 6) << 12 & ~offsetMask) | ((uint32_t) vaddr & offsetMask);
	if (lo & 2) {
		fillVpage(n, (uint32_t) vaddr, *paddr, lo);
	}
	return lo & 2;
}

// An address that isn't a 32-bit one sign-extended, in 32-bit addressing (Accu64, from hardware). The TLB
// compares all of it, except in user mode, which takes the low word; an unmapped segment is an error.
static __attribute__((noinline, cold)) bool addressWide(struct N64* n, uint64_t vaddr, int align, bool store, uint32_t* paddr) {
	struct CPU* c = &n->cpu;
	bool const user = cpuMode(c) == MODE_USER;
	uint64_t const low = (uint64_t) (int64_t) (int32_t) vaddr;
	bool ok = false;
	if (!(vaddr & (align - 1)) && (user || segmentOf(c, low, paddr) == SEG_MAPPED)) {
		ok = translate(n, user ? low : vaddr, store, paddr);
	} else {
		faultAddress(c, user ? low : vaddr);
		cpuException(n, store ? EXC_ADES : EXC_ADEL, 0);
	}
	if (!ok && user) {
		c->cop0[CP0_BADVADDR] = vaddr & 0x3FFFFF00FFFFFFFFull;
	}
	return ok;
}

// In 32-bit addressing, an address is a 32-bit one sign-extended.
static bool address(struct N64* n, uint64_t vaddr, int align, bool store, uint32_t* paddr) {
	if (__builtin_expect(!n->compat && (uint64_t) (int64_t) (int32_t) vaddr != vaddr, 0) && !cpuWide(&n->cpu)) {
		return addressWide(n, vaddr, align, store, paddr);
	}
	if ((vaddr & (align - 1)) && n->emulatorLike) {
		vaddr &= ~(uint64_t) (align - 1);
	} else if (vaddr & (align - 1)) {
		faultAddress(&n->cpu, vaddr);
		cpuException(n, store ? EXC_ADES : EXC_ADEL, 0);
		return false;
	}
	return translate(n, vaddr, store, paddr);
}

static void branch(struct CPU* c, bool taken, uint64_t target) {
	if (taken) {
		c->nextPc = target;
	}
	c->nextInDelay = true;
}

// Branch-likely skips its delay slot when not taken.
static void branchLikely(struct CPU* c, bool taken, uint64_t target) {
	if (taken) {
		c->nextPc = target;
		c->nextInDelay = true;
	} else {
		// The skipped delay slot still takes its cycle (nemu64-test).
		c->stall += 1;
		c->pc = c->nextPc;
		c->nextPc += 4;
	}
}

static void tlbWrite(struct N64* n, int i) {
	struct CPU* c = &n->cpu;
	++tlbGen;
	struct TLBEntry* e = &c->tlb[i & 31];
	struct TLBEntry old = *e;
	// The mask goes by pairs of bits: one with its upper bit clear masks nothing (ares).
	uint32_t pm = (uint32_t) c->cop0[CP0_PAGEMASK] & 0x01554000;
	e->pageMask = pm | pm >> 1;
	e->entryHi = c->cop0[CP0_ENTRYHI] & ~(uint64_t) e->pageMask & ~0x1F00ull;
	uint64_t g = c->cop0[CP0_ENTRYLO0] & c->cop0[CP0_ENTRYLO1] & 1;
	// 32 bits of physical address: PFN bits 6-25.
	e->entryLo[0] = (c->cop0[CP0_ENTRYLO0] & 0x03FFFFFE) | g;
	e->entryLo[1] = (c->cop0[CP0_ENTRYLO1] & 0x03FFFFFE) | g;
	// Writing an entry as it was maps nothing differently; otherwise the pages it mapped and maps
	// now (or, past a few, everything) look up again and their compiled code goes.
	if (old.pageMask != e->pageMask || old.entryHi != e->entryHi || old.entryLo[0] != e->entryLo[0] || old.entryLo[1] != e->entryLo[1]) {
		if (tlbPagesChanged(n, &old) && tlbPagesChanged(n, e)) {
			return;
		}
		++n->blockGen;
		cpuTlbChanged(n);
	}
}

// Random counts down a cycle at a time from 31, back to 31 after reaching Wired; above 31 Wired lets
// it wrap through 63 first. A write to Wired restarts it at 31 two cycles on. cop0[CP0_RANDOM] holds
// the cycle it was 31 (Accu64's Random/Wired matrix, from hardware).
static uint32_t randomIndex(struct N64* n) {
	uint32_t wired = n->cpu.cop0[CP0_WIRED] & 63;
	uint64_t base = n->cpu.cop0[CP0_RANDOM];
	uint64_t k = n->cycles > base ? n->cycles - base : 0;
	if (wired > 31) {
		uint32_t i = (uint32_t) (k % (96 - wired));
		return i < 32 ? 31 - i : 63 - (i - 32);
	}
	return 31 - (uint32_t) (k % (32 - wired));
}

// FLE: a loop polling Count until a time comes (a read soon after the last, at cycles) lets time pass
// faster, a read costing up to 1024 cycles more (in stall), never past the next event; it finishes that
// much later at most.
void cpuCountPolled(struct N64* n, uint64_t cycles) {
	enum { POLL_CYCLES = 1024 };
	struct CPU* c = &n->cpu;
	uint64_t const room = n->eventAt > cycles ? n->eventAt - cycles : 0;
	uint32_t const skip = cycles - c->countReadEnd < COUNT_POLL_WITHIN ? (uint32_t) (room < POLL_CYCLES ? room : POLL_CYCLES) : 0;
	c->stall += skip;
	c->countReadEnd = cycles + skip;
}

static uint64_t cop0Read(struct N64* n, int r) {
	// A loop polling Count, Cause or Random isn't idle: they change with nothing in memory changing.
	n->idle.fatal |= r == CP0_COUNT || r == CP0_CAUSE || r == CP0_RANDOM;
	switch (r) {
	case CP0_COUNT:
		if (n->fast && n->fle) {
			cpuCountPolled(n, n->cycles);
		}
		return cpuCount(n);
	case CP0_RANDOM:
		return randomIndex(n);
	case 21:
	case 22:
	case 23:
	case 24:
	case 25:
	case 31:
		return n->cpu.cop0[CP0_LATCH];
	case CP0_WATCHLO:
		return n->cpu.cop0[r] & ~(uint64_t) WATCH_PENDING;
	}
	return n->cpu.cop0[r];
}

// The registers' writable bits as the VR4300 keeps them (nemu64-test, ares).
static void cop0Write(struct N64* n, int r, uint64_t v) {
	uint64_t* cop0 = n->cpu.cop0;
	cop0[CP0_LATCH] = v;
	switch (r) {
	case CP0_LATCH:
	case 21:
	case 22:
	case 23:
	case 24:
	case 25:
	case 31:
	case 27:
	case CP0_TAGHI:
		return;
	// Context and XContext share one PTEBase: either write sets its bits 63:23, of which XContext
	// shows 63:33 (Accu64's TLB register masks, from hardware).
	case CP0_CONTEXT:
	case CP0_XCONTEXT: {
		uint64_t base = v & ~0x7FFFFFull;
		cop0[CP0_CONTEXT] = (cop0[CP0_CONTEXT] & 0x7FFFF0) | base;
		cop0[CP0_XCONTEXT] = (cop0[CP0_XCONTEXT] & 0x1FFFFFFF0ull) | (base & ~0x1FFFFFFFFull);
		return;
	}
	case CP0_CONFIG:
		cop0[r] = (v & 0x0F00800F) | 0x70066460;
		return;
	case CP0_LLADDR:
		cop0[r] = (cop0[r] & ~0xFFFFFFFFull) | (uint32_t) v;
		return;
	case CP0_WATCHLO:
		cop0[r] = v & 0xFFFFFFFB;
		return;
	case CP0_WATCHHI:
		cop0[r] = v & 0xF;
		return;
	case 26:
		cop0[r] = v & 0xFF;
		return;
	case CP0_TAGLO:
		cop0[r] = (uint32_t) v;
		return;
	case CP0_COUNT:
		n->cpu.countBase = n->cycles - n->countCycles * (uint64_t) (uint32_t) v;
		n->cpu.lastCount = (uint32_t) v;
		return;
	// The timer is checked from the Count at the write on, as each instruction checks it (compiled
	// code checks it only where blocks start).
	case CP0_COMPARE:
		cop0[r] = (uint32_t) v;
		cop0[CP0_CAUSE] &= ~0x8000ull;
		// Count equal to Compare is the interrupt, so a Compare written at the Count now, before it
		// steps, has it (an overclocked CPU, whose Count steps every several cycles: a Japanese
		// pachinko game's old libultra sets a timer of 0 at 4x).
		n->cpu.lastCount = cpuCount(n) - 1;
		return;
	case CP0_CAUSE:
		cop0[r] = (cop0[r] & ~0x300ull) | (v & 0x300);
		return;
	case CP0_STATUS:
		cop0[r] = v & 0xFFF7FFFF;
		return;
	case CP0_WIRED:
		cop0[r] = v & 63;
		cop0[CP0_RANDOM] = n->cycles + 2;
		return;
	case CP0_INDEX:
		cop0[r] = v & 0x8000003F;
		return;
	case CP0_ENTRYLO0:
	case CP0_ENTRYLO1:
		cop0[r] = v & 0x3FFFFFFF;
		return;
	case CP0_PAGEMASK:
		cop0[r] = v & 0x01FFE000;
		return;
	case CP0_ENTRYHI: {
		// Only the ASID takes part in translating.
		uint64_t asid = cop0[r] & 0xFF;
		cop0[r] = v & 0xC00000FFFFFFE0FFull;
		if ((cop0[r] & 0xFF) != asid) {
			++n->blockGen;
			cpuTlbChanged(n);
		}
		return;
	}
	case CP0_PRID:
	case CP0_RANDOM:
	case CP0_BADVADDR:
		return;
	}
	cop0[r] = v;
}

// A watched access made with EXL or ERL set raises its exception once both are clear, at the next
// instruction (Accu64, from hardware).
static void watchDeferred(struct N64* n) {
	struct CPU* c = &n->cpu;
	if (!(c->cop0[CP0_WATCHLO] & WATCH_PENDING) || (c->cop0[CP0_STATUS] & (ST_EXL | ST_ERL))) {
		return;
	}
	c->cop0[CP0_WATCHLO] &= ~(uint64_t) WATCH_PENDING;
	c->curPc = c->pc;
	c->inDelay = c->nextInDelay;
	cpuException(n, EXC_WATCH, 0);
}

// Whether a load or store touches the eight bytes WatchLo names: the exception, before the access.
// One that raises an address or TLB exception is left to raise it.
static bool watched(struct N64* n, uint32_t op) {
	// Bytes the access must be aligned to; 1 for the partial ones.
	static const uint8_t aligned[32] = {
		[0x20 - 0x20] = 1, [0x21 - 0x20] = 2, [0x22 - 0x20] = 1, [0x23 - 0x20] = 4,
		[0x24 - 0x20] = 1, [0x25 - 0x20] = 2, [0x26 - 0x20] = 1, [0x27 - 0x20] = 4,
		[0x28 - 0x20] = 1, [0x29 - 0x20] = 2, [0x2A - 0x20] = 1, [0x2B - 0x20] = 4,
		[0x2C - 0x20] = 1, [0x2D - 0x20] = 1, [0x2E - 0x20] = 1,
		[0x30 - 0x20] = 4, [0x31 - 0x20] = 4, [0x34 - 0x20] = 8, [0x35 - 0x20] = 8, [0x37 - 0x20] = 8,
		[0x38 - 0x20] = 4, [0x39 - 0x20] = 4, [0x3C - 0x20] = 8, [0x3D - 0x20] = 8, [0x3F - 0x20] = 8,
	};
	struct CPU* c = &n->cpu;
	uint32_t const watch = (uint32_t) c->cop0[CP0_WATCHLO], code = op >> 26;
	bool const partialLoad = code == 0x1A || code == 0x1B;
	uint32_t const align = partialLoad ? 1 : code >= 0x20 ? aligned[code - 0x20] : 0;
	bool const store = (code >= 0x28 && code < 0x30) || code >= 0x38;
	uint64_t const vaddr = c->gpr[RS] + IMM;
	uint32_t paddr;
	if (!align || !(watch & (store ? WATCH_W : WATCH_R)) || (vaddr & (align - 1)) ||
	    ((code == 0x38 || code == 0x3C) && !c->llBit) ||
	    ((uint64_t) (int64_t) (int32_t) vaddr != vaddr && !cpuWide(c)) ||
	    !cpuPeekAddress(n, vaddr, &paddr) || ((paddr ^ watch) & ~7u)) {
		return false;
	}
	if (c->cop0[CP0_STATUS] & (ST_EXL | ST_ERL)) {
		c->cop0[CP0_WATCHLO] |= WATCH_PENDING;
		return false;
	}
	cpuException(n, EXC_WATCH, 0);
	return true;
}

static void cop0Execute(struct N64* n, uint32_t op) {
	struct CPU* c = &n->cpu;
	// Outside kernel mode COP0 needs CU0.
	if ((c->cop0[CP0_STATUS] & 0x18) && cpuMode(c) != MODE_KERNEL && !(c->cop0[CP0_STATUS] & 1u << 28)) {
		cpuException(n, EXC_CPU, 0);
		return;
	}
	switch (RS) {
	case 0x00:
		c->gpr[RT] = sext32((uint32_t) cop0Read(n, RD));
		return;
	case 0x01:
		c->gpr[RT] = cop0Read(n, RD);
		return;
	// MTC0 writes the whole register, as DMTC0 does; to Random, EntryLo0, EntryLo1, 7 and EntryHi a
	// cycle longer (nemu64-test).
	case 0x04:
	case 0x05:
		c->stall += RD == 1 || RD == 2 || RD == 3 || RD == 7 || RD == 10;
		cop0Write(n, RD, c->gpr[RT]);
		if (RD == CP0_STATUS || RD == CP0_CAUSE) {
			c->intHold = interruptPending(n);
			watchDeferred(n);
		}
		return;
	// CFC0, CTC0 and BC0 do nothing.
	case 0x02:
	case 0x06:
	case 0x08:
		return;
	}
	if (!(RS & 0x10)) {
		cpuException(n, EXC_RI, 0);
		return;
	}
	switch (op & 0x3F) {
	case 0x01: {
		struct TLBEntry* e = &c->tlb[c->cop0[CP0_INDEX] & 31];
		c->cop0[CP0_PAGEMASK] = e->pageMask;
		c->cop0[CP0_ENTRYHI] = e->entryHi & ~(uint64_t) e->pageMask;
		c->cop0[CP0_ENTRYLO0] = e->entryLo[0];
		c->cop0[CP0_ENTRYLO1] = e->entryLo[1];
		return;
	}
	case 0x02:
		tlbWrite(n, c->cop0[CP0_INDEX] & 31);
		return;
	case 0x06:
		tlbWrite(n, randomIndex(n));
		return;
	case 0x08:
		c->cop0[CP0_INDEX] = 0x80000000;
		for (int i = 0; i < 32; ++i) {
			struct TLBEntry* e = &c->tlb[i];
			uint64_t mask = ~((uint64_t) e->pageMask | 0x1FFF) & 0xC00000FFFFFFE000ull;
			bool global = e->entryLo[0] & e->entryLo[1] & 1;
			if (((e->entryHi ^ c->cop0[CP0_ENTRYHI]) & mask) == 0 &&
			    (global || ((e->entryHi ^ c->cop0[CP0_ENTRYHI]) & 0xFF) == 0)) {
				c->cop0[CP0_INDEX] = i;
				break;
			}
		}
		return;
	case 0x18:
		if (c->cop0[CP0_STATUS] & ST_ERL) {
			c->pc = c->cop0[CP0_ERROREPC];
			c->cop0[CP0_STATUS] &= ~(uint64_t) ST_ERL;
		} else {
			c->pc = c->cop0[CP0_EPC];
			c->cop0[CP0_STATUS] &= ~(uint64_t) ST_EXL;
		}
		c->nextPc = c->pc + 4;
		c->llBit = false;
		// The pipeline refilled (nemu64-test's SYSCALL and BREAK round trips).
		c->stall += 2;
		watchDeferred(n);
		return;
	// RFE, the R3000's; the other functions do nothing (nemu64-test's emulator probes).
	case 0x10:
		cpuException(n, EXC_RI, 0);
		return;
	}
}

// In mle and hle accuracy, an unmapped access within 64 KiB of address zero (a null pointer), or just
// below kseg0 (one made a kseg0 address, then indexed by -1), reads zero and writes nothing instead of
// missing the TLB.
static bool nullAccess(struct N64* n, uint64_t vaddr) {
	uint32_t v = (uint32_t) vaddr, p;
	return n->emulatorLike && (v < 0x10000 || v >= 0xFFFF0000u || v >> 16 == 0x7FFF) && !cpuPeekAddress(n, vaddr, &p);
}

// Big-endian bytes, as RDRAM and the cache lines hold them.
static uint64_t bytesBE(const uint8_t* b, int size) {
	uint64_t v = 0;
	for (int k = 0; k < size; ++k) {
		v = v << 8 | b[k];
	}
	return v;
}

static void putBE(uint8_t* b, int size, uint64_t v) {
	switch (size) {
	case 8:
		b[7] = (uint8_t) v, b[6] = (uint8_t) (v >> 8), b[5] = (uint8_t) (v >> 16), b[4] = (uint8_t) (v >> 24);
		v >>= 32;
		// fall through
	case 4:
		b[3] = (uint8_t) v, b[2] = (uint8_t) (v >> 8);
		v >>= 16;
		// fall through
	case 2:
		b[1] = (uint8_t) v;
		v >>= 8;
		// fall through
	default:
		b[0] = (uint8_t) v;
	}
}

// An uncached load in MI's EBus test mode.
static __attribute__((noinline, cold)) uint64_t loadEbus(struct N64* n, uint32_t p, int size) {
	uint32_t const word = busReadEbus(n, p);
	if (size == 8) {
		return (uint64_t) word << 32 | busReadEbus(n, p + 4);
	}
	return word >> (8 * (4 - size - (int) (p & 3 & (uint32_t) (4 - size)))) & (0xFFFFFFFFu >> (8 * (4 - size)));
}

static bool loadAt(struct N64* n, uint64_t vaddr, int size, uint64_t* out, uint32_t* paddr) {
	struct CPU* c = &n->cpu;
	uint32_t p = 0;
	if (nullAccess(n, vaddr)) {
		*out = 0;
		*paddr = 0;
		return true;
	}
	if (!address(n, vaddr, size, false, &p)) {
		return false;
	}
	p ^= endianLanes(c, size);
	*paddr = p;
	if (p >= RDRAM_SIZE || !c->cachedAccess) {
		readTiming(n, p, size);
		// The pipeline waited for the data: no load cycle for the next instruction (n64-systembench).
		c->loadMark = 0;
		if (__builtin_expect((n->miMode & 0x100) != 0, 0) && p < n->ramSize) {
			*out = loadEbus(n, p, size);
			return true;
		}
	} else if (!n->fast) {
		uint32_t i = dcacheLine(n, vaddr, p, n->cycles, false);
		if (!n->compat) {
			*out = bytesBE(&c->dcacheData[i][p & (16 - size)], size);
			if (n->idle.tracing) {
				idleLoad(n, p, size, *out);
			}
			return true;
		}
	}
	switch (size) {
	case 1:
		*out = busRead8(n, p);
		break;
	case 2:
		*out = busRead16(n, p);
		break;
	case 4:
		*out = busRead32(n, p);
		break;
	default:
		*out = busRead64(n, p);
	}
	if (n->idle.tracing) {
		idleLoad(n, p, size, *out);
	}
	return true;
}

static bool load(struct N64* n, uint64_t vaddr, int size, uint64_t* out) {
	uint32_t p;
	return loadAt(n, vaddr, size, out, &p);
}

static bool store(struct N64* n, uint64_t vaddr, int size, uint64_t v) {
	struct CPU* c = &n->cpu;
	uint32_t p;
	if (nullAccess(n, vaddr)) {
		return true;
	}
	if (!address(n, vaddr, size, true, &p)) {
		return false;
	}
	p ^= endianLanes(c, size);
	if (n->idle.tracing) {
		idleStore(n, p, size, v);
	}
	if (p < RDRAM_SIZE && c->cachedAccess && !n->fast) {
		uint32_t i = dcacheLine(n, vaddr, p, n->cycles, true);
		c->dcacheDirty[i] = true;
		if (!n->compat) {
			putBE(&c->dcacheData[i][p & (16 - size)], size, v);
			return true;
		}
	}
	if (!c->cachedAccess) {
		writeTiming(n, p);
		if (p < 0x04000000 && busRepeatWrite(n, p, size, v)) {
			return true;
		}
	} else if (p < n->ramSize) {
		// Without a data cache to hold it, a cached store writes RDRAM's bytes and leaves their 9th bits as
		// they were, as compiled code's own stores do: which of the two a store takes depends on its page.
		uint8_t bytes[8];
		putBE(bytes, size, v);
		busWriteLine(n, p, bytes, size);
		return true;
	}
	switch (size) {
	case 1:
		busWrite8(n, p, v);
		break;
	case 2:
		busWrite16(n, p, v);
		break;
	case 4:
		busWrite32(n, p, v);
		break;
	default:
		busWrite64(n, p, v);
	}
	return true;
}

// DIV by a divisor that isn't a 32-bit one sign-extended: the quotient. The divider goes one bit of the
// dividend at a time through a 67-bit remainder, adding the divisor back after a step that went below
// zero and subtracting it after one that didn't (Accu64, from hardware).
static uint32_t divideWide(int32_t dividend, uint64_t divisor) {
	unsigned __int128 const mask = ((unsigned __int128) 1 << 67) - 1;
	bool const negative = (dividend < 0) != ((divisor >> 31) & 1);
	uint32_t const a = dividend < 0 ? 0u - (uint32_t) dividend : (uint32_t) dividend;
	uint64_t const magnitude = divisor & 0x80000000u ? 0 - divisor : divisor;
	unsigned __int128 const d = (unsigned __int128) (__int128) (int64_t) magnitude & mask;
	unsigned __int128 rest = 0;
	uint32_t q = 0;
	bool subtract = true;
	for (int bit = 31; bit >= 0; --bit) {
		rest = ((rest << 1) | ((a >> bit) & 1)) & mask;
		rest += subtract ? (~d & mask) + 1 : d;
		subtract = (rest >> 67) & 1;
		rest &= mask;
		q = q << 1 | subtract;
	}
	return negative ? 0u - q : q;
}

static void special(struct N64* n, uint32_t op) {
	struct CPU* c = &n->cpu;
	uint64_t* r = c->gpr;
	uint64_t s = r[RS], t = r[RT];
	switch (op & 0x3F) {
	case 0x00:
		r[RD] = sext32((uint32_t) t << SA);
		return;
	case 0x02:
		r[RD] = sext32((uint32_t) t >> SA);
		return;
	case 0x03:
		r[RD] = sext32((uint32_t) ((int64_t) t >> SA));
		return;
	case 0x04:
		r[RD] = sext32((uint32_t) t << (s & 31));
		return;
	case 0x06:
		r[RD] = sext32((uint32_t) t >> (s & 31));
		return;
	case 0x07:
		r[RD] = sext32((uint32_t) ((int64_t) t >> (s & 31)));
		return;
	case 0x08:
		branch(c, true, s);
		return;
	case 0x09:
		r[RD] = c->pc + 4;
		branch(c, true, s);
		return;
	case 0x0C:
		cpuException(n, EXC_SYS, 0);
		return;
	case 0x0D:
		cpuException(n, EXC_BP, 0);
		return;
	case 0x0F:
		return;
	case 0x10:
		r[RD] = c->hi;
		return;
	case 0x11:
		c->hi = s;
		return;
	case 0x12:
		r[RD] = c->lo;
		return;
	case 0x13:
		c->lo = s;
		return;
	case 0x14:
		r[RD] = t << (s & 63);
		return;
	case 0x16:
		r[RD] = t >> (s & 63);
		return;
	case 0x17:
		r[RD] = (uint64_t) ((int64_t) t >> (s & 63));
		return;
	// The multiply/divide unit holds the pipeline; cycles fitted to the same timing ROM.
	// MULT: rs whole times rt sign-extended from 35 bits, as hardware does with operands that aren't
	// sign-extended 32-bit ones.
	case 0x18: {
		c->stall += 4;
		int64_t p = (int64_t) ((uint64_t) s * (uint64_t) ((int64_t) (t << 29) >> 29));
		c->lo = sext32((uint32_t) p);
		c->hi = sext32((uint32_t) (p >> 32));
		return;
	}
	case 0x19: {
		c->stall += 4;
		uint64_t p = (uint64_t) (uint32_t) s * (uint32_t) t;
		c->lo = sext32((uint32_t) p);
		c->hi = sext32((uint32_t) (p >> 32));
		return;
	}
	case 0x1A: {
		c->stall += 36;
		int32_t const a = (int32_t) s;
		int64_t const b = (int32_t) t;
		if ((uint64_t) b != t) {
			uint32_t const q = divideWide(a, t);
			c->lo = sext32(q);
			c->hi = sext32((uint32_t) a - q * (uint32_t) t);
		} else if (b == 0) {
			c->lo = a < 0 ? 1 : ~0ull;
			c->hi = sext32((uint32_t) a);
		} else {
			c->lo = sext32((uint32_t) (a / b));
			c->hi = sext32((uint32_t) (a % b));
		}
		return;
	}
	case 0x1B: {
		c->stall += 36;
		uint32_t a = (uint32_t) s, b = (uint32_t) t;
		if (b == 0) {
			c->lo = ~0ull;
			c->hi = sext32(a);
		} else {
			c->lo = sext32(a / b);
			c->hi = sext32(a % b);
		}
		return;
	}
	case 0x1C: {
		c->stall += 7;
		__int128 p = (__int128) (int64_t) s * (int64_t) t;
		c->lo = (uint64_t) p;
		c->hi = (uint64_t) (p >> 64);
		return;
	}
	case 0x1D: {
		c->stall += 7;
		unsigned __int128 p = (unsigned __int128) s * t;
		c->lo = (uint64_t) p;
		c->hi = (uint64_t) (p >> 64);
		return;
	}
	case 0x1E: {
		c->stall += 68;
		int64_t a = (int64_t) s, b = (int64_t) t;
		if (b == 0) {
			c->lo = a < 0 ? 1 : ~0ull;
			c->hi = s;
		} else if (a == INT64_MIN && b == -1) {
			c->lo = s;
			c->hi = 0;
		} else {
			c->lo = (uint64_t) (a / b);
			c->hi = (uint64_t) (a % b);
		}
		return;
	}
	case 0x1F:
		c->stall += 68;
		if (t == 0) {
			c->lo = ~0ull;
			c->hi = s;
		} else {
			c->lo = s / t;
			c->hi = s % t;
		}
		return;
	case 0x20: {
		int32_t v;
		if (__builtin_add_overflow((int32_t) s, (int32_t) t, &v)) {
			cpuException(n, EXC_OV, 0);
		} else {
			r[RD] = sext32((uint32_t) v);
		}
		return;
	}
	case 0x21:
		r[RD] = sext32((uint32_t) (s + t));
		return;
	case 0x22: {
		int32_t v;
		if (__builtin_sub_overflow((int32_t) s, (int32_t) t, &v)) {
			cpuException(n, EXC_OV, 0);
		} else {
			r[RD] = sext32((uint32_t) v);
		}
		return;
	}
	case 0x23:
		r[RD] = sext32((uint32_t) (s - t));
		return;
	case 0x24:
		r[RD] = s & t;
		return;
	case 0x25:
		r[RD] = s | t;
		return;
	case 0x26:
		r[RD] = s ^ t;
		return;
	case 0x27:
		r[RD] = ~(s | t);
		return;
	case 0x2A:
		r[RD] = (int64_t) s < (int64_t) t;
		return;
	case 0x2B:
		r[RD] = s < t;
		return;
	case 0x2C: {
		int64_t v;
		if (__builtin_add_overflow((int64_t) s, (int64_t) t, &v)) {
			cpuException(n, EXC_OV, 0);
		} else {
			r[RD] = (uint64_t) v;
		}
		return;
	}
	case 0x2D:
		r[RD] = s + t;
		return;
	case 0x2E: {
		int64_t v;
		if (__builtin_sub_overflow((int64_t) s, (int64_t) t, &v)) {
			cpuException(n, EXC_OV, 0);
		} else {
			r[RD] = (uint64_t) v;
		}
		return;
	}
	case 0x2F:
		r[RD] = s - t;
		return;
	case 0x30:
		if ((int64_t) s >= (int64_t) t) {
			cpuException(n, EXC_TR, 0);
		}
		return;
	case 0x31:
		if (s >= t) {
			cpuException(n, EXC_TR, 0);
		}
		return;
	case 0x32:
		if ((int64_t) s < (int64_t) t) {
			cpuException(n, EXC_TR, 0);
		}
		return;
	case 0x33:
		if (s < t) {
			cpuException(n, EXC_TR, 0);
		}
		return;
	case 0x34:
		if (s == t) {
			cpuException(n, EXC_TR, 0);
		}
		return;
	case 0x36:
		if (s != t) {
			cpuException(n, EXC_TR, 0);
		}
		return;
	case 0x38:
		r[RD] = t << SA;
		return;
	case 0x3A:
		r[RD] = t >> SA;
		return;
	case 0x3B:
		r[RD] = (uint64_t) ((int64_t) t >> SA);
		return;
	case 0x3C:
		r[RD] = t << (SA + 32);
		return;
	case 0x3E:
		r[RD] = t >> (SA + 32);
		return;
	case 0x3F:
		r[RD] = (uint64_t) ((int64_t) t >> (SA + 32));
		return;
	}
	cpuException(n, EXC_RI, 0);
}

static void regimm(struct N64* n, uint32_t op) {
	struct CPU* c = &n->cpu;
	int64_t s = (int64_t) c->gpr[RS];
	// From the next fetch address: in a jump's delay slot, the jump's target.
	uint64_t target = c->pc + (IMM << 2);
	int64_t imm = (int64_t) IMM;
	switch (RT) {
	case 0x00:
		branch(c, s < 0, target);
		return;
	case 0x01:
		branch(c, s >= 0, target);
		return;
	case 0x02:
		branchLikely(c, s < 0, target);
		return;
	case 0x03:
		branchLikely(c, s >= 0, target);
		return;
	case 0x08:
		if (s >= imm) {
			cpuException(n, EXC_TR, 0);
		}
		return;
	case 0x09:
		if ((uint64_t) s >= (uint64_t) imm) {
			cpuException(n, EXC_TR, 0);
		}
		return;
	case 0x0A:
		if (s < imm) {
			cpuException(n, EXC_TR, 0);
		}
		return;
	case 0x0B:
		if ((uint64_t) s < (uint64_t) imm) {
			cpuException(n, EXC_TR, 0);
		}
		return;
	case 0x0C:
		if (s == imm) {
			cpuException(n, EXC_TR, 0);
		}
		return;
	case 0x0E:
		if (s != imm) {
			cpuException(n, EXC_TR, 0);
		}
		return;
	case 0x10:
		c->gpr[31] = c->pc + 4;
		branch(c, s < 0, target);
		return;
	case 0x11:
		c->gpr[31] = c->pc + 4;
		branch(c, s >= 0, target);
		return;
	case 0x12:
		c->gpr[31] = c->pc + 4;
		branchLikely(c, s < 0, target);
		return;
	case 0x13:
		c->gpr[31] = c->pc + 4;
		branchLikely(c, s >= 0, target);
		return;
	}
	cpuException(n, EXC_RI, 0);
}

static void loadStore(struct N64* n, uint32_t op) {
	struct CPU* c = &n->cpu;
	uint64_t* r = c->gpr;
	uint64_t vaddr = r[RS] + IMM;
	uint64_t v;
	switch (op >> 26) {
	case 0x20:
		if (load(n, vaddr, 1, &v)) {
			r[RT] = (uint64_t) (int64_t) (int8_t) v;
		}
		return;
	case 0x21:
		if (load(n, vaddr, 2, &v)) {
			r[RT] = (uint64_t) (int64_t) (int16_t) v;
		}
		return;
	case 0x23:
		if (load(n, vaddr, 4, &v)) {
			r[RT] = sext32((uint32_t) v);
		}
		return;
	case 0x24:
		if (load(n, vaddr, 1, &v)) {
			r[RT] = (uint8_t) v;
		}
		return;
	case 0x25:
		if (load(n, vaddr, 2, &v)) {
			r[RT] = (uint16_t) v;
		}
		return;
	case 0x27:
		if (load(n, vaddr, 4, &v)) {
			r[RT] = (uint32_t) v;
		}
		return;
	case 0x37:
		if (load(n, vaddr, 8, &v)) {
			r[RT] = v;
		}
		return;
	// The partial loads and stores: little-endian, the byte's place in the word mirrored.
	case 0x22:
	case 0x26: {
		if (!load(n, vaddr & ~3ull, 4, &v)) {
			c->cop0[CP0_BADVADDR] |= vaddr & 3;
			return;
		}
		int const off = endianLanes(c, 4) ? 3 - (int) (vaddr & 3) : (int) (vaddr & 3);
		uint32_t w = (uint32_t) v, old = (uint32_t) r[RT];
		if ((op >> 26) == 0x22) {
			int sh = off * 8;
			r[RT] = sext32((old & ~(0xFFFFFFFFu << sh)) | (w << sh));
		} else if (off == 3) {
			r[RT] = sext32(w);
		} else {
			// Part of a word: the register's upper half stays.
			int sh = (3 - off) * 8;
			r[RT] = (r[RT] & ~0xFFFFFFFFull) | ((old & ~(0xFFFFFFFFu >> sh)) | (w >> sh));
		}
		return;
	}
	case 0x1A:
	case 0x1B: {
		if (!load(n, vaddr & ~7ull, 8, &v)) {
			c->cop0[CP0_BADVADDR] |= vaddr & 7;
			return;
		}
		int const off = endianLanes(c, 4) ? 7 - (int) (vaddr & 7) : (int) (vaddr & 7);
		uint64_t old = r[RT];
		if ((op >> 26) == 0x1A) {
			int sh = off * 8;
			r[RT] = (old & ~(~0ull << sh)) | (v << sh);
		} else {
			int sh = (7 - off) * 8;
			r[RT] = (old & ~(~0ull >> sh)) | (v >> sh);
		}
		return;
	}
	case 0x28:
		store(n, vaddr, 1, r[RT]);
		return;
	case 0x29:
		store(n, vaddr, 2, r[RT]);
		return;
	case 0x2B:
		store(n, vaddr, 4, r[RT]);
		return;
	case 0x3F:
		store(n, vaddr, 8, r[RT]);
		return;
	case 0x2A:
	case 0x2E: {
		// The store's exceptions, with the address as given.
		uint32_t p;
		if (!address(n, vaddr, 1, true, &p) || !load(n, vaddr & ~3ull, 4, &v)) {
			return;
		}
		int const off = endianLanes(c, 4) ? 3 - (int) (vaddr & 3) : (int) (vaddr & 3);
		uint32_t w = (uint32_t) v, t = (uint32_t) r[RT];
		if ((op >> 26) == 0x2A) {
			int sh = off * 8;
			w = (w & ~(0xFFFFFFFFu >> sh)) | (t >> sh);
		} else {
			int sh = (3 - off) * 8;
			w = (w & ~(0xFFFFFFFFu << sh)) | (t << sh);
		}
		store(n, vaddr & ~3ull, 4, w);
		return;
	}
	case 0x2C:
	case 0x2D: {
		uint32_t p;
		if (!address(n, vaddr, 1, true, &p) || !load(n, vaddr & ~7ull, 8, &v)) {
			return;
		}
		int const off = endianLanes(c, 4) ? 7 - (int) (vaddr & 7) : (int) (vaddr & 7);
		uint64_t t = r[RT];
		if ((op >> 26) == 0x2C) {
			int sh = off * 8;
			v = (v & ~(~0ull >> sh)) | (t >> sh);
		} else {
			int sh = (7 - off) * 8;
			v = (v & ~(~0ull << sh)) | (t << sh);
		}
		store(n, vaddr & ~7ull, 8, v);
		return;
	}
	case 0x30:
	case 0x34: {
		int size = (op >> 26) == 0x30 ? 4 : 8;
		uint32_t p;
		uint64_t v;
		if (!loadAt(n, vaddr, size, &v, &p)) {
			return;
		}
		r[RT] = size == 4 ? sext32((uint32_t) v) : v;
		n->idle.fatal = true;
		c->llBit = true;
		c->cop0[CP0_LLADDR] = p >> 4;
		return;
	}
	case 0x38:
	case 0x3C: {
		n->idle.fatal = true;
		int size = (op >> 26) == 0x38 ? 4 : 8;
		if (c->llBit) {
			if (!store(n, vaddr, size, r[RT])) {
				return;
			}
		}
		r[RT] = c->llBit;
		return;
	}
	}
	cpuException(n, EXC_RI, 0);
}

static void cop1Memory(struct N64* n, uint32_t op) {
	struct CPU* c = &n->cpu;
	uint64_t vaddr = c->gpr[RS] + IMM;
	bool fr = c->cop0[CP0_STATUS] & ST_FR;
	int ft = RT;
	uint64_t v;
	switch (op >> 26) {
	case 0x31:
		if (load(n, vaddr, 4, &v)) {
			if (fr) {
				c->fpr[ft] = (c->fpr[ft] & ~0xFFFFFFFFull) | (uint32_t) v;
			} else if (ft & 1) {
				c->fpr[ft & ~1] = (c->fpr[ft & ~1] & 0xFFFFFFFFull) | v << 32;
			} else {
				c->fpr[ft] = (c->fpr[ft] & ~0xFFFFFFFFull) | (uint32_t) v;
			}
		}
		return;
	case 0x35:
		if (load(n, vaddr, 8, &v)) {
			c->fpr[fr ? ft : ft & ~1] = v;
		}
		return;
	case 0x39:
		if (fr || !(ft & 1)) {
			store(n, vaddr, 4, (uint32_t) c->fpr[ft]);
		} else {
			store(n, vaddr, 4, c->fpr[ft & ~1] >> 32);
		}
		return;
	case 0x3D:
		store(n, vaddr, 8, c->fpr[fr ? ft : ft & ~1]);
		return;
	}
}

// The 64-bit instructions, reserved in user and supervisor modes with 32-bit addressing (ares).
static bool wideOp(uint32_t op) {
	switch (op >> 26) {
	case 0x00:
		switch (op & 0x3F) {
		case 0x14: case 0x16: case 0x17: case 0x1C: case 0x1D: case 0x1E: case 0x1F:
		case 0x2C: case 0x2D: case 0x2E: case 0x2F:
		case 0x38: case 0x3A: case 0x3B: case 0x3C: case 0x3E: case 0x3F:
			return true;
		}
		return false;
	case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x2C: case 0x2D: case 0x34: case 0x37: case 0x3C: case 0x3F:
		return true;
	}
	return false;
}

// The cycle an instruction waits after a load (cpuLoadStall), and its own mark for the next.
static inline __attribute__((always_inline)) void loadInterlock(struct CPU* c, uint32_t op) {
	if (cpuLoadStall(op, c->loadMark)) {
		c->stall += 1;
	}
	c->loadMark = cpuLoadMark(op);
}

static void execute(struct N64* n, uint32_t op) {
	struct CPU* c = &n->cpu;
	uint64_t* r = c->gpr;
	uint64_t s = r[RS];
	loadInterlock(c, op);
	if ((c->cop0[CP0_STATUS] & 0x18) && cpuMode(c) != MODE_KERNEL && !cpuWide(c) && wideOp(op)) {
		cpuException(n, EXC_RI, 0);
		return;
	}
	// From the next fetch address: in a jump's delay slot, the jump's target.
	uint64_t target = c->pc + (IMM << 2);
	switch (op >> 26) {
	case 0x00:
		special(n, op);
		return;
	case 0x01:
		regimm(n, op);
		return;
	case 0x02:
	case 0x03: {
		uint64_t jump = (c->pc & ~0x0FFFFFFFull) | (uint64_t) (op & 0x03FFFFFF) << 2;
		if (op >> 26 == 0x03) {
			r[31] = c->pc + 4;
		}
		branch(c, true, jump);
		return;
	}
	case 0x04:
		branch(c, s == r[RT], target);
		return;
	case 0x05:
		branch(c, s != r[RT], target);
		return;
	case 0x06:
		branch(c, (int64_t) s <= 0, target);
		return;
	case 0x07:
		branch(c, (int64_t) s > 0, target);
		return;
	case 0x08: {
		int32_t v;
		if (__builtin_add_overflow((int32_t) s, (int32_t) IMM, &v)) {
			cpuException(n, EXC_OV, 0);
		} else {
			r[RT] = sext32((uint32_t) v);
		}
		return;
	}
	case 0x09:
		r[RT] = sext32((uint32_t) (s + IMM));
		return;
	case 0x0A:
		r[RT] = (int64_t) s < (int64_t) IMM;
		return;
	case 0x0B:
		r[RT] = s < IMM;
		return;
	case 0x0C:
		r[RT] = s & UIMM;
		return;
	case 0x0D:
		r[RT] = s | UIMM;
		return;
	case 0x0E:
		r[RT] = s ^ UIMM;
		return;
	case 0x0F:
		r[RT] = sext32((uint32_t) UIMM << 16);
		return;
	case 0x10:
		cop0Execute(n, op);
		return;
	case 0x11:
		if (!(c->cop0[CP0_STATUS] & ST_CU1)) {
			cpuException(n, EXC_CPU, 1);
			return;
		}
		// BC1 (the unimplemented operation past its four forms) starts with the FPU's causes clear.
		if (RS == 0x08) {
			fpuClearCauses(n);
			if (RT >= 4) {
				c->fcr31 |= 1u << 17;
				cpuException(n, EXC_FPE, 0);
				return;
			}
			bool cond = (c->fcr31 >> 23) & 1;
			bool taken = RT & 1 ? cond : !cond;
			if (RT & 2) {
				branchLikely(c, taken, target);
			} else {
				branch(c, taken, target);
			}
			return;
		}
		if (n->fast) {
			fpuExecuteFast(n, op);
		} else {
			fpuExecute(n, op);
		}
		return;
	// COP2: unusable unless enabled; its moves go through the latch, anything else is reserved.
	case 0x12:
		if (!(c->cop0[CP0_STATUS] & ST_CU2)) {
			cpuException(n, EXC_CPU, 2);
		} else if (RS == 0x00 || RS == 0x02) {
			r[RT] = sext32((uint32_t) c->cop2Latch);
		} else if (RS == 0x01) {
			r[RT] = c->cop2Latch;
		} else if (RS == 0x04 || RS == 0x05 || RS == 0x06) {
			c->cop2Latch = r[RT];
		} else {
			cpuException(n, EXC_RI, 2);
		}
		return;
	// LWC2, LDC2, SWC2 and SDC2.
	case 0x32:
	case 0x36:
	case 0x3A:
	case 0x3E:
		cpuException(n, c->cop0[CP0_STATUS] & ST_CU2 ? EXC_RI : EXC_CPU, 2);
		return;
	case 0x14:
		branchLikely(c, s == r[RT], target);
		return;
	case 0x15:
		branchLikely(c, s != r[RT], target);
		return;
	case 0x16:
		branchLikely(c, (int64_t) s <= 0, target);
		return;
	case 0x17:
		branchLikely(c, (int64_t) s > 0, target);
		return;
	case 0x18: {
		int64_t v;
		if (__builtin_add_overflow((int64_t) s, (int64_t) IMM, &v)) {
			cpuException(n, EXC_OV, 0);
		} else {
			r[RT] = (uint64_t) v;
		}
		return;
	}
	case 0x19:
		r[RT] = s + IMM;
		return;
	case 0x2F:
		cacheOp(n, op, s + IMM);
		return;
	case 0x31:
	case 0x35:
	case 0x39:
	case 0x3D:
		if (!(c->cop0[CP0_STATUS] & ST_CU1)) {
			cpuException(n, EXC_CPU, 1);
			return;
		}
		if (__builtin_expect((c->cop0[CP0_WATCHLO] & (WATCH_R | WATCH_W)) != 0, 0) && watched(n, op)) {
			return;
		}
		cop1Memory(n, op);
		return;
	}
	if (__builtin_expect((c->cop0[CP0_WATCHLO] & (WATCH_R | WATCH_W)) != 0, 0) && watched(n, op)) {
		return;
	}
	loadStore(n, op);
}

#ifdef N64_TRACE
#include <stdio.h>
#include <stdlib.h>

// N64TRACE=file N64TRACEN=count: the PC and a hash of the general registers before each instruction,
// for comparing against another emulator's trace.
static void traceInstruction(struct N64* n) {
	static FILE* file;
	static long count, limit;
	struct CPU* c = &n->cpu;
	if (!file && getenv("N64TRACE")) {
		file = fopen(getenv("N64TRACE"), "wb");
		limit = getenv("N64TRACEN") ? atol(getenv("N64TRACEN")) : 1000000;
	}
	if (!file || count >= limit) {
		return;
	}
	uint32_t rec[2] = { (uint32_t) c->curPc, 2166136261u };
	for (int i = 1; i < 32; ++i) {
		for (int b = 0; b < 8; ++b) {
			rec[1] = (rec[1] ^ (uint8_t) (c->gpr[i] >> (b * 8))) * 16777619u;
		}
	}
	fwrite(rec, 4, 2, file);
	if (++count == limit) {
		fclose(file);
	}
}
#endif

// cpuStep for an instruction already fetched from a cached RDRAM address (paddr): the same
// prologue and timing, without the fetch. If the prologue takes an interrupt, the handler's first
// instruction is fetched as usual.
void cpuStepOp(struct N64* n, uint32_t op, uint32_t paddr) {
	struct CPU* c = &n->cpu;
	uint32_t now = cpuCount(n);
	if ((uint32_t) ((uint32_t) c->cop0[CP0_COMPARE] - c->lastCount - 1) < now - c->lastCount) {
		c->cop0[CP0_CAUSE] |= 0x8000;
	}
	c->lastCount = now;
	c->inDelay = c->nextInDelay;
	c->nextInDelay = false;
	c->curPc = c->pc;
	bool const taken = !c->intHold && interruptPending(n);
	c->intHold = false;
	if (taken) {
		cpuException(n, EXC_INT, 0);
		c->curPc = c->pc;
		if (!address(n, c->curPc, 4, false, &paddr)) {
			return;
		}
	} else {
		c->cachedAccess = true;
	}
	uint32_t const fetched = fetch(n, c->curPc, paddr);
	if (taken || !n->compat) {
		op = fetched;
	}
#ifdef N64_TRACE
	traceInstruction(n);
#endif
	c->pc = c->nextPc;
	c->nextPc += 4;
	execute(n, op);
	c->gpr[0] = 0;
}

// Before compiled code runs: cpuStep's timer check, and the limit the code runs to, the next event or
// the cycle at which Count reaches Compare. False when an interrupt is due, for cpuStep to take.
bool cpuJitReady(struct N64* n) {
	struct CPU* c = &n->cpu;
	if (!cpuPlainMode(n)) {
		return false;
	}
	uint32_t now = cpuCount(n);
	if ((uint32_t) ((uint32_t) c->cop0[CP0_COMPARE] - c->lastCount - 1) < now - c->lastCount) {
		c->cop0[CP0_CAUSE] |= 0x8000;
	}
	c->lastCount = now;
	if (c->intHold || interruptPending(n)) {
		return false;
	}
	uint32_t delta = (uint32_t) c->cop0[CP0_COMPARE] - now;
	uint64_t const passed = n->cycles - c->countBase;
	n->jitFire = c->countBase + ((n->countCycles == 2 ? passed >> 1 : passed / n->countCycles) + (delta ? delta : 1ull << 32)) * n->countCycles;
	n->jitLimit = n->eventAt < n->jitFire ? n->eventAt : n->jitFire;
	return true;
}

// One instruction for compiled code, which has stored curPc, pc, nextPc and the delay flags.
// Returns whether the code must stop: the program left the straight line, a write threw blocks
// away, an interrupt is due, a write to Count or Compare moved the timer's limit, or a CACHE
// instruction changed the I-cache the code checks.
// LW and SW at an aligned uncached address (the RCP's registers, mostly), as loadStore does them,
// without its decoding; false for anything else.
static bool uncachedWord(struct N64* n, uint32_t op) {
	struct CPU* c = &n->cpu;
	uint64_t vaddr = c->gpr[RS] + IMM;
	if ((op >> 26 != 0x23 && op >> 26 != 0x2B) || ((uint32_t) vaddr & 0xE0000003) != 0xA0000000 ||
	    (uint64_t) (int64_t) (int32_t) vaddr != vaddr || (n->miMode & 0x180)) {
		return false;
	}
	uint32_t p = (uint32_t) vaddr & 0x1FFFFFFF;
	loadInterlock(c, op);
	if (op >> 26 == 0x23) {
		readTiming(n, p, 4);
		c->loadMark = 0;
		c->gpr[RT] = sext32(busRead32(n, p));
	} else {
		writeTiming(n, p);
		busWrite32(n, p, (uint32_t) c->gpr[RT]);
	}
	return true;
}

// FLE: a load or store of RDRAM costs nothing more in compiled code, uncached or not. One it
// leaves to execute (a store over a word that held code, a page the GPU has) must cost
// the same: which do depends on what ran before, and a state loaded would time them otherwise.
struct FreeAccess {
	uint64_t writesDone;
	uint32_t openRow[8];
	uint32_t vaddr, size;
};

static int accessSize(uint32_t op) {
	switch (op >> 26) {
	case 0x20: case 0x24: case 0x28: return 1;
	case 0x21: case 0x25: case 0x29: return 2;
	case 0x23: case 0x27: case 0x2B: case 0x31: case 0x39: return 4;
	case 0x35: case 0x37: case 0x3D: case 0x3F: return 8;
	}
	return 0;
}

static bool freeBefore(const struct N64* n, uint32_t op, struct FreeAccess* a) {
	int const size = n->fast && n->fle ? accessSize(op) : 0;
	if (!size) {
		return false;
	}
	a->writesDone = n->cpu.writesDone, a->size = (uint32_t) size, a->vaddr = (uint32_t) (n->cpu.gpr[RS] + IMM);
	memcpy(a->openRow, n->cpu.openRow, sizeof(a->openRow));
	return true;
}

// After execute: whether it was RDRAM's (a page of the TLB's is known by now), its timing undone.
static bool freeAfter(struct N64* n, uint32_t op, const struct FreeAccess* a) {
	struct CPU* c = &n->cpu;
	bool const write = (op >> 26) & 8;
	if ((a->vaddr & (a->size - 1)) || a->vaddr + n->vpages[(write ? VPAGES : 0) + (a->vaddr >> 12)] >= n->ramSize) {
		return false;
	}
	c->writesDone = a->writesDone, c->stall = 0, c->loadMark = cpuLoadMark(op);
	memcpy(c->openRow, a->openRow, sizeof(a->openRow));
	return true;
}

static inline __attribute__((always_inline)) bool jitStep(struct N64* n, uint32_t op, bool anyCode) {
	struct CPU* c = &n->cpu;
	uint64_t pc = c->pc;
	uint32_t gen = n->blockGen, code = n->codeGen;
	uint64_t const status = c->cop0[CP0_STATUS];
	struct FreeAccess access;
	bool const maybeFree = freeBefore(n, op, &access);
	if (!uncachedWord(n, op)) {
		execute(n, op);
	}
	if (maybeFree) {
		freeAfter(n, op, &access);
	}
	c->loadMark = n->fast && n->fle ? 0 : c->loadMark;
	c->gpr[0] = 0;
	n->cycles += n->opCycles + c->stall;
	c->stall = 0;
	n->jitLimit = n->eventAt < n->jitFire ? n->eventAt : n->jitFire;
	bool timer = op >> 26 == 0x10 && (RS == 0x04 || RS == 0x05) && (RD == CP0_COUNT || RD == CP0_COMPARE);
	bool icache = op >> 26 == 0x2F && ((op >> 16) & 3) == 0;
	// Status.CU1 or FR changed: the FPU code after it is compiled for the old mode.
	bool fpuMode = (c->cop0[CP0_STATUS] ^ status) & (1u << 29 | 1u << 26);
	return c->pc != pc || n->blockGen != gen || (anyCode && n->codeGen != code) || interruptPending(n) || timer || icache || fpuMode ||
	       !cpuPlainMode(n);
}

bool cpuJitStep(struct N64* n, uint32_t op) {
	return jitStep(n, op, true);
}

// The fast CPU looks for events at a block's end only, so a store that throws blocks away stops the code only when
// it wrote to the block it's in. What other blocks there are depends on what ran before, and a state loaded
// (run-ahead) would go on at other cycles than without.
bool cpuJitStore(struct N64* n, uint32_t op, uint32_t paddr, uint32_t count) {
	uint32_t const code = n->codeGen;
	n->ownAt = paddr, n->ownEnd = paddr + 4 * count, n->ownHit = false;
	bool const stop = jitStep(n, op, false) || n->ownHit;
	n->ownEnd = 0;
	if (!stop && n->codeGen != code) {
		// It goes on though its page's blocks may be gone, itself among them: its words are still to be seen.
		blocksMark(n, paddr, count);
	}
	return stop;
}

// The page instructions were last fetched from, which maps the same while the mode and the address
// width (Status bits 1-7), the ASID and the TLB stay: the interpreter translates an instruction's
// address once a page. Kept out of the machine, whose states it would change; a machine is told apart
// by its address.
static struct {
	const struct N64* n;
	uint64_t vpage;
	uint32_t status, ppage, tlbGen;
	bool cached;
} fetchPage;

static inline __attribute__((always_inline)) bool fetchAddress(struct N64* n, uint64_t pc, uint32_t* paddr) {
	struct CPU* c = &n->cpu;
	uint32_t const status = ((uint32_t) c->cop0[CP0_STATUS] & 0xFE) | ((uint32_t) c->cop0[CP0_ENTRYHI] & 0xFF) << 8;
	if (fetchPage.n == n && fetchPage.vpage == pc >> 12 && fetchPage.status == status && fetchPage.tlbGen == tlbGen && !(pc & 3)) {
		*paddr = fetchPage.ppage | ((uint32_t) pc & 0xFFF);
		c->cachedAccess = fetchPage.cached;
		return true;
	}
	if (!address(n, pc, 4, false, paddr)) {
		return false;
	}
	fetchPage.n = n, fetchPage.vpage = pc >> 12, fetchPage.status = status, fetchPage.tlbGen = tlbGen;
	fetchPage.ppage = *paddr & ~0xFFFu, fetchPage.cached = c->cachedAccess;
	return true;
}

// One instruction, inlined into the interpreter's loop (cpuRun) and cpuStep.
static inline __attribute__((always_inline)) void step(struct N64* n) {
	struct CPU* c = &n->cpu;
	uint64_t const passed = n->cycles - c->countBase;
	uint32_t const now = (uint32_t) (n->countCycles == 2 ? passed >> 1 : passed / n->countCycles);
	if ((uint32_t) ((uint32_t) c->cop0[CP0_COMPARE] - c->lastCount - 1) < now - c->lastCount) {
		c->cop0[CP0_CAUSE] |= 0x8000;
	}
	c->lastCount = now;
	c->inDelay = c->nextInDelay;
	c->nextInDelay = false;
	c->curPc = c->pc;
	if (!c->intHold && interruptPending(n)) {
		cpuException(n, EXC_INT, 0);
		c->curPc = c->pc;
	}
	c->intHold = false;
	uint32_t p;
	if (!fetchAddress(n, c->curPc, &p)) {
		return;
	}
	p ^= endianLanes(c, 4);
	uint32_t op = fetch(n, c->curPc, p);
#ifdef N64_TRACE
	traceInstruction(n);
#endif
	c->pc = c->nextPc;
	c->nextPc += 4;
	execute(n, op);
	c->gpr[0] = 0;
}

void cpuStep(struct N64* n) {
	step(n);
}

// Instructions to the slice's end or the next event, each a cycle plus its stalls.
void cpuRun(struct N64* n) {
	do {
		step(n);
		n->cycles += n->opCycles + n->cpu.stall;
		n->cpu.stall = 0;
	} while (n->slice && n->cycles < n->eventAt);
}

#include "cpu_plain.inc"
