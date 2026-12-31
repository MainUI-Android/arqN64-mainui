// The loop of cpu_plain.inc, included for each of its two forms: PLAIN_CACHES 1 with the caches' timing.
#if PLAIN_CACHES
#define READ cachedRead
#define WRITE cachedWrite
#else
#define READ plainRead
#define WRITE plainWrite
#endif

// Runs from the block at the pc into the ones it goes to, as long as they are known and end before
// jitLimit. False when cpuJitReady must look again: something out of the straight line happened.
bool PLAIN_RUN(struct N64* n, struct Block* b) {
#define X(kind) &&on##kind,
	static const void* const labels[] = { PLAIN_KINDS(X) };
#undef X
	struct CPU* c = &n->cpu;
	uint64_t* const r = c->gpr;
	uint64_t const limit = n->jitLimit;
	bool const fpu = c->cop0[CP0_STATUS] & ST_CU1, fr = c->cop0[CP0_STATUS] & ST_FR;
	// Where it goes from the block: on, but for a branch.
	uint64_t base = c->pc, after = base + 4 * (uint64_t) b->count;
	uint8_t mark = c->loadMark;
	// The cycle the block's instructions count theirs from; the first one's wait for the instruction before.
	bool waits = mark && (mark == b->waits[0] || mark == b->waits[1]);
	uint64_t cycles = n->cycles + waits;
	const uint32_t* ops = b->ops;
	const uint8_t* kinds = b->kind;
	uint32_t i = 0, op = ops[0];
	uint8_t* at;
	const struct Block* busy = NULL;
#define ON(kind) on##kind:
#define DONE { ++i; op = ops[i]; goto *labels[kinds[i]]; }
#define NEXT (base + 4 * (uint64_t) i + 4)
// (An empty delay slot is nothing but its cycle, and the block's end.)
#define JUMP(taken, to) { after = (taken) ? (to) : NEXT + 4; if (kinds[i + 1] == P_NOP) goto end; DONE }
#define LIKELY(taken) { if (taken) { after = NEXT + (IMM << 2); DONE } \
	cycles += b->before[i + 1] + 1; mark = 0; after = NEXT + 4; goto leave; }
