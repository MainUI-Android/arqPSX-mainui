/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "jit-internal.h"

// Native code for blocks of instructions the instruction cache holds. A block is compiled from the
// cache's words and runs only while its lines are unchanged, so every fetch in it is a hit and RAM
// writes can't touch it. It does exactly what cpuStep would: the CPU's state is the interpreter's,
// in memory, but what the compiler can tell about it (each register's ReadAbsorb, absorbWhich,
// readFudge, the cycles the fetches take) it keeps to itself and writes back only where something
// reads it. The ALU, branches, the GTE and RAM and scratchpad loads and stores run inline; the rest,
// and every load or store that leaves the fast path, goes through cpuJitExecute.
//
// Every block comes three times: one for when no register hides any load time and no load is in
// flight (most of the time; then all of it is known), one for anything else, and a careful one
// that checks the cycle limit before every instruction. The other two check it once on the way in,
// against the most the block can take before its next instruction through the interpreter, and
// again after each such instruction; near the limit they hand over to the careful one.

// codePage's piece i, and its mirrors in the fast map.
static void setCodePiece(struct Psx* p, uint32_t i, uint8_t v) {
	struct Jit* j = p->jit;
	p->codePage[i] = v;
	if (!j || !j->fastCode) return;
	for (uint32_t o = i << CODE_SHIFT; o < RAM_MAX; o += p->ramMask + 1) j->fastCode[o >> CODE_SHIFT] = v;
}

static bool special(struct Psx* p, uint32_t pc) {
	uint32_t phys = pc & 0x1FFFFFFF;
	return (p->ttyOut && (phys == 0xA0 || phys == 0xB0)) || ((p->exe || p->fastBoot) && pc == 0x80030000);
}

static bool fetchable(uint32_t pc) {
	uint32_t phys = pc & 0x1FFFFFFF;
	return !(pc & 3) && pc < 0xA0000000 && (phys < 0x800000 || (phys >= 0x1FC00000 && phys < 0x1FC80000));
}

static bool romUncached(uint32_t pc) {
	return !(pc & 3) && pc >= 0xBFC00000 && pc < 0xBFC80000;
}

static bool cached(struct Cpu* c, uint32_t pc) {
	return c->icache[(pc & 0xFFC) >> 2].tag == pc;
}

static uint32_t cachedWord(struct Cpu* c, uint32_t pc) {
	return c->icache[(pc & 0xFFC) >> 2].data;
}

int kind(uint32_t instr) {
	int op = instr >> 26, fn = instr & 63;
	if (op == 0 && (fn == 0x08 || fn == 0x09)) return 2;  // JR/JALR
	if (op >= 0x01 && op <= 0x07) return 2;  // branches and jumps
	if (op >= 0x20 && op <= 0x25 && op != 0x22) return 1;  // loads
	return 0;
}

// The register a load leaves in flight after this instruction, or NO_LOAD.
int leavesLoad(uint32_t instr) {
	int op = instr >> 26, rs = instr >> 21 & 31, rt = instr >> 16 & 31;
	if ((op >= 0x20 && op <= 0x26)) return rt;
	if ((op == 0x10 || op == 0x12) && !(instr & 0x02000000) && (rs == 0 || rs == 2)) return rt;
	return NO_LOAD;
}

// The guest register an instruction the Fast mode compiles writes, 0 for none.
int written(uint32_t instr) {
	int op = instr >> 26, fn = instr & 63;
	if (op == 0) return (fn >= 0x08 && fn <= 0x0D) || fn == 0x11 || fn == 0x13 || (fn >= 0x18 && fn <= 0x1B) ? 0 : instr >> 11 & 31;
	if (op >= 0x08 && op <= 0x0F) return instr >> 16 & 31;
	int l = leavesLoad(instr);
	return l == NO_LOAD ? 0 : l;
}

// The registers an instruction idleLoop allows reads.
static uint32_t idleReads(uint32_t instr) {
	int op = instr >> 26, fn = instr & 63, rs = instr >> 21 & 31, rt = instr >> 16 & 31;
	if (op == 0) return (fn <= 0x03 ? 0 : 1u << rs) | 1u << rt;
	if (op == 0x02 || op == 0x0F) return 0;
	if (op == 0x04 || op == 0x05) return 1u << rs | 1u << rt;
	return 1u << rs;
}

// The Fast mode: whether the block is a loop on itself that each time round does the same with what
// it reads, its registers written before they're read and its loads' addresses the same: ALU
// instructions (not those that trap) and loads, nothing stored. Its loads are noted for jitIdle.
static bool idleLoop(struct Block* b) {
	if (!b->fast || !b->delay || b->count > 16) return false;
	uint32_t pc = b->pc + 4 * (b->count - 2), br = b->words[b->count - 2];
	int bop = br >> 26, brt = br >> 16 & 31;
	if (bop == 0x03 || bop == 0 || (bop == 0x01 && (brt & 0x1E) == 0x10)) return false;
	uint32_t target = bop == 0x02 ? ((pc + 4) & 0xF0000000) | (br & 0x3FFFFFF) << 2 : pc + 4 + ((uint32_t) (int32_t) (int16_t) br << 2);
	if (target != b->pc) return false;
	uint32_t all = 0;
	for (int i = 0; i < b->count; i++) {
		uint32_t w = b->words[i];
		int op = w >> 26, fn = w & 63;
		bool alu = (op == 0 && (fn <= 0x07 || (fn >= 0x21 && fn <= 0x2B && fn != 0x22 && fn != 0x28 && fn != 0x29))) ||
		           (op >= 0x09 && op <= 0x0F);
		bool load = op >= 0x20 && op <= 0x25 && op != 0x22;
		if (i == b->count - 2 ? false : !alu && !load) return false;
		if (op == 0 && (fn == 0x01 || fn == 0x05)) return false;
		all |= 1u << written(w);
	}
	all &= ~1u;
	uint32_t so = 0;
	int inFlight = 0, loads = 0;
	for (int i = 0; i < b->count; i++) {
		uint32_t w = b->words[i];
		int op = w >> 26, rs = w >> 21 & 31, rt = w >> 16 & 31;
		if (idleReads(w) & all & ~so) return false;
		so |= 1u << inFlight;
		inFlight = 0;
		if (op >= 0x20 && op <= 0x25) {
			if (i == b->count - 1 || loads == 4) return false;
			// (its base the same at the end of the loop, as jitIdle reads it)
			for (int k = i; k < b->count; k++) {
				if (written(b->words[k]) == rs && rs) return false;
			}
			b->idleBase[loads] = (int8_t) rs;
			b->idleImm[loads++] = (int16_t) w;
			inFlight = rt;
		} else {
			so |= 1u << written(w);
		}
	}
	b->idleLoads = (uint8_t) loads;
	return true;
}

