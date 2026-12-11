/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
// The ARMv7 (A32) backend of jit.c, the x86-64 one's port.
//
// Registers: r4 = p, r5 = the cycles since memory's count (p->cycles), r6 = the limit (the next event
// or the frame's limit, whichever is first) less memory's count, r7 = p's far fields (from cycles on),
// r8 = RAM, r9 = the page table (the block table after it), r10 = codePage, r11 the primitives' own.
// r0-r3, r12 and lr are scratch. The frame's limit is at [sp], and [sp, #8] keeps a word across a call.

#include "../../jit-internal.h"
#include "a32/emit.h"

enum { RP = R4, RC = R5, RL = R6, RH = R7, RM = R8, RT = R9, RK = R10, RX = R11 };

#define OFF(f) ((int32_t) offsetof(struct Psx, f))
#define HI_BASE OFF(cycles)
#define GPR(i) (OFF(cpu.r) + 4 * (i))

_Static_assert(offsetof(struct Psx, nextEvent) - offsetof(struct Psx, cycles) < 256, "nextEvent within LDRD's reach of r7");
_Static_assert(offsetof(struct Psx, dmaSteal) - offsetof(struct Psx, cycles) < 4096, "dmaSteal within reach of r7");
_Static_assert(offsetof(struct Psx, cycles) - offsetof(struct Psx, cpu.icacheGen) < 4096, "icacheGen within reach of r7");
_Static_assert(offsetof(struct Psx, cpu.absorb) % 4 == 0, "absorb read by LDM");

struct Compile {
	struct Emitter e;
	struct Jit* j;
	struct State st;
	bool fast;  // the Fast or Balanced mode: no ReadAbsorb or instruction cache timing
	bool balanced;  // the Balanced mode: the multiplier's waits as well
	bool immediate;  // the Fast mode: this load writes its register at once (the next instruction doesn't read it)
	bool late, flag;  // (unused here: the AArch64 backend decides such a block's branch at its end)
	uint32_t known, value[32];  // (unused here: jit.c's stKnown, for the AArch64 backend)
	// The GTE known usable here (cop2Usable), and whether this version may know it (not the careful
	// one, which is entered at any instruction)
	bool cop2, cop2Once;
	// The guest registers as the block is about to run with them, and those written since (blockHint)
	const uint32_t* hint;
	uint32_t written;
	uint8_t* coldP;  // (unused here: the AArch64 backend's cold code)
	uint8_t* coldEnd;
	uint8_t* hotEnd;
	bool codePages;  // stores check RAM's code pages (the Fast and Balanced modes' blocks, and the BIOS ROM's)
	uint8_t* stubSites[BLOCK_MAX + 1];  // the check before instruction i that leaves near the limit
	uint8_t* slows[BLOCK_MAX * 2];
	int slowCount;
	uint8_t* faults[2];  // (the fast map is AArch64's: none)
	int faultCount;
	struct Cold cold;
	// Each new line's check, for its way out: where, what follows it, and the state there
	struct { uint8_t* site; uint8_t* cont; int i, k; struct State st; } lines[BLOCK_MAX / 4 + 2];
	int lineCount;
};

static void movI(struct Emitter* e, int reg, uint32_t v) {
	aMovI(e, reg, v);
}

// A word or byte of p, from r4 or (the far fields) r7.
static void memP(struct Emitter* e, int c, bool load, bool byte, int rt, int32_t off) {
	if (off >= 0 && off < 4096) {
		aMem(e, c, load, byte, rt, RP, off);
	} else {
		int32_t d = off - HI_BASE;
		if (d <= -4096 || d >= 4096) abort();
		aMem(e, c, load, byte, rt, RH, d);
	}
}

static void ldrP(struct Emitter* e, int rt, int32_t off) {
	memP(e, C_AL, true, false, rt, off);
}

static void strP(struct Emitter* e, int rt, int32_t off) {
	memP(e, C_AL, false, false, rt, off);
}

static void ldrbP(struct Emitter* e, int rt, int32_t off) {
	memP(e, C_AL, true, true, rt, off);
}

static void strbP(struct Emitter* e, int rt, int32_t off) {
	memP(e, C_AL, false, true, rt, off);
}

// A constant to a word or byte of p (r11 holds it).
static void strIP(struct Emitter* e, int32_t off, uint32_t v) {
	movI(e, RX, v);
	strP(e, RX, off);
}

static void strbIP(struct Emitter* e, int32_t off, uint32_t v) {
	movI(e, RX, v & 0xFF);
	strbP(e, RX, off);
}

// LDR and LDRB at base plus a register shifted right (the code pages' bytes).
static void memRS(struct Emitter* e, bool byte, int rt, int rn, int rm, int type, int amount) {
	emit32(e, cond(C_AL) | 0x07900000 | (uint32_t) byte << 22 | field(rn, 4) << 16 | field(rt, 4) << 12 | field(amount, 5) << 7 |
	              field(type, 2) << 5 | field(rm, 4));
}

static void callC(struct Emitter* e, const void* f) {
	movI(e, R12, (uint32_t) (uintptr_t) f);
	aBlx(e, R12);
}

// Memory's count gets r5's cycles (r0 and r1 are scratch).
static void flushCycles(struct Emitter* e) {
	aLdr(e, R0, RH, 0);
	aLdr(e, R1, RH, 4);
	aDpR(e, C_AL, D_ADD, true, R0, R0, RC, S_LSL, 0);
	aDpR(e, C_AL, D_ADC, false, R1, R1, RC, S_ASR, 31);
	aStr(e, R0, RH, 0);
	aStr(e, R1, RH, 4);
}

// After a call into C: r5 = 0 and r6 = the limit, the next event or the frame's limit when that comes
// first, less memory's count (r0 kept; r1-r3, r12 and lr are scratch).
static void reloadCycles(struct Emitter* e) {
	movI(e, RC, 0);
	aLdr(e, R1, RH, OFF(nextEvent) - HI_BASE);
	aLdr(e, R2, RH, OFF(nextEvent) - HI_BASE + 4);
	aLdr(e, R3, SP, 0);
	aLdr(e, LR, SP, 4);
	aDpR(e, C_AL, D_SUB, true, R12, R1, R3, S_LSL, 0);
	aDpR(e, C_AL, D_SBC, true, R12, R2, LR, S_LSL, 0);
	aDpR(e, C_GE, D_MOV, false, R1, 0, R3, S_LSL, 0);
	aLdr(e, R2, RH, 0);
	aDpR(e, C_AL, D_SUB, false, RL, R1, R2, S_LSL, 0);
}

// r0 = the 64-bit field at off less memory's count, as 32 bits (far behind: -2^30); r1, r11 and lr
// are scratch.
static void sinceCount(struct Emitter* e, int32_t off) {
	aAddI(e, LR, RP, off, LR);
	aMemH(e, false, H_SBYTE, R0, LR, 0);  // LDRD r0, r1
	aLdr(e, RX, RH, 0);
	aLdr(e, LR, RH, 4);
	aDpR(e, C_AL, D_SUB, true, R0, R0, RX, S_LSL, 0);
	aDpR(e, C_AL, D_SBC, false, R1, R1, LR, S_LSL, 0);
	aDpR(e, C_AL, D_CMP, true, 0, R1, R0, S_ASR, 31);
	aDpI(e, C_NE, D_MOV, false, R0, 0, 0xC0000000);
}

