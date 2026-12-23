/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
// The AArch64 backend of jit.c, instruction for instruction what jit/x64/backend.c emits.
//
// Registers: x19 = p, x20 = the frame's limit, x21 = p->cycles, x22 = the limit (the next event or
// the frame's limit, whichever is first), x23 = RAM, x24 = the page table (the block table after it), x25 = the scratchpad,
// x26 = cpu.absorb. w0-w13 are scratch (the state's primitives use w0-w2 only); calls into C keep
// x19-x28. The Fast and Balanced modes' blocks keep guest registers in x27, x28, w14, w15 and w17.

#include "../../jit-internal.h"
#include "a64/emit.h"

enum { X0, X1, X2, X3, X4, X5, X6, X7, X8, X9, X10, X11, X12, X13, X14, X15, X16, X17, X19 = 19, X20, X21, X22, X23, X24, X25, X26, X27, X28, X29, X30 };

#define OFF(f) ((unsigned) offsetof(struct Psx, f))
#define GPR_OFF(i) (OFF(cpu.r) + 4 * (unsigned) (i))
#define SCALED 0x1000

static void movI(struct Emitter* e, int reg, uint32_t v) {
	aMovImm(e, reg, v);
}

static void callC(struct Emitter* e, const void* f) {
	aMovImm64(e, X16, (uint64_t) (uintptr_t) f);
	aBlr(e, X16);
}

static void aCmp(struct Emitter* e, int rn, int rm) {
	aDp(e, A_SUBS, ZR, rn, rm, S_LSL, 0);
}

static void aCmpX(struct Emitter* e, int rn, int rm) {
	aDp(e, A_SUBS | W64, ZR, rn, rm, S_LSL, 0);
}

static void aCmpImm(struct Emitter* e, int rn, uint32_t imm) {
	aDpImm(e, A_SUBS_IMM, ZR, rn, imm);
}

static uint8_t* aCbzX(struct Emitter* e, int rt, const void* target) {
	uint8_t* site = emitSite(e, 0xB4000000 | rt);
	if (target && site + 4 <= e->end) {
		patchBranch(site, target);
	}
	return site;
}

// rd = rn op value, through tmp when the constant has no encoding.
static void logicImm(struct Emitter* e, uint32_t immOp, uint32_t regOp, int rd, int rn, uint32_t value, int tmp) {
	if (!aLogicImm(e, immOp, rd, rn, value)) {
		movI(e, tmp, value);
		aDp(e, regOp, rd, rn, tmp, S_LSL, 0);
	}
}

static void storeByteI(struct Emitter* e, unsigned off, uint32_t v) {
	if (v) {
		movI(e, X0, v);
		aStrb(e, X0, X19, off);
	} else {
		aStrb(e, ZR, X19, off);
	}
}

static void storeWordI(struct Emitter* e, unsigned off, uint32_t v) {
	if (v) {
		movI(e, X0, v);
		aStr(e, X0, X19, off);
	} else {
		aStr(e, ZR, X19, off);
	}
}

// x22 = the next event, or the frame's limit when that comes first.
static void loadLimit(struct Emitter* e) {
	aLdrX(e, X22, X19, OFF(nextEvent));
	aCmpX(e, X22, X20);
	aCselX(e, X22, X20, X22, C_GT);
}

static void loadGpr(struct Emitter* e, int host, int reg) {
	if (reg) {
		aLdr(e, host, X19, GPR_OFF(reg));
	} else {
		aMov(e, host, ZR);
	}
}

struct Compile {
	struct Emitter e;
	struct Jit* j;
	struct State st;
	bool fast;
	bool balanced;
	bool immediate;
	bool late;  // the block's conditional branch is decided at its end (jit.c's lateBranch)
	bool flag;  // or before its delay slot, which way kept in w12 (jit.c's flagBranch)
	// The Fast and Balanced modes: the guest registers known to hold value[r] here (jit.c's stKnown)
	uint32_t known, value[32];
	// The GTE known usable here (cop2Usable), and whether this version may know it (not the careful
	// one, which is entered at any instruction)
	bool cop2, cop2Once;
	// The guest registers as the block is about to run with them, and those written since (blockHint)
	const uint32_t* hint;
	uint32_t written;
	bool codePages;  // stores check RAM's code pages (the Fast and Balanced modes' blocks, and the BIOS ROM's)
	uint8_t* stubSites[BLOCK_MAX + 1];
	uint8_t* slows[BLOCK_MAX * 2];
	int slowCount;
	uint8_t* faults[2];  // the instruction's accesses through the fast map
	int faultCount;
	uint8_t* limitSite;  // the Fast block's one check of the limit before its branch, and its ways out
	uint8_t* limitTo[2];
	bool batchLoad;  // a load's cycles go with the block's others (the fast map's, with no other way back)
	struct Cold cold;
	struct { uint8_t* site; uint8_t* cont; int i, k; struct State st; } lines[BLOCK_MAX / 4 + 2];
	int lineCount;
	int8_t cache[32];  // the host register each guest register is kept in, 0 for none
	uint32_t dirty;  // the kept registers memory doesn't have yet
	// The first instruction's commits of a load in flight, after the block: where from, where back
	// to, and the register a load of its own cancels the one in flight for (-1 for none)
	struct { uint8_t* site; uint8_t* back; int cancel; } entries[4];
	int entryCount, cancel;
	// The Fast block's code that seldom runs (ways out, slow paths) goes to coldP, before coldEnd; hotEnd
	// is where the rest ended (NULL until then), overflow says it didn't fit
	uint8_t* coldP;
	uint8_t* coldEnd;
	uint8_t* hotEnd;
	bool overflow;
	// The Fast block's exits' ways out, for after its end
	struct Out { uint8_t* store; uint8_t* site; int s; uint32_t pc; } outs[2];
	int outCount;
};

// The Fast and Balanced modes' blocks keep their most used guest registers in host registers, which
// always have them; memory gets a write before a call into C and at the block's end. After a call
// (which may change them in memory, and needn't keep w14-w17) they're loaded again.
static const int cacheHosts[] = { X27, X28, X14, X15, X17 };

static void cacheReload(struct Compile* k) {
	for (int r = 1; r < 32; r++) {
		if (k->cache[r]) aLdr(&k->e, k->cache[r], X19, GPR_OFF(r));
	}
}

static void cacheFlush(struct Compile* k) {
	for (int r = 1; r < 32; r++) {
		if (k->dirty >> r & 1) aStr(&k->e, k->cache[r], X19, GPR_OFF(r));
	}
	k->dirty = 0;
}

static int gprIn(struct Compile* k, int scratch, int reg, int pending);

// A conditional branch's compare, and the condition it's taken on.
static int branchCompare(struct Compile* k, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31;
	int a = gprIn(k, X6, rs, pending);
	if (op == 0x04 || op == 0x05) {
		aCmp(e, a, rt ? gprIn(k, X7, rt, pending) : ZR);
		return op == 0x04 ? C_EQ : C_NE;
	}
	aCmp(e, a, ZR);
	return op == 0x06 ? C_LE : op == 0x07 ? C_GT : (rt & 1) ? C_PL : C_MI;
}

// A slow path's way into the interpreter: it can't know which kept registers are written yet, and
// a late branch's delay slot wants the branch's way in memory.
static void bSlowBegin(struct Compile* k, const struct Block* b, int i) {
	for (int r = 1; r < 32; r++) {
		if (k->cache[r]) k->dirty |= 1u << r;
	}
	if (k->late && i == b->count - 1) {
		uint32_t pc = b->pc + 4 * (b->count - 2), instr = b->words[b->count - 2];
		uint32_t after = pc + 8, target = pc + 4 + ((uint32_t) (int32_t) (int16_t) instr << 2);
		if ((instr >> 26) == 0x02 || (instr >> 26) == 0x03) {
			storeWordI(&k->e, OFF(cpu.next), ((pc + 4) & 0xF0000000) | (instr & 0x3FFFFFF) << 2);
			return;
		}
		int cc = branchCompare(k, instr, NO_LOAD);
		movI(&k->e, X0, after);
		movI(&k->e, X1, target);
		aCsel(&k->e, X0, X1, X0, cc);
		aStr(&k->e, X0, X19, OFF(cpu.next));
	}
	if (k->flag && i == b->count - 1) {
		uint32_t pc = b->pc + 4 * (b->count - 2), instr = b->words[b->count - 2];
		uint32_t after = pc + 8, target = pc + 4 + ((uint32_t) (int32_t) (int16_t) instr << 2);
		movI(&k->e, X0, after);
		movI(&k->e, X1, target);
		aCmpImm(&k->e, X12, 0);
		aCsel(&k->e, X0, X1, X0, C_NE);
		aStr(&k->e, X0, X19, OFF(cpu.next));
	}
}

static void bCacheBegin(struct Compile* k, const struct Block* b) {
	memset(k->cache, 0, sizeof k->cache);
	k->dirty = 0;
	k->entryCount = 0;
	k->cancel = -1;
	if (!k->fast) return;
	int uses[32] = { 0 };
	for (int i = 0; i < b->count; i++) {
		uint32_t w = b->words[i];
		int op = w >> 26;
		if (op != 0x02 && op != 0x03 && op != 0x0F) uses[w >> 21 & 31]++;
		if (op == 0x00 || op == 0x04 || op == 0x05 || op >= 0x28) uses[w >> 16 & 31]++;
	}
	uses[0] = 0;
	for (int h = 0; h < (int) (sizeof cacheHosts / sizeof *cacheHosts); h++) {
		int best = 0;
		for (int r = 1; r < 32; r++) {
			if (!k->cache[r] && uses[r] > uses[best]) best = r;
		}
		if (uses[best] < 2) break;
		k->cache[best] = (int8_t) cacheHosts[h];
	}
	cacheReload(k);
}