// What an idle loop may read: memory and registers that change only when psxEvents runs.
static bool idleAddress(uint32_t a) {
	uint32_t phys = a & 0x1FFFFFFF;
	if (a >= 0xC0000000) return false;
	if (phys < 0x800000 || (phys >= 0x1FC00000 && phys < 0x1FC80000)) return true;
	if ((a & 0x7FFFFC00) == 0x1F800000 && a < 0xA0000000) return true;
	return (phys >= 0x1F801044 && phys < 0x1F801050) ||  // the pads' status, mode, control, baud
	       (phys >= 0x1F801070 && phys < 0x1F801078) ||  // the interrupt status and mask
	       (phys >= 0x1F801080 && phys < 0x1F801100) ||  // DMA
	       phys == 0x1F801800 || phys == 0x1F801803;     // the CD-ROM's status and interrupt flags
}

// The Fast mode: a loop's branch back with every register (and the load in flight) as when jitLoop
// last looked (64 times round before, or 4 for a loop seen waiting) and no event between is a loop
// waiting (for an interrupt's write, or a device register's change). With its stack frame as it was
// too, the time goes on to just before the next event (the next line edge when it read a device);
// with one word of the frame counting down (a timeout or delay), as many more stretches as take the
// count no closer than 8 steps to 0 go by at once, the count with them.
void jitLoop(struct Psx* p, struct Block* b) {
	struct Jit* j = p->jit;
	// (by the block's address while frames are run again from states: its index hangs on the order
	// blocks were compiled in, which differs between the runs)
	bool replayed = p->replayed;
	struct LoopSeen* s = &j->loops[(replayed ? b->pc >> 2 : (uint32_t) (b - j->blocks)) & 15];
	uint32_t regs[36], stack[32];
	memcpy(regs, p->cpu.r, 34 * 4);
	regs[34] = p->cpu.ldReg;
	regs[35] = p->cpu.ldReg == 34 ? 0 : p->cpu.ldValue;
	uint32_t sp = p->cpu.r[29], phys = sp & 0x1FFFFFFF;
	uint8_t* frame = NULL;
	if ((sp >> 29 == 0 || sp >> 29 == 4 || sp >> 29 == 5) && phys < 0x800000 && !(sp & 3)) frame = p->ram + (phys & p->ramMask);
	if (frame && (phys & p->ramMask) + sizeof stack > p->ramMask + 1) frame = NULL;
	if (frame) memcpy(stack, frame, sizeof stack);
	bool same = frame && (replayed ? s->pc == b->pc : s->block == b) && p->cycles - s->at < 1 << 16 && !memcmp(s->regs, regs, sizeof regs);
	if (same && s->events == p->eventCount) {
		int64_t to = p->nextEvent - 1, stretch = p->cycles - s->at;
		if (s->io != p->ioReads && p->gpu.edgeAt < to) to = p->gpu.edgeAt;
		int changed = 0, w = 0;
		for (int i = 0; i < 32; i++) {
			if (stack[i] != s->stack[i]) {
				changed++;
				w = i;
			}
		}
		if (!changed) {
			if (to > p->cycles) p->cycles = to;
		} else if (changed == 1 && stretch > 0) {
			int32_t now = (int32_t) stack[w], step = (int32_t) s->stack[w] - now;
			int64_t n = (to - p->cycles) / stretch;
			if (step > 0 && now > 8 * step && (now - 8 * step) / step < n) n = (now - 8 * step) / step;
			if (step > 0 && now > 8 * step && n > 0) {
				stack[w] = (uint32_t) (now - (int32_t) n * step);
				memcpy(frame + 4 * w, &stack[w], 4);
				psxCodeWrite(p, (phys & p->ramMask) + 4 * w);
				p->cycles += n * stretch;
			}
		}
	}
	// (waiting, it looks again 4 times round on, to see a stretch with no event)
	if (same) b->loopTicks = 60;
	s->block = b;
	s->pc = b->pc;
	s->events = p->eventCount;
	s->io = p->ioReads;
	s->at = p->cycles;
	memcpy(s->regs, regs, sizeof regs);
	memcpy(s->stack, stack, sizeof stack);
}

// An idle loop's way back to itself: the second time round with no psxEvents between, each time
// round takes as many cycles and reads the same, so the count goes on to just before the next event,
// in whole times round.
void jitIdle(struct Psx* p, struct Block* b, int64_t limit) {
	struct Jit* j = p->jit;
	if (j->idleBlock != b || j->idleEvents != p->eventCount) {
		j->idleBlock = b;
		j->idleCycles = p->cycles;
		j->idleEvents = p->eventCount;
		return;
	}
	int64_t round = p->cycles - j->idleCycles;
	j->idleCycles = p->cycles;
	if (round <= 0 || round > 4096) return;
	for (int k = 0; k < b->idleLoads; k++) {
		if (!idleAddress(p->cpu.r[b->idleBase[k]] + (uint32_t) (int32_t) b->idleImm[k])) {
			b->idle = false;
			return;
		}
	}
	// (the pads' DSR line drops without an event)
	if (p->sio.dsrUntil > p->cycles && p->sio.dsrUntil < limit) limit = p->sio.dsrUntil;
	int64_t n = (limit - p->cycles) / round - 1;
	if (n > 0) {
		p->cycles += n * round;
		j->idleCycles = p->cycles;
	}
}

static void faultsCommit(struct Jit* j);