// The 64-bit field at off = memory's count + r5 + add (a register, or the constant n with add -1);
// lo and lo + 1 are scratch.
static void storeCount(struct Emitter* e, int32_t off, int lo, int add, int n) {
	aLdr(e, lo, RH, 0);
	aLdr(e, lo + 1, RH, 4);
	aDpR(e, C_AL, D_ADD, true, lo, lo, RC, S_LSL, 0);
	aDpR(e, C_AL, D_ADC, false, lo + 1, lo + 1, RC, S_ASR, 31);
	if (add >= 0) {
		aDpR(e, C_AL, D_ADD, true, lo, lo, add, S_LSL, 0);
		aDpR(e, C_AL, D_ADC, false, lo + 1, lo + 1, add, S_ASR, 31);
	} else {
		aDpI(e, C_AL, D_ADD, true, lo, lo, (uint32_t) n);
		aDpI(e, C_AL, D_ADC, false, lo + 1, lo + 1, 0);
	}
	aAddI(e, LR, RP, off, LR);
	aMemH(e, false, H_SHALF, lo, LR, 0);  // STRD
}

static void loadGpr(struct Emitter* e, int host, int reg) {
	if (reg) {
		ldrP(e, host, GPR(reg));
	} else {
		movI(e, host, 0);
	}
}

// (Guest registers stay in memory here.)
static void bCacheBegin(struct Compile* k, const struct Block* b) {
	(void) k;
	(void) b;
}

static void bSlowBegin(struct Compile* k, const struct Block* b, int i) {
	(void) k;
	(void) b;
	(void) i;
}

// The primitives jit.c's state uses (r0, r11 and lr are theirs).

static void bAddCycles(struct Compile* k, int n) {
	aAddI(&k->e, RC, RC, n, RX);
}

static void bStoreAbsorb(struct Compile* k, int reg, int v) {
	strbIP(&k->e, OFF(cpu.absorb) + reg, (uint32_t) v);
}

// The fetch's cycle unless r0's absorb entry still hides some (then one less is hidden).
static void absorbStepR0(struct Emitter* e) {
	aAddI(e, LR, RP, OFF(cpu.absorb), LR);
	aMemR(e, true, true, RX, LR, R0, 0);
	aDpI(e, C_AL, D_CMP, true, 0, RX, 0);
	aDpI(e, C_EQ, D_ADD, false, RC, RC, 1);
	aDpI(e, C_NE, D_SUB, false, RX, RX, 1);
	aMemR(e, false, true, RX, LR, R0, 0);
}

static void bAbsorbStepAt(struct Compile* k, int reg) {
	movI(&k->e, R0, (uint32_t) reg);
	absorbStepR0(&k->e);
}

// r0 = memory's absorbWhich with or ORed in
static void awIndirect(struct Emitter* e, int or) {
	ldrbP(e, R0, OFF(cpu.absorbWhich));
	if (or) aDpI(e, C_AL, D_ORR, false, R0, R0, (uint32_t) or);
}

static void bAbsorbStepIndirect(struct Compile* k, int or) {
	awIndirect(&k->e, or);
	absorbStepR0(&k->e);
}

static void bZeroAbsorbIndirect(struct Compile* k, int or) {
	struct Emitter* e = &k->e;
	awIndirect(e, or);
	aAddI(e, LR, RP, OFF(cpu.absorb), LR);
	movI(e, RX, 0);
	aMemR(e, false, true, RX, LR, R0, 0);
}

static void bStoreAw(struct Compile* k, int v) {
	strbIP(&k->e, OFF(cpu.absorbWhich), (uint32_t) v);
}

static void bOrAw(struct Compile* k, int or) {
	ldrbP(&k->e, RX, OFF(cpu.absorbWhich));
	aDpI(&k->e, C_AL, D_ORR, false, RX, RX, (uint32_t) or);
	strbP(&k->e, RX, OFF(cpu.absorbWhich));
}

static void bStoreFudge(struct Compile* k, int v) {
	strbIP(&k->e, OFF(cpu.readFudge), (uint32_t) v);
}

// The memory part of commitLoad for a known register.
static void bCommitLoad(struct Compile* k, int reg) {
	struct Emitter* e = &k->e;
	ldrP(e, R0, OFF(cpu.ldValue));
	strP(e, R0, GPR(reg));
	ldrbP(e, R0, OFF(cpu.ldAbsorb));
	strbP(e, R0, OFF(cpu.absorb) + reg);
	strIP(e, OFF(cpu.ldReg), NO_LOAD);
	if (!reg) strIP(e, GPR(0), 0);
}

// The Fast mode's commits: the value only.
static void bCommitLoadFast(struct Compile* k, int reg) {
	struct Emitter* e = &k->e;
	if (reg) {
		ldrP(e, R0, OFF(cpu.ldValue));
		strP(e, R0, GPR(reg));
	}
	strIP(e, OFF(cpu.ldReg), NO_LOAD);
}

static void bCommitDynamicFast(struct Compile* k);

static void bCommitEntryFast(struct Compile* k) {
	bCommitDynamicFast(k);
}

static void bCommitDynamicFast(struct Compile* k) {
	struct Emitter* e = &k->e;
	ldrP(e, R0, OFF(cpu.ldReg));
	aDpI(e, C_AL, D_CMP, true, 0, R0, NO_LOAD);
	uint8_t* none = aB(e, C_EQ, NULL);
	ldrP(e, LR, OFF(cpu.ldValue));
	aAddI(e, RX, RP, GPR(0), RX);
	aMemR(e, false, false, LR, RX, R0, 2);
	strIP(e, OFF(cpu.ldReg), NO_LOAD);
	strIP(e, GPR(0), 0);
	patchHere(e, none);
}

// commitLoad as the interpreter does it, for whatever load is in flight.
static void bCommitDynamic(struct Compile* k) {
	struct Emitter* e = &k->e;
	ldrP(e, R0, OFF(cpu.ldReg));
	ldrP(e, LR, OFF(cpu.ldValue));
	aAddI(e, RX, RP, GPR(0), RX);
	aMemR(e, false, false, LR, RX, R0, 2);
	ldrbP(e, LR, OFF(cpu.ldAbsorb));
	aAddI(e, RX, RP, OFF(cpu.absorb), RX);
	aMemR(e, false, true, LR, RX, R0, 0);
	strbP(e, R0, OFF(cpu.readFudge));
	aDpI(e, C_AL, D_AND, false, R0, R0, 0x1F);
	ldrbP(e, LR, OFF(cpu.absorbWhich));
	aDpR(e, C_AL, D_ORR, false, LR, LR, R0, S_LSL, 0);
	strbP(e, LR, OFF(cpu.absorbWhich));
	strIP(e, OFF(cpu.ldReg), NO_LOAD);
	strIP(e, GPR(0), 0);
}

static void bSurchargeIndirect(struct Compile* k) {
	struct Emitter* e = &k->e;
	ldrbP(e, R0, OFF(cpu.readFudge));
	aDpR(e, C_AL, D_MOV, false, R0, 0, R0, S_LSR, 4);
	aDpI(e, C_AL, D_AND, false, R0, R0, 2);
	aDpR(e, C_AL, D_ADD, false, RC, RC, R0, S_LSL, 0);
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
	aB(&k->e, C_AL, target);
}