// The register holding guest register reg to read (scratch, loaded from memory, when it isn't kept
// in one): one a load in flight is about to change is copied to scratch first, with its old value.
static int gprIn(struct Compile* k, int scratch, int reg, int pending) {
	int c = k->cache[reg];
	if (!c) {
		loadGpr(&k->e, scratch, reg);
		return scratch;
	}
	if (pending != reg && pending != DYNAMIC) return c;
	aMov(&k->e, scratch, c);
	return scratch;
}

// Guest register reg for an operand read before the instruction's commit (the register keeping it,
// which has it as it was; wzr for register 0, so only for register forms).
static int gprOp(struct Compile* k, int scratch, int reg) {
	if (!reg) return ZR;
	if (k->cache[reg]) return k->cache[reg];
	aLdr(&k->e, scratch, X19, GPR_OFF(reg));
	return scratch;
}

// Guest register reg in scratch, as it is before the instruction's writes.
static void gprCopy(struct Compile* k, int scratch, int reg, int pending) {
	int v = gprIn(k, scratch, reg, pending);
	if (v != scratch) aMov(&k->e, scratch, v);
}

// Guest register reg = the host register value.
static void setGpr(struct Compile* k, int value, int reg) {
	int c = k->cache[reg];
	if (!c) {
		aStr(&k->e, value, X19, GPR_OFF(reg));
		return;
	}
	if (c != value) aMov(&k->e, c, value);
	k->dirty |= 1u << reg;
}

static void setGprI(struct Compile* k, int reg, uint32_t v) {
	movI(&k->e, X0, v);
	setGpr(k, X0, reg);
}

// The primitives jit.c's state uses (w0-w2 only).

static void bAddCycles(struct Compile* k, int n) {
	if (n < 0) aDpImm(&k->e, A_SUB_IMM | W64, X21, X21, (unsigned) -n);
	else aDpImm(&k->e, A_ADD_IMM | W64, X21, X21, (unsigned) n);
}

static void bStoreAbsorb(struct Compile* k, int reg, int v) {
	if (v) {
		movI(&k->e, X0, v);
		aStrb(&k->e, X0, X26, reg);
	} else {
		aStrb(&k->e, ZR, X26, reg);
	}
}

// The fetch's cycle unless w0's absorb entry still hides some (then one less is hidden).
static void absorbStepW0(struct Emitter* e) {
	aLdst(e, L_LDRB, X1, X26, X0, L_UXTW);
	aCmpImm(e, X1, 0);
	aCset(e, X2, C_EQ);
	aDp(e, A_ADD | W64, X21, X21, X2, S_LSL, 0);
	aDpImm(e, A_SUB_IMM, X1, X1, 1);
	aDp(e, A_ADD, X1, X1, X2, S_LSL, 0);
	aLdst(e, L_STRB, X1, X26, X0, L_UXTW);
}

static void bAbsorbStepAt(struct Compile* k, int reg) {
	movI(&k->e, X0, reg);
	absorbStepW0(&k->e);
}

// w0 = memory's absorbWhich with or ORed in
static void awIndirect(struct Emitter* e, int or) {
	aLdrb(e, X0, X19, OFF(cpu.absorbWhich));
	if (or) logicImm(e, A_ORR_IMM, A_ORR, X0, X0, or, X1);
}

static void bAbsorbStepIndirect(struct Compile* k, int or) {
	awIndirect(&k->e, or);
	absorbStepW0(&k->e);
}

static void bZeroAbsorbIndirect(struct Compile* k, int or) {
	awIndirect(&k->e, or);
	aLdst(&k->e, L_STRB, ZR, X26, X0, L_UXTW);
}

static void bStoreAw(struct Compile* k, int v) {
	storeByteI(&k->e, OFF(cpu.absorbWhich), v);
}

static void bOrAw(struct Compile* k, int or) {
	awIndirect(&k->e, or);
	aStrb(&k->e, X0, X19, OFF(cpu.absorbWhich));
}

static void bStoreFudge(struct Compile* k, int v) {
	storeByteI(&k->e, OFF(cpu.readFudge), v);
}

static void bCommitLoad(struct Compile* k, int reg) {
	struct Emitter* e = &k->e;
	aLdr(e, X0, X19, OFF(cpu.ldValue));
	aStr(e, X0, X19, GPR_OFF(reg));
	aLdrb(e, X0, X19, OFF(cpu.ldAbsorb));
	aStrb(e, X0, X26, reg);
	storeWordI(e, OFF(cpu.ldReg), NO_LOAD);
	if (!reg) aStr(e, ZR, X19, GPR_OFF(0));
}

// The Fast and Balanced modes' commits: the value only.
static void bCommitLoadFast(struct Compile* k, int reg) {
	struct Emitter* e = &k->e;
	if (reg) {
		aLdr(e, X0, X19, OFF(cpu.ldValue));
		setGpr(k, X0, reg);
	}
	storeWordI(e, OFF(cpu.ldReg), NO_LOAD);
}

static void bCommitDynamicFast(struct Compile* k) {
	struct Emitter* e = &k->e;
	cacheFlush(k);
	aLdr(e, X0, X19, OFF(cpu.ldReg));
	aCmpImm(e, X0, NO_LOAD);
	uint8_t* none = aBcond(e, C_EQ, NULL);
	aLdr(e, X1, X19, OFF(cpu.ldValue));
	aLdst(e, L_STR, X1, X19, X0, L_UXTW | SCALED);
	storeWordI(e, OFF(cpu.ldReg), NO_LOAD);
	aStr(e, ZR, X19, GPR_OFF(0));
	cacheReload(k);
	patchHere(e, none);
}

// The Fast block's first instruction: a load the block came in with, committed after the block.
static void bCommitEntryFast(struct Compile* k) {
	struct Emitter* e = &k->e;
	cacheFlush(k);
	aLdr(e, X0, X19, OFF(cpu.ldReg));
	aCmpImm(e, X0, NO_LOAD);
	k->entries[k->entryCount].site = aBcond(e, C_NE, NULL);
	k->entries[k->entryCount].back = e->p;
	k->entries[k->entryCount++].cancel = k->cancel;
	k->cancel = -1;
}

static void bCommitDynamic(struct Compile* k) {
	struct Emitter* e = &k->e;
	aLdr(e, X0, X19, OFF(cpu.ldReg));
	aLdr(e, X1, X19, OFF(cpu.ldValue));
	aLdst(e, L_STR, X1, X19, X0, L_UXTW | SCALED);
	aLdrb(e, X1, X19, OFF(cpu.ldAbsorb));
	aLdst(e, L_STRB, X1, X26, X0, L_UXTW);
	aStrb(e, X0, X19, OFF(cpu.readFudge));
	aLogicImm(e, A_AND_IMM, X0, X0, 0x1F);
	aLdrb(e, X1, X19, OFF(cpu.absorbWhich));
	aDp(e, A_ORR, X1, X1, X0, S_LSL, 0);
	aStrb(e, X1, X19, OFF(cpu.absorbWhich));
	storeWordI(e, OFF(cpu.ldReg), NO_LOAD);
	aStr(e, ZR, X19, GPR_OFF(0));
}

static void bSurchargeIndirect(struct Compile* k) {
	struct Emitter* e = &k->e;
	aLdrb(e, X0, X19, OFF(cpu.readFudge));
	aLsrImm(e, X0, X0, 4);
	aLogicImm(e, A_AND_IMM, X0, X0, 2);
	aDp(e, A_ADD | W64, X21, X21, X0, S_LSL, 0);
}

// The block's frame.

static void bBegin(struct Compile* k, struct Jit* j, uint8_t* start, uint8_t* end) {
	memset(k, 0, sizeof *k);
	k->e.start = k->e.p = start;
	k->e.end = end;
	k->j = j;
}

static uint8_t* bHere(struct Compile* k) {
	return k->e.p;
}

static void bJumpTo(struct Compile* k, uint8_t* target) {
	aB(&k->e, target);
}

static void slowAt(struct Compile* k, uint8_t* site) {
	k->slows[k->slowCount++] = site;
}

static void bPatchSlows(struct Compile* k) {
	for (int i = 0; i < k->slowCount; i++) patchHere(&k->e, k->slows[i]);
}

// x0 = the cycle count (or when the GTE is done, if that's later, with gte) plus bound, compared
// with the limit.
static void compareBound(struct Emitter* e, int bound, bool gte, int reads) {
	if (gte) {
		aLdrX(e, X0, X19, OFF(cpu.gteDone));
		aCmpX(e, X0, X21);
		aCselX(e, X0, X21, X0, C_LT);
		aAddImmX(e, X0, X0, (uint32_t) bound);
	} else {
		aAddImmX(e, X0, X21, (uint32_t) bound);
	}
	if (reads) {
		aLdr(e, X1, X19, OFF(dmaSteal));
		movI(e, X2, (uint32_t) reads);
		aMaddX(e, X0, X1, X2, X0);
	}
	aCmpX(e, X0, X22);
}

static void bDecline(struct Compile* k, int bound, bool gte, int reads, uint8_t* careful) {
	compareBound(&k->e, bound, gte, reads);
	aBcond(&k->e, C_GE, careful);
}

