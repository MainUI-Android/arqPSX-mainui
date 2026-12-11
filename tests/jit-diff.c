/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
// The recompiler against the interpreter: random MIPS programs run from the same state under both (the Exact
// mode, whose timing the recompiler matches), in chunks of cycles of random lengths, and the registers, the
// instruction cache, the cycle count, RAM and the scratchpad compared after each chunk. The programs include
// self-modifying code, the cache isolated for a store, exceptions in delay slots, the GTE and reads of I/O.
//
// Build: cmake --build build --target jit-diff-test
// Run:   build/jit-diff-test [trials [first seed]]   (DIFF_FINE=n: chunks of one cycle, n of them; DIFF_SWEEP=n:
//        the first cycle, up to n, where the two part; DIFF_VERBOSE=1 lists what differs)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "psx.h"

enum { NO_LOAD = 34, PROG = 0x80010000, DATA = 0x80020000, HANDLER = 0x80000080, MAX_WORDS = 192 };

static uint64_t rngState;
static uint32_t rnd(void) {
	rngState ^= rngState << 13;
	rngState ^= rngState >> 7;
	rngState ^= rngState << 17;
	return (uint32_t) (rngState >> 16);
}
static uint32_t below(uint32_t n) {
	return rnd() % n;
}

// Registers the programs compute with, and the base registers they address through
static int work(void) {
	return 1 + (int) below(15);
}
static const int bases[] = { 24, 25, 19, 23, 21 };

enum { R_PROG = 22, R_IO = 20 };

static uint32_t rtype(int fn, int rs, int rt, int rd, int sa) {
	return (uint32_t) rs << 21 | (uint32_t) rt << 16 | (uint32_t) rd << 11 | (uint32_t) sa << 6 | (uint32_t) fn;
}
static uint32_t itype(int op, int rs, int rt, uint32_t imm) {
	return (uint32_t) op << 26 | (uint32_t) rs << 21 | (uint32_t) rt << 16 | (imm & 0xFFFF);
}

static uint32_t immediate(void) {
	switch (below(6)) {
	case 0: return below(16);
	case 1: return 0xFFFF - below(16);
	case 2: return 0x7FFF;
	case 3: return 0x8000;
	default: return rnd() & 0xFFFF;
	}
}

