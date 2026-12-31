// A block's straight line, for a host that gives no memory for code: what cpuStepOp does an
// instruction at a time, with the timer and the interrupts looked at once for the block
// (cpuJitReady), as compiled code has them. An instruction that could change either, or raise an
// exception, goes through execute with the CPU's state as it wants it.
#define PLAIN_KINDS(X) \
	X(SLOW) X(NOP) X(ADDIU) X(LUI) X(ORI) X(ANDI) X(XORI) X(SLTI) X(SLTIU) X(ADDI) X(DADDIU) X(SLL) \
	X(SRL) X(SRA) X(SLLV) X(SRLV) X(SRAV) X(ADDU) X(SUBU) X(ADD) X(AND) X(OR) X(XOR) X(NOR) X(SLT) \
	X(SLTU) X(DADDU) X(DSLL32) X(DSRL32) X(DSRA32) X(MFLO) X(MFHI) X(MULT) X(MULTU) X(LB) X(LBU) X(LH) \
	X(LHU) X(LW) X(LWU) X(LD) X(LWC1) X(LDC1) X(SB) X(SH) X(SW) X(SD) X(SWC1) X(SDC1) X(FPU) X(MFC1) X(MTC1) X(ADDS) X(SUBS) X(MULS) X(BC1) \
	X(J) X(JAL) X(JR) X(JALR) X(BEQ) X(BNE) X(BLEZ) X(BGTZ) X(BLTZ) X(BGEZ) X(BEQL) X(BNEL) X(BLEZL) \
	X(BGTZL) X(END)
enum {
#define X(kind) P_##kind,
	PLAIN_KINDS(X)
#undef X
};

uint8_t cpuPlainKind(uint32_t op) {
	uint8_t kind = P_SLOW;
	int into = -1;
	switch (op >> 26) {
	case 0x00:
		into = RD;
		switch (op & 0x3F) {
		case 0x00: kind = P_SLL; break;
		case 0x02: kind = P_SRL; break;
		case 0x03: kind = P_SRA; break;
		case 0x04: kind = P_SLLV; break;
		case 0x06: kind = P_SRLV; break;
		case 0x07: kind = P_SRAV; break;
		case 0x08: return P_JR;
		case 0x09: return RD ? P_JALR : P_SLOW;
		case 0x10: kind = P_MFHI; break;
		case 0x12: kind = P_MFLO; break;
		case 0x18: return P_MULT;
		case 0x19: return P_MULTU;
		case 0x20: return RD ? P_ADD : P_SLOW;
		case 0x21: kind = P_ADDU; break;
		case 0x23: kind = P_SUBU; break;
		case 0x24: kind = P_AND; break;
		case 0x25: kind = P_OR; break;
		case 0x26: kind = P_XOR; break;
		case 0x27: kind = P_NOR; break;
		case 0x2A: kind = P_SLT; break;
		case 0x2B: kind = P_SLTU; break;
		case 0x2D: kind = P_DADDU; break;
		case 0x3C: kind = P_DSLL32; break;
		case 0x3E: kind = P_DSRL32; break;
		case 0x3F: kind = P_DSRA32; break;
		default: return P_SLOW;
		}
		break;
	case 0x01: return RT == 0 ? P_BLTZ : RT == 1 ? P_BGEZ : P_SLOW;
	case 0x02: return P_J;
	case 0x03: return P_JAL;
	case 0x04: return P_BEQ;
	case 0x05: return P_BNE;
	case 0x06: return P_BLEZ;
	case 0x07: return P_BGTZ;
	case 0x08: return RT ? P_ADDI : P_SLOW;
	case 0x09: kind = P_ADDIU; into = RT; break;
	case 0x0A: kind = P_SLTI; into = RT; break;
	case 0x0B: kind = P_SLTIU; into = RT; break;
	case 0x0C: kind = P_ANDI; into = RT; break;
	case 0x0D: kind = P_ORI; into = RT; break;
	case 0x0E: kind = P_XORI; into = RT; break;
	case 0x0F: kind = P_LUI; into = RT; break;
	case 0x11:
		if (RS == 0x08) {
			return RT < 4 ? P_BC1 : P_SLOW;
		}
		if (RS == 0 || RS == 2) {
			return !RT ? P_SLOW : RS ? P_FPU : P_MFC1;
		}
		if (RS == 16 && (op & 0x3F) <= 2) {
			return (uint8_t) (P_ADDS + (op & 0x3F));
		}
		// The arithmetic but for the reserved functions, which raise an exception.
		if (RS == 16 || RS == 17 || RS == 20 || RS == 21) {
			uint32_t const func = op & 0x3F;
			return func < 0x10 || func >= 0x30 || func == 0x20 || func == 0x21 || func == 0x24 || func == 0x25 ? P_FPU : P_SLOW;
		}
		return RS == 4 ? P_MTC1 : P_SLOW;
	case 0x14: return P_BEQL;
	case 0x15: return P_BNEL;
	case 0x16: return P_BLEZL;
	case 0x17: return P_BGTZL;
	case 0x19: kind = P_DADDIU; into = RT; break;
	case 0x20: return RT ? P_LB : P_SLOW;
	case 0x21: return RT ? P_LH : P_SLOW;
	case 0x23: return RT ? P_LW : P_SLOW;
	case 0x24: return RT ? P_LBU : P_SLOW;
	case 0x25: return RT ? P_LHU : P_SLOW;
	case 0x27: return RT ? P_LWU : P_SLOW;
	case 0x37: return RT ? P_LD : P_SLOW;
	case 0x28: return P_SB;
	case 0x29: return P_SH;
	case 0x2B: return P_SW;
	case 0x3F: return P_SD;
	case 0x31: return P_LWC1;
	case 0x35: return P_LDC1;
	case 0x39: return P_SWC1;
	case 0x3D: return P_SDC1;
	}
	return kind != P_SLOW && !into ? P_NOP : kind;
}