static void slowJump(struct Compile* k, int c) {
	k->slows[k->slowCount++] = aB(&k->e, c, NULL);
}

static void bPatchSlows(struct Compile* k) {
	for (int i = 0; i < k->slowCount; i++) patchHere(&k->e, k->slows[i]);
}

// The cycle count (or when the GTE is done, if that's later, with gte) plus bound, compared with the
// limit (r0, r1, r11 and lr are scratch).
static void compareBound(struct Emitter* e, int bound, bool gte, int reads) {
	if (gte) {
		sinceCount(e, OFF(cpu.gteDone));
		aDpR(e, C_AL, D_CMP, true, 0, R0, RC, S_LSL, 0);
		aDpR(e, C_LT, D_MOV, false, R0, 0, RC, S_LSL, 0);
		aAddI(e, R0, R0, bound, LR);
	} else {
		aAddI(e, R0, RC, bound, LR);
	}
	if (reads) {
		ldrP(e, R1, OFF(dmaSteal));
		movI(e, LR, (uint32_t) reads);
		aMla(e, false, R0, R1, LR, R0);
	}
	aDpR(e, C_AL, D_CMP, true, 0, R0, RL, S_LSL, 0);
}

// On the way in: the block's careful version takes over when its instructions up to the next through
// the interpreter could reach the limit.
static void bDecline(struct Compile* k, int bound, bool gte, int reads, uint8_t* careful) {
	compareBound(&k->e, bound, gte, reads);
	aB(&k->e, C_GE, careful);
}

// Before instruction next: the block leaves when the ones up to the next through the interpreter
// could reach the limit.
static void bCheck(struct Compile* k, int bound, bool gte, int reads, int next) {
	compareBound(&k->e, bound, gte, reads);
	k->stubSites[next] = aB(&k->e, C_GE, NULL);
}

// Before instruction i, the first of the block's line k: on while the line's generation is the one
// it was last found as compiled at.
static void bLineCheck(struct Compile* k, struct Block* b, int line, int i) {
	struct Emitter* e = &k->e;
	uint32_t pc = b->pc + 4 * i;
	ldrP(e, R0, OFF(cpu.icacheGen[(pc >> 4) & 255]));
	movI(e, R1, (uint32_t) (uintptr_t) &b->gen[line]);
	aLdr(e, R1, R1, 0);
	aDpR(e, C_AL, D_CMP, true, 0, R0, R1, S_LSL, 0);
	k->lines[k->lineCount].site = aB(e, C_NE, NULL);
	k->lines[k->lineCount].cont = e->p;
	k->lines[k->lineCount].i = i;
	k->lines[k->lineCount].k = line;
	k->lines[k->lineCount].st = k->st;
	k->lineCount++;
}

// The instruction through cpuJitExecute (memory holds the state); the block leaves if it has to.
static void bHelper(struct Compile* k, const void* f, uint32_t pc, uint32_t instr, bool delay) {
	struct Emitter* e = &k->e;
	flushCycles(e);
	aMov(e, R0, RP);
	movI(e, R1, pc);
	movI(e, R2, instr);
	movI(e, R3, delay);
	callC(e, f);
	movI(e, RC, 0);
	aDpI(e, C_AL, D_CMP, true, 0, R0, 0);
	aB(e, C_NE, k->j->leave);
	reloadCycles(e);
}

// r2 = a block (memory holds the state): into its clean version when nothing hides any load time and
// no load is in flight, otherwise its generic one.
static void enterVersion(struct Emitter* e, int version) {
	if (version == DYNAMIC) {
		ldrP(e, R0, OFF(cpu.ldReg));
		aDpI(e, C_AL, D_CMP, true, 0, R0, NO_LOAD);
		uint8_t* generic = aB(e, C_NE, NULL);
		aAddI(e, LR, RP, OFF(cpu.absorb), LR);
		aLdmStm(e, true, LR, 1u << R0 | 1u << R1 | 1u << R3 | 1u << R12);
		aDpR(e, C_AL, D_ORR, false, R0, R0, R1, S_LSL, 0);
		aDpR(e, C_AL, D_ORR, false, R0, R0, R3, S_LSL, 0);
		aDpR(e, C_AL, D_ORR, false, R0, R0, R12, S_LSL, 0);
		aDpI(e, C_AL, D_ADD, false, LR, LR, 16);
		aLdmStm(e, true, LR, 1u << R1 | 1u << R3 | 1u << R12 | 1u << LR);
		aDpR(e, C_AL, D_ORR, false, R0, R0, R1, S_LSL, 0);
		aDpR(e, C_AL, D_ORR, false, R0, R0, R3, S_LSL, 0);
		aDpR(e, C_AL, D_ORR, false, R0, R0, R12, S_LSL, 0);
		aDpR(e, C_AL, D_ORR, true, R0, R0, LR, S_LSL, 0);
		aMem(e, C_EQ, true, false, PC, R2, (int32_t) offsetof(struct Block, body[CLEAN]));
		patchHere(e, generic);
		version = GENERIC;
	}
	aLdr(e, PC, R2, (int32_t) offsetof(struct Block, body[version]));
}

// On to the block at pc through the block's link s, while the limit allows and the linked block's
// first line is as it last found it; jitLink otherwise. The state is memory's and next's version.
static void linkTo(struct Compile* k, struct Block* b, int s, uint32_t pc, int version) {
	struct Emitter* e = &k->e;
	aDpR(e, C_AL, D_CMP, true, 0, RC, RL, S_LSL, 0);
	aB(e, C_GE, k->j->leave);
	movI(e, R2, (uint32_t) (uintptr_t) &b->link[s]);
	aLdr(e, R2, R2, 0);
	aDpI(e, C_AL, D_CMP, true, 0, R2, 0);
	uint8_t* none = aB(e, C_EQ, NULL);
	ldrP(e, R3, OFF(cpu.icacheChanges));
	aLdr(e, R0, R2, (int32_t) offsetof(struct Block, checked));
	aDpR(e, C_AL, D_CMP, true, 0, R3, R0, S_LSL, 0);
	uint8_t* changed = aB(e, C_NE, NULL);
	uint8_t* go = e->p;
	enterVersion(e, version);
	patchHere(e, changed);
	ldrP(e, R1, OFF(cpu.icacheGen[(pc >> 4) & 255]));
	aLdr(e, R0, R2, (int32_t) offsetof(struct Block, gen));
	aDpR(e, C_AL, D_CMP, true, 0, R1, R0, S_LSL, 0);
	uint8_t* miss = aB(e, C_NE, NULL);
	aStr(e, R3, R2, (int32_t) offsetof(struct Block, checked));
	aB(e, C_AL, go);
	patchHere(e, none);
	patchHere(e, miss);
	flushCycles(e);
	aMov(e, R0, RP);
	movI(e, R1, (uint32_t) (uintptr_t) &b->link[s]);
	movI(e, R2, pc);
	callC(e, (const void*) jitLink);
	reloadCycles(e);
	aBx(e, R0);
}