static void bCheck(struct Compile* k, int bound, bool gte, int reads, int next) {
	compareBound(&k->e, bound, gte, reads);
	k->stubSites[next] = aBcond(&k->e, C_GE, NULL);
}

// Before instruction i, the first of the block's line k: on while the line's generation is the one
// it was last found as compiled at (see jit/x64/backend.c).
static void bLineCheck(struct Compile* k, struct Block* b, int line, int i) {
	struct Emitter* e = &k->e;
	uint32_t pc = b->pc + 4 * i;
	aLdr(e, X0, X19, OFF(cpu.icacheGen) + 4 * ((pc >> 4) & 255));
	aMovImm64(e, X1, (uint64_t) (uintptr_t) &b->gen[line]);
	aLdr(e, X1, X1, 0);
	aCmp(e, X0, X1);
	k->lines[k->lineCount].site = aBcond(e, C_NE, NULL);
	k->lines[k->lineCount].cont = e->p;
	k->lines[k->lineCount].i = i;
	k->lines[k->lineCount].k = line;
	k->lines[k->lineCount].st = k->st;
	k->lineCount++;
}

static void bHelper(struct Compile* k, const void* f, uint32_t pc, uint32_t instr, bool delay) {
	struct Emitter* e = &k->e;
	cacheFlush(k);
	aStrX(e, X21, X19, OFF(cycles));
	aMovX(e, X0, X19);
	movI(e, X1, pc);
	movI(e, X2, instr);
	movI(e, X3, delay);
	callC(e, f);
	aLdrX(e, X21, X19, OFF(cycles));
	uint8_t* stay = aCbz(e, X0, NULL);
	aB(e, k->j->leave);
	patchHere(e, stay);
	cacheReload(k);
	loadLimit(e);
}

// x2 = a block (memory holds the state): into its clean version when nothing hides any load time and
// no load is in flight, otherwise its generic one.
static void enterVersion(struct Emitter* e, int version) {
	if (version == DYNAMIC) {
		aLdr(e, X0, X19, OFF(cpu.ldReg));
		aCmpImm(e, X0, NO_LOAD);
		uint8_t* generic = aBcond(e, C_NE, NULL);
		aLdrX(e, X0, X26, 0);
		aLdrX(e, X1, X26, 8);
		aDp(e, A_ORR | W64, X0, X0, X1, S_LSL, 0);
		aLdrX(e, X1, X26, 16);
		aDp(e, A_ORR | W64, X0, X0, X1, S_LSL, 0);
		aLdrX(e, X1, X26, 24);
		aDp(e, A_ORR | W64, X0, X0, X1, S_LSL, 0);
		uint8_t* generic2 = aCbnzX(e, X0, NULL);
		aLdrX(e, X3, X2, (unsigned) offsetof(struct Block, body[CLEAN]));
		aBr(e, X3);
		patchHere(e, generic);
		patchHere(e, generic2);
		version = GENERIC;
	}
	aLdrX(e, X3, X2, (unsigned) offsetof(struct Block, body[version]));
	aBr(e, X3);
}

static void linkTo(struct Compile* k, struct Block* b, int s, uint32_t pc, int version) {
	struct Emitter* e = &k->e;
	aCmpX(e, X21, X22);
	uint8_t* in = aBcond(e, C_LT, NULL);
	aB(e, k->j->leave);
	patchHere(e, in);
	aMovImm64(e, X2, (uint64_t) (uintptr_t) &b->link[s]);
	aLdrX(e, X2, X2, 0);
	uint8_t* none = aCbzX(e, X2, NULL);
	aLdr(e, X4, X19, OFF(cpu.icacheChanges));
	aLdr(e, X5, X2, (unsigned) offsetof(struct Block, checked));
	aCmp(e, X4, X5);
	uint8_t* changed = aBcond(e, C_NE, NULL);
	uint8_t* go = e->p;
	enterVersion(e, version);
	patchHere(e, changed);
	aAddImmX(e, X11, X19, OFF(cpu.icacheGen));
	aLdr(e, X12, X11, 4 * ((pc >> 4) & 255));
	aLdr(e, X13, X2, (unsigned) offsetof(struct Block, gen));
	aCmp(e, X12, X13);
	uint8_t* miss = aBcond(e, C_NE, NULL);
	aStr(e, X4, X2, (unsigned) offsetof(struct Block, checked));
	aB(e, go);
	patchHere(e, none);
	patchHere(e, miss);
	aStrX(e, X21, X19, OFF(cycles));
	aMovX(e, X0, X19);
	aMovImm64(e, X1, (uint64_t) (uintptr_t) &b->link[s]);
	movI(e, X2, pc);
	callC(e, (const void*) jitLink);
	aLdrX(e, X21, X19, OFF(cycles));
	loadLimit(e);
	aBr(e, X0);
}

void jitIdle(struct Psx* p, struct Block* b, int64_t limit);

// An idle loop going round again (memory has the state): jitIdle, while it's on.
// The Fast mode's branch back of a loop: every 64 times round, jitLoop looks at it.
static void loopRound(struct Compile* k, struct Block* b) {
	struct Emitter* e = &k->e;
	if (!k->fast || k->balanced) return;
	aMovImm64(e, X1, (uint64_t) (uintptr_t) &b->loopTicks);
	aLdr(e, X0, X1, 0);
	aDpImm(e, A_ADD_IMM, X0, X0, 1);
	aStr(e, X0, X1, 0);
	aLogicImm(e, A_ANDS_IMM, ZR, X0, 63);
	uint8_t* not = aBcond(e, C_NE, NULL);
	aStrX(e, X21, X19, OFF(cycles));
	aMovX(e, X0, X19);
	aMovImm64(e, X1, (uint64_t) (uintptr_t) b);
	callC(e, (const void*) jitLoop);
	aLdrX(e, X21, X19, OFF(cycles));
	loadLimit(e);
	patchHere(e, not);
}

static void idleRound(struct Compile* k, struct Block* b) {
	struct Emitter* e = &k->e;
	if (!b->idle) return;
	aMovImm64(e, X1, (uint64_t) (uintptr_t) b);
	aLdrb(e, X0, X1, (unsigned) offsetof(struct Block, idle));
	uint8_t* off = aCbz(e, X0, NULL);
	aStrX(e, X21, X19, OFF(cycles));
	aMovX(e, X0, X19);
	aMovX(e, X2, X22);
	callC(e, (const void*) jitIdle);
	aLdrX(e, X21, X19, OFF(cycles));
	patchHere(e, off);
}

// The Fast mode's way on to pc: a branch straight to the linked block once there is one (on to the
// next instruction until then), and memory gets pc, next and branched only on the way through the
// link's cell or out.
// A Fast block's exit: on to the linked block, or (past the limit, or not linked yet: the exit's
// branch goes on to the next instruction) to its way out after the block's end, which bEnd adds.
static void linkFast(struct Compile* k, struct Block* b, int s, uint32_t pc) {
	struct Emitter* e = &k->e;
	aCmpX(e, X21, X22);
	uint8_t* store = aBcond(e, C_GE, NULL);
	b->exitSite[s] = aB(e, NULL);
	patchHere(e, b->exitSite[s]);
	k->outs[k->outCount++] = (struct Out) { store, aB(e, NULL), s, pc };
}

static void bEndExits(struct Compile* k, struct Block* b, int version);

// linkFast past the limit's check, which came before (the out of the block's end after its own).
static void linkThrough(struct Compile* k, struct Block* b, int s, uint32_t pc) {
	struct Emitter* e = &k->e;
	b->exitSite[s] = aB(e, NULL);
	patchHere(e, b->exitSite[s]);
	k->outs[k->outCount++] = (struct Out) { NULL, aB(e, NULL), s, pc };
}

// Code from here on goes to the cold part, away from the code that runs.
static void bColdBegin(struct Compile* k) {
	if (!k->coldP || k->hotEnd) return;
	k->hotEnd = k->e.p;
	k->overflow = k->e.p > k->e.end;
	k->e.p = k->coldP;
	// (when the code that runs didn't fit, its branches' sites past the end are in the cold part: nothing more is
	// written or patched, and the block goes to a new chunk)
	k->e.end = k->overflow ? k->e.start : k->coldEnd;
}

static void bEnd(struct Compile* k, struct Block* b, int version) {
	struct Emitter* e = &k->e;
	k->outCount = 0;
	k->limitSite = NULL;
	bEndExits(k, b, version);
	if (k->fast) bColdBegin(k);
	if (k->limitSite) {
		// The limit came before the block's branch: its way out decides the branch again
		patchHere(e, k->limitSite);
		const struct Block* bb = b;
		uint32_t pc = bb->pc + 4 * (bb->count - 2), instr = bb->words[bb->count - 2];
		uint32_t target = pc + 4 + ((uint32_t) (int32_t) (int16_t) instr << 2);
		int cc;
		if (k->late) {
			cc = branchCompare(k, instr, NO_LOAD);
		} else if (k->flag) {
			aCmpImm(e, X12, 0);
			cc = C_NE;
		} else {
			aLdr(e, X0, X19, OFF(cpu.next));
			movI(e, X1, target);
			aCmp(e, X0, X1);
			cc = C_EQ;
		}
		k->limitTo[0] = aBcond(e, cc, NULL);
		k->limitTo[1] = aB(e, NULL);
	}
	for (int i = 0; i < k->outCount; i++) {
		const struct Out* o = &k->outs[i];
		if (k->limitSite && k->limitTo[o->s]) patchHere(e, k->limitTo[o->s]);
		if (o->store) patchHere(e, o->store);
		patchHere(e, o->site);
		storeWordI(e, OFF(cpu.pc), o->pc);
		storeWordI(e, OFF(cpu.next), o->pc + 4);
		aStrb(e, ZR, X19, OFF(cpu.branched));
		linkTo(k, b, o->s, o->pc, GENERIC);
	}
}