// One instruction (or a short sequence the rest of the program relies on) at word i of n
static int gen(uint32_t* w, int i, int n) {
	int rd = work(), rs = work(), rt = work();
	uint32_t k = below(100);
	if (k < 22) {
		static const int fns[] = { 0x00, 0x02, 0x03, 0x04, 0x06, 0x07, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2A, 0x2B };
		w[i] = rtype(fns[below(16)], rs, rt, rd, (int) below(32));
	} else if (k < 38) {
		static const int ops[] = { 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F };
		w[i] = itype(ops[below(8)], rs, rt, immediate());
	} else if (k < 44) {
		static const int fns[] = { 0x18, 0x19, 0x1A, 0x1B, 0x10, 0x11, 0x12, 0x13 };
		int fn = fns[below(8)];
		w[i] = rtype(fn, rs, rt, rd, 0);
	} else if (k < 62) {
		// loads and stores: through a base register, mostly aligned and in range
		static const int ops[] = { 0x20, 0x21, 0x23, 0x24, 0x25, 0x28, 0x29, 0x2B, 0x23, 0x2B };
		int op = ops[below(10)], width = (op == 0x23 || op == 0x2B) ? 4 : (op == 0x21 || op == 0x25 || op == 0x29) ? 2 : 1;
		int base = bases[below(5)];
		uint32_t off = below(0x100) * (uint32_t) width;
		if (!below(30)) off += 1;
		if (!below(40)) off = rnd() & 0x7FFF;
		w[i] = itype(op, base, rt, off);
	} else if (k < 66) {
		// self-modifying code: a store into the program (a random word, or a nop)
		w[i] = itype(0x2B, R_PROG, rt, below((uint32_t) n) * 4);
	} else if (k < 70) {
		static const int ops[] = { 0x22, 0x26, 0x2A, 0x2E };
		w[i] = itype(ops[below(4)], bases[below(5)], rt, below(0x100));
	} else if (k < 76 && i + 3 < n) {
		// a branch forward over up to three instructions
		static const int ops[] = { 0x04, 0x05, 0x06, 0x07, 0x01 };
		int op = ops[below(5)];
		uint32_t off = 1 + below((uint32_t) (n - i - 2) < 6 ? (uint32_t) (n - i - 2) : 6);
		int link = op == 0x01 ? (int[]) { 0, 1, 0x10, 0x11 }[below(4)] : rt;
		w[i] = itype(op, rs, op == 0x01 ? link : rt, off);
	} else if (k < 79 && i + 3 < n) {
		uint32_t off = 1 + below(3);
		w[i] = (uint32_t) (below(2) ? 0x02 : 0x03) << 26 | (((PROG >> 2) + (uint32_t) i + 1 + off) & 0x3FFFFFF);
	} else if (k < 82 && i + 5 < n) {
		// jr/jalr to a place in the program
		uint32_t target = PROG + 4 * (uint32_t) (i + 4 + (int) below((uint32_t) (n - i - 4)));
		w[i] = itype(0x0F, 0, rs, target >> 16);
		w[i + 1] = itype(0x0D, rs, rs, target & 0xFFFF);
		w[i + 2] = below(2) ? rtype(0x08, rs, 0, 0, 0) : rtype(0x09, rs, 0, 31, 0);
		return 3;
	} else if (k < 85) {
		// the GTE (usable: the programs start with its coprocessor enabled)
		uint32_t sel = below(5);
		if (sel == 0) w[i] = (uint32_t) 0x12 << 26 | 0x02000000 | (rnd() & 0x1FFFFFF);
		else w[i] = (uint32_t) 0x12 << 26 | (uint32_t) (int[]) { 0, 2, 4, 6 }[below(4)] << 21 | (uint32_t) rt << 16 | below(32) << 11;
	} else if (k < 88) {
		// coprocessor 0: moves from it (and to it, but not the status or cause register)
		int r = (int[]) { 3, 5, 6, 7, 8, 9, 11, 13, 14, 15 }[below(10)];
		w[i] = (uint32_t) 0x10 << 26 | (uint32_t) (below(3) ? 0 : 4) << 21 | (uint32_t) rt << 16 | (uint32_t) r << 11;
		if ((w[i] >> 21 & 31) == 4 && (r == 13 || r == 12 || r == 14)) w[i] = 0;
	} else if (k < 89) {
		w[i] = below(2) ? 0x0000000C : 0x0000000D;  // syscall, break
	} else if (k < 91 && i + 6 < n) {
		// the cache isolated for a store (a BIOS memcpy to RAM does this), then back
		w[i] = itype(0x0F, 0, 8, 1);                 // lui $t0, 1
		w[i + 1] = (uint32_t) 0x10 << 26 | 4 << 21 | 8 << 16 | 12 << 11;  // mtc0 $t0, $12
		w[i + 2] = itype(0x2B, bases[below(5)], work(), below(0x40) * 4);
		w[i + 3] = itype(0x23, bases[below(5)], work(), below(0x40) * 4);
		w[i + 4] = (uint32_t) 0x10 << 26 | 4 << 21 | 0 << 16 | 12 << 11;  // mtc0 $zero, $12
		return 5;
	} else if (k < 93) {
		w[i] = itype(0x23, R_IO, rt, (int[]) { 0x70, 0x74, 0x100, 0x104, 0x108, 0x110, 0x114, 0x118 }[below(8)]);
	} else {
		w[i] = 0;  // nop
	}
	return 1;
}

struct Snap {
	struct Cpu cpu;
	int64_t cycles;
	uint8_t ram[0x40000];
	uint8_t scratch[1024];
	uint32_t iStat, iMask;
};

static uint64_t totals[6];