// The end of the block: on to the next instruction, or where the branch sent the delay slot, in
// version when that's known.
// The Fast mode's way on to pc: a jump straight to the linked block once there is one (on to the
// next instruction until then), and memory gets pc, next and branched only on the way through the
// link's cell or out.
static void linkFast(struct Compile* k, struct Block* b, int s, uint32_t pc) {
	struct Emitter* e = &k->e;
	aDpR(e, C_AL, D_CMP, true, 0, RC, RL, S_LSL, 0);
	uint8_t* store = aB(e, C_GE, NULL);
	b->exitSite[s] = aB(e, C_AL, e->p + 4);
	patchHere(e, store);
	strIP(e, OFF(cpu.pc), pc);
	strIP(e, OFF(cpu.next), pc + 4);
	strbIP(e, OFF(cpu.branched), 0);
	linkTo(k, b, s, pc, GENERIC);
}

static void bEnd(struct Compile* k, struct Block* b, int version) {
	struct Emitter* e = &k->e;
	if (!b->delay && k->fast) {
		linkFast(k, b, 0, b->pc + 4 * b->count);
		return;
	}
	if (!b->delay) {
		uint32_t end = b->pc + 4 * b->count;
		strIP(e, OFF(cpu.pc), end);
		strIP(e, OFF(cpu.next), end + 4);
		strbIP(e, OFF(cpu.branched), 0);
		linkTo(k, b, 0, end, version);
		return;
	}
	uint32_t pc = b->pc + 4 * (b->count - 2), instr = b->words[b->count - 2];
	int op = instr >> 26;
	if (k->fast && op != 0x00) {
		uint32_t after = pc + 8, target = pc + 4 + ((uint32_t) (int32_t) (int16_t) instr << 2);
		if (op == 0x02 || op == 0x03) {
			linkFast(k, b, 0, ((pc + 4) & 0xF0000000) | (instr & 0x3FFFFFF) << 2);
		} else if (target == after) {
			linkFast(k, b, 0, target);
		} else {
			ldrP(e, R0, OFF(cpu.next));
			movI(e, R1, target);
			aDpR(e, C_AL, D_CMP, true, 0, R0, R1, S_LSL, 0);
			uint8_t* other = aB(e, C_NE, NULL);
			linkFast(k, b, 0, target);
			patchHere(e, other);
			linkFast(k, b, 1, after);
		}
		return;
	}
	ldrP(e, R0, OFF(cpu.next));
	strP(e, R0, OFF(cpu.pc));
	aDpI(e, C_AL, D_ADD, false, R1, R0, 4);
	strP(e, R1, OFF(cpu.next));
	strbIP(e, OFF(cpu.branched), 0);
	if (op == 0x00) {
		aB(e, C_AL, k->j->dispatch);
		return;
	}
	uint32_t after = pc + 8, target = pc + 4 + ((uint32_t) (int32_t) (int16_t) instr << 2);
	if (op == 0x02 || op == 0x03) {
		linkTo(k, b, 0, ((pc + 4) & 0xF0000000) | (instr & 0x3FFFFFF) << 2, version);
	} else if (target == after) {
		linkTo(k, b, 0, target, version);
	} else {
		movI(e, R1, target);
		aDpR(e, C_AL, D_CMP, true, 0, R0, R1, S_LSL, 0);
		uint8_t* other = aB(e, C_NE, NULL);
		linkTo(k, b, 0, target, version);
		patchHere(e, other);
		linkTo(k, b, 1, after, version);
	}
}

// Leaving before instruction i near the limit (memory holds the state there), and each new line's
// way out when its check fails: memory gets the state, then jitLineMiss says where to go on.
static uint8_t* bFinish(struct Compile* k, struct Block* b) {
	struct Emitter* e = &k->e;
	for (int l = 0; l < k->lineCount; l++) {
		int i = k->lines[l].i;
		uint32_t pc = b->pc + 4 * i;
		patchHere(e, k->lines[l].site);
		struct State keep = k->st;
		k->st = k->lines[l].st;
		stFlush(k);
		k->st = keep;
		strIP(e, OFF(cpu.pc), pc);
		if (b->delay && i == b->count - 1) {
			strbIP(e, OFF(cpu.branched), 1);
		} else {
			strIP(e, OFF(cpu.next), pc + 4);
			strbIP(e, OFF(cpu.branched), 0);
		}
		flushCycles(e);
		aMov(e, R0, RP);
		movI(e, R1, (uint32_t) (uintptr_t) b);
		movI(e, R2, (uint32_t) k->lines[l].k);
		movI(e, R3, (uint32_t) i);
		callC(e, (const void*) jitLineMiss);
		reloadCycles(e);
		aDpI(e, C_AL, D_CMP, true, 0, R0, 1);
		aB(e, C_EQ, k->lines[l].cont);
		aBx(e, R0);
	}
	for (int i = 1; i < b->count; i++) {
		if (!k->stubSites[i]) continue;
		patchHere(e, k->stubSites[i]);
		strIP(e, OFF(cpu.pc), b->pc + 4 * i);
		if (b->delay && i == b->count - 1) {
			// before the delay slot: cpu.next is the branch's, and the branch has just run
			strbIP(e, OFF(cpu.branched), 1);
		} else {
			strIP(e, OFF(cpu.next), b->pc + 4 * i + 4);
			strbIP(e, OFF(cpu.branched), 0);
			// to go on from here
			movI(e, R0, (uint32_t) (uintptr_t) &k->j->resumeBlock);
			movI(e, R1, (uint32_t) (uintptr_t) b);
			aStr(e, R1, R0, 0);
			movI(e, R1, (uint32_t) i);
			aStr(e, R1, R0, (int32_t) (offsetof(struct Jit, resumeIndex) - offsetof(struct Jit, resumeBlock)));
			ldrP(e, R1, OFF(cpu.icacheChanges));
			aStr(e, R1, R0, (int32_t) (offsetof(struct Jit, resumeChanges) - offsetof(struct Jit, resumeBlock)));
		}
		aB(e, C_AL, k->j->leave);
	}
	return e->p > e->end ? NULL : e->p;
}

void backendFlush(uint8_t* start, uint8_t* end) {
	__builtin___clear_cache((char*) start, (char*) end);
}

// A link's jump (its B at site) straight to a block, or back to the link's way through its cell.
void backendPatchJump(uint8_t* site, uint8_t* to) {
	patchBranch(site, to);
	backendFlush(site, site + 4);
}

void backendUnpatchJump(uint8_t* site) {
	patchBranch(site, site + 4);
	backendFlush(site, site + 4);
}

// The instructions.

// r2 = the RAM offset of the address in r1, from its 1 MB page's entry in the table before the
// block table (r0 is scratch); taken at *otherSite when it isn't RAM.
static void ramOffset(struct Compile* k, uint8_t** otherSite) {
	struct Emitter* e = &k->e;
	aDpR(e, C_AL, D_MOV, false, R0, 0, R1, S_LSR, 20);
	aMemR(e, true, false, R2, RT, R0, 3);
	aDpR(e, C_AL, D_ADD, true, R2, R2, R1, S_LSL, 0);
	*otherSite = aB(e, C_MI, NULL);
}

// The Fast mode: a store to a piece of RAM recompiled code came from goes the slow way, which throws
// the code out (r2 = the RAM offset).
static void codePageCheck(struct Compile* k) {
	struct Emitter* e = &k->e;
	if (!k->codePages) return;
	memRS(e, true, R0, RK, R2, S_LSR, CODE_SHIFT);
	aDpI(e, C_AL, D_CMP, true, 0, R0, 0);
	slowJump(k, C_NE);
}

