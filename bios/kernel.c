/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The kernel: its tables, events, threads, the exception handlers' chains, the root counters and the
 * heaps. What each call does follows the retail BIOS's behaviour as PCSX-Redux's OpenBIOS (MIT,
 * Copyright (c) 2019-2026 PCSX-Redux authors) documents it. */

#include "kernel.h"

struct JmpBuf* exceptionExit;
static uint32_t exceptionStack[0x600];
void* exceptionStackTop = exceptionStack + 0x600;
static struct JmpBuf defaultExit;

// ---- Heaps: the kernel's (for its tables) and the user's (InitHeap, malloc). Blocks lie one after
// another from the heap's start, each after a word with its size; free sets that word's bit 0 and
// FREE_END marks where the blocks end. A free block that fits is taken before anything after it is
// looked at: games write past their blocks, and free pointers malloc didn't give them.

#define FREE_END 0xfffffffeu

struct Heap {
	uint32_t* start;
	uint32_t* end;
	bool fresh;  // nothing allocated since InitHeap: what is at the start now is the game's data
};

static struct Heap kernelHeap, userHeap;
#define kernelArena ((void*)0xa000e000)
#define KERNEL_ARENA_SIZE 0x2000

static void heapInit(struct Heap* h, void* start, size_t size) {
	h->start = (uint32_t*) (((uintptr_t) start + 3) & ~3u);
	h->end = (uint32_t*) (((uintptr_t) start + size) & ~3u);
	h->fresh = true;
	if (h->start < h->end) *h->start = 0;
}

// Past the end of RAM: the words there are mirrors of the kernel's, so no heap word is kept there
static bool pastRam(uint32_t* p) {
	return ((uintptr_t) p & 0x1fffffff) >= (uint32_t) globals60.ramSize << 20;
}

static void heapEndAt(struct Heap* h, uint32_t* p) {
	if (p < h->end && !pastRam(p)) *p = FREE_END;
}

static void* heapAlloc(struct Heap* h, size_t n) {
	uint32_t need = n ? (uint32_t) ((n + 3) & ~3u) : 4;
	if (h->fresh && h->start < h->end) *h->start = FREE_END;
	h->fresh = false;
	for (uint32_t* p = h->start; p && p < h->end;) {
		uint32_t w = pastRam(p) ? FREE_END : *p;
		if (w == 0 || w == FREE_END) {
			// The end: the block goes here when the heap has room for it
			if ((uintptr_t) (h->end - p) * 4 < need + 4) return NULL;
			if (!pastRam(p)) *p = need;
			heapEndAt(h, p + 1 + need / 4);
			return p + 1;
		}
		uint32_t size = w & ~3u;
		uint32_t* next = p + 1 + size / 4;
		if (next > h->end || next <= p) return NULL;
		if (w & 1) {
			// Free blocks merged with the free ones after them, until it fits
			while (size < need && next < h->end && (*next & 1) && *next != FREE_END) {
				uint32_t more = *next & ~3u;
				uint32_t* after = next + 1 + more / 4;
				if (after > h->end || after <= next) break;
				size += 4 + more;
				next = after;
				*p = size | 1;
			}
			if (size >= need) {
				if (size - need >= 8) {
					*p = need;
					p[1 + need / 4] = (size - need - 4) | 1;
				} else {
					*p = size;
				}
				return p + 1;
			}
		}
		p = next;
	}
	return NULL;
}

static void heapFree(struct Heap* h, void* ptr) {
	uint32_t* p = (uint32_t*) ptr - 1;
	if (!ptr || ((uintptr_t) ptr & 3) || p < h->start || p >= h->end || pastRam(p)) return;
	*p |= 1;
}

void* kmalloc(size_t n) {
	return heapAlloc(&kernelHeap, n);
}

void kfree(void* p) {
	heapFree(&kernelHeap, p);
}