// The Fast and Balanced modes' blocks: one version, from memory, no instruction cache or ReadAbsorb
// timing. Both charge a cycle per instruction, 4 more per BIOS fetch and the bus's time for each load;
// Balanced the multiplier's waits as well.
static bool fastMode(struct Psx* p) {
	return FAST_JIT && p->mode != MODE_EXACT;
}

// What a fetch at a runs: the cache's word when it holds it, otherwise memory's, which a fill brings in.
static uint32_t fetchWord(struct Psx* p, uint32_t a) {
	if (!romUncached(a) && cached(&p->cpu, a) && !fastMode(p)) return cachedWord(&p->cpu, a);
	uint32_t phys = a & 0x1FFFFFFF, w;
	memcpy(&w, phys < 0x800000 ? p->ram + (phys & p->ramMask) : p->bios + (phys & (BIOS_SIZE - 1)), 4);
	return w;
}

// Whether the cache holds the block's words in its line k.
static bool lineHeld(struct Cpu* c, struct Block* b, int k) {
	if (b->dead) return false;
	if (b->uncached || b->fast) return true;
	int first = k ? 4 * k - (int) ((b->pc >> 2) & 3) : 0;
	int last = 4 * (k + 1) - (int) ((b->pc >> 2) & 3);
	if (last > b->count) last = b->count;
	for (int w = first; w < last; w++) {
		uint32_t a = b->pc + 4 * w;
		if (!cached(c, a) || cachedWord(c, a) != b->words[w]) return false;
	}
	return true;
}

// Whether the block's line k is as compiled (its generation brought up to date when it is).
static bool lineCurrent(struct Cpu* c, struct Block* b, int k) {
	uint32_t gen = c->icacheGen[((b->pc >> 4) + k) & 255];
	if (gen == b->gen[k]) return true;
	if (!lineHeld(c, b, k)) return false;
	b->gen[k] = gen;
	return true;
}

static void markCode(struct Psx* p, const struct Block* b) {
	struct Jit* j = p->jit;
	uint32_t start = (b->pc & p->ramMask) >> 2;
	for (uint32_t w = start; w < start + (uint32_t) b->count; w++) {
		uint32_t i = w & (TABLE_SIZE - 1);
		j->code[i >> 6] |= (uint64_t) 1 << (i & 63);
		setCodePiece(p, i >> (CODE_SHIFT - 2), 1);
	}
}

// A block compiled into the arena; NULL when it doesn't fit and flushing isn't allowed (the
// recompiled code is running).
// A chunk's first CHUNK_HOT bytes take its blocks' code that runs, the rest the code that seldom runs:
// the code that runs stays close together, and every branch between the parts reaches (TBNZ's 32 KB).
enum { CHUNK = 32 * 1024, CHUNK_COLD = 24 * 1024 };

static void newChunk(struct Jit* j) {
	size_t base = (j->used + CHUNK - 1) & ~(size_t) (CHUNK - 1);
	j->hot = base;
	j->cold = base + CHUNK - CHUNK_COLD;
	j->chunkEnd = base + CHUNK;
	j->used = j->chunkEnd;
}

// Whether a block ends with a branch that can go back to it or before (a loop the backend counts the
// times round of)
static bool goesBack(const struct Block* b) {
	if (!b->delay || b->count < 2) return false;
	uint32_t pc = b->pc + 4 * (uint32_t) (b->count - 2), instr = b->words[b->count - 2];
	int op = instr >> 26;
	return op != 0x00 && op != 0x02 && op != 0x03 && pc + 4 + ((uint32_t) (int32_t) (int16_t) instr << 2) <= pc;
}

static struct Block* compileBlock(struct Psx* p, struct Jit* j, uint32_t pc, bool mayFlush) {
	struct Cpu* c = &p->cpu;
	j->hint = c->r;
	if (j->blockCount == BLOCKS_MAX || j->used + 64 * 1024 > ARENA_SIZE || j->faults > FAULTS / 2) {
		if (!mayFlush) return NULL;
		jitFlush(p);
	}
	struct Block* b = &j->blocks[j->blockCount];
	b->pc = pc;
	b->count = 0;
	b->delay = false;
	b->link[0] = b->link[1] = NULL;
	b->uncached = romUncached(pc);
	// (the Fast mode runs the BIOS ROM's code on Exact's timing: its CD loader needs it)
	b->fast = fastMode(p) && !(b->uncached && p->mode == MODE_FAST);
	b->balanced = b->fast && p->mode == MODE_BALANCED;
	b->dead = false;
	b->exitSite[0] = b->exitSite[1] = NULL;
	b->inHead = -1;
	b->idle = false;
	b->loopTicks = 0;
	b->compiledAt = p->cycles;
	for (uint32_t a = pc; b->count < BLOCK_MAX - 1; a += 4) {
		if (!(b->uncached ? romUncached(a) : fetchable(a)) || (a != pc && special(p, a))) break;
		uint32_t instr = fetchWord(p, a);
		b->words[b->count++] = instr;
		if (kind(instr) == 2) {
			// The delay slot comes along unless it's a branch too.
			uint32_t d = a + 4;
			if ((b->uncached ? romUncached(d) : fetchable(d)) && !special(p, d) && kind(fetchWord(p, d)) != 2) {
				b->words[b->count++] = fetchWord(p, d);
				b->delay = true;
			}
			break;
		}
	}
	if (!b->count) return NULL;
	b->lines = ((pc + 4 * b->count - 4) >> 4) - (pc >> 4) + 1;
	b->idle = b->idleCompiled = IDLE_LOOPS && idleLoop(b);
	for (int i = 0; i < b->lines; i++) {
		// A line the cache doesn't hold as the block has it yet gets a generation that can't match
		b->gen[i] = c->icacheGen[((pc >> 4) + i) & 255] - !lineHeld(c, b, i);
	}