static uint64_t hashSnap(const struct Snap* s) {
	uint64_t h = 1469598103934665603ull;
	const uint8_t* parts[2] = { (const uint8_t*) s->cpu.r, s->ram };
	size_t sizes[2] = { 34 * 4, sizeof s->ram };
	for (int i = 0; i < 2; i++) {
		for (size_t j = 0; j < sizes[i]; j++) h = (h ^ parts[i][j]) * 1099511628211ull;
	}
	uint64_t more[] = { s->cpu.pc, s->cpu.next, s->cpu.ldReg, (uint64_t) s->cycles, s->cpu.sr, s->cpu.cause, s->cpu.epc, s->iStat,
	                    s->cpu.absorbWhich, s->cpu.readFudge, s->cpu.branched };
	for (size_t i = 0; i < sizeof more / sizeof *more; i++) h = (h ^ more[i]) * 1099511628211ull;
	// (absorb[32] to [34] are where a load that isn't in flight commits; nothing reads them)
	for (int i = 0; i < 32; i++) h = (h ^ s->cpu.absorb[i]) * 1099511628211ull;
	return h;
}

static int fine;            // DIFF_FINE: chunks of one cycle, to find where the two first part
static int64_t sweepUntil;  // DIFF_SWEEP: one chunk of exactly this many cycles

// Runs the program for `chunks` chunks of cycles; each chunk's hash into hashes, the last one's state into last
static void run(const uint32_t* prog, int n, uint32_t seed, int jit, int64_t total, int chunks, int stop, uint64_t* hashes, struct Snap* last) {
	setenv("PSX_JIT", jit ? "1" : "0", 1);
	static int runs;
	runs++;
	struct Psx* p = psxCreate();
	if (!p || (jit && !p->jit)) {
		fprintf(stdout, "no recompiler (trial run %d): psx %p\n", runs, (void*) p);
		fflush(stdout);
		exit(2);
	}
	psxReset(p);
	busWrite32(p, 0xFFFE0130, 0x800);
	memcpy(p->ram + (PROG & 0x1FFFFF), prog, (size_t) n * 4);
	static const uint32_t handler[] = {
		0x401A7000,  // mfc0 $k0, $14
		0x00000000,
		0x275A0004,  // addiu $k0, $k0, 4
		0x03400008,  // jr $k0
		0x42000010,  // rfe
	};
	memcpy(p->ram + (HANDLER & 0x1FFFFF), handler, sizeof handler);
	struct Cpu* c = &p->cpu;
	rngState = (uint64_t) seed * 0x9E3779B97F4A7C15ull + 12345;
	for (int r = 1; r <= 15; r++) c->r[r] = below(4) ? rnd() * 7919u : below(64);
	c->r[19] = 0x00020000;
	c->r[20] = 0x1F801000;
	c->r[21] = 0x9F800000;
	c->r[22] = PROG;
	c->r[23] = 0x1F800000;
	c->r[24] = DATA;
	c->r[25] = 0xA0020000;
	c->sr = 0x40000000;  // COP2 usable, the vectors in RAM
	c->pc = PROG;
	c->next = PROG + 4;
	for (int ch = 0; ch < stop; ch++) {
		int64_t until = p->cycles + (sweepUntil ? sweepUntil : fine ? 1 : 1 + (int64_t) (rnd() % (uint32_t) (total / chunks * 2)));
		cpuRun(p, until);
		static struct Snap s;
		s.cpu = *c;
		s.cycles = p->cycles;
		memcpy(s.ram, p->ram, sizeof s.ram);
		memcpy(s.scratch, p->scratch, sizeof s.scratch);
		s.iStat = p->iStat;
		s.iMask = p->iMask;
		hashes[ch] = hashSnap(&s);
		if (last && ch == stop - 1) *last = s;
	}
	if (jit) {
		uint64_t st[6];
		jitStats(p, st);
		for (int i = 0; i < 6; i++) totals[i] += st[i];
	}
	jitFree(p);  // (psxDestroy leaves the recompiler to its owner)
	psxDestroy(p);
}