// Not RAM: r2 = the scratchpad offset of the address in r1, or the slow path. The scratchpad is
// (a & 0x7FFFFC00) == 0x1F800000 below 0xA0000000.
static void scratchOffset(struct Compile* k) {
	struct Emitter* e = &k->e;
	aUbfx(e, R0, R1, 10, 21);
	aDpI(e, C_AL, D_CMP, true, 0, R0, 0x1F800000 >> 10);
	slowJump(k, C_NE);
	aDpI(e, C_AL, D_CMP, true, 0, R1, 0xA0000000);
	slowJump(k, C_HS);
	aUbfx(e, R2, R1, 0, 10);
}

// r2 += the scratchpad's place (from its offset to a pointer)
static void scratchPointer(struct Emitter* e) {
	aDpR(e, C_AL, D_ADD, false, R2, R2, RP, S_LSL, 0);
	aAddI(e, R2, R2, OFF(scratch), RX);
}

static void address(struct Compile* k, uint32_t instr, int width) {
	struct Emitter* e = &k->e;
	int rs = instr >> 21 & 31;
	int32_t imm = (int16_t) instr;
	loadGpr(e, R1, rs);
	if (imm) aAddI(e, R1, R1, imm, R0);
	if (width > 1) {
		aDpI(e, C_AL, D_TST, true, 0, R1, (uint32_t) width - 1);
		slowJump(k, C_NE);
	}
}

// The load in flight's register after "if (c->ldReg == rt) c->ldReg = 0".
static int cancelSame(struct Compile* k, int pending, int rt) {
	struct Emitter* e = &k->e;
	if (pending == DYNAMIC) {
		ldrP(e, R0, OFF(cpu.ldReg));
		aDpI(e, C_AL, D_CMP, true, 0, R0, (uint32_t) rt);
		movI(e, R0, 0);
		memP(e, C_EQ, false, false, R0, OFF(cpu.ldReg));
		return DYNAMIC;
	}
	return pending == rt ? 0 : pending;
}

// The scratchpad's way for a memory instruction, from *site with the state as it is now, back to here.
static void coldHere(struct Compile* k, int kind, uint8_t* site, uint32_t instr, int pending, struct State start) {
	k->cold = (struct Cold) { site, k->e.p, kind, pending, instr, start, k->immediate };
}

// A read from RAM: the cycles a GPU block transfer takes from it (p->dmaSteal), and its wait the next
// instructions may hide, absorb more (the Exact mode).
static void bSteal(struct Compile* k, int absorb) {
	struct Emitter* e = &k->e;
	ldrP(e, R0, OFF(dmaSteal));
	aDpR(e, C_AL, D_ADD, false, RC, RC, R0, S_LSL, 0);
	aDpI(e, C_AL, D_ADD, false, R0, R0, (uint32_t) absorb);
	strbP(e, R0, OFF(cpu.ldAbsorb));
}

// A load from [r8 + r2] (RAM) or [r2] (the scratchpad, pass 1) into r3, then the load in flight as
// the interpreter leaves it.
static void loadPass(struct Compile* k, uint32_t instr, int pending, int pass) {
	struct Emitter* e = &k->e;
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31;
	int width = op == 0x23 ? 4 : (op == 0x21 || op == 0x25) ? 2 : 1;
	int base = pass == 0 ? RM : R2;
	int index = pass == 0 ? R2 : -1;
	if (width == 4 || op == 0x24) {
		if (index >= 0) aMemR(e, true, width == 1, R3, base, index, 0);
		else aMem(e, C_AL, true, width == 1, R3, base, 0);
	} else {
		int kind = op == 0x20 ? H_SBYTE : op == 0x21 ? H_SHALF : H_HALF;
		if (index >= 0) aMemHR(e, true, kind, R3, base, index);
		else aMemH(e, true, kind, R3, base, 0);
	}
	stUses(k, rs);
	stCommit(k, cancelSame(k, pending, rt));
	if (k->immediate) {
		if (pass == 0) aDpI(e, C_AL, D_ADD, false, RC, RC, 5);
		if (rt) strP(e, R3, GPR(rt));
		return;
	}
	int surcharge = stBeginRead(k);
	if (k->fast) {
		if (pass == 0) aDpI(e, C_AL, D_ADD, false, RC, RC, 5);
	} else if (pass == 0) {
		if (surcharge < 0) bSurchargeIndirect(k);
		aDpI(e, C_AL, D_ADD, false, RC, RC, (uint32_t) (5 + (surcharge > 0 ? surcharge : 0)));
		bSteal(k, 5);
	} else {
		strbIP(e, OFF(cpu.ldAbsorb), 0);
	}
	strP(e, R3, OFF(cpu.ldValue));
	strIP(e, OFF(cpu.ldReg), (uint32_t) rt);
}

// LWC2's read from RAM or the scratchpad, as loadPass.
static void lwc2Pass(struct Compile* k, uint32_t instr, int pending, int pass) {
	struct Emitter* e = &k->e;
	int rs = instr >> 21 & 31;
	if (pass == 0) aMemR(e, true, false, R3, RM, R2, 0);
	else aLdr(e, R3, R2, 0);
	stUses(k, rs);
	stCommit(k, pending);
	int surcharge = stBeginRead(k);
	if (k->fast) {
		if (pass == 0) aDpI(e, C_AL, D_ADD, false, RC, RC, 4);
	} else if (pass == 0) {
		if (surcharge < 0) bSurchargeIndirect(k);
		aDpI(e, C_AL, D_ADD, false, RC, RC, (uint32_t) (4 + (surcharge > 0 ? surcharge : 0)));
		bSteal(k, 4);
	} else {
		strbIP(e, OFF(cpu.ldAbsorb), 0);
	}
}

// Loads: the address, RAM's fast path here and the scratchpad's after the block.
static void emitLoad(struct Compile* k, uint32_t instr, int pending) {
	int op = instr >> 26;
	int width = op == 0x23 ? 4 : (op == 0x21 || op == 0x25) ? 2 : 1;
	address(k, instr, width);
	uint8_t* otherSite;
	ramOffset(k, &otherSite);
	struct State start = k->st;
	loadPass(k, instr, pending, 0);
	coldHere(k, COLD_LOAD, otherSite, instr, pending, start);
}