// The jumps and branches whose delay slot this loop runs too.
static bool plainBranch(uint8_t kind) {
	return kind == P_BC1 || (kind >= P_J && kind <= P_BGTZL);
}

// What cpuPlainRun wants to know of a block beforehand: each instruction's kind and the cycles from
// the block's start to it (all fixed but for what goes through execute, and for FPU arithmetic with the
// caches' timing, which can take less than it might), and the marks its first instruction waits for. A
// block it can't take whole (a branch without its delay slot, or with another branch there) has no length.
void cpuPlainPrepare(const struct N64* n, struct Block* b) {
	uint32_t cycles = 0, most = 0;
	bool whole = true;
	for (uint32_t i = 0; i < b->count; ++i) {
		uint32_t const op = b->ops[i];
		uint8_t const kind = b->kind[i] = cpuPlainKind(op);
		b->before[i] = (uint16_t) cycles;
		cycles += n->opCycles + (i && cpuLoadStall(op, cpuLoadMark(b->ops[i - 1])));
		cycles += kind == P_MULT || kind == P_MULTU ? 4 : 0;
		if (kind != P_SLOW && cpuFpuOp(op)) {
			*(n->fast ? &cycles : &most) += fpuCycles((op >> 21) & 31, op & 0x3F);
		}
		if (plainBranch(kind)) {
			whole = whole && i + 2 == b->count && !plainBranch(cpuPlainKind(b->ops[i + 1]));
		}
	}
	b->kind[b->count] = P_END;
	b->ops[b->count] = 0;
	b->before[b->count] = (uint16_t) cycles;
	b->length = cycles;
	b->cycles = whole ? cycles + most + 2 : 0;
	b->mark = cpuLoadMark(b->ops[b->count - 1]);
	b->waits[0] = b->waits[1] = 0;
	cpuStallMarks(b->ops[0], b->waits);
}

// RDRAM for a load of size bytes at vaddr, or NULL for the way through the bus.
static inline __attribute__((always_inline)) uint8_t* plainRead(struct N64* n, uint64_t vaddr, uint32_t size) {
	uint32_t const v = (uint32_t) vaddr, p = v + n->vpages[v >> 12];
	if (__builtin_expect((uint64_t) (int64_t) (int32_t) v != vaddr || (v & (size - 1)) || p >= n->ramSize, 0) ||
	    __builtin_expect(n->pageFlags[p >> 12] & PAGE_RDP_WRITES, 0)) {
		return NULL;
	}
	return &n->rdram[p];
}

// The same for a store, in a page nothing else watches; what a write to RDRAM does beside is done. As in
// store(), a cached one writes the bytes and leaves their 9th bits as they were.
static inline __attribute__((always_inline)) uint8_t* plainWrite(struct N64* n, uint64_t vaddr, uint32_t size) {
	uint32_t const v = (uint32_t) vaddr, p = v + n->vpages[VPAGES + (v >> 12)];
	if (__builtin_expect((uint64_t) (int64_t) (int32_t) v != vaddr || (v & (size - 1)) || p >= n->ramSize, 0) ||
	    __builtin_expect(n->pageFlags[p >> 12], 0)) {
		return NULL;
	}
	n->dirtyPages[p >> 12] = 0;
	return &n->rdram[p];
}