// A single register, and hle's arithmetic on two (fpuExecuteFast's): a denormal, infinity or NaN goes there.
#define SINGLE(k) (fr || !((k) & 1) ? (uint32_t) c->fpr[k] : (uint32_t) (c->fpr[(k) & ~1u] >> 32))
#define ARITH(operator) { \
		if (PLAIN_CACHES || !fpu) goto fpu; \
		uint32_t const ab = SINGLE(RD), bb = SINGLE(RT); \
		uint32_t vb; \
		float a, b; \
		memcpy(&a, &ab, 4), memcpy(&b, &bb, 4); \
		a = a operator b; \
		memcpy(&vb, &a, 4); \
		if (((vb >> 23) & 255) - 1 >= 254u && vb << 1) goto fpu; \
		int const fd = SA; \
		if (fr || !(fd & 1)) c->fpr[fd] = (c->fpr[fd] & ~0xFFFFFFFFull) | vb; \
		else c->fpr[fd & ~1] = (c->fpr[fd & ~1] & 0xFFFFFFFFull) | (uint64_t) vb << 32; \
		DONE \
	}
	goto *labels[kinds[0]];
	ON(NOP) DONE
	ON(ADDIU) r[RT] = sext32((uint32_t) (r[RS] + IMM)); DONE
	ON(LUI) r[RT] = sext32((uint32_t) UIMM << 16); DONE
	ON(ORI) r[RT] = r[RS] | UIMM; DONE
	ON(ANDI) r[RT] = r[RS] & UIMM; DONE
	ON(XORI) r[RT] = r[RS] ^ UIMM; DONE
	ON(SLTI) r[RT] = (int64_t) r[RS] < (int64_t) IMM; DONE
	ON(SLTIU) r[RT] = r[RS] < IMM; DONE
	ON(ADDI) {
		int32_t v;
		if (__builtin_add_overflow((int32_t) r[RS], (int32_t) IMM, &v)) goto slow;
		r[RT] = sext32((uint32_t) v);
		DONE
	}
	ON(ADD) {
		int32_t v;
		if (__builtin_add_overflow((int32_t) r[RS], (int32_t) r[RT], &v)) goto slow;
		r[RD] = sext32((uint32_t) v);
		DONE
	}
	ON(DADDIU) r[RT] = r[RS] + IMM; DONE
	ON(SLL) r[RD] = sext32((uint32_t) r[RT] << SA); DONE
	ON(SRL) r[RD] = sext32((uint32_t) r[RT] >> SA); DONE
	ON(SRA) r[RD] = sext32((uint32_t) ((int64_t) r[RT] >> SA)); DONE
	ON(SLLV) r[RD] = sext32((uint32_t) r[RT] << (r[RS] & 31)); DONE
	ON(SRLV) r[RD] = sext32((uint32_t) r[RT] >> (r[RS] & 31)); DONE
	ON(SRAV) r[RD] = sext32((uint32_t) ((int64_t) r[RT] >> (r[RS] & 31))); DONE
	ON(ADDU) r[RD] = sext32((uint32_t) (r[RS] + r[RT])); DONE
	ON(SUBU) r[RD] = sext32((uint32_t) (r[RS] - r[RT])); DONE
	ON(AND) r[RD] = r[RS] & r[RT]; DONE
	ON(OR) r[RD] = r[RS] | r[RT]; DONE
	ON(XOR) r[RD] = r[RS] ^ r[RT]; DONE
	ON(NOR) r[RD] = ~(r[RS] | r[RT]); DONE
	ON(SLT) r[RD] = (int64_t) r[RS] < (int64_t) r[RT]; DONE
	ON(SLTU) r[RD] = r[RS] < r[RT]; DONE
	ON(DADDU) r[RD] = r[RS] + r[RT]; DONE
	ON(DSLL32) r[RD] = r[RT] << (SA + 32); DONE
	ON(DSRL32) r[RD] = r[RT] >> (SA + 32); DONE
	ON(DSRA32) r[RD] = (uint64_t) ((int64_t) r[RT] >> (SA + 32)); DONE
	ON(MFLO) r[RD] = c->lo; DONE
	ON(MFHI) r[RD] = c->hi; DONE
	ON(MULT) {
		int64_t const v = (int64_t) (r[RS] * (uint64_t) ((int64_t) (r[RT] << 29) >> 29));
		c->lo = sext32((uint32_t) v), c->hi = sext32((uint32_t) ((uint64_t) v >> 32));
		DONE
	}
	ON(MULTU) {
		uint64_t const v = (uint64_t) (uint32_t) r[RS] * (uint32_t) r[RT];
		c->lo = sext32((uint32_t) v), c->hi = sext32((uint32_t) (v >> 32));
		DONE
	}
	ON(LB) if (!(at = READ(n, r[RS] + IMM, 1))) goto slow; r[RT] = (uint64_t) (int64_t) (int8_t) *at; DONE
	ON(LBU) if (!(at = READ(n, r[RS] + IMM, 1))) goto slow; r[RT] = *at; DONE
	ON(LH) if (!(at = READ(n, r[RS] + IMM, 2))) goto slow; r[RT] = (uint64_t) (int64_t) (int16_t) (at[0] << 8 | at[1]); DONE
	ON(LHU) if (!(at = READ(n, r[RS] + IMM, 2))) goto slow; r[RT] = (uint16_t) (at[0] << 8 | at[1]); DONE
	ON(LW) if (!(at = READ(n, r[RS] + IMM, 4))) goto slow; r[RT] = sext32(be32(at)); DONE
	ON(LWU) if (!(at = READ(n, r[RS] + IMM, 4))) goto slow; r[RT] = be32(at); DONE
	ON(LD) if (!(at = READ(n, r[RS] + IMM, 8))) goto slow; r[RT] = (uint64_t) be32(at) << 32 | be32(at + 4); DONE
	ON(LWC1) {
		if (!fpu || !(at = READ(n, r[RS] + IMM, 4))) goto slow;
		int const ft = RT;
		if (fr || !(ft & 1)) c->fpr[ft] = (c->fpr[ft] & ~0xFFFFFFFFull) | be32(at);
		else c->fpr[ft & ~1] = (c->fpr[ft & ~1] & 0xFFFFFFFFull) | (uint64_t) be32(at) << 32;
		DONE
	}
	ON(LDC1) if (!fpu || !(at = READ(n, r[RS] + IMM, 8))) goto slow; c->fpr[fr ? RT : RT & ~1u] = (uint64_t) be32(at) << 32 | be32(at + 4); DONE
	ON(SW) if (!(at = WRITE(n, r[RS] + IMM, 4))) goto slow; plainWord(at, (uint32_t) r[RT]); DONE
	ON(SWC1) {
		if (!fpu || !(at = WRITE(n, r[RS] + IMM, 4))) goto slow;
		plainWord(at, fr || !(RT & 1) ? (uint32_t) c->fpr[RT] : (uint32_t) (c->fpr[RT & ~1u] >> 32));
		DONE
	}
	ON(SD) if (!(at = WRITE(n, r[RS] + IMM, 8))) goto slow; plainWord(at, (uint32_t) (r[RT] >> 32)); plainWord(at + 4, (uint32_t) r[RT]); DONE
	ON(SDC1) {
		if (!fpu || !(at = WRITE(n, r[RS] + IMM, 8))) goto slow;
		uint64_t const v = c->fpr[fr ? RT : RT & ~1u];
		plainWord(at, (uint32_t) (v >> 32)); plainWord(at + 4, (uint32_t) v);
		DONE
	}
	ON(SB) if (!(at = WRITE(n, r[RS] + IMM, 1))) goto slow; *at = (uint8_t) r[RT]; DONE
	ON(SH) if (!(at = WRITE(n, r[RS] + IMM, 2))) goto slow; at[0] = (uint8_t) (r[RT] >> 8), at[1] = (uint8_t) r[RT]; DONE
	ON(FPU)
	fpu:
		if (!fpu) goto slow;
		if (PLAIN_CACHES) {
			if (!fpuProbe(n, op)) goto slow;
			cycles += c->stall;
		} else {
			fpuExecuteFast(n, op);
		}
		c->stall = 0;
		DONE
	ON(MFC1) if (!fpu) goto slow; r[RT] = sext32(SINGLE(RD)); DONE
	ON(MTC1) {
		if (!fpu) goto slow;
		int const fs = RD;
		if (fr || !(fs & 1)) c->fpr[fs] = (c->fpr[fs] & ~0xFFFFFFFFull) | (uint32_t) r[RT];
		else c->fpr[fs & ~1] = (c->fpr[fs & ~1] & 0xFFFFFFFFull) | (uint64_t) (uint32_t) r[RT] << 32;
		DONE
	}
	ON(ADDS) ARITH(+)
	ON(SUBS) ARITH(-)
	ON(MULS) ARITH(*)
	ON(BC1) {
		if (!fpu) goto slow;
		fpuClearCauses(n);
		bool const taken = ((c->fcr31 >> 23) & 1) == (RT & 1);
		if (RT & 2) LIKELY(taken)
		JUMP(taken, NEXT + (IMM << 2))
	}
	ON(J) JUMP(true, (NEXT & ~0x0FFFFFFFull) | (uint64_t) (op & 0x03FFFFFF) << 2)
	ON(JAL) r[31] = NEXT + 4; JUMP(true, (NEXT & ~0x0FFFFFFFull) | (uint64_t) (op & 0x03FFFFFF) << 2)
	ON(JR) JUMP(true, r[RS])
	ON(JALR) {
		uint64_t const to = r[RS];
		r[RD] = NEXT + 4;
		JUMP(true, to)
	}
	ON(BEQ) JUMP(r[RS] == r[RT], NEXT + (IMM << 2))
	ON(BNE) JUMP(r[RS] != r[RT], NEXT + (IMM << 2))
	ON(BLEZ) JUMP((int64_t) r[RS] <= 0, NEXT + (IMM << 2))
	ON(BGTZ) JUMP((int64_t) r[RS] > 0, NEXT + (IMM << 2))
	ON(BLTZ) JUMP((int64_t) r[RS] < 0, NEXT + (IMM << 2))
	ON(BGEZ) JUMP((int64_t) r[RS] >= 0, NEXT + (IMM << 2))
	ON(BEQL) LIKELY(r[RS] == r[RT])
	ON(BNEL) LIKELY(r[RS] != r[RT])
	ON(BLEZL) LIKELY((int64_t) r[RS] <= 0)
	ON(BGTZL) LIKELY((int64_t) r[RS] > 0)
	ON(SLOW)
	slow: {
		// The state as cpuStepOp leaves it for execute, which times the instruction itself.
		bool const delay = i + 1 == b->count && i && plainBranch(kinds[i - 1]);
		uint64_t const pc = base + 4 * (uint64_t) i, status = c->cop0[CP0_STATUS];
		uint32_t const gen = n->blockGen, code = n->codeGen;
		n->cycles = cycles + b->before[i] - (!i && waits);
		c->curPc = pc;
		c->inDelay = delay;
		c->nextInDelay = false;
		uint64_t const went = c->pc = delay ? after : pc + 4;
		c->nextPc = went + 4;
		c->cachedAccess = true;
		c->loadMark = i ? cpuLoadMark(ops[i - 1]) : mark;
		execute(n, op);
		r[0] = 0;
		n->cycles += n->opCycles + c->stall;
		c->stall = 0;
		// Anything out of the straight line, anything an interrupt or the timer may hang on, and a load
		// the next instruction doesn't wait for after all.
		if (delay || c->pc != went || c->nextInDelay || c->intHold || n->blockGen != gen || n->codeGen != code || c->cop0[CP0_STATUS] != status ||
		    op >> 26 == 0x10 || (PLAIN_CACHES && op >> 26 == 0x2F) || interruptPending(n) || i + 1 >= b->count ||
		    (c->loadMark != cpuLoadMark(op) && cpuLoadStall(ops[i + 1], cpuLoadMark(op))) ||
		    n->eventAt < limit || n->cycles + b->cycles - b->before[i + 1] >= limit) {
			return false;
		}
		cycles = n->cycles - b->before[i + 1];
		DONE
	}
	ON(END)
