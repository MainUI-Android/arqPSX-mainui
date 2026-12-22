/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "kernel.h"

// The event of an exception the kernel doesn't handle (1000h) or of a syscall it doesn't know (4000h).
// After an exception's, the retail kernel calls A0(40), which just stops, but where a program can put a
// routine of its own: it goes on from the thread's registers as that leaves them. With none there, back to
// the kernel (syscallVerifier), which says which exception it was and stops.
void unhandledException(uint32_t class, uint32_t spec) {
	deliverEvent(class, spec);
	void (*routine)(void) = (void (*)(void)) tableA0[0x40];
	if (spec == 0x1000 && routine != biosUnresolved) {
		routine();
		returnFromException();
	}
}