static void bEndExits(struct Compile* k, struct Block* b, int version) {
	struct Emitter* e = &k->e;
	cacheFlush(k);
	if (!b->delay && k->fast) {
		linkFast(k, b, 0, b->pc + 4 * b->count);
		return;
	}
	if (!b->delay) {
		uint32_t endPc = b->pc + 4 * b->count;
		storeWordI(e, OFF(cpu.pc), endPc);
		storeWordI(e, OFF(cpu.next), endPc + 4);
		aStrb(e, ZR, X19, OFF(cpu.branched));
		linkTo(k, b, 0, endPc, version);
		return;
	}
	uint32_t pc = b->pc + 4 * (b->count - 2), instr = b->words[b->count - 2];
	int op = instr >> 26;
	if (k->fast && op != 0x00) {
		uint32_t after = pc + 8, target = pc + 4 + ((uint32_t) (int32_t) (int16_t) instr << 2);
		if (op == 0x02 || op == 0x03) {
			idleRound(k, b);
			linkFast(k, b, 0, ((pc + 4) & 0xF0000000) | (instr & 0x3FFFFFF) << 2);
		} else if (target == after) {
			linkFast(k, b, 0, target);
		} else {
			// (the limit once for both ways, unless the way taken goes round a loop, whose looks come
			// before the limit's as they would on their own)
			bool rounds = b->idle || (target <= pc && !k->balanced);
			if (!rounds) {
				aCmpX(e, X21, X22);
				k->limitSite = aBcond(e, C_GE, NULL);
			}
			uint8_t* other;
			if (k->late) {
				other = aBcond(e, branchCompare(k, instr, NO_LOAD) ^ 1, NULL);
			} else if (k->flag) {
				other = aCbz(e, X12, NULL);
			} else {
				aLdr(e, X0, X19, OFF(cpu.next));
				movI(e, X1, target);
				aCmp(e, X0, X1);
				other = aBcond(e, C_NE, NULL);
			}
			idleRound(k, b);
			if (target <= pc) loopRound(k, b);
			if (rounds) {
				linkFast(k, b, 0, target);
				patchHere(e, other);
				linkFast(k, b, 1, after);
			} else {
				linkThrough(k, b, 0, target);
				patchHere(e, other);
				linkThrough(k, b, 1, after);
			}
		}
		return;
	}
	aLdr(e, X0, X19, OFF(cpu.next));
	if (k->fast && op == 0x00) {
		aB(e, k->j->dispatchJr);
		return;
	}
	aStr(e, X0, X19, OFF(cpu.pc));
	aDpImm(e, A_ADD_IMM, X1, X0, 4);
	aStr(e, X1, X19, OFF(cpu.next));
	aStrb(e, ZR, X19, OFF(cpu.branched));
	if (op == 0x00) {
		aB(e, k->j->dispatchPc);
		return;
	}
	uint32_t after = pc + 8, target = pc + 4 + ((uint32_t) (int32_t) (int16_t) instr << 2);
	if (op == 0x02 || op == 0x03) {
		linkTo(k, b, 0, ((pc + 4) & 0xF0000000) | (instr & 0x3FFFFFF) << 2, version);
	} else if (target == after) {
		linkTo(k, b, 0, target, version);
	} else {
		movI(e, X1, target);
		aCmp(e, X0, X1);
		uint8_t* other = aBcond(e, C_NE, NULL);
		linkTo(k, b, 0, target, version);
		patchHere(e, other);
		linkTo(k, b, 1, after, version);
	}
}

static uint8_t* bFinish(struct Compile* k, struct Block* b) {
	struct Emitter* e = &k->e;
	for (int n = 0; n < k->entryCount; n++) {
		// x0 = the load in flight's register, the instruction's own load to it cancelling it
		patchHere(e, k->entries[n].site);
		uint8_t* cancelled = NULL;
		if (k->entries[n].cancel >= 0) {
			aCmpImm(e, X0, k->entries[n].cancel);
			cancelled = aBcond(e, C_EQ, NULL);
		}
		aLdr(e, X1, X19, OFF(cpu.ldValue));
		aLdst(e, L_STR, X1, X19, X0, L_UXTW | SCALED);
		aStr(e, ZR, X19, GPR_OFF(0));
		cacheReload(k);
		if (cancelled) patchHere(e, cancelled);
		storeWordI(e, OFF(cpu.ldReg), NO_LOAD);
		aB(e, k->entries[n].back);
	}
	for (int l = 0; l < k->lineCount; l++) {
		int i = k->lines[l].i;
		uint32_t pc = b->pc + 4 * i;
		patchHere(e, k->lines[l].site);
		struct State keep = k->st;
		k->st = k->lines[l].st;
		stFlush(k);
		k->st = keep;
		storeWordI(e, OFF(cpu.pc), pc);
		if (b->delay && i == b->count - 1) {
			storeByteI(e, OFF(cpu.branched), 1);
		} else {
			storeWordI(e, OFF(cpu.next), pc + 4);
			aStrb(e, ZR, X19, OFF(cpu.branched));
		}
		aStrX(e, X21, X19, OFF(cycles));
		aMovX(e, X0, X19);
		aMovImm64(e, X1, (uint64_t) (uintptr_t) b);
		movI(e, X2, k->lines[l].k);
		movI(e, X3, i);
		callC(e, (const void*) jitLineMiss);
		aLdrX(e, X21, X19, OFF(cycles));
		loadLimit(e);
		aDpImm(e, A_SUBS_IMM | W64, ZR, X0, 1);
		aBcond(e, C_EQ, k->lines[l].cont);
		aBr(e, X0);
	}
	for (int i = 1; i < b->count; i++) {
		if (!k->stubSites[i]) continue;
		patchHere(e, k->stubSites[i]);
		storeWordI(e, OFF(cpu.pc), b->pc + 4 * i);
		if (b->delay && i == b->count - 1) {
			storeByteI(e, OFF(cpu.branched), 1);
		} else {
			storeWordI(e, OFF(cpu.next), b->pc + 4 * i + 4);
			aStrb(e, ZR, X19, OFF(cpu.branched));
			// to go on from here
			aMovImm64(e, X1, (uint64_t) (uintptr_t) &k->j->resumeBlock);
			aMovImm64(e, X2, (uint64_t) (uintptr_t) b);
			aStrX(e, X2, X1, 0);
			movI(e, X2, i);
			aStr(e, X2, X1, (unsigned) (offsetof(struct Jit, resumeIndex) - offsetof(struct Jit, resumeBlock)));
			aLdr(e, X2, X19, OFF(cpu.icacheChanges));
			aStr(e, X2, X1, (unsigned) (offsetof(struct Jit, resumeChanges) - offsetof(struct Jit, resumeBlock)));
		}
		aB(e, k->j->leave);
	}
	return e->p > e->end || k->overflow ? NULL : e->p;
}

void backendFlush(uint8_t* start, uint8_t* end) {
	__builtin___clear_cache((char*) start, (char*) end);
}

// A link's branch at site straight to a block, or back to the link's way through its cell.
void backendPatchJump(uint8_t* site, uint8_t* to) {
	patchBranch(site, to);
	backendFlush(site, site + 4);
}

void backendUnpatchJump(uint8_t* site) {
	backendPatchJump(site, site + 4);
}

// The instructions.

// x9 = the RAM offset of the address in w10, from its 1 MB page's entry in the table before the
// block table (x3 and x4 are scratch); taken at *otherSite when it isn't RAM.
static void ramOffset(struct Compile* k, uint8_t** otherSite) {
	struct Emitter* e = &k->e;
	aLsrImm(e, X3, X10, 20);
	aLdst(e, L_LDRX, X9, X24, X3, L_UXTW | SCALED);
	aDp(e, A_ADDS | W64, X9, X9, X10, S_LSL, 0);
	*otherSite = aBcond(e, C_MI, NULL);
}

// The Fast and Balanced modes: a store to a piece of RAM recompiled code came from goes the slow way,
// which throws the code out (x9 = the RAM offset; w0 and x1 are scratch).
static void codePageCheck(struct Compile* k) {
	struct Emitter* e = &k->e;
	if (!k->codePages) return;
	aLsrImm(e, X0, X9, CODE_SHIFT);
	aAddImmX(e, X1, X19, OFF(codePage));
	aLdst(e, L_LDRB, X0, X1, X0, L_UXTW);
	slowAt(k, aCbnz(e, X0, NULL));
}

// Not RAM: w9 = the scratchpad offset of the address in w10, or the slow path. The scratchpad is
// (a & 0x7FFFFC00) == 0x1F800000 (all of it below 0xA0000000; w2 is scratch).
static void scratchOffset(struct Compile* k) {
	struct Emitter* e = &k->e;
	aLogicImm(e, A_AND_IMM, X2, X10, 0x7FFFFC00);
	aLogicImm(e, A_EOR_IMM, X2, X2, 0x1F800000);
	slowAt(k, aCbnz(e, X2, NULL));
	aLogicImm(e, A_AND_IMM, X9, X10, 0x3FF);
}