static const char* compare(const struct Snap* a, const struct Snap* b) {
	static char what[96];
	if (a->cycles != b->cycles) return "cycles";
	for (int r = 0; r < 34; r++) {  // (r[34] is where a load that isn't in flight commits)
		if (a->cpu.r[r] != b->cpu.r[r]) {
			snprintf(what, sizeof what, "r%d: %08x vs %08x", r, a->cpu.r[r], b->cpu.r[r]);
			return what;
		}
	}
	if (a->cpu.pc != b->cpu.pc) return "pc";
	if (a->cpu.next != b->cpu.next) return "next";
	if (a->cpu.ldReg != b->cpu.ldReg) return "ldReg";
	if (a->cpu.ldValue != b->cpu.ldValue && a->cpu.ldReg != NO_LOAD) return "ldValue";
	if (memcmp(a->cpu.absorb, b->cpu.absorb, 32)) return "absorb";
	if (a->cpu.absorbWhich != b->cpu.absorbWhich) return "absorbWhich";
	if (a->cpu.readFudge != b->cpu.readFudge) return "readFudge";
	if (a->cpu.branched != b->cpu.branched) return "branched";
	if (a->cpu.sr != b->cpu.sr || a->cpu.cause != b->cpu.cause || a->cpu.epc != b->cpu.epc || a->cpu.badVaddr != b->cpu.badVaddr) return "cop0";
	if (memcmp(a->cpu.cop0, b->cpu.cop0, sizeof a->cpu.cop0)) return "cop0 array";
	if (a->cpu.muldivDone != b->cpu.muldivDone) return "muldivDone";
	if (a->cpu.gteDone != b->cpu.gteDone) return "gteDone";
	if (memcmp(a->cpu.icache, b->cpu.icache, sizeof a->cpu.icache)) return "icache";
	if (memcmp(a->ram, b->ram, sizeof a->ram)) {
		for (unsigned i = 0; i < sizeof a->ram; i++) {
			if (a->ram[i] != b->ram[i]) {
				snprintf(what, sizeof what, "ram[%05x]: %02x vs %02x", i, a->ram[i], b->ram[i]);
				return what;
			}
		}
	}
	if (memcmp(a->scratch, b->scratch, sizeof a->scratch)) return "scratchpad";
	if (a->iStat != b->iStat || a->iMask != b->iMask) return "interrupt state";
	return NULL;
}