static void kernelInitHeap(void* start, size_t size) {
	heapInit(&kernelHeap, start, size);
}

void* malloc(size_t n) {
	return heapAlloc(&userHeap, n);
}

void free(void* p) {
	heapFree(&userHeap, p);
}

static void* calloc(size_t count, size_t size) {
	void* p = malloc(count * size);
	if (p) memset(p, 0, count * size);
	return p;
}

void initHeap(void* start, size_t size) {
	heapInit(&userHeap, start, size);
}

// ---- Events

void deliverEvent(uint32_t class, uint32_t spec) {
	struct EventInfo* e = globals.events;
	struct EventInfo* end = (struct EventInfo*) ((uint8_t*) e + globals.eventsSize);
	for (; e < end; e++) {
		if (e->flags != EVENT_ENABLED || e->class != class || e->spec != spec) continue;
		if (e->mode == EVENT_MODE_NO_CALLBACK) e->flags = EVENT_PENDING;
		else if (e->mode == EVENT_MODE_CALLBACK && e->handler) e->handler();
	}
}

// Publish both file-completion classes before invoking callbacks. A callback
// may close/reuse the FCB or register an event for its next transfer; that new
// event must not receive the completion that was already being delivered.
void deliverFileDone(uint32_t fd) {
 unsigned count=globals.eventsSize/sizeof(struct EventInfo);
 void (*callbacks[count ? count : 1])(void);
 unsigned used=0;
 for (unsigned i=0;i<count;i++) {
  struct EventInfo* e=&globals.events[i];
  if (e->flags!=EVENT_ENABLED || e->spec!=4 || (e->class!=fd && e->class!=0xf4000001)) continue;
  if (e->mode==EVENT_MODE_NO_CALLBACK) e->flags=EVENT_PENDING;
  else if (e->mode==EVENT_MODE_CALLBACK && e->handler) callbacks[used++]=e->handler;
 }
 for (unsigned i=0;i<used;i++) callbacks[i]();
}

void undeliverEvent(uint32_t class, uint32_t spec) {
	struct EventInfo* e = globals.events;
	struct EventInfo* end = (struct EventInfo*) ((uint8_t*) e + globals.eventsSize);
	for (; e < end; e++) {
		if (e->flags == EVENT_PENDING && e->class == class && e->spec == spec && e->mode == EVENT_MODE_NO_CALLBACK) e->flags = EVENT_ENABLED;
	}
}

static int freeEvent(void) {
	int count = (int) (globals.eventsSize / sizeof(struct EventInfo));
	for (int i = 0; i < count; i++) {
		if (globals.events[i].flags == EVENT_FREE) return i;
	}
	return -1;
}

uint32_t openEvent(uint32_t class, uint32_t spec, uint32_t mode, void (*handler)(void)) {
	int slot = freeEvent();
	if (slot < 0) return 0xffffffff;
	struct EventInfo* e = &globals.events[slot];
	e->class = class;
	e->spec = spec;
	e->mode = mode;
	e->flags = EVENT_DISABLED;
	e->handler = handler;
	return (uint32_t) slot | 0xf1000000;
}

// An event by its handle; a handle past the table's end gets a spare (some calls close stale handles)
static struct EventInfo* eventOf(uint32_t event) {
	static struct EventInfo spare;
	if ((event & 0xffff) >= globals.eventsSize / sizeof(struct EventInfo)) {
		memset(&spare, 0, sizeof spare);
		return &spare;
	}
	return &globals.events[event & 0xffff];
}

int closeEvent(uint32_t event) {
	eventOf(event)->flags = EVENT_FREE;
	return 1;
}

int enableEvent(uint32_t event) {
	struct EventInfo* e = eventOf(event);
	if (e->flags) e->flags = EVENT_ENABLED;
	return 1;
}

static int disableEvent(uint32_t event) {
	struct EventInfo* e = eventOf(event);
	if (e->flags) e->flags = EVENT_DISABLED;
	return 1;
}