	static const int order[3] = { CAREFUL, GENERIC, CLEAN };
	for (int o = b->fast ? 1 : 0; o < (b->fast ? 2 : 3); o++) {
		int version = order[o];
		if (SPLIT_COLD && b->fast) {
			// The code that runs to the chunk's hot part, the rest to its cold part (a new chunk if full)
			uint8_t *start, *end, *hotEnd;
			for (int tries = 0;; tries++) {
				if (!j->chunkEnd) newChunk(j);
				start = j->arena + j->hot;
				end = backendCompile(j, b, version, start, j->arena + j->chunkEnd - CHUNK_COLD, j->arena + j->cold, j->arena + j->chunkEnd, &hotEnd);
				if (end) break;
				if (tries || j->used + 64 * 1024 > ARENA_SIZE) {
					if (mayFlush) jitFlush(p);
					return NULL;
				}
				newChunk(j);
			}
			backendFlush(start, hotEnd);
			backendFlush(j->arena + j->cold, end);
			faultsCommit(j);
			j->hot = (size_t) (hotEnd - j->arena + 15) & ~(size_t) 15;
			j->cold = (size_t) (end - j->arena + 15) & ~(size_t) 15;
			b->body[version] = start;
			b->end[version] = hotEnd;
			if (jitCompiled) jitCompiled(b->pc, b->count, b->words, start, hotEnd, b->at[version]);
			continue;
		}
		uint8_t* start = j->arena + j->used;
		uint8_t* hotEnd;
		uint8_t* end = backendCompile(j, b, version, start, j->arena + ARENA_SIZE, NULL, NULL, &hotEnd);
		if (!end) {
			if (mayFlush) jitFlush(p);
			return NULL;
		}
		backendFlush(start, end);
		faultsCommit(j);
		j->used = (size_t) (end - j->arena + 15) & ~(size_t) 15;
		b->body[version] = start;
		b->end[version] = end;
		if (jitCompiled) jitCompiled(b->pc, b->count, b->words, start, end, b->at[version]);
	}
	if (b->fast) {
		// One version for all three; its RAM pages say when it's written
		for (int v = 0; v < 3; v++) {
			b->body[v] = b->body[GENERIC];
			b->end[v] = b->end[GENERIC];
			memcpy(b->at[v], b->at[GENERIC], sizeof b->at[v]);
		}
		uint32_t phys = pc & 0x1FFFFFFF;
		if (phys < 0x800000) markCode(p, b);
	}
	// Checked only when the cache holds its first line as compiled
	b->checked = c->icacheChanges - !lineHeld(c, b, 0);
	if (b->idleCompiled || (b->fast && goesBack(b))) {
		if (j->roundCount == j->roundSize) {
			int size = j->roundSize ? 2 * j->roundSize : 1024;
			int32_t* rounds = realloc(j->rounds, (size_t) size * sizeof *rounds);
			if (rounds) j->rounds = rounds, j->roundSize = size;
		}
		if (j->roundCount < j->roundSize) j->rounds[j->roundCount++] = j->blockCount;
	}
	j->blockCount++;
	return b;
}

static uint8_t* enterAt(struct Psx* p, struct Jit* j, uint32_t pc);
static void retire(struct Psx* p, struct Jit* j, struct Block* b);
static bool staleCached(struct Psx* p, struct Jit* j);
static bool touchStale(struct Psx* p, struct Jit* j, uint32_t pc, uint32_t end);

// The dispatcher's way into a block whose first line changed: see enterAt.
uint8_t* jitEnterMiss(struct Psx* p, uint32_t pc) {
	return enterAt(p, p->jit, pc);
}

// A block's line k, from its instruction i on, isn't as its last check found it (memory holds the
// state, the limit check passed): on (1) when the cache still holds what the block was compiled
// from; otherwise instruction i's fetch fills the line as the interpreter's would, and the block goes
// on from there in its careful version, or the interpreter finishes the instruction when the cache
// now holds other code.
uint8_t* jitLineMiss(struct Psx* p, struct Block* b, int k, int i) {
	struct Cpu* c = &p->cpu;
	struct Jit* j = p->jit;
	if (lineCurrent(c, b, k)) return (uint8_t*) 1;
	uint32_t pc = b->pc + 4 * i;
	if (!cached(c, pc)) cpuFetch(p, pc);
	if (lineCurrent(c, b, k)) return b->body[CAREFUL] + b->at[CAREFUL][i];
	cpuStep(p);
	return cpuIrqPending(p) ? j->leave : j->dispatch;
}

// A block's end found its link to the block at pc missing or out of date (memory holds the state,
// the limit check passed): as the dispatcher would go on, and the link is the table's block.
// The Fast mode: the link at slot jumps straight to t from now on, until t is thrown out.
static void linkDirect(struct Jit* j, struct Block** slot, struct Block* t) {
	if ((uint8_t*) slot < (uint8_t*) j->blocks || (uint8_t*) slot >= (uint8_t*) (j->blocks + j->blockCount)) return;
	int i = (int) (((uint8_t*) slot - (uint8_t*) j->blocks) / sizeof *j->blocks);
	struct Block* b = &j->blocks[i];
	int s = (int) (slot - b->link);
	if (!b->exitSite[s] || !t->fast || t->dead) return;
	backendPatchJump(b->exitSite[s], t->body[GENERIC]);
	b->inNext[s] = t->inHead;
	t->inHead = i * 2 + s;
}

uint8_t* jitLink(struct Psx* p, struct Block** slot, uint32_t pc) {
	struct Jit* j = p->jit;
	struct Block* t = j->table[(pc >> 2) & (TABLE_SIZE - 1)];
	if ((!t || t->pc != pc) && (!(fetchable(pc) || romUncached(pc)) || special(p, pc))) return j->leave;
	uint8_t* to = enterAt(p, j, pc);
	t = j->table[(pc >> 2) & (TABLE_SIZE - 1)];
	if (t && t->pc == pc) {
		*slot = t;
		linkDirect(j, slot, t);
	}
	return to;
}

static bool cleanState(struct Cpu* c) {
	uint64_t absorb[4];
	memcpy(absorb, c->absorb, sizeof absorb);
	return c->ldReg == NO_LOAD && !(absorb[0] | absorb[1] | absorb[2] | absorb[3]);
}

