// A block's straight line, for a host that gives no memory for code: what cpuStepOp does an
// instruction at a time, with the timer and the interrupts looked at once for the block
// (cpuJitReady), as compiled code has them. An instruction that could change either, or raise an
// exception, goes through execute with the CPU's state as it wants it.
enum {
	P_SLOW, P_NOP, P_ADDIU, P_LUI, P_ORI, P_ANDI, P_XORI, P_SLTI, P_SLTIU, P_ADDI, P_DADDIU,
	P_SLL, P_SRL, P_SRA, P_SLLV, P_SRLV, P_SRAV, P_ADDU, P_SUBU, P_ADD, P_AND, P_OR, P_XOR, P_NOR, P_SLT, P_SLTU,
	P_DADDU, P_DSLL32, P_DSRL32, P_DSRA32, P_MFLO, P_MFHI, P_MULT, P_MULTU,
	P_LB, P_LBU, P_LH, P_LHU, P_LW, P_LWU, P_LD, P_LWC1, P_LDC1, P_SB, P_SH, P_SW, P_SD, P_SWC1, P_SDC1,
	P_FPU, P_BC1, P_J, P_JAL, P_JR, P_JALR, P_BEQ, P_BNE, P_BLEZ, P_BGTZ, P_BLTZ, P_BGEZ, P_BEQL, P_BNEL, P_BLEZL, P_BGTZL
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
			return RT ? P_FPU : P_SLOW;
		}
		// The arithmetic but for the reserved functions, which raise an exception.
		if (RS == 16 || RS == 17 || RS == 20 || RS == 21) {
			uint32_t const func = op & 0x3F;
			return func < 0x10 || func >= 0x30 || func == 0x20 || func == 0x21 || func == 0x24 || func == 0x25 ? P_FPU : P_SLOW;
		}
		return RS == 4 ? P_FPU : P_SLOW;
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