int main(int argc, char** argv) {
	int trials = argc > 1 ? atoi(argv[1]) : 200;
	uint32_t first = argc > 2 ? (uint32_t) strtoul(argv[2], NULL, 0) : 1;
	setenv("PSX_MODE", "exact", 0);  // (PSX_MODE=balanced or fast with 0 frames to compare: just the times and a run that finishes)
	setenv("PSX_GPU_THREAD", "0", 1);
	static uint32_t prog[MAX_WORDS];
	static struct Snap a, b;
	static uint64_t ha[4096], hb[4096];
	fine = getenv("DIFF_FINE") != NULL;
	int bad = 0;
	for (int t = 0; t < trials; t++) {
		uint32_t seed = first + (uint32_t) t;
		rngState = (uint64_t) seed * 0x2545F4914F6CDD1Dull + 99;
		int n = 24 + (int) below(MAX_WORDS - 24);
		memset(prog, 0, sizeof prog);
		for (int i = 0; i < n - 2;) i += gen(prog, i, n);
		prog[n - 2] = (uint32_t) 0x02 << 26 | ((PROG >> 2) & 0x3FFFFFF);  // j PROG
		prog[n - 1] = 0;
		int chunks = fine ? atoi(getenv("DIFF_FINE")) : 1 + (int) below(6);
		int64_t total = 200 + (int64_t) below(4000);
		if (getenv("DIFF_SWEEP")) {
			// The shortest run that ends with the two apart: where they first part, to the cycle
			for (sweepUntil = 1; sweepUntil <= atoi(getenv("DIFF_SWEEP")); sweepUntil++) {
				run(prog, n, seed, 0, total, 1, 1, ha, &a);
				run(prog, n, seed, 1, total, 1, 1, hb, &b);
				if (getenv("DIFF_TRACE") && sweepUntil + 25 > atoi(getenv("DIFF_SWEEP"))) {
					printf("  %lld: pc %08x vs %08x, next %08x vs %08x, branched %d vs %d, inDelay %d vs %d, cycles %lld vs %lld\n", (long long) sweepUntil, a.cpu.pc,
					       b.cpu.pc, a.cpu.next, b.cpu.next, a.cpu.branched, b.cpu.branched, a.cpu.inDelay, b.cpu.inDelay, (long long) a.cycles, (long long) b.cycles);
				}
				if (ha[0] == hb[0]) continue;
				const char* why = compare(&a, &b);
				for (int i = 0; i < 1024; i++) {
					if (memcmp(&a.cpu.icache[i], &b.cpu.icache[i], sizeof a.cpu.icache[i])) printf("  icache[%d] (pc %08x) tag %08x data %08x vs tag %08x data %08x\n", i, i * 4, a.cpu.icache[i].tag, a.cpu.icache[i].data, b.cpu.icache[i].tag, b.cpu.icache[i].data);
					if (!memcmp(&a.cpu.icache[i], &b.cpu.icache[i], sizeof a.cpu.icache[i])) continue;
					uint32_t at = a.cpu.icache[i].tag & 0x3FFFF;
					printf("  ram[%05x]: %08x vs %08x\n", at, *(uint32_t*) &a.ram[at & ~3u], *(uint32_t*) &b.ram[at & ~3u]);
				}
				printf("seed %u: first apart after %lld cycles: %s (pc %08x vs %08x, cycles %lld vs %lld)\n", seed, (long long) sweepUntil,
				       why ? why : "(not in the fields compared)", a.cpu.pc, b.cpu.pc, (long long) a.cycles, (long long) b.cycles);
				bad++;
				break;
			}
			sweepUntil = 0;
			continue;
		}
		run(prog, n, seed, 0, total, chunks, chunks, ha, NULL);
		run(prog, n, seed, 1, total, chunks, chunks, hb, NULL);
		for (int ch = 0; ch < chunks; ch++) {
			if (ha[ch] == hb[ch]) continue;
			// Again to the chunk that differs, to say how
			run(prog, n, seed, 0, total, chunks, ch + 1, ha, &a);
			run(prog, n, seed, 1, total, chunks, ch + 1, hb, &b);
			bool again = ha[ch] != hb[ch];
			const char* why = compare(&a, &b);
			if (!why && !again) why = "(not repeatable: the first run's state is not the second's)";
			printf("MISMATCH seed %u chunk %d/%d (%d words): %s (pc %08x vs %08x, cycles %lld vs %lld)\n", seed, ch, chunks, n,
			       why ? why : "(not in the fields compared)", a.cpu.pc, b.cpu.pc, (long long) a.cycles, (long long) b.cycles);
			if (getenv("DIFF_VERBOSE")) {
				for (int r = 0; r < 34; r++) {
					if (a.cpu.r[r] != b.cpu.r[r]) printf("  r%d %08x vs %08x\n", r, a.cpu.r[r], b.cpu.r[r]);
				}
				for (unsigned r = 0; r < 32; r++) {
					if (a.cpu.absorb[r] != b.cpu.absorb[r]) printf("  absorb[%u] %u vs %u\n", r, (unsigned) a.cpu.absorb[r], (unsigned) b.cpu.absorb[r]);
				}
				printf("  absorbWhich %u vs %u, readFudge %u vs %u\n", (unsigned) a.cpu.absorbWhich, (unsigned) b.cpu.absorbWhich, (unsigned) a.cpu.readFudge, (unsigned) b.cpu.readFudge);
				printf("  ldReg %d vs %d, sr %08x vs %08x, cause %08x vs %08x, epc %08x vs %08x\n", a.cpu.ldReg, b.cpu.ldReg, a.cpu.sr, b.cpu.sr,
				       a.cpu.cause, b.cpu.cause, a.cpu.epc, b.cpu.epc);
				for (int i = 0; i < n; i++) printf("  %08x: %08x%s\n", PROG + 4 * i, prog[i], PROG + 4 * i == a.cpu.pc ? "  <- interpreter" : PROG + 4 * i == b.cpu.pc ? "  <- recompiler" : "");
			}
			bad++;
			break;
		}
	}
	printf("recompiler: %llu entries, %llu blocks compiled, %llu stale\n", (unsigned long long) totals[0], (unsigned long long) totals[2], (unsigned long long) totals[3]);
	printf("jit-diff: %d trials, %d mismatches\n", trials, bad);
	return bad ? 1 : 0;
}
