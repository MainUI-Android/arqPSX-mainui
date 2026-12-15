/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "psx.h"

// The three root counters. Counting, matching and the sync modes follow Mednafen's timer.c
// (Copyright (C) 2011-2016 Mednafen Team, GPL-2.0-or-later).

// Timer 2 stands still in sync modes 0 and 3 (with sync on); in 1 and 2 it runs as with sync off.
static inline bool stopped2(uint32_t mode) {
	return (mode & 1) && ((mode & 6) == 0 || (mode & 6) == 6);
}

// A timer's IRQ: bit 10 of its mode is the line, low while it asks. Pulsed (bit 7 off), it drops for a
// moment and is back high when read; toggled (bit 7 on), it flips at each event, and the IRQ comes
// as it goes low: every other event.
static void raise(struct Psx* p, int i) {
	struct Timer* t = &p->timer[i];
	if (t->mode & 0x80) {
		t->mode ^= 0x400;
		if (t->mode & 0x400) return;
	} else {
		t->mode |= 0x400;
	}
	psxIrq(p, IRQ_TIMER0 + i);
}

static bool match(struct Psx* p, int i) {
	struct Timer* t = &p->timer[i];
	bool exact = false;
	t->mode |= 0x800;
	if (t->mode & 8) {
		t->counter %= t->target > 1 ? t->target : 1;
	}
	if ((t->mode & 0x10) && !t->irqDone) {
		exact = t->counter == 0 || t->counter == t->target;
		t->irqDone = true;
		raise(p, i);
	}
	return exact;
}

static bool overflow(struct Psx* p, int i) {
	struct Timer* t = &p->timer[i];
	bool exact = false;
	t->mode |= 0x1000;
	t->counter &= 0xFFFF;
	if ((t->mode & 0x20) && !t->irqDone) {
		exact = t->counter == 0;
		t->irqDone = true;
		raise(p, i);
	}
	return exact;
}

static void clock(struct Psx* p, int i, uint32_t clocks) {
	struct Timer* t = &p->timer[i];
	if (t->counting <= 0) {
		clocks = 0;
	}
	if (i == 2) {
		t->div8 += clocks;
		uint32_t d8 = t->div8 >> 3;
		t->div8 &= 7;
		if (t->mode & 0x200) {
			clocks = d8;
		}
		if (stopped2(t->mode)) {
			clocks = 0;
		}
	}
	if ((t->mode & 8) && t->target == 0 && t->counter == 0) {
		match(p, i);
	} else if (clocks) {
		uint32_t before = t->counter;
		bool exact = false;
		t->counter += clocks;
		if (t->mode & 0x40) {
			t->irqDone = false;
		}
		if ((before < t->target && t->counter >= t->target) || t->counter >= t->target + 0x10000) {
			exact |= match(p, i);
		}
		if (t->counter >= 0x10000) {
			exact |= overflow(p, i);
		}
		if ((t->mode & 0x40) && !exact) {
			t->irqDone = false;
		}
	}
}

static int64_t nextEvent(struct Psx* p) {
	int64_t next = 1 << 20;
	for (int i = 0; i < 3; i++) {
		struct Timer* t = &p->timer[i];
		if (!(t->mode & 0x30)) {
			continue;
		}
		if ((t->mode & 8) && t->counter == 0 && t->target == 0 && !t->irqDone) {
			next = 1;
			continue;
		}
		if ((i < 2 && (t->mode & 0x100)) || t->counting <= 0 || (i == 2 && stopped2(t->mode))) {
			continue;
		}
		uint32_t target = (t->mode & 0x18) && t->counter < t->target ? t->target : 0x10000;
		int64_t clocks = target - t->counter;
		if (i == 2 && (t->mode & 0x200)) {
			clocks = clocks * 8 - t->div8;
		}
		if (clocks < next) {
			next = clocks;
		}
	}
	return next;
}

// Cycles until a timer counting the system clock reaches its target or wraps, whether or not it
// raises an IRQ then: the time between can be counted in one step.
static int64_t dueIn(struct Psx* p) {
	int64_t due = 1 << 20;
	for (int i = 0; i < 3; i++) {
		struct Timer* t = &p->timer[i];
		if ((t->mode & 8) && t->target == 0) return 0;
		if ((i < 2 && (t->mode & 0x100)) || t->counting <= 0 || (i == 2 && stopped2(t->mode))) continue;
		int64_t clocks = (t->counter < t->target ? t->target : 0x10000) - t->counter;
		if (i == 2 && (t->mode & 0x200)) clocks = clocks * 8 - t->div8;
		if (clocks < due) due = clocks;
	}
	return due;
}

static void plan(struct Psx* p) {
	int64_t next = nextEvent(p);
	p->timersDue = p->cycles + dueIn(p);
	p->timersEvent = p->cycles + next;
	p->timersQuiet = next == 1 << 20;
	psxSchedule(p, p->timersEvent);
}