// Where the recompiled code goes on at the start of the instruction at pc (memory holds the state,
// the limit check passed): the instruction's fetch fills its line if it misses, as the interpreter's
// would; then the block from pc runs if the cache holds its first line as compiled, or else the
// interpreter finishes the instruction (its fetch now hits) and the dispatcher goes on. Nothing
// else runs between the fetch and the instruction. A delay slot is the interpreter's.
static uint8_t* enterAt(struct Psx* p, struct Jit* j, uint32_t pc) {
	struct Cpu* c = &p->cpu;
	if (!c->branched) {
		if (!romUncached(pc) && !cached(c, pc) && !fastMode(p)) cpuFetch(p, pc);
		struct Block** slot = &j->table[(pc >> 2) & (TABLE_SIZE - 1)];
		struct Block* b = *slot;
		if (!b || b->pc != pc || (b->checked != c->icacheChanges && !lineCurrent(c, b, 0))) {
			struct Block* n = compileBlock(p, j, pc, false);
			if (n) {
				// (a block at another address that had the slot can't be found any more when its RAM is written)
				if (b && b->pc != pc && b->fast && !b->dead) retire(p, j, b);
				*slot = b = n;
			} else if (fastMode(p) && (j->blockCount == BLOCKS_MAX || j->used + 64 * 1024 > ARENA_SIZE)) {
				// The arena is full: on through the dispatcher, which empties it, rather than the
				// interpreter, whose timing isn't the Fast and Balanced modes'
				return j->leave;
			}
		}
		if (b && b->pc == pc && (b->checked == c->icacheChanges || lineCurrent(c, b, 0))) {
			b->checked = c->icacheChanges;
			return b->body[cleanState(c)];
		}
	}
	cpuStep(p);
	return cpuIrqPending(p) ? j->leave : j->dispatch;
}

// The fast map's faults: the slow way for the access at site.
static void faultsCommit(struct Jit* j) {
	for (int i = 0; i < j->pendingCount && j->faultSite; i++) {
		uint32_t key = (uint32_t) (j->pending[i].site - j->arena) + 1, h = (key * 2654435761u) >> 12;
		while (j->faultSite[h & (FAULTS - 1)]) h++;
		j->faultSite[h & (FAULTS - 1)] = key;
		j->faultStub[h & (FAULTS - 1)] = (uint32_t) (j->pending[i].stub - j->arena);
		j->faults++;
	}
	j->pendingCount = 0;
}

#if FASTMEM
static const uint32_t fastSegments[3] = { 0x00000000, 0x80000000, 0xA0000000 };
static struct Jit* faultJit;
static struct sigaction faultOld[2];
static bool faultInstalled;

static uint8_t* faultStubAt(struct Jit* j, const uint8_t* site) {
	uint32_t key = (uint32_t) (site - j->arena) + 1, h = (key * 2654435761u) >> 12;
	for (; j->faultSite[h & (FAULTS - 1)]; h++) {
		if (j->faultSite[h & (FAULTS - 1)] == key) return j->arena + j->faultStub[h & (FAULTS - 1)];
	}
	return NULL;
}

// A recompiled access that faulted (a device's register, or a write to the BIOS) becomes a branch to
// its slow way, which runs at once; any other fault is whoever's was before.
static void fastFault(int sig, siginfo_t* info, void* context) {
	ucontext_t* uc = context;
	struct Jit* j = faultJit;
	uint8_t* pc = (uint8_t*) uc->uc_mcontext.pc;
	if (j && pc >= j->arena && pc < j->arena + ARENA_SIZE) {
		uint8_t* to = faultStubAt(j, pc);
		if (to) {
			uint32_t b = 0x14000000 | ((uint32_t) ((to - pc) >> 2) & 0x3FFFFFF);
			memcpy(pc, &b, 4);
			__builtin___clear_cache((char*) pc, (char*) pc + 4);
			return;
		}
	}
	struct sigaction* old = &faultOld[sig == SIGBUS];
	if ((old->sa_flags & SA_SIGINFO) && old->sa_sigaction) {
		old->sa_sigaction(sig, info, context);
	} else if (!(old->sa_flags & SA_SIGINFO) && old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN) {
		old->sa_handler(sig);
	} else {
		signal(sig, SIG_DFL);
	}
}

// RAM at each segment's start, mirrored to 8 MB.
static bool fastMapRam(struct Psx* p, struct Jit* j) {
	for (int s = 0; s < 3; s++) {
		for (uint32_t o = 0; o < RAM_MAX; o += p->ramMask + 1) {
			if (mmap(j->fast + fastSegments[s] + o, p->ramMask + 1, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, p->memFd, (off_t) offsetof(struct Psx, ram)) == MAP_FAILED) return false;
		}
	}
	memset(j->fastCode, 0, RAM_MAX >> CODE_SHIFT);
	return true;
}

static void fastFree(struct Jit* j) {
	if (faultJit == j) {
		faultJit = NULL;
		// Restore each handler only while it is ours. A frontend can replace either
		// one independently, and our code can be unloaded immediately after this.
		const int signals[2] = { SIGSEGV, SIGBUS };
		for (int i = 0; faultInstalled && i < 2; i++) {
			struct sigaction now;
			if (!sigaction(signals[i], NULL, &now) && (now.sa_flags & SA_SIGINFO) && now.sa_sigaction == fastFault) {
				sigaction(signals[i], &faultOld[i], NULL);
			}
		}
		faultInstalled = false;
	}
	if (j->fastCode) munmap(j->fastCode, FAST_CODE + FAST_SPACE);
	free(j->faultSite);
	free(j->faultStub);
	j->fast = j->fastCode = NULL;
	j->faultSite = j->faultStub = NULL;
}

static struct sigaction fastAction(void) {
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = fastFault;
	sa.sa_flags = SA_SIGINFO | SA_NODEFER;
	sigemptyset(&sa.sa_mask);
	return sa;
}

// A frontend can set its own SIGSEGV or SIGBUS handler after the game has loaded (some SDL builds do
// as RetroArch starts them), and it would then get the faults the recompiled code makes on purpose.
// Each frame takes both back while they aren't ours, and passes whatever isn't ours to that handler.
static void fastClaim(struct Jit* j) {
	if (!faultInstalled || faultJit != j) return;
	const int signals[2] = { SIGSEGV, SIGBUS };
	for (int i = 0; i < 2; i++) {
		struct sigaction now;
		if (sigaction(signals[i], NULL, &now) || ((now.sa_flags & SA_SIGINFO) && now.sa_sigaction == fastFault)) continue;
		struct sigaction sa = fastAction();
		if (!sigaction(signals[i], &sa, NULL)) faultOld[i] = now;
	}
}