// Whether a load or store probably goes to the scratchpad: its base register as the block is about to
// run with it, unless written in the block before (the stack pointer's moves keep to its region).
// Either way both ways are there; the likely one is inline, the other after the block's end.
static bool blockHint(struct Compile* k, uint32_t instr) {
	int rs = instr >> 21 & 31;
	if (!k->hint || (rs != 29 && (k->written >> rs & 1))) return false;
	uint32_t a = k->hint[rs] + (uint32_t) (int32_t) (int16_t) instr;
	return (a & 0x7FFFFC00) == 0x1F800000;
}

// The scratchpad's way inline: x9 = the offset of the address in x10 there, or (*otherSite) on to
// RAM's way (w2 is scratch).
static void scratchFirst(struct Compile* k, uint8_t** otherSite) {
	struct Emitter* e = &k->e;
	aLogicImm(e, A_AND_IMM, X2, X10, 0x7FFFFC00);
	aLogicImm(e, A_EOR_IMM, X2, X2, 0x1F800000);
	*otherSite = aCbnz(e, X2, NULL);
	aLogicImm(e, A_AND_IMM, X9, X10, 0x3FF);
}

static void address(struct Compile* k, uint32_t instr, int width, int pending) {
	struct Emitter* e = &k->e;
	int rs = instr >> 21 & 31;
	int32_t imm = (int16_t) instr;
	int base = gprIn(k, X10, rs, pending);
	if (imm) aAddImm(e, X10, base, imm, X3);
	else if (base != X10) aMov(e, X10, base);
	if (width > 1) {
		aLogicImm(e, A_ANDS_IMM, ZR, X10, width - 1);
		slowAt(k, aBcond(e, C_NE, NULL));
	}
}

// The fast map's way: w9 = the address (all 4 GB are mapped, misaligned accesses go on as the host
// does them).
static void fastAddress(struct Compile* k, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int rs = instr >> 21 & 31;
	int32_t imm = (int16_t) instr;
	int base = gprIn(k, X9, rs, pending);
	if (imm) aAddImm(e, X9, base, imm, X3);
	else if (base != X9) aMov(e, X9, base);
}

static int cancelSame(struct Compile* k, int pending, int rt) {
	struct Emitter* e = &k->e;
	if (pending == DYNAMIC && k->fast) {
		k->cancel = rt;
		return DYNAMIC;
	}
	if (pending == DYNAMIC) {
		aLdr(e, X0, X19, OFF(cpu.ldReg));
		aCmpImm(e, X0, rt);
		uint8_t* other = aBcond(e, C_NE, NULL);
		aStr(e, ZR, X19, OFF(cpu.ldReg));
		patchHere(e, other);
		return DYNAMIC;
	}
	return pending == rt ? 0 : pending;
}

// The scratchpad's way for a memory instruction, from *site with the state as it is now, back to here.
static void coldHere(struct Compile* k, int kind, uint8_t* site, uint32_t instr, int pending, struct State start) {
	k->cold = (struct Cold) { site, k->e.p, kind, pending, instr, start, k->immediate };
}

// A load from [x23 + x9] (RAM) or [x25 + x9] (the scratchpad, pass 1), then the load in flight as
// the interpreter leaves it.
// A read from RAM: the cycles a GPU block transfer takes from it (p->dmaSteal), and its wait the next
// instructions may hide, absorb more (the Exact mode; w1 is scratch).
static void bSteal(struct Compile* k, int absorb) {
	struct Emitter* e = &k->e;
	aLdr(e, X1, X19, OFF(dmaSteal));
	aDp(e, A_ADD | W64, X21, X21, X1, S_LSL, 0);
	aDpImm(e, A_ADD_IMM, X1, X1, absorb);
	aStrb(e, X1, X19, OFF(cpu.ldAbsorb));
}

static void loadPass(struct Compile* k, uint32_t instr, int pending, int pass) {
	struct Emitter* e = &k->e;
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31;
	static const uint32_t loads[6] = { L_LDRSB, L_LDRSH, 0, L_LDR, L_LDRB, L_LDRH };
	aLdst(e, loads[op - 0x20], X5, pass == 0 ? X23 : X25, X9, L_UXTW);
	stUses(k, rs);
	stCommit(k, cancelSame(k, pending, rt));
	if (k->immediate) {
		if (k->batchLoad) k->st.cycles += 5;
		else if (pass == 0) aDpImm(e, A_ADD_IMM | W64, X21, X21, 5);
		if (rt) setGpr(k, X5, rt);
		return;
	}
	int surcharge = stBeginRead(k);
	if (k->fast) {
		if (k->batchLoad) k->st.cycles += 5;
		else if (pass == 0) aDpImm(e, A_ADD_IMM | W64, X21, X21, 5);
	} else if (pass == 0) {
		if (surcharge < 0) bSurchargeIndirect(k);
		aDpImm(e, A_ADD_IMM | W64, X21, X21, 5 + (surcharge > 0 ? surcharge : 0));
		bSteal(k, 5);
	} else {
		aStrb(e, ZR, X19, OFF(cpu.ldAbsorb));
	}
	aStr(e, X5, X19, OFF(cpu.ldValue));
	storeWordI(e, OFF(cpu.ldReg), rt);
}

// LWC2's read from RAM or the scratchpad, as loadPass.
static void lwc2Pass(struct Compile* k, uint32_t instr, int pending, int pass) {
	struct Emitter* e = &k->e;
	int rs = instr >> 21 & 31;
	aLdst(e, L_LDR, X5, pass == 0 ? X23 : X25, X9, L_UXTW);
	stUses(k, rs);
	stCommit(k, pending);
	int surcharge = stBeginRead(k);
	if (k->fast) {
		if (pass == 0) aDpImm(e, A_ADD_IMM | W64, X21, X21, 4);
	} else if (pass == 0) {
		if (surcharge < 0) bSurchargeIndirect(k);
		aDpImm(e, A_ADD_IMM | W64, X21, X21, 4 + (surcharge > 0 ? surcharge : 0));
		bSteal(k, 4);
	} else {
		aStrb(e, ZR, X19, OFF(cpu.ldAbsorb));
	}
}

// A memory instruction's address known when compiled: 1 for RAM, 2 for the scratchpad (x9 = the
// offset), 0 otherwise.
static int knownAddress(struct Compile* k, uint32_t instr, int width) {
	int rs = instr >> 21 & 31;
	if (!(k->known >> rs & 1)) return 0;
	uint32_t a = k->value[rs] + (uint32_t) (int32_t) (int16_t) instr, seg = a >> 29;
	if (a & (width - 1)) return 0;
	if ((seg == 0 || seg == 4 || seg == 5) && (a & 0x1FFFFFFF) < 0x800000) {
		movI(&k->e, X9, a & k->j->ramMask);
		return 1;
	}
	if ((a & 0x7FFFFC00) == 0x1F800000 && a < 0xA0000000) {
		movI(&k->e, X9, a & 0x3FF);
		return 2;
	}
	return 0;
}

// An address known when compiled that is misaligned for the access: the fast map would let the host
// read or write it as it is, so it takes the checked way, which raises the address error.
static bool knownMisaligned(struct Compile* k, uint32_t instr, int width) {
	int rs = instr >> 21 & 31;
	return width > 1 && (k->known >> rs & 1) && ((k->value[rs] + (uint32_t) (int32_t) (int16_t) instr) & (width - 1));
}

static void emitLoad(struct Compile* k, uint32_t instr, int pending) {
	int op = instr >> 26;
	int width = op == 0x23 ? 4 : (op == 0x21 || op == 0x25) ? 2 : 1;
	int known = knownAddress(k, instr, width);
	if (known) {
		loadPass(k, instr, pending, known - 1);
		return;
	}
	if (k->fast && k->j->fast && !knownMisaligned(k, instr, width)) {
		fastAddress(k, instr, pending);
		k->faults[k->faultCount++] = k->e.p;
		k->batchLoad = true;
		loadPass(k, instr, pending, 0);
		k->batchLoad = false;
		return;
	}
	address(k, instr, width, pending);
	uint8_t* otherSite;
	bool scratch = blockHint(k, instr);
	if (scratch) scratchFirst(k, &otherSite);
	else ramOffset(k, &otherSite);
	struct State start = k->st;
	loadPass(k, instr, pending, scratch);
	coldHere(k, COLD_LOAD | (scratch ? COLD_RAM : 0), otherSite, instr, pending, start);
}