bool cpuPlainStall(uint32_t before, uint32_t op) {
	return cpuLoadStall(op, cpuLoadMark(before));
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

void cpuPlainRun(struct N64* n, const uint32_t* ops, const uint8_t* kinds, const uint8_t* stalls, uint32_t count) {
	struct CPU* c = &n->cpu;
	uint64_t* const r = c->gpr;
	uint64_t const base = c->pc, limit = n->jitLimit;
	uint32_t const each = n->opCycles, gen = n->blockGen, code = n->codeGen;
	bool const fpu = c->cop0[CP0_STATUS] & ST_CU1, fr = c->cop0[CP0_STATUS] & ST_FR;
	uint64_t cycles = n->cycles, after = 0;
	// The last instruction's mark isn't its own where execute said otherwise (an uncached load).
	bool delay = false, told = true, marked = cpuLoadStall(ops[0], c->loadMark);
	uint32_t i = 0;
	uint8_t* at;
#define NEXT (base + 4 * (uint64_t) i + 4)
#define JUMP(taken, to) { if (delay) { goto out; } bool const goes = (taken); after = goes ? (to) : NEXT + 4; cycles += each + marked; delay = true; ++i; marked = i < count && stalls[i]; continue; }
#define LIKELY(taken) { if (delay) { goto out; } if (taken) { after = NEXT + (IMM << 2); cycles += each + marked; delay = true; ++i; marked = i < count && stalls[i]; continue; } \
	cycles += each + marked + 1; i += 2; c->loadMark = 0; n->cycles = cycles; c->pc = base + 4 * (uint64_t) i; c->nextPc = c->pc + 4; c->nextInDelay = false; return; }
	for (; i < count && cycles < limit; told = false) {
	again:;
		uint32_t const op = ops[i];
		switch (kinds[i]) {
		case P_NOP: break;
		case P_ADDIU: r[RT] = sext32((uint32_t) (r[RS] + IMM)); break;
		case P_LUI: r[RT] = sext32((uint32_t) UIMM << 16); break;
		case P_ORI: r[RT] = r[RS] | UIMM; break;
		case P_ANDI: r[RT] = r[RS] & UIMM; break;
		case P_XORI: r[RT] = r[RS] ^ UIMM; break;
		case P_SLTI: r[RT] = (int64_t) r[RS] < (int64_t) IMM; break;
		case P_SLTIU: r[RT] = r[RS] < IMM; break;
		case P_ADDI: {
			int32_t v;
			if (__builtin_add_overflow((int32_t) r[RS], (int32_t) IMM, &v)) goto slow;
			r[RT] = sext32((uint32_t) v);
			break;
		}
		case P_ADD: {
			int32_t v;
			if (__builtin_add_overflow((int32_t) r[RS], (int32_t) r[RT], &v)) goto slow;
			r[RD] = sext32((uint32_t) v);
			break;
		}
		case P_DADDIU: r[RT] = r[RS] + IMM; break;
		case P_SLL: r[RD] = sext32((uint32_t) r[RT] << SA); break;
		case P_SRL: r[RD] = sext32((uint32_t) r[RT] >> SA); break;
		case P_SRA: r[RD] = sext32((uint32_t) ((int64_t) r[RT] >> SA)); break;
		case P_SLLV: r[RD] = sext32((uint32_t) r[RT] << (r[RS] & 31)); break;
		case P_SRLV: r[RD] = sext32((uint32_t) r[RT] >> (r[RS] & 31)); break;
		case P_SRAV: r[RD] = sext32((uint32_t) ((int64_t) r[RT] >> (r[RS] & 31))); break;
		case P_ADDU: r[RD] = sext32((uint32_t) (r[RS] + r[RT])); break;
		case P_SUBU: r[RD] = sext32((uint32_t) (r[RS] - r[RT])); break;
		case P_AND: r[RD] = r[RS] & r[RT]; break;
		case P_OR: r[RD] = r[RS] | r[RT]; break;
		case P_XOR: r[RD] = r[RS] ^ r[RT]; break;
		case P_NOR: r[RD] = ~(r[RS] | r[RT]); break;
		case P_SLT: r[RD] = (int64_t) r[RS] < (int64_t) r[RT]; break;
		case P_SLTU: r[RD] = r[RS] < r[RT]; break;
		case P_DADDU: r[RD] = r[RS] + r[RT]; break;
		case P_DSLL32: r[RD] = r[RT] << (SA + 32); break;
		case P_DSRL32: r[RD] = r[RT] >> (SA + 32); break;
		case P_DSRA32: r[RD] = (uint64_t) ((int64_t) r[RT] >> (SA + 32)); break;
		case P_MFLO: r[RD] = c->lo; break;
		case P_MFHI: r[RD] = c->hi; break;
		case P_MULT: {
			int64_t const v = (int64_t) (r[RS] * (uint64_t) ((int64_t) (r[RT] << 29) >> 29));
			c->lo = sext32((uint32_t) v), c->hi = sext32((uint32_t) ((uint64_t) v >> 32));
			cycles += 4;
			break;
		}
		case P_MULTU: {
			uint64_t const v = (uint64_t) (uint32_t) r[RS] * (uint32_t) r[RT];
			c->lo = sext32((uint32_t) v), c->hi = sext32((uint32_t) (v >> 32));
			cycles += 4;
			break;
		}
		case P_LB: if (!(at = plainRead(n, r[RS] + IMM, 1))) goto slow; r[RT] = (uint64_t) (int64_t) (int8_t) *at; break;
		case P_LBU: if (!(at = plainRead(n, r[RS] + IMM, 1))) goto slow; r[RT] = *at; break;
		case P_LH: if (!(at = plainRead(n, r[RS] + IMM, 2))) goto slow; r[RT] = (uint64_t) (int64_t) (int16_t) (at[0] << 8 | at[1]); break;
		case P_LHU: if (!(at = plainRead(n, r[RS] + IMM, 2))) goto slow; r[RT] = (uint16_t) (at[0] << 8 | at[1]); break;
		case P_LW: if (!(at = plainRead(n, r[RS] + IMM, 4))) goto slow; r[RT] = sext32(be32(at)); break;
		case P_LWU: if (!(at = plainRead(n, r[RS] + IMM, 4))) goto slow; r[RT] = be32(at); break;
		case P_LD: if (!(at = plainRead(n, r[RS] + IMM, 8))) goto slow; r[RT] = (uint64_t) be32(at) << 32 | be32(at + 4); break;
		case P_LWC1: {
			if (!fpu || !(at = plainRead(n, r[RS] + IMM, 4))) goto slow;
			int const ft = RT;
			if (fr || !(ft & 1)) c->fpr[ft] = (c->fpr[ft] & ~0xFFFFFFFFull) | be32(at);
			else c->fpr[ft & ~1] = (c->fpr[ft & ~1] & 0xFFFFFFFFull) | (uint64_t) be32(at) << 32;
			break;
		}
		case P_LDC1: if (!fpu || !(at = plainRead(n, r[RS] + IMM, 8))) goto slow; c->fpr[fr ? RT : RT & ~1u] = (uint64_t) be32(at) << 32 | be32(at + 4); break;
		case P_SW: if (!(at = plainWrite(n, r[RS] + IMM, 4))) goto slow; plainWord(at, (uint32_t) r[RT]); break;
		case P_SWC1: {
			if (!fpu || !(at = plainWrite(n, r[RS] + IMM, 4))) goto slow;
			plainWord(at, fr || !(RT & 1) ? (uint32_t) c->fpr[RT] : (uint32_t) (c->fpr[RT & ~1u] >> 32));
			break;
		}
		case P_SD: if (!(at = plainWrite(n, r[RS] + IMM, 8))) goto slow; plainWord(at, (uint32_t) (r[RT] >> 32)); plainWord(at + 4, (uint32_t) r[RT]); break;
		case P_SDC1: {
			if (!fpu || !(at = plainWrite(n, r[RS] + IMM, 8))) goto slow;
			uint64_t const v = c->fpr[fr ? RT : RT & ~1u];
			plainWord(at, (uint32_t) (v >> 32)); plainWord(at + 4, (uint32_t) v);
			break;
		}
		case P_SB: if (!(at = plainWrite(n, r[RS] + IMM, 1))) goto slow; *at = (uint8_t) r[RT]; break;
		case P_SH: if (!(at = plainWrite(n, r[RS] + IMM, 2))) goto slow; at[0] = (uint8_t) (r[RT] >> 8), at[1] = (uint8_t) r[RT]; break;
		case P_FPU:
			if (!fpu) goto slow;
			fpuExecuteFast(n, op);
			cycles += c->stall;
			c->stall = 0;
			break;
		case P_BC1: {
			if (!fpu || delay) goto slow;
			fpuClearCauses(n);
			bool const taken = ((c->fcr31 >> 23) & 1) == (RT & 1);
			if (RT & 2) LIKELY(taken)
			JUMP(taken, NEXT + (IMM << 2))
		}
		case P_J: JUMP(true, (NEXT & ~0x0FFFFFFFull) | (uint64_t) (op & 0x03FFFFFF) << 2)
		case P_JAL: if (delay) goto out; r[31] = NEXT + 4; JUMP(true, (NEXT & ~0x0FFFFFFFull) | (uint64_t) (op & 0x03FFFFFF) << 2)
		case P_JR: JUMP(true, r[RS])
		case P_JALR: {
			if (delay) goto out;
			uint64_t const to = r[RS];
			r[RD] = NEXT + 4;
			JUMP(true, to)
		}
		case P_BEQ: JUMP(r[RS] == r[RT], NEXT + (IMM << 2))
		case P_BNE: JUMP(r[RS] != r[RT], NEXT + (IMM << 2))
		case P_BLEZ: JUMP((int64_t) r[RS] <= 0, NEXT + (IMM << 2))
		case P_BGTZ: JUMP((int64_t) r[RS] > 0, NEXT + (IMM << 2))
		case P_BLTZ: JUMP((int64_t) r[RS] < 0, NEXT + (IMM << 2))
		case P_BGEZ: JUMP((int64_t) r[RS] >= 0, NEXT + (IMM << 2))
		case P_BEQL: LIKELY(r[RS] == r[RT])
		case P_BNEL: LIKELY(r[RS] != r[RT])
		case P_BLEZL: LIKELY((int64_t) r[RS] <= 0)
		case P_BGTZL: LIKELY((int64_t) r[RS] > 0)
		default:
		slow: {
			// The state as cpuStepOp leaves it for execute, which times the instruction itself.
			uint64_t const pc = base + 4 * (uint64_t) i;
			n->cycles = cycles;
			c->curPc = pc;
			c->inDelay = delay;
			c->nextInDelay = false;
			c->pc = delay ? after : pc + 4;
			c->nextPc = c->pc + 4;
			c->cachedAccess = true;
			c->loadMark = marked && i ? cpuLoadMark(ops[i - 1]) : marked ? c->loadMark : 0;
			uint64_t const status = c->cop0[CP0_STATUS], went = c->pc;
			struct FreeAccess access;
			bool const maybeFree = freeBefore(n, op, &access);
			execute(n, op);
			if (maybeFree && freeAfter(n, op, &access)) {
				c->stall = marked;
			}
			r[0] = 0;
			cycles = n->cycles + each + c->stall;
			c->stall = 0;
			n->cycles = cycles;
			++i;
			// Anything out of the straight line, and anything an interrupt or the timer may hang on.
			if (delay || c->pc != went || c->nextInDelay || c->intHold || n->blockGen != gen || n->codeGen != code || c->cop0[CP0_STATUS] != status ||
			    op >> 26 == 0x10 || interruptPending(n) || i >= count || n->eventAt < limit) {
				return;
			}
			marked = c->loadMark && stalls[i];
			told = true;
			goto next;
		}
		}
		cycles += each + marked;
		++i;
		if (delay) {
			// The delay slot done: where the branch goes.
			c->loadMark = cpuLoadMark(op);
			n->cycles = cycles;
			c->pc = after;
			c->nextPc = after + 4;
			c->nextInDelay = false;
			return;
		}
		marked = i < count && stalls[i];
		continue;
	next:
		if (i >= count || cycles >= limit) goto out;
		goto again;
	}
out:
	if (!told) {
		c->loadMark = cpuLoadMark(ops[i - 1]);
	}
	n->cycles = cycles;
	c->pc = base + 4 * (uint64_t) i;
	c->nextPc = delay ? after : c->pc + 4;
	c->nextInDelay = delay;
#undef NEXT
#undef JUMP
#undef LIKELY
}