static void fastCreate(struct Psx* p, struct Jit* j) {
	if (p->memFd < 0) return;
	uint8_t* m = mmap(NULL, FAST_CODE + FAST_SPACE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (m == MAP_FAILED) return;
	j->fastCode = m;
	j->fast = m + FAST_CODE;
	j->faultSite = calloc(FAULTS, sizeof *j->faultSite);
	j->faultStub = calloc(FAULTS, sizeof *j->faultStub);
	bool ok = j->faultSite && j->faultStub && !mprotect(j->fastCode, FAST_CODE, PROT_READ | PROT_WRITE) && fastMapRam(p, j);
	for (int s = 0; s < 3 && ok; s++) {
		ok = (s == 2 || mmap(j->fast + fastSegments[s] + 0x1F800000, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, p->memFd, (off_t) offsetof(struct Psx, scratch)) != MAP_FAILED) &&
		     mmap(j->fast + fastSegments[s] + 0x1FC00000, BIOS_SIZE, PROT_READ, MAP_SHARED | MAP_FIXED, p->memFd, (off_t) offsetof(struct Psx, bios)) != MAP_FAILED;
	}
	if (!ok) {
		fastFree(j);
		return;
	}
	if (!faultInstalled) {
		struct sigaction sa = fastAction();
		if (!sigaction(SIGSEGV, &sa, &faultOld[0])) {
			faultInstalled = !sigaction(SIGBUS, &sa, &faultOld[1]);
			if (!faultInstalled) sigaction(SIGSEGV, &faultOld[0], NULL);
		}
	}
	if (!faultInstalled) {
		fastFree(j);
		return;
	}
	faultJit = j;
}
#endif

// RAM's pages: KUSEG, KSEG0 or KSEG1 below 8 MB, mirrored every 2 MB unless it's 8 MB.
static void ramPages(struct Psx* p, struct Jit* j) {
	for (int i = 0; j->pages && i < PAGES; i++) {
		int seg = i >> 9;
		bool ram = (seg == 0 || seg == 4 || seg == 5) && (i & 0x1FF) < 8;
		j->pages[i] = ram ? ((int64_t) (i & (p->ramMask >> 20)) << 20) - ((int64_t) i << 20) : 0x80000000 - ((int64_t) i << 20) - ((int64_t) 1 << 40);
	}
	j->ramMask = p->ramMask;
}

void jitRamSize(struct Psx* p) {
	struct Jit* j = p->jit;
	if (!j) return;
	jitFlush(p);
	ramPages(p, j);
#if FASTMEM
	if (j->fast && !fastMapRam(p, j)) fastFree(j);
#endif
}

bool jitCreate(struct Psx* p) {
	struct Jit* j = calloc(1, sizeof *j);
	if (!j) return false;
	j->clock = 100;
	j->arena = mmap(NULL, ARENA_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	j->pages = calloc(PAGES + TABLE_SIZE, sizeof *j->pages);
	j->table = j->pages ? (struct Block**) (j->pages + PAGES) : NULL;
	ramPages(p, j);
	j->blocks = calloc(BLOCKS_MAX, sizeof *j->blocks);
	j->code = calloc(TABLE_SIZE / 64, sizeof *j->code);
	// The GTE's commands take a fixed time each; finding it out here leaves the GTE as psxReset
	// starts it anyway.
	for (int i = 0; i < 64; i++) {
		j->gteCost[i] = (int8_t) GTE_Instruction(0x4A000000 | i);
	}
	GTE_Power();
#if FASTMEM
	if (j->arena != MAP_FAILED && j->code) fastCreate(p, j);
#endif
	if (j->arena != MAP_FAILED && j->table && j->blocks) {
		backendStubs(p, j);
		backendFlush(j->arena, j->arena + j->used);
	}
	if (j->arena == MAP_FAILED || !j->table || !j->blocks || !j->code) {
#if FASTMEM
		fastFree(j);
#endif
		if (j->arena != MAP_FAILED) munmap(j->arena, ARENA_SIZE);
		free(j->pages);
		free(j->code);
		free(j->blocks);
		free(j);
		return false;
	}
	p->jit = j;
	return true;
}

void jitFree(struct Psx* p) {
	struct Jit* j = p->jit;
	if (!j) return;
#if FASTMEM
	fastFree(j);
#endif
	munmap(j->arena, ARENA_SIZE);
	free(j->pages);
	free(j->code);
	free(j->blocks);
	free(j->rounds);
	free(j);
	p->jit = NULL;
}

void jitClaimFaults(struct Psx* p) {
#if FASTMEM
	if (p->jit) fastClaim(p->jit);
#else
	(void) p;
#endif
}

// Each block's times round start again from 0, an idle loop turned off is on again, and the loops last
// seen going round are forgotten, as are where the last run stopped in a block (it starts from a block of
// its own) and the lines keepCached left in the cache (the blocks run linked again): what follows
// depends only on the state.
void jitForgetLoops(struct Psx* p) {
	struct Jit* j = p->jit;
	if (!j) return;
	memset(j->loops, 0, sizeof j->loops);
	j->idleBlock = NULL;
	j->resumeBlock = NULL;
	for (int i = 0; i < j->roundCount; i++) {
		struct Block* b = &j->blocks[j->rounds[i]];
		b->loopTicks = 0;
		b->idle = b->idleCompiled;
	}
	memset(j->staleLine, 0, sizeof j->staleLine);
	j->staleUntil = j->staleCheck = 0;
}

void jitFlush(struct Psx* p) {
	struct Jit* j = p->jit;
	if (!j) return;
	memset(j->table, 0, TABLE_SIZE * sizeof *j->table);
	memset(p->codePage, 0, sizeof p->codePage);
	memset(j->code, 0, TABLE_SIZE / 8);
	if (j->fastCode) memset(j->fastCode, 0, RAM_MAX >> CODE_SHIFT);
	if (j->faultSite) memset(j->faultSite, 0, FAULTS * sizeof *j->faultSite);
	j->faults = 0;
	j->blockCount = 0;
	j->roundCount = 0;
	j->resumeBlock = NULL;
	j->idleBlock = NULL;
	memset(j->loops, 0, sizeof j->loops);
	j->stats[5]++;
	backendStubs(p, j);
	backendFlush(j->arena, j->arena + j->used);
}

bool jitRun(struct Psx* p, int64_t until) {
	struct Jit* j = p->jit;
	struct Cpu* c = &p->cpu;
	if (j->clock != p->cpuClock || j->pgxp != PGXP_GetModes()) {
		jitFlush(p);
		j->clock = p->cpuClock;
		j->pgxp = PGXP_GetModes();
	}
	uint32_t pc = c->pc;
	// (and while the caches are isolated, for which the blocks' stores don't look)
	if (p->watch || p->pcRing || !(c->biu & 0x800) || (c->sr & 0x10000) || !(fetchable(pc) || romUncached(pc)) || special(p, pc)) {
		return false;
	}
	// While replaced code may still be cached, a block at a time (see touchStale)
	bool stepping = j->staleUntil && staleCached(p, j);
	struct Block* r = j->resumeBlock;
	j->resumeBlock = NULL;
	// (its line's check comes after the limit's, so the line still has to be as compiled)
	if (r && pc == r->pc + 4 * (uint32_t) j->resumeIndex && c->icacheChanges == j->resumeChanges &&
	    lineCurrent(c, r, (pc >> 4) - (r->pc >> 4))) {
		if (stepping) {
			if (!touchStale(p, j, pc, r->pc + 4 * (uint32_t) r->count)) return false;
			until = p->cycles + 1;
		}
		j->stats[0]++;
		j->enter(p, until, r->body[CAREFUL] + r->at[CAREFUL][j->resumeIndex]);
		return true;
	}
	struct Block** slot = &j->table[(pc >> 2) & (TABLE_SIZE - 1)];
	struct Block* b = *slot;
	if (!b || b->pc != pc) {
		struct Block* old = b;
		b = compileBlock(p, j, pc, true);
		if (!b) return false;
		if (old && old->pc != pc && old->fast && !old->dead && *slot == old) retire(p, j, old);
		*slot = b;
		j->stats[2]++;
	}
	if (stepping) {
		if (!touchStale(p, j, pc, b->pc + 4 * (uint32_t) b->count)) return false;
		until = p->cycles + 1;
	}
	j->stats[0]++;
	if (b->checked == c->icacheChanges || lineCurrent(c, b, 0)) {
		b->checked = c->icacheChanges;
		j->enter(p, until, b->body[cleanState(c)]);
	} else {
		// The first line isn't as compiled: a fill, or new code
		j->stats[3]++;
		uint8_t* to = enterAt(p, j, pc);
		if (to != j->dispatch && to != j->leave) j->enter(p, until, to);
	}
	return true;
}

// For profiling: the guest instruction whose code holds address and its block's version (GENERIC,
// CLEAN or CAREFUL); 0 when it isn't recompiled code, 1 for the shared code.
void (*jitCompiled)(uint32_t pc, int count, const uint32_t* words, const uint8_t* start, const uint8_t* end,
                    const uint16_t* at);

uint32_t jitDescribe(struct Psx* p, const void* address, uint32_t* instr, int* version) {
	struct Jit* j = p->jit;
	const uint8_t* a = address;
	if (!j || a < j->arena || a >= j->arena + ARENA_SIZE) return 0;
	for (int i = 0; i < j->blockCount; i++) {
		struct Block* b = &j->blocks[i];
		for (int v = 0; v < 3; v++) {
			if (a >= b->body[v] && a < b->end[v]) {
				int w = 0;
				while (w + 1 < b->count && a >= b->body[v] + b->at[v][w + 1]) w++;
				*instr = b->words[w];
				*version = v;
				return b->pc + 4 * w;
			}
		}
	}
	*instr = 0;
	return 1;
}

static bool ramFast(const struct Block* b) {
	return b && b->fast && !b->uncached && (b->pc & 0x1FFFFFFF) < 0x800000;
}

// A Fast block that's gone (its RAM written, or its table slot another block's): the blocks linked to
// it go through the dispatcher again, and its own links find it out of date.
static void retire(struct Psx* p, struct Jit* j, struct Block* b) {
	b->dead = true;
	for (int32_t in = b->inHead; in >= 0; in = j->blocks[in >> 1].inNext[in & 1]) {
		backendUnpatchJump(j->blocks[in >> 1].exitSite[in & 1]);
	}
	b->inHead = -1;
	b->checked = p->cpu.icacheChanges - 1;
	b->gen[0] ^= 0x80000000;
	if (j->resumeBlock == b) j->resumeBlock = NULL;
}

// A store replaced code of a Fast block that ran just now: the instruction cache holds its lines as
// they were (the CPU goes on running them until something else takes their place or the cache is
// flushed), and the recompiled code stops at once: until none of those lines is cached it runs a block
// at a time, each block's fetches taking their lines' places in the cache (touchStale), and the
// interpreter runs code from a line that's still cached, as the CPU would.
static void keepCached(struct Psx* p, struct Jit* j, struct Block* b) {
	struct Cpu* c = &p->cpu;
	uint32_t end = b->pc + 4 * (uint32_t) b->count;
	for (uint32_t line = b->pc & ~15u; line < end; line += 16) {
		unsigned i = (line >> 4) & 255;
		if (j->staleUntil > p->cycles && j->staleLine[i] == line && cached(c, line)) continue;
		for (int w = 0; w < 4; w++) {
			uint32_t a = line + 4 * (uint32_t) w, word;
			if (a >= b->pc && a < end) word = b->words[(a - b->pc) >> 2];
			else memcpy(&word, p->ram + (a & p->ramMask & ~3u), 4);
			c->icache[i * 4 + w].tag = a;
			c->icache[i * 4 + w].data = word;
		}
		c->icacheGen[i]++;
		c->icacheChanges++;
		j->staleLine[i] = line;
	}
	j->staleUntil = p->cycles + 10 * 33868800;
	j->staleCheck = 0;
	psxSchedule(p, p->cycles);
}

// Whether a line keepCached put in the cache is still there (looked at now and then).
static bool staleCached(struct Psx* p, struct Jit* j) {
	if (j->staleUntil <= p->cycles) return false;
	if (p->cycles < j->staleCheck) return true;
	j->staleCheck = p->cycles + 2048;
	for (int i = 0; i < 256; i++) {
		if (j->staleLine[i] && cached(&p->cpu, j->staleLine[i])) return true;
		j->staleLine[i] = 0;
	}
	j->staleUntil = 0;
	return false;
}

// A block from pc to end is about to run while lines keepCached put in the cache may still be there:
// false when one of them holds other code than the block's (the interpreter runs it, from the cache).
// Otherwise its fetches fill those of its lines that would take a stale line's place, as the
// interpreter's would, so the stale line is gone; the cache's other lines are left as they are (the
// Fast and Balanced modes' blocks don't follow the cache), and so is the timing.
static bool touchStale(struct Psx* p, struct Jit* j, uint32_t pc, uint32_t end) {
	struct Cpu* c = &p->cpu;
	if (pc >= 0xA0000000) return true;
	for (uint32_t line = pc & ~15u; line < end; line += 16) {
		unsigned i = (line >> 4) & 255;
		uint32_t stale = j->staleLine[i];
		if (!stale) continue;
		if (cached(c, stale)) {
			uint32_t phys = line & 0x1FFFFFFF;
			const uint8_t* memory = phys < 0x800000 ? p->ram + (phys & p->ramMask) : p->bios + (phys & (BIOS_SIZE - 1));
			int first = line == (pc & ~15u) ? (int) ((pc >> 2) & 3) : 0;
			if (stale == line) {
				// The block's own line: it runs as compiled when the words it fetches are cached as they are in
				// memory (the store replaced others), and the line stays
				int last = end - line >= 16 ? 4 : (int) ((end - line) >> 2);
				for (int w = first; w < last; w++) {
					uint32_t word;
					memcpy(&word, memory + 4 * w, 4);
					if (c->icache[i * 4 + (unsigned) w].tag != line + 4 * (uint32_t) w || c->icache[i * 4 + (unsigned) w].data != word) return false;
				}
				continue;
			}
			for (int w = 0; w < 4; w++) {
				c->icache[i * 4 + (unsigned) w].tag = line | (uint32_t) w << 2 | (w < first ? 2 : 0);
				if (w >= first) memcpy(&c->icache[i * 4 + (unsigned) w].data, memory + 4 * w, 4);
			}
			c->icacheGen[i]++;
			c->icacheChanges++;
		}
		j->staleLine[i] = 0;
	}
	return true;
}

// The Fast mode: RAM at offset was written, and its piece of RAM holds recompiled code. The blocks
// holding the written word are gone: their table slots are cleared, and their links and the
// dispatcher find them out of date.
void jitInvalidate(struct Psx* p, uint32_t offset) {
	enum { PIECE = 1 << (CODE_SHIFT - 2) };
	struct Jit* j = p->jit;
	uint32_t word = (offset & p->ramMask) >> 2;
	if (!j) {
		setCodePiece(p, word / PIECE, 0);
		return;
	}
	if (!(j->code[word >> 6] >> (word & 63) & 1)) return;
	uint32_t back = 0, ahead = 1;
	for (uint32_t d = 0; d < BLOCK_MAX; d++) {
		struct Block** slot = &j->table[(word - d) & (TABLE_SIZE - 1)];
		struct Block* b = *slot;
		if (!ramFast(b) || d >= (uint32_t) b->count) continue;
		if (d > back) back = d;
		if (b->count - d > ahead) ahead = b->count - d;
		if (!p->dmaWriting && !p->replayed && p->cycles - b->compiledAt < 33868800 / 10 && (p->cpu.biu & 0x800) && b->pc < 0xA0000000) {
			keepCached(p, j, b);
		}
		retire(p, j, b);
		*slot = NULL;
	}
	// The words the dead blocks held, less those other blocks still hold
	for (uint32_t w = word - back; w != word + ahead; w++) {
		uint32_t i = w & (TABLE_SIZE - 1);
		j->code[i >> 6] &= ~((uint64_t) 1 << (i & 63));
	}
	for (uint32_t w = word - back - (BLOCK_MAX - 1); w != word + ahead; w++) {
		struct Block* b = j->table[w & (TABLE_SIZE - 1)];
		if (ramFast(b)) markCode(p, b);
	}
	for (uint32_t w = (word - back) & ~(PIECE - 1); w != ((word + ahead - 1) | (PIECE - 1)) + 1; w += PIECE) {
		uint32_t i = w & (TABLE_SIZE - 1);
		if (!(j->code[i >> 6] >> (i & 63) & (~(uint64_t) 0 >> (64 - PIECE)))) setCodePiece(p, i / PIECE, 0);
	}
	if (j->resumeBlock && j->resumeBlock->dead) j->resumeBlock = NULL;
}

// For psxrun: the recompiled code (path.bin) and where each block's versions are in it (path.txt).
void jitDump(struct Psx* p, const char* path) {
	struct Jit* j = p->jit;
	if (!j) return;
	char name[512];
	snprintf(name, sizeof name, "%s.bin", path);
	FILE* f = fopen(name, "wb");
	if (!f) return;
	fwrite(j->arena, 1, j->used, f);
	fclose(f);
	snprintf(name, sizeof name, "%s.txt", path);
	f = fopen(name, "w");
	if (!f) return;
	for (int i = 0; i < j->blockCount; i++) {
		struct Block* b = &j->blocks[i];
		for (int v = 0; v < 3; v++) {
			fprintf(f, "%08x %d %d %lx %lx\n", b->pc, b->count, v, (unsigned long) (b->body[v] - j->arena),
			        (unsigned long) (b->end[v] - j->arena));
		}
	}
	fclose(f);
}

// For psxrun: what the recompiler did.
void jitStats(struct Psx* p, uint64_t* out) {
	struct Jit* j = p->jit;
	for (int i = 0; i < 6; i++) out[i] = j ? j->stats[i] : 0;
}
