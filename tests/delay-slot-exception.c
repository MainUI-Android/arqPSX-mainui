/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
// An exception on an instruction fetch reports whether that instruction is in a branch's delay slot (Cause's BD
// and EPC): a jump to an unaligned address faults on the target, which is not in a delay slot, though the delay
// slot just ran; a branch whose delay slot cannot be fetched faults in the slot, with EPC at the branch. Run in
// the interpreter and in the recompiler, which must agree with it.
//
// Build: cmake --build build --target delay-slot-exception-test
// Run:   build/delay-slot-exception-test
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "psx.h"

enum { PROG = 0x80010000, HANDLER = 0x80000080, EDGE = 0x807FFFFC, EXC_ADEL = 4, EXC_IBE = 6 };

static int failures, jit;
#define CHECK(test, ...) do { if (!(test)) { printf("FAIL (%s): ", jit ? "recompiler" : "interpreter"); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

static void place(struct Psx* p, uint32_t address, const uint32_t* words, int n) {
	memcpy(p->ram + (address & 0x1FFFFF), words, (size_t) n * 4);
}

// Runs the code at pc until it has taken an exception (the handler spins), with the registers set by `set`
static struct Cpu run(struct Psx* p, uint32_t pc, uint32_t (*regs)[2]) {
	struct Cpu* c = &p->cpu;
	for (int i = 0; regs && (*regs)[0]; i++, regs++) c->r[(*regs)[0]] = (*regs)[1];
	c->pc = pc;
	c->next = pc + 4;
	for (int i = 0; i < 100 && (c->pc & ~0xFu) != (HANDLER & ~0xFu); i++) cpuRun(p, p->cycles + 4);
	return *c;
}

static void check(void) {
	setenv("PSX_JIT", jit ? "1" : "0", 1);
	setenv("PSX_MODE", "exact", 1);
	setenv("PSX_GPU_THREAD", "0", 1);
	// A handler that spins
	static const uint32_t handler[] = { 0x08000020, 0 };  // j HANDLER
	// jr $t0 to an unaligned address, with an instruction in the delay slot, then the fetch of the target
	static const uint32_t jump[] = { 0x01000008, 0x24090001 };  // jr $t0; addiu $t1, $zero, 1
	// A branch at the last address before a region that cannot be fetched, its delay slot in that region
	static const uint32_t branch[] = { 0x10000010 };  // beq $zero, $zero, +16
	for (int which = 0; which < 2; which++) {
		struct Psx* p = psxCreate();
		if (!p) {
			printf("no machine\n");
			exit(2);
		}
		if (jit && !p->jit) {
			// (a host without a recompiler)
			printf("no recompiler: skipped\n");
			psxDestroy(p);
			return;
		}
		psxReset(p);
		busWrite32(p, 0xFFFE0130, 0x800);
		place(p, HANDLER, handler, 2);
		p->cpu.sr = 0x40000000;  // the vectors in RAM
		struct Cpu c;
		if (which == 0) {
			place(p, PROG, jump, 2);
			uint32_t regs[][2] = { { 8, PROG + 0x103 }, { 0, 0 } };
			c = run(p, PROG, regs);
			CHECK(c.pc >= HANDLER && c.pc < HANDLER + 16, "jump to an unaligned address: pc %08x", c.pc);
			CHECK((c.cause >> 2 & 31) == EXC_ADEL, "jump to an unaligned address: code %u", c.cause >> 2 & 31);
			CHECK(!(c.cause >> 31), "jump to an unaligned address: BD set (Cause %08x)", c.cause);
			CHECK(c.epc == PROG + 0x103, "jump to an unaligned address: EPC %08x, not the target %08x", c.epc, PROG + 0x103);
			CHECK(c.badVaddr == PROG + 0x103, "jump to an unaligned address: BadVAddr %08x", c.badVaddr);
			CHECK(c.r[9] == 1, "the delay slot ran");
		} else {
			place(p, EDGE, branch, 1);
			c = run(p, EDGE, NULL);
			CHECK(c.pc >= HANDLER && c.pc < HANDLER + 16, "delay slot unfetchable: pc %08x", c.pc);
			CHECK((c.cause >> 2 & 31) == EXC_IBE, "delay slot unfetchable: code %u", c.cause >> 2 & 31);
			CHECK(c.cause >> 31, "delay slot unfetchable: BD clear (Cause %08x)", c.cause);
			CHECK(c.epc == EDGE, "delay slot unfetchable: EPC %08x, not the branch %08x", c.epc, EDGE);
		}
		jitFree(p);
		psxDestroy(p);
	}
}

int main(void) {
	check();
	jit = 1;
	check();
	if (failures) {
		printf("delay-slot-exception: %d failures\n", failures);
		return 1;
	}
	printf("delay-slot-exception: ok\n");
	return 0;
}