// The Fast mode's LWL, LWR, SWL and SWR in RAM or the scratchpad: the aligned word with the register merged in (as
// cpu.c's; a load's merge takes the load in flight to its register, which instruction 0 can't know).
static void emitUnaligned(struct Compile* k, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31;
	address(k, instr, 1, pending);
	// (x11 = the word, in RAM or the scratchpad)
	uint8_t* other;
	ramOffset(k, &other);
	if (op >= 0x28) codePageCheck(k);
	aLogicImm(e, A_AND_IMM, X9, X9, ~3u);
	aDp(e, A_ADD | W64, X11, X23, X9, S_LSL, 0);
	if (op < 0x28) aDpImm(e, A_ADD_IMM | W64, X21, X21, 5);
	uint8_t* join = aB(e, NULL);
	patchHere(e, other);
	scratchOffset(k);
	aLogicImm(e, A_AND_IMM, X9, X9, ~3u);
	aDp(e, A_ADD | W64, X11, X25, X9, S_LSL, 0);
	patchHere(e, join);
	aLdr(e, X5, X11, 0);
	aUbfx(e, X2, X10, 0, 2);
	aLslImm(e, X2, X2, 3);
	movI(e, X4, 24);
	aDp(e, A_SUB, X4, X4, X2, S_LSL, 0);
	if (op >= 0x28) {
		int t = gprIn(k, X6, rt, pending);
		stUses(k, rs);
		stUses(k, rt);
		stCommit(k, pending);
		if (op == 0x2A) {
			// (bytes 0 to k take the register's top k + 1)
			movI(e, X3, 0xFFFFFF00);
			aDp(e, A_LSLV, X3, X3, X2, S_LSL, 0);
			aDp(e, A_LSRV, X4, t, X4, S_LSL, 0);
		} else {
			// (bytes k to 3 take its low 4 - k)
			movI(e, X3, 0x00FFFFFF);
			aDp(e, A_LSRV, X3, X3, X4, S_LSL, 0);
			aDp(e, A_LSLV, X4, t, X2, S_LSL, 0);
		}
		aDp(e, A_AND, X5, X5, X3, S_LSL, 0);
		aDp(e, A_ORR, X5, X5, X4, S_LSL, 0);
		aStr(e, X5, X11, 0);
		return;
	}
	int v;
	stUses(k, rs);
	if (pending == rt) {
		aLdr(e, X6, X19, OFF(cpu.ldValue));
		v = X6;
	} else {
		v = gprIn(k, X6, rt, pending);
	}
	stCommit(k, cancelSame(k, pending, rt));
	if (op == 0x22) {
		movI(e, X3, 0x00FFFFFF);
		aDp(e, A_LSRV, X3, X3, X2, S_LSL, 0);
		aDp(e, A_AND, X3, v, X3, S_LSL, 0);
		aDp(e, A_LSLV, X5, X5, X4, S_LSL, 0);
	} else {
		movI(e, X3, 0xFFFFFFFF);
		aDp(e, A_LSRV, X3, X3, X2, S_LSL, 0);
		aDp(e, A_BIC, X3, v, X3, S_LSL, 0);
		aDp(e, A_LSRV, X5, X5, X2, S_LSL, 0);
	}
	aDp(e, A_ORR, X5, X5, X3, S_LSL, 0);
	stBeginRead(k);
	aStr(e, X5, X19, OFF(cpu.ldValue));
	storeWordI(e, OFF(cpu.ldReg), rt);
}

static void emitStore(struct Compile* k, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31;
	int width = op == 0x2B ? 4 : op == 0x29 ? 2 : 1;
	int known = knownAddress(k, instr, width);
	if (!known && k->fast && k->j->fast && !knownMisaligned(k, instr, width)) {
		// (through the fast map; the load in flight commits after the store, which may fault first)
		fastAddress(k, instr, pending);
		if (k->codePages) {
			aUbfx(e, X0, X9, CODE_SHIFT, 29 - CODE_SHIFT);
			aDpImm(e, A_SUB_IMM | W64, X1, X23, FAST_CODE);
			aLdst(e, L_LDRB, X0, X1, X0, L_UXTW);
			slowAt(k, aCbnz(e, X0, NULL));
		}
		int v = gprIn(k, X5, rt, pending);
		stUses(k, rs);
		stUses(k, rt);
		k->faults[k->faultCount++] = e->p;
		aLdst(e, width == 4 ? L_STR : width == 2 ? L_STRH : L_STRB, v, X23, X9, L_UXTW);
		stCommit(k, pending);
		return;
	}
	if (!known) address(k, instr, width, pending);
	if (known == 1) {
		codePageCheck(k);
		aDp(e, A_ADD | W64, X11, X23, X9, S_LSL, 0);
	} else if (known == 2) {
		aDp(e, A_ADD | W64, X11, X25, X9, S_LSL, 0);
	} else if (blockHint(k, instr)) {
		uint8_t* otherSite;
		scratchFirst(k, &otherSite);
		aDp(e, A_ADD | W64, X11, X25, X9, S_LSL, 0);
		coldHere(k, COLD_STORE | COLD_RAM, otherSite, instr, pending, k->st);
	} else {
		uint8_t* otherSite;
		ramOffset(k, &otherSite);
		codePageCheck(k);
		aDp(e, A_ADD | W64, X11, X23, X9, S_LSL, 0);
		coldHere(k, COLD_STORE, otherSite, instr, pending, k->st);
	}
	int v = gprIn(k, X5, rt, pending);
	stUses(k, rs);
	stUses(k, rt);
	stCommit(k, pending);
	if (width == 4) aStr(e, v, X11, 0);
	else if (width == 2) aStrh(e, v, X11, 0);
	else aStrb(e, v, X11, 0);
}

// The scratchpad's way: the address in x9 and x11 (or the slow path), then back.
static void bCold(struct Compile* k, struct Cold* c) {
	struct Emitter* e = &k->e;
	patchHere(e, c->site);
	k->st = c->start;
	k->immediate = c->immediate;
	int kind = c->kind & ~COLD_RAM;
	if (c->kind & COLD_RAM) {
		// (RAM's way, or the slow path)
		uint8_t* other;
		ramOffset(k, &other);
		slowAt(k, other);
		if (kind == COLD_STORE) codePageCheck(k);
	} else {
		scratchOffset(k);
	}
	int pass = !(c->kind & COLD_RAM);
	if (kind == COLD_STORE) aDp(e, A_ADD | W64, X11, pass ? X25 : X23, X9, S_LSL, 0);
	if (kind == COLD_LOAD) loadPass(k, c->instr, c->pending, pass);
	if (kind == COLD_LWC2) lwc2Pass(k, c->instr, c->pending, pass);
	k->immediate = false;
	aB(e, c->back);
}

static void emitAlu(struct Compile* k, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31, rd = instr >> 11 & 31;
	int sa = instr >> 6 & 31, fn = instr & 63;
	uint32_t imm = (uint32_t) (int32_t) (int16_t) instr, immu = instr & 0xFFFF;
	int dst = op == 0 ? rd : rt;
	// The result goes straight to the register keeping dst, unless a load in flight still writes dst
	// first, or an overflow's exception wants dst as it was
	bool trap = op == 0x08 || (op == 0 && (fn == 0x20 || fn == 0x22));
	int out = k->cache[dst] && pending != dst && pending != DYNAMIC && !trap ? k->cache[dst] : X5;
	if (!instr) {
		stUses(k, 0); stUses(k, 0);
		stCommit(k, pending);
		return;
	}
	if (op == 0) {
		switch (fn) {
		case 0x00: case 0x02: case 0x03: {
			int t = gprOp(k, X7, rt);
			if (!sa) aMov(e, out, t);
			else if (fn == 0) aLslImm(e, out, t, sa);
			else if (fn == 2) aLsrImm(e, out, t, sa);
			else aAsrImm(e, out, t, sa);
			stUses(k, rt); stUses(k, rd);
			break;
		}
		case 0x04: case 0x06: case 0x07:
			aDp(e, fn == 4 ? A_LSLV : fn == 6 ? A_LSRV : A_ASRV, out, gprOp(k, X7, rt), gprOp(k, X6, rs), S_LSL, 0);
			stUses(k, rs); stUses(k, rt); stUses(k, rd);
			break;
		case 0x11: case 0x13: {
			int v = gprIn(k, X5, rs, pending);
			stUses(k, rs);
			stCommit(k, pending);
			aStr(e, v, X19, GPR_OFF(fn == 0x11 ? 32 : 33));
			return;
		}
		case 0x10: case 0x12:
			stUses(k, rd);
			stCommit(k, pending);
			if (!k->fast || k->balanced) {
				stFlush(k);
				cacheFlush(k);
				aStrX(e, X21, X19, OFF(cycles));
				aMovX(e, X0, X19);
				callC(e, (const void*) cpuJitWaitMuldiv);
				cacheReload(k);
				aLdrX(e, X21, X19, OFF(cycles));
				stAfterWait(k);
			}
			if (rd) {
				aLdr(e, X0, X19, GPR_OFF(fn == 0x10 ? 32 : 33));
				setGpr(k, X0, rd);
			}
			return;
		case 0x18: case 0x19: {
			int a = gprOp(k, X6, rs), b = gprOp(k, X7, rt);
			if (fn == 0x18) {
				aAsrImm(e, X8, a, 31);
				aDp(e, A_EOR, X8, a, X8, S_LSL, 0);
			} else {
				aMov(e, X8, a);
			}
			aLogicImm(e, A_ORR_IMM, X8, X8, 0x400);
			aClz(e, X8, X8);
			// 7, plus 3 below 21 leading zeros, plus 4 more below 12
			movI(e, X9, 7);
			aCmpImm(e, X8, 21);
			aCset(e, X10, C_LO);
			aDp(e, A_ADD, X9, X9, X10, S_LSL, 0);
			aDp(e, A_ADD, X9, X9, X10, S_LSL, 1);
			aCmpImm(e, X8, 12);
			aCset(e, X10, C_LO);
			aDp(e, A_ADD, X9, X9, X10, S_LSL, 2);
			aDp(e, A_ADD | W64, X9, X21, X9, S_LSL, 0);
			aStrX(e, X9, X19, OFF(cpu.muldivDone));
			if (fn == 0x18) aSmull(e, X5, a, b);
			else aUmull(e, X5, a, b);
			aStr(e, X5, X19, GPR_OFF(33));
			aLsrImmX(e, X5, X5, 32);
			aStr(e, X5, X19, GPR_OFF(32));
			stUses(k, rs); stUses(k, rt);
			stCommit(k, pending);
			return;
		}
		case 0x1A: case 0x1B:
			cacheFlush(k);
			loadGpr(e, X1, rs);
			loadGpr(e, X2, rt);
			aMovX(e, X0, X19);
			movI(e, X3, fn == 0x1A);
			callC(e, (const void*) cpuJitDivide);
			cacheReload(k);
			aDpImm(e, A_ADD_IMM | W64, X0, X21, 37);
			aStrX(e, X0, X19, OFF(cpu.muldivDone));
			stUses(k, rs); stUses(k, rt);
			stCommit(k, pending);
			return;
		case 0x2A: case 0x2B:
			aCmp(e, gprOp(k, X6, rs), gprOp(k, X7, rt));
			aCset(e, out, fn == 0x2A ? C_LT : C_LO);
			stUses(k, rs); stUses(k, rt); stUses(k, rd);
			break;
		default: {
			static const uint32_t alu[8] = { A_ADDS, A_ADD, A_SUBS, A_SUB, A_AND, A_ORR, A_EOR, A_ORR };
			if ((fn == 0x21 || fn == 0x25) && (!rs || !rt)) {
				// (a move)
				int v = gprOp(k, out, rs ? rs : rt);
				if (v != out) aMov(e, out, v);
				stUses(k, rs); stUses(k, rt); stUses(k, rd);
				break;
			}
			aDp(e, alu[fn & 7], out, gprOp(k, X6, rs), gprOp(k, X7, rt), S_LSL, 0);
			if (fn == 0x20 || fn == 0x22) slowAt(k, aBcond(e, C_VS, NULL));
			if (fn == 0x27) aMvn(e, out, out);
			stUses(k, rs); stUses(k, rt); stUses(k, rd);
			break;
		}
		}
	} else {
		switch (op) {
		case 0x08:
			movI(e, X7, imm);
			aDp(e, A_ADDS, X5, gprOp(k, X6, rs), X7, S_LSL, 0);
			slowAt(k, aBcond(e, C_VS, NULL));
			break;
		case 0x09:
			if (!rs) movI(e, out, imm);
			else aAddImm(e, out, gprOp(k, X6, rs), (int32_t) imm, X7);
			break;
		case 0x0A: case 0x0B:
			movI(e, X7, imm);
			aCmp(e, gprOp(k, X6, rs), X7);
			aCset(e, out, op == 0x0A ? C_LT : C_LO);
			break;
		case 0x0C: case 0x0D: case 0x0E: {
			int a = gprOp(k, X6, rs);
			if (!immu) {
				if (op == 0x0C) aMov(e, out, ZR);
				else aMov(e, out, a);
			} else {
				static const uint32_t imms[3] = { A_AND_IMM, A_ORR_IMM, A_EOR_IMM }, regs[3] = { A_AND, A_ORR, A_EOR };
				logicImm(e, imms[op - 0x0C], regs[op - 0x0C], out, a, immu, X7);
			}
			break;
		}
		default:
			movI(e, out, immu << 16);
			stUses(k, rt);
			goto result;
		}
		stUses(k, rs); stUses(k, rt);
	}
result:
	stCommit(k, pending);
	if (dst) setGpr(k, out, dst);
}