// The Fast mode's LWL, LWR, SWL and SWR in RAM or the scratchpad: the aligned word with the register merged in (as
// cpu.c's; a load's merge takes the load in flight to its register, which instruction 0 can't know).
static void emitUnaligned(struct Compile* k, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31;
	address(k, instr, 1);
	// (r2 = the word, in RAM or the scratchpad; r1 = the address)
	uint8_t* other;
	ramOffset(k, &other);
	if (op >= 0x28) codePageCheck(k);
	aDpI(e, C_AL, D_BIC, false, R2, R2, 3);
	aDpR(e, C_AL, D_ADD, false, R2, R2, RM, S_LSL, 0);
	if (op < 0x28) aDpI(e, C_AL, D_ADD, false, RC, RC, 5);
	uint8_t* join = aB(e, C_AL, NULL);
	patchHere(e, other);
	scratchOffset(k);
	aDpI(e, C_AL, D_BIC, false, R2, R2, 3);
	scratchPointer(e);
	patchHere(e, join);
	aLdr(e, R3, R2, 0);
	aDpI(e, C_AL, D_AND, false, R1, R1, 3);
	aDpR(e, C_AL, D_MOV, false, R1, 0, R1, S_LSL, 3);
	if (op >= 0x28) {
		loadGpr(e, R12, rt);
		stUses(k, rs);
		stUses(k, rt);
		stCommit(k, pending);
		if (op == 0x2A) {
			// (bytes 0 to k take the register's top k + 1)
			aDpI(e, C_AL, D_MVN, false, R0, 0, 0xFF);
			aDpRR(e, C_AL, D_MOV, false, R0, 0, R0, S_LSL, R1);
			aDpR(e, C_AL, D_AND, false, R3, R3, R0, S_LSL, 0);
			aDpI(e, C_AL, D_RSB, false, R0, R1, 24);
			aDpRR(e, C_AL, D_MOV, false, R12, 0, R12, S_LSR, R0);
		} else {
			// (bytes k to 3 take its low 4 - k)
			aDpRR(e, C_AL, D_MOV, false, R12, 0, R12, S_LSL, R1);
			aDpI(e, C_AL, D_RSB, false, R0, R1, 24);
			aDpI(e, C_AL, D_MVN, false, LR, 0, 0xFF000000);
			aDpRR(e, C_AL, D_MOV, false, LR, 0, LR, S_LSR, R0);
			aDpR(e, C_AL, D_AND, false, R3, R3, LR, S_LSL, 0);
		}
		aDpR(e, C_AL, D_ORR, false, R3, R3, R12, S_LSL, 0);
		aStr(e, R3, R2, 0);
		return;
	}
	stUses(k, rs);
	if (pending == rt) ldrP(e, R12, OFF(cpu.ldValue));
	else loadGpr(e, R12, rt);
	stCommit(k, cancelSame(k, pending, rt));
	if (op == 0x22) {
		aDpI(e, C_AL, D_MVN, false, R0, 0, 0xFF000000);
		aDpRR(e, C_AL, D_MOV, false, R0, 0, R0, S_LSR, R1);
		aDpR(e, C_AL, D_AND, false, R12, R12, R0, S_LSL, 0);
		aDpI(e, C_AL, D_RSB, false, R0, R1, 24);
		aDpRR(e, C_AL, D_MOV, false, R3, 0, R3, S_LSL, R0);
	} else {
		aDpI(e, C_AL, D_MVN, false, R0, 0, 0);
		aDpRR(e, C_AL, D_MOV, false, R0, 0, R0, S_LSR, R1);
		aDpR(e, C_AL, D_BIC, false, R12, R12, R0, S_LSL, 0);
		aDpRR(e, C_AL, D_MOV, false, R3, 0, R3, S_LSR, R1);
	}
	aDpR(e, C_AL, D_ORR, false, R3, R3, R12, S_LSL, 0);
	stBeginRead(k);
	strP(e, R3, OFF(cpu.ldValue));
	strIP(e, OFF(cpu.ldReg), (uint32_t) rt);
}

static void emitStore(struct Compile* k, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31;
	int width = op == 0x2B ? 4 : op == 0x29 ? 2 : 1;
	address(k, instr, width);
	uint8_t* otherSite;
	ramOffset(k, &otherSite);
	codePageCheck(k);
	aDpR(e, C_AL, D_ADD, false, R2, R2, RM, S_LSL, 0);
	coldHere(k, COLD_STORE, otherSite, instr, pending, k->st);
	loadGpr(e, R3, rt);
	stUses(k, rs);
	stUses(k, rt);
	stCommit(k, pending);
	if (width == 2) aMemH(e, false, H_HALF, R3, R2, 0);
	else aMem(e, C_AL, false, width == 1, R3, R2, 0);
}

// The scratchpad's way: the address in r2 (or the slow path), then back.
static void bCold(struct Compile* k, struct Cold* c) {
	struct Emitter* e = &k->e;
	patchHere(e, c->site);
	k->st = c->start;
	k->immediate = c->immediate;
	scratchOffset(k);
	scratchPointer(e);
	if (c->kind == COLD_LOAD) loadPass(k, c->instr, c->pending, 1);
	if (c->kind == COLD_LWC2) lwc2Pass(k, c->instr, c->pending, 1);
	k->immediate = false;
	aB(e, C_AL, c->back);
}