int testEvent(uint32_t event) {
	struct EventInfo* e = eventOf(event);
	if (e->flags != EVENT_PENDING) return 0;
	e->flags = EVENT_ENABLED;
	return 1;
}

int waitEvent(uint32_t event) {
	volatile struct EventInfo* e = eventOf(event);
	if (e->flags == EVENT_PENDING) {
		e->flags = EVENT_ENABLED;
		return 1;
	}
	if (e->flags != EVENT_ENABLED) return 0;
	while (e->flags != EVENT_PENDING) {}
	e->flags = EVENT_ENABLED;
	return 1;
}

// ---- Threads

static int freeThread(void) {
	int count = (int) (globals.threadsSize / sizeof(struct Thread));
	for (int i = 0; i < count; i++) {
		if (globals.threads[i].flags == 0x1000) return i;
	}
	return -1;
}

static int openThread(uint32_t pc, uint32_t sp, uint32_t gp) {
	int slot = freeThread();
	if (slot < 0) return -1;
	struct Thread* t = &globals.threads[slot];
	t->flags = 0x4000;
	t->flags2 = 0x1000;
	t->regs.r[29] = t->regs.r[30] = sp;
	t->regs.returnPC = pc;
	t->regs.r[28] = gp;
	return slot | 0xff000000;
}

static int closeThread(int id) {
	globals.threads[id & 0xffff].flags = 0x1000;
	return 1;
}

static int changeThread(int id) {
	register uint32_t a0 __asm__("a0") = 3;
	register uint32_t a1 __asm__("a1") = (uint32_t) &globals.threads[id & 0xffff];
	register int v0 __asm__("v0");
	__asm__ volatile("syscall" : "=r"(v0) : "r"(a0), "r"(a1) : "memory");
	return v0;
}

// ---- The exception handlers' chains, by priority (0 first)

int sysEnqIntRP(int priority, struct HandlerInfo* h) {
	h->next = globals.handlers[priority].first;
	globals.handlers[priority].first = h;
	return 0;
}

struct HandlerInfo* sysDeqIntRP(int priority, struct HandlerInfo* h) {
	struct HandlerInfo** p = &globals.handlers[priority].first;
	while (*p && *p != h) p = &(*p)->next;
	if (!*p) return NULL;
	*p = h->next;
	return h;
}

static uint32_t cop0BadVaddr(void) {
	uint32_t v;
	__asm__ volatile("mfc0 %0, $8\n\tnop" : "=r"(v));
	return v;
}

// Syscalls: 1 enters a critical section, 2 leaves it, 3 changes thread; others are an event. So is any
// other exception but an interrupt, which stops the program unless it has a routine of its own for them.
static int syscallVerifier(void) {
	struct Thread* t = globals.processes[0].thread;
	uint32_t code = t->regs.cause & 0x3c;
	if (code == 0) return 0;
	if (code == 0x20) {
		t->regs.returnPC += 4;
		switch (t->regs.r[4]) {
		case 0: break;
		case 1:
			t->regs.r[2] = (t->regs.sr & 0x404) == 0x404;
			t->regs.sr &= ~0x404u;
			break;
		case 2: t->regs.sr |= 0x404; break;
		case 3:
			globals.processes[0].thread = (struct Thread*) t->regs.r[5];
			t->regs.r[2] = 1;
			break;
		default: unhandledException(0xf0000010, 0x4000); break;
		}
		returnFromException();
	}
	unhandledException(0xf0000010, 0x1000);
	printf("arqPSX BIOS: exception %x at %x (address %x, ra %x)\n", code >> 2, t->regs.returnPC, cop0BadVaddr(), t->regs.r[31]);
	systemError(0x30, (int) code);
}

static struct HandlerInfo syscallHandler = { NULL, NULL, syscallVerifier, 0 };

static int enqueueSyscallHandler(int priority) {
	return sysEnqIntRP(priority, &syscallHandler);
}