static void emitBranch(struct Compile* k, uint32_t pc, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31, rd = instr >> 11 & 31;
	uint32_t after = pc + 8, target = pc + 4 + ((uint32_t) (int32_t) (int16_t) instr << 2);
	uint32_t jump = ((pc + 4) & 0xF0000000) | (instr & 0x3FFFFFF) << 2;
	if (op == 0x02 || op == 0x03) {
		if (op == 0x03) stUses(k, 31);
		stCommit(k, pending);
		if (op == 0x03) setGprI(k, 31, after);
		// (a late jump's way on is the block's link; its delay slot's slow way stores it)
		if (!k->late) storeWordI(e, OFF(cpu.next), jump);
		return;
	}
	if (op == 0x00) {
		gprCopy(k, X5, rs, pending);
		stUses(k, rs);
		stUses(k, rd);
		stCommit(k, pending);
		if ((instr & 63) == 0x09 && rd) setGprI(k, rd, after);
		aStr(e, X5, X19, OFF(cpu.next));
		return;
	}
	bool link = op == 0x01 && (rt & 0x1E) == 0x10;
	if (k->late) {
		stUses(k, rs);
		if (op == 0x04 || op == 0x05) stUses(k, rt);
		stCommit(k, pending);
		return;
	}
	// (a link's write to r31 comes before the compare, which wants rs as it was)
	int a = link ? X6 : gprIn(k, X6, rs, pending), b = X7;
	if (link) gprCopy(k, X6, rs, pending);
	if (op == 0x04 || op == 0x05) b = gprIn(k, X7, rt, pending);
	stUses(k, rs);
	if (op == 0x04 || op == 0x05) stUses(k, rt);
	if (link) stUses(k, 31);
	stCommit(k, pending);
	if (link) setGprI(k, 31, after);
	int cc;
	if (op == 0x04 || op == 0x05) {
		aCmp(e, a, b);
		cc = op == 0x04 ? C_EQ : C_NE;
	} else {
		aCmp(e, a, ZR);
		cc = op == 0x06 ? C_LE : op == 0x07 ? C_GT : (rt & 1) ? C_PL : C_MI;
	}
	if (k->flag) {
		aCset(e, X12, cc);
		return;
	}
	movI(e, X0, after);
	movI(e, X1, target);
	aCsel(e, X0, X1, X0, cc);
	aStr(e, X0, X19, OFF(cpu.next));
}

// V0-V2 (the GTE's data registers 0-5) without a call: xy as a word, z as a sign-extended half
// A move to or from data register reg with a load or store through x1, if it's one (GTE_DataPlace).
static bool gteWriteData(struct Emitter* e, int value, int reg) {
	int how;
	void* place = GTE_DataPlace(reg, true, &how);
	if (!place) return false;
	aMovImm64(e, X1, (uint64_t) (uintptr_t) place);
	if (how == GTE_MOVE_S16 || how == GTE_MOVE_U16) aStrh(e, value, X1, 0);
	else aStr(e, value, X1, 0);
	if (how == GTE_MOVE_32_TWICE) aStr(e, value, X1, 4);
	return true;
}

static bool gteWriteControl(struct Emitter* e, int value, int reg) {
	void* second;
	uint32_t* place = GTE_ControlPlace(reg, &second);
	if (!place) return false;
	aMovImm64(e, X1, (uint64_t) (uintptr_t) place);
	aStr(e, value, X1, 0);
	aMovImm64(e, X1, (uint64_t) (uintptr_t) second);
	aStr(e, value, X1, 0);
	return true;
}

static bool gteReadData(struct Emitter* e, int dst, int reg) {
	int how;
	void* place = GTE_DataPlace(reg, false, &how);
	if (!place) return false;
	aMovImm64(e, X1, (uint64_t) (uintptr_t) place);
	if (how == GTE_MOVE_S16) aLdst(e, L_LDRSH, dst, X1, ZR, L_UXTW);
	else if (how == GTE_MOVE_U16) aLdst(e, L_LDRH, dst, X1, ZR, L_UXTW);
	else aLdr(e, dst, X1, 0);
	return true;
}

static void waitGte(struct Emitter* e) {
	aLdrX(e, X0, X19, OFF(cpu.gteDone));
	aCmpX(e, X21, X0);
	aCselX(e, X21, X0, X21, C_LT);
}

// The GTE usable (see jit/x64/backend.c).
static void cop2Usable(struct Compile* k) {
	if (k->cop2) return;
	aLdr(&k->e, X0, X19, OFF(cpu.sr));
	slowAt(k, aTbz(&k->e, X0, 30, NULL));
	k->cop2 = k->cop2Once;
}

// LWC2/SWC2 (see jit/x64/backend.c). Calls keep x19-x28 only, so SWC2 keeps its address on the stack across
// the GTE call.
static void emitGteMemory(struct Compile* k, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31;
	cop2Usable(k);
	address(k, instr, 4, pending);
	uint8_t* otherSite;
	bool scratch = blockHint(k, instr);
	if (scratch) scratchFirst(k, &otherSite);
	else ramOffset(k, &otherSite);
	if (op == 0x3A) {
		if (!scratch) codePageCheck(k);
		aDp(e, A_ADD | W64, X11, scratch ? X25 : X23, X9, S_LSL, 0);
		coldHere(k, COLD_STORE | (scratch ? COLD_RAM : 0), otherSite, instr, pending, k->st);
		stUses(k, rs);
		stCommit(k, pending);
		waitGte(e);
		if (gteReadData(e, X0, rt)) {
			aStr(e, X0, X11, 0);
			return;
		}
		cacheFlush(k);
		aPush(e, X11, X30, 16);
		movI(e, X0, rt);
		callC(e, (const void*) GTE_ReadDR);
		aPop(e, X11, X30, 16);
		cacheReload(k);
		aStr(e, X0, X11, 0);
		return;
	}
	struct State start = k->st;
	lwc2Pass(k, instr, pending, scratch);
	coldHere(k, COLD_LWC2 | (scratch ? COLD_RAM : 0), otherSite, instr, pending, start);
	waitGte(e);
	if (gteWriteData(e, X5, rt))
		return;
	cacheFlush(k);
	movI(e, X0, rt);
	aMov(e, X1, X5);
	callC(e, (const void*) GTE_WriteDR);
	cacheReload(k);
}