// The ALU: operands first (before the load in flight lands), then the commit and the result (r3).
static void emitAlu(struct Compile* k, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31, rd = instr >> 11 & 31;
	int sa = instr >> 6 & 31, fn = instr & 63;
	uint32_t imm = (uint32_t) (int32_t) (int16_t) instr, immu = instr & 0xFFFF;
	int dst;
	if (op == 0) {
		dst = rd;
		switch (fn) {
		case 0x00: case 0x02: case 0x03:
			loadGpr(e, R3, rt);
			if (sa) aDpR(e, C_AL, D_MOV, false, R3, 0, R3, fn == 0 ? S_LSL : fn == 2 ? S_LSR : S_ASR, sa);
			stUses(k, rt); stUses(k, rd);
			break;
		case 0x04: case 0x06: case 0x07:
			loadGpr(e, R3, rt);
			loadGpr(e, R1, rs);
			aDpI(e, C_AL, D_AND, false, R1, R1, 31);
			aDpRR(e, C_AL, D_MOV, false, R3, 0, R3, fn == 4 ? S_LSL : fn == 6 ? S_LSR : S_ASR, R1);
			stUses(k, rs); stUses(k, rt); stUses(k, rd);
			break;
		case 0x11: case 0x13:
			// MTHI/MTLO
			loadGpr(e, R3, rs);
			stUses(k, rs);
			stCommit(k, pending);
			strP(e, R3, GPR(fn == 0x11 ? 32 : 33));
			return;
		case 0x10: case 0x12:
			// MFHI/MFLO: the commit, then the wait for a multiply or divide (memory has the state)
			stUses(k, rd);
			stCommit(k, pending);
			if (!k->fast || k->balanced) {
				stFlush(k);
				flushCycles(e);
				aMov(e, R0, RP);
				callC(e, (const void*) cpuJitWaitMuldiv);
				reloadCycles(e);
				stAfterWait(k);
			}
			if (rd) {
				ldrP(e, R0, GPR(fn == 0x10 ? 32 : 33));
				strP(e, R0, GPR(rd));
			}
			return;
		case 0x18: case 0x19:
			// MULT/MULTU: done 7, 10 or 14 cycles on, by the operand's leading bits
			loadGpr(e, R3, rs);
			loadGpr(e, R1, rt);
			if (fn == 0x18) aDpR(e, C_AL, D_EOR, false, R12, R3, R3, S_ASR, 31);
			else aMov(e, R12, R3);
			aDpI(e, C_AL, D_ORR, false, R12, R12, 0x400);
			aClz(e, R12, R12);
			movI(e, LR, 14);
			aDpI(e, C_AL, D_CMP, true, 0, R12, 12);
			aDpI(e, C_HS, D_MOV, false, LR, 0, 10);
			aDpI(e, C_AL, D_CMP, true, 0, R12, 21);
			aDpI(e, C_HS, D_MOV, false, LR, 0, 7);
			aMull(e, fn == 0x18 ? M_SMULL : M_UMULL, false, R0, R2, R3, R1);
			strP(e, R2, GPR(32));
			strP(e, R0, GPR(33));
			storeCount(e, OFF(cpu.muldivDone), R0, LR, 0);
			stUses(k, rs); stUses(k, rt);
			stCommit(k, pending);
			return;
		case 0x1A: case 0x1B:
			// DIV/DIVU: done 37 cycles on
			loadGpr(e, R1, rs);
			loadGpr(e, R2, rt);
			aMov(e, R0, RP);
			movI(e, R3, fn == 0x1A);
			callC(e, (const void*) cpuJitDivide);
			storeCount(e, OFF(cpu.muldivDone), R0, -1, 37);
			stUses(k, rs); stUses(k, rt);
			stCommit(k, pending);
			return;
		case 0x2A: case 0x2B:
			loadGpr(e, R0, rs);
			loadGpr(e, R1, rt);
			aDpR(e, C_AL, D_CMP, true, 0, R0, R1, S_LSL, 0);
			movI(e, R3, 0);
			aDpI(e, fn == 0x2A ? C_LT : C_LO, D_MOV, false, R3, 0, 1);
			stUses(k, rs); stUses(k, rt); stUses(k, rd);
			break;
		default: {
			// 0x20-0x27
			loadGpr(e, R3, rs);
			loadGpr(e, R1, rt);
			static const int alu[8] = { D_ADD, D_ADD, D_SUB, D_SUB, D_AND, D_ORR, D_EOR, D_ORR };
			bool trap = fn == 0x20 || fn == 0x22;
			aDpR(e, C_AL, alu[fn & 7], trap, R3, R3, R1, S_LSL, 0);
			if (trap) slowJump(k, C_VS);
			if (fn == 0x27) aDpR(e, C_AL, D_MVN, false, R3, 0, R3, S_LSL, 0);
			stUses(k, rs); stUses(k, rt); stUses(k, rd);
			break;
		}
		}
	} else {
		dst = rt;
		switch (op) {
		case 0x08: case 0x09:
			loadGpr(e, R3, rs);
			if (op == 0x08) {
				movI(e, R1, imm);
				aDpR(e, C_AL, D_ADD, true, R3, R3, R1, S_LSL, 0);
				slowJump(k, C_VS);
			} else {
				aAddI(e, R3, R3, (int32_t) imm, R1);
			}
			break;
		case 0x0A: case 0x0B:
			loadGpr(e, R0, rs);
			movI(e, R1, imm);
			aDpR(e, C_AL, D_CMP, true, 0, R0, R1, S_LSL, 0);
			movI(e, R3, 0);
			aDpI(e, op == 0x0A ? C_LT : C_LO, D_MOV, false, R3, 0, 1);
			break;
		case 0x0C: case 0x0D: case 0x0E:
			loadGpr(e, R3, rs);
			if (immu) {
				movI(e, R1, immu);
				aDpR(e, C_AL, op == 0x0C ? D_AND : op == 0x0D ? D_ORR : D_EOR, false, R3, R3, R1, S_LSL, 0);
			} else if (op == 0x0C) {
				movI(e, R3, 0);
			}
			break;
		default:
			// LUI
			movI(e, R3, immu << 16);
			stUses(k, rt);
			goto result;
		}
		stUses(k, rs); stUses(k, rt);
	}
result:
	stCommit(k, pending);
	if (dst) strP(e, R3, GPR(dst));
}

// Branches and jumps: the interpreter's order (operands, the commit, the link), then cpu.next = where
// the delay slot goes on to.
static void emitBranch(struct Compile* k, uint32_t pc, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31, rd = instr >> 11 & 31;
	uint32_t after = pc + 8, target = pc + 4 + ((uint32_t) (int32_t) (int16_t) instr << 2);
	uint32_t jump = ((pc + 4) & 0xF0000000) | (instr & 0x3FFFFFF) << 2;
	if (op == 0x02 || op == 0x03) {
		if (op == 0x03) stUses(k, 31);
		stCommit(k, pending);
		if (op == 0x03) strIP(e, GPR(31), after);
		strIP(e, OFF(cpu.next), jump);
		return;
	}
	if (op == 0x00) {
		// JR/JALR
		loadGpr(e, R3, rs);
		stUses(k, rs);
		stUses(k, rd);
		stCommit(k, pending);
		if ((instr & 63) == 0x09 && rd) strIP(e, GPR(rd), after);
		strP(e, R3, OFF(cpu.next));
		return;
	}
	loadGpr(e, R3, rs);
	if (op == 0x04 || op == 0x05) loadGpr(e, R12, rt);
	stUses(k, rs);
	bool link = op == 0x01 && (rt & 0x1E) == 0x10;
	if (op == 0x04 || op == 0x05) stUses(k, rt);
	if (link) stUses(k, 31);
	stCommit(k, pending);
	if (link) strIP(e, GPR(31), after);
	movI(e, R0, after);
	movI(e, R1, target);
	int c;
	if (op == 0x04 || op == 0x05) {
		aDpR(e, C_AL, D_CMP, true, 0, R3, R12, S_LSL, 0);
		c = op == 0x04 ? C_EQ : C_NE;
	} else {
		aDpI(e, C_AL, D_CMP, true, 0, R3, 0);
		c = op == 0x06 ? C_LE : op == 0x07 ? C_GT : (rt & 1) ? C_PL : C_MI;
	}
	aDpR(e, c, D_MOV, false, R0, 0, R1, S_LSL, 0);
	strP(e, R0, OFF(cpu.next));
}

// r5 = when the GTE is done, if that's later (r0, r1, r11 and lr are scratch)
static void waitGte(struct Emitter* e) {
	sinceCount(e, OFF(cpu.gteDone));
	aDpR(e, C_AL, D_CMP, true, 0, R0, RC, S_LSL, 0);
	aDpR(e, C_GT, D_MOV, false, RC, 0, R0, S_LSL, 0);
}

// The GTE usable (otherwise the interpreter raises the exception): checked at a block's first COP2
// instruction, after which nothing but an instruction left to the interpreter can change it.
static void cop2Usable(struct Compile* k) {
	if (k->cop2) return;
	ldrP(&k->e, R0, OFF(cpu.sr));
	aDpI(&k->e, C_AL, D_TST, true, 0, R0, 0x40000000);
	slowJump(k, C_EQ);
	k->cop2 = k->cop2Once;
}

// LWC2/SWC2: a word between RAM or the scratchpad and a GTE register, when the GTE is usable. LWC2's
// read is a load's but a cycle shorter (and hides one less) from RAM; both wait for the GTE.
static void emitGteMemory(struct Compile* k, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31;
	cop2Usable(k);
	address(k, instr, 4);
	uint8_t* otherSite;
	ramOffset(k, &otherSite);
	if (op == 0x3A) {
		codePageCheck(k);
		aDpR(e, C_AL, D_ADD, false, R2, R2, RM, S_LSL, 0);
		coldHere(k, COLD_STORE, otherSite, instr, pending, k->st);
		stUses(k, rs);
		stCommit(k, pending);
		waitGte(e);
		// the address across the call
		aStr(e, R2, SP, 8);
		movI(e, R0, (uint32_t) rt);
		callC(e, (const void*) GTE_ReadDR);
		aLdr(e, R2, SP, 8);
		aStr(e, R0, R2, 0);
		return;
	}
	struct State start = k->st;
	lwc2Pass(k, instr, pending, 0);
	coldHere(k, COLD_LWC2, otherSite, instr, pending, start);
	waitGte(e);
	aMov(e, R1, R3);
	movI(e, R0, (uint32_t) rt);
	callC(e, (const void*) GTE_WriteDR);
}