// Every interrupt an event; the ones set to be are acknowledged.
static int irqAutoAck[11];

static int irqVerifier(void) {
	// Default IRQ events differ from the dedicated root-counter events.
	// Retail aliases IRQ6 to IRQ5's class; keep that documented quirk.
	static const uint32_t classes[11] = { 0xf0000001, 0xf0000002, 0xf0000003, 0xf0000004, 0xf0000005, 0xf0000006, 0xf0000006,
	                                      0xf0000008, 0xf000000b, 0xf0000009, 0xf000000a };
	static const int order[11] = { 2, 9, 1, 10, 8, 0, 4, 5, 6, 7, 3 };
	for (int i = 0; i < 11; i++) {
		int irq = order[i];
		uint32_t bit = 1u << irq;
		if (!(I_MASK & I_STAT & bit)) continue;
		deliverEvent(classes[irq], 0x1000);
		if (irqAutoAck[irq]) I_STAT = ~bit;
	}
	return 0;
}

static struct HandlerInfo irqHandler = { NULL, NULL, irqVerifier, 0 };

static int enqueueIrqHandler(int priority) {
	memset(irqAutoAck, 0, sizeof irqAutoAck);
	return sysEnqIntRP(priority, &irqHandler);
}

static void setIrqAutoAck(uint32_t irq, int value) {
	if (irq < 11) irqAutoAck[irq] = value;
}

// ---- Root counters: timers 0-2 and the vertical blank (3), each an event, acknowledged unless asked not to

static int timerAutoAck[4];
static const uint32_t timerBits[4] = { IRQ_TIMER0, IRQ_TIMER1, IRQ_TIMER2, IRQ_VBLANK };

static int timerVerify(int n) {
	if (!(I_MASK & timerBits[n]) || !(I_STAT & timerBits[n])) return 0;
	deliverEvent(0xf2000000 + (uint32_t) n, 2);
	return 1;
}

static void timerHandle(int n) {
	if (!timerAutoAck[n]) return;
	I_STAT = ~timerBits[n];
	returnFromException();
}

static int timer0Verifier(void) { return timerVerify(0); }
static int timer1Verifier(void) { return timerVerify(1); }
static int timer2Verifier(void) { return timerVerify(2); }
static int timer3Verifier(void) { return timerVerify(3); }
static void timer0Handler(int v) { timerHandle(0); }
static void timer1Handler(int v) { timerHandle(1); }
static void timer2Handler(int v) { timerHandle(2); }
static void timer3Handler(int v) { timerHandle(3); }

static struct HandlerInfo timerHandlers[4] = {
	{ NULL, timer0Handler, timer0Verifier, 0 },
	{ NULL, timer1Handler, timer1Verifier, 0 },
	{ NULL, timer2Handler, timer2Verifier, 0 },
	{ NULL, timer3Handler, timer3Verifier, 0 },
};

static int enqueueTimers(int priority) {
	int r = 0;
	I_MASK &= ~(IRQ_VBLANK | IRQ_TIMER0 | IRQ_TIMER1 | IRQ_TIMER2);
	for (int i = 0; i < 4; i++) {
		timerAutoAck[i] = 1;
		r = sysEnqIntRP(priority, &timerHandlers[i]);
	}
	for (int i = 0; i < 3; i++) {
		COUNTERS[i].mode = 0;
		COUNTERS[i].target = 0;
		COUNTERS[i].value = 0;
	}
	return r;
}

int setTimerAutoAck(uint32_t timer, int value) {
	int old = timerAutoAck[timer & 3];
	timerAutoAck[timer & 3] = value;
	return old;
}