void timersRun(struct Psx* p) {
	uint32_t elapsed = (uint32_t) (p->cycles - p->timersAt);
	p->timersAt = p->cycles;
	// Before timersDue no counter reaches its target or wraps, so they only count, unless a sync mode
	// on the system clock has changed one since
	if (p->cycles < p->timersDue && (p->timer[0].mode & 0x101) != 1 && (p->timer[1].mode & 0x101) != 1) {
		for (int i = 0; i < 3; i++) {
			struct Timer* t = &p->timer[i];
			if ((i < 2 && (t->mode & 0x100)) || t->counting <= 0) continue;
			uint32_t clocks = elapsed;
			if (i == 2) {
				t->div8 += clocks;
				uint32_t d8 = t->div8 >> 3;
				t->div8 &= 7;
				if (t->mode & 0x200) clocks = d8;
				if (stopped2(t->mode)) clocks = 0;
			}
			if (clocks) {
				t->counter += clocks;
				if (t->mode & 0x40) t->irqDone = false;
			}
		}
		if (p->timersQuiet) p->timersEvent = p->cycles + (1 << 20);
		psxSchedule(p, p->timersEvent);
		return;
	}
	for (int i = 0; i < 3; i++) {
		if (!(p->timer[i].mode & 0x100) || i == 2) {
			clock(p, i, elapsed);
		}
	}
	plan(p);
}

void timersDots(struct Psx* p, uint32_t dots) {
	if (p->timer[0].mode & 0x100) {
		clock(p, 0, dots);
	}
}

void timersHblank(struct Psx* p) {
	if (p->timer[1].mode & 0x100) {
		clock(p, 1, 1);
	}
}

// Timer 0's sync modes follow the hblank the way timer 1's follow the vblank (Mednafen does only the
// reset mode for timer 0; ps1-tests timers shows the other three on hardware).
static void syncTo(struct Psx* p, int i, bool was, bool in) {
	struct Timer* t = &p->timer[i];
	switch (t->mode & 7) {
	case 1:
		t->counting = !in;
		break;
	case 3:
		if (was && !in) {
			t->counter = 0;
			if (t->counter == t->target) match(p, i);
		}
		break;
	case 5:
		t->counting = in;
		if (was && !in) {
			t->counter = 0;
			if (t->counter == t->target) match(p, i);
		}
		break;
	case 7:
		if (t->counting == -1) {
			if (!was && in) t->counting = 0;
		} else if (t->counting == 0) {
			if (was && !in) t->counting = 1;
		}
		break;
	}
}

// (only a sync mode needs the timers caught up first; the rest count the time between in one step)
void timersHretrace(struct Psx* p, bool in) {
	if (p->timer[0].mode & 1) {
		timersRun(p);
		syncTo(p, 0, p->hretrace, in);
	}
	p->hretrace = in;
}

void timersVblank(struct Psx* p, bool in) {
	if (p->timer[1].mode & 1) {
		timersRun(p);
		syncTo(p, 1, p->vblank, in);
	}
	p->vblank = in;
}

// After a state is put back (the cycle count already checked): each timer's registers to the bits
// they keep (the counter's 16, so that the cycles to its target or its wrap aren't negative),
// counting one of its three ways, the eighths of timer 2's divider under 8, and the cycle
// the timers counted to not after the CPU's.
__attribute__((cold)) void timersLoaded(struct Psx* p) {
	for (int i = 0; i < 3; i++) {
		struct Timer* t = &p->timer[i];
		t->counter &= 0xFFFF;
		t->mode &= 0x1FFF;
		t->target &= 0xFFFF;
		t->div8 &= 7;
		t->counting = (int) stateClamp(t->counting, -1, 1);
		STATE_BOOLS(&t->irqDone);
	}
	stateCycle(&p->timersAt, p->cycles, 0);
}

uint32_t timerRead(struct Psx* p, uint32_t address) {
	int i = address >> 4 & 3;
	if (i == 3) {
		return 0;
	}
	if (p->mode == MODE_FAST && i == 1 && !(address & 0xC) && (p->timer[1].mode & 0x100)) gpuPollSkip(p, 1);
	gpuPoll(p);
	timersRun(p);
	struct Timer* t = &p->timer[i];
	switch (address & 0xC) {
	case 0: return t->counter;
	case 4: {
		uint32_t v = t->mode;
		t->mode &= ~0x1000u;
		if (t->counter != t->target) {
			t->mode &= ~0x800u;
		}
		return v;
	}
	case 8: return t->target;
	}
	return 0;
}

void timerWrite(struct Psx* p, uint32_t address, uint32_t value) {
	int i = address >> 4 & 3;
	if (i == 3) {
		return;
	}
	gpuRun(p);
	p->gpu.nextAt = 0;
	timersRun(p);
	struct Timer* t = &p->timer[i];
	switch (address & 0xC) {
	case 0:
		t->irqDone = false;
		t->counter = value & 0xFFFF;
		break;
	case 4:
		// (a mode write puts the IRQ line back high)
		t->mode = (value & 0x3FF) | (t->mode & 0x1800) | 0x400;
		t->irqDone = false;
		t->counter = 0;
		t->counting = 1;
		if (i < 2) {
			bool in = i == 0 ? p->hretrace : p->vblank;
			switch (t->mode & 7) {
			case 1: t->counting = !in; break;
			case 5: t->counting = in; break;
			case 7: t->counting = -1; break;
			}
		}
		break;
	case 8:
		t->target = value & 0xFFFF;
		break;
	}
	if (t->counter == t->target) {
		match(p, i);
	}
	plan(p);
}