static void emitGte(struct Compile* k, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int rs = instr >> 21 & 31, rt = instr >> 16 & 31, rd = instr >> 11 & 31;
	cop2Usable(k);
	if (instr & 0x02000000) {
		stCommit(k, pending);
		aLdrX(e, X0, X19, OFF(cpu.gteDone));
		aCmpX(e, X21, X0);
		aCselX(e, X21, X0, X21, C_LT);
		cacheFlush(k);
		movI(e, X0, instr);
		callC(e, (const void*) GTE_CommandFunction(instr));
		cacheReload(k);
		aSxtw(e, X0, X0);
		aDp(e, A_ADD | W64, X0, X0, X21, S_LSL, 0);
		aStrX(e, X0, X19, OFF(cpu.gteDone));
		return;
	}
	if (rs == 0 || rs == 2) {
		stCommit(k, cancelSame(k, pending, rt));
		aLdrX(e, X0, X19, OFF(cpu.gteDone));
		aDp(e, A_SUBS | W64, X0, X0, X21, S_LSL, 0);
		aCselX(e, X0, X0, ZR, C_GT);
		aStrb(e, X0, X19, OFF(cpu.ldAbsorb));
		aDp(e, A_ADD | W64, X21, X21, X0, S_LSL, 0);
		if (rs != 0 || !gteReadData(e, X0, rd)) {
			cacheFlush(k);
			movI(e, X0, rd);
			callC(e, (const void*) (rs == 0 ? GTE_ReadDR : GTE_ReadCR));
			cacheReload(k);
		}
		aStr(e, X0, X19, OFF(cpu.ldValue));
		storeWordI(e, OFF(cpu.ldReg), rt);
		return;
	}
	gprCopy(k, X5, rt, pending);
	stCommit(k, pending);
	aLdrX(e, X0, X19, OFF(cpu.gteDone));
	aCmpX(e, X21, X0);
	aCselX(e, X21, X0, X21, C_LT);
	if (rs == 4 ? gteWriteData(e, X5, rd) : gteWriteControl(e, X5, rd))
		return;
	cacheFlush(k);
	movI(e, X0, rd);
	aMov(e, X1, X5);
	callC(e, (const void*) (rs == 4 ? GTE_WriteDR : GTE_WriteCR));
	cacheReload(k);
}

// The way in, the way out and the dispatcher, as jit/x64/backend.c has them.
void backendStubs(struct Psx* p, struct Jit* j) {
	struct Emitter e = { j->arena, j->arena, j->arena + ARENA_SIZE };
	j->enter = (void (*)(struct Psx*, int64_t, uint8_t*)) (void*) e.p;
	aPush(&e, X29, X30, 96);
	aStp(&e, X19, X20, 16);
	aStp(&e, X21, X22, 32);
	aStp(&e, X23, X24, 48);
	aStp(&e, X25, X26, 64);
	aStp(&e, X27, X28, 80);
	aMovX(&e, X19, X0);
	aMovX(&e, X20, X1);
	aLdrX(&e, X21, X19, OFF(cycles));
	// (RAM, or the fast map whose start is RAM)
	if (j->fast) aMovImm64(&e, X23, (uint64_t) (uintptr_t) j->fast);
	else aAddImmX(&e, X23, X19, OFF(ram));
	aMovImm64(&e, X24, (uint64_t) (uintptr_t) j->pages);
	aAddImmX(&e, X25, X19, OFF(scratch));
	aAddImmX(&e, X26, X19, OFF(cpu.absorb));
	loadLimit(&e);
	aBr(&e, X2);
	j->leave = e.p;
	aStrX(&e, X21, X19, OFF(cycles));
	aLdp(&e, X19, X20, 16);
	aLdp(&e, X21, X22, 32);
	aLdp(&e, X23, X24, 48);
	aLdp(&e, X25, X26, 64);
	aLdp(&e, X27, X28, 80);
	aPop(&e, X29, X30, 96);
	aRet(&e);
	j->dispatch = e.p;
	aLdr(&e, X0, X19, OFF(cpu.pc));
	j->dispatchPc = e.p;
	aCmpX(&e, X21, X22);
	aBcond(&e, C_GE, j->leave);
	// (a block is entered neither between a branch and its delay slot nor while the caches are isolated, for
	// which the blocks' stores don't look: cpuRun and jitRun see to it, and so does this)
	aLdrb(&e, X5, X19, OFF(cpu.branched));
	aCbnz(&e, X5, j->leave);
	aLdr(&e, X5, X19, OFF(cpu.sr));
	aTbnz(&e, X5, 16, j->leave);
	// (the block table follows the page table)
	aUbfx(&e, X1, X0, 2, __builtin_ctz(TABLE_SIZE));
	aAddImm(&e, X1, X1, PAGES, X3);
	aLdst(&e, L_LDRX, X2, X24, X1, L_UXTW | SCALED);
	aCbzX(&e, X2, j->leave);
	aLdr(&e, X3, X2, (unsigned) offsetof(struct Block, pc));
	aCmp(&e, X0, X3);
	aBcond(&e, C_NE, j->leave);
	// (A Fast or Balanced block has one version, and doesn't follow the cache)
	aLdrb(&e, X5, X2, (unsigned) offsetof(struct Block, fast));
	uint8_t* fast = aCbnz(&e, X5, NULL);
	aLdr(&e, X4, X19, OFF(cpu.icacheChanges));
	aLdr(&e, X5, X2, (unsigned) offsetof(struct Block, checked));
	aCmp(&e, X4, X5);
	uint8_t* go = aBcond(&e, C_EQ, NULL);
	// The cache changed since: the block's first line decides
	aLsrImm(&e, X6, X0, 4);
	aLogicImm(&e, A_AND_IMM, X6, X6, 255);
	aAddImmX(&e, X11, X19, OFF(cpu.icacheGen));
	aLdst(&e, L_LDR, X12, X11, X6, L_UXTW | SCALED);
	aLdr(&e, X13, X2, (unsigned) offsetof(struct Block, gen));
	aCmp(&e, X12, X13);
	uint8_t* miss = aBcond(&e, C_NE, NULL);
	aStr(&e, X4, X2, (unsigned) offsetof(struct Block, checked));
	patchHere(&e, go);
	uint8_t* clean = aB(&e, NULL);
	// Not as compiled: jitEnterMiss fills it or finishes the instruction
	patchHere(&e, miss);
	aStrX(&e, X21, X19, OFF(cycles));
	aMov(&e, X1, X0);
	aMovX(&e, X0, X19);
	callC(&e, (const void*) jitEnterMiss);
	aLdrX(&e, X21, X19, OFF(cycles));
	loadLimit(&e);
	aBr(&e, X0);
	patchHere(&e, clean);
	// Clean: no load in flight and every absorb entry 0
	aLdr(&e, X0, X19, OFF(cpu.ldReg));
	aCmpImm(&e, X0, NO_LOAD);
	uint8_t* generic = aBcond(&e, C_NE, NULL);
	aLdrX(&e, X0, X26, 0);
	aLdrX(&e, X1, X26, 8);
	aDp(&e, A_ORR | W64, X0, X0, X1, S_LSL, 0);
	aLdrX(&e, X1, X26, 16);
	aDp(&e, A_ORR | W64, X0, X0, X1, S_LSL, 0);
	aLdrX(&e, X1, X26, 24);
	aDp(&e, A_ORR | W64, X0, X0, X1, S_LSL, 0);
	uint8_t* generic2 = aCbnzX(&e, X0, NULL);
	aLdrX(&e, X3, X2, (unsigned) offsetof(struct Block, body[CLEAN]));
	aBr(&e, X3);
	patchHere(&e, generic);
	patchHere(&e, generic2);
	patchHere(&e, fast);
	aLdrX(&e, X3, X2, (unsigned) offsetof(struct Block, body[GENERIC]));
	aBr(&e, X3);
	// A Fast block found here needs neither cpu.pc nor cpu.next; anything else gets them first
	j->dispatchJr = e.p;
	aCmpX(&e, X21, X22);
	uint8_t* jrLate = aBcond(&e, C_GE, NULL);
	aUbfx(&e, X1, X0, 2, __builtin_ctz(TABLE_SIZE));
	aAddImm(&e, X1, X1, PAGES, X3);
	aLdst(&e, L_LDRX, X2, X24, X1, L_UXTW | SCALED);
	uint8_t* jrNone = aCbzX(&e, X2, NULL);
	aLdr(&e, X3, X2, (unsigned) offsetof(struct Block, pc));
	aCmp(&e, X0, X3);
	uint8_t* jrOther = aBcond(&e, C_NE, NULL);
	aLdrb(&e, X5, X2, (unsigned) offsetof(struct Block, fast));
	uint8_t* jrSlow = aCbz(&e, X5, NULL);
	aLdrX(&e, X3, X2, (unsigned) offsetof(struct Block, body[GENERIC]));
	aBr(&e, X3);
	patchHere(&e, jrLate);
	patchHere(&e, jrNone);
	patchHere(&e, jrOther);
	patchHere(&e, jrSlow);
	aStr(&e, X0, X19, OFF(cpu.pc));
	aDpImm(&e, A_ADD_IMM, X1, X0, 4);
	aStr(&e, X1, X19, OFF(cpu.next));
	aStrb(&e, ZR, X19, OFF(cpu.branched));
	aB(&e, j->dispatchPc);
	j->used = (size_t) (e.p - j->arena + 15) & ~(size_t) 15;
	j->chunkEnd = 0;
}

#include "../../jit-compile.h"