end:
	cycles += b->length;
	mark = b->mark;
leave:;
	// A loop that only waits: straight to its last passes before limit. One that can't be skipped (it waits
	// for a register, say) isn't asked again on every pass.
	if (after == base && b->poll && b != busy && cycles + b->cycles < limit) {
		if (plainPolls(n, b, PLAIN_CACHES)) {
			uint64_t const pass = b->length + (mark && (mark == b->waits[0] || mark == b->waits[1]));
			cycles += (limit - cycles - b->cycles) / pass * pass;
		} else {
			busy = b;
		}
	}
	uint32_t const v = (uint32_t) after;
	const struct JitEntry* je = &n->jitTable[(v >> 2) & (JIT_TABLE_SIZE - 1)];
	if (je->vaddr == v && je->gen == jitTag(n, v) && after == (uint64_t) (int64_t) (int32_t) v) {
		const struct Block* const from = b;
		b = je->code;
		// An idle loop over two blocks, straight to its last rounds.
		if (from->pair == v && b->pair == from->vaddr && cycles + from->cycles + b->cycles < limit && (!PLAIN_CACHES || cpuPlainCached(n, b))) {
			uint64_t const round = from->length + b->length;
			cycles += (limit - cycles - from->cycles - b->cycles) / round * round;
		}
		if (b->cycles && cycles + b->cycles < limit && (!PLAIN_CACHES || cpuPlainCached(n, b))) {
			waits = mark && (mark == b->waits[0] || mark == b->waits[1]);
			cycles += waits;
			base = after, after = base + 4 * (uint64_t) b->count;
			ops = b->ops, kinds = b->kind;
			i = 0, op = ops[0];
			goto *labels[kinds[0]];
		}
	}
	n->cycles = cycles;
	c->pc = after;
	c->nextPc = after + 4;
	c->nextInDelay = false;
	c->loadMark = mark;
	return true;
#undef ON
#undef DONE
#undef NEXT
#undef JUMP
#undef LIKELY
#undef SINGLE
#undef ARITH
}
#undef READ
#undef WRITE
#undef PLAIN_RUN
#undef PLAIN_CACHES