static int setRCnt(uint32_t timer, uint16_t target, uint16_t flags) {
	timer &= 0xffff;
	if (timer > 2) return 0;
	COUNTERS[timer].mode = 0;
	COUNTERS[timer].target = target;
	uint32_t mode = 0x48;
	if (flags & 0x10) mode |= 0x1;
	if (!(flags & 0x1)) mode |= 0x100;
	if (flags & 0x1000) mode |= 0x10;
	COUNTERS[timer].mode = mode;
	return 1;
}

static int getRCnt(uint32_t timer) {
	timer &= 0xffff;
	return timer > 2 ? 0 : (int) COUNTERS[timer].value;
}

static int startRCnt(uint32_t timer) {
	timer &= 0xffff;
	I_MASK |= timerBits[timer & 3];
	return timer <= 2;
}

static int stopRCnt(uint32_t timer) {
	timer &= 0xffff;
	I_MASK &= ~timerBits[timer & 3];
	return 1;
}

static int resetRCnt(uint32_t timer) {
	timer &= 0xffff;
	if (timer > 2) return 0;
	COUNTERS[timer].value = 0;
	return 1;
}

// ---- The exception exit: a game's (HookEntryInt), else returning from the exception

static struct JmpBuf* setDefaultExit(void) {
	exceptionExit = &defaultExit;
	return exceptionExit;
}

static void setCustomExit(struct JmpBuf* j) {
	exceptionExit = j;
}

// ---- Setup

static void initHandlers(int priorities) {
	uint32_t size = (uint32_t) priorities * sizeof(struct HandlersStorage);
	globals.handlers = kmalloc(size);
	if (globals.handlers) memset(globals.handlers, 0, size);
	globals.handlersSize = size;
}

static void initEvents(int count) {
	uint32_t size = (uint32_t) count * sizeof(struct EventInfo);
	globals.events = kmalloc(size);
	globals.eventsSize = globals.events ? size : 0;
	for (int i = 0; globals.events && i < count; i++) globals.events[i].flags = EVENT_FREE;
}

static void initThreads(int count) {
	globals.processesSize = sizeof(struct Process);
	globals.processes = kmalloc(sizeof(struct Process));
	uint32_t size = (uint32_t) count * sizeof(struct Thread);
	globals.threads = kmalloc(size);
	globals.threadsSize = globals.threads ? size : 0;
	if (!globals.threads || !globals.processes) return;
	memset(globals.threads, 0, size);
	for (int i = 0; i < count; i++) globals.threads[i].flags = 0x1000;
	globals.threads[0].flags = 0x4000;
	globals.processes[0].thread = &globals.threads[0];
}

struct Configuration configuration = { 4, 16, 0x801fff00 };

void kernelSetup(int threads, int events, uint32_t stack) {
	cdForgetEvents();
	configuration.threads = threads;
	configuration.events = events;
	configuration.stack = stack;
	kernelInitHeap(kernelArena, KERNEL_ARENA_SIZE);
	initHandlers(4);
	enqueueSyscallHandler(0);
	enqueueIrqHandler(3);
	initEvents(events);
	initThreads(threads);
	enqueueTimers(1);
}

static void setConf(int events, int threads, uint32_t stack) {
	kernelSetup(threads, events, stack);
}

static void getConf(int* events, int* threads, uint32_t* stack) {
	*events = configuration.events;
	*threads = configuration.threads;
	*stack = configuration.stack;
}

static void setMemSize(int megabytes) {
	uint32_t v = REG32(0xbf801060) & ~0x700u;
	if (megabytes == 8) v |= 0x300;
	else if (megabytes == 4) v |= 0x400;
	REG32(0xbf801060) = v;
	globals60.ramSize = (uint32_t) megabytes;
}

static uint32_t getSystemInfo(int index) {
	static const char name[] = "arqPSX open BIOS";
	switch (index) {
	case 0: return 0x20261128;
	case 1: return 3;
	case 2: return (uint32_t) name;
	case 5: return globals60.ramSize << 10;
	case 7: return 1024;
	case 9: return 512;
	case 12:
	case 13: return 1;
	case 14: return 1;
	default: return 0;
	}
}