static inline __attribute__((always_inline)) void plainWord(uint8_t* to, uint32_t v) {
	uint32_t const swapped = __builtin_bswap32(v);
	memcpy(to, &swapped, 4);
}

// With the caches' timing: the same for a load or a store the D-cache has the line of (a miss goes
// through execute). The line holds the data, but at mle, where RDRAM does.
static inline __attribute__((always_inline)) uint8_t* cachedRead(struct N64* n, uint64_t vaddr, uint32_t size) {
	uint32_t const v = (uint32_t) vaddr, p = v + n->vpages[v >> 12], line = v >> 4 & 511;
	if (__builtin_expect((uint64_t) (int64_t) (int32_t) v != vaddr || (v & (size - 1)) || p >= n->ramSize, 0) || n->cpu.dcacheTag[line] != (p & ~15u)) {
		return NULL;
	}
	if (!n->compat) {
		return &n->cpu.dcacheData[line][p & 15];
	}
	return n->pageFlags[p >> 12] & PAGE_RDP_WRITES ? NULL : &n->rdram[p];
}

static inline __attribute__((always_inline)) uint8_t* cachedWrite(struct N64* n, uint64_t vaddr, uint32_t size) {
	uint32_t const v = (uint32_t) vaddr, p = v + n->vpages[VPAGES + (v >> 12)], line = v >> 4 & 511;
	if (__builtin_expect((uint64_t) (int64_t) (int32_t) v != vaddr || (v & (size - 1)) || p >= n->ramSize, 0) || n->cpu.dcacheTag[line] != (p & ~15u)) {
		return NULL;
	}
	if (!n->compat) {
		n->cpu.dcacheDirty[line] = true;
		return &n->cpu.dcacheData[line][p & 15];
	}
	if (n->pageFlags[p >> 12]) {
		return NULL;
	}
	n->cpu.dcacheDirty[line] = true;
	n->dirtyPages[p >> 12] = 0;
	return &n->rdram[p];
}

// Whether the I-cache has every line of the block, holding what RDRAM does. What they hold is compared
// once: a fill brings what RDRAM has, a write to RDRAM there drops the block, and linesGen counts the rest.
bool cpuPlainLines(const struct N64* n, struct Block* b) {
	const struct CPU* c = &n->cpu;
	uint32_t const end = b->paddr + 4 * b->count;
	bool const same = n->compat || b->linesGen == n->linesGen;
	for (uint32_t p = b->paddr & ~31u, i = b->vaddr >> 5; p < end; p += 32, ++i) {
		if (c->icacheTag[i & 511] != p) {
			return false;
		}
		if (!same && memcmp(c->icacheData[i & 511], &n->rdram[p], 32)) {
			uint32_t const from = p < b->paddr ? b->paddr : p, to = p + 32 < end ? p + 32 : end;
			if (memcmp(&c->icacheData[i & 511][from & 31], &n->rdram[from], to - from)) {
				return false;
			}
		}
	}
	b->linesGen = n->linesGen, b->tagsGen = n->tagsGen;
	return true;
}

// Whether the poll loop b goes round the same again: it loads from RDRAM nobody is drawing to (with the
// caches' timing, from lines the D-cache has), and with its branch's register loaded in the delay slot,
// that says to go on.
static bool plainPolls(struct N64* n, const struct Block* b, bool caches) {
	const uint64_t* r = n->cpu.gpr;
	if (b->reload && (r[b->reload & 31] == 0) != !!(b->reload & 32)) {
		return false;
	}
	for (uint32_t i = 0; i < b->count; ++i) {
		uint32_t const op = b->ops[i];
		if (op >> 26 >= 0x20) {
			uint32_t const size = (uint32_t[]) { 1, 2, 4, 4, 1, 2, 4, 4 }[op >> 26 & 7];
			uint64_t const from = r[RS] + IMM;
			if (caches ? !cachedRead(n, from, op >> 26 == 0x37 ? 8 : size) : op >> 26 == 0x37 ? !plainRead(n, from, 8) : !plainRead(n, from, size)) {
				return false;
			}
		}
	}
	return true;
}

#define PLAIN_RUN cpuPlainRun
#define PLAIN_CACHES 0
#include "cpu_plain_run.inc"
#define PLAIN_RUN cpuPlainRunCaches
#define PLAIN_CACHES 1
#include "cpu_plain_run.inc"
