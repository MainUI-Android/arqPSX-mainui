/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef JIT_INTERNAL_H
#define JIT_INTERNAL_H

// What the recompiler's front end (jit.c) and its backends (jit/<arch>/backend.c) share.
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "psx.h"
#if defined(__aarch64__) && defined(__linux__)
#include <signal.h>
#include <ucontext.h>
#define FASTMEM 1
#else
#define FASTMEM 0
#endif
#include "pgxp/pgxp_main.h"

// What the host's backend has: the Fast and Balanced modes' code, idle loops' way back calling
// jitIdle, and the Fast blocks' cold paths kept apart from their bodies.
#if defined(__aarch64__)
enum { FAST_JIT = 1, IDLE_LOOPS = 1, SPLIT_COLD = 1 };
#else
enum { FAST_JIT = 1, IDLE_LOOPS = 0, SPLIT_COLD = 0 };
#endif

enum { PAGES = 4096, ARENA_SIZE = (sizeof(void*) == 4 ? 32 : 64) << 20, BLOCK_MAX = 32, BLOCKS_MAX = 1 << 18, TABLE_SIZE = 1 << 21, NO_LOAD = 34, DYNAMIC = -1 };
enum { GENERIC, CLEAN, CAREFUL };

struct Block {
	uint32_t pc;
	int count, lines;
	bool delay;  // it ends with a branch and its delay slot
	bool uncached;  // in the BIOS ROM through KSEG1: no lines, every fetch from the bus
	bool fast;      // the Fast or Balanced mode's: one version, from memory, gone when its RAM is written
	bool balanced;  // (the Balanced mode's)
	bool dead;      // its RAM was written (the Fast mode)
	uint32_t gen[BLOCK_MAX / 4 + 2];
	uint32_t words[BLOCK_MAX];
	uint32_t checked;  // cpu.icacheChanges when its lines were last found unchanged
	uint8_t* body[3];  // GENERIC, CLEAN, CAREFUL
	uint8_t* end[3];
	uint16_t at[3][BLOCK_MAX];  // each instruction's code, from body
	struct Block* link[2];  // the blocks it last went on to: the branch's target (or its end), and its end
	// The Fast mode: each link's jump straight to its block once linked (NULL: none), and the links
	// that jump straight here (block index * 2 + link, through inNext; -1 ends)
	uint8_t* exitSite[2];
	int32_t inHead, inNext[2];
	// The Fast mode's idle loop (idleLoop): its loads' base registers and offsets; off once one reads
	// something that changes between events
	bool idle;
	bool idleCompiled;  // idle as the block was compiled (jitForgetLoops turns it back on)
	uint8_t idleLoads;
	uint32_t loopTicks;  // the Fast mode: times its branch went back (jitLoop looks every 64)
	int64_t compiledAt;  // the cycle it was compiled at
	int8_t idleBase[4];
	int16_t idleImm[4];
};

struct Jit {
	uint8_t* arena;
	size_t used;
	void (*enter)(struct Psx*, int64_t, uint8_t*);
	uint8_t* leave;     // stores the cycle count and returns
	uint8_t* dispatch;  // on to the block at cpu.pc, or out
	uint8_t* dispatchPc;  // the same with cpu.pc in the first argument register (AArch64)
	// Cache lines whose code a store replaced right after it ran: the instruction cache still has the
	// old code (it's put there), and until none of them is cached any more (or ten seconds are up) the
	// blocks run one at a time, each taking its lines' places in the cache, and the interpreter runs
	// code a line still holds the old words of
	uint32_t staleLine[256];
	int64_t staleUntil, staleCheck;
	size_t hot, cold, chunkEnd;  // the chunk Fast blocks go to (SPLIT_COLD): its hot and cold parts' next code, its end
	uint8_t* dispatchJr;  // a Fast block's jump to a register: the target in it, cpu.pc and cpu.next as they were (AArch64)
	int64_t* pages;  // for each 1 MB page, what an address in it adds to make its RAM offset (negative when it isn't RAM); then the block table
	struct Block** table;
	uint64_t* code;  // a bit for each RAM word the Fast mode's blocks came from
	struct Block* blocks;
	int blockCount;
	uint64_t stats[6];  // entries, declined, compiled, stale, uncached, flushes
	int8_t gteCost[64];  // each GTE command's cycles
	int clock;  // the CPU clock (percent) the blocks were compiled for
	uint32_t ramMask;  // the RAM's (2 or 8 MB, less one)
	uint32_t pgxp;  // the PGXP modes they were compiled for
	// Where a block last left near the limit: it goes on from there in its careful version, so the
	// places it stops at don't each get a block of their own
	struct Block* resumeBlock;
	// While a block compiles, the guest registers as it's about to run with them (a guess at where
	// its loads and stores go)
	const uint32_t* hint;
	int32_t resumeIndex;
	uint32_t resumeChanges;
	// The idle loop last seen going round: its cycle count then, and psxEvents' count
	struct Block* idleBlock;
	// The Fast mode's waiting loops (jitLoop): what a loop's branch back last saw, by block
	struct LoopSeen {
		struct Block* block;
		uint32_t pc, events, io, regs[36], stack[32];
		int64_t at;
	} loops[16];
	int64_t idleCycles;
	uint32_t idleEvents;
	// The blocks whose times round or idle loop the run can change (the AArch64 Fast mode's): those
	// jitForgetLoops puts back, by index
	int32_t* rounds;
	int roundCount, roundSize;
	// The Fast mode's map of the guest's memory (FASTMEM): its 4 GB at fast, RAM (and its mirrors)
	// and the BIOS (read only) in KUSEG, KSEG0 and KSEG1, the scratchpad's page in KUSEG and KSEG0,
	// nothing else; and before it fastCode, a byte for each 256 physical addresses, set where codePage
	// is (a store there goes the slow way). An access that
	// faults (a device's register) has its instruction made a branch to its slow way: faultSite and
	// faultStub hold where each access and its way are (arena offsets + 1, hashed), and pending
	// those of the block being compiled until it's done.
	uint8_t* fast;
	uint8_t* fastCode;
	uint32_t* faultSite;
	uint32_t* faultStub;
	uint32_t faults;
	struct { uint8_t* site; uint8_t* stub; } pending[2 * BLOCK_MAX];
	int pendingCount;
};