int systemError(int type, int code) {
	printf("arqPSX BIOS: system error %x %x\n", type, code);
	enterCritical();
	for (;;) {}
}

static void* getB0Table(void) {
	uint32_t ra;
	__asm__ volatile("move %0, $ra" : "=r"(ra));
	patchHook((uint32_t*) ra, 0);
	return tableB0;
}

static void* getC0Table(void) {
	uint32_t ra;
	__asm__ volatile("move %0, $ra" : "=r"(ra));
	patchHook((uint32_t*) ra, 1);
	return tableC0;
}

// The low vectors in place: 0 and 0x80 the exception handler's, 0xa0, 0xb0 and 0xc0 the tables'.
extern uint32_t vectorException[4], vectorA0[4], vectorB0[4], vectorC0[4];

static void copyVector(const uint32_t* from, uint32_t address) {
	for (int i = 0; i < 4; i++) ((uint32_t*) address)[i] = from[i];
}

void installVectors(void) {
	copyVector(vectorA0, 0xa0);
	copyVector(vectorB0, 0xb0);
	copyVector(vectorC0, 0xc0);
}

static void installExceptionVector(void) {
	copyVector(vectorException, 0);
	copyVector(vectorException, 0x80);
}

// The A0 table's file and console calls are the B0 table's (as the retail kernel sets them).
static void adjustA0Table(void) {
	for (int i = 0; i < 10; i++) tableA0[i] = tableB0[0x32 + i];
	for (int i = 0; i < 4; i++) tableA0[0x3b + i] = tableB0[0x3c + i];
}

void kernelStart(void) {
	memcpy(tableA0, romTableA0, sizeof romTableA0);
	installVectors();
	adjustA0Table();
	installExceptionVector();
	defaultExit = (struct JmpBuf) { .ra = (uint32_t) returnFromException, .sp = (uint32_t) exceptionStackTop };
	setDefaultExit();
	I_MASK = 0;
	I_STAT = 0;
	setupFiles();
}

// ---- The tables

#define U NULL
const void* const romTableA0[0xc0] __attribute__((section(".romdata"))) = {
	/* 00 */ U, U, U, U, U, U, U, U,
	/* 08 */ U, U, todigit, biosFloatingPoint, biosStrtoul, biosStrtol, abs, abs,
	/* 10 */ biosAtoi, biosAtoi, biosAtob, setjmp, longjmp, strcat, strncat, biosStrcmp,
	/* 18 */ biosStrncmp, strcpy, strncpy, strlen, strchr, strrchr, strchr, strrchr,
	/* 20 */ biosPbrk, strspn, strcspn, biosStrtok, strstr, toupper, tolower, biosCopy,
	/* 28 */ biosZero, biosCompare, memcpy, biosSet, biosMove, biosCompare, memchr, rand,
	/* 30 */ srand, biosQsort, biosFloatingPoint, malloc, biosFree, biosLsearch, bsearch, calloc,
	/* 38 */ biosRealloc, initHeapEntry, fileExit, U, U, U, U, printf,
	/* 40 */ biosUnresolved, loadExeHeader, loadExe, exec, flushCache, installVectors, biosGpuDw, biosGpuDma,
	/* 48 */ biosGp1, gpuCommand, gpuCommands, gpuSendPackets, gpuAbort, gpuStatus, gpuSync, biosUnresolved,
	/* 50 */ biosUnresolved, loadAndExec, biosUnresolved, biosUnresolved, cdInit, busInit, cdRemove, dummy,
	/* 58 */ dummy, dummy, dummy, dummy, ttyOpen, ttyAction, ttyIoctl, cdDevOpen,
	/* 60 */ cdDevRead, dummy, cdDevFirst, cdDevNext, cdDevChdir, busOpen, busRead, busWrite,
	/* 68 */ busClose, busFirst, busNext, busErase, busUndelete, busFormat, busRename, cardClearError,
	/* 70 */ busInit, cdInit, cdRemove, dummy, dummy, dummy, dummy, dummy,
	/* 78 */ cdSeekL, dummy, dummy, dummy, cdGetStatus, dummy, cdRead, dummy,
	/* 80 */ dummy, cdSetMode, dummy, dummy, dummy, dummy, dummy, dummy,
	/* 88 */ dummy, dummy, dummy, dummy, dummy, dummy, dummy, dummy,
	/* 90 */ cdromIOVerifier, cdromDMAVerifier, cdromIOHandler, cdromDMAHandler, getLastCDRomError, cdromInnerInit, addCdDevice, addCardDevice,
	/* 98 */ addDummyTty, addDummyTty, biosUnresolved, biosUnresolved, setConf, getConf, setCDRomIRQAutoAck, setMemSize,
	/* a0 */ biosReboot, systemError, cdEnqueue, cdDequeue, cdGetLbn, cdReadSectorsBlocking, cdGetStatusBlocking, cardDone,
	/* a8 */ cardFailed, cardTimeout, cardNewError, cardInfo, cardLoad, cardAutoFormat, cardError, cardWriteTest,
	/* b0 */ dummy, dummy, ioAbortRaw, dummy, getSystemInfo, NULL, NULL, NULL,
	/* b8 */ NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
};