// COP2: the GTE's commands and moves, when the GTE is usable (otherwise the interpreter raises the
// exception). Calls into gte.c keep r4-r11.
static void emitGte(struct Compile* k, uint32_t instr, int pending) {
	struct Emitter* e = &k->e;
	int rs = instr >> 21 & 31, rt = instr >> 16 & 31, rd = instr >> 11 & 31;
	cop2Usable(k);
	if (instr & 0x02000000) {
		stCommit(k, pending);
		waitGte(e);
		movI(e, R0, instr);
		callC(e, (const void*) GTE_Instruction);
		storeCount(e, OFF(cpu.gteDone), R2, R0, 0);
		return;
	}
	if (rs == 0 || rs == 2) {
		stCommit(k, cancelSame(k, pending, rt));
		// The GTE's wait, which the next instructions may hide
		sinceCount(e, OFF(cpu.gteDone));
		aDpR(e, C_AL, D_SUB, true, R0, R0, RC, S_LSL, 0);
		aDpI(e, C_LT, D_MOV, false, R0, 0, 0);
		strbP(e, R0, OFF(cpu.ldAbsorb));
		aDpR(e, C_AL, D_ADD, false, RC, RC, R0, S_LSL, 0);
		movI(e, R0, (uint32_t) rd);
		callC(e, (const void*) (rs == 0 ? GTE_ReadDR : GTE_ReadCR));
		strP(e, R0, OFF(cpu.ldValue));
		strIP(e, OFF(cpu.ldReg), (uint32_t) rt);
		return;
	}
	loadGpr(e, R3, rt);
	stCommit(k, pending);
	waitGte(e);
	aMov(e, R1, R3);
	movI(e, R0, (uint32_t) rd);
	callC(e, (const void*) (rs == 4 ? GTE_WriteDR : GTE_WriteCR));
}

// The code every block shares: the way in (registers set, then the block's body), the way out, and
// the dispatcher a block ends with, which goes straight on to the next block while the limit allows
// and the next block's lines are as it last found them, into its clean version when nothing hides
// any load time and no load is in flight.
void backendStubs(struct Psx* p, struct Jit* j) {
	struct Emitter e = { j->arena, j->arena, j->arena + ARENA_SIZE };
	(void) p;
	// (p in r0, the limit in r2 and r3, the code on the stack)
	j->enter = (void (*)(struct Psx*, int64_t, uint8_t*)) (void*) e.p;
	aPush(&e, 0x4FF0);  // r4-r11, lr
	aDpI(&e, C_AL, D_SUB, false, SP, SP, 12);
	aMemH(&e, false, H_SHALF, R2, SP, 0);  // STRD r2, r3
	aMov(&e, RP, R0);
	aAddI(&e, RH, RP, HI_BASE, LR);
	aAddI(&e, RM, RP, OFF(ram), LR);
	aAddI(&e, RK, RP, OFF(codePage), LR);
	movI(&e, RT, (uint32_t) (uintptr_t) j->pages);
	reloadCycles(&e);
	aLdr(&e, R12, SP, 48);
	aBx(&e, R12);
	j->leave = e.p;
	flushCycles(&e);
	aDpI(&e, C_AL, D_ADD, false, SP, SP, 12);
	aPop(&e, 0x8FF0);  // r4-r11, pc
	j->dispatch = e.p;
	aDpR(&e, C_AL, D_CMP, true, 0, RC, RL, S_LSL, 0);
	aB(&e, C_GE, j->leave);
	// (a block is entered neither between a branch and its delay slot nor while the caches are isolated, for
	// which the blocks' stores don't look: cpuRun and jitRun see to it, and so does this)
	ldrbP(&e, R1, OFF(cpu.branched));
	aDpI(&e, C_AL, D_CMP, true, 0, R1, 0);
	aB(&e, C_NE, j->leave);
	ldrP(&e, R1, OFF(cpu.sr));
	aDpI(&e, C_AL, D_TST, true, 0, R1, 0x10000);
	aB(&e, C_NE, j->leave);
	ldrP(&e, R0, OFF(cpu.pc));
	aUbfx(&e, R1, R0, 2, 21);
	_Static_assert(TABLE_SIZE == 1 << 21, "the dispatcher's index");
	aDpI(&e, C_AL, D_ADD, false, LR, RT, PAGES * 8);
	aMemR(&e, true, false, R2, LR, R1, 2);
	aDpI(&e, C_AL, D_CMP, true, 0, R2, 0);
	aB(&e, C_EQ, j->leave);
	aLdr(&e, R1, R2, (int32_t) offsetof(struct Block, pc));
	aDpR(&e, C_AL, D_CMP, true, 0, R0, R1, S_LSL, 0);
	aB(&e, C_NE, j->leave);
	// (A Fast or Balanced block has one version, and doesn't follow the cache)
	aLdrb(&e, R1, R2, (int32_t) offsetof(struct Block, fast));
	aDpI(&e, C_AL, D_CMP, true, 0, R1, 0);
	uint8_t* fast = aB(&e, C_NE, NULL);
	ldrP(&e, R3, OFF(cpu.icacheChanges));
	aLdr(&e, R1, R2, (int32_t) offsetof(struct Block, checked));
	aDpR(&e, C_AL, D_CMP, true, 0, R3, R1, S_LSL, 0);
	uint8_t* go = aB(&e, C_EQ, NULL);
	// The cache changed since: the block's first line decides
	aUbfx(&e, R1, R0, 4, 8);
	aAddI(&e, LR, RP, OFF(cpu.icacheGen), LR);
	aMemR(&e, true, false, R1, LR, R1, 2);
	aLdr(&e, LR, R2, (int32_t) offsetof(struct Block, gen));
	aDpR(&e, C_AL, D_CMP, true, 0, R1, LR, S_LSL, 0);
	uint8_t* miss = aB(&e, C_NE, NULL);
	aStr(&e, R3, R2, (int32_t) offsetof(struct Block, checked));
	patchHere(&e, go);
	uint8_t* clean = aB(&e, C_AL, NULL);
	// Not as compiled: jitEnterMiss fills it or finishes the instruction
	patchHere(&e, miss);
	aMov(&e, R12, R0);
	flushCycles(&e);
	aMov(&e, R0, RP);
	aMov(&e, R1, R12);
	callC(&e, (const void*) jitEnterMiss);
	reloadCycles(&e);
	aBx(&e, R0);
	patchHere(&e, clean);
	// Clean: no load in flight and every absorb entry 0
	enterVersion(&e, DYNAMIC);
	patchHere(&e, fast);
	aLdr(&e, PC, R2, (int32_t) offsetof(struct Block, body[GENERIC]));
	j->used = (size_t) (e.p - j->arena + 15) & ~(size_t) 15;
	j->chunkEnd = 0;
}

#include "../../jit-compile.h"