enum { FAST_CODE = 0x20000000 >> CODE_SHIFT, FAULTS = 1 << 20 };
#define FAST_SPACE ((size_t) 1 << 32)


// What the compiler knows of the interpreter's state at a point in a block.
struct State {
	int8_t absorb[32];  // each register's ReadAbsorb, or -1 when only memory has it
	int8_t aw;          // absorbWhich, or -1: memory's, with awOr still to be ORed in
	uint8_t awOr;
	bool awDirty;       // aw is known and memory doesn't have it yet
	int8_t fudge;       // readFudge, or -1: memory's
	bool fudgeDirty;
	int cycles;         // cycles the count doesn't have yet
};

struct Compile;

// A memory instruction's way to the scratchpad when its address isn't RAM, compiled after the
// block's end: from site (where the state was start) back to where its RAM path goes on. With
// COLD_RAM the other way round: the scratchpad's way first, RAM's after the end (blockHint).
enum { COLD_STORE = 1, COLD_LOAD, COLD_LWC2, COLD_RAM = 8 };
struct Cold {
	uint8_t* site;
	uint8_t* back;
	int kind, pending;
	uint32_t instr;
	struct State start;
	bool immediate;
};

// An instruction's way to the interpreter when its fast path can't do it, compiled after the block's end.
struct Slow {
	uint8_t* sites[BLOCK_MAX * 2];
	uint8_t* faults[2];  // its accesses through the fast map (FASTMEM), which a fault sends here
	int count, faultCount, i;
	int cyclesAfter;  // the fast path's cycles still to come after the instruction
	bool after;
	bool commit;  // the interpreter leaves the load in flight that the fast path wrote at once
	struct State before;
	struct Cold cold;
	uint8_t* back;
};

// The front end's (jit.c).
int kind(uint32_t instr);
int leavesLoad(uint32_t instr);
int written(uint32_t instr);
void jitLoop(struct Psx* p, struct Block* b);
void jitIdle(struct Psx* p, struct Block* b, int64_t limit);
uint8_t* jitEnterMiss(struct Psx* p, uint32_t pc);
uint8_t* jitLineMiss(struct Psx* p, struct Block* b, int k, int i);
uint8_t* jitLink(struct Psx* p, struct Block** slot, uint32_t pc);

// The compiler's state as each instruction leaves it (jit-compile.h).
bool lateBranch(struct Block* b, const bool* inl, int i, int pending);
bool flagBranch(struct Block* b, const bool* inl, int i);
void stUses(struct Compile* k, int reg);
void stCommit(struct Compile* k, int reg);
int stBeginRead(struct Compile* k);
void stAfterWait(struct Compile* k);
void stFlush(struct Compile* k);
void stKnown(struct Compile* k, uint32_t instr);
uint32_t writes(uint32_t instr);

// The backend's part: a block's code, the shared stubs, the code made visible to the CPU's
// instruction fetch, and a block's exit made a jump to another and back.
uint8_t* backendCompile(struct Jit* j, struct Block* b, int version, uint8_t* start, uint8_t* end, uint8_t* cold, uint8_t* coldEnd, uint8_t** hotEnd);
void backendStubs(struct Psx* p, struct Jit* j);
void backendFlush(uint8_t* start, uint8_t* end);
void backendPatchJump(uint8_t* site, uint8_t* to);
void backendUnpatchJump(uint8_t* site);

#endif