void* tableB0[0x60] __attribute__((section(".tableB0"))) = {
	/* 00 */ kmalloc, kfree, setRCnt, getRCnt, startRCnt, stopRCnt, resetRCnt, deliverEvent,
	/* 08 */ openEvent, closeEvent, waitEvent, testEvent, enableEvent, disableEvent, openThread, closeThread,
	/* 10 */ changeThread, NULL, initPadEntry, startPad, stopPad, biosInitPadHigh, readPadHigh, returnFromException,
	/* 18 */ setDefaultExit, setCustomExit, biosUnresolved, biosUnresolved, biosUnresolved, biosUnresolved, biosUnresolved, biosUnresolved,
	/* 20 */ undeliverEvent, biosUnresolved, biosUnresolved, biosUnresolved, NULL, NULL, NULL, NULL,
	/* 28 */ NULL, NULL, biosUnresolved, biosUnresolved, NULL, NULL, NULL, NULL,
	/* 30 */ NULL, NULL, fileOpen, fileSeek, fileRead, fileWrite, fileClose, fileIoctl,
	/* 38 */ fileExit, fileIsTty, fileGetc, filePutc, ttyGetchar, ttyPutchar, ttyGets, ttyPuts,
	/* 40 */ fileChdir, fileFormat, fileFirst, fileNext, fileRename, fileErase, fileUndelete, addDevice,
	/* 48 */ removeDevice, printDevices, initCard, startCard, stopCard, cardInfoInternal, cardWriteSector, cardReadSector,
	/* 50 */ cardAllowNew, kanjiAddress, biosUnresolved, kanjiOffset, fileLastError, fileLastErrorOf, getC0Table, getB0Table,
	/* 58 */ cardLastPort, fileTest, biosUnresolved, changeClearPad, cardStatus, cardWait, NULL, NULL,
};

void* tableC0[0x20] __attribute__((section(".tableC0"))) = {
	/* 00 */ enqueueTimers, enqueueSyscallHandler, sysEnqIntRP, sysDeqIntRP, freeEvent, freeThread, exceptionHandler, installExceptionVector,
	/* 08 */ kernelInitHeap, biosInitVariables, setTimerAutoAck, biosUnresolved, enqueueIrqHandler, setIrqAutoAck, dummy, dummy,
	/* 10 */ dummy, dummy, setupFiles, reopenStdio, dummy, cdevInput, cdevscan, circGet,
	/* 18 */ circPut, ioAbort, cardSetFindMode, installStdio, adjustA0Table, cardGetFindMode, NULL, NULL,
};
